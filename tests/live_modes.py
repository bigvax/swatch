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


def check_sources():
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder).resolve()
        site = root / "site"
        site.mkdir()
        config = root / "swatch.json"
        settings = dict(name="SourceCheck", projectRoot="site", watch=".",
                        targets={"app.scss": "css/app.css"},
                        javascript=dict(entry="app.js", output="dist/app.js"))
        cmd = [binary, "--check-config", "-c", config]
        config.write_text(json.dumps(settings))
        result = subprocess.run(cmd, capture_output=True)
        assert result.returncode == 1, result
        assert b"SourceCheck" in result.stderr, result.stderr
        for name in ("app.scss", "app.js"):
            path = site / name
            assert str(path).lower().encode() in result.stderr.lower(), result.stderr
            path.touch()
        subprocess.run(cmd, check=True)
        assert not (site / "css").exists() and not (site / "dist").exists()


check_sources()


def check_locked_output():
    # Windows readers normally deny delete sharing. Hold the old CSS until
    # Swatch reports its first failed replacement, then let the retry succeed.
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        (root / "app.scss").write_text(".test { padding: 3px; }")
        css = root / "app.css"
        css.write_text("/* previous */")
        config = root / "swatch.json"
        config.write_text(json.dumps(dict(tray=False, liveReload=False, cssProcessor="none",
                                          targets={"app.scss": "app.css"})))
        log = root / "errors.log"
        with log.open("wb") as errors, css.open("rb") as reader:
            proc = subprocess.Popen([binary, "--once", "-c", config], stderr=errors)
            try:
                deadline = time.monotonic() + 20
                while not log.stat().st_size and proc.poll() is None and time.monotonic() < deadline:
                    time.sleep(.01)
                assert reader.read() == b"/* previous */"
                reader.close()
                assert proc.wait(timeout=10) == 0, log.read_bytes()
                assert b"app.css" in log.read_bytes(), "replacement was not exercised"
                assert "3px" in css.read_text()
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()
        print("Locked CSS replacement OK")


if sys.platform == "win32":
    check_locked_output()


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

