/* ffoffload: runs Jellyfin's HLS transcodes on another machine (a Mac, with VideoToolbox). One file, both ends.
 *
 *   ffoffload serve -ffmpeg FFMPEG -listen IP:PORT -allow IP[,IP] -map SRC=DST [-log FILE]
 *   ffoffload run REAL_FFMPEG IP:PORT ffmpeg-args...
 *   ffoffload translate < args          (dry run: NUL-separated Jellyfin args in, the Mac's command out)
 *
 * Build: cc -O2 -o ffoffload ffoffload.c -lpthread       (for the Jellyfin container: gcc -O2 -static …)
 *
 * run stands in for ffmpeg inside the Jellyfin container (the proxy script execs it for HLS jobs when ffproxy.conf
 * sets REMOTE). It sends the job's arguments to serve and plays back what comes back, so that Jellyfin sees an
 * ordinary ffmpeg: ffmpeg's stderr on stderr, and the HLS files written into the playlist's folder, each as
 * NAME.part renamed when complete. If the server can't be reached within 2 s or doesn't take the job within 6 s, the
 * real ffmpeg runs here instead, and also when the remote ffmpeg fails before sending any file. Jellyfin stops ffmpeg
 * by writing "q": run then exits at once and the server kills its ffmpeg (Jellyfin deletes the job's files anyway).
 *
 * serve (on the Mac) rewrites the QSV/VAAPI pipeline for VideoToolbox, reads the media from the same library mounted
 * here (-map, once per container prefix), and runs ffmpeg with its HLS output going by HTTP PUT to a receiver on
 * 127.0.0.1 inside this process; the files go back in the connection the client opened, so nothing here connects
 * out. It refuses a job (the client then runs it) when the translated command still uses QSV, VAAPI or OpenCL, or
 * when a file the command reads (inputs, subtitle files) can't be opened and read within 3 s: outside the mapped
 * library, share not mounted or hung, a privacy prompt pending.
 *
 * Protocol, one TCP connection per job. Client: "FFOFFLOAD1 <n>\n" and n bytes, the arguments NUL-separated.
 * Server: "OK\n" or "NO <reason>\n"; after OK a stream of ffmpeg's stderr lines, "__FILE__ <name> <size>\n" followed
 * by the file's bytes, and finally "__EXIT__ <code>\n".
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

/* ---- small helpers ---- */

static void *xrealloc(void *p, size_t n) {
	if (!(p = realloc(p, n ? n : 1))) { perror("ffoffload"); exit(1); }
	return p;
}
static char *xstrndup(const char *s, size_t n) {
	char *p = xrealloc(NULL, n + 1);
	memcpy(p, s, n);
	p[n] = 0;
	return p;
}
static char *xstrdup(const char *s) { return xstrndup(s, strlen(s)); }
static int starts(const char *s, const char *p) { return strncmp(s, p, strlen(p)) == 0; }
static int ends(const char *s, const char *p) {
	size_t a = strlen(s), b = strlen(p);
	return a >= b && strcmp(s + a - b, p) == 0;
}

/* growable bytes, always NUL-terminated. With map set the bytes live in their own pages, which bfree gives back to the
 * system at once; malloc would keep a freed segment-sized block cached in the process. */
