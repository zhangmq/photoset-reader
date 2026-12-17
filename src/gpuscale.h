#pragma once

#include <QImage>
#include <QPointF>
#include <QSize>
#include <QString>
#include <QVector>

// QRhi / QShader（Qt 的私有包含路径；QQuickRhiItem 文档同样要求 link Qt6::GuiPrivate）
#include <QtGui/rhi/qrhi.h>
#include <QtGui/rhi/qshader.h>


// ══ 缩放：GPU 管线（产品路径的算法核心）+ 算法枚举（唯一表示）═════════════
//
//   ★ 2026-10-19：CPU 那条实现（`scaler::resize` 及其线性光 / 重采样内核）**已退休** ——
//     阅读画质走这条 GPU 管线；缩略图只要"能看"，用 Qt 平滑缩放。
//     ⇒ **算法参数（`Algorithm` / `Params` / 键与 UI 名）就在这里**（一份定义、一处实现）。
//     2026-10-20 用户定案：**选项收敛成 5 个一级算法**（见下方 `Algorithm`）——
//     不再有 quality/filter/lobes/B/C/antiring 这些正交旋钮；
//     其中 `Smooth` 由 Qt 的内置平滑缩放执行，**不在本管线里实现**。
//
// shader 数学（见 docs/research/12）：
//
//     ① 线性化（sRGB8 → 线性 float） → ② 水平趟 → ③ 垂直趟（+ anti-ringing 钳位）→ 线性→sRGB
//
// 三段各自一个 FBO，中间纹理 RGBA16F，输出 RGBA8。
//
// ## 为什么把「管线」与「Qt Quick 项」分开
//   `Pipeline` 只依赖 QRhi（不依赖 Qt Quick）；`GpuScalerItem`（QQuickRhiItem）与
//   离屏等价性对照（`gpuscalecheck.cpp`）都调用**同一个** `Pipeline` + 同一份 `Plan`，
//   所以「验过的」就是「产品跑的」——不是两份实现（AGENTS.md「算法单一事实源」）。
//
// ## 不缓存缩放结果（设计 13 §八）
//   中间纹理只是**一帧内的**工作区，不跨帧保存「上一帧的缩放结果」，也不按尺寸/参数缓存。
//   静态时 Qt Quick 不重绘 ⇒ 没有每帧成本；交互缩放/平移时参数每帧都变 ⇒ 缓存必然失效。
//
// ## 无锁
//   本文件不出现任何互斥量：源图由 GUI 线程持有，渲染线程在 QQuickRhiItem 的
//   `synchronize()`（GUI 线程被阻塞）里取走引用（QImage 隐式共享，零拷贝）。
namespace gpuscale {


// ══ 缩放算法：**6 个一级选项**（2026-10-20 定案 5 个；2026-12-11 加回 Bilinear）══
//
//   名字用社区常用英文名，不做中文翻译：Nearest / Smooth (Qt) / Bilinear / Bicubic / Lanczos 2 / Lanczos 3。
//   · 每个算法内部的核宽、色彩空间、是否抑制振铃**全部固定**——没有第二级参数、没有档位；
//   · "质量/效率两个变体"只落在 Lanczos 上（2 瓣 = 省 / 3 瓣 = 锐）；
//   · `Bilinear` 是 **GPU 上的 tent（2 抽头）兜底档**（2026-12-10 用户同意加回）：比 Nearest 好、
//     比 Bicubic 便宜，供弱 GPU / 高分辨率屏手动降档用。仍然**走线性光**（与其它内核同一条管线，
//     不是硬件的 sRGB 双线性）。
//   · `Smooth` **不由本模块实现**：它是 Qt 的内置平滑缩放（CPU），见 `CpuScalerItem`。
//     这里保留这个枚举值，只为让"当前是哪个算法"只有**一个表示**（设置 / UI / 日志同源）。
enum class Algorithm {
    Nearest = 0,    // 1 抽头、不线性化：整数倍 1:1 无损
    Smooth = 1,     // Qt 内置（缩小 box 面积平均 / 放大 bilinear，sRGB）—— GPU 管线不实现它
    Bicubic = 2,    // 双三次，a=-0.5（B=0 / C=0.5）
    Lanczos2 = 3,   // Lanczos 2 瓣：省
    Lanczos3 = 4,   // Lanczos 3 瓣 + anti-ringing：锐（默认）
    Bilinear = 5,   // tent 2 抽头（support 1.0，线性光）：兜底档，弱 GPU 手动降档
};

// 配置键（写进设置文件 / 日志）：nearest | smooth | bilinear | bicubic | lanczos2 | lanczos3
const char *algorithmKey(Algorithm a);
// UI 名（英文；只有 Smooth 带来源标注，因为它是唯一由 Qt 实现的）
const char *algorithmLabel(Algorithm a);
// 键 → 算法；不认识的值回退给 fallback（唯一映射，界面/配置都走这里）
Algorithm algorithmFromKey(const QString &key, Algorithm fallback = Algorithm::Lanczos3);
// 这条算法是否由 GPU 管线实现（Smooth = false → 走 CpuScalerItem）
inline bool usesGpu(Algorithm a) { return a != Algorithm::Smooth; }

// 算法参数：**只有一个字段**。核宽/色彩空间/抗振铃都由算法本身决定。
struct Params {
    Algorithm algorithm = Algorithm::Lanczos3;
};

// ── 视口适配：原始 / 适应窗口 / 适应宽度 / 适应高度（设计 13 §八）────────
//   ★ 2026-11-06 用户定："适应屏幕"改名"适应窗口" —— 装进去的是**窗口视口**，
//     不是显示器屏幕（用户切换窗口大小 / 全屏时，这个词才对得上行为）。
enum class Fit {
    Original,    // 原始大小（100%）
    Window,      // 适应窗口（整幅装进视口）
    FitWidth,    // 适应宽度
    FitHeight,   // 适应高度
};

// ══ 视图状态只有两个数：**zoom（绝对缩放比）+ pan（窗口偏移）** ══════════════════
//
//   ★ 2026-10-20 用户定案：**fit 不与 zoom/pan 共同作用** —— fit 只是**一条命令**：
//     选中某一档 ⇒ 算出对应的 zoom（pan 归 0）写进状态；之后渲染只认 zoom/pan。
//     否则"当前到底是几倍、偏移多少"说不清（fit 与 zoom 互相纠缠）。
//
//   单位一律**设备像素 / 源像素**：
//     · zoom = 1.0 ⇒ 一个源像素 = 一个设备像素（"原始大小"）
//     · 完整尺寸 full = round(src × zoom)；视口比 full 小时，窗口偏移 pan ∈ [0, full-视口]

// fit 命令 → 绝对缩放比（这条命令唯一的出口）
qreal zoomForFit(const QSize &src, const QSize &viewport, Fit fit);

// ── 以视口内某点为锚点的缩放：返回**新的 pan**（设备像素）──
//   `anchor` 是视口内坐标（设备像素，鼠标位置）。语义：缩放前后，锚点下面的**内容点**不动。
//   两种情形都覆盖：
//     · 完整尺寸 > 视口 ⇒ 窗口可平移，pan ∈ [0, 完整-视口]；
//     · 完整尺寸 ≤ 视口 ⇒ 内容居中（等价于负偏移 -(视口-完整)/2），此时 pan 恒为 0。
//   只做几何，不读任何状态（UiModel 与将来的触控缩放共用）。
QPointF panForAnchoredZoom(const QSize &src, const QSize &viewport,
                           qreal oldZoom, qreal newZoom, qreal panX, qreal panY,
                           qreal anchorX, qreal anchorY);

// ── 一次渲染的参数计划（**唯一事实源**）────────────────────────────────
//   `full` 决定缩放比与核宽（← pan 不许改变采样），`dst` 是本次真正渲染出来的可见区域。
struct Plan {
    Params params;
    QSize src;                       // 源图像素尺寸
    QSize full;                      // 完整缩放后尺寸（scale = src/full）
    QSize dst;                       // 本次渲染尺寸 = min(full - off, 视口)，窗口模式下 = 视口
    //   这一张画在渲染目标的**哪一块**（物理像素，左闭右开）—— 就是用户说的"目标矩形"。
    //   空 = 整块 dst（页模式的单张路径）。多头共用一个目标时（双幅并排 / 条漫列居中），
    //   末端那一趟用它设 viewport：矩形外根本不会被光栅化（不是裁剪，是"画在哪"）。
    QRect dstRect;

