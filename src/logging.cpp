#include "logging.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QMutex>
#include <QSet>
#include <QString>
#include <QStringLiteral>

#ifdef Q_OS_WIN
#  include <io.h>
#else
#  include <unistd.h>
#  include <fcntl.h>
#  include <csignal>
#  include <ctime>
#  include <cstring>
#  include <cstdio>
#  if defined(__GLIBC__)
#    include <execinfo.h>
#  endif
#endif

#include <QDir>
#include <QStandardPaths>

// ══ 分类的定义（名字见 logging.h 的声明）═════════════════════════════════════
//   ★ 第三个参数 = **该分类的默认最低级别**：即使没有人调过 `iblog::init()`
//     （例如测试套件直接链 `ibcore`、不经过 `main()`），debug 也不会漏到默认输出里。
Q_LOGGING_CATEGORY(lcApp, "ib.app", QtWarningMsg)
Q_LOGGING_CATEGORY(lcUi, "ib.ui", QtWarningMsg)
Q_LOGGING_CATEGORY(lcScan, "ib.scan", QtWarningMsg)
Q_LOGGING_CATEGORY(lcDecode, "ib.decode", QtWarningMsg)
Q_LOGGING_CATEGORY(lcGpu, "ib.gpu", QtWarningMsg)

namespace iblog {

bool levelFromName(const QString &name, Level *out)
{
    const QString n = name.trimmed().toLower();
    Level l;
    if (n == "debug") l = Level::Debug;
    else if (n == "info") l = Level::Info;
    else if (n == "warning") l = Level::Warning;
    else if (n == "error") l = Level::Error;
    else if (n == "off") l = Level::Off;
    else return false;
    if (out) *out = l;
    return true;
}

QString levelName(Level l)
{
    switch (l) {
    case Level::Debug: return QStringLiteral("debug");
    case Level::Info: return QStringLiteral("info");
    case Level::Warning: return QStringLiteral("warning");
    case Level::Error: return QStringLiteral("error");
    case Level::Off: return QStringLiteral("off");
    }
    return QStringLiteral("warning");
}

namespace {
Level g_level = Level::Warning;
}

Level level() { return g_level; }

void setLevel(Level level)
{
    g_level = level;

    //   ★ `setFilterRules()` 是**全量替换**：五个级别一律显式写清，避免沿用上一次的残留规则；
    //     规则只作用于 `ib.*`，Qt 自己的日志（`qml:` / `qt.*`）保持原有默认，照旧可见。
    //   ★ 规则里的级别名是 Qt 的**那一套**：`debug` / `info` / `warning` / **`critical`** ——
    //     `PHOTOSET_LOG=error` 对应的是规则里的 `critical`（写 `error` 会被 Qt 判成畸形规则）。
    //   ★ `off` 用「整分类关闭」（不下发级别）——它是唯一能把该分类**所有**级别都关掉的写法。
    switch (level) {
    case Level::Debug:
        QLoggingCategory::setFilterRules(QStringLiteral(
            "ib.*.debug=true\nib.*.info=true\nib.*.warning=true\nib.*.critical=true"));
        break;
    case Level::Info:
        QLoggingCategory::setFilterRules(QStringLiteral(
            "ib.*.debug=false\nib.*.info=true\nib.*.warning=true\nib.*.critical=true"));
        break;
    case Level::Warning:
        QLoggingCategory::setFilterRules(QStringLiteral(
            "ib.*.debug=false\nib.*.info=false\nib.*.warning=true\nib.*.critical=true"));
        break;
    case Level::Error:
        QLoggingCategory::setFilterRules(QStringLiteral(
            "ib.*.debug=false\nib.*.info=false\nib.*.warning=false\nib.*.critical=true"));
        break;
    case Level::Off:
        QLoggingCategory::setFilterRules(QStringLiteral("ib.*=false"));
        break;
    }

    //   生效结果用 **debug** 级回显：默认输出里不多占一行，调到 debug 时能确认它生效了
    qCDebug(lcApp).noquote()
        << QStringLiteral("[app] log level = %1").arg(iblog::levelName(level));
}

void init() { setLevel(g_level); }

// ══ 限流（见 logging.h）：一个 key 只放行第一次 ═══════════════════════════════
//   ★ 锁里**只有集合查找/插入**：不做 I/O、不调日志、不等待 —— 与 logMessage 无关，
//     不会和 Qt 自己的日志锁形成嵌套。
bool firstTime(const QString &key)
{
    static QMutex mutex;
    static QSet<QString> seen;
    const QMutexLocker locker(&mutex);
    if (seen.contains(key))
        return false;
    seen.insert(key);
    return true;
}

// ══ 文件日志（`--log-file`）═══════════════════════════════════════════════════
//   ★ 为什么要自己装 handler：Windows 产品是 **GUI 子系统**（没有控制台），
//     Wine 下连重定向都拿不到输出 ⇒ 没有文件就没法排障。
//   ★ 为什么要用 `write()` 而不是 `QFile::write()`：后者在多线程下没有保证；
//     而"一条日志 = 一次 write"配合 O_APPEND 就是线程安全的（不撕裂），
//     也满足项目纪律：**不在锁里做 I/O**。
namespace {

QFile *g_logFile = nullptr;            // 生命周期 = 进程
QtMessageHandler g_prevHandler = nullptr;

const char *levelTag(QtMsgType t)
{
    switch (t) {
    case QtDebugMsg:    return "debug";
    case QtInfoMsg:     return "info";
    case QtWarningMsg:  return "warning";
    case QtCriticalMsg: return "error";
    case QtFatalMsg:    return "fatal";
    }
    return "info";
}

void logToFile(QtMsgType type, const QMessageLogContext &ctx, const QString &msg)
{
    if (g_logFile && g_logFile->isOpen()) {
        const int fd = g_logFile->handle();
        if (fd >= 0) {
            const QByteArray line =
                QByteArrayLiteral("[")
                + QDateTime::currentDateTime().toString(Qt::ISODateWithMs).toUtf8()
                + QByteArrayLiteral("] [") + (ctx.category ? ctx.category : "default")
                + QByteArrayLiteral("] [") + levelTag(type) + QByteArrayLiteral("] ")
                + msg.toUtf8() + '\n';
            const char *p = line.constData();
            qsizetype left = line.size();
            while (left > 0) {
#ifdef Q_OS_WIN
                const int n = ::_write(fd, p, int(left));
#else
                const long n = long(::write(fd, p, size_t(left)));
#endif
                if (n <= 0)
                    break;
                p += n;
                left -= n;
            }
        }
    }
    if (g_prevHandler)   // 其余输出（stderr）照旧
        g_prevHandler(type, ctx, msg);
}

} // namespace

bool setLogFile(const QString &path, QString *error)
{
    if (path.isEmpty())
        return true;
    auto *f = new QFile(path);
    if (!f->open(QIODevice::WriteOnly | QIODevice::Append)) {
        if (error) *error = f->errorString();
        delete f;
        return false;
    }
    delete g_logFile;      // 重复调用 ⇒ 换文件
    g_logFile = f;
    if (!g_prevHandler)
        g_prevHandler = qInstallMessageHandler(logToFile);

    //   开头写一行分隔：同一个文件被多次运行追加时能分清边界。
    //   ★ 顺带带上**二进制产出的时间**（2026-11-07）：反复"改代码 → 打包 → 让对方测"
    //     之后，最难查的一类问题是"测的其实还是旧二进制"。
    //     取**可执行文件自身的 mtime**，不用 `__DATE__/__TIME__` —— 后者只在本文件重编时
    //     才变（只改 QML 时会一直显示旧时间，反而误导）。它回答的就是"我现在跑的是哪一次
    //     产出的二进制"。
    const QFileInfo self(QCoreApplication::applicationFilePath());
    const QString built = self.exists()
                              ? self.lastModified().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"))
                              : QStringLiteral("?");
    const QString head = QStringLiteral("[app] ---- log started (pid %1, built %2) ----")
                             .arg(QCoreApplication::applicationPid())
                             .arg(built);
    logToFile(QtInfoMsg, QMessageLogContext(), head);
    return true;
}

} // namespace iblog


