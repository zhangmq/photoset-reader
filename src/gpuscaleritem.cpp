#include "gpuscaleritem.h"
#include "logging.h"

#include "gpuscale.h"

#include <QDebug>
#include <QElapsedTimer>
#include <QTimer>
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
        for (gpuscale::Pipeline *p : m_pipes) delete p;
        delete m_pipe;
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
        //   ★ 每条一份管线（各自持有 线性化/H 的中间纹理 —— 因为末端 V 趟要等**同一个
        //     pass** 才执行，中间纹理必须活到那一刻）。源纹理**不在**这里：
        //     它是渲染器源纹理池里的共享资源（`setSourceTexture`）。
        for (gpuscale::Pipeline *p : m_pipes) delete p;
        m_pipes.clear();
        if (!m_pipe->isValid())
            qCWarning(lcGpu).noquote() << QStringLiteral("[gpu] pipeline unavailable: %1").arg(m_pipe->error());
    }

    void synchronize(QQuickRhiItem *item) override
    {
        auto *it = static_cast<GpuScalerItem *>(item);
        // GUI 线程此刻被阻塞 ⇒ 直接读 item 的成员是安全的（QImage 隐式共享，零拷贝）
        m_surf = it->surfaces();
        m_plans = it->plans();
    }

    //   ★ 源纹理池（2026-12-09 用户定，条漫/页模式**同一个逻辑**）：
    //     显存里只留「屏上 N 张 + 屏外预取 2 张」，刚滚出去的那张**延迟一帧**再卸
    //     （内存紧就先丢它，再丢预取）。每帧对每条跑 线性化 → H → V，只算**可见带**；
    //     不再把"缩放后的整幅"烘进缓存 —— 缓存的是**原始像素**，于是缩放倍率、算法
    //     都不进缓存键：改倍率不失效、不重烘，只是下一帧多算一遍。
    struct SrcEntry {
        quint64 key = 0;          // QImage::cacheKey()
        QSize   size;
        QRhiTexture *tex = nullptr;
        quint64 lastUse = 0;      // 帧号（淘汰用）
        //   ★ 建纹理与拷像素**拆到两帧**（2026-12-10 实测：一次 100–170 MB 的源纹理上传
        //     让那帧从 17 ms 变成 34–43 ms，40 次上传里 30 次直接掉帧）。
        //     创建那一帧只分配、不拷；像素先留在这条里，下一帧再传 ⇒ 一帧只背一笔成本。
        QImage  data;             // 还没传的像素（隐式共享，不复制）
        quint64 createdFrame = 0;
        bool    uploaded = false;
    };
    //   ★ 源纹理的**格式必须跟图的内存布局对齐**：`Format_RGB32`（解码出来的常态）
    //     在小端上是 **BGRA** 字节序 ⇒ 建 `BGRA8` 直传，不逐像素转换。
    //     建成 RGBA8 不会报错，但采样出来 **R/B 互换**（2026-12-09 真机抓到的）。
    static QRhiTexture::Format fmtForImage(QRhi *rhi, const QImage &img)
    {
        QRhiTexture::Format fmt = (img.format() == QImage::Format_RGB32)
                                      ? QRhiTexture::BGRA8 : QRhiTexture::RGBA8;
        if (fmt == QRhiTexture::BGRA8 && !rhi->isTextureFormatSupported(fmt))
            fmt = QRhiTexture::RGBA8;      // 后端不支持 BGRA8：退回 RGBA8（上传前转一次）
        return fmt;
    }
    SrcEntry *findSrc(quint64 key)
    {
        for (SrcEntry &e : m_srcPool)
            if (e.key == key) return &e;
        return nullptr;
    }
    SrcEntry *ensureSrc(quint64 key, const QSize &size, const QImage &img, bool *created)
    {
        if (SrcEntry *e = findSrc(key)) return e;
        SrcEntry ne;
        ne.key = key;
        ne.size = size;
        ne.tex = rhi()->newTexture(fmtForImage(rhi(), img), size, 1);
        ne.tex->setName(QByteArrayLiteral("gpuscale.srcpool"));
        QElapsedTimer clock;
        clock.start();
        const bool made = ne.tex->create();
        const qint64 createMs = clock.nsecsElapsed() / 1000000;
        if (!made) {                          // 分配失败 ⇒ 这一张这一帧不画（不报死）
            delete ne.tex;
            return nullptr;
        }
        //   诊断：建纹理本身多贵（与"拷像素"分开量，见文件头 2026-12-10 那条）
        qCDebug(lcGpu).noquote()
            << QStringLiteral("[gpu] srcpool create %1x%2 (%3 MB) %4ms (frame %5)")
                   .arg(size.width()).arg(size.height())
                   .arg(qint64(size.width()) * size.height() * 4 / 1048576)
                   .arg(createMs).arg(m_frame);
        ne.data = img;                        // 像素先存着，下一帧再传
        ne.createdFrame = m_frame;
        m_srcPool << ne;
        ++m_creates;
        *created = true;
        return &m_srcPool.last();
    }
    static void releaseSrc(SrcEntry &e)
    {
        if (e.tex) { e.tex->destroy(); delete e.tex; e.tex = nullptr; }
    }

    void renderCanvas(QRhiCommandBuffer *cb, QRhiRenderTarget *rt,
                      const QVector<GpuScalerItem::Snapshot> &surf,
                      const QVector<gpuscale::Plan> &plans)
    {
        if (!m_pipe || !m_pipe->isValid())
            return;
        if (rt->pixelSize().isEmpty())
            return;
        const QSize target = rt->pixelSize();
        const QRhiRenderPassDescriptor *rp = rt->renderPassDescriptor();
        ++m_frame;

        //  ① 这一帧"要"的源纹理 = 模型交来的全部条目（可见 + 下一张，模型已定）。
        //     屏内先、屏外后 —— 上传顺序就是这个顺序（一个 rub 里排好）。
        m_draw.clear();
        m_wantIdx.clear();
        m_uploads = 0;
        m_creates = 0;
        for (int pass = 0; pass < 2; ++pass) {
            for (int i = 0; i < plans.size() && i < surf.size(); ++i) {
                const bool onScreen = plans[i].valid();
                if ((pass == 0) != onScreen) continue;
                if (surf[i].image.isNull() || surf[i].srcSize.isEmpty()) continue;
                if (m_wantIdx.contains(i)) continue;
                m_wantIdx << i;
                if (onScreen) m_draw << i;
            }
        }
        //  ② **先腾后建**：不在 want 里的当场释放，只留"延迟一张"（最近用过的那张）。
        //     顺序很重要 —— 先建新纹理再释放旧的，峰值就是 旧+新。
        {
            auto wanted = [&](quint64 key) {
                for (int i : m_wantIdx)
                    if (surf[i].image.cacheKey() == key) return true;
                return false;
            };
            int newestUnused = -1;
            quint64 newestUse = 0;
            for (int k = 0; k < m_srcPool.size(); ++k) {
                const SrcEntry &e = m_srcPool[k];
                if (wanted(e.key)) continue;
                if (e.lastUse >= newestUse) { newestUse = e.lastUse; newestUnused = k; }
            }
            for (int k = m_srcPool.size() - 1; k >= 0; --k) {
                if (k == newestUnused) continue;
                if (wanted(m_srcPool[k].key)) continue;
                releaseSrc(m_srcPool[k]);
                m_srcPool.remove(k);
            }
        }
        if (m_draw.isEmpty()) {                     // 一张都不画 ⇒ 清成透明（不留上一帧）
            m_pipe->clear(cb, rt);
            m_lastDrawn = 0;
            return;
        }
        //  ③ 再建 / 再传（顺序 = 屏内先、屏外后）
        //   ★★ 建与传**分帧**（2026-12-10）：一帧只背一笔成本。屏上那条等不起（当帧就要画），
        //     所以它建完立刻传；屏外的（"下一张"）建在 N 帧、传在 N+1 帧。
        QRhiResourceUpdateBatch *rub = rhi()->nextResourceUpdateBatch();
        for (int i : m_wantIdx) {
            const auto &s = surf[i];
            bool created = false;
            SrcEntry *e = ensureSrc(s.image.cacheKey(), s.srcSize, s.image, &created);
            if (!e) continue;
            const bool onScreen = plans[i].valid();
            const bool due = !e->uploaded && (onScreen || e->createdFrame < m_frame);
            if (due) {
                //   格式对齐时按字节原样上传；退回 RGBA8 时先转成 RGBA8888（预乘）
                QImage up = e->data;
                if (up.isNull())
                    up = s.image;
                if (e->tex->format() == QRhiTexture::RGBA8
                    && up.format() != QImage::Format_RGBA8888
                    && up.format() != QImage::Format_RGBA8888_Premultiplied)
                    up = up.convertToFormat(QImage::Format_RGBA8888_Premultiplied);
                QElapsedTimer clock;
                clock.start();
                rub->uploadTexture(e->tex, up);
                const qint64 issueMs = clock.nsecsElapsed() / 1000000;
                qCDebug(lcGpu).noquote()
                    << QStringLiteral("[gpu] srcpool upload %1x%2 (%3 MB) %4ms issue%5")
                           .arg(e->size.width()).arg(e->size.height())
                           .arg(qint64(e->size.width()) * e->size.height() * 4 / 1048576)
                           .arg(issueMs)
                           .arg(onScreen ? QStringLiteral(" (on screen)")
                                         : QStringLiteral(" (1 ahead)"));
                e->uploaded = true;
                e->data = QImage();           // 传完就放手（隐式共享，本来也不复制）
                ++m_uploads;
            }
            e->lastUse = m_frame;
        }
        m_lastSrcMb = 0;
        for (const SrcEntry &e : m_srcPool)
            m_lastSrcMb += qint64(e.size.width()) * e.size.height() * 4 / 1048576;

        //  ④ 每条：源纹理 → 线性化 → H（各自一趟）。末端 V 趟留到共享的那个 pass 里画。
        //     ⚠️ 管线按绘制顺序复用（对象常驻）；按图池化的教训见成员处的注释。
        while (m_pipes.size() < m_draw.size())
            m_pipes << new gpuscale::Pipeline(rhi());
        m_drawPipes.clear();
        int prepared = 0;
        m_refills = 0;
        for (int n = 0; n < m_draw.size(); ++n) {
            const auto &s = surf[m_draw[n]];
            //   ★ 源纹理的**内容键**（cacheKey）一起传：行带缓存靠它判断"还是不是同一张图"
            //     （指针会在释放后被重用，只比指针会把新图当成旧图）。
            m_pipes[n]->setSourceTexture(findSrc(s.image.cacheKey())->tex, s.srcSize,
                                         s.image.cacheKey());
            if (m_pipes[n]->prepare(cb, n == 0 ? rub : nullptr, plans[m_draw[n]],
                                    const_cast<QRhiRenderPassDescriptor *>(rp))) {
                ++prepared;
                if (m_pipes[n]->bandRefilled())
                    ++m_refills;
                m_drawPipes << m_pipes[n];
            } else if (!m_canvasWarned) {
                m_canvasWarned = true;
                qCWarning(lcGpu).noquote()
                    << QStringLiteral("[gpu] canvas prepare failed: %1").arg(m_pipes[n]->error());
            }
        }
        m_lastDrawn = prepared;
        if (prepared == 0) {
            m_pipe->clear(cb, rt);
            return;
        }
        //  ⑤ 一次 pass、一次清屏，把 N 个四边形都画出来（矩形外不被光栅化）
        cb->beginPass(rt, QColor(0, 0, 0, 0), QRhiDepthStencilClearValue(1.0f, 0), nullptr);
        cb->setViewport(QRhiViewport(0, 0, target.width(), target.height()));
        cb->setScissor(QRhiScissor(0, 0, target.width(), target.height()));  // 全目标：别继承上一趟的剪裁
        for (gpuscale::Pipeline *pipe : m_drawPipes)
            pipe->drawFinal(cb);                    // 四边形 = 该条的目标矩形
        cb->endPass();
    }

    void render(QRhiCommandBuffer *cb) override
    {
        if (!m_pipe || !m_pipe->isValid())
            return;
        QRhiRenderTarget *rt = renderTarget();
        if (!rt)
            return;
        //   渲染目标就是颜色缓冲（updatePlan 里用 fixedColorBufferSize 固定）⇒ 合成 1:1。
        //   直接用它自己的尺寸当目标，不再和 item 侧的计划比对（那张"单张计划"已经不存在了）。
        const QSize target = rt->pixelSize();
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
            GpuScalerRenderer *self;
            QElapsedTimer *c;
            QRhi *rhi;
            ~RtLog()
            {
                if (qEnvironmentVariableIsSet("PHOTOSET_GPU_SYNC"))
                    rhi->finish();
                const qint64 us = c->nsecsElapsed() / 1000;
                //   ★ 安静的门槛（2026-12-09）：**只在有意义的帧打一行** ——
                //     慢帧（>3ms）、这一帧新烘了图、或者拼图张数变了。
                //     滚动到"全是缓存命中"之后每帧 < 1ms，不能每帧刷日志
                //     （也不能因为"<3ms 就不打"而看不见状态变化）。
                //   ★ debug 级别 ⇒ **每帧一行**（2026-12-09：轻微跳动低于原来 3 ms 的门槛，
                //     看不到"抖的那一帧"）；产品级别（warning）下保持原来的安静门槛。
                const bool interesting = us > 3000 || self->m_uploads > 0
                                         || self->m_lastDrawn != self->m_loggedDrawn;
                const bool trace = lcGpu().isDebugEnabled();
                if (!trace && !interesting)
                    return;
                self->m_loggedDrawn = self->m_lastDrawn;
                qCDebug(lcGpu).noquote()
                    << QStringLiteral("[gpu] render %1us (surf=%2 drawn=%3 upload=%4 "
                                      "create=%5 refill=%6 srcpool=%7MB sync=%8)")
                           .arg(us).arg(self->m_surf.size()).arg(self->m_lastDrawn)
                           .arg(self->m_uploads).arg(self->m_creates).arg(self->m_refills)
                           .arg(self->m_lastSrcMb)
                           .arg(qEnvironmentVariableIsSet("PHOTOSET_GPU_SYNC") ? 1 : 0);
            }
        } rtLog{ this, &rtClock, rhi() };
        //   ★ 只有画布这一种模式：清单里一张都没有 ⇒ 清成透明（不留上一帧 = 鬼影）
        renderCanvas(cb, rt, m_surf, m_plans);
    }

