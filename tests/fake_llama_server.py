#!/usr/bin/env python3
"""A stand-in for llama-server, for tests/tune_probe_with_fake.sh: no GPU, no model.

It reads the same flags `ariadne limbo` launches the real one with, and behaves like a card
that is too small for some settings:

  main  (no --n-cpu-moe)  refuses a context above 100000 ("out of memory", exit 1); otherwise
                          decodes at a speed that depends on --spec-draft-n-max (1:40 2:44
                          3:46 4:41 tok/s) and reports 100 drafted / 70 accepted tokens
  afe   (--n-cpu-moe N)   refuses N < 22, decodes at 30 - N/4 tok/s

It answers GET /health, /props and /v1/models, and POST /v1/chat/completions as an SSE stream
whose last chunk carries `timings`, the way llama-server's does.
"""
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

args = sys.argv[1:]


def flag(name, default=None):
    return args[args.index(name) + 1] if name in args and args.index(name) + 1 < len(args) else default


port = int(flag("--port", "8080"))
host = flag("--host", "127.0.0.1")
ctx = int(flag("--ctx-size", "4096"))
afe = "--n-cpu-moe" in args

if afe:
    moe = int(flag("--n-cpu-moe", "0"))
    if moe < 22:
        sys.stderr.write("CUDA error: out of memory (n-cpu-moe=%d)\n" % moe)
        sys.exit(1)
    tps = 30.0 - moe / 4.0
else:
    if ctx > 100000:
        sys.stderr.write("CUDA error: out of memory (ctx-size=%d)\n" % ctx)
        sys.exit(1)
    tps = {1: 40.0, 2: 44.0, 3: 46.0, 4: 41.0}.get(int(flag("--spec-draft-n-max", "2")), 44.0)


class H(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def _json(self, code, obj):
        body = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path.startswith("/health"):
            return self._json(200, {"status": "ok"})
        if self.path.startswith("/props"):
            return self._json(200, {"n_ctx": ctx, "total_slots": 1, "model_path": "fake.gguf"})
        if self.path.startswith("/v1/models"):
            return self._json(200, {"data": [{"id": "fake"}]})
        return self._json(404, {})

    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        self.rfile.read(n)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()

        def ev(obj):
            self.wfile.write(b"data: " + json.dumps(obj).encode() + b"\n\n")
            self.wfile.flush()

        for word in ("The", " water", " reaches", " the", " tap"):
            ev({"choices": [{"delta": {"content": word}}]})
        ev({"choices": [{"delta": {}, "finish_reason": "stop"}],
            "usage": {"prompt_tokens": 40, "completion_tokens": 256},
            "timings": {"predicted_per_second": tps, "predicted_ms": 256 / tps * 1000.0, "prompt_n": 40,
                        "prompt_per_second": 900.0, "prompt_ms": 40,
                        "draft_n": 100, "draft_n_accepted": 70}})
        self.wfile.write(b"data: [DONE]\n\n")
        self.wfile.flush()


ThreadingHTTPServer((host, port), H).serve_forever()
