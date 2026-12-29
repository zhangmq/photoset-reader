import QtQuick
import QtQuick.Controls
import QtQuick.Window
import AppUi

// ══ 应用入口（**只有一个查看界面**）══════════════════════════════════════════
//   2026-10-31 定案（用户）：砍掉「浏览」屏与「图集库」抽屉 —— 没有 start screen，
//   没有空态块（无文字、无按钮）。没有来源时窗口就是空白，只保留两件事：
//     · **整窗接受文件拖放**（文件夹 / 压缩包 / 文件）⇒ `ui.openPath()`；
//     · 「打开」相关与不常用的功能**以后进右键菜单**（这一批不做）。
//   ⚠️ 根对象必须是 Window：否则 QQmlApplicationEngine 拿不到窗口（显示与截图都会失败，
//      实测报 "[shot] 根对象不是 QQuickWindow"）
ApplicationWindow {
    id: appWindow
    width: 1500
    height: 950
    visible: true
    color: Theme.bgBase
    title: "photoset-reader"

    //   ★ 窗口**看不见**（最小化 / 隐藏）⇒ 用**现有的暂停**把它停掉（就是 `playing`，
    //     不另加状态）。回来时接着播；用户自己停的不动。
    //     · 判据只用 visibility：Minimized / Hidden 才算；**失焦不算** —— 被别的窗口
    //       盖住时画面仍在屏上，用户可能正看着（用户 2026-12-09 定）。
    //     · 恢复走 `setPlaying(true)`：它会把条漫的 dt 基准（`m_wtLastMs`）与幻灯片的
    //       间隔起点（`m_reqAt`）归零 ⇒ 隐藏期间"攒下的时间"不会在回来时补跳一屏。
    //     · `onVisibilityChanged` 是 `QWindow::visibilityChanged(Visibility)` 的处理器，
    //       直接写 `visibility` 会被当成**注入的信号参数**（Qt 6 已弃用：
    //       "Parameter "visibility" is not declared. Injection of parameters …"）⇒
    //       显式用根属性 `appWindow.visibility`。
    property bool resumePlayback: false
    onVisibilityChanged: {
        if (!ui.viewer) return
        const hidden = (appWindow.visibility === Window.Minimized
                        || appWindow.visibility === Window.Hidden)
        if (hidden) {
            if (ui.viewer.playing) { resumePlayback = true; ui.viewer.playing = false }
        } else if (resumePlayback) {
            resumePlayback = false
            ui.viewer.playing = true
        }
    }

    // ★ 唯一的界面：查看。它自己管浮层显隐 / 键盘 / 设置对话框；
    //   `focus` 绑定在组件里（这里**不要**再绑 —— 实例级绑定会覆盖组件里的那一份，见 07 §五）。
    // ══ 加密压缩包：要密码（**全局唯一实例**；设计 22 §6）══════════════════
    //   驱动字段全在 `UiModel`：扫描期（打不开）与解码期（浏览进度文件）共用同一个框。
    PasswordDialog {
        id: passwordDialog
        pathLabel: ui.passwordPromptPath
        errorText: ui.passwordPromptError
        showSavePassword: ui.passwordPromptCanSave
        savePasswordDefault: ui.passwordPromptSaveDefault
        onSubmitted: function (pw, reuse, save) { ui.submitPassword(pw, reuse, save) }
        onCancelled: ui.cancelPassword()
    }
    Connections {
        target: ui
        function onPasswordPromptChanged() {
            if (ui.passwordPromptVisible && !passwordDialog.visible)
                passwordDialog.open()
            else if (!ui.passwordPromptVisible && passwordDialog.visible)
                passwordDialog.close()
        }
    }

    FullscreenView {
        id: viewerView
        anchors.fill: parent
        // ★「收藏」（★）的规则见设计 18 §7 —— 段 2 接「保存阅读进度」；本段按钮只占位
    }

    // ★ 没有来源时的占位（用户 2026-11-02）：一个虚线拖放框 + 两行说明。
    //   它是**纯展示**（内部没有 MouseArea），所以不会挡住下面 DropArea 的拖放。
    Item {
        id: emptyState
        anchors.fill: parent
        visible: ui.viewer === null

        Canvas {                       // 虚线圆角框（拖放区）
            id: dropZone
            anchors.centerIn: parent
            width: Math.min(parent.width - 160, 560)
            height: 300
            //   描边色**绑定成属性**：换主题（浅 ↔ 深）时颜色会变，Canvas 必须跟着重画
            //   （Canvas 不会因为 strokeStyle 的来源变了就自己重绘）。
            property color strokeColor: Theme.borderL5
            //   ⚠️ Canvas 的第一次 paint 可能发生在拿到尺寸之前 ⇒ 显式请求一次；
            //      尺寸/主题变了也重画（否则只画一次、还是空画布）。
            Component.onCompleted: requestPaint()
            onWidthChanged: requestPaint()
            onHeightChanged: requestPaint()
            onStrokeColorChanged: requestPaint()
            onPaint: {
                const ctx = getContext("2d")
                ctx.reset()
                ctx.strokeStyle = dropZone.strokeColor   // 虚线要当图形看 ⇒ 比浮层描边亮一档
                ctx.lineWidth = 1
                ctx.setLineDash([6, 6])
                //   Canvas 2D 没有 roundedRect ⇒ 自己拼四条边 + 四个圆角
                const w = width - 1, h = height - 1, r = Theme.radiusLg
                const HALF_PI = Math.PI / 2
                ctx.beginPath()
                ctx.moveTo(r + 0.5, 0.5)
                ctx.lineTo(w - r, 0.5)
                ctx.arc(w - r, r, r, -HALF_PI, 0)
                ctx.lineTo(w, h - r)
                ctx.arc(w - r, h - r, r, 0, HALF_PI)
                ctx.lineTo(r + 0.5, h)
                ctx.arc(r, h - r, r, HALF_PI, Math.PI)
                ctx.lineTo(0.5, r)
                ctx.arc(r, r, r, Math.PI, Math.PI + HALF_PI)
                ctx.closePath()
                ctx.stroke()
            }
        }
        Column {
            anchors.centerIn: parent
            spacing: Theme.spaceMd
            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                text: Theme.icFolder
                font.family: iconFont
                font.pixelSize: 56
                color: Theme.textSecondary
            }
            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                text: qsTr("Drop a folder, archive or image here")
                color: Theme.textPrimary
            }
            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                text: qsTr("You can also right-click → Open…")
                color: Theme.textCaption
                font.pointSize: Theme.fontSm
            }
        }
    }

    // ★ **整窗接受拖放**（2026-11-07 用户：有图时也要能拖新的进来）。
    //   以前 `enabled: ui.viewer === null` —— 理由是"有来源时那块是画布的手势区"，
    //   但文件拖放走的是 `DragEnter/DragMove/Drop`，与鼠标 press/move（画布平移）是
    //   **两条独立的分发链**，`MouseArea` 根本不收拖放事件 ⇒ 那个顾虑不成立。
    //   · 面板（设置/确认/密码…）打开时不接：否则会替换掉背后那个来源，用户会莫名其妙
    //     （判据复用 A 系统的：面板拿着键盘 ⇒ `panelsOpen`）；
    //   · 替换旧来源是安全的：`UiModel::dropSource()` 会先 `autosaveProgress()`
    //     把进度补写一次（只读模式下不写）；
    //   · 只取第一个 URL，非本地 URL 由 `ui.openPath` 忽略。
    DropArea {
        anchors.fill: parent
        enabled: !viewerView.panelsOpen
        keys: ["text/uri-list"]
        onDropped: (drop) => {
            if (drop.urls.length > 0) ui.openPath(drop.urls[0])
        }
    }

    // ★ 扫描因应用限制跳过目录/容器入口：**驻留提示**（不是 toast）。
    //   只有真的有限制跳过时才出现；普通扫描完成仍走下面的瞬时 toast。
    Rectangle {
        id: scanSkipBar
        visible: ui.scanSkipsVisible
        z: 1000
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.top: parent.top
        anchors.topMargin: Theme.spaceLg
        width: Math.min(parent.width - Theme.spaceLg * 2, 680)
        height: skipRow.implicitHeight + Theme.spaceSm * 2
        color: Theme.bgBase
        radius: Theme.radiusMd
        border.width: Theme.borderW
        border.color: Theme.borderL3

        Row {
            id: skipRow
            anchors.verticalCenter: parent.verticalCenter
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.leftMargin: Theme.spaceMd
            anchors.rightMargin: Theme.spaceMd
            spacing: Theme.spaceSm

            Text {
                width: parent.width - detailsButton.implicitWidth - dismissButton.implicitWidth
                       - parent.spacing * 2
                elide: Text.ElideRight
                text: qsTr("Not scanned because of limits: %1").arg(ui.scanSkips.length)
                color: Theme.textPrimary
                verticalAlignment: Text.AlignVCenter
            }
            Button {
                id: detailsButton
                variant: "outline"
                label: qsTr("Details")
                onClicked: scanSkipPopup.open()
            }
            Button {
                id: dismissButton
                variant: "outline"
                label: qsTr("Dismiss")
                onClicked: ui.dismissScanSkips()
            }
        }
    }

    Popup {
        id: scanSkipPopup
        modal: true
        width: Math.min(appWindow.width - Theme.spaceLg * 2, 760)
        height: Math.min(appWindow.height - Theme.spaceLg * 2, 560)
        x: Math.round((appWindow.width - width) / 2)
        y: Math.round((appWindow.height - height) / 2)
        closePolicy: Popup.CloseOnEscape | Popup.CloseOnPressOutside
        onAboutToShow: KeyboardCapture.acquire(scanSkipPopup)
        onClosed: KeyboardCapture.release(scanSkipPopup)
        Component.onDestruction: KeyboardCapture.release(scanSkipPopup)

        contentItem: Item {
            id: popupRoot
            Column {
                id: popupColumn
                anchors.fill: parent
                anchors.margins: Theme.spaceLg
                spacing: Theme.spaceSm

                Text {
                    id: popupTitle
                    width: parent.width
                    wrapMode: Text.WordWrap
                    text: qsTr("Not scanned because of limits")
                    color: Theme.textPrimary
                    font.bold: true
                }
                Text {
                    id: popupHint
                    width: parent.width
                    wrapMode: Text.WordWrap
                    text: qsTr("These entries were not included. You can adjust the settings or extract the archive yourself.")
                    color: Theme.textSecondary
                }
                ListView {
                    id: skipList
                    width: parent.width
                    height: parent.height - popupTitle.height - popupHint.height
                            - closeButton.height - parent.spacing * 3
                    clip: true
                    model: ui.scanSkips
                    delegate: Text {
                        width: skipList.width
                        wrapMode: Text.WordWrap
                        text: (modelData.reason || "") + (modelData.detail ? " (" + modelData.detail + ")" : "")
                              + "\n" + (modelData.path || "")
                        color: Theme.textPrimary
                        bottomPadding: Theme.spaceSm
                    }
                }
                Button {
                    id: closeButton
                    variant: "outline"
                    label: qsTr("Close")
                    onClicked: scanSkipPopup.close()
                }
            }
        }
    }

    // ★ 瞬时提示（浮层）：**不占位**，锚在窗口底部居中 —— 显隐不改变任何布局。
    //   文案/触发序号都来自 `ui`（失败与不支持一律走它，**不写入磁盘**）。
    Toast {
        id: toast
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: Theme.spaceLg
        y: anchors.bottomMargin + (visible ? 0 : Theme.spaceSm)   // 出现时轻微上浮
        opacity: 0
    }
    Connections {
        target: ui
        function onNotificationChanged() {
            toast.show(ui.notification, ui.notificationSeq)
        }
    }
    Component.onCompleted: {
        // 程序化面板（密码框等）没有 opener 时，B 的焦点回退目标。
        KeyboardCapture.focusFallback = viewerView
        if (ui.notification !== "")
            toast.show(ui.notification, ui.notificationSeq)
    }
}
