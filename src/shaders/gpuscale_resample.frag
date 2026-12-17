#version 440

// ②③ 分离式重采样（水平 / 垂直共用本 shader；由 p0.y(axis) 选轴）
//
// 与 gpubench.cpp kFragLanczosBody **逐字对应**，只多了一个 uOutOffset（p2.w）：
//   本组件的 pan 用「输出空间偏移」表达（可见窗口起点），uOutOffset = 0 时
//   公式与 gpubench 完全一致（等价性对照全部用 0）。
//
// ⚠️ 已知坑（来自 12 号调研，勿再踩）：
//   · 沿轴的那个维度必须由调用方按轴取（水平趟 outW、垂直趟 outH）→ 这里用 p0.z/p0.w 传进来
//   · linear→sRGB 必须 clamp(c,0,1)：Lanczos 会振铃到负值，pow(负数,1/2.4)=NaN
//   · 核宽必须用 fscale = max(1, scale)：放大（scale<1）时不夹会把核拉宽，权重与 CPU 不同
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    vec4 p0;   // x=filterIdx(0=lanczos 1=box 2=mitchell 3=nearest) y=axis(0=h 1=v) z=outN w=inN
    vec4 p1;   // x=fscale y=radius z=encode(1=linear→sRGB) w=lobes
    vec4 p2;   // x=mitchellB y=mitchellC z=antiring w=outOffset（输出空间起点）
    vec4 p3;   // x=flipY（GL 需要把垂直趟的索引翻过来）y=axisSize（沿轴的目标像素数）z=精确的源/输出比
    vec4 p4;   // 源行带：水平趟 uv.y=(x+vUv.y*y)/z；垂直趟 uv.y=(k-x+0.5)/z
};

layout(binding = 1) uniform sampler2D uIn;
layout(binding = 2) uniform sampler2D uBounds;   // 每个输出索引一个 texel：(lo, hi, -, -)，由 **CPU** 用 double 算好

const float kPi = 3.14159265358979323846;

vec3 l2s(vec3 c)
{
    c = clamp(c, 0.0, 1.0);
    return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), c));
}

float sinc_(float x)
{
    return x == 0.0 ? 1.0 : sin(kPi * x) / (kPi * x);
}

float lanczosN(float x, int lobes)
{
    float a = float(lobes);
    return (x <= -a || x >= a) ? 0.0 : sinc_(x) * sinc_(x / a);
}

float mitchellBC(float x, float B, float C)
{
    float a = abs(x);
    if (a < 1.0)
        return ((12.0 - 9.0 * B - 6.0 * C) * a * a * a
                + (-18.0 + 12.0 * B + 6.0 * C) * a * a
                + (6.0 - 2.0 * B)) / 6.0;
    if (a < 2.0)
        return ((-B - 6.0 * C) * a * a * a
                + (6.0 * B + 30.0 * C) * a * a
                + (-12.0 * B - 48.0 * C) * a
                + (8.0 * B + 24.0 * C)) / 6.0;
    return 0.0;
}

//   双线性档（filterIdx=4）：tent / 三角核，支撑 1 源像素。
//   放大时恰好两个非零抽头 ⇒ 就是双线性；缩小时核按 fscale 展宽。
float tent_(float x)
{
    return max(0.0, 1.0 - abs(x));
}

