#!/bin/bash
# Cross-build the Qt6 client for Windows x64 (MinGW) and package an NSIS installer.
#
# Prerequisites (Linux):
#   sudo apt install g++-mingw-w64-x86-64 mingw-w64 nsis cmake ninja-build
#   Qt6 for Windows (MinGW kit), e.g. via aqtinstall:
#     aqt install-qt windows desktop 6.10.2 win64_mingw -O "$HOME/Qt"
#   Dependencies for MinGW (vcpkg):
#     vcpkg install openssl zlib libpng libjpeg-turbo icu json-c ffmpeg libqrencode --triplet x64-mingw-static
#
# Environment:
#   QT_WIN_ROOT   Qt MinGW kit (e.g. ~/Qt/6.10.2/mingw_64)
#   VCPKG_ROOT    vcpkg checkout (used for MinGW dependencies)
#   APP_VERSION   installer version (default: git describe)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

BUILD_DIR="build/windows-mingw-release"
DEPLOY_DIR="dist/windows"
APP_VERSION="${APP_VERSION:-$(git describe --tags --always 2>/dev/null || echo 0.0.0)}"

QT_WIN_ROOT="${QT_WIN_ROOT:-}"
for candidate in "$HOME"/Qt/6.*/mingw_64 /opt/qt6-mingw "$QT_WIN_ROOT"; do
    if [ -n "$candidate" ] && [ -d "$candidate" ]; then QT_WIN_ROOT="$candidate"; break; fi
done
if [ -z "$QT_WIN_ROOT" ] || [ ! -d "$QT_WIN_ROOT" ]; then
    echo "ERROR: Qt6 MinGW kit not found. Set QT_WIN_ROOT." >&2
    exit 1
fi
export QT_WIN_ROOT

for tool in x86_64-w64-mingw32-g++ x86_64-w64-mingw32-objdump makensis cmake ninja; do
    command -v "$tool" >/dev/null || { echo "ERROR: missing $tool" >&2; exit 1; }
done

echo "Qt:      $QT_WIN_ROOT"
echo "Version: $APP_VERSION"

cmake --preset windows-mingw-release
cmake --build "$BUILD_DIR" -j"$(nproc)"

EXE="$BUILD_DIR/qq-qt.exe"
[ -f "$EXE" ] || { echo "ERROR: $EXE not found" >&2; exit 1; }

mkdir -p "$DEPLOY_DIR"
cp "$EXE" "$DEPLOY_DIR/qq.exe"
if [ -d resources ]; then cp -r resources "$DEPLOY_DIR/"; fi

SEARCH_DIRS=("$QT_WIN_ROOT/bin")
if [ -n "${VCPKG_ROOT:-}" ] && [ -d "$VCPKG_ROOT/installed/x64-mingw-static/bin" ]; then
    SEARCH_DIRS+=("$VCPKG_ROOT/installed/x64-mingw-static/bin")
fi

declare -A seen=()
queue=("$DEPLOY_DIR/qq.exe")
while [ ${#queue[@]} -gt 0 ]; do
    file="${queue[0]}"; queue=("${queue[@]:1}")
    while IFS= read -r dll; do
        [ -z "$dll" ] && continue
        key="$(echo "$dll" | tr 'A-Z' 'a-z')"
        [ -n "${seen[$key]:-}" ] && continue
        seen[$key]=1
        for dir in "${SEARCH_DIRS[@]}"; do
            if [ -f "$dir/$dll" ]; then
                cp -n "$dir/$dll" "$DEPLOY_DIR/" 2>/dev/null || true
                queue+=("$DEPLOY_DIR/$dll")
                break
            fi
        done
    done < <(x86_64-w64-mingw32-objdump -p "$file" 2>/dev/null | awk '/DLL Name:/ {print $3}')
done

# Qt plugins the shell needs (platform + image formats + styles).
for plugin in platforms/qwindows.dll styles/qmodernwindowsstyle.dll \
              imageformats/qjpeg.dll imageformats/qgif.dll imageformats/qsvg.dll; do
    if [ -f "$QT_WIN_ROOT/plugins/$plugin" ]; then
        mkdir -p "$DEPLOY_DIR/$(dirname "$plugin")"
        cp "$QT_WIN_ROOT/plugins/$plugin" "$DEPLOY_DIR/$(dirname "$plugin")/"
    fi
done

makensis -DAPP_VERSION="$APP_VERSION" -DDEPLOY_DIR="$(pwd)/$DEPLOY_DIR" \
         -DOUT_FILE="$(pwd)/dist/QQ-${APP_VERSION}-win-x64.exe" \
         packaging/windows/qq.nsi

echo "Installer: dist/QQ-${APP_VERSION}-win-x64.exe"
