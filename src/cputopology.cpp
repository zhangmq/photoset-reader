#include "cputopology.h"

#include <QSet>
#include <QString>
#include <QThread>

#include <algorithm>

#if defined(Q_OS_LINUX)
#  include <unistd.h>
#elif defined(Q_OS_WIN)
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#endif

#ifdef Q_OS_LINUX
#  include <QFile>
#endif

namespace cputopology {

int logicalCores()
{
    return qMax(1, QThread::idealThreadCount());
}

namespace {

#ifdef Q_OS_LINUX
QString readFile(const QString &path);

//   "0-11" / "0-3,8-11" → CPU 号列表
QVector<int> parseCpuList(const QString &list)
{
    QVector<int> out;
    for (const QString &part : list.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
        const QString s = part.trimmed();
        if (s.isEmpty()) continue;
        const int dash = s.indexOf(QLatin1Char('-'));
        if (dash < 0) {
            out.push_back(s.toInt());
        } else {
            const int a = s.left(dash).toInt();
            const int b = s.mid(dash + 1).toInt();
            for (int i = a; i <= b; ++i) out.push_back(i);
        }
    }
    return out;
}

//   一组 CPU 号里的**物理核**数（超线程的两个线程算一个）
int physicalCoresOf(const QVector<int> &cpus)
{
    QSet<QString> cores;
    for (int cpu : cpus) {
        const QString sib = readFile(QStringLiteral(
            "/sys/devices/system/cpu/cpu%1/topology/thread_siblings_list").arg(cpu));
        cores.insert(sib.isEmpty() ? QString::number(cpu) : sib);
    }
    return cores.size();
}

QString readFile(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QString::fromLatin1(f.readAll()).trimmed();
}

//   性能核物理核数；失败返回 0
int detectPerformanceCores()
{
    //  ① **内核直接给的混合架构信息**（最可靠）：
    //     `/sys/devices/cpu_core/cpus` = P 核那组（含超线程），`cpu_atom/cpus` = E 核。
    //     有它就不猜频率。本机实测：core=0-11 / atom=12-19 ⇒ P 核 6 个物理核。
    const QString pcpus = readFile(QStringLiteral("/sys/devices/cpu_core/cpus"));
    if (!pcpus.isEmpty()) {
        const QVector<int> list = parseCpuList(pcpus);
        if (!list.isEmpty()) return physicalCoresOf(list);
    }
    //  ② 没有内核信息 ⇒ 按**最高频**聚类（Intel 混合架构上 P/E 的最高频不同）。
    //     每个 CPU 的 max freq（kHz）；没有 cpufreq 的机器会全是空。
    QVector<qint64> freqs;
    for (int cpu = 0; cpu < 512; ++cpu) {
        const QString base = QStringLiteral("/sys/devices/system/cpu/cpu%1").arg(cpu);
        const QString f = readFile(base + QStringLiteral("/cpufreq/cpuinfo_max_freq"));
        if (f.isEmpty()) break;                       // cpuN 不存在 / 没有 cpufreq ⇒ 停
        freqs.push_back(f.toLongLong());
    }
    if (freqs.size() < 2) return 0;
    const qint64 top = *std::max_element(freqs.cbegin(), freqs.cend());
    //  ② 只有一簇（全同频）⇒ 不是混合架构
    if (std::count(freqs.cbegin(), freqs.cend(), top) == freqs.size()) return 0;
    //  ③ 最高频那一簇里，按 `thread_siblings_list` 去重 = 物理核数
    QVector<int> topCpus;
    for (int cpu = 0; cpu < freqs.size(); ++cpu)
        if (freqs[uint(cpu)] == top) topCpus.push_back(cpu);
    return physicalCoresOf(topCpus);
}

//   非混合架构没有「性能核 / 能效核」之分 ⇒ 物理核 = 性能核。
//   此前回落成逻辑核（超线程也算一个）会把解码池开大一倍（245 上 4T 误算成 4）。
int physicalCoreCount()
{
    const QString online = readFile(QStringLiteral("/sys/devices/system/cpu/online"));
    const QVector<int> cpus = parseCpuList(online);
    if (cpus.isEmpty()) return 0;
    const int n = physicalCoresOf(cpus);
    return (n >= 1 && n <= logicalCores()) ? n : 0;
}
#else
int detectPerformanceCores() { return 0; }
int physicalCoreCount() { return 0; }
#endif

}  // namespace

int performanceCores()
{
    static const int n = [] {
        const int logical = logicalCores();
        const int perf = detectPerformanceCores();
        if (perf >= 1 && perf <= logical) return perf;
        const int physical = physicalCoreCount();
        if (physical >= 1 && physical <= logical) return physical;
        return logical;
    }();
    return n;
}

int decodeThreads()
{
    static const int n = [] {
        const int cores = performanceCores();
        //   ≤4 核：留一条给界面线程（老双核/四核机器上这一步很关键）
        return qMax(1, cores <= 4 ? cores - 1 : cores);
    }();
    return n;
}

int extraPrefetchWorkersForCores(int cores)
{
    //   2026-12-17 三设备实测（真实 8K + 轻图；fps=60 假回执；4 轮/策略）：
    //     · 245（2P）：1w 0.649/s → 2w 0.978/s（+51%），核数上限 2；
    //     · 本机（6P）：1w 2.071/s → 4w 4.245/s（+105%），5w 不再涨；
    //     · ally（8P）：1w 1.310/s → 4w 2.746/s（+110%），5w 不再涨。
    //   ⇒ 2 核给 1 个额外预取 worker，6/8 核给 3 个（合计 4 个）；再多的核不涨吞吐。
    //   中间按半核数保守取值（4 核 → 2 个额外，合计 3 worker），给界面/系统留余量。
    const int n = qMax(1, cores);
    if (n < 2) return 0;
    return qBound(1, n / 2, 3);
}

qint64 totalRamBytes()
{
    static const qint64 n = [] () -> qint64 {
#if defined(Q_OS_LINUX)
#  ifdef _SC_PHYS_PAGES
        const long pages = ::sysconf(_SC_PHYS_PAGES);
        const long page  = ::sysconf(_SC_PAGE_SIZE);
        if (pages > 0 && page > 0) return qint64(pages) * qint64(page);
#  endif
#elif defined(Q_OS_WIN)
        //   ★ Windows 也要给（2026-12-12 发现）：缺这条 ⇒ 预取预算永远退到下限 128 MiB，
        //     大图窗口被压得过小；测试里"默认 1 GiB"的断言也会红。
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        if (GlobalMemoryStatusEx(&ms))
            return qint64(ms.ullTotalPhys);
#endif
        return 0;
    }();
    return n;
}

}  // namespace cputopology
