#pragma once

// ══ 预取深度（**唯一实现**）════════════════════════════════════════════════
//   用户 2026-12-09 定：预取只留一个**开关**；开着时深度**自己算**，不给用户档位。
//   规则（设计与理由见 `docs/design/slideshow-cache.md` §15）：
//
//       L = clamp(ceil(翻页速度 × 单张耗时), 1, 核数)
//       实际要派的那批条目再按**累计字节**卡在 `budgetBytes()` 以内
//
//   · 下限 1：再慢也把下一张备好（手动翻页就是这一档）；
//   · 核数上界：超过核数的预取只会在核之间排队（实测 8 线程 121 页/s ≈ 天花板）；
//   · 字节预算按**要派的窗口**累计（在 `reconcile()` 里做，见 `ViewerModel::itemBytes`）；
//   · 翻页速度 = 0（闲下来）⇒ 1。
//
//   ★★ 2026-12-09 修掉的"窗口洪水"：以前上界写成 `预算 / 当前屏平均字节`，
//     碰到一张小图（实测 `item=2.4MB`）预算就等于失效 ⇒ `L` 直接顶到核数 20
//     ⇒ 20 张 180 MB 的图同时解 ⇒ 带宽饱和、单张从 241 ms 变成 3464 ms、
//     峰值内存 3.8 GB。**窗口大小绝不能被当前屏那一张的大小决定。**
//
//   ★ 这是个**纯函数**：不读时钟、不碰 Qt 对象，参数由 `ViewerModel` 量好再传进来
//     ⇒ 规则本身可以在 `ib-test-viewer` 里单测（不用事件循环、不用素材）。

#include "cputopology.h"

#include <QtGlobal>

#include <cmath>

namespace prefetch {

//   解码缓冲的内存预算（**解码后的像素**，不是文件大小）：**整个预取窗口**的累计上界。
//   ★ 2026-12-09 用户："这个解码速度完全可以拉满预取" ⇒ 256 MB → **1 GiB**
//     （4K 级 25 MB/张 ≈ 40 张；26 MB/张的收藏库 ≈ 38 张）。
//     预算只管**内存**，不决定并发（并发仍受性能核数约束）。
//   ★ 它是"窗口总量"，不是"单张上限"——单张再大也要能解（至少留 1 张）。
inline constexpr qint64 kBudgetMaxBytes = 1024LL * 1024 * 1024;   // 上限：1 GiB
inline constexpr qint64 kBudgetMinBytes = 128LL * 1024 * 1024;    // 下限：小图也要能放几张

//   ★ 实际预算按**物理内存**缩放（2026-12-09 用户："得考虑老旧的双核机器"）：
//     `内存/8`，夹在 [128 MiB, 1 GiB]。本机 31 GB ⇒ 1 GiB；4 GB 老机器 ⇒ 512 MiB；
//     2 GB ⇒ 256 MiB。读不到内存信息 ⇒ 用下限（保守）。
inline qint64 budgetBytes()
{
    static const qint64 n = [] {
        const qint64 ram = cputopology::totalRamBytes();
        if (ram <= 0) return kBudgetMinBytes;
        return qBound(kBudgetMinBytes, ram / 8, kBudgetMaxBytes);
    }();
    return n;
}

//   条目尺寸未知时按这个估算（扫描还没拿到尺寸）：宁可少派，不要放洪水。
inline constexpr qint64 kUnknownItemBytes = 32LL * 1024 * 1024;

//   `cores`   逻辑核数（≤0 按 1）
//   `ratePerS` 翻页速度（**张/秒**，双幅一屏按 2 张算）
//   `dMs`     单张耗时（读字节 + 解码，毫秒）
//   ★ 这里**只按"速率 × 耗时"和核数**算上限；内存预算在外层按窗口累计字节卡
//     （见 `reconcile()`：一张小图不该把窗口放到 20 张 180 MB）。
//
//   ★★ 为什么要乘余量（2026-12-09 用户："rate × D 过于保守"）：
//     `rate × D` 是 **Little 定律给出的稳态均值**——只够"平均值刚好跟上"，
//     一点抖动都吃不下。实测同一批图：普通张 30–40 ms，**跨卷第一张 120–370 ms**
//     （开卷 + 首成员），是均值的 4–10 倍；窗口按均值算就只剩 1 张余量，
//     跨卷那一下必然露出来（用户看到 ~0.1 s 的停顿）。
//     所以按均值的 **2 倍 + 2 张**给余量，再由"核数 / 内存预算"两道闸兜住。
inline constexpr double kDepthMargin = 1.0;   // 用"最慢一张"算，所以不再额外乘 2
inline constexpr int    kDepthBase   = 2;     // 再加两张兜底（换屏本身的排队）

//   ★★ 2026-12-09 用户实测修正：**深度不能被核数夹**。
//     "核数"限制的是**同时解几张**（`inFlightLimit`），不是"备几张"。
//     以前 `qMin(l, cores)` 把窗口砍到 6 张 ≈ 200 ms 提前量，而跨卷第一张要
//     193–274 ms 读（日志实测）⇒ 差 70–100 ms，正是用户看到的"跨卷一顿"。
//     ⇒ 这里只按"速率 × 耗时 × 余量"算，**真正的闸是字节预算**（`withinBudget`，
//       内存 1 GiB）与并发（`inFlightLimit`，性能核数）。
//   `cores` 参数保留：只在"机器只有 1 个核"这种极端情况下当兜底上限（见下）。
inline int depthFor(int cores, double ratePerS, double dMs)
{
    if (!(ratePerS > 0.0) || !(dMs > 0.0)) return 1;
    //   减一个极小量：避免 `2.0 × 1000 / 1000` 这类恰好整数被浮点误差抬成 ceil+1
    const double need = ratePerS * dMs / 1000.0;
    int l = int(std::ceil(need * kDepthMargin - 1e-9)) + kDepthBase;
    if (l < 1) l = 1;
    //   单核机器：开再多也只是排队，按 2 张意思一下（多核不再夹）
    const int hardMax = (cores <= 1) ? 2 : 4096;
    return qMin(l, hardMax);
}

//   窗口累计预算：`taken` 张已用掉 `used` 字节时，还能不能再放这一张。
//   ★ `taken == 0` 时**永远可以**：单张再大也要能往前解，否则大图上一条都派不出去。
//   ★ 这是"窗口洪水"修复的唯一判据（页模式与条漫共用，见 `reconcile()`）。
inline bool withinBudget(qint64 used, qint64 item, int taken, qint64 budget = budgetBytes())
{
    return taken <= 0 || used + item <= budget;
}

}  // namespace prefetch
