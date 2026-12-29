cmake_minimum_required(VERSION 3.21)
#   版本号**唯一来源**（打包脚本从这里读、C++ 用 PHOTOSET_VERSION 编译进去、`--version` 打它）
project(photoset-reader VERSION 0.1.1 LANGUAGES CXX)
#   ★ 预发布后缀（用户 2026-11-04）：`-alpha.1` / `-beta.2` …；**空 = 正式版**。
#     `--version` 与打包产物名都带上它（版本号仍只有 `project(... VERSION)` 一个来源）。
set(PHOTOSET_VERSION_SUFFIX "" CACHE STRING
    "Pre-release suffix appended to the version (empty for a final release)")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

#   ★ 最低 Qt 6.9（2026-11-06）：浮层投影用 `QtQuick.Effects` 的 `RectangularShadow`
#     （6.9 才有；`MultiEffect` 做不到"只画影子"，会把半透明面板叠出第二层颜色）。
#     本地与 Windows CI 都是 6.12。
find_package(Qt6 6.9 REQUIRED COMPONENTS Core Gui Quick Qml QuickControls2 Widgets ShaderTools Concurrent
                                            Network Test
       OPTIONAL_COMPONENTS Svg)
#   ★ QtDBus 只有 Unix 有（幻灯片期间的屏幕抑制用它）⇒ 只在 Unix 上找、只在 Unix 上链
if(UNIX)
    find_package(Qt6 REQUIRED COMPONENTS DBus)
endif()
#   ★ LinguistTools **可选**：有就用 `qt_add_lrelease()`，没有（例如最小化静态 Qt）就退回
#     系统中的 `lrelease6`/`lrelease` 生成 `.qm` —— 打包/发版不该因为缺一个宿主工具而失败。
find_package(Qt6 QUIET COMPONENTS LinguistTools)
# QRhi / QShader（rhi/*.h 在 Qt 的私有包含路径下；QQuickRhiItem 文档也是这么要求的）
find_package(Qt6 REQUIRED COMPONENTS GuiPrivate)
# 7z 头解析要用 liblzma（判 solid 用；不参与解码路径）
find_package(LibLZMA REQUIRED)
qt_standard_project_setup()

# ══ QML 模块的放置位置：**Qt 6.5+ 的标准布局**（2026-10-25 定案）════════════════
#   QTP0001 NEW ⇒ 模块落在 `:/qt/qml/<URI>/`，而 `qrc:/qt/qml` **本来就在** QML 引擎的
#   默认导入路径里 ⇒ `import AppUi` 不需要任何运行时配置就能找到 qmldir。
#   ⚠️ 为什么必须显式写：本工程 `cmake_minimum_required(3.21)` < 6.5 ⇒ 策略默认 OLD
#   ⇒ 模块落到 `:/<URI>/`，引擎找不到（实测：所有 `import AppUi` 都报 "X is not a type"；
#   旧策略下只能靠 `engine.addImportPath("qrc:/")` 打补丁，2026-10-25 已改用本策略）。
qt_policy(SET QTP0001 NEW)

# 测试入口（设计 14 §11）：`ctest` 能跑下面每个套件
enable_testing()


# ── 第三方库：Linux 走 pkg-config；Windows（vcpkg）没有 pkg-config ⇒ 走 find_*
#   ★ 头文件名多试几种：vcpkg / 上游 / 发行版的安装位置与库名并不统一。
if(WIN32)
    find_path(LIBARCHIVE_INCLUDE_DIR NAMES archive.h REQUIRED)
    find_library(LIBARCHIVE_LIBRARY NAMES archive libarchive REQUIRED)
    find_path(LIBEXIF_INCLUDE_DIR NAMES libexif/exif-data.h REQUIRED)
    find_library(LIBEXIF_LIBRARY NAMES libexif exif REQUIRED)
    set(LIBARCHIVE_LIBRARIES ${LIBARCHIVE_LIBRARY})
    set(LIBEXIF_LIBRARIES     ${LIBEXIF_LIBRARY})
    set(LIBARCHIVE_INCLUDE_DIRS ${LIBARCHIVE_INCLUDE_DIR})
    set(LIBEXIF_INCLUDE_DIRS    ${LIBEXIF_INCLUDE_DIR})
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(LIBARCHIVE REQUIRED libarchive)
    # EXIF 解析：libexif（LGPL-2.1，动态链接）—— Qt 不向外暴露任何 EXIF 标签（见设计 17 §二）
    pkg_check_modules(LIBEXIF REQUIRED libexif)
    # ★ libheif **不再是编译期依赖**（2026-11-06）：HEIC/AVIF 的 Exif/ICC 改由
    #   `src/heifmeta.cpp` 在**运行期 dlopen/LoadLibrary** 取。装了就有那两行元数据，
    #   没装也照常编、照常看图 —— 顺带 Windows 包里可以彻底去掉 heif.dll（1.4 MB）。
