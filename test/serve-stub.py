# New file (no macuda origin).
import http.server
import json
import os
import signal
import sys
import time

out = os.environ["STUB_DIR"]
mode = os.environ.get("STUB_MODE", "ok")
args = sys.argv[1:]
with open(os.path.join(out, "args"), "w") as f:
    f.write("\n".join(args) + "\n")
with open(os.path.join(out, "env"), "w") as f:
    for k in sorted(os.environ):
        f.write("%s=%s\n" % (k, os.environ[k]))
with open(os.path.join(out, "pid"), "w") as f:
    f.write("%d\n" % os.getpid())


def opt(name, default):
    return args[args.index(name) + 1] if name in args else default


def on_term(sig, frame):
    with open(os.path.join(out, "terms"), "a") as f:
        f.write("TERM\n")
    if mode != "ignore-term":
        os._exit(0)


signal.signal(signal.SIGTERM, on_term)
if mode == "die":
    sys.exit(3)
if mode == "swap":
    time.sleep(1)
    with open(os.path.join(os.environ["ICUDA_LOG_DIR"], "llama-server.pid"), "w") as f:
        f.write("pid=%s\n" % os.environ["STUB_OTHER_PID"])
    sys.exit(3)


class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def reply(self, code, body):
        b = json.dumps(body).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(b)))
        self.end_headers()
        self.wfile.write(b)

    def do_GET(self):
        if self.path == "/health":
            if mode == "slow":
                self.reply(503, {"error": {"code": 503, "message": "Loading model"}})
            else:
                self.reply(200, {"status": "ok"})
        elif self.path == "/slots" and mode == "no-slots":
            self.reply(501, {"error": {"message": "This server does not support slots endpoint."}})
        elif self.path == "/slots":
            self.reply(200, [{"id": 0, "is_processing": mode == "busy"}])
        else:
            self.reply(404, {})

    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        req = json.loads(self.rfile.read(n))
        with open(os.path.join(out, "request"), "w") as f:
            json.dump(req, f)
        if mode == "bad-chat":
            self.reply(500, {"error": {"message": "stub failure"}})
            return
        self.reply(200, {"choices": [{"message": {"role": "assistant", "content": "Paris."}}],
                         "timings": {"predicted_n": 3, "predicted_per_second": 123.4}})


print("stub llama-server listening", flush=True)
http.server.HTTPServer((opt("--host", "127.0.0.1"), int(opt("--port", "8080"))), H).serve_forever()
