#!/usr/bin/env python3
# SPDX-License-Identifier: MIT

"""Serve the private browser acceptance fixture from explicit local inputs."""

import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import re
import shutil
from urllib.parse import urlencode


JS_TYPE = "text/javascript; charset=utf-8"
KERNEL_PREFIX = "/kernel/dist/"
KERNEL_MODULE = re.compile(r"(?:[A-Za-z0-9_-]+/)*[A-Za-z0-9_-]+\.js")
BYTES_IMPORT = re.compile(rb"""(\bfrom\s+|\bimport\s*(?:\(\s*)?)(["'])@lowland/bytes\2""")


def handler_for(assets, kernel_dist):
    class Handler(BaseHTTPRequestHandler):
        def end_headers(self):
            self.send_header("Cross-Origin-Opener-Policy", "same-origin")
            self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
            self.send_header("Cross-Origin-Resource-Policy", "same-origin")
            self.send_header("Cache-Control", "no-store")
            self.send_header("X-Content-Type-Options", "nosniff")
            super().end_headers()

        def log_message(self, _format, *args):
            pass

        def do_GET(self):
            self.serve_asset(include_body=True)

        def do_HEAD(self):
            self.serve_asset(include_body=False)

        def serve_asset(self, include_body):
            # Reject DNS rebinding and do not decode alternate path spellings.
            if self.headers.get("Host") != f"127.0.0.1:{self.server.server_port}":
                self.send_error(403)
                return
            route = self.path.partition("?")[0]
            asset = assets.get(route)
            rewrite_imports = False
            if asset is None:
                module = route.removeprefix(KERNEL_PREFIX)
                if not route.startswith(KERNEL_PREFIX) or not KERNEL_MODULE.fullmatch(module):
                    self.send_error(404)
                    return
                try:
                    candidate = (kernel_dist / module).resolve(strict=True)
                except (OSError, RuntimeError):
                    self.send_error(404)
                    return
                if not candidate.is_relative_to(kernel_dist) or candidate.suffix != ".js":
                    self.send_error(404)
                    return
                asset = (candidate, JS_TYPE)
                rewrite_imports = True

            path, content_type = asset
            try:
                if not path.is_file():
                    self.send_error(404)
                    return
                stream = path.open("rb")
            except OSError:
                self.send_error(404)
                return

            with stream:
                # Browser module workers do not inherit the page's import map.
                # Rewrite the package specifier throughout the served JS graph.
                body = (
                    BYTES_IMPORT.sub(rb"\1\2/bytes.js\2", stream.read())
                    if rewrite_imports
                    else None
                )
                length = len(body) if body is not None else os.fstat(stream.fileno()).st_size
                self.send_response(200)
                self.send_header("Content-Type", content_type)
                self.send_header("Content-Length", str(length))
                self.end_headers()
                if include_body:
                    try:
                        if body is None:
                            shutil.copyfileobj(stream, self.wfile)
                        else:
                            self.wfile.write(body)
                    except (BrokenPipeError, ConnectionResetError):
                        pass

    return Handler


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        epilog="Open the printed URL in a local browser and wait for #result to show PASS or FAIL.",
    )
    parser.add_argument("--initramfs", type=Path, required=True)
    parser.add_argument("--vmlinux", type=Path, required=True)
    parser.add_argument("--kernel-dist", type=Path, required=True)
    parser.add_argument("--bytes-module", type=Path, required=True)
    parser.add_argument("--expected-stage", metavar="LINE", help="Exact user console line before each pass.")
    parser.add_argument("--port", type=int, default=0, help="Local port (default: choose a free port).")
    args = parser.parse_args()
    if not 0 <= args.port <= 65535:
        parser.error("--port must be between 0 and 65535")
    if args.expected_stage is not None and (
        not args.expected_stage or len(args.expected_stage) > 4096 or
        "\n" in args.expected_stage or "\r" in args.expected_stage
    ):
        parser.error("--expected-stage must be a single nonempty line of at most 4096 characters")
    try:
        kernel_dist = args.kernel_dist.resolve(strict=True)
        entry = (kernel_dist / "index.js").resolve(strict=True)
        page = (Path(__file__).resolve().parent.parent / "test/fex-browser-runner.html").resolve(strict=True)
        if not entry.is_file() or not entry.is_relative_to(kernel_dist) or entry.suffix != ".js":
            parser.error("--kernel-dist must contain index.js below the canonical directory")
        assets = {
            "/": (page, "text/html; charset=utf-8"),
            "/index.html": (page, "text/html; charset=utf-8"),
            "/initramfs.cpio": (args.initramfs.resolve(strict=True), "application/octet-stream"),
            "/kernel/vmlinux.wasm": (args.vmlinux.resolve(strict=True), "application/wasm"),
            "/bytes.js": (args.bytes_module.resolve(strict=True), JS_TYPE),
        }
        if any(not path.is_file() for path, _ in assets.values()):
            parser.error("the page, initramfs, vmlinux and bytes module must be regular files")
        server = ThreadingHTTPServer(("127.0.0.1", args.port), handler_for(assets, kernel_dist))
    except (OSError, RuntimeError) as error:
        parser.error(str(error))
    with server:
        query = "?" + urlencode({"stage": args.expected_stage}) if args.expected_stage else ""
        print(f"http://127.0.0.1:{server.server_port}/{query}", flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()
