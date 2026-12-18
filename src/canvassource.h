#pragma once

#include <QHash>
#include <QImage>
#include <QPoint>
#include <QRect>
#include <QSize>
#include <QVector>

#include <memory>

#include "hugeimage_stream.h"

// ══ 画布组件的数据来源（模型实现）══════════════════════════════════════════
//   用户 2026-12-09：一个铺满窗口的**保留模式组件**，模型里存一份**留存的**
//   "画面上的每张图"（图 + 原图矩形 + 目标矩形 + 缩放），组件照着这份整份重画。
//
//   · 条数 / 每条的四个数都是**现成的留存状态**（不每帧新建对象）；
//   · 缺图就是 `surfaceImage()` 为空 —— 组件跳过它，图到了由 `surfacesChanged()` 触发重画；
//   · 几何（zoom/pan/fit/居中/夹取）全在模型里算完，组件只认矩形和缩放。
namespace app {

//   ── 条漫的一条（渲染节点从快照里拿到的**事实**）──────────────────────────
//   模型不知道缓冲、余量、策略；它只回答"这些文档行上有什么"。
//   所有纵向量都是**文档行**（设备像素，画布第 0 行 = 文档第 `scrollPx()` 行），
//   渲染侧不许再按 scroll 换算一遍（换算只有 `stripPlan` 一处）。
struct CanvasItem {
    int     index = 0;        // 条目序号（诊断 / 取图用）
    QImage  image;            // 还没有内容 ⇒ 空图
    quint64 contentKey = 0;   // = image.cacheKey()；0 = 没有内容（与空图同义，避免每帧取 key）
    qint64  docTop = 0;       // 整幅顶边（= round(itemOffset × globalScale)）
    //   这一条**可画**到的高度 = min(框高, 下一条顶边 − 本顶边)。
    //   框高是 ceil 出来的采样几何，可能比"两条顶边相减"多 1 行；多出来的那 1 行属于
    //   下一条（模型已经裁掉），渲染侧据此直接 docTop+docH，不需要知道邻居。
    int     docH = 0;
    QSize   full;             // 采样几何 =（列宽, 框高），设备像素
    int     colX = 0;         // 这一列在画布里的左边界（设备像素）
    float   srcPerDst = 0;    // 源像素 / 设备像素（= 1/scale 的**精确值**，不许用 src/full 反推）
    QSize   srcSize;          // 源尺寸（扫描期已知；图可能是小占位）
};

//   ── 条漫的**业务状态**（设计 23 §1）：只有几何事实 + 素材 ──────────────────
//   ★ 设备几何（docTop/docH/boxH/srcPerDst/colX）**不在快照里**：由消费方
//     （解码节点 / GPU 管线）从 `(S, colW)` 用同一组式子现算（§1.3）。
//   ★ 没有代际号 / 版本号：作废只看这一条自己的 contentId 还在不在 S 里。
struct WtItem {
    quint64 contentId = 0;    // 内容身份（扫描期确定；跨换源不复用）
    QSize   srcSize;          // 源尺寸（源像素）
    qint64  itemHeight = 0;   // 条目高（文档单位）
    qint64  offset = 0;       // 前缀偏移（文档单位）
};

struct WtSequence {
    int     colWidth = 0;     // 源宽最大值（源像素）
    QVector<WtItem> items;    // 全文档；数组下标即条目序号
};

//   像素表的一条（解码节点产出）：像素 | 占位。没有记录 = 还没解出来。
struct WtPixel {
    bool   placeholder = false;   // true ⇒ GPU 用着色器画占位（不上传、不占显存）
    QImage image;                 // placeholder 时为空
    //   DirectTile（大图顺序流）：完整源临时存储；有条目时渲染按源 tile 读，
    //   `image` 可为空/占位，不再依赖 P1 预览。
    std::shared_ptr<const hugeimage::TempRowStore> huge;
};

//   业务状态快照（帧的唯一输入）
struct WtSnapshot {
    qint64  scrollPx = 0;         // 画布第 0 行 = 文档第几行（设备像素）
    QSize   viewport;             // 画布目标尺寸（设备像素）
    int     colW = 0;             // 列宽（设备像素）
    std::shared_ptr<const WtSequence> sequence;
    QHash<quint64, WtPixel> pixels;   // contentId → 像素 | 占位（Ready 的条目）
};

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
    //   ★ 超大图 P2：条目可选的**完整源**临时存储（仅分块渲染/页模式暴露）。
    //     有它时渲染按 store->size() 的完整纹理尺寸取图像素（逐 tile 从临时文件读），
    //     `surfaceImage()` 仍是 P1 预览图（CPU 路径/未完成时用）。
    virtual std::shared_ptr<const hugeimage::TempRowStore> surfaceHugeSource(int i) const
    {
        (void)i;
        return {};
    }

    //   ── 纵向滚动（条漫）：画布按**文档行**锚定，滚动只有一个整数输入 ──────────
    //   `webtoon()` = 这是一列**纵向滚动**的条漫（页模式 / 双幅 = false）。
    //   `scrollPx()` = 画布第 0 行落在**文档**的第几行（设备像素，整数，只在这里取整一次）。
    //   ★ 为什么必须整窗统一取整（2026-12-10 定）：每条各自 `round((off−scroll)×G)`
    //     会让相邻两条每帧相对抖动 ±1 行 —— 那样"整块缓冲平移"就不再等价于整屏重算，
    //     逐像素自检永远过不了。现在滚动只取整一次，条目之间的相对位置逐帧不变。
    //   ★ 条目自己的位置不从这里反推：业务快照给 (sequence, colW)，消费方用同一个
    //     `round(offset × colW / colWidth)` 现算（设计 23 §1.3，单一事实源）。
    virtual bool    webtoon() const { return false; }
    virtual qint64  scrollPx() const { return 0; }
    //   业务状态快照（设计 23 §1/§3）：几何事实 + 源序列 + 像素表。
    //   ★ 渲染节点只从这一份派生自己的需求（need/条带/上传/绘制），不向任何人要东西。
    //   ★ 在 GUI 线程取（`updatePlan`），渲染线程在 `synchronize()`（GUI 被阻塞）里拷走。
    virtual WtSnapshot webtoonSnapshot() const { return WtSnapshot(); }
};

}   // namespace app
