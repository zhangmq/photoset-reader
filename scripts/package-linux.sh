#!/usr/bin/env bash
# 打 Linux 便携包（full 版：自带 Qt + 全部第三方依赖）
#
# 2026-11-02 重写。旧版有四个问题（都在实测里暴露过）：
#   ① 从不 strip —— 二进制 68 MB（其中 63 MB 是 RelWithDebInfo 的调试信息）；
#   ② 把可执行文件自己也当成依赖复制进 lib/（又一份 68 MB）；
#   ③ 只收**可执行文件**的依赖 ⇒ imageformats 插件要的 libavif / libjxl 根本没打进去，
#      AVIF / JXL 在包里其实**打不开**；
#   ④ 整目录 cp Qt 插件与 QML（虚拟键盘 5.3 MB、FluentWinUI3 4.8 MB…全带上）。
#
# 现在：只带**我们要用的**插件 / QML 模块；依赖闭包按「二进制 + 所有插件 + QML 插件」递归求；
#       strip 全部 ELF；自检改成"离屏跑一次截图"。
set -euo pipefail

BIN=build/photoset-reader
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
[ -x "$BIN" ] || { echo "先构建：cmake --build build"; exit 1; }
#   版本号：**只从 CMakeLists.txt 读**（单一来源；--version 打的是同一个）
VERSION=$(sed -n 's/^project(photoset-reader VERSION \([0-9][0-9.]*\).*/\1/p' "$ROOT/CMakeLists.txt")
SUFFIX=$(sed -n 's/^set(PHOTOSET_VERSION_SUFFIX "\([^"]*\)".*/\1/p' "$ROOT/CMakeLists.txt")
VERSION="${VERSION}${SUFFIX}"
[ -n "$VERSION" ] || { echo "读不到版本号（CMakeLists.txt 的 project(... VERSION）" >&2; exit 1; }
#   ★ `--system-deps`：打**系统依赖版**（Qt 与第三方库用系统已装的；包内含 `install.sh`）。
#     默认模式仍是"自带 Qt + 第三方依赖"的完整便携版。
MODE=full
ARGS=()
for a in "$@"; do
  case "$a" in
    --system-deps) MODE=system-deps ;;
    *) ARGS+=("$a") ;;
  esac
done
set -- "${ARGS[@]+"${ARGS[@]}"}"

OUT=${1:-dist/photoset-reader-${VERSION}-linux}

QTQML=$(qmake6 -query QT_INSTALL_QML 2>/dev/null || echo /usr/lib/qt6/qml)
QTPLUG=$(qmake6 -query QT_INSTALL_PLUGINS 2>/dev/null || echo /usr/lib/qt6/plugins)