typedef struct { char *p; size_t n, cap; int map; } buf;
static void bput(buf *b, const void *d, size_t n) {
	if (b->n + n + 1 > b->cap) {
		size_t cap = (b->n + n + 1) * 2;
		if (b->map) {
			char *p = mmap(NULL, cap, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
			if (p == MAP_FAILED) { perror("ffoffload"); exit(1); }
			if (b->p) memcpy(p, b->p, b->n), munmap(b->p, b->cap);
			b->p = p;
		} else {
			b->p = xrealloc(b->p, cap);
		}
		b->cap = cap;
	}
	memcpy(b->p + b->n, d, n);
	b->p[b->n += n] = 0;
}
static void bfree(buf *b) {
	if (b->map && b->p) munmap(b->p, b->cap);
	else if (!b->map) free(b->p);
	*b = (buf){.map = b->map};
}
static void bputs(buf *b, const char *s) { bput(b, s, strlen(s)); }
static char *bstr(buf *b) { /* the string, owned by the caller */
	if (!b->p) bput(b, "", 0);
	char *s = b->p;
	*b = (buf){0};
	return s;
}

typedef struct { char **v; size_t n, cap; } vec; /* strings, NULL-terminated */
static void vpush(vec *a, char *s) {
	if (a->n + 2 > a->cap) a->v = xrealloc(a->v, (a->cap = a->cap ? a->cap * 2 : 16) * sizeof *a->v);
	a->v[a->n++] = s;
	a->v[a->n] = NULL;
}
static void vfree(vec *a) {
	for (size_t i = 0; i < a->n; i++) free(a->v[i]);
	free(a->v);
	*a = (vec){0};
}
static char *vjoin(vec *a, const char *sep) {
	buf b = {0};
	for (size_t i = 0; i < a->n; i++) {
		if (i) bputs(&b, sep);
		bputs(&b, a->v[i]);
	}
	return bstr(&b);
}
static vec split_nul(const char *p, size_t n) {
	vec out = {0};
	for (size_t i = 0; i < n;) {
		size_t k = strnlen(p + i, n - i);
		if (k) vpush(&out, xstrndup(p + i, k));
		i += k + 1;
	}
	return out;
}

static double now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static int write_all(int fd, const void *d, size_t n) {
	const char *p = d;
	while (n) {
		ssize_t k = write(fd, p, n);
		if (k < 0 && errno == EINTR) continue;
		if (k <= 0) return -1;
		p += k;
		n -= k;
	}
	return 0;
}

static char *memrchr_compat(char *p, char c, size_t n) {
	while (n--)
		if (p[n] == c) return p + n;
	return NULL;
}

static void cloexec(int fd) { fcntl(fd, F_SETFD, fcntl(fd, F_GETFD) | FD_CLOEXEC); }

static int name_ok(const char *s) { /* ^[\w.-]+$, as a file name in the output folder */
	if (!*s || strlen(s) > 200) return 0;
	for (; *s; s++)
		if (!(('a' <= *s && *s <= 'z') || ('A' <= *s && *s <= 'Z') || ('0' <= *s && *s <= '9') || strchr("_.-", *s))) return 0;
	return 1;
}

static int parse_addr(const char *s, struct sockaddr_in *a) {
	const char *c = strrchr(s, ':');
	if (!c) return -1;
	char host[64];
	snprintf(host, sizeof host, "%.*s", (int)(c - s), s);
	memset(a, 0, sizeof *a);
	a->sin_family = AF_INET;
	a->sin_port = htons(atoi(c + 1));
	return inet_pton(AF_INET, host, &a->sin_addr) == 1 ? 0 : -1;
}

static char *quote_all(vec *a) { /* for logs: a shell-quoted command line */
	buf b = {0};
	for (size_t i = 0; i < a->n; i++) {
		const char *s = a->v[i];
		int plain = *s != 0;
		for (const char *c = s; *c && plain; c++)
			plain = ('a' <= *c && *c <= 'z') || ('A' <= *c && *c <= 'Z') || ('0' <= *c && *c <= '9') || strchr("_@%+=:,./-", *c);
		if (i) bputs(&b, " ");
		if (plain) { bputs(&b, s); continue; }
		bputs(&b, "'");
		for (const char *c = s; *c; c++) c[0] == '\'' ? bputs(&b, "'\"'\"'") : bput(&b, c, 1);
		bputs(&b, "'");
	}
	return bstr(&b);
}

/* ---- translation of Jellyfin's QSV/VAAPI command (10.9, 10.11) for VideoToolbox ---- */

#define MAXMAP 8
static const char *map_src[MAXMAP] = {"/medialibrary/"}, *map_dst[MAXMAP] = {"/Volumes/medialibrary/"};
static int nmap = 1;

/* the Mac path for a container path, or NULL when no -map covers it */
static char *map_path(const char *p) {
	for (int i = 0; i < nmap; i++)
		if (starts(p, map_src[i])) {
			buf b = {0};
			bputs(&b, map_dst[i]);
			bputs(&b, p + strlen(map_src[i]));
			return bstr(&b);
		}
	return NULL;
}

/* split s at sep outside single quotes; a backslash escapes the next character */
static vec split_top(const char *s, char sep) {
	vec out = {0};
	buf cur = {0};
	int q = 0;
	for (size_t i = 0; s[i]; i++) {
		if (s[i] == '\\' && s[i + 1]) {
			bput(&cur, s + i, 2);
			i++;
			continue;
		}
		if (s[i] == '\'') q = !q;
		if (s[i] == sep && !q) vpush(&out, bstr(&cur));
		else bput(&cur, s + i, 1);
	}
	vpush(&out, bstr(&cur));
	return out;
}

typedef struct { vec k, v; } kvs;
/* "name=k=v:k=v" -> name and its key=value options in order (positional options are dropped) */
static char *opts(const char *f, kvs *o) {
	const char *eq = strchr(f, '=');
	*o = (kvs){0};
	if (!eq) return xstrdup(f);
	if (eq[1]) {
		vec parts = split_top(eq + 1, ':');
		for (size_t i = 0; i < parts.n; i++) {
			char *e = strchr(parts.v[i], '=');
			if (!e) continue;
			vpush(&o->k, xstrndup(parts.v[i], e - parts.v[i]));
			vpush(&o->v, xstrdup(e + 1));
		}
		vfree(&parts);
	}
	return xstrndup(f, eq - f);
}
static void kv_drop(kvs *o, const char *key) {
	size_t j = 0;
	for (size_t i = 0; i < o->k.n; i++) {
		if (!strcmp(o->k.v[i], key)) {
			free(o->k.v[i]);
			free(o->v.v[i]);
			continue;
		}
		o->k.v[j] = o->k.v[i];
		o->v.v[j++] = o->v.v[i];
	}
	o->k.n = o->v.n = j;
}
static int kv_has(kvs *o, const char *key) {
	for (size_t i = 0; i < o->k.n; i++)
		if (!strcmp(o->k.v[i], key)) return 1;
	return 0;
}
static char *scale_vt(kvs *o) {
	buf b = {0};
	bputs(&b, "scale_vt");
	for (size_t i = 0; i < o->k.n; i++) {
		bputs(&b, i ? ":" : "=");
		bputs(&b, o->k.v[i]);
		bputs(&b, "=");
		bputs(&b, o->v.v[i]);
	}
	return bstr(&b);
}

static size_t label_len(const char *t) { /* one "[x…]" at t, else 0 */
	if (t[0] != '[') return 0;
	size_t j = 1;
	while (t[j] && t[j] != ']') j++;
	return t[j] == ']' && j > 1 ? j + 1 : 0;
}
static int all_labels(const char *t) {
	for (size_t n; *t; t += n)
		if (!(n = label_len(t))) return 0;
	return 1;
}

static char *replace_all(const char *s, const char *from, const char *to) {
	buf b = {0};
	for (const char *m; (m = strstr(s, from)); s = m + strlen(from)) {
		bput(&b, s, m - s);
		bputs(&b, to);
	}
	bputs(&b, s);
	return bstr(&b);
}

static char *xfilter(const char *f) {
	size_t p = 0, n, len = strlen(f), i;
	while ((n = label_len(f + p))) p += n;
	for (i = p; i < len && !all_labels(f + i); i++) {}
	char *body = xstrndup(f + p, i - p), *nb = NULL;
	kvs o;
	char *name = opts(body, &o);
	if (!strcmp(name, "scale_vaapi")) {
		kv_drop(&o, "extra_hw_frames");
		if (!kv_has(&o, "w") && !kv_has(&o, "format")) {
			vpush(&o.k, xstrdup("format"));
			vpush(&o.v, xstrdup("nv12"));
		}
		nb = scale_vt(&o);
	} else if (!strcmp(name, "hwmap") || !strcmp(body, "format=qsv") || !strcmp(body, "format=vaapi")) {
		nb = xstrdup("");
	} else if (!strcmp(name, "tonemap_opencl")) {
		buf b = {0};
		bputs(&b, "tonemap_videotoolbox=");
		bputs(&b, strchr(body, '=') ? strchr(body, '=') + 1 : "");
		nb = bstr(&b);
	} else if (!strcmp(name, "hwupload")) {
		nb = xstrdup("hwupload");
	} else if (!strcmp(name, "overlay_qsv")) {
		nb = xstrdup("overlay_videotoolbox=eof_action=pass:repeatlast=0");
	} else if (!strcmp(name, "vpp_qsv")) {
		kv_drop(&o, "extra_hw_frames");
		nb = scale_vt(&o);
	} else if (!strcmp(name, "subtitles")) {
		buf b = {0};
		const char *s = body, *m, *q;
		while ((m = strstr(s, ":fontsdir='")) && (q = strchr(m + 11, '\''))) {
			bput(&b, s, m - s);
			s = q + 1;
		}
		bputs(&b, s);
		nb = bstr(&b);
		for (int m = 0; m < nmap; m++) {
			char from[512], to[512], *t;
			snprintf(from, sizeof from, "f='%s", map_src[m]);
			snprintf(to, sizeof to, "f='%s", map_dst[m]);
			t = replace_all(nb, from, to);
			free(nb);
			nb = t;
		}
	}
	if (nb) {
		free(body);
		body = nb;
	}
	buf out = {0};
	bput(&out, f, p);
	bputs(&out, body);
	bputs(&out, f + i);
	free(body);
	free(name);
	vfree(&o.k);
	vfree(&o.v);
	return bstr(&out);
}

/* overlay_qsv=…:w=W:h=H scales the subtitle canvas (alphasrc, 1920x1080 for Jellyfin) to the video; overlay_videotoolbox
 * can't, so the canvas is drawn at W x H to begin with (libass renders it at that size: sharper than scaling). */
static char *canvas_size(const char *g) {
	const char *o = strstr(g, "overlay_qsv="), *a = strstr(g, "alphasrc=s="), *e;
	char key[4];
	long wh[2] = {0, 0};
	if (!o || !a) return xstrdup(g);
	const char *end = o + strcspn(o, ",;["); /* the end of overlay_qsv's options */
	for (int k = 0; k < 2; k++) {
		snprintf(key, sizeof key, ":%c=", "wh"[k]);
		const char *v = strstr(o, key);
		if (v && v < end) wh[k] = strtol(v + 3, NULL, 10);
	}
	a += 11;
	for (e = a; *e >= '0' && *e <= '9'; e++) {}
	if (wh[0] <= 0 || wh[1] <= 0 || *e != 'x') return xstrdup(g);
	for (e++; *e >= '0' && *e <= '9'; e++) {}
	buf b = {0};
	char sz[48];
	bput(&b, g, a - g);
	bput(&b, sz, snprintf(sz, sizeof sz, "%ldx%ld", wh[0], wh[1]));
	bputs(&b, e);
	return bstr(&b);
}

static char *xgraph(const char *g0) {
	char *g = canvas_size(g0);
	vec chains = split_top(g, ';'), done = {0};
	for (size_t c = 0; c < chains.n; c++) {
		vec fs = split_top(chains.v[c], ','), out = {0};
		for (size_t i = 0; i < fs.n; i++) {
			char *f = xfilter(fs.v[i]);
			if (!*f) {
				free(f);
			} else if (all_labels(f) && out.n) { /* a filter reduced to labels joins its neighbour */
				buf b = {0};
				bputs(&b, out.v[out.n - 1]);
				bputs(&b, f);
				free(out.v[out.n - 1]);
				out.v[out.n - 1] = bstr(&b);
				free(f);
			} else {
				vpush(&out, f);
			}
		}
		vpush(&done, vjoin(&out, ","));
		vfree(&fs);
		vfree(&out);
	}
	char *r = vjoin(&done, ";");
	vfree(&chains);
	vfree(&done);
	free(g);
	return r;
}

static const char *drop2[] = {"-init_hw_device", "-filter_hw_device", "-low_power", "-preset", "-look_ahead", "-mbbrc",
	"-rc_init_occupancy", "-async_depth", "-maxrate", "-bufsize", "-level", "-extbrc", "-b_strategy", NULL};

static char *put_url(const char *put, const char *path) {
	const char *base = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
	buf b = {0};
	bputs(&b, put);
	bputs(&b, base);
	return bstr(&b);
}

static vec translate(vec *in, const char *put) {
	vec out = {0};
	const char *head[] = {"-init_hw_device", "videotoolbox=vt", "-filter_hw_device", "vt"};
	for (int i = 0; i < 4; i++) vpush(&out, xstrdup(head[i]));
	for (size_t i = 0; i < in->n; i++) {
		const char *x = in->v[i], *y = i + 1 < in->n ? in->v[i + 1] : NULL;
		int dropped = 0;
		for (int d = 0; drop2[d]; d++) dropped |= !strcmp(x, drop2[d]);
		if (dropped) {
			i++;
		} else if (!strcmp(x, "-c:v") && y && ends(y, "_qsv")) {
			i++;
		} else if (!strcmp(x, "-hwaccel")) {
			vpush(&out, xstrdup("-hwaccel"));
			vpush(&out, xstrdup("videotoolbox"));
			i++;
		} else if (!strcmp(x, "-hwaccel_output_format")) {
			vpush(&out, xstrdup("-hwaccel_output_format"));
			vpush(&out, xstrdup("videotoolbox_vld"));
			i++;
		} else if (!strcmp(x, "-codec:v:0") && y && (!strcmp(y, "h264_qsv") || !strcmp(y, "hevc_qsv"))) {
			vpush(&out, xstrdup("-codec:v:0"));
			vpush(&out, xstrdup(y[0] == 'h' && y[1] == '2' ? "h264_videotoolbox" : "hevc_videotoolbox"));
			vpush(&out, xstrdup("-prio_speed"));
			vpush(&out, xstrdup("1"));
			vpush(&out, xstrdup("-allow_sw"));
			vpush(&out, xstrdup("0"));
			i++;
		} else if (!strcmp(x, "-codec:a:0") && y && !strcmp(y, "libfdk_aac")) {
			vpush(&out, xstrdup("-codec:a:0"));
			vpush(&out, xstrdup("aac_at"));
			i++;
		} else if ((!strcmp(x, "-filter_complex") || !strcmp(x, "-vf")) && y) {
			vpush(&out, xstrdup(x));
			vpush(&out, xgraph(y));
			i++;
		} else if (!strcmp(x, "-i") && y) {
			const char *p = starts(y, "file:") ? y + 5 : y;
			char *m = map_path(p);
			buf b = {0};
			bput(&b, y, p - y);
			bputs(&b, m ? m : p);
			free(m);
			vpush(&out, xstrdup("-i"));
			vpush(&out, bstr(&b));
			i++;
		} else if (!strcmp(x, "-hls_segment_filename") && y) {
			vpush(&out, xstrdup(x));
			vpush(&out, put_url(put, y));
			i++;
		} else if (!strcmp(x, "-y") && y && ends(y, ".m3u8")) {
			vpush(&out, xstrdup("-method"));
			vpush(&out, xstrdup("PUT"));
			vpush(&out, xstrdup("-y"));
			vpush(&out, put_url(put, y));
			i++;
		} else {
			vpush(&out, xstrdup(x));
		}
	}
	return out;
}

/* ---- client: in place of ffmpeg ---- */

static void on_signal(int s) { (void)s; _exit(255); }

static int g_sock = -1; /* closed before a local run, so the server sees the client gone */

static void local_run(char **ev, const char *fmt, ...) {
	va_list ap;
	if (g_sock >= 0) close(g_sock);
	va_start(ap, fmt);
	fputs("ffmpeg-proxy: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputs(", running locally\n", stderr);
	va_end(ap);
	execv(ev[0], ev);
	fprintf(stderr, "ffmpeg-proxy: exec %s: %s\n", ev[0], strerror(errno));
	exit(1);
}

static int run(const char *real, const char *remote, int argc, char **args) {
	char **ev = xrealloc(NULL, (argc + 2) * sizeof *ev); /* the real ffmpeg's argv, for the local run */
	ev[0] = (char *)real;
	memcpy(ev + 1, args, argc * sizeof *args);
	ev[argc + 1] = NULL;

	/* the folder the files go to: the playlist's (the last argument), else the segments' */
	const char *spec = NULL;
	if (argc && ends(args[argc - 1], ".m3u8")) spec = args[argc - 1];
	for (int i = 0; !spec && i + 1 < argc; i++)
		if (!strcmp(args[i], "-hls_segment_filename")) spec = args[i + 1];
	char dir[4096] = "";
	if (spec) {
		const char *sl = strrchr(spec, '/');
		snprintf(dir, sizeof dir, "%.*s", sl ? (int)(sl == spec ? 1 : sl - spec) : 1, sl ? spec : ".");
	}
	struct stat st;
	if (!spec || stat(dir, &st) || !S_ISDIR(st.st_mode)) local_run(ev, "no output folder found");

	struct sockaddr_in sa;
	if (parse_addr(remote, &sa)) local_run(ev, "bad job server address %s", remote);
	int s = g_sock = socket(AF_INET, SOCK_STREAM, 0);
	fcntl(s, F_SETFL, O_NONBLOCK);
	if (connect(s, (struct sockaddr *)&sa, sizeof sa) && errno != EINPROGRESS)
		local_run(ev, "job server %s unreachable (%s)", remote, strerror(errno));
	struct pollfd pc = {s, POLLOUT, 0};
	int err = 0;
	socklen_t el = sizeof err;
	if (poll(&pc, 1, 2000) != 1) local_run(ev, "job server %s unreachable (no answer in 2 s)", remote);
	getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &el);
	if (err) local_run(ev, "job server %s unreachable (%s)", remote, strerror(err));
	fcntl(s, F_SETFL, 0);
	signal(SIGPIPE, SIG_IGN);

	double t0 = now();
	struct timeval tv = {6, 0};
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
	buf req = {0};
	size_t blen = 0;
	for (int i = 0; i < argc; i++) blen += strlen(args[i]) + (i > 0);
	char hdr[64];
	bput(&req, hdr, snprintf(hdr, sizeof hdr, "FFOFFLOAD1 %zu\n", blen));
	for (int i = 0; i < argc; i++) {
		if (i) bput(&req, "", 1);
		bputs(&req, args[i]);
	}
	if (write_all(s, req.p, req.n)) local_run(ev, "job server %s unreachable (%s)", remote, strerror(errno));
	free(req.p);

	buf in = {0}; /* what came back and isn't handled yet */
	char chunk[65536];
	char *nl;
	while (!(nl = in.p ? memchr(in.p, '\n', in.n) : NULL)) {
		int left = (int)((t0 + 6 - now()) * 1000);
		struct pollfd pr = {s, POLLIN, 0};
		if (left <= 0 || poll(&pr, 1, left) != 1) local_run(ev, "job server %s didn't take the job within 6 s", remote);
		ssize_t n = read(s, chunk, sizeof chunk);
		if (n <= 0) local_run(ev, "job server %s closed the connection", remote);
		bput(&in, chunk, n);
	}
	size_t rl = nl - in.p + 1;
	if (strncmp(in.p, "OK\n", 3)) {
		int m = (int)rl - 1;
		const char *why = in.p;
		if (starts(why, "NO ")) why += 3, m -= 3;
		local_run(ev, "job server %s refused the job (%.*s)", remote, m > 0 ? m : 0, why);
	}
	memmove(in.p, in.p + rl, in.n - rl);
	in.n -= rl;

	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	int rc = 1, fh = -1, files = 0;
	long long left = 0;
	char path[4400] = "", part[4500] = "";
	struct pollfd pf[2] = {{s, POLLIN, 0}, {0, POLLIN, 0}};
	int nfds = 2;
	for (;;) {
		if (poll(pf, nfds, -1) < 0 && errno != EINTR) break;
		if (nfds == 2 && pf[1].revents) {
			ssize_t n = read(0, chunk, 64);
			if (n > 0 && memchr(chunk, 'q', n)) { /* Jellyfin's stop: the server kills its ffmpeg when we hang up */
				close(s);
				if (fh >= 0) close(fh), unlink(part);
				_exit(0);
			}
			if (n <= 0) nfds = 1;
		}
		if (!pf[0].revents) continue;
		ssize_t n = read(s, chunk, sizeof chunk);
		if (n <= 0) break;
		bput(&in, chunk, n);
		size_t off = 0;
		while (off < in.n) { /* file bytes while a file is open, else whole lines */
			if (fh >= 0) {
				size_t k = (size_t)left < in.n - off ? (size_t)left : in.n - off;
				if (write_all(fh, in.p + off, k)) {
					fprintf(stderr, "ffmpeg-proxy: write %s: %s\n", part, strerror(errno));
					_exit(1);
				}
				off += k;
				if ((left -= k) == 0) close(fh), fh = -1, rename(part, path), files++;
				continue;
			}
			char *e = memchr(in.p + off, '\n', in.n - off);
			if (!e) break;
			size_t len = e - (in.p + off) + 1;
			char *line = xstrndup(in.p + off, len - 1), name[256];
			long long size;
			if (starts(line, "__FILE__ ") && sscanf(line + 9, "%255s %lld", name, &size) == 2 && name_ok(name) && size >= 0) {
				snprintf(path, sizeof path, "%s/%s", dir, name);
				snprintf(part, sizeof part, "%s.part", path);
				if ((fh = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0) {
					fprintf(stderr, "ffmpeg-proxy: write %s: %s\n", part, strerror(errno));
					_exit(1);
				}
				if ((left = size) == 0) close(fh), fh = -1, rename(part, path), files++;
			} else if (starts(line, "__EXIT__ ")) {
				rc = atoi(line + 9);
			} else {
				write_all(2, in.p + off, len);
			}
			free(line);
			off += len;
		}
		memmove(in.p, in.p + off, in.n - off);
		in.n -= off;
	}
	if (in.n && fh < 0) write_all(2, in.p, in.n);
	if (fh >= 0) close(fh), unlink(part); /* cut off mid-file: drop the partial file */
	free(in.p);
	if (rc != 0 && files == 0) /* nothing reached Jellyfin yet, so the job can still run here */
		local_run(ev, "the job server's ffmpeg failed (exit %d) before sending any file", rc);
	free(ev);
	return rc < 0 ? 255 : rc;
}

/* ---- server: on the Mac ---- */

static const char *ffmpeg_path = "jellyfin-ffmpeg/ffmpeg", *log_path = NULL;
static char put_base[64]; /* the loopback receiver, "http://127.0.0.1:<port>/" */
static pthread_mutex_t log_mu = PTHREAD_MUTEX_INITIALIZER;

static void stamp(char *out, size_t n) {
	time_t t = time(NULL);
	struct tm tm;
	strftime(out, n, "%Y-%m-%d %H:%M:%S", localtime_r(&t, &tm));
}

static void logf_(const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	pthread_mutex_lock(&log_mu);
	FILE *f = stderr;
	struct stat st;
	if (log_path) {
		if (!stat(log_path, &st) && st.st_size > 20 << 20) {
			char old[4200];
			snprintf(old, sizeof old, "%s.1", log_path);
			rename(log_path, old);
		}
		f = fopen(log_path, "a");
	}
	if (f) {
		vfprintf(f, fmt, ap);
		if (f != stderr) fclose(f);
		else fflush(f);
	}
	pthread_mutex_unlock(&log_mu);
	va_end(ap);
}

typedef struct job {
	char id[17];
	int fd, dead, files, refs;
	pthread_mutex_t mu;
	struct job *next;
} job;
static pthread_mutex_t jobs_mu = PTHREAD_MUTEX_INITIALIZER;
static job *jobs;

static job *job_get(const char *id) {
	pthread_mutex_lock(&jobs_mu);
	job *j = jobs;
	while (j && strcmp(j->id, id)) j = j->next;
	if (j) j->refs++;
	pthread_mutex_unlock(&jobs_mu);
	return j;
}
static void job_put(job *j) {
	pthread_mutex_lock(&jobs_mu);
	int last = --j->refs == 0;
	pthread_mutex_unlock(&jobs_mu);
	if (last) {
		pthread_mutex_destroy(&j->mu);
		free(j);
	}
}
static void job_remove(job *j) {
	pthread_mutex_lock(&jobs_mu);
	for (job **p = &jobs; *p; p = &(*p)->next)
		if (*p == j) {
			*p = j->next;
			break;
		}
	pthread_mutex_unlock(&jobs_mu);
	job_put(j);
}
/* send to the job's client; a file's header and bytes go in one piece */
static int job_send(job *j, const void *a, size_t an, const void *b, size_t bn, int file) {
	pthread_mutex_lock(&j->mu);
	int r = -1;
	if (!j->dead) {
		r = write_all(j->fd, a, an) || (bn && write_all(j->fd, b, bn)) ? -1 : 0;
		if (r) j->dead = 1;
		else if (file) j->files++;
	}
	pthread_mutex_unlock(&j->mu);
	return r;
}

typedef struct { int fd; char b[65536]; size_t s, e; } reader;
static int rd_more(reader *r) {
	if (r->s == r->e) r->s = r->e = 0;
	else if (r->s) memmove(r->b, r->b + r->s, r->e - r->s), r->e -= r->s, r->s = 0;
	if (r->e == sizeof r->b) return -1;
	ssize_t n;
	do n = read(r->fd, r->b + r->e, sizeof r->b - r->e);
	while (n < 0 && errno == EINTR);
	if (n <= 0) return -1;
	r->e += n;
	return 0;
}
static char *rd_line(reader *r) { /* a line without its CR LF, or NULL at the end */
	for (;;) {
		char *nl = memchr(r->b + r->s, '\n', r->e - r->s);
		if (nl) {
			size_t len = nl - (r->b + r->s);
			char *l = xstrndup(r->b + r->s, len);
			r->s += len + 1;
			if (len && l[len - 1] == '\r') l[len - 1] = 0;
			return l;
		}
		if (rd_more(r)) return NULL;
	}
}
static int rd_take(reader *r, buf *out, size_t n) {
	while (n) {
		if (r->s == r->e && rd_more(r)) return -1;
		size_t k = n < r->e - r->s ? n : r->e - r->s;
		bput(out, r->b + r->s, k);
		r->s += k;
		n -= k;
	}
	return 0;
}

/* the loopback receiver: ffmpeg's HLS output for job <id> arrives as PUT /<id>/<file name> */
static void *rx_conn(void *arg) {
	reader *r = arg;
	for (;;) {
		char *req = rd_line(r), method[16] = "", target[1024] = "", *h = NULL;
		if (!req) break;
		sscanf(req, "%15s %1023s", method, target);
		free(req);
		long long clen = 0;
		int chunked = 0, close_after = 0, bad = 0;
		while ((h = rd_line(r)) && *h) {
			if (!strncasecmp(h, "content-length:", 15)) clen = atoll(h + 15);
			else if (!strncasecmp(h, "transfer-encoding:", 18) && strstr(h + 18, "chunked")) chunked = 1;
			else if (!strncasecmp(h, "connection:", 11) && strstr(h + 11, "close")) close_after = 1;
			free(h);
		}
		if (!h) break;
		free(h);
		buf body = {.map = 1};
		if (chunked) {
			for (;;) {
				char *l = rd_line(r);
				long n = l ? strtol(l, NULL, 16) : -1;
				free(l);
				if (n < 0) { bad = 1; break; }
				if (n == 0) {
					char *t;
					while ((t = rd_line(r)) && *t) free(t);
					bad = !t;
					free(t);
					break;
				}
				if (rd_take(r, &body, n) || !(l = rd_line(r))) { bad = 1; break; }
				free(l);
			}
		} else if (clen > 0 && rd_take(r, &body, clen)) {
			bad = 1;
		}
		if (bad) {
			bfree(&body);
			break;
		}
		int code = 204;
		if (strcmp(method, "DELETE")) {
			char *p = target + (target[0] == '/'), *q = strchr(p, '?'), *sl;
			if (q) *q = 0;
			job *j = NULL;
			if ((sl = strchr(p, '/'))) {
				*sl = 0;
				if (name_ok(sl + 1)) j = job_get(p);
			}
			code = 404;
			if (j) {
				char fh[300];
				int n = snprintf(fh, sizeof fh, "__FILE__ %s %zu\n", sl + 1, body.n);
				code = job_send(j, fh, n, body.p, body.n, 1) ? 410 : 201;
				job_put(j);
			}
		}
		bfree(&body);
		char resp[96];
		int n = snprintf(resp, sizeof resp, "HTTP/1.1 %d %s\r\nContent-Length: 0\r\n\r\n", code,
			code == 201 ? "Created" : code == 204 ? "No Content" : code == 404 ? "Not Found" : "Gone");
		if (write_all(r->fd, resp, n) || close_after) break;
	}
	close(r->fd);
	free(r);
	return NULL;
}

static void spawn_detached(void *(*fn)(void *), void *arg) {
	pthread_t t;
	pthread_attr_t a;
	pthread_attr_init(&a);
	pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&t, &a, fn, arg)) logf_("ffoffload: thread: %s\n", strerror(errno));
	pthread_attr_destroy(&a);
}

