#pragma once

#include <QtGlobal>

// ══ CPU 拓扑：**性能核** 与逻辑核（2026-12-09）══════════════════════════════
//   为什么需要：解码池以前固定开"逻辑核数"。混合架构（Intel P-core + E-core）上
//   这是错的 —— E 核跑大图解码慢得多，开满只会互相拖；用户 2026-12-09 指出
//   "开 20 可能不如只开大核数量"。
//
//   判据（Linux）：`/sys/devices/system/cpu/cpu*/cpufreq/cpuinfo_max_freq` 把所有 CPU
//   按最高频分簇，**最高频那一簇**就是性能核；再用 `topology/thread_siblings_list`
//   去重，得到**物理核数**（超线程的两个线程算一个核）。
//   · 非混合架构 ⇒ 没有 P/E 之分，回落**物理核数**（`thread_siblings_list` 去重）；
//   · 读不到 sysfs（VM、非 Linux 等）⇒ 再回落逻辑核数；
//   · 结果进程内缓存（sysfs 不会变）。
namespace cputopology {

int logicalCores();       // 逻辑核数（≥1）
int performanceCores();   // 性能核的**物理核**数；检测不到 ⇒ 逻辑核数
//   **解码池该开几条**：性能核，但给界面线程留一条 —— 只有 ≤4 核的老机器才留
//   （双核上开满，GUI 线程会抢不到 CPU，翻页会一顿一顿；大机器不差这一条）。
int decodeThreads();
//   物理内存总量（字节）；读不到 ⇒ 0（调用方按保守值处理）
qint64 totalRamBytes();

}  // namespace cputopology
