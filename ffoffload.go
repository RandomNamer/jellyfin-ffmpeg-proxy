// ffoffload runs Jellyfin's HLS transcodes on another machine: a Mac, with VideoToolbox. One file, two ends.
//
//	ffoffload serve -ffmpeg FFMPEG -listen HOST:PORT -allow IP[,IP] -map SRC=DST [-log FILE]
//	ffoffload run REAL_FFMPEG HOST:PORT ffmpeg-args...
//	ffoffload translate < args          (dry run: NUL-separated Jellyfin args in, the Mac's command out)
//
// run stands in for ffmpeg inside the Jellyfin container (the proxy script execs it for HLS jobs when ffproxy.conf
// sets REMOTE). It sends the job's arguments to serve and plays back what comes back, so that Jellyfin sees an
// ordinary ffmpeg: ffmpeg's stderr on stderr, and the HLS files written into the playlist's folder, each as
// NAME.part renamed when complete. If the server can't be reached within 2 s or doesn't take the job within 6 s, the
// real ffmpeg runs here instead. Jellyfin stops ffmpeg by writing "q" and kills it 5 s later: on "q" run closes its
// sending side, and serve stops its ffmpeg with SIGINT, which, like "q", finishes the segment being written.
//
// serve (on the Mac) rewrites the QSV/VAAPI pipeline for VideoToolbox, reads the media from the same library mounted
// here (-map), and runs ffmpeg with its HLS output going by HTTP PUT to a receiver on 127.0.0.1 inside this process;
// the files go back in the connection the client opened, so nothing here connects out. It refuses a job whose input
// it can't open and read within 3 s (share not mounted or hung, a privacy prompt pending): the client then runs it.
//
// Protocol, one TCP connection per job. Client: "FFOFFLOAD1 <n>\n" and n bytes, the arguments NUL-separated.
// Server: "OK\n" or "NO <reason>\n"; after OK a stream of ffmpeg's stderr lines, "__FILE__ <name> <size>\n" followed
// by the file's bytes, and finally "__EXIT__ <code>\n".
package main

import (
	"bufio"
	"crypto/rand"
	"encoding/hex"
	"errors"
	"flag"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"os/exec"
	"os/signal"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"
)

var fileName = regexp.MustCompile(`^[\w.-]+$`)

func main() {
	if len(os.Args) < 2 {
		fmt.Fprintln(os.Stderr, "usage: ffoffload serve|run|translate …")
		os.Exit(2)
	}
	switch os.Args[1] {
	case "serve":
		serve(os.Args[2:])
	case "run":
		if len(os.Args) < 4 {
			fmt.Fprintln(os.Stderr, "usage: ffoffload run REAL_FFMPEG HOST:PORT ffmpeg-args...")
			os.Exit(2)
		}
		run(os.Args[2], os.Args[3], os.Args[4:])
	case "translate":
		in, _ := io.ReadAll(os.Stdin)
		fmt.Println(quoteAll(translate(splitNUL(in), "http://127.0.0.1:0/job/")))
	default:
		fmt.Fprintln(os.Stderr, "usage: ffoffload serve|run|translate …")
		os.Exit(2)
	}
}

// ---- client: in place of ffmpeg ----