static void *rx_loop(void *arg) {
	int ln = (int)(intptr_t)arg;
	for (;;) {
		int fd = accept(ln, NULL, NULL);
		if (fd < 0) continue;
		cloexec(fd);
		reader *r = xrealloc(NULL, sizeof *r);
		r->fd = fd;
		r->s = r->e = 0;
		spawn_detached(rx_conn, r);
	}
	return NULL;
}

/* open and read the input with a time limit: a hung share or a pending privacy prompt blocks open() */
typedef struct { pthread_mutex_t mu; pthread_cond_t cv; int done, ok, refs; char *path; } probe;
static void probe_put(probe *p) {
	pthread_mutex_lock(&p->mu);
	int last = --p->refs == 0;
	pthread_mutex_unlock(&p->mu);
	if (last) {
		pthread_mutex_destroy(&p->mu);
		pthread_cond_destroy(&p->cv);
		free(p->path);
		free(p);
	}
}
static void *probe_run(void *arg) {
	probe *p = arg;
	char c;
	int fd = open(p->path, O_RDONLY | O_CLOEXEC), ok = fd >= 0 && read(fd, &c, 1) == 1;
	if (fd >= 0) close(fd);
	pthread_mutex_lock(&p->mu);
	p->done = 1;
	p->ok = ok;
	pthread_cond_signal(&p->cv);
	pthread_mutex_unlock(&p->mu);
	probe_put(p);
	return NULL;
}
static int readable(const char *path, int secs) {
	probe *p = xrealloc(NULL, sizeof *p);
	pthread_mutex_init(&p->mu, NULL);
	pthread_cond_init(&p->cv, NULL);
	p->done = p->ok = 0;
	p->refs = 2;
	p->path = xstrdup(path);
	spawn_detached(probe_run, p);
	struct timeval tv;
	gettimeofday(&tv, NULL);
	struct timespec until = {tv.tv_sec + secs, tv.tv_usec * 1000};
	pthread_mutex_lock(&p->mu);
	while (!p->done && pthread_cond_timedwait(&p->cv, &p->mu, &until) != ETIMEDOUT) {}
	int ok = p->done && p->ok;
	pthread_mutex_unlock(&p->mu);
	probe_put(p);
	return ok;
}

