#pragma once

/// Wayland 空闲抑制模块（`libib-idle-wayland.so`）的 C ABI —— **只在模块内部使用**，
/// 应用侧通过 `IdleInhibitor` 用 `QLibrary` 动态解析这三个符号。
///
/// 为什么必须是独立模块 + `dlopen`（照 ~/projects/vsr-player 的同一处结论）：
///   协议实现要 `QtWaylandClient`（`QWaylandClientExtension` 负责在 Qt 的 registry /
///   事件线程上安全地 bind 全局）与 qtbase 私有头（取窗口的 `wl_surface`）。
///   把 `QtWaylandClient` 硬链进主程序 ⇒ 任何没装 qt6-wayland 的系统（纯 X11、
///   部分 GNOME/XFCE 机器）会**在启动时**因动态链接失败打不开 —— "保屏"不该有这种代价。
///   故：模块单独编、运行时 `dlopen`；加载失败/合成器不支持 ⇒ 应用侧回退 D-Bus。
///
/// 协议：`zwp_idle_inhibit_manager_v1`（wayland-protocols unstable v1）。
/// 语义与 mpv 在 Wayland 下的防息屏一致：由**合成器**直接抑制 idle，不依赖桌面
/// 是否实现 `org.freedesktop.ScreenSaver`（niri / sway 这类没有桌面服务的会话靠它）。
#ifdef __cplusplus
extern "C" {
#endif

/// 预热：创建 `QWaylandClientExtension` 对象，开始绑定全局。
/// 必须尽早调用 —— 全局绑定是 Qt 在事件循环里异步完成的，等到首次播放才创建会因
/// `isActive()` 仍为 false 而误判"合成器不支持"并回退 D-Bus。
/// 返回 1 = 已绑定；0 = 已创建、绑定待完成；负值 = 不可用。
int ib_idle_wl_init(void);

/// 给 `window`（`QWindow*`）的 `wl_surface` 建一个 idle inhibitor。
/// 成功返回 0 并写出句柄；失败返回负值：
///   -1 参数错；-2 合成器没有该全局；-3 / -4 Qt 没给出 wl_surface；-5 创建失败。
int ib_idle_wl_inhibit(void *window, void **out_handle);

/// 销毁 inhibitor（`handle` 来自 `ib_idle_wl_inhibit`）。
void ib_idle_wl_release(void *handle);

#ifdef __cplusplus
}
#endif
