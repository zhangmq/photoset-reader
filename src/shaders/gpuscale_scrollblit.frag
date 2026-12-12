#version 440

// 条漫滚动缓冲的末端：把持久环按**整数像素 1:1** 贴到颜色缓冲上；
// 补边时同一趟管线还负责把"这一段没有图"的区域清成全透明（mode=1）。
//
// 为什么是 texelFetch、不是 texture()：
//   1. 平移量是**整数**设备像素 ⇒ 采样点永远落在纹素中心，不需要任何过滤；
//   2. 点采样让"环里的像素"与"颜色缓冲里的像素"逐字节相同 —— 这是
//      "平移 + 只补新露出的一条"与"整屏重算"逐像素一致的前提（交接文档 §3.1）。
//
// 映射固定：环逻辑行 = 文档行 mod 环行数（没有锚、没有漂移）。滚动时环里的内容不动，
// "平移"在这里只是一次采样偏移（p0.x），所以一帧只剩 1 个抽头的工作量。
//
// flipY：与管线其它趟同一口径（见 gpuscale.h 的 PassUniforms 说明）——
//   GL 的帧缓冲朝上、合成时镜像 UV ⇒ 逻辑行要翻；Vulkan/D3D/Metal 不翻。
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform buf {
    vec4 p0;   // x=rowShift（目标第 0 行的环槽） y=环行数 z=flipY w=mode(0=贴 1=清)
    vec4 p1;   // x=目标高（颜色缓冲高）
    vec4 p2;
    vec4 p3;
    vec4 p4;
    vec4 p5;   // 目标矩形（顶点着色器用；这里不用）
};

layout(binding = 1) uniform sampler2D uBuf;

void main()
{
    if (int(p0.w + 0.5) == 1) {          // 清透明（环里"这里没有图"的空白）
        fragColor = vec4(0.0);
        return;
    }
    const int rows = int(p0.y + 0.5);
    const int targetH = int(p1.x + 0.5);
    const bool flip = p0.z > 0.5;
    //   目标逻辑行（从上往下；GL 的 gl_FragCoord.y 从下往上，所以要翻）
    const int row = int(gl_FragCoord.y);
    const int logical = flip ? (targetH - 1 - row) : row;
    int slot = (logical + int(p0.x)) % rows;
    if (slot < 0) slot += rows;
    //   环里的行也是按同一套 flip 写进去的（补边那趟的垂直趟用 axisSize = 环行数），
    //   所以这里要翻回去。
    const int texRow = flip ? (rows - 1 - slot) : slot;
    fragColor = texelFetch(uBuf, ivec2(int(gl_FragCoord.x), texRow), 0);
}
