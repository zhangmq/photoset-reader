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
//   **算法**是唯一参数（`algorithm`，键串 `nearest|bilinear|bicubic|lanczos2|lanczos3`），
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
        //   ★ 超大图 P2：完整源临时存储（仅分块页模式）。有它时纹理尺寸 = store->size()，
        //     tile 源从临时文件按源矩形读；`image` 仍是 P1 预览（CPU 路径/回退用）。
        std::shared_ptr<const hugeimage::TempRowStore> huge;
        //   有 huge 时：预览图的整图 Plan（流未完成/缺 tile 时垫底，避免黑块）。
        gpuscale::Plan previewPlan;
        QSize  srcSize;      // 源尺寸（扫描期已知；图可能是小占位）
        QRect  srcRect;
        QRect  dstRect;
        qreal  scale = 1.0;
        QSize  full;             // 整幅（= 框），设备像素，模型算好
        QPoint off;              // 整幅 (0,0) 在画布里的位置（可负）= 采样原点
    };

    //   ★ 保留模式组件（用户 2026-12-09）：一个铺满窗口的项，照着模型那份**留存的**
    //     "画面上的每张图"整份重画（一次清屏 + 每张一次 draw）。
    //     `source` 实现 `app::CanvasSource`；它发 `surfacesChanged` 时本项重画。
    Q_PROPERTY(QObject *canvasSource READ canvasSource WRITE setCanvasSource NOTIFY canvasSourceChanged)

    // ── 算法（**唯一**的画质参数；键串与 `gpuscale::algorithmKey()` 同源）──
    Q_PROPERTY(QString algorithm READ algorithm WRITE setAlgorithm NOTIFY paramsChanged)
    //   分块渲染（2026-12-17）：页模式按 tile、条漫按水平源条带上传/绘制；
    //   用户设置项（两模式都走共享源区域缓存）。
    Q_PROPERTY(bool tileRender READ tileRender WRITE setTileRender NOTIFY tileRenderChanged)

public:
    explicit GpuScalerItem(QQuickItem *parent = nullptr);

    QObject *canvasSource() const { return m_sourceObj; }
    void setCanvasSource(QObject *o);

    // ── 算法（唯一画质参数）──
    gpuscale::Params params() const;
    void setParams(const gpuscale::Params &p);
    QString algorithm() const;
    void setAlgorithm(const QString &key);      // "nearest"|"bilinear"|"bicubic"|"lanczos2"|"lanczos3"（"smooth" 见头注释）
    bool tileRender() const { return m_tileRender; }
    void setTileRender(bool on);

    //   这一帧要画的 N 条（图 + 几何）与它们的计划（缺图那条计划无效）
    QVector<Snapshot> surfaces() const { return m_surf; }
    QVector<gpuscale::Plan> plans() const { return m_plans; }
    //   ── 纵向滚动（条漫）：渲染节点这一帧的**唯一输入**（synchronize 取走）──────────
    //     · 业务状态快照 = 几何事实 + 源序列 + 像素表（设计 23 §1）；
    //     · 设备几何由渲染节点从 (S, colW) 现算，模型只给事实。
    //   ★ 渲染侧只从这份快照派生自己的需求，不向任何人要东西、不等任何东西。
    bool   webtoonCanvas() const { return m_webtoon; }
    app::WtSnapshot webtoonSnapshot() const { return m_wt; }

Q_SIGNALS:
    void canvasSourceChanged();
    void paramsChanged();
    void tileRenderChanged();

protected:
    QQuickRhiItemRenderer *createRenderer() override;
    void geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry) override;
    void itemChange(ItemChange change, const ItemChangeData &value) override;

private:
    void updatePlan();

    QObject *m_sourceObj = nullptr;
    QMetaObject::Connection m_sourceConn;

    QVector<Snapshot> m_surf;                 // 这一帧要画的（从 canvasSource 现取）
    QVector<gpuscale::Plan> m_plans;          // 与 m_surf 一一对应（缺图那条无效）
    QSize m_targetPx;                         // 颜色缓冲（= 组件尺寸 × dpr，设备像素）

    gpuscale::Params m_params;
    bool m_tileRender = false;
    bool m_inUpdate = false;
    //   条漫：是不是条漫 + 这一帧的业务状态快照
    bool m_webtoon = false;
    app::WtSnapshot m_wt;

    friend class GpuScalerRenderer;

public Q_SLOTS:
    void markDirty() { updatePlan(); }     // 模型说清单变了 ⇒ 重算 + 标脏
};
