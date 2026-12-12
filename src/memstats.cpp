#include "memstats.h"

#include <QByteArray>
#include <QFile>

#include <cstring>

#if defined(Q_OS_WIN)
#  include <windows.h>
#  include <psapi.h>
#endif

namespace memstats {

namespace {

//   /proc 的值形如 "VmRSS:\t   1234 kB"（或 "MemAvailable:  5678 kB"）：
//   取**第一个空白前的数字**再 ×1024；直接 toLongLong 会把 " kB" 当成非法尾巴。
qint64 firstKb(const QByteArray &v)
{
    const QByteArray t = v.trimmed();
    const int sp = t.indexOf(' ');
    const QByteArray num = (sp > 0) ? t.left(sp) : t;
    bool ok = false;
    const qint64 kb = num.toLongLong(&ok);
    return ok ? kb * 1024 : 0;
}

#if defined(Q_OS_LINUX)
//   读 /proc/self/status 里的 "<key> <kB>"（如 VmRSS: / VmHWM:）
qint64 statusKb(const char *key)
{
    QFile f(QStringLiteral("/proc/self/status"));
    if (!f.open(QIODevice::ReadOnly))
        return 0;
    const QByteArray all = f.readAll();
    const int n = int(std::strlen(key));
    for (const QByteArray &line : all.split('\n')) {
        if (!line.startsWith(key))
            continue;
        return firstKb(line.mid(n));
    }
    return 0;
}
#endif

} // namespace

qint64 processRssBytes()
{
#if defined(Q_OS_LINUX)
    return statusKb("VmRSS:");
#elif defined(Q_OS_WIN)
    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
        return qint64(pmc.WorkingSetSize);
    return 0;
#else
    return 0;
#endif
}

qint64 processPeakRssBytes()
{
#if defined(Q_OS_LINUX)
    return statusKb("VmHWM:");
#elif defined(Q_OS_WIN)
    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
        return qint64(pmc.PeakWorkingSetSize);
    return 0;
#else
    return 0;
#endif
}

qint64 systemAvailableBytes()
{
#if defined(Q_OS_LINUX)
    QFile f(QStringLiteral("/proc/meminfo"));
    if (!f.open(QIODevice::ReadOnly))
        return 0;
    const QByteArray all = f.readAll();
    const char *const key = "MemAvailable:";
    const int n = int(std::strlen(key));
    for (const QByteArray &line : all.split('\n')) {
        if (!line.startsWith(key))
            continue;
        return firstKb(line.mid(n));
    }
    return 0;
#elif defined(Q_OS_WIN)
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms))
        return qint64(ms.ullAvailPhys);
    return 0;
#else
    return 0;
#endif
}

} // namespace memstats
