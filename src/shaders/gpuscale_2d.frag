#version 440

// ══ 一次画过去：2D 核直接采样**原图**，写进目标矩形 ═══════════════════════
//   用户 2026-12-09："把解码完整图直接扔给缩放 shader""不能直接取整块吗？"
//   ⇒ 没有线性化缓冲、没有 H/V 中间纹理、没有"行带"、没有趟序、没有 AR 附件。
//     每个输出像素做一次 tapsX × tapsY 的 2D 可分离核（权重 wx·wy，与两趟数学等价）。
//
//   线性光：sRGB→线性走一张 256×1 的 LUT（每 tap 一次取样，不做 pow）。
layout(location = 0) in vec2 vUv;          // 目标矩形内的归一化位置（四边形 = 目标矩形）
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    vec4 p0;   // x=filterIdx(0 lanczos 1 box 2 mitchell 3 nearest) y=antiring z=encode w=lobes
    vec4 p1;   // x=srcX0 y=srcY0 z=scaleX w=scaleY        （源矩形左上（源像素）+ 源→目标缩放）
    vec4 p2;   // x=radiusX y=radiusY z=fscaleX w=fscaleY  （核支撑，源像素）
    vec4 p3;   // x=dstLeft y=dstTop z=targetW w=targetH   （目标矩形在渲染目标里的位置/尺寸）
    vec4 p4;   // x=srcW y=srcH z=flipY w=dstH
};

layout(binding = 1) uniform sampler2D uSrc;      // 原图（预乘 sRGB）
layout(binding = 2) uniform sampler2D uLut;      // 256×1：sRGB → 线性
layout(binding = 3) uniform sampler2D uBoundsX;  // 每个输出列：(lo,hi) 源像素
layout(binding = 4) uniform sampler2D uBoundsY;  // 每个输出行：(lo,hi)

const float kPi = 3.14159265358979323846;

vec3 s2l(vec3 c)   // 用 LUT，不做 pow
{
    return vec3(textureLod(uLut, vec2(c.r, 0.5), 0.0).r,
                textureLod(uLut, vec2(c.g, 0.5), 0.0).r,
                textureLod(uLut, vec2(c.b, 0.5), 0.0).r);
}

vec3 l2s(vec3 c)
{
    c = clamp(c, 0.0, 1.0);
    return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), c));
}

float sinc_(float x) { return x == 0.0 ? 1.0 : sin(kPi * x) / (kPi * x); }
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
                + (-18.0 + 12.0 * B + 6.0 * C) * a * a + (6.0 - 2.0 * B)) / 6.0;
    if (a < 2.0)
        return ((-B - 6.0 * C) * a * a * a + (6.0 * B + 30.0 * C) * a * a
                + (-12.0 * B - 48.0 * C) * a + (8.0 * B + 24.0 * C)) / 6.0;
    return 0.0;
}

void main()
{
    const int flt = int(p0.x + 0.5);
    const float antiring = p0.y;
    const int encode = int(p0.z + 0.5);
    const int lobes = int(p0.w + 0.5);

    //   绝对目标坐标 → 本张矩形内的行列（GL 上 y 要翻）
    float coordY = gl_FragCoord.y - 0.5;
    if (p4.z > 0.5) coordY = float(p4.w) - 1.0 - coordY;   // flipY（GL）
    const int tx = int(gl_FragCoord.x - 0.5);
    const int ty = int(coordY + 0.5);
    const float ox = gl_FragCoord.x - 0.5 - p3.x;                 // 矩形内列（0..outW）
    const float oy = coordY - p3.y;                                // 矩形内行（0..outH）

    //   bounds：按**目标**行列索引（CPU 用 double 算好的，避免整数边界少一个抽头）
    vec4 bx = texelFetch(uBoundsX, ivec2(clamp(tx, 0, 16383), 0), 0);
    vec4 by = texelFetch(uBoundsY, ivec2(clamp(ty, 0, 16383), 0), 0);
    int kx0 = int(bx.x + 0.5), kx1 = int(bx.y + 0.5);
    int ky0 = int(by.x + 0.5), ky1 = int(by.y + 0.5);

    //   该输出像素对应的源位置（源像素，连续）
    const vec2 sc = vec2(p1.x, p1.y) + (vec2(ox, oy) + 0.5) / vec2(p1.z, p1.w);

    vec4  acc = vec4(0.0);
    float sum = 0.0;
    vec3  vmin = vec3(1e30), vmax = vec3(-1e30);
    for (int ky = ky0; ky <= ky1; ++ky) {
        const float wy = (flt == 3) ? 1.0
                        : (flt == 2) ? mitchellBC((float(ky) - sc.y) / p2.w, 1.0 / 3.0, 1.0 / 3.0)
                        : ((flt == 1) ? 1.0
                           : ((flt == 4) ? max(0.0, 1.0 - abs((float(ky) - sc.y) / p2.w))
                                         : lanczosN((float(ky) - sc.y) / p2.w, lobes)));
        if (wy == 0.0) continue;
        for (int kx = kx0; kx <= kx1; ++kx) {
            const float wx = (flt == 3) ? 1.0
                            : (flt == 2) ? mitchellBC((float(kx) - sc.x) / p2.z, 1.0 / 3.0, 1.0 / 3.0)
                            : ((flt == 1) ? 1.0
                               : ((flt == 4) ? max(0.0, 1.0 - abs((float(kx) - sc.x) / p2.z))
                                             : lanczosN((float(kx) - sc.x) / p2.z, lobes)));
            if (wx == 0.0) continue;
            const vec4 t = textureLod(uSrc, (vec2(float(kx), float(ky)) + 0.5) / vec2(p4.x, p4.y), 0.0);
            const vec3 lin = t.a > 0.0 ? s2l(t.rgb / t.a) * t.a : vec3(0.0);   // 预乘 → 线性预乘
            const float w = wx * wy;
            acc += vec4(lin, t.a) * w;
            sum += w;
            vmin = min(vmin, lin);
            vmax = max(vmax, lin);
        }
    }
    vec4 c = acc / max(sum, 1e-6);
    if (antiring > 0.5 && flt != 3)
        c.rgb = clamp(c.rgb, vmin, vmax);
    if (encode == 1) {
        const float a = c.a;
        c.rgb = a > 0.0 ? l2s(c.rgb / a) * a : vec3(0.0);
    }
    fragColor = c;
}
