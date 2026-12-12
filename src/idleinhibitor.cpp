#include "idleinhibitor.h"

#include "logging.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QLibrary>
#include <QTimer>
#include <QWindow>

#ifdef IB_HAVE_DBUS
#  include <QDBusConnection>
#  include <QDBusMessage>
#endif

#ifdef Q_OS_WIN
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#endif

namespace {

/// X11 兜底的心跳间隔：XScreenSaverSuspend 有些屏保不认，mpv 的做法是
/// 再用 XResetScreenSaver 每 10 s 重置一次服务器空闲计时（远小于常见的 1 分钟）。
constexpr int kX11BeatMs = 10 * 1000;

/// D-Bus 调用超时：只发生在播放/暂停翻转时（不是每帧），1 s 足够本地服务应答；
/// 会话总线异常时不该让 GUI 线程一直等。
constexpr int kDBusTimeoutMs = 1000;

bool isWaylandSession()
{
    return QGuiApplication::platformName().startsWith(QStringLiteral("wayland"));
}

bool isX11Session()
{
    return QGuiApplication::platformName() == QStringLiteral("xcb");
}

/// 模块搜索路径：
///   ① 可执行文件同目录（dev 构建树：`build/` 里就是 `libib-idle-wayland.so`）
///   ② `<prefix>/lib` 与 `<prefix>/lib64`（安装后：`bin/photoset-reader` → `../lib/`）
QString waylandModulePath()
{
    const QString appDir = QCoreApplication::applicationDirPath();
    const QStringList cands = {
        appDir + QStringLiteral("/libib-idle-wayland.so"),
        QDir(appDir + QStringLiteral("/../lib")).absolutePath()
            + QStringLiteral("/libib-idle-wayland.so"),
        QDir(appDir + QStringLiteral("/../lib64")).absolutePath()
            + QStringLiteral("/libib-idle-wayland.so"),
    };
    for (const QString &p : cands)
        if (QFileInfo::exists(p))
            return p;
    return QString();
}

// ── X11 兜底：**不链接** libX11 / libXss（纯 Wayland 机器可能没装）⇒ dlopen ──
struct X11Api
{
    QLibrary *x11 = nullptr;
    QLibrary *xss = nullptr;
    void *(*openDisplay)(const char *) = nullptr;
    int (*closeDisplay)(void *) = nullptr;
    int (*queryExtension)(void *, int *, int *) = nullptr;
    int (*queryVersion)(void *, int *, int *) = nullptr;
    void (*suspend)(void *, int) = nullptr;
    void (*reset)(void *) = nullptr;
    bool tried = false;
    bool ok = false;
};

X11Api &x11api()
{
    static X11Api api;
    return api;
}

bool loadX11()
{
    X11Api &a = x11api();
    if (a.tried)
        return a.ok;
    a.tried = true;

    a.x11 = new QLibrary(QStringLiteral("libX11.so.6"));
    a.xss = new QLibrary(QStringLiteral("libXss.so.1"));
    if (!a.x11->load() || !a.xss->load()) {
        qCDebug(lcUi).noquote() << QStringLiteral("[ui] inhibit: X11 库不可用（%1 / %2）")
                                       .arg(a.x11->errorString(), a.xss->errorString());
        return false;
    }
    auto sym = [](QLibrary *lib, const char *name) {
        return reinterpret_cast<QFunctionPointer>(lib->resolve(name));
    };
    using open_fn = void *(*)(const char *);
    a.openDisplay   = reinterpret_cast<open_fn>(sym(a.x11, "XOpenDisplay"));
    a.closeDisplay  = reinterpret_cast<int (*)(void *)>(sym(a.x11, "XCloseDisplay"));
    a.queryExtension = reinterpret_cast<int (*)(void *, int *, int *)>(
        sym(a.xss, "XScreenSaverQueryExtension"));
    a.queryVersion = reinterpret_cast<int (*)(void *, int *, int *)>(
        sym(a.xss, "XScreenSaverQueryVersion"));
    a.suspend = reinterpret_cast<void (*)(void *, int)>(sym(a.xss, "XScreenSaverSuspend"));
    a.reset   = reinterpret_cast<void (*)(void *)>(sym(a.xss, "XResetScreenSaver"));

    a.ok = a.openDisplay && a.closeDisplay && a.queryExtension && a.queryVersion
           && a.suspend && a.reset;
    if (!a.ok)
        qCDebug(lcUi) << QStringLiteral("[ui] inhibit: XScreenSaver 符号不全");
    return a.ok;
}

}  // namespace

