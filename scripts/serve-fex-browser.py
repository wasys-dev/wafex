#!/usr/bin/env python3
# SPDX-License-Identifier: MIT

"""Serve the private browser acceptance fixture from explicit local inputs."""

import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import re
from urllib.parse import urlencode

from bundle_manifest import NIX_STORE, read_bundle_manifest, valid_disk_size


HTML_TYPE = "text/html; charset=utf-8"
JS_TYPE = "application/javascript; charset=utf-8"
WASM_TYPE = "application/wasm"
OCTET_STREAM_TYPE = "application/octet-stream"
STATIC_MIME_TYPES = {
    ".html": HTML_TYPE,
    ".js": JS_TYPE,
    ".mjs": JS_TYPE,
    ".wasm": WASM_TYPE,
    ".cpio": OCTET_STREAM_TYPE,
    ".img": OCTET_STREAM_TYPE,
}
ISOLATION_HEADERS = (
    ("Cross-Origin-Opener-Policy", "same-origin"),
    ("Cross-Origin-Embedder-Policy", "require-corp"),
    ("Cross-Origin-Resource-Policy", "same-origin"),
)
SECURITY_HEADERS = (
    *ISOLATION_HEADERS,
    ("Cache-Control", "no-store"),
    ("X-Content-Type-Options", "nosniff"),
)
DISK_ROUTE = "/disk.img"
MAX_CPUS = 0xFFFF_FFFF
KERNEL_PREFIX = "/kernel/dist/"
KERNEL_MODULE = re.compile(r"(?:[A-Za-z0-9_-]+/)*[A-Za-z0-9_-]+\.(?:js|mjs)")
BYTES_IMPORT = re.compile(rb"""(\bfrom\s+|\bimport\s*(?:\(\s*)?)(["'])(?:@wasys-dev|@lowland)/bytes\2""")
RANGE_RE = re.compile(r"bytes=([0-9]*)-([0-9]*)")


def mime_type_for_path(path):
    """Return the static MIME type for a served file path."""
    return STATIC_MIME_TYPES.get(path.suffix.lower(), OCTET_STREAM_TYPE)


def verify_isolation_headers(headers):
    """Verify COOP/COEP/CORP cross-origin isolation headers on a response."""
    normalized = {str(k).lower(): str(v).strip() for k, v in headers.items()}
    missing_or_invalid = []
    for name, expected in ISOLATION_HEADERS:
        actual = normalized.get(name.lower())
        if actual != expected:
            missing_or_invalid.append(f"{name}={actual!r} (expected {expected!r})")
    if missing_or_invalid:
        raise ValueError(
            "Cross-origin isolation header check failed: " + ", ".join(missing_or_invalid)
        )
    return True


def parse_cpu_count(value):
    digits = value.lstrip("0")
    # The Linux boot interface carries the request in one unsigned 32-bit cell.
    if re.fullmatch(r"[0-9]+", value) and 0 < len(digits) <= 10:
        count = int(digits)
        if count <= MAX_CPUS:
            return count
    raise argparse.ArgumentTypeError(
        f"CPU count must be a decimal integer from 1 through {MAX_CPUS}"
    )


