"""Cross-platform migration regression tests; no image codecs needed."""
from pathlib import Path
import hashlib
import json
import os
import subprocess
import sys
import tempfile

node = str(Path(sys.argv[1]).resolve()) if len(sys.argv) > 1 else 'node'
script = str(Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else
             Path(__file__).resolve().parents[1] / 'src/autoprefixer/images.cjs')

def run(project, success=True):
    result = subprocess.run([node, script, '--migrate'], cwd=project,
                            env=env, capture_output=True, timeout=30)
    assert (result.returncode == 0) == success, (result.stdout, result.stderr)

def location(project):
    canonical = str(project.resolve())
    if os.name == 'nt':
        canonical = canonical.lower()
    return state / ('Swatch' if os.name == 'nt' else 'swatch') / 'images' / hashlib.sha256(canonical.encode()).hexdigest()

with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp).resolve()
    state = base / 'data'
    env = dict(os.environ, XDG_STATE_HOME=str(state), LOCALAPPDATA=str(state))
    a, b = base / 'проект A', base / 'проект B'
    a.mkdir()
    b.mkdir()
    name = '.swatch-images-8124ef15936e6268.json'
    other = '.swatch-images-0123456789abcdef.json'
    data = json.dumps({'photo.png': dict(input='art', rel='photo.png',
                      digest='a'*64, signature='b'*64)}).encode()
    (a / name).write_bytes(data)
    (a / other).write_bytes(b'{}')
    (b / name).write_bytes(b'{}')
    (a / '.swatch-images-not-a-manifest.json').write_bytes(b'untouched')
    run(a)
    run(b)
    aa, bb = location(a), location(b)
    assert (aa / name).read_bytes() == data
    assert (aa / other).read_bytes() == b'{}'
    assert (bb / name).read_bytes() == b'{}'
    assert not (a / name).exists() and not (a / other).exists() and not (b / name).exists()
    assert (a / '.swatch-images-not-a-manifest.json').read_bytes() == b'untouched'
    # Interrupted migration with an identical copy is safe and idempotent.
    (a / name).write_bytes(data)
    run(a)
    run(a)
    assert not (a / name).exists()
    # Never overwrite differing state or delete an invalid legacy record.
    (a / name).write_bytes(b'{}')
    (a / other).write_bytes(b'not json')
    run(a, False)
    assert (a / name).read_bytes() == b'{}'
    assert (a / other).read_bytes() == b'not json'
    assert (aa / name).read_bytes() == data and (aa / other).read_bytes() == b'{}'
    # A destination that cannot be created also leaves the original untouched.
    (b / name).write_bytes(data)
    (bb / name).unlink()
    bb.rmdir()
    bb.write_bytes(b'blocked')
    run(b, False)
    assert (b / name).read_bytes() == data
    if os.name != 'nt':
        (a / other).unlink()
        (a / other).symlink_to(a / name)
        run(a, False)
        assert (a / other).is_symlink()
print('Image state migration OK')
