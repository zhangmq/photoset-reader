#!/usr/bin/env bash
# ══ 自编 libunrar（**关掉 RAR_SMP**）—— Linux 发布包要带这一份 ══════════════════
#
# 为什么不用发行版那个 libunrar（用户 2026-12-10 追问后核对完文档）：
#   · **线程爆炸**：unrar 每解压一次就 `Unpack::SetThreads() → new ThreadPool(≤8)`，
#     而句柄是 thread_local（每解码线程一个）⇒ 6 个解码线程 = 103 条进程线程；
#     自编 no-SMP ⇒ **7 条**（docs/handover/2026-12-09-prefetch-scroll.md §3 实测）。
#   · **崩溃**：并发 20 个句柄时在 `Unpack::ProcessDecoded` 崩过（3 次 1 次崩溃），
#     见 2026-12-09-webtoon.md 第 10 条。
#   · Windows 侧同一个补丁是**死锁**（`RARCloseArchive` 等 SMP worker），
#     docs/windows/pitfalls.md 坑-15 有 `StackWalk64` 抓的现场。
#   ⇒ 两个平台都编"同一份、同一个补丁"的 unrar，只是 Windows 在 `ci-windows.ps1` 里打，
#     Linux 在这里打（改 makefile 的 DEFINES，等价且不必碰源码）。
#
# 用法：
#   scripts/build-libunrar.sh [--version 7.1.6] [--out DIR] [--source TARBALL] [--force]
# 输出：最后一行打印 libunrar.so 的路径（供 `$(...)` 取用）；**幂等**（已存在就跳过）。
set -euo pipefail

VERSION="${UNRAR_VERSION:-7.3.2}"
OUT=""          # 默认 build/libunrar/<version>
SRC_TARBALL=""
FORCE=0

while [ $# -gt 0 ]; do
  case "$1" in
    --version) VERSION="$2"; shift 2 ;;
    --out)     OUT="$2";     shift 2 ;;
    --source)  SRC_TARBALL="$2"; shift 2 ;;
    --force)   FORCE=1;      shift ;;
    -h|--help) sed -n '2,22p' "$0"; exit 0 ;;
    *) echo "未知参数：$1" >&2; exit 2 ;;
  esac
done

#   依赖：tar、make、（没给 --source 时）curl
for tool in tar make; do
  command -v "$tool" >/dev/null 2>&1 || { echo "缺 $tool：先装构建工具（Arch: pacman -S $tool）" >&2; exit 1; }
done
[ -n "$SRC_TARBALL" ] || command -v curl >/dev/null 2>&1 || { echo "缺 curl（或给 --source 用本地缓存）" >&2; exit 1; }

[ -n "$OUT" ] || OUT="build/libunrar/$VERSION"
mkdir -p "$OUT"
SO="$OUT/libunrar.so"
if [ -f "$SO" ] && [ "$FORCE" -ne 1 ]; then
  echo "  已存在，跳过：$SO" >&2
  echo "$SO"
  exit 0
fi

mkdir -p build
WORK=$(mktemp -d build/unrar-build-XXXXXX)
trap 'rm -rf "$WORK"' EXIT

if [ -n "$SRC_TARBALL" ]; then
  [ -f "$SRC_TARBALL" ] || { echo "找不到源码包：$SRC_TARBALL" >&2; exit 1; }
  tar -xzf "$SRC_TARBALL" -C "$WORK"
else
  URL="https://www.rarlab.com/rar/unrarsrc-${VERSION}.tar.gz"
  echo "  下载 $URL" >&2
  curl -fsSL "$URL" | tar -xz -C "$WORK"
fi

SRC="$WORK/unrar"
[ -d "$SRC" ] || { echo "源码包结构不对（没有 unrar/）" >&2; exit 1; }

# ★ 唯一改动：去掉 -DRAR_SMP（= 关掉 unrar 自己的线程池）
if ! grep -q '^DEFINES=.*-DRAR_SMP' "$SRC/makefile"; then
  echo "makefile 里找不到 -DRAR_SMP（源码版本变了？）" >&2
  exit 1
fi
sed -i 's/^\(DEFINES=.*\) -DRAR_SMP/\1/' "$SRC/makefile"
grep -q '^DEFINES=.*-DRAR_SMP' "$SRC/makefile" && { echo "补丁没打上" >&2; exit 1; }

make -C "$SRC" -j"$(nproc)" lib >&2
cp "$SRC/libunrar.so" "$SO"

# 自检：导出的符号在（链接我们二进制要 RAROpenArchiveEx）
#   ★ 不要用 `nm … | grep -q`：脚本开了 `pipefail`，而 `grep -q` 命中就退出会让 nm 吃
#     SIGPIPE（141）⇒ 整条管道算失败（CI 上就这么红过一次，本地因为快没复现）。
SYMS=$(nm -D --defined-only "$SO" 2>/dev/null || true)
case "$SYMS" in
  *RAROpenArchiveEx*) ;;
  *) echo "编出来的 .so 没有 RAROpenArchiveEx —— 不是 libunrar？" >&2; exit 1 ;;
esac
echo "  编好：$SO（$(du -h "$SO" | cut -f1)，RAR_SMP 关闭）" >&2
echo "$SO"
