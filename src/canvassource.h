#pragma once

#include <QImage>
#include <QRect>

// ══ 画布组件的数据来源（模型实现）══════════════════════════════════════════
//   用户 2026-12-09：一个铺满窗口的**保留模式组件**，模型里存一份**留存的**
//   "画面上的每张图"（图 + 原图矩形 + 目标矩形 + 缩放），组件照着这份整份重画。
//
//   · 条数 / 每条的四个数都是**现成的留存状态**（不每帧新建对象）；
//   · 缺图就是 `surfaceImage()` 为空 —— 组件跳过它，图到了由 `surfacesChanged()` 触发重画；
//   · 几何（zoom/pan/fit/居中/夹取）全在模型里算完，组件只认矩形和缩放。
namespace app {

class CanvasSource
{
public:
    virtual ~CanvasSource() = default;

    //   画面上的图有几条（页模式 1~2、条漫 N）
    virtual int     surfaceCount() const = 0;
    //   第 i 条：图（可空）、原图矩形（源像素）、目标矩形（窗口物理像素）、缩放（物理/源）
    virtual QImage  surfaceImage(int i) const = 0;
    virtual QRect   surfaceSrcRect(int i) const = 0;
    virtual QRect   surfaceDstRect(int i) const = 0;
    virtual qreal   surfaceScale(int i) const = 0;
};

}   // namespace app