namespace iblog {

// ══ 诊断：保留日志 + 崩溃文件（用户 2026-12-09）══════════════════════════════
//   ★ 只在设置里开了才用；默认关，正常启动一个文件都不碰。
QString diagnosticsDir()
{
    const QString base = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    if (base.isEmpty())
        return QString();
    const QString dir = base + QStringLiteral("/logs");
    QDir().mkpath(dir);
    return dir;
}

QString startRetainedLog(QString *error)
{
    const QString dir = diagnosticsDir();
    if (dir.isEmpty()) {
        if (error) *error = QStringLiteral("no writable app data directory");
        return QString();
    }
    //   只留最近 5 个（按时间倒序，多出来的删掉）—— 崩溃现场不会被下一次启动冲掉
    const QFileInfoList old = QDir(dir).entryInfoList({QStringLiteral("photoset-reader-*.log")},
                                                      QDir::Files, QDir::Time);
    for (int i = 4; i < old.size(); ++i)
        QFile::remove(old.at(i).absoluteFilePath());

    const QString path = dir + QStringLiteral("/photoset-reader-%1.log")
                                    .arg(QDateTime::currentDateTime()
                                             .toString(QStringLiteral("yyyyMMdd-HHmmss")));
    if (!setLogFile(path, error))
        return QString();
    return path;
}

#if !defined(Q_OS_WIN) && defined(__GLIBC__)
namespace {
char g_crashDir[1024];
char g_crashBin[1024];

//   信号处理器里只能调 async-signal-safe 的东西：open/write/backtrace_symbols_fd/_exit。
void onCrashSignal(int sig)
{
    char name[1200];
    const int n = std::snprintf(name, sizeof name, "%s/crash-%ld-%d.log",
                                g_crashDir, long(std::time(nullptr)), int(::getpid()));
    const int fd = (n > 0) ? ::open(name, O_WRONLY | O_CREAT | O_TRUNC, 0644) : -1;
    if (fd >= 0) {
        char head[1400];
        const int h = std::snprintf(head, sizeof head,
                                    "photoset-reader crash\n"
                                    "time: %ld  signal: %d  pid: %d\n"
                                    "binary: %s\n\n",
                                    long(std::time(nullptr)), sig, int(::getpid()), g_crashBin);
        if (h > 0) { const ssize_t w = ::write(fd, head, size_t(h)); (void)w; }
        void *bt[64];
        const int frames = ::backtrace(bt, 64);
        if (frames > 0) ::backtrace_symbols_fd(bt, frames, fd);
        ::close(fd);
    }
    ::signal(sig, SIG_DFL);      // 二次崩溃按默认来
    ::raise(sig);
    ::_exit(128 + sig);
}
}   // namespace
#endif

void installCrashHandler()
{
#if !defined(Q_OS_WIN) && defined(__GLIBC__)
    const QByteArray dir = diagnosticsDir().toLocal8Bit();
    if (dir.isEmpty() || size_t(dir.size()) + 1 >= sizeof g_crashDir)
        return;
    std::strncpy(g_crashDir, dir.constData(), sizeof g_crashDir - 1);
    const QByteArray bin = QCoreApplication::applicationFilePath().toLocal8Bit();
    if (size_t(bin.size()) < sizeof g_crashBin)
        std::strncpy(g_crashBin, bin.constData(), sizeof g_crashBin - 1);
    struct sigaction sa;
    std::memset(&sa, 0, sizeof sa);
    sa.sa_handler = onCrashSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESETHAND;
    for (int s : {SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL})
        ::sigaction(s, &sa, nullptr);
#endif
}

}   // namespace iblog