endif()
find_package(ZLIB REQUIRED)
#   超大图顺序流（P2）：基线 JPEG / PNG 逐行解码。这里只找头文件供编译；
#   libjpeg/libpng 通过运行时 dlopen 使用，缺库时只是流式不可用，
#   现有 Qt 整解/降采样路径照常（不假装流式）。
find_package(JPEG QUIET)
find_package(PNG QUIET)

# ══ 可选模块：Wayland idle-inhibit（播放期间别让屏幕睡）════════════════════════
#   为什么是独立 .so + 运行时 dlopen：见 src/platform/waylandidleinhibit.h 的头注释
#   （QtWaylandClient 不能硬链进主程序 —— 没装 qt6-wayland 的机器会启动不了）。
#   四件套缺一就不建：wayland-scanner + wayland-protocols(XML) + wayland-client
#   + Qt6WaylandClient。不建时应用侧自动退回 D-Bus（功能降级，不影响构建与启动）。
if(UNIX AND NOT APPLE)
    find_package(Qt6 QUIET COMPONENTS WaylandClient)
    find_program(IB_WAYLAND_SCANNER wayland-scanner)
    pkg_check_modules(IB_WAYLAND_CLIENT QUIET wayland-client)
    pkg_check_modules(IB_WAYLAND_PROTOCOLS QUIET wayland-protocols)
    if(IB_WAYLAND_SCANNER AND IB_WAYLAND_CLIENT_FOUND AND IB_WAYLAND_PROTOCOLS_FOUND
       AND TARGET Qt6::WaylandClient)
        execute_process(COMMAND ${PKG_CONFIG_EXECUTABLE} --variable=pkgdatadir wayland-protocols
                        OUTPUT_VARIABLE IB_WAYLAND_PROTOCOLS_DIR
                        OUTPUT_STRIP_TRAILING_WHITESPACE)
        set(IB_IDLE_XML
            "${IB_WAYLAND_PROTOCOLS_DIR}/unstable/idle-inhibit/idle-inhibit-unstable-v1.xml")
        if(EXISTS "${IB_IDLE_XML}")
            #   协议代码是 **C**（wayland-scanner 产物）⇒ 这里才打开 C 语言；
            #   本工程其余部分仍然只有 CXX。缺 C 编译器时整块跳过（降级 D-Bus）。
            enable_language(C)
            set(IB_IDLE_GEN "${CMAKE_CURRENT_BINARY_DIR}/wayland-idle-inhibit")
            file(MAKE_DIRECTORY "${IB_IDLE_GEN}")
            set(IB_IDLE_HDR "${IB_IDLE_GEN}/idle-inhibit-unstable-v1-client-protocol.h")
            set(IB_IDLE_CODE "${IB_IDLE_GEN}/idle-inhibit-unstable-v1-protocol.c")
            add_custom_command(OUTPUT "${IB_IDLE_HDR}"
                COMMAND ${IB_WAYLAND_SCANNER} client-header "${IB_IDLE_XML}" "${IB_IDLE_HDR}"
                DEPENDS "${IB_IDLE_XML}" VERBATIM)
            add_custom_command(OUTPUT "${IB_IDLE_CODE}"
                COMMAND ${IB_WAYLAND_SCANNER} private-code "${IB_IDLE_XML}" "${IB_IDLE_CODE}"
                DEPENDS "${IB_IDLE_XML}" VERBATIM)
            add_library(ib-idle-wayland MODULE
                src/platform/waylandidleinhibit.cpp
                src/platform/waylandidleinhibit.h
                "${IB_IDLE_HDR}" "${IB_IDLE_CODE}")
            target_link_libraries(ib-idle-wayland PRIVATE
                Qt6::Core Qt6::Gui Qt6::GuiPrivate Qt6::WaylandClient
                ${IB_WAYLAND_CLIENT_LIBRARIES})
            target_include_directories(ib-idle-wayland PRIVATE
                "${IB_IDLE_GEN}" ${IB_WAYLAND_CLIENT_INCLUDE_DIRS})
            # 模块被 dlopen ⇒ 调用方的 RUNPATH 不会传给它，自己带 $ORIGIN
            # （随包 Qt 的布局里，Qt 库与它同在 <prefix>/lib）。
            set_target_properties(ib-idle-wayland PROPERTIES
                OUTPUT_NAME "ib-idle-wayland" INSTALL_RPATH "$ORIGIN")
            message(STATUS "Wayland idle-inhibit module: enabled")
        else()
            message(STATUS "Wayland idle-inhibit module: disabled (protocol XML not found)")
        endif()
    else()
        message(STATUS "Wayland idle-inhibit module: disabled "
                       "(missing wayland-scanner / wayland-protocols / wayland-client / Qt6WaylandClient)")
    endif()
endif()

# libunrar：只读 RAR 用途；无 pkg-config，手动找。
# 2026-12-23：优先用本仓自编的 no-SMP libunrar，绝不让本地 build 树悄悄回退到系统包。
file(GLOB _psr_self_unrar "${CMAKE_BINARY_DIR}/libunrar/*/libunrar.so")
if(_psr_self_unrar)
  list(SORT _psr_self_unrar)
  list(GET _psr_self_unrar -1 _psr_self_unrar_lib)
  set(UNRAR_LIBRARY "${_psr_self_unrar_lib}" CACHE FILEPATH "libunrar library" FORCE)