    // 可见窗口在 full 中的起点（输出像素）。
    //   ★ 窗口模式下 **offY 可以是负数**（图的顶边在渲染目标内部）⇒ 末端 V 趟把
    //     `条目行 = 输出行 + offY` 落在 [0, full) 之外的像素 discard 掉。页模式下
    //     offY ≥ 0 且 offY + dst.h ≤ full.h，那条判断永不成立（行为与以前逐字相同）。
    int   offX = 0, offY = 0;
    // ── 源行带：只有 [srcBandY, srcBandY + srcBandH) 这些**源行**参与本次渲染 ──
    //   ★ 2026-12-09 用户："落到屏幕上的像素最多只有屏幕像素所对应的显存"。
    //     中间纹理（线性化 / H 趟 / AR min-max）以前按**整幅源高**分配：
    //     一条 800×12000 的条漫切片在 3840 宽的窗口下要 3840×12000×8B×3 ≈ 1.1 GB，
    //     而真正会落到屏幕上的只有窗口那一段。带 = 可见输出行对应的源行 + 核支撑 + 余量。
    //   ⇒ 好性质：**每个槽位只为自己真正露出的那一段付显存**，
    //     所以"所有槽位加起来"就是一块屏幕（不需要共享池）。
    //   ★ 精确的"源像素 / 输出像素"（= 1/scale，来自模型，**不是** src/full 推出来的）。
    //     采样位置 `center = (j + 0.5) * ratio - 0.5` 用它：`full` 是布局给的框，
    //     拿 `src/full` 反推等于把布局的取整灌进采样器。
    float srcPerDstX = 0, srcPerDstY = 0;
    int   srcBandY = 0;              // 行带起点（源行）
    int   srcBandH = 0;              // 行带行数（0 = 整幅）
    //   ── 分块（tile，2026-12-17）────────────────────────────────────────
    //   `full` = 这个 tile **拥有**的输出区尺寸；`dst` = 本次真正渲染的可见片；
    //   `dstRect` = 可见片在 tile 自己的 `dst` 里的局部矩形（分块走 0..dst）；
    //   `src` = 带着核支撑余量的源 tile 纹理；`srcBandY/H` 是这整个源 tile。
    //   `tileBaseSrc / tileBaseFull / tileOutOrigin / tileTexOrigin` 只用于
    //   CPU 抽头边界：按**整图**的 `(src/full)` 在整图输出坐标里算，再减去
    //   tile 的源原点。采样坐标由 `srcShift` 平移到 tile 纹理内。
    //   非 tile/crop 计划这些字段保持空/零，行为与以前逐字一致。
    bool  tile = false;
    //   ── 源裁剪（crop，2026-12-17；条漫水平源条带）──────────────────────
    //   与 tile 用同一套 `tileBaseSrc/Full`、`tileOutOrigin`、`tileTexOrigin`、
    //   `srcShift` 和抽头边界/采样平移，但**不**改变目标坐标/翻转原点：
    //   条漫仍以整个 ring 为目标、按 `dstRect` 画到环里自己的行带。
    //   `src` 是裁剪后的源条带；`full/dst/offX/offY` 保持整条目的几何。
    bool  crop = false;
    QSize tileBaseSrc;
    QSize tileBaseFull;
    QPoint tileOutOrigin;            // 本 tile 的 (0,0) 在整图输出里的坐标
    QPoint tileTexOrigin;            // 源纹理 tile (0,0) 在整图解码纹理里的坐标
    float srcShiftX = 0, srcShiftY = 0;
    QRect targetRect;                 // 本 tile 在真实渲染目标里的位置（tile 专用）
    int   targetH = 0;                // 真实渲染目标总高（tile 的 V 趟翻转/原点用）
    //   行带档高按"**一屏等效高**"算用的参考高（0 = 用 `dst.height()`）。
    //   ★ 这是**行带策略**的一部分，归 gpuscale：整屏路径 = 视口高；滚动缓冲的条带沿用
    //     条目那个基准计划的值（缓冲高 = 2 屏，拿它当基准会把档高放大一倍、中间纹理变胖）。
    int   bandRefH = 0;
    // 目标矩形在渲染目标里的**行**范围（设备像素，左闭右开）。
    //   由 `ImagePlacement::dstRect` 给出；页模式 = [0, dst.height())（= 整块都画）。
    //   shader 用它把"目标矩形以外"的像素丢弃 —— 相邻条目的源矩形被裁到可见部分后，
    //   谁也不许画到别人那一行上去（否则后画的槽位会盖住前一条）。
    int   filterIdx = 0;             // 0=lanczos 1=box 2=mitchell 3=nearest 4=tent(bilinear)
    int   lobes = 3;
    float mB = 1.0f / 3.0f;
    float mC = 1.0f / 3.0f;
    float antiring = 1.0f;
    float fscaleX = 1.0f, fscaleY = 1.0f;
    float radiusX = 3.0f, radiusY = 3.0f;
    bool  useAR = false;             // quality == Best（三附件 H 趟 + V 趟钳位）
    bool  useLinearize = true;       // mode == Nearest 时为 false（像素完美：不来回转换色彩空间）

