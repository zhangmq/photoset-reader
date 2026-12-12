#!/usr/bin/env bash
# 打 AppImage（便携版）：静态 Qt 的可执行文件 + 第三方动态库闭包 + 桌面入口。
#
#   ./scripts/package-appimage.sh [--deps <前缀>] [--out <输出文件>]
#     默认 deps = .tmp/deps（最小化的 libarchive / libheif，见 scripts/build-minimal-deps.sh）
#
# 依赖：build-static/photoset-reader、appimagetool、python3。
#   ★ 静态 Qt 的构建脚本已搬到**独立仓库**（用户 2026-11-07）：
#       https://github.com/zhangmq/photoset-reader-qt
#     编一次几十分钟、~19 GB，不该在主仓库每次提交时重编 ⇒ 那边出 release 资产
#     `qt-<版本>-static-linux-x86_64.tar.xz`，主仓库 CI 下载解包到 `.tmp/qt-static` 再用。
#   ★ 体积（用户 2026-11-07）：可执行文件拷进 AppDir 后再 strip；squashfs 用 zstd 19。
#
# 打进包里的库 = 可执行文件的动态依赖闭包，减去：
#   · C/C++ 运行时（glibc / libstdc++ / libgcc）—— 按 AppImage 惯例用系统的
#   · 图形/桌面栈（X11 / xcb / Wayland / GL / fontconfig / freetype / dbus / glib…）
#     —— 换机器上这些必须与本机驱动匹配，打包反而更脆
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
DEPS=${DEPS:-$ROOT/.tmp/deps}
#   版本号：**只从 CMakeLists.txt 读**（与 --version 同源）
VERSION=$(sed -n 's/^project(photoset-reader VERSION \([0-9][0-9.]*\).*/\1/p' "$ROOT/CMakeLists.txt")
SUFFIX=$(sed -n 's/^set(PHOTOSET_VERSION_SUFFIX "\([^"]*\)".*/\1/p' "$ROOT/CMakeLists.txt")
VERSION="${VERSION}${SUFFIX}"
[ -n "$VERSION" ] || { echo "读不到版本号（CMakeLists.txt 的 project(... VERSION）" >&2; exit 1; }
OUT=${OUT:-$ROOT/dist/photoset-reader-${VERSION}-x86_64.AppImage}
BIN=$ROOT/build-static/photoset-reader

while [ $# -gt 0 ]; do
  case "$1" in
    --deps) DEPS=$2; shift 2 ;;
    --out)  OUT=$2;  shift 2 ;;
    *) echo "未知参数: $1"; exit 2 ;;
  esac
done

[ -x "$BIN" ] || { echo "先静态构建：见 scripts/build-static-qt.sh"; exit 1; }

TOOL=${APPIMAGETOOL:-$ROOT/.tmp/appimage/appimagetool.AppImage}
if [ ! -x "$TOOL" ]; then
  mkdir -p "$(dirname "$TOOL")"
  echo "下载 appimagetool…"
  curl -fL -o "$TOOL" \
    https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-x86_64.AppImage
  chmod +x "$TOOL"
fi

APPDIR=$ROOT/.tmp/appimage/AppDir
rm -rf "$APPDIR"
mkdir -p "$APPDIR/usr/bin" "$APPDIR/usr/lib" \
         "$APPDIR/usr/share/applications" "$APPDIR/usr/share/icons/hicolor/256x256/apps"
cp "$BIN" "$APPDIR/usr/bin/photoset-reader"
#   * 体积（用户 2026-11-07：AppImage 是便携版，尽量小）：
#     静态链接的单文件里符号表/调试段能占好几 MB，拷进 AppDir 后**再 strip 一次**。
strip --strip-unneeded "$APPDIR/usr/bin/photoset-reader" 2>/dev/null || true

# ── 依赖闭包 ─────────────────────────────────────────────────────────────
python3 - "$APPDIR" "$DEPS" <<'PY'
import os, re, shutil, subprocess, sys
appdir, deps = sys.argv[1], sys.argv[2]
SYS = re.compile(r'^(linux-vdso|ld-linux|libc\.|libm\.|libmvec|libdl\.|libpthread|librt\.|'
                 r'libutil\.|libresolv|libstdc\+\+|libgcc_s)')
GRAPHICS = re.compile(r'^(libGL|libEGL|libOpenGL|libGLX|libGLdispatch|libX11|libXau|libXdmcp|libxcb|'
                      r'libXext|libXrender|libxkbcommon|libwayland|libdrm|libSM|libICE|libuuid|'
                      r'libfontconfig|libfreetype|libharfbuzz|libgraphite2|libdbus-1|libsystemd|'
                      r'libglib-2\.0|libgio|libgobject|libgmodule|libffi|libpcre2|libexpat|'
                      r'libpng16|libbrotli)')
