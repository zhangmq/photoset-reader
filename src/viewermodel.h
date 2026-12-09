#pragma once

// ══ viewer：阅读界面的模型（位置 / 预取 / 上屏 / 节拍）══════════════════════
//
//   ★ 本类**整个住在主线程**：来源 / 位置 / 条目表 / 上屏内容只有主线程碰；
//     解码在工作线程上做，解完只 post 回主线程。**没有任何两侧都能写的东西。**
//
//   ## 术语
//     · **条目**：序列里的一条（`Sequence::Item`）。
//     · **屏**：序列按**版面**分好的**位置集合**（单幅 1 条 / 双幅 2 条；宽图、末尾剩一张
//       ⇒ 1 条）。**位置是序列给的**（`groupAt`），本类不算分组、不做 ±屏 的算术。
//     · **上屏**（display）：把本屏各位置的图放进 `imageA` / `imageB`（没结论的位置留空）。
//     · **宣布**（announce）：这一屏**第一次**有结论 ⇒ 记下"已宣布的那一屏"并处理节拍。
//       ★ 同一屏再被重判（补图 / 预取完成）**不许**第二次宣布 —— 否则节拍会被反复重启。
//     · **loading（界面浮层）**：还没扫完 **且**（还没有条目 **或** 位置已处在已知末尾）；
//       还没有序列也算 —— 也就是「序列还没就绪 / 扫描中到达边界」。
//       ★ **正常等图片缓存（当前这一屏还没就位）不算**（用户 2026-10-17 口径）。
//     · **位置**：现在要显示的是哪一条（条目下标）；**屏 = 位置所在的那一屏**。
//     · **缺**：这一条**没有字节可读**（元数据已标 / 文件没了 / 容器打不开 / 成员不在）。
//       ★ 缺**不占**预取额度、**不重试**（结论表里记一笔就算完）；整屏都缺 ⇒ 跳屏。
//     · **占位图**：有字节、但解码器给不出图（截断 / 坏编码）⇒ 按序列里的**原图尺寸**
//       画一张中性占位图。★ 占位图**是结论**（等于"这一条有图"）：不重试、**不跳屏**、占额度。
//     · **等密码**：读失败的原因是加密容器 ⇒ 停在原地问密码（**不跳屏**）。
//       ⇒ "坏"只剩两种：**缺**（跳屏）与 **等密码**（等用户）。
//     · **pinned**：本屏那 1~2 条。**独立槽位**：不占预取额度、必取、永不淘汰。
//     · **预取**（lookahead）：本屏之外、按份额提前备好的条目。
//
//   ## 两条线（★ 2026-11-05 重构：幻灯片 0ms 卡死的根治）
//     · **后台线** `reconcile()`：算"现在该有哪些条目"（本屏 + 前后预取），派缺失的、
//       丢不要的；完成一条只发 `notifyFrontend()`。**不碰屏、不碰节拍。**
//     · **前端线** `evaluateScreen()`：只看当前屏成员的状态，决定
//       「显示 / 宣布 / 跳屏 / 问密码」。节拍**只在宣布时挂一次**（`armBeat()` 幂等）。
//     · 那个 bug 的机制：以前 `judge()` 每被调一次就可能 `screen()` → `armBeat(0)` ——
//       0ms 单发闹钟被反复重启，`onBeat` 永远轮不到 ⇒ 画面冻结。
//
//   ## 预取深度（`L` 按**图**计，双幅**不**×2）
//     ★ 2026-12-09 用户定：**没有档位**，只有一个开关。开着时
//       `L = clamp(ceil(翻页速度 × 单张耗时), 1, min(核数, 256MB/单张字节))`，
//       实现是纯函数 `prefetch::depthFor()`（`prefetchdepth.h`），每次 `reconcile()` 重算。
//     · **反方向不预取**：只保留已经解好的 ≤2 张（`kRetainedBehind`），不派新活；
//     · 方向 `m_dir`：换屏取那一次的方向；**跳转回前向**；**换版面不改方向**。
//     · 旧口径 `insurance(L) = max(1, L/4)` 已作废（见 `docs/design/slideshow-cache.md` §15）。
//
//   ## 版面（单幅 / 双幅）
//     · **换版面 = 换个开关**：保留**当前位置**，屏由序列重算（`anchorOf`）⇒ 不重新分组。
//     · `stepPage(±1)` = **换一屏**：前进量交给序列（`advance`），本类收下游标。
//     · 按键那条判断按**整屏**算：本屏还有位置没结论（既没备好、也不是缺）⇒ 这次按键丢掉。
//       **缺 / 等密码算"有结论"** ⇒ 那时按键照常放行（否则"坏到末尾"会卡在末尾出不来）。
//
//   ## 退出查看 / 换来源
//     · **不 join 工作线程**（join 会把退出拖住几百毫秒）：换个记号就走；
//       在飞的回来时记号不符就被丢掉，既不写错条目表也不影响下一次进入。
//     · 析构 = **记号 + 标记失效**（见 .cpp 的 `Poster`）。

#include <QHash>
#include <QSet>
#include <atomic>
#include <QImage>
#include <QObject>

template <typename T> class QFutureWatcher;
#include <QImage>
#include <QVector>

#include <functional>
#include <memory>
#include <thread>

class QTimer;

#include "appsettings.h"   // ★ app::Layout：阅读版面 = 一份枚举（本类只"持有并投影"，不定义）
#include "exifmeta.h"     // OSD 的 EXIF 行（缓存成员需要完整类型）
#include "sequence.h"
#include "canvassource.h"
#include "previewprovider.h"

namespace fetch {

// ══ 条漫（Webtoon）模式的**渲染槽**（2026-12-08）══════════════════════════
//   纵向连续滚动时，一屏里可能同时露出好几条（页高通常 < 1 屏，但条漫切片更短）。
//   模型把"当前窗口里要画的每一条"摊到这个固定槽位上（`kSlotCount` 个），
//   QML 只照着摆 —— 槽位数量固定 ⇒ 不随滚动创建/销毁缩放项（那是 RHI 资源的抖）。
//   ★ 为什么不是 map/list 属性：QML 对 `ui.viewer` 上的容器属性不跟 changed 走（实测）。
class WebtoonSlot : public QObject
{
    Q_OBJECT
    //   ★ **每个属性各带一个 changed 信号**（2026-12-08）：滚动时 `y` 每帧都在变，
    //     若所有属性共用一个信号，QML 的 `sourceImage` 绑定也会跟着重算 ⇒ 每帧把同一张图
    //     再赋一次（格式转换 + 重传纹理），就是"滚动卡顿 + 闪"的来源。
    Q_PROPERTY(QImage image READ image NOTIFY imageChanged)
    //   ★ 一张图 = 「源矩形 → 目标矩形」（用户 2026-12-09 定的算法，**全物理像素**）：
    //     `scale` = 屏幕物理宽 × 倍率 / 源宽（默认满宽 = 1）；`srcRect` = 源像素里
    //     要取的那一块（已裁到屏幕可见段）；`dstRect` = 落到窗口的哪几行哪几列（物理）。
    //   **每个属性各带一个 changed 信号**（2026-12-08）：滚动时 `dstRect` 每帧都在变，
    //   共用一个信号会让 QML 的 `sourceImage` 绑定跟着重算 ⇒ 每帧重传纹理 = 卡顿 + 闪。
    Q_PROPERTY(qreal  scale READ scale NOTIFY placementChanged)    // 物理像素 / 源像素
    Q_PROPERTY(QRect  srcRect READ srcRect NOTIFY placementChanged) // 源像素
    Q_PROPERTY(QRect  dstRect READ dstRect NOTIFY placementChanged) // 窗口物理像素
    Q_PROPERTY(QSize  full READ full NOTIFY placementChanged)       // 整幅（= 框），设备像素
    Q_PROPERTY(QPoint off READ off NOTIFY placementChanged)         // 整幅(0,0) 在画布的位置
    Q_PROPERTY(int    index READ index NOTIFY indexChanged)     // 条目下标（-1 = 空槽）
    Q_PROPERTY(bool   used READ used NOTIFY indexChanged)
public:
    explicit WebtoonSlot(QObject *parent = nullptr) : QObject(parent) {}
    QImage image() const { return m_image; }
    QSize  srcSize() const { return m_srcSize; }
    qreal  scale() const { return m_scale; }
    QSize  full() const { return m_full; }
    QPoint off() const { return m_off; }
    QRect  srcRect() const { return m_srcRect; }
    QRect  dstRect() const { return m_dstRect; }
    int    index() const { return m_index; }
    bool   used() const { return m_index >= 0; }
    int  setTile(int index, const QImage &img, const QSize &srcSize, const QRect &srcRect,
                 const QRect &dstRect, qreal scale, const QSize &full, const QPoint &off)
    {   //   返回值 = 这一拍发了哪些信号（位掩码；给诊断用）
        const bool idxNew  = (index != m_index);
        //   **只有真的换了图才发 imageChanged**（同一张图重发 = 让 QML 重传一次纹理）
        const bool imgNew  = idxNew || img.cacheKey() != m_image.cacheKey();
        const bool tileNew = idxNew || srcRect != m_srcRect || dstRect != m_dstRect
                              || full != m_full || off != m_off
                              || !qFuzzyCompare(m_scale + 1.0, scale + 1.0);
        const bool sizeNew = idxNew || srcSize != m_srcSize;
        if (imgNew || sizeNew) { m_image = img; m_srcSize = srcSize; emit imageChanged(); }
        if (tileNew) { m_srcRect = srcRect; m_dstRect = dstRect; m_scale = scale;
                        m_full = full; m_off = off;
                        emit placementChanged(); }
        if (idxNew)   { m_index = index; emit indexChanged(); }
        return (imgNew ? 1 : 0) | (tileNew ? 2 : 0) | (idxNew ? 8 : 0);
    }
    void clear()
    {
        if (m_index < 0 && m_image.isNull()) return;
        m_index = -1; m_image = QImage(); m_srcSize = QSize(); m_srcRect = QRect();
        m_dstRect = QRect(); m_scale = 1; m_full = QSize(); m_off = QPoint();
        emit imageChanged();
        emit placementChanged();
        emit indexChanged();
    }
signals:
    void imageChanged();
    void placementChanged();
    void indexChanged();
private:
    QImage m_image;
    QSize  m_srcSize;
    QRect  m_srcRect;
    QRect  m_dstRect;
    qreal  m_scale = 1;
    QSize  m_full;
    QPoint m_off;
    int    m_index = -1;
};

class ViewerModel : public QObject, public app::CanvasSource
{
    Q_OBJECT