endif()
find_library(UNRAR_LIBRARY NAMES unrar REQUIRED)
find_path(UNRAR_INCLUDE_DIR NAMES unrar/dll.hpp REQUIRED)


# ══ ibcore：应用与测试**共用同一份实现**（设计 14 §11）════════════════════════
#   除 `src/main.cpp` 外的全部源都在这里；`photoset-reader` 与各 `ib-test-*` 都链它。
add_library(ibcore STATIC
    # ── 分类日志（`QLoggingCategory`）：全应用日志的唯一入口（名字 / 级别见 src/logging.h）──
    src/logging.cpp
    src/logging.h
    # ── CPU 拓扑：性能核数（混合架构上解码池按大核开，用户 2026-12-09）──
    src/cputopology.cpp
    src/cputopology.h
    # ── 进程/系统内存快照（诊断：RSS / 峰值 / 系统可用；2026-12-11）──
    src/memstats.cpp
    src/memstats.h
    src/sevenzcheck.cpp
    src/sevenzcheck.h
    src/decodepipeline.cpp
    src/decodepipeline.h
    # ── 超大图 P2：顺序解码行带 → 进程内匿名临时行存储（随机矩形读）──
    src/hugeimage_stream.cpp
    src/hugeimage_stream.h
    src/viewermodel.cpp
    src/viewermodel.h
    # ── 应用唯一的全局 VM（`ui`）：三屏状态 / 设置 / UI 形态 / 适配与手势态 ──
    src/uimodel.cpp
    src/uimodel.h
    # 播放期间"别让屏幕睡"（调暗/关屏/屏保/锁屏）：三平台原生通路都在这一个类里
    src/idleinhibitor.cpp
    src/idleinhibitor.h
    # 播放生命周期 → 系统抑制的唯一出口（接口；实现是 IdleInhibitor）
    src/sessioninhibit.h
    # ── GPU 缩放渲染路径（产品路径）──
    src/gpuscale.cpp
    src/gpuscale.h
    src/gpuscaleritem.cpp
    src/gpuscaleritem.h
    # CPU 缩放项：Smooth (Qt) 这一项 + 软件后端降级都走它（设计 16 §五）
    src/cpuscaleritem.cpp
    src/cpuscaleritem.h
    # ── QML 类型的手工注册（产品与测试**共用一份**：都基于 `Main.qml` 的套件要用）──
    src/qmlregister.cpp
    src/qmlregister.h
    src/archive.cpp
    src/archivesource.h
    src/dirwalker.cpp
    src/dirwalker.h
    src/natural.cpp
    src/natural.h
    # ── 解码能力：**运行时探测**（Qt 插件 / 系统编解码器 / 外部程序）。
    #    ★ 本组文件里不出现任何格式名（用户 2026-11-06 定：零编译期格式知识）
    src/decode/imagedecoder.cpp
    src/decode/imagedecoder.h
    src/decode/capabilities.cpp
    src/decode/capabilities.h
    src/decode/provider_qt.cpp
    src/decode/provider_qt.h
    #   Windows 系统编解码器（WIC）：非 Windows 编译成空桩，调用方拿到 nullptr
    src/decode/provider_wic.cpp
    src/decode/provider_wic.h
    #   Linux gdk-pixbuf：**全部 dlopen**，不加编译期依赖；非 Linux 编译成空桩
    src/decode/provider_gdk.cpp
    src/decode/provider_gdk.h
    #   外部程序（数据驱动 profile，子进程隔离）：两平台同一份
    src/decode/provider_cli.cpp
    src/decode/provider_cli.h
    # ── 占位图（有字节但解不出；主显示与缩略图共用同一份几何）──
    src/placeholder.cpp
    src/placeholder.h
    src/sequence.cpp
    src/sequence.h
    # ── 条目读取（位置 + 读图）：`Sequence` 只调用，不碰 QImageReader / QImage ──
    src/imageread.cpp
    src/imageread.h
    # ── 元数据（EXIF / 色彩空间）：纯函数，把"头字节"变成 OSD 的行 ──
    src/exifmeta.cpp
    src/exifmeta.h
    # ── HEIF/AVIF 的元数据（Exif / ICC）：**运行期加载 libheif**，不是编译期依赖 ──
    src/heifmeta.cpp
    src/heifmeta.h
    src/appsettings.cpp
    src/appsettings.h
    # ── 设置对话框的草稿副本（确定才应用到生效设置）──
    src/settingsdraft.cpp
    src/settingsdraft.h
    # ── 进度文件（`.prsave`）：收藏 / 打开进度的唯一实现（设计 20）──
    src/progressfile.cpp
    src/progressfile.h
    # ── 进度存档的独占锁（sidecar，多实例下防止两个窗口写同一份）──
    src/progresslock.cpp
    src/progresslock.h
    src/progresslistmodel.cpp
    src/progresslistmodel.h
    # ── 时间轴悬停预览：位置表 + provider（只解码缩略图）──
    src/previewprovider.cpp
    src/previewprovider.h
)