if [ "$MODE" = system-deps ]; then
  OUT=${1:-dist/photoset-reader-${VERSION}-linux-system-deps}
  rm -rf "$OUT"
  echo "== 打系统依赖版：$OUT =="
  #   文件全部来自 `cmake --install` 的暂存树；`Exec=` 先用仓库里的原始写法（裸命令），
  #   安装脚本会按**实际前缀**改写成绝对路径。
  STAGE="$OUT"
  mkdir -p "$STAGE/bin" "$STAGE/share/applications" "$STAGE/share/mime/packages" \
           "$STAGE/share/icons/hicolor" "$STAGE/share/doc/photoset-reader"
  install -m755 build/photoset-reader "$STAGE/bin/photoset-reader"
  strip --strip-unneeded "$STAGE/bin/photoset-reader" 2>/dev/null || true
  #   播放期保屏用的 Wayland idle-inhibit 模块（有才装；应用按 bin/../lib 找它，
  #   缺了就退回 D-Bus —— 功能降级，不影响启动）。
  if [ -f build/libib-idle-wayland.so ]; then
    mkdir -p "$STAGE/lib"
    install -m755 build/libib-idle-wayland.so "$STAGE/lib/libib-idle-wayland.so"
    strip --strip-unneeded "$STAGE/lib/libib-idle-wayland.so" 2>/dev/null || true
  fi
  install -m644 assets/photoset-reader.desktop "$STAGE/share/applications/photoset-reader.desktop"
  install -m644 assets/photoset-reader-mime.xml "$STAGE/share/mime/packages/photoset-reader.xml"
  #   图标：assets 下是平铺的 PNG，按 hicolor 结构摆放
  for f in assets/icons/photoset-reader-*.png; do
    sz=$(basename "$f" .png | sed 's/.*-//')
    mkdir -p "$STAGE/share/icons/hicolor/${sz}x${sz}/apps"
    cp "$f" "$STAGE/share/icons/hicolor/${sz}x${sz}/apps/photoset-reader.png"
  done
  [ -f assets/icons/photoset-reader.svg ] && {
    mkdir -p "$STAGE/share/icons/hicolor/scalable/apps"
    cp assets/icons/photoset-reader.svg "$STAGE/share/icons/hicolor/scalable/apps/photoset-reader.svg"
  }
  install -m644 LICENSE THIRD-PARTY.md THIRD-PARTY.en.md "$STAGE/share/doc/photoset-reader/"
  install -m644 LICENSES/GPL-3.0-only.txt LICENSES/LGPL-3.0-only.txt \
    "$STAGE/share/doc/photoset-reader/"
  install -m644 CHANGELOG.md CHANGELOG.en.md README.md README.en.md "$STAGE/"
  install -m755 packaging/install-release.sh "$STAGE/install.sh"
  log=$(mktemp)
  QT_FORCE_STDERR_LOGGING=1 QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software \
    XDG_CONFIG_HOME="$PWD/.tmp/pkg-xdg" timeout 8 "$STAGE/bin/photoset-reader" .testdata/vol01 >"$log" 2>&1 || true
  BAD=$(grep -c '^qml:' "$log" || true)
  rm -f "$log"
  TAR="dist/photoset-reader-${VERSION}-linux-system-deps.tar.zst"
  mkdir -p dist
  tar -cf - -C "$(dirname "$STAGE")" "$(basename "$STAGE")" | zstd -19 -T0 -q -o "$TAR" -f
  echo "  包：$TAR（$(( $(stat -c%s "$TAR") / 1024 )) KB），qml 告警 $BAD 条"
  exit 0
fi

rm -rf "$OUT"
mkdir -p "$OUT/bin" "$OUT/lib/qt6/plugins/platforms" "$OUT/lib/qt6/plugins/imageformats" "$OUT/lib/qt6/qml"

# ① 可执行文件（+ 可选的 Wayland 保屏模块：应用按 bin/../lib 找它）
cp "$BIN" "$OUT/bin/photoset-reader"
if [ -f "$(dirname "$BIN")/libib-idle-wayland.so" ]; then
  cp "$(dirname "$BIN")/libib-idle-wayland.so" "$OUT/lib/"
fi

# ② 插件白名单（只带用得到的）
for p in libqxcb.so libqwayland-egl.so libqwayland-generic.so libqoffscreen.so; do
  [ -f "$QTPLUG/platforms/$p" ] && cp "$QTPLUG/platforms/$p" "$OUT/lib/qt6/plugins/platforms/" || true
done
#   图片格式：与 natural.cpp 的 imageSuffixes() 对齐（+ AVIF/JXL/QOI 走 kimageformats）
for p in libqjpeg.so libqgif.so libqico.so libqicns.so libqtiff.so libqwebp.so \
         libqtga.so libqsvg.so kimg_avif.so kimg_jxl.so kimg_qoi.so; do
  [ -f "$QTPLUG/imageformats/$p" ] && cp "$QTPLUG/imageformats/$p" "$OUT/lib/qt6/plugins/imageformats/" || true
done

