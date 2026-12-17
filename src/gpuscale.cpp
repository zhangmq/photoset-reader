#include "gpuscale.h"
#include "logging.h"

#include <QDebug>
#include <QElapsedTimer>
#include <QFile>
#include <QtGui/rhi/qrhi.h>
#include <QtGui/rhi/qshader.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <cstdio>

namespace gpuscale {
namespace {

constexpr float kPi = 3.14159265358979323846f;

// 每个算法展开成管线要的核参数（**唯一映射**：这里错了就是画面错了）
struct KernelSpec {
    int   filterIdx;     // 与 shader 的 flt 一致：0=lanczos 1=box 2=mitchell 3=nearest
    float support;       // 核支撑（缩小按 scale 加宽）
    int   lobes;         // 只对 lanczos 有意义
    float mB, mC;        // 只对 mitchell 有意义
    bool  useAR;         // 是否做 anti-ringing 钳位
    bool  useLinearize;  // 是否过线性光（Pixel/Nearest 直通）
};

KernelSpec specFor(Algorithm a)
{
    switch (a) {
    //   像素完美（nearest）走**软件路径**（QML `cpuScale`）⇒ 这里它只作为兜底：
    //   万一被送到 GPU，也走线性化 + 单抽头（不翻、不裁），只是色彩会过一趟线性光。
    case Algorithm::Nearest:  return { 3, 0.5f, 3, 1.0f / 3.0f, 1.0f / 3.0f, false, true };
    //   兜底档（2026-12-11）：tent / 三角核，support = 1 源像素（放大 ⇒ 恰好 2 抽头 = 双线性）。
    //   仍然过线性光 —— 与其它算法同一条管线，不是硬件的 sRGB 双线性。不做 anti-ringing（全正权重）。
    case Algorithm::Bilinear: return { 4, 1.0f, 2, 1.0f / 3.0f, 1.0f / 3.0f, false, true };
    case Algorithm::Bicubic:  return { 2, 2.0f, 3, 0.0f, 0.5f, false, true };   // a=-0.5
    case Algorithm::Lanczos2: return { 0, 2.0f, 2, 1.0f / 3.0f, 1.0f / 3.0f, false, true };
    case Algorithm::Lanczos3: return { 0, 3.0f, 3, 1.0f / 3.0f, 1.0f / 3.0f, true, true };
    case Algorithm::Smooth:   break;   // 不由本模块实现（见 CpuScalerItem）；落到下面的默认
    }
    // Smooth（以及任何未来值）：几何仍要算（CpuScalerItem 用同一份 makePlan），核参数不用
    return { 0, 3.0f, 3, 1.0f / 3.0f, 1.0f / 3.0f, false, true };
}

QSize clampPositive(const QSize &s, int minW = 1, int minH = 1)
{
    return QSize(std::max(minW, s.width()), std::max(minH, s.height()));
}

QRhiTextureRenderTargetDescription rtDesc1(QRhiTexture *t)
{
    return QRhiTextureRenderTargetDescription(QRhiColorAttachment(t));
}

QRhiTextureRenderTargetDescription rtDesc3(QRhiTexture *a, QRhiTexture *b, QRhiTexture *c)
{
    QRhiTextureRenderTargetDescription d;
    d.setColorAttachments({ QRhiColorAttachment(a), QRhiColorAttachment(b), QRhiColorAttachment(c) });
    return d;
}

QShader loadShader(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        qCWarning(lcGpu).noquote()
            << QStringLiteral("[gpu] cannot open shader %1 (qsb artifacts must be in resources)")
                   .arg(path);
        return QShader();
    }
    const QShader s = QShader::fromSerialized(f.readAll());
    if (!s.isValid())
        qCWarning(lcGpu).noquote() << QStringLiteral("[gpu] shader deserialization failed: %1").arg(path);
    return s;
}

} // namespace

// ── Fit / Plan ───────────────────────────────────────────────────────

qreal zoomForFit(const QSize &src, const QSize &viewport, Fit fit)
{
    if (src.isEmpty())
        return 1.0;
    const qreal w = src.width();
    const qreal h = src.height();
    const qreal vw = std::max(1, viewport.width());
    const qreal vh = std::max(1, viewport.height());
    switch (fit) {
    case Fit::Original:
        return 1.0;
    case Fit::Window:
        // 精确的"装进视口"比例：两个方向的限制比取小者。**不借 `scaled()` 的取整盒**——
        // 那个盒子会把某一个方向的取整误差放大成一个各向异性的比例（旧实现就是 1419×950，
        // 宽高比与源差 0.05%）。这里一个 zoom 走两轴，最多差 1px，但比例是准的。
        return std::min(vw / w, vh / h);
    case Fit::FitWidth:
        return vw / w;
    case Fit::FitHeight:
        return vh / h;
    }
    return 1.0;
}

namespace {
// 窗口在完整图里的**生效偏移**：图比视口小 ⇒ 内容居中（负偏移）；否则是夹过的 pan
qreal effectiveOffset(int full, int viewport, qreal pan)
{
    if (full <= viewport)
        return -(viewport - full) / 2.0;
    return qBound(qreal(0), pan, qreal(full - viewport));
}
} // namespace

QPointF panForAnchoredZoom(const QSize &src, const QSize &viewport,
                           qreal oldZoom, qreal newZoom, qreal panX, qreal panY,
                           qreal anchorX, qreal anchorY)
{
    if (src.isEmpty() || viewport.isEmpty() || !(oldZoom > 0) || !(newZoom > 0))
        return QPointF(panX, panY);
    const auto fullFor = [&src](qreal z) {
        return QSize(qMax(1, int(std::ceil(src.width() * z))),
                     qMax(1, int(std::ceil(src.height() * z))));
    };
    const QSize oldFull = fullFor(oldZoom);
    const QSize newFull = fullFor(newZoom);

    const qreal rx = qreal(newFull.width()) / qreal(oldFull.width());
    const qreal ry = qreal(newFull.height()) / qreal(oldFull.height());
    const qreal ox = effectiveOffset(oldFull.width(), viewport.width(), panX);
    const qreal oy = effectiveOffset(oldFull.height(), viewport.height(), panY);

    // 锚点在**旧**完整图上的内容坐标 → 在**新**完整图上的位置 → 反算窗口偏移
    const qreal cx = (anchorX + ox) * rx;
    const qreal cy = (anchorY + oy) * ry;
    const qreal slackX = qMax(qreal(0), qreal(newFull.width() - viewport.width()));
    const qreal slackY = qMax(qreal(0), qreal(newFull.height() - viewport.height()));
    return QPointF(qBound(qreal(0), cx - anchorX, slackX),
                   qBound(qreal(0), cy - anchorY, slackY));
}

namespace {

//   "输出行 [i0, i1] 会用到哪几行源行"（含核支撑 + 2 行取整余量，已夹进源）。
//   ★ 这条公式只有这一份：页模式 / 窗口模式（`planCore`）都从这儿出去。
//   ★★ 行带**网格对齐**（2026-12-10）：把"要覆盖的源行区间 [a, b]"扩成"起点是 step
//     整数倍、高度也是 step 整数倍"的带。目的只有一个：**带的内容在一整档内不变**，
//     渲染侧（`Pipeline` 的 BandKey）才能直接复用上一帧的行带，而不是每帧重烘一条
//     几百 MB 的带（实测 800 px/s 下 refill 占 68% 的帧）。
//   · 起点只**向下**对齐（更早），最多多读 step−1 行；
//   · 高度按"覆盖 b"补齐 ⇒ 保证 `[a, b]` 始终在带内（不能为了对齐把可见行丢掉）；
//   · 贴源尾时整体前移（与 `planCore` 原来的规则一致）。
//   ★ 这是**唯一的**对齐实现：页模式（`sourceBandForOutput`）和窗口模式（`planCore`）共用。
void alignBandToGrid(int srcH, int step, int *bandY, int *bandH)
{
    if (srcH <= 0 || step <= 0 || *bandH <= 0)
        return;
    const int aRaw = *bandY;
    const int bRaw = *bandY + *bandH - 1;
    int a = (aRaw / step) * step;
    if (a < 0) a = 0;
    //   高度补到 step 的整数倍，且一定覆盖到 bRaw（`a ≤ aRaw` ⇒ 需要多补 aRaw−a 行）
    int quant = ((bRaw - a + 1 + step - 1) / step) * step;
    if (a + quant > srcH)
        a = std::max(0, srcH - quant);
    *bandY = a;
    *bandH = std::min(srcH - 1, a + quant - 1) - a + 1;
}

void sourceBandForOutput(const QSize &srcSize, const QSize &full, float radiusY,
                         int i0, int i1, int *bandY, int *bandH)
{
    i0 = std::max(i0, 0);
    i1 = std::min(i1, full.height() - 1);
    if (i1 < i0) {
        //   整条都在窗口外（窗口模式的相邻槽位）⇒ 留一行，全部由 shader discard
        *bandY = 0;
        *bandH = 1;
        return;
    }
    const double scale = double(srcSize.height()) / double(std::max(1, full.height()));
    const double rad = double(radiusY);
    const double c0 = (i0 + 0.5) * scale - 0.5;
    const double c1 = (i1 + 0.5) * scale - 0.5;
    int a = int(std::floor(c0 - rad)) - 2;      // -2 = 核边界 + 取整余量
    int b = int(std::ceil(c1 + rad)) + 2;
    a = std::clamp(a, 0, srcSize.height() - 1);
    b = std::clamp(b, a, srcSize.height() - 1);
    *bandY = a;
    *bandH = b - a + 1;
    //   档高跟窗口模式同一公式（可见源行的 1/4，128 取整，夹 [128,4096]）
    int step = ((*bandH) / 4 + 127) / 128 * 128;
    step = std::clamp(step, 128, 4096);
    alignBandToGrid(srcSize.height(), step, bandY, bandH);
}

// 几何（full / dst / off）+ 算法 → 完整计划。
//   ★ **核参数只有这一份**（fscale / radius / filterIdx / AR / linearize）：页模式与
//     窗口模式两个入口都从这里出去，避免"两份 makePlan 慢慢分叉"。
//   `off` 可以是负数（窗口模式），语义见 gpuscale.h 的 makeWindowPlan。
//   `bandY/bandH` = 调用方**语义上**要的源行带（0/≤0 ⇒ 由 offY+dst 推）。
//   核支撑余量与夹取在这里统一加 —— 只有这一处，别在别处再算一遍。
Plan planCore(const QSize &src, const QSize &full, const QSize &dst, int offX, int offY,
              int bandY, int bandH, const Params &p, int bandRefH = 0)
{
    Plan pl;
    pl.params = p;
    pl.src = src;
    pl.full = clampPositive(full);
    pl.dst = clampPositive(dst);
    pl.offX = offX;
    pl.offY = offY;
    pl.bandRefH = bandRefH;

    // 核宽：fscale = max(1, scale)（放大时不夹会把核拉宽 —— 12 号调研的坑）
    //   缩放比一律由**完整输出尺寸** full 决定，off 不许改变采样
    pl.fscaleX = std::max(1.0f, float(src.width()) / float(pl.full.width()));
    pl.fscaleY = std::max(1.0f, float(src.height()) / float(pl.full.height()));

    // 算法 → 核参数（唯一映射）。**用户只有这一个旋钮**，没有第二级参数。
    const KernelSpec ks = specFor(p.algorithm);
    pl.filterIdx = ks.filterIdx;
    pl.lobes = ks.lobes;
    pl.mB = ks.mB;
    pl.mC = ks.mC;
    pl.useAR = ks.useAR;
    pl.antiring = ks.useAR ? 1.0f : 0.0f;      // 只有开 AR 的算法才有意义；强度固定
    pl.useLinearize = ks.useLinearize;

    if (p.algorithm == Algorithm::Nearest) {
        // 像素完美通路：不做线性化、不来回转色彩空间，单抽头取最近像素
        pl.fscaleX = pl.fscaleY = 1.0f;
        pl.radiusX = pl.radiusY = 0.5f;
    } else {
        pl.radiusX = ks.support * pl.fscaleX;
        pl.radiusY = ks.support * pl.fscaleY;
    }

    // ── 源行带：只把"会真正落到 dst 里的输出行"对应的源行纳入本次渲染 ──
    //   （调用方没给（bandH<=0）就自己按可见输出区间推 —— 页模式走这条）
    //   ★ 2026-12-09（用户："落到屏幕上的像素最多只有屏幕像素所对应的显存"）：
    //     中间纹理按整幅源高分配是**错的** —— 一条 12000 行高的条漫切片，屏幕上只露
    //     2160 行，另外 9840 行的中间结果没人看。这里把范围压到"可见 + 核支撑 + 2 行余量"。
    //   · 窗口模式下窗口外的那一段不需要（i0/i1 夹在 full 之内）；
    //   · 页模式放大到 8× 时同样受益（full 可能几万像素高，可见只有一屏）。
    {
        const int i0 = std::max(offY, 0);
        const int i1 = std::min(offY + pl.dst.height(), pl.full.height()) - 1;
        if (bandH > 0) {
            //   调用方给了语义上的源矩形（Tile）：加核支撑余量后夹进源
            const double rad = double(pl.radiusY);
            int a = bandY - int(std::ceil(rad)) - 2;
            int b = bandY + bandH - 1 + int(std::ceil(rad)) + 2;
            a = std::clamp(a, 0, src.height() - 1);
            b = std::clamp(b, a, src.height() - 1);
            //   ★ 带高**向上取整到 128 行**：中间纹理按带高精确分配（见 ensureTargets），
            //     量化一下就不会每帧重建 —— 滚动时只有带起点在动，带高只跨 128 行才变。
            //   ★★ 带高要**稳定**（2026-12-10 日志：带高在相邻两档之间来回跳 ⇒
            //     纹理每帧重建、高速滚动时抖）。两条规则把抖动源都堵掉：
            //     ① 可见范围已经接近整幅（`want >= srcH − 64`）⇒ 直接用整幅：
            //        省得在"整幅 / 量化档"之间翻来翻去（实测 5137 ↔ 4992 每帧翻）；
            //     ② 其余情况：档高 = 向上量化到 128；**贴到源尾时把起点往前挪**，
            //        让高度精确等于档高（高度由档高决定，不随滚动位置变）。
            const int want = b - a + 1;
            const int srcH = src.height();
            if (want >= srcH - 64) {
                a = 0;
                b = srcH - 1;
            } else {
                //   ★★ 档高（step）只由**几何**决定，与滚动速度无关：
                //     一屏在源图里占多少行（`dstH × 源高/整幅高`）的四分之一，向上取整到 128。
                //     为什么与速度无关：手动拖动没有"速度"这个量，档高必须对两种输入都一样；
                //     跨一档只与**滚过的距离**有关（每 1/4 屏源行一次），与经过多少时间无关。
                //     为什么取 1/4：档越大，图只有一条边在屏上时多读的行越多（显存）；
                //     档越小，进出各屏时跨档越频繁（重建）。1/4 屏 ⇒ 极限多读 1/4 屏源行，
                //     而一张图整个进出只跨 4–8 档。
                //   档高按"一屏等效高"算：整屏路径就是目标高（= 视口）；
                //   滚动缓冲的条带沿用条目基准计划的 `bandRefH`（= 视口高），
                //   否则会拿环高（2 屏）当基准，档高翻倍、中间纹理跟着变胖。
                const int refH = pl.bandRefH > 0 ? pl.bandRefH : pl.dst.height();
                const int quantum = sourceBandQuantum(src, pl.full, refH);
                //   ★★ 起点也对齐到档（2026-12-10）：只量化高度不够 —— 可见段顶部每帧
                //     还在 ±1 行地动，起点跟着动 ⇒ 带内容每帧变、行带缓存永远命中不了。
                int na = a, nh = b - a + 1;
                alignBandToGrid(srcH, quantum, &na, &nh);
                a = na;
                b = na + nh - 1;
            }
            pl.srcBandY = a;
            pl.srcBandH = b - a + 1;
        } else if (i1 < i0) {
            //   整条都在窗口外（窗口模式的相邻槽位）⇒ 留一行，全部由 shader discard
            pl.srcBandY = 0;
            pl.srcBandH = 1;
        } else {
            sourceBandForOutput(src, pl.full, pl.radiusY, i0, i1, &pl.srcBandY, &pl.srcBandH);
        }
    }
    return pl;
}

//   缩放后的**整幅**尺寸：一律 **ceil**（用户 2026-12-09）。
//   理由：布局侧把每条的高度也是"逐条算完取 ceil 再累加"⇒ 框高 == 这里的 full 高，
//   两者同一个口径，拼图才是 1:1（round/floor 会让某条的框比 full 少 1px ⇒ 内容被邻居盖掉一行）。
QSize fullFor(const QSize &src, qreal zoom)
{
    if (!(zoom > 0))
        zoom = 1.0;
    return QSize(qMax(1, int(std::ceil(src.width() * zoom))),
                 qMax(1, int(std::ceil(src.height() * zoom))));
}

QSize viewportAtLeast1(const QSize &viewport)
{
    return QSize(std::max(1, viewport.width()), std::max(1, viewport.height()));
}

} // namespace