# ── GPU 缩放的 shader：**qsb 烘焙**（生产代码里不塞裸 GLSL 字符串）──────
#   源是 Vulkan 风格 GLSL（#version 440），qsb 生成 GLSL 330 / 300es、SPIR-V、
#   HLSL 5.0、MSL 2.0 —— 所以 OpenGL / Vulkan / D3D / Metal 后端都能跑。
#   资源路径 = :/<文件名>.qsb（见 gpuscale.cpp 的 loadShader）
#   ★ 挂在 **ibcore** 上：应用与将来的 GPU 套件共用同一份资源（只有一处烘焙）。
qt_add_shaders(ibcore "gpuscale_shaders"
    PREFIX "/"
    BASE "${CMAKE_CURRENT_SOURCE_DIR}/src/shaders"
    GLSL "440,330,300es"
    SPIRV "100"
    HLSL "50"
    MSL "20"
    FILES
        src/shaders/gpuscale.vert
        src/shaders/gpuscale_linearize.frag
        src/shaders/gpuscale_resample.frag
        src/shaders/gpuscale_resample_ar_h.frag
        src/shaders/gpuscale_resample_ar_v.frag
        src/shaders/gpuscale_2d.frag
        src/shaders/gpuscale_scrollblit.frag
        src/shaders/gpuscale_placeholder.frag
)

target_link_libraries(ibcore PUBLIC
    #   * Network 不在这里：多实例 IPC 删掉后应用侧用不到 QLocalSocket（只有 ib-test-instance 用），
    #     少链一个 Qt 模块对**静态** AppImage 是实打实几 MB。
    Qt6::Core Qt6::Gui Qt6::Quick Qt6::Qml Qt6::QuickControls2 Qt6::Widgets Qt6::Concurrent
    $<$<BOOL:${UNIX}>:Qt6::DBus>
    Qt6::GuiPrivate
    ${LIBARCHIVE_LIBRARIES}
    ${LIBEXIF_LIBRARIES}
    ZLIB::ZLIB
    LibLZMA::LibLZMA
    ${UNRAR_LIBRARY}
    #   WIC（Windows 系统编解码器）：windowscodecs = WIC 实现，ole32 = COM
    $<$<BOOL:${WIN32}>:windowscodecs>
    $<$<BOOL:${WIN32}>:ole32>
    #   GetProcessMemoryInfo（memstats.cpp，诊断用）
    $<$<BOOL:${WIN32}>:psapi>
    #   gdk-pixbuf 的符号全部 dlopen（见 provider_gdk.cpp）⇒ 只需要 dl
    $<$<BOOL:${UNIX}>:${CMAKE_DL_LIBS}>)
target_include_directories(ibcore PUBLIC ${LIBARCHIVE_INCLUDE_DIRS} ${LIBEXIF_INCLUDE_DIRS}
                                        ${UNRAR_INCLUDE_DIR}
                                        ${JPEG_INCLUDE_DIRS} ${PNG_INCLUDE_DIRS})
#   `IB_HAVE_DBUS`：`uimodel.cpp` 的屏幕抑制只在有 QtDBus 的平台编译（Windows 没有）
target_compile_definitions(ibcore PUBLIC $<$<BOOL:${UNIX}>:IB_HAVE_DBUS>)
target_compile_definitions(ibcore PUBLIC
    $<$<BOOL:${JPEG_FOUND}>:IB_HAVE_LIBJPEG>
    $<$<BOOL:${PNG_FOUND}>:IB_HAVE_LIBPNG>)