    //   目标矩形为空 = 这一张没有可画的地方（没有图 / 没有可见段）⇒ 不是有效计划
    bool valid() const { return !src.isEmpty() && !dst.isEmpty() && !full.isEmpty()
                                && !dstRect.isEmpty()
                                && (!tile || !targetRect.isEmpty()); }
    bool operator==(const Plan &o) const;
    bool operator!=(const Plan &o) const { return !(*this == o); }
};

// 由「源尺寸 + 视口 + zoom/pan + 算法」算出一次渲染的完整计划（**没有 fit**）
Plan makePlan(const QSize &src, const QSize &viewport, qreal zoom,
              qreal panX, qreal panY, const Params &p);

// ── 一次渲染 = 「源矩形 → 目标矩形」（用户 2026-12-09 定的算法）──────────────
//
//   用户原话："正确的算法是：1. 基于 index、offset 和当前缩放算落到屏幕的每张图的缩放、
//   原图 rect 和目标 rect；2. 将原图 rect 的内容按照缩放算法输出，映射到目标 rect。"
//
//   ★ 命名：就叫 **ImagePlacement**（"一张图落在哪" = 缩放 + 原图矩形 + 目标矩形）。
//     **不要**用 tile —— 项目里 tile 指"巨幅图分块渲染"，是**非目标**；
//     也不要用 slice（那是造出来的词，用户不认识）。
//
//   ⇒ **几何归模型**：由 (index, offset, 缩放) 算出每个可见条目的三样东西；
//     **渲染只认这三样**：源矩形里的内容按算法重采样，落进目标矩形。
//   `ImagePlacement` 就是这三个数（渲染侧不再出现 zoom / pan / "窗口模式" 这类说法）。
//   用户给的口径（webtoon）：`scale` 是**相对屏幕宽度**算的，单位一律**屏幕物理像素** ——
//   原图宽 7000、屏宽（物理）3840、倍率 0.5 ⇒ scale = 3840 × 0.5 / 7000 = 0.2743，
//   即"每个源像素占多少屏幕物理像素"。目标矩形的高 = srcRect.h × scale。
struct ImagePlacement {
    QRect  srcRect;      // 源像素矩形：要取的那一块（**已裁到可见部分**，整数边界）
    QRect  dstRect;      // **渲染目标坐标**（设备像素，左闭右开）：落到哪几行/哪几列
    qreal  scale = 1.0;  // 源→目标缩放（设备像素 / 源像素，两轴一致）
    //   ── 几何由**模型**给死，渲染侧不再 ceil/round（用户 2026-12-09 定的稳定解）──
    //   `full` = 这一条的整幅（= 框）尺寸（设备像素）。框高是"两条顶边相减"的结果，
    //   渲染侧不许再按 源×缩放 取整 —— 那样 n 条会累积 n 像素错位，就是 1px 问题的来源。
    QSize  full;
    //   `off` = 整幅 (0,0) 在画布里的位置（设备像素，可负）= 采样原点：
    //   整幅行 = 画布行 + off.y()，整幅列 = 画布列 + off.x()。
    QPoint off;
    bool valid() const { return !srcRect.isEmpty() && !dstRect.isEmpty() && scale > 0
                                && !full.isEmpty(); }
};

// `targetSize` = 渲染目标（QQuickRhiItem 的颜色缓冲 / 离屏纹理）尺寸。
//   dst = targetSize（**整块**都是可渲染范围）；可见性由 `dstRect` + shader 的 discard 表达。
//   行带 = `srcRect` 的行（+ 核支撑余量）⇒ 中间纹理只按这一条带分配（见 Plan::srcBandY）。
Plan makePlacementPlan(const QSize &srcSize, const QSize &targetSize, const ImagePlacement &im,
                   const Params &p);

//   ── 分块计划（2026-12-17）─────────────────────────────────────────────
//   从整图 `whole` 派生一个输出 tile：
//     · `tileSrc` = 从整图解码纹理里裁出的**源 tile**（含核支撑余量）
//     · `ownedOut` = 这个 tile 负责的整图输出格子尺寸
//     · `visSize` / `visLocal` = 真正落到屏上的那一片（tile 输出局部坐标/尺寸）
//     · `outOrigin` = owned 格子左上角在整图输出里的坐标
//     · `texOrigin` = tileSrc 左上角在整图解码纹理里的坐标
//   采样比例、核/AR/fscale 沿用 `whole`；源/输出口径只在整图里算一次。
//   每个输出像素恰好属于一个 tile；tile 之间不重叠、不遗漏。
Plan makeTilePlan(const Plan &whole, const QSize &tileSrc, const QSize &ownedOut,
                  const QSize &visSize, const QPoint &visLocal,
                  const QPoint &outOrigin, const QPoint &texOrigin,
                  const QRect &targetRect);

//   ── 分块几何（唯一事实源）──────────────────────────────────────────────
//   按整图 `whole` 与真实渲染目标尺寸，返回所有与可见区相交的源/输出 tile。
//   规则格子锚在整图输出原点，每格输出像素只属于一个 tile；源纹理带核余量，
//   每边不超过 `maxTextureSize`。调用方只负责：按 `srcRect` 取图、上传、按
//   `plan.targetRect` 设 viewport 画。测试也直接验证这里，渲染侧不再另算一份。
struct TileSpec {
    Plan   plan;
    QRect  srcRect;                  // 这个 tile 在整图解码纹理里的源矩形
};
QVector<TileSpec> makeTilePlans(const Plan &whole, const QSize &targetSize,
                                int maxTextureSize);

//   ── 条漫水平源条带（2026-12-17）────────────────────────────────────────
//   输入 `base` = makeItemPlan(整图纹理, 整幅, 列左边界, exact 比例, …)。
//   按**列宽 × 源行**切源纹理（每块 ≤1024 源行、宽度 = 整列宽），输出仍映射到
//   `targetSize`（ring）里 `dstRect` 指定的环行。每条的输出行/环行/源行换算与
//   `makeStripPlan` 同口径；调用方只需上传 `srcRect`、按 `plan` 画。
//   `docA..docB` 是文档行；返回的每段都落在同一个 ring 行区间内。
struct WtStripGeom {
    Plan   plan;
    QRect  srcRect;                  // 源条带（x = 0, 宽 = 整图纹理宽；y 为源行）
    qint64 docA = 0, docB = 0;       // 文档行（供 drawn 记账）
    int    slotA = 0;                // docA 在 ring 里的槽行
};
QVector<WtStripGeom> makeWtStripPlans(const Plan &base, const QSize &targetSize,
                                      qint64 itemDocTop, qint64 docA, qint64 docB,
                                      int maxSourceRows, int maxTextureSize);

//   把"源几何口径"的 placement 换成"纹理口径"。
//   纹理可能是降采样图：只改 srcRect / scale；
//   full / off / dstRect 是模型算好的设备几何，保持不动。
//   ★ scale 必须从"设备/源"换成"设备/纹理"（源→纹理会缩小），
//     否则渲染侧的 srcPerDst 按源像素步进 ⇒ 采样越出纹理（黑）。
ImagePlacement placementForTexture(const ImagePlacement &sourcePlacement,
                                   const QSize &sourceSize, const QSize &textureSize);


// ── 每趟的 uniform（**单一事实源**：产品管线与离屏自检都用这一个）──────────
//   与 shader 的 std140 块一致：p0=(filter,axis,outN,inN) p1=(fscale,radius,encode,lobes)
//   p2=(mitchellB,mitchellC,antiring,outOffset) p3=(flipY,axisSize,-,-)
//   p4=(rowOff,rowSpan,texN,-) ← 源行带
//
//   ★ flipY / axisSize 是**跨后端朝向**的关键（有证据，不是猜的）：
//     我们的管线把「图像第 0 行」写进**纹理行 0**（QImage 原样上传 + 用 gl_FragCoord 推索引），
//     而 QQuickRhiItem 合成时按后端选 UV 变换（qquickrhiitem.cpp）：
//       isYUpInFramebuffer() 为真（OpenGL）→ 默认 mirrorVertically=false 时**镜像 UV**
//                             为假（Vulkan/D3D/Metal）→ 不镜像
//     于是 GL 上「item 顶」取的是纹理**最后一行** ⇒ 垂直趟必须把索引翻过来，
//     否则 GL 上画面上下颠倒（Vulkan 等则不需要翻）。
//     ⇒ flipY = rhi->isYUpInFramebuffer()；axisSize = 本趟渲染目标沿该轴的像素数。
struct PassUniforms {
    float filter = 0, axis = 0, outN = 0, inN = 0;
    float fscale = 1, radius = 1, encode = 0, lobes = 3;
    float mB = 1.0f / 3.0f, mC = 1.0f / 3.0f, antiring = 0, outOffset = 0;
    float flipY = 0, axisSize = 0;
    //   ★ p4 = 源行带（2026-12-09）：本趟在**源行**方向的坐标换算。
    //     线性化 / 水平趟：`uv.y = (rowOff + vUv.y * rowSpan) / texN`
    //     垂直趟：        `uv.y = (k - rowOff + 0.5) / texN`（k = 绝对源行索引）
    //   线性化通路把行带也做成了纹理 ⇒ `rowOff = 0, texN = 带高`（1:1）；
    //   像素完美通路（不线性化）直接采样源纹理 ⇒ `rowOff = bandY, texN = 源高`。
    float ratio = 0;                 // 源像素/输出像素（精确值；0 = 退回 inN/outN）
    //   ★ 分块扩展（2026-12-17）：复用 p3.w / p4.w，旧值本来就是 0。
    //     p3.w = 4×目标原点行 + 2×(是否 crop) + (是否 tile)；p4.w = 源采样平移（当前轴）。
    //     非 tile/crop 时为 0 ⇒ 旧行为逐字不变。
    float targetFlags = 0, srcShift = 0;
    float rowOff = 0, rowSpan = 1, texN = 1;
    //   ★ p5 = **目标矩形**（归一化到渲染目标：x0,y0,x1,y1）。顶点 shader 用它把四边形
    //     铺成"这一张该占的那块"⇒ 矩形外的像素不被光栅化（不用 discard / scissor）。
    float rectX0 = 0, rectY0 = 0, rectX1 = 1, rectY1 = 1;
    void pack(float out[24]) const;
};

// pass: 0 = 线性化、1 = 水平趟、2 = 垂直趟（与 Pipeline::render 的趟序一致）
//   ★ `linTexH` / `hTexH` = 中间纹理**实际分配**的高度（管线里只增不减，见 growOrKeep）。
//     归一化必须按它们，而不是按 `plan.srcBandH` —— 按行带归一化会把画面**纵向拉伸**
//     （2026-12-09 用户报的"缩放不对"正是这条）。
PassUniforms passUniformsFor(const Plan &plan, int pass, bool flipY, int linTexH, int hTexH,
                             int linTexW, int hTexW);

// ── 抽头边界（lo/hi）**由 CPU 算好**，GPU 只读 ─────────────────────────────
//   ★ 为什么不能让 shader 自己算（2026-10-12 真机实测，NVIDIA 615.78.08）：
//     （原本与 CPU 参照实现逐字对齐；CPU 那条 2026-10-19 已退休）：
//       center = (i+0.5)*scale-0.5; lo = max(floor(center-radius+0.5),0);
//       hi = min(ceil(center+radius-0.5), srcN-1)
//     GPU 用 **float** 算同一条式子时，**整数倍缩放**会让边界参数恰好落在整数上
//     （center=2i+0.5、radius=1.0 ⇒ 两个边界参数都恰是整数），任何 1 ulp 的差异都会
//     把抽头范围多算/少算一个：
//       · box：每个抽头权重都是 1 ⇒ 结果直接变（真机 2.65/18.72%，max127）
//       · anti-ringing：min/max 邻域变 ⇒ 个别像素被钳到不同值（真机 0.05%，max31/53）
//       · 非 AR 的 Lanczos/Mitchell：边界处权重恰好 0 ⇒ 看不出来（真机通过）
//     ⇒ 边界一律由 CPU 用 double 算好（与 buildTaps 同式），shader 只 texelFetch。
//   `startOut` / `count` = 要算的是**完整输出**里 [startOut, startOut+count) 这段（= 可见窗口），
//   这样纹理尺寸只跟**一屏**有关（放大到 8× 时 full 可能有几万像素，超过最大纹理尺寸）。
//   返回 count × RGBA32F（每个可见输出索引一个 texel：(lo, hi, 0, 0)）。
QByteArray tapBoundsBytes(int srcN, int fullN, int startOut, int count,
                          const Params &p, bool nearest);

// ── QRhi 三段管线 ─────────────────────────────────────────────────────
class Pipeline
{
public:
    explicit Pipeline(QRhi *rhi);
    ~Pipeline();

