#version 440

// 全屏四边形（triangle strip，4 顶点）——顶点数据由 GPUScalePipeline 提供。
// 顶点顺序与 gpubench.cpp 的 quad[] 一致：(-1,-1) (1,-1) (-1,1) (1,1)
//   ⇒ vUv 与 gl_FragCoord 的关系 = gl_FragCoord.xy == vUv * outSize
//   （shader 数学与 gpubench.cpp 逐字对应，见 src/gpubench.cpp kVertBody）
layout(location = 0) in vec2 aPos;
layout(location = 0) out vec2 vUv;

layout(std140, binding = 0) uniform buf {
    vec4 p0;
    vec4 p1;
    vec4 p2;
    vec4 p3;
    vec4 p4;
    vec4 p5;   // x=rectX0 y=rectY0 z=rectX1 w=rectY1（**归一化到渲染目标**的目标矩形）
};

//  ★ 2026-12-09：四边形**本身就是目标矩形**（"画在哪"由几何决定）。
//    viewport 保持整个渲染目标 ⇒ 矩形外的像素不会被光栅化，既不用 discard 也不用 scissor；
//    同时 `vUv` 仍按**整个渲染目标**归一化 ⇒ 下游（水平趟的行带、垂直趟的列）口径不变。
void main()
{
    vec2 t = aPos * 0.5 + 0.5;                 // 0..1（矩形内）
    vUv = mix(p5.xy, p5.zw, t);                // 目标矩形内的归一化位置（0 = 上/左）
    //   ★ y 要翻：`vUv.y` 是"从上看"的行比例，而 NDC +1 在 GL 上才是**画面上方**。
    //     x 不翻（`mirrorVertically` 只影响 y）。行采样那边的 `flipY` 照旧负责内容朝向。
    gl_Position = vec4(vUv.x * 2.0 - 1.0, 1.0 - vUv.y * 2.0, 0.0, 1.0);
}