# ══ testsupport：测试脚手架**独立成库**（设计 14 §11）════════════════════════
#   `check` / `waitFor` / `TempFixture` / `pipetest` / 套件入口 —— 只有**测试**该碰它，
#   `ibcore` 不再包含它（应用库保持"只是应用"）。
#   ★ 源与头都在 `tests/`（测试文件不与应用源码混放）；**库仍定义在根** ——
#     只有 `tests/` 下的 `ib-test-*` 链它（应用**不链**：套件已全部搬出，设计 14 §11）。
add_library(testsupport STATIC
    tests/testsupport.cpp
    tests/testsupport.h
)
target_include_directories(testsupport PUBLIC ${CMAKE_SOURCE_DIR}/tests ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(testsupport PUBLIC ibcore)

#   自检用的 headless GL / raw GL 驱动（`headlessgl.*` / `rawgldriver.*`）与 GPU 等价性探针
#   （`gpuscalecheck.*`）已随 `--gpuscale-probe` 一起删除（用户 2026-11-04：测试不进产品）。

# 开发期便利：把 .testdata/vol01 作为默认目录传给程序（可用 -d 覆盖）
target_compile_definitions(ibcore PUBLIC
    DEFAULT_TEST_DIR="${CMAKE_SOURCE_DIR}/.testdata/vol01"
    PHOTOSET_VERSION="${PROJECT_VERSION}${PHOTOSET_VERSION_SUFFIX}"
)


# ══ 应用：只剩启动 + 解析 + dispatch（设计 14 §10）═══════════════════════════
#   产品 CLI = "打开路径（位置参数）+ --fullscreen"（用户 2026-11-04 定：
#   测试 / 验收开关一律不进产品；探针、截图、bench 那批文件已删除）。
qt_add_executable(photoset-reader
    src/main.cpp
)
# ★ Windows：**GUI 子系统**（`/SUBSYSTEM:WINDOWS`）—— 否则双击先弹一个 cmd 窗口
#   （用户 2026-11-05 实测）。日志仍可重定向：从 cmd 里跑 `photoset-reader.exe > run.log 2>&1`
#   时 GUI 进程同样继承句柄，只是不分配控制台。
if(WIN32)
    set_target_properties(photoset-reader PROPERTIES WIN32_EXECUTABLE TRUE)
    #   * 2026-11-07 (user): the exe icon is a PE resource (Explorer / taskbar / Alt-Tab),
    #     app.setWindowIcon() only covers the window. rc.exe resolves the .ico relative to
    #     the directory listed in INCLUDE_DIRECTORIES below.
    target_sources(photoset-reader PRIVATE assets/icons/app.rc)
    set_source_files_properties(assets/icons/app.rc PROPERTIES
        INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/assets/icons")
endif()
# ★ 套件全部搬去 `tests/`（T0 第四批）后，应用**不再链 `testsupport`**（设计 14 §11）：
#   `main.cpp` 里 0 个 `run*SelfTest` / 0 个套件 dispatch；dev CLI 与截图机制自带工具函数。
target_link_libraries(photoset-reader PRIVATE ibcore)

# ══ 安装规则（`cmake --install` / 打包脚本都走这里；DESTDIR 支持照常）═════════
#   装：可执行 + 桌面入口 + 全套 hicolor 图标 + 许可/第三方声明。
#   ★ 翻译 `.qm` 已编进可执行（见下），**不需要**装 translations 目录。
include(GNUInstallDirs)
install(TARGETS photoset-reader RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
#   Wayland idle-inhibit 模块（有才装）：应用按 `bin/../lib/` 找它（见 IdleInhibitor）
if(TARGET ib-idle-wayland)
    install(TARGETS ib-idle-wayland LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}")
endif()
#   Linux 专属的桌面集成：`.desktop` / MIME / hicolor 图标。
#   Windows 没有这套（分发形态是 exe + DLL 闭包，见 packaging/），装了只是垃圾。
if(UNIX)
install(FILES assets/photoset-reader.desktop
        DESTINATION "${CMAKE_INSTALL_DATADIR}/applications")
#   `.prsave` 的自定义 MIME（shared-mime-info）；装完要 `update-mime-database`（见 scripts/install.sh）
install(FILES assets/photoset-reader-mime.xml
        DESTINATION "${CMAKE_INSTALL_DATADIR}/mime/packages"
        RENAME photoset-reader.xml)
#   ★ 装好的桌面入口要把 `Exec=` 换成**绝对路径**（用户 2026-11-04：从 launcher 起不来、
#     提示"找不到"——launcher 不继承 shell 的 PATH，`~/.local/bin` 通常不在它里面）。
install(CODE "
  set(_dt \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_DATADIR}/applications/photoset-reader.desktop\")
  if(EXISTS \"\${_dt}\")
    file(READ \"\${_dt}\" _c)
    string(REPLACE \"Exec=photoset-reader\" \"Exec=\${CMAKE_INSTALL_PREFIX}/bin/photoset-reader\" _c \"\${_c}\")
    file(WRITE \"\${_dt}\" \"\${_c}\")
  endif()
")
foreach(_size 16 24 32 48 64 128 256 512)
    install(FILES "assets/icons/photoset-reader-${_size}.png"
            DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/${_size}x${_size}/apps"
            RENAME photoset-reader.png)
endforeach()
install(FILES assets/icons/photoset-reader.svg
        DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps"
        RENAME photoset-reader.svg)
endif()   # if(UNIX)：桌面集成到此为止
install(FILES LICENSE THIRD-PARTY.md THIRD-PARTY.en.md
        DESTINATION "${CMAKE_INSTALL_DOCDIR}")
#   ★ LGPL §4(b) 要求随二进制附上 GPL 与 LGPL 全文（Qt 在 AppImage 里是静态链入的）
install(FILES LICENSES/GPL-3.0-only.txt LICENSES/LGPL-3.0-only.txt
              LICENSES/libjpeg-turbo-LICENSE.md LICENSES/libjpeg-turbo-README.ijg
              LICENSES/libpng-LICENSE.txt
        DESTINATION "${CMAKE_INSTALL_DOCDIR}")

# ══ 应用图标：编进资源（窗口图标 / X11 任务栏用；桌面入口与 hicolor 由安装规则铺）══
#   ★ 资源本身在 `ib_add_qml_resources()` 里挂（2026-11-06：`AboutDialog` 与套件都要它）；
#     这里只剩**使用侧**：`main.cpp` 的 `app.setWindowIcon(":/icons/photoset-reader-256.png")`。

# ══ i18n：`.ts` → lrelease → `.qm` **编进资源**（`:/i18n/photoset-reader_<代码>.qm`）══
#   · 源串一律**英文**（`qsTr()`/`tr()` 里写英文），其它语言靠译文——与 vsr-player 同一路线；
#   · 本文件**只跑 lrelease**（不会覆盖译文）；`.ts` 的更新走
#     `scripts/update-translations.sh`（lupdate + 完整性检查，输入清单在脚本里）；
#   · `.qm` 进资源 ⇒ 动态版 / 静态版 / AppImage / 便携包**都不用再带一个 translations 目录**
#     （vsr-player 是放磁盘 + 运行时找目录，我们只有一份可执行，编进去更省事）。
#   · 新增语言 = 往 `i18n/` 放一份 `<程序名>_<语言>.ts`（GLOB 自动接上），代码零改动。
file(GLOB IB_TS_FILES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/i18n/*.ts")
if(IB_TS_FILES AND Qt6LinguistTools_FOUND)
    qt_add_lrelease(photoset-reader
        TS_FILES ${IB_TS_FILES}
        QM_FILES_OUTPUT_VARIABLE IB_QM_FILES)
    foreach(qm IN LISTS IB_QM_FILES)
        get_filename_component(qm_name "${qm}" NAME)
        set_source_files_properties("${qm}" PROPERTIES QT_RESOURCE_ALIAS "${qm_name}")
    endforeach()
    qt_add_resources(photoset-reader "i18n"
        PREFIX "/i18n"
        FILES ${IB_QM_FILES})
elseif(IB_TS_FILES)
    #   ★ 没有 Qt LinguistTools：用宿主 `lrelease` 手工生成 `.qm`（静态版 / 精简打包场景）
    find_program(IB_LRELEASE NAMES lrelease6 lrelease)
    if(NOT IB_LRELEASE)
        message(FATAL_ERROR "i18n：需要 Qt LinguistTools 或系统中的 lrelease6/lrelease 来编译 .ts")
    endif()
    message(STATUS "i18n：使用 ${IB_LRELEASE} 生成 .qm（未找到 Qt LinguistTools）")
    set(IB_QM_FILES)
    foreach(ts IN LISTS IB_TS_FILES)
        get_filename_component(ts_name "${ts}" NAME_WE)
        set(qm "${CMAKE_CURRENT_BINARY_DIR}/i18n/${ts_name}.qm")
        add_custom_command(OUTPUT "${qm}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/i18n"
            COMMAND "${IB_LRELEASE}" "${ts}" -qm "${qm}"
            DEPENDS "${ts}" VERBATIM)
        set_source_files_properties("${qm}" PROPERTIES GENERATED TRUE QT_RESOURCE_ALIAS "${ts_name}.qm")
        list(APPEND IB_QM_FILES "${qm}")
    endforeach()
    qt_add_resources(photoset-reader "i18n"
        PREFIX "/i18n"
        FILES ${IB_QM_FILES})
else()
    message(STATUS "i18n：i18n/ 下没有 .ts ⇒ 只有英文（源串）")
endif()

# ══ QML 模块 + 图标字体资源：挂在**每个要加载 `qrc:/qt/qml/AppUi` 的可执行**上 ══
#   设计 14 §11：每个测试目标各自独立 ⇒ 谁需要 QML 谁带一份（静态库里的 QML 模块在
#   链接期可能被丢掉；直接挂到目标上最直接、也最可验证）。
#   ⚠️ `OUTPUT_DIRECTORY` 必须**每个目标各不相同**：Qt 不允许两个 QML 模块共用同一个
#      输出目录，而 `ib-test-uiwire` / `ib-test-wiring` 同在 `tests/` 下。
#   ★ 本函数也会在 `tests/` 子目录里被调用 ⇒ 路径一律用**绝对**的
#     （`QML_FILES` 相对 `CMAKE_CURRENT_SOURCE_DIR` 解析）。
function(ib_add_qml_resources target)
    string(REPLACE "-" "_" qmlres_name "${target}")
    qt_add_resources(${target} "${qmlres_name}_qmlres"
        PREFIX "/"
        BASE "${CMAKE_SOURCE_DIR}/src"
        FILES
            "${CMAKE_SOURCE_DIR}/src/assets/fonts/materialdesignicons-webfont.ttf"
    )
    #   ★ 应用图标也进**每个**加载 `AppUi` 的目标（2026-11-06）：`AboutDialog` 里
    #     `Image { source: "qrc:/icons/photoset-reader-256.png" }` —— 以前只挂在应用目标上，
    #     套件加载 `Main.qml` 就报 "Cannot open: qrc:/icons/..."（`ib-test-ui` 的"零警告"
    #     检查把它抓出来了）。放在这里 ⇒ 一份别名、谁加载界面谁带着。
    qt_add_resources(${target} "${qmlres_name}_appicon"
        PREFIX "/icons"
        BASE "${CMAKE_SOURCE_DIR}/assets/icons"
        FILES "${CMAKE_SOURCE_DIR}/assets/icons/photoset-reader-256.png"
    )

    # ── 新 UI（正规 QML 模块 + 单例令牌）─────────────────────────
    # 旧 UI（src/qml/*）已于 2026-10-11 弃用并移入 .archive/，不再参与构建
    set_source_files_properties("${CMAKE_SOURCE_DIR}/src/ui/Theme.qml"
        PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
    #   ★ 快捷键唯一清单（2026-11-07）：`AppShortcuts` 按它实例化 Shortcut，
    #     设置 → 快捷键页按它渲染表格 ⇒ 行为与文档同源，不会漂移。
    set_source_files_properties("${CMAKE_SOURCE_DIR}/src/ui/ShortcutCatalog.qml"
        PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
    #   ★ 键盘捕获（2026-12-29）：A 快捷键与 B 焦点导航的显式边界。
    set_source_files_properties("${CMAKE_SOURCE_DIR}/src/ui/KeyboardCapture.qml"
        PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
    set(qml_files
        src/ui/Theme.qml
        src/ui/ShortcutCatalog.qml
        src/ui/KeyboardCapture.qml
        src/ui/Main.qml
        src/ui/components/PopupPanel.qml
        src/ui/components/PopupMenu.qml
        src/ui/components/SurfaceShadow.qml
        src/ui/components/ModalDialog.qml
        src/ui/components/AppShortcuts.qml
        src/ui/components/AboutDialog.qml
        src/ui/components/Button.qml
        src/ui/components/DropdownButton.qml
        src/ui/components/IconDropdownButton.qml
        src/ui/components/IconAction.qml
        src/ui/components/HintBubble.qml
        src/ui/components/SearchField.qml
        src/ui/components/ConfirmDialog.qml
        src/ui/components/PasswordDialog.qml
        src/ui/components/TimelinePreview.qml
        src/ui/components/SegmentedControl.qml
        src/ui/components/Breadcrumb.qml
        src/ui/components/Badge.qml
        src/ui/components/Toast.qml
        src/ui/components/Spinner.qml
        src/ui/components/Ring.qml
        src/ui/components/Switch.qml
        src/ui/components/NumberField.qml
        src/ui/components/SettingsDialog.qml
        src/ui/components/SettingsRow.qml
        src/ui/components/SettingsKeyRow.qml
        src/ui/components/SettingsGeneralPage.qml
        src/ui/components/SettingsImagePage.qml
        src/ui/components/SettingsSystemPage.qml
        src/ui/components/SettingsShortcutsPage.qml
        src/ui/components/SettingsDecodePage.qml
        src/ui/fullscreen/FullscreenView.qml
        src/ui/fullscreen/FullscreenTopBar.qml
        src/ui/fullscreen/FullscreenBottomBar.qml
        src/ui/fullscreen/FullscreenTimeline.qml
        src/ui/fullscreen/FullscreenOsd.qml
        src/ui/fullscreen/NavBtn.qml
        src/ui/fullscreen/FavoritesPopup.qml
    )
    #   ⚠️ QML 源一律按**绝对路径**进 `QML_FILES`（本函数可能在 `tests/` 里被调用）；
    #      绝对路径**必须**配 `QT_RESOURCE_ALIAS`（相对源码根），否则 Qt 直接 FATAL_ERROR，
    #      资源树也会变成绝对路径。别名保持不变：`src/ui/...`（模块根由 `qt_add_qml_module` 决定）。
    set(qml_files_abs)
    foreach(f IN LISTS qml_files)
        set_source_files_properties("${CMAKE_SOURCE_DIR}/${f}"
            PROPERTIES QT_RESOURCE_ALIAS "${f}")
        list(APPEND qml_files_abs "${CMAKE_SOURCE_DIR}/${f}")
    endforeach()
    #   ★ 额外文件（`ARGN`）：只进**调用方那个目标**的模块（不进产品）。
    #     别名取文件名 ⇒ 落在模块根，类型名 = 文件名。
    #     （2026-11-06 起没有调用方再用它了 —— 留着是为了以后加工具页面时不必改这里。）
    foreach(f IN LISTS ARGN)
        get_filename_component(_name "${f}" NAME)
        set_source_files_properties("${f}" PROPERTIES QT_RESOURCE_ALIAS "${_name}")
        list(APPEND qml_files_abs "${f}")
    endforeach()
    qt_add_qml_module(${target}
        URI AppUi
        VERSION 1.0
        OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/${target}_qml"
        QML_FILES ${qml_files_abs}
    )
endfunction()

ib_add_qml_resources(photoset-reader)

# ══ 静态 Qt：插件必须**显式导入**（2026-11-02 体积实验）══════════════════════
#   静态构建下 Qt 不会动态加载插件：平台插件 / 图片格式插件 / QML 插件都得 import，
#   否则「窗口起不来」或「JPEG 打不开」。动态构建时下面这段完全不生效。
get_target_property(_qtcore_type Qt6::Core TYPE)
if(_qtcore_type STREQUAL "STATIC_LIBRARY")
    #   ★ `NO_DEFAULT` 是关键：不加它，qt_import_plugins 会**把全部插件都导入**（INCLUDE 只是追加）。
    #   平台插件 xcb + wayland 都留（纯 X11 会话 / Wayland 会话都能原生跑）。
    #   不用 `qt_import_qml_plugins`：它会把 Controls 的**所有风格**（Fusion / Material / Universal /
    #   Imagine / FluentWinUI3）和大量用不到的模块全链进来；这里只点名要用的几块。
    target_compile_definitions(photoset-reader PRIVATE PHOTOSET_STATIC_QT=1)
    #   QtSvg 是**可选**模块：静态 Qt 有 qtsvg 就带上这个图片插件，没有就照旧（靠 gdk-pixbuf）。
    set(_psr_svg_plugin "")
    if(TARGET Qt6::QSvgPlugin)
        set(_psr_svg_plugin Qt::QSvgPlugin)
    endif()
    qt_import_plugins(photoset-reader NO_DEFAULT
        INCLUDE_BY_TYPE platforms
            Qt::QOffscreenIntegrationPlugin
            Qt::QXcbIntegrationPlugin
            Qt::QWaylandIntegrationPlugin
        #   xcb 自己的 GL 集成也是插件：不导入就报 "neither GLX nor EGL are enabled"
        INCLUDE_BY_TYPE xcbglintegrations
            Qt::QXcbGlxIntegrationPlugin
            Qt::QXcbEglIntegrationPlugin
        INCLUDE_BY_TYPE imageformats
            Qt::QJpegPlugin Qt::QGifPlugin Qt::QIcoPlugin
            #   ★ QtSvg 的图片插件（2026-11-28）：静态 Qt 现在带了 `qtsvg` 模块，
            #     AppImage 才能解 SVG（含**归档成员**里的 SVG —— 那条路 gdk-pixbuf 走不通）。
            #     `Qt::QSvgPlugin` 只有在 `find_package(Svg)` 找到时才存在 ⇒ 用变量拼，
            #     免得老静态 Qt（没有 qtsvg）配置时直接报"target not found"。
            ${_psr_svg_plugin}
        #   Wayland 的 shell 集成 / 图形集成也是**插件**：不导入就只会报
        #   "No shell integration named xdg-shell found"
        INCLUDE_BY_TYPE wayland-shell-integration
            Qt::QWaylandXdgShellIntegrationPlugin
            Qt::QWaylandWlShellIntegrationPlugin
        INCLUDE_BY_TYPE wayland-graphics-integration-client
            Qt::QWaylandEglClientBufferPlugin
        INCLUDE_BY_TYPE wayland-decoration-client
            Qt::QWaylandBradientDecorationPlugin
        #   静态版没有系统插件（plasma-integration）⇒ 用 Qt 自带的 xdg-desktop-portal 主题，
        #   文件对话框才会是**系统对话框**（见 main.cpp 里的 PHOTOSET_STATIC_QT 分支）
        INCLUDE_BY_TYPE platformthemes
            Qt::QXdgDesktopPortalThemePlugin
        INCLUDE
            Qt::qtquick2plugin
            Qt::qmlplugin
            Qt::modelsplugin
            Qt::workerscriptplugin
            Qt::quickwindowplugin
            Qt::qtquickcontrols2plugin
            Qt::qtquicktemplates2plugin
            Qt::qtquickcontrols2implplugin
            Qt::qtquickcontrols2basicstyleplugin
            Qt::qtquickcontrols2basicstyleimplplugin
            Qt::qquicklayoutsplugin
    )
endif()


# ══ 开发工具（`tools/`，设计 14 §11.1）════════════════════════════════════════
#   自带 `main()` 的独立可执行（**不是测试**：不进 `tests/`、不挂 `add_test`）。
#   ★ 放**子目录**定义：`qt_add_qml_module` 的 `qmake_<URI>.qrc` 生成在
#     `${CMAKE_CURRENT_BINARY_DIR}/.qt/rcc/` —— 与 `photoset-reader` 同目录会让两个
#     目标的 QML 模块共用同一个 qrc（qmldir 里 `typeinfo` 指向谁就看谁最后配置）。
#     子目录 = 独立二进制目录 = 每个目标一份真资源（与 `tests/` 同一手法）。
#   ★ 2026-11-06：`ib-iconpicker` 已删除（它绑整套 QML 模块，任何 .qml 改动都白编一份）。
add_subdirectory(tools)


# ══ 测试：全部在 `tests/`（源 + 目标 + add_test 都在那儿）══════════════════════
#   `enable_testing()` 在上面（根）已调用；测试目标由 `tests/CMakeLists.txt` 定义。
#   `ibcore` / `testsupport` 两个**库**留在根（应用与测试共用同一份实现）。
add_subdirectory(tests)
