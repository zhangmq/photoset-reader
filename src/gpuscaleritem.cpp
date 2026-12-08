#include "gpuscaleritem.h"
#include "logging.h"

#include "gpuscale.h"

#include <QDebug>
#include <QElapsedTimer>
#include <QQuickWindow>
#include <QtGui/rhi/qrhi.h>

#include <cmath>

// ── 渲染器（渲染线程；只碰自己的成员 + synchronize() 取来的副本）──────────
class GpuScalerRenderer : public QQuickRhiItemRenderer
{
public:
    ~GpuScalerRenderer() override { delete m_pipe; }

    void initialize(QRhiCommandBuffer *) override
    {
        // ★ QQuickRhiItemNode 每次 sync 都会调 initialize()（qquickrhiitem.cpp），
        //   所以这里必须自己去重：只有 QRhi 换了（上下文丢失/重建）才重建管线。
        if (m_pipe && m_pipeRhi == rhi())
            return;
        delete m_pipe;
        m_pipe = new gpuscale::Pipeline(rhi());
        m_pipeRhi = rhi();
        if (!m_pipe->isValid())
            qCWarning(lcGpu).noquote() << QStringLiteral("[gpu] pipeline unavailable: %1").arg(m_pipe->error());
    }

    void synchronize(QQuickRhiItem *item) override
    {
        auto *it = static_cast<GpuScalerItem *>(item);
        // GUI 线程此刻被阻塞 ⇒ 直接读 item 的成员是安全的（QImage 隐式共享，零拷贝）
        m_src = it->sourceImage();
        m_plan = it->plan();
        m_have = !m_src.isNull();
    }

    void render(QRhiCommandBuffer *cb) override
    {
        if (!m_pipe || !m_pipe->isValid() || !m_have || m_plan.dst.isEmpty())
            return;
        QRhiRenderTarget *rt = renderTarget();
        if (!rt)
            return;
        // 颜色缓冲尺寸 = 目标尺寸（updatePlan 里用 fixedColorBufferSize 固定）→ 合成 1:1
        if (rt->pixelSize() != m_plan.dst) {
            if (!m_sizeWarned) {
                m_sizeWarned = true;
                qCDebug(lcGpu).noquote()
                    << QStringLiteral("[gpu] color buffer %1x%2 does not match target %3x%4; "
                                       "skipping frame (next frame should match)")
                           .arg(rt->pixelSize().width()).arg(rt->pixelSize().height())
                           .arg(m_plan.dst.width()).arg(m_plan.dst.height());
            }
            return;
        }
        m_pipe->setSourceImage(m_src);
        QRhiResourceUpdateBatch *rub = rhi()->nextResourceUpdateBatch();
        if (!m_pipe->render(cb, rub, m_plan, rt)) {
            if (!m_sizeWarned) {
                m_sizeWarned = true;
                qCWarning(lcGpu).noquote() << QStringLiteral("[gpu] render failed: %1").arg(m_pipe->error());
            }
        }
    }

private:
    gpuscale::Pipeline *m_pipe = nullptr;
    QRhi *m_pipeRhi = nullptr;
    QImage m_src;
    gpuscale::Plan m_plan;
    bool m_have = false;
    bool m_sizeWarned = false;
};

// ── Item ─────────────────────────────────────────────────────────────

GpuScalerItem::GpuScalerItem(QQuickItem *parent)
    : QQuickRhiItem(parent)
{
    setSampleCount(1);                                  // 目标像素精确，MSAA 无意义
    setColorBufferFormat(TextureFormat::RGBA8);         // 与 shader 的最终输出一致
    // mirrorVertically 保持默认 false：我们的颜色缓冲第 0 行就是图像第 0 行
    //   （QRhi 的纹理行序约定；见 `--gpuscale-probe` 的朝向自检）
    updatePlan();
}

void GpuScalerItem::setSourceImage(const QImage &img)
{
    if (img.isNull()) {
        m_source = QImage();
        ++m_sourceGen;
        setStatus(QStringLiteral("no source image"));
        emit sourceChanged();
        updatePlan();
        return;
    }
    // 上传口径：**RGBA8888 预乘**（2026-12-05 修正：以前是直通 alpha 且 shader 把 alpha 写成 1，
    //   ⇒ 带透明通道的图（图标 / 截图）被当成不透明画出来，透明处变黑边/脏边）。
    //   预乘是 Qt 场景图的硬要求（`qquickrhiitem.cpp`："expect pre-multiplied alpha"）。
    //   ★ 诊断（`--log-level debug` 才打）：换源 = 一次格式转换 + 纹理上传，
    //     滚动时的偶发卡顿常常就发生在这里（新一页进视口那一帧）。
    QElapsedTimer upClock;
    upClock.start();
    m_source = (img.format() == QImage::Format_RGBA8888_Premultiplied)
                   ? img
                   : img.convertToFormat(QImage::Format_RGBA8888_Premultiplied);
    const qint64 upMs = upClock.nsecsElapsed() / 1000000;
    if (upMs > 2)
        qCDebug(lcGpu).noquote()
            << QStringLiteral("[gpu] source set %1x%2: %3ms (convert)").arg(img.width())
                   .arg(img.height()).arg(upMs);
    //   ★ 有 alpha 才开混合：照片（无 alpha）保持原来的**不透明快路径**，
    //     图标 / 截图才让 Qt 给 SG 纹理加 alpha 通道并做预乘混合。
    setAlphaBlending(img.hasAlphaChannel());
    ++m_sourceGen;
    setStatus(QStringLiteral("src %1x%2").arg(m_source.width()).arg(m_source.height()));
    emit sourceChanged();
    updatePlan();
}