    bool isValid() const { return m_err.isEmpty(); }   // 构造期致命错误
    QString error() const { return m_err.isEmpty() ? m_lastErr : m_err; }

    // 源图（隐式共享；真正上传发生在下一次 render）
    void setSourceImage(const QImage &img);
    QImage sourceImage() const { return m_src; }
    QSize sourceSize() const { return m_srcSize; }

    // finalRT == nullptr → 画进内部输出纹理（离屏对照用，可从 outputTexture() 回读）
    // finalRT != nullptr → 最后一趟直接画进它（尺寸必须 == plan.dst；QQuickRhiItem 走这条）
    // readback != nullptr 时，最后一趟的 endPass 里顺带把输出纹理读回（Qt 文档的离屏示例同款做法）
    bool render(QRhiCommandBuffer *cb, QRhiResourceUpdateBatch *rub, const Plan &plan,
                QRhiRenderTarget *finalRT = nullptr, QRhiReadbackResult *readback = nullptr);

    // ── 保留模式组件的两段式（2026-12-09）：N 张图先各跑 线性化+H，再一次 pass 全画 ──
    //   `prepare()` 不收 finalRT：目标由调用方 begin（这样 N 张只清一次屏）。
    bool prepare(QRhiCommandBuffer *cb, QRhiResourceUpdateBatch *rub, const Plan &plan,
                 QRhiRenderPassDescriptor *finalRp);
    //   末端那趟：四边形按 `Plan::dstRect` 铺（见顶点 shader），viewport = 整个渲染目标。
    //   ★ 位置**只**由几何（四边形）决定，不用剪裁框：矩形外的像素根本不会被光栅化。
    void drawFinal(QRhiCommandBuffer *cb);

