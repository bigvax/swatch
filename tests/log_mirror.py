"""Two simultaneous Swatch output streams must preserve all complete lines."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import subprocess
import tempfile

mirror = Path(__file__).resolve().parents[1] / 'build/swatch-log'
with tempfile.TemporaryDirectory() as root:
    log = Path(root) / 'Проект.log'
    config = Path(root) / 'swatch.json'
    config.write_text('{"logMaxMiB":1, "logArchives":3}')
    archives = Path(str(log) + '.archives')

    def send(prefix):
        data = b''.join(f'{prefix}-{i:05d}'.encode().ljust(199, b'.') + b'\n' for i in range(7500))
        proc = subprocess.run([mirror, '--mirror', log, config], input=data, capture_output=True,
                              timeout=30, check=True)
        assert proc.stdout == data and not proc.stderr, proc.stderr
        return data

    with ThreadPoolExecutor(2) as pool:
        expected = b''.join(pool.map(send, ['stdout', 'stderr']))
    files = [archives / '2.log', archives / '1.log', log]
    assert all(0 < file.stat().st_size <= 1024 * 1024 for file in files)
    assert sorted(b''.join(file.read_bytes() for file in files).splitlines()) == sorted(expected.splitlines())
    print("Concurrent stdout and stderr OK")