typedef struct { job *j; pid_t pid; pthread_mutex_t mu; int exited, stopped; } watch;
static void *watch_client(void *arg) { /* the client hangs up on Jellyfin's "q", or the connection is lost */
	watch *w = arg;
	char tmp[256];
	ssize_t n;
	while ((n = read(w->j->fd, tmp, sizeof tmp)) > 0 || (n < 0 && errno == EINTR)) {}
	pthread_mutex_lock(&w->mu);
	if (!w->exited) {
		w->stopped = 1;
		kill(w->pid, SIGKILL);
	}
	pthread_mutex_unlock(&w->mu);
	return NULL;
}

/* why this server can't run the translated command, or NULL: a QSV/VAAPI/OpenCL piece left untranslated, or a file
   it reads (an input, a subtitle file) that doesn't open within 3 s */
/* ffmpeg's av_get_token: the text up to an unquoted, unescaped character of term; '…' is literal, \x is x */
static char *av_token(const char **buf, const char *term) {
	const char *p = *buf + strspn(*buf, " \n\t\r");
	char *ret = xrealloc(NULL, strlen(p) + 1), *out = ret, *end = ret;
	while (*p && !strchr(term, *p)) {
		char c = *p++;
		if (c == '\\' && *p) {
			*out++ = *p++;
			end = out;
		} else if (c == '\'') {
			while (*p && *p != '\'') *out++ = *p++;
			if (*p) p++, end = out;
		} else {
			*out++ = c;
		}
	}
	while (out > end && strchr(" \n\t\r", out[-1])) out--;
	*out = 0;
	*buf = p;
	return ret;
}

