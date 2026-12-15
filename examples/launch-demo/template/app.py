#!/usr/bin/env python3
"""Trailhead: serves the board on this machine, or prints it with --list."""

import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

from trailhead import page

ADDRESS = ("127.0.0.1", 8765)
CSS = Path(__file__).resolve().parent / "static" / "board.css"


class Handler(BaseHTTPRequestHandler):
    def do_GET(self) -> None:
        if self.path == "/":
            self._send("text/html; charset=utf-8", page.html().encode())
        elif self.path == "/board.css":
            self._send("text/css; charset=utf-8", CSS.read_bytes())
        else:
            self.send_error(404)

    def _send(self, kind: str, body: bytes) -> None:
        self.send_response(200)
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args) -> None:
        pass


if __name__ == "__main__":
    if sys.argv[1:] == ["--list"]:
        print(page.text())
    elif sys.argv[1:]:
        sys.exit("usage: app.py [--list]")
    else:
        print(f"Trailhead is on http://{ADDRESS[0]}:{ADDRESS[1]} (Ctrl+C stops it)", flush=True)
        try:
            ThreadingHTTPServer(ADDRESS, Handler).serve_forever()
        except KeyboardInterrupt:
            pass
