#!/usr/bin/env python3
"""Linux x64 build of kanan-mabipro.

Builds the Release or Test configuration with MSVC's v143 cl.exe (x64)
running under Wine, using the Windows SDK headers/libraries fetched by
xwin, and links with lld-link. Project settings and source lists are read
from the .vcxproj files; outputs go to x64/Release or x64/Test (version.dll
with its version.map, Update.exe and Patches.json) and intermediates to
build/linux/.

Run Scripts/linux/setup.sh once to install the compiler and SDK into
${XDG_DATA_HOME:-~/.local/share}/kanan-linux-build (override with
KANAN_TOOLS_DIR).
"""

import argparse
import concurrent.futures
import glob
import os
import shutil
import subprocess
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
BUILD_DIR = Path(os.environ.get("KANAN_BUILD_DIR", REPO_ROOT / "build" / "linux"))
DEFAULT_TOOLS_DIR = Path(os.environ.get("XDG_DATA_HOME", Path.home() / ".local/share")) / "kanan-linux-build"
TOOLS_DIR = Path(os.environ.get("KANAN_TOOLS_DIR", DEFAULT_TOOLS_DIR))
MSVC_ROOT = Path(os.environ.get("KANAN_MSVC_DIR", TOOLS_DIR / "msvc"))
SYSROOT = Path(os.environ.get("KANAN_WINSDK_DIR", TOOLS_DIR / "winsdk"))
NS = {"m": "http://schemas.microsoft.com/developer/msbuild/2003"}


def find_tool(name, dirs=()):
    """Find an executable in an explicit directory, PATH, or common LLVM dirs."""
    names = [name] + [f"{name}-{v}" for v in range(30, 13, -1)]
    for d in dirs:
        for n in names:
            p = Path(d) / n
            if p.is_file() and os.access(p, os.X_OK):
                return p
    for n in names:
        p = shutil.which(n)
        if p:
            return Path(p)
    for d in _llvm_dirs():
        for n in names:
            p = d / n
            if p.is_file() and os.access(p, os.X_OK):
                return p
    return None


def _llvm_dirs():
    dirs = []
    brew = shutil.which("brew")
    if brew:
        for formula in ("llvm", "lld"):
            try:
                prefix = subprocess.check_output(
                    [brew, "--prefix", formula], text=True, stderr=subprocess.DEVNULL
                ).strip()
                if prefix:
                    dirs.append(Path(prefix) / "bin")
            except (subprocess.CalledProcessError, OSError):
                pass
    for pattern in ("/usr/lib/llvm-*/bin", "/usr/lib64/llvm*/bin"):
        dirs.extend(Path(p) for p in sorted(glob.glob(pattern), reverse=True))
    return dirs


def find_wine():
    if os.environ.get("KANAN_WINE"):
        return Path(os.environ["KANAN_WINE"])
    for name in ("wine64", "wine"):
        p = shutil.which(name)
        if p:
            return Path(p)
    # Steam GE-Proton ships a 64-bit Wine that also runs our 32-bit target outputs.
    steam_dirs = [
        Path.home() / ".local/share/Steam/compatibilitytools.d",
        Path.home() / ".steam/steam/compatibilitytools.d",
        Path.home() / ".steam/root/compatibilitytools.d",
    ]
    candidates = []
    for d in steam_dirs:
        candidates.extend(d.glob("GE-Proton*/files/bin/wine64"))
    if candidates:
        return max(candidates, key=lambda p: p.stat().st_mtime)
    return None


def find_cl_exe():
    for base in (MSVC_ROOT / "VC", MSVC_ROOT / "vc"):
        candidates = sorted(base.glob("Tools/MSVC/*/bin/Hostx64/x64/cl.exe"))
        if candidates:
            return candidates[-1]
    return None