    Q_PROPERTY(QImage imageA READ imageA NOTIFY currentChanged)
    Q_PROPERTY(QImage imageB READ imageB NOTIFY currentChanged)            // 单幅 / 空位：空图
    Q_PROPERTY(int keyCount READ keyCount NOTIFY currentChanged)           // 本屏位置数（1 或 2），无屏 = 0
    //   ★ QML 边界的那一份**投影**（界面只要"是不是双幅"这一个布尔）：
    //     概念本身 = `app::Layout`（`appsettings.h`）＝ 库里 `reading_layout` 存的那份。
    Q_PROPERTY(bool doublePage READ doublePage WRITE setDoublePage NOTIFY doublePageChanged)  // 写 = 换版面
    //   每个条目在窗口里的**可见切片**（几何全在模型里算，QML 只照着摆）：
    //   `x/y/w/h` = 逻辑像素的窗口坐标；`panX/panY` = 切片在缩放后图像里的起点（设备像素）。
    //   ★ 为什么是 12 个标量而不是一个 map：QML 对 `QObject*`（`ui.viewer`）上的
    //     **对象/容器属性**不登记依赖（实测绑定停在第一次求值），标量属性才跟着 changed 走。
    //   ★ 为什么不让 QML 自己算：`QImage` 在 JS 里没有 `width`/`height`（不是 QML 值类型）。
    Q_PROPERTY(qreal tileAX READ tileAX NOTIFY tilesChanged)
    Q_PROPERTY(qreal tileAY READ tileAY NOTIFY tilesChanged)
    Q_PROPERTY(qreal tileAW READ tileAW NOTIFY tilesChanged)
    Q_PROPERTY(qreal tileAH READ tileAH NOTIFY tilesChanged)
    Q_PROPERTY(qreal tileAPanX READ tileAPanX NOTIFY tilesChanged)
    Q_PROPERTY(qreal tileAPanY READ tileAPanY NOTIFY tilesChanged)
    Q_PROPERTY(qreal tileBX READ tileBX NOTIFY tilesChanged)
    Q_PROPERTY(qreal tileBY READ tileBY NOTIFY tilesChanged)
    Q_PROPERTY(qreal tileBW READ tileBW NOTIFY tilesChanged)
    Q_PROPERTY(qreal tileBH READ tileBH NOTIFY tilesChanged)
    Q_PROPERTY(qreal tileBPanX READ tileBPanX NOTIFY tilesChanged)
    Q_PROPERTY(qreal tileBPanY READ tileBPanY NOTIFY tilesChanged)
    //   循环（到头怎么办）＝ 会话级、不写盘：0 不循环 / 1 全部循环 / 2 文件夹循环
    //   （**值就是界面的菜单下标**，一份表示）
    Q_PROPERTY(int loopMode READ loopMode WRITE setLoopMode NOTIFY loopModeChanged)
    //   上一 / 下一文件夹的**目标名字**（空 ⇒ 界面把按钮灰掉）
    Q_PROPERTY(QString prevFolderName READ prevFolderName NOTIFY currentChanged)
    Q_PROPERTY(QString nextFolderName READ nextFolderName NOTIFY currentChanged)
    Q_PROPERTY(bool loading READ loading NOTIFY loadingChanged)
    //   派生值：本屏条目里有"等密码"的结论（且用户没取消过）就为真 —— 界面据此显示
    //   "无密码，无法查看"的占位说明；拿到密码后由 `retryNeedingPassword()` 自然变假。
    Q_PROPERTY(bool screenNeedsPassword READ screenNeedsPassword NOTIFY currentChanged)
    //   当前这一屏的**文件名**（双幅两页时用 " · " 连起来；多页文件是 "file [k/N]"）——
    //   顶栏显示用，派生值，不改任何状态
    Q_PROPERTY(QString currentName READ currentName NOTIFY currentChanged)
    //   当前这一屏第一幅**相对来源根的路径**（顶栏用；与 OSD 的"路径"行同一份实现）
    Q_PROPERTY(QString relativePath READ relativePath NOTIFY currentChanged)
    //   ★ 幻灯片（13 §九·补·二）：`playing` **只是一个状态**（没有幻灯片对象）
    Q_PROPERTY(bool playing READ playing WRITE setPlaying NOTIFY playingChanged)
    Q_PROPERTY(int cursor READ cursor WRITE setCursor NOTIFY currentChanged)  // 写 = 跳转；= 本屏起点

