import QtQuick
import AppUi

// ══ A 系统：浏览 / 播放控制快捷键（**不依赖任何界面**）══════════════════════
//   分类（2026-11-07 定稿）：应用里两套键盘逻辑，互不干扰 ——
//     · **A（本文件）**：浏览/播放控制，窗口级 `Shortcut`，**直达 UiModel**，
//       与"谁持有焦点"无关；覆盖底栏那些动作（翻页/播放/缩放/间隔/信息行/全屏）。
//     · **B（面板）**：右键菜单 / 设置 / 关于 / 确认 / 密码 / 收藏列表 ——
//       基于焦点的标准导航（Tab / ↑↓ / Enter / Esc），由 `PopupPanel` / `ModalDialog`
//       两个基类保证语义；**不在这里实现**。
//     · tooltip（`HintBubble`）不属于任何一套：不接事件、不参与门控。
//
//   ★ 唯一的边界规则（不点名任何面板）：
//       A 生效 ⟺ 窗口是活动窗口 ∧ (activeFocusItem 为空 ∨ 它在 `scope` 子树里)
//     · 焦点为空 ⇒ **生效** —— 这正是"窗口 active 但没人持有焦点"那种形态（旧实现用
//       `Keys.onPressed`，焦点链一断，**所有**键都收不到，点画面也救不回来）；
//     · 焦点在面板里（面板都是 `Popup.Item` + `focus:true`，其 item 挂在窗口 overlay 下，
//       不在 `scope` 子树里）⇒ **A 整体让路**，键归面板；
//     · tooltip 从不拿焦点 ⇒ 天然不影响 A。
//
//   ★ 唤出右键菜单（用户 2026-11-07）：`Menu` 键 / `Shift+F10`，位置**一律视口中心**
//     —— 键盘唤起与"鼠标右键点在哪儿"是两套互不混用的逻辑。
Item {
    id: root
    objectName: "appShortcuts"        // 测试用它定位（不要改）
    //   清单条目数：测试拿它和"实际创建了多少个 Shortcut"对齐（防止两处漂移）
    readonly property int catalogSize: ShortcutCatalog.entries.length
    //   实际会创建的 `Shortcut` 数（条漫变体各多一条）—— 用例按它钉"清单 == 实例化"
    readonly property int bindingCount: bindings.length

    //   A 的作用域 = 查看界面根 item；焦点在它之外 ⇒ 认为面板拿着键盘
    property Item scope: null

    signal menuRequested()

    //   ★ 用**显式中间绑定**算可用性（不要写成一个大 JS 块：那样依赖追踪更脆，
    //     实测 `window.active` 变化时整块没有重新求值 ⇒ 快捷键一直 disabled）。
    readonly property var  _win:    root.Window.window
    readonly property bool _active: _win ? _win.active : false
    readonly property var  _focus:  _win ? _win.activeFocusItem : null

    function _inScope(item) {
        let p = item
        while (p) {
            if (p === root.scope) return true
            p = p.parent
        }
        return false
    }

    readonly property bool _focusInScope: _focus ? _inScope(_focus) : true
    //   ★ 不再自己检查 `_active`：`Shortcut` 本来**只在活动窗口里**才会被 Qt 触发，
    //     再读一次 `window.active` 只会在绑定层面引入脆弱性（实测它一抖就把快捷键全禁了）。
    //     这里只回答"焦点是不是被某个面板拿走了"。
    //   焦点为空、或焦点是**场景根**（`activeFocusItem` 有时就是 QQuickRootItem）
    //   ⇒ 没有面板拿着键盘 ⇒ A 生效。用 `parent === null` 判"场景根"最稳：
    //   面板里的 item 一定有 parent（挂在窗口 overlay 下）。
    readonly property bool _focusIsRoot: _focus === null || _focus.parent === null
    //   ⚠️ 不能叫 `enabled`：`Item` 自带 `enabled`，同名会遮蔽基类成员
    //     （QML 会报 "overrides a member of the base object"）。
    readonly property bool active: _focusInScope || _focusIsRoot

    //   键 → 动作（唯一实现；Shortcut 只负责"什么时候能触发"）
    function run(key) {
        //   ── 条漫：动作与页模式**不同**（滚动 / 自动滚动 / 文件夹另给键）──
        if (ui.viewer && ui.viewer.webtoon) {
            switch (key) {
            case 100001:            if (ui.viewer.prevFolderName !== "") ui.viewer.stepFolder(-1); return true
            case 100002:            if (ui.viewer.nextFolderName !== "") ui.viewer.stepFolder(1);  return true
            case Qt.Key_Up:         ui.viewer.webtoonScrollStep(-0.25); return true
            case Qt.Key_Down:       ui.viewer.webtoonScrollStep(0.25);  return true
            case Qt.Key_PageUp:     ui.viewer.webtoonScrollStep(-1);    return true
            case Qt.Key_PageDown:   ui.viewer.webtoonScrollStep(1);     return true
            case Qt.Key_Left:       ui.viewer.webtoonSeek(ui.viewer.cursor - 1); return true
            case Qt.Key_Right:      ui.viewer.webtoonSeek(ui.viewer.cursor + 1); return true
            case Qt.Key_Space:      ui.viewer.togglePlaying();          return true
            case Qt.Key_I:          ui.viewer.osdVisible = !ui.viewer.osdVisible; return true
            case Qt.Key_F11:
            case Qt.Key_Return:
            case Qt.Key_Enter:      ui.windowFullscreen = !ui.windowFullscreen; return true
            case Qt.Key_Escape:     ui.windowFullscreen = false; return true
            case Qt.Key_Plus:
            case Qt.Key_Equal:      root.zoom("in");  return true
            case Qt.Key_Minus:      root.zoom("out"); return true
            case Qt.Key_Menu:
            case Qt.Key_F10:        root.menuRequested(); return true
            //   `[` / `]` 在条漫里调的是**滚动速度**（×1.25 步进，10–2000 px/s）
            //   `[` = **加速**（px/s 变大，与页模式 `[` = 间隔变小 = 加速 同义）；
            //   `]` = 减速。方向别照抄幻灯片那边的符号。
            case Qt.Key_BracketLeft:
                ui.viewer.webtoonSpeed = Math.min(2000, Math.round(ui.viewer.webtoonSpeed * 1.25))
                return true
            case Qt.Key_BracketRight:
                ui.viewer.webtoonSpeed = Math.max(10, Math.round(ui.viewer.webtoonSpeed / 1.25))
                return true
            }
            return false        // 条漫里不认的键：**不落到页模式的动作上**（左右键等）
        }
        switch (key) {
        //   全屏**切换**：Windows 没有系统快捷键（`Alt+Enter`/`F11` 都是应用惯例），
        //   所以由我们实现；`Esc` 只负责"退出"（看图器惯例，不切换成进入）。
        case Qt.Key_F11:
        case Qt.Key_Return:
        case Qt.Key_Enter:       ui.windowFullscreen = !ui.windowFullscreen; return true
        case Qt.Key_Escape:      ui.windowFullscreen = false; return true
        case Qt.Key_Left:        if (ui.viewer) ui.viewer.stepPage(-1); return true
        case Qt.Key_Right:       if (ui.viewer) ui.viewer.stepPage(1); return true
        case Qt.Key_Up:          if (ui.viewer && ui.viewer.prevFolderName !== "")
                                     ui.viewer.stepFolder(-1)
                                 return true
        case Qt.Key_Down:        if (ui.viewer && ui.viewer.nextFolderName !== "")
                                     ui.viewer.stepFolder(1)
                                 return true
        case Qt.Key_PageUp:      if (ui.viewer) ui.viewer.stepPage(-1); return true
        case Qt.Key_PageDown:    if (ui.viewer) ui.viewer.stepPage(1); return true
        case Qt.Key_Space:       if (ui.viewer) ui.viewer.togglePlaying(); return true
        case Qt.Key_BracketLeft:  ui.stepSlideshowInterval(-1); return true
        case Qt.Key_BracketRight: ui.stepSlideshowInterval(1); return true
        case Qt.Key_I:           if (ui.viewer) ui.viewer.osdVisible = !ui.viewer.osdVisible
                                 return true
        case Qt.Key_Plus:
        case Qt.Key_Equal:       root.zoom("in"); return true
        case Qt.Key_Minus:       root.zoom("out"); return true
        case Qt.Key_Menu:
        case Qt.Key_F10:         root.menuRequested(); return true
        }
        return false
    }

    signal zoomRequested(string dir)

    //   `+`/`-` 的档位表在 `FullscreenView`（与右键菜单同一入口），这里只转发
    function zoom(dir) { root.zoomRequested(dir) }

    //   ★ 所有 `Shortcut` **由清单实例化**（`src/ui/ShortcutCatalog.qml` 是唯一事实源）：
    //     加一个键只改清单一处 —— 行为与设置页的说明同时到位，不会再漂移。
    //     用 `Instantiator` 而不是 `Repeater`：`Shortcut` 不是 Item，Repeater 只接受可视项。
    //   条漫里**行为不同的键不复用原动作**：清单里带 `wtSeq` 的条目会**额外**实例化一个
    //   只在条漫里生效的 `Shortcut`（同一物理键，两套动作，互斥使能）。
    readonly property bool webtoonNow: ui.viewer ? ui.viewer.webtoon : false
    readonly property var bindings: {
        const out = []
        for (let i = 0; i < ShortcutCatalog.entries.length; ++i) {
            const e = ShortcutCatalog.entries[i]
            //   ★★ 三种情况（2026-12-09 修"条漫里 OSD 快捷键无效"）：
            //     · 没写 `wtSeq` ⇒ **两种模式同一个动作**，共用一条绑定（`wt: null`）。
            //       以前这里写死 `wt: false` ⇒ 条漫下这条键**直接没有可用绑定**，
            //       于是 `run()` 的条漫分支里明明有 `I` / `F11` / `+` / `-` / `Menu`，
            //       按下去却什么都不发生（用户实测报的就是这个）。
            //     · 写了 `wtSeq` ⇒ 条漫换一套动作，另立一条（互斥使能）。
            //     · `wtSeq: ""` ⇒ 条漫里不做事（不建绑定）。
            if (e.seq)   out.push({ seq: e.seq,  key: e.key, wt: (e.wtSeq === undefined ? null : false) })
            if (e.wtSeq) out.push({ seq: e.wtSeq, key: (e.wtKey !== undefined ? e.wtKey : e.key), wt: true })
        }
        return out
    }
    Instantiator {
        model: root.bindings
        delegate: Shortcut {
            required property var modelData
            sequence: modelData.seq
            //   `wt === null` = 两种模式都生效（同一个动作）
            enabled: root.active && (modelData.wt === null || modelData.wt === root.webtoonNow)
            onActivated: root.run(modelData.key)
        }
    }
}
