#pragma once

// ══ 预取内存预算（**唯一实现**）════════════════════════════════════════════
//   2026-12-16 解码模块重构后：预取窗口 / 预取深度 `L` 全部内收到 `DecodePipeline`，
//   旧的 `depthFor()` / `withinBudget()` 只管"翻页速度 × 单张耗时"的深层窗口，
//   已由模块自己的"连续短窗口 + 请求节奏 + 实测压力"替代，不再保留死算法。
//   这里只剩**共享的可用内存量**：解码模块的缓存 / 预取压力从这里取同一个值
//   （算法单一事实源，不许各处再写一个数）；它不是分辨率/路由阈值。

#include "memstats.h"

#include <QtGlobal>

namespace prefetch {

//   解码缓存/预取的可用预算 = **设备当前可用内存**（实时读取）。
//   ★ 不再从总内存 /8 推算，不夹上下限，也不和图像分辨率/降采样阈值共用：
//     内存紧张只会缩小预取窗口、淘汰缓存；不会预先降低单张图的显示分辨率。
inline qint64 budgetBytes()
{
    return memstats::systemAvailableBytes();
}

}  // namespace prefetch