//   行带档高：一屏在源图里占多少行（`ceil(refH × srcH/fullH)`）的四分之一，
//   向上取整到 128，夹 [128, 4096]。**唯一实现**：`planCore` 与滚动缓冲的补边都调这里。
int sourceBandQuantum(const QSize &src, const QSize &full, int viewportH)
{
    const double fsY = double(src.height()) / double(std::max(1, full.height()));
    int q = int((std::ceil(double(std::max(1, viewportH)) * fsY) / 4 + 127) / 128) * 128;
    return std::clamp(q, 128, 4096);
}

Plan makePlan(const QSize &src, const QSize &viewport, qreal zoom,
              qreal panX, qreal panY, const Params &p)
{
    Plan pl;
    pl.params = p;
    pl.src = src;
    if (src.isEmpty())
        return pl;

    const QSize vs = viewportAtLeast1(viewport);
    pl.full = clampPositive(fullFor(src, zoom));
    pl.srcPerDstX = pl.srcPerDstY = (zoom > 0) ? float(1.0 / zoom) : 1.0f;

    // 可见窗口：图像比视口小 → 全幅；否则 = 视口大小，起点由 pan 决定（夹在合法范围内）
    const int dw = std::min(pl.full.width(), vs.width());
    const int dh = std::min(pl.full.height(), vs.height());
    pl.dst = QSize(dw, dh);
    pl.offX = (pl.full.width()  <= vs.width())  ? 0
              : qBound(0, qRound(panX), pl.full.width() - dw);
    pl.offY = (pl.full.height() <= vs.height()) ? 0
              : qBound(0, qRound(panY), pl.full.height() - dh);
    Plan out = planCore(src, pl.full, pl.dst, pl.offX, pl.offY, 0, 0, p);
    out.dstRect = QRect(0, 0, out.dst.width(), out.dst.height());   // 整块
    return out;
}

// ── 一次渲染 = 「源矩形 → 目标矩形」（用户 2026-12-09 的算法）──────────────
//   用户给的口径：webtoon 的缩放**基于屏幕宽度**（默认满宽 = 1）；原图 7000、屏宽（物理）
//   3840、倍率 0.5 ⇒ `scale = 3840 × 0.5 / 7000`（物理像素/源像素）。
//   模型据此算出每张图的 (scale, srcRect, dstRect)，渲染侧只做"源矩形 → 目标矩形"。
Plan makePlacementPlan(const QSize &srcSize, const QSize &targetSize, const ImagePlacement &im,
                   const Params &p)
{
    const QSize target = viewportAtLeast1(targetSize);
    if (srcSize.isEmpty() || !im.valid()) {
        //   没有源图 / 没有可见矩形：颜色缓冲尺寸照旧定成目标尺寸（不重建），
        //   但**必须真跑一趟**（哪怕全丢弃）—— 否则颜色缓冲里留着上一帧的像素（残影）。
        //   ⇒ full 给 1×1、目标矩形行范围给空 ⇒ 末端 V 趟每个像素都 discard，
        //     只留下清屏色（全透明）。
        if (srcSize.isEmpty()) {
            Plan pl;
            pl.params = p;
            pl.dst = target;
            return pl;
        }
        //   full 用 1:1（= srcSize）而不是 1×1：1×1 会让 scale=源高 ⇒ 核半径几千像素
        //   ⇒ 行带被撑成整幅（白白分配）。1:1 时核半径只有 3，带只有几行。
        Plan out = planCore(srcSize, srcSize, target, 0, 0, 0, 1, p);
        return out;
    }
    //   ★ 几何全部由模型给死（用户 2026-12-09 的稳定解）：
    //     `full` = 这一条的框（框高 = 两条顶边相减，**不是** 源×缩放 再取整），
    //     `off`  = 整幅 (0,0) 在画布里的位置（整数）。
    //     这里再做一次 ceil/round 会把布局的取整重复一遍 ⇒ n 条累积 n 像素错位。
    Plan out = planCore(srcSize, im.full, target, im.off.x(), im.off.y(),
                        im.srcRect.top(), im.srcRect.height(), p);
    out.dstRect = im.dstRect;        // 画在目标的这一块（四边形铺这一块）
    out.srcPerDstX = out.srcPerDstY = (im.scale > 0) ? float(1.0 / im.scale) : 1.0f;
    return out;
}

Plan makeTilePlan(const Plan &whole, const QSize &tileSrc, const QSize &ownedOut,
                  const QSize &visSize, const QPoint &visLocal,
                  const QPoint &outOrigin, const QPoint &texOrigin,
                  const QRect &targetRect)
{
    Plan pl;
    if (!whole.valid() || tileSrc.isEmpty() || ownedOut.isEmpty()
        || visSize.isEmpty() || targetRect.isEmpty()) {
        return pl;
    }
    //   采样比例必须沿用整图那一趟的"中心公式"：
    //     · AR 路径（Lanczos3 等）的 H/V 趟历史上用 src/full；
    //     · 非 AR 路径用 Plan::srcPerDst（模型给的精确 1/scale）。
    //   两套在整图里本来就可能差 1 ulp；tile 必须复制它真正对应的那一套。
    const float cx = whole.useAR ? float(whole.src.width()) / float(qMax(1, whole.full.width()))
                                 : whole.srcPerDstX;
    const float cy = whole.useAR ? float(whole.src.height()) / float(qMax(1, whole.full.height()))
                                 : whole.srcPerDstY;

    pl.params = whole.params;
    pl.src = tileSrc;
    pl.full = ownedOut;
    pl.dst = visSize;
    pl.dstRect = QRect(QPoint(0, 0), visSize);
    pl.offX = visLocal.x();
    pl.offY = visLocal.y();
    pl.srcPerDstX = cx ? cx : 1.0f;
    pl.srcPerDstY = cy ? cy : 1.0f;
    pl.srcBandY = 0;
    pl.srcBandH = tileSrc.height();
    pl.bandRefH = 0;
    pl.filterIdx = whole.filterIdx;
    pl.lobes = whole.lobes;
    pl.mB = whole.mB;
    pl.mC = whole.mC;
    pl.antiring = whole.antiring;
    pl.fscaleX = whole.fscaleX;
    pl.fscaleY = whole.fscaleY;
    pl.radiusX = whole.radiusX;
    pl.radiusY = whole.radiusY;
    pl.useAR = whole.useAR;
    pl.useLinearize = whole.useLinearize;
    pl.tile = true;
    pl.tileBaseSrc = whole.src;
    pl.tileBaseFull = whole.full;
    pl.tileOutOrigin = outOrigin;
    pl.tileTexOrigin = texOrigin;
    pl.srcShiftX = float(outOrigin.x()) * pl.srcPerDstX - float(texOrigin.x());
    pl.srcShiftY = float(outOrigin.y()) * pl.srcPerDstY - float(texOrigin.y());
    pl.targetRect = targetRect;
    return pl;
}

QVector<TileSpec> makeTilePlans(const Plan &whole, const QSize &targetSize,
                                int maxTextureSize)
{
    QVector<TileSpec> out;
    if (!whole.valid() || targetSize.isEmpty() || maxTextureSize <= 0) return out;
    const QRect targetFull(QPoint(0, 0), targetSize);
    const QRect visT = whole.dstRect.intersected(targetFull);
    if (visT.isEmpty()) return out;
    //   J = target + off（off 是图像原点相对目标原点；图像顶左在目标里的位置 = -off）
    const QRect jvis = visT.translated(whole.offX, whole.offY)
                            .intersected(QRect(QPoint(0, 0), whole.full));
    if (jvis.isEmpty()) return out;

    auto stepFor = [&](bool horizontal) -> int {
        const int dimSrc = horizontal ? whole.src.width() : whole.src.height();
        const int dimFull = horizontal ? whole.full.width() : whole.full.height();
        if (dimSrc <= 0 || dimFull <= 0) return 0;
        const double ratio = double(dimSrc) / double(dimFull);
        const double rad = horizontal ? whole.radiusX : whole.radiusY;
        const int halo = int(std::ceil(rad)) + 3;
        const int texCap = qMin(maxTextureSize, 1024);
        const int core = texCap - 2 * halo - 16;
        if (core < 8) return 0;
        const int step = int(std::floor(double(core) / qMax(1e-9, ratio)));
        return qBound(1, qMin(step, 1024), 1024);
    };
    const int stepX = stepFor(true);
    const int stepY = stepFor(false);
    if (stepX <= 0 || stepY <= 0) return out;

    auto srcRange = [&](bool horizontal, int j0, int j1) -> QPair<int, int> {
        const int dimSrc = horizontal ? whole.src.width() : whole.src.height();
        const int dimFull = horizontal ? whole.full.width() : whole.full.height();
        const double ratio = double(dimSrc) / double(qMax(1, dimFull));
        const double rad = horizontal ? whole.radiusX : whole.radiusY;
        const double cmin = (double(j0) + 0.5) * ratio - 0.5;
        const double cmax = (double(j1) - 0.5) * ratio - 0.5;
        int lo = 0, hi = 0;
        if (!whole.useLinearize) {
            lo = int(std::floor(cmin + 0.5));
            hi = int(std::floor(cmax + 0.5));
        } else {
            lo = int(std::floor(cmin - rad + 0.5));
            hi = int(std::ceil(cmax + rad - 0.5));
        }
        lo = qBound(0, lo - 1, dimSrc - 1);
        hi = qBound(0, hi + 1, dimSrc - 1);
        if (hi < lo) hi = lo;
        return { lo, hi };
    };

    const int tx0 = jvis.left() / stepX;
    const int tx1 = jvis.right() / stepX;
    const int ty0 = jvis.top() / stepY;
    const int ty1 = jvis.bottom() / stepY;
    for (int ty = ty0; ty <= ty1; ++ty) {
        for (int tx = tx0; tx <= tx1; ++tx) {
            const QRect jt(tx * stepX, ty * stepY, stepX, stepY);
            const QRect owned = jt.intersected(QRect(QPoint(0, 0), whole.full));
            const QRect jr = owned.intersected(jvis);
            if (jr.isEmpty()) continue;
            const auto rx = srcRange(true, jr.left(), jr.right() + 1);
            const auto ry = srcRange(false, jr.top(), jr.bottom() + 1);
            const QRect K(rx.first, ry.first,
                          rx.second - rx.first + 1, ry.second - ry.first + 1);
            if (K.isEmpty() || K.width() > maxTextureSize || K.height() > maxTextureSize)
                continue;
            const QRect tr(jr.x() - whole.offX, jr.y() - whole.offY,
                           jr.width(), jr.height());
            if (tr.isEmpty()) continue;
            TileSpec ts;
            ts.srcRect = K;
            ts.plan = makeTilePlan(
                whole, K.size(), owned.size(), jr.size(),
                QPoint(jr.x() - jt.x(), jr.y() - jt.y()),
                jt.topLeft(), K.topLeft(), tr);
            if (!ts.plan.valid()) continue;
            ts.plan.targetH = targetSize.height();
            out << ts;
        }
    }
    return out;
}