    // ── 源纹理由**外部**给（渲染器维护的源纹理池，2026-12-09）──────────────
    //   ★ 为什么不再自己上传：一张 8K 一上传就是 127 MB / ~50 ms，而"这张图还会不会再看到"
    //     只有渲染器知道（屏上 + 屏外预取 + 屏后延迟卸载）。管线只管**用**，
    //     谁持有、什么时候传、什么时候卸，全在渲染器。
    //   `size` = 源图像素尺寸；同一个 `tex` 可以连续多帧复用（不重复 set）。
    //   `key` = 纹理**内容**的标识（源图池给的 `QImage::cacheKey()`）：指针可能被
    //   释放后重用，光比指针会把"新纹理恰好拿到旧地址"当成同一张图（行带缓存键用）。
    void setSourceTexture(QRhiTexture *tex, const QSize &size, quint64 key = 0);
    void clearSourceTexture();

    //   把渲染目标清成**全透明**（预乘 0,0,0,0）。没有内容可画时必须调它 ——
    //   否则颜色缓冲里留着上一帧（条漫的整窗项叠在一起就是鬼影）。
    void clear(QRhiCommandBuffer *cb, QRhiRenderTarget *rt);

    QRhiTexture *outputTexture() const { return m_outTex; }
    QRhiRenderTarget *outputRenderTarget() const { return m_rtOut; }
    QSize outputSize() const { return m_outSize; }