private:
    gpuscale::Pipeline *m_pipe = nullptr;
    //   ★ 管线**按绘制顺序、对象常驻**（只增不减）。
    //     ⚠️ 2026-12-10 试过"按图池化"（键 = cacheKey、用完淘汰）：**更糟** ——
    //        进屏那一帧要现场 `new Pipeline`（5 个 qsb 加载 + 采样器 + 顶点缓冲），
    //        比按顺序复用时的"纹理按尺寸重建"还贵。要再做，必须是"对象池常驻 +
    //        按图缓存中间纹理"两件事分开，且先用离屏 harness 量过。
    QVector<gpuscale::Pipeline *> m_pipes;
    QVector<gpuscale::Pipeline *> m_drawPipes;   // 这一帧要画的（与 m_draw 对齐）
    QRhi *m_pipeRhi = nullptr;
    QVector<GpuScalerItem::Snapshot> m_surf;
    QVector<gpuscale::Plan> m_plans;
    //   这一帧要画的表面下标（`m_draw`）+ 源纹理池（见 renderCanvas 的说明）
    QVector<int> m_draw;
    QVector<int> m_wantIdx;     // 这一帧要的 surface 下标（顺序 = 上传顺序）
    QVector<SrcEntry> m_srcPool;
    quint64 m_frame = 0;
    int m_uploads = 0;       // 这一帧传了几张的像素（诊断）
    int m_creates = 0;       // 这一帧建了几张纹理（诊断：与 upload 应分在不同帧）
    int m_refills = 0;       // 这一帧重烘了几条行带（诊断：0 = 全部命中缓存）
    qint64 m_lastSrcMb = 0;  // 池里源纹理总量 MB（诊断）
    int  m_lastDrawn = 0;      // 上一帧真正拼了几张（诊断）
    int  m_loggedDrawn = -1;   // 上次打日志时的拼图张数（只在变化时打）
    bool m_canvasWarned = false;
};

