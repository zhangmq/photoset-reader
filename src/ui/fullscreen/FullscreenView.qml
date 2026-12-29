import QtQuick
import QtQuick.Window
import AppUi

// ══ 全屏（沉浸）视图 ══════════════════════════════════════════
//   设计 §3.1：**图片用整个窗口**，所有控件是**覆盖其上的浮层**；
//   浮层显隐不改变画面尺寸、不引起重排（overlay 架构，不做任何占位布局）。
//   · 画布与浮层**跟随主题**（用户 2026-10-11 定案；浅色模式 = 浅底 + 深字）
//   · 自动隐藏**照抄 vsr-player，不用计时器**：
//       `showUi = 顶栏热区 || 底栏热区 || 弹层打开`，状态写回 ViewModel
//     （vsr-player main.qml 原话："移出热区立即隐藏，无计时器"）
//   · 控件条显隐是**纯 UI 本地状态**（鼠标热区派生）：只在本文件里算，不进任何 model
//     （用户 2026-10-20：它只是"鼠标 hover 影响的行为"，不是业务状态）
Item {
    id: root
    objectName: "fullscreenView"      // 测试按名字拿根项（`appShortcuts` 同一套做法）

    // ★ 2026-10-31：只剩查看界面 + **右键菜单**；本视图不再对顶栏/底栏发动作信号
    //   （打开 / 保存 / 缩放算法 / 设置 全在菜单里，见文件末尾 `contextMenu`）。

    // 本屏是不是**双幅**（两个位置 → 并排两张图）；`keyCount` = 本屏位置数（1 或 2）。
    //   ★ 坏的位置**留空位**：`keyCount` 仍是 2（两格都占着），那一格只是没图。
    readonly property bool twoUp: ui.viewer ? ui.viewer.keyCount > 1 : false
    //   条漫（Webtoon）模式：整套阅读交互的另一半（用户 2026-12-08）
    readonly property bool webtoon: ui.viewer ? ui.viewer.webtoon : false

    // 这一屏的画面**由 CPU 项出**还是由 GPU 项出（设计 16 §五）：
    //   ① 选了 `Smooth (Qt)` 或 `Nearest` —— 这两项是**软件路径的能力**：
    //      · Smooth = Qt 的平滑缩放；
    //      · Nearest = Qt 的 `FastTransformation`（真·像素完美：不缩放、不转色彩空间）；
    //      （用户 2026-12-09 定：Nearest 从 GPU 挪到软件路径 —— 它原本要跳过线性化趟，
    //        而那一趟同时也是"翻转一次"的环节，少跑一趟就要额外补偿朝向，不值得。）
    //   ② 场景图后端是 software —— `QQuickRhiItem` 在软件后端下什么都不画，
    //      此时**无论选了什么算法**都降级成 Qt 平滑（画质不保证，见设计 16 §五）。
    //   ⇒ 两个项都建出来、按这个布尔切 `visible`（不画的那个不参与渲染）。
    readonly property bool cpuScale: (ui.viewer
                                       && (ui.viewer.scaleAlgorithm === "smooth"
                                           || ui.viewer.scaleAlgorithm === "nearest"))
                                     || ui.softwareBackend

    //   dpr 取**窗口的** `devicePixelRatio`（QQuickWindow 的属性），不是 `Screen` 的：
    //     窗口在两块缩放不同的显示器之间移动时，变的是**窗口的有效 dpr**。
    //   ★ 视口（窗口尺寸 + dpr）由**画布组件壳自己**推给模型 —— 它有 `geometryChange()`
    //     / `itemChange()`，组件自己就是视口；QML 不再监听窗口事件（用户 2026-12-09）。
    readonly property real dpr: (Window.window && Window.window.devicePixelRatio > 0)
                                ? Window.window.devicePixelRatio : 1
    // ── 幻灯片时的"鼠标静止"处理（参考 vsr-player 的 CursorAutoHide）────────
    //   播放中且鼠标静止 2.5 s ⇒ 隐藏指针并收起浮层；任何鼠标移动 / 按键立刻恢复。
    readonly property bool playing: ui.viewer ? ui.viewer.playing : false
    //   指针是否在"功能区"（顶栏 / 底栏 / 预览条 / 弹层）
    readonly property bool pointerInChrome: topBar.mouseInRegion || bottomBar.mouseInRegion
                                            || bottomBar.popupOpen || bottomBar.previewStripVisible
    property bool cursorHidden: false
    function wakeUi() {
        if (root.cursorHidden)
            root.cursorHidden = false
        if (root.playing)
            idleTimer.restart()
    }
    Timer {
        id: idleTimer
        interval: 2500
        repeat: false
        running: root.playing
        //   ★ 鼠标停在功能区（顶/底栏区域、预览条）⇒ **不自动隐藏**（用户 2026-11-04）：
        //     否则播放中指针不动几秒，UI 连同指针一起消失，正在用的控件抓不到。
        onTriggered: {
            if (!root.playing || root.cursorHidden) return
            if (root.pointerInChrome) { idleTimer.restart(); return }
            root.cursorHidden = true
        }
    }
    //   指针进入功能区 ⇒ 立刻恢复指针/浮层，并重新计时（避免"鼠标没动"被当成静止）
    onPointerInChromeChanged: {
        if (!root.pointerInChrome) return
        if (root.cursorHidden) root.cursorHidden = false
        if (root.playing) idleTimer.restart()
    }
    Connections {
        target: ui.viewer
        enabled: ui.viewer !== null
        function onPlayingChanged() {
            if (ui.viewer.playing) idleTimer.restart()
            else { idleTimer.stop(); root.cursorHidden = false }
        }
    }

    // ── 浮层显隐：纯函数（照抄 vsr-player main.qml）──
    //   ★ 显示条件（用户 2026-11-04 定稿）：
    //     底栏 = 指针在底栏（轨道+控制条）内、或**预览条在屏**（不是"指针在预览条里"）；
    //     预览条 = 指针在进度条 或 预览条内（见 `FullscreenBottomBar.previewStrip.visible`）。
    readonly property bool showUi: !root.cursorHidden
                                   && (topBar.mouseInRegion || bottomBar.mouseInRegion
                                       || bottomBar.popupOpen || bottomBar.previewStripVisible)

    // ── 设置对话框（两屏同一实现；当前阶段单纯 UI）──
    SettingsDialog {
        id: settingsDialog
    }

    // ── 关于（用户 2026-11-06）：右键菜单 →「关于」──
    AboutDialog {
        id: aboutDialog
    }

    // ── 呈现回执 ──
    //   · 条漫播放：FrameAnimation 每帧推进自动滚动（每帧都调 viewer.framePresented）；
    //   · 页模式：FrameAnimation 只在有 `presentationPending` 时维持帧循环，**triggered
    //     本身不算呈现回执**——它在当前帧真正渲染之前。页模式回执改挂窗口的
    //     `afterFrameEnd`（场景图提交完这一帧之后才调 viewer.framePresented），
    //     保证 `m_shownAtMs` / 挂闹钟锚定在画面已经渲染之后（viewer 的帧号比较保证
    //     每屏只认第一次回执）。
    FrameAnimation {
        running: ui.viewer !== null
                 && ((ui.viewer.playing && ui.viewer.webtoon)
                     || ui.viewer.presentationPending)
        onTriggered: {
            if (ui.viewer !== null && ui.viewer.playing && ui.viewer.webtoon)
                ui.viewer.framePresented()
        }
    }
    Connections {
        target: root.Window.window
        function onAfterFrameEnd() {
            if (ui.viewer !== null && ui.viewer.presentationPending)
                ui.viewer.framePresented()
        }
    }
    Rectangle {
        anchors.fill: parent
        color: Theme.bgBase                 // 画布底（跟随主题；用 DSH alias 令牌）
    }

    // ══ 画布：**一个铺满窗口的保留模式组件**（用户 2026-12-09）════════════════
    //   页模式 / 双幅 / 条漫都只有这一个容器：
    //     · 模型里存一份**留存的**"画面上的每张图"（`app::CanvasSource`：图 + 原图矩形 +
    //       目标矩形 + 缩放；页模式 1~2 条、条漫 N 条，一页到了就填一条）；
    //     · 几何（zoom / pan / fit / 居中 / 夹取）全在模型算完，容器一个几何数都不存；
    //     · 每次绘制 = 清屏 + 把清单里每张都画一遍；缺图先不画，图到了模型发
    //       `surfacesChanged` ⇒ 再整份画一次。
    //   GPU 走 `GpuScalerItem`（shader），软件后端 / `Smooth` 走 `CpuScalerItem`。
    Item {
        id: canvas
        anchors.fill: parent
        clip: true


        GpuScalerItem {
            anchors.fill: parent
            visible: !root.cpuScale
            algorithm: ui.viewer ? ui.viewer.scaleAlgorithm : "lanczos3"
            tileRender: ui.viewer ? ui.viewer.tileRender : false
            canvasSource: ui.viewer          // 视口由组件壳按自己的尺寸推给模型
        }
        CpuScalerItem {
            anchors.fill: parent
            visible: root.cpuScale
            algorithm: ui.viewer ? ui.viewer.scaleAlgorithm : "smooth"
            canvasSource: ui.viewer
        }

        //   ★ 交互层：拖动 / 滚轮 / 右键菜单（原来两套画布各有一份，现在只剩一份）
        MouseArea {
            objectName: "canvasInput"          // UI 契约测试按名字找它（指针可见性只能读属性，不能截图）
            anchors.fill: parent
            acceptedButtons: Qt.LeftButton | Qt.RightButton
            //   ★ `hoverEnabled` 是"鼠标静止 ⇒ 隐藏指针"的前提（用户 2026-11-02 定的行为）：
            //     ① 指针**形状**要跟着 `cursorHidden` 走（这才是"指针消失"，浮层收起只是另一半）；
            //     ② 不按任何键的移动也要到 `onPositionChanged`，否则指针藏起来后摇鼠标唤不回来。
            //     统一画布重构时这一层是从页画布那层并过来的，`hoverEnabled` 与 Blank 分支丢了。
            hoverEnabled: true
            property bool dragging: false
            property real lastX: 0
            property real lastY: 0
            cursorShape: root.cursorHidden ? Qt.BlankCursor
                                           : (dragging ? Qt.ClosedHandCursor : Qt.OpenHandCursor)
            onClicked: (m) => {
                root.wakeUi()
                if (m.button === Qt.RightButton) root.openContextMenu(canvas, m.x, m.y)
            }
            onPressed: (m) => {
                root.wakeUi()
                if (m.button !== Qt.LeftButton) return
                dragging = true
                lastX = m.x
                lastY = m.y
            }
            onReleased: dragging = false
            onCanceled: dragging = false
            onPositionChanged: (m) => {
                root.wakeUi()
                if (!dragging || !ui.viewer) return
                if (root.webtoon)
                    ui.viewer.webtoonScrollY = ui.viewer.webtoonScrollY - (m.y - lastY)
                else
                    //   ★ `panBy` 收**逻辑像素**、内部按 dpr 换算（唯一换算点）——
                    //     这里**不许**再乘 dpr（2026-12-10 修：那会让 dpr=2 的屏上拖拽 2 倍快）。
                    ui.viewer.panBy(m.x - lastX, m.y - lastY)
                lastX = m.x
                lastY = m.y
            }
            onWheel: (w) => {
                root.wakeUi()
                if (!ui.viewer) return
                if (w.modifiers & Qt.ControlModifier) {          // Ctrl+滚轮 = 缩放 / 列宽
                    //   ★ 锚点两种模式不一样（用户 2026-12-10）：
                    //     页模式 = **指针位置**（缩放前后锚点下面的内容不动，设计 01 §591）；
                    //     条漫 = 列宽倍率，列本来就居中 ⇒ 以**窗口中心线**为锚点。
                    if (root.webtoon)
                        ui.viewer.zoomStep(w.angleDelta.y > 0 ? +1 : -1)
                    else
                        ui.viewer.zoomStepAt(w.angleDelta.y > 0 ? +1 : -1, w.x, w.y)
                    return
                }
                //   ★ 条漫**单独滚轮**的步长按视口比例走（2026-12-09 用户定）：
                //     一格（`angleDelta` 120）= 视口高的 **15%**（≈162 逻辑像素 @1080）。
                //     Ctrl+滚轮是**另一条分支**（缩放 / 列宽，见上面 `zoomStep`），不受影响。
                //     按视口比例算 ⇒ 换窗口大小 / 换 dpr 手感一致（模型内部再乘 dpr）。
                //   ★ 以 `angleDelta` 为准：鼠标在部分平台（X11/Wayland 平滑滚动）也会带一个
                //     **很小的** `pixelDelta`（几像素），优先用它会让滚轮看起来"几乎不动"。
                //     触控板通常只给 `pixelDelta`（连续量，一秒几十个事件）⇒ 原样用。
                const dy = (w.angleDelta.y !== 0)
                           ? (w.angleDelta.y / 120.0) * root.height * 0.15
                           : w.pixelDelta.y
                const dx = (w.angleDelta.x !== 0)
                           ? (w.angleDelta.x / 120.0) * root.width * 0.15
                           : w.pixelDelta.x
                if (root.webtoon) {
                    ui.viewer.webtoonScrollY = ui.viewer.webtoonScrollY - dy
                    return
                }

                //   ★ 页模式：滚轮上下 = 上一页 / 下一页（用户 2026-12-29）。
                //     此前页模式滚轮只平移（2026-12-23）；现在翻页交给滚轮，平移由左键拖拽负责。
                //     `dy` 用与上面相同的口径，只取方向：向上（>0）上一页，向下（<0）下一页。
                if (dy !== 0) {
                    ui.viewer.stepPage(dy > 0 ? -1 : 1)
                    return
                }
                //   横向滚轮仍只平移（`panBy` 的参数是"内容随指针移动"，
                //   滚轮向右要显示右侧 ⇒ 横向取反）。
                if (dx !== 0) ui.viewer.panBy(-dx, 0)
            }
        }
    }

    // ── Loading 浮层（新序列 notReady / 前进到扫描边界时显示）─────────────
    //   设计：**不占位、不重排**（浮层盖在画面之上）；跟随主题；不透明 bgBase；
    //         转圈用**声明式动画**（RotationAnimator，不是 Timer）
    //   ★ 只有两种 loading（用户 2026-10-13）：① 序列 notReady（count==0 且没扫完）
    //     ② 前进到扫描边界。**正常"图还没解码好"不算** ✓
    Rectangle {
        id: loadingLayer
        objectName: "loadingLayer"          // 截图/用例侧靠它定位
        anchors.fill: parent
        color: Theme.bgBase
        visible: ui.viewer ? ui.viewer.loading : false
        opacity: visible ? 1 : 0
        Behavior on opacity { NumberAnimation { duration: Theme.durMed; easing.type: Easing.OutCubic } }

        Column {
            anchors.centerIn: parent
            spacing: Theme.spaceMd

            Spinner {
                anchors.horizontalCenter: parent.horizontalCenter
                size: 32
                lineWidth: 3
                running: loadingLayer.visible
            }

            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                text: qsTr("Loading…")
                color: Theme.textSecondary
                font.pointSize: Theme.fontSm
            }
        }
    }

    // ★ 拒绝了密码 ⇒ 这张图拿不到：给一句说明，别只留一块空白（用户 2026-11-03）
    //   弹框还在时不显示（由弹框说明情况）
    Text {
        anchors.centerIn: parent
        z: 1
        visible: ui.viewer !== null && ui.viewer.screenNeedsPassword && !ui.passwordPromptVisible
        text: qsTr("No password, cannot view")
        color: Theme.textSecondary
    }

    // ★ 空来源（打开成功但 0 条）：别留一整块黑。扫描中报进度，扫完给说明。
    Column {
        anchors.centerIn: parent
        spacing: Theme.spaceSm
        z: 1
        //   ★ loading 浮层（转圈）出现时**不要**同时显示这块空占位 —— 两者都居中，会叠在一起
        //     （用户 2026-11-03：等图时"spin 和空占位重叠"）
        visible: ui.viewer !== null && ui.viewer.totalPages === 0 && !ui.viewer.loading
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            text: ui.scanning ? qsTr("Scanning…") : qsTr("Nothing to show here")
            color: Theme.textPrimary
        }
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            text: ui.scanning ? qsTr("%1 files found").arg(ui.discoveredCount)
                              : qsTr("Try another folder, or right-click → Open…")
            color: Theme.textCaption
            font.pointSize: Theme.fontSm
        }
    }

    // 切画面复位手势态：**归 `UiModel`**（它连 viewer 的 imageAChanged/imageBChanged 做，
    //   `zoomLocked` 时保留）—— QML 里不再有这段逻辑。

    // ⚠️ 2026-10-11：**移除"点击画面任意位置跳页"** —— 用户指出这不应是最终应用行为
    //    （demo 阶段曾用左右半屏跳页；最终交互待用户定义，见设计 §3.2 待定项）

    // ── 顶部 OSD 浮层 ──
    FullscreenTopBar {
        id: topBar
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        overlaysVisible: root.showUi
        hasSource: ui.viewer !== null
        scanning: ui.scanning
        discoveredCount: ui.discoveredCount
        favorited: ui.sourceFavorited
        favoriteDisabled: ui.favoriteDisabled
    progressReadOnly: ui.progressReadOnly
        onScanCancelRequested: cancelScanDialog.open()
        onFavoriteToggled: root.toggleFavorite()
        // 没有条目时显示 `0 / 0`（不能是 `1 / 0`：空目录也是一种合法状态）
        progressText: !ui.viewer ? ""
                      : ui.viewer.totalPages > 0
                        ? ((ui.viewer.currentPage + 1) + " / " + ui.viewer.totalPages)
                        : "0 / 0"
        fileName: ui.viewer ? ui.viewer.currentName : ""
        relativePath: ui.viewer ? ui.viewer.relativePath : ""
    }

    // ── 底部类播放器控制条 ──
    //   ★ 2026-10-31（用户）：**没有来源时，不依赖文件的控件照样可用** —— 它们改的是**全局默认**
    //     （画面缩放 / 阅读版面 / 循环 / 切换速度），下一次打开来源时由
    //     `applyViewerDefaults()` 生效；依赖文件上下文的（上/下一张、播放、上/下一文件夹、时间轴、
    //     锁定缩放、OSD）由 `hasSource` 禁用。
    FullscreenBottomBar {
        id: bottomBar
        anchors.bottom: parent.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        hasSource: ui.viewer !== null
        index: ui.viewer ? ui.viewer.cursor : 0
        count: ui.viewer ? ui.viewer.count : 0
        fitMode: ui.viewer ? ui.viewer.fitMode : ui.fitMode
        doublePage: ui.viewer ? ui.viewer.doublePage : ui.defaultLayout === 1
        loopMode: ui.viewer ? ui.viewer.loopMode : ui.defaultLoop
        playing: ui.viewer ? ui.viewer.playing : false
        intervalMs: ui.viewer ? ui.viewer.intervalMs : ui.slideshowIntervalMs
        prevFolderName: ui.viewer ? ui.viewer.prevFolderName : ""
        nextFolderName: ui.viewer ? ui.viewer.nextFolderName : ""
        zoomLocked: ui.viewer ? ui.viewer.zoomLocked : false
        windowFullscreen: ui.windowFullscreen
        //   条漫也保留 OSD：位置仍是"条目 + 条目内偏移"，窗口顶部那一条 = 当前图
        osdVisible: ui.viewer ? ui.viewer.osdVisible : false
        overlaysVisible: root.showUi
        previewEnabled: ui.previewStrip
        //   ★ 预览条的调度归它自己（用户 2026-11-06）：这里只把 viewer 交出去，
        //     它自己按"指针在哪一条 + 组件是否空闲"决定取什么、什么时候换显示。
        viewer: ui.viewer
        onPrevRequested: { if (ui.viewer) ui.viewer.stepPage(-1) }
        onNextRequested: { if (ui.viewer) ui.viewer.stepPage(1) }
        //   ★ 没有 viewer 时改**全局默认**（打开下一个来源时生效）；有 viewer 时只改当前阅读态
        onFitModeSelected: function (m) {
            if (ui.viewer) ui.viewer.fitMode = m
            else ui.fitMode = m
        }
        onDoublePageSelected: function (on) {
            if (ui.viewer) ui.viewer.doublePage = on
            else ui.defaultLayout = on ? 1 : 0
        }
        onLoopModeSelected: function (m) {
            if (ui.viewer) ui.viewer.loopMode = m
            else ui.defaultLoop = m
        }
        onPlayToggled: { if (ui.viewer) ui.viewer.togglePlaying() }
        onIntervalSelected: function (ms) {
            if (ui.viewer) ui.viewer.intervalMs = ms
            else ui.slideshowIntervalMs = ms
        }
        onIntervalStep: function (dir) { ui.stepSlideshowInterval(dir) }   // 分段步进在 C++（唯一实现）
        onPrevFolderRequested: { if (ui.viewer) ui.viewer.stepFolder(-1) }
        onNextFolderRequested: { if (ui.viewer) ui.viewer.stepFolder(1) }
        onZoomLockToggled: { if (ui.viewer) ui.viewer.zoomLocked = !ui.viewer.zoomLocked }
        webtoon: root.webtoon
        webtoonSpeed: ui.viewer ? ui.viewer.webtoonSpeed : ui.webtoonSpeedPx
        onWebtoonToggled: { if (ui.viewer) ui.viewer.webtoon = !ui.viewer.webtoon }
        onWebtoonSpeedSelected: function (px) {
            if (ui.viewer) ui.viewer.webtoonSpeed = px
            else ui.webtoonSpeedPx = px                     // 没有来源 ⇒ 改全局默认
        }
        onWebtoonSpeedStep: function (dir) { ui.stepWebtoonSpeed(dir) }   // 档位网格在 C++（唯一实现）
        onWindowFullscreenToggled: ui.windowFullscreen = !ui.windowFullscreen
        onOsdToggled: { if (ui.viewer) ui.viewer.osdVisible = !ui.viewer.osdVisible }
        onSeeked: function (i) { if (ui.viewer) ui.viewer.cursor = i }
    }

    // ── OSD 信息面板：**只被 OSD 开关控制，不随控件条显隐**（用户 2026-10-11）──
    FullscreenOsd {
        //   铺满可用宽（左右留边）：**OSD 的 bounding box 就是"两列外沿"的基准**
        //   —— 左列贴左、右列贴右（见 FullscreenOsd.qml）
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.leftMargin: Theme.spaceLg
        anchors.rightMargin: Theme.spaceLg
        anchors.topMargin: Theme.barH + Theme.spaceSm
        osdVisible: ui.viewer ? ui.viewer.osdVisible : false
        //   行由 viewer 按需读（`osdRows()`）：文件 / 图像 / EXIF 三组，
        //   EXIF 是**动态的**（不同图片标签不同）⇒ 面板不再有固定字段
    }

    // ── 窗口全屏：状态在 ViewModel，窗口跟随（照 vsr-player 的双向同步）──
    //   ★ 2026-11-07：**记住进全屏之前的状态并还原**。
    //     以前退出全屏一律写 `Window.Windowed`（= `Qt::WindowNoState`）⇒
    //     "最大化 → 全屏 → 退出" 会把窗口打回 1500×950 的普通态，等于**我们主动
    //     抹掉了窗口管理器的最大化状态**（Windows 上尤其明显：`Win+↑` 最大化后再
    //     全屏/退全屏，最大化就没了）。
    //     最大化 / 最小化 / 全屏本身**都由窗口管理器负责**（Win+↑ / Win+↓ / Meta+…），
    //     应用只在"用户从我们的按钮或 Esc 进出全屏"这一个动作上读写窗口状态。
    property int _visibilityBeforeFullscreen: Window.Windowed
    Connections {
        target: ui
        function onWindowFullscreenChanged() {
            var win = root.Window.window
            if (!win)
                return
            if (ui.windowFullscreen) {
                if (win.visibility !== Window.FullScreen)
                    root._visibilityBeforeFullscreen = win.visibility
                win.visibility = Window.FullScreen
            } else {
                win.visibility = root._visibilityBeforeFullscreen === Window.Maximized
                                 ? Window.Maximized : Window.Windowed
                root._visibilityBeforeFullscreen = Window.Windowed
            }
        }
    }

    //   ★ dpr 变了也要重推：视图态（zoom / pan）是**设备像素**口径，VM 存的 `m_dpr`
    //     用来换算"指针锚点 / 拖拽位移"。窗口在同一尺寸下从 1x 屏移到 2x 屏时
    //     尺寸不变、只有 dpr 变 —— 不重推的话锚点会差一倍（Qt 只负责渲染侧的 dpr，
    //     我们这条"QML → VM 的视口交接"是应用自己的事）。
    Connections {
        target: root

    }
    //   ★ **窗口换屏 / 窗口 dpr 变**：这是"跨 DPI 显示器拖动"的真实信号源
    //     （`root.dpr` 的绑定变化只是它的结果；两者都接，动作幂等）。
    Connections {
        target: root.Window.window


    }

    // ══ 右键菜单（用户 2026-10-31）════════════════════════════════════════════
    //   参考 vsr-player `ContextMenu.qml`（鼠标位置弹出 / 条目数组 / 分组）；
    //   外观与交互一律走我们的 `PopupMenu`（DSH 令牌：menuFill / borderL4 / radiusLg / hoverFill）。
    //   分组 = **打开 / 保存 / 缩放算法 / 设置**（用户给定）。
    //   ★ 条目带 `action`（语义名），**不按行号分发** —— 多一组、少一组都不会错位。
    //   ★ 段 2 / 段 3 才有的动作（收藏夹、外部存档、保存）**先禁用**：后端还没有，
    //     不许"点了什么都不发生"。
    readonly property var contextMenuItems: {
        const algo = ui.viewer ? ui.viewer.scaleAlgorithm : ui.scaleAlgorithm
        const algoName = { nearest: "Nearest", smooth: "Smooth (Qt)", bilinear: "Bilinear",
                           bicubic: "Bicubic", lanczos2: "Lanczos 2", lanczos3: "Lanczos 3" }[algo] || ""
        return [
            { text: qsTr("Open favorites"), icon: Theme.icStarO, action: "open:favorites" },
            { text: qsTr("Open progress file"), action: "open:saved" },
            { text: qsTr("Open folder"), action: "open:folder" },
            { text: qsTr("Open archive"), action: "open:archive" },
            { text: qsTr("Open file"), action: "open:file" },
            { sep: true },
            //   来源级动作：**重新扫描当前来源**（扫完会按最新磁盘内容重建 rows；
            //   已关联进度文件的，之后自动保存会把新 rows 写回去）
            { text: qsTr("Rescan"), action: "rescan", enabled: ui.canRescan },
            { sep: true },
            { text: qsTr("Save progress to favorites"), action: "save:progress", enabled: ui.viewer !== null },
            { text: qsTr("Save progress to file"), action: "save:progress-as", enabled: ui.viewer !== null },
            { sep: true },
            //   Chrome 式的缩放（用户 2026-11-02）：**一行控件** `缩放  [−] 100% [+]`，
            //   点百分比回到 100%；快捷键仍是 Ctrl+= / Ctrl+-。
            { zoomRow: true },
            //   ★ 这一组将来叫「图像处理」（用户 2026-10-31）；现在组里只有缩放算法一项。
            //     二级菜单（悬停展开）—— 5 档全列在主菜单里太长（用户）。
            { text: qsTr("Scale algorithm"), kind: "scale", hint: algoName, currentValue: algo,
              submenu: [
                  { label: "Nearest",     value: "nearest" },
                  { label: "Smooth (Qt)", value: "smooth" },
                  { label: "Bilinear",    value: "bilinear" },
                  { label: "Bicubic",     value: "bicubic" },
                  { label: "Lanczos 2",   value: "lanczos2" },
                  { label: "Lanczos 3",   value: "lanczos3" }
              ] },
            { sep: true },
            { text: qsTr("Settings"), icon: Theme.icSettings, action: "settings" },
            { text: qsTr("About"), icon: Theme.icInfo, action: "about" },
            { sep: true },
            { text: qsTr("Quit"), icon: Theme.icPower, hint: "Ctrl+Q", action: "quit" }
        ]
    }

    function runContextAction(action) {
        if (!action)
            return
        if (action === "open:folder")         ui.chooseOpenFolder()
        else if (action === "open:archive")   ui.chooseOpenArchive()
        else if (action === "open:file")      ui.chooseOpenImage()
        else if (action === "open:favorites") favoritesPopup.open()
        else if (action === "open:saved")     ui.openProgressFile()
        else if (action === "rescan")         ui.rescanSource()
        else if (action === "save:progress")  root.requestSaveToFavorites()
        else if (action === "save:progress-as") root.requestSaveToFile()
        else if (action === "settings")       settingsDialog.open()
        else if (action === "about")          aboutDialog.open()
        else if (action === "quit")           Qt.quit()
        //   其余动作按需再加
    }

    // 在 `item` 的 (x, y)（= 鼠标位置）弹出，越界钳制在窗口内
    function openContextMenu(item, x, y) { contextMenu.showAt(item, x, y) }

    // 缩放动作（Chrome 式档位）：in = 放大一档、out = 缩小一档
    function applyZoomPreset(v) {
        if (!ui.viewer)
            return
        if (v === "in")       ui.viewer.zoomStep(1)
        else if (v === "out") ui.viewer.zoomStep(-1)
    }

    // 缩放算法：有来源 ⇒ 只改当前阅读态；没有来源 ⇒ 改**全局默认**（打开下一个来源时生效）
    function applyScaleAlgorithm(key) {
        if (!key)
            return
        if (ui.viewer) ui.viewer.scaleAlgorithm = key
        else ui.scaleAlgorithm = key
    }

    // ── 收藏夹（弹窗列表；设计 20 §7）──
    FavoritesPopup {
        id: favoritesPopup
        objectName: "favoritesPopup"      // 测试用它（不要改）
    }

    //   ── 「移除进度记录」的**唯一**确认框（2026-11-07 用户）──────────────────
    //   收藏列表条目的「移除」与主窗口 ★ 的「取消收藏」是**同一件事**（删掉一份进度记录），
    //   所以共用一个确认框，只有文案不同（措辞用户 2026-11-07 定）：
    //     · 列表条目：报出条目标题——「删除“X”的进度记录？不会删除来源文件。」
    //     · ★ 按钮：当前来源就在眼前——「取消收藏当前来源？你保留的进度将会被移除，来源文件不会被删除」
    //   `targetFile` 为空 ⇒ `ui.removeFavorite()`（当前来源那条收藏）；
    //   非空 ⇒ `ui.removeProgressFile(targetFile)`（收藏列表里的那一条）。
    ConfirmDialog {
        id: removeProgressDialog
        objectName: "removeProgressDialog"
        property string targetFile: ""
        property string targetTitle: ""
        readonly property bool forCurrentSource: targetFile === "" && targetTitle === ""
        title: removeProgressDialog.forCurrentSource
               ? qsTr("Remove favorite")
               : qsTr("Remove progress record")
        message: removeProgressDialog.forCurrentSource
                 ? qsTr("Remove the current source from favorites? The progress you saved will be removed; the source files will not be deleted.")
                 : qsTr("Delete the progress record for “%1”? The source files will not be deleted.").arg(targetTitle)
        acceptText: removeProgressDialog.forCurrentSource ? qsTr("Remove favorite") : qsTr("Remove")
        rejectText: qsTr("Cancel")
        danger: true
        onAccepted: {
            if (removeProgressDialog.targetFile !== "")
                ui.removeProgressFile(removeProgressDialog.targetFile)
            else
                ui.removeFavorite()
            removeProgressDialog.targetFile = ""
            removeProgressDialog.targetTitle = ""
        }
        onRejected: {
            removeProgressDialog.targetFile = ""
            removeProgressDialog.targetTitle = ""
        }
    }

    //   收藏列表 → 这个确认框（列表只发信号，模态归这一层）
    Connections {
        target: favoritesPopup
        function onRemoveRequested(file, title) {
            removeProgressDialog.targetFile = file
            removeProgressDialog.targetTitle = title
            removeProgressDialog.open()
        }
    }
    PopupMenu {
        id: contextMenu
        items: root.contextMenuItems
        //   缩放百分比是**独立绑定**（不进 items —— 否则每缩放一次整张菜单都被重建）
        zoomPercent: ui.viewer ? ui.viewer.zoom : 1.0
        onItemTriggered: function (i) {
            const it = root.contextMenuItems[i]
            root.runContextAction(it ? it.action : "")
        }
        onZoomInRequested: root.applyZoomPreset("in")
        onZoomOutRequested: root.applyZoomPreset("out")
        onZoomResetRequested: if (ui.viewer) ui.viewer.zoomToRatio(1.0)
        onSubItemTriggered: function (row, sub) {
            const it = root.contextMenuItems[row]
            const subIt = (it && it.submenu) ? it.submenu[sub] : null
            if (!subIt)
                return
            root.applyScaleAlgorithm(subIt.value)
        }
    }

    // ── 收藏 / 保存（用户 2026-10-31）──
    //   · 没有来源 ⇒ 不做；
    //   · **扫描中** ⇒ 信息框「扫描还没完」；
    //   · **扫描被取消（不完整）** ⇒ 确认框「扫描不完整，确认保存进度吗？…」；
    //   · 都不是 ⇒ 直接保存。
    property string pendingSaveTarget: ""        // "favorites" / "file"

    function requestSaveToFavorites() {
        if (ui.viewer === null)
            return
        if (ui.scanning) { scanNotDoneDialog.open(); return }
        if (ui.scanIncomplete) { pendingSaveTarget = "favorites"; incompleteSaveDialog.open(); return }
        if (maybeAskPasswords("favorites")) return
        ui.saveProgressToFavorites(false)
    }
    function requestSaveToFile() {
        if (ui.viewer === null)
            return
        if (ui.scanning) { scanNotDoneDialog.open(); return }
        if (ui.scanIncomplete) { pendingSaveTarget = "file"; incompleteSaveDialog.open(); return }
        if (maybeAskPasswords("file")) return
        ui.saveProgressToFile(false)
    }
    function runPendingSave() {
        const target = pendingSaveTarget
        pendingSaveTarget = ""
        if (maybeAskPasswords(target)) return
        if (target === "favorites") ui.saveProgressToFavorites(false)
        else if (target === "file") ui.saveProgressToFile(false)
    }

    // ── 加密压缩包：保存进度时问一次"要不要把密码存进进度文件"（用户 2026-11-03）──
    //   只有**本次会话新输入、还没保存过**的密码才问（`ui.hasUnsavedPasswords`）。
    property string pendingPasswordSaveTarget: ""
    function maybeAskPasswords(target) {
        if (!ui.hasUnsavedPasswords)
            return false
        pendingPasswordSaveTarget = target
        savePasswordDialog.open()
        return true
    }
    function toggleFavorite() {
        if (ui.viewer === null)
            return
        if (ui.sourceFavorited) {
            removeProgressDialog.targetFile = ""
            removeProgressDialog.targetTitle = ""
            removeProgressDialog.open()
        }
        else requestSaveToFavorites()
    }

    //   ── 保存进度时问"要不要保存密码"──
    ConfirmDialog {
        id: savePasswordDialog
        title: qsTr("Save password?")
        message: qsTr("Save the archive password in this progress file? It is stored as plain text.")
        acceptText: qsTr("Save")
        rejectText: qsTr("Don't save")
        onAccepted: {
            if (pendingPasswordSaveTarget === "favorites") ui.saveProgressToFavorites(true)
            else if (pendingPasswordSaveTarget === "file") ui.saveProgressToFile(true)
            pendingPasswordSaveTarget = ""
        }
        onRejected: {
            if (pendingPasswordSaveTarget === "favorites") ui.saveProgressToFavorites(false)
            else if (pendingPasswordSaveTarget === "file") ui.saveProgressToFile(false)
            pendingPasswordSaveTarget = ""
        }
    }

    ConfirmDialog {
        id: scanNotDoneDialog
        title: qsTr("Scan not finished")
        message: qsTr("Wait for the scan to finish before adding to favorites.")
        acceptText: qsTr("Got it")
        showReject: false
    }
    ConfirmDialog {
        id: incompleteSaveDialog
        title: qsTr("Scan incomplete")
        message: qsTr("Scanning incomplete. Save progress anyway? Files that were not scanned will not be found again; finish the scan before saving.")
        acceptText: qsTr("Save")
        rejectText: qsTr("Cancel")
        onAccepted: root.runPendingSave()
    }
    ConfirmDialog {
        id: cancelScanDialog
        title: qsTr("Cancel scan")
        message: qsTr("Stop this scan? What has been scanned so far is still browsable.")
        acceptText: qsTr("Cancel scan")
        rejectText: qsTr("Continue scanning")
        onAccepted: ui.cancelScan()
    }

    //   ★ 面板是否正霸占键盘（= A 系统被让路）。给 `Main.qml` 的 DropArea 复用：
    //     模态面板打开时**不应该**再收文件拖放（否则会替换掉背后那个来源，很困惑）。
    readonly property bool panelsOpen: !shortcuts.active

    // ── A 系统：浏览/播放快捷键（**不依赖焦点、不点名任何面板**）────────────
    //   实现与规则见 `components/AppShortcuts.qml` 文件头：
    //     A 生效 ⟺ 窗口 active ∧ (焦点为空 ∨ 焦点在本视图子树里)
    AppShortcuts {
        id: shortcuts
        scope: root
        //   键盘唤出右键菜单：**一律视口中心**（用户 2026-11-07：
        //   键盘唤起与"鼠标右键点在哪儿"是两套逻辑，不许混用）
        onMenuRequested: root.openContextMenu(canvas,
                                              canvas.width / 2, canvas.height / 2)
        onZoomRequested: function (dir) { root.applyZoomPreset(dir) }
    }
}
