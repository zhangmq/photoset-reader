#pragma once

// ══ 预取内存预算（**唯一实现**）════════════════════════════════════════════
//   2026-12-16 解码模块重构后：预取窗口 / 预取深度 `L` 全部内收到 `DecodePipeline`，
//   旧的 `depthFor()` / `withinBudget()` 只管"翻页速度 × 单张耗时"的深层窗口，
//   已由模块自己的"连续短窗口 + 请求节奏 + 实测压力"替代，不再保留死算法。
//   这里只剩**共享的可用内存量**：解码模块的缓存 / 预取压力从这里取同一个值
//   （算法单一事实源，不许各处再写一个数）；它不是分辨率/路由阈值。

#include "memstats.h"
#include "cputopology.h"

#include <QtGlobal>

namespace prefetch {

//   系统保留区：总内存的 1/16（6.25%）。不按固定 MiB，避免 3 GB 小机
//   被一个“大机器才合适”的常数吃掉太大比例；也不取更大的比例，防止
//   预算被保留区压得过低。
inline constexpr double  kSystemReserveFraction = 1.0 / 16.0;
inline constexpr qint64  kBudgetMinBytes = 64LL * 1024 * 1024;
inline constexpr qint64  kBudgetMaxBytes = 4LL * 1024 * 1024 * 1024;
inline constexpr qint64  kBudgetFallbackMaxBytes = 1024LL * 1024 * 1024;

//   纯函数（测试用 / 唯一口径）：available 为系统当前可用内存，totalRam 为总内存。
inline qint64 budgetForBytes(qint64 available, qint64 totalRam)
{
    if (available <= 0) {
        //   平台读不到当前可用内存时，退回旧口径（总内存/8，夹在 128 MiB～1 GiB）。
        if (totalRam <= 0) return 128LL * 1024 * 1024;
        return qBound(128LL * 1024 * 1024, totalRam / 8, kBudgetFallbackMaxBytes);
    }
    const qint64 reserve = totalRam > 0 ? qint64(double(totalRam) * kSystemReserveFraction) : 0;
    return qBound(kBudgetMinBytes, available - reserve, kBudgetMaxBytes);
}

//   解码缓存/预取的可用预算 = **设备当前可用内存**（实时读取）。
//   正常有读数时按“可用内存 − 总内存的 1/16 保留区”算，并夹在 64 MiB～4 GiB；
//   只有读不到时才退回旧的 总内存/8 口径。重新读取在周期 tick 和预取/淘汰时发生，
//   空闲时由 DecodePipeline 逐步收缩预取窗口。它不与图像分辨率/降采样阈值共用。
inline qint64 budgetBytes()
{
    return budgetForBytes(memstats::systemAvailableBytes(), cputopology::totalRamBytes());
}

}  // namespace prefetch
