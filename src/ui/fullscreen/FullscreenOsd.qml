import QtQuick
import AppUi

// ══ 全屏 · OSD 信息面板（浮层，键值两列 / 双幅两列）═════════════════════════
//   用户 2026-10-11 指定内容：图集信息、当前文件夹、图片尺寸、类型、分辨率、**EXIF**
//   · **只被「OSD 切换」控制，不随 UI 显隐**（用户明确）—— 控件条自动淡出时本面板不动
//   · ★ **本面板是「无 UI 时的完整上下文信息」，要求不缺失**（用户 2026-10-11 明确）
//   · **无背景**（用户 2026-10-11：不要背景）→ 文本一律带 **outline**（`Text.Outline`
//     + `overlayTextOutline`），压在任意画面上都可读；键列暗、值列亮
//
//   ★★ 数据 = **按需读取**（用户 2026-10-21 定案）：`ui.viewer.osdRows()` 一次调用返回
//      "列"（单幅 1 列、双幅 2 列），每列是该幅的行 `{k, v, section}`。
//      **没有绑定、没有状态**：OSD 打开时、换屏时、图备好时各读一次。
//      EXIF **不是固定字段集**（不同图片标签不同）⇒ 行由数据决定，空则不出现。
Item {
    id: root

    property bool osdVisible: false
    property var  columns: []          // [ { rows: [ {k,v,section}, … ] }, … ]
    //   键列宽 = **本屏所有键里最宽的那个**（未映射的 EXIF 名可能很长，如
    //   `FocalLengthIn35mmFilm`）—— 固定 64 只够 4 个汉字，长键会压到值列上
    property int  keyColumnWidth: Theme.osdKeyW

    function measureKeyWidth(cols) {
        var w = Theme.osdKeyW
        for (var c = 0; c < cols.length; ++c) {
            var rows = cols[c].rows
            for (var r = 0; r < rows.length; ++r) {
                keyMetrics.text = rows[r].k
                if (keyMetrics.advanceWidth > w) w = keyMetrics.advanceWidth
            }
        }
        return Math.min(Math.ceil(w) + 4, Theme.osdKeyMaxW)   // +4：给字形留余量（贴边会被 elide 掉一个字符）
    }

    //   上一次读的时候"这一屏长什么样"：**起点 / 本屏位置数 / 版面**。
    //   兜底轮询拿它做比较 —— 只看 `cursor` 不够：双幅↔单幅切换时起点可能不变
    //   （同一页还是同一页），但一屏的位置数变了，OSD 必须重读（用户 2026-11-02 实测到）。
    property string shownKey: ""

    function refresh() {
        if (!ui.viewer || !root.osdVisible) {
            columns = []
            shownKey = ""
            return
        }
        //   ★ 页模式要等当前屏真正上屏（`framePresented()` 回执）后再读 OSD；
        //     否则在 245 这类解码/渲染慢的机器上会先看到新页的 OSD、图还是旧的。
        //     条漫没有"一屏"的呈现回执，直接读当前窗口顶部条目。
        if (!ui.viewer.screenPresented())
            return
        //   ★ **内容没变就不重建**（2026-12-08 卡顿调查）：每次 `imageAChanged` /
        //     预取完成都会来一次刷新，而 OSD 的行**只跟位置/版面/总数**有关，与解码无关。
        //     以前每次都整棵树重建（Repeater 全毁全建 + 描边文字重新栅格化）⇒ 条漫里
        //     预取一连串完成时就是可感知的卡顿。
        const k = root.screenKey()
        if (k === root.shownKey && root.columns.length > 0)
            return
        root.shownKey = k
        root.columns = ui.viewer.osdRows()
        root.keyColumnWidth = measureKeyWidth(root.columns)
    }
    onOsdVisibleChanged: if (root.osdVisible) root.refresh()
    Component.onCompleted: if (root.osdVisible) root.refresh()

    //   换屏会连着来好几个事件（currentChanged + imageAChanged + imageBChanged）——
    //   合并成一次读，避免同一屏重复取字节（包内成员每次都要解出成员）
    Timer {
        id: refreshDebounce
        interval: 40
        onTriggered: root.refresh()
    }
    //   ★ **不 restart，只在没跑时启动**：条漫里条目可能 < 40 ms 就换一条，
    //     每来一个信号就重起定时器 ⇒ 永远轮不到触发 ⇒ OSD 停在旧内容（实测"不跟随"）。
    //     定时器到点时读的是**当时**的状态，所以不 restart 也不会漏。
    function schedule() {
        if (root.osdVisible && !refreshDebounce.running) refreshDebounce.restart()
    }
    //   "这一屏长什么样"的标识：起点 + 位置数 + 版面（三个都在换屏/换版面时变）
    function screenKey() {
        if (!ui.viewer) return ""
        //   再带上总数（换来源 / 扫描长进 ⇒ 进度分母变了）与语言（行文字是现拼的）
        //   ★ 带上 `osdRevision`（2026-12-09）：OSD 的详细数据是**工作线程**读的，
        //     读完（或"快翻/慢下来"状态变了）它 +1 ⇒ 这里比一下就知道该重建。
        return ui.viewer.cursor + "/" + ui.viewer.keyCount + "/" + ui.viewer.doublePage
               + "/" + ui.viewer.webtoon
               + "/" + ui.viewer.count + "/" + ui.viewer.osdRevision + "/" + Qt.locale().name
    }

    //   ★ 兜底轮询（**只在 OSD 显示期间跑**）：每 200ms 对一次"本屏起点"。
    //     正常路径是下面的 Connections（换屏 / 图备好就刷新）；这一条只保证
    //     **信号漏了也不会一直停在旧内容**——去抖重启会把"来不及静默 40ms"变成"永不刷新"，
    //     而这里不参与去抖，只看游标本身（读一个 int，没有 I/O）。
    Timer {
        interval: 200
        repeat: true
        running: root.osdVisible
        onTriggered: {
            if (!ui.viewer) return
            //   ★ "停下来补一下"（2026-12-09）：幻灯片停了 / 条漫不滚了以后，当前屏可能
            //     因为快翻降级而**从没派过** probe/EXIF。这里问一下，需要就强制重建一次
            //     （`refresh()` 在 key 没变时会直接 return，所以先把 shownKey 清掉）。
            if (ui.viewer.osdNeedsDetail()) {
                root.shownKey = ""
                root.refresh()
            } else if (root.screenKey() !== root.shownKey) {
                root.refresh()
            }
        }
    }

    Connections {
        //   ★ 语言一变就重读：OSD 的行是 `osdRows()` 在 JS 里**算出来的**（不是绑定），
        //     引擎重算 `qsTr` 绑定管不到它 ⇒ 不重读会一直停在旧语言（用户 2026-11-02 实测到）。
        target: ui
        function onLanguageChanged() { root.shownKey = ""; root.refresh() }
    }

    Connections {
        target: ui.viewer
        // 换屏 ⇒ 文件名 / 序号 / 尺寸 变了；图备好 ⇒ 尺寸 / 类型 / 色彩空间 补齐
        function onCurrentChanged() { root.schedule() }
        function onImageAChanged() { root.schedule() }
        function onImageBChanged() { root.schedule() }
        //   ★ 换版面：`cursor` 常常不变（同一页还是那一页），但一屏的位置数变了 ⇒ 也要重读。
        //     换版面也要等新屏真正上屏后再读，避免 OSD 先切、图后到。
        function onDoublePageChanged() { root.schedule() }
        //   ★ 页模式双幅 ↔ 条漫切换：`cursor`/`keyCount`/`doublePage` 都可能不变，
        //     只有 `webtoon` 变；不监听就会一直显示旧的两列。
        function onWebtoonChanged() { root.schedule() }
        //   新屏的呈现回执到了（`presentationPending` 由真变假）⇒ 现在才刷新 OSD。
        function onPresentationPendingChanged() {
            if (!ui.viewer.presentationPending)
                root.refresh()
        }
        //   详细数据到了 ⇒ 立刻补上（不等 200 ms 兜底轮询）
        function onOsdDetailReady() { root.shownKey = ""; root.refresh() }
    }

    implicitHeight: cols.height
    opacity: root.osdVisible ? 1.0 : 0.0
    visible: opacity > 0
    Behavior on opacity { NumberAnimation { duration: Theme.durMed; easing.type: Easing.OutCubic } }

    //   隐藏的字体来源 + 量宽器（只用来算键列宽，不参与布局）
    Text {
        id: keyFontSource
        visible: false
    }
    TextMetrics {
        id: keyMetrics
        font: keyFontSource.font
    }

    //   ★ 两列的摆放（用户 2026-11-02）：**按 OSD 自己的 bounding box 对齐** ——
    //     左列贴左边、右列贴右边（双幅时两列分别落在左右两页的外沿）；
    //     单幅只有一列 ⇒ 永远贴左。两列之间的间距由此**自动**产生，不再用固定 spacing。
    Item {
        id: cols
        anchors.left: parent.left
        anchors.top: parent.top
        width: parent.width
        height: childrenRect.height

        Repeater {
            model: root.columns
            delegate: Column {
                required property var modelData
                required property int index
                spacing: Theme.space2xs
                //   左列 x = 0；右列 x = 盒宽 − 本列宽（**贴着右沿**，不靠猜列宽）
                x: index === 0 ? 0 : cols.width - implicitWidth

                Repeater {
                    model: modelData.rows
                    delegate: Row {
                        required property var modelData
                        spacing: Theme.spaceMd

                        Text {   // 键：外描边保证压在任意画面上可读（**面板无背景**）
                            width: root.keyColumnWidth
                            elide: Text.ElideRight
                            text: modelData.k
                            color: Theme.textSecondary
                            style: Text.Outline
                            styleColor: Theme.overlayTextOutline
                        }
                        Text {
                            id: val
                            text: modelData.v
                            // 宽度按**实际排版宽度**定（`TextMetrics` 不受 elide 影响；
                            // 用 implicitWidth 会与 width 互相依赖 ⇒ 双幅两列会叠在一起）
                            width: Math.min(valueMetrics.advanceWidth, Theme.osdValueMaxW)
                            elide: Text.ElideRight
                            color: Theme.textPrimary
                            style: Text.Outline
                            styleColor: Theme.overlayTextOutline

                            TextMetrics {
                                id: valueMetrics
                                font: val.font
                                text: val.text
                            }
                        }
                    }
                }
            }
        }
    }
}