    // ── 阅读视图态（**viewer 领域**，2026-10-20 定案）────────────────────────
    //   随 viewer 生灭；**初值由上层从全局设置下发**（`UiModel::applyViewerDefaults`）。
    //   UI（底栏）上的调整只改这里，**不回写**全局默认；只有设置对话框才落盘。
    //   单位：zoom = 设备像素/源像素；pan = 设备像素；视口也是设备像素（QML 报逻辑尺寸 + dpr）。
    Q_PROPERTY(int   fitMode READ fitMode WRITE setFitMode NOTIFY fitModeChanged)
    Q_PROPERTY(qreal zoom READ zoom WRITE setZoom NOTIFY zoomChanged)
    Q_PROPERTY(qreal panX READ panX WRITE setPanX NOTIFY panChanged)
    Q_PROPERTY(qreal panY READ panY WRITE setPanY NOTIFY panChanged)
    Q_PROPERTY(bool  zoomLocked READ zoomLocked WRITE setZoomLocked NOTIFY zoomLockedChanged)
    //   ── 条漫（Webtoon）模式（2026-12-08）──────────────────────────────────
    //     独立的阅读交互：整套 UI 换掉、纵向连续滚动、无间隙；
    //     `zoom` 在这一模式下是**列宽倍率**（1 = 满宽，可 < 1），不是"设备像素/源像素"。
    //     位置仍是"条目 + 条目内源像素 y"（`scrollY`）。
    Q_PROPERTY(bool webtoon READ webtoon WRITE setWebtoon NOTIFY webtoonChanged)
    Q_PROPERTY(qreal webtoonScrollY READ webtoonScrollY WRITE setWebtoonScrollY
                             NOTIFY webtoonScrollYChanged)
    //   条漫的缩放**独立于**页模式 `zoom`（后者是"设备像素/源像素"，这里是列宽倍率）
    Q_PROPERTY(qreal webtoonZoom READ webtoonZoom WRITE setWebtoonZoom
                             NOTIFY webtoonZoomChanged)
    //   条漫**自动滚动速度**（逻辑像素/秒）：与幻灯片间隔是**两个量**（不共用、不换算）
    Q_PROPERTY(int webtoonSpeed READ webtoonSpeed WRITE setWebtoonSpeed
                             NOTIFY webtoonSpeedChanged)
    Q_PROPERTY(qreal webtoonTotalH READ webtoonTotalH NOTIFY webtoonScrollYChanged)
    Q_PROPERTY(int webtoonIndex READ webtoonIndex NOTIFY webtoonScrollYChanged)
    Q_PROPERTY(QObject *slot0 READ slot0 CONSTANT)
    Q_PROPERTY(QObject *slot1 READ slot1 CONSTANT)
    Q_PROPERTY(QObject *slot2 READ slot2 CONSTANT)
    Q_PROPERTY(QObject *slot3 READ slot3 CONSTANT)
    Q_PROPERTY(QObject *slot4 READ slot4 CONSTANT)
    Q_PROPERTY(QObject *slot5 READ slot5 CONSTANT)
    Q_PROPERTY(bool  osdVisible READ osdVisible WRITE setOsdVisible NOTIFY osdVisibleChanged)
    Q_PROPERTY(QString scaleAlgorithm READ scaleAlgorithm WRITE setScaleAlgorithm
                                    NOTIFY scaleAlgorithmChanged)
    Q_PROPERTY(int   intervalMs READ intervalMs WRITE setIntervalMs NOTIFY intervalChanged)
    Q_PROPERTY(int count READ itemCount NOTIFY currentChanged)             // 条目总数
    Q_PROPERTY(int totalPages READ totalPages NOTIFY currentChanged)       // = count（口径不变：按条目）
    Q_PROPERTY(int currentPage READ currentPage NOTIFY currentChanged)     // = cursor（本屏起点）


public:
    explicit ViewerModel(bool prefetchEnabled, QObject *parent = nullptr);
    //   ★ 预取是**运行时开关**（设置里改它不该重建 reader，更不该重扫来源）：
    //     关掉 ⇒ 只备本屏；打开 ⇒ 深度按"翻页速度 × 单张耗时"自己算（`prefetchdepth.h`）。
    //     ★ 2026-12-09 用户定：不再有"预取窗口 0–8"这个数字档位。
    void setPrefetchEnabled(bool on);
    bool prefetchEnabled() const { return m_prefetchOn; }
    ~ViewerModel() override;

    ViewerModel(const ViewerModel &) = delete;
    ViewerModel &operator=(const ViewerModel &) = delete;

    void setSequence(const Sequence *seq);   // 来源（非拥有）
    void sequenceChanged();                  // 序列长进了
    Q_INVOKABLE void stepPage(int delta);    // ±1 屏（前进量由序列按版面算）
    //   ★ 初始位置（在 `setSequence` 之前给）：恢复进度 / 从第 N 条开始，
    //     **初始化时就在那儿**，不需要装载完再 `jump()`（用户 2026-11-04）。
    void setStartPosition(int imageIndex);
    Q_INVOKABLE void jump(int imageIndex);   // 跳到某一条（时间轴拖 / 浏览里选中）
    Q_INVOKABLE void stepFolder(int delta);  // ★ 给 QML 的同一件事（`delta` = ±1）
    Q_INVOKABLE void togglePlaying();        // ★ 幻灯片：播放 ⇄ 暂停（`Space` / ⏯）
    //   ★★ **显示时钟**（2026-11-06 用户定）：QML 每**呈现一帧**调一次（`QtQuick.FrameAnimation`）。
    //     幻灯片的换屏**只在这里发生**，而且**每帧最多换一屏** ⇒ 每一屏都至少被画出一帧，
    //     0 ms 也不会"一帧跳两三页"。与间隔的关系：间隔到点只置 `m_beatElapsed`，
    //     真正换屏要等"下一帧"（`framePresented`）——节奏 = **刷新率与间隔共同决定**。
    Q_INVOKABLE void framePresented();

    // ── 幻灯片（规则见设计 13 §九·补·二）────────────────────────────────
    //   ★ 没有幻灯片对象：只有 `playing` 一个状态 + 一个**单发闹钟**（只报时）+
    //     一个**推进等待位**（一个 bool）+ 一个**折叠器**（等缓存期间的进度事件，一个槽）。
    //   ★ 节奏一律由**单调时钟**算：`到期 = 请求时刻 + 间隔`（间隔是下限，准备耗时吃掉间隔）。
    bool playing() const { return m_playing; }
    void setPlaying(bool on);
    int  intervalMs() const { return m_intervalMs; }
    void setIntervalMs(int ms);                              // 由上层从设置下发
    using NowFn = std::function<qint64()>;                   // 时间源（自检注入虚拟时钟）
    void setNowFn(NowFn fn) { m_now = std::move(fn); }

