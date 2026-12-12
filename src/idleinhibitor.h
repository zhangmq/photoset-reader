#pragma once

#include "sessioninhibit.h"

#include <QObject>
#include <QPointer>
#include <QString>

class QLibrary;
class QTimer;
class QWindow;

//  播放期间阻止系统"空闲动作"：调暗 / 关屏 / 屏保 / 锁屏。停播立刻归还。
//
//  语义三个平台一致：`setActive(true)` 申请（幂等），`setActive(false)` 归还；
//  全部通路都不可用时**只警告一次**并保持 no-op —— 绝不影响播放。
//
//  每个平台走各自原生通路（结构照 ~/projects/vsr-player 的 IdleInhibitor，
//  那边对照的是 mpv 在各平台的做法）：
//    · Windows   SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED)
//    · Wayland   zwp_idle_inhibit_manager_v1 —— 合成器直接抑制 idle，不依赖桌面服务；
//                实现在独立模块 `libib-idle-wayland.so` 里，运行时 dlopen
//                （QtWaylandClient 不能硬链进主程序：纯 X11 机器会启动不了）
//    · X11       org.freedesktop.ScreenSaver（D-Bus，先试）
//                → 失败再用 XScreenSaver：XScreenSaverSuspend + 每 10 s 一次
//                  XResetScreenSaver（有些屏保不认 Suspend，mpv 也是两条一起用）
//    · 其它      org.freedesktop.ScreenSaver（会话总线 Inhibit / UnInhibit）
//
//  ★ 为什么不是"一条 D-Bus 打天下"（2026-12-12 用户实测）：KDE 上 ScreenSaver.Inhibit
//    要经 kscreenlocker → PolicyAgent → PowerDevil 转一手，生效有延迟；而 idle-inhibit
//    是合成器层的即时抑制。niri/sway 这类没有桌面服务的会话也只有协议这条路。
class IdleInhibitor : public QObject, public SessionInhibit
{
    Q_OBJECT
public:
    explicit IdleInhibitor(QObject *parent = nullptr);
    ~IdleInhibitor() override;

    /// Wayland 后端需要窗口的 `wl_surface`；其余平台可以不给。
    void setWindow(QWindow *window);

    /// 申请 / 归还抑制。幂等；可在任意时机反复调用。
    void setActive(bool active) override;

private:
    enum class Backend { None, Wayland, DBus, XScreenSaver, Win32 };

    void prepareWayland();          // 预热模块（构造时一次）
    bool acquireWayland();
    bool acquireDBus();
    bool acquireX11();
    bool acquireWin32();
    void release();
    void warnOnce(const QString &why);

    QPointer<QWindow> m_window;
    QLibrary *m_module = nullptr;   // libib-idle-wayland.so（找不到/加载失败 = nullptr）
    bool     m_moduleTried = false;
    Backend  m_backend = Backend::None;
    void    *m_wlInhibitor = nullptr;   // 模块返回的 inhibitor 句柄
    unsigned m_cookie = 0;              // D-Bus Inhibit 返回的 cookie
    void    *m_x11Display = nullptr;    // X11 兜底用的独立连接（Display*）
    QTimer  *m_x11Beat = nullptr;       // XResetScreenSaver 心跳
    bool     m_warned = false;
};
