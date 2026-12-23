#include "gpuscaleritem.h"
#include "logging.h"
#include "memstats.h"

#include "gpuscale.h"

#include <QDebug>
#include <QElapsedTimer>
#include <QFile>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QSet>
#include <QTimer>
#include <QQuickWindow>
#include <QtGui/rhi/qrhi.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

//   条漫滚动缓冲整体关掉（**逐像素自检用**：同一状态跑两遍，比对"缓冲"与"整屏重算"）。
//   运行时不自动切换 —— 那会在滚动中间抖一下（用户明确不要）。
static bool scrollRasterOff()
{
    static const bool off = qEnvironmentVariableIsSet("PHOTOSET_SCROLL_OFF");
    return off;
}

static QShader loadShaderRes(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return QShader();
    return QShader::fromSerialized(f.readAll());
}

// ── 渲染器（渲染线程；只碰自己的成员 + synchronize() 取来的副本）──────────
class GpuScalerRenderer : public QQuickRhiItemRenderer
{
public:
    ~GpuScalerRenderer() override
    {
        resetWt();
        releaseTilePool();
        for (gpuscale::Pipeline *p : m_pipes) delete p;
        delete m_blit;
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
        releaseTilePool();
        //   ★ 每条一份管线（各自持有 线性化/H 的中间纹理 —— 因为末端 V 趟要等**同一个
        //     pass** 才执行，中间纹理必须活到那一刻）。源纹理**不在**这里：
        //     它是渲染器源纹理池里的共享资源（`setSourceTexture`）。
        for (gpuscale::Pipeline *p : m_pipes) delete p;
        m_pipes.clear();
        m_drawPipes.clear();
        //   滚动缓冲的末端（1:1 点采样贴回）——QRhi 换了要跟着换
        delete m_blit;
        m_blit = new gpuscale::ScrollBlit(rhi());
        resetWt();
        if (!m_pipe->isValid())
            qCWarning(lcGpu).noquote() << QStringLiteral("[gpu] pipeline unavailable: %1").arg(m_pipe->error());
        if (!m_blit->isValid())
            qCWarning(lcGpu).noquote()
                << QStringLiteral("[gpu] scroll-blit unavailable: %1").arg(m_blit->error());
    }

