#include "testsupport.h"

// ══ UI 契约（`ib-test-ui`）══════════════════════════════════════════════════
//   为什么需要这一套（2026-11-06）：解码/渲染都有测试，**QML 一行覆盖都没有**，
//   于是"`RectangularShadow` 不是类型"、"tooltip 在缩放窗口里压住按钮并抢指针"这类
//   纯 UI 事故只能靠人眼发现。
//
//   这里钉两条**产品契约**：
//   ① `Main.qml` 能在**没有显示器**的环境里加载，且**零 QML 警告**
//      （import 写错 / 类型不存在 / 属性绑定失败 都会在这里红）；
//   ② `HintBubble` 的两个硬要求：
//      · `popupType == Popup.Item` —— 不是独立表面 ⇒ **结构上不可能抢指针**
//        （默认的 Window 在 Wayland 上是 xdg_popup，带 grab，会让底栏悬停抖动死循环）；
//      · 气泡落在目标**上方**、**不与目标矩形相交**、间距为正（只缩不放、不压按钮）。
//        这条正是 DPI/缩放事故的回归：旧实现混用 `win.width` 与 `mapToItem(contentItem)`
//        两个坐标空间，在 dpr≠1 的窗口里把气泡算到按钮上。
//
//   `QT_SCALE_FACTOR` 由 ctest 的 ENVIRONMENT 轮流注入（1.0 / 1.35），
//   ⇒ 同一个二进制会把"缩放 1"和"缩放 1.35"两条都跑一遍。

#include "canvassource.h"
#include "gpuscaleritem.h"
#include "uimodel.h"
#include "previewprovider.h"

#include <QEventLoop>
#include <QKeySequence>
#include <QFile>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QDir>
#include <QSignalSpy>
#include <QTest>
#include <QUrl>
#include <progressfile.h>
#include <sequence.h>
#include <viewermodel.h>
#include <QQuickWindow>
#include <QStandardPaths>
#include <QTimer>
#include <QtTest/qtestwheel.h>

namespace {

//   ★ `QQmlApplicationEngine` 没有"累积警告"接口（Qt 6 移除了 `QQmlEngine::warnings`），
//     所以自己抓：只统计 **load 期间** 的 warning/critical。消息照旧转发给原来的处理器，
//     日志（`--log-file`）不受影响。
int             g_loadWarnings = 0;
QtMessageHandler g_prevHandler = nullptr;

void captureWarnings(QtMsgType type, const QMessageLogContext &ctx, const QString &msg)
{
    //   ★ 环境噪声**不算** QML 缺陷（2026-11-06 实测）：Windows 依赖树里的 Qt 没带
    //     `lib/fonts` 目录 ⇒ 一碰字体就报 "QFontDatabase: Cannot find font directory"。
    //     它跟"我们的 QML 写错了"毫无关系，Linux 上（fontconfig）也不会出现。
    const bool envNoise = msg.contains(QStringLiteral("QFontDatabase"));
    if (!envNoise && (type == QtWarningMsg || type == QtCriticalMsg || type == QtFatalMsg))
        ++g_loadWarnings;
    if (g_prevHandler) g_prevHandler(type, ctx, msg);
}

void spin(int ms)
{
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}

//   测试夹具：用 7z 把一张图打成 AES ZIP；缺 7z 时由调用方跳过。
QString makeEncryptedZip(const QString &sourceDir, const QString &imageName,
                         const QString &password, const QString &zipPath)
{
    const QString tool = QStandardPaths::findExecutable(QStringLiteral("7z"));
    if (tool.isEmpty()) return {};
    QProcess p;
    p.setWorkingDirectory(sourceDir);
    QStringList args{ QStringLiteral("a"), QStringLiteral("-tzip"),
                      QStringLiteral("-p%1").arg(password), QStringLiteral("-mem=AES256"),
                      zipPath, imageName, QStringLiteral("-y"), QStringLiteral("-bd") };
    p.start(tool, args);
    if (!p.waitForFinished(30000) || p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0)
        return {};
    return QFileInfo::exists(zipPath) ? zipPath : QString();
}

//   把气泡挂在 (x,y)、尺寸 targetW×targetH 的容器里，等它弹出，返回它的矩形（相对容器）
struct BubbleProbe
{
    bool     visible = false;
    int      type = -1;
    qreal    dpr = 0;
    int      windowsBefore = -1;   // 打开气泡**之前**进程里的顶层窗口数
    int      windowsAfter = -1;    // 打开之后
    QRectF   rect;
};

BubbleProbe probeBubble(QQmlEngine *engine, qreal scale)
{
    BubbleProbe out;
    QQuickWindow win;
    win.resize(int(800 * scale), int(600 * scale));
    win.show();
    //   ★ 记录真实的 dpr：ctest 用 `QT_SCALE_FACTOR=1.35` 跑第二遍，**必须证明这个
    //     环境变量真的生效** —— 否则"1.35 也过了"只是空话（offscreen 平台若忽略它，
    //     这条会红，我们立刻知道高 DPI 其实没被覆盖）。
    out.dpr = win.devicePixelRatio();

    QQmlComponent comp(engine, QUrl(QStringLiteral(
        "qrc:/qt/qml/AppUi/src/ui/components/HintBubble.qml")));
    QObject *obj = comp.create();
    if (!obj) return out;
    auto *bubble = qobject_cast<QQuickItem *>(obj);
    if (!bubble) return out;

    bubble->setParentItem(win.contentItem());
    //   模拟底栏里的一个 action 按钮：靠近窗口**下沿**，正是"放不下就翻上方"的场景
    const qreal w = 40 * scale;
    const qreal h = 40 * scale;
    bubble->setX(300 * scale);
    bubble->setY(win.height() - h - 10 * scale);
    bubble->setWidth(w);
    bubble->setHeight(h);
    bubble->setProperty("text", QStringLiteral("probe"));
    //   ★ 数 `allWindows()` 而不是 `topLevelWindows()`：`QQuickPopupWindow` 是**子窗口**
    //     （构造时给了 parent），不会进 topLevelWindows —— 用后者这条断言就是空的。
    out.windowsBefore = QGuiApplication::allWindows().size();
    bubble->setProperty("hovered", true);

    spin(1200);           // 500ms 延迟 + 余量

    out.visible = bubble->property("bubbleVisible").toBool();
    out.type = bubble->property("bubbleType").toInt();
    out.rect = bubble->property("bubbleRect").toRectF();
    //   ★ "没有抢指针"的**运行时证明**（2026-11-06）：
    //     Qt 只在 `usePopupWindow()` 为真时才 new `QQuickPopupWindow`
    //     （qquickpopup.cpp:1207 `adjustPopupItemParentAndWindow()`），而窗口 =
    //     Wayland surface = xdg_popup = 合成器给的隐式 grab。所以"气泡打开后
    //     **顶层窗口数没变**"等价于"没有多出表面"，也就等价于"没有 grab 的通路"。
    //     旧实现（Popup.Window）这一条会红：打开后多一个 QQuickPopupWindow。
    out.windowsAfter = QGuiApplication::allWindows().size();
    return out;
}

}  // namespace

int main(int argc, char *argv[])
{
    return testsupport::suiteMain(argc, argv, [] {
        testsupport::Check check(QStringLiteral("uitest"));

        testsupport::TempFixture tmp;
        if (!tmp.isValid()) {
            return testsupport::skip(QStringLiteral("uitest"),
                                     QStringLiteral("临时目录建不出来"));
        }
        tmp.useSettingsFile();          // 绝不碰用户真配置

        //   ── ① Main.qml 加载（无显示器）+ 零警告 ───────────────────────────
        app::UiModel ui;
        const int fontId = QFontDatabase::addApplicationFont(
            QStringLiteral(":/assets/fonts/materialdesignicons-webfont.ttf"));
        const QString fontFamily = QFontDatabase::applicationFontFamilies(fontId).value(0);

        QQmlApplicationEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("iconFont"), fontFamily);
        engine.rootContext()->setContextProperty(QStringLiteral("ui"), &ui);

        g_loadWarnings = 0;
        g_prevHandler = qInstallMessageHandler(captureWarnings);
        engine.load(QUrl(QStringLiteral("qrc:/qt/qml/AppUi/src/ui/Main.qml")));
        qInstallMessageHandler(g_prevHandler);
        g_prevHandler = nullptr;

        check(!engine.rootObjects().isEmpty(),
              QStringLiteral("① Main.qml 在离屏环境里加载成功"));
        check(g_loadWarnings == 0,
              QStringLiteral("① 加载零 QML 警告（实际 %1 条，见日志）").arg(g_loadWarnings));
        check(qobject_cast<QQuickWindow *>(engine.rootObjects().value(0)) != nullptr,
              QStringLiteral("① 根对象是 QQuickWindow"));

        //   ── ① 画布组件：**没有来源时**也必须开混合 ──────────────────────────
        //     2026-12-10 用户报"空窗口渲染不正常"：画布没画到的地方是**透明**的
        //     （`renderCanvas` 把颜色缓冲 clear 成 0,0,0,0）；混合关着时那张透明纹理
        //     被当成**不透明黑**合成上去 ⇒ 铺满窗口的画布把 `Theme.bgBase` 盖成纯黑。
        //     以前只在 `setCanvasSource()` 里开，而它开头 `if (o == m_sourceObj) return`
        //     ⇒ 空窗口（`canvasSource` 一直是 null）永远走不到那一行。这条钉的是默认值。
        {
            GpuScalerItem item;
            check(item.alphaBlending(),
                  QStringLiteral("① ★ 没有来源的画布也开混合（关着 ⇒ 整窗纯黑，2026-12-10 用户报）"));
        }

        //   ── ② HintBubble：不抢指针（Popup.Item）+ 位置在目标上方 ──────────
        const BubbleProbe b = probeBubble(&engine, 1.0);
        //   ★ 前提检查（避免"高 DPI 其实没被测到"的假绿）：环境给了 `QT_SCALE_FACTOR`
        //     就必须真的看到 dpr > 1；没给就必须是 1。
        const QString wantScale = qEnvironmentVariable("QT_SCALE_FACTOR");
        check(b.dpr > 0 && (wantScale.isEmpty() ? qFuzzyCompare(b.dpr, 1.0) : b.dpr > 1.1),
              QStringLiteral("② 缩放环境真的生效（QT_SCALE_FACTOR=%1，dpr=%2）")
                  .arg(wantScale.isEmpty() ? QStringLiteral("(未设)") : wantScale).arg(b.dpr));
        check(b.visible, QStringLiteral("② 悬停 500ms 后气泡真的弹出来"));
        //   Popup.Item == 0：不是独立表面 ⇒ 没有 grab ⇒ 不可能抢指针
        check(b.type == 0,
              QStringLiteral("② ★ popupType 必须是 Item（实际 %1；Window/Native 会抢指针）")
                  .arg(b.type));
        //   ★ 上面那条只是"我们写了 Item"，这一条才是 Qt 真的没建窗口：
        //     窗口数变多 ⇒ 多了一个 Wayland surface ⇒ 那颗炸弹又回来了。
        check(b.windowsBefore > 0 && b.windowsAfter == b.windowsBefore,
              QStringLiteral("② ★ 打开气泡**没有多出窗口**（前 %1 / 后 %2；多出即有新表面 = 有 grab 风险）")
                  .arg(b.windowsBefore).arg(b.windowsAfter));        //   容器坐标里 y=0 是目标顶边 ⇒ "在上方"等价于 bottom <= 0，且不能远得离谱
        check(b.visible && b.rect.bottom() <= 0.5,
              QStringLiteral("② ★ 气泡在目标**上方**（bottom=%1）").arg(b.rect.bottom()));
        check(b.visible && b.rect.bottom() > -200,
              QStringLiteral("② 气泡没被算到天上（bottom=%1）").arg(b.rect.bottom()));
        check(b.visible && !b.rect.intersects(QRectF(0, 0, 40, 40)),
              QStringLiteral("② ★ 气泡**不与目标矩形相交**（rect=%1,%2 %3x%4）")
                  .arg(b.rect.x()).arg(b.rect.y()).arg(b.rect.width()).arg(b.rect.height()));

        //   ── ③ 键盘：**合成按键必须真的驱动界面**（2026-11-07 用户报"快捷键全部失效"）──
                //   A 快捷键不再看焦点；这里仍保留进程内按键动作检查，并检查
                //   面板捕获的显式开关。真实窗口前台/焦点路径由真机测试覆盖。
        {
            QQuickWindow *win = qobject_cast<QQuickWindow *>(engine.rootObjects().value(0));
            const QString src = tmp.filePath(QStringLiteral("keys"));
            QDir().mkpath(src);
            for (int i = 0; i < 3; ++i) {
                QImage img(400, 600, QImage::Format_RGB32);
                img.fill(QColor(40 + i * 60, 90, 160));
                img.save(src + QStringLiteral("/k%1.png").arg(i + 1), "PNG");
            }
            ui.openPath(QUrl::fromLocalFile(src));
            auto viewer = [&]() { return qobject_cast<fetch::ViewerModel *>(ui.viewer()); };
            const bool opened = testsupport::waitFor(
                [&] { return viewer() != nullptr && viewer()->totalPages() >= 3; }, 20000);
            testsupport::waitFor([]{ return false; }, 500);      // 让第一帧落定（焦点链建好）
            check(opened, QStringLiteral("③ 夹具：三张图打开成功"));

            if (opened && win && viewer()) {
                win->requestActivate();
                const bool activated = testsupport::waitFor([&] { return win->isActive(); }, 5000);
                check(activated, QStringLiteral("③ 窗口成为活动窗口（键盘焦点的前提）"));

                //   ★ A 系统的两条闸门分开验（2026-11-07）：
                //     ①**规则**：焦点为空/在视图子树里 ⇒ `enabled`；焦点在面板里 ⇒ 不 enabled；
                //     ②**动作**：`run(key)` 真的驱动 UiModel。
                //     不在这里断言"合成按键能触发 Shortcut"—— 离屏平台插件下 `QTest::keyClick`
                //     不经过 Qt 的 shortcut map（实测不触发），把它写进断言只会变成假覆盖；
                //     真实键盘路径由真机手工/后续 L2 输入工具覆盖。
                QObject *sc = win->findChild<QObject *>(QStringLiteral("appShortcuts"));
                check(sc != nullptr, QStringLiteral("③ 找到 AppShortcuts（A 系统）"));

                if (sc) {
                    check(sc->property("active").toBool(),
                          QStringLiteral("③ ★ 无面板捕获时 A 启用（与焦点无关）"));

                    const int before = viewer()->currentPage();
                    const bool ran = QMetaObject::invokeMethod(sc, "run",
                                                              Q_ARG(QVariant, int(Qt::Key_Right)));
                    const bool moved = testsupport::waitFor(
                        [&] { return viewer()->currentPage() > before; }, 3000);
                    check(ran && moved,
                          QStringLiteral("③ ★ → 的动作真的翻页（%1 → %2）")
                              .arg(before).arg(viewer()->currentPage()));

                    const bool playingBefore = viewer()->playing();
                    QMetaObject::invokeMethod(sc, "run", Q_ARG(QVariant, int(Qt::Key_Space)));
                    check(testsupport::waitFor([&] { return viewer()->playing() != playingBefore; }, 3000),
                          QStringLiteral("③ ★ 空格的动作真的切换播放/暂停"));

                    //   把焦点交给面板（这里用设置对话框当代表）：A 必须整体让路
                    QObject *settings = win->findChild<QObject *>(QStringLiteral("settingsDialog"));
                    if (settings) {
                        ui.setTileRender(false);          // 夹具：分块渲染关，验证该项不再联动禁用
                        const bool openedDlg = QMetaObject::invokeMethod(settings, "open");
                        testsupport::waitFor([&] { return settings->property("opened").toBool(); }, 3000);
                        check(openedDlg && sc->property("keyboardCaptured").toBool()
                              && !sc->property("active").toBool(),
                              QStringLiteral("③ ★ 面板打开（显式捕获键盘）⇒ A 整体禁用"));
                        QObject *revealSwitch = win->findChild<QObject *>(
                            QStringLiteral("revealTilesSwitch"));
                        check(revealSwitch != nullptr,
                              QStringLiteral("③ ★ 设置页可定位到「分块到达即显示」开关"));
                        if (revealSwitch) {
                            check(revealSwitch->property("enabled").toBool(),
                                  QStringLiteral("③ ★ 分块渲染关时该开关仍可操作（不再联动禁用）"));
                        }
                        QMetaObject::invokeMethod(settings, "close");
                        check(testsupport::waitFor([&] { return sc->property("active").toBool(); }, 3000),
                              QStringLiteral("③ ★ 面板关闭 ⇒ A 恢复"));
                    }

                    //   页模式：滚轮向下 = 下一页、向上 = 上一页（2026-12-29 用户要求）。
                    //   放在播放测试与设置面板之后：此时停播、当前页也已稳定，
                    //   不会把"滚轮翻到最后一页"误当成播放停止。
                    testsupport::waitFor([&] { return !viewer()->playing(); }, 3000);
                    const int beforeWheel = viewer()->currentPage();
                    QTest::wheelEvent(win,
                                     QPointF(win->width() / 2.0, win->height() / 2.0),
                                     QPoint(0, -120));
                    const bool movedNext = testsupport::waitFor(
                        [&] { return viewer()->currentPage() > beforeWheel; }, 3000);
                    const int afterWheel = viewer()->currentPage();
                    check(movedNext,
                          QStringLiteral("③ ★ 普通模式滚轮向下翻到下一页（%1 → %2）")
                              .arg(beforeWheel).arg(afterWheel));
                    if (movedNext) {
                        QTest::wheelEvent(win,
                                         QPointF(win->width() / 2.0, win->height() / 2.0),
                                         QPoint(0, 120));
                        check(testsupport::waitFor(
                                  [&] { return viewer()->currentPage() < afterWheel; }, 3000),
                              QStringLiteral("③ ★ 普通模式滚轮向上翻回上一页（%1 → %2）")
                                  .arg(afterWheel).arg(viewer()->currentPage()));
                    }
                }
            }
        }

        //   ── ⑬ 播放中「鼠标静止 ⇒ 隐藏指针」：**应用层**必须真的接上 ────────────
        //   2026-12-12 用户报"播放时指针从不隐藏、浮层倒是收起了"。
        //   状态层（`cursorHidden` / 2.5 s 空闲计时）一直是对的，坏的是应用层：
        //   让指针消失 = 某个 `MouseArea` 的 `cursorShape` 绑到 `Qt.BlankCursor`。
        //   统一画布重构（两块画布并成一块）时，那条绑定跟着旧覆盖层一起被删了。
        //   这条直接读交互层的属性，不需要真指针、不截图：
        //     · `hoverEnabled` —— 不按键的移动也要送到 `onPositionChanged`，
        //       否则指针藏起来后摇鼠标唤不回来（同一个重构里一起丢的）；
        //     · `cursorShape`  —— `cursorHidden` 为真 ⇒ BlankCursor，为假 ⇒ 开手（可拖）。
        {
            QQuickWindow *win = qobject_cast<QQuickWindow *>(engine.rootObjects().value(0));
            QQuickItem *input = win ? win->findChild<QQuickItem *>(QStringLiteral("canvasInput")) : nullptr;
            QQuickItem *fullscreen = win ? win->findChild<QQuickItem *>(QStringLiteral("fullscreenView")) : nullptr;
            check(input && fullscreen, QStringLiteral("⑬ 找到画布交互层与全屏根项"));
            if (input && fullscreen) {
                check(input->property("hoverEnabled").toBool(),
                      QStringLiteral("⑬ ★ 交互层 hoverEnabled（否则不按键的移动唤不醒指针）"));
                fullscreen->setProperty("cursorHidden", true);
                check(input->property("cursorShape").toInt() == int(Qt::BlankCursor),
                      QStringLiteral("⑬ ★ cursorHidden ⇒ 指针 BlankCursor（实际 %1；Qt::BlankCursor=10）")
                          .arg(input->property("cursorShape").toInt()));
                fullscreen->setProperty("cursorHidden", false);
                check(input->property("cursorShape").toInt() == int(Qt::OpenHandCursor),
                      QStringLiteral("⑬ ★ 唤醒 ⇒ 指针立刻恢复（实际 %1）")
                          .arg(input->property("cursorShape").toInt()));
            }
        }

        //   ── ⑥ 右键菜单二级菜单的键盘导航（用户 2026-11-07）──────────────────
        //   以前二级面板**只有鼠标**（`subColumn` 里没有任何 Keys）。契约：
        //     Enter/Right 在主列的"带二级"行上 ⇒ 展开**并进入**二级；
        //     ↑/↓ 在二级里移动；Enter 选中 ⇒ `subItemTriggered(row, sub)`。
        {
            QQuickWindow *win = qobject_cast<QQuickWindow *>(engine.rootObjects().value(0));
            QQmlComponent comp(&engine);
            comp.setData(R"(
                import QtQuick
                import AppUi
                PopupMenu {
                    id: probe
                    items: [
                        { text: "Plain", action: "plain" },
                        { text: "Level", submenu: [
                            { label: "one", value: 1 },
                            { label: "two", value: 2 }
                        ] }
                    ]
                }
            )", QUrl(QStringLiteral("qrc:/inline/SubmenuProbe.qml")));
            QObject *menu = comp.create();
            check(menu != nullptr, QStringLiteral("⑥ 二级菜单夹具创建成功"));
            if (menu && win) {
                menu->setProperty("parent", QVariant::fromValue<QObject *>(win->contentItem()));
                QSignalSpy spy(menu, SIGNAL(subItemTriggered(int,int)));
                const bool opened = QMetaObject::invokeMethod(menu, "open");
                testsupport::waitFor([]{ return false; }, 300);

                //   Enter 在带二级的行上 ⇒ 进入二级，高亮第 0 项
                menu->setProperty("currentIndex", 1);
                QMetaObject::invokeMethod(menu, "activateCurrent");
                testsupport::waitFor([]{ return false; }, 120);
                check(opened && menu->property("subRow").toInt() == 1
                          && menu->property("subIndex").toInt() == 0,
                      QStringLiteral("⑥ ★ Enter 展开并进入二级（subRow=%1 subIndex=%2）")
                          .arg(menu->property("subRow").toInt())
                          .arg(menu->property("subIndex").toInt()));

                //   ↓ 移动到第 1 项，Enter 选中
                QMetaObject::invokeMethod(menu, "moveSub", Q_ARG(QVariant, 1));
                check(menu->property("subIndex").toInt() == 1,
                      QStringLiteral("⑥ ★ ↓ 在二级里移动"));
                QMetaObject::invokeMethod(menu, "activateSub");
                testsupport::waitFor([]{ return false; }, 120);
                check(spy.count() == 1 && spy.at(0).at(0).toInt() == 1 && spy.at(0).at(1).toInt() == 1,
                      QStringLiteral("⑥ ★ Enter 选中二级项并发出 subItemTriggered(row=%1, sub=%2)")
                          .arg(spy.count() ? spy.at(0).at(0).toInt() : -1)
                          .arg(spy.count() ? spy.at(0).at(1).toInt() : -1));
                delete menu;
            }
        }

        //   ── ⑨ 收藏列表的「移除」必须真的接到确认框（用户 2026-11-07 报的 bug）──
        //   症状：点移除毫无反应。根因是外移确认框时 `FullscreenView` 里**漏了监听**
        //   （列表发 `removeRequested`、没人接）。这条把"接线"钉住：
        //   发一次信号 ⇒ 待删路径被记下、确认框被打开。
        {
            QQuickWindow *win = qobject_cast<QQuickWindow *>(engine.rootObjects().value(0));
            QObject *fav = win ? win->findChild<QObject *>(QStringLiteral("favoritesPopup")) : nullptr;
            QObject *dlg = win ? win->findChild<QObject *>(QStringLiteral("removeProgressDialog"))
                              : nullptr;
            check(fav != nullptr && dlg != nullptr,
                  QStringLiteral("⑨ 找到收藏浮层与移除确认框"));

            if (fav && dlg) {
                QMetaObject::invokeMethod(fav, "removeRequested",
                                          Q_ARG(QString, QStringLiteral("/tmp/x.prsave")),
                                          Q_ARG(QString, QStringLiteral("X")));
                const bool recorded = testsupport::waitFor(
                    [&] { return dlg->property("visible").toBool(); }, 3000);
                check(recorded, QStringLiteral("⑨ ★ 发出 removeRequested ⇒ 确认框被打开"));
                QMetaObject::invokeMethod(dlg, "close");
            }

            //   PopupPanel（非模态浮层）也必须走显式 KeyboardCapture，而不是靠焦点猜。
            QObject *scFav = win ? win->findChild<QObject *>(QStringLiteral("appShortcuts")) : nullptr;
            if (fav && scFav) {
                const bool openedFav = QMetaObject::invokeMethod(fav, "open");
                const bool capturedFav = openedFav && testsupport::waitFor(
                    [&] { return scFav->property("keyboardCaptured").toBool(); }, 3000);
                check(capturedFav,
                      QStringLiteral("⑨ ★ 收藏浮层打开 ⇒ A 快捷键显式捕获"));
                QMetaObject::invokeMethod(fav, "close");
                check(testsupport::waitFor(
                          [&] { return !scFav->property("keyboardCaptured").toBool(); }, 3000),
                      QStringLiteral("⑨ ★ 收藏浮层关闭 ⇒ A 快捷键恢复"));
            }
        }

        //   ── ⑩ 删除存档：两条入口都必须真的删文件（用户 2026-11-07 定的需求）──
        //   "收藏夹里存在这份存档"就是"已收藏"的判据 ⇒ 取消收藏 / 移除条目 = 删掉存档文件。
        {
            const QString dir = tmp.filePath(QStringLiteral("favsrc"));
            QDir().mkpath(dir);
            for (int i = 0; i < 3; ++i) {
                QImage img(300, 450, QImage::Format_RGB32);
                img.fill(QColor(200, 40 + i * 50, 90));
                img.save(dir + QStringLiteral("/f%1.png").arg(i + 1), "PNG");
            }
            ui.openPath(dir);
            auto vm10 = [&]() { return qobject_cast<fetch::ViewerModel *>(ui.viewer()); };
            const bool ready = testsupport::waitFor(
                [&] { return vm10() != nullptr && vm10()->totalPages() >= 3; }, 20000);
            check(ready, QStringLiteral("⑩ 夹具：来源就绪"));
            if (ready) {
                vm10()->jumpNow(1);
                testsupport::waitFor([]{ return false; }, 400);
                const QString fav = ui.effectiveFavoritesDir() + QLatin1Char('/')
                                    + progressfile::fileNameFor(progressfile::titleOf(dir), dir);
                const bool saved = ui.saveProgressToFavorites(false);
                check(saved && QFileInfo::exists(fav),
                      QStringLiteral("⑩ 存档已生成（%1）").arg(QFileInfo(fav).fileName()));
                //   ★ 保存完会**按新存档重新载入**：位置必须还在原地（不能跳回第一页），
                //     且星标此时是"已收藏"（载入的是收藏夹里那份，不再算冲突）。
                const bool stillThere = testsupport::waitFor(
                    [&] { return vm10() != nullptr && vm10()->currentPage() == 1; }, 20000);
                check(stillThere && ui.sourceFavorited() && !ui.favoriteDisabled(),
                      QStringLiteral("⑩ ★ 保存后按新存档重载：位置留在第 2 页、星标=已收藏"));

                //   ① 收藏列表入口
                const bool removed1 = ui.removeProgressFile(fav);
                check(removed1 && !QFileInfo::exists(fav),
                      QStringLiteral("⑩ ★ 列表「移除」⇒ 存档文件真的被删"));

                //   ② 主窗口 ★ 入口
                const bool saved2 = ui.saveProgressToFavorites(false);
                const bool removed2 = ui.removeFavorite();
                check(saved2 && removed2 && !QFileInfo::exists(fav),
                      QStringLiteral("⑩ ★ ★「取消收藏」⇒ 存档文件真的被删"));
                check(!ui.sourceFavorited(), QStringLiteral("⑩ 删完星标熄灭"));
            }
        }

        //   ── ⑪ 直接打开一份进度存档 = 同源不同进度的**逃生通道**（用户 2026-11-07）──
        //   收藏夹里有这个来源的存档（第 2 页），但用户明确打开另一份 `.prsave`（第 1 页）
        //   ⇒ 必须加载被打开的那份，不能被"收藏夹续读"劫持。
        {
            const QString dir = tmp.filePath(QStringLiteral("favsrc"));
            auto vm11 = [&]() { return qobject_cast<fetch::ViewerModel *>(ui.viewer()); };
            ui.openPath(dir);
            const bool ready = testsupport::waitFor(
                [&] { return vm11() != nullptr && vm11()->totalPages() >= 3; }, 20000);
            if (ready) {
                vm11()->jumpNow(1);                     // 收藏夹里那份记在"第 2 页"
                testsupport::waitFor([]{ return false; }, 400);
                ui.saveProgressToFavorites(false);

                //   另写一份"第 1 页"的存档到临时目录
                progressfile::Data d;
                d.meta.savedAt = QDateTime::currentSecsSinceEpoch();
                d.meta.title = QStringLiteral("esc");
                d.meta.sourcePath = QDir::cleanPath(dir);
                d.meta.sourceKind = Sequence::Kind::Folder;
                d.meta.sourceMtime = QFileInfo(dir).lastModified().toSecsSinceEpoch();
                d.meta.hidden = false;
                d.meta.depth = 5;
                d.meta.innerArchiveMaxMb = 512;
                d.meta.layout = 0;
                d.meta.chain = QStringList{ QStringLiteral("f1.png") };
                d.meta.page = 0;
                for (int i = 0; i < 3; ++i) {
                    Sequence::Row r;
                    r.ord = i;
                    r.kind = Sequence::Kind::Image;
                    r.label = QStringLiteral("f%1.png").arg(i + 1);
                    const QFileInfo fi(dir + QStringLiteral("/f%1.png").arg(i + 1));
                    r.size = fi.size();
                    r.mtime = fi.lastModified().toSecsSinceEpoch();
                    d.rows.append(r);
                }
                const QString other = tmp.filePath(QStringLiteral("esc.prsave"));
                QString err;
                const bool wrote = progressfile::write(other, d, &err);
                check(wrote, QStringLiteral("⑪ 夹具：另写一份第 1 页的存档（%1）").arg(err));

                if (wrote) {
                    ui.openPath(QUrl::fromLocalFile(other));
                    const bool first = testsupport::waitFor(
                        [&] { return vm11() != nullptr && vm11()->currentPage() == 0; }, 20000);
                    check(first, QStringLiteral("⑪ ★ 打开 .prsave ⇒ 用它的第 1 页，而不是收藏夹的第 2 页（当前 %1）")
                                     .arg(vm11() ? vm11()->currentPage() : -1));
                    //   ★ 用户 2026-11-07 定的体验：这时"收藏"必须**禁用**，并显示为**未收藏**，
                    //     tooltip 由 QML 换专门的文案（这里只钉模型侧的两个事实）。
                    check(ui.favoriteDisabled(), QStringLiteral("⑪ ★ 从进度存档打开 ⇒ 收藏禁用"));
                    check(!ui.sourceFavorited(), QStringLiteral("⑪ ★ 此时显示为「未收藏」"));
                    check(!ui.saveProgressToFavorites(false),
                          QStringLiteral("⑪ ★ 收藏入口被拒（不是只置灰按钮）"));

                    //   换回普通来源 ⇒ 恢复可用、星标重新按收藏夹判定
                    ui.openPath(dir);
                    const bool back = testsupport::waitFor(
                        [&] { return vm11() != nullptr && vm11()->totalPages() >= 3; }, 20000);
                    check(back && !ui.favoriteDisabled(),
                          QStringLiteral("⑪ ★ 回到普通来源 ⇒ 收藏恢复可用"));
                }
            }
        }

        //   ── ⑫ 来源**没被收藏过**时打开它的存档 ⇒ 收藏不能被禁用（2026-11-08 用户报的 bug）──
        //   旧判据："打开的文件路径 != 按来源算出来的规范名" ⇒ 任何非规范名的 `.prsave`
        //   都被当成"同源不同进度"，哪怕这个来源从来没收藏过（收藏被误禁用，tooltip 还说错）。
        {
            const QString dir = tmp.filePath(QStringLiteral("favsrc3"));
            QDir().mkpath(dir);
            for (int i = 0; i < 2; ++i) {
                QImage img(300, 450, QImage::Format_RGB32);
                img.fill(QColor(40, 90, 200 + i * 20));
                img.save(dir + QStringLiteral("/g%1.png").arg(i + 1), "PNG");
            }

            progressfile::Data d;
            d.meta.savedAt = QDateTime::currentSecsSinceEpoch();
            d.meta.title = QStringLiteral("free");
            d.meta.sourcePath = QDir::cleanPath(dir);
            d.meta.sourceKind = Sequence::Kind::Folder;
            d.meta.sourceMtime = QFileInfo(dir).lastModified().toSecsSinceEpoch();
            d.meta.hidden = false;
            d.meta.depth = 5;
            d.meta.innerArchiveMaxMb = 512;
            d.meta.layout = 0;
            d.meta.chain = QStringList{ QStringLiteral("g1.png") };
            d.meta.page = 0;
            for (int i = 0; i < 2; ++i) {
                Sequence::Row r;
                r.ord = i;
                r.kind = Sequence::Kind::Image;
                r.label = QStringLiteral("g%1.png").arg(i + 1);
                const QFileInfo fi(dir + QStringLiteral("/g%1.png").arg(i + 1));
                r.size = fi.size();
                r.mtime = fi.lastModified().toSecsSinceEpoch();
                d.rows.append(r);
            }
            const QString free = tmp.filePath(QStringLiteral("free.prsave"));
            QString err;
            const bool wrote = progressfile::write(free, d, &err);
            check(wrote, QStringLiteral("⑫ 夹具：写一份「没收藏过」的来源的存档（%1）").arg(err));

            if (wrote) {
                ui.openPath(QUrl::fromLocalFile(free));
                auto vm12 = [&]() { return qobject_cast<fetch::ViewerModel *>(ui.viewer()); };
                const bool opened = testsupport::waitFor(
                    [&] { return vm12() != nullptr && vm12()->totalPages() >= 2; }, 20000);
                check(opened, QStringLiteral("⑫ 打开该存档 ⇒ 来源就绪"));
                if (opened) {
                    check(!ui.favoriteDisabled(),
                          QStringLiteral("⑫ ★ 来源没被收藏 ⇒ 打开它的存档**不**禁用收藏"));
                    check(!ui.sourceFavorited(), QStringLiteral("⑫ 星标是「未收藏」"));

                    //   收藏入口必须真的能用（不是只把 ★ 点亮）：写进收藏目录后按新存档重载
                    const bool saved = ui.saveProgressToFavorites(false);
                    const QString fav = ui.effectiveFavoritesDir() + QLatin1Char('/')
                                        + progressfile::fileNameFor(progressfile::titleOf(dir), dir);
                    check(saved && QFileInfo::exists(fav),
                          QStringLiteral("⑫ ★ 可以收藏（收藏目录里生成了存档）"));
                    const bool after = testsupport::waitFor(
                        [&] { return ui.sourceFavorited() && !ui.favoriteDisabled(); }, 20000);
                    check(after, QStringLiteral("⑫ ★ 收藏后星标=已收藏，且**仍不**判冲突"));

                    ui.removeFavorite();          // 收尾：别把这份存档留给后面的用例
                }
            }
        }

        //   ── ⑧ 收藏夹里已有的文件夹 ⇒ 打开时直接续读（不重新扫描）────────────
        //   用户 2026-11-07：拖回一个在收藏夹里的文件夹，应该回到上次的位置。
        //   判据：收藏夹存档里的 `sourceMtime` 与目录 mtime 一致 ⇒ 认为"没变"。
        {
            const QString dir = tmp.filePath(QStringLiteral("favsrc"));
            QDir().mkpath(dir);
            for (int i = 0; i < 3; ++i) {
                QImage img(300, 450, QImage::Format_RGB32);
                img.fill(QColor(200, 40 + i * 50, 90));
                img.save(dir + QStringLiteral("/f%1.png").arg(i + 1), "PNG");
            }
            ui.openPath(dir);
            auto vm = [&]() { return qobject_cast<fetch::ViewerModel *>(ui.viewer()); };
            const bool opened = testsupport::waitFor(
                [&] { return vm() != nullptr && vm()->totalPages() >= 3; }, 20000);
            check(opened, QStringLiteral("⑧ 夹具：三张图打开成功"));

            if (opened) {
                vm()->jumpNow(2);                     // 走到第 3 页
                testsupport::waitFor([&] { return vm()->currentPage() == 2; }, 3000);
                const bool saved = ui.saveProgressToFavorites(false);
                check(saved, QStringLiteral("⑧ 存进收藏夹"));

                //   目录 mtime 会被"写存档"本身改吗？不会（存档写在收藏目录里）。
                //   这里等 1.1 s 再重开，确保 mtime 比较不是偶然省过的。
                testsupport::waitFor([]{ return false; }, 1100);
                ui.openPath(QStringLiteral("/"));    // 换到无关来源
                ui.openPath(dir);                    // ★ 重新打开同一个文件夹
                const bool resumed = testsupport::waitFor(
                    [&] { return vm() != nullptr && vm()->currentPage() == 2; }, 20000);
                check(resumed, QStringLiteral("⑧ ★ 打开收藏夹里的文件夹 ⇒ 续读到第 3 页（当前 %1）")
                                   .arg(vm() ? vm()->currentPage() : -1));
            }
        }

        //   ── ⑦ 拖放 `.prsave` 必须打开进度文件，而不是把它当图片解码 ────────────
        //   用户 2026-11-07 报的 bug：拖进窗口走的是 `UiModel::openPath()`，而 `.prsave`
        //   的分流只在 `main.cpp`（命令行/双击）里 ⇒ 拖放会把进度文件丢进图片解码链。
        //   现在分流统一放在 `openPath()` 里。这里写一份**真的**进度文件再拖进来验。
        {
            QQuickWindow *win = qobject_cast<QQuickWindow *>(engine.rootObjects().value(0));
            Q_UNUSED(win);
            const QString src = tmp.filePath(QStringLiteral("keys"));   // ③ 建的三张 PNG
            progressfile::Data d;
            d.meta.savedAt = QDateTime::currentSecsSinceEpoch();
            d.meta.title = QStringLiteral("keys");
            d.meta.sourcePath = QDir::cleanPath(src);
            d.meta.sourceKind = Sequence::Kind::Folder;
            d.meta.sourceMtime = QFileInfo(src).lastModified().toSecsSinceEpoch();
            d.meta.hidden = false;
            d.meta.depth = 5;
            d.meta.innerArchiveMaxMb = 512;
            d.meta.layout = 0;
            d.meta.chain = QStringList{ QStringLiteral("k1.png") };
            d.meta.page = 1;
            for (int i = 0; i < 3; ++i) {
                Sequence::Row r;
                r.ord = i;
                r.kind = Sequence::Kind::Image;
                r.label = QStringLiteral("k%1.png").arg(i + 1);
                const QFileInfo fi(src + QStringLiteral("/k%1.png").arg(i + 1));
                r.size = fi.size();
                r.mtime = fi.lastModified().toSecsSinceEpoch();
                d.rows.append(r);
            }
            const QString prsave = tmp.filePath(QStringLiteral("drop-test.prsave"));
            QString err;
            const bool wrote = progressfile::write(prsave, d, &err);
            check(wrote, QStringLiteral("⑦ 夹具：写出一份真的进度文件 %1").arg(err));

            if (wrote) {
                ui.openPath(QStringLiteral("/"));            // 先换到无关来源
                ui.openPath(QUrl::fromLocalFile(prsave));    // ★ 模拟拖放
                const bool opened = testsupport::waitFor(
                    [&] { return qobject_cast<fetch::ViewerModel *>(ui.viewer()) != nullptr
                                 && qobject_cast<fetch::ViewerModel *>(ui.viewer())->totalPages() >= 3; },
                    20000);
                check(opened, QStringLiteral("⑦ ★ 拖入 .prsave ⇒ 打开的是进度文件里的来源（3 页）"));
            }
        }

        //   ── ⑤ 快捷键清单一致性（2026-11-07）──────────────────────────────
        //   ★ 清单（`ShortcutCatalog.qml`）同时驱动"行为"和"设置页的说明"，
        //     所以要钉住"清单条目数 == 实际创建出来的 Shortcut 数"；
        //     否则哪天少实例化一条，说明里写着、按下去却没有 —— 正是 `[`/`]` 那样漂移。
        {
            QQuickWindow *win = qobject_cast<QQuickWindow *>(engine.rootObjects().value(0));
            QObject *sc = win ? win->findChild<QObject *>(QStringLiteral("appShortcuts")) : nullptr;
            if (sc) {
                int created = 0;
                const QList<QObject *> kids = sc->findChildren<QObject *>();
                for (QObject *o : kids) {
                    if (QString::fromLatin1(o->metaObject()->className())
                            .contains(QStringLiteral("Shortcut")))
                        ++created;
                }
                //   ★ 期望值 = `bindings` 的长度（条漫变体各多一条），不是清单条目数；
                //     同时钉住"清单非空"，避免两边都是 0 的假绿。
                const int expected = sc->property("bindingCount").toInt();
                const int catalog  = sc->property("catalogSize").toInt();
                check(catalog > 0 && expected >= catalog && created == expected,
                      QStringLiteral("⑤ ★ 清单 %1 条 / 绑定 %2 条 == 实际创建 %3 个 Shortcut")
                          .arg(catalog).arg(expected).arg(created));

                //   ★★ 2026-12-09 用户报"条漫里 OSD 快捷键无效"：清单没给 `I` 写 `wtSeq`，
                //     绑定被写成"只在页模式生效" ⇒ 条漫下没有任何 enabled 的 Shortcut 能触发它
                //     （`run()` 的条漫分支里明明有 `I`）。现在"没写 wtSeq" = **两种模式共用**，
                //     这里钉住"两种模式下都恰好有 1 条可用"。
                const auto enabledFor = [sc](const QString &seq) {
                    int n = 0;
                    for (QObject *o : sc->findChildren<QObject *>()) {
                        if (!QString::fromLatin1(o->metaObject()->className())
                                 .contains(QStringLiteral("Shortcut")))
                            continue;
                        const auto ks = o->property("sequence").value<QKeySequence>();
                        if (ks.toString(QKeySequence::PortableText) != seq) continue;
                        if (o->property("enabled").toBool()) ++n;
                    }
                    return n;
                };
                auto *vm = qobject_cast<fetch::ViewerModel *>(ui.viewer());
                check(vm != nullptr && enabledFor(QStringLiteral("I")) == 1,
                      QStringLiteral("⑤ OSD 键（I）在页模式可用"));
                if (vm) {
                    vm->setWebtoon(true);
                    QCoreApplication::processEvents();
                    check(enabledFor(QStringLiteral("I")) == 1,
                          QStringLiteral("⑤ ★ OSD 键（I）在**条漫**里同样可用（2026-12-09 修）"));
                    check(enabledFor(QStringLiteral("[")) == 1,
                          QStringLiteral("⑤ 条漫里 `[` 可用（自动滚动加速）"));
                    check(enabledFor(QStringLiteral("Left")) == 1,
                          QStringLiteral("⑤ 条漫里 ← 可用（上一条）"));
                    //   端到端：真的按一次 `I` ⇒ OSD 必须翻转（不只是"绑定 enabled"）
                    const bool osdBefore = vm->osdVisible();
                    QVariant ret;
                    const bool invoked = QMetaObject::invokeMethod(
                        sc, "run", Q_RETURN_ARG(QVariant, ret),
                        Q_ARG(QVariant, QVariant(int(Qt::Key_I))));
                    check(invoked && ret.toBool() && vm->osdVisible() != osdBefore,
                          QStringLiteral("⑤ ★ 条漫里按 I ⇒ OSD 真的翻转"));
                    vm->setWebtoon(false);
                    QCoreApplication::processEvents();
                    check(enabledFor(QStringLiteral("I")) == 1,
                          QStringLiteral("⑤ 退回页模式后 OSD 键仍可用"));
                }
            }
        }

        //   ── ④ 面板分类契约（2026-11-07）────────────────────────────────
        //   ★ 断言**整窗所有 Popup 都是 `popupType: Item`**（不点名任何面板）：
        //     独立表面（Window/Native）会带隐式 grab，并让键盘焦点跑到另一个 surface 上
        //     —— 那正是"快捷键/焦点"这一串问题的来源。
        {
            QQuickWindow *win = qobject_cast<QQuickWindow *>(engine.rootObjects().value(0));
            int popups = 0;
            int notItem = 0;
            if (win) {
                const QList<QObject *> all = win->findChildren<QObject *>();
                for (QObject *o : all) {
                    const QMetaObject *mo = o->metaObject();
                    if (mo->indexOfProperty("popupType") < 0)
                        continue;                       // 不是 Popup
                    ++popups;
                    if (o->property("popupType").toInt() != 0) {
                        ++notItem;
                        qInfo().noquote() << QStringLiteral("[uitest]   非 Item 型的 popup: %1")
                                                 .arg(QString::fromLatin1(mo->className()));
                    }
                }
            }
            check(popups >= 6 && notItem == 0,
                  QStringLiteral("④ ★ 窗口内 %1 个 Popup 全是 Item 型（0 = 都新建了表面）")
                      .arg(notItem));
        }

        //   ── ⑤ 时间轴预览：无法识别的图也要有占位（用户 2026-11-28）───────────
        //   真机反馈"进度预览上空白"。用**真实 provider** 钉三态（与查看屏同一条链
        //   `imageread::imageScaled(..., &hasBytes)`，别在这里另写一套判断）：
        //     · 坏图（有字节、解不出）⇒ **占位**；
        //     · 0 字节 / 读不出的文件（**路径还在**）⇒ 同样**占位**（不许留白）；
        //     · 缺图（路径没了）⇒ 空（不画）。
        {
            auto store = std::make_shared<PreviewStore>();
            const QSize target(90, 60);

            const QString bad = tmp.filePath(QStringLiteral("preview-bad.svg"));
            {
                QFile f(bad);
                if (f.open(QIODevice::WriteOnly)) f.write("not an svg\n");
            }
            const QString emptyFile = tmp.filePath(QStringLiteral("preview-empty.svg"));
            { QFile f(emptyFile); f.open(QIODevice::WriteOnly); }

            auto addEntry = [&](const QString &key, const QString &path) {
                PreviewStore::Entry e;
                e.loc.diskPath = path;
                e.target = target;
                QMutexLocker lk(&store->mutex);
                store->entries.insert(key, e);
            };
            addEntry(QStringLiteral("bad"), bad);
            addEntry(QStringLiteral("empty"), emptyFile);
            addEntry(QStringLiteral("gone"), tmp.filePath(QStringLiteral("preview-gone.png")));

            PreviewProvider provider(store);
            QSize got;
            const QImage badImg = provider.requestImage(QStringLiteral("bad"), &got, target);
            check(!badImg.isNull() && badImg.size() == target,
                  QStringLiteral("⑤ 坏图 ⇒ 进度预览给占位（90x60）"));
            const QImage emptyImg = provider.requestImage(QStringLiteral("empty"), &got, target);
            check(!emptyImg.isNull() && emptyImg.size() == target,
                  QStringLiteral("⑤ 0 字节（文件还在）⇒ 进度预览给占位"));
            const QImage goneImg = provider.requestImage(QStringLiteral("gone"), &got, target);
            check(goneImg.isNull(), QStringLiteral("⑤ 缺图 ⇒ 进度预览留空（不画占位）"));
        }

        //   ── ⑨ 双幅 = **一张画布**（用户 2026-12-08）─────────────────────────
        //   两页要像一张长图那样一起缩放/拖拽：并排、无缝、一起滑。
        //   以前是两个"半宽的盒子"，各页夹在自己的半幅里，永远拼不到一起。
        //   ★ 读的是**切片容器**（`tileA`/`tileB`），不是里面的 `GpuScalerItem` ——
        //     软件后端下 GPU 项不可见、几何不更新（用例读到的是上一次的陈旧值）。
        {
            QQuickWindow *win = qobject_cast<QQuickWindow *>(engine.rootObjects().value(0));
            const QString src = tmp.filePath(QStringLiteral("paircanvas"));
            QDir().mkpath(src);
            const QSize sz[2] = { QSize(400, 800), QSize(600, 800) };
            for (int i = 0; i < 2; ++i) {
                QImage img(sz[i], QImage::Format_RGB32);
                img.fill(QColor(60 + i * 80, 90, 180));
                img.save(QStringLiteral("%1/c%2.png").arg(src).arg(i), "PNG");
            }
            //   ★ `openPath` 是**异步**的：旧来源可能也 ≥2 条 ⇒ 必须等**换了 viewer 对象**
            //     后面那两页都上屏，否则读到的是上一个来源的几何（实测就是这么假失败的）。
            ui.openPath(QUrl::fromLocalFile(src));
            auto vm = [&]() { return qobject_cast<fetch::ViewerModel *>(ui.viewer()); };
            //   ★ 判据用**夹具特征**（画布 1000 = 400+600）而不是"换了对象"：
            //     openPath 是异步的，旧来源可能也 ≥2 条。
            //   几何一律读**留存清单**（设备像素）—— 产品与用例同一个事实源；
            //   需要和窗口坐标比较时按 dpr 换回逻辑像素（与 QML 的坐标同一口径）。
            const qreal tdpr = (win && win->devicePixelRatio() > 0) ? win->devicePixelRatio() : 1.0;
            auto surfaceAt = [&](int i) {
                auto *src = dynamic_cast<app::CanvasSource *>(vm());
                return src ? src->surfaceDstRect(i) : QRect();
            };
            auto surfaceW = [&](int i) { return surfaceAt(i).width(); };
            auto tile = [&](int i) {                     // 逻辑像素的切片矩形
                const QRect r = surfaceAt(i);
                return QRectF(r.x() / tdpr, r.y() / tdpr, r.width() / tdpr, r.height() / tdpr);
            };

            bool ok = testsupport::waitFor([&] {
                return vm() && vm()->totalPages() == 2 && vm()->canvasWidth() == 1000;
            }, 3000);
            if (vm()) vm()->setDoublePage(true);
            ok = ok && testsupport::waitFor([&] {
                return vm() && vm()->keyCount() == 2 && vm()->canvasWidth() == 1000
                       && surfaceW(0) > 0 && surfaceW(1) > 0;
            }, 10000);
            testsupport::waitFor([] { return false; }, 400);

            //   ★ 几何一律读**留存清单**（`app::CanvasSource`，设备像素）——
            //     QML 里早就没有 tileA/tileB 容器，模型上那把"逻辑像素"的尺子也已删掉
            //     （2026-12-10）。下面的断言按 dpr 换回逻辑像素，与窗口坐标可比。
            if (vm()) vm()->setDoublePage(true);
            testsupport::waitFor([&] { return vm() && vm()->keyCount() == 2
                                              && surfaceW(0) > 0 && surfaceW(1) > 0; }, 10000);

            auto *cs = dynamic_cast<app::CanvasSource *>(vm());
            check(cs != nullptr && cs->surfaceCount() >= 2,
                  QStringLiteral("⑨ 画布拿到了留存清单（%1 条）")
                      .arg(cs ? cs->surfaceCount() : -1));
            if (cs) {
                //   清单里的目标矩形必须是**物理像素**（模型给了逻辑 px 的 tile ⇒ ×dpr）
                const qreal dpr = win ? win->devicePixelRatio() : 1.0;
                int withDst = 0;
                for (int i = 0; i < cs->surfaceCount(); ++i)
                    if (!cs->surfaceDstRect(i).isEmpty()) ++withDst;
                check(withDst >= 2, QStringLiteral("⑨ 清单里有 %1 条带目标矩形").arg(withDst));
                Q_UNUSED(dpr);
            }

            {
                const QRectF A = tile(0), B = tile(1);
                const qreal ax = A.x(), aw = A.width(), ah = A.height();
                const qreal bx = B.x(), bw = B.width(), bh = B.height();
                //   ① 并排**无缝**：A 的右沿 == B 的左沿
                check(qAbs(ax + aw - bx) < 0.6,
                      QStringLiteral("⑨ 两页无缝并排（A 右沿 %1，B 左沿 %2）")
                          .arg(ax + aw).arg(bx));
                //   ② 各自保持比例（400×800 / 600×800）
                check(qAbs(aw / ah - 400.0 / 800.0) < 1e-3 && qAbs(bw / bh - 600.0 / 800.0) < 1e-3,
                      QStringLiteral("⑨ 两页各自保持宽高比（A %1，B %2）").arg(aw / ah).arg(bw / bh));
                //   ③ 放大到 3 倍：A 铺满左段，B 接在 A 右边、被窗口裁到剩余宽度
                //   ★ 期望值要除 dpr：`zoom` 是"设备像素/源像素"，切片是**逻辑像素**（HiDPI 用例）。
                const qreal dpr = tdpr;
                vm()->setZoom(3.0);
                testsupport::waitFor([] { return false; }, 400);
                const qreal aw3 = tile(0).width(), bx3 = tile(1).x();
                const qreal bw3 = tile(1).width();
                const qreal want3 = 1200.0 / dpr;
                check(qAbs(aw3 - want3) < 1.0 && qAbs(bx3 - want3) < 1.0,
                      QStringLiteral("⑨ 3 倍：A 宽 %1、B 左沿 %2（期望 %3 / %3，dpr %4）")
                          .arg(aw3).arg(bx3).arg(want3).arg(dpr));
                check(qAbs(bw3 + bx3 - win->width()) < 1.0,
                      QStringLiteral("⑨ 3 倍：B 被窗口右边裁掉（右沿 %1，窗口 %2）")
                          .arg(bw3 + bx3).arg(win->width()));
                //   ④ 拖拽：两页**一起**滑（A 被左沿裁掉、B 顶上来）
                vm()->panBy(-100, 0);          // 逻辑像素位移 ⇒ 设备像素 = 100*dpr
                testsupport::waitFor([] { return false; }, 400);
                const qreal wantPan = 100.0 * dpr;
                check(qAbs(tile(0).width() - (want3 - 100.0)) < 1.0
                          && qAbs(tile(1).x() - (want3 - 100.0)) < 1.0
                          && qAbs(vm()->panX() - wantPan) < 1.0,
                      QStringLiteral("⑨ 拖 100：A 宽 %1、B 左沿 %2、panX %3（期望 %4 / %4 / %5）")
                          .arg(tile(0).width()).arg(tile(1).x()).arg(vm()->panX())
                          .arg(want3 - 100.0).arg(wantPan));
            }
        }

        //   ── ⑬ 双幅两个不同加密容器：密码挑战不能只保留最后一个 ─────────────
        //   进度文件里放两条来自不同 AES ZIP 的图；两个作用域都在同一屏发起挑战，
        //   首次提交密码后另一个容器必须继续弹框，否则那半页永远空着。
        {
            const QString root = tmp.filePath(QStringLiteral("pw2"));
            const QString srcA = tmp.filePath(QStringLiteral("pw2a"));
            const QString srcB = tmp.filePath(QStringLiteral("pw2b"));
            QDir().mkpath(root);
            QDir().mkpath(srcA);
            QDir().mkpath(srcB);
            QImage ia(QSize(64, 96), QImage::Format_RGB32);
            ia.fill(QColor(20, 120, 200));
            QImage ib(ia);
            ib.fill(QColor(200, 100, 30));
            const bool imgOk = ia.save(srcA + QStringLiteral("/a.jpg"), "JPEG", 95)
                               && ib.save(srcB + QStringLiteral("/b.jpg"), "JPEG", 95);
            const QString zipA = imgOk
                ? makeEncryptedZip(srcA, QStringLiteral("a.jpg"), QStringLiteral("secret"),
                                   root + QStringLiteral("/a.zip"))
                : QString();
            const QString zipB = imgOk
                ? makeEncryptedZip(srcB, QStringLiteral("b.jpg"), QStringLiteral("secret"),
                                   root + QStringLiteral("/b.zip"))
                : QString();
            if (zipA.isEmpty() || zipB.isEmpty()) {
                qInfo().noquote() << QStringLiteral("[uitest] 跳过 ⑬：未找到 7z / 无法造加密 ZIP");
            } else {
                auto archiveRow = [](int ord, const QString &label, int first) {
                    Sequence::Row r;
                    r.ord = ord;
                    r.parentOrd = -1;
                    r.kind = Sequence::Kind::Archive;
                    r.label = label;
                    r.firstIndex = first;
                    r.lastIndex = first;
                    return r;
                };
                auto imageRow = [](int ord, int parent, const QString &label) {
                    Sequence::Row r;
                    r.ord = ord;
                    r.parentOrd = parent;
                    r.kind = Sequence::Kind::Image;
                    r.label = label;
                    r.pageIndex = -1;
                    r.width = 64;
                    r.height = 96;
                    return r;
                };
                const QVector<Sequence::Row> rows{
                    archiveRow(0, QStringLiteral("a.zip"), 0), imageRow(1, 0, QStringLiteral("a.jpg")),
                    archiveRow(2, QStringLiteral("b.zip"), 1), imageRow(3, 2, QStringLiteral("b.jpg"))
                };
                Sequence sq;
                sq.restore(root, rows, false, QStringLiteral("pw2"));
                check(sq.count() == 2
                          && sq.at(0).loc.diskPath == zipA
                          && sq.at(0).loc.members == QStringList{ QStringLiteral("a.jpg") }
                          && sq.at(1).loc.diskPath == zipB,
                      QStringLiteral("⑬ 双加密容器夹具：两个独立作用域"));

                progressfile::Data d;
                d.meta.title = QStringLiteral("pw2");
                d.meta.sourcePath = root;
                d.meta.sourceKind = Sequence::Kind::Folder;
                d.meta.sourceMtime = QFileInfo(root).lastModified().toSecsSinceEpoch();
                d.meta.layout = 1;
                d.meta.rowCount = rows.size();
                d.rows = rows;
                const QString prsave = tmp.filePath(QStringLiteral("pw2.prsave"));
                QString err;
                check(progressfile::write(prsave, d, &err),
                      QStringLiteral("⑬ 双容器进度文件写入（%1）").arg(err));
                QQuickWindow *winPw = qobject_cast<QQuickWindow *>(engine.rootObjects().value(0));
                QObject *scPw = winPw ? winPw->findChild<QObject *>(QStringLiteral("appShortcuts")) : nullptr;
                ui.openProgress(prsave);
                auto vmPw = [&]() {
                    return qobject_cast<fetch::ViewerModel *>(ui.viewer());
                };
                auto promptVisible = [&]() {
                    return ui.property("passwordPromptVisible").toBool();
                };
                auto promptPath = [&]() {
                    return ui.property("passwordPromptPath").toString();
                };
                const bool firstVisible = testsupport::waitFor([&] {
                    return promptVisible();
                }, 15000);
                const QString firstPath = promptPath();
                check(firstVisible && !firstPath.isEmpty(),
                      QStringLiteral("⑬ 第一个容器弹出密码框（%1）").arg(firstPath));
                check(scPw && testsupport::waitFor(
                          [&] { return scPw->property("keyboardCaptured").toBool(); }, 3000),
                      QStringLiteral("⑬ ★ 密码框打开时 A 快捷键被显式捕获"));
                if (firstVisible) ui.submitPassword(QStringLiteral("secret"), false, false);
                const bool secondVisible = testsupport::waitFor([&] {
                    return promptVisible() && promptPath() != firstPath;
                }, 15000);
                check(secondVisible,
                      QStringLiteral("⑬ 首密码提交后第二个容器继续弹框（当前 %1）")
                          .arg(promptPath()));
                if (secondVisible) ui.submitPassword(QStringLiteral("secret"), false, false);
                const bool decoded = testsupport::waitFor([&] {
                    auto *v = vmPw();
                    return v && v->keyCount() == 2 && !v->screenNeedsPassword()
                           && !v->imageA().isNull() && !v->imageB().isNull();
                }, 20000);
                check(decoded, QStringLiteral("⑬ 两个容器密码都提交后双幅上屏"));
                check(scPw && testsupport::waitFor(
                          [&] { return scPw->property("active").toBool(); }, 3000),
                      QStringLiteral("⑬ ★ 密码框关闭后 A 快捷键恢复（不再被焦点误伤）"));
                if (winPw && scPw) {
                    const bool focusInViewer = testsupport::waitFor([&] {
                        QQuickItem *p = winPw->activeFocusItem();
                        for (; p; p = p->parentItem())
                            if (p->objectName() == QStringLiteral("fullscreenView"))
                                return true;
                        return false;
                    }, 3000);
                    QQuickItem *af = winPw->activeFocusItem();
                    check(focusInViewer,
                          QStringLiteral("⑬ ★ 密码框关闭后焦点回到 viewer（实际在 %1）")
                              .arg(af ? af->objectName() : QStringLiteral("<null>")));
                }
                if (promptVisible()) ui.cancelPassword();
            }
        }

        return check.finish();
    });
}
