#pragma once

#include <QImage>
#include <QQuickRhiItem>

#include "canvassource.h"
#include "gpuscale.h"

// ══ GPU 缩放渲染组件（QML 可用）════════════════════════════════════════════
//
// 一个 Item = **一张图按 gpuscale::Params 缩放后的画面**。它自己就是「渲染器」这一角色
// （设计 13 §八）：fit 模式 / 交互缩放 / 平移 / 画质参数**全在这里**，
// 与 CPU 参照实现逐像素等价（真机跑 `--gpuscale-probe` 看色差）。
//
// ## 为什么是 QQuickRhiItem（而不是自定义 QSGMaterial）
//   · 我们的算法是**三段 FBO**（线性化 → H → V(+anti-ringing)），需要
//     `QRhiCommandBuffer` 的 beginPass/endPass 与自建纹理渲染目标；
//     `QSGMaterial`/`QSGGeometryNode` 只能表达**一次** draw、拿不到 pass 边界，
//     硬做要落到 `QSGRenderNode` 手写 QRhi 资源生命周期（易错且没有官方保证）。
//   · `QQuickRhiItem`（Qt 6.7+，本项目 6.12）就是官方给这件事的入口：它把 QRhi 命令缓冲、
//     颜色缓冲、与场景图的合成都管好，且**与后端无关**（OpenGL / Vulkan / D3D / Metal 同一份代码）。
//   · 代价是它把结果合成到自己那张纹理上；我们把颜色缓冲固定成**目标尺寸**（见 updatePlan），
//     于是合成是 **1:1**（不产生第二次重采样）。
//
// ## 与 CPU 的对应关系
//   `viewport`（逻辑像素）+ `fit` + `zoom` + `pan` ⇒ `gpuscale::Plan`（`makePlan`）
//   ⇒ 三段 shader；视图状态只有 **zoom / pan**（fit 只是"算一次 zoom"的命令，见 gpuscale.h）；
//   **算法**是唯一参数（`algorithm`，键串 `nearest|bicubic|lanczos2|lanczos3`），
//   与 `gpuscale::Params` 一一对应（`params()` / `setParams()`）。
//   ⚠️ `smooth` 不在本项的职责内：它由 Qt 执行（`CpuScalerItem`），本项收到它会照常算几何，
//      但 QML 侧不会把它设为可见。
//
// ## 不缓存缩放结果（设计 13 §八）
//   每次重绘都重跑 shader；中间纹理只是**一帧内**的工作区（尺寸不变才复用）。
//
// ## 无锁
//   源图/参数由 GUI 线程写，渲染线程在 `synchronize()`（GUI 线程被阻塞）里取 —— 没有互斥量。
class GpuScalerItem : public QQuickRhiItem
{
    Q_OBJECT

public:
    //   画布模式下"这一帧要画的一条"（从模型那份留存清单现取；不改模型状态）
    struct Snapshot {
        QImage image;
        QSize  srcSize;      // 源尺寸（扫描期已知；图可能是小占位）
        QRect  srcRect;
        QRect  dstRect;
        qreal  scale = 1.0;
        QSize  full;             // 整幅（= 框），设备像素，模型算好
        QPoint off;              // 整幅 (0,0) 在画布里的位置（可负）= 采样原点
    };

    // 源图（C++ 与 **QML 绑定**都可用；QImage 隐式共享，零拷贝）
    Q_PROPERTY(QImage sourceImage READ sourceImage WRITE setSourceImage NOTIFY sourceChanged)
    Q_PROPERTY(QSize viewport READ viewport WRITE setViewport NOTIFY viewportChanged)
    Q_PROPERTY(qreal zoom READ zoom WRITE setZoom NOTIFY zoomChanged)
    Q_PROPERTY(qreal panX READ panX WRITE setPanX NOTIFY panChanged)
    Q_PROPERTY(qreal panY READ panY WRITE setPanY NOTIFY panChanged)
    Q_PROPERTY(bool autoSize READ autoSize WRITE setAutoSize NOTIFY autoSizeChanged)

    // ── 条漫：一张图 = 「源矩形 → 目标矩形」（用户 2026-12-09 定的算法）──
    //   模型侧由 (index, offset, 缩放) 算出这三个数（**全部是物理像素/源像素**，
    //   不含 dpr 换算），这里只把它们交给缩放管线：
    //     · `scale`    = **屏幕物理宽 × 倍率 / 源宽**（默认满宽 = 1；原图 7000、屏宽 3840、
    //                    倍率 0.5 ⇒ 3840×0.5/7000）。它是"物理像素 / 源像素"。
    //     · `srcRect`  = 要取的源像素矩形（已裁到屏幕可见那一段）。
    //     · `dstRect`  = 落到渲染目标（= 整个窗口/颜色缓冲）的哪几行哪几列（物理像素）。
    //   项的矩形固定 = 窗口（用户 2026-12-09："整个窗口区域都是你可渲染范围"），
    //   滚动只改这几个数，不改几何。
    Q_PROPERTY(qreal scale READ scale WRITE setScale NOTIFY placementChanged)
    Q_PROPERTY(QRect srcRect READ srcRect WRITE setSrcRect NOTIFY placementChanged)
    Q_PROPERTY(QRect dstRect READ dstRect WRITE setDstRect NOTIFY placementChanged)
    //   ★ 保留模式组件（用户 2026-12-09）：一个铺满窗口的项，照着模型那份**留存的**
    //     "画面上的每张图"整份重画（一次清屏 + 每张一次 draw）。
    //     `source` 实现 `app::CanvasSource`；它发 `surfacesChanged` 时本项重画。
    Q_PROPERTY(QObject *canvasSource READ canvasSource WRITE setCanvasSource NOTIFY canvasSourceChanged)
    Q_PROPERTY(bool placementMode READ placementMode WRITE setPlacementMode NOTIFY placementModeChanged)