    // 诊断：本次 render 实际做了哪些趟（日志/自检用）
    QString lastPassLog() const { return m_passLog; }
    //   本次 prepare 是否**重烘**了行带（false = 行带内容与上一次相同，直接复用）。
    bool bandRefilled() const { return m_bandRefilled; }
    //   诊断（2026-12-11）：本管线当前持有的**工作纹理**字节数（lin/H×3/out/bounds/自传源）。
    //   ★ 不含 QRhi pipeline / SRB / UBO / 顶点缓冲（很小），也不含外部源纹理。
    qint64 textureBytes() const;

    //   释放**工作纹理**（lin/H 及其 FBO），保留 QRhi 管线 / SRB / UBO / 1×1 模板。
    //   用途（2026-12-11）：切到条漫后页模式不再画 ⇒ 把这部分显存还掉；回页模式时
    //   `prepare()` 按需重建（行带缓存随纹理一起作废 ⇒ 第一帧会重烘，切模式的已知代价）。
    void releaseWorkingTextures();

    // 中间纹理（诊断/显存核算用）
    QSize linearTextureSize() const { return m_linSize; }
    QSize hTextureSize() const { return m_hSize; }
    bool  hArActive() const { return m_hAr; }

private:
    bool ensureSource(QRhiResourceUpdateBatch *rub);   // 外部给源纹理时只做校验
    bool ensureTargets(const Plan &plan, bool needOwnOut);
    bool ensureBindings(bool useLin, QRhiRenderPassDescriptor *finalRp);
    bool ensurePipelines(QRhiRenderPassDescriptor *finalRp);
    // 最后一趟（→ RGBA8）的管线必须与**调用方给的渲染目标**附件结构一致
    //   （QQuickRhiItem 的自动 RT 带 depth-stencil，离屏自检的不带；GL 的
    //    isCompatible 恒真，但 Vulkan/D3D/Metal 会按 serializedFormat 真比对）
    bool ensureFinalPipelines(QRhiRenderPassDescriptor *rp);
    void invalidateSrbs();   // 只标脏：SRB 对象被管线持有，绝不销毁换对象
    void destroyBounds();
    void destroyLin();
    void destroyH();
    void destroyOut();
    void releaseAll();

    QRhi *m_rhi = nullptr;
    QString m_err;        // 致命（构造/资源创建）
    QString m_lastErr;    // 最近一次 render 的错误（每次 render 清空）
    QString m_passLog;
    float m_uboScratch[24] = {};
    bool  m_lastAr = false;       // 最近一次 prepare 的算法是否带 anti-ringing（drawFinal 用）

    // shader（qsb 烘焙产物，编译期进资源）与管线
    QShader m_vs, m_fsLin, m_fsRes, m_fsArH, m_fsArV;
    QRhiGraphicsPipeline *m_pLin = nullptr;    // → RGBA16F ×1
    QRhiGraphicsPipeline *m_pResH = nullptr;   // → RGBA16F ×1
    QRhiGraphicsPipeline *m_pResV = nullptr;   // → RGBA8   ×1
    QRhiGraphicsPipeline *m_pArH = nullptr;    // → RGBA16F ×3
    QRhiGraphicsPipeline *m_pArV = nullptr;    // → RGBA8   ×1
    QRhiSampler *m_sampler = nullptr;
    QRhiBuffer *m_vbuf = nullptr;
    bool m_vbufPending = true;
    QRhiBuffer *m_uboLin = nullptr;
    QRhiBuffer *m_uboResH = nullptr;
    QRhiBuffer *m_uboResV = nullptr;
    QRhiBuffer *m_uboArH = nullptr;
    QRhiBuffer *m_uboArV = nullptr;
    QRhiShaderResourceBindings *m_srbLin = nullptr;
    QRhiShaderResourceBindings *m_srbResH = nullptr;
    QRhiShaderResourceBindings *m_srbResV = nullptr;
    QRhiShaderResourceBindings *m_srbArH = nullptr;
    QRhiShaderResourceBindings *m_srbArV = nullptr;
    bool m_srbDirty = true;
    bool m_srbUseLin = true;      // H 趟的输入纹理：true = 线性化纹理，false = 源纹理（nearest 通路）

    // 管线模板（1×1 的三种附件组合）：管线一旦建好就与具体尺寸无关
    QRhiTexture *m_tpl16 = nullptr;
    QRhiTexture *m_tpl16b = nullptr;
    QRhiTexture *m_tpl16c = nullptr;
    QRhiTexture *m_tpl8 = nullptr;
    QRhiTextureRenderTarget *m_tplRt16 = nullptr;
    QRhiTextureRenderTarget *m_tplRt3 = nullptr;
    QRhiTextureRenderTarget *m_tplRt8 = nullptr;
    QRhiRenderPassDescriptor *m_finalRp = nullptr;
    QRhiRenderPassDescriptor *m_tplRp16 = nullptr;
    QRhiRenderPassDescriptor *m_tplRp3 = nullptr;
    QRhiRenderPassDescriptor *m_tplRp8 = nullptr;

    // 纹理 / 渲染目标（尺寸驱动，尺寸不变就复用）
    QRhiTexture *m_srcTex = nullptr;
    QSize m_srcTexSize;
    quint64 m_srcKey = 0;         // 外部纹理的内容标识（池给的 cacheKey）
    QImage m_src;
    QSize m_srcSize;
    quint64 m_srcGen = 0;
    QRhiTexture::Format m_srcFmt = QRhiTexture::RGBA8;
    quint64 m_uploadedGen = ~0ull;