/* the files the subtitles/ass filters of a filter graph read, unescaped as ffmpeg does it (graph level, then option
   level): Jellyfin writes a ' in a path as '\\\'' */
static void graph_files(const char *g, vec *files) {
	const char *p = g;
	while (*p) {
		while (*p == '[' || *p == ' ') p = *p == '[' ? (strchr(p, ']') ? strchr(p, ']') + 1 : p + strlen(p)) : p + 1;
		char *name = av_token(&p, "=,;["), *opts = NULL;
		if (*p == '=') p++, opts = av_token(&p, "[],;");
		if (opts && (!strcmp(name, "subtitles") || !strcmp(name, "ass"))) {
			const char *o = opts;
			for (int first = 1; *o; first = 0) {
				char *k = av_token(&o, "=:");
				if (*o == '=') {
					o++;
					char *v = av_token(&o, ":");
					if (!strcmp(k, "f") || !strcmp(k, "filename")) vpush(files, v);
					else free(v);
				} else if (first) {
					vpush(files, k);
					k = NULL;
				}
				free(k);
				if (*o == ':') o++;
			}
		}
		free(name);
		free(opts);
		while (*p == '[') p = strchr(p, ']') ? strchr(p, ']') + 1 : p + strlen(p);
		if (*p) p++;
	}
}

