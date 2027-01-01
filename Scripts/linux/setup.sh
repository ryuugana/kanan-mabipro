#!/usr/bin/env bash
# Downloads the MSVC v143 compiler (x64 target) and Windows SDK 10.0.26100
# headers/libraries used by Scripts/linux/build.py.
#
# Everything is installed under ${KANAN_TOOLS_DIR:-${XDG_DATA_HOME:-~/.local/share}/kanan-linux-build}
# and needs no root privileges.
set -euo pipefail

repo_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
data_home="${XDG_DATA_HOME:-$HOME/.local/share}"
tools_dir="${KANAN_TOOLS_DIR:-$data_home/kanan-linux-build}"
winsdk_dir="${KANAN_WINSDK_DIR:-$tools_dir/winsdk}"
msvc_dir="${KANAN_MSVC_DIR:-$tools_dir/msvc}"
cache_dir="$tools_dir/cache"
xwin_version="${XWIN_VERSION:-0.10.0}"

need() {
    if ! command -v "$1" >/dev/null 2>&1; then
        echo "error: '$1' is required. Install $2 first." >&2
        exit 1
    fi
}

mkdir -p "$tools_dir/bin" "$cache_dir"

echo "== Checking xwin"
xwin="$tools_dir/bin/xwin"
if [ ! -x "$xwin" ]; then
    need curl "curl"
    need tar "tar"
    case "$(uname -m)" in
        x86_64) xwin_arch="x86_64-unknown-linux-musl" ;;
        aarch64|arm64) xwin_arch="aarch64-unknown-linux-musl" ;;
        *) echo "error: unsupported host architecture: $(uname -m)" >&2; exit 1 ;;
    esac
    echo "== Downloading xwin $xwin_version"
    tmp="$(mktemp -d)"
    trap 'rm -rf "$tmp"' EXIT
    curl -fsSL \
        "https://github.com/Jake-Shadle/xwin/releases/download/${xwin_version}/xwin-${xwin_version}-${xwin_arch}.tar.gz" \
        -o "$tmp/xwin.tar.gz"
    tar -xzf "$tmp/xwin.tar.gz" -C "$tmp"
    found="$(find "$tmp" -type f -name xwin | head -n 1)"
    if [ -z "$found" ]; then
        echo "error: xwin binary not found in archive" >&2
        exit 1
    fi
    install -m 0755 "$found" "$xwin"
    rm -rf "$tmp"
    trap - EXIT
fi

echo "== Checking Windows SDK headers/libraries"
if [ ! -d "$winsdk_dir/crt/include" ] || [ ! -d "$winsdk_dir/sdk/include/um" ] \
    || [ ! -d "$winsdk_dir/crt/lib/x86_64" ] || [ ! -d "$winsdk_dir/sdk/lib/um/x86_64" ]; then
    echo "== Downloading Windows SDK (x64) into $winsdk_dir"
    mkdir -p "$winsdk_dir"
    XWIN_ACCEPT_LICENSE=1 "$xwin" --accept-license --arch x86_64 \
        --cache-dir "$cache_dir/xwin" splat --output "$winsdk_dir"
    rm -rf "$cache_dir/xwin"
fi

echo "== Checking MSVC x64 compiler"
cl_found="$(find "$msvc_dir" -path '*/bin/Hostx64/x64/cl.exe' 2>/dev/null | head -n 1 || true)"
if [ -z "$cl_found" ]; then
    need python3 "Python 3"
    need msiextract "msitools (msiextract)"
    need curl "curl"
    mkdir -p "$tools_dir/msvc-wine" "$msvc_dir"
    vsdownload="$tools_dir/msvc-wine/vsdownload.py"
    echo "== Downloading MSVC Build Tools 17 (x64 target) into $msvc_dir"
    curl -fsSL \
        "https://raw.githubusercontent.com/mstorsjo/msvc-wine/master/vsdownload.py" \
        -o "$vsdownload"
    python3 "$vsdownload" --accept-license --major 17 \
        --dest "$msvc_dir" \
        --architecture x64 --host-arch x64 \
        --with-msvc yes --with-sdk no --with-atl no --with-mfc no --with-dia no \
        --with-msbuild no --with-devcmd no --with-asan no --with-workload no \
        --with-default no \
        --cache "$cache_dir/vsdownload"
    rm -rf "$cache_dir/vsdownload"
fi

echo
echo "Setup complete."
echo "  Windows SDK: $winsdk_dir"
echo "  MSVC:        $msvc_dir"
echo "Build with: python3 \"$repo_root/Scripts/linux/build.py\" [release|test]"
echo "The build also needs LLVM's llvm-rc/llvm-lib, lld-link, and Wine; see README.md."