QVector<WtStripGeom> makeWtStripPlans(const Plan &base, const QSize &targetSize,
                                      qint64 itemDocTop, qint64 docA, qint64 docB,
                                      int maxSourceRows, int maxTextureSize)
{
    QVector<WtStripGeom> out;
    if (base.src.isEmpty() || base.full.isEmpty() || targetSize.isEmpty()
        || maxSourceRows <= 0 || maxTextureSize <= 0
        || base.src.width() > maxTextureSize)
        return out;
    const int rows = targetSize.height();
    qint64 j0 = docA - itemDocTop;
    qint64 j1 = docB - itemDocTop;
    if (j0 < 0) j0 = 0;
    if (j1 > base.full.height()) j1 = base.full.height();
    if (j1 <= j0) return out;

    //   全部核参数/AR 开关来自整条目的同一条公式；这里不另设一套。
    Plan proto = planCore(base.src, base.full, targetSize, base.offX, 0, 0, 0,
                          base.params, base.bandRefH);
    const bool useAR = proto.useAR;
    const double csx = useAR ? double(base.src.width()) / double(qMax(1, base.full.width()))
                             : (base.srcPerDstX > 0 ? double(base.srcPerDstX)
                                                    : double(base.src.width()) / double(qMax(1, base.full.width())));
    const double csy = useAR ? double(base.src.height()) / double(qMax(1, base.full.height()))
                             : (base.srcPerDstY > 0 ? double(base.srcPerDstY)
                                                    : double(base.src.height()) / double(qMax(1, base.full.height())));
    const double baseY = double(base.src.height()) / double(qMax(1, base.full.height()));
    const int maxRows = qMin(maxSourceRows, maxTextureSize);
    const double rad = double(proto.radiusY);
    //   源条带按"中心落在哪一块 core"归属；core 留出核支撑 + 余量，保证
    //   实际抽头范围（按整图 src/full 公式）也装得进一条源纹理。
    const double factor = qMin(1.0, csy / qMax(1e-9, baseY));
    const int core = int(std::floor((double(maxRows) - 2.0 * std::ceil(rad) - 16.0) * factor));
    if (core < 1) return out;
    const int nearest = !proto.useLinearize;

    auto centerY = [&](qint64 j) { return (double(j) + 0.5) * csy - 0.5; };
    auto firstJ = [&](double t) -> qint64 {
        //   center(j) >= t 的最小整数 j
        return qint64(std::ceil((t + 0.5) / csy - 0.5 - 1e-9));
    };
    auto sourceRangeFor = [&](qint64 a, qint64 b) -> QPair<int, int> {
        //   与 tapBoundsBytes 同一中心/半径公式；[a,b) 是整图输出行
        const double ca = (double(a) + 0.5) * baseY - 0.5;
        const double cb = (double(b - 1) + 0.5) * baseY - 0.5;
        int lo = 0, hi = 0;
        if (nearest) {
            lo = int(std::floor(ca + 0.5));
            hi = int(std::floor(cb + 0.5));
        } else {
            lo = int(std::floor(ca - rad + 0.5));
            hi = int(std::ceil(cb + rad - 0.5));
        }
        lo = qBound(0, lo - 1, base.src.height() - 1);
        hi = qBound(0, hi + 1, base.src.height() - 1);
        if (hi < lo) hi = lo;
        return { lo, hi };
    };

    const qint64 k0 = qint64(std::floor(centerY(j0) / double(core)));
    const qint64 k1 = qint64(std::floor(centerY(j1 - 1) / double(core)));
    for (qint64 k = k0; k <= k1; ++k) {
        const qint64 ownA = firstJ(double(k) * core);
        const qint64 ownB = firstJ(double(k + 1) * core);
        const qint64 ka = qMax(j0, ownA);
        const qint64 kb = qMin(j1, ownB);
        if (kb <= ka) continue;
        //   源纹理固定按"这一块整个归属区间"算（不是按当前可见子段），
        //   所以滚动时同一个 k 的源条带键/内容稳定。
        const qint64 fullA = qMax<qint64>(0, ownA);
        const qint64 fullB = qMin<qint64>(base.full.height(), ownB);
        if (fullB <= fullA) continue;
        const auto sy = sourceRangeFor(fullA, fullB);
        const QRect K(0, sy.first, base.src.width(), sy.second - sy.first + 1);
        if (K.height() > maxRows || K.isEmpty()) continue;

        for (qint64 a = ka; a < kb; ) {
            const qint64 docStart = itemDocTop + a;
            int slot = int(docStart % rows);
            if (slot < 0) slot += rows;
            const int len = int(qMin<qint64>(kb - a, rows - slot));
            Plan pl = planCore(base.src, base.full, targetSize, base.offX,
                               int(a) - slot, 0, 0, base.params, base.bandRefH);
            pl.src = K.size();
            pl.srcPerDstX = float(csx);
            pl.srcPerDstY = float(csy);
            pl.srcBandY = 0;
            pl.srcBandH = K.height();
            pl.dstRect = QRect(-base.offX, slot, base.full.width(), len);
            pl.tileBaseSrc = base.src;
            pl.tileBaseFull = base.full;
            pl.tileOutOrigin = QPoint(0, 0);
            pl.tileTexOrigin = K.topLeft();
            pl.srcShiftX = -float(K.x());
            pl.srcShiftY = -float(K.y());
            pl.crop = true;
            pl.targetH = rows;
            if (!pl.valid()) { a += len; continue; }
            WtStripGeom g;
            g.plan = pl;
            g.srcRect = K;
            g.docA = docStart;
            g.docB = docStart + len;
            g.slotA = slot;
            out << g;
            a += len;
        }
    }
    return out;
}

ImagePlacement placementForTexture(const ImagePlacement &sourcePlacement,
                                   const QSize &sourceSize, const QSize &textureSize)
{
    ImagePlacement out = sourcePlacement;
    if (sourceSize.isEmpty() || textureSize.isEmpty() || sourceSize == textureSize)
        return out;
    const qreal rx = qreal(textureSize.width()) / qreal(sourceSize.width());
    const qreal ry = qreal(textureSize.height()) / qreal(sourceSize.height());
    out.srcRect = QRect(qRound(sourcePlacement.srcRect.x() * rx),
                        qRound(sourcePlacement.srcRect.y() * ry),
                        qMax(1, qRound(sourcePlacement.srcRect.width() * rx)),
                        qMax(1, qRound(sourcePlacement.srcRect.height() * ry)))
                      .intersected(QRect(QPoint(0, 0), textureSize));
    //   源→设备 → 纹理→设备：除以"纹理/源"，不是乘。
    out.scale = sourcePlacement.scale * qreal(sourceSize.width()) / qreal(textureSize.width());
    return out;
}

// ── 条带计划（滚动缓冲的补边，见 gpuscale.h）────────────────────────────
void sourceRowsForOutput(const QSize &src, const QSize &full, int j0, int j1,
                         int *bandY, int *bandH)
{
    if (src.isEmpty() || full.isEmpty()) {
        *bandY = 0;
        *bandH = 1;
        return;
    }
    //   与 shader / `planCore` 同一个中心公式（这里只用 `full` 求比例；精确比例走 srcPerDst）
    const double scale = double(src.height()) / double(std::max(1, full.height()));
    int a = int(std::floor((j0 + 0.5) * scale - 0.5)) - 2;
    int b = int(std::ceil((j1 + 0.5) * scale - 0.5)) + 2;
    a = std::clamp(a, 0, src.height() - 1);
    b = std::clamp(b, a, src.height() - 1);
    *bandY = a;
    *bandH = b - a + 1;
}

// ── 条漫：条目的基准计划 / 条带计划 / 缓冲几何（见 gpuscale.h）──────────────
Plan makeItemPlan(const QSize &src, const QSize &full, int colX, float srcPerDst,
                  int bandRefH, const Params &p)
{
    Plan pl;
    pl.params = p;
    pl.src = src;
    pl.full = full;
    pl.offX = -colX;                  // 水平趟的目标列口径：目标列 0 = 条目列 -offX
    pl.srcPerDstX = pl.srcPerDstY = srcPerDst;
    pl.bandRefH = bandRefH;
    return pl;
}

Plan makeStripPlan(const Plan &base, const QSize &targetSize, qint64 itemDocTop,
                   qint64 docA, qint64 docB, int slotA)
{
    if (base.src.isEmpty() || base.full.isEmpty() || targetSize.isEmpty() || docB <= docA)
        return Plan();
    const qint64 j0 = docA - itemDocTop;      // 这一条自己的**输出行**（整幅坐标）
    const qint64 j1 = docB - itemDocTop;
    const int len = int(docB - docA);
    const int rows = targetSize.height();
    //   自相矛盾的输入不画（宁可空一行，也不画错位）：
    //   输出行越出整幅 / 条带跨环尾 / 长度为 0
    if (j0 < 0 || j1 > base.full.height() || j0 > 0x7fffffff || j0 < -0x7fffffff)
        return Plan();
    if (len <= 0 || len > rows || slotA < 0 || slotA + len > rows)
        return Plan();
    int bandY = 0, bandH = 0;
    sourceRowsForOutput(base.src, base.full, int(j0), int(j1) - 1, &bandY, &bandH);
    //   offY = "这条带第 0 行（整幅坐标）− 它在环里的行"：V 趟的 `j = 环行 + offY`
    Plan pl = planCore(base.src, base.full, targetSize, base.offX, int(j0) - slotA,
                       bandY, bandH, base.params, base.bandRefH);
    if (pl.dst.isEmpty())
        return Plan();
    //   ★ 目标矩形 = 环里的那一条（**逻辑行，从上往下**）：四边形铺它，矩形外不被光栅化。
    pl.dstRect = QRect(-base.offX, slotA, base.full.width(), len);
    //   ★ 精确比例必须沿用（模型给的 1/scale），不许用 src/full 反推：
    //     full 是 ceil 过的框，反推出来差 0.1% ⇒ 整幅几千行时两端会错 3–4 行。
    pl.srcPerDstX = base.srcPerDstX;
    pl.srcPerDstY = base.srcPerDstY;
    return pl;
}

DocRange webtoonNeed(qint64 scrollPx, int winH)
{
    const qint64 h = (winH > 0) ? winH : 1;
    DocRange r;
    r.a = qMax<qint64>(0, scrollPx - h / 2);         // 上 0.5 屏（文档顶边之外没有行）
    r.b = scrollPx + h + h / 2;                       // 视口 + 下 0.5 屏
    return r;
}

bool Plan::operator==(const Plan &o) const
{
    return src == o.src && full == o.full && dst == o.dst && offX == o.offX && offY == o.offY
           && filterIdx == o.filterIdx && lobes == o.lobes && mB == o.mB && mC == o.mC
           && antiring == o.antiring && fscaleX == o.fscaleX && fscaleY == o.fscaleY
           && radiusX == o.radiusX && radiusY == o.radiusY && useAR == o.useAR
           && useLinearize == o.useLinearize && tile == o.tile && crop == o.crop
           && tileBaseSrc == o.tileBaseSrc && tileBaseFull == o.tileBaseFull
           && tileOutOrigin == o.tileOutOrigin && tileTexOrigin == o.tileTexOrigin
           && srcShiftX == o.srcShiftX && srcShiftY == o.srcShiftY
           && dstRect == o.dstRect && targetRect == o.targetRect
           && targetH == o.targetH;
}

QByteArray tapBoundsBytes(int srcN, int fullN, int startOut, int count,
                          const Params &p, bool nearest)
{
    QByteArray out;
    if (srcN <= 0 || fullN <= 0 || count <= 0)
        return out;
    out.resize(count * 4 * int(sizeof(float)));
    float *f = reinterpret_cast<float *>(out.data());

    // ★ 重采样边界规则（**double** 精度）
    const double scale = double(srcN) / double(fullN);
    const double fscale = std::max(1.0, scale);
    // 支撑与 makePlan 同源（specFor）——这里只要"能不能到边界"，不需要别的参数
    const double support = double(specFor(p.algorithm).support);
    const double radius = support * fscale;

    for (int j = 0; j < count; ++j) {
        const int i = startOut + j;                 // 完整输出里的绝对索引
        const double center = (i + 0.5) * scale - 0.5;
        int lo = 0, hi = 0;
        if (nearest) {
            lo = hi = int(std::floor(center + 0.5));
        } else {
            lo = int(std::floor(center - radius + 0.5));
            hi = int(std::ceil(center + radius - 0.5));
        }
        lo = std::max(lo, 0);
        hi = std::min(hi, srcN - 1);
        if (hi < lo)
            hi = lo;
        f[j * 4 + 0] = float(lo);
        f[j * 4 + 1] = float(hi);
        f[j * 4 + 2] = 0.0f;
        f[j * 4 + 3] = 0.0f;
    }
    return out;
}

