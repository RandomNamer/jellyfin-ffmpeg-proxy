# Job server on the Mac. Receives a Jellyfin 10.9 ffmpeg command (NUL-separated args) from ffmpeg-remote.pl,
# rewrites its QSV/VAAPI pipeline for VideoToolbox, reads the media from the same library mounted here (--map), and
# answers with one stream: ffmpeg's stderr line by line, the HLS files ffmpeg writes ("__FILE__ <name> <size>" and the
# bytes, which the client writes into Jellyfin's transcode folder), and finally "__EXIT__ <code>". ffmpeg sends its
# files by HTTP PUT to a receiver on 127.0.0.1 inside this server: the files travel back in the connection the client
# opened, so nothing here connects out to the LAN (macOS blocks that for a LaunchAgent without a Local Network grant).
# It refuses a job (503) whose input it can't open and read within 3 s (share not mounted or hung, a macOS privacy
# prompt pending), so that the client runs it locally. When the client closes its side of the connection
# (Jellyfin's "q"), ffmpeg is stopped with SIGINT, which finishes the segment being written like "q" does; when the
# connection is lost, ffmpeg is killed.
#
#   python3 macff.py --ffmpeg ~/jellyfin-ffmpeg/ffmpeg --listen 192.168.50.99:8799 --allow 192.168.50.197 \
#       --map /medialibrary/=/Volumes/medialibrary/
#   python3 macff.py translate LOGFILE   # dry run: print the translated command of a Jellyfin transcode log
import argparse, os, re, select, shlex, signal, socket, subprocess, sys, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
HERE = os.path.dirname(os.path.abspath(__file__))
FF = os.path.join(HERE, 'ffmpeg')
PUT = 'http://127.0.0.1:0/job/'  # set per job: the loopback receiver
JOBS = {}
SRC, DST = '/medialibrary/', '/Volumes/medialibrary/'
ALLOW = set()
LOG = os.path.join(HERE, 'macff.log')

def split_top(s, sep):
    out, cur, q, i = [], '', False, 0
    while i < len(s):
        c = s[i]
        if c == '\\' and i + 1 < len(s): cur += s[i:i + 2]; i += 2; continue
        if c == "'": q = not q
        if c == sep and not q: out.append(cur); cur = ''
        else: cur += c
        i += 1
    out.append(cur); return out

def opts(f):
    name, _, o = f.partition('=')
    return name, dict(kv.split('=', 1) for kv in split_top(o, ':') if '=' in kv) if o else {}

def xfilter(f):
    lab = re.match(r'^((?:\[[^\]]+\])*)(.*?)((?:\[[^\]]+\])*)$', f)
    pre, body, post = lab.groups()
    name, o = opts(body)
    if name == 'scale_vaapi':
        o.pop('extra_hw_frames', None); o.setdefault('format', 'nv12') if 'w' not in o else None
        body = 'scale_vt' + ('=' + ':'.join(f'{k}={v}' for k, v in o.items()) if o else '')
    elif name in ('hwmap',) or body in ('format=qsv', 'format=vaapi'):
        body = ''
    elif name == 'tonemap_opencl':
        body = 'tonemap_videotoolbox=' + body.split('=', 1)[1]
    elif name == 'hwupload':
        body = 'hwupload'
    elif name == 'overlay_qsv':
        body = 'overlay_videotoolbox=eof_action=pass:repeatlast=0'
    elif name == 'vpp_qsv':
        o.pop('extra_hw_frames', None); body = 'scale_vt' + ('=' + ':'.join(f'{k}={v}' for k, v in o.items()) if o else '')
    elif name == 'subtitles':
        body = re.sub(r":fontsdir='[^']*'", '', body).replace("f='" + SRC, "f='" + DST)
    if not body:
        return pre + post if (pre or post) else ''
    return pre + body + post

def xgraph(g):
    chains = []
    for ch in split_top(g, ';'):
        fs = [xfilter(f) for f in split_top(ch, ',')]
        # a filter reduced to only labels (e.g. "[main]") is merged into its neighbour
        out = []
        for f in fs:
            if not f: continue
            if re.fullmatch(r'(\[[^\]]+\])+', f) and out:
                out[-1] += f
            else:
                out.append(f)
        chains.append(','.join(out))
    return ';'.join(chains)

