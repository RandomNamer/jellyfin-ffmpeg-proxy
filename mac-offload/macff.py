# Job server on the Mac. Receives a Jellyfin 10.9 ffmpeg command (NUL-separated args) from ffmpeg-remote.pl,
# rewrites its QSV/VAAPI pipeline for VideoToolbox, reads the media from the same library mounted here (--map), sends
# the HLS output back to putrecv.py by HTTP PUT, and streams ffmpeg's stderr back as the response body, ending with
# "__EXIT__ <code>". A dropped connection stops ffmpeg.
#
#   python3 macff.py --ffmpeg ~/jellyfin-ffmpeg/ffmpeg --listen 192.168.50.99:8799 --allow 192.168.50.197 \
#       --put http://192.168.50.197:8798/ --map /medialibrary/=/Volumes/medialibrary/
#   python3 macff.py translate LOGFILE   # dry run: print the translated command of a Jellyfin transcode log
import argparse, os, re, shlex, signal, subprocess, sys, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
HERE = os.path.dirname(os.path.abspath(__file__))
FF = os.path.join(HERE, 'ffmpeg')
PUT = 'http://127.0.0.1:8798/'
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
def translate(a):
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
        if x == '-hls_segment_filename': out += [x, PUT + os.path.basename(y)]; i += 2; continue
        if x == '-y' and y and y.endswith('.m3u8'):
            out += ['-method', 'PUT', '-y', PUT + os.path.basename(y)]; i += 2; continue
        out.append(x); i += 1
    return out

class H(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.0'
    def log_message(self, *a): pass
    def do_POST(self):
        if self.client_address[0] not in ALLOW:
            self.send_response(403); self.end_headers(); return
        body = self.rfile.read(int(self.headers['Content-Length']))
        a = [x.decode() for x in body.split(b'\0') if x]
        cmd = [FF, '-hide_banner', '-nostdin'] + translate(a)
        t0 = time.time()
        with open(LOG, 'a') as lf:
            lf.write(f'\n=== {time.strftime("%H:%M:%S")} {self.client_address[0]}\nIN : {shlex.join(a)}\nRUN: {shlex.join(cmd)}\n')
        p = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        self.send_response(200); self.send_header('Content-Type', 'text/plain'); self.end_headers()
        buf = b''; alive = True
        try:
            while True:
                ch = p.stderr.read1(4096) if hasattr(p.stderr, 'read1') else p.stderr.read(4096)
                if not ch: break
                buf += ch
                self.wfile.write(ch.replace(b'\r', b'\n')); self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            alive = False
            p.send_signal(signal.SIGINT)
            try: p.wait(5)
            except subprocess.TimeoutExpired: p.kill()
        rc = p.wait()
        with open(LOG, 'a') as lf:
            lf.write(f'END rc={rc} {"client-gone" if not alive else ""} {time.time() - t0:.1f}s\n' + buf.decode(errors='replace')[-1500:] + '\n')
        if alive:
            try: self.wfile.write(f'\n__EXIT__ {rc}\n'.encode()); self.wfile.flush()
            except OSError: pass

if __name__ == '__main__':
    if len(sys.argv) > 1 and sys.argv[1] == 'translate':  # dry run on a logged command
        a = shlex.split(open(sys.argv[2]).read().split('/usr/lib/jellyfin-ffmpeg/ffmpeg ', 1)[1].splitlines()[0])
        print(shlex.join(translate(a))); sys.exit()
    ap = argparse.ArgumentParser()
    ap.add_argument('--ffmpeg', default=FF, help='macOS jellyfin-ffmpeg (portable build)')
    ap.add_argument('--listen', default='127.0.0.1:8799')
    ap.add_argument('--allow', required=True, help='comma-separated client IPs (the Jellyfin host)')
    ap.add_argument('--put', default=PUT, help='putrecv.py base URL on the Jellyfin host')
    ap.add_argument('--map', default=SRC + '=' + DST, help='container media prefix=Mac media prefix')
    o = ap.parse_args()
    FF, PUT, ALLOW = o.ffmpeg, o.put.rstrip('/') + '/', set(o.allow.split(','))
    SRC, DST = o.map.split('=', 1)
    host, port = o.listen.rsplit(':', 1)
    ThreadingHTTPServer((host, int(port)), H).serve_forever()