def require_tools():
    missing = []

    wine = find_wine()
    if wine is None:
        missing.append(
            "Wine (wine64/wine on PATH, or set KANAN_WINE=/path/to/wine64; "
            "Steam GE-Proton is detected automatically)"
        )

    llvm_bin = os.environ.get("KANAN_LLVM_BIN")
    explicit = (Path(llvm_bin),) if llvm_bin else ()
    llvm_rc = find_tool("llvm-rc", explicit)
    llvm_lib = find_tool("llvm-lib", explicit)
    lld_link = find_tool("lld-link", explicit)
    if llvm_rc is None:
        missing.append("llvm-rc (clang/LLVM tools)")
    if llvm_lib is None:
        missing.append("llvm-lib (clang/LLVM tools)")
    if lld_link is None:
        missing.append("lld-link (LLD linker)")

    cl_exe = find_cl_exe()
    if cl_exe is None:
        missing.append(f"MSVC cl.exe under {MSVC_ROOT} (run Scripts/linux/setup.sh)")

    include_dirs = [
        SYSROOT / "crt/include",
        SYSROOT / "sdk/include/ucrt",
        SYSROOT / "sdk/include/shared",
        SYSROOT / "sdk/include/um",
        SYSROOT / "sdk/include/winrt",
    ]
    # xwin splat names the directories after the LLVM architecture (x86_64), not the MS one (x64).
    lib_dirs = [
        SYSROOT / "crt/lib/x86_64",
        SYSROOT / "sdk/lib/um/x86_64",
        SYSROOT / "sdk/lib/ucrt/x86_64",
    ]
    if not all(d.is_dir() for d in include_dirs + lib_dirs):
        missing.append(f"Windows SDK headers/libraries under {SYSROOT} (run Scripts/linux/setup.sh)")

    if missing:
        sys.stderr.write("Missing build prerequisites:\n")
        for item in missing:
            sys.stderr.write(f"  - {item}\n")
        raise SystemExit(1)

    return wine, llvm_rc, llvm_lib, lld_link, cl_exe, include_dirs, lib_dirs


def winpath(p):
    return "z:" + str(Path(p).resolve()).replace("/", "\\")


def vcx_sources(vcxproj):
    t = ET.parse(vcxproj).getroot()
    return [e.get("Include") for e in t.findall(".//m:ClCompile", NS) if e.get("Include")]


