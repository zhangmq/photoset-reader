#pragma once

// ══ 预取内存预算（**唯一实现**）════════════════════════════════════════════
//   2026-12-16 解码模块重构后：预取窗口 / 预取深度 `L` 全部内收到 `DecodePipeline`，
//   旧的 `depthFor()` / `withinBudget()` 只管"翻页速度 × 单张耗时"的深层窗口，
//   已由模块自己的"连续短窗口 + 请求节奏 + 实测压力"替代，不再保留死算法。
//   这里只剩**共享的预算量**：解码模块的缓存 / 预取压力、当前屏补原图、超大图兜底
//   都从这里取同一个值（算法单一事实源，不许各处再写一个数）。

#include "cputopology.h"

#include <QtGlobal>

namespace prefetch {

//   解码缓冲的内存预算（**解码后的像素**，不是文件大小）：整个缓存 / 预取窗口的累计上界。
//   ★ 按**物理内存**缩放（2026-12-09 用户："得考虑老旧的双核机器"）：
//     `内存/8`，夹在 [128 MiB, 1 GiB]。本机 31 GB ⇒ 1 GiB；4 GB 老机器 ⇒ 512 MiB；
//     2 GB ⇒ 256 MiB。读不到内存信息 ⇒ 用下限（保守）。
inline constexpr qint64 kBudgetMaxBytes = 1024LL * 1024 * 1024;   // 上限：1 GiB
inline constexpr qint64 kBudgetMinBytes = 128LL * 1024 * 1024;    // 下限：小图也要能放几张

inline qint64 budgetBytes()
{
    static const qint64 n = [] {
        const qint64 ram = cputopology::totalRamBytes();
        if (ram <= 0) return kBudgetMinBytes;
        return qBound(kBudgetMinBytes, ram / 8, kBudgetMaxBytes);
    }();
    return n;
}

}  // namespace prefetch