    // ── 视图态（几何只有一处：zoom/pan + fit 命令，见 gpuscale.h）──────────
    int   fitMode() const { return m_fitMode; }
    void  setFitMode(int m);              // fit 是**命令**：算一次 zoom（pan=0）
    qreal zoom() const { return m_zoom; }
    void  setZoom(qreal v);
    qreal panX() const { return m_panX; }
    void  setPanX(qreal v);
    qreal panY() const { return m_panY; }
    void  setPanY(qreal v);
    bool  zoomLocked() const { return m_zoomLocked; }
    //   ── 条漫 ──
    bool  webtoon() const { return m_webtoon; }
    void  setWebtoon(bool on);
    qreal webtoonScrollY() const;                      // **派生**：itemY(pos) + 偏移
    void  setWebtoonScrollY(qreal y);
    qreal webtoonTotalH() const;
    qreal webtoonZoom() const { return m_wtScale; }
    int   webtoonSpeed() const { return m_wtSpeedPx; }
    void  setWebtoonSpeed(int pxPerSec);
    void  setWebtoonZoom(qreal s);
    //   条漫缩放的**唯一范围**：屏宽的 1/4 ～ **1 倍**（用户 2026-12-08 定）。
    //   ★ 上限就是窗口宽：列宽超过窗口就要横向 pan，而"纵向流 + 横向 pan"这套逻辑
    //     会把滚动/位置/切片全搅在一起 —— 索性不允许（要看细节用页模式）。
    static constexpr qreal kWebtoonMinZoom = 0.25;
    static constexpr qreal kWebtoonMaxZoom = 1.0;
    int   webtoonIndex() const;
    //   ★ 槽位是 `QVector`（数量可变），访问器按越界安全取；
    //     QML 侧固定实例化 slot0..slot5（构造时就给了 >=6 个槽）。
    //   ★ 槽位是**懒计算的缓存**（画布按 y 现算）⇒ 任何读它的人都先让清单现算一次，
    //     否则读到的是上一次的（用户 2026-12-09）。
    QObject *slotAt(int k) const
    {
        ensureSurfaces();
        return (k >= 0 && k < m_slots.size()) ? m_slots[k] : nullptr;
    }
    //   ── `app::CanvasSource`：画布组件照这份留存清单整份重画 ──
    int    surfaceCount() const override { ensureSurfaces(); return m_slots.size(); }
    QImage surfaceImage(int i) const override { ensureSurfaces(); return (i >= 0 && i < m_slots.size()) ? m_slots[i]->image() : QImage(); }
    QSize  surfaceSrcSize(int i) const override { ensureSurfaces(); return (i >= 0 && i < m_slots.size()) ? m_slots[i]->srcSize() : QSize(); }
    QRect  surfaceSrcRect(int i) const override { ensureSurfaces(); return (i >= 0 && i < m_slots.size()) ? m_slots[i]->srcRect() : QRect(); }
    QRect  surfaceDstRect(int i) const override { ensureSurfaces(); return (i >= 0 && i < m_slots.size()) ? m_slots[i]->dstRect() : QRect(); }
    qreal  surfaceScale(int i) const override { ensureSurfaces(); return (i >= 0 && i < m_slots.size()) ? m_slots[i]->scale() : 1.0; }
    QSize  surfaceFullSize(int i) const override { ensureSurfaces(); return (i >= 0 && i < m_slots.size()) ? m_slots[i]->full() : QSize(); }
    QPoint surfaceOff(int i) const override { ensureSurfaces(); return (i >= 0 && i < m_slots.size()) ? m_slots[i]->off() : QPoint(); }
    QObject *slot0() const { return slotAt(0); }
    QObject *slot1() const { return slotAt(1); }
    QObject *slot2() const { return slotAt(2); }
    QObject *slot3() const { return slotAt(3); }
    QObject *slot4() const { return slotAt(4); }
    QObject *slot5() const { return slotAt(5); }
    void  setZoomLocked(bool on);
    bool  osdVisible() const { return m_osdVisible; }
    void  setOsdVisible(bool on);
    QString scaleAlgorithm() const { return m_scaleAlgorithm; }
    void  setScaleAlgorithm(const QString &key);   // 键串（nearest|smooth|bicubic|lanczos2|lanczos3）
    Q_INVOKABLE void setViewport(qreal logicalW, qreal logicalH, qreal dpr);
    //   条漫：滚到第 i 条顶部（时间轴 / 跳转用）
    Q_INVOKABLE void webtoonSeek(int item);
    //   条漫：按**屏的比例**滚动（↑↓ = 0.25，PgUp/PgDn = 1）
    Q_INVOKABLE void webtoonScrollStep(qreal screens);
    //   条漫：倍率乘一个系数（滚轮 / +/-；连续，不是档位表）
    Q_INVOKABLE void webtoonZoomBy(qreal factor);
    //   条漫存档：当前位置的"条目内**源像素** y" / 按它恢复（视口还没到就先记着）
    qreal webtoonItemOffsetPx() const;
    void  webtoonSeekOffset(int item, qreal srcOffsetPx);
    Q_INVOKABLE void applyFit();
    Q_INVOKABLE void panBy(qreal dx, qreal dy);
    //   ★ 加密压缩包（设计 22 §5.3）：用户提交了密码 ⇒ 把**所有"等密码"的结论**清掉再重取。
    //     唯一调用点 = "提交密码"，**不做任何自动重试**。
    Q_INVOKABLE void retryNeedingPassword();
    //   ★ 用户**取消**了密码输入（`Sequence::declinePassword`）：那一格从"等密码"降级成"缺"，
    //     前端要**重判一次**才能跳屏 / 挂节拍（否则幻灯片会停在一页永远等不到的图上）。
    //     与上面的区别：**不重取、不清别的结论**。
    void passwordStateChanged();
    //   ★ 时间轴悬停预览的**查询**（用户 2026-11-03 / 2026-11-06 定稿的模型，见 .cpp 头注释）：
    //     以 `center` 为中心取邻近条目，按固定高度等比铺开，返回
    //     `items: [{ index, x, w, h, url }]`（url 是 `image://preview/…`）。
    //     GUI 线程调用；位置表交给 provider 解码。
    //     `heightPx` = 图片解码高度；`maxWidthPx` = 窗口宽度（铺满即停，最多 40 张）。
    //   返回 { items, stripX, index, ready }：
    //     · `stripX` = 整条该在的 x（Row 的唯一来源）；
    //     · `index`  = 这一批**居中那一页**（前端据此在 `items` 里查那一张算定位框）；
    //     · `ready`  = 缩略图**全部有结论**（解出来了 / 判了"解不出来"），界面据此决定换不换。
    //   ★ **不返回定位框的坐标**（用户 2026-11-06）：框的位置/宽度由前端按 `index` / `hoverIndex`
    //     从 `items[index].x` / `.w` + `stripX` **现算** —— 以前返回的 `focusX` / `focusW` 是
    //     某一批数据的快照，条一隐藏就被清成 0，再出现时框会从 0 飞过来（用户实测）。
    //   ★ **本函数不发活**（只算几何 + 登记位置表）：派活是 `previewEnsure()`，且只在"组件空闲"
    //     时由前端调用 —— 调度归前端（用户 2026-11-06）。
    //   `gapPx` = 预览条**图片之间的间距**（由 QML 的 `Theme.spaceSm` 传进来，
    //   不能在 C++ 里另写一个数 —— 否则布局和定位框的计算会差一点，用户 2026-11-03 指出）
    Q_INVOKABLE QVariantMap previewStrip(int center, int heightPx, int maxWidthPx, int gapPx);
    //   预览条里"第 index 条"的**显示宽度**（数据来自序列本身，不看预览条里有没有它）
    Q_INVOKABLE int previewItemWidth(int index, int heightPx) const;

    //   ★★ 派活（用户 2026-11-06 定的模型）：只派"此刻还缺的"那几张 ——
    //     已缓存 / 已判失败 / 正在解**都跳过**（幂等：调一次和调十次一样，不会重复解）。
    //     **忙的时候不派**（返回 false）：前端据此保持"忙"，等 `previewIdle` 再按当时的位置重算。
    //     返回 true = 这一批开跑了（前端置"忙"）。
    Q_INVOKABLE bool previewEnsure(int center, int heightPx, int maxWidthPx, int gapPx);
    //   退出前用：正在解码的条目数（有界排空用）
    int inFlightCount() const { return m_inFlight; }
    //   退出前用：停掉预览批次（不停在飞的那几个，只不再派新活）
    void shutdownPreviewWork();
    //   预览用的共享表（由 `UiModel` 持有、provider 读取）
    void setPreviewStore(const std::shared_ptr<PreviewStore> &store) { m_previewStore = store; }
    //   把 pan 夹回当前 zoom/视口允许的范围（视口/dpr 变化后必须调，否则 VM 与渲染不一致）
    void clampPan();
    //   换了一屏之后**位置**归位：向前 ⇒ 左上角；向后 ⇒ 右下角（x/y 同一规则，issue #9）
    void placePanForNewScreen();
    Q_INVOKABLE void zoomAtPoint(qreal factor, qreal anchorX, qreal anchorY);
    //   绝对倍率（1 = 100%，即 1 图像像素 = 1 设备像素）：居中显示，并让 fit 让位
    Q_INVOKABLE void zoomToRatio(qreal ratio);
    //   Chrome 式**档位**缩放：`dir > 0` 放大一档、`< 0` 缩小一档（档位见 .cpp）
    Q_INVOKABLE void zoomStep(int dir);

    // ── OSD 信息行（**按需读取**，用户 2026-10-21 定案）─────────────────────
    //   ★ 不是属性、没有 NOTIFY、不进任何成员：EXIF / 尺寸 / 色彩空间是**信息性数据**
    //     （AGENTS.md「信息性数据用 getter，不进 VM 状态」），界面要看时才读一次。
    //   返回"列"：单幅 1 列、双幅 2 列；每列 = 该幅的行（`{k, v, section}`；
    //   EXIF 行**有才出现** —— 不同图片标签集不同，绝不固化）。
    //   ★ OSD 的"贵"数据（probe + EXIF）改成**工作线程**读（2026-12-09）：
    //     GUI 线程上做"容器取成员 + EXIF"实测 p50 = 16 ms / p90 = 129 ms（4103 张的收藏库），
    //     每换一屏都要卡一下。行先用序列里已知的信息拼出来，读完再补。
    //   ★ 快翻时**降级**（只显示已知行）：阈值 `kOsdFastFlipRate`，不做别的状态机 ——
    //     工作线程返回时图可能已经翻过去了，那份详细数据本来也没人看。
    //   这个计数器在"详细数据到了"或"快翻/慢下来的状态变了"时 +1：QML 把它并进
    //   `screenKey()`，于是**不用额外信号连接**也能触发一次重建。
    Q_PROPERTY(int osdRevision READ osdRevision NOTIFY osdDetailReady)
    int osdRevision() const { return m_osdRevision; }
    Q_INVOKABLE QVariantList osdRows();
    //   ★ "停下来补一下"（用户 2026-12-09）：OSD 显示期间由 QML 的 200 ms 兜底轮询调用 ——
    //     幻灯片停了 / 条漫不滚了以后，如果当前屏还有条目**从没派过** probe，就返回 true，
    //     前端据此重建一次（那次 `osdRows()` 会把活派出去）。
    //     已派过（含在飞占位）就返回 false，不会 200 ms 一次地反复重建。
    Q_INVOKABLE bool osdNeedsDetail();

