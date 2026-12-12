#pragma once

#include <QtGlobal>

// ══ 进程/系统内存快照（**只读**，诊断用；2026-12-11）══════════════════════
//   用户看"内存 6.4 GB"时无法分解；这里给进程 RSS / 峰值 / 系统可用。
//   GPU 显存不在 /proc 里：渲染侧按自己创建的 QRhi 纹理估算（gpuscaleritem.cpp），
//   有 GL_NVX_gpu_memory_info 时再带一行设备级 used/total。
//   - Linux：/proc/self/status、/proc/meminfo
//   - Windows：GetProcessMemoryInfo、GlobalMemoryStatusEx
//   - 其它：返回 0
namespace memstats {

qint64 processRssBytes();        // 常驻内存（RSS）
qint64 processPeakRssBytes();    // 峰值 RSS
qint64 systemAvailableBytes();   // 系统可用内存

} // namespace memstats
