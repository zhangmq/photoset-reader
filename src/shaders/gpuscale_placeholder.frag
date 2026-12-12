#version 440

// 条漫占位图案（设计 23 §3.4）：**不上传纹理、不占显存**，着色器画。
// 图案按**文档行/列**稳定（滚动时跟着条目走，不闪）。
//   p0 = (docA, colX, colW, flipY)   docA = 这一条条带的第一个文档行
//   p1 = (targetH, 0, 0, 0)
//   p2 = (rectY0, 0, 0, 0)           rectY0 = 条带在环里的逻辑起始行
//   p5 = 归一化目标矩形（顶点 shader 铺四边形用）
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    vec4 p0;
    vec4 p1;
    vec4 p2;
    vec4 p3;
    vec4 p4;
    vec4 p5;
};

void main()
{
    const bool flip = p0.w > 0.5;
    const int targetH = int(p1.x + 0.5);
    const int row = int(gl_FragCoord.y);
    const int logical = flip ? (targetH - 1 - row) : row;
    const int docRow = int(p0.x + 0.5) + (logical - int(p2.x + 0.5));
    const int col = int(gl_FragCoord.x) - int(p0.y + 0.5);
    //   8×8 棋盘（文档空间稳定）+ 每 64 行一条 2% 的亮线，避免大块死板
    const int cell = ((docRow >> 3) + (col >> 3)) & 1;
    const float stripe = ((docRow >> 6) & 1) == 0 ? 0.0 : 0.02;
    const vec3 base = mix(vec3(0.10), vec3(0.16), float(cell)) + vec3(stripe);
    fragColor = vec4(base, 1.0);
}
