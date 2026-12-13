"""Linux integration test. Run after building Swatch."""
import http.client
import http.server
import json
import re
import socket
import subprocess
import tempfile
import threading
import time
from contextlib import contextmanager
from pathlib import Path
from urllib.parse import quote

binary = Path(__file__).resolve().parents[1] / "build/swatch"


def request(path, method="GET", headers=None):
    with_http = http.client.HTTPConnection("127.0.0.1", port, timeout=4)
    try:
        with_http.request(method, path, headers=headers or {})
        r = with_http.getresponse()
        return r.status, r.headers, r.read()
    finally:
        with_http.close()


@contextmanager
def running():
    config.write_text(json.dumps(settings))
    proc = subprocess.Popen([binary, "-c", config])
    try:
        for _ in range(100):
            assert proc.poll() is None
            try:
                if request("/__swatch/client.js")[0] == 200:
                    break
            except ConnectionRefusedError:
                time.sleep(.05)
        else:
            raise TimeoutError("Live Reload startup")
        yield
    finally:
        proc.terminate()
        proc.wait(timeout=5)


with tempfile.TemporaryDirectory() as folder:
    root = Path(folder)
    site = root / "сайт"
    (site / "docs").mkdir(parents=True)
    (site / "docs/index.html").write_text("nested")
    (site / "index.html").write_text("<body>hello</body>")
    (site / "файл.css").write_text("body{}")
    (root / "secret.txt").write_text("private")
    (site / "link.txt").symlink_to(root / "secret.txt")
    (site / "outside").symlink_to(root)
    for private in ["index.php", ".private.txt", "swatch.json"]:
        (site / private).write_text("private")
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    config = root / "swatch.json"
    live = dict(staticRoot="сайт", port=port, watch="сайт", extensions=[".html", ".css"])
    settings = dict(name="Static", tray=False, notifications=False, liveReload=live)
    with running():
        status, headers, html = request("/?preview=1")
        assert status == 200 and html.count(b'/__swatch/client.js') == 1 and html.endswith(b'</script></body>')
        status, headers, payload = request("/", "HEAD")
        assert status == 200 and not payload and int(headers["Content-Length"]) == len(html)
        assert request("/docs?q=1")[1]["Location"] == "/docs/?q=1"
        assert request("/docs/")[2].startswith(b"nested")
        status, headers, css = request("/" + quote("файл.css") + "?v=42")
        assert status == 200 and headers.get_content_type() == "text/css" and css == b"body{}"
        for path in ["index.php", ".private.txt", "swatch.json", "link.txt", "outside/secret.txt",
                     "../secret.txt", "%2e%2e/secret.txt", "..%5csecret.txt", "missing.png", "index.html%00.php"]:
            assert request("/" + path)[0] in (400, 404), path
        assert request("/", "POST")[0] == 405
        assert request("/", headers={"Host":"invalid.example"})[0] == 403
        revision = re.search(rb'data-revision="(\d+)"', html)[1].decode()
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
        conn.request("GET", "/__swatch/events?" + revision)
        stream = conn.getresponse()
        assert stream.readline().startswith(b":")
        (site / "index.html").write_text("<body>changed</body>")
        assert any(stream.readline().strip() == b"event: soft" for _ in range(6))
        stream.close()
        conn.close()
    with http.server.ThreadingHTTPServer(("127.0.0.1", 0), lambda *args:
            http.server.SimpleHTTPRequestHandler(*args, directory=site)) as origin:
        threading.Thread(target=origin.serve_forever, daemon=True).start()
        live["proxy"] = f"http://127.0.0.1:{origin.server_port}"
        config.write_text(json.dumps(settings))
        assert subprocess.run([binary,"--check-config","-c",config]).returncode != 0
        del live["staticRoot"]
        settings.update(watch=".", targets={"main.scss":"main.css"})
        (root / "main.scss").write_text("body { color: red }")
        with running():
            assert b"changed<script" in request("/")[2]
        (site / "cluebook-old").write_text("proxy")
        (site / "cluebook").mkdir()
        (site / "cluebook/private.txt").write_text("proxy only")
        (site / "docs/index.html").write_text("<body>local</body>")
        live["staticRoutes"] = {"/cluebook/":"сайт/docs", "/cluebook/sub/":"сайт"}
        del settings["targets"]
        with running():
            assert b"changed<script" in request("/")[2]
            assert b"local<script" in request("/cluebook/?a=1")[2]
            assert request("/cluebook?a=1")[1]["Location"] == "/cluebook/?a=1"
            assert request("/cluebook-old")[2] == b"proxy"
            assert request("/cluebook/private.txt")[0] == 404
            assert request("/cluebook/../index.html")[0] == 404
            assert request("/cluebook/index.html","POST")[0] == 405
            assert b"changed<script" in request("/cluebook/sub/")[2]
            assert b"local<script" in request("/%63luebook/")[2]
        for path in ["/", "/__swatch/", "/cluebook", "/../oops"]:
            live["staticRoutes"][path] = "сайт"
            config.write_text(json.dumps(settings))
            assert subprocess.run([binary,"--check-config","-c",config]).returncode != 0
            del live["staticRoutes"][path]
        address = live.pop("proxy")
        live["staticRoot"] = "сайт/docs"
        live["proxyRoutes"] = {"/api/": address + "/", "/cluebook/private.txt": address}
        (site / "api").mkdir()
        (site / "api/item.txt").write_text("backend")
        with running():
            assert b"local<script" in request("/")[2]
            assert request("/api/item.txt?q=1")[2] == b"backend"
            assert request("/cluebook/private.txt")[2] == b"proxy only"
            assert request("/api-other/item.txt")[0] == 404
        del live["staticRoot"]
        live["proxy"] = "http://127.0.0.1:1"
        with running():
            assert request("/api/item.txt")[2] == b"backend"
            assert b"local<script" in request("/cluebook/")[2]
        for path, url in [("/cluebook", address), ("/bad/", "file:///"),
                          ("/loop/", f"http://localhost:{port}"), ("/bad/", address + "/sub/")]:
            live["proxyRoutes"] = {path: url}
            config.write_text(json.dumps(settings))
            assert subprocess.run([binary, "--check-config", "-c", config]).returncode != 0
        origin.shutdown()
print("Static site, Live Reload and proxy OK")