static int is_path_opt(const char *o) {
	return !strcmp(o, "-i") || !strcmp(o, "-y") || !strcmp(o, "-hls_segment_filename") || !strcmp(o, "-hls_fmp4_init_filename");
}
static char *cannot_take(vec *cmd) {
	vec files = {0};
	char *why = NULL;
	for (size_t i = 1; i < cmd->n && !why; i++) {
		const char *a = cmd->v[i];
		if (is_path_opt(cmd->v[i - 1])) {
			if (!strcmp(cmd->v[i - 1], "-i")) vpush(&files, xstrdup(starts(a, "file:") ? a + 5 : a));
			continue;
		}
		const char *fo = cmd->v[i - 1];
		if (!strcmp(fo, "-filter_complex") || !strcmp(fo, "-vf") || !strcmp(fo, "-filter:v") || !strcmp(fo, "-lavfi"))
			graph_files(a, &files);
		buf bare = {0}; /* the argument without its quoted parts (file names) */
		for (const char *c = a; *c; c++) {
			if (*c != '\'') { bput(&bare, c, 1); continue; }
			const char *e = strchr(c + 1, '\'');
			if (!e) break;
			c = e;
		}
		const char *hw[] = {"qsv", "vaapi", "opencl", NULL};
		for (int h = 0; hw[h] && !why; h++)
			if (bare.p && strstr(bare.p, hw[h])) {
				buf w = {0};
				bputs(&w, "cannot translate ");
				bput(&w, a, strlen(a) > 120 ? 120 : strlen(a));
				why = bstr(&w);
			}
		free(bare.p);
	}
	for (size_t i = 0; i < files.n && !why; i++) {
		if (files.v[i][0] == '/' && readable(files.v[i], 3)) continue;
		buf w = {0};
		bputs(&w, "cannot read ");
		bputs(&w, files.v[i]);
		bputs(&w, " within 3 s");
		why = bstr(&w);
	}
	vfree(&files);
	return why;
}