def main():
    parser = argparse.ArgumentParser(description="Build kanan-mabipro for x64 on Linux.")
    parser.add_argument(
        "configuration", nargs="?", default="release", type=str.lower,
        choices=("release", "test"), help="build configuration (default: release)",
    )
    args = parser.parse_args()
    config = args.configuration

    wine, llvm_rc, llvm_lib, lld_link, cl_exe, include_dirs, lib_dirs = require_tools()
    msvc_bin = cl_exe.parent

    out_dir = REPO_ROOT / "x64" / ("Release" if config == "release" else "Test")
    obj_dir = BUILD_DIR / f"obj-{config}"
    lib_dir = BUILD_DIR / f"lib-{config}"
    rc_dir = BUILD_DIR / "rc"
    lib_alias_dir = BUILD_DIR / "lib"
    wineprefix = BUILD_DIR / "wineprefix"

    for d in (obj_dir, out_dir, lib_dir, rc_dir, lib_alias_dir):
        d.mkdir(parents=True, exist_ok=True)
    ddk = SYSROOT / "sdk/include/shared/SDKDDKVer.h"
    if not ddk.exists():
        ddk.symlink_to("sdkddkver.h")

    env = os.environ.copy()
    env["WINEPREFIX"] = str(wineprefix)
    env["WINEDEBUG"] = "-all"
    env["WINEPATH"] = winpath(msvc_bin)
    env["INCLUDE"] = ";".join(winpath(d) for d in include_dirs)
    env["LIB"] = ";".join(winpath(d) for d in lib_dirs)

    native_env = os.environ.copy()
    native_env["INCLUDE"] = ";".join(str(d) for d in include_dirs)
    native_env["LIB"] = ";".join(str(d) for d in lib_dirs)

    def run(cmd, cwd=None, use_env=env):
        r = subprocess.run([str(x) for x in cmd], cwd=cwd, env=use_env, text=True,
                           capture_output=True)
        if r.returncode != 0:
            sys.stderr.write(f"FAILED: {' '.join(map(str, cmd))}\n{r.stdout}\n{r.stderr}\n")
            raise SystemExit(r.returncode)
        return r

    if not (wineprefix / "system.reg").exists():
        wineprefix.mkdir(parents=True, exist_ok=True)
        run([wine, "wineboot", "-u"])

    def compile_project(name, sources, includes, defines=(), optimization="/O2"):
        srcdir = obj_dir / name
        srcdir.mkdir(parents=True, exist_ok=True)
        jobs = []
        for src in sources:
            srcpath = Path(src)
            ext = srcpath.suffix.lower()
            obj = srcdir / (str(src).replace("/", "__").replace("\\", "__").rsplit(".", 1)[0] + ".obj")
            cmd = [wine, cl_exe, "/nologo", "/c", "/MT", optimization,
                   "/Gy", "/Oi", "/sdl", "/GS", "/W3"]
            for d in defines:
                cmd.append(f"/D{d}")
            for inc in includes:
                cmd += ["/I", winpath(inc)]
            if ext != ".c":
                cmd += ["/std:c++17", "/EHsc"]
            cmd.append(f"/Fo{winpath(obj)}")
            cmd.append(winpath(srcpath))
            jobs.append(cmd)

        with concurrent.futures.ThreadPoolExecutor(
            max_workers=min(12, os.cpu_count() or 4)
        ) as ex:
            futs = [ex.submit(run, cmd) for cmd in jobs]
            for f in concurrent.futures.as_completed(futs):
                f.result()
        return sorted(srcdir.glob("*.obj"))

    def make_lib(name, objs):
        lib = lib_dir / f"{name}.lib"
        run([llvm_lib, "/nologo", f"/out:{lib}", "/machine:x64"]
            + [str(o) for o in objs])
        return lib

    def rc_compile(rc_path, out_res, includes):
        if rc_path.read_bytes()[:2] in (b"\xff\xfe", b"\xfe\xff"):
            text = rc_path.read_text(encoding="utf-16")
            rc_path = rc_dir / (rc_path.stem + ".utf8.rc")
            rc_path.write_text(text, encoding="utf-8")
        cmd = [llvm_rc, "/FO", out_res]
        for inc in includes:
            cmd += ["/I", str(inc)]
        cmd += ["/D", "UNICODE", "/D", "_UNICODE", str(rc_path)]
        run(cmd, cwd=REPO_ROOT / "Kanan", use_env=native_env)

    def link(out_file, objs, libs, extra=()):
        cmd = [lld_link, "/nologo", "/machine:x64", f"/out:{out_file}", *extra]
        for d in (out_dir, lib_dir, lib_alias_dir, *lib_dirs):
            cmd.append(f"/libpath:{d}")
        cmd += [str(o) for o in objs] + list(libs)
        run(cmd, use_env=native_env)

    def rpath(p):
        return REPO_ROOT / p

    print(f"== Configuration: {config}")
    print("== MinHook")
    objs = compile_project(
        "MinHook",
        [rpath(f"Dependencies/MinHook/{s}") for s in vcx_sources(rpath("Dependencies/MinHook/MinHook.vcxproj"))],
        [rpath("Dependencies/MinHook")],
        defines=["UNICODE", "_UNICODE"],
    )
    make_lib("MinHook", objs)

    print("== miniz")
    if config == "test":
        miniz_defines = ["_DEBUG", "_LIB", "UNICODE", "_UNICODE"]
        miniz_opt = "/Od"
    else:
        miniz_defines = ["NDEBUG", "_LIB", "UNICODE", "_UNICODE"]
        miniz_opt = "/O2"
    objs = compile_project(
        "miniz",
        [rpath(f"Dependencies/miniz/{s}") for s in vcx_sources(rpath("Dependencies/miniz/miniz.vcxproj"))],
        [rpath("Dependencies/miniz")],
        defines=miniz_defines,
        optimization=miniz_opt,
    )
    make_lib("miniz", objs)

    print("== ImGui")
    objs = compile_project(
        "ImGui",
        [rpath(f"Dependencies/ImGui/{s}") for s in vcx_sources(rpath("Dependencies/ImGui/ImGui.vcxproj"))],
        [rpath("Dependencies/ImGui"), rpath("Dependencies/FreeType"), rpath("Dependencies/SDL3/include")],
        defines=["UNICODE", "_UNICODE"],
    )
    make_lib("ImGui", objs)

    print("== Core")
    objs = compile_project(
        "Core",
        [rpath(f"Core/{s}") for s in vcx_sources(rpath("Core/Core.vcxproj"))],
        [rpath("Core"), rpath("Dependencies/MinHook"), rpath("Dependencies/miniz"), rpath("Dependencies/Json")],
        defines=["UNICODE", "_UNICODE"],
    )
    make_lib("Core", objs)

    print("== Kanan")
    if config == "test":
        kanan_defines = ["NOMINMAX", "TEST", "UNICODE", "_UNICODE"]
    else:
        kanan_defines = [
            "NOMINMAX", "_SILENCE_STDEXT_ARR_ITERS_DEPRECATION_WARNING",
            "UNICODE", "_UNICODE",
        ]
    objs = compile_project(
        "Kanan",
        [rpath(f"Kanan/{s.replace(chr(92), '/')}") for s in vcx_sources(rpath("Kanan/Kanan.vcxproj"))],
        [
            rpath("Kanan"), rpath("Core"), rpath("Dependencies/ImGui"),
            rpath("Dependencies/Json"), rpath("Dependencies/stb"),
            rpath("Dependencies/FreeType"), rpath("Dependencies/miniz"),
            rpath("Dependencies/SDL3/include"),
        ],
        defines=kanan_defines,
    )

    # lld-link is case-sensitive on Linux; the repo ships freetype.lib / freetype64.lib
    # (lowercase) while some projects ask for FreeType.lib.
    ft_alias = lib_alias_dir / "FreeType.lib"
    if not ft_alias.exists():
        ft_alias.symlink_to(rpath("Dependencies/FreeType/freetype.lib"))
    ft64_alias = lib_alias_dir / "freetype64.lib"
    if not ft64_alias.exists():
        ft64_alias.symlink_to(rpath("Dependencies/FreeType/freetype64.lib"))
    sdl_alias = lib_alias_dir / "SDL3.lib"
    if not sdl_alias.exists():
        sdl_alias.symlink_to(rpath("Dependencies/SDL3/SDL3.lib"))

    print("== Resources")
    rc_compile(REPO_ROOT / "Kanan/Kanan.rc", rc_dir / "Kanan.res", [REPO_ROOT / "Kanan", rc_dir])
    rc_compile(REPO_ROOT / "Kanan/MabiTrackers.rc", rc_dir / "MabiTrackers.res", [REPO_ROOT / "Kanan", rc_dir])

    print("== Link version.dll")
    link(out_dir / "version.dll", objs + [rc_dir / "Kanan.res", rc_dir / "MabiTrackers.res"],
         ["ws2_32.lib", "shlwapi.lib", "miniz.lib", "MinHook.lib", "ImGui.lib",
          "freetype64.lib", "SDL3.lib", "Core.lib",
          # The default MSVC AdditionalDependencies (%(AdditionalDependencies)).
          "kernel32.lib", "user32.lib", "gdi32.lib", "winspool.lib", "comdlg32.lib",
          "advapi32.lib", "shell32.lib", "ole32.lib", "oleaut32.lib", "uuid.lib",
          "odbc32.lib", "odbccp32.lib"],
         extra=["/dll", f"/map:{out_dir / 'version.map'}"])

    print("== Update")
    objs = compile_project(
        "Update",
        [rpath(f"Update/{s}") for s in vcx_sources(rpath("Update/Update.vcxproj"))],
        [rpath("Update"), rpath("Core"), rpath("Dependencies/Json")],
        defines=["NDEBUG", "_CONSOLE"],
        optimization="/Od" if config == "test" else "/O2",
    )
    print("== Link Update.exe")
    link(out_dir / "Update.exe", objs,
         ["Core.lib", "miniz.lib", "shlwapi.lib", "urlmon.lib",
          "kernel32.lib", "user32.lib", "gdi32.lib", "winspool.lib", "comdlg32.lib",
          "advapi32.lib", "shell32.lib", "ole32.lib", "oleaut32.lib", "uuid.lib",
          "odbc32.lib", "odbccp32.lib"],
         extra=["/subsystem:console"])

    # CopyFileToFolders item from Kanan.vcxproj.
    shutil.copy2(REPO_ROOT / "Kanan/Patches.json", out_dir / "Patches.json")

    print("Built:")
    for f in sorted(out_dir.iterdir()):
        if f.is_file() and not f.is_symlink():
            print(" ", f.name, f.stat().st_size)


if __name__ == "__main__":
    main()
