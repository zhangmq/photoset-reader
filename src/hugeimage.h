#pragma once

#include <QSize>
#include <QtGlobal>

// ══ 超大图 / 载入降采样：阈值 + 档位（**唯一事实源**）════════════════════════
//   用户 2026-12-12 定的两条产品口径：
//     · **载入时是否降采样是设置项**（"画质差别不大 ⇒ 先降采样提速"），
//       不是一个藏起来的自动阈值；
//     · 只有"整解根本放不下"的超大图才**强制**降采样（否则窗口都出不来），
//       这条兜底不暴露给用户。
//
//   本文件只回答两个纯数值问题：
//
//     ① 这一档该解到多大？—— 显示倍率 → 2 的整数分之一档（1、1/2、1/4、1/8）
//     ② 这张图算不算"整解放不下"？—— 整张 RGBA8 超过解码预算
//
//   普通图（允许整解）与超大图（永不允许整解）的差别只有 `allowFull` 一个参数；
//   "用户设置开没开"由调用方（ViewerModel）决定要不要来问，不在这里重复判断。
//
//   ★ 为什么档位取 2 的整数分之一：JPEG 的 DCT 缩放只有 1/2、1/4、1/8 这几档。
//     target 落在档位上，Qt 才能"解多大就是多大"；给任意尺寸时它会选**细一档**
//     再补一次平滑缩放（实测 300 MP：1/4 档 = 18.75 MP / 75 MB，任意 target 峰值
//     更高、还多一遍全图缩放）。
//   ★ 为什么 level 取"**不小于**显示倍率的最小档"：宁可多解一档，也不要让屏幕去
//     放大我们解出来的像素 —— 除非只差一点点（见 `kUpscaleTolerance`）。
//   ★ 为什么超大图的 level 上限是 1/2（**永不整解**）：用户定"超大图只产生降采样
//     图 + tiles"。放大到 1:1 时先模糊上采样，P2 的 tiles 补细节。
//   ★ 为什么还要按预算再砍：条漫的列宽倍率可以接近 1，300 MP 的条漫在 1/2 档仍有
//     75 MP（300 MB）。一张就吃满整个预取窗口 ⇒ 单张最多占预算的 1/4
//     （`kSingleImageDivisor`）。
//
//   纯函数、不读全局状态：参数（源尺寸 / 显示倍率 / 预算 / 是否允许整解）由调用方
//   量好再传进来 ⇒ `selftest_decode` 可以单测，不需要素材和事件循环。
namespace hugeimage {

//   单张降采样图最多占预取预算的 1/4：窗口里还要放前后几张，不能让一张吃满整窗。
inline constexpr int kSingleImageDivisor = 4;

//   档位边界：1/2 = 超大图的上限（永不整解）；1/8 = JPEG DCT 的下限。
inline constexpr double kMaxLevel = 1.0 / 2.0;
inline constexpr double kMinLevel = 1.0 / 8.0;

//   ★ 容差：显示时最多放大 5% 就允许降一档。
//     例：视口 3000×1900 放 20000×15000，fit = 0.1267，只比 1/8（0.125）高 1.3%
//     —— 不留容差就会跳到 1/4，内存 ×4，而 1.3% 的放大肉眼看不出来。
inline constexpr double kUpscaleTolerance = 1.05;

//   整张图按 RGBA8 上屏要多少字节（= 现在整解的真实代价）。尺寸无效 ⇒ 0。
inline qint64 decodedBytes(const QSize &src)
{
    if (!src.isValid() || src.isEmpty()) return 0;
    return qint64(src.width()) * qint64(src.height()) * 4;
}

//   是否"整解放不下"：整解会超过预算。尺寸未知 ⇒ 不算（那条路也没有 target 可用）。
//   ★ P1 只用**内存预算**；纹理上限（`maxTextureSize`）归 P2（见 issue #11）。
inline bool needsDownscale(const QSize &src, qint64 budgetBytes)
{
    const qint64 bytes = decodedBytes(src);
    return bytes > 0 && bytes > budgetBytes;
}

//   显示倍率（设备像素 / 源像素）→ 降采样档。`allowFull` = 允许整解（普通图）。
//   `scale <= 0` = 视口还没量出来：返回最小档；**要不要用**由 `targetFor` 决定
//   （普通图视口未知时不猜，直接整解）。
inline double levelFor(double displayScale, bool allowFull)
{
    if (!(displayScale > 0.0)) return kMinLevel;
    const double maxLevel = allowFull ? 1.0 : kMaxLevel;
    const double want = displayScale / kUpscaleTolerance;
    double level = maxLevel;
    //   从上限往下走，走到"再降一档就低于显示倍率（含容差）"为止。
    while (level > kMinLevel && level / 2.0 >= want)
        level /= 2.0;
    return level;
}

//   目标尺寸（**显示坐标系**：已按 EXIF 旋转后的宽高，与 `Sequence::Item::size` 同口径）。
//   返回空 = 整解（普通图放得下 / 视口未知）。
//   `allowFull` = 调用方允许整解（设置关、或普通图）；**超大图永远不允许**（这里再兜一次）。
//   ★ 向下取整（不是 qRound）：Qt 的 JPEG 缩放比例是 `ceil(8 / (srcW / targetW))`，
//     target 只要比 srcW/8 大 1 像素，就可能让它选细一档（1/8 → 1/4，内存 ×4）。
inline QSize targetFor(const QSize &src, double displayScale, qint64 budgetBytes, bool allowFull)
{
    if (!src.isValid() || src.isEmpty()) return {};
    const bool fullAllowed = allowFull && !needsDownscale(src, budgetBytes);
    if (!(displayScale > 0.0)) {
        //   视口还没显示出来：普通图不猜（整解）；超大图按最小档先解
        //   —— 窗口还没显示就先整解 2 GB 没道理。
        if (fullAllowed) return {};
        displayScale = 0.0;
    }

    double level = levelFor(displayScale, fullAllowed);
    if (!fullAllowed) {
        //   单张占预算的 1/4：再小就到 1/8 为止（更极端的图要等 P1b/P2）。
        const qint64 cap = budgetBytes / kSingleImageDivisor;
        const auto bytesAt = [&src](double l) {
            return qint64(int(src.width() * l)) * qint64(int(src.height() * l)) * 4;
        };
        while (level > kMinLevel && bytesAt(level) > cap)
            level /= 2.0;
    }

    const QSize out(qMax(1, int(src.width() * level)), qMax(1, int(src.height() * level)));
    if (out == src) return {};                        // 档位就是整解 ⇒ 交给整解路径
    return out;
}

}  // namespace hugeimage