//   分块：抽头边界仍按**整图**的 src/full 与整图输出坐标算（与未分块时逐位相同），
//   再把源索引平移到 tile 纹理内。调用时 `startOut` 是整图输出里的全局坐标。
static QByteArray tileBoundsBytes(const Plan &plan, bool horizontal)
{
    const int srcN = horizontal ? plan.tileBaseSrc.width() : plan.tileBaseSrc.height();
    const int fullN = horizontal ? plan.tileBaseFull.width() : plan.tileBaseFull.height();
    const int start = (horizontal ? plan.tileOutOrigin.x() : plan.tileOutOrigin.y())
                      + (horizontal ? plan.offX : plan.offY);
    const int count = horizontal ? plan.dst.width() : plan.dst.height();
    QByteArray out = tapBoundsBytes(srcN, fullN, start, count, plan.params,
                                    !plan.useLinearize);
    if (out.isEmpty()) return out;
    const int texOrigin = horizontal ? plan.tileTexOrigin.x() : plan.tileTexOrigin.y();
    const int texN = horizontal ? plan.src.width() : plan.src.height();
    float *f = reinterpret_cast<float *>(out.data());
    for (int j = 0; j < count; ++j) {
        const int lo = qBound(0, int(f[j * 4 + 0] + 0.5f) - texOrigin, qMax(0, texN - 1));
        const int hi = qBound(0, int(f[j * 4 + 1] + 0.5f) - texOrigin, qMax(0, texN - 1));
        f[j * 4 + 0] = float(lo);
        f[j * 4 + 1] = float(qMax(lo, hi));
    }
    return out;
}

// ── Pipeline ─────────────────────────────────────────────────────────

void PassUniforms::pack(float out[24]) const
{
    // 与 shader 的 std140 块一致：6 × vec4（p0..p5）
    const float v[24] = { filter, axis, outN, inN,
                          fscale, radius, encode, lobes,
                          mB, mC, antiring, outOffset,
                          flipY, axisSize, ratio, targetFlags,
                          rowOff, rowSpan, texN, srcShift,
                          rectX0, rectY0, rectX1, rectY1 };
    std::memcpy(out, v, sizeof(v));
}

PassUniforms passUniformsFor(const Plan &plan, int pass, bool flipY, int linTexH, int hTexH,
                             int linTexW, int hTexW)
{
    PassUniforms u;
    u.filter = float(plan.filterIdx);
    u.lobes = float(plan.lobes);
    u.mB = plan.mB;
    u.mC = plan.mC;
    u.flipY = flipY ? 1.0f : 0.0f;
    if (pass == 0) {              // 线性化趟：读整幅源、写**行带**
        //   `uv.y = (srcBandY + vUv.y * bandH) / srcH` —— 第 r 行 = 源第 bandY+r 行
        u.rowOff = float(plan.srcBandY);
        u.rowSpan = float(plan.srcBandH);
        u.texN = float(plan.src.height());
    } else if (pass == 1) {       // 水平趟：沿轴 = 宽；纹理行 = 行带行
        u.axis = 0.0f;
        u.outN = float(plan.full.width());
        u.inN = float(plan.src.width());
        u.fscale = plan.fscaleX;
        u.radius = plan.radiusX;
        u.axisSize = float(plan.dst.width());
        u.ratio = plan.srcPerDstX ? plan.srcPerDstX : float(plan.src.width()) / float(plan.full.width());
        u.encode = 0.0f;
        u.antiring = plan.antiring;
        u.outOffset = float(plan.offX);
        //   p3.w 位：bit0=tile，bit1=crop，高位=2×目标原点行。见 shader 注释。
        u.targetFlags = (plan.tile ? 1.0f : 0.0f) + (plan.crop ? 2.0f : 0.0f);
        u.srcShift = (plan.tile || plan.crop) ? plan.srcShiftX : 0.0f;
        //   线性化纹理**只装行带** ⇒ 第 r 行就是带的第 r 行；像素完美通路直接采样源纹理。
        //   ★ 归一化一律按**纹理实际分配的高度**，
        //     按行带高度归一化会把画面**纵向拉伸**（2026-12-09 "缩放不对"的根因）。
        //   ★ GPU 这条路**永远**先线性化（nearest 已挪到软件路径，见 QML 的 `cpuScale`），
        //     所以这里只读线性化纹理：带写在纹理开头，第 r 行就是带的第 r 行。
        u.rowOff = 0.0f;
        u.rowSpan = float(plan.srcBandH);
        u.texN = float(linTexH);
    } else if (pass == 2) {       // 垂直趟：沿轴 = 高，回编码 + anti-ringing 钳位
        //   输入是**行带**纹理：绝对源行 k → 带内行 (k - bandY)，按**纹理高**归一化
        u.rowOff = float(plan.srcBandY);
        u.rowSpan = float(plan.srcBandH);
        u.texN = float(hTexH > 0 ? hTexH : std::max(1, plan.srcBandH));
        //   目标矩形（归一化）——四边形就铺这一块
        if (!plan.dstRect.isEmpty() && plan.dst.width() > 0 && plan.dst.height() > 0) {
            u.rectX0 = float(plan.dstRect.left()) / float(plan.dst.width());
            u.rectY0 = float(plan.dstRect.top()) / float(plan.dst.height());
            u.rectX1 = float(plan.dstRect.right() + 1) / float(plan.dst.width());
            u.rectY1 = float(plan.dstRect.bottom() + 1) / float(plan.dst.height());
        }
        u.axis = 1.0f;
        u.axisSize = float(plan.dst.height());
        u.ratio = plan.srcPerDstY ? plan.srcPerDstY : float(plan.src.height()) / float(plan.full.height());
        u.outN = float(plan.full.height());
        u.inN = float(plan.src.height());
        u.fscale = plan.fscaleY;
        u.radius = plan.radiusY;
        // ★ 像素完美通路（nearest）**不做线性化**：那就不许在这里回编码，
        //   否则等于对已经 sRGB 的值再做一次 linear→sRGB（实测整幅偏亮，色差 ~131）
        u.encode = plan.useLinearize ? 1.0f : 0.0f;
        u.antiring = plan.useAR ? plan.antiring : 0.0f;
        u.outOffset = float(plan.offY);    // 采样原点：整幅行 = 画布行 + off（整数，模型给的）
        //   tile 的 V 趟在真实目标里可能只占一块 viewport：GL 的翻转公式要用
        //   "目标总高 − tile 顶 − tile 高"作为 gl_FragCoord 原点（非 GL 后端用 tile 顶）。
        const int origin = plan.tile
                               ? (flipY ? qMax(0, plan.targetH - plan.targetRect.top()
                                                      - plan.dst.height())
                                        : plan.targetRect.top())
                               : 0;
        u.targetFlags = 4.0f * float(origin) + (plan.tile ? 1.0f : 0.0f)
                        + (plan.crop ? 2.0f : 0.0f);
        u.srcShift = (plan.tile || plan.crop) ? plan.srcShiftY : 0.0f;
    }
    return u;
}

Pipeline::Pipeline(QRhi *rhi)
    : m_rhi(rhi)
{
    if (!m_rhi) {
        m_err = QStringLiteral("QRhi is null");
        return;
    }

    const QShader vs = loadShader(QStringLiteral(":/gpuscale.vert.qsb"));
    const QShader fsLin = loadShader(QStringLiteral(":/gpuscale_linearize.frag.qsb"));
    const QShader fsRes = loadShader(QStringLiteral(":/gpuscale_resample.frag.qsb"));
    const QShader fsArH = loadShader(QStringLiteral(":/gpuscale_resample_ar_h.frag.qsb"));
    const QShader fsArV = loadShader(QStringLiteral(":/gpuscale_resample_ar_v.frag.qsb"));
    if (!vs.isValid() || !fsLin.isValid() || !fsRes.isValid() || !fsArH.isValid() || !fsArV.isValid()) {
        m_err = QStringLiteral("shader resource missing (was qsb baked into resources?)");
        return;
    }
    m_vs = vs;
    m_fsLin = fsLin;
    m_fsRes = fsRes;
    m_fsArH = fsArH;
    m_fsArV = fsArV;

    m_sampler = m_rhi->newSampler(QRhiSampler::Nearest, QRhiSampler::Nearest, QRhiSampler::None,
                                  QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge);
    m_sampler->setName(QByteArrayLiteral("gpuscale.sampler"));
    if (!m_sampler->create()) {
        m_err = QStringLiteral("sampler creation failed");
        return;
    }

    // 全屏四边形（triangle strip 4 顶点）——（与早期实验工具同序）
    static const float kQuad[8] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    m_vbuf = m_rhi->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::VertexBuffer, sizeof(kQuad));
    m_vbuf->setName(QByteArrayLiteral("gpuscale.quad"));
    if (!m_vbuf->create()) {
        m_err = QStringLiteral("vertex buffer creation failed");
        return;
    }
    m_vbufPending = true;

    auto makeUbo = [this](const char *name) {
        QRhiBuffer *b = m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, 96);
        b->setName(QByteArray(name));
        if (!b->create()) {
            delete b;
            return static_cast<QRhiBuffer *>(nullptr);
        }
        return b;
    };
    m_uboLin = makeUbo("gpuscale.ubo.lin");
    m_uboResH = makeUbo("gpuscale.ubo.resH");
    m_uboResV = makeUbo("gpuscale.ubo.resV");
    m_uboArH = makeUbo("gpuscale.ubo.arH");
    m_uboArV = makeUbo("gpuscale.ubo.arV");
    if (!m_uboLin || !m_uboResH || !m_uboResV || !m_uboArH || !m_uboArV) {
        m_err = QStringLiteral("uniform buffer creation failed");
        return;
    }

    // 管线模板：1×1 的三种附件组合（管线与尺寸无关，只与附件格式/数量有关）
    m_tpl16 = m_rhi->newTexture(QRhiTexture::RGBA16F, QSize(1, 1), 1, QRhiTexture::RenderTarget);
    m_tpl16b = m_rhi->newTexture(QRhiTexture::RGBA16F, QSize(1, 1), 1, QRhiTexture::RenderTarget);
    m_tpl16c = m_rhi->newTexture(QRhiTexture::RGBA16F, QSize(1, 1), 1, QRhiTexture::RenderTarget);
    m_tpl8 = m_rhi->newTexture(QRhiTexture::RGBA8, QSize(1, 1), 1, QRhiTexture::RenderTarget);
    if (!m_tpl16->create() || !m_tpl16b->create() || !m_tpl16c->create() || !m_tpl8->create()) {
        m_err = QStringLiteral("pipeline template texture creation failed");
        return;
    }
    m_tplRt16 = m_rhi->newTextureRenderTarget(rtDesc1(m_tpl16));
    m_tplRt3 = m_rhi->newTextureRenderTarget(rtDesc3(m_tpl16, m_tpl16b, m_tpl16c));
    m_tplRt8 = m_rhi->newTextureRenderTarget(rtDesc1(m_tpl8));
    m_tplRp16 = m_tplRt16->newCompatibleRenderPassDescriptor();
    m_tplRp3 = m_tplRt3->newCompatibleRenderPassDescriptor();
    m_tplRp8 = m_tplRt8->newCompatibleRenderPassDescriptor();
    m_tplRt16->setRenderPassDescriptor(m_tplRp16);
    m_tplRt3->setRenderPassDescriptor(m_tplRp3);
    m_tplRt8->setRenderPassDescriptor(m_tplRp8);
    if (!m_tplRt16->create() || !m_tplRt3->create() || !m_tplRt8->create()) {
        m_err = QStringLiteral("pipeline template FBO creation failed");
        return;
    }

    // 管线在第一次 render 时（SRB 有内容之后）创建，见 ensureBindings
}

Pipeline::~Pipeline()
{
    releaseAll();
}

void Pipeline::invalidateSrbs()
{
    // ★ 只标脏，**不销毁也不换对象**：QRhiGraphicsPipeline 在 create() 时持有
    //   QRhiShaderResourceBindings 的指针，换对象会让管线指向悬垂指针。
    //   内容重建走 QRhi 的资源复用约定（destroy + setBindings + create 同一对象）。
    m_srbDirty = true;
}

void Pipeline::destroyLin()
{
    if (m_rtLin) { m_rtLin->destroy(); delete m_rtLin; m_rtLin = nullptr; }
    if (m_linTex) { m_linTex->destroy(); delete m_linTex; m_linTex = nullptr; }
    m_linSize = QSize();
    m_bandValid = false;          // 内容随纹理一起没了
}

void Pipeline::destroyH()
{
    if (m_rtH) { m_rtH->destroy(); delete m_rtH; m_rtH = nullptr; }
    if (m_rtHAr) { m_rtHAr->destroy(); delete m_rtHAr; m_rtHAr = nullptr; }
    if (m_hTex) { m_hTex->destroy(); delete m_hTex; m_hTex = nullptr; }
    if (m_hMinTex) { m_hMinTex->destroy(); delete m_hMinTex; m_hMinTex = nullptr; }
    if (m_hMaxTex) { m_hMaxTex->destroy(); delete m_hMaxTex; m_hMaxTex = nullptr; }
    m_hSize = QSize();
    m_hAr = false;
    m_bandValid = false;          // 内容随纹理一起没了
}

void Pipeline::destroyBounds()
{
    if (m_boundsH) { m_boundsH->destroy(); delete m_boundsH; m_boundsH = nullptr; }
    if (m_boundsV) { m_boundsV->destroy(); delete m_boundsV; m_boundsV = nullptr; }
    m_boundsValid = false;
    m_boundsUploaded = false;
}

void Pipeline::destroyOut()
{
    if (m_rtOut) { m_rtOut->destroy(); delete m_rtOut; m_rtOut = nullptr; }
    if (m_outTex) { m_outTex->destroy(); delete m_outTex; m_outTex = nullptr; }
    m_outSize = QSize();
}