    QRhiTexture *m_linTex = nullptr;
    QRhiTextureRenderTarget *m_rtLin = nullptr;
    QSize m_linSize;

    QRhiTexture *m_hTex = nullptr;
    QRhiTexture *m_hMinTex = nullptr;
    QRhiTexture *m_hMaxTex = nullptr;
    QRhiTextureRenderTarget *m_rtH = nullptr;
    QRhiTextureRenderTarget *m_rtHAr = nullptr;
    QSize m_hSize;
    bool m_hAr = false;


    QRhiTexture *m_outTex = nullptr;
    QRhiTextureRenderTarget *m_rtOut = nullptr;
    QSize m_outSize;

    //   源纹理是否外部给的（外部给的时候**不**创建/销毁/上传）
    bool m_srcExternal = false;

    // 抽头边界纹理（H 轴 full.w 个 texel、V 轴 full.h 个；只在 src/full/核 变化时重建）
    struct BoundsKey {
        QSize src, full, dst;
        int offX = 0, offY = 0;
        int filterIdx = 0, lobes = 3;
        bool nearest = false;
        bool tile = false;
        bool crop = false;
        QSize baseSrc, baseFull;
        QPoint outOrigin, texOrigin;
        bool operator==(const BoundsKey &o) const
        {
            return src == o.src && full == o.full && dst == o.dst && offX == o.offX && offY == o.offY
                   && filterIdx == o.filterIdx && lobes == o.lobes && nearest == o.nearest
                   && tile == o.tile && crop == o.crop
                   && baseSrc == o.baseSrc && baseFull == o.baseFull
                   && outOrigin == o.outOrigin && texOrigin == o.texOrigin;
        }
    };
    QRhiTexture *m_boundsH = nullptr;
    QRhiTexture *m_boundsV = nullptr;
    BoundsKey m_boundsKey;
    bool m_boundsValid = false;
    bool m_boundsUploaded = false;

    //   行带内容键（2026-12-10）：线性化 / H 两趟的输入**只**由这些量决定 ——
    //   源图内容、行带在源里的位置与高度、整幅与目标几何、核参数、AR 开关。
    //   滚动时只有 `offY` 变（采样原点），这三样都不变 ⇒ 两趟**不必重跑**。
    //   ★ 以前没有这一步：每一帧都把整条行带重新线性化 + 重新做 H 趟
    //     （7 900×4 600 的带 ≈ 700 MB/张/帧，3~4 张 ⇒ 每帧 2 GB 写入），
    //     而结果与上一帧逐字节相同 —— 纯浪费，还是"分配/销毁纹理"之外的第二个抖动源。
    struct BandKey {
        quint64 srcId = 0;        // 源纹理内容（外部：cacheKey；自建：m_srcGen）
        QSize src, full, dst;
        int hLeft = 0, hWidth = 0;   // H 趟 viewport（目标列）；**不含 dstRect 的行范围** ——
                                     // 行范围每帧都在动，而 H 趟每次都写满整条行带
        int bandY = 0, bandH = 0, offX = 0;
        int filterIdx = -1, lobes = 0;
        float mB = 0, mC = 0, antiring = 0;
        bool ar = false, lin = true;
        bool tile = false;
        bool crop = false;
        QSize baseSrc, baseFull;
        QPoint outOrigin, texOrigin;
        float srcPerDstX = 0, srcShiftX = 0;
        bool operator==(const BandKey &o) const
        {
            return srcId == o.srcId && src == o.src && full == o.full && dst == o.dst
                   && hLeft == o.hLeft && hWidth == o.hWidth
                   && bandY == o.bandY && bandH == o.bandH
                   && offX == o.offX && filterIdx == o.filterIdx && lobes == o.lobes
                   && mB == o.mB && mC == o.mC && antiring == o.antiring && ar == o.ar
                   && lin == o.lin && tile == o.tile && crop == o.crop
                   && baseSrc == o.baseSrc
                   && baseFull == o.baseFull && outOrigin == o.outOrigin
                   && texOrigin == o.texOrigin && srcPerDstX == o.srcPerDstX
                   && srcShiftX == o.srcShiftX;
        }
    };
    BandKey m_bandKey;
    bool m_bandValid = false;      // 行带纹理里是 m_bandKey 那份内容
    bool m_bandRefilled = false;   // 本次 prepare 是否重烘了行带（诊断）
};

// ── 条漫：条目的**基准计划**（没有可见窗口，只有"这一条在文档里长什么样"）──
//   由模型给的 `CanvasItem` 原样填进来：源尺寸、采样几何（= 列宽 × 框高）、列左边界、
//   精确比例。渲染侧的 `offX = −colX`（水平趟的目标列口径）也只在这里建立。
Plan makeItemPlan(const QSize &src, const QSize &full, int colX, float srcPerDst,
                  int bandRefH, const Params &p);

// ── 条带计划（滚动缓冲的补边）─────────────────────────────────────────────
//   把 `base` 这条图的**文档行 [docA, docB)** 画进 `targetSize`（= 持久环缓冲）里
//   `slotA` 那几行（环的**逻辑行**，从上往下）。
//
//   与整屏路径**同一个核、同一套参数**（fscale/radius/filter/AR/线性化/精确 srcPerDst），
//   唯一的差别是"这一次要算哪几行"和"画到目标的哪一块" ⇒ 与整屏重算**逐像素一致**。
//   `targetSize` 用环的尺寸（宽 = 画布宽、高 = 环行数）：垂直趟的 `axisSize` 与抽头边界
//   纹理都按它，行索引 = 环行。
//
//   ★★ **文档行 → 输出行 → 环行**的换算只在这里发生（`docA − itemDocTop`、`j0 − slotA`、
//      目标矩形 `(colX, slotA, 列宽, len)`）。调用方一个偏移量都不许自己算 ——
//      上一版错位/连续色条全部来自"两处各算一遍"。
Plan makeStripPlan(const Plan &base, const QSize &targetSize, qint64 itemDocTop,
                   qint64 docA, qint64 docB, int slotA);

// ── 条漫滚动缓冲的几何（**唯一**策略定义，快照生产方与渲染节点都调这里）──────
//   环高 = 2 屏（视口 1 屏 + 上 0.5 + 下 0.5）；need = [scroll − 0.5 屏, scroll + 1.5 屏)
//   （顶边钳在文档第 0 行）。need 的长度 ≤ 环高 —— 这是"平移 + 只补新露出的一条"的前提。
struct DocRange { qint64 a = 0, b = 0; };
inline int     webtoonRingRows(int winH) { return 2 * (winH > 0 ? winH : 1); }
DocRange       webtoonNeed(qint64 scrollPx, int winH);

//   行带档高（**源行**）：一屏在源图里占多少行的四分之一，向上取整到 128，夹 [128, 4096]。
//   ★ 与 `planCore` 内部那条公式同源（那里也只调这一个）。行带**起点**按它对到档边界上
//     ⇒ 条带在档内滑动时行带内容不变（行带缓存命中），跨档才重烘一次。
int sourceBandQuantum(const QSize &src, const QSize &full, int viewportH);

//   输出行 [j0, j1]（整幅坐标）会用到哪几行**源行**（±2 行取整余量，已夹取）。
//   补边条带用它决定"语义上的源矩形"，核支撑与档对齐交给 `planCore` —— 那份公式只有一处。
void sourceRowsForOutput(const QSize &src, const QSize &full, int j0, int j1,
                         int *bandY, int *bandH);

// ── 滚动缓冲的末端：按整数像素 1:1 贴回 + 清透明 ─────────────────────────────
//   条漫滚动把"算好的整屏像素"存进一块比视口大的**持久环**（见 gpuscaleritem.cpp）。
//   这里只管最后两步：把环的一段**点采样**贴到颜色缓冲上；补边时把"这一段没有图"
//   的区域清成透明。**不做任何过滤**（1 抽头）—— 平移量是整数像素，
//   一个抽样误差都不许有（否则"平移"就不再等于"整屏重算"）。
//
//   环的映射固定：环逻辑行 = 文档行 mod 环行数（**没有锚**、没有漂移）。
//   flipY 与管线其它趟同一口径（GL 的帧缓冲朝上）。
class ScrollBlit
{
public:
    explicit ScrollBlit(QRhi *rhi);
    ~ScrollBlit();