IdleInhibitor::IdleInhibitor(QObject *parent)
    : QObject(parent)
{
    prepareWayland();
}

IdleInhibitor::~IdleInhibitor()
{
    release();
}

void IdleInhibitor::setWindow(QWindow *window)
{
    m_window = window;
}

void IdleInhibitor::prepareWayland()
{
    // 只在 Wayland 会话里预热：X11/Windows 上加载 QtWaylandClient 模块没有意义。
    if (!isWaylandSession())
        return;
    if (m_moduleTried)
        return;
    m_moduleTried = true;

    const QString path = waylandModulePath();
    if (path.isEmpty()) {
        qCDebug(lcUi) << QStringLiteral("[ui] inhibit: 没有 libib-idle-wayland.so，用 D-Bus");
        return;
    }
    m_module = new QLibrary(path, this);
    if (!m_module->load()) {
        // 可选模块：目标机没装 qt6-wayland 时属预期情况（回退 D-Bus）
        qCDebug(lcUi).noquote() << QStringLiteral("[ui] inhibit: 模块加载失败 %1（%2）")
                                       .arg(path, m_module->errorString());
        delete m_module;
        m_module = nullptr;
        return;
    }
    using init_fn = int (*)();
    auto init = reinterpret_cast<init_fn>(
        reinterpret_cast<QFunctionPointer>(m_module->resolve("ib_idle_wl_init")));
    const int bound = init ? init() : -1;
    qCDebug(lcUi) << QStringLiteral("[ui] inhibit: wayland 模块已加载（bound=%1；0=全局绑定待完成，播放时会重试）")
                          .arg(bound);
}

bool IdleInhibitor::acquireWayland()
{
    if (!m_module || !m_window)
        return false;
    using inhibit_fn = int (*)(void *, void **);
    auto inhibit = reinterpret_cast<inhibit_fn>(
        reinterpret_cast<QFunctionPointer>(m_module->resolve("ib_idle_wl_inhibit")));
    if (!inhibit)
        return false;

    void *handle = nullptr;
    const int rc = inhibit(m_window.data(), &handle);
    if (rc != 0 || !handle) {
        // -2 合成器没有该全局；-3/-4 Qt 没给出 wl_surface
        qCDebug(lcUi).noquote()
            << QStringLiteral("[ui] inhibit: wayland idle-inhibit 不可用（rc=%1）").arg(rc);
        return false;
    }
    m_wlInhibitor = handle;
    m_backend = Backend::Wayland;
    qCDebug(lcUi).noquote() << QStringLiteral("[ui] inhibit: on (wayland idle-inhibit)");
    return true;
}

bool IdleInhibitor::acquireDBus()
{
#ifdef IB_HAVE_DBUS
    if (!QDBusConnection::sessionBus().isConnected()) {
        qCDebug(lcUi) << QStringLiteral("[ui] inhibit: 没有会话总线");
        return false;
    }
    QDBusMessage msg = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.ScreenSaver"),
        QStringLiteral("/org/freedesktop/ScreenSaver"),
        QStringLiteral("org.freedesktop.ScreenSaver"),
        QStringLiteral("Inhibit"));
    msg << QStringLiteral("photoset-reader") << tr("Slideshow playing");
    const QDBusMessage reply = QDBusConnection::sessionBus().call(msg, QDBus::Block,
                                                                  kDBusTimeoutMs);
    if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().isEmpty()) {
        qCDebug(lcUi).noquote() << QStringLiteral("[ui] inhibit: ScreenSaver 调用失败（%1）")
                                       .arg(reply.errorMessage());
        return false;
    }
    m_cookie = reply.arguments().first().toUInt();
    if (m_cookie == 0)
        return false;
    m_backend = Backend::DBus;
    qCDebug(lcUi).noquote()
        << QStringLiteral("[ui] inhibit: on (ScreenSaver cookie=%1)").arg(m_cookie);
    return true;
#else
    return false;
#endif
}

