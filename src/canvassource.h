#pragma once

#include <QImage>
#include <QPoint>
#include <QRect>
#include <QSize>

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
    //   这一条的**源尺寸**（扫描期就知道；图还没解出来时也必须给——几何按它算，
    //   占位图因此可以用一张小图，不必按原尺寸分配）
    virtual QSize   surfaceSrcSize(int i) const = 0;
    virtual QRect   surfaceSrcRect(int i) const = 0;
    virtual QRect   surfaceDstRect(int i) const = 0;
    virtual qreal   surfaceScale(int i) const = 0;
    //   ── 下面两个是**模型算好的几何**，渲染侧一律不再 ceil/round（用户 2026-12-09）──
    //   `full` = 这一条的整幅（= 框）尺寸，设备像素。框高由"两条顶边相减"得到，
    //   渲染侧不许再按 源×缩放 取整（那样 n 条会累积 n 像素错位）。
    virtual QSize   surfaceFullSize(int i) const { (void)i; return QSize(); }
    //   `off` = 整幅的 (0,0) 落在画布的哪个位置（设备像素，可负）：
    //   整幅行 = 画布行 + off.y()，整幅列 = 画布列 + off.x()。这就是采样原点。
    virtual QPoint  surfaceOff(int i) const { (void)i; return QPoint(0, 0); }
};

}   // namespace app
