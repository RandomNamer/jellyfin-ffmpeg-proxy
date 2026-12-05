# Jellyfin-host side of the Mac offload: accepts the remote ffmpeg's HLS output by HTTP PUT/POST and writes it into
# Jellyfin's transcode folder (temp file, then rename, so Jellyfin never sees a partial segment).
#   python3 putrecv.py /host/path/of/jellyfin/transcodes --listen 0.0.0.0:8798 --allow 192.168.50.99
import argparse, os
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
ap = argparse.ArgumentParser()
ap.add_argument('root'); ap.add_argument('--listen', default='0.0.0.0:8798')
ap.add_argument('--allow', required=True, help='comma-separated IPs allowed to write (the job server)')
o = ap.parse_args(); ROOT = o.root; ALLOW = set(o.allow.split(','))
class H(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    def log_message(self, *a): pass
    def _deny(self):
        if self.client_address[0] in ALLOW: return False
        self.send_response(403); self.send_header('Content-Length', '0'); self.end_headers(); return True
    def _store(self):
        if self._deny(): return
        name = os.path.basename(self.path.split('?')[0]); dst = os.path.join(ROOT, name); tmp = dst + '.part'
        with open(tmp, 'wb') as f:
            if 'chunked' in self.headers.get('Transfer-Encoding', ''):
                while True:
                    n = int(self.rfile.readline().strip() or b'0', 16)
                    if n == 0: self.rfile.readline(); break
                    f.write(self.rfile.read(n)); self.rfile.readline()
            else:
                f.write(self.rfile.read(int(self.headers.get('Content-Length', 0))))
        os.replace(tmp, dst)
        self.send_response(201); self.send_header('Content-Length', '0'); self.end_headers()
    do_PUT = do_POST = _store
    def do_DELETE(self):
        if self._deny(): return
        try: os.remove(os.path.join(ROOT, os.path.basename(self.path)))
        except OSError: pass
        self.send_response(204); self.send_header('Content-Length', '0'); self.end_headers()
host, port = o.listen.rsplit(':', 1)
ThreadingHTTPServer((host, int(port)), H).serve_forever()
