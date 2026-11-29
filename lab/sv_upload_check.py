"""The requests plug_survey.c makes (up_request, up_reply_done), against a local
stand-in for the service's upload endpoints (same paths and token check) that
hands the files to the service's real ingest code:
    python sv_upload_check.py <service dir> <session dir>"""
import socket
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path

service, session = sys.argv[1], Path(sys.argv[2])
sys.path.insert(0, service)
from survey import db, ingest  # noqa: E402

TOKEN = "local-test-only"
TMP = tempfile.TemporaryDirectory(ignore_cleanup_errors=True)
RAW = Path(TMP.name) / "raw"


class Service(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass

    def answer(self, code, text):
        b = text.encode()
        self.send_response(code)
        self.send_header("Content-Length", str(len(b)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(b)

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        p = self.path.split("/")  # /api/v1/upload/<device>/<no>/<kind>
        if self.headers.get("Authorization") != f"Bearer {TOKEN}":
            return self.answer(401, "{}")
        if len(p) != 7 or p[1:4] != ["api", "v1", "upload"] or not p[4].isalnum():
            return self.answer(404, "{}")
        d = RAW / p[4] / str(int(p[5]))
        if p[6] == "complete":
            conn = db.connect(Path(TMP.name) / "s.db")
            r = ingest.ingest_session(conn, p[4], int(p[5]), d)
            conn.close()
            return self.answer(200, str(r))
        assert p[6] in ingest.KINDS
        d.mkdir(parents=True, exist_ok=True)
        (d / f"{p[6]}.csv").write_bytes(body)
        self.answer(200, f"stored {len(body)}")


def request(port, kind, body, token=TOKEN):
    head = (f"POST /api/v1/upload/AABBCCDDEEFF/7/{kind} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n"
            f"Authorization: Bearer {token}\r\nContent-Type: text/csv\r\nContent-Length: {len(body)}\r\n"
            "Connection: close\r\n\r\n")
    s = socket.create_connection(("127.0.0.1", port), 10)
    s.sendall(head.encode())
    for i in range(0, len(body), 4096):
        s.sendall(body[i:i + 4096])
    r = b""
    while len(r) < 1024:
        d = s.recv(1024 - len(r))
        if not d:
            break
        r += d
    return int(r.split()[1]), r.split(b"\r\n\r\n", 1)[1].decode()[:150]


srv = HTTPServer(("127.0.0.1", 0), Service)
threading.Thread(target=srv.serve_forever, daemon=True).start()
port = srv.server_port
print("bad token", request(port, "wifi", b"x", "nope")[0])
for kind in ("wifi", "ble", "sync", "summary"):
    print(kind, request(port, kind, (session / f"0007_{kind}.csv").read_bytes()))
print("complete", request(port, "complete", b""))
print("complete again", request(port, "complete", b""))
srv.shutdown()
TMP.cleanup()
