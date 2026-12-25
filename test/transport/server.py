#!/usr/bin/env python3
"""Loopback server for the transport tests. Prints its port and serves until killed."""
import socket
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

COUNTS = {}
LOCK = threading.Lock()


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def reply(self, code, body=b"", headers=()):
        self.send_response(code)
        for name, value in headers:
            self.send_header(name, value)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def handle_any(self):
        url = urlparse(self.path)
        query = {k: v[0] for k, v in parse_qs(url.query).items()}
        body = self.rfile.read(int(self.headers.get("Content-Length") or 0))

        # /count?path=/x: how many times /x was requested
        if url.path == "/count":
            with LOCK:
                self.reply(200, str(COUNTS.get(query["path"], 0)).encode())
            return

        with LOCK:
            COUNTS[url.path] = COUNTS.get(url.path, 0) + 1

        name = url.path.split("/")[1]

        if name == "echo":
            self.reply(200, body, [("X-Method", self.command), ("X-Type", self.headers.get("Content-Type") or "")])
        elif name == "status":
            self.reply(int(query["code"]), b"status", [("Retry-After", "0")])
        elif name == "redirect":
            self.reply(int(query["code"]), b"", [("Location", query["to"])])
        elif name == "slow":
            time.sleep(float(query["delay"]))
            self.reply(200, b"slow")
        elif name == "drip":
            # Headers at once, then a byte every 100 ms
            self.send_response(200)
            self.send_header("Content-Length", "100")
            self.end_headers()
            for _ in range(100):
                self.wfile.write(b"x")
                self.wfile.flush()
                time.sleep(0.1)
        elif name == "bytes":
            size = int(query["size"])
            if query.get("chunked"):
                self.send_response(200)
                self.send_header("Transfer-Encoding", "chunked")
                self.end_headers()
                while size > 0:
                    part = min(size, 65536)
                    self.wfile.write(b"%x\r\n" % part + b"a" * part + b"\r\n")
                    size -= part
                self.wfile.write(b"0\r\n\r\n")
            else:
                self.reply(200, b"a" * size)
        elif name == "drop":
            # The request is read, the connection dies without an answer
            self.close_connection = True
            self.connection.shutdown(socket.SHUT_RDWR)
        elif name == "cut":
            self.send_response(200)
            self.send_header("Content-Length", "1000")
            self.end_headers()
            self.wfile.write(b"half")
            self.wfile.flush()
            self.close_connection = True
        else:
            self.reply(404, b"no such path")

    def __getattr__(self, name):
        if name.startswith("do_"):
            return self.handle_any
        raise AttributeError(name)


class Server(ThreadingHTTPServer):
    daemon_threads = True
    request_queue_size = 128

    def handle_error(self, request, client_address):
        pass  # canceled requests break the connection, that is part of the tests


server = Server(("127.0.0.1", 0), Handler)
print(server.server_address[1], flush=True)
try:
    server.serve_forever()
except KeyboardInterrupt:
    pass