typedef struct { int fd; char ip[64]; } conn;
static void refuse(int fd, const char *ip, const char *why) {
	char ts[32];
	stamp(ts, sizeof ts);
	dprintf(fd, "NO %s\n", why);
	logf_("%s refused %s: %s\n", ts, ip, why);
}

static void *handle(void *arg) {
	conn *c = arg;
	int fd = c->fd;
	char ip[64], ts[32];
	snprintf(ip, sizeof ip, "%s", c->ip);
	free(c);
	struct timeval tv = {5, 0};
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	reader *r = xrealloc(NULL, sizeof *r);
	r->fd = fd;
	r->s = r->e = 0;
	char *head = rd_line(r);
	long n = head && starts(head, "FFOFFLOAD1 ") ? strtol(head + 11, NULL, 10) : -1;
	free(head);
	buf body = {0};
	vec in = {0}, cmd = {0}, tr = {0};
	job *j = NULL;
	if (n <= 0 || n > 1 << 20 || rd_take(r, &body, n)) {
		refuse(fd, ip, "bad request");
		goto out;
	}
	tv.tv_sec = 0;
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	tv.tv_sec = 30; /* a client that stops reading is gone */
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
	in = split_nul(body.p, body.n);

	unsigned char rnd[8];
	int ur = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	if (ur < 0 || read(ur, rnd, 8) != 8)
		for (int i = 0; i < 8; i++) rnd[i] = (unsigned char)(random() ^ time(NULL) ^ getpid());
	if (ur >= 0) close(ur);
	j = calloc(1, sizeof *j);
	for (int i = 0; i < 8; i++) snprintf(j->id + 2 * i, 3, "%02x", rnd[i]);
	j->fd = fd;
	j->refs = 2; /* the list's and this thread's */
	pthread_mutex_init(&j->mu, NULL);
	char put[128];
	snprintf(put, sizeof put, "%s%s/", put_base, j->id);
	tr = translate(&in, put);
	vpush(&cmd, xstrdup(ffmpeg_path));
	vpush(&cmd, xstrdup("-hide_banner"));
	vpush(&cmd, xstrdup("-nostdin"));
	for (size_t i = 0; i < tr.n; i++) vpush(&cmd, xstrdup(tr.v[i]));
	char *why = cannot_take(&cmd);
	if (why) {
		refuse(fd, ip, why);
		free(why);
		pthread_mutex_destroy(&j->mu);
		free(j);
		j = NULL;
		goto out;
	}
	pthread_mutex_lock(&jobs_mu);
	j->next = jobs;
	jobs = j;
	pthread_mutex_unlock(&jobs_mu);
	if (job_send(j, "OK\n", 3, NULL, 0, 0)) goto done;

	double t0 = now();
	stamp(ts, sizeof ts);
	char *qi = quote_all(&in), *qc = quote_all(&cmd);
	logf_("\n=== %s %s job %s\nIN : %s\nRUN: %s\n", ts, ip, j->id, qi, qc);
	free(qi);
	free(qc);

	int pfd[2];
	pid_t pid;
	posix_spawn_file_actions_t fa;
	posix_spawnattr_t at;
	if (pipe(pfd)) {
		job_send(j, "ffmpeg-proxy: pipe failed\n__EXIT__ 1\n", 38, NULL, 0, 0);
		goto done;
	}
	cloexec(pfd[0]);
	cloexec(pfd[1]);
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_adddup2(&fa, pfd[1], 2);
	posix_spawnattr_init(&at);
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
	posix_spawnattr_setflags(&at, POSIX_SPAWN_CLOEXEC_DEFAULT); /* only 0, 1, 2 reach ffmpeg */
#endif
	int se = posix_spawn(&pid, ffmpeg_path, &fa, &at, cmd.v, environ);
	posix_spawn_file_actions_destroy(&fa);
	posix_spawnattr_destroy(&at);
	close(pfd[1]);
	if (se) {
		char m[300];
		int mn = snprintf(m, sizeof m, "ffmpeg-proxy: %s: %s\n__EXIT__ 1\n", ffmpeg_path, strerror(se));
		job_send(j, m, mn, NULL, 0, 0);
		logf_("END spawn failed: %s\n", strerror(se));
		close(pfd[0]);
		goto done;
	}

	watch w = {j, pid, PTHREAD_MUTEX_INITIALIZER, 0, 0};
	pthread_t wt;
	pthread_create(&wt, NULL, watch_client, &w);
	buf tail = {0}, part = {0};
	char chunk[4096];
	int lost = 0;
	ssize_t k;
	while ((k = read(pfd[0], chunk, sizeof chunk)) > 0 || (k < 0 && errno == EINTR)) {
		if (k <= 0) continue;
		bput(&tail, chunk, k);
		if (tail.n > 16000) memmove(tail.p, tail.p + tail.n - 8000, 8000), tail.n = 8000;
		for (ssize_t i = 0; i < k; i++)
			if (chunk[i] == '\r') chunk[i] = '\n';
		bput(&part, chunk, k);
		char *e = memrchr_compat(part.p, '\n', part.n);
		if (!e) continue;
		size_t cut = e - part.p + 1;
		if (job_send(j, part.p, cut, NULL, 0, 0) && !lost) { /* whole lines only, so a file never lands inside a line */
			lost = 1;
			pthread_mutex_lock(&w.mu);
			kill(pid, SIGKILL);
			pthread_mutex_unlock(&w.mu);
		}
		memmove(part.p, part.p + cut, part.n - cut);
		part.n -= cut;
	}
	close(pfd[0]);
	pthread_mutex_lock(&w.mu); /* ffmpeg closed stderr: it is exiting; signal it no more, then reap it */
	w.exited = 1;
	pthread_mutex_unlock(&w.mu);
	if (part.n) {
		bput(&part, "\n", 1);
		job_send(j, part.p, part.n, NULL, 0, 0);
	}
	int status = 0;
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
	int rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
	const char *t = tail.p ? tail.p : "";
	if (strlen(t) > 1500) t += strlen(t) - 1500;
	logf_("END rc=%d %s files=%d %.1fs\n%s\n", rc, w.stopped ? "stopped by the client" : lost ? "client lost" : "",
		j->files, now() - t0, t);
	char ex[32];
	job_send(j, ex, snprintf(ex, sizeof ex, "__EXIT__ %d\n", rc), NULL, 0, 0);
	shutdown(fd, SHUT_RDWR); /* wakes the watcher */
	pthread_join(wt, NULL);
	free(tail.p);
	free(part.p);
done:
	job_remove(j); /* drops the list's reference */
	job_put(j);
	j = NULL;
out:
	close(fd);
	free(r);
	free(body.p);
	vfree(&in);
	vfree(&cmd);
	vfree(&tr);
	return NULL;
}