void Pipeline::releaseAll()
{
    m_srbDirty = true;
    destroyLin();
    destroyH();
    destroyOut();
    if (m_srcTex && !m_srcExternal) { m_srcTex->destroy(); delete m_srcTex; }
    m_srcTex = nullptr;                 // 外部纹理的所有权在池里，这里只丢指针
    m_srcTexSize = QSize();
    auto killPipe = [](QRhiGraphicsPipeline *&p) {
        if (p) { p->destroy(); delete p; p = nullptr; }
    };
    killPipe(m_pLin);
    killPipe(m_pResH);
    killPipe(m_pResV);
    killPipe(m_pArH);
    killPipe(m_pArV);
    auto killSrb = [](QRhiShaderResourceBindings *&s) {
        if (s) { s->destroy(); delete s; s = nullptr; }
    };
    killSrb(m_srbLin);
    killSrb(m_srbResH);
    killSrb(m_srbResV);
    killSrb(m_srbArH);
    killSrb(m_srbArV);
    destroyBounds();
    auto killRt = [](QRhiTextureRenderTarget *&rt) {
        if (rt) { rt->destroy(); delete rt; rt = nullptr; }
    };
    killRt(m_tplRt16);
    killRt(m_tplRt3);
    killRt(m_tplRt8);
    auto killRp = [](QRhiRenderPassDescriptor *&rp) {
        if (rp) { rp->destroy(); delete rp; rp = nullptr; }
    };
    killRp(m_tplRp16);
    killRp(m_tplRp3);
    killRp(m_tplRp8);
    auto killTex = [](QRhiTexture *&t) {
        if (t) { t->destroy(); delete t; t = nullptr; }
    };
    killTex(m_tpl16);
    killTex(m_tpl16b);
    killTex(m_tpl16c);
    killTex(m_tpl8);
    auto killBuf = [](QRhiBuffer *&b) {
        if (b) { b->destroy(); delete b; b = nullptr; }
    };
    killBuf(m_vbuf);
    killBuf(m_uboLin);
    killBuf(m_uboResH);
    killBuf(m_uboResV);
    killBuf(m_uboArH);
    killBuf(m_uboArV);
    if (m_sampler) { m_sampler->destroy(); delete m_sampler; m_sampler = nullptr; }
}

void Pipeline::setSourceImage(const QImage &img)
{
    if (img.isNull()) {
        m_src = QImage();
        m_srcSize = QSize();
        ++m_srcGen;
        return;
    }
    // 纹理格式跟图的内存布局对齐（2026-12-09）：
    //   · `Format_RGB32`（照片/漫画解码出来的常态）= 小端 BGRA 字节序 ⇒ **BGRA8 直传**；
    //   · 其余（预乘 RGBA / 需要预乘的带 alpha 图）⇒ RGBA8。
    //   两者都是"按 QImage 的字节原样上传"，不做逐像素转换（场景图要的是预乘，见
    //   `GpuScalerItem::setSourceImage`：有 alpha 的图在那里已经转好了）。
    const QRhiTexture::Format want = (img.format() == QImage::Format_RGB32)
                                         ? QRhiTexture::BGRA8 : QRhiTexture::RGBA8;
    //   万一某个后端不支持 BGRA8：退回预乘 RGBA8（罕见；转一次，之后照旧）
    QImage conv = img;
    QRhiTexture::Format fmt = want;
    if (fmt == QRhiTexture::BGRA8 && !m_rhi->isTextureFormatSupported(fmt)) {
        fmt = QRhiTexture::RGBA8;
        conv = img.convertToFormat(QImage::Format_RGBA8888_Premultiplied);
    }
    if (conv.size() == m_srcSize && conv.constBits() == m_src.constBits()
        && fmt == m_srcFmt)
        return;   // 同一个缓冲区（隐式共享）+ 同一格式 → 不必重传
    m_src = conv;
    m_srcSize = conv.size();
    m_srcFmt = fmt;
    ++m_srcGen;
}

//   外部源纹理（渲染器维护的源纹理池）：管线只**用**，不创建、不上传、不销毁。
//   ★ 同一个纹理连续多帧复用 ⇒ 这里对"没换"要幂等（不要每帧动 SRB）。
void Pipeline::setSourceTexture(QRhiTexture *tex, const QSize &size, quint64 key)
{
    const bool same = m_srcExternal && m_srcTex == tex && m_srcTexSize == size
                      && m_srcKey == key;
    m_srcExternal = true;
    if (same)
        return;
    m_srcTex = tex;
    m_srcTexSize = size;
    m_srcKey = key;
    m_srcSize = size;
    m_srcFmt = tex ? tex->format() : QRhiTexture::RGBA8;
    m_uploadedGen = m_srcGen;          // 外部纹理：没有要上传的东西
    m_srbDirty = true;                 // 0 号绑定换纹理 ⇒ SRB 内容要重建
}

void Pipeline::clearSourceTexture()
{
    if (m_srcExternal) {
        m_srcTex = nullptr;
        m_srcTexSize = QSize();
        m_srcSize = QSize();
        m_srcExternal = false;
        m_srbDirty = true;
    }
}

bool Pipeline::ensureSource(QRhiResourceUpdateBatch *rub)
{
    //   外部源纹理：只校验，不上传（上传由渲染器的源纹理池负责）
    if (m_srcExternal)
        return m_srcTex != nullptr && !m_srcTexSize.isEmpty();
    if (m_src.isNull() || m_srcSize.isEmpty())
        return false;
    if (!m_srcTex || m_srcTexSize != m_srcSize || m_srcTex->format() != m_srcFmt) {
        if (m_srcTex) { m_srcTex->destroy(); delete m_srcTex; m_srcTex = nullptr; }
        //   ★ 诊断（`--log-level debug`）：新纹理 = VRAM 分配，一张 2900×2200 就是 25 MB；
        //     条漫里同时挂着 3~4 块 ⇒ 上传/分配那一下就是"滚着滚着卡一下"（2026-12-09 实测）。
        QElapsedTimer texClock;
        texClock.start();
        m_srcTex = m_rhi->newTexture(m_srcFmt, m_srcSize, 1, QRhiTexture::UsedAsTransferSource);
        m_srcTex->setName(QByteArrayLiteral("gpuscale.src"));
        const bool texOk = m_srcTex->create();
        const qint64 texMs = texClock.nsecsElapsed() / 1000000;
        if (texMs > 2)
            qCDebug(lcGpu).noquote()
                << QStringLiteral("[gpu] src texture %1x%2 (%3 MB): %4ms")
                       .arg(m_srcSize.width()).arg(m_srcSize.height())
                       .arg(qint64(m_srcSize.width()) * m_srcSize.height() * 4 / 1048576)
                       .arg(texMs);
        if (!texOk) {
            m_lastErr = QStringLiteral("source texture creation failed %1x%2").arg(m_srcSize.width()).arg(m_srcSize.height());
            return false;
        }
        m_srcTexSize = m_srcSize;
        m_uploadedGen = ~0ull;
    }
    if (m_uploadedGen != m_srcGen) {
        rub->uploadTexture(m_srcTex, m_src);
        m_uploadedGen = m_srcGen;
    }
    return true;
}

bool Pipeline::ensurePipelines(QRhiRenderPassDescriptor *finalRp)
{
    if (m_pLin)
        return true;
    if (!m_tplRt16 || !m_tplRt3) {
        m_lastErr = QStringLiteral("pipeline template missing; cannot build pipeline");
        return false;
    }
    if (!finalRp)
        finalRp = m_tplRp8;
    // ★ QRhi 的硬性要求：graphics pipeline 必须有 QRhiShaderResourceBindings
    //   （qrhi.cpp: "Cannot build a graphics pipeline without QRhiShaderResourceBindings"），
    //   而且 GL 后端在 create() 时会按 shader 声明的资源去 SRB 里找绑定 ⇒ 必须**先有内容**。
    //   所以管线一律在 ensureBindings() 把 SRB 填好之后才建。
    if (!m_srbLin || !m_srbResH || !m_srbResV || !m_srbArH || !m_srbArV) {
        m_lastErr = QStringLiteral("SRB not created yet; cannot build pipeline");
        return false;
    }

    QRhiVertexInputLayout layout;
    layout.setBindings({ QRhiVertexInputBinding(2 * sizeof(float)) });
    layout.setAttributes({ QRhiVertexInputAttribute(0, 0, QRhiVertexInputAttribute::Float2, 0) });

    auto build = [&](QRhiGraphicsPipeline *p, const QShader &vs, const QShader &fs,
                     QRhiRenderPassDescriptor *rp, int attachments, const char *name,
                     QRhiShaderResourceBindings *srb) {
        p->setName(QByteArray(name));
        p->setShaderStages({ QRhiShaderStage(QRhiShaderStage::Vertex, vs),
                             QRhiShaderStage(QRhiShaderStage::Fragment, fs) });
        p->setVertexInputLayout(layout);
        p->setTopology(QRhiGraphicsPipeline::TriangleStrip);
        p->setCullMode(QRhiGraphicsPipeline::None);
        p->setDepthTest(false);
        p->setDepthWrite(false);
        switch (attachments) {
        case 1: p->setTargetBlends({ QRhiGraphicsPipeline::TargetBlend() }); break;
        case 3: p->setTargetBlends({ QRhiGraphicsPipeline::TargetBlend(),
                                     QRhiGraphicsPipeline::TargetBlend(),
                                     QRhiGraphicsPipeline::TargetBlend() }); break;
        default: break;
        }
        p->setRenderPassDescriptor(rp);
        p->setShaderResourceBindings(srb);      // ★ 不能省（哪怕这一趟没有资源）
    };

    m_pLin = m_rhi->newGraphicsPipeline();
    build(m_pLin, m_vs, m_fsLin, m_tplRp16, 1, "gpuscale.pipe.linearize", m_srbLin);
    m_pResH = m_rhi->newGraphicsPipeline();
    build(m_pResH, m_vs, m_fsRes, m_tplRp16, 1, "gpuscale.pipe.resampleH", m_srbResH);
    m_pResV = m_rhi->newGraphicsPipeline();
    build(m_pResV, m_vs, m_fsRes, finalRp, 1, "gpuscale.pipe.resampleV", m_srbResV);
    m_pArH = m_rhi->newGraphicsPipeline();
    build(m_pArH, m_vs, m_fsArH, m_tplRp3, 3, "gpuscale.pipe.arH", m_srbArH);
    m_pArV = m_rhi->newGraphicsPipeline();
    build(m_pArV, m_vs, m_fsArV, finalRp, 1, "gpuscale.pipe.arV", m_srbArV);
    m_finalRp = finalRp;

    struct PipeRef { QRhiGraphicsPipeline **p; const char *name; };
    const PipeRef refs[5] = { { &m_pLin, "lin" }, { &m_pResH, "resH" }, { &m_pResV, "resV" },
                              { &m_pArH, "arH" }, { &m_pArV, "arV" } };
    for (const PipeRef &r : refs) {
        if (!(*r.p)->create()) {
            m_lastErr = QStringLiteral("pipeline creation failed: %1").arg(QLatin1String(r.name));
            return false;
        }
    }
    return true;
}

bool Pipeline::ensureFinalPipelines(QRhiRenderPassDescriptor *rp)
{
    if (!rp) {
        m_lastErr = QStringLiteral("render target has no renderPassDescriptor");
        return false;
    }
    if (m_pResV && m_finalRp == rp)
        return true;
    // QRhi 的资源复用约定：改参数 + create() = 隐式 destroy + create，引用它的对象无需改动
    //   （SRB 指针不变；这里只换渲染目标的附件结构）
    if (m_pResV) {
        m_pResV->setRenderPassDescriptor(rp);
        if (!m_pResV->create()) {
            m_lastErr = QStringLiteral("final pass pipeline rebuild failed (resample V)");
            return false;
        }
    }
    if (m_pArV) {
        m_pArV->setRenderPassDescriptor(rp);
        if (!m_pArV->create()) {
            m_lastErr = QStringLiteral("final pass pipeline rebuild failed (anti-ringing V)");
            return false;
        }
    }
    m_finalRp = rp;
    return true;
}

