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


with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as state_dir:
    os.environ["XDG_STATE_HOME"] = state_dir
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
    config.write_text(json.dumps(dict(disabledImages=dict(input='арт', output='www', watch=True),
                                      tray=False, liveReload=False)))
    run('--check-config')
    run('--once')
    run('--task', 'images', success=False)
    assert not (root / 'www').exists()
    configure()
    run('--once')
    assert (out / 'лист.png').is_file() and (out / 'лист-thumb.png').is_file()
    assert not target.exists()
    central, = Path(state_dir).glob('swatch/images/*/.swatch-images-*.json')
    assert not list(root.glob('.swatch-images-*.json'))
    legacy = root / central.name
    contents = central.read_bytes()
    central.rename(legacy)
    alternate = root / '.swatch-images-0123456789abcdef.json'
    alternate.write_bytes(contents)
    stamp = (out / 'лист.png').stat().st_mtime_ns
    config.write_text(json.dumps(dict(disabledImages=dict(input='арт', output='www'),
                                      tray=False, liveReload=False)))
    run('--check-config')
    assert legacy.exists() and alternate.exists() and not central.exists()
    run('--once')
    assert not legacy.exists() and not alternate.exists()
    assert central.read_bytes() == contents
    assert central.with_name(alternate.name).read_bytes() == contents
    configure()
    run('--task', 'images')
    assert (out / 'лист.png').stat().st_mtime_ns == stamp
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

with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as state_dir:
    os.environ["XDG_STATE_HOME"] = state_dir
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

# Preview uses the unsaved settings and must not create the destination or cache.
with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as state_dir:
    os.environ["XDG_STATE_HOME"] = state_dir
    import shutil
    root = Path(d)
    config = root / 'swatch.json'
    binary = Path(os.environ.get('SWATCH_BINARY', repo / 'build/swatch')).resolve()
    command = [binary, '-c', config]
    runtime = binary.parent / 'autoprefixer'
    node = runtime / 'node'
    source = root / 'арт/gallery/Photo.PNG'
    source.parent.mkdir(parents=True)
    source.write_bytes(fixture)
    out = root / 'www/gallery'
    rules = {'арт/gallery': 'webp'}

    def snapshot():
        return {p.relative_to(root): (p.stat().st_mtime_ns, p.read_bytes() if p.is_file() else None)
                for p in root.rglob('*')}

    def preview():
        before = snapshot()
        result = subprocess.run([node if node.exists() else shutil.which('node'), runtime / 'images.cjs', '--preview'],
                                input=json.dumps(json.loads(config.read_text())['images']), cwd=root,
                                text=True, capture_output=True, check=True, timeout=20)
        assert snapshot() == before
        return {(action, name) for action, name, reason in map(json.loads, result.stdout.splitlines())}

    configure(convertFolders=rules)
    assert len(preview()) == 4 and not out.exists()
    run('--once')
    assert not preview()
    central, = Path(state_dir).glob('swatch/images/*/.swatch-images-*.json')
    legacy = root / central.name
    central.rename(legacy)
    assert not preview() and legacy.exists() and not central.exists()
    run('--task', 'images')
    assert not legacy.exists() and central.exists()
    initial = set(out.iterdir())
    lower = {'арт/gallery': {'name': 'lower', 'extension': 'lower'}}
    configure(convertFolders=rules, caseFolders=lower, removeStale=True)
    assert all(action == 'Создать' for action, name in preview())
    run('--once')
    assert initial <= set(out.iterdir())
    edited = out / 'Photo-thumb.webp'
    edited.write_bytes(b'manual')
    configure(convertFolders=rules, caseFolders=lower, removeRenamed=True)
    plan = preview()
    assert ('Сохранить', 'gallery/Photo-thumb.webp') in plan
    assert {name for action, name in plan if action == 'Удалить'} == {
        'gallery/Photo.PNG', 'gallery/Photo.webp', 'gallery/Photo-thumb.PNG'}
    run('--once')
    assert set(out.iterdir()) & initial == {edited}
    assert edited.read_bytes() == b'manual'
    assert source.read_bytes() == fixture
    source.unlink()
    assert not preview()
    configure(removeMissing=True, exclude=['gallery'])
    assert not preview()
    configure(removeMissing=True)
    source.parent.rename(root / 'offline')
    assert not preview()
    (root / 'offline').rename(source.parent)
    assert len([a for a, _ in preview() if a == 'Удалить']) == 3
    run('--once')
    assert set(out.iterdir()) == {edited, out / 'photo.png'}
    for option in ['removeRenamed', 'removeMissing']:
        configure(**{option: 'true'})
        run('--check-config', success=False)
    print('Image preview and cleanup OK')

    # A symlink replacing a missing source must never be treated as a deletion.
    edited = edited.rename(out / "manual.webp")
    source.write_bytes(fixture)
    configure(convertFolders=rules, removeMissing=True)
    run('--once')
    source.unlink()
    source.symlink_to(repo / 'doc/help-2.png')
    assert not preview()
    run('--once')
    assert (out / 'Photo.webp').exists()
    source.unlink()
    # A manual replacement or a link in the output must not be unlinked.
    (out / 'Photo.webp').unlink()
    (out / 'Photo.webp').symlink_to(edited)
    run('--once')
    assert (out / 'Photo.webp').is_symlink() and edited.read_bytes() == b'manual'
