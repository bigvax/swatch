"""Check the actual SSE events emitted by the Linux or Windows watcher."""
import http.client
import json
import select
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

binary = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else Path(__file__).resolve().parents[1] / "build/swatch"


def exercise(mode):
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        site = root / "www"
        site.mkdir()
        scss = site / "main.scss"
        css = site / "other.css"
        template = site / "page.tpl"
        scss.write_text("body { color: red; }")
        css.write_text("body{}")
        template.write_text("before")
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            port = sock.getsockname()[1]
        live = dict(staticRoot="www", watch="www", port=port, extensions=[".css", ".scss", ".tpl"])
        if mode:
            live["cssMode"] = mode
        settings = dict(tray=False, notifications=False, errorNotifications=False,
                        watch="www", targets={"www/main.scss": "www/main.css"}, liveReload=live)
        config = root / "swatch.json"
        config.write_text(json.dumps(settings))
        cmd = [binary, "-c", config]
        if mode == 'invalid':
            assert subprocess.run([*cmd, '--check-config']).returncode != 0
            return
        # Keep the compiler diagnostics so a slow runner cannot race the repair.
        log = root / "watcher.log"
        with log.open("wb") as output:
            proc = subprocess.Popen(cmd, stdout=output, stderr=subprocess.STDOUT)
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=6)
        try:
            for _ in range(200):
                assert proc.poll() is None
                if (site / "main.css").is_file():
                    break
                time.sleep(.05)
            else:
                raise TimeoutError("Initial SCSS build")
            time.sleep(.45)
            conn.request("GET", "/__swatch/events?")
            stream = conn.getresponse()
            assert stream.readline().startswith(b":")
            assert stream.readline().strip() == b""

            def expect(kind):
                lines = [stream.readline().strip() for _ in range(4)]
                assert lines[1] == b"event: " + kind, (mode, kind, lines)

            css.write_text("body{background:green}")
            expect(b"css" if mode == 'styles' else b"soft")
            scss.write_text("body {color: blue;}")
            expect(b"soft" if mode == 'page' else b"css")
            template.write_text("changed")
            css.write_text("body{padding:1em}")
            expect(b"soft")
            scss.write_text("body{color:orange}")
            template.write_text("changed again")
            expect(b"soft")
            # No extra CSS event after the mixed batch.
            time.sleep(.55)
            css.write_text("body{margin:0}")
            expect(b"css" if mode == 'styles' else b"soft")
            scss.write_text("body { color: ")
            failed = "Error: Сборка SCSS" if sys.platform == "win32" else "Ошибка сборки:"
            for _ in range(200):
                if failed.encode() in log.read_bytes():
                    break
                assert proc.poll() is None
                time.sleep(.05)
            else:
                raise TimeoutError("Missing Sass failure diagnostic")
            assert not select.select([conn.sock], [], [], .8)[0], "Unexpected reload on Sass failure"
            scss.write_text("body { color: purple; }")
            expect(b"soft" if mode == 'page' else b"css")
            stream.close()
            print("Live Reload mode OK", mode or "legacy")
        except Exception:
            print(log.read_text(encoding="utf-8", errors="replace"), file=sys.stderr)
            raise
        finally:
            conn.close()
            proc.terminate()
            proc.wait(timeout=8)


for choice in (None, "auto", "styles", "page", "invalid"):
    exercise(choice)