    bool isValid() const { return m_err.isEmpty(); }
    QString error() const { return m_err; }

    //   环纹理换了对象（尺寸变 / 上下文重建）⇒ 下次 prepare 重绑
    void setBufferTexture(QRhiTexture *tex);

    //   ⚠️ prepare* 要在 `beginPass` **之前**调（它把 uniform 写进这一趟的 rub），
    //      draw* 在 pass 里调。
    //   贴：颜色缓冲第 0 行 ← 环槽 `rowShift`（= scrollPx mod 环行数）。
    bool prepareCopy(QRhiCommandBuffer *cb, QRhiResourceUpdateBatch *rub,
                     QRhiRenderPassDescriptor *rp, const QSize &targetSize,
                     int ringRows, int rowShift, bool flipY);
    void drawCopy(QRhiCommandBuffer *cb);

    //   清：把环里的这些矩形（**逻辑行，从上往下**，整宽）清成透明。
    //   一次最多 `kClearMax` 个（缺口可能被"没内容的条目"切成多段 × 跨环尾）。
    static constexpr int kClearMax = 8;
    bool prepareClear(QRhiCommandBuffer *cb, QRhiResourceUpdateBatch *rub,
                      QRhiRenderPassDescriptor *rp, const QSize &ringSize,
                      const QVector<QRect> &rects);
    void drawClear(QRhiCommandBuffer *cb, int index);

private:
    bool ensureCopy(QRhiRenderPassDescriptor *rp);
    bool ensureClear(QRhiRenderPassDescriptor *rp);
    //   四边形顶点数据只传一次（Immutable 缓冲没填过 ⇒ 退化成一个点 ⇒ 什么都不画）
    void uploadQuad(QRhiResourceUpdateBatch *r);

    QRhi *m_rhi = nullptr;
    QString m_err;
    QShader m_vs, m_fs;
    QRhiSampler *m_sampler = nullptr;
    QRhiBuffer *m_vbuf = nullptr;
    bool m_vbufPending = true;
    QRhiTexture *m_buf = nullptr;
    QRhiTexture *m_dummy = nullptr;   // 清那一趟的占位采样（见构造函数里的说明）
    bool m_srbDirty = true;

    //   贴回（采样环 → 颜色缓冲）
    QRhiGraphicsPipeline *m_copyPipe = nullptr;
    QRhiRenderPassDescriptor *m_copyRp = nullptr;
    QRhiBuffer *m_copyUbo = nullptr;
    QRhiShaderResourceBindings *m_copySrb = nullptr;
    QSize m_copyTarget;

    //   清（纯写 0，不采样）：每个矩形一组 UBO（p5 = 矩形），管线共用
    struct ClearSlot {
        QRhiBuffer *ubo = nullptr;
        QRhiShaderResourceBindings *srb = nullptr;
    };
    QRhiGraphicsPipeline *m_clearPipe = nullptr;
    QRhiRenderPassDescriptor *m_clearRp = nullptr;
    ClearSlot m_clear[kClearMax];
    QSize m_clearTarget;
    int   m_clearCount = 0;
};

} // namespace gpuscale