def scss_trees(extra):
    """Independent input folders, overlapping roots, imports, and optional watch."""
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        project = root / "project"
        front = project / "www" / "assets" / "scss"
        back = project / "www" / "backend" / "assets" / "scss"
        external = root / "outside project"
        shared = project / "shared"
        for directory in (front, back / "parts", external, shared):
            directory.mkdir(parents=True)
        main = front / "main.scss"
        admin = back / "backend.scss"
        partial = back / "parts" / "_color.scss"
        nested = back / "parts" / "nested.scss"
        outside = external / "outside.scss"
        palette = shared / "_palette.scss"
        palette.write_text("$color: red;")
        main.write_text('.front { color: red; }' if extra != "shared" else
                        '@use "../../../shared/palette"; .front { color: palette.$color; }')
        admin.write_text('@use "parts/color"; .backend { color: color.$color; }')
        partial.write_text("$color: red;")
        nested.write_text(".nested { color: red; }")
        outside.write_text(".outside { color: red; }")
        main_css = project / "www" / "assets" / "css" / "main.css"
        back_css = project / "www" / "backend" / "assets" / "css" / "backend.css"
        nested_css = project / "nested.css"
        outside_css = project / "outside.css"
        settings = dict(projectRoot="project", tray=False, notifications=False,
                        errorNotifications=False, cssProcessor="none",
                        targets={
                            main.relative_to(project).as_posix(): main_css.relative_to(project).as_posix(),
                            admin.relative_to(project).as_posix(): back_css.relative_to(project).as_posix(),
                            nested.relative_to(project).as_posix(): nested_css.name,
                            outside.as_posix(): outside_css.name,
                        })
        if extra is not None:
            settings["watch"] = extra
        # Exclude an existing tree and a directory that will be created later.
        # The similar prefix archive-active must still be observed.
        archive = back / "archive"
        archive.mkdir()
        ignored = archive / "ignored.scss"
        ignored.write_text(".ignored {color: red;}")
        future = back / "future"
        settings["scssExclude"] = [
            archive.relative_to(project).as_posix(),
            future.as_posix(),
        ]
        config = root / "swatch.json"
        config.write_text(json.dumps(settings))
        cmd = [binary, "-c", config]
        assert subprocess.run([*cmd, "--check-config"]).returncode == 0
        log = root / "scss.log"
        with log.open("wb") as output:
            proc = subprocess.Popen(cmd, stdout=output, stderr=subprocess.STDOUT)

        def wait_css(path, expected):
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline:
                assert proc.poll() is None
                try:
                    if expected in path.read_text(encoding="utf-8"):
                        return
                except FileNotFoundError:
                    pass  # The initial build or an atomic replacement is pending.
                except PermissionError:
                    # Windows may lock the output briefly while Swatch replaces it.
                    if sys.platform != "win32" or time.monotonic() >= deadline:
                        raise
                time.sleep(.05)
            raise TimeoutError(f"{path}: expected {expected}")

        try:
            for path in (main_css, back_css, nested_css, outside_css):
                wait_css(path, "red")
            time.sleep(.5)
            before = main_css.stat().st_mtime_ns
            ignored.write_text(".ignored {color: blue;}")
            (archive / "deep").mkdir()
            (archive / "deep" / "ignored.scss").write_text("invalid Sass")
            future.mkdir()
            (future / "ignored.scss").write_text("invalid Sass")
            time.sleep(1.3)
            assert main_css.stat().st_mtime_ns == before, "Excluded folder triggered compilation"
            # Verify directory-prefix matching does not exclude a sibling.
            active = back / "archive-active"
            active.mkdir()
            (active / "extra.scss").write_text(".extra {}")
            deadline = time.monotonic() + 20
            while main_css.stat().st_mtime_ns == before:
                assert proc.poll() is None
                if time.monotonic() >= deadline:
                    raise TimeoutError("Non-excluded sibling not observed")
                time.sleep(.05)
            time.sleep(.5)
            # A direct edit of the backend entry must rebuild even when the
            # explicitly configured watch directory only covers the frontend.
            admin.write_text('@use "parts/color"; .backend { color: color.$color; padding: 3px; }')
            wait_css(back_css, "3px")
            time.sleep(.5)
            # Atomic replacement, including a nested partial imported by Sass.
            temporary = partial.with_suffix(".tmp")
            temporary.write_text("$color: rebeccapurple;")
            # Windows can briefly deny rename while Sass or the filesystem
            # scanner has the old file open. Real editors retry such saves.
            deadline = time.monotonic() + 5
            while True:
                try:
                    temporary.replace(partial)
                    break
                except PermissionError:
                    if sys.platform != "win32" or time.monotonic() >= deadline:
                        raise
                    time.sleep(.05)
            wait_css(back_css, "rebeccapurple")
            time.sleep(.5)
            outside.write_text(".outside { color: chartreuse; }")
            wait_css(outside_css, "chartreuse")
            time.sleep(.5)
            nested.write_text(".nested { color: goldenrod; }")
            wait_css(nested_css, "goldenrod")
            time.sleep(.5)
            last_build = outside_css.stat().st_mtime_ns
            if extra == "shared":
                palette.write_text("$color: dodgerblue;")
                wait_css(main_css, "dodgerblue")
            else:
                main.write_text(".front { color: dodgerblue; }")
                wait_css(main_css, "dodgerblue")
            # The selected CSS may be the first file emitted by a multi-target
            # build. Wait until the final target is published before shutting
            # down; on Windows the Sass child holds the project directory open.
            deadline = time.monotonic() + 20
            while outside_css.stat().st_mtime_ns == last_build:
                assert proc.poll() is None
                if time.monotonic() >= deadline:
                    raise TimeoutError("Final SCSS target was not rebuilt")
                time.sleep(.05)
            time.sleep(.35)
            print("SCSS input trees OK:", repr(extra))
        except Exception:
            print(log.read_text(encoding="utf-8", errors="replace"), file=sys.stderr)
            raise
        finally:
            if sys.platform == "win32" and proc.poll() is None:
                # Ask the watcher to exit normally, releasing QFileSystemWatcher
                # handles before TemporaryDirectory removes the project.
                try:
                    subprocess.run([*cmd, "--stop"], timeout=5, check=True,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                    proc.wait(timeout=8)
                except (subprocess.SubprocessError, OSError):
                    proc.terminate()
                    proc.wait(timeout=8)
            elif proc.poll() is None:
                proc.terminate()
                proc.wait(timeout=8)


for watch in ("www/assets/scss", "shared", "", None):
    scss_trees(watch)