print('Image symlinks OK')

with tempfile.TemporaryDirectory() as d, tempfile.TemporaryDirectory() as state_dir:
    os.environ["XDG_STATE_HOME"] = state_dir
    root = Path(d)
    config = root / 'swatch.json'
    command = [binary, '-c', config]
    src = root / 'арт'
    src.mkdir()
    (src / 'Photo.PNG').write_bytes(fixture)
    svg = src / 'Map.SVG'
    vector = b'''<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 10 10">
    <!-- generated by test -->
    <title>Map</title><defs><path id="pin" d="M0 0L2 3"/></defs>
    <use href="#pin"/>
    </svg>'''
    svg.write_bytes(vector)
    variants = [dict(size=64, suffix='-sm'), dict(size=240, suffix='_каталог')]
    rules = {'арт': 'webp'}
    configure(thumbnail=0, thumbnails=variants, convertFolders=rules)
    assert len(preview()) == 6
    run('--once')
    dest = root / 'www'
    assert not (dest / svg.name).exists()
    configure(thumbnail=0, thumbnails=variants, convertFolders=rules, optimizeSvg=True)
    assert preview() == {('Создать', 'Map.SVG')}
    run('--once')
    assert not preview()
    result = (dest / svg.name).read_bytes()
    assert svg.read_bytes() == vector and len(result) < len(vector)
    assert all(token in result for token in [b'viewBox=', b'id="pin"', b'href="#pin"', b'<title>Map</title>'])
    assert len(list(dest.iterdir())) == 7
    for variant in variants:
        base = 'Photo' + variant['suffix']
        data = (dest / (base + '.PNG')).read_bytes()
        assert max(int.from_bytes(data[i:i+4], 'big') for i in [16,20]) == variant['size']
        assert (dest / (base + '.webp')).is_file()
    configure(thumbnail=0, thumbnails=variants[:1], convertFolders=rules, removeStale=True)
    assert len(preview()) == 2
    run('--once')
    assert not (dest / 'Photo_каталог.PNG').exists() and (dest / 'Photo-sm.PNG').exists()
    assert (dest / svg.name).read_bytes() == result
    for bad in [dict(thumbnails='bad'), dict(thumbnails=[None]), dict(optimizeSvg='yes'),
                dict(thumbnails=[dict(size=0, suffix='-a')]),
                dict(thumbnails=[dict(size=42, suffix='../bad')]),
                dict(thumbnails=[*variants, dict(size=60, suffix='-SM')])]:
        configure(thumbnail=0, **bad)
        run('--check-config', success=False)
    configure(thumbnail=0, thumbnails=variants)
    (src / 'Photo-sm.PNG').write_bytes(fixture)
    run('--once', success=False)
    (src / 'Photo-sm.PNG').unlink()
    svg.write_text('<svg><broken></svg>')
    configure(thumbnail=0, optimizeSvg=True, removeStale=True)
    run('--once', success=False)
    assert (dest / svg.name).read_bytes() == result and (dest / 'Photo-sm.PNG').exists()
print('Multiple thumbnails and SVG OK')
