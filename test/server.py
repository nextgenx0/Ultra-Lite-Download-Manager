# Test HTTP server for litedl-test.exe. Paths pick a behaviour; /stats returns peak concurrent requests.
import http.server, os, time, random, re, sys, threading
DATA = random.Random(1).randbytes(20 * 1024 * 1024 + 12345)
lock = threading.Lock(); cur = peak = 0
bucket = [5.0, time.time()]   # /ratelimit.bin: burst of 5 requests, then one every 10 s (like nginx limit_req)
def take_token():
    with lock:
        now = time.time(); bucket[0] = min(5.0, bucket[0] + (now - bucket[1]) / 10); bucket[1] = now
        if bucket[0] < 1: return False
        bucket[0] -= 1; return True
class H(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, *a): pass
    def do_GET(self):
        global cur, peak
        with lock: cur += 1; peak = max(peak, cur); now = cur
        try: self.serve(now)
        except (BrokenPipeError, ConnectionResetError): pass
        finally:
            with lock: cur -= 1
    def send(self, code, body, headers=()):
        self.send_response(code)
        for k, v in headers: self.send_header(k, v)
        self.send_header("Content-Length", str(len(body))); self.end_headers(); self.wfile.write(body)
    def serve(self, now):
        global peak
        p = self.path
        if p == "/stats": return self.send(200, str(peak).encode())
        if p == "/reset": peak = 0; return self.send(200, b"ok")
        if p == "/redir": return self.send(302, b"", [("Location", "/file.bin")])
        if p == "/404": return self.send(404, b"nope")
        if p == "/limited.bin" and now > 4: return self.send(503, b"busy")
        if p == "/ratelimit.bin" and not take_token(): return self.send(429, b"slow down")
        if p == "/busy.bin" and now > 1: return self.send(429, b"too many")   # slow, one at a time
        if p == "/chunked.bin":   # no length, body ends when the connection closes
            self.send_response(200); self.send_header("Connection", "close"); self.end_headers()
            self.wfile.write(DATA); self.close_connection = True; return
        extra = [("Content-Disposition", "attachment; filename*=UTF-8''r%C3%A9sum%C3%A9.pdf")] if p.startswith("/cd") else []
        m = re.match(r"bytes=(\d+)-(\d*)", self.headers.get("Range", ""))
        if p == "/norange.bin" or not m: return self.send(200, DATA, extra)
        a = int(m[1]); b = int(m[2]) if m[2] else len(DATA) - 1; b = min(b, len(DATA) - 1)
        body = memoryview(DATA)[a:b + 1]   # no copy: open-ended ranges would copy the whole tail per request
        self.send_response(206); self.send_header("Content-Range", f"bytes {a}-{b}/{len(DATA)}")
        self.send_header("Content-Length", str(len(body)))
        for k, v in extra: self.send_header(k, v)
        self.end_headers()
        if p == "/flaky.bin" and len(body) > 100000 and random.random() < 0.5:
            self.wfile.write(body[: len(body) // 3]); self.close_connection = True; return   # drop mid-part
        if p in ("/slow.bin", "/busy.bin", "/ratelimit.bin"):   # ~0.6 MB/s per connection, so parts overlap and concurrency is visible
            for i in range(0, len(body), 65536): self.wfile.write(body[i:i + 65536]); time.sleep(0.1)
            return
        self.wfile.write(body)
if __name__ == "__main__":
    open(sys.argv[2], "wb").write(DATA)
    http.server.ThreadingHTTPServer.request_queue_size = 128   # default 5 delays bursts of new connections
    http.server.ThreadingHTTPServer(("127.0.0.1", int(sys.argv[1])), H).serve_forever()