func run(real, remote string, args []string) {
	local := func(why string) {
		fmt.Fprintf(os.Stderr, "ffmpeg-proxy: %s, running locally\n", why)
		err := syscall.Exec(real, append([]string{real}, args...), os.Environ())
		fmt.Fprintf(os.Stderr, "ffmpeg-proxy: exec %s: %v\n", real, err)
		os.Exit(1)
	}
	// the folder the files go to: the playlist's (the last argument), else the segments'
	dir := ""
	if n := len(args); n > 0 && strings.HasSuffix(args[n-1], ".m3u8") {
		dir = filepath.Dir(args[n-1])
	}
	for i := 0; dir == "" && i+1 < len(args); i++ {
		if args[i] == "-hls_segment_filename" {
			dir = filepath.Dir(args[i+1])
		}
	}
	if st, err := os.Stat(dir); dir == "" || err != nil || !st.IsDir() {
		local("no output folder found")
	}

	c, err := net.DialTimeout("tcp", remote, 2*time.Second)
	if err != nil {
		local(fmt.Sprintf("job server %s unreachable (%v)", remote, err))
	}
	body := strings.Join(args, "\x00")
	c.SetDeadline(time.Now().Add(6 * time.Second))
	if _, err := io.WriteString(c, fmt.Sprintf("FFOFFLOAD1 %d\n%s", len(body), body)); err != nil {
		c.Close()
		local(fmt.Sprintf("job server %s unreachable (%v)", remote, err))
	}
	br := bufio.NewReaderSize(c, 1<<16)
	reply, err := br.ReadString('\n')
	if err != nil {
		c.Close()
		local(fmt.Sprintf("job server %s didn't take the job within 6 s (%v)", remote, err))
	}
	if reply != "OK\n" {
		c.Close()
		local(fmt.Sprintf("job server %s refused the job (%s)", remote, strings.TrimSpace(strings.TrimPrefix(reply, "NO "))))
	}
	c.SetDeadline(time.Time{})

	var mu sync.Mutex
	stopped, cutOff := false, false
	sig := make(chan os.Signal, 1)
	signal.Notify(sig, syscall.SIGTERM, syscall.SIGINT)
	go func() { <-sig; c.Close(); os.Exit(255) }()
	go func() { // Jellyfin's "q"
		b := make([]byte, 64)
		for {
			n, err := os.Stdin.Read(b)
			if n > 0 && strings.ContainsRune(string(b[:n]), 'q') {
				mu.Lock()
				stopped = true
				mu.Unlock()
				c.(*net.TCPConn).CloseWrite()
				time.AfterFunc(5*time.Second, func() { mu.Lock(); cutOff = true; mu.Unlock(); c.Close() })
				return
			}
			if err != nil {
				return
			}
		}
	}()

	rc := 1
	for {
		line, err := br.ReadString('\n')
		if err != nil {
			os.Stderr.WriteString(line)
			break
		}
		if f := strings.Fields(line); len(f) == 3 && f[0] == "__FILE__" && fileName.MatchString(f[1]) {
			size, _ := strconv.ParseInt(f[2], 10, 64)
			path := filepath.Join(dir, f[1])
			out, err := os.Create(path + ".part")
			if err != nil {
				fmt.Fprintf(os.Stderr, "ffmpeg-proxy: %v\n", err)
				c.Close()
				os.Exit(1)
			}
			_, err = io.CopyN(out, br, size)
			out.Close()
			if err != nil { // cut off mid-file: drop the partial file
				os.Remove(path + ".part")
				break
			}
			os.Rename(path+".part", path)
		} else if len(f) == 2 && f[0] == "__EXIT__" {
			rc, _ = strconv.Atoi(f[1])
		} else {
			os.Stderr.WriteString(line)
		}
	}
	c.Close()
	mu.Lock()
	defer mu.Unlock()
	switch {
	case cutOff:
		os.Exit(255)
	case stopped && rc == 255: // the remote ffmpeg got SIGINT; a local ffmpeg stopped by "q" exits 0
		os.Exit(0)
	case rc < 0:
		os.Exit(255)
	}
	os.Exit(rc)
}

// ---- server: on the Mac ----

var (
	ffmpegPath string
	srcPrefix  = "/medialibrary/"
	dstPrefix  = "/Volumes/medialibrary/"
	putBase    string // the loopback receiver, "http://127.0.0.1:<port>/"
	jobs       sync.Map
	logPath    string
	logMu      sync.Mutex
)

type job struct {
	mu    sync.Mutex
	c     net.Conn
	dead  bool
	files int
}

var errGone = errors.New("client gone")

func (j *job) send(b []byte, file bool) error {
	j.mu.Lock()
	defer j.mu.Unlock()
	if j.dead {
		return errGone
	}
	j.c.SetWriteDeadline(time.Now().Add(30 * time.Second))
	if _, err := j.c.Write(b); err != nil {
		j.dead = true
		return err
	}
	if file {
		j.files++
	}
	return nil
}