def handler_for(assets, kernel_dist):
    verify_isolation_headers(dict(SECURITY_HEADERS))
    kernel_dist_resolved = Path(kernel_dist).resolve() if kernel_dist is not None else None
    kernel_cache = {}
    kernel_prefix_len = len(KERNEL_PREFIX)

    def resolve_kernel_asset(route):
        cached = kernel_cache.get(route)
        if cached is not None:
            return cached
        if kernel_dist_resolved is None or not route.startswith(KERNEL_PREFIX):
            return None
        module = route[kernel_prefix_len:]
        if not KERNEL_MODULE.fullmatch(module):
            return None
        try:
            candidate = (kernel_dist_resolved / module).resolve(strict=True)
        except (OSError, RuntimeError):
            return None
        if not candidate.is_relative_to(kernel_dist_resolved) or candidate.suffix not in (".js", ".mjs") or not candidate.is_file():
            return None
        try:
            raw = candidate.read_bytes()
        except OSError:
            return None
        # Browser module workers do not inherit the page's import map.
        # Rewrite the package specifier throughout the served JS graph.
        body = (
            BYTES_IMPORT.sub(rb"\1\2/bytes.js\2", raw)
            if (b"@wasys-dev/bytes" in raw or b"@lowland/bytes" in raw)
            else raw
        )
        entry = (candidate, mime_type_for_path(candidate), body)
        kernel_cache[route] = entry
        return entry

    class Handler(BaseHTTPRequestHandler):
        def end_headers(self):
            for header_name, header_value in SECURITY_HEADERS:
                self.send_header(header_name, header_value)
            super().end_headers()

        def log_message(self, _format, *args):
            pass

        def do_GET(self):
            self.serve_asset(include_body=True)

        def do_HEAD(self):
            self.serve_asset(include_body=False)

        def serve_asset(self, include_body):
            # Reject DNS rebinding and do not decode alternate path spellings.
            expected_host = getattr(self.server, "_expected_host", None)
            if expected_host is None:
                expected_host = f"127.0.0.1:{self.server.server_port}"
                self.server._expected_host = expected_host
            if self.headers.get("Host") != expected_host:
                self.send_error(403)
                return
            route = self.path.partition("?")[0]
            asset = assets.get(route)
            if asset is None:
                kernel_entry = resolve_kernel_asset(route)
                if kernel_entry is None:
                    self.send_error(404)
                    return
                _path, content_type, body = kernel_entry
                length = len(body)
                self.send_response(200)
                self.send_header("Content-Type", content_type)
                self.send_header("Accept-Ranges", "bytes")
                self.send_header("Content-Length", str(length))
                self.end_headers()
                if include_body:
                    try:
                        self.wfile.write(body)
                    except (BrokenPipeError, ConnectionResetError):
                        pass
                return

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
                length = os.fstat(stream.fileno()).st_size
                if route == DISK_ROUTE and not valid_disk_size(length):
                    self.send_error(400, "Invalid disk image size")
                    return
                range_header = self.headers.get("Range")
                start = 0
                end = length - 1
                status = 200
                if range_header is not None:
                    match = RANGE_RE.fullmatch(range_header.strip())
                    if not match or (not match.group(1) and not match.group(2)) or length == 0:
                        self.send_response(416)
                        self.send_header("Content-Range", f"bytes */{length}")
                        self.end_headers()
                        return
                    if match.group(1):
                        start = int(match.group(1))
                        end = int(match.group(2)) if match.group(2) else length - 1
                    else:
                        suffix = int(match.group(2))
                        start = max(0, length - suffix)
                        end = length - 1
                    if start < 0 or end < start or start >= length:
                        self.send_response(416)
                        self.send_header("Content-Range", f"bytes */{length}")
                        self.end_headers()
                        return
                    end = min(end, length - 1)
                    status = 206
                response_length = (end - start + 1) if status == 206 else length
                self.send_response(status)
                self.send_header("Content-Type", content_type)
                self.send_header("Accept-Ranges", "bytes")
                if status == 206:
                    self.send_header("Content-Range", f"bytes {start}-{end}/{length}")
                self.send_header("Content-Length", str(response_length))
                self.end_headers()
                if include_body:
                    try:
                        if start > 0:
                            stream.seek(start)
                        # Keep the response bounded even if a staged file grows
                        # after opening it and advertising its length.
                        remaining = response_length
                        while remaining:
                            chunk = stream.read(min(remaining, 64 * 1024))
                            if not chunk:
                                break
                            self.wfile.write(chunk)
                            remaining -= len(chunk)
                    except (BrokenPipeError, ConnectionResetError):
                        pass

    return Handler


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        epilog="Open the printed URL in a local browser and wait for #result to show PASS or FAIL.",
    )
    parser.add_argument(
        "--bundle-manifest", type=Path,
        help="Local prepared bundle JSON referencing existing files in place. "
        "Replaces the four manual asset paths and disk options.",
    )
    parser.add_argument(
        "--nix-store", type=Path, metavar="DIR",
        help="With --bundle-manifest, resolve /nix/store assets in DIR. "
        "Pass the store subdirectory of run-with-sdk-closure.py's --nix-root.",
    )
    parser.add_argument("--initramfs", type=Path)
    parser.add_argument("--vmlinux", type=Path)
    parser.add_argument("--kernel-dist", type=Path)
    parser.add_argument("--bytes-module", type=Path)
    disk_options = parser.add_mutually_exclusive_group()
    disk_options.add_argument("--disk-image", type=Path, help="Read-only snapshot image, up to 64 MiB.")
    disk_options.add_argument("--data-ext4", type=Path, help="Ext4 source for fresh writable copies, up to 64 MiB.")
    disk_options.add_argument("--opfs-ext4", type=Path, help="Ext4 source for OPFS-backed persistent disk, up to 64 MiB.")
    parser.add_argument("--opfs-name", metavar="NAME", help="OPFS backing file name when using --opfs-ext4.")
    parser.add_argument("--opfs-reset", action="store_true", help="Reset OPFS backing on round 1 when using --opfs-ext4.")
    parser.add_argument("--clipboard", metavar="TEXT", help="Initial Host->Guest clipboard text passed via ?clipboard=.")
    parser.add_argument("--expected-stage", metavar="LINE", help="Exact user console line before each pass.")
    parser.add_argument(
        "--runtime-timeout-seconds", type=int, default=60, metavar="SECONDS",
        help="Per-round execution limit after boot, between 1 and 1200 seconds (default: 60).",
    )
    parser.add_argument("--cpus", type=parse_cpu_count, default=1, help="Requested CPU count (default: 1).")
    parser.add_argument("--port", type=int, default=0, help="Local port (default: choose a free port).")
    parser.add_argument(
        "--enable-display",
        action="store_true",
        help="Enable opt-in wasm_display <canvas> rendering and DOM input capture on the runner page.",
    )
    parser.add_argument(
        "--enable-gpu",
        action="store_true",
        help="Enable opt-in wasm_gpu WebGPU/WebGL2 command-ring execution mode.",
    )
    parser.add_argument(
        "--naga-wasm",
        type=Path,
        help="Optional path to naga_spv_wgsl.wasm served at /naga_spv_wgsl.wasm.",
    )
    args = parser.parse_args()
    if not 0 <= args.port <= 65535:
        parser.error("--port must be between 0 and 65535")
    if not 1 <= args.runtime_timeout_seconds <= 1200:
        parser.error("--runtime-timeout-seconds must be between 1 and 1200")
    if args.expected_stage is not None and (
        not args.expected_stage or len(args.expected_stage) > 4096 or
        "\n" in args.expected_stage or "\r" in args.expected_stage
    ):
        parser.error("--expected-stage must be a single nonempty line of at most 4096 characters")
    query = {}
    if args.cpus != 1:
        query["cpus"] = args.cpus
    if args.expected_stage:
        query["stage"] = args.expected_stage
    if args.runtime_timeout_seconds != 60:
        query["runtimeSeconds"] = args.runtime_timeout_seconds
    if args.enable_display:
        query["display"] = "1"
    if args.enable_gpu:
        query["gpu"] = "1"
    inputs = (args.initramfs, args.vmlinux, args.kernel_dist, args.bytes_module)
    if args.disk_image is not None:
        disk_input = args.disk_image
        disk_mode = "snapshot"
    elif args.data_ext4 is not None:
        disk_input = args.data_ext4
        disk_mode = "data-ext4"
    elif args.opfs_ext4 is not None:
        disk_input = args.opfs_ext4
        disk_mode = "opfs"
    else:
        disk_input = None
        disk_mode = None
    if args.opfs_name is not None:
        query["opfsName"] = args.opfs_name
    if args.opfs_reset:
        query["opfsReset"] = "1"
    if args.clipboard is not None:
        query["clipboard"] = args.clipboard
    if args.bundle_manifest is not None:
        if any(value is not None for value in (*inputs, disk_input)):
            parser.error("--bundle-manifest cannot be combined with manual asset or disk options")
    else:
        if args.nix_store is not None:
            parser.error("--nix-store requires --bundle-manifest")
        if any(value is None for value in inputs):
            parser.error("supply --bundle-manifest or all of --initramfs, --vmlinux, --kernel-dist and --bytes-module")
    try:
        if args.bundle_manifest is not None:
            nix_store = None
            if args.nix_store is not None:
                nix_store = args.nix_store.resolve(strict=True)
                if (
                    not nix_store.is_dir() or args.nix_store.is_symlink()
                    or nix_store == NIX_STORE or nix_store == Path("/")
                ):
                    parser.error("--nix-store must be an existing private store directory")
            inputs, disk_input, disk_mode = read_bundle_manifest(args.bundle_manifest, nix_store)
        initramfs, vmlinux, kernel_dist, bytes_module = inputs
        kernel_dist = kernel_dist.resolve(strict=True)
        entry = (kernel_dist / "index.js").resolve(strict=True)
        repo_root = Path(__file__).resolve().parent.parent
        page = (repo_root / "test/fex-browser-runner.html").resolve(strict=True)
        env_check_candidates = [
            kernel_dist / "private-display/BrowserEnvCheck.js",
            repo_root / "node_modules/@wasys-dev/web-devices/src/display/BrowserEnvCheck.js",
        ]
        if os.environ.get("WAFEX_DISTRO_DIR"):
            env_check_candidates.append(
                Path(os.environ["WAFEX_DISTRO_DIR"]) / "packages/web-devices/src/display/BrowserEnvCheck.js"
            )
        env_check_candidates.append(
            repo_root.parent / "linux-wasm-builder/sources/distro/packages/web-devices/src/display/BrowserEnvCheck.js"
        )
        env_check = next((p.resolve(strict=True) for p in env_check_candidates if p.is_file()), None)
        if env_check is None:
            raise FileNotFoundError("cannot locate BrowserEnvCheck.js in kernel_dist or @wasys-dev/web-devices")
        if not entry.is_file() or not entry.is_relative_to(kernel_dist) or entry.suffix != ".js":
            parser.error("--kernel-dist must contain index.js below the canonical directory")
        assets = {
            "/": (page, HTML_TYPE),
            "/index.html": (page, HTML_TYPE),
            "/env-check.js": (env_check, JS_TYPE),
            "/initramfs.cpio": (initramfs.resolve(strict=True), OCTET_STREAM_TYPE),
            "/kernel/vmlinux.wasm": (vmlinux.resolve(strict=True), WASM_TYPE),
            "/bytes.js": (bytes_module.resolve(strict=True), JS_TYPE),
        }
        if args.naga_wasm is not None:
            naga_wasm = args.naga_wasm.resolve(strict=True)
            if not naga_wasm.is_file():
                parser.error("--naga-wasm must be a regular file")
            assets["/naga_spv_wgsl.wasm"] = (naga_wasm, WASM_TYPE)
        if any(not path.is_file() for path, _ in assets.values()):
            parser.error("the page, initramfs, vmlinux and bytes module must be regular files")
        if disk_input is not None:
            disk = disk_input.resolve(strict=True)
            if not disk.is_file() or not valid_disk_size(disk.stat().st_size):
                parser.error("the disk must be a regular, nonempty sector-aligned image up to 64 MiB")
            assets[DISK_ROUTE] = (disk, OCTET_STREAM_TYPE)
            query["disk"] = disk_mode
        if args.bundle_manifest is not None:
            for path in (entry, *(path for path, _ in assets.values())):
                if not os.access(path, os.R_OK) or path.stat().st_size == 0:
                    parser.error(f"bundle asset is unreadable or empty: {path}")
        server = ThreadingHTTPServer(("127.0.0.1", args.port), handler_for(assets, kernel_dist))
    except (OSError, RuntimeError, ValueError) as error:
        parser.error(str(error))
    with server:
        suffix = "?" + urlencode(query) if query else ""
        print(f"http://127.0.0.1:{server.server_port}/{suffix}", flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()
