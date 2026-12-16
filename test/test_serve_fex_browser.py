import http.client
import importlib.util
from http.server import ThreadingHTTPServer
from pathlib import Path
import sys
import tempfile
import threading
import unittest


REPO_ROOT = Path(__file__).resolve().parent.parent
SCRIPTS_DIR = REPO_ROOT / "scripts"
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

SPEC = importlib.util.spec_from_file_location("serve_fex_browser", SCRIPTS_DIR / "serve-fex-browser.py")
assert SPEC is not None and SPEC.loader is not None
MOD = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MOD)


class ServeFexBrowserTests(unittest.TestCase):
    def test_mime_types_and_isolation_header_verification(self) -> None:
        self.assertEqual(MOD.mime_type_for_path(Path("index.html")), "text/html; charset=utf-8")
        self.assertEqual(MOD.mime_type_for_path(Path("app.js")), "application/javascript; charset=utf-8")
        self.assertEqual(MOD.mime_type_for_path(Path("mod.mjs")), "application/javascript; charset=utf-8")
        self.assertEqual(MOD.mime_type_for_path(Path("core.wasm")), "application/wasm")
        self.assertEqual(MOD.mime_type_for_path(Path("disk.img")), "application/octet-stream")
        self.assertEqual(MOD.mime_type_for_path(Path("unknown.bin")), "application/octet-stream")

        good = {
            "cross-origin-opener-policy": "same-origin",
            "Cross-Origin-Embedder-Policy": "require-corp",
            "Cross-Origin-Resource-Policy": "same-origin",
        }
        self.assertTrue(MOD.verify_isolation_headers(good))

        with self.assertRaisesRegex(ValueError, "Cross-Origin-Embedder-Policy"):
            MOD.verify_isolation_headers({"Cross-Origin-Opener-Policy": "same-origin"})

    def test_http_serving_coop_coep_traversal_host_range_and_disk_validation(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            html_p = td_p / "index.html"
            wasm_p = td_p / "core.wasm"
            bad_disk_p = td_p / "bad.img"
            kernel_dir = td_p / "kernel"
            kernel_dir.mkdir(parents=True, exist_ok=True)
            outside_js = td_p / "secret.js"
            outside_js.write_text("console.log('secret');", encoding="utf-8")
            (kernel_dir / "escape.js").symlink_to(outside_js)
            (kernel_dir / "note.txt").write_text("nope", encoding="utf-8")
            (kernel_dir / "boot.mjs").write_text("import { u8 } from '@wasys-dev/bytes';\n", encoding="utf-8")

            html_p.write_text("<h1>ok</h1>", encoding="utf-8")
            wasm_p.write_bytes(b"\x00asm\x01\x00\x00\x00")
            bad_disk_p.write_bytes(b"not-aligned")

            assets = {
                "/": (html_p, MOD.HTML_TYPE),
                "/core.wasm": (wasm_p, MOD.WASM_TYPE),
                "/disk.img": (bad_disk_p, MOD.OCTET_STREAM_TYPE),
                "/missing.bin": (td_p / "does-not-exist.bin", MOD.OCTET_STREAM_TYPE),
            }
            server = ThreadingHTTPServer(("127.0.0.1", 0), MOD.handler_for(assets, kernel_dir))
            port = server.server_address[1]
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            try:
                def req(method: str, path: str, headers: dict[str, str] | None = None):
                    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
                    conn.request(method, path, headers=headers or {"Host": f"127.0.0.1:{port}"})
                    resp = conn.getresponse()
                    body = resp.read()
                    hdrs = dict(resp.getheaders())
                    conn.close()
                    return resp.status, hdrs, body

                # 1. Static asset + COOP/COEP/CORP
                st, hdrs, body = req("GET", "/core.wasm")
                self.assertEqual(st, 200)
                self.assertEqual(hdrs["Content-Type"], "application/wasm")
                self.assertTrue(MOD.verify_isolation_headers(hdrs))
                self.assertEqual(hdrs["X-Content-Type-Options"], "nosniff")
                self.assertEqual(body, b"\x00asm\x01\x00\x00\x00")

                # 2. Range 206 + 416
                st_r, hdrs_r, body_r = req("GET", "/core.wasm", {"Host": f"127.0.0.1:{port}", "Range": "bytes=0-3"})
                self.assertEqual(st_r, 206)
                self.assertEqual(hdrs_r["Content-Range"], "bytes 0-3/8")
                self.assertEqual(body_r, b"\x00asm")

                st_416, _, _ = req("GET", "/core.wasm", {"Host": f"127.0.0.1:{port}", "Range": "bytes=99-100"})
                self.assertEqual(st_416, 416)

                # 3. Host header DNS-rebinding rejection (403)
                st_403, _, _ = req("GET", "/", {"Host": "evil.example"})
                self.assertEqual(st_403, 403)

                # 4. Path traversal, symlink escape, and non-JS kernel files return 404
                for bad_route in (
                    "/kernel/dist/../secret.js",
                    "/kernel/dist/%2e%2e/secret.js",
                    "/kernel/dist/escape.js",
                    "/kernel/dist/note.txt",
                    "/missing.bin",
                ):
                    st_bad, _, _ = req("GET", bad_route)
                    self.assertEqual(st_bad, 404, msg=f"expected 404 for {bad_route}")

                # 5. Kernel module @wasys-dev/bytes rewrite + HEAD
                st_k, hdrs_k, body_k = req("GET", "/kernel/dist/boot.mjs")
                self.assertEqual(st_k, 200)
                self.assertEqual(hdrs_k["Content-Type"], "application/javascript; charset=utf-8")
                self.assertIn(b"'/bytes.js'", body_k)

                st_head, _, body_head = req("HEAD", "/kernel/dist/boot.mjs")
                self.assertEqual(st_head, 200)
                self.assertEqual(body_head, b"")

                # 6. Invalid /disk.img size returns 400
                st_disk, _, _ = req("GET", "/disk.img")
                self.assertEqual(st_disk, 400)
            finally:
                server.shutdown()
                server.server_close()

    def test_standard_device_suite_and_posix_exec_wiring(self) -> None:
        root = Path(__file__).resolve().parents[1]
        builder_text = (root / "scripts/build-code-arena-runtime.py").read_text(encoding="utf-8")
        self.assertIn("VIRTIO_SOURCES", builder_text)
        self.assertIn("POSIX_EXEC_ARENA_SOURCES", builder_text)
        self.assertIn("posix-exec-worker-provider", builder_text)
        self.assertIn("standard-device-suite", builder_text)
        self.assertIn("virtio-gpu-3d-backend", builder_text)
        self.assertIn("def stage_virtio(", builder_text)
        self.assertIn('("virtio", "virtio", VIRTIO_SOURCES)', builder_text)

        runner_html = (root / "test/fex-browser-runner.html").read_text(encoding="utf-8")
        self.assertIn('params.get("standardDevices") === "1"', runner_html)
        self.assertIn('params.get("posixExec") === "1"', runner_html)
        self.assertIn("/kernel/dist/virtio/standard-device-suite.js", runner_html)
        self.assertIn("/kernel/dist/code-arena/posix-exec-worker-provider.js", runner_html)
        self.assertIn("suiteFbPlugin = suiteKit.fb ?? null", runner_html)
        self.assertNotIn("standardDeviceSuite?.fb", runner_html)
        self.assertIn("closing.indexOf(machine.closed)", runner_html)
        self.assertIn("standardDeviceSuite?.destroy()", runner_html)


if __name__ == "__main__":
    unittest.main()