env = dict(os.environ)
if os.path.isdir(deps):
    env['LD_LIBRARY_PATH'] = os.path.join(deps, 'lib')

exe = os.path.join(appdir, 'usr/bin/photoset-reader')
seen, todo = {}, [exe]
while todo:
    p = todo.pop()
    if not os.path.exists(p):
        continue
    out = subprocess.run(['ldd', p], capture_output=True, text=True, env=env).stdout
    for line in out.splitlines():
        m = re.search(r'=>\s+(\S+)', line)
        path = m.group(1) if m else None
        if not path:
            m2 = re.match(r'\s*(\S+\.so[^\s]*)\s+\(', line)
            path = m2.group(1) if m2 else None
        if not path or not os.path.exists(path):
            continue
        name = os.path.basename(path)
        if name in seen:
            continue
        seen[name] = path
        todo.append(path)

#   ★ **必须**带上自编 no-SMP 的 libunrar（2026-12-10）：系统包带 RAR_SMP
#     ⇒ 每句柄一份线程池（6 解码线程 = 103 条线程），20 句柄崩过。
#     编法见 scripts/build-libunrar.sh；CI 会把它放进 deps/lib，ldd 闭包自然带上。
if 'libunrar.so' not in seen:
    sys.exit('缺少 libunrar：先把自编那份放进 deps/lib（scripts/build-libunrar.sh）')

n = 0
for name, path in seen.items():
    if SYS.match(name) or GRAPHICS.match(name):
        continue
    dst = os.path.join(appdir, 'usr/lib', name)
    shutil.copy2(os.path.realpath(path), dst)
    subprocess.run(['strip', '--strip-unneeded', dst], capture_output=True)
    n += 1
print(f"  打进 AppImage 的动态库：{n} 个")
PY

# ── AppRun / 桌面入口 / 图标 ─────────────────────────────────────────────
cat > "$APPDIR/AppRun" <<'EOF'
#!/bin/sh
HERE=$(dirname "$(readlink -f "$0")")
export LD_LIBRARY_PATH="$HERE/usr/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
exec "$HERE/usr/bin/photoset-reader" "$@"
EOF
chmod +x "$APPDIR/AppRun"

# ── 桌面入口 + 图标：**从仓库 assets/ 拷**（唯一源，脚本里不再内联一份）──────────
cp "$ROOT/assets/photoset-reader.desktop" "$APPDIR/photoset-reader.desktop"
for size in 16 24 32 48 64 128 256 512; do
    d="$APPDIR/usr/share/icons/hicolor/${size}x${size}/apps"
    mkdir -p "$d"
    cp "$ROOT/assets/icons/photoset-reader-${size}.png" "$d/photoset-reader.png"
done
cp "$ROOT/assets/icons/photoset-reader.svg" "$APPDIR/photoset-reader.svg"
cp "$ROOT/assets/icons/photoset-reader-256.png" "$APPDIR/.DirIcon"
cp "$ROOT/assets/icons/photoset-reader-256.png" "$APPDIR/photoset-reader.png"

# 许可与第三方声明（AppImage 内也要有：对外分发必须随附）
#   ★ Qt 在这里是静态链入的 ⇒ LGPL §4(b) 要求同时附上 GPL 与 LGPL 全文
mkdir -p "$APPDIR/usr/share/doc/photoset-reader"
cp "$ROOT/LICENSE" "$ROOT/THIRD-PARTY.md" "$ROOT/THIRD-PARTY.en.md" \
   "$ROOT/LICENSES/GPL-3.0-only.txt" "$ROOT/LICENSES/LGPL-3.0-only.txt" \
   "$APPDIR/usr/share/doc/photoset-reader/"

mkdir -p "$(dirname "$OUT")"
cd "$ROOT/.tmp/appimage"
#   * 压缩：squashfs 默认 gzip ⇒ 换 **zstd 19**（脚本头实测：61.8 MB 的单文件 zstd-19 压到 17.5 MB，
#     gzip 明显更大、解包也更慢）。两个变量都给：新版 appimagetool 认 `APPIMAGE_COMPRESSION`，
#     老的只认 `MKSQUASHFS_OPTIONS`（不认的那个会被忽略，不会报错）。
APPIMAGE_EXTRACT_AND_RUN=1 ARCH=x86_64 \
  APPIMAGE_COMPRESSION="zstd" \
  MKSQUASHFS_OPTIONS="-comp zstd -Xcompression-level 19 -b 1M" \
  "$TOOL" "$APPDIR" "$OUT" >/dev/null
chmod +x "$OUT"
echo "✓ $OUT  ($(du -h "$OUT" | cut -f1))"