    void synchronize(QQuickRhiItem *item) override
    {
        auto *it = static_cast<GpuScalerItem *>(item);
        // GUI 线程此刻被阻塞 ⇒ 直接读 item 的成员是安全的（QImage 隐式共享，零拷贝）
        m_wtSnap = it->webtoonSnapshot();     // 条漫：业务状态快照（唯一输入）
        m_surf = it->surfaces();             // 页模式（以及 PHOTOSET_SCROLL_OFF 的对照路径）
        m_plans = it->plans();
        m_webtoon = it->webtoonCanvas();
        m_tileRender = it->tileRender();
        m_params = it->params();             // 算法变了 ⇒ 代际之外的第二个作废键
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

    //   ── 分块（tile，2026-12-17）：源纹理缓存 ─────────────────────────────
    //   源纹理只装"一个带核余量的 tile"，不再装整张图。键 = 图像内容键 + 源矩形；
    //   渲染按整图输出坐标切格子，每块只画可见片；几何/采样仍走 gpuscale::Plan。
    struct TileSrc {
        quint64 imageKey = 0;
        QRect   src;
        QRhiTexture *tex = nullptr;
        quint64 key = 0;
        quint64 lastUse = 0;
        qint64  bytes = 0;
    };
    struct TileJob {
        QRhiTexture *tex = nullptr;
        QSize texSize;
        quint64 texKey = 0;
        gpuscale::Plan plan;
    };
    static quint64 tileKeyFor(quint64 imageKey, const QRect &r)
    {
        quint64 k = imageKey;
        auto mix = [&k](quint64 v) {
            k ^= v + 0x9e3779b97f4a7c15ULL + (k << 6) + (k >> 2);
        };
        mix(quint64(r.x()));
        mix(quint64(r.y()));
        mix(quint64(r.width()));
        mix(quint64(r.height()));
        return k ? k : 1;
    }
    TileSrc *findTileSrc(quint64 imageKey, const QRect &r)
    {
        for (TileSrc &t : m_tilePool)
            if (t.imageKey == imageKey && t.src == r) return &t;
        return nullptr;
    }
    void releaseTilePool()
    {
        //   先解除管线对 tile 源纹理的引用（外部纹理不归管线销毁）。
        for (gpuscale::Pipeline *p : m_pipes) p->clearSourceTexture();
        for (gpuscale::Pipeline *p : m_wtPipes) p->clearSourceTexture();
        for (TileSrc &t : m_tilePool) {
            if (t.tex) { t.tex->destroy(); delete t.tex; t.tex = nullptr; }
        }
        m_tilePool.clear();
    }
    TileSrc *ensureTileSrc(const QImage &img, quint64 imageKey, const QRect &src,
                           QRhiResourceUpdateBatch *rub, bool *created)
    {
        if (TileSrc *t = findTileSrc(imageKey, src)) return t;
        if (img.isNull() || src.isEmpty()) return nullptr;
        QRhiTexture *tex = rhi()->newTexture(fmtForImage(rhi(), img), src.size(), 1);
        if (!tex) return nullptr;
        tex->setName(QByteArrayLiteral("gpuscale.tile.src"));
        QElapsedTimer c;
        c.start();
        if (!tex->create()) {
            delete tex;
            return nullptr;
        }
        if (rub) {
            //   能直传就按 QImage 的内存布局直接切子块上传；否则只转换这一块。
            if (tex->format() == QRhiTexture::BGRA8 && img.format() == QImage::Format_RGB32) {
                QRhiTextureSubresourceUploadDescription sub(img);
                sub.setSourceTopLeft(src.topLeft());
                sub.setSourceSize(src.size());
                sub.setDestinationTopLeft(QPoint(0, 0));
                rub->uploadTexture(tex, QRhiTextureUploadDescription(
                                           QRhiTextureUploadEntry(0, 0, sub)));
            } else {
                QImage up = img.copy(src);
                if (tex->format() == QRhiTexture::RGBA8
                    && up.format() != QImage::Format_RGBA8888
                    && up.format() != QImage::Format_RGBA8888_Premultiplied)
                    up = up.convertToFormat(QImage::Format_RGBA8888_Premultiplied);
                rub->uploadTexture(tex, up);
            }
        }
        TileSrc t;
        t.imageKey = imageKey;
        t.src = src;
        t.tex = tex;
        t.key = tileKeyFor(imageKey, src);
        t.lastUse = m_frame;
        t.bytes = qint64(src.width()) * src.height() * 4;
        m_tilePool << t;
        if (created) *created = true;
        qCDebug(lcGpu).noquote()
            << QStringLiteral("[gpu] tile src create %1x%2 (%3 KB) %4ms")
                   .arg(src.width()).arg(src.height())
                   .arg(t.bytes / 1024).arg(c.nsecsElapsed() / 1000000);
        return &m_tilePool.last();
    }
    //   超大图 P2：源缓存里的那一块已经是临时存储裁好的 QImage（RGBA8888），
    //   不需要再从整图 QImage 取子块；键仍按"整图源身份 + 源矩形"。
    TileSrc *ensureTileSrcFromCrop(const QImage &crop, quint64 sourceKey,
                                   const QRect &srcKey, QRhiResourceUpdateBatch *rub,
                                   bool *created)
    {
        if (TileSrc *t = findTileSrc(sourceKey, srcKey)) return t;
        if (crop.isNull()) return nullptr;
        const QRhiTexture::Format fmt = fmtForImage(rhi(), crop);
        QRhiTexture *tex = rhi()->newTexture(fmt, crop.size(), 1);
        if (!tex) return nullptr;
        tex->setName(QByteArrayLiteral("gpuscale.tile.src"));
        QElapsedTimer c;
        c.start();
        if (!tex->create()) {
            delete tex;
            return nullptr;
        }
        if (rub) {
            if (fmt == QRhiTexture::BGRA8 && crop.format() == QImage::Format_RGB32) {
                rub->uploadTexture(tex, crop);
            } else {
                QImage up = crop;
                if (fmt == QRhiTexture::RGBA8
                    && up.format() != QImage::Format_RGBA8888
                    && up.format() != QImage::Format_RGBA8888_Premultiplied)
                    up = up.convertToFormat(QImage::Format_RGBA8888_Premultiplied);
                rub->uploadTexture(tex, up);
            }
        }
        TileSrc t;
        t.imageKey = sourceKey;
        t.src = srcKey;
        t.tex = tex;
        t.key = tileKeyFor(sourceKey, srcKey);
        t.lastUse = m_frame;
        t.bytes = qint64(crop.width()) * crop.height() * 4;
        m_tilePool << t;
        if (created) *created = true;
        qCDebug(lcGpu).noquote()
            << QStringLiteral("[gpu] tile src create(crop) %1x%2 (%3 KB) %4ms")
                   .arg(crop.width()).arg(crop.height())
                   .arg(t.bytes / 1024).arg(c.nsecsElapsed() / 1000000);
        return &m_tilePool.last();
    }
    void evictTilePool(const QSet<quint64> &used)
    {
        //   先保证当前帧用到的 tile 不被淘汰；其它按 LRU 收到共享预算内。
        qint64 total = 0;
        for (const TileSrc &t : m_tilePool) total += t.bytes;
        constexpr qint64 kTileVramBudget = 128LL * 1024 * 1024;
        while (total > kTileVramBudget) {
            int victim = -1;
            quint64 oldest = ~0ULL;
            for (int i = 0; i < m_tilePool.size(); ++i) {
                const TileSrc &t = m_tilePool[i];
                if (used.contains(t.key)) continue;
                if (t.lastUse < oldest) {
                    oldest = t.lastUse;
                    victim = i;
                }
            }
            if (victim < 0) break;
            TileSrc &t = m_tilePool[victim];
            total -= t.bytes;
            if (t.tex) { t.tex->destroy(); delete t.tex; t.tex = nullptr; }
            m_tilePool.remove(victim);
        }
    }

    //   切到条漫：页模式的源纹理池 / 页管线工作纹理都不再画了 ⇒ 还给系统
    //   （设计 23 §3.4，2026-12-11）。回页模式时 `ensureSrc` / `prepare` 自然重建。
    //   ★ 只放**尺寸相关**的纹理；`Pipeline` 对象、QRhi 管线 / SRB / UBO 保留。
    void releasePageResources()
    {
        releaseTilePool();
        for (SrcEntry &e : m_srcPool)
            releaseSrc(e);
        m_srcPool.clear();
        for (gpuscale::Pipeline *p : m_pipes) {
            p->clearSourceTexture();       // 源纹理的所有权在池里，先解除引用
            p->releaseWorkingTextures();
        }
        m_drawPipes.clear();
        m_lastSrcMb = 0;
    }

    void renderCanvas(QRhiCommandBuffer *cb, QRhiRenderTarget *rt,
                      const QVector<GpuScalerItem::Snapshot> &surf,
                      const QVector<gpuscale::Plan> &plans)
    {
        if (m_tileRender) {
            //   切到分块：整图源纹理立刻还回去（否则切开关后旧的大纹理还占着）。
            if (!m_srcPool.isEmpty()) {
                for (SrcEntry &e : m_srcPool) releaseSrc(e);
                m_srcPool.clear();
                for (gpuscale::Pipeline *p : m_pipes) {
                    p->clearSourceTexture();
                    p->releaseWorkingTextures();
                }
                m_drawPipes.clear();
                m_lastSrcMb = 0;
            }
            renderTiledCanvas(cb, rt, surf, plans);
            return;
        }
        //   切回整图：分块的源 tile 缓存不再需要，释放显存。
        if (!m_tilePool.isEmpty()) releaseTilePool();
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
        if (m_draw.isEmpty()) {                    // 一张都不画 ⇒ 清成透明（不留上一帧）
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
            SrcEntry *e = ensureSrc(s.image.cacheKey(), s.image.size(), s.image, &created);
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

        if (rub)
            cb->resourceUpdate(rub);

        //  ⑤ 页模式 / 兜底：每条 源纹理 → 线性化 → H（各自一趟）。末端 V 趟留到共享的那个 pass。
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
            m_pipes[n]->setSourceTexture(findSrc(s.image.cacheKey())->tex, s.image.size(),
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
        //  ⑥ 一次 pass、一次清屏，把 N 个四边形都画出来（矩形外不被光栅化）
        cb->beginPass(rt, QColor(0, 0, 0, 0), QRhiDepthStencilClearValue(1.0f, 0), nullptr);
        cb->setViewport(QRhiViewport(0, 0, target.width(), target.height()));
        for (gpuscale::Pipeline *pipe : m_drawPipes)
            pipe->drawFinal(cb);                    // 四边形 = 该条的目标矩形
        cb->endPass();
    }

    //   ── 分块页模式（2026-12-17）──────────────────────────────────────────
    //   把整图输出切成"不超过 1024 源/输出像素"的规则格子；可见的每格从整图
    //   解码纹理里裁出**带核余量**的源 tile，上传成独立纹理，再以局部 Plan 画到
    //   目标矩形（viewpoint = 该 tile 的屏幕矩形）。每格只负责自己的输出像素，
    //   采样中心/抽头/权重都与整图 Plan 同源，所以拼接结果与原整图路径一致。
    void renderTiledCanvas(QRhiCommandBuffer *cb, QRhiRenderTarget *rt,
                           const QVector<GpuScalerItem::Snapshot> &surf,
                           const QVector<gpuscale::Plan> &wholePlans)
    {
        if (!m_pipe || !m_pipe->isValid()) return;
        const QSize target = rt->pixelSize();
        if (target.isEmpty()) return;
        const QRhiRenderPassDescriptor *rp = rt->renderPassDescriptor();
        ++m_frame;
        m_uploads = 0;
        m_creates = 0;
        m_refills = 0;

        QVector<TileJob> jobs;
        QSet<quint64> used;
        QRhiResourceUpdateBatch *rub = rhi()->nextResourceUpdateBatch();
        const int maxTex = qMax(1, rhi()->resourceLimit(QRhi::TextureSizeMax));

        for (int si = 0; si < surf.size() && si < wholePlans.size(); ++si) {
            const GpuScalerItem::Snapshot &s = surf[si];
            const gpuscale::Plan &wp = wholePlans[si];
            if ((s.image.isNull() && !s.huge) || !wp.valid()) continue;
            const QVector<gpuscale::TileSpec> specs =
                gpuscale::makeTilePlans(wp, target, maxTex);
            QVector<TileJob> bigJobs;
            int skipped = 0;
            for (const gpuscale::TileSpec &spec : specs) {
                bool created = false;
                TileSrc *ts = nullptr;
                if (s.huge) {
                    //   已缓存就直接复用；不要每帧都从临时文件重读同一块。
                    const quint64 sourceKey = (quint64(1) << 63) | s.huge->id();
                    ts = findTileSrc(sourceKey, spec.srcRect);
                    if (!ts) {
                        QImage crop;
                        //   源行还没流到：这一块跳过，由预览底图垫着；下次进度/完成再补。
                        if (!s.huge->readRect(spec.srcRect, &crop)) {
                            ++skipped;
                            continue;
                        }
                        ts = ensureTileSrcFromCrop(crop, sourceKey, spec.srcRect,
                                                   rub, &created);
                    }
                } else {
                    ts = ensureTileSrc(s.image, s.image.cacheKey(), spec.srcRect,
                                       rub, &created);
                }
                if (!ts) {
                    if (s.huge) ++skipped;
                    continue;
                }
                ts->lastUse = m_frame;
                TileJob job;
                job.tex = ts->tex;
                job.texSize = spec.srcRect.size();
                job.texKey = ts->key;
                job.plan = spec.plan;
                bigJobs << job;
                used.insert(ts->key);
            }
            //   ★ 渐进显示：大图流未完成（或有当前源 tile 未到）时，先画预览图的
            //     tile 作整体底图，再把已到达的全分辨率 tile 盖在上面。预览与全分辨率
            //     各用自己纹理的 Plan（几何相同、纹理像素比不同），绝不混用比例。
            if (s.huge && !s.image.isNull() && s.previewPlan.valid() && skipped > 0) {
                qCDebug(lcGpu).noquote()
                    << QStringLiteral("[gpu] tile preview fallback: %1/%2 source tiles not ready")
                           .arg(skipped).arg(specs.size());
                const QVector<gpuscale::TileSpec> pre =
                    gpuscale::makeTilePlans(s.previewPlan, target, maxTex);
                for (const gpuscale::TileSpec &ps : pre) {
                    bool created = false;
                    TileSrc *ts = ensureTileSrc(s.image, s.image.cacheKey(),
                                                ps.srcRect, rub, &created);
                    if (!ts) continue;
                    ts->lastUse = m_frame;
                    TileJob job;
                    job.tex = ts->tex;
                    job.texSize = ps.srcRect.size();
                    job.texKey = ts->key;
                    job.plan = ps.plan;
                    jobs << job;
                    used.insert(ts->key);
                }
            }
            for (const TileJob &job : bigJobs) jobs << job;
        }

        if (rub) cb->resourceUpdate(rub);
        evictTilePool(used);
        if (jobs.isEmpty()) {
            m_lastDrawn = 0;
            m_pipe->clear(cb, rt);
            return;
        }
        if (m_pipes.size() < jobs.size()) {
            while (m_pipes.size() < jobs.size())
                m_pipes << new gpuscale::Pipeline(rhi());
        }
        m_drawPipes.clear();
        QVector<QRect> targetRects;
        for (int i = 0; i < jobs.size(); ++i) {
            TileJob &job = jobs[i];
            m_pipes[i]->setSourceTexture(job.tex, job.texSize, job.texKey);
            if (m_pipes[i]->prepare(cb, nullptr, job.plan,
                                    const_cast<QRhiRenderPassDescriptor *>(rp))) {
                m_drawPipes << m_pipes[i];
                targetRects << job.plan.targetRect;
            } else if (!m_canvasWarned) {
                m_canvasWarned = true;
                qCWarning(lcGpu).noquote()
                    << QStringLiteral("[gpu] tile prepare failed: %1")
                           .arg(m_pipes[i]->error());
            }
        }
        m_lastDrawn = int(m_drawPipes.size());
        if (m_drawPipes.isEmpty()) {
            m_pipe->clear(cb, rt);
            return;
        }
        cb->beginPass(rt, QColor(0, 0, 0, 0), QRhiDepthStencilClearValue(1.0f, 0), nullptr);
        for (int i = 0; i < m_drawPipes.size(); ++i) {
            const QRect &r = targetRects[i];
            cb->setViewport(QRhiViewport(r.left(), target.height() - r.bottom() - 1,
                                         r.width(), r.height()));
            m_drawPipes[i]->drawFinal(cb);
        }
        cb->endPass();
    }

    // ══ 条漫：持久环 + 条带补齐（设计 23 §3）══════════════════════════════════
    //   屏幕上的像素绝大多数是**平移**：环里已经画好一段文档行，滚动只改一次采样偏移，
    //   每帧只补"新露出的缺口"。画质与整屏重算逐像素相同（同一个核、同一套参数）。
    //   · 映射固定：环槽 = 文档行 mod 环行数（没有锚、没有漂移）；
    //   · 私有状态：textures（含 srcRows）、ring、drawn（按条目的已画文档行区间）；
    //   · 作废：视口变 ⇒ 环重建 + drawn 全清；S / colW / algo 变 ⇒ drawn 全清；
    //   · 缺 = need \ drawn，当帧画完；上传只补条带要的源行（与绘制同一个区间）。
    struct WtTex {
        quint64 id = 0;
        QSize   size;
        QRhiTexture *tex = nullptr;
        QVector<QPair<int, int>> srcRows;   // 已上传的源行区间（升序、合并）
    };
    struct WtDrawn { quint64 id = 0; qint64 a = 0, b = 0; };
    struct WtRing {
        QRhiTexture *tex = nullptr;
        QRhiTextureRenderTarget *rt = nullptr;
        QRhiRenderPassDescriptor *rp = nullptr;
        QSize size;
        bool  valid() const { return tex && rt && rp && !size.isEmpty(); }
    };
    struct WtStrip {
        quint64 id = 0;
        qint64  docA = 0, docB = 0;
        int     slotA = 0;
        bool    placeholder = false;
        gpuscale::Plan plan;
        quint64 key = 0;
        //   分块条带（m_tileRender）：源条带已经上传到共享 m_tilePool，下面三个
        //   字段直接把那一块的纹理交给本条的 Pipeline。非分块路径为 0/空。
        QRhiTexture *srcTex = nullptr;
        QSize   srcSize;
        quint64 srcKey = 0;
        bool    produced = false;
    };

    //   ── 占位图案：着色器画，不上传、不占显存（设计 23 §3.4）──────────────
    //   图案按**文档行/列**稳定（滚动时跟着条目走，不闪）。
    class WtPlaceholder
    {
    public:
        explicit WtPlaceholder(QRhi *rhi) : m_rhi(rhi) {}
        ~WtPlaceholder()
        {
            for (auto *s : m_srbs) { s->destroy(); delete s; }
            for (auto *u : m_ubos) { u->destroy(); delete u; }
            if (m_pipe) { m_pipe->destroy(); delete m_pipe; }
            if (m_vbuf) { m_vbuf->destroy(); delete m_vbuf; }
        }
        bool ensure(QRhiRenderPassDescriptor *rp)
        {
            if (m_rp == rp && m_pipe)
                return true;
            if (m_pipe) { m_pipe->destroy(); delete m_pipe; m_pipe = nullptr; }
            for (auto *s : m_srbs) { s->destroy(); delete s; }
            m_srbs.clear();
            for (auto *u : m_ubos) { u->destroy(); delete u; }
            m_ubos.clear();
            m_rp = rp;
            m_vs = loadShaderRes(QStringLiteral(":/gpuscale.vert.qsb"));
            m_fs = loadShaderRes(QStringLiteral(":/gpuscale_placeholder.frag.qsb"));
            if (!m_vs.isValid() || !m_fs.isValid()) {
                qCWarning(lcGpu).noquote()
                    << QStringLiteral("[gpu] wt placeholder shader load failed (vs=%1 fs=%2)")
                           .arg(m_vs.isValid()).arg(m_fs.isValid());
                return false;
            }
            if (!ensureSlot(0))
                return false;
            if (!m_vbuf) {
                static const float kQuad[8] = { -1, -1, 1, -1, -1, 1, 1, 1 };
                m_vbuf = m_rhi->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::VertexBuffer,
                                          sizeof(kQuad));
                m_vbuf->setName(QByteArrayLiteral("gpuscale.wt.placeholder.quad"));
                if (!m_vbuf->create())
                    return false;
                m_vbufPending = true;
            }
            m_pipe = m_rhi->newGraphicsPipeline();
            m_pipe->setName(QByteArrayLiteral("gpuscale.wt.placeholder"));
            QRhiVertexInputLayout layout;
            layout.setBindings({ QRhiVertexInputBinding(2 * sizeof(float)) });
            layout.setAttributes({ QRhiVertexInputAttribute(0, 0, QRhiVertexInputAttribute::Float2, 0) });
            m_pipe->setShaderStages({ QRhiShaderStage(QRhiShaderStage::Vertex, m_vs),
                                      QRhiShaderStage(QRhiShaderStage::Fragment, m_fs) });
            m_pipe->setVertexInputLayout(layout);
            m_pipe->setTopology(QRhiGraphicsPipeline::TriangleStrip);
            m_pipe->setCullMode(QRhiGraphicsPipeline::None);
            m_pipe->setDepthTest(false);
            m_pipe->setDepthWrite(false);
            m_pipe->setTargetBlends({ QRhiGraphicsPipeline::TargetBlend() });
            m_pipe->setRenderPassDescriptor(rp);
            m_pipe->setShaderResourceBindings(m_srbs[0]);   // 管线创建必须带一份 SRB
            if (!m_pipe->create()) {
                qCWarning(lcGpu).noquote()
                    << QStringLiteral("[gpu] wt placeholder pipeline create failed");
                m_pipe->destroy();
                delete m_pipe;
                m_pipe = nullptr;
                return false;
            }
            return true;
        }
        bool ensureSlot(int i)
        {
            while (m_ubos.size() <= i) {
                auto *u = m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, 96);
                u->setName(QByteArrayLiteral("gpuscale.wt.placeholder.ubo"));
                if (!u->create())
                    return false;
                auto *s = m_rhi->newShaderResourceBindings();
                s->setBindings({ QRhiShaderResourceBinding::uniformBuffer(
                    0, QRhiShaderResourceBinding::VertexStage
                         | QRhiShaderResourceBinding::FragmentStage, u) });
                if (!s->create()) { s->destroy(); delete s; return false; }
                m_ubos << u;
                m_srbs << s;
            }
            return true;
        }
        bool prepare(QRhiResourceUpdateBatch *rub, const QRect &rect, qint64 docA,
                     int colX, int colW, int targetH, bool flipY)
        {
            if (!m_pipe || !rub)
                return false;
            const int i = m_jobs;
            if (!ensureSlot(i))
                return false;
            if (m_vbufPending) {
                static const float kQuad[8] = { -1, -1, 1, -1, -1, 1, 1, 1 };
                rub->uploadStaticBuffer(m_vbuf, 0, sizeof(kQuad), kQuad);
                m_vbufPending = false;
            }
            float u[24] = {};
            u[0] = float(docA); u[1] = float(colX); u[2] = float(colW); u[3] = flipY ? 1.f : 0.f;
            u[4] = float(targetH);
            u[8] = float(rect.y());
            const float tw = float(qMax(1, m_targetW)), th = float(qMax(1, m_targetH));
            u[20] = float(rect.x()) / tw;
            u[21] = float(rect.y()) / th;
            u[22] = float(rect.x() + rect.width()) / tw;
            u[23] = float(rect.y() + rect.height()) / th;
            rub->updateDynamicBuffer(m_ubos[i], 0, 96, u);
            ++m_jobs;
            return true;
        }
        void draw(QRhiCommandBuffer *cb, int i, const QSize &target)
        {
            if (!m_pipe || i < 0 || i >= m_jobs)
                return;
            cb->setViewport(QRhiViewport(0, 0, target.width(), target.height()));
            const QRhiCommandBuffer::VertexInput vi(m_vbuf, 0);
            cb->setGraphicsPipeline(m_pipe);
            cb->setShaderResources(m_srbs[i]);
            cb->setVertexInput(0, 1, &vi);
            cb->draw(4);
        }
        void beginFrame(const QSize &target)
        {
            m_jobs = 0;
            m_targetW = target.width();
            m_targetH = target.height();
        }
        int count() const { return m_jobs; }
    private:
        QRhi *m_rhi = nullptr;
        QRhiRenderPassDescriptor *m_rp = nullptr;
        QRhiGraphicsPipeline *m_pipe = nullptr;
        QRhiBuffer *m_vbuf = nullptr;
        bool m_vbufPending = true;
        QShader m_vs, m_fs;
        QVector<QRhiBuffer *> m_ubos;
        QVector<QRhiShaderResourceBindings *> m_srbs;
        int m_jobs = 0;
        int m_targetW = 1, m_targetH = 1;
    };

    void releaseWtRing()
    {
        if (m_wtRing.rt) { m_wtRing.rt->destroy(); delete m_wtRing.rt; m_wtRing.rt = nullptr; }
        if (m_wtRing.rp) { delete m_wtRing.rp; m_wtRing.rp = nullptr; }
        if (m_wtRing.tex) { m_wtRing.tex->destroy(); delete m_wtRing.tex; m_wtRing.tex = nullptr; }
        m_wtRing.size = QSize();
    }

    bool ensureWtRing(const QSize &ringSize)
    {
        if (m_wtRing.valid() && m_wtRing.size == ringSize)
            return true;
        if (!m_blit || !m_blit->isValid())
            return false;
        releaseWtRing();
        m_wtRing.tex = rhi()->newTexture(QRhiTexture::RGBA8, ringSize, 1, QRhiTexture::RenderTarget);
        m_wtRing.tex->setName(QByteArrayLiteral("gpuscale.wt.ring"));
        if (!m_wtRing.tex->create()) {
            qCWarning(lcGpu).noquote()
                << QStringLiteral("[gpu] wt ring creation failed (%1x%2)")
                       .arg(ringSize.width()).arg(ringSize.height());
            releaseWtRing();
            return false;
        }
        m_wtRing.rt = rhi()->newTextureRenderTarget(
            QRhiTextureRenderTargetDescription(QRhiColorAttachment(m_wtRing.tex)),
            QRhiTextureRenderTarget::PreserveColorContents);
        m_wtRing.rt->setName(QByteArrayLiteral("gpuscale.wt.rt"));
        m_wtRing.rp = m_wtRing.rt->newCompatibleRenderPassDescriptor();
        m_wtRing.rt->setRenderPassDescriptor(m_wtRing.rp);
        if (!m_wtRing.rt->create()) {
            qCWarning(lcGpu).noquote() << QStringLiteral("[gpu] wt ring FBO creation failed");
            releaseWtRing();
            return false;
        }
        m_wtRing.size = ringSize;
        m_blit->setBufferTexture(m_wtRing.tex);
        m_wtDrawn.clear();
        qCDebug(lcGpu).noquote()
            << QStringLiteral("[gpu] wt ring %1x%2 (%3 MB)")
                   .arg(ringSize.width()).arg(ringSize.height())
                   .arg(double(ringSize.width()) * ringSize.height() * 4 / 1048576.0, 0, 'f', 1);
        return true;
    }

    //   QRhi 换上下文 / 析构：纹理、环、管线全部属于旧上下文，整份丢掉。
    void resetWt()
    {
        //   先删引用环 RP 的管线/占位，再删环本身（避免先删掉它们引用的 RP）
        delete m_wtPlaceholder;
        m_wtPlaceholder = nullptr;
        for (gpuscale::Pipeline *p : m_wtPipes) delete p;
        m_wtPipes.clear();
        m_wtDrawPipes.clear();
        for (WtTex &t : m_wtTex) releaseWtTex(t);
        m_wtTex.clear();
        releaseWtRing();
        m_wtDrawn.clear();
        m_wtSeq.reset();
        m_wtColW = 0;
        m_wtAlgo = -1;
    }

    void releaseWtTex(WtTex &t)
    {
        if (t.tex) { t.tex->destroy(); delete t.tex; t.tex = nullptr; }
        t.srcRows.clear();
    }
    WtTex *findWtTex(quint64 id)
    {
        for (WtTex &t : m_wtTex)
            if (t.id == id) return &t;
        return nullptr;
    }
    static void mergeRows(QVector<QPair<int, int>> &rows, int a, int b)
    {
        if (b <= a) return;
        rows.append({ a, b });
        std::sort(rows.begin(), rows.end(),
                  [](const QPair<int, int> &x, const QPair<int, int> &y) {
                      return x.first < y.first;
                  });
        QVector<QPair<int, int>> out;
        for (const auto &r : rows) {
            if (!out.isEmpty() && r.first <= out.last().second)
                out.last().second = qMax(out.last().second, r.second);
            else
                out << r;
        }
        rows = std::move(out);
    }
    void uploadWtRows(WtTex &t, const QImage &img, int y, int h, QRhiResourceUpdateBatch *rub)
    {
        if (!t.tex || h <= 0 || img.isNull())
            return;
        const int w = qMin(t.size.width(), img.width());
        const int srcH = qMin(t.size.height(), img.height());
        const int y0 = qBound(0, y, srcH);
        const int y1 = qBound(y0, y + h, srcH);
        if (y1 <= y0 || w <= 0)
            return;
        QRhiTextureSubresourceUploadDescription sub;
        if (t.tex->format() == QRhiTexture::RGBA8
            && img.format() != QImage::Format_RGBA8888
            && img.format() != QImage::Format_RGBA8888_Premultiplied) {
            const QImage up = img.copy(0, y0, w, y1 - y0)
                                  .convertToFormat(QImage::Format_RGBA8888_Premultiplied);
            sub = QRhiTextureSubresourceUploadDescription(up);
        } else {
            sub = QRhiTextureSubresourceUploadDescription(img);
            sub.setSourceTopLeft(QPoint(0, y0));
            sub.setSourceSize(QSize(w, y1 - y0));
        }
        sub.setDestinationTopLeft(QPoint(0, y0));
        rub->uploadTexture(t.tex,
                           QRhiTextureUploadDescription(QRhiTextureUploadEntry(0, 0, sub)));
        mergeRows(t.srcRows, y0, y1);
        ++m_wtUploads;
    }
    WtTex *ensureWtTex(quint64 id, const QImage &img, const QSize &srcSize, bool *created)
    {
        WtTex *t = findWtTex(id);
        if (t && t->size != srcSize) {
            releaseWtTex(*t);
            for (int i = 0; i < m_wtTex.size(); ++i) {
                if (&m_wtTex[i] == t) { m_wtTex.removeAt(i); break; }
            }
            t = nullptr;
        }
        if (!t) {
            WtTex nt;
            nt.id = id;
            nt.size = srcSize;
            nt.tex = rhi()->newTexture(fmtForImage(rhi(), img), srcSize, 1);
            nt.tex->setName(QByteArrayLiteral("gpuscale.wt.src"));
            QElapsedTimer c;
            c.start();
            if (!nt.tex->create()) {
                qCWarning(lcGpu).noquote()
                    << QStringLiteral("[gpu] wt src creation failed %1x%2")
                           .arg(srcSize.width()).arg(srcSize.height());
                delete nt.tex;
                return nullptr;
            }
            m_wtCreateMs += c.nsecsElapsed() / 1000000;
            m_wtTex << nt;
            t = &m_wtTex.last();
            *created = true;
            ++m_wtCreates;
            qCDebug(lcGpu).noquote()
                << QStringLiteral("[gpu] wt src create %1x%2 (frame %3)")
                       .arg(srcSize.width()).arg(srcSize.height()).arg(m_frame);
        }
        return t;
    }
    void evictWtTex(const QSet<quint64> &keep)
    {
        for (int i = m_wtTex.size() - 1; i >= 0; --i) {
            if (keep.contains(m_wtTex[i].id))
                continue;
            releaseWtTex(m_wtTex[i]);
            m_wtTex.removeAt(i);
        }
    }
    static void mergeDrawn(QVector<WtDrawn> &drawn, quint64 id, qint64 a, qint64 b)
    {
        if (b <= a) return;
        drawn.append(WtDrawn{ id, a, b });
        std::sort(drawn.begin(), drawn.end(), [](const WtDrawn &x, const WtDrawn &y) {
            return x.id != y.id ? x.id < y.id : x.a < y.a;
        });
        QVector<WtDrawn> out;
        for (const WtDrawn &r : drawn) {
            if (!out.isEmpty() && out.last().id == r.id && r.a <= out.last().b)
                out.last().b = qMax(out.last().b, r.b);
            else
                out << r;
        }
        drawn = std::move(out);
    }
    static QVector<gpuscale::DocRange> gapsOf(const QVector<WtDrawn> &drawn,
                                              const gpuscale::DocRange &need)
    {
        QVector<QPair<qint64, qint64>> u;
        u.reserve(drawn.size());
        for (const WtDrawn &r : drawn)
            u << qMakePair(r.a, r.b);
        std::sort(u.begin(), u.end());
        QVector<QPair<qint64, qint64>> merged;
        for (const auto &r : u) {
            if (!merged.isEmpty() && r.first <= merged.last().second)
                merged.last().second = qMax(merged.last().second, r.second);
            else
                merged << r;
        }
        QVector<gpuscale::DocRange> out;
        qint64 cur = need.a;
        for (const auto &r : merged) {
            if (r.second <= cur) continue;
            if (r.first > cur) out << gpuscale::DocRange{ cur, qMin(r.first, need.b) };
            cur = qMax(cur, r.second);
            if (cur >= need.b) break;
        }
        if (cur < need.b) out << gpuscale::DocRange{ cur, need.b };
        return out;
    }

    //   ★★ 设计 23 §3.4：每帧 0) 失效 → 1) drawn := drawn ∩ need → 2) 条带几何
    //      → 3) 只补条带要的源行 → 4) 画（像素 / 占位 / 都没有不画且不记）
    //      → 5) 贴回。上传与绘制用同一个源行区间，几何只在 `makeStripPlan` 里换算。
    void renderWebtoon(QRhiCommandBuffer *cb, QRhiRenderTarget *rt)
    {
        const QSize target = rt->pixelSize();
        if (target.isEmpty())
            return;
        const int winW = target.width();
        const int winH = target.height();
        const int rows = gpuscale::webtoonRingRows(winH);
        const QSize ringSize(winW, rows);

        if (!ensureWtRing(ringSize)) {
            //   环建不出来也必须**出一帧**（设计 23 §3.4：每帧必出帧）：清成透明再提交。
            m_pipe->clear(cb, rt);
            return;
        }
        ++m_frame;

        m_wtStrips = 0;
        m_wtRows = 0;
        m_wtUploads = 0;
        m_wtCreates = 0;
        m_wtWinH = winH;
        //   这一帧**实际用到**的条带管线（帧末据此释放没用到的；见函数尾）
        m_wtDrawPipes.clear();
        //   分块开关对条漫也生效：条带源纹理走共享 tile 池。
        //   切到分块时整条目源纹理不再需要；切回整条目时共享 tile 池不再需要。
        if (m_tileRender) {
            if (!m_wtTex.isEmpty()) {
                for (gpuscale::Pipeline *p : m_wtPipes) p->clearSourceTexture();
                for (WtTex &t : m_wtTex) releaseWtTex(t);
                m_wtTex.clear();
            }
        } else if (!m_tilePool.isEmpty()) {
            releaseTilePool();
        }

        const app::WtSnapshot &snap = m_wtSnap;
        if (!snap.sequence || snap.sequence->items.isEmpty() || snap.colW <= 0) {
            //   没有可画的东西也**每帧出一帧透明**：清颜色缓冲并提交，绝不"保持上一帧"
            //   （设计 23 §3.4，2026-12-11）。
            m_pipe->clear(cb, rt);
            return;
        }
        const app::WtSequence &seq = *snap.sequence;
        QSet<quint64> usedTileKeys;
        const int maxTex = qMax(1, rhi()->resourceLimit(QRhi::TextureSizeMax));
        const int colW = qMax(1, snap.colW);
        const qreal G = qreal(colW) / qreal(qMax(1, seq.colWidth));
        const int colX = qRound((winW - colW) / 2.0);
        const qint64 scroll = snap.scrollPx;
        const gpuscale::DocRange need = gpuscale::webtoonNeed(scroll, winH);
        m_wtNeedA = need.a;
        m_wtNeedB = need.b;

        //   0) 公共身份（S / colW / algo）变 ⇒ drawn 全清
        const int algo = int(m_params.algorithm);
        if (snap.sequence != m_wtSeq || colW != m_wtColW || algo != m_wtAlgo) {
            m_wtDrawn.clear();
            m_wtSeq = snap.sequence;
            m_wtColW = colW;
            m_wtAlgo = algo;
        }
        //   1) drawn := drawn ∩ need
        {
            QVector<WtDrawn> clipped;
            for (const WtDrawn &r : m_wtDrawn) {
                const qint64 a = qMax(r.a, need.a), b = qMin(r.b, need.b);
                if (b > a) clipped << WtDrawn{ r.id, a, b };
            }
            m_wtDrawn = std::move(clipped);
        }

        //   设备几何（设计 23 §1.3；与 CPU 对照路径同一组式子）
        auto docTopOf = [&](int i) { return qRound64(qreal(seq.items[i].offset) * G); };
        auto docBottomOf = [&](int i) {
            return qRound64(qreal(seq.items[i].offset + seq.items[i].itemHeight) * G);
        };
        const int n = seq.items.size();
        int lo = 0, hi = n - 1, first = 0;
        while (lo <= hi) {
            const int mid = (lo + hi) / 2;
            if (docTopOf(mid) <= need.a) { first = mid; lo = mid + 1; }
            else hi = mid - 1;
        }

        //   ★ 没有上游内容**不早退**：照常算缺口 → 清缺口 → 贴回，出透明帧
        //     （设计 23 §3.4：每帧必出帧；早退=保持上一帧，已作废）。

        //   纹理淘汰：出 need 就卸
        QSet<quint64> keep;
        for (int i = first; i < n; ++i) {
            const qint64 top = docTopOf(i);
            if (top >= need.b) break;
            if (docBottomOf(i) <= need.a) continue;
            const auto px = snap.pixels.constFind(seq.items[i].contentId);
            if (px != snap.pixels.constEnd() && !px->placeholder)
                keep.insert(seq.items[i].contentId);
        }
        evictWtTex(keep);

        const QVector<gpuscale::DocRange> gaps = gapsOf(m_wtDrawn, need);
        QVector<WtStrip> strips;
        QVector<QRect> clearRects;
        //   诊断（2026-12-11，只在该帧真有黑区时打一行）：缺口被清成透明，
        //   **为什么没有画出来**按原因计数。判定口径（用户 2026-12-11 定）：
        //     · `noPix` = 条目还没有像素 ⇒ 解码/读盘没跟上，**允许**（设备限制，调慢即可）；
        //     · 其余任何一项 > 0 ⇒ 是渲染/条带算法的漏洞，不许留着。
        //   `noImg` = Ready 但 image 为空；`noTex` = 源纹理建不出来；
        //   `planInvalid` = makeStripPlan 判无效；`prepareFailed` / `phFailed` = 像素条带 / 占位条带没铺出来。
        const bool diag = lcGpu().isDebugEnabled();
        qint64 dNoPix = 0, dNoImg = 0, dNoTex = 0, dPlanInvalid = 0, dNoItem = 0;
        if (!gaps.isEmpty()) {
            QRhiResourceUpdateBatch *rub = rhi()->nextResourceUpdateBatch();
            for (const gpuscale::DocRange &g : gaps) {
                for (qint64 s = g.a; s < g.b; ) {
                    const int slot0 = int(s % rows);
                    const int len = int(qMin<qint64>(g.b - s, rows - slot0));
                    clearRects << QRect(0, slot0, winW, len);
                    s += len;
                }
                //   缺口里“没有任何条目覆盖”的行（正常布局下应为 0；非 0 就是几何漏洞）
                if (diag) {
                    qint64 covered = 0;
                    for (int i = first; i < n; ++i) {
                        const qint64 top = docTopOf(i);
                        if (top >= g.b) break;
                        const qint64 bottom = docBottomOf(i);
                        if (bottom <= g.a) continue;
                        covered += qMin(g.b, bottom) - qMax(g.a, top);
                    }
                    if (covered < g.b - g.a) dNoItem += (g.b - g.a) - covered;
                }
                for (int i = first; i < n; ++i) {
                    const qint64 top = docTopOf(i);
                    if (top >= g.b) break;
                    const qint64 bottom = docBottomOf(i);
                    if (bottom <= g.a) continue;
                    const auto &item = seq.items[i];
                    const auto px = snap.pixels.constFind(item.contentId);
                    const qint64 a0 = qMax(g.a, top);
                    const qint64 b0 = qMin(g.b, bottom);
                    if (px == snap.pixels.constEnd()) {
                        if (diag) dNoPix += qMax<qint64>(0, b0 - a0);
                        continue;
                    }
                    qint64 a = a0;
                    const qint64 b = b0;
                    if (b <= a) continue;
                    if (px->placeholder) {
                        while (a < b) {
                            const int slotA = int(a % rows);
                            const int len = int(qMin<qint64>(b - a, rows - slotA));
                            WtStrip st;
                            st.id = item.contentId;
                            st.docA = a;
                            st.docB = a + len;
                            st.slotA = slotA;
                            st.placeholder = true;
                            strips << st;
                            a += len;
                        }
                        continue;
                    }
                    if (!px->huge && px->image.isNull()) {   // 有纹理记录但没像素：不画
                        if (diag) dNoImg += b - a;
                        continue;
                    }
                    const QSize full(colW, qMax(1, int(std::ceil(double(item.itemHeight) * G))));
                    //   ★ 采样/条带按**纹理**像素：降采样图只是纹理小，条目几何不变。
                    const QSize tex = px->huge ? px->huge->size() : px->image.size();
                    const float srcPerDst = float(tex.width()) / float(colW);
                    const gpuscale::Plan base = gpuscale::makeItemPlan(
                        tex, full, colX, srcPerDst, winH, m_params);
                    if (m_tileRender) {
                        //   共享区域缓存：源行按固定块切（整列宽 × 源行），
                        //   每块带核余量；几何/输出行换算仍在 gpuscale 一处。
                        const QVector<gpuscale::WtStripGeom> geoms =
                            gpuscale::makeWtStripPlans(base, ringSize, top, a, b,
                                                       1024, maxTex);
                        if (geoms.isEmpty()) {
                            if (diag) dNoTex += b - a;
                            continue;
                        }
                        for (const gpuscale::WtStripGeom &g : geoms) {
                            bool created = false;
                            TileSrc *ts = nullptr;
                            if (px->huge) {
                                const quint64 sourceKey = (quint64(1) << 63) | px->huge->id();
                                ts = findTileSrc(sourceKey, g.srcRect);
                                if (!ts) {
                                    QImage crop;
                                    if (!px->huge->readRect(g.srcRect, &crop)) {
                                        if (diag) dNoTex += g.docB - g.docA;
                                        continue;
                                    }
                                    ts = ensureTileSrcFromCrop(crop, sourceKey,
                                                               g.srcRect, rub, &created);
                                }
                            } else {
                                ts = ensureTileSrc(px->image, px->image.cacheKey(),
                                                   g.srcRect, rub, &created);
                            }
                            if (!ts) {
                                if (diag) dNoTex += g.docB - g.docA;
                                continue;
                            }
                            ts->lastUse = m_frame;
                            usedTileKeys.insert(ts->key);
                            WtStrip st;
                            st.id = item.contentId;
                            st.docA = g.docA;
                            st.docB = g.docB;
                            st.slotA = g.slotA;
                            st.placeholder = false;
                            st.plan = g.plan;
                            st.srcTex = ts->tex;
                            st.srcSize = g.srcRect.size();
                            st.srcKey = ts->key;
                            strips << st;
                        }
                        continue;
                    }
                    bool created = false;
                    if (px->huge) {
                        //   DirectTile 的完整源只由分块路径消费。
                        if (diag) dNoTex += b - a;
                        continue;
                    }
                    //   ★ 纹理按**解码图尺寸**分配/上传；几何（full/colX）仍是源坐标。
                    WtTex *t = ensureWtTex(item.contentId, px->image, px->image.size(), &created);
                    if (!t) {
                        if (diag) dNoTex += b - a;
                        continue;
                    }
                    while (a < b) {
                        const int slotA = int(a % rows);
                        const int len = int(qMin<qint64>(b - a, rows - slotA));
                        gpuscale::Plan sp = gpuscale::makeStripPlan(base, ringSize, top, a,
                                                                    a + len, slotA);
                        if (!sp.valid()) {
                            if (diag) dPlanInvalid += len;
                            a += len;
                            continue;
                        }
                        //   3) 上传缺失的源行：**与绘制同一个区间**（`plan.srcBandY/H`）
                        const int bandY = sp.srcBandY;
                        const int yEnd = bandY + qMax(1, sp.srcBandH);
                        QVector<QPair<int, int>> missing;
                        int y = bandY;
                        for (const auto &r : t->srcRows) {
                            if (r.second <= y) continue;
                            if (r.first >= yEnd) break;
                            if (r.first > y) missing << qMakePair(y, r.first);
                            y = qMax(y, r.second);
                        }
                        if (y < yEnd) missing << qMakePair(y, yEnd);
                        for (const auto &mr : missing)
                            uploadWtRows(*t, px->image, mr.first, mr.second - mr.first, rub);
                        WtStrip st;
                        st.id = item.contentId;
                        st.docA = a;
                        st.docB = a + len;
                        st.slotA = slotA;
                        st.placeholder = false;
                        st.plan = sp;
                        st.key = px->image.cacheKey();
                        strips << st;
                        a += len;
                    }
                }
            }

            if (m_tileRender) evictTilePool(usedTileKeys);

            //   清缺口（整宽透明）+ 占位 UBO 先进 rub（pass 外）
            if (!m_blit->prepareClear(cb, rub, m_wtRing.rp, m_wtRing.size, clearRects)) {
                cb->resourceUpdate(rub);     // rub 里还有源纹理上传，不许直接丢
                if (!m_canvasWarned) {
                    m_canvasWarned = true;
                    qCWarning(lcGpu).noquote()
                        << QStringLiteral("[gpu] wt clear unavailable: %1").arg(m_blit->error());
                }
                return;
            }
            //   占位只在这帧真有占位条带时才需要；它失败**不许挡住像素条带**
            bool phReady = false;
            for (const WtStrip &st : strips) {
                if (st.placeholder) { phReady = true; break; }
            }
            bool phOk = false;
            if (phReady) {
                if (!m_wtPlaceholder)
                    m_wtPlaceholder = new WtPlaceholder(rhi());
                if (m_wtPlaceholder->ensure(m_wtRing.rp)) {
                    phOk = true;
                    m_wtPlaceholder->beginFrame(ringSize);
                    for (WtStrip &st : strips) {
                        if (!st.placeholder) continue;
                        const QRect r(colX, st.slotA, colW, int(st.docB - st.docA));
                        st.produced = m_wtPlaceholder->prepare(
                            rub, r, st.docA, colX, colW, ringSize.height(),
                            rhi()->isYUpInFramebuffer());
                    }
                } else if (!m_canvasWarned) {
                    m_canvasWarned = true;
                    qCWarning(lcGpu).noquote()
                        << QStringLiteral("[gpu] wt placeholder unavailable (pixel strips continue)");
                }
            }

            while (m_wtPipes.size() < strips.size())
                m_wtPipes << new gpuscale::Pipeline(rhi());
            m_wtDrawPipes.clear();
            QRhiResourceUpdateBatch *pend = rub;
            int prepared = 0;
            for (int i = 0; i < strips.size(); ++i) {
                WtStrip &st = strips[i];
                if (st.placeholder) continue;
                QRhiTexture *srcTex = nullptr;
                QSize srcSize;
                quint64 srcKey = 0;
                if (m_tileRender) {
                    srcTex = st.srcTex;
                    srcSize = st.srcSize;
                    srcKey = st.srcKey;
                } else {
                    WtTex *t = findWtTex(st.id);
                    if (t && t->tex) {
                        srcTex = t->tex;
                        srcSize = t->size;
                        srcKey = st.key;
                    }
                }
                if (!srcTex) continue;
                m_wtPipes[i]->setSourceTexture(srcTex, srcSize, srcKey);
                if (m_wtPipes[i]->prepare(cb, prepared == 0 ? pend : nullptr, st.plan,
                                          m_wtRing.rp)) {
                    if (prepared == 0) pend = nullptr;
                    ++prepared;
                    st.produced = true;
                    m_wtDrawPipes << m_wtPipes[i];
                } else if (!m_canvasWarned) {
                    m_canvasWarned = true;
                    qCWarning(lcGpu).noquote()
                        << QStringLiteral("[gpu] wt strip prepare failed: %1")
                               .arg(m_wtPipes[i]->error());
                }
            }

            //   4) 一次 pass：先清缺口，再画像素条带，最后画占位（环 preserve）
            cb->beginPass(m_wtRing.rt, QColor(0, 0, 0, 0), QRhiDepthStencilClearValue(1.0f, 0),
                          pend);
            cb->setViewport(QRhiViewport(0, 0, ringSize.width(), ringSize.height()));
            for (int i = 0; i < clearRects.size(); ++i)
                m_blit->drawClear(cb, i);
            for (gpuscale::Pipeline *p : m_wtDrawPipes)
                p->drawFinal(cb);
            if (phOk && m_wtPlaceholder) {
                for (int i = 0; i < m_wtPlaceholder->count(); ++i)
                    m_wtPlaceholder->draw(cb, i, ringSize);
            }
            cb->endPass();

            //   只把**真正产出**的行记进 drawn（没画的不记 ⇒ 图到货后自然重画）
            for (const WtStrip &st : strips) {
                if (!st.produced) continue;
                mergeDrawn(m_wtDrawn, st.id, st.docA, st.docB);
                ++m_wtStrips;
                m_wtRows += st.docB - st.docA;
            }

            //   诊断（2026-12-11）：这一帧清了多少缺口、画完之后**还黑多少、最长一段多少**，
            //   以及黑的原因。判据：`noPix` = 解码/读盘没跟上（允许）；其余 > 0 = 算法漏洞。
            if (diag) {
                qint64 dCleared = 0;
                for (const QRect &r : clearRects)
                    dCleared += r.height();
                qint64 dFailed = 0;      // 条带 prepare 失败（像素条带）
                qint64 dPhFailed = 0;    // 占位条带没铺出来
                for (const WtStrip &st : strips) {
                    if (st.produced) continue;
                    if (st.placeholder) dPhFailed += st.docB - st.docA;
                    else dFailed += st.docB - st.docA;
                }
                qint64 dBlack = 0, dMaxRun = 0;
                for (const gpuscale::DocRange &g : gapsOf(m_wtDrawn, need)) {
                    dBlack += g.b - g.a;
                    dMaxRun = qMax(dMaxRun, g.b - g.a);
                }
                if (dBlack > 0)
                    qCDebug(lcGpu).noquote()
                        << QStringLiteral("[gpu] wt gap: cleared=%1 black=%2 maxRun=%3 | "
                                          "noPix=%4 noImg=%5 noTex=%6 planInvalid=%7 "
                                          "prepareFailed=%8 phFailed=%9 noItem=%10")
                               .arg(dCleared).arg(dBlack).arg(dMaxRun)
                               .arg(dNoPix).arg(dNoImg).arg(dNoTex).arg(dPlanInvalid)
                               .arg(dFailed).arg(dPhFailed).arg(dNoItem);
            }
        }

        //   5) 贴回：整数像素 1:1（只贴 drawn 覆盖的行；drawn 之外的环槽已被清成透明）
        const int shift = int(scroll % rows);
        if (m_blit->prepareCopy(cb, nullptr, rt->renderPassDescriptor(), target, rows, shift,
                                rhi()->isYUpInFramebuffer())) {
            cb->beginPass(rt, QColor(0, 0, 0, 0), QRhiDepthStencilClearValue(1.0f, 0), nullptr);
            m_blit->drawCopy(cb);
            cb->endPass();
        }

        //   帧末：把这一帧**没用到的**条带管线的工作纹理还掉（2026-12-11）。
        //   缩放 / 跳转的那一帧会出现 5 条“整幅带”管线（每条约 1 GiB）；不还的话它们会
        //   一直占着，而稳态滚动每帧只用 1~2 条 ⇒ 显存长期停在峰值（6.4 GB 事件里看到的
        //   就是这种“用过就再也不放”）。用到的保留 ⇒ 行带缓存还能命中。
        for (gpuscale::Pipeline *p : m_wtPipes) {
            if (!m_wtDrawPipes.contains(p))
                p->releaseWorkingTextures();
        }
    }

    //   ── 诊断（2026-12-11）：VRAM 账。只算**本进程创建的 QRhi 纹理**；
    //      不含驱动/合成器/QML 场景图。gpu= 有 GL_NVX 时是设备级 used/total（全 GPU）。
    struct VramUse {
        qint64 src = 0, ring = 0, wtPipes = 0, pagePool = 0, pagePipes = 0, tile = 0, main = 0;
    };
    VramUse vramUse() const
    {
        VramUse v;
        if (m_wtRing.tex)
            v.ring = qint64(m_wtRing.size.width()) * m_wtRing.size.height() * 4;
        for (const WtTex &t : m_wtTex)
            if (t.tex)
                v.src += qint64(t.size.width()) * t.size.height() * 4;
        for (const gpuscale::Pipeline *p : m_wtPipes)
            v.wtPipes += p->textureBytes();
        for (const SrcEntry &e : m_srcPool)
            if (e.tex)
                v.pagePool += qint64(e.size.width()) * e.size.height() * 4;
        for (const TileSrc &t : m_tilePool)
            if (t.tex) v.tile += t.bytes;
        for (const gpuscale::Pipeline *p : m_pipes)
            v.pagePipes += p->textureBytes();
        if (m_pipe)
            v.main = m_pipe->textureBytes();
        return v;
    }
    static bool nvXGpuMemoryMb(int *used, int *total)
    {
#ifndef QT_NO_OPENGL
        QOpenGLContext *ctx = QOpenGLContext::currentContext();
        if (!ctx || !ctx->hasExtension("GL_NVX_gpu_memory_info"))
            return false;
        QOpenGLFunctions *f = ctx->functions();
        GLint totalKb = 0, availKb = 0;
        f->glGetIntegerv(0x9047 /* GL_GPU_MEMORY_INFO_DEDICATED_VIDMEM_NVX */, &totalKb);
        f->glGetIntegerv(0x9049 /* GL_GPU_MEMORY_INFO_CURRENT_AVAILABLE_VIDMEM_NVX */, &availKb);
        if (totalKb <= 0)
            return false;
        *used = int((qint64(totalKb) - qint64(availKb)) / 1024);
        *total = int(qint64(totalKb) / 1024);
        return true;
#else
        (void)used;
        (void)total;
        return false;
#endif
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
        //   切到条漫：页模式这一帧不走了 ⇒ 释放页模式源纹理池 + 页管线工作纹理。
        //   ★ `PHOTOSET_SCROLL_OFF`（逐像素自检）仍走页模式路径，不能释放。
        const bool pagePath = !m_webtoon || scrollRasterOff();
        if (!pagePath && m_pagePathSeen)      // 上一帧还是页模式 ⇒ 这一帧切过来了
            releasePageResources();
        m_pagePathSeen = pagePath;
        //   ★ 内存体检（2026-12-11）：每秒一行（debug）。vram≈ 是本进程纹理的估算；
        //     gpu= 是设备级 used/total（GL_NVX，桌面 NVIDIA 才有；平板/llvmpipe = n/a）。
        if (!m_memClock.isValid())
            m_memClock.start();
        if (m_memClock.elapsed() >= 1000) {
            m_memClock.restart();
            const VramUse v = vramUse();
            const qint64 frameBytes = qint64(target.width()) * qint64(target.height()) * 4;
            const qint64 total = v.src + v.ring + v.wtPipes + v.pagePool + v.pagePipes
                                 + v.tile + v.main + frameBytes;
            int gu = -1, gt = -1;
            const bool nv = nvXGpuMemoryMb(&gu, &gt);
            qCDebug(lcGpu).noquote()
                << QStringLiteral("[gpu] mem: rss=%1MB vram≈%2MB (src=%3 ring=%4 wtPipes=%5 "
                                  "pagePool=%6 pagePipes=%7 tile=%8 main=%9 frame=%10) gpu=%11")
                       .arg(memstats::processRssBytes() / (1024 * 1024))
                       .arg(total / (1024 * 1024))
                       .arg(v.src / (1024 * 1024)).arg(v.ring / (1024 * 1024))
                       .arg(v.wtPipes / (1024 * 1024)).arg(v.pagePool / (1024 * 1024))
                       .arg(v.pagePipes / (1024 * 1024)).arg(v.tile / (1024 * 1024))
                       .arg(v.main / (1024 * 1024))
                       .arg(frameBytes / (1024 * 1024))
                       .arg(nv ? QStringLiteral("%1/%2MB").arg(gu).arg(gt)
                               : QStringLiteral("n/a"));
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
                                         || self->m_lastDrawn != self->m_loggedDrawn
                                         || self->m_wtStrips > 0;
                const bool trace = lcGpu().isDebugEnabled();
                if (!trace && !interesting)
                    return;
                self->m_loggedDrawn = self->m_lastDrawn;
                QString line = QStringLiteral("[gpu] render %1us (surf=%2 drawn=%3 upload=%4 "
                                              "create=%5 refill=%6 srcpool=%7MB sync=%8)")
                                   .arg(us).arg(self->m_surf.size()).arg(self->m_lastDrawn)
                                   .arg(self->m_uploads).arg(self->m_creates).arg(self->m_refills)
                                   .arg(self->m_lastSrcMb)
                                   .arg(qEnvironmentVariableIsSet("PHOTOSET_GPU_SYNC") ? 1 : 0);
                //   条漫：这一帧的 need / 补了几条几行 / 传了几笔（设计 23 §3.4）
                if (self->m_webtoon && !scrollRasterOff())
                    line += QStringLiteral(" wt: win=%1 scroll=%2 need=[%3,%4) strips=%5 "
                                           "rows=%6 upload=%7 create=%8")
                                .arg(self->m_wtWinH)
                                .arg(self->m_wtSnap.scrollPx)
                                .arg(self->m_wtNeedA).arg(self->m_wtNeedB)
                                .arg(self->m_wtStrips).arg(self->m_wtRows)
                                .arg(self->m_wtUploads).arg(self->m_wtCreates);
                qCDebug(lcGpu).noquote() << line;
            }
        } rtLog{ this, &rtClock, rhi() };
        //   条漫走**持久环**（平移 + 只补新露出的一条）；页模式 / 对照路径走整屏重算。
        if (m_webtoon && !scrollRasterOff()) {
            renderWebtoon(cb, rt);
            return;
        }
        renderCanvas(cb, rt, m_surf, m_plans);
    }

private:
    gpuscale::Pipeline *m_pipe = nullptr;
    //   ★ 管线**按绘制顺序、对象常驻**（只增不减）—— 页模式用。
    QVector<gpuscale::Pipeline *> m_pipes;
    QVector<gpuscale::Pipeline *> m_drawPipes;   // 这一帧要画的（与 m_draw 对齐）
    QRhi *m_pipeRhi = nullptr;
    gpuscale::ScrollBlit *m_blit = nullptr;      // 滚动缓冲的末端（贴回 / 清透明）
    QVector<GpuScalerItem::Snapshot> m_surf;
    QVector<gpuscale::Plan> m_plans;
    //   这一帧要画的表面下标（`m_draw`）+ 源纹理池（见 renderCanvas 的说明）
    QVector<int> m_draw;
    QVector<int> m_wantIdx;     // 这一帧要的 surface 下标（顺序 = 上传顺序）
    QVector<SrcEntry> m_srcPool;
    QVector<TileSrc> m_tilePool;         // 分块页模式的源 tile 纹理缓存（共享源侧）
    bool m_tileRender = false;           // 这一帧是否走页模式 tile 路径
    quint64 m_frame = 0;
    QElapsedTimer m_memClock;    // 1s 内存体检（诊断）
    int m_uploads = 0;       // 这一帧传了几张的像素（诊断）
    int m_creates = 0;       // 这一帧建了几张纹理（诊断：与 upload 应分在不同帧）
    int m_refills = 0;       // 这一帧重烘了几条行带（诊断：0 = 全部命中缓存）
    qint64 m_lastSrcMb = 0;  // 池里源纹理总量 MB（诊断）
    int  m_lastDrawn = 0;      // 上一帧真正拼了几张（诊断）
    int  m_loggedDrawn = -1;   // 上次打日志时的拼图张数（只在变化时打）
    bool m_canvasWarned = false;

