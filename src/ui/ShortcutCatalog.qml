pragma Singleton
import QtQuick
import AppUi

// ══ 快捷键**唯一清单**（2026-11-07）══════════════════════════════════════
//   为什么要有它：以前"行为在 `FullscreenView`、说明在设置页手抄一份"，
//   两处必然会漂移（`[`/`]` 就是这样：说明写着 ±10 ms，实现改的是全局默认值，等于没反应）。
//   现在：
//     · `AppShortcuts.qml` 用 `Instantiator` **按这份清单实例化 `Shortcut`**；
//     · 设置 → 快捷键页 **按同一份清单渲染表格**。
//   ⇒ 加一个键只改这里一处，行为与文档同时到位。
//
//   字段：
//     seq    Qt 的键序列写法（`Shortcut.sequence`）
//     key    Qt.Key_* 整数（交给 `AppShortcuts.run()` 分发）
//     label  给用户看的动作名（要翻译）
//     group  分组标题（`""` = 不分组）
//
//   ⚠️ 只放**A 系统**（浏览/播放控制，窗口级、不依赖焦点）。
//      B 系统是面板里的标准焦点导航（Tab / ↑↓ / Enter / Esc），不在这里登记。
QtObject {
    id: root

    readonly property var entries: [
        // ── 翻页 / 滚动 ──
        //   ★ 条漫里**行为不同**的键**不复用原动作**：用 `wtSeq` / `wtLabel` 另立一条
        //     （`AppShortcuts` 按模式实例化 + 分发；`run()` 里也按模式走不同分支）。
        //     `wtSeq: ""` = 这条键在条漫里不做事。
        //   ⚠️ 序列名只能用 Qt 认得的：**`PgUp` / `PgDown`**，不是 `PageUp` / `PageDown`
        //     （后者 `QKeySequence::fromString` 解成无效键 ⇒ 快捷键从来没生效过，2026-12-08 实测）。
        { seq: "Left",      key: Qt.Key_Left,        label: qsTr("Previous page"),        group: qsTr("Browsing"),
          wtSeq: "Left", wtLabel: qsTr("Previous image") },
        { seq: "Right",     key: Qt.Key_Right,       label: qsTr("Next page"),            group: qsTr("Browsing"),
          wtSeq: "Right", wtLabel: qsTr("Next image") },
        { seq: "PgUp",      key: Qt.Key_PageUp,      label: qsTr("Previous page"),        group: qsTr("Browsing"),
          wtSeq: "PgUp", wtLabel: qsTr("Scroll up (one screen)") },
        { seq: "PgDown",    key: Qt.Key_PageDown,    label: qsTr("Next page"),            group: qsTr("Browsing"),
          wtSeq: "PgDown", wtLabel: qsTr("Scroll down (one screen)") },
        { seq: "Up",        key: Qt.Key_Up,          label: qsTr("Previous folder"),      group: qsTr("Browsing"),
          wtSeq: "Up", wtLabel: qsTr("Scroll up (¼ screen)") },
        { seq: "Down",      key: Qt.Key_Down,        label: qsTr("Next folder"),          group: qsTr("Browsing"),
          wtSeq: "Down", wtLabel: qsTr("Scroll down (¼ screen)") },
        //   条漫里 ↑↓ 被滚动占了 ⇒ 文件夹另给一对键（只在条漫里生效）
        { seq: "",          key: 0,                  label: "",                              group: "",
          wtSeq: "Ctrl+Up",   wtKey: 100001,      wtLabel: qsTr("Previous folder") },
        { seq: "",          key: 0,                  label: "",                              group: "",
          wtSeq: "Ctrl+Down", wtKey: 100002,      wtLabel: qsTr("Next folder") },

        // ── 播放 / 信息 ──
        { seq: "Space",     key: Qt.Key_Space,       label: qsTr("Play / pause slideshow"), group: qsTr("Playback"),
          wtSeq: "Space", wtLabel: qsTr("Start / stop auto-scroll") },
        //   没写 `wtSeq` ⇒ 两种模式共用这一条（条漫里同样能开关 OSD）
        { seq: "I",         key: Qt.Key_I,           label: qsTr("Show / hide info row"),  group: qsTr("Playback") },

        // ── 缩放（`=` 与 `+` 同键：美式键盘加号要 Shift）──
        { seq: "+",         key: Qt.Key_Plus,        label: qsTr("Zoom in"),              group: qsTr("Zoom") },
        { seq: "=",         key: Qt.Key_Equal,       label: qsTr("Zoom in"),              group: qsTr("Zoom") },
        { seq: "-",         key: Qt.Key_Minus,       label: qsTr("Zoom out"),             group: qsTr("Zoom") },

        // ── 幻灯片间隔（档位网格，见 appsettings.h）──
        //   条漫里 `[`/`]` 调的是**自动滚动速度**（同一个"更快/更慢"语义，两套动作）
        { seq: "[",         key: Qt.Key_BracketLeft, label: qsTr("Slideshow interval −"), group: qsTr("Playback"),
          wtSeq: "[", wtLabel: qsTr("Auto-scroll speed +") },
        { seq: "]",         key: Qt.Key_BracketRight, label: qsTr("Slideshow interval +"), group: qsTr("Playback"),
          wtSeq: "]", wtLabel: qsTr("Auto-scroll speed −") },

        // ── 窗口 / 面板 ──
        //   ★ 2026-11-07（用户）：**Windows 没有系统级的"切换全屏"快捷键** ——
        //     `Alt+Enter` / `F11` 都属于"应用自己实现"的惯例（系统只管
        //     `Win+↑/↓/←/→` 那套最大化 / 贴靠）。所以我们自己实现两个：
        //     `F11`（看图器/浏览器的通用惯例）与 `Alt+Enter`（游戏/播放器惯例）。
        { seq: "F11",        key: Qt.Key_F11,         label: qsTr("Toggle full screen"),    group: qsTr("Window") },
        { seq: "Alt+Return", key: Qt.Key_Return,      label: qsTr("Toggle full screen"),    group: qsTr("Window") },
        { seq: "Escape",     key: Qt.Key_Escape,      label: qsTr("Exit full screen"),      group: qsTr("Window") },
        { seq: "Menu",      key: Qt.Key_Menu,        label: qsTr("Open context menu (at view centre)"), group: qsTr("Window") },
        { seq: "Shift+F10", key: Qt.Key_F10,         label: qsTr("Open context menu (at view centre)"), group: qsTr("Window") }
    ]
}