func serve(argv []string) {
	fs := flag.NewFlagSet("serve", flag.ExitOnError)
	ff := fs.String("ffmpeg", "jellyfin-ffmpeg/ffmpeg", "macOS jellyfin-ffmpeg (portable build)")
	listen := fs.String("listen", "127.0.0.1:8799", "address to listen on")
	allowList := fs.String("allow", "", "comma-separated client IPs (the Jellyfin host)")
	mapping := fs.String("map", srcPrefix+"="+dstPrefix, "container media prefix=Mac media prefix")
	lp := fs.String("log", "", "job log, rotated at 20 MB (default: stderr)")
	fs.Parse(argv)
	allow := map[string]bool{}
	for _, ip := range strings.Split(*allowList, ",") {
		if ip != "" {
			allow[ip] = true
		}
	}
	if len(allow) == 0 {
		fmt.Fprintln(os.Stderr, "ffoffload serve: -allow is required")
		os.Exit(2)
	}
	ffmpegPath, logPath = *ff, *lp
	var ok bool
	if srcPrefix, dstPrefix, ok = strings.Cut(*mapping, "="); !ok {
		fmt.Fprintln(os.Stderr, "ffoffload serve: -map wants SRC=DST")
		os.Exit(2)
	}

	rx, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	putBase = fmt.Sprintf("http://%s/", rx.Addr())
	go http.Serve(rx, http.HandlerFunc(receive))

	ln, err := net.Listen("tcp", *listen)
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	logf("ffoffload listening on %s, ffmpeg %s, %s -> %s\n", *listen, ffmpegPath, srcPrefix, dstPrefix)
	for {
		c, err := ln.Accept()
		if err != nil {
			continue
		}
		ip := c.RemoteAddr().(*net.TCPAddr).IP.String()
		if !allow[ip] {
			io.WriteString(c, "NO client not allowed\n")
			c.Close()
			logf("%s refused %s: not allowed\n", stamp(), ip)
			continue
		}
		go handle(c, ip)
	}
}

// receive takes ffmpeg's HLS output for job <id> as PUT /<id>/<file name> and passes it to the job's client.
func receive(w http.ResponseWriter, r *http.Request) {
	if r.Method == http.MethodDelete {
		w.WriteHeader(http.StatusNoContent)
		return
	}
	id, name, _ := strings.Cut(strings.Trim(r.URL.Path, "/"), "/")
	v, ok := jobs.Load(id)
	if !ok || !fileName.MatchString(name) {
		http.NotFound(w, r)
		return
	}
	data, err := io.ReadAll(r.Body)
	if err != nil {
		w.WriteHeader(http.StatusBadRequest)
		return
	}
	if v.(*job).send(append([]byte(fmt.Sprintf("__FILE__ %s %d\n", name, len(data))), data...), true) != nil {
		w.WriteHeader(http.StatusGone)
		return
	}
	w.WriteHeader(http.StatusCreated)
}

func handle(c net.Conn, ip string) {
	defer c.Close()
	refuse := func(why string) {
		io.WriteString(c, "NO "+why+"\n")
		logf("%s refused %s: %s\n", stamp(), ip, why)
	}
	c.SetReadDeadline(time.Now().Add(5 * time.Second))
	br := bufio.NewReader(c)
	head, err := br.ReadString('\n')
	n, err2 := strconv.Atoi(strings.TrimPrefix(strings.TrimSpace(head), "FFOFFLOAD1 "))
	if err != nil || err2 != nil || !strings.HasPrefix(head, "FFOFFLOAD1 ") || n <= 0 || n > 1<<20 {
		refuse("bad request")
		return
	}
	body := make([]byte, n)
	if _, err := io.ReadFull(br, body); err != nil {
		refuse("bad request")
		return
	}
	c.SetReadDeadline(time.Time{})
	in := splitNUL(body)
	b := make([]byte, 8)
	rand.Read(b)
	id := hex.EncodeToString(b)
	cmd := append([]string{"-hide_banner", "-nostdin"}, translate(in, putBase+id+"/")...)
	for k := 0; k+1 < len(cmd); k++ {
		if cmd[k] == "-i" && strings.HasPrefix(strings.TrimPrefix(cmd[k+1], "file:"), "/") {
			if p := strings.TrimPrefix(cmd[k+1], "file:"); !readable(p, 3*time.Second) {
				refuse("cannot read " + p + " within 3 s")
				return
			}
		}
	}
	j := &job{c: c}
	jobs.Store(id, j)
	defer jobs.Delete(id)
	if j.send([]byte("OK\n"), false) != nil {
		return
	}
	t0 := time.Now()
	logf("\n=== %s %s job %s\nIN : %s\nRUN: %s %s\n", stamp(), ip, id, quoteAll(in), ffmpegPath, quoteAll(cmd))

	p := exec.Command(ffmpegPath, cmd...)
	stderr, _ := p.StderrPipe()
	if err := p.Start(); err != nil {
		j.send([]byte(fmt.Sprintf("ffmpeg-proxy: %v\n__EXIT__ 1\n", err)), false)
		logf("END start failed: %v\n", err)
		return
	}
	var how sync.Map
	done := make(chan struct{})
	go func() { // the client closes its side on Jellyfin's "q", or the connection is lost
		io.Copy(io.Discard, br)
		select {
		case <-done:
		default:
			how.Store("q", true)
			p.Process.Signal(os.Interrupt)
			time.AfterFunc(8*time.Second, func() { p.Process.Kill() })
		}
	}()
	tail := make([]byte, 0, 8192)
	var part []byte
	buf := make([]byte, 4096)
	for {
		n, err := stderr.Read(buf)
		if n > 0 {
			ch := buf[:n]
			if tail = append(tail, ch...); len(tail) > 8000 {
				tail = tail[len(tail)-8000:]
			}
			part = append(part, []byte(strings.ReplaceAll(string(ch), "\r", "\n"))...)
			// whole lines only, so that a file never lands inside a line
			if cut := strings.LastIndexByte(string(part), '\n') + 1; cut > 0 {
				if j.send(part[:cut], false) != nil {
					how.Store("lost", true)
					p.Process.Kill()
				}
				part = append([]byte(nil), part[cut:]...)
			}
		}
		if err != nil {
			break
		}
	}
	if len(part) > 0 {
		j.send(append(part, '\n'), false)
	}
	p.Wait()
	close(done)
	rc := p.ProcessState.ExitCode()
	var hows []string
	how.Range(func(k, _ any) bool { hows = append(hows, k.(string)); return true })
	t := string(tail)
	if len(t) > 1500 {
		t = t[len(t)-1500:]
	}
	logf("END rc=%d %s files=%d %.1fs\n%s\n", rc, strings.Join(hows, "/"), j.files, time.Since(t0).Seconds(), t)
	j.send([]byte(fmt.Sprintf("__EXIT__ %d\n", rc)), false)
}