bool Pipeline::ensureTargets(const Plan &plan, bool needOwnOut)
{
    //   中间纹理只覆盖**行带**：线性化 = 源宽 × 带高，H 趟 = 目标宽 × 带高。
    //   （以前是按整幅源高分配 —— 一条 12000 行的条要 3840×12000×8×3 ≈ 1.1 GB。）
    //   宽度 = **精确**（换图就重建）；高度按**这一张最多会用到的高度**分配，只增不减。
    //   ★ 2026-12-09 实测：按"当前行带"分配 ⇒ 条漫里行带每帧长/缩几行 ⇒
    //     **每帧重建纹理**（16–32 MB 的线性化 + ×3 的 H 三联），日志里 `[gpu] targets:` 每帧一条，
    //     那才是滚动的真卡顿源（滚动本身 `scrollCost=0ms`）。
    //     一张图的行带上限 = min(源高, 窗口对应源行 + 核支撑 + 余量) —— 固定值，一次分配到位。
    //   ★★ 中间纹理高度 = **这一次的行带高**，不留余量（用户 2026-12-09 定的"精确分配"）。
    //     余量会把纹理撑到"这张图最多会用到的带高"，而内容只写在开头那一段 ⇒
    //     纹理高 ≠ 带高时，行带在纹理里的位置与采样归一化对不上，整条带错位
    //     `纹理高 − 带高` 行：表现 = 图进屏缺上面 / 离开缺下面、缺失量线性
    //     （用户 2026-12-09 报的"裁剪算错了"就是这个）。带高变了就重建，宁可重建也不许错位。
    const int bandH = std::max(1, plan.srcBandH);
    //   ★★ 中间纹理的高度**精确按行带**（2026-12-09 实测修正）：以前这里是
    //     `growBandHeight()`（只增不减 + 余量），但过分配会**把垂直趟的源行读错**
    //     —— 归一化按纹理实际高度、而内容只写在顶部那一段，于是输出端整整少掉
    //     `(hTexH - srcBandH) × 缩放比` 行（实测：5000 行源、6272 行纹理 ⇒ 1900 行输出
    //     里 482 行是全透明，正好是 1272×1900/5000）。
    //     以前不敢精确分配，是因为条漫滚动时行带每帧长/缩几行 ⇒ 每帧重建纹理；
    //     **现在走整图烘焙**：一张图的行带是常量（整幅源高），换图才换带 ⇒ 不会churn。
    //   ★ 高度**精确**按行带（别改成"只增不减"的过分配）：中间纹理的采样是按
    //     `vUv.y*rowSpan/texN` 归一化的，texN 比 rowSpan 大时最后一行会读到带外的旧像素
    //     （2026-12-10 试过，画面出现整段旧内容/透明条）。
    const QSize linSize(plan.src.width(), bandH);
    const QSize hSize(plan.dst.width(), bandH);
    const QSize outSize(plan.dst);
    const bool ar = plan.useAR;

    const bool linKeep = (linSize == m_linSize) && m_linTex && m_rtLin;
    const bool hKeep = (hSize == m_hSize) && (ar == m_hAr) && m_hTex
                       && (ar ? (m_rtHAr != nullptr) : (m_rtH != nullptr));
    const bool outKeep = !needOwnOut || ((outSize == m_outSize) && m_outTex && m_rtOut);
    // 抽头边界纹理：**尺寸**只跟 dst 有关（dst.w / dst.h 个 texel 的一行），
    //   **内容**跟 (src, full, off, 核) 有关 —— 两者必须分开对待：
    //   条漫的窗口模式每帧只改 offY ⇒ 每帧只有**内容**变（重传 ~20 KB），
    //   纹理对象 / SRB / 管线一律不动（那些是 QRhi 对象，每帧重建 = 白花几百 µs）。
    BoundsKey bk;
    bk.src = plan.src;
    bk.full = plan.full;
    bk.dst = plan.dst;
    bk.offX = plan.offX;
    bk.offY = plan.offY;
    bk.filterIdx = plan.filterIdx;
    bk.lobes = plan.lobes;
    bk.nearest = !plan.useLinearize;
    bk.tile = plan.tile;
    bk.crop = plan.crop;
    bk.baseSrc = plan.tileBaseSrc;
    bk.baseFull = plan.tileBaseFull;
    bk.outOrigin = plan.tileOutOrigin;
    bk.texOrigin = plan.tileTexOrigin;
    // 纹理只按**可见窗口**大小（放大到 8× 时 full 可能几万像素，超过最大纹理尺寸）
    const QSize boundsSizeH(qMax(1, plan.dst.width()), 1);
    const QSize boundsSizeV(qMax(1, plan.dst.height()), 1);
    const bool boundsSizeOk = m_boundsH && m_boundsV
                              && m_boundsH->pixelSize() == boundsSizeH
                              && m_boundsV->pixelSize() == boundsSizeV;
    const bool boundsKeep = m_boundsValid && (bk == m_boundsKey) && boundsSizeOk;
    if (linKeep && hKeep && outKeep) {
        if (boundsKeep)
            return true;
        if (boundsSizeOk) {
            // 只换了边界**内容**：记下键、标脏，render() 里重传；对象一个都不碰
            m_boundsKey = bk;
            m_boundsUploaded = false;
            return true;
        }
    }

    // 纹理要换 → 引用了它们的 SRB 内容必须重建（在 ensureBindings 里）
    invalidateSrbs();
    if (!linKeep)
        destroyLin();
    if (!hKeep)
        destroyH();
    if (!outKeep)
        destroyOut();
    if (!boundsSizeOk) {
        destroyBounds();
        m_boundsH = m_rhi->newTexture(QRhiTexture::RGBA32F, boundsSizeH, 1);
        m_boundsV = m_rhi->newTexture(QRhiTexture::RGBA32F, boundsSizeV, 1);
        m_boundsH->setName(QByteArrayLiteral("gpuscale.boundsH"));
        m_boundsV->setName(QByteArrayLiteral("gpuscale.boundsV"));
        if (!m_boundsH->create() || !m_boundsV->create()) {
            m_lastErr = QStringLiteral("tap-boundary texture creation failed (is RGBA32F sampling supported?)");
            return false;
        }
        m_srbDirty = true;             // 纹理对象换了 ⇒ SRB 绑定要重建
    }
    m_boundsKey = bk;
    m_boundsValid = true;
    m_boundsUploaded = false;          // 内容在 render 里随 rub 上传

    if (!m_linTex) {
        m_linSize = linSize;
        //   ★ 诊断（debug）：中间纹理的**实际**字节 = "渲染只付屏幕"这条主张的证据。
        //     行带生效后这里应当只有"带高"，不是整幅源高。
        qCDebug(lcGpu).noquote()
            << QStringLiteral("[gpu] targets: lin %1x%2 (%3 MB)  H %4x%5 (%6 MB ×%7)  "
                              "band y=%8 h=%9 of src %10")
                   .arg(linSize.width()).arg(linSize.height())
                   .arg(double(linSize.width()) * linSize.height() * 8 / 1048576.0, 0, 'f', 1)
                   .arg(hSize.width()).arg(hSize.height())
                   .arg(double(hSize.width()) * hSize.height() * 8 / 1048576.0, 0, 'f', 1)
                   .arg(ar ? 3 : 1)
                   .arg(plan.srcBandY).arg(plan.srcBandH)
                   .arg(plan.src.height());
        m_linTex = m_rhi->newTexture(QRhiTexture::RGBA16F, m_linSize, 1, QRhiTexture::RenderTarget);
        m_linTex->setName(QByteArrayLiteral("gpuscale.lin"));
        if (!m_linTex->create()) { m_lastErr = QStringLiteral("linearize texture creation failed"); return false; }
        m_rtLin = m_rhi->newTextureRenderTarget(rtDesc1(m_linTex));
        m_rtLin->setName(QByteArrayLiteral("gpuscale.rt.lin"));
        if (!m_rtLin->create()) { m_lastErr = QStringLiteral("linearize FBO creation failed"); return false; }
    }

    if (!m_hTex) {
        m_hSize = hSize;
        m_hAr = ar;
        m_hTex = m_rhi->newTexture(QRhiTexture::RGBA16F, m_hSize, 1, QRhiTexture::RenderTarget);
        m_hTex->setName(QByteArrayLiteral("gpuscale.h"));
        if (!m_hTex->create()) { m_lastErr = QStringLiteral("horizontal pass texture creation failed"); return false; }
        if (m_hAr) {
            m_hMinTex = m_rhi->newTexture(QRhiTexture::RGBA16F, m_hSize, 1, QRhiTexture::RenderTarget);
            m_hMaxTex = m_rhi->newTexture(QRhiTexture::RGBA16F, m_hSize, 1, QRhiTexture::RenderTarget);
            m_hMinTex->setName(QByteArrayLiteral("gpuscale.hmin"));
            m_hMaxTex->setName(QByteArrayLiteral("gpuscale.hmax"));
            if (!m_hMinTex->create() || !m_hMaxTex->create()) {
                m_lastErr = QStringLiteral("anti-ringing min/max texture creation failed");
                return false;
            }
            m_rtHAr = m_rhi->newTextureRenderTarget(rtDesc3(m_hTex, m_hMinTex, m_hMaxTex));
            m_rtHAr->setName(QByteArrayLiteral("gpuscale.rt.h.ar"));
            if (!m_rtHAr->create()) { m_lastErr = QStringLiteral("anti-ringing FBO creation failed"); return false; }
        } else {
            m_rtH = m_rhi->newTextureRenderTarget(rtDesc1(m_hTex));
            m_rtH->setName(QByteArrayLiteral("gpuscale.rt.h"));
            if (!m_rtH->create()) { m_lastErr = QStringLiteral("horizontal pass FBO creation failed"); return false; }
        }
    }

    if (needOwnOut && !m_outTex) {
        m_outSize = outSize;
        m_outTex = m_rhi->newTexture(QRhiTexture::RGBA8, m_outSize, 1,
                                     QRhiTexture::RenderTarget | QRhiTexture::UsedAsTransferSource);
        m_outTex->setName(QByteArrayLiteral("gpuscale.out"));
        if (!m_outTex->create()) { m_lastErr = QStringLiteral("output texture creation failed"); return false; }
        m_rtOut = m_rhi->newTextureRenderTarget(rtDesc1(m_outTex));
        m_rtOut->setName(QByteArrayLiteral("gpuscale.rt.out"));
        if (!m_rtOut->create()) { m_lastErr = QStringLiteral("output FBO creation failed"); return false; }
    }
    m_srbDirty = true;
    return true;
}

bool Pipeline::ensureBindings(bool useLin, QRhiRenderPassDescriptor *finalRp)
{
    // ① SRB 对象**只建一次**（管线 create() 时持有它们的指针，之后绝不能换对象）
    if (!m_srbLin) {
        struct SrbRef { QRhiShaderResourceBindings **srb; const char *name; };
        const SrbRef refs[5] = { { &m_srbLin, "lin" }, { &m_srbResH, "resH" }, { &m_srbResV, "resV" },
                                 { &m_srbArH, "arH" }, { &m_srbArV, "arV" } };
        for (const SrbRef &r : refs) {
            *r.srb = m_rhi->newShaderResourceBindings();
            (*r.srb)->setName(QByteArray("gpuscale.srb.") + r.name);
        }
        m_srbDirty = true;
    }

    // ② 内容变了（纹理换过 / nearest 通路换输入纹理）→ 重建到**同一批对象**上
    if (m_srbDirty || m_srbUseLin != useLin) {
        if (!m_srcTex || !m_linTex || !m_hTex)
            return false;
        const QRhiShaderResourceBinding::StageFlags fs = QRhiShaderResourceBinding::FragmentStage;
        if (!m_boundsH || !m_boundsV) {
            m_lastErr = QStringLiteral("tap-boundary texture missing");
            return false;
        }
        // 绑定号：0 = UBO，1 = 输入纹理，2 = 抽头边界，3/4 = anti-ringing 的 min/max
        struct SrbSpec { QRhiShaderResourceBindings *srb; QRhiBuffer *ubo; QRhiTexture *a; QRhiTexture *bounds;
                         QRhiTexture *minT; QRhiTexture *maxT; };
        const SrbSpec specs[5] = {
            { m_srbLin,  m_uboLin,  m_srcTex, nullptr, nullptr, nullptr },
            { m_srbResH, m_uboResH, useLin ? m_linTex : m_srcTex, m_boundsH, nullptr, nullptr },
            { m_srbResV, m_uboResV, m_hTex,   m_boundsV, nullptr, nullptr },
            { m_srbArH,  m_uboArH,  m_linTex, m_boundsH, nullptr, nullptr },
            { m_srbArV,  m_uboArV,  m_hTex,   m_boundsV, m_hMinTex, m_hMaxTex },
        };
        for (const SrbSpec &s : specs) {
            s.srb->destroy();   // 复用同一对象（QRhi 文档的 reuse 约定）
            QList<QRhiShaderResourceBinding> binds;
            binds << QRhiShaderResourceBinding::uniformBuffer(
                0, QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage,
                s.ubo, 0, 96);
            binds << QRhiShaderResourceBinding::sampledTexture(1, fs, s.a, m_sampler);
            if (s.bounds)
                binds << QRhiShaderResourceBinding::sampledTexture(2, fs, s.bounds, m_sampler);
            if (s.minT)
                binds << QRhiShaderResourceBinding::sampledTexture(3, fs, s.minT, m_sampler);
            if (s.maxT)
                binds << QRhiShaderResourceBinding::sampledTexture(4, fs, s.maxT, m_sampler);
            s.srb->setBindings(binds.cbegin(), binds.cend());
            if (!s.srb->create()) {
                m_lastErr = QStringLiteral("shader resource bindings creation failed");
                return false;
            }
        }
        m_srbDirty = false;
        m_srbUseLin = useLin;
    }

    // ③ 管线：必须在 SRB 有内容之后建（QRhi 硬性要求）
    if (!ensurePipelines(finalRp))
        return false;
    // ④ 调用方的渲染目标换了（QQuickRhiItem 的 RT ↔ 离屏 RT）→ 只重建最终两趟
    return ensureFinalPipelines(finalRp);
}

void Pipeline::clear(QRhiCommandBuffer *cb, QRhiRenderTarget *rt)
{
    if (!cb || !rt || !m_err.isEmpty())
        return;
    const QColor clearColor(0, 0, 0, 0);          // 预乘口径：全透明
    const QRhiDepthStencilClearValue ds(1.0f, 0);
    cb->beginPass(rt, clearColor, ds, nullptr);
    cb->endPass();
}

