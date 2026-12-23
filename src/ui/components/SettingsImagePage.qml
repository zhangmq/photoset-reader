import QtQuick
import AppUi

// ══ 设置 · 图像页（**本文件自足：改这里不会影响别的页签**）══════
//   设置项：**缩放算法**（6 个一级选项，英文名照社区口径，不翻译）、
//   **载入时降采样**（2026-12-12 用户定：能提速/省内存，代价是放大变软；
//    做成用户可见的开关，不做藏起来的自动阈值）、**分块渲染**与
//   **分块到达即显示**（后者的开关随分块渲染启用）。
//   ★ 2026-10-20 用户定案：不再有"档位 / 预设 / 二级参数"——
//     每个算法内部的核宽、色彩空间、是否抑制振铃全部固定（见 gpuscale::Algorithm）。
//   ★ 值一律读写 ViewModel（`ui.settingsDraft.scaleAlgorithm`，键串唯一事实源在 gpuscale）。
//   ★ `Smooth (Qt)` 是唯一由 Qt 实现的项：软件渲染时它也是唯一能出画面的那项。
Item {
    id: page

    // 键串 ↔ 显示名的唯一映射（键必须与 gpuscale::algorithmKey() 一致）
    readonly property var algorithmKeys: ["nearest", "smooth", "bilinear", "bicubic", "lanczos2", "lanczos3"]
    readonly property var algorithmLabels: ["Nearest", "Smooth (Qt)", "Bilinear", "Bicubic", "Lanczos 2", "Lanczos 3"]

    implicitHeight: column.implicitHeight

    Column {
        id: column
        width: parent.width

        SettingsRow {
            label: qsTr("Scale algorithm")
            // 只在"软件渲染"这个真实约束下才解释；平时不写废话。软件渲染是**降级**，用警告色
            description: ui.softwareBackend ? qsTr("Software rendering: Smooth (Qt) only; other options have no effect") : ""
            descriptionColor: Theme.warn
            DropdownButton {
                label: page.algorithmLabels[Math.max(0, page.algorithmKeys.indexOf(ui.settingsDraft.scaleAlgorithm))]
                //   ★ 2026-11-07（用户）：软件渲染下**禁用**其它算法，而不是只写一句说明。
                //     `ui.softwareBackend` 在第一帧之后就有值（`sceneGraphInitialized` 探的），
                //     用户能打开设置时它早已确定；`PopupMenu` 的 `enabled:false` 是整行 dim
                //     且不响应 hover/点击/键盘，所以这里逐项给它。
                //     `Smooth (Qt)` 永远可选（软件路径唯一真正生效的算法）。
                menuItems: [
                    { text: "Nearest",     selected: ui.settingsDraft.scaleAlgorithm === "nearest",
                      enabled: !ui.softwareBackend },
                    { text: "Smooth (Qt)", selected: ui.settingsDraft.scaleAlgorithm === "smooth" },
                    { text: "Bilinear",    selected: ui.settingsDraft.scaleAlgorithm === "bilinear",
                      enabled: !ui.softwareBackend },
                    { text: "Bicubic",     selected: ui.settingsDraft.scaleAlgorithm === "bicubic",
                      enabled: !ui.softwareBackend },
                    { text: "Lanczos 2",   selected: ui.settingsDraft.scaleAlgorithm === "lanczos2",
                      enabled: !ui.softwareBackend },
                    { text: "Lanczos 3",   selected: ui.settingsDraft.scaleAlgorithm === "lanczos3",
                      enabled: !ui.softwareBackend }
                ]
                onItemTriggered: function (i) { ui.settingsDraft.scaleAlgorithm = page.algorithmKeys[i] }
            }
        }

        //   ★ 这个开关只控制普通图的载入降采样（档位按视口显示倍率，不看内存预算）；
        //     最长边达到阈值的大图在分块渲染开启时直接走顺序 tile 源，不经过这里。
        SettingsRow {
            label: qsTr("Downsample on load")
            description: qsTr("Decode at screen size first, using the current display scale: faster first paint and less memory; the current screen is sharpened to the original once prefetch is idle. Images that already fit, formats without scaled decoding, and large images using tile streaming are decoded by their own path")
            Switch {
                checked: ui.settingsDraft.downsampleOnLoad
                onToggled: ui.settingsDraft.downsampleOnLoad = !ui.settingsDraft.downsampleOnLoad
            }
        }

        //   ★ 分块渲染是用户可见开关，也是大图 DirectTile 顺序流的前提。
        //     页模式按 2D tile、条漫按"整列宽 × 源行"水平条带，共用源区域缓存/几何。
        //     开：最长边达到阈值的大图直接顺序解码到临时源，可见 tile 到达即显示；
        //     关：这些图仍走普通整解/载入降采样（可能占用大量内存）。
        SettingsRow {
            label: qsTr("Tile rendering")
            description: qsTr("Render in tiles instead of one GPU texture. Large images (longest side ≥ 3840) use a sequential temporary source.")
            Switch {
                checked: ui.settingsDraft.tileRender
                onToggled: ui.settingsDraft.tileRender = !ui.settingsDraft.tileRender
            }
        }

        //   ★ 分块到达即显示的开关：中间结果（源行/tile）到达即逐次显示；关 = 等最终图。
        //     ★ 不在设置页做联动禁用：两项独立保存、可任意组合；应用层按
        //       `tileRender && revealTilesAsTheyArrive` 判断渐进显示是否实际生效。
        SettingsRow {
            label: qsTr("Show tiles as they arrive")
            description: qsTr("Show tiles while a large image is still decoding; some formats are not supported. Off waits for the complete image.")
            Switch {
                objectName: "revealTilesSwitch"
                checked: ui.settingsDraft.revealTilesAsTheyArrive
                onToggled: ui.settingsDraft.revealTilesAsTheyArrive = !ui.settingsDraft.revealTilesAsTheyArrive
            }
        }
    }
}
