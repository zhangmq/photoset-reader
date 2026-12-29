pragma Singleton
import QtQuick

// ══ 键盘捕获（A 系统与 B 系统的唯一显式边界）══════════════════════════════
//   A（窗口级快捷键）与 B（面板焦点导航）是两套独立机制：
//     · A 不再读取 activeFocusItem；面板打开/关闭由它们自己显式登记；
//     · B 继续使用 Qt focus（Tab / 方向键 / Enter / Esc）。
//
//   ★ 所有 `Popup` 面板的公共基类（ModalDialog / PopupPanel / PopupMenu）
//     在 aboutToShow / closed 里 acquire / release；raw Popup 自己登记。
//     HintBubble、OSD、预览条不登记（它们不拥有键盘）。
//   ★ 用 owner 列表而不是 depth：组件被销毁、被同一事件里关闭/重开时，
//     不会因为重复 release 把其他面板的捕获误清掉。
QtObject {
    id: root

    //   由 Main.qml 在窗口创建后指向查看界面的焦点锚点。
    //   仅供没有 opener 的程序化面板（例如密码框）关闭后恢复 B 的焦点；
    //   不参与 A 的可用性判断。
    property Item focusFallback: null

    property var owners: []
    readonly property int captureCount: owners.length
    readonly property bool captured: captureCount > 0

    function acquire(owner) {
        if (!owner || owners.indexOf(owner) >= 0)
            return
        owners = owners.concat([owner])
    }

    function release(owner) {
        if (!owner || owners.indexOf(owner) < 0)
            return
        owners = owners.filter(function (x) { return x !== owner })
    }

    //   ★ 只做“没有 opener 时的兜底”，不抢 Qt 自己的焦点归位：
    //     opener 可获焦时 Qt 会在 Popup 关闭时把焦点还给它；
    //     程序化弹出的面板（例如密码框）没有 opener，才回退到查看界面。
    function restoreFocusAfterClose(previousFocus) {
        const fallback = focusFallback
        Qt.callLater(function () {
            if (captured)
                return
            if (previousFocus && previousFocus.parent && previousFocus.visible)
                return
            if (fallback && fallback.visible)
                fallback.forceActiveFocus()
        })
    }
}