    QImage imageA() const { return m_imageA; }
    QImage imageB() const { return m_imageB; }      // 单幅 / 坏的空位：空图
    int  keyCount() const { return m_keyCount; }
    bool doublePage() const { return m_layout == app::Layout::Double; }
    int  canvasWidth() const { return canvasSize().width(); }
    int  canvasHeight() const { return canvasSize().height(); }
    qreal tileAX() const { return m_tile[0].x; }
    qreal tileAY() const { return m_tile[0].y; }
    qreal tileAW() const { return m_tile[0].w; }
    qreal tileAH() const { return m_tile[0].h; }
    qreal tileAPanX() const { return m_tile[0].panX; }
    qreal tileAPanY() const { return m_tile[0].panY; }
    qreal tileBX() const { return m_tile[1].x; }
    qreal tileBY() const { return m_tile[1].y; }
    qreal tileBW() const { return m_tile[1].w; }
    qreal tileBH() const { return m_tile[1].h; }
    qreal tileBPanX() const { return m_tile[1].panX; }
    qreal tileBPanY() const { return m_tile[1].panY; }
    void setDoublePage(bool on);                    // 换版面（保留当前位置，屏重算）
    int  loopMode() const { return int(m_loop); }
    void setLoopMode(int mode);                     // 写 = 换循环模式（不写盘；进沉浸视图回默认）
    QString currentName() const;
    //   条漫里"当前位置"是窗口顶部那一条 ⇒ 文件名 / 路径 / OSD 都跟它
    QString relativePath() const { return m_webtoon ? relativePathOf(cursor()) : m_screenPath; }
    QString prevFolderName() const;
    QString nextFolderName() const;
    bool loading() const { return m_loading; }
    bool screenNeedsPassword() const;               // 本屏有空着等密码的图（派生）
    //   条漫里没有"屏"：`cursor` / `currentPage` 就是**窗口顶部那一条**（顶栏进度、存档据此）
    int  cursor() const { return m_webtoon ? webtoonIndex() : m_cursor; }
    void setCursor(int index) { jump(index); }
    int  itemCount() const { return m_seq ? m_seq->count() : 0; }
    int  totalPages() const { return itemCount(); } // 口径不变：按条目
    int  currentPage() const { return cursor(); }

Q_SIGNALS:
    void currentChanged();
    void imageAChanged();
    void imageBChanged();
    void doublePageChanged();
    void fitModeChanged();
    void zoomChanged();
    void tilesChanged();
    void webtoonChanged();
    void webtoonScrollYChanged();
    void webtoonZoomChanged();
    //   "画面上的每张图"变了（滚动 / 缩放 / 换页 / 图到了）⇒ 画布组件重画一次
    void surfacesChanged();

    void webtoonSpeedChanged();          // 切片的几何变了（zoom / pan / 视口 / 画布内容）
    //   ★ 解码失败且原因是密码：`item` = 条目下标，`level` = 层号（0 = 最外层容器）
    void passwordRequired(int item, int level);
    //   ★ 预览批次的**完成通知**（用户 2026-11-06）：一批跑完 = **组件回到空闲**。
    //     **不带批次号、不带 key 列表** —— 前端收到后按"此刻"的位置重算所需集合：
    //     齐了就显示、没齐就再派。位置早滑走了也不用管（从来就没有队列，只有"当前需求"）。
    void previewIdle();
    void panChanged();
    void zoomLockedChanged();
    void osdVisibleChanged();
    //   OSD 的详细数据到了 / 快翻状态变了（配合 `osdRevision`，见 `osdRows` 的注释）
    void osdDetailReady();
    void scaleAlgorithmChanged();
    void intervalChanged();
    void loopModeChanged();
    void loadingChanged();
    void playingChanged();
    //   瞬时提示（幻灯片到头）。上层（`UiModel`）转发到 `UiModel::notify`。
    void notice(const QString &text);

private:
    //   一个条目在**后台线**里的状态：在飞 / 备好（备好的图可能是占位图）。
    //   ★ "缺"与"等密码"**不在这张表里** —— 它们是结论（各一张小表），不占额度、不再派活。
    struct Entry {
        //   ★ `Wait` = 读失败、**等重试**（2026-12-09 冷盘那次）：以前一次读不到就
        //     `markMissing()` 永久跳过 —— 冷盘/休眠盘第一次访问失败一次，那一条就再也
        //     不出来（黑屏且没有任何日志）。现在最多重试 3 次（退避 1/2/4 s）才判"缺"。
        enum class State { InFlight, Ready, Wait };
        State  state  = State::InFlight;
        bool   pinned = false;              // 属于当前屏 ⇒ 独立槽位（不占 `L`、不淘汰）
        QImage image;                       // 只有"备好"才有
        qint64 requestedMs = 0;             // 派活时刻（诊断：排队 + 解码耗时）
        int    tries = 0;                   // 失败次数（= 已重试次数）
        qint64 retryAtMs = 0;               // `Wait` 状态：到这个时刻再派一次
    };

    //   ★ **post 交接点没有锁**：工作线程**完全不碰 `ViewerModel`**，也**不读**下面两个字段
    //     —— 它只解码 + 把结果 post 给一个**长期存在的主线程对象**（见 .cpp 的 `preload`）。
    //     `valid` / `target` 的读（那条 lambda）与析构的写**同在主线程** ⇒ 不需要锁、不需要 atomic。
    //   ★ 每个实例有**自己的一份**：`ViewerModel` 是短的（随查看建了又毁）⇒ 销毁置空之后，
    //     还在路上的结果**全部丢弃**（正常路径，不是异常情况）。
    //   `Poster` 由 `shared_ptr` 持有 ⇒ 工作线程在结果排队期间用它也不会悬空。
    struct Poster {
        bool          valid  = true;
        ViewerModel  *target = nullptr;   // 析构置空 ⇒ 在飞结果不再碰本对象
    };

    // ── 工作线程 ────────────────────────────────────────────────────────
    //   只做两件：加载并解码（生产实现 = `imageread::load`）；解完把结果 post 回主线程。
    //   ★ **不做取消**；解码失败分三种（缺 / 等密码 / 占位图），见 `.cpp` 的 `preload`。
    void preload(const Sequence::Item &imageMeta, int item);

    // ── 结果回主线程 ────────────────────────────────────────────────────
    //   先比记号，再比"条目表里还要不要这一条"；任一条不符 ⇒ 直接丢（白干，不算数）。
    //   ★ 用**条目下标**交接（不是槽位号）：条目表是 `item → Entry`，中间没有可复用的槽。
    //   `readMs` / `decodeMs` = 工作线程量的两段耗时（预取自适应的输入，§15）
    void onLoaded(quint64 epoch, int item, const QImage &image, int passwordLevel,
                  bool passwordUsed, qint64 readMs, qint64 decodeMs);

    // ══ 后台线：预取（**只**生产"某条目有结论"这一事实）══════════════════════
    //   每拍重算 desired（本屏 pinned → 行进方向 ahead = L 张 → 反方向**只保留** ≤2 张）：
    //   派缺失的、丢不要的。**幂等**：同一状态下重算不产生任何副作用。
    void reconcile();
    //   完成一条后的通知（投递到 GUI 线程、**合并去抖**）：前端收到后自己检查当前屏。
    void notifyFrontend();

    // ══ 前端线：屏 / 节拍 ══════════════════════════════════════════════════
    //   `stepDir` = 这次是"换一屏"（±1）；0 = 跳转 / 换版面（方向回前向）。
    void act(int target, int stepDir);
    //   ★ **唯一**决定「显示 / 宣布 / 跳屏 / 问密码」的地方（以前叫 `judge()`）。
    void evaluateScreen();
    //   写 `imageA` / `imageB` / `cursor` / 文件名。★ **一屏只调一次**（全屏稳定后、宣布前）：
    //   双幅绝不"先出一格"（一屏两次渲染；两次提交挤同一帧，**后一次＝右半**会被刷新率吃掉）。
    void updateDisplay(int start, const QVector<int> &items);
    //   宣布这一屏（记"已宣布的屏" + `onScreenUp()`）；同一屏只宣布一次。
    void announce(int start, const QVector<int> &items);
    bool isAnnounced(int start, const QVector<int> &items) const;
    void clearAnnounced();
    //   本屏每个位置的**前端口径**状态：有图 / 缺 / 还没结论。
    //   ★ 区间外（文件夹循环跨边界那一格）算"缺"：不显示，也不等它。
    enum class Cell { Ready, Missing, Pending };
    Cell cellOf(int item) const;
    //   本屏每个位置都有结论（有图 / 缺 / 等密码）= **不在等缓存**（节拍能不能挂看它）。
    bool screenSettled() const;
    //   浮层的**唯一更新入口**：按当前状态当场算「该不该显示」（见类头 loading 那条）。
    void updateLoading();

