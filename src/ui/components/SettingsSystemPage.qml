import QtQuick
import AppUi

// ══ 设置 · 系统页（**本文件自足：改这里不会影响别的页签**）══════
//   项：包含隐藏项 / 递归深度 / 预取窗口 / 缓存上限
//   ★ **隐藏目录的判定交给 Qt**：用 `QFileInfo::isHidden()`，**不在应用层暴露 OS 差异**
//      （Linux/macOS 看点前缀、Windows 看隐藏属性 —— 那是各平台自己的规则，界面文案只说"隐藏目录"）
//   ★ **递归恒开**（用户 2026-10-11）：递归是默认行为，没有"关闭"这个选项；
//      层数由「递归深度」控制（默认 5 层）
//   ★ **预取窗口只给一个数值**（用户 2026-10-11）：窗口总张数由用户设定；
//      它是**滑动窗口** —— 向前/向后翻页时窗口跟着滑动，
//      **两侧各分多少由机制动态决定**，不再让用户分别配"前进/后退"两个数
//   （用户 2026-10-11：这三项从常规页拆出来独立成页）
//   ★ 值一律**读写 ViewModel**（`ui.settingsDraft.scanHidden` / `ui.settingsDraft.recurseDepth` / `ui.settingsDraft.prefetch` /
//     `ui.settingsDraft.themeMode`）：设置是**语义状态**，单一来源在 ViewModel（本页不再存第二份占位属性）
Item {
    id: page

    implicitHeight: column.implicitHeight

    Column {
        id: column
        width: parent.width

        SettingsRow {
            label: qsTr("Include hidden items")
            description: qsTr("Hidden folders are skipped by default")
            Switch {
                checked: ui.settingsDraft.scanHidden
                onToggled: ui.settingsDraft.scanHidden = !ui.settingsDraft.scanHidden
            }
        }

        SettingsRow {
            label: qsTr("Recursion depth")
            description: qsTr("Maximum subfolder depth to scan; deeper scans take longer and use more memory")
            NumberField {
                value: ui.settingsDraft.recurseDepth
                from: 1
                to: 64
                suffix: qsTr("levels")
                onEdited: function (v) { ui.settingsDraft.recurseDepth = v }
            }
        }

        //   ★ 预取（2026-12-09 用户定）：**只有一个开关**，深度不再让用户填 ——
        //     开着时按「翻页速度 × 单张耗时」自动算（连播顶到核数、手翻只多备一张），
        //     关掉 = 只解当前屏。理由见 docs/design/slideshow-cache.md §15。
        SettingsRow {
            label: qsTr("Prefetch")
            description: qsTr("Decode ahead of the current screen; depth adapts to page-turn speed and CPU cores. Off = current screen only")
            Switch {
                checked: ui.settingsDraft.prefetch
                onToggled: ui.settingsDraft.prefetch = !ui.settingsDraft.prefetch
            }
        }

        //   ★ 诊断（2026-12-09 用户）：保留日志文件 + 崩溃文件，默认关、只在本地。
        //     文案口径：开关行的描述只回答"这个选项是什么、代价是什么"（不写路径、不写进行时状态）；
        //     路径属于**一个动作**（打开文件夹），所以它单独一行、并且只在打开后才出现。
        SettingsRow {
            label: qsTr("Diagnostic logs")
            description: qsTr("Keep debug logs and crash reports for troubleshooting. Files stay on this computer.")
            Switch {
                checked: ui.settingsDraft.diagnostics
                onToggled: ui.settingsDraft.diagnostics = !ui.settingsDraft.diagnostics
            }
        }

        SettingsRow {
            visible: ui.settingsDraft.diagnostics
            label: qsTr("Logs folder")
            description: ui.settingsDraft.diagnosticsDir
            Button {
                variant: "outline"
                label: qsTr("Open")
                onClicked: ui.openDiagnosticsFolder()
            }
        }

        SettingsRow {
            label: qsTr("Nested archive limit")
            description: qsTr("Nested archives above this size are not opened (they are rare; avoids paying a big price for them)")
            NumberField {
                value: ui.settingsDraft.innerArchiveMaxMb
                from: 64
                to: 8192
                suffix: "MB"
                onEdited: function (v) { ui.settingsDraft.innerArchiveMaxMb = v }
            }
        }

        SettingsRow {
            label: qsTr("Archive cache folder")
            description: ui.settingsDraft.effectiveArchiveCacheDir
            Button {
                label: qsTr("Change…")
                onClicked: ui.chooseArchiveCacheDirForDraft()
            }
        }

        //   日志级别（用户 2026-11-04）：默认 warning；排障时调低。写盘 + 立即生效；
        //   `--log-level` 可以在启动时临时覆盖一次（不写盘）。
        SettingsRow {
            label: qsTr("Log level")
            description: qsTr("How much the app writes to the log; lower levels are for troubleshooting")
            DropdownButton {
                readonly property var levels: ["debug", "info", "warning", "error", "off"]
                readonly property var labels: [qsTr("Debug"), qsTr("Info"),
                                               qsTr("Warning"), qsTr("Error"), qsTr("Off")]
                label: labels[Math.max(0, levels.indexOf(ui.settingsDraft.logLevel))]
                menuItems: [
                    { text: labels[0], selected: ui.settingsDraft.logLevel === "debug" },
                    { text: labels[1], selected: ui.settingsDraft.logLevel === "info" },
                    { text: labels[2], selected: ui.settingsDraft.logLevel === "warning" },
                    { text: labels[3], selected: ui.settingsDraft.logLevel === "error" },
                    { text: labels[4], selected: ui.settingsDraft.logLevel === "off" }
                ]
                onItemTriggered: function (i) { ui.settingsDraft.logLevel = levels[i] }
            }
        }

    }
}
