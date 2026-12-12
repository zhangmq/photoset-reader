#include <QGuiApplication>
#include <QIcon>
#include <QApplication>
#include <QThreadPool>          // 文件对话框用 QFileDialog（QtWidgets）；QApplication ⊂ QGuiApplication
#include <QStyleHints>
#include <QQmlApplicationEngine>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QQuickItem>
#include <QSGRendererInterface>
#include <QQmlContext>
#include <QCommandLineParser>
#include <QImageReader>
#include <QFileInfo>
#include <QFontDatabase>
#include <QEvent>
#include <QKeyEvent>
#include <QKeySequence>
#include <QSocketNotifier>
#include <QTimer>

#ifdef Q_OS_UNIX
#  include <csignal>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

#include "logging.h"
#include "qmlregister.h"
#include "archivesource.h"

#include "decode/capabilities.h"
#include "natural.h"
#include "uimodel.h"
#include "previewprovider.h"

#ifndef DEFAULT_TEST_DIR
#define DEFAULT_TEST_DIR ""
#endif

// ── 记录"最后一次输入是键盘还是鼠标" ─────────────────────────
//   用途：QML 侧实现 focus-visible —— 焦点环只在键盘操作时显示。
//   Qt Quick 没有暴露焦点原因（实测 Item.focusReason 在 QML 中不存在），
//   所以在应用级事件过滤器里自己记：按键 → 键盘；点按/滚轮/触摸 → 鼠标。
//   只观察、不拦截（始终返回 false）。
class InputSourceWatcher : public QObject
{
public:
    explicit InputSourceWatcher(app::UiModel *vm, QObject *parent = nullptr)
        : QObject(parent), m_vm(vm) {}

protected:
    bool eventFilter(QObject *, QEvent *e) override
    {
        switch (e->type()) {
        case QEvent::KeyPress:
            m_vm->setInputFromKeyboard(true);
            break;
        case QEvent::MouseButtonPress:
        case QEvent::Wheel:
        case QEvent::TouchBegin:
            m_vm->setInputFromKeyboard(false);
            break;
        default:
            break;                      // 鼠标移动不算（免得只晃一下鼠标焦点环就消失）
        }
        return false;
    }

private:
    app::UiModel *m_vm;
};

#ifdef Q_OS_UNIX
namespace {
//   会话注销 / 关机 / 终端挂断：窗口管理器发 SIGTERM（或 SIGHUP）。
//   默认行为是**立刻死掉**，而"退出前补一次自动保存"是在 `~UiModel` 里做的 ⇒ 会丢掉
//   最多一个保存间隔的进度。这里把信号变成一次**正常退出**（自管道 + QSocketNotifier，
//   信号处理器里只 write 一个字节）。
int g_signalFds[2] = {-1, -1};
void onQuitSignal(int)
{
    const char c = 1;
    ssize_t n = ::write(g_signalFds[1], &c, 1);
    (void)n;
}
} // namespace
#endif

// ── 焦点/激活诊断（`--log-level debug`，一行）────────────────────────────────
//   "应用里的快捷键全都不响应"只有两种第一现场，这条日志就回答是哪一种：
//     ① 窗口不是**活动窗口**（Qt 收不到键 / `Shortcut` 只在活动窗口里触发）；
//     ② 焦点被某个面板拿走（`Popup` / 对话框）—— `AppShortcuts` 的 A 系统会**整体让路**，
//        这时的表现恰好也是"所有键都没反应"。
//   ★ 平铺合成器（niri 等）多一种：**新窗口不一定被自动聚焦**（niri 的窗口规则
//     `open-focused false`、`debug.strict-new-window-focus-policy` 都会让它不聚焦；
//     layer-shell 启动器/菜单拿着键盘焦点时窗口也不匹配 `is-focused`）。窗口看着在、
//     键全都不响 —— 就是这一条。2026-12-10 平板那次"所有热键无效"最后查到的就是没在前台。
//   `inScope` = 按 `AppShortcuts` 的同一条判据算的（焦点为空 / 场景根 / 在查看界面子树里），
//   所以这一行直接等于"快捷键门开没开"，不用再去猜 QML 的焦点链。
class FocusTrace : public QObject
{
public:
    explicit FocusTrace(QQuickWindow *win) : QObject(win), m_win(win) {}

    void start()
    {
        //   `AppShortcuts`（objectName 固定为 appShortcuts，测试也在用）的父项 = 它声明的
        //   `scope`（`FullscreenView` 根项）⇒ 用它的父链判"焦点是不是在查看界面里"。
        if (QQuickItem *sc = m_win->findChild<QQuickItem *>(QStringLiteral("appShortcuts")))
            m_scope = sc->parentItem();
        connect(m_win, &QWindow::activeChanged, this, [this] { dump("active"); });
        connect(m_win, &QWindow::visibilityChanged, this, [this] { dump("visibility"); });
        connect(m_win, &QWindow::windowStateChanged, this, [this] { dump("state"); });
        connect(m_win, &QQuickWindow::activeFocusItemChanged, this, [this] { dump("focus"); });
        dump("start");
    }

private:
    bool inScope(QQuickItem *f) const
    {
        if (!f || !f->parentItem()) return true;    // 空焦点 / 场景根 ⇒ A 系统生效
        if (!m_scope) return true;                  // 找不到 scope 就不误报
        for (QQuickItem *p = f; p; p = p->parentItem())
            if (p == m_scope) return true;
        return false;
    }

    void dump(const char *why)
    {
        QQuickItem *f = m_win->activeFocusItem();
        qCDebug(lcUi).noquote()
            << QStringLiteral("[ui] focus: %1 active=%2 visible=%3 exposed=%4 state=%5 "
                              "item=%6 parent=%7 inScope=%8 scope=%9")
                   .arg(QLatin1String(why))
                   .arg(m_win->isActive() ? 1 : 0)
                   .arg(m_win->isVisible() ? 1 : 0)
                   .arg(m_win->isExposed() ? 1 : 0)
                   .arg(int(m_win->windowState()))
                   .arg(f ? QString::fromLatin1(f->metaObject()->className())
                          : QStringLiteral("-"))
                   .arg(f && f->parentItem()
                            ? QString::fromLatin1(f->parentItem()->metaObject()->className())
                            : QStringLiteral("-"))
                   .arg(inScope(f) ? 1 : 0)
                   .arg(m_scope ? 1 : 0);
    }

    QQuickWindow *m_win = nullptr;
    QQuickItem *m_scope = nullptr;      // = FullscreenView 根项（AppShortcuts 的父项）
};

// ── 应用级快捷键：只用 Qt 的**标准键**（QKeySequence），不自创键位 ──────────
//   · 退出：`QKeySequence::Quit` = Ctrl+Q（Linux / Windows 一致）
//   · 全屏 / 最大化 / 最小化 / 关闭：**不由应用绑键** —— 那是窗口管理器的协议与职责，
//     应用只经 QWindow 的窗口状态接入（见下面 windowStateChanged 的同步）。
class StandardShortcutFilter : public QObject
{
public:
    explicit StandardShortcutFilter(QObject *parent = nullptr)
        : QObject(parent), m_quit(QKeySequence::keyBindings(QKeySequence::Quit)) {}

protected:
    bool eventFilter(QObject *, QEvent *e) override
    {
        if (e->type() != QEvent::KeyPress) return false;
        auto *ke = static_cast<QKeyEvent *>(e);
        if (ke->isAutoRepeat()) return false;
        const QKeySequence seq(ke->keyCombination());
        if (m_quit.contains(seq)) { QCoreApplication::quit(); return true; }
        //   全屏**不在这里处理**：它是窗口管理器的事 —— 应用只经 QWindow 的窗口状态
        //   （`Window.FullScreen` ⇒ EWMH `_NET_WM_STATE_FULLSCREEN`）接入协议，
        //   WM 用它自己的快捷键怎么切，由 WM 决定。
        return false;
    }

private:
    QList<QKeySequence> m_quit;
};

int main(int argc, char *argv[])
{
    // ★ 分类日志的默认级别 = warning（`logging.h` 的分类默认值）；用户在设置里改的级别
    //   由 `UiModel` 构造时落地，`--log-level` 可临时覆盖一次（不写盘）。
    iblog::setLevel(iblog::Level::Warning);

    // ★ 文件对话框要**系统原生**（用户要求 #1）。这里要选的是**用哪套实现**：
    //   · KDE 桌面 ⇒ `kde`：plasma-integration 提供 QPlatformFileDialogHelper + KFileWidget，
    //     KIO 列目录、缩略图异步，和 Dolphin 同一套；
    //   · 其它桌面 ⇒ `xdgdesktopportal`：走 XDG Desktop Portal。
    //   ⚠️ 实测（2026-11-01）：在 KDE 上把主题设成 `xdgdesktopportal` 时 Qt 反而**回落到
    //     自带对话框**（QFileSystemModel 逐项取图标/类型）：5000 个文件的目录要 ~1s 才铺满，
    //     之后还在零星增长；换成 `kde` 才是 KFileWidget。
    //   ⚠️ 必须在 QGuiApplication **构造之前**设置——Qt 在构造时读取它。
#ifdef PHOTOSET_STATIC_QT
    //   静态版：系统里的 Qt 插件（plasma-integration 的 `kde` 主题）**加载不了**，
    //   所以用 Qt **自带**的 `xdgdesktopportal` 主题 —— 它经 XDG Desktop Portal 弹
    //   **系统对话框**（KDE 下就是 KFileWidget）。这个插件已静态导入，见 CMakeLists。
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORMTHEME"))
        qputenv("QT_QPA_PLATFORMTHEME", "xdgdesktopportal");
#elif defined(Q_OS_UNIX)
    //   ★ 这套平台主题只对 Linux 桌面有意义（KDE / portal）；Windows 上没有这些插件，
    //     设了只会多一条 "could not find platform theme" 警告。
    if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORMTHEME")) {
        const bool kde = qgetenv("XDG_CURRENT_DESKTOP").contains("KDE");
        qputenv("QT_QPA_PLATFORMTHEME", kde ? "kde" : "xdgdesktopportal");
    }
#endif
    // ★ Qt Quick Controls 的**风格永远是 Basic**（2026-11-28 用户定案）：
    //   界面几乎全自绘（按钮都是 `components/Button.qml`），Controls 只用到 `Popup` / `ScrollBar`；
    //   让桌面替我们挑风格只会让这两样跟着桌面漂移（KDE ⇒ `org.kde.desktop`，其它 ⇒ `Fusion`），
    //   同一个包在不同桌面上长得不一样 —— 这种"界面风格偏差"不接受。
    //   ⇒ **一律无视** `QT_QUICK_CONTROLS_STYLE`（会话导出的、用户手设的都算）。
    //     Qt 里这个变量**优先于** `QQuickStyle::setStyle()`，所以必须先 unset 再 setStyle。
    //   ★★ 这同时是 2026-11-28 真机事故的根因：Plasma 给**整个会话**导出
    //     `QT_QUICK_CONTROLS_STYLE=org.kde.desktop`（`tr '\0' '\n' < /proc/$(pgrep -x plasmashell)/environ`
    //     里就有），而 `org.kde.desktop` 只存在于**系统 Qt** 的 QML 目录
    //     （`/usr/lib/qt6/qml/org/kde/desktop`）；静态版只编进了 Basic（CMakeLists 的
    //     `qt_import_plugins`）⇒ AppImage 在 KDE 上一启动就
    //     `QQmlApplicationEngine failed to load component: module "org.kde.desktop" is not installed`
    //     （界面弹"org.kde.desktop 未安装"）。动态版虽然系统里有这个模块，但同样会因此换风格。
    //   ⚠️ 必须在 QApplication 构造 / 加载 QML 之前调用。
    const QByteArray ignoredControlsStyle = qgetenv("QT_QUICK_CONTROLS_STYLE");
    qunsetenv("QT_QUICK_CONTROLS_STYLE");
    QQuickStyle::setStyle(QStringLiteral("Basic"));
    // QApplication（而非 QGuiApplication）：文件对话框走 `QFileDialog`（**只在 ViewModel 里用**，
    //   QML 不写平台相关代码）。QApplication 是 QGuiApplication 的子类，QML 侧完全一致。
    QApplication app(argc, argv);
    //   窗口图标：X11 下任务栏 / Alt-Tab 用它（Wayland 走 .desktop 的 Icon=）。
    //   资源由 CMake 从 `assets/icons/photoset-reader-256.png` 编进来（同一个 SVG 渲染）。
    app.setWindowIcon(QIcon(QStringLiteral(":/icons/photoset-reader-256.png")));

    qCDebug(lcApp).noquote() << QStringLiteral("[app] platform theme: %1")
                                     .arg(QString::fromLocal8Bit(qgetenv("QT_QPA_PLATFORMTHEME")));
    // 字体纪律（用户明确）：一律不设字号 / 字体 / 字体样式，基准字号 = **系统默认**。
    //   ⚠️ 这里刻意不做任何调整：曾按"默认字体加大一号"做过 +1pt，已按用户要求收回。
    //   QML 侧只有 Theme.fontSm = 系统默认 − 1（徽标等次要信息），是**派生**值，跟着走。
    QCoreApplication::setApplicationName(QStringLiteral("photoset-reader"));
    // 配置与库都落在 ~/.config/photoset-reader/（设计 10 §10.1）
    // 旧目录 ~/.config/image-browser/ 按定案放弃、不迁移
    QCoreApplication::setApplicationVersion(QStringLiteral(PHOTOSET_VERSION));

    QCommandLineParser parser;
    //   CLI 文案**一律英文**（与日志同一口径：命令行/日志不做 i18n，界面才做）
    parser.setApplicationDescription(
        QStringLiteral("Image viewer for manga and very large image sets"));
    parser.addHelpOption();
    //   `--version`：报 程序名 + 版本 + Qt 版本（报 bug 时第一句话就要这个）
    parser.addVersionOption();
    //   ★ 产品 CLI 只有"打开路径 + 全屏"（用户 2026-11-04 定）：测试/验收开关一律不进产品。
    //     路径走**位置参数**（launcher / 文件管理器的 `%F` 就是这么传的），不再有 `-d`。
    QCommandLineOption fullscreenOpt(QStringLiteral("fullscreen"),
                                     QStringLiteral("Start in full screen"));
    parser.addOption(fullscreenOpt);
    parser.addPositionalArgument(QStringLiteral("path"),
                                 QStringLiteral("Image folder, archive or file to open"));
    QCommandLineOption logLevelOpt(QStringLiteral("log-level"),
                                   QStringLiteral("Log level for this run: debug|info|warning|error|off"
                                                  " (overrides the setting; not persisted)"),
                                   QStringLiteral("level"));
    parser.addOption(logLevelOpt);
    QCommandLineOption logFileOpt(QStringLiteral("log-file"),
                                  QStringLiteral("Also append logs to this file"
                                                 " (for bug reports; no console needed)"),
                                  QStringLiteral("file"));
    parser.addOption(logFileOpt);
    parser.process(app);

#ifdef Q_OS_UNIX
    //   只在能建出自管道时装（建不出来就退回默认行为，不挡启动）
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, g_signalFds) == 0) {
        auto *sigNotifier = new QSocketNotifier(g_signalFds[0], QSocketNotifier::Read, &app);
        QObject::connect(sigNotifier, &QSocketNotifier::activated, &app, [sigNotifier]() {
            sigNotifier->setEnabled(false);
            char c = 0;
            ssize_t n = ::read(g_signalFds[0], &c, 1);
            (void)n;
            QCoreApplication::quit();
        });
        std::signal(SIGTERM, onQuitSignal);   // 注销 / 关机
        std::signal(SIGINT, onQuitSignal);    // Ctrl+C
        std::signal(SIGHUP, onQuitSignal);    // 终端挂断
    }
#endif

    //   `--log-file`：**尽早**打开（越早的日志越有用）；打不开只警告，不影响启动。
    if (parser.isSet(logFileOpt)) {
        QString err;
        if (!iblog::setLogFile(parser.value(logFileOpt), &err)) {
            qCWarning(lcApp).noquote()
                << QStringLiteral("[app] cannot write --log-file %1: %2")
                       .arg(parser.value(logFileOpt), err);
        }
    }

    //   ★ 诊断（用户 2026-12-09）：设置里开了"保留诊断日志" ⇒ 本进程把日志写进
    //     <AppLocalData>/logs/photoset-reader-<时间>.log（只留最近 5 个），并装崩溃处理
    //     （SEGV/ABRT/… ⇒ 同目录 crash-*.log，含 backtrace）。默认关，正常启动不碰任何文件。
    //     ⚠️ 必须早于 `UiModel` 构造：它会把级别按设置重设一次（见下面的覆盖逻辑）。
    QString diagLog;
    {
        app::AppSettings early;
        early.load();
        if (early.diagnostics()) {
            QString err;
            diagLog = iblog::startRetainedLog(&err);
            if (diagLog.isEmpty())
                qCWarning(lcApp).noquote()
                    << QStringLiteral("[app] diagnostics: cannot open retained log: %1").arg(err);
            else
                iblog::installCrashHandler();
        }
    }

    //   `--log-level`：**尽早**落地（启动早期的日志也按它过滤）；`UiModel` 构造会按设置再设一次，
    //   所以构造完要**再覆盖回来**（见下面的 `uiLogOverride`）。
    bool uiLogOverride = false;
    iblog::Level cliLogLevel = iblog::Level::Warning;
    if (parser.isSet(logLevelOpt)) {
        if (iblog::levelFromName(parser.value(logLevelOpt), &cliLogLevel)) {
            uiLogOverride = true;
            iblog::setLevel(cliLogLevel);
        } else {
            qCWarning(lcApp).noquote()
                << QStringLiteral("[app] invalid --log-level, expected debug|info|warning|error|off");
        }
    }

    //   丢掉了会话 / 用户给的 QQC2 风格（见 `QQuickStyle` 那段注释）：留一行日志，
    //   排查"界面为什么和桌面风格不一样"时不用猜。
    //   ⚠️ 必须放在 `--log-file` / `--log-level` 之后（前面设的处理器和级别才生效）。
    if (!ignoredControlsStyle.isEmpty()
        && ignoredControlsStyle.compare("Basic", Qt::CaseInsensitive) != 0)
        qCInfo(lcApp).noquote()
            << QStringLiteral("[app] ignoring QT_QUICK_CONTROLS_STYLE=%1 (style is pinned to Basic)")
                   .arg(QString::fromLocal8Bit(ignoredControlsStyle));

    //   来源 = **一个位置参数** —— 文件管理器按 .desktop 的
    //   `Exec=photoset-reader %F` 启动我们时，路径就是以位置参数传进来的。
    QString dir;
    if (!parser.positionalArguments().isEmpty())
        dir = parser.positionalArguments().first();
    //   `.prsave`（阅读进度文件）：**文件管理器双击 / "用…打开"** 也走位置参数（用户 2026-11-04）。
    const bool isProgress = dir.endsWith(QStringLiteral(".prsave"), Qt::CaseInsensitive);
    const bool hasSource = !dir.isEmpty();
    if (hasSource) {
        const QFileInfo fi(dir);
        if (!fi.exists()) {
            qCWarning(lcApp).noquote() << QStringLiteral("[app] source path does not exist: %1").arg(dir);
            return 2;
        }
        if (isProgress) {
            //   进度文件由 `UiModel::openProgress()` 负责（提前返回，不走来源校验）
        }
        //   ★ **用户显式打开的单文件不做任何格式过滤**（用户 2026-11-06）：
        //     "有义务尝试解码" —— 扩展名什么都不是、甚至没有扩展名，也要进解码链试一次。
        //     原来这里有一道 `!isDir && !isArchive && !isImageSuffix ⇒ return 2` 的闸门，
        //     它让一个 `foo.xyz`（其实是张好图）连打开的机会都没有。
        //     收录（目录扫描 / 压缩包条目）仍然按能力表过滤，那是另一回事 —— 见
        //     `Sequence` 的目录分支与 `ArchiveSource` 的条目过滤。
    }

    // ★ 2026-11-06 起这里**不再有单实例转发**：每个进程就是自己的窗口，带路径启动也一样。
    //   （为什么会有、为什么删，见 `main()` 末尾那段说明。）

#if defined(Q_OS_WIN)
    //   ★★ D3D12 降级（2026-11-07）：D3D12 后端在**运行期**要用 DirectX Shader Compiler
    //     （`dxcompiler.dll` + `dxil.dll`）编 shader，那两个 DLL **不是 Windows 自带组件**，
    //     我们为了体积（15 MB）不随包分发 ⇒ 选了 d3d12 会**访问违例崩溃**（实测 0xC0000005）。
    //     所以：请求 d3d12 而 exe 旁边没有 dxcompiler.dll 时，**改写成 d3d11** 并记一条日志。
    //     · 默认路径不受影响（Qt 在 Windows 上默认就是 d3d11）；
    //     · `QSG_RHI_BACKEND=opengl` 这类兜底仍然保留（不在本分支里处理）。
    if (qgetenv("QSG_RHI_BACKEND") == QByteArrayLiteral("d3d12")) {
        const QString dxc = QCoreApplication::applicationDirPath()
                            + QStringLiteral("/dxcompiler.dll");
        if (!QFileInfo::exists(dxc)) {
            qputenv("QSG_RHI_BACKEND", QByteArrayLiteral("d3d11"));
            //   用分类日志：`--log-file` 只收我们自己的分类，裸 `qWarning` 只进 stderr，
            //   而 Windows 的 GUI 子系统没有控制台 ⇒ 那条消息会凭空消失。
            qCWarning(lcApp).noquote() << QStringLiteral(
                "[app] scene graph: d3d12 requested but dxcompiler.dll is not shipped; "
                "falling back to d3d11");
        }
    }
