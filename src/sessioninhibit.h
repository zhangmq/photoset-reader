#pragma once

//  播放生命周期 → 系统"别让屏幕睡"（调暗 / 关屏 / 屏保 / 锁屏）的**唯一出口**。
//
//  为什么是接口 + 构造期注入，而不是"某处 connect(playingChanged, …)"：
//    · 抑制必须**恰好**在播放开始/停止那一刻申请/归还 —— 也就是 `ViewerModel`
//      里唯一改 `m_playing` 的两个函数（`setPlaying` / `stopPlaying`）；
//    · 连接写在"装 viewer 的地方"会漏：2026-12-12 用户报"播放中屏幕仍变暗"，
//      根因就是那条 connect 只写在命令行打开那条路上，从收藏夹续读（.prsave）
//      走另一条路，抑制一次都没申请过；
//    · 做成构造参数后，"新加一条打开路径忘了抑制"在**编译期**就不成立。
//
//  实现见 `IdleInhibitor`（Wayland idle-inhibit / D-Bus ScreenSaver /
//  XScreenSaver / Win32 SetThreadExecutionState）。测试可传 nullptr。
class SessionInhibit
{
public:
    virtual ~SessionInhibit() = default;
    /// active = true ⇒ 申请；false ⇒ 归还。实现必须幂等，且不得抛异常/阻塞播放。
    virtual void setActive(bool active) = 0;
};
