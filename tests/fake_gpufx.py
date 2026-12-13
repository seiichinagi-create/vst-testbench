"""A stand-in for gpufx.py --serve: same protocol and one client at a time, no GPU.

A render's params steer it: {"n": 7, "sleep": 1.5} answers after 1.5 s with "xrt": 7, so a test can
tell which request an answer belongs to. "die": true ends the process instead of answering.

Also a stand-in for ffmpeg:  fake_gpufx.py fake-ffmpeg <partial|hang> ... <dest>
"""
import json
import os
import socket
import sys
import time


def serve(port):
    srv = socket.socket()
    srv.bind(("127.0.0.1", port))
    srv.listen(1)
    while True:
        conn, _ = srv.accept()
        f = conn.makefile("rw", encoding="utf-8", newline="\n")
        try:
            for line in f:
                req = json.loads(line)
                if req["cmd"] == "quit":
                    return
                if req["cmd"] == "describe":
                    resp = dict(status="ok", modules=[], pid=os.getpid())
                else:
                    p = req["params"]
                    if p.get("die"):
                        os._exit(1)
                    time.sleep(p.get("sleep", 0))
                    with open(req["out"], "w") as out:
                        out.write(str(p["n"]))
                    resp = dict(status="done", xrt=p["n"])
                if "id" in req:
                    resp["id"] = req["id"]
                f.write(json.dumps(resp) + "\n")
                f.flush()
        except OSError:
            pass
        finally:
            try:
                f.close()
            except OSError:
                pass
            conn.close()


def fake_ffmpeg(kind, dest):
    with open(dest, "wb") as f:
        f.write(b"RIFF half a file")
        f.flush()
        if kind == "hang":
            time.sleep(60)
    sys.exit(1)


if __name__ == "__main__":
    if sys.argv[1] == "fake-ffmpeg":
        fake_ffmpeg(sys.argv[2], sys.argv[-1])
    serve(int(sys.argv[sys.argv.index("--port") + 1]))