// ── Item ─────────────────────────────────────────────────────────────

GpuScalerItem::GpuScalerItem(QQuickItem *parent)
    : QQuickRhiItem(parent)
{
    setSampleCount(1);                                  // 目标像素精确，MSAA 无意义
    setColorBufferFormat(TextureFormat::RGBA8);         // 与 shader 的最终输出一致
    // mirrorVertically 保持默认 false：我们的颜色缓冲第 0 行就是图像第 0 行
    //   （QRhi 的纹理行序约定；见 `--gpuscale-probe` 的朝向自检）
    //   ★★ 开混合**必须在构造时**就开（2026-12-10 用户报"空窗口渲染不正常"）：
    //     画布没画到的地方是**透明**的（`renderCanvas` 把颜色缓冲 clear 成 0,0,0,0），
    //     混合关着 ⇒ 这张透明的颜色缓冲被当成**不透明黑**合成上去 ⇒ 铺满窗口的画布
    //     把 `Theme.bgBase` 底和整个窗口盖成纯黑。
    //     以前只在 `setCanvasSource()` 里开，而它开头有 `if (o == m_sourceObj) return`：
    //     **没有来源**（空窗口，`canvasSource` 一直是 null）时那一行永远走不到。
    setAlphaBlending(true);
}

void GpuScalerItem::setCanvasSource(QObject *o)
{
    if (o == m_sourceObj) return;
    if (m_sourceConn) disconnect(m_sourceConn);
    m_sourceObj = o;
    if (o) m_sourceConn = connect(o, SIGNAL(surfacesChanged()), this, SLOT(markDirty()),
                                 Qt::UniqueConnection);
    //   画布：没画到的地方要透出底图（颜色缓冲 = 组件尺寸 × dpr，窗口缩放时重算）
    //   ★ 混合在**构造函数**里已经开了 —— 别挪到这里：没有来源时这一行走不到（见那里）
    emit canvasSourceChanged();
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
    const gpuscale::Algorithm a = gpuscale::algorithmFromKey(key, gpuscale::Algorithm::Lanczos3);
    if (a == m_params.algorithm) return;
    m_params.algorithm = a;
    emit paramsChanged();
    updatePlan();
}