    // ── 条目表（后台线写、前端只读）────────────────────────────────────────
    bool entryReady(int item) const;                 // 备好（真图或占位图）
    QImage imageOf(int item) const;
    //   "还没解出来"时的占位（全应用复用的一张 8×8）；**缺**（真没有）才不画
    bool isMissing(int item) const { return m_missing.contains(item); }
    bool waitsPassword(int item) const { return m_needsPassword.contains(item); }
    void markMissing(int item);                      // 缺（**不占额度、不重试**）
    void markNeedsPassword(int item, int level);     // 等密码（拿到密码后由上层清）

    // ── 版面 / 屏 ────────────────────────────────────────────────────────
    //   本屏 = 单幅的"这一条" / 双幅的"这一对"（**屏是视图的说法**，由版面选）；
    //   双幅那一对的位置由序列的**配对表**给（`pairStart` / `pairAt`），本类不自己算。
    int  screenStart(int item) const;
    QVector<int> screenItems(int start) const;
    // ── 循环（到头怎么办）────────────────────────────────────────────────
    //   三个值：**不循环**（到头就是到头）/ **全部循环**（末尾回开头）/ **文件夹循环**
    //   （只在**当前这一条所在容器**的区间里环绕）。
    //   ★ 循环**归本类**（`Sequence` 只描述序列）；判定**只看当前 index**（不按屏讨论）。
    enum class Loop { None = 0, All = 1, Folder = 2 };
    QPair<int, int> loopScope() const;          // 当前 index 所在容器的区间（O(1)，序列给）
    bool inLoopScope(int item) const;           // 这一条在不在本次循环的区间里
    int  lastScreenStart() const;               // 最后一屏的起点
    int  wrapTarget(int dir) const;             // 文件夹循环的回绕目标（区间两端所在那屏）
    // ★★ **上一个 / 下一个文件夹**（用户 2026-10-19 定案；**规则在本类**，序列只给事实表）：
    //   · 候选 = 序列的容器区间表（根不在里面）；**包含当前 index 的容器距离 ≤ 0 ⇒ 排除**
    //     （你正躺在它里面 —— 所以"在深层"与"在上层"候选集合不同，这是**看当前状态**的判定）；
    //   · 下一个 = `first_index > 当前 index` 里**最近**的（first 最小的）；
    //     上一个 = `last_index < 当前 index` 里**最近**的（last 最大的）；
    //   · **距离并列**（同一个 first / 同一个 last ⇒ 只可能是嵌套链）⇒ 取**最上层**那个
    //     （`level` 最小的）—— 名字与落点都取它；
    //   · 落点 = 那个容器的**第一条图**（双幅由配对表锚定到含它的那一屏）；
    //   · 名字 = 那个容器**自己**的 `label`（单段，不取落点那条图的 `folderLabel`）。
    //   返回**容器节点下标**；-1 = 到头（不循环 / 区间外）。
    //   ★ **文件夹内循环（`Loop::Folder`）⇒ 两个按钮禁用置灰、不许切文件夹**
    //     （用户 2026-10-19；以前到头会拿当前文件夹名顶上、还会跳到区间外）。
    int  adjacentFolderNode(int dir) const;     // dir > 0 = 下一个，< 0 = 上一个（二分）
    int  edgeFolderNode(int dir) const;         // 全部循环的回绕：第一个 / 最后一个容器
    QString folderNameOfNode(int node) const;   // 容器自己的名字（单段）
    //   换一屏：**单幅** = 相邻一条；**双幅** = 问序列的配对表（+本对张数）。到头 ⇒ -1。
    //   ⇒ "±本对张数"的算术在序列的配对表里，本类只做"这次用一条还是用一对"的选择。
    int  nextScreen(int start, int dir) const;
    //   本屏有没有"要密码"的条目（有就**不跳屏**：停在原地等用户输密码，见设计 22 §5.3）
    bool screenWaitsPassword(const QVector<int> &items) const;
    //   这一条的容器**本次会话已经被用户取消过密码** ⇒ 当"缺"处理（否则幻灯片会停在这儿不动）。
    bool passwordDeclined(int item) const;
    //   ★ 弹框**由"当前这一屏"触发**，不由任意一条解码失败触发：预取到的邻居缺密码不该打断
    //     用户（否则打开一份漫画会连着弹好几个卷）。见设计 22 §5.3。
    void maybeAskPassword(const QVector<int> &items);

    //   ★★ 解码并发（**实时值**）：`min(本屏未满足的图数 + L, 核数)`。
    //     「未满足」= 本屏还没拿到图、且不是缺 / 不是等密码的格（真正要解的那几张）——
    //     本屏越接近齐，这条线越低（本屏齐了就只剩预取在跑）。
    //   ★ 慢盘实测（150 页、1.45 MB/页、NOBUF）：1 线程 18 页/s、4 线程 51、8 线程 121
    //     ⇒ 想连续 60 fps 双幅要约 8 并发。`L` 由翻页速度算出来（§15），这条线跟着它。
    int inFlightLimit() const;

    // ── 预取自适应的两个**实测**输入（2026-12-09）────────────────────────
    int    prefetchDepth() const;          // 派生 L（开关关 ⇒ 0）
    double demandRateItemsPerS() const;    // 当前"消费速度"（张/s）
    //   单条**解码后**的字节数（RGBA8）；尺寸未知按 `prefetch::kUnknownItemBytes` 估，
    //   用来给"要派的那批条目"卡累计字节预算（窗口洪水修复，2026-12-09）
    qint64 itemBytes(int item) const;
    void   noteScreenAdvance(int items);   // 换屏采样（页模式手翻）
    void   noteWebtoonScroll(qreal dyPx);  // 条漫滚动采样（px 位移累加后换算成条/s）

    //   反方向**只保留不预取**的条数（用户 2026-12-09：「保留已经经过的一两张」）
    static constexpr int    kRetainedBehind   = 2;
    //   空闲判定：这么久没换屏 ⇒ 速度按 0 算（L 回到下限 1）
    static constexpr qint64 kIdleResetMs      = 1500;
    //   帧间隔（幻灯片 0 ms 时"需求速度"按 60 fps 算）
    static constexpr qint64 kFrameIntervalMs  = 16;

    bool   m_prefetchOn = true;              // 预取开关（设置里的那个）
    int    m_depth      = 0;                 // 派生：当前预取深度 L（开关关 ⇒ 0）
    double m_rateItemsPerS = 0.0;            // 实测翻页速度 EMA（张/s）
    double m_decodeMs      = 60.0;           // 单张耗时 EMA（读字节 + 解码；样本不足按 60）
    //   ★ 最近 256 张里**最慢的那一张**（2026-12-09）：跨卷第一张要 120–370 ms，
    //     是普通张（30–40 ms）的好几倍，用 EMA 算深度会把它平均掉 ⇒ 跨卷必然来不及。
    QVector<int> m_decodeRing;               // 最近 256 个样本（ms）
    int    m_decodePeakMs  = 60;             // 上面那批里的最大值
    qint64 m_advanceMs     = 0;              // 上一次换屏的时刻（0 = 没有样本）
    qint64 m_wtRateMs      = 0;              // 条漫速度采样窗口起点
    qreal  m_wtRateDy      = 0.0;            // 窗口内累计 |Δy|
    const Sequence *m_seq = nullptr;         // 来源（非拥有；只有主线程读）
    std::shared_ptr<Poster> m_poster;        // 工作线程 post 回来的落点（见上）