    //   ── 条漫（设计 23 §3）──
    gpuscale::Params m_params;           // 这一帧的算法（贴回与补边都按它）
    bool m_webtoon = false;              // 这一帧是条漫（模型给的）
    bool m_pagePathSeen = false;         // 上一帧走的是页模式路径（切条漫时释放页资源）
    app::WtSnapshot m_wtSnap;            // synchronize 取来的**唯一输入**（业务状态快照）
    WtRing m_wtRing;                     // 持久环（映射固定、S/colW/algo 作废 drawn）
    QVector<WtTex> m_wtTex;              // 纹理表：contentId → tex + 已传源行
    QVector<WtDrawn> m_wtDrawn;          // 按条目的已画文档行区间
    std::shared_ptr<const app::WtSequence> m_wtSeq;   // 上一帧的 S（判作废）
    int    m_wtColW = 0;                 // 上一帧的列宽（判作废）
    int    m_wtAlgo = -1;                // 上一帧的算法（判作废）
    QVector<gpuscale::Pipeline *> m_wtPipes;      // 条带各自的管线（对象常驻）
    QVector<gpuscale::Pipeline *> m_wtDrawPipes;  // 这一帧要画的（与 strips 对齐）
    WtPlaceholder *m_wtPlaceholder = nullptr;     // 占位图案（着色器画）
    qint64 m_wtCreateMs = 0;             // 建纹理耗时（诊断）
    int    m_wtStrips = 0;               // 本帧补了几条（诊断）
    qint64 m_wtRows = 0;                 // 本帧补了几行（诊断）
    int    m_wtUploads = 0;              // 本帧传了几笔源行（诊断）
    int    m_wtCreates = 0;              // 本帧建了几张纹理（诊断）
    int    m_wtWinH = 0;                 // 视口高（诊断）
    qint64 m_wtNeedA = 0, m_wtNeedB = 0;
};