// readable opens and reads the input with a time limit: a hung share or a pending privacy prompt blocks open().
func readable(path string, limit time.Duration) bool {
	ok := make(chan bool, 1)
	go func() {
		f, err := os.Open(path)
		if err != nil {
			ok <- false
			return
		}
		defer f.Close()
		_, err = f.Read(make([]byte, 1))
		ok <- err == nil
	}()
	select {
	case r := <-ok:
		return r
	case <-time.After(limit):
		return false
	}
}

func stamp() string { return time.Now().Format("2006-01-02 15:04:05") }

func logf(format string, a ...any) {
	logMu.Lock()
	defer logMu.Unlock()
	if logPath == "" {
		fmt.Fprintf(os.Stderr, format, a...)
		return
	}
	if st, err := os.Stat(logPath); err == nil && st.Size() > 20<<20 {
		os.Rename(logPath, logPath+".1")
	}
	if f, err := os.OpenFile(logPath, os.O_APPEND|os.O_CREATE|os.O_WRONLY, 0o644); err == nil {
		fmt.Fprintf(f, format, a...)
		f.Close()
	}
}

// ---- translation of Jellyfin 10.9's QSV/VAAPI command for VideoToolbox ----

// splitTop splits s at sep outside single quotes; a backslash escapes the next character.
func splitTop(s string, sep byte) []string {
	var out []string
	cur, q := []byte{}, false
	for i := 0; i < len(s); i++ {
		c := s[i]
		if c == '\\' && i+1 < len(s) {
			cur = append(cur, c, s[i+1])
			i++
			continue
		}
		if c == '\'' {
			q = !q
		}
		if c == sep && !q {
			out = append(out, string(cur))
			cur = []byte{}
		} else {
			cur = append(cur, c)
		}
	}
	return append(out, string(cur))
}

type kv struct{ k, v string }

// opts splits "name=k=v:k=v" into the name and its key=value options, in order (positional options are dropped).
func opts(f string) (string, []kv) {
	name, o, _ := strings.Cut(f, "=")
	var out []kv
	if o == "" {
		return name, out
	}
	for _, s := range splitTop(o, ':') {
		if k, v, ok := strings.Cut(s, "="); ok {
			out = append(out, kv{k, v})
		}
	}
	return name, out
}

func without(o []kv, key string) []kv {
	var out []kv
	for _, x := range o {
		if x.k != key {
			out = append(out, x)
		}
	}
	return out
}

func has(o []kv, key string) bool {
	for _, x := range o {
		if x.k == key {
			return true
		}
	}
	return false
}

func scaleVT(o []kv) string {
	if len(o) == 0 {
		return "scale_vt"
	}
	s := make([]string, len(o))
	for i, x := range o {
		s[i] = x.k + "=" + x.v
	}
	return "scale_vt=" + strings.Join(s, ":")
}

var (
	labelled   = regexp.MustCompile(`^((?:\[[^\]]+\])*)(.*?)((?:\[[^\]]+\])*)$`)
	labelsOnly = regexp.MustCompile(`^(\[[^\]]+\])+$`)
	fontsdir   = regexp.MustCompile(`:fontsdir='[^']*'`)
)

