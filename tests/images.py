"""After make and make autoprefixer-runtime, run with python3 tests/images.py."""
from pathlib import Path
import json
import os
import subprocess
import tempfile
import time

repo = Path(__file__).resolve().parents[1]
fixture = (repo / 'doc/help-2.png').read_bytes()


def run(*args, success=True):
    p = subprocess.run([*command, *args], capture_output=True, timeout=30)
    assert (p.returncode == 0) == success, (p.stdout, p.stderr)
    return p.stdout


def configure(**changes):
    settings = dict(input='арт', output='www', width=300, thumbnail=80,
                    exclude=['drafts'])
    settings.update(changes)
    config.write_text(json.dumps(dict(images=settings, tray=False, liveReload=False, notifications=False)))


def wait_for(test):
    for _ in range(100):
        if test():
            return
        time.sleep(.1)
    raise AssertionError("watch timeout")


with tempfile.TemporaryDirectory() as d:
    root = Path(d)
    config = root / 'swatch.json'
    command = [os.environ.get('SWATCH_BINARY', repo / 'build/swatch'), '-c', config]
    folder = root / 'арт/книга'
    folder.mkdir(parents=True)
    original = folder / 'лист.png'
    original.write_bytes(fixture)
    (root / 'арт/drafts').mkdir()
    (root / 'арт/drafts/skip.png').write_bytes(fixture)
    out = root / 'www/книга'
    target = out / 'лист.webp'
    nested = folder / 'вложенная'
    nested.mkdir()
    other = root / 'арт/книга-2'
    other.mkdir()
    for path in [nested, other, root / 'арт']:
        (path / 'Файл.PNG').write_bytes(fixture)
    configure()
    run('--once')
    assert (out / 'лист.png').is_file() and (out / 'лист-thumb.png').is_file()
    assert not target.exists()
    configure(format='webp')
    run('--task', 'images')
    assert not target.exists()
    rules = {'арт/книга':'webp-lossless', 'арт/книга-2':'original'}
    configure(convertFolders=rules)
    run('--once')
    for path in [out / 'вложенная', root / 'www/книга-2', root / 'www']:
        assert (path / 'Файл.PNG').is_file() and (path / 'Файл-thumb.PNG').is_file()
        assert not list(path.glob('*.webp'))
    assert (out / 'лист.png').exists()
    assert target.read_bytes()[8:12] == b'WEBP'
    assert (out / 'лист-thumb.webp').exists()
    assert not (root / 'www/drafts').exists()
    stamp = target.stat().st_mtime_ns
    run('--task', 'images')
    assert target.stat().st_mtime_ns == stamp
    target.write_bytes(b'edited')
    run('--once', success=False)
    assert target.read_bytes() == b'edited'
    target.unlink()
    configure(convertFolders={'арт/книга':'avif'})
    run('--once')
    assert b'ftypavif' in (out / 'лист.avif').read_bytes()[:32]
    old_avif = (out / 'лист.avif').read_bytes()
    configure(convertFolders={})
    (folder / 'новый.png').write_bytes(fixture)
    run('--task', 'images')
    assert (out / 'новый.png').exists() and not (out / 'новый.avif').exists()
    assert (out / 'лист.avif').read_bytes() == old_avif
    configure(format='original')
    run('--once')
    assert (out / 'лист.png').is_file()
    assert original.read_bytes() == fixture
    foreign = out / 'unrelated.webp'
    foreign.write_bytes(b'unmanaged')
    edited = out / 'лист-thumb.avif'
    edited.write_bytes(b'manual edit')
    configure(removeStale=True, thumbnail=0)
    (folder / 'broken.png').write_bytes(b'invalid')
    run('--once', success=False)
    assert (out / 'лист.avif').exists()
    (folder / 'broken.png').unlink()
    configure(removeStale=True, thumbnail=0, exclude=['книга'])
    run('--once')
    assert (out / 'лист.avif').exists()
    configure(removeStale=True, thumbnail=0)
    run('--once')
    assert not (out / 'лист.avif').exists()
    assert not (out / 'лист-thumb.png').exists()
    assert not (out / 'лист-thumb.webp').exists()
    assert original.read_bytes() == fixture and (out / 'лист.png').is_file()
    assert foreign.read_bytes() == b'unmanaged' and edited.read_bytes() == b'manual edit'
    for bad in [dict(removeStale='true'), dict(convertFolders={'арт/../www':'webp'}), dict(convertFolders={'арт2':'avif'}),
                dict(convertFolders={'арт':'bad'}), dict(convertFolders=['арт']),
                dict(output='арт'), dict(output='../outside'), dict(output='арт/inside'),
                dict(width=-1), dict(quality=105), dict(exclude=['../x'])]:
        configure(**bad)
        run('--check-config', success=False)
    configure(convertFolders=rules)
    proc = subprocess.Popen(command)
    try:
        wait_for(target.exists)
        new = folder / 'обложка.png'
        new.write_bytes(fixture)
        cover = out / 'обложка.webp'
        wait_for(cover.exists)
        old = cover.read_bytes()
        new.write_bytes((repo / 'doc/help-1.png').read_bytes())
        wait_for(lambda: cover.read_bytes() != old)
    finally:
        proc.terminate()
        proc.wait(timeout=5)
print('Images OK')

with tempfile.TemporaryDirectory() as d:
    root = Path(d)
    config = root / "swatch.json"
    command = [os.environ.get("SWATCH_BINARY", repo / "build/swatch"), "-c", config]
    folder = root / "арт/Книга"
    (folder / "Parts").mkdir(parents=True)
    source = folder / "ЛИСТ_два-03.PNG"
    source.write_bytes(fixture)
    (folder / "Parts/TEST.PNG").write_bytes(fixture)
    out = root / "www/Книга"

    def use_case(name, extension, **options):
        configure(caseFolders={"арт/Книга": dict(name=name, extension=extension, **options)})

    use_case("lower", "lower")
    run("--once")
    assert (out / "лист_два-03.png").exists()
    assert (out / "лист_два-03-thumb.png").exists()
    assert (out / "Parts/TEST.PNG").exists()
    assert source.read_bytes() == fixture
    use_case("words", "first", separators="_-")
    run("--task", "images")
    assert (out / "Лист_Два-03.Png").exists()
    use_case("upper", "lower", skipMixed=True)
    run("--once")
    assert (out / "ЛИСТ_два-03.png").exists()
    use_case("first", "upper")
    run("--once")
    assert (out / "Лист_два-03.PNG").exists()
    use_case("keep", "words")
    run("--check-config", success=False)
    use_case("lower", "lower")
    (folder / "Photo.PNG").write_bytes(fixture)
    (folder / "photo.png").write_bytes(fixture)
    if len(list(folder.glob("*hoto.*"))) == 2:
        run("--once", success=False)
        assert not (out / "photo.png").exists()
print("Image case OK")