bool IdleInhibitor::acquireX11()
{
    if (!isX11Session() || !loadX11())
        return false;
    X11Api &a = x11api();
    void *dpy = a.openDisplay(nullptr);
    if (!dpy) {
        qCDebug(lcUi) << QStringLiteral("[ui] inhibit: XOpenDisplay 失败");
        return false;
    }
    int ev = 0, err = 0;
    if (!a.queryExtension(dpy, &ev, &err)) {
        qCDebug(lcUi) << QStringLiteral("[ui] inhibit: 服务器没有 XScreenSaver 扩展");
        a.closeDisplay(dpy);
        return false;
    }
    int major = 0, minor = 0;
    if (!a.queryVersion(dpy, &major, &minor)) {
        qCDebug(lcUi) << QStringLiteral("[ui] inhibit: XScreenSaver 版本查询失败");
        a.closeDisplay(dpy);
        return false;
    }
    a.suspend(dpy, 1);                      // Bool suspend = True
    m_x11Display = dpy;
    if (!m_x11Beat) {
        m_x11Beat = new QTimer(this);
        m_x11Beat->setInterval(kX11BeatMs);
        connect(m_x11Beat, &QTimer::timeout, this, [this] {
            if (x11api().reset && m_x11Display)
                x11api().reset(m_x11Display);
        });
    }
    m_x11Beat->start();
    m_backend = Backend::XScreenSaver;
    qCDebug(lcUi).noquote()
        << QStringLiteral("[ui] inhibit: on (XScreenSaver %1.%2)").arg(major).arg(minor);
    return true;
}

bool IdleInhibitor::acquireWin32()
{
#ifdef Q_OS_WIN
    const EXECUTION_STATE st = SetThreadExecutionState(
        ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
    if (st == 0) {
        warnOnce(QStringLiteral("SetThreadExecutionState 失败"));
        return false;
    }
    m_backend = Backend::Win32;
    qCDebug(lcUi).noquote()
        << QStringLiteral("[ui] inhibit: on (SetThreadExecutionState)");
    return true;
#else
    return false;
#endif
}

void IdleInhibitor::setActive(bool active)
{
    if (!active) {
        release();
        return;
    }
    if (m_backend != Backend::None)
        return;                             // 已持有（幂等）

#ifdef Q_OS_WIN
    acquireWin32();
#else
    // Wayland：先试协议（合成器即时抑制），没有再退回桌面服务。
    // X11：先试桌面服务（KDE/GNOME/Xfce 都实现），失败再用 XScreenSaver。
    if (isWaylandSession()) {
        if (!acquireWayland())
            acquireDBus();
    } else if (isX11Session()) {
        if (!acquireDBus())
            acquireX11();
    } else {
        acquireDBus();                      // 离屏 / 其它平台：只剩 D-Bus 这一条
    }
#endif

    if (m_backend == Backend::None)
        warnOnce(QStringLiteral("无法阻止空闲（dim / 熄屏 / 屏保）—— 播放期间屏幕可能照常休眠"));
}

void IdleInhibitor::release()
{
    switch (m_backend) {
    case Backend::Wayland:
        if (m_module) {
            using release_fn = void (*)(void *);
            auto releaseFn = reinterpret_cast<release_fn>(
                reinterpret_cast<QFunctionPointer>(m_module->resolve("ib_idle_wl_release")));
            if (releaseFn && m_wlInhibitor)
                releaseFn(m_wlInhibitor);
        }
        m_wlInhibitor = nullptr;
        qCDebug(lcUi).noquote() << QStringLiteral("[ui] inhibit: off (wayland idle-inhibit)");
        break;
    case Backend::DBus:
#ifdef IB_HAVE_DBUS
        {
            QDBusMessage msg = QDBusMessage::createMethodCall(
                QStringLiteral("org.freedesktop.ScreenSaver"),
                QStringLiteral("/org/freedesktop/ScreenSaver"),
                QStringLiteral("org.freedesktop.ScreenSaver"),
                QStringLiteral("UnInhibit"));
            msg << m_cookie;
            QDBusConnection::sessionBus().call(msg, QDBus::NoBlock);
            qCDebug(lcUi).noquote()
                << QStringLiteral("[ui] inhibit: off (ScreenSaver cookie=%1)").arg(m_cookie);
        }
#endif
        m_cookie = 0;
        break;
    case Backend::XScreenSaver:
        if (m_x11Beat)
            m_x11Beat->stop();
        if (m_x11Display) {
            x11api().suspend(m_x11Display, 0);
            x11api().closeDisplay(m_x11Display);
            m_x11Display = nullptr;
        }
        qCDebug(lcUi).noquote() << QStringLiteral("[ui] inhibit: off (XScreenSaver)");
        break;
    case Backend::Win32:
#ifdef Q_OS_WIN
        SetThreadExecutionState(ES_CONTINUOUS);
#endif
        qCDebug(lcUi).noquote() << QStringLiteral("[ui] inhibit: off (SetThreadExecutionState)");
        break;
    case Backend::None:
        break;
    }
    m_backend = Backend::None;
}

void IdleInhibitor::warnOnce(const QString &why)
{
    if (m_warned)
        return;
    m_warned = true;
    qCWarning(lcUi).noquote() << QStringLiteral("[ui] inhibit: failed (%1)").arg(why);
}