func xfilter(f string) string {
	m := labelled.FindStringSubmatch(f)
	pre, body, post := m[1], m[2], m[3]
	name, o := opts(body)
	switch {
	case name == "scale_vaapi":
		o = without(o, "extra_hw_frames")
		if !has(o, "w") && !has(o, "format") {
			o = append(o, kv{"format", "nv12"})
		}
		body = scaleVT(o)
	case name == "hwmap" || body == "format=qsv" || body == "format=vaapi":
		body = ""
	case name == "tonemap_opencl":
		_, rest, _ := strings.Cut(body, "=")
		body = "tonemap_videotoolbox=" + rest
	case name == "hwupload":
		body = "hwupload"
	case name == "overlay_qsv":
		body = "overlay_videotoolbox=eof_action=pass:repeatlast=0"
	case name == "vpp_qsv":
		body = scaleVT(without(o, "extra_hw_frames"))
	case name == "subtitles":
		body = strings.ReplaceAll(fontsdir.ReplaceAllString(body, ""), "f='"+srcPrefix, "f='"+dstPrefix)
	}
	if body == "" {
		return pre + post
	}
	return pre + body + post
}

func xgraph(g string) string {
	var chains []string
	for _, ch := range splitTop(g, ';') {
		var out []string
		for _, f := range splitTop(ch, ',') {
			f = xfilter(f)
			switch {
			case f == "":
			case labelsOnly.MatchString(f) && len(out) > 0: // a filter reduced to labels joins its neighbour
				out[len(out)-1] += f
			default:
				out = append(out, f)
			}
		}
		chains = append(chains, strings.Join(out, ","))
	}
	return strings.Join(chains, ";")
}

var drop2 = map[string]bool{"-init_hw_device": true, "-filter_hw_device": true, "-low_power": true, "-preset": true,
	"-look_ahead": true, "-mbbrc": true, "-rc_init_occupancy": true, "-async_depth": true, "-maxrate": true,
	"-bufsize": true, "-level": true, "-extbrc": true, "-b_strategy": true}

func translate(a []string, put string) []string {
	out := []string{"-init_hw_device", "videotoolbox=vt", "-filter_hw_device", "vt"}
	for i := 0; i < len(a); i++ {
		x, y, hasY := a[i], "", i+1 < len(a)
		if hasY {
			y = a[i+1]
		}
		switch {
		case drop2[x]:
			i++
		case x == "-c:v" && hasY && strings.HasSuffix(y, "_qsv"):
			i++
		case x == "-hwaccel":
			out = append(out, "-hwaccel", "videotoolbox")
			i++
		case x == "-hwaccel_output_format":
			out = append(out, "-hwaccel_output_format", "videotoolbox_vld")
			i++
		case x == "-codec:v:0" && (y == "h264_qsv" || y == "hevc_qsv"):
			out = append(out, "-codec:v:0", strings.TrimSuffix(y, "_qsv")+"_videotoolbox", "-prio_speed", "1", "-allow_sw", "0")
			i++
		case x == "-codec:a:0" && y == "libfdk_aac":
			out = append(out, "-codec:a:0", "aac_at")
			i++
		case (x == "-filter_complex" || x == "-vf") && hasY:
			out = append(out, x, xgraph(y))
			i++
		case x == "-i" && hasY:
			p, scheme := y, ""
			if strings.HasPrefix(p, "file:") {
				p, scheme = p[5:], "file:"
			}
			if strings.HasPrefix(p, srcPrefix) {
				y = scheme + dstPrefix + p[len(srcPrefix):]
			}
			out = append(out, "-i", y)
			i++
		case x == "-hls_segment_filename" && hasY:
			out = append(out, x, put+filepath.Base(y))
			i++
		case x == "-y" && strings.HasSuffix(y, ".m3u8"):
			out = append(out, "-method", "PUT", "-y", put+filepath.Base(y))
			i++
		default:
			out = append(out, x)
		}
	}
	return out
}

func splitNUL(b []byte) []string {
	var out []string
	for _, s := range strings.Split(string(b), "\x00") {
		if s != "" {
			out = append(out, s)
		}
	}
	return out
}

var plain = regexp.MustCompile(`^[\w@%+=:,./-]+$`)

func quoteAll(a []string) string {
	q := make([]string, len(a))
	for i, s := range a {
		if plain.MatchString(s) {
			q[i] = s
		} else {
			q[i] = "'" + strings.ReplaceAll(s, "'", `'"'"'`) + "'"
		}
	}
	return strings.Join(q, " ")
}