    // ── 后台线状态（全在主线程）──────────────────────────────────────────
    //   条目表：在飞 / 备好。**容量只算 lookahead**（`!pinned` 的条数 ≤ `L`）；
    //   pinned 那 1~2 条独立成组，不占 `L`、不淘汰。换来源 / 换到不要的位置时直接删。
    QHash<int, Entry> m_entries;
    //   "缺"的结论：**不占**额度、**不重试**（这就是"缺不重派"的依据）；
    //   同一次查看内一直保留，换来源时清空。
    QSet<int> m_missing;
    //   "等密码"的结论：条目 → 密码层号。拿到密码（`retryNeedingPassword`）后整张清掉重取。
    QHash<int, int> m_needsPassword;
    //   前端通知的合并标记（同一轮事件里多次完成只判一次；见 `.cpp` 的 `notifyFrontend`）
    bool    m_notifyPending = false;
    struct PreviewJob { QString key; imageread::Location loc; QSize target; };
    std::shared_ptr<PreviewStore> m_previewStore;   // 预览位置表（provider 线程读）
    //   ★★ 预览的三块状态（用户 2026-11-06 定稿；**全在主线程**，工作线程只写 `store->images`）：
    //     · `m_previewBusy`：派了活、还没收到 finish ⇒ **前端不该再派**（"只有空闲才发"）；
    //     · `m_previewInFlight`：正在解的 key —— "缺哪几张"要减掉它们（否则会重复解同一张）；
    //     · `m_previewFailed`：解不出来的 key ⇒ **算已了结**（否则这一批永远不就绪，条永远不换）
    //       且**永不重派**（否则 失败 → 未就绪 → 派活 → 又失败 …… 死循环）。
    //     ★ 没有批次号：通知不带批次，前端每次按"当时"的位置重算 —— 见 `.cpp` 的头注释。
    bool     m_previewBusy    = false;
    bool     m_previewStopped = false;   // 退出中：不再派新活（在飞的回来自然落缓存）
    QSet<QString> m_previewInFlight;
    QSet<QString> m_previewFailed;
    //   ★ 换来源的"代"（2026-11-06）：缓存键里带它 —— 否则换到另一个文件夹后，
    //     `<高度>-<下标>` 会命中**上一个来源**的缩略图（同一序号，图完全不同）。
    //     老图留在表里自然老化（上限 512），不需要谁去清。
    quint64  m_previewGen = 0;
    //   缓存键 = `代-高度-下标`
    QString previewKeyOf(int heightPx, int index) const;
    QFutureWatcher<QString> *m_previewWatcher = nullptr;
    void startPreviewBatch(const QVector<PreviewJob> &jobs);
    //   `center` 附近要铺的那几条（纯几何，O(条数)；`previewStrip` / `previewEnsure` 共用）
    QVector<int> previewNeighbors(int center, int heightPx, int maxWidthPx, int gapPx) const;
    //   "这一张有结论了吗" = 解出来了 ∨ 判了失败（**在飞不算**）
    bool previewSettled(const QString &key) const;
    int             m_promptedItem = -1;   // 已经为哪一条问过密码（不重复问）
    int     m_inFlight = 0;                  // 在飞计数
    int     m_skipped  = 0;                  // 跳过（整屏都缺）计数
    quint64 m_epoch    = 0;                  // 换来源记号（单调递增）

    int    m_pos    = 0;                     // 位置：用户指到的那一条（屏 = 它所在的那一屏）
    int    m_cursor = 0;                     // 上屏那一屏的起点（只在 `updateDisplay` 里写）
    int    m_startIndex = 0;                 // `setSequence` 之后要落在哪一条（一次性）
    QImage m_imageA, m_imageB;               // 上屏内容（没结论 / 没有第二个位置 = 空图）
    int    m_keyCount = 0;                   // 本屏位置数（1 或 2），无屏 = 0
    app::Layout m_layout = app::Layout::Single;   // ★ 版面 = 一份枚举（默认单幅）
    Loop   m_loop = Loop::None;                   // ★ 循环模式（会话级；进沉浸视图回默认）
    bool   m_loading  = true;                // 界面浮层（只有 `updateLoading()` 会写）

    int m_dir = +1;                          // 行进方向（+1 前 / −1 后）：份额按它分前后

    //   ★ **已宣布的那一屏**（屏键 = 起点 + 位置集合）：同一屏只宣布一次，
    //     补图 / 预取完成再来重判时**不挂节拍**（这就是 0ms 卡死的根治点）。
    int          m_announcedStart = -1;      // -1 = 还没有宣布过（换位置 / 换版面就清）
    QVector<int> m_announcedItems;

    // ── 幻灯片（13 §九·补·二）────────────────────────────────────────────
    //   两种等待必须分开：**等闹钟**（本屏已就位，能响应）/ **等缓存**（本屏还没上屏，不能响应）。
    //   进度事件（翻页 / 跳转 / 上一·下一文件夹）在等闹钟时**立刻执行**，
    //   在等缓存时进**折叠器**（一个槽，后到覆盖先到，上屏那一刻执行一次）。
    enum class Want { None, Step, Jump, Folder };   // 折叠器里的那条"最终意图"
    bool    waitingForCache() const;          // 现算：本屏还没结论（= 等缓存）
    void    onBeat();                         // 闹钟到点（按**当时**状态计算）
    void    onScreenUp();                     // 上屏那一刻（在 `announce()` 里调）
    void    foldOrRun(Want w, int arg);       // 进度事件的统一入口（播放态）
    void    runWanted(Want w, int arg, bool folded);
    void    requestScreen(int target, int stepDir);   // 换屏 + 记下"请求时刻"
    //   挂上闹钟（**只在宣布新屏时**；幂等：同一 deadline 不重复 start；等缓存时不挂）
    void    armBeat();
    void    cancelBeat();
    //   ★ **每秒体检**（2026-11-06 用户要求，用来自己跑 5 秒对比预取 0/8）：
    //     每秒打一行 `[ui] viewer: 1s ready=… screens=… started=… inflight=… pending=… L=…`。
    //     · `ready`    = 这一秒里解出图（变成 Ready，含占位图）的**张数**；
    //     · `screens`  = 这一秒里"上新屏"的**屏数**；
    //     · `started`  = 这一秒里**派出去**的解码数；
    //     · `inflight` = 行尾此刻在飞的解码数；
    //     · `pending`  = 本屏还差几张（= 调度器眼里的"未满足"）。
    //     空闲（三项都为 0 且没有在飞）**不打**，免得刷屏。
    void    onStatTick();
    void    stopPlaying(const QString &noticeText);   // 停播（到头）
    qint64  nowMs() const { return m_now ? m_now() : 0; }

    bool     m_playing = false;               // ★ 只是一个状态（没有幻灯片对象）
    int      m_statFrames = 0;                // 每秒体检：这一秒来了多少帧（区分"没帧"和"帧被门挡"）
    int      m_intervalMs = 300;              // 间隔（初值由上层从全局默认下发；UI 改动不回写）

    // ── 视图态（viewer 领域）──
    QSize  canvasSize() const;                // 单幅 = 那一条；双幅 = 两页**按高对齐**拼成的一张画布
    //   双幅：第 i 页的"按高度对齐"系数（= 画布高 / 该页高；两页等高 = 1，用户 2026-12-09）
    qreal  pageHeightAlign(int i) const;
    //   OSD 的"贵"部分（probe + EXIF）**在工作线程读**，按条目缓存（2026-12-09）。
    //   以前是同步 2 槽缓存：OSD 开着时每换一屏就要在 GUI 线程上开容器取成员 + 解 EXIF，
    //   实测 p90 = 129 ms ⇒ 每次换屏 / 换条目都卡一下（用户报的"条漫里卡顿"就是它）。
    struct OsdDetail {
        quint64 epoch = 0;
        bool    ready = false;             // false = 在飞占位
        QSize   size;
        bool    rotated = false;
        QString format;
        int     pages = 1;
        qint64  bytes = -1;
        QString colorSpace;
        QVector<QPair<QString, QString>> exif;   // 已裁好的（键, 值）
        int     exifTotal = 0;
    };
    QHash<int, OsdDetail> m_osdDetail;      // item → 结论
    static constexpr int kOsdCacheMax = 8;  // 只挡"来回翻"，不做大缓存
    static constexpr double kOsdFastFlipRate = 3.0;   // 张/秒：超过就当"快翻"，OSD 降级
    bool m_osdFast = false;                 // 当前是否处于降级态
    int  m_osdRevision = 0;                 // 见上面 `osdRevision` 的注释
    bool updateOsdFast();                   // 算"是不是快翻"，变化时 bump revision（返回是否快翻）
    void requestOsdDetail(int item);        // 派活（幂等：已缓存 / 在飞 / 快翻 ⇒ 不派）
    void onOsdDetail(quint64 epoch, int item, const OsdDetail &d);