#endif

    // 解码分配上限（防解压炸弹，但要容得下我们的合法素材）
    //   素材基线（AGENTS.md）：中画幅最高 ~102 MP → 102M×3B ≈ 306 MB
    //   Qt 默认 256 MB **会把合法的 102 MP 照片当炸弹拒掉**，所以必须调高。
    //   设 1 GB：容得下 102 MP（306 MB）与跨页扫图，仍能拦住 2.5 GB 级的炸弹。
    QImageReader::setAllocationLimit(1024);

    // ── 解码能力探测：**这台机器现在能解什么**（用户 2026-11-06 定）──────────────
    //   唯一信息源是 provider 自己（Qt 插件列表 / 系统编解码器枚举 / 外部程序探测），
    //   代码里没有任何格式字面量。结果进 `[cap]` 日志；白名单与文件对话框都从它取。
    //   ★ 放在这里：日志级别已经生效（`--log-level` 解析过、`iblog::setLevel` 调过），
    //     且早于任何扫描 —— 于是"用户装了编解码器却没生效"一眼就能看出来。
    decode::Capabilities::instance().probe();

    QQmlApplicationEngine engine;

    // ★ 设置的 `load()` 移到 `UiModel` 构造里（设计 14 §9.3：运行期设置挂在它身上）——
    //   旧代码在这里 load 的**时机语义不变**：从这里到 `UiModel` 建出来之间，没有任何人读设置。
    // 位置参数属"直接打开"：走文件系统 / 压缩包，不建任何库记录（图集库已删；设计 11 §四 作废）

    // 图标字体：C++ 侧注册（比 QML FontLoader 可靠，无异步竞态）
    // 做法对齐 ~/projects/vsr-player（同一作者）
    {
        const int fid = QFontDatabase::addApplicationFont(
            QStringLiteral(":/assets/fonts/materialdesignicons-webfont.ttf"));
        const QString family = (fid >= 0)
            ? QFontDatabase::applicationFontFamilies(fid).value(0)
            : QString();
        engine.rootContext()->setContextProperty(QStringLiteral("iconFont"), family);
        qCDebug(lcApp).noquote() << QStringLiteral("[app] icon font: %1 (id=%2)")
                                     .arg(family.isEmpty() ? QStringLiteral("failed") : family).arg(fid);
    }

    // ★ 2026-10-31：缩略图 provider **已随浏览 / 图集库删除** —— 界面里没有任何缩略图，
    //   也不需要把它暴露给 QML（AGENTS：QML 禁止引用 `provider.*`）。
    //   `dir` 只在下面按位置参数打开来源时用（QML 不读 startDir）。

    // GPU / CPU 缩放渲染组件（QML 可用）：显式注册。
    //   ★ 实现移到 `src/qmlregister.cpp`（2026-11-06）：**测试进程**同样要加载
    //     `qrc:/qt/qml/AppUi/src/ui/Main.qml`，以前这两句只写在 `main.cpp` 里 ⇒
    //     套件里 QML 报 "CpuScalerItem is not a type"。产品与套件现在共用同一份。
    //   ★ 必须放在**任何 QML 加载之前**（定稿视图 FullscreenView 的 `GpuScalerItem` 要用它）
    app::registerQmlTypes();

    // ── 全局 VM 装配（放在所有"跑完即退"的路径之后）──────────
    //   ★ **全局只有一个 VM** = `app::UiModel`（QML 里的 `ui`）——viewer（`ui.viewer.*`）由它持有；
    //     它自己就是 QML 侧的类型信息不需要额外注册（只有一个界面之后没有枚举要给 QML 读）。
    auto *ui = new app::UiModel(&app);
    if (uiLogOverride) iblog::setLevel(cliLogLevel);   // CLI 覆盖设置（不写盘）
    else if (!diagLog.isEmpty()) iblog::setLevel(iblog::Level::Debug);   // 诊断模式：留 debug
    if (!diagLog.isEmpty())
        qCInfo(lcApp).noquote() << QStringLiteral("[app] retained log: %1").arg(diagLog);
    //   时间轴悬停预览：provider 只读位置表 + 解码缩略图（位置表归 UiModel ⇒ 换来源也不会悬空）
    engine.addImageProvider(QStringLiteral("preview"), new PreviewProvider(ui->previewStore()));
    //   ★ 换语言：`UiModel` 负责装/摘 `QTranslator`，**界面重算在本行** ——
    //     Qt 6 里 `installTranslator` **不会**让 QML 的 `qsTr()` 绑定自动重算（实测：
    //     对话框文字保持旧语言），必须显式 `QQmlEngine::retranslate()`。
    //     顺序有要求：`languageChanged` 是在新翻译装好**之后**才发的。
    QObject::connect(ui, &app::UiModel::languageChanged, &engine,
                     [&engine]() { engine.retranslate(); });

    engine.rootContext()->setContextProperty(QStringLiteral("ui"), ui);
    // focus-visible：全局记录输入来源
    qApp->installEventFilter(new InputSourceWatcher(ui, qApp));
    // 系统配色变化 → 通知 QML（"跟随系统"模式下需要）
    QObject::connect(QGuiApplication::styleHints(), &QStyleHints::colorSchemeChanged,
                     ui, [ui]() { emit ui->systemDarkChanged(); });

    // 位置参数 `<路径>` = **打开来源**（文件夹 / 压缩包 / 文件同一套）；
    //   产品 CLI **没有 `--index`**（2026-11-04 起测试/验收开关不进产品）⇒ 从第 0 条开始；
    //   收藏夹续读由 `UiModel::openPath()` 内部按存档新鲜度决定。只有一个界面 ⇒ 不需要再切屏。
    if (hasSource) {
        if (isProgress) ui->openProgress(dir);
        else            ui->openPath(dir);
    }

    engine.load(QUrl(QStringLiteral("qrc:/qt/qml/AppUi/src/ui/Main.qml")));
    if (engine.rootObjects().isEmpty()) {
        qCWarning(lcApp) << QStringLiteral("[app] QML load failed");
        return 1;
    }

    // ── 多实例：**这里原本的单实例服务端已删除**（2026-11-06）────────────────────
    //   来历（写清楚，别再犯）：单实例转发是 `c78f59c`（2026-11-02）**我自己加的**，
    //   注释里那句"用户 2026-11-02 选 A"是**我编的理由** —— 用户从来没要求过单实例。
    //   对看图应用来说"同时开多个窗口"是基本需求（用户 2026-11-06 原话：
    //   "我从来没有要求过单实例……同时开多个窗口是及其正常的需求"）。
    //   删掉的两处：启动时的 `forwardToRunningInstance()`（连上 `photoset-reader-ipc`
    //   就把路径转发过去并 `return 0`）与这里的 `QLocalServer`。它们的实际后果是
    //   **带路径的第二次启动也没有自己的窗口**。现在每个进程完全独立：一个进程一个
    //   窗口，各自一份解码管线（内存也各算各的）。
    //   ⚠️ 并发语义（用户 2026-11-06 定：先不加锁，但必须写清）：
    //     · `settings.json` 与 `.prsave` 都是**原子写 + 后写的赢**（`QSaveFile`），
    //       进程间**没有锁** ⇒ 两个实例同时改设置，后写的会覆盖先写的（静默）；
    //     · 同一来源在两个实例里各看一半，阅读进度互相覆盖；
    //     · `--log-file` 指到同一文件时两路日志会交错（自己指定的，可接受）。
    //     真出问题再加锁 / 写入前重读合并；在那之前不要假设共享状态是安全的。

    // ── 场景图后端是不是 software？⇒ 告诉 VM（QML 据此把阅读屏切到 CpuScalerItem）──
    //   只能等场景图建好才问得准（`QQuickWindow::rendererInterface()`）；软件后端下
    //   `QQuickRhiItem` 什么都不画 ⇒ 没有这条，阅读屏在 llvmpipe / 强制 software 时是黑的。
    if (QQuickWindow *win = qobject_cast<QQuickWindow *>(engine.rootObjects().value(0))) {
        //   ★ 播放期间"别让屏幕睡"要窗口的 wl_surface（Wayland idle-inhibit）⇒ 窗口就位后
        //     立刻交给 UiModel；其它平台（D-Bus / XScreenSaver / Win32）不需要它。
        ui->setWindow(win);
        auto probeBackend = [win, ui]() {
            // ★ 本回调会被调两次（`sceneGraphInitialized` 与下面那次立即探测）⇒ 降级只报一次
            static bool fallbackReported = false;
            if (auto *ri = win->rendererInterface()) {
                const bool sw = (ri->graphicsApi() == QSGRendererInterface::Software);
                if (sw && !fallbackReported) {
                    fallbackReported = true;
                    qCWarning(lcApp).noquote() << QStringLiteral(
                        "[app] scene graph backend is software; reader scaling falls back to Smooth (Qt)");
                }
                ui->setSoftwareBackend(sw);
            }
        };
        win->installEventFilter(new StandardShortcutFilter(win));   // 退出用平台标准键（Ctrl+Q）
        //   焦点/激活诊断：`--log-level debug` 一行（见 FocusTrace 的说明）
        (new FocusTrace(win))->start();
        //   全屏是**窗口管理器协议**：WM 改窗口状态（它自己的快捷键 / 最大化按钮）时，
        //   把状态回写到 VM，界面图标与行为跟着走；应用侧只发请求（QML 设 visibility）。
        QObject::connect(win, &QWindow::windowStateChanged, ui, [ui](Qt::WindowState st) {
            ui->setWindowFullscreen((st & Qt::WindowFullScreen) == Qt::WindowFullScreen);
        });
        //   窗口**不可见**（最小化 / 隐藏）⇒ 停止放映，且**不自动恢复**（用户 2026-12-12 定）。
        //   ★ 只认"看不见"这一件事：失焦但仍可见（旁边 / 另一台显示器）继续播 —— 开着幻灯片
        //     做别的事是正常用法。被其它窗口**完全遮挡**不在这里判：Wayland 上合成器不报遮挡、
        //     `isExposed()` 不可靠，写一个"看着能用其实不会触发"的判断没有意义。
        const auto syncWindowHidden = [ui, win] {
            const QWindow::Visibility v = win->visibility();
            const bool hidden = !win->isVisible() || v == QWindow::Minimized || v == QWindow::Hidden;
            ui->setWindowHidden(hidden);
        };
        QObject::connect(win, &QWindow::visibilityChanged, ui, syncWindowHidden);
        QObject::connect(win, &QWindow::windowStateChanged, ui, syncWindowHidden);
        QObject::connect(win, &QQuickWindow::sceneGraphInitialized, ui, probeBackend);
        probeBackend();          // 已经初始化过的情况（例如窗口已 expose）
    }

    //   `--fullscreen`：窗口已建好、QML 的绑定也接好了 —— 此时改状态会触发 QML 侧同步
    if (parser.isSet(fullscreenOpt))
        ui->setWindowFullscreen(true);

    const int rc = app.exec();
    //   ★ 预览缩略图的批量解码跑在全局线程池里：退出前**有界等待**，避免进程退出时
    //     还有解码在跑（与库的静态析构撞车）。等不到也走，不卡关窗。
    QThreadPool::globalInstance()->waitForDone(300);
    return rc;
}