void GpuScalerItem::setViewport(const QSize &s)
{
    const QSize v = QSize(qMax(1, s.width()), qMax(1, s.height()));
    if (v == m_viewport)
        return;
    m_viewport = v;
    emit viewportChanged();
    updatePlan();
}

void GpuScalerItem::setZoom(qreal z)
{
    const qreal nz = qBound(0.02, z, 64.0);
    if (qFuzzyCompare(nz, m_zoom))
        return;
    m_zoom = nz;
    emit zoomChanged();
    updatePlan();
}

void GpuScalerItem::setPanX(qreal x)
{
    if (qFuzzyCompare(x, m_panX))
        return;
    m_panX = x;
    emit panChanged();
    updatePlan();
}

void GpuScalerItem::setPanY(qreal y)
{
    if (qFuzzyCompare(y, m_panY))
        return;
    m_panY = y;
    emit panChanged();
    updatePlan();
}

void GpuScalerItem::setAutoSize(bool on)
{
    if (on == m_autoSize)
        return;
    m_autoSize = on;
    emit autoSizeChanged();
    updatePlan();
}

gpuscale::Params GpuScalerItem::params() const
{
    return m_params;
}

void GpuScalerItem::setParams(const gpuscale::Params &p)
{
    m_params = p;
    emit paramsChanged();
    updatePlan();
}

QString GpuScalerItem::algorithm() const
{
    return QLatin1String(gpuscale::algorithmKey(m_params.algorithm));
}

void GpuScalerItem::setAlgorithm(const QString &key)
{
    const gpuscale::Algorithm v = gpuscale::algorithmFromKey(key, m_params.algorithm);
    if (v == m_params.algorithm)
        return;
    m_params.algorithm = v;
    emit paramsChanged();
    updatePlan();
}

void GpuScalerItem::resetView()
{
    m_zoom = 1.0;
    m_panX = 0.0;
    m_panY = 0.0;
    emit zoomChanged();
    emit panChanged();
    updatePlan();
}

void GpuScalerItem::itemChange(ItemChange change, const ItemChangeData &value)
{
    QQuickRhiItem::itemChange(change, value);
    // 进/出场景时 devicePixelRatio 才可知 → 重算一次计划（HiDPI 下颜色缓冲尺寸必须跟着 dpr）
    if (change == ItemSceneChange)
        updatePlan();
}

void GpuScalerItem::geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry)
{
    QQuickRhiItem::geometryChange(newGeometry, oldGeometry);
    if (newGeometry.size() == oldGeometry.size())
        return;
    // 视口是外部给的（viewport 属性），不随自身几何变；但 dpr 可能随窗口变 → 重算一次
    updatePlan();
}

void GpuScalerItem::updatePlan()
{
    if (m_inUpdate)
        return;
    m_inUpdate = true;

    const qreal dpr = window() ? window()->effectiveDevicePixelRatio() : 1.0;
    const QSize viewportPx(qMax(1, qRound(m_viewport.width() * dpr)),
                           qMax(1, qRound(m_viewport.height() * dpr)));
    //   pan 是**设备像素**（视图状态单位与 zoom 一致）；viewportPx 也是设备像素
    m_plan = gpuscale::makePlan(m_source.size(), viewportPx, m_zoom, m_panX, m_panY, m_params);

    // 颜色缓冲 = 目标尺寸（设备像素）⇒ 合成 1:1，不产生第二次重采样
    if (!m_plan.dst.isEmpty()) {
        setFixedColorBufferWidth(m_plan.dst.width());
        setFixedColorBufferHeight(m_plan.dst.height());
        if (m_autoSize) {
            const qreal w = qreal(m_plan.dst.width()) / dpr;
            const qreal h = qreal(m_plan.dst.height()) / dpr;
            if (!qFuzzyCompare(width(), w))
                setWidth(w);
            if (!qFuzzyCompare(height(), h))
                setHeight(h);
        }
    }

    if (!m_source.isNull()) {
        setStatus(QStringLiteral("src %1x%2 · out %3x%4 · full %5x%6 · %7 · %8%9")
                      .arg(m_source.width()).arg(m_source.height())
                      .arg(m_plan.dst.width()).arg(m_plan.dst.height())
                      .arg(m_plan.full.width()).arg(m_plan.full.height())
                      .arg(QLatin1String(gpuscale::algorithmLabel(m_params.algorithm)))
                      .arg(m_plan.offX || m_plan.offY
                               ? QStringLiteral(" · window(%1,%2)").arg(m_plan.offX).arg(m_plan.offY)
                               : QString()));
    }
    emit targetSizeChanged();
    update();
    m_inUpdate = false;
}

void GpuScalerItem::setStatus(const QString &s)
{
    if (s == m_status)
        return;
    m_status = s;
    emit statusChanged();
}

QQuickRhiItemRenderer *GpuScalerItem::createRenderer()
{
    return new GpuScalerRenderer;
}