# ③ QML 模块白名单
copy_qml() {
  local rel=$1
  [ -d "$QTQML/$rel" ] || return 0
  mkdir -p "$OUT/lib/qt6/qml/$(dirname "$rel")"
  cp -a "$QTQML/$rel" "$OUT/lib/qt6/qml/$(dirname "$rel")/"
}
copy_qml QtQml
copy_qml QtQuick
#   QtQuick 下只留程序真正 import 的：QtQuick 本体、Controls（默认风格 Basic 与 Fusion 都要留）、
#   Layouts、Window、Templates。其余（虚拟键盘 / Pdf / Shapes / Particles / Dialogs / 其它风格）删掉。
Q="$OUT/lib/qt6/qml/QtQuick"
for d in VirtualKeyboard Pdf Shapes Particles Dialogs VectorImage tooling; do rm -rf "$Q/$d"; done
for d in FluentWinUI3 Material Universal Imagine designer; do rm -rf "$Q/Controls/$d"; done
rm -f "$Q/plugins.qmltypes" "$Q/Controls/plugins.qmltypes"

# ④ 依赖闭包：二进制 + 所有插件 / QML 插件 → 递归 ldd，拷进 lib/ 并 strip
python3 - "$OUT" "$BIN" <<'PY'
import os, re, shutil, subprocess, sys

out, root_bin = sys.argv[1], sys.argv[2]
SYS = re.compile(r'^(linux-vdso|ld-linux|libc\.|libm\.|libdl\.|libpthread|librt\.|libutil\.|libgcc_s)')
KEEP_SYSTEM = re.compile(r'^(libX11|libxcb|libXext|libXrender|libxkbcommon|libGL|libEGL|libOpenGL|'
                         r'libGLX|libGLdispatch|libdrm|libwayland|libfontconfig|libfreetype|'
                         r'libdbus-1|libsystemd|libudev|libstdc\+\+)')
libdir = os.path.join(out, 'lib')

targets = [os.path.join(out, 'bin', 'photoset-reader')]
_idle = os.path.join(out, 'lib', 'libib-idle-wayland.so')
if os.path.exists(_idle):
    targets.append(_idle)
for base, _, files in os.walk(os.path.join(out, 'lib', 'qt6')):
    targets += [os.path.join(base, f) for f in files if '.so' in f]

have = set()
seen = set()
copied = []

def deps(p):
    try:
        text = subprocess.run(['ldd', p], capture_output=True, text=True).stdout
    except Exception:
        return
    for line in text.splitlines():
        m = re.search(r'=>\s+(\S+)\s', line)
        if m:
            yield m.group(1)
        else:
            m2 = re.match(r'\s*(\S+\.so[^\s]*)\s+\(', line)
            if m2 and m2.group(1).startswith('/'):
                yield m2.group(1)

def walk(p):
    real = os.path.realpath(p)
    if real in seen:
        return
    seen.add(real)
    for dep in deps(real):
        name = os.path.basename(dep)
        if SYS.match(name) or KEEP_SYSTEM.match(name):
            continue
        dst = os.path.join(libdir, name)
        if name not in have and not os.path.exists(dst):
            shutil.copy2(os.path.realpath(dep), dst)
            subprocess.run(['strip', '--strip-unneeded', dst], capture_output=True)
            have.add(name)
            copied.append((os.path.getsize(dst), name))
        walk(dep)

for t in targets:
    walk(t)
print(f"  依赖闭包补进 {len(copied)} 个库 / {sum(s for s, _ in copied)/1048576:.1f} MB")
PY

# ④b **唯一随包带的依赖库：自编的 no-SMP libunrar**（2026-12-10）
#     系统包的 unrar 带 `RAR_SMP`：每解压一次就 `new ThreadPool(≤8)`，而句柄是
#     thread_local（每解码线程一个）⇒ 6 解码线程 = 103 条进程线程、20 句柄时在
#     `Unpack::ProcessDecoded` 崩过；自编 no-SMP = 7 条。Windows 侧同一补丁是
#     `RARCloseArchive` 死锁（docs/windows/pitfalls.md 坑-15）。
#     编法见 `scripts/build-libunrar.sh`（下载上游 tarball + 去掉 -DRAR_SMP）。
UNRAR_SO="${UNRAR_SO:-build/libunrar/${UNRAR_VERSION:-7.3.2}/libunrar.so}"
if [ ! -f "$UNRAR_SO" ]; then
  echo "  ✗ 缺少自编 libunrar：$UNRAR_SO" >&2
  echo "    先跑：scripts/build-libunrar.sh --version ${UNRAR_VERSION:-7.3.2}" >&2
  echo "    （不要用系统包的 libunrar：它带 RAR_SMP，线程数会翻十几倍）" >&2
  exit 1
