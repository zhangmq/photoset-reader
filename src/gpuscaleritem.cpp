#include "gpuscaleritem.h"
#include "logging.h"

#include "gpuscale.h"

#include <QDebug>
#include <QElapsedTimer>
#include <QQuickWindow>
#include <QtGui/rhi/qrhi.h>

#include <cmath>
#include <cstdio>

// ── 渲染器（渲染线程；只碰自己的成员 + synchronize() 取来的副本）──────────
class GpuScalerRenderer : public QQuickRhiItemRenderer
{
public:
    ~GpuScalerRenderer() override
    {
        delete m_pipe;
        for (gpuscale::Pipeline *p : m_pipes) delete p;
    }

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
        m_canvasMode = it->canvasSource() != nullptr;
        if (m_canvasMode) {
            m_surf = it->surfaces();
            m_plans = it->plans();
        }
    }

    //   ★ 画布模式：N 张图先各自 prepare（线性化 + H，各自的中间纹理），
    //     然后**一次 pass** 把 N 个矩形全画出来（清屏只有一次）。
    void renderCanvas(QRhiCommandBuffer *cb, QRhiRenderTarget *rt,
                      const QVector<GpuScalerItem::Snapshot> &surf,
                      const QVector<gpuscale::Plan> &plans)
    {
        if (!m_pipe || !m_pipe->isValid())
            return;
        if (rt->pixelSize().isEmpty())
            return;
        while (m_pipes.size() < plans.size()) {
            auto *pp = new gpuscale::Pipeline(rhi());
            m_pipes << pp;
        }
        const QRhiRenderPassDescriptor *rp = rt->renderPassDescriptor();
        int drawn = 0;
        qint64 midBytes = 0;
        Q_UNUSED(midBytes);
        for (int i = 0; i < plans.size(); ++i) {
            if (!plans[i].valid() || surf[i].image.isNull())
                continue;                       // 缺图/不可见：不画（图到了会再来一次）
            ++drawn;
            m_pipes[i]->setSourceImage(surf[i].image);
            QRhiResourceUpdateBatch *rub = rhi()->nextResourceUpdateBatch();
            const bool ok = m_pipes[i]->prepare(cb, rub, plans[i],
                                              const_cast<QRhiRenderPassDescriptor *>(rp));
            if (ok) {
                midBytes += qint64(m_pipes[i]->linearTextureSize().width())
                                * m_pipes[i]->linearTextureSize().height() * 8
                            + qint64(m_pipes[i]->hTextureSize().width())
                                * m_pipes[i]->hTextureSize().height() * 8
                                * (plans[i].useAR ? 3 : 1);
            }
            else if (!m_canvasWarned) {
                m_canvasWarned = true;
                qCWarning(lcGpu).noquote()
                    << QStringLiteral("[gpu] canvas prepare failed: %1").arg(m_pipes[i]->error());
            }
        }
        m_lastDrawn = drawn;
        m_lastMidMb = midBytes / 1048576;
        if (drawn == 0) {                        // 一张都没有 ⇒ 清成透明
            m_pipe->clear(cb, rt);
            return;
        }
        cb->beginPass(rt, QColor(0, 0, 0, 0), QRhiDepthStencilClearValue(1.0f, 0), nullptr);
        cb->setViewport(QRhiViewport(0, 0, rt->pixelSize().width(), rt->pixelSize().height()));
        for (int i = 0; i < plans.size(); ++i) {
            if (!plans[i].valid() || surf[i].image.isNull())
                continue;
            m_pipes[i]->drawFinal(cb);        // 四边形 = 该条的目标矩形
        }
        cb->endPass();
    }

    void render(QRhiCommandBuffer *cb) override
    {
        if (!m_pipe || !m_pipe->isValid() || m_plan.dst.isEmpty())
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
        //   ★ 每帧渲染耗时诊断（2026-12-09）：CPU 侧 = 命令提交 + 纹理上传；
        //     `PHOTOSET_GPU_SYNC=1` 时再 `finish()` 一次把 GPU 也等完（慢，但能分清谁贵）。
        //   帧间隔（渲染线程侧）：与 GUI 侧 `[ui] webtoon frame: dt=` 对照，
        //   用来分辨"我们提交得晚"还是"显示端（vsync / 合成器）在等"。
        {
            static QElapsedTimer gapClock;      // 只在渲染线程用
            static qint64 lastUs = 0;
            if (!gapClock.isValid()) gapClock.start();
            const qint64 nowUs = gapClock.nsecsElapsed() / 1000;
            if (lastUs > 0 && nowUs - lastUs > 20000)
                qCDebug(lcGpu).noquote()
                    << QStringLiteral("[gpu] frame gap %1ms").arg((nowUs - lastUs) / 1000.0, 0, 'f', 1);
            lastUs = nowUs;
        }
        QElapsedTimer rtClock;
        rtClock.start();
        struct RtLog {
            QElapsedTimer *c;
            QRhi *rhi;
            int n, band;      // n = **真正画的张数**（不是清单条数）
            qint64 mb = 0;    // 这一帧用到的中间纹理总量
            ~RtLog()
            {
                if (qEnvironmentVariableIsSet("PHOTOSET_GPU_SYNC"))
                    rhi->finish();
                const qint64 us = c->nsecsElapsed() / 1000;
                if (us > 3000)
                    qCDebug(lcGpu).noquote()
                        << QStringLiteral("[gpu] render %1us (drawn=%2 mid=%3MB sync=%4)")
                               .arg(us).arg(n).arg(mb)
                               .arg(qEnvironmentVariableIsSet("PHOTOSET_GPU_SYNC") ? 1 : 0);
            }
        } rtLog{ &rtClock, rhi(), m_lastDrawn, m_lastMidMb };
        //   ★ 画布模式先走（它不靠 `m_have` —— 图在清单里，可能一张都没有）
        if (m_canvasMode) {
            renderCanvas(cb, rt, m_surf, m_plans);
            return;
        }
        //   ★ 单张模式：没有图 / 没有目标矩形 ⇒ 把颜色缓冲清成透明（否则留上一帧 = 鬼影）
        if (!m_have || m_plan.dstRect.isEmpty()) {
            m_pipe->clear(cb, rt);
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
    QVector<GpuScalerItem::Snapshot> m_surf;
    QVector<gpuscale::Plan> m_plans;
    QVector<gpuscale::Pipeline *> m_pipes;      // 每条一份（留存、只增不减）
    bool m_canvasMode = false;
    int  m_lastDrawn = 0;      // 上一帧真正画的张数（诊断）
    qint64 m_lastMidMb = 0;    // 上一帧中间纹理总量 MB（诊断）
    bool m_canvasWarned = false;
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
    // 上传口径：
    //   ★ 有 alpha ⇒ **RGBA8888 预乘**（2026-12-05 修正：以前是直通 alpha 且 shader 把 alpha
    //     写成 1 ⇒ 带透明通道的图被当成不透明画出来，透明处变黑边/脏边）。预乘是 Qt 场景图
    //     的硬要求（`qquickrhiitem.cpp`："expect pre-multiplied alpha"）。
    //   ★ 无 alpha ⇒ **不转换、零拷贝**（2026-12-09）：`Format_RGB32` 在内存里就是 BGRA
    //     字节序，直接按 `QRhiTexture::BGRA8` 上传即可（照片/漫画全是这条）。
    //     以前每张图都在 **GUI 线程**做一次全图 `→ RGBA8888_Premultiplied` 转换：
    //     实测 3110×2200 = 3 ms、7952×5304 = 11 ms，还要多占一份 27–160 MB 内存
    //     —— 滚动时"新一页进视口卡一下"就是它。
    QElapsedTimer upClock;
    upClock.start();
    const bool direct = !img.hasAlphaChannel()
                        && (img.format() == QImage::Format_RGB32
                            || img.format() == QImage::Format_RGBX8888);
    m_source = direct ? img : img.convertToFormat(QImage::Format_RGBA8888_Premultiplied);
    const qint64 upMs = upClock.nsecsElapsed() / 1000000;
    if (upMs > 2)
        qCDebug(lcGpu).noquote()
            << QStringLiteral("[gpu] source set %1x%2: %3ms (convert)").arg(img.width())
                   .arg(img.height()).arg(upMs);
    //   ★ 有 alpha 才开混合：照片（无 alpha）保持原来的**不透明快路径**，
    //     图标 / 截图才让 Qt 给 SG 纹理加 alpha 通道并做预乘混合。
    //     窗口模式例外：图的上下边界之外是透明的 ⇒ 必须开（见 setWindowMode）。
    setAlphaBlending(m_placementMode || img.hasAlphaChannel());
    ++m_sourceGen;
    setStatus(QStringLiteral("src %1x%2").arg(m_source.width()).arg(m_source.height()));
    emit sourceChanged();
    updatePlan();
    //   ★ 换图**必须重画**：计划可能完全一样（换页但尺寸相同），`updatePlan()` 里的
    //     "计划没变就不标脏"会把这一帧吞掉 ⇒ 屏幕上还是上一张。
    update();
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

void GpuScalerItem::setCanvasSource(QObject *o)
{
    if (o == m_sourceObj)
        return;
    if (m_sourceConn)
        disconnect(m_sourceConn);
    m_sourceObj = o;
    m_canvasMode = (o != nullptr);
    if (o) {
        //   模型说"画面上的每张图"变了 ⇒ 重画一次（滚动 / 缩放 / 换页 / 图到了）
        m_sourceConn = connect(o, SIGNAL(surfacesChanged()), this, SLOT(markDirty()),
                               Qt::UniqueConnection);
    }
    setAlphaBlending(true);          // 画布：没画到的地方要透出底图
    emit canvasSourceChanged();
    updatePlan();
}

void GpuScalerItem::setPlacementMode(bool on)
{
    if (on == m_placementMode)
        return;
    m_placementMode = on;
    //   切片模式会有**没画到的行**（目标矩形之外）⇒ 必须开混合，
    //   否则场景图按"不透明"合成，那一片会变黑（Qt 文档：expect pre-multiplied alpha）。
    setAlphaBlending(m_placementMode || m_source.hasAlphaChannel());
    emit placementModeChanged();
    updatePlan();
}

void GpuScalerItem::setScale(qreal v)
{
    if (qFuzzyCompare(v, m_scale))
        return;
    m_scale = v;
    emit placementChanged();
    updatePlan();
}

void GpuScalerItem::setSrcRect(const QRect &r)
{
    if (r == m_srcRect)
        return;
    m_srcRect = r;
    emit placementChanged();
    updatePlan();
}

void GpuScalerItem::setDstRect(const QRect &r)
{
    if (r == m_dstRect)
        return;
    m_dstRect = r;
    emit placementChanged();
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
    const gpuscale::Plan old = m_plan;      // 比较用（见下面的 "只有真的变了才标脏"）


    const qreal dpr = window() ? window()->effectiveDevicePixelRatio() : 1.0;
    const QSize viewportPx(qMax(1, qRound(m_viewport.width() * dpr)),
                           qMax(1, qRound(m_viewport.height() * dpr)));
    //   pan 是**设备像素**（视图状态单位与 zoom 一致）；viewportPx 也是设备像素
    if (m_canvasMode && m_sourceObj) {
        //   ★ 画布模式：**组件自己的尺寸就是视口**（它就是那个"铺满窗口的组件"）。
        //     窗口缩放 / 换屏 / dpr 变化都走 `geometryChange()` / `itemChange()` → 这里，
        //     由**组件壳**把视口推给模型（fit 重算 zoom、切片与留存清单重算都靠它）。
        //     ⇒ QML 侧不再监听窗口事件（用户 2026-12-09）。
        const QSize vpPx(qMax(1, qRound(width() * dpr)), qMax(1, qRound(height() * dpr)));
        QMetaObject::invokeMethod(m_sourceObj, "setViewport", Qt::DirectConnection,
                                  Q_ARG(qreal, width()), Q_ARG(qreal, height()),
                                  Q_ARG(qreal, dpr));
        //   ★ 保留模式组件：照着模型那份**留存的**清单整份算一遍（一帧一算，不改模型状态）
        auto *src = dynamic_cast<app::CanvasSource *>(m_sourceObj);
        m_surf.clear();
        m_plans.clear();
        m_plan = gpuscale::Plan();          // 单张计划不再用
        const int n = src ? src->surfaceCount() : 0;
        for (int i = 0; i < n; ++i) {
            Snapshot s;
            s.image = src->surfaceImage(i);
            s.srcSize = src->surfaceSrcSize(i);
            s.srcRect = src->surfaceSrcRect(i);
            s.dstRect = src->surfaceDstRect(i);
            s.scale = src->surfaceScale(i);
            gpuscale::Plan pl;
            if (!s.image.isNull() && !s.srcRect.isEmpty() && !s.dstRect.isEmpty() && s.scale > 0) {
                gpuscale::ImagePlacement im;
                im.srcRect = s.srcRect;
                im.dstRect = s.dstRect;
                im.scale = s.scale;
                //   几何按**源尺寸**算（图可能是一张小占位，尺寸不同不影响几何）
                const QSize geom = s.srcSize.isValid() ? s.srcSize : s.image.size();
                pl = gpuscale::makePlacementPlan(geom, vpPx, im, m_params);
            }
            m_surf << s;
            m_plans << pl;
        }
        m_plan.dst = vpPx;                  // 颜色缓冲 = 整窗（= 组件自己的尺寸）
        if (!m_plan.dst.isEmpty()) {
            setFixedColorBufferWidth(m_plan.dst.width());
            setFixedColorBufferHeight(m_plan.dst.height());
            if (m_autoSize) {
                const qreal w = qreal(m_plan.dst.width()) / dpr;
                const qreal h = qreal(m_plan.dst.height()) / dpr;
                if (!qFuzzyCompare(width(), w)) setWidth(w);
                if (!qFuzzyCompare(height(), h)) setHeight(h);
            }
        }
        setStatus(QStringLiteral("canvas %1 张 · %2x%3 · %4")
                      .arg(m_plans.size()).arg(m_plan.dst.width()).arg(m_plan.dst.height())
                      .arg(QLatin1String(gpuscale::algorithmLabel(m_params.algorithm))));
        emit targetSizeChanged();
        m_inUpdate = false;
        update();
        return;
    }
    if (m_placementMode) {
        //   条漫切片：模型给的三样东西**全是物理像素/源像素**（不再 × dpr）：
        //   源矩形里的内容按 `scale` 重采样，落进目标矩形（渲染目标 = 整块视口）。
        gpuscale::ImagePlacement sl;
        sl.srcRect = m_srcRect;
        sl.dstRect = m_dstRect;
        sl.scale = m_scale;
        m_plan = gpuscale::makePlacementPlan(m_source.size(), viewportPx, sl, m_params);
    } else {
        m_plan = gpuscale::makePlan(m_source.size(), viewportPx, m_zoom, m_panX, m_panY, m_params);
    }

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

    //   只有计划**真的变了**才标脏重画（2026-12-09 用户："标记 dirty 的时机感觉也不对"）：
    //   `srcRect` / `dstRect` / `scale` 是三个属性，滚动时它们一起变 ⇒ 以前一次滚动
    //   要重算三遍计划、调三次 update()（同帧内合并，但白算两遍；换图的帧还会多一次
    //   颜色缓冲尺寸判断）。`Plan::operator==` 就是为这条准备的。
    const bool planChanged = (m_plan != old);
    if (planChanged && m_placementMode && !m_source.isNull()
        && qEnvironmentVariableIsSet("PHOTOSET_SLICE_LOG_TRACE")) {
        qCDebug(lcGpu).noquote()
            << QStringLiteral("[gpu] tile: src(%1,%2 %3x%4) dst(%5,%6 %7x%8) scale=%9 "
                              "band(y=%10 h=%11) off(%12,%13)")
                   .arg(m_srcRect.x())
                   .arg(m_srcRect.y()).arg(m_srcRect.width()).arg(m_srcRect.height())
                   .arg(m_dstRect.x()).arg(m_dstRect.y())
                   .arg(m_dstRect.width()).arg(m_dstRect.height())
                   .arg(m_scale, 0, 'f', 5)
                   .arg(m_plan.srcBandY).arg(m_plan.srcBandH)
                   .arg(m_plan.offX).arg(m_plan.offY);
    }
    if (!m_source.isNull()) {
        setStatus(QStringLiteral("src %1x%2 · out %3x%4 · full %5x%6 · band y%7 h%8 · %9%10%11")
                      .arg(m_source.width()).arg(m_source.height())
                      .arg(m_plan.dst.width()).arg(m_plan.dst.height())
                      .arg(m_plan.full.width()).arg(m_plan.full.height())
                      .arg(m_plan.srcBandY).arg(m_plan.srcBandH)
                      .arg(QLatin1String(gpuscale::algorithmLabel(m_params.algorithm)))
                      .arg(m_plan.offX || m_plan.offY
                               ? QStringLiteral(" · off(%1,%2)").arg(m_plan.offX).arg(m_plan.offY)
                               : QString())
                      .arg(m_placementMode
                               ? QStringLiteral(" · tile src%1,%2 %3x%4 → dst%5,%6 %7x%8 @%9")
                                     .arg(m_srcRect.x()).arg(m_srcRect.y())
                                     .arg(m_srcRect.width()).arg(m_srcRect.height())
                                     .arg(m_dstRect.x()).arg(m_dstRect.y())
                                     .arg(m_dstRect.width()).arg(m_dstRect.height())
                                     .arg(m_scale, 0, 'f', 4)
                               : QString()));
    }
    if (planChanged)
        emit targetSizeChanged();
    m_inUpdate = false;
    if (!planChanged)
        return;
    update();                    // ← 只有计划变了才标脏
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