    //   一个条目的可见切片（逻辑像素 + 设备像素的 pan）
    struct TileGeom { qreal x = 0, y = 0, w = 0, h = 0, panX = 0, panY = 0; };
    TileGeom m_tile[2];
    void recalcTiles();                       // 重算 m_tile[0..1] 并发 tilesChanged
    int    m_fitMode = 1;                     // 0 原始 / 1 适应窗口 / 2 适应宽度 / 3 适应高度
    qreal  m_zoom = 1.0, m_panX = 0.0, m_panY = 0.0;
    QSize  m_viewport;                        // 设备像素
    qreal  m_dpr = 1.0;
    bool   m_freeZoom = false;                // zoom 被用户改过 ⇒ fit 不再接管（pan 不算）
    bool   m_zoomLocked = false;
    //   ── 条漫（Webtoon）模式状态 ──────────────────────────────────────────
    //     `zoom` 在条漫里是**列宽倍率**（1 = 满宽）；滚动量 = `m_wtScrollY`（**逻辑像素**，
    //      跟 QML 的 Flickable 同一口径，省一次换算）。
    bool   m_webtoon = false;
    qreal  m_wtScale = 1.0;
    int    m_wtSpeedPx = 120;            // 条漫自动滚动：**逻辑像素/秒**
    int    m_wtDir = +1;                 // 条漫滚动方向（+1 往下）：预取额度按它分前后
    qreal  m_wtOffsetPx = 0;             // 条漫：**条目内源像素 y**（页模式恒 0）——位置的一半
    qint64 m_wtLastMs = 0;               // 自动滚动：上一帧的时刻（算 dt）
    //   条漫条目前缀和（滚动是 O(log n)）；列宽 / 视口 / 序列一变就作废
    //   ── 条漫布局（**不依赖设备**，单一事实源）──────────────────────────
    //     colWidth = 最宽那条的宽（源像素）；itemScale = colWidth / 本条宽；
    //     itemOffsetHeight = ceil(itemScale × 本条高)；itemOffset = 前序累加；
    //     totalHeight = 全部累加。全是整数、与窗口无关 ⇒ 窗口变化只改 globalScale。
    mutable QVector<int> m_wtItemOffset;    // 条目顶边（不依赖设备的单位）
    mutable QVector<int> m_wtItemHeight;    // 条目框高（同单位）
    mutable int  m_wtColWidth = 0;
    mutable int  m_wtTotalHeight = 0;
    mutable bool m_wtLayoutValid = false;
    void  webtoonEnsureLayout() const;
    //   可见区间首条目（按屏幕顶边二分）：滚动时不再从头扫全表
    int  webtoonFirstVisible(qreal docScroll) const;
    //   条漫：**这一帧会落到屏上的条目**（可见 + 屏外半屏余量），按顺序，受槽位上限约束。
    //   ★ 它是**派生量**（由 index/offset/缩放 现算），不是留存状态；
    //     同时充当"解码结果不许释放"的判据（用户 2026-12-09）。
    QVector<int> webtoonPlacedItems() const;
    //   窗口里可见的条目（滚动方向、解码窗口、并发上限都用这一份）
    QVector<int> webtoonVisibleItems() const;
    //   ★★ 槽位数 = **ceil(1.5 × 视口内条数)**（用户 2026-12-09："一屏有 n 个图就常备 1.5n"），
    //     夹在 [kSlotMin, kSlotMax]。播放中只增不减、停下后再收 —— 否则视口内条数 ±1
    //     就会让 QML 的 `Repeater` 反复重建委托（比重画一遍还贵）。
    static constexpr int kPlaceholderW = 1000;   // 尺寸未知时的占位宽/高（方图）
    static constexpr int kSlotMin = 6;   // QML 固定实例化 6 个（slot0..slot5）
    static constexpr int kSlotMax = 16;
    QVector<WebtoonSlot *> m_slots;
    //   清单缓存：`m_surfValid` 为假时下次取用现算（见 `invalidateSurfaces`）
    mutable bool m_surfValid = false;
    //   ★ 画布的取用点（组件的 updatePlan，GUI 线程）现算清单 —— 用户 2026-12-09：
    //     "画布基于 y 去绘制"；滚动路径那边只负责 `invalidateSurfaces()`。
    void ensureSurfaces() const
    {
        if (m_surfValid) return;
        const_cast<ViewerModel *>(this)->recalcSlots();
        m_surfValid = true;
    }
    bool m_decodeWindowPending = false;
    void invalidateSurfaces();
    void scheduleDecodeWindow();
    void ensureSlotCapacity(int want);   // 只增（播放中）；停下时由 recalcSlots 收缩
    //   列宽（**源像素口径**，与设备无关）= 序列里最宽的那条
    int   webtoonColWidth() const;
    //   globalScale = 视口宽 × 列宽倍率 / colWidth（设备像素 / 不依赖设备的单位）
    qreal webtoonGlobalScale() const;
    //   条目 i 的缩放（源像素 → 不依赖设备的单位）
    qreal webtoonItemScale(int i) const;
    //   ★★ 滚动位置也在**不依赖设备的单位**里（用户 2026-12-09："我的计算是不依赖设备的"）：
    //     到屏幕只有一次减法 + 一次乘法（screen = (itemOffset − scroll) × globalScale），
    //     不许把滚动换算成设备像素再减（那是把两个层面搅在一起）。
    qreal webtoonDocScroll() const;             // 滚动量（不依赖设备的单位）
    qreal webtoonScrollMaxDoc() const;          // 上限（同单位）：totalHeight − 窗高/globalScale
    //   条目 i 的顶边 / 底边在屏上的位置（设备像素，可负）：(itemOffset − scroll) × globalScale
    int   webtoonScreenTop(int i) const;
    int   webtoonScreenBottom(int i) const;
    int   webtoonBoxH(int i) const;
    void  recalcSlots();                 // 重排槽位（可见的 + 屏外预渲染的）
    void  webtoonScrollBy(qreal dyLogical);
    bool   m_osdVisible = false;
    QString m_scaleAlgorithm = QStringLiteral("lanczos3");
    QString m_screenName;                     // 当前这一屏的文件名（上屏时按真实条目算）
    QString m_screenPath;                     // 当前这一屏的路径（同上）
    int m_slotImg = 0, m_slotGeom = 0, m_slotIdx = 0;   // 诊断：槽位信号计数（图 / 切片 / 条目）
    QVariantList osdColumn(int itemIndex);    // OSD 的一列（按需读；见 osdRows）
    QString      relativePathOf(int itemIndex) const;   // 相对图集根的路径（`A!/B`）
    QTimer  *m_beat = nullptr;                // 单发闹钟（只负责"到点叫醒"，不参与节奏）
    QTimer  *m_stat = nullptr;                // 每秒体检（只打日志，不参与调度）
    int      m_statReady = 0;                 // 这一秒解出图的张数
    int      m_statScreens = 0;               // 这一秒上新屏的屏数
    int      m_statStarted = 0;               // 这一秒派出去的解码数
    NowFn    m_now;                           // 单调时钟（可注入；生产在构造里装）
    qint64   m_reqAt = 0;                     // 上一次"成为当前屏"的动作**被请求**的时刻
    bool     m_beatArmed = false;             // 闹钟已挂（同一 deadline 不重复 start）
    qint64   m_beatDeadline = 0;              // 这一枪的到期时刻（= m_reqAt + interval）
    bool     m_beatElapsed = false;           // 间隔已到点（**换屏还要等下一帧**）
    //   ★★ "每屏至少呈现一帧"用**回执**表达（2026-12-09 重做）：
    //     `m_pendingPresent` = 本帧要求呈现的屏（屏起点）；下一帧到来时它才算"确实呈现过"
    //     （`m_presentedKey`）。只有"已呈现过的那一屏 == 当前屏"才允许换下一屏。
    //     这样 0 ms 时是**每帧一屏**，且与"换屏发生在帧内还是帧间"无关（旧的两个标志
    //     `m_screenPainted`/`m_inFrame` 正是 30/60 抖动的来源）。
    int      m_presentedKey = -1;             // 上一帧**确实呈现过**的屏起点（-1 = 还没确认）
    int      m_pendingPresent = -1;           // 本帧要呈现的屏起点（下一帧确认）
    Want     m_want = Want::None;             // 折叠器（一个槽）
    int      m_wantArg = 0;
};

} // namespace fetch