void main()
{
    int   flt = int(p0.x + 0.5);
    int   axis   = int(p0.y + 0.5);
    int   outN   = int(p0.z + 0.5);
    int   inN    = int(p0.w + 0.5);
    float fscale = p1.x;
    float radius = p1.y;
    int   encode = int(p1.z + 0.5);
    int   lobes  = int(p1.w + 0.5);
    float B      = p2.x;
    float C      = p2.y;
    float off    = p2.w;
    float flipY  = p3.x;
    float axisSize = p3.y;
    //   p3.w = 2 × tile 目标原点行 + (是否 tile)；p4.w = 源采样平移
    const float targetFlags = p3.w;
    //   p3.w = 4 × 目标原点行 + crop(2) + tile(1)
    const float originY = (axis == 1) ? floor(targetFlags * 0.25) : 0.0;

    // 沿轴的输出索引（+ 可见窗口起点 off）。
    //   ★ GL（isYUpInFramebuffer）上 QQuickRhiItem 合成时会镜像 UV，所以垂直趟要把索引翻过来，
    //     否则画面上下颠倒；Vulkan/D3D/Metal 不翻。flipY 由调用方按后端给（见 gpuscale.h）。
    //   flipY == 0 时与 gpubench.cpp 的公式**逐字相同**。
    float coord = (axis == 0 ? gl_FragCoord.x : gl_FragCoord.y - originY) - 0.5;
    float r = (flipY > 0.5 && axis == 1) ? (axisSize - 1.0 - coord) : coord;
    //   ★ 窗口模式（条漫：整窗矩形 + 采样偏移，见 gpuscale.h 的 makeWindowPlan）：
    //     输出行 r 对应**条目行** r + off。条目行落在 [0, outN) 之外 ⇒ 这个像素不属于
    //     这条图，**丢弃**（不写 ⇒ 保留全透明的清屏色），不许夹到边缘像素
    //     （那样窗口里会出现被拉长/复制的边缘行）。r 与 off 都取整数值，±0.5 只是容差。
    //     页模式下 off ≥ 0 且 off + axisSize ≤ outN ⇒ 本判断永不成立（行为与以前完全相同）。
    float j = r + off;
    //   ① 只画**目标矩形**那几行（相邻条目的源矩形都被裁到可见部分，谁也不许画到别人身上）；
    //   ② 目标矩形之外（图像上下边界外）不写 ⇒ 保留全透明的清屏色。
    if (axis == 1 && (j < -0.5 || j > float(outN) - 0.5)) {
        //   图像自身的上下边界之外不写 ⇒ 保留清屏色（透明）。
        //   ★ "只画目标矩形"不在这里做：那是 **scissor** 的活（见 Pipeline 的 drawFinal），
        //     每像素判断既贵、又管不住"别碰别人的像素"。
        discard;
    }
    float i = j;
    //   ★ 用**精确**的"源像素/输出像素"（模型给的 1/scale），不要拿 inN/outN 反推：
    //     outN 是 ceil 过的整数，反推出来的比例差 0.1% ⇒ 3300 行的带上两端错 3–4 行。
    float scale = (p3.z > 0.0) ? p3.z : float(inN) / float(outN);
    float center = (i + 0.5) * scale - 0.5 + p4.w;
    if (flt == 3)                       // 最近邻（像素完美通路）：唯一的抽头取四舍五入后的整像素
        center = floor(center + 0.5);

    // ★ 抽头范围**不由 GPU 判定**：整数倍缩放下 center/radius 会让边界参数恰好落在整数上，
    //   float 与 CPU 的 double 差 1 ulp 就会多/少一个抽头（真机 NVIDIA 实测：box 整幅偏、
    //   anti-ringing 个别像素被钳错）。边界一律读 CPU 算好的纹理（见 gpuscale.h 的说明）。
    vec4 b = texelFetch(uBounds, ivec2(int(r + 0.5), 0), 0);
    int lo = int(b.x + 0.5);
    int hi = int(b.y + 0.5);
    lo = clamp(lo, 0, inN - 1);          // CPU 已夹过；这里只防纹理/格式意外的越界
    hi = clamp(hi, 0, inN - 1);
    if (hi < lo) hi = lo;

    // ★ 全程 **4 通道**（2026-12-05）：图可能带 alpha（图标 / 截图）。Qt 场景图要求**预乘** alpha，
    //   所以纹理里存的是预乘色，这里按 4 通道加权求和 —— 预乘空间的加权和正好等价于
    //   "先乘 alpha 再混合"，透明边缘不会出黑边/亮边。
    vec4 acc = vec4(0.0);
    float sum = 0.0;
    for (int k = lo; k <= hi; ++k) {
        float w;
        if (flt == 3) {
            w = 1.0;
        } else {
            float x = (float(k) - center) / fscale;
            w = (flt == 2) ? mitchellBC(x, B, C)
                              : ((flt == 1) ? 1.0 : ((flt == 4) ? tent_(x) : lanczosN(x, lobes)));
        }
        vec2 uv = vUv;
        if (axis == 0) {
            uv.x = (float(k) + 0.5) / float(inN);
            //   行带：第 r 行 = 源第 (rowOff + r) 行（线性化纹理时 1:1，rowOff=0、texN=带高）
            uv.y = clamp((p4.x + vUv.y * p4.y) / p4.z, 0.0, 1.0);
        } else {
            //   k 是绝对源行 ⇒ 先减行带起点，再按**纹理实际高度**归一化
            uv.y = clamp((float(k) - p4.x + 0.5) / p4.z, 0.0, 1.0);
        }
        acc += textureLod(uIn, uv, 0.0) * w;
        sum += w;
    }

    vec4 c = acc / max(sum, 1e-6);
    if (encode == 1) {
        //   预乘 → 非预乘 → 编码 → 再预乘（a==0 的颜色无意义，输出 0）
        const float a = c.a;
        c.rgb = a > 0.0 ? l2s(c.rgb / a) * a : vec3(0.0);
    }
    fragColor = c;
}
