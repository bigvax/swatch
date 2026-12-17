#!/usr/bin/env python3
"""Assemble a portable Swatch ZIP with the DLLs imported by its executables."""

import argparse
import re
import shutil
import subprocess
import tempfile
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZipFile

SYSTEM_DLLS = set("""
advapi32 authz bcrypt bcryptprimitives comdlg32 crypt32 dbghelp d3d9 d3d11 d3d12 dnsapi dwrite dwmapi dxgi gdi32 imm32 mscms
iphlpapi kernel32 mpr msvcrt netapi32 ntdll ole32 oleaut32 psapi rpcrt4 secur32 setupapi
shcore shell32 shlwapi ucrtbase user32 userenv usp10 uxtheme version winhttp
secur32 winmm wldap32 ws2_32 wtsapi32
""".split())


def is_system_dll(name):
    return name.removesuffix(".dll") in SYSTEM_DLLS or name.startswith(("api-ms-win-", "ext-ms-win-"))


def imported_dlls(program, objdump):
    output = subprocess.check_output([objdump, "-p", str(program)], text=True)
    return [name.lower() for name in re.findall(r"DLL Name:\s*(\S+)", output)]


def add_runtime(executables, qt, package, objdump, lightning):
    plugins = qt / "share/qt6/plugins"
    paths = ["platforms/qwindows.dll", "styles/qmodernwindowsstyle.dll",
             "imageformats/qsvg.dll", "iconengines/qsvgicon.dll"]
    for name in paths:
        source = plugins / name
        if not source.is_file() and name.startswith("styles/"):
            continue
        target = package / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, target)
        executables.append(source)

    candidates = {path.name.lower(): path for path in (qt / "bin").glob("*.dll")}
    candidates[lightning.name.lower()] = lightning
    added = set()
    while executables:
        program = executables.pop()
        for name in imported_dlls(program, objdump):
            if name in added or is_system_dll(name):
                continue
            if name not in candidates:
                raise RuntimeError(f"{program.name}: отсутствует {name}")
            source = candidates[name]
            shutil.copy2(source, package / source.name)
            added.add(name)
            executables.append(source)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qt", type=Path, required=True, help="каталог MINGW64")
    parser.add_argument("--sass", type=Path, required=True, help="распакованный Windows Dart Sass")
    parser.add_argument("--node", type=Path, required=True, help="распакованный Windows Node.js x64")
    parser.add_argument("--build", type=Path, default=Path("build/windows"))
    parser.add_argument("--autoprefixer", type=Path, default=Path("build/autoprefixer"),
                        help="каталог после make autoprefixer-runtime")
    parser.add_argument("--lightning", type=Path, default=Path("src/vendor/lib/lightningcss_c_bindings.dll"),
                        help="библиотека C bindings Lightning CSS для Windows")
    parser.add_argument("--objdump", default="objdump")
    parser.add_argument("archive", type=Path)
    args = parser.parse_args()
    repo = Path(__file__).resolve().parent.parent
    args.archive.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as staging:
        package = Path(staging) / "Swatch"
        runtime = package / "runtime"
        runtime.mkdir(parents=True)
        for name in ("Swatch-Tray.exe", "swatch.exe"):
            launcher = args.build / "launcher" / name
            for dll in imported_dlls(launcher, args.objdump):
                if not is_system_dll(dll):
                    raise RuntimeError(f"{launcher.name}: лаунчер требует {dll}")
            shutil.copy2(launcher, package / name)
        executables = []
        for name in ("Swatch-Tray.exe", "swatch.exe", "swatch-settings.exe", "swatch-log.exe"):
            source = args.build / name
            shutil.copy2(source, runtime / name)
            executables.append(source)
        for name in ("gspawn-win64-helper.exe", "gspawn-win64-helper-console.exe"):
            helper = args.qt / "bin" / name
            shutil.copy2(helper, runtime / name)
            executables.append(helper)
        dart = args.sass / "src"
        executables.append(dart / "dart.exe")
        node = args.node / "node.exe"
        executables.append(node)
        executables.append(args.autoprefixer / "node_modules" / "@esbuild" / "win32-x64" / "esbuild.exe")
        add_runtime(executables, args.qt, runtime, args.objdump, args.lightning)
        autoprefixer = runtime / "autoprefixer"
        shutil.copytree(args.autoprefixer / "node_modules", autoprefixer / "node_modules",
                        ignore=shutil.ignore_patterns(".bin", ".package-lock.json"))
        shutil.copy2(args.autoprefixer / "runner.cjs", autoprefixer)
        shutil.copy2(args.autoprefixer / "javascript.cjs", autoprefixer)
        shutil.copy2(args.autoprefixer / "images.cjs", autoprefixer)
        shutil.copy2(node, autoprefixer)
        (runtime / "dart-sass/src").mkdir(parents=True)
        for name in ("dart.exe", "sass.snapshot", "LICENSE"):
            shutil.copy2(dart / name, runtime / "dart-sass/src" / name)
        icons = repo / "src/icons"
        shutil.copytree(icons / "breeze", runtime / "icons/breeze")
        for name in ("icon.svg", "icon.png", "swatch-log.svg", "swatch-log.png",
                     "swatch-settings.svg", "swatch-settings.png", "swatch-s.svg", "about.svg"):
            shutil.copy2(icons / name, runtime / "icons" / name)
        shutil.copy2(repo / "src/swatch.default.json", runtime / "swatch.default.json")
        shutil.copy2(repo / "doc/WINDOWS.md", package / "README-Windows.md")
        help_dir = runtime / "doc"
        help_dir.mkdir(exist_ok=True)
        for name in ["help.md", *(f"help-{i}.png" for i in range(12))]:
            shutil.copy2(repo / "doc" / name, help_dir / name)
        licenses = package / "licenses"
        shutil.copytree(args.qt / "share/licenses", licenses)
        shutil.copy2(repo / "LICENSE", licenses / "LICENSE")
        shutil.copy2(args.node / "LICENSE", licenses / "Node.js-LICENSE.txt")
        for copyright_file in (args.qt / "share/icu").glob("*/LICENSE"):
            shutil.copy2(copyright_file, licenses / "ICU-LICENSE.txt")
        for name in ("breeze-icons-NOTICE.txt", "LGPL-3.0.txt", "GPL-3.0.txt", "json-c-LICENSE.txt",
                     "lightningcss-NOTICES.txt", "dart-sass-LICENSE.txt", "libevent-LICENSE.txt",
                     "qrcodegen-LICENSE.txt"):
            shutil.copy2(repo / "doc" / name, licenses / name)
        with ZipFile(args.archive, "w", compression=ZIP_DEFLATED, compresslevel=6) as archive:
            for path in sorted(package.rglob("*")):
                if path.is_file():
                    archive.write(path, path.relative_to(staging))


if __name__ == "__main__":
    main()