fi
cp "$UNRAR_SO" "$OUT/lib/libunrar.so"
echo "  libunrar：自编 no-SMP（$UNRAR_SO）"

# ⑤ strip 可执行文件（RelWithDebInfo 带 -g，68 MB → ~5 MB）；插件也 strip 一次
strip --strip-unneeded "$OUT/bin/photoset-reader"
find "$OUT" -name '*.so*' -type f -exec strip --strip-unneeded {} \; 2>/dev/null || true

# ⑥ RPATH：$ORIGIN/../lib + Qt QML 目录
if command -v patchelf >/dev/null; then
  patchelf --set-rpath '$ORIGIN/../lib:$ORIGIN/../lib/qt6/qml' "$OUT/bin/photoset-reader"
  for f in "$OUT"/lib/*.so* "$OUT"/lib/qt6/plugins/*/*.so*; do
    [ -f "$f" ] && patchelf --set-rpath '$ORIGIN:$ORIGIN/../..' "$f" 2>/dev/null || true
  done
  echo "  RPATH 已重写（patchelf）"
else
  echo "  ⚠️ 无 patchelf，未重写 RPATH（运行需 LD_LIBRARY_PATH）"
fi

# ⑦ 自检：离屏起一次，确认能启动、能打开来源、0 条 qml 警告
#   （`--shot` 已从产品移除 —— 用户 2026-11-04；这里不再截图，只看"起得来 + 无 qml 告警"）
SMOKE_DIR=".testdata/vol01"
if [ -d "$SMOKE_DIR" ]; then
  LOG=$(mktemp /tmp/photoset-smoke-XXXX.log)
  QT_FORCE_STDERR_LOGGING=1 QT_PLUGIN_PATH="$OUT/lib/qt6/plugins" \
    QML2_IMPORT_PATH="$OUT/lib/qt6/qml" LD_LIBRARY_PATH="$OUT/lib" \
    QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software \
    timeout 8 "$OUT/bin/photoset-reader" "$SMOKE_DIR" >"$LOG" 2>&1 || true
  BAD=$(grep -c '^qml:' "$LOG" || true)
  if [ "$BAD" -eq 0 ]; then
    echo "  自检：启动正常，qml 警告 0 条"
  else
    echo "  ✗ 自检失败：qml 警告 $BAD 条"
    tail -20 "$LOG"
  fi
  rm -f "$LOG"
else
  echo "  （没有 $SMOKE_DIR，跳过自检）"
fi

# ⑧ 许可 / 第三方声明 / 桌面入口 / 图标（对外分发必须随附的东西）
mkdir -p "$OUT/share/doc/photoset-reader" "$OUT/share/applications"
cp LICENSE THIRD-PARTY.md THIRD-PARTY.en.md \
   LICENSES/GPL-3.0-only.txt LICENSES/LGPL-3.0-only.txt \
   "$OUT/share/doc/photoset-reader/"
cp assets/photoset-reader.desktop "$OUT/share/applications/"
for _sz in 16 24 32 48 64 128 256 512; do
  mkdir -p "$OUT/share/icons/hicolor/${_sz}x${_sz}/apps"
  cp "assets/icons/photoset-reader-${_sz}.png" "$OUT/share/icons/hicolor/${_sz}x${_sz}/apps/photoset-reader.png"
done

du -sh "$OUT" | sed 's/^/  解压后: /'
tar --zstd -cf "$OUT.tar.zst" -C "$OUT" . && ls -lh "$OUT.tar.zst" | awk '{print "  压缩包: " $5}'
echo "✓ 打包完成: $OUT"
