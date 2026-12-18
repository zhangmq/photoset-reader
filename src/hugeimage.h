#pragma once

#include <QSize>
#include <QtGlobal>

// ══ 载入降采样档位 + 大图路由策略（**唯一事实源**）══════════════════════════
//   两件互相独立的事：
//     ① 载入降采样：仅由 set 的开关 + 视口显示倍率决定（2 的整数分之一档）。
//        内存预算绝不参与档位选择，也没有单张预算上限。
//     ② 大图路由：源图最长边达到 `kLargeImageMinEdge` 的图，在 tile 渲染开启时
//        优先走 DirectTile 顺序流。它是稳定的分辨率策略，不看内存预算。
//
//   档位只回答“这张普通图首屏该按视口解到多大”；大图路由回答“是否用顺序流
//   直接取源行带”。两者互不推导：改路由阈值不能改 P1 目标，反之亦然。
namespace hugeimage {

//   档位边界：1 = 整解（不缩）；1/8 = JPEG DCT 的下限。
inline constexpr double kMaxLevel = 1.0;
inline constexpr double kMinLevel = 1.0 / 8.0;

//   大图路由阈值：最长边 ≥ 4K（3840）即视为大图路由候选。
inline constexpr int kLargeImageMinEdge = 3840;

//   ★ 容差：显示时最多放大 5% 就允许降一档。
inline constexpr double kUpscaleTolerance = 1.05;

//   整张图按 RGBA8 上屏要多少字节（用于诊断/内存估算，不再是路由阈值）。
inline qint64 decodedBytes(const QSize &src)
{
    if (!src.isValid() || src.isEmpty()) return 0;
    return qint64(src.width()) * qint64(src.height()) * 4;
}

//   是否进入 DirectTile 大图路由（只看源尺寸；tile 渲染等运行条件由调用方判断）。
inline bool isLargeImage(const QSize &src)
{
    if (!src.isValid() || src.isEmpty()) return false;
    return qMax(src.width(), src.height()) >= kLargeImageMinEdge;
}

//   显示倍率（设备像素 / 源像素）→ 降采样档。`scale <= 0` = 视口未知：暂取最小档，
//   但 `targetFor` 在视口未知时不会发降采样请求。
inline double levelFor(double displayScale)
{
    if (!(displayScale > 0.0)) return kMinLevel;
    const double want = displayScale / kUpscaleTolerance;
    double level = kMaxLevel;
    //   从上限往下走，走到“再降一档就低于显示倍率（含容差）”为止。
    while (level > kMinLevel && level / 2.0 >= want)
        level /= 2.0;
    return level;
}

//   目标尺寸（显示坐标系：已按 EXIF 旋转后的宽高，与 `Sequence::Item::size` 同口径）。
//   返回空 = 不降采样：视口未知，或档位就是整解（目标 ≥ 源尺寸则不动）。
//   ★ 向下取整（不是 qRound）：Qt 的 JPEG 缩放比例是 `ceil(8 / (srcW / targetW))`，
//     target 比 srcW/8 大 1 像素就可能让它选细一档（内存 ×4）。
inline QSize targetFor(const QSize &src, double displayScale)
{
    if (!src.isValid() || src.isEmpty()) return {};
    if (!(displayScale > 0.0)) return {};
    const double level = levelFor(displayScale);
    const QSize out(qMax(1, int(src.width() * level)), qMax(1, int(src.height() * level)));
    if (out == src) return {};
    return out;
}

}  // namespace hugeimage