// ── Item ─────────────────────────────────────────────────────────────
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

void GpuScalerItem::setTileRender(bool on)
{
    if (m_tileRender == on) return;
    m_tileRender = on;
    emit tileRenderChanged();
    //   计划里的纹理尺寸也随源（预览 / 全分辨率临时源）变 ⇒ 不能只 update()，
    //   否则会拿旧 Plan 在整图/tile 路径之间错配一帧。
    updatePlan();
    update();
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
    m_webtoon = src && src->webtoon();
    //   ── 条漫：取**业务状态快照**（几何事实 + 源序列 + 像素表）──────────────
    //     need / 条带 / 上传 / 绘制全部由渲染节点从这份快照派生；
    //     模型不告诉渲染"该画什么"，只回答"现在是什么"。
    if (m_webtoon) m_wt = src->webtoonSnapshot();
    else           m_wt = app::WtSnapshot();
    //   ★ 页模式（以及 `PHOTOSET_SCROLL_OFF` 的对照路径）才需要槽位清单；
    //     条漫的渲染不走它（那是"每帧整屏重算"的老路）。
    const int n = (src && (!m_webtoon || scrollRasterOff())) ? src->surfaceCount() : 0;
    for (int i = 0; i < n; ++i) {
        Snapshot s;
        s.image = src->surfaceImage(i);
        s.huge = src->surfaceHugeSource(i);
        s.srcSize = src->surfaceSrcSize(i);
        s.srcRect = src->surfaceSrcRect(i);
        s.dstRect = src->surfaceDstRect(i);
        s.scale = src->surfaceScale(i);
        s.full  = src->surfaceFullSize(i);
        s.off   = src->surfaceOff(i);
        gpuscale::Plan pl;
        if ((!s.image.isNull() || s.huge) && !s.srcRect.isEmpty() && !s.dstRect.isEmpty()
            && s.scale > 0) {
            //   ★ 几何按**源尺寸**给（模型已经算好），但采样/纹理/核宽按**纹理尺寸**算：
            //     降采样图（纹理 < 源）不能按源尺寸分配纹理（ensureSrc），也不能按源尺寸
            //     算抽头（会把核拉宽）。这里把源坐标的 srcRect / scale 换算到纹理坐标。
            const QSize geom = s.srcSize.isValid()
                                   ? s.srcSize
                                   : (s.huge ? s.huge->size() : s.image.size());
            const QSize tex  = s.huge ? s.huge->size() : s.image.size();
            const auto planForTexture = [&](const QSize &texture) {
                gpuscale::ImagePlacement im;
                im.dstRect = s.dstRect;
                im.full  = s.full;
                im.off   = s.off;
                im.srcRect = s.srcRect;
                im.scale = s.scale;
                im = gpuscale::placementForTexture(im, geom, texture);
                return gpuscale::makePlacementPlan(texture, vpPx, im, m_params);
            };
            pl = planForTexture(tex);
            if (s.huge && !s.image.isNull())
                s.previewPlan = planForTexture(s.image.size());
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