void GpuScalerItem::itemChange(ItemChange change, const ItemChangeData &value)
{
    QQuickRhiItem::itemChange(change, value);
    //   进/出场景、换窗口 ⇒ dpr 才可知（颜色缓冲按 dpr 算），重算一次
    if (change == ItemSceneChange || change == ItemDevicePixelRatioHasChanged)
        updatePlan();
}

void GpuScalerItem::geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry)
{
    QQuickRhiItem::geometryChange(newGeometry, oldGeometry);
    if (newGeometry.size() != oldGeometry.size())
        updatePlan();
}

//   ★ 组件只做三件事：把**视口**（逻辑尺寸 + dpr）推给模型、照着模型那份**留存的**
//     清单整份算一遍计划、在计划真的变了时标脏。几何（fit / 缩放 / 平移 / 切片）全在模型里。
void GpuScalerItem::updatePlan()
{
    if (m_inUpdate)
        return;
    m_inUpdate = true;

    const qreal dpr = window() ? window()->effectiveDevicePixelRatio() : 1.0;
    //   ★ 组件自己的尺寸就是视口（它就是那个"铺满窗口的组件"）。
    //     窗口缩放 / 换屏 / dpr 变化都走 `geometryChange()` / `itemChange()` → 这里，
    //     由**组件壳**把视口推给模型（fit 重算 zoom、切片与留存清单重算都靠它）。
    //     ⇒ QML 侧不再监听窗口事件（用户 2026-12-09）。
    const QSize vpPx(qMax(1, qRound(width() * dpr)), qMax(1, qRound(height() * dpr)));
    if (m_sourceObj) {
        QMetaObject::invokeMethod(m_sourceObj, "setViewport", Qt::DirectConnection,
                                  Q_ARG(qreal, width()), Q_ARG(qreal, height()),
                                  Q_ARG(qreal, dpr));
    }

    auto *src = dynamic_cast<app::CanvasSource *>(m_sourceObj);
    m_surf.clear();
    m_plans.clear();
    const int n = src ? src->surfaceCount() : 0;
    for (int i = 0; i < n; ++i) {
        Snapshot s;
        s.image = src->surfaceImage(i);
        s.srcSize = src->surfaceSrcSize(i);
        s.srcRect = src->surfaceSrcRect(i);
        s.dstRect = src->surfaceDstRect(i);
        s.scale = src->surfaceScale(i);
        s.full  = src->surfaceFullSize(i);
        s.off   = src->surfaceOff(i);
        gpuscale::Plan pl;
        if (!s.image.isNull() && !s.srcRect.isEmpty() && !s.dstRect.isEmpty() && s.scale > 0) {
            gpuscale::ImagePlacement im;
            im.srcRect = s.srcRect;
            im.dstRect = s.dstRect;
            im.scale = s.scale;
            im.full  = s.full;
            im.off   = s.off;
            //   几何按**源尺寸**算（图可能是一张小占位，尺寸不同不影响几何）
            const QSize geom = s.srcSize.isValid() ? s.srcSize : s.image.size();
            pl = gpuscale::makePlacementPlan(geom, vpPx, im, m_params);
        }
        m_surf << s;
        m_plans << pl;
    }

    // 颜色缓冲 = 整窗（= 组件自己的尺寸 × dpr）；合成 1:1，不产生第二次重采样
    if (vpPx != m_targetPx) {
        m_targetPx = vpPx;
        setFixedColorBufferWidth(vpPx.width());
        setFixedColorBufferHeight(vpPx.height());
    }
    m_inUpdate = false;
    //   ★ 必须**无条件**标脏：`plan` 每帧都可能完全不同（滚动只改 off/切片），
    //     而"尺寸没变"绝不等于"内容没变"（2026-12-10 重写时踩过：启动后只画了一帧）。
    update();
}

QQuickRhiItemRenderer *GpuScalerItem::createRenderer()
{
    return new GpuScalerRenderer;
}
