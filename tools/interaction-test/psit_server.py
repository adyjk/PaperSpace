import json, os, sys, urllib.parse, threading
from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler

ROOT = r"D:\ps_spike"
LOG = os.path.join(ROOT, "interaction_events.jsonl")
lock = threading.Lock()

class H(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass
    def _send(self, code, body=b"", ctype="text/plain; charset=utf-8"):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        if body:
            self.wfile.write(body)
    def do_GET(self):
        p = urllib.parse.urlparse(self.path)
        if p.path in ("/", "/page"):
            with open(os.path.join(ROOT, "ps_interaction_test.html"), "rb") as f:
                self._send(200, f.read(), "text/html; charset=utf-8")
        elif p.path == "/ev":
            qs = urllib.parse.parse_qs(p.query)
            raw = qs.get("d", ["{}"])[0]
            try:
                obj = json.loads(raw)
            except Exception:
                obj = {"t": "raw", "raw": raw}
            import time
            obj["_wall"] = time.time()
            with lock:
                with open(LOG, "a", encoding="utf-8") as f:
                    f.write(json.dumps(obj, ensure_ascii=False) + "\n")
            self._send(204)
        else:
            self._send(404)

if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8765
    open(LOG, "w", encoding="utf-8").close()
    srv = ThreadingHTTPServer(("127.0.0.1", port), H)
    print("PSIT server on", port, flush=True)
    srv.serve_forever()