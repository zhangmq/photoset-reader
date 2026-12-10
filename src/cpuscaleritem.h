#pragma once

#include <QImage>
#include <QQuickPaintedItem>
#include <QSize>

#include "canvassource.h"

// ══ CPU 缩放渲染组件（QML 可用）════════════════════════════════════════════
//
// **只画画布**：和 `GpuScalerItem` 读同一份 `app::CanvasSource` 清单（"画面上的每张图"
// 各自的一条「源矩形 → 目标矩形」），逐条 `QPainter::drawImage`。几何全在模型里算好
// （设备像素），本组件**一个几何数都不存**——同一份事实源，两种执行者（用户 2026-12-09）。
//
// 两处用到它（设计 16 §五）：
//   ① 用户选了 `Smooth (Qt)` 这一项 —— 有 GPU 也一样（这一项本来就是 Qt 的实现）；
//   ② 场景图后端是 software（`QQuickRhiItem` 在软件后端下什么都不画）——
//      此时**无论选了什么算法**，画面都由它出，等于"降级到 Qt 平滑"。
//
// ## 为什么用 QQuickPaintedItem
//   软件后端下 `QQuickRhiItem` 不可用；而 `QQuickPaintedItem` 是官方为"画一张图/一段 QPainter"
//   准备的通路，**软件后端可用**，RHI 后端下也能用（它自己上传纹理）。我们要的就是 Qt 的缩放内核，
//   不需要动 shader —— 这条路径的画质就是我们**不对其负责**的那一档。
//
// ## 为什么这里**只有** Qt 平滑，不上 Bicubic / Lanczos（2026-11-07 实测后定案）
//   高级算法只在 GPU shader 里（`src/shaders/gpuscale_resample*.frag`）：GPU 每帧重采样
//   都是亚毫秒，五个算法随便切。CPU 这条不一样 —— `tools/ib-bench-scale` 用可分离卷积
//   实测（单线程，输入→输出 1080P 级别）：
//
//     | 算法            | 2.0 MP→1.7 MP | 8.2 MP→1.7 MP |
//     |-----------------|---------------|---------------|
//     | Smooth (Qt)     |  1.7 ms       |  4.8 ms       |
//     | Nearest         |  0.8 ms       |  0.9 ms       |
//     | Bicubic         | 67 ms         | 144 ms        |
//     | Lanczos 3       | 81 ms         | 188 ms        |
//
//   翻页时一次 67–188 ms 尚可忍，但**拖动/缩放是每帧重绘** ⇒ 5–15 fps。
//   要让 CPU 也用高级算法，必须"缩放期间用 Qt 平滑、静止 150–300 ms 后台重算 + 缓存"，
//   约 150–250 行（线程 + 双图交换 + 脏标记 + 新测试），还会带来"先糊后锐"的跳变；
//   而这条路径只在**没有可用 GPU** 时才会走到。⇒ 决定：保持 Qt 平滑。
//
//   将来若真要改善软件路径画质，便宜的折中是**输出端加一道 3×3 unsharp**（约 2–5 ms），
//   观感能补回大部分锐度，不需要 Lanczos、也不需要缓存。
//
// ## 不缓存缩放结果（与 GPU 那条同一口径）
//   每次 `paint()` 都从源图采样；Qt 的平滑缩放本身很快（24MP→6MP ≈ 2.6 ms，research 11），
//   而静止时 Qt Quick 不重绘 ⇒ 没有每帧成本。
class CpuScalerItem : public QQuickPaintedItem
{
    Q_OBJECT

    //   与 `GpuScalerItem` 同一份数据来源（软件后端 / `Smooth` 的兜底路径）
    Q_PROPERTY(QObject *canvasSource READ canvasSource WRITE setCanvasSource NOTIFY canvasSourceChanged)

    //   软件路径的两种能力（用户 2026-12-09）：`smooth` = Qt 平滑；`nearest` = Qt
    //   `FastTransformation`（真·像素完美：不缩放、不转色彩空间，逐像素取最近）。
    Q_PROPERTY(QString algorithm READ algorithm WRITE setAlgorithm NOTIFY algorithmChanged)

public:
    explicit CpuScalerItem(QQuickItem *parent = nullptr);

    QObject *canvasSource() const { return m_sourceObj; }
    void setCanvasSource(QObject *o);

    QString algorithm() const { return m_algorithm; }
    void setAlgorithm(const QString &key);

    void paint(QPainter *painter) override;

public Q_SLOTS:
    void markDirty() { update(); }        // 模型说清单变了 ⇒ 重画

Q_SIGNALS:
    void canvasSourceChanged();
    void algorithmChanged();

private:
    QObject *m_sourceObj = nullptr;
    QMetaObject::Connection m_sourceConn;
    QString m_algorithm = QStringLiteral("smooth");   // smooth | nearest（软件路径的两种能力）
};