//   ── 保留模式组件的两段式接口（2026-12-09）──────────────────────────────
//   一个铺满窗口的组件要画 N 张图：**每张先各跑 线性化 + H 趟**（各自一趟、各自的中间纹理），
//   然后**一次 pass 里把 N 个矩形都画出来**（清屏只发生一次 ⇒ 不会擦掉前一张）。
//   `prepare()` = 前两趟 + 把末端 V 趟的 uniform 先推上去；`drawFinal()` = 在调用方已
//   beginPass 的 pass 里画那 4 个顶点。
bool Pipeline::prepare(QRhiCommandBuffer *cb, QRhiResourceUpdateBatch *rub, const Plan &plan,
                       QRhiRenderPassDescriptor *finalRp)
{
    //   ★ 调用方可以不给 rub（画布 N 条时只有第一条带"上传源纹理"的那个）。但本趟自己也要
    //     传顶点缓冲 / 抽头边界 / UBO ⇒ 没有就自己开一个（这是 2026-12-09 真机上
    //     "双幅第二页起段错误"的根因：`uploadStaticBuffer(nullptr)`）。
    if (!rub)
        rub = m_rhi->nextResourceUpdateBatch();
    m_passLog.clear();
    m_lastErr.clear();
    if (!m_err.isEmpty())
        return false;
    if (!plan.valid()) {
        m_lastErr = QStringLiteral("invalid plan (empty source or target size)");
        return false;
    }
    if (plan.src != m_srcSize) {
        m_lastErr = QStringLiteral("plan source size %1x%2 does not match the set source image %3x%4")
                        .arg(plan.src.width()).arg(plan.src.height())
                        .arg(m_srcSize.width()).arg(m_srcSize.height());
        return false;
    }
    if (plan.dst.isEmpty()) {
        m_lastErr = QStringLiteral("target size is empty");
        return false;
    }

    if (!ensureTargets(plan, false))          // 画布不自己建输出纹理（目标由调用方给）
        return false;
    if (!ensureSource(rub))
        return false;
    // SRB（填好内容）→ 管线（必须带 SRB 建）；末端两趟按**实际渲染目标**的附件结构建
    if (!ensureBindings(plan.useLinearize, finalRp ? finalRp : m_tplRp8))
        return false;
    if (m_vbufPending) {
        static const float kQuad[8] = { -1, -1, 1, -1, -1, 1, 1, 1 };
        rub->uploadStaticBuffer(m_vbuf, 0, sizeof(kQuad), kQuad);
        m_vbufPending = false;
    }
    if (!m_boundsUploaded) {
        const QByteArray hb = (plan.tile || plan.crop)
                                 ? tileBoundsBytes(plan, true)
                                 : tapBoundsBytes(plan.src.width(), plan.full.width(), plan.offX,
                                                  plan.dst.width(), plan.params, !plan.useLinearize);
        const QByteArray vb = (plan.tile || plan.crop)
                                 ? tileBoundsBytes(plan, false)
                                 : tapBoundsBytes(plan.src.height(), plan.full.height(), plan.offY,
                                                  plan.dst.height(), plan.params, !plan.useLinearize);
        if (hb.isEmpty() || vb.isEmpty()) {
            m_lastErr = QStringLiteral("tap-boundary data generation failed");
            return false;
        }
        rub->uploadTexture(m_boundsH, QRhiTextureUploadDescription(QRhiTextureUploadEntry(
                                          0, 0, QRhiTextureSubresourceUploadDescription(hb))));
        rub->uploadTexture(m_boundsV, QRhiTextureUploadDescription(QRhiTextureUploadEntry(
                                          0, 0, QRhiTextureSubresourceUploadDescription(vb))));
        m_boundsUploaded = true;
    }
    if (!m_rtLin || !m_hTex || (!m_rtH && !m_rtHAr)) {
        m_lastErr = QStringLiteral("render resources are incomplete");
        return false;
    }

    const QRhiCommandBuffer::VertexInput vi(m_vbuf, 0);
    const QColor clearColor(0, 0, 0, 0);      // 预乘口径：全透明
    const QRhiDepthStencilClearValue dsClear(1.0f, 0);
    const int bandH = std::max(1, plan.srcBandH);
    //   ★ 每趟只画**真正需要的那块**（用户 2026-12-09 实测：条漫最小列宽 + 全长可见时，
    //     水平趟按**整窗宽**在算 ⇒ 每个可见条目 3840×2851×8×3 ≈ 262 MB 的写入，
    //     render p50 74 ms / max 480 ms）。水平趟的输出列 = **目标矩形的列**（绝对列不变，
    //     因为 H 纹理按目标列对齐），所以 viewport 收到目标矩形宽就行。
    const QSize linPassSize(plan.src.width(), bandH);
    const QRect hPassRect(plan.dstRect.isEmpty() ? QRect(0, 0, plan.dst.width(), bandH)
                                                 : QRect(plan.dstRect.left(), 0,
                                                         plan.dstRect.width(), bandH));
    const bool flipY = m_rhi->isYUpInFramebuffer();

    auto runPass = [&](QRhiRenderTarget *rt, QRhiGraphicsPipeline *pipe,
                       QRhiShaderResourceBindings *srb, QRhiBuffer *ubo, const PassUniforms &u,
                       QRhiResourceUpdateBatch *rubForPass, const QRect &passRect) {
        u.pack(m_uboScratch);
        QRhiResourceUpdateBatch *r = rubForPass ? rubForPass : m_rhi->nextResourceUpdateBatch();
        r->updateDynamicBuffer(ubo, 0, 96, m_uboScratch);
        cb->beginPass(rt, clearColor, dsClear, r);
        cb->setGraphicsPipeline(pipe);
        cb->setShaderResources(srb);
        cb->setVertexInput(0, 1, &vi);
        //   `QRhiViewport` 的 y 从渲染目标**底部**算 ⇒ 传进来的矩形是"从上看"的，翻一下。
        //   （中间纹理高度 == 行带高 ⇒ 这里算出来就是 0，与"带写在纹理开头"完全一致。）
        const int th = rt->pixelSize().height();
        cb->setViewport(QRhiViewport(passRect.left(), th - passRect.bottom() - 1,
                                     passRect.width(), passRect.height()));
        cb->draw(4);
        cb->endPass();
    };

    //   ★★ 行带内容缓存（2026-12-10）：线性化 / H 两趟的输出**只**由"源图 + 行带位置 +
    //     整幅几何 + 核"决定。条漫滚动时这些全不变，变的只是末端 V 趟的采样原点 `offY`
    //     ⇒ 两趟不必重跑。以前没有这一步：**每帧**都把整条行带重新线性化 + 重做 H 趟
    //     （7 900 宽的带 4 600 行 ≈ 700 MB/张/帧，屏上 3~4 张 ⇒ 每帧 ~2 GB 写入），
    //     而结果与上一帧逐字节相同 —— 纯浪费，还会跟"分配/销毁纹理"叠在一起放大抖动。
    BandKey bk;
    bk.srcId = m_srcExternal ? m_srcKey : m_srcGen;
    bk.src = plan.src;
    bk.full = plan.full;
    bk.dst = plan.dst;
    bk.hLeft = hPassRect.left();
    bk.hWidth = hPassRect.width();
    bk.bandY = plan.srcBandY;
    bk.bandH = plan.srcBandH;
    bk.offX = plan.offX;
    bk.filterIdx = plan.filterIdx;
    bk.lobes = plan.lobes;
    bk.mB = plan.mB;
    bk.mC = plan.mC;
    bk.antiring = plan.antiring;
    bk.ar = plan.useAR;
    bk.lin = plan.useLinearize;
    bk.tile = plan.tile;
    bk.crop = plan.crop;
    bk.baseSrc = plan.tileBaseSrc;
    bk.baseFull = plan.tileBaseFull;
    bk.outOrigin = plan.tileOutOrigin;
    bk.texOrigin = plan.tileTexOrigin;
    bk.srcPerDstX = plan.srcPerDstX;
    bk.srcShiftX = plan.srcShiftX;
    m_bandRefilled = false;
    if (m_bandValid && bk == m_bandKey) {
        //   内容命中 ⇒ 两趟都不跑。但 `rub` 里可能有"源纹理刚上传"那一笔
        //   （画布 N 条时只有第一条带 rub），必须交出去 —— 丢掉它 = 新图是空纹理。
        if (rub)
            cb->resourceUpdate(rub);
    } else {
        if (plan.useLinearize) {
            PassUniforms u = passUniformsFor(plan, 0, flipY, m_linSize.height(), m_hSize.height(),
                                               m_linSize.width(), m_hSize.width());
            runPass(m_rtLin, m_pLin, m_srbLin, m_uboLin, u, rub,
                    QRect(0, 0, linPassSize.width(), linPassSize.height()));
            rub = nullptr;                        // 已被上一趟消费
        }
        const PassUniforms h = passUniformsFor(plan, 1, flipY, m_linSize.height(),
                                               m_hSize.height(), m_linSize.width(),
                                               m_hSize.width());
        runPass(plan.useAR ? m_rtHAr : m_rtH, plan.useAR ? m_pArH : m_pResH,
                plan.useAR ? m_srbArH : m_srbResH, plan.useAR ? m_uboArH : m_uboResH,
                h, rub, hPassRect);
        m_bandKey = bk;
        m_bandValid = true;
        m_bandRefilled = true;
    }

    //   末端 V 趟的 uniform 现在推上去（pass 外面用 resourceUpdate 也不会被清屏影响）
    m_lastAr = plan.useAR;
    {
        PassUniforms v = passUniformsFor(plan, 2, flipY, m_linSize.height(), m_hSize.height(),
                                       m_linSize.width(), m_hSize.width());
        v.pack(m_uboScratch);
QRhiResourceUpdateBatch *r = m_rhi->nextResourceUpdateBatch();
        r->updateDynamicBuffer(plan.useAR ? m_uboArV : m_uboResV, 0, 96, m_uboScratch);
        cb->resourceUpdate(r);
    }
    m_passLog = QStringLiteral("prepare: lin=%1 H(%2x%3) V(%4x%5) band(y=%6 h=%7) kernel=%8")
                    .arg(plan.useLinearize ? QStringLiteral("yes") : QStringLiteral("skip"))
                    .arg(plan.full.width()).arg(plan.full.height())
                    .arg(plan.dst.width()).arg(plan.dst.height())
                    .arg(plan.srcBandY).arg(plan.srcBandH).arg(plan.filterIdx);
    return true;
}

void Pipeline::drawFinal(QRhiCommandBuffer *cb)
{
    const QRhiCommandBuffer::VertexInput vi(m_vbuf, 0);
    cb->setGraphicsPipeline(m_lastAr ? m_pArV : m_pResV);
    cb->setShaderResources(m_lastAr ? m_srbArV : m_srbResV);
    cb->setVertexInput(0, 1, &vi);
    cb->draw(4);
}

bool Pipeline::render(QRhiCommandBuffer *cb, QRhiResourceUpdateBatch *rub, const Plan &plan,
                      QRhiRenderTarget *finalRT, QRhiReadbackResult *readback)
{
    if (!prepare(cb, rub, plan, finalRT ? finalRT->renderPassDescriptor() : m_tplRp8))
        return false;
    QRhiRenderTarget *dst = finalRT ? finalRT : m_rtOut;
    if (!dst) {
        m_lastErr = QStringLiteral("offscreen output target missing");
        return false;
    }
    const QColor clearColor(0, 0, 0, 0);
    const QRhiDepthStencilClearValue dsClear(1.0f, 0);
    QRhiResourceUpdateBatch *r = readback ? m_rhi->nextResourceUpdateBatch() : nullptr;
    cb->beginPass(dst, clearColor, dsClear, nullptr);
    cb->setViewport(QRhiViewport(0, 0, plan.dst.width(), plan.dst.height()));
    drawFinal(cb);
    if (readback && m_outTex) {
        r->readBackTexture(QRhiReadbackDescription(m_outTex), readback);
        cb->endPass(r);
    } else {
        cb->endPass();
    }
    return true;
}

const char *algorithmKey(Algorithm a)
{
    switch (a) {
    case Algorithm::Nearest:  return "nearest";
    case Algorithm::Smooth:   return "smooth";
    case Algorithm::Bilinear: return "bilinear";
    case Algorithm::Bicubic:  return "bicubic";
    case Algorithm::Lanczos2: return "lanczos2";
    case Algorithm::Lanczos3: return "lanczos3";
    }
    return "lanczos3";
}

const char *algorithmLabel(Algorithm a)
{
    switch (a) {
    case Algorithm::Nearest:  return "Nearest";
    case Algorithm::Smooth:   return "Smooth (Qt)";   // 唯一由 Qt 实现的一项，标签要说明来源
    case Algorithm::Bilinear: return "Bilinear";
    case Algorithm::Bicubic:  return "Bicubic";
    case Algorithm::Lanczos2: return "Lanczos 2";
    case Algorithm::Lanczos3: return "Lanczos 3";
    }
    return "Lanczos 3";
}

//   诊断（2026-12-11）：本管线持有的工作纹理字节数。格式固定：
//   lin/H → RGBA16F(8B/px)，out → RGBA8(4B/px)，tap bounds → RGBA32F(16B/px)，
//   自传源纹理（非外部）→ 4B/px。外部源纹理由渲染器账上算，不在这里。
qint64 Pipeline::textureBytes() const
{
    qint64 n = 0;
    const auto add = [&n](const QRhiTexture *t, int bpp) {
        if (!t)
            return;
        const QSize sz = t->pixelSize();
        n += qint64(sz.width()) * qint64(sz.height()) * bpp;
    };
    add(m_linTex, 8);
    add(m_hTex, 8);
    add(m_hMinTex, 8);
    add(m_hMaxTex, 8);
    add(m_outTex, 4);
    add(m_boundsH, 16);
    add(m_boundsV, 16);
    //   ★ 外部源纹理不计入：它归渲染器的纹理表（且可能在 evict 后悬空，
    //     这里若解引用 `pixelSize()` 会读到已释放内存 —— 2026-12-11 修）。
    if (!m_srcExternal)
        add(m_srcTex, 4);
    return n;
}

//   释放工作纹理（2026-12-11）：切到条漫后页模式不再画，把 lin/H 的显存还掉。
//   ★ 只销毁**尺寸/内容相关**的纹理与 FBO；QRhi 管线 / SRB / UBO / 1×1 模板都保留
//     （它们不随尺寸增长）—— 回页模式不用重建管线，只重烘行带。
void Pipeline::releaseWorkingTextures()
{
    m_srbDirty = true;            // 0 号绑定换成 dead 纹理 ⇒ 下次 prepare 重建 SRB 内容
    destroyLin();
    destroyH();
}

