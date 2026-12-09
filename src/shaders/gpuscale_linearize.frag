#version 440

// ① 线性化：sRGB8 → 线性 float
//   与 gpubench.cpp kFragLinBody 逐字一致（含 s2l 公式）。
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    vec4 p0;   // x=filterIdx y=axis z=outN w=inN        （本趟未用，占位以保持块布局一致）
    vec4 p1;   // x=fscale y=radius z=encode w=lobes
    vec4 p2;   // x=mitchellB y=mitchellC z=antiring w=outOffset
    vec4 p3;   // 占位（p4 的偏移要对齐）
    vec4 p4;   // x=rowOff y=rowSpan z=texN：源行带（见 gpuscale.h 的 Plan::srcBandY）
};

layout(binding = 1) uniform sampler2D uIn;

vec3 s2l(vec3 c)
{
    return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c));
}

void main()
{
    //   与上面同一口径：输入是**预乘**色 ⇒ 先除 alpha 做 sRGB 传递函数，再乘回；
    //   a==0 的像素颜色无意义（预乘后本来就是 0），直接给 0。
    //   ★ 输出纹理只装**源行带**：本趟第 r 行 = 源第 (rowOff + r) 行 ⇒
    //     uv.y = (rowOff + vUv.y * rowSpan) / texN。整幅时 rowOff=0、rowSpan=texN（等价于 vUv.y）。
    const float uvY = (p4.x + vUv.y * p4.y) / p4.z;
    const vec4 t = textureLod(uIn, vec2(vUv.x, clamp(uvY, 0.0, 1.0)), 0.0);
    const float a = t.a;
    fragColor = vec4(a > 0.0 ? s2l(t.rgb / a) * a : vec3(0.0), a);
}