DROP2 = {'-init_hw_device', '-filter_hw_device', '-low_power', '-preset', '-look_ahead', '-mbbrc', '-rc_init_occupancy',
         '-async_depth', '-maxrate', '-bufsize', '-level', '-extbrc', '-b_strategy'}
def translate(a, put=None):
    put = put or PUT
    out = ['-init_hw_device', 'videotoolbox=vt', '-filter_hw_device', 'vt']; i = 0
    while i < len(a):
        x = a[i]; y = a[i + 1] if i + 1 < len(a) else None
        if x in DROP2: i += 2; continue
        if x == '-c:v' and y and y.endswith('_qsv'): i += 2; continue
        if x == '-hwaccel': out += ['-hwaccel', 'videotoolbox']; i += 2; continue
        if x == '-hwaccel_output_format': out += ['-hwaccel_output_format', 'videotoolbox_vld']; i += 2; continue
        if x == '-codec:v:0' and y in ('h264_qsv', 'hevc_qsv'):
            out += ['-codec:v:0', y.replace('_qsv', '_videotoolbox'), '-prio_speed', '1', '-allow_sw', '0']; i += 2; continue
        if x == '-codec:a:0' and y == 'libfdk_aac': out += ['-codec:a:0', 'aac_at']; i += 2; continue
        if x in ('-filter_complex', '-vf'): out += [x, xgraph(y)]; i += 2; continue
        if x == '-i': out += ['-i', re.sub(r'^(file:)?' + re.escape(SRC), lambda m: (m.group(1) or '') + DST, y)]; i += 2; continue
        if x == '-hls_segment_filename': out += [x, put + os.path.basename(y)]; i += 2; continue
        if x == '-y' and y and y.endswith('.m3u8'):
            out += ['-method', 'PUT', '-y', put + os.path.basename(y)]; i += 2; continue
        out.append(x); i += 1
    return out

def log(text):
    try:
        if os.path.getsize(LOG) > 20_000_000: os.replace(LOG, LOG + '.1')
    except OSError: pass
    with open(LOG, 'a') as lf: lf.write(text)

def readable(path, timeout=3):
    # open and read the input with a time limit: a hung share or a pending macOS privacy prompt blocks open()
    ok = []
    def t():
        try:
            with open(path, 'rb') as f: f.read(1)
            ok.append(True)
        except OSError: ok.append(False)
    th = threading.Thread(target=t, daemon=True); th.start(); th.join(timeout)
    return bool(ok and ok[0])

def client_gone(sock):
    r, _, _ = select.select([sock], [], [], 0)
    if not r: return False
    try: return sock.recv(1, socket.MSG_PEEK) == b''
    except OSError: return True

class Job:
    def __init__(self, wfile):
        self.wfile, self.lock, self.alive, self.files = wfile, threading.Lock(), True, 0
    def send(self, data):
        with self.lock:
            if not self.alive: raise OSError('client gone')
            try: self.wfile.write(data); self.wfile.flush()
            except OSError: self.alive = False; raise

class Receiver(BaseHTTPRequestHandler):
    # loopback only: ffmpeg's HLS output for job <id> arrives as PUT /<id>/<file name>
    protocol_version = 'HTTP/1.1'
    def log_message(self, *a): pass
    def reply(self, code):
        self.send_response(code); self.send_header('Content-Length', '0'); self.end_headers()
    def do_PUT(self):
        parts = self.path.split('?')[0].strip('/').split('/')
        job = JOBS.get(parts[0]) if len(parts) == 2 else None
        if 'chunked' in self.headers.get('Transfer-Encoding', ''):
            chunks = []
            while True:
                n = int(self.rfile.readline().strip().split(b';')[0] or b'0', 16)
                if n == 0: self.rfile.readline(); break
                chunks.append(self.rfile.read(n)); self.rfile.readline()
            data = b''.join(chunks)
        else:
            data = self.rfile.read(int(self.headers.get('Content-Length', 0)))
        name = os.path.basename(parts[-1]) if parts else ''
        if job is None or not re.fullmatch(r'[\w.-]+', name): return self.reply(404)
        try: job.send(f'__FILE__ {name} {len(data)}\n'.encode() + data); job.files += 1
        except OSError: return self.reply(410)
        self.reply(201)
    do_POST = do_PUT
    def do_DELETE(self): self.reply(204)