static int listen_on(const char *addr) {
	struct sockaddr_in sa;
	if (parse_addr(addr, &sa)) {
		fprintf(stderr, "ffoffload: bad address %s\n", addr);
		exit(2);
	}
	int s = socket(AF_INET, SOCK_STREAM, 0), one = 1;
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	if (bind(s, (struct sockaddr *)&sa, sizeof sa) || listen(s, 64)) {
		fprintf(stderr, "ffoffload: listen %s: %s\n", addr, strerror(errno));
		exit(1);
	}
	cloexec(s);
	return s;
}

static int serve(int argc, char **argv) {
	const char *listen_addr = "127.0.0.1:8799", *allow = "";
	int maps = 0;
	for (int i = 0; i + 1 < argc; i += 2) {
		const char *f = argv[i] + (starts(argv[i], "--") ? 2 : 1), *v = argv[i + 1];
		if (!strcmp(f, "ffmpeg")) ffmpeg_path = v;
		else if (!strcmp(f, "listen")) listen_addr = v;
		else if (!strcmp(f, "allow")) allow = v;
		else if (!strcmp(f, "map")) { /* SRC=DST, once per container prefix; the first replaces the default */
			const char *eq = strchr(v, '=');
			if (!eq || maps == MAXMAP) {
				fprintf(stderr, "ffoffload serve: -map wants SRC=DST (at most %d)\n", MAXMAP);
				return 2;
			}
			map_src[maps] = xstrndup(v, eq - v);
			map_dst[maps++] = eq + 1;
			nmap = maps;
		}
		else if (!strcmp(f, "log")) log_path = v;
		else {
			fprintf(stderr, "ffoffload serve: unknown flag %s\n", argv[i]);
			return 2;
		}
	}
	if (!*allow) {
		fprintf(stderr, "ffoffload serve: -allow is required\n");
		return 2;
	}
	signal(SIGPIPE, SIG_IGN);
	int rx = listen_on("127.0.0.1:0");
	struct sockaddr_in sa;
	socklen_t sl = sizeof sa;
	getsockname(rx, (struct sockaddr *)&sa, &sl);
	snprintf(put_base, sizeof put_base, "http://127.0.0.1:%d/", ntohs(sa.sin_port));
	spawn_detached(rx_loop, (void *)(intptr_t)rx);
	int ln = listen_on(listen_addr);
	for (int i = 0; i < nmap; i++) logf_("map %s -> %s\n", map_src[i], map_dst[i]);
	logf_("ffoffload listening on %s, ffmpeg %s\n", listen_addr, ffmpeg_path);
	for (;;) {
		struct sockaddr_in peer;
		socklen_t pl = sizeof peer;
		int fd = accept(ln, (struct sockaddr *)&peer, &pl);
		if (fd < 0) continue;
		cloexec(fd);
		conn *c = xrealloc(NULL, sizeof *c);
		c->fd = fd;
		inet_ntop(AF_INET, &peer.sin_addr, c->ip, sizeof c->ip);
		char list[1024];
		snprintf(list, sizeof list, ",%s,", allow);
		char want[80];
		snprintf(want, sizeof want, ",%s,", c->ip);
		if (!strstr(list, want)) {
			refuse(fd, c->ip, "client not allowed");
			close(fd);
			free(c);
			continue;
		}
		spawn_detached(handle, c);
	}
}

int main(int argc, char **argv) {
	if (argc >= 2 && !strcmp(argv[1], "serve")) return serve(argc - 2, argv + 2);
	if (argc >= 4 && !strcmp(argv[1], "run")) return run(argv[2], argv[3], argc - 4, argv + 4);
	if (argc >= 2 && !strcmp(argv[1], "translate")) {
		buf b = {0};
		char chunk[65536];
		ssize_t n;
		while ((n = read(0, chunk, sizeof chunk)) > 0) bput(&b, chunk, n);
		vec in = split_nul(b.p ? b.p : "", b.n), out = translate(&in, "http://127.0.0.1:0/job/");
		char *q = quote_all(&out);
		puts(q);
		return 0;
	}
	fprintf(stderr, "usage: ffoffload serve -ffmpeg F -listen IP:PORT -allow IP[,IP] -map SRC=DST [-log FILE]\n"
	                "       ffoffload run REAL_FFMPEG IP:PORT ffmpeg-args...\n"
	                "       ffoffload translate < NUL-separated args\n");
	return 2;
}