    // ── 算法（**唯一**的画质参数；键串与 `gpuscale::algorithmKey()` 同源）──
    Q_PROPERTY(QString algorithm READ algorithm WRITE setAlgorithm NOTIFY paramsChanged)

    Q_PROPERTY(QSize sourceSize READ sourceSize NOTIFY sourceChanged)
    Q_PROPERTY(QSize targetSize READ targetSize NOTIFY targetSizeChanged)
    Q_PROPERTY(QString status READ status NOTIFY statusChanged)

public:
    explicit GpuScalerItem(QQuickItem *parent = nullptr);

    // ── 源图（从 C++ 设；QImage 隐式共享，零拷贝）──
    void setSourceImage(const QImage &img);
    QImage sourceImage() const { return m_source; }
    quint64 sourceGeneration() const { return m_sourceGen; }

    // ── 视口 / fit / 交互缩放 / 平移 ──
    QSize viewport() const { return m_viewport; }
    void setViewport(const QSize &s);
    qreal zoom() const { return m_zoom; }
    void setZoom(qreal z);
    qreal panX() const { return m_panX; }
    void setPanX(qreal x);
    qreal panY() const { return m_panY; }
    void setPanY(qreal y);
    bool autoSize() const { return m_autoSize; }
    void setAutoSize(bool on);

    QObject *canvasSource() const { return m_sourceObj; }
    void setCanvasSource(QObject *o);
    bool placementMode() const { return m_placementMode; }
    void setPlacementMode(bool on);
    qreal scale() const { return m_scale; }
    void setScale(qreal v);
    QRect srcRect() const { return m_srcRect; }
    void setSrcRect(const QRect &r);
    QRect dstRect() const { return m_dstRect; }
    void setDstRect(const QRect &r);

    // ── 算法（唯一画质参数）──
    gpuscale::Params params() const;
    void setParams(const gpuscale::Params &p);
    QString algorithm() const;
    void setAlgorithm(const QString &key);      // "nearest"|"bicubic"|"lanczos2"|"lanczos3"（"smooth" 见头注释）

    QSize sourceSize() const { return m_source.size(); }
    QSize targetSize() const { return m_plan.dst; }        // 设备像素
    QString status() const { return m_status; }

    // 当前渲染计划（渲染线程在 synchronize() 里读；纯派生值）
    gpuscale::Plan plan() const { return m_plan; }
    //   画布模式：这一帧要画的 N 条（图 + 三个数）与它们的计划（缺图那条计划无效）
    QVector<Snapshot> surfaces() const { return m_surf; }
    QVector<gpuscale::Plan> plans() const { return m_plans; }
    void setPlanForTest(const gpuscale::Plan &p) { m_plan = p; }

    // ── 便利入口（QML 可调）──
    Q_INVOKABLE void resetView();                    // zoom=1、pan=0

Q_SIGNALS:
    void viewportChanged();
    void zoomChanged();
    void panChanged();
    void autoSizeChanged();
    void placementModeChanged();
    void canvasSourceChanged();
    void placementChanged();
    void paramsChanged();
    void sourceChanged();
    void targetSizeChanged();
    void statusChanged();

protected:
    QQuickRhiItemRenderer *createRenderer() override;
    void geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry) override;
    void itemChange(ItemChange change, const ItemChangeData &value) override;

private:
    void updatePlan();
    void setStatus(const QString &s);

    QImage m_source;
    quint64 m_sourceGen = 0;

    QSize m_viewport = QSize(1, 1);
    qreal m_zoom = 1.0;
    qreal m_panX = 0.0;
    qreal m_panY = 0.0;
    bool m_autoSize = true;
    QObject *m_sourceObj = nullptr;
    QMetaObject::Connection m_sourceConn;

    QVector<Snapshot> m_surf;                 // 这一帧要画的（从 canvasSource 现取）
    QVector<gpuscale::Plan> m_plans;          // 与 m_surf 一一对应（缺图那条无效）
    bool m_canvasMode = false;
    bool m_placementMode = false;
    qreal m_scale = 1.0;
    QRect m_srcRect;
    QRect m_dstRect;

    gpuscale::Params m_params;
    gpuscale::Plan m_plan;
    QString m_status;
    bool m_inUpdate = false;

    friend class GpuScalerRenderer;

public Q_SLOTS:
    void markDirty() { updatePlan(); }     // 模型说清单变了 ⇒ 重算 + 标脏
};