class H(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.0'
    def log_message(self, *a): pass
    def refuse(self, code, why):
        b = why.encode()
        self.send_response(code); self.send_header('Content-Length', str(len(b))); self.end_headers(); self.wfile.write(b)
        log(f'\n=== {time.strftime("%Y-%m-%d %H:%M:%S")} {self.client_address[0]} refused {code}: {why}\n')
    def do_POST(self):
        if self.client_address[0] not in ALLOW: return self.refuse(403, 'client not allowed')
        body = self.rfile.read(int(self.headers['Content-Length']))
        a = [x.decode() for x in body.split(b'\0') if x]
        jid = os.urandom(8).hex()
        cmd = [FF, '-hide_banner', '-nostdin'] + translate(a, PUT.replace('/job/', f'/{jid}/'))
        for k, x in enumerate(cmd[:-1]):
            if x == '-i' and re.match(r'^(file:)?/', cmd[k + 1]):
                path = re.sub(r'^file:', '', cmd[k + 1])
                if not readable(path): return self.refuse(503, f'cannot read {path} within 3 s')
        if client_gone(self.connection): return log(f'\n=== {time.strftime("%H:%M:%S")} client left before start\n')
        t0 = time.time()
        log(f'\n=== {time.strftime("%Y-%m-%d %H:%M:%S")} {self.client_address[0]} job {jid}\nIN : {shlex.join(a)}\nRUN: {shlex.join(cmd)}\n')
        self.send_response(200); self.send_header('Content-Type', 'application/octet-stream'); self.end_headers(); self.wfile.flush()
        job = JOBS[jid] = Job(self.wfile)
        p = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        how = []
        def watch():  # the client closes its side on Jellyfin's "q"
            try:
                while self.connection.recv(64): pass
            except OSError: pass
            if p.poll() is None: how.append('q'); p.send_signal(signal.SIGINT)
        threading.Thread(target=watch, daemon=True).start()
        tail = b''; part = b''
        try:
            while True:
                ch = p.stderr.read1(4096)
                if not ch: break
                tail = (tail + ch)[-8000:]
                part += ch.replace(b'\r', b'\n')
                if b'\n' in part:  # whole lines only, so that a file never lands inside a line
                    cut = part.rindex(b'\n') + 1; job.send(part[:cut]); part = part[cut:]
            if part: job.send(part + b'\n')
        except OSError:
            how.append('lost'); p.kill()
        rc = p.wait()
        log(f'END rc={rc} {"/".join(how)} files={job.files} {time.time() - t0:.1f}s\n' + tail.decode(errors='replace')[-1500:] + '\n')
        try: job.send(f'__EXIT__ {rc}\n'.encode())
        except OSError: pass
        job.alive = False; JOBS.pop(jid, None)

if __name__ == '__main__':
    if len(sys.argv) > 1 and sys.argv[1] == 'translate':  # dry run on a logged command
        a = shlex.split(open(sys.argv[2]).read().split('/usr/lib/jellyfin-ffmpeg/ffmpeg ', 1)[1].splitlines()[0])
        print(shlex.join(translate(a))); sys.exit()
    ap = argparse.ArgumentParser()
    ap.add_argument('--ffmpeg', default=FF, help='macOS jellyfin-ffmpeg (portable build)')
    ap.add_argument('--listen', default='127.0.0.1:8799')
    ap.add_argument('--allow', required=True, help='comma-separated client IPs (the Jellyfin host)')
    ap.add_argument('--map', default=SRC + '=' + DST, help='container media prefix=Mac media prefix')
    ap.add_argument('--log', default=LOG, help='job log (rotated at 20 MB)')
    o = ap.parse_args()
    FF, ALLOW = o.ffmpeg, set(o.allow.split(','))
    SRC, DST = o.map.split('=', 1); LOG = o.log
    rx = ThreadingHTTPServer(('127.0.0.1', 0), Receiver); rx.daemon_threads = True
    PUT = f'http://127.0.0.1:{rx.server_address[1]}/job/'
    threading.Thread(target=rx.serve_forever, daemon=True).start()
    host, port = o.listen.rsplit(':', 1)
    srv = ThreadingHTTPServer((host, int(port)), H); srv.daemon_threads = True
    srv.serve_forever()
