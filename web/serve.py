#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""COOP/COEP local static server for EKA2L1 Stage 0 Web testing."""

import argparse
import functools
import http.server
import mimetypes
import os
import posixpath
import sys
import urllib.parse


class Stage0Handler(http.server.SimpleHTTPRequestHandler):
    def __init__(self, *args, web_root, dist_root, fixtures_root=None, **kwargs):
        self.web_root = os.path.abspath(web_root)
        self.dist_root = os.path.abspath(dist_root)
        self.fixtures_root = os.path.abspath(fixtures_root) if fixtures_root else None
        super().__init__(*args, directory=self.web_root, **kwargs)

    def end_headers(self):
        self.send_header("Cross-Origin-Opener-Policy", "same-origin")
        self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
        self.send_header("Cross-Origin-Resource-Policy", "same-origin")
        self.send_header("Cache-Control", "no-store")
        super().end_headers()

    def translate_path(self, path):
        parsed = urllib.parse.urlsplit(path).path
        clean = posixpath.normpath(urllib.parse.unquote(parsed))
        if clean.startswith("/dist/"):
            rel = clean[len("/dist/"):].lstrip("/")
            return os.path.join(self.dist_root, rel)
        if clean == "/dist":
            return self.dist_root
        if self.fixtures_root and clean.startswith("/fixtures/"):
            rel = clean[len("/fixtures/"):].lstrip("/")
            return os.path.join(self.fixtures_root, rel)
        rel = clean.lstrip("/")
        return os.path.join(self.web_root, rel)

    def guess_type(self, path):
        if path.endswith(".mjs") or path.endswith(".js"):
            return "application/javascript; charset=utf-8"
        if path.endswith(".wasm"):
            return "application/wasm"
        if path.endswith(".data"):
            return "application/octet-stream"
        return super().guess_type(path)


def main():
    parser = argparse.ArgumentParser(description="Serve EKA2L1 Stage 0 Web test harness with COOP/COEP headers.")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8765)
    parser.add_argument("--web-dir", default=os.path.dirname(os.path.abspath(__file__)))
    parser.add_argument(
        "--dist-dir",
        default=os.path.abspath(
            os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".cache", "build-web", "src", "emu", "web")
        ),
    )
    parser.add_argument("--fixtures-dir", default=None, help="Optional local folder exposed read-only at /fixtures/")
    args = parser.parse_args()

    mimetypes.init()
    handler = functools.partial(
        Stage0Handler,
        web_root=args.web_dir,
        dist_root=args.dist_dir,
        fixtures_root=args.fixtures_dir,
    )
    server = http.server.ThreadingHTTPServer((args.host, args.port), handler)
    print(f"EKA2L1 Stage 0 server listening on http://{args.host}:{args.port}/", flush=True)
    print(f"  web  : {os.path.abspath(args.web_dir)}", flush=True)
    print(f"  dist : {os.path.abspath(args.dist_dir)}", flush=True)
    if args.fixtures_dir:
        print(f"  fixtures: {os.path.abspath(args.fixtures_dir)} -> /fixtures/", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