// ══ ScrollBlit：滚动缓冲的末端（1:1 贴回 / 清透明）══════════════════════════
namespace {

constexpr int kScrollUboSize = 96;      // 6 × vec4，与顶点/片元 shader 的 std140 块一致

//   两条管线只差在 SRB（贴回采样环 / 清只写 0），几何完全一样 ⇒ 顶点 = 全屏四边形，
//   **位置由 p5 给**（`gpuscale.vert`）：矩形外不被光栅化，不用剪裁框。
QRhiGraphicsPipeline *newScrollPipe(QRhi *rhi, const char *name, const QShader &vs,
                                    const QShader &fs, QRhiRenderPassDescriptor *rp,
                                    QRhiShaderResourceBindings *srb)
{
    QRhiGraphicsPipeline *p = rhi->newGraphicsPipeline();
    p->setName(QByteArray(name));
    QRhiVertexInputLayout layout;
    layout.setBindings({ QRhiVertexInputBinding(2 * sizeof(float)) });
    layout.setAttributes({ QRhiVertexInputAttribute(0, 0, QRhiVertexInputAttribute::Float2, 0) });
    p->setShaderStages({ QRhiShaderStage(QRhiShaderStage::Vertex, vs),
                         QRhiShaderStage(QRhiShaderStage::Fragment, fs) });
    p->setVertexInputLayout(layout);
    p->setTopology(QRhiGraphicsPipeline::TriangleStrip);
    p->setCullMode(QRhiGraphicsPipeline::None);
    p->setDepthTest(false);
    p->setDepthWrite(false);
    p->setTargetBlends({ QRhiGraphicsPipeline::TargetBlend() });   // 不混合：逐字节覆盖
    p->setRenderPassDescriptor(rp);
    p->setShaderResourceBindings(srb);
    if (!p->create()) {                  // 改参数 + create = 隐式 destroy + create
        p->destroy();
        delete p;
        return nullptr;
    }
    return p;
}

} // namespace

ScrollBlit::ScrollBlit(QRhi *rhi)
    : m_rhi(rhi)
{
    if (!m_rhi) {
        m_err = QStringLiteral("QRhi is null");
        return;
    }
    m_vs = loadShader(QStringLiteral(":/gpuscale.vert.qsb"));
    m_fs = loadShader(QStringLiteral(":/gpuscale_scrollblit.frag.qsb"));
    if (!m_vs.isValid() || !m_fs.isValid()) {
        m_err = QStringLiteral("shader resource missing (was the scroll-blit frag qsb baked?)");
        return;
    }
    m_sampler = m_rhi->newSampler(QRhiSampler::Nearest, QRhiSampler::Nearest, QRhiSampler::None,
                                  QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge);
    m_sampler->setName(QByteArrayLiteral("gpuscale.scrollblit.sampler"));
    if (!m_sampler->create()) {
        m_err = QStringLiteral("sampler creation failed (scroll-blit)");
        return;
    }
    static const float kQuad[8] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    m_vbuf = m_rhi->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::VertexBuffer, sizeof(kQuad));
    m_vbuf->setName(QByteArrayLiteral("gpuscale.scrollblit.quad"));
    if (!m_vbuf->create()) {
        m_err = QStringLiteral("vertex buffer creation failed (scroll-blit)");
        return;
    }
    m_vbufPending = true;
    //   ★ 清那一趟用的是**同一份片元 shader**（mode=1），它的 SRB 里有一个采样绑定；
    //     如果绑的是环本身，就变成"同一趟里既当颜色附件又当采样源"，QRhi 会拒绝
    //     （日志：Texture ... used with different accesses within the same pass）。
    //     所以清这条管线绑一张 1×1 的占位纹理 —— 那个采样根本没被用到。
    m_dummy = m_rhi->newTexture(QRhiTexture::RGBA8, QSize(1, 1), 1);
    m_dummy->setName(QByteArrayLiteral("gpuscale.scrollblit.dummy"));
    if (!m_dummy->create()) {
        m_err = QStringLiteral("placeholder texture creation failed (scroll-blit)");
        return;
    }
}

ScrollBlit::~ScrollBlit()
{
    if (m_copyPipe) { m_copyPipe->destroy(); delete m_copyPipe; }
    if (m_copySrb) { m_copySrb->destroy(); delete m_copySrb; }
    if (m_copyUbo) { m_copyUbo->destroy(); delete m_copyUbo; }
    if (m_clearPipe) { m_clearPipe->destroy(); delete m_clearPipe; }
    for (ClearSlot &c : m_clear) {
        if (c.srb) { c.srb->destroy(); delete c.srb; }
        if (c.ubo) { c.ubo->destroy(); delete c.ubo; }
    }
    if (m_vbuf) { m_vbuf->destroy(); delete m_vbuf; }
    if (m_dummy) { m_dummy->destroy(); delete m_dummy; }
    if (m_sampler) { m_sampler->destroy(); delete m_sampler; }
}

void ScrollBlit::setBufferTexture(QRhiTexture *tex)
{
    if (tex == m_buf) return;
    m_buf = tex;
    m_srbDirty = true;
}

void ScrollBlit::uploadQuad(QRhiResourceUpdateBatch *r)
{
    //   ★ 四边形顶点只传一次 —— 漏了这一步的后果是**什么都不画**：
    //     Immutable 缓冲没填过就是全 0 ⇒ 4 个顶点退化成一个点，光栅化出 0 个像素。
    if (!m_vbufPending) return;
    static const float kQuad[8] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    r->uploadStaticBuffer(m_vbuf, 0, sizeof(kQuad), kQuad);
    m_vbufPending = false;
}

bool ScrollBlit::ensureCopy(QRhiRenderPassDescriptor *rp)
{
    if (!rp) {
        m_err = QStringLiteral("scroll-blit target has no render pass descriptor");
        return false;
    }
    if (!m_buf) {
        m_err = QStringLiteral("scroll buffer texture is not set");
        return false;
    }
    if (!m_copyUbo) {
        m_copyUbo = m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, kScrollUboSize);
        m_copyUbo->setName(QByteArrayLiteral("gpuscale.scrollblit.copy.ubo"));
        if (!m_copyUbo->create()) {
            m_err = QStringLiteral("uniform buffer creation failed (scroll-blit)");
            return false;
        }
    }
    if (!m_copySrb) {
        m_copySrb = m_rhi->newShaderResourceBindings();
        m_copySrb->setName(QByteArrayLiteral("gpuscale.scrollblit.copy.srb"));
    }
    if (m_srbDirty) {
        m_copySrb->destroy();
        QList<QRhiShaderResourceBinding> binds;
        binds << QRhiShaderResourceBinding::uniformBuffer(
            0, QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage,
            m_copyUbo, 0, kScrollUboSize);
        binds << QRhiShaderResourceBinding::sampledTexture(
            1, QRhiShaderResourceBinding::FragmentStage, m_buf, m_sampler);
        m_copySrb->setBindings(binds.cbegin(), binds.cend());
        if (!m_copySrb->create()) {
            m_err = QStringLiteral("shader resource bindings creation failed (scroll-blit)");
            return false;
        }
        m_srbDirty = false;              // 清那一趟不采样环，不受它影响
    }
    if (!m_copyPipe || m_copyRp != rp) {
        if (m_copyPipe) { m_copyPipe->destroy(); delete m_copyPipe; m_copyPipe = nullptr; }
        m_copyRp = rp;
        m_copyPipe = newScrollPipe(m_rhi, "gpuscale.pipe.scrollblit.copy", m_vs, m_fs, rp, m_copySrb);
        if (!m_copyPipe) {
            m_err = QStringLiteral("pipeline creation failed (scroll-blit copy)");
            return false;
        }
    }
    return true;
}

bool ScrollBlit::ensureClear(QRhiRenderPassDescriptor *rp)
{
    if (!rp) {
        m_err = QStringLiteral("scroll-blit target has no render pass descriptor");
        return false;
    }
    for (ClearSlot &c : m_clear) {
        if (!c.ubo) {
            c.ubo = m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, kScrollUboSize);
            c.ubo->setName(QByteArrayLiteral("gpuscale.scrollblit.clear.ubo"));
            if (!c.ubo->create()) {
                m_err = QStringLiteral("uniform buffer creation failed (scroll-blit clear)");
                return false;
            }
        }
        if (!c.srb) {
            c.srb = m_rhi->newShaderResourceBindings();
            c.srb->setName(QByteArrayLiteral("gpuscale.scrollblit.clear.srb"));
            QList<QRhiShaderResourceBinding> binds;
            binds << QRhiShaderResourceBinding::uniformBuffer(
                0, QRhiShaderResourceBinding::VertexStage | QRhiShaderResourceBinding::FragmentStage,
                c.ubo, 0, kScrollUboSize);
            binds << QRhiShaderResourceBinding::sampledTexture(
                1, QRhiShaderResourceBinding::FragmentStage, m_dummy, m_sampler);
            c.srb->setBindings(binds.cbegin(), binds.cend());
            if (!c.srb->create()) {
                m_err = QStringLiteral("shader resource bindings creation failed (scroll-blit clear)");
                return false;
            }
        }
    }
    if (!m_clearPipe || m_clearRp != rp) {
        if (m_clearPipe) { m_clearPipe->destroy(); delete m_clearPipe; m_clearPipe = nullptr; }
        m_clearRp = rp;
        m_clearPipe = newScrollPipe(m_rhi, "gpuscale.pipe.scrollblit.clear", m_vs, m_fs, rp,
                                    m_clear[0].srb);
        if (!m_clearPipe) {
            m_err = QStringLiteral("pipeline creation failed (scroll-blit clear)");
            return false;
        }
    }
    return true;
}

//   UBO 里只用到 p0/p1（贴回）/ p5（矩形）；其余清零。
static void packScrollUbo(float u[24], float p0x, float p0y, float p0z, float p0w, float targetH,
                          const QRectF &rectPx, const QSize &target)
{
    for (int i = 0; i < 24; ++i) u[i] = 0.0f;
    u[0] = p0x; u[1] = p0y; u[2] = p0z; u[3] = p0w;
    u[4] = targetH;
    //   目标矩形（归一化，**逻辑行从上往下**；顶点着色器负责翻 y）
    const float tw = float(qMax(1, target.width()));
    const float th = float(qMax(1, target.height()));
    u[20] = float(rectPx.left()) / tw;
    u[21] = float(rectPx.top()) / th;
    u[22] = float(rectPx.left() + rectPx.width()) / tw;
    u[23] = float(rectPx.top() + rectPx.height()) / th;
}

bool ScrollBlit::prepareCopy(QRhiCommandBuffer *cb, QRhiResourceUpdateBatch *rub,
                             QRhiRenderPassDescriptor *rp, const QSize &targetSize,
                             int ringRows, int rowShift, bool flipY)
{
    if (!m_err.isEmpty())
        return false;
    if (!ensureCopy(rp))
        return false;
    float u[24];
    packScrollUbo(u, float(rowShift), float(ringRows), flipY ? 1.0f : 0.0f, 0.0f,
                  float(targetSize.height()), QRectF(0, 0, targetSize.width(), targetSize.height()),
                  targetSize);
    QRhiResourceUpdateBatch *r = rub ? rub : m_rhi->nextResourceUpdateBatch();
    uploadQuad(r);
    r->updateDynamicBuffer(m_copyUbo, 0, kScrollUboSize, u);
    if (!rub)
        cb->resourceUpdate(r);
    m_copyTarget = targetSize;
    return true;
}

void ScrollBlit::drawCopy(QRhiCommandBuffer *cb)
{
    if (!m_copyPipe || !m_buf || m_copyTarget.isEmpty())
        return;
    cb->setViewport(QRhiViewport(0, 0, m_copyTarget.width(), m_copyTarget.height()));
    const QRhiCommandBuffer::VertexInput vi(m_vbuf, 0);
    cb->setGraphicsPipeline(m_copyPipe);
    cb->setShaderResources(m_copySrb);
    cb->setVertexInput(0, 1, &vi);
    cb->draw(4);
}

bool ScrollBlit::prepareClear(QRhiCommandBuffer *cb, QRhiResourceUpdateBatch *rub,
                              QRhiRenderPassDescriptor *rp, const QSize &ringSize,
                              const QVector<QRect> &rects)
{
    if (!m_err.isEmpty())
        return false;
    m_clearCount = 0;
    if (ringSize.isEmpty() || rects.isEmpty())
        return true;
    if (!ensureClear(rp))
        return false;
    if (rects.size() > kClearMax) {
        m_err = QStringLiteral("too many clear rects (%1 > %2)").arg(rects.size()).arg(kClearMax);
        return false;
    }
    QRhiResourceUpdateBatch *r = rub ? rub : m_rhi->nextResourceUpdateBatch();
    uploadQuad(r);
    for (int i = 0; i < rects.size(); ++i) {
        float u[24];
        //   mode = 1（片元输出全透明）；p5 = 这一块的矩形（逻辑行从上往下）
        packScrollUbo(u, 0.0f, float(ringSize.height()), 0.0f, 1.0f, 0.0f, rects[i], ringSize);
        r->updateDynamicBuffer(m_clear[i].ubo, 0, kScrollUboSize, u);
    }
    if (!rub)
        cb->resourceUpdate(r);
    m_clearTarget = ringSize;
    m_clearCount = rects.size();
    return true;
}

void ScrollBlit::drawClear(QRhiCommandBuffer *cb, int index)
{
    if (!m_clearPipe || index < 0 || index >= m_clearCount)
        return;
    cb->setViewport(QRhiViewport(0, 0, m_clearTarget.width(), m_clearTarget.height()));
    const QRhiCommandBuffer::VertexInput vi(m_vbuf, 0);
    cb->setGraphicsPipeline(m_clearPipe);
    cb->setShaderResources(m_clear[index].srb);
    cb->setVertexInput(0, 1, &vi);
    cb->draw(4);
}

Algorithm algorithmFromKey(const QString &key, Algorithm fallback)
{
    const QString k = key.trimmed().toLower();
    if (k == QLatin1String("nearest"))  return Algorithm::Nearest;
    if (k == QLatin1String("smooth"))   return Algorithm::Smooth;
    if (k == QLatin1String("bilinear")) return Algorithm::Bilinear;
    if (k == QLatin1String("bicubic"))  return Algorithm::Bicubic;
    if (k == QLatin1String("lanczos2")) return Algorithm::Lanczos2;
    if (k == QLatin1String("lanczos3")) return Algorithm::Lanczos3;
    return fallback;
}

} // namespace gpuscale
