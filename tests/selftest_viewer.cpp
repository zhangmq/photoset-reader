#include "testsupport.h"

//   ★ 占位图的目标尺寸规则是**产品口径**（等比装进 1920×1080 / 1080×1080 方图），
//     测试直接引用实现，避免在测试里再抄一份常量。
#include "placeholder.h"

#include <QByteArray>
#include <QColor>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QImage>
#include <QObject>
#include <QSize>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThread>

#include <functional>

#include "appsettings.h"
#include "sequence.h"
#include "uimodel.h"
#include "viewermodel.h"   // `src/` 在 include 路径上（testsupport 给的）

// ══ 阅读屏自检（ib-test-viewer）════════════════════════════════════════════
//   ★ 2026-11-05：这套件的**唯一目的**是钉住那个 bug ——
//     「双幅 / 间隔 0ms / 长图集 ⇒ 画面卡住不再翻页」。
//     机制：前端每重判一次就重挂 0ms 闹钟 ⇒ `onBeat` 永远轮不到。
//     ⇒ 断言方式 = **播到最后一屏并自己停播**（旧实现会卡在中途，永远到不了）。
//
//   为什么能自动化：`ViewerModel` 自己就是一个 QObject，解码线程把结果 post 回主线程的
//   事件队列 ⇒ 这里只要"转事件循环"就能推进，不需要窗口、不需要人点播放。
//   夹具 = 临时目录里现造的 PNG（**不解码库里的真素材**，也不写任何设置 / 进度文件）。
//
//   用例：
//     ① 双幅 / 0ms / L=8 ⇒ 播到底（旧实现卡死）
//     ② 单幅 / 0ms / L=0 ⇒ 播到底（L=0 合法：只备本屏）
//     ③ 截断图（有字节、解不出）⇒ 显示占位图、**不跳屏**
//     ④ 缺（文件删了、元数据标 missing）⇒ 该屏自动跳过、不卡住
//     ⑦ 预览条：冷缓存 `ready=false` / 空闲才派活 / 一批一条通知 / 坏图算已了结
namespace {

//   等条件成立（上限 = timeoutMs；每轮都转一把事件循环）。超时 = 条件不成立。
//   ★ 解码结果 / 幻灯片定时器都靠事件循环推进（`QCoreApplication::processEvents` 就够，
//     不需要真窗口 —— 这也是这套件能 headless 跑的原因）。
bool waitUntil(const std::function<bool()> &done, int timeoutMs)
{
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 2);
        if (done()) return true;
        QThread::msleep(1);
    }
    return done();
}

//   造 n 张竖版小图（40×60 ⇒ 双幅会两两配对；真 PNG，扫描要读尺寸）
bool makeImages(const QString &dir, int n, const QSize &size = QSize(40, 60))
{
    if (!QDir().mkpath(dir)) return false;
    for (int i = 0; i < n; ++i) {
        QImage img(size, QImage::Format_RGB32);
        img.fill(QColor::fromHsv((i * 37) % 360, 160, 200));
        if (!img.save(QStringLiteral("%1/p%2.png").arg(dir).arg(i, 3, 10, QLatin1Char('0')), "PNG"))
            return false;
    }
    return true;
}

//   截断图夹具：**只把 IDAT 的数据区涂坏**（长度 / 结构都留着）⇒
//   头里的 IHDR 照旧读得到尺寸（扫描不会把它当"缺"），而像素数据解不出来。
//   这正是"有字节、坏编码"那一类：必须画占位图，不许当"缺"跳过去。
bool makeBrokenPng(const QString &goodPath, const QString &outPath)
{
    QFile good(goodPath);
    if (!good.open(QIODevice::ReadOnly)) return false;
    QByteArray bytes = good.readAll();
    good.close();
    const int idat = bytes.indexOf("IDAT");
    if (idat < 4 || idat + 12 >= bytes.size()) return false;
    const int payload = idat + 4;                 // "IDAT" 之后紧跟数据区（长度在类型之前）
    for (int k = 0; k < 12; ++k) bytes[payload + k] = char(0xAB);
    QFile out(outPath);
    if (!out.open(QIODevice::WriteOnly)) return false;
    out.write(bytes);
    out.close();
    return true;
}

bool scanAll(Sequence &sq, const QString &root)
{
    sq.startScan(root, 5, false);
    const bool done = waitUntil([&] {
        sq.drain();
        return sq.scanFinished();
    }, 120000);
    while (sq.drain()) { }
    return done;
}

//   播一次的统计
struct PlayResult {
    int    advanced = 0;      // `cursor` 变了几次（= 真翻了几屏）
    int    reached  = -1;     // 最后的 `cursor`
    bool   stopped  = false;  // 自己停播了（到末尾）
    qint64 ms       = 0;      // 从开播到停播（或超时）用了多久
};

//   从当前位置开播，跑到"自己停播"或超时。
PlayResult play(fetch::ViewerModel &vm, int timeoutMs)
{
    PlayResult r;
    int last = vm.cursor();
    QObject::connect(&vm, &fetch::ViewerModel::currentChanged, &vm, [&] {
        const int c = vm.cursor();
        if (c != last) {
            ++r.advanced;
            last = c;
        }
    });
    QObject::connect(&vm, &fetch::ViewerModel::playingChanged, &vm, [&] {
        if (!vm.playing()) r.stopped = true;
    });
    QElapsedTimer t;
    t.start();
    vm.setPlaying(true);
    //   ★ 显示时钟：换屏只发生在 `framePresented()` 里（每帧最多一屏）⇒ 这里扮演显示器，
    //     每转一轮喂一帧。不喂的话播放永远停在第一屏（这正是"每张都看到"的保证）。
    while (t.elapsed() < timeoutMs && !r.stopped) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
        vm.framePresented();
        QThread::msleep(0);
    }
    r.ms = t.elapsed();
    r.reached = vm.cursor();
    return r;
}

int runViewerSelfTest(const QString &realDir)
{
    testsupport::Check check(QStringLiteral("viewerselftest"));

    QTemporaryDir tmp;
    if (!tmp.isValid()) {
        qWarning() << "[viewerselftest] 无法建临时目录";
        return 1;
    }

    // ── 夹具 A：40 张竖版小图（双幅 20 屏 / 单幅 40 屏）──
    const QString rootA = tmp.filePath(QStringLiteral("pages"));
    check(makeImages(rootA, 40), QStringLiteral("夹具：40 张 PNG 写入成功"));
    {
        Sequence sq;
        const bool okA = scanAll(sq, rootA);
        check(okA && sq.count() == 40,
              QStringLiteral("夹具：扫描到 40 条（实际 %1）").arg(sq.count()));

        // ══ ① 双幅 / 0ms / L=8：旧实现卡死的那一条 ══
        {
            fetch::ViewerModel vm(8);
            vm.setSequence(&sq);
            vm.setDoublePage(true);
            vm.setIntervalMs(0);
            //   ★ 顺便量一下**两幅各自的刷新次数**（用户 2026-11-05：双幅时第一幅明显比第二幅
            //     刷得勤）。模型层应当对称：同一屏的 A / B 要么一起更新，要么各更新一次。
            int updA = 0, updB = 0;
            QObject::connect(&vm, &fetch::ViewerModel::imageAChanged, &vm, [&] { ++updA; });
            QObject::connect(&vm, &fetch::ViewerModel::imageBChanged, &vm, [&] { ++updB; });
            const PlayResult r = play(vm, 20000);
            const int lastStart = sq.pairStart(sq.count() - 1);
            check(r.stopped,
                  QStringLiteral("① 双幅 / 0ms / L=8：播到末尾自己停播（推进 %1 屏、用时 %2 ms）")
                      .arg(r.advanced).arg(r.ms));
            check(r.reached == lastStart,
                  QStringLiteral("① 双幅：停在最后一屏（cursor=%1，期望 %2）")
                      .arg(r.reached).arg(lastStart));
            check(r.advanced >= 19,
                  QStringLiteral("① 双幅：真的翻了 19 屏以上（实际 %1）").arg(r.advanced));
            //   ★ 一屏**只渲染一次**（2026-11-05 用户定：双幅两幅都稳定才渲染 + 宣告）⇒
            //     两幅的更新次数都应当**正好等于屏数**（以前"先出一格"会让晚到的那幅多刷一次）。
            const int screens = r.advanced + 1;
            check(updA == screens && updB == screens,
                  QStringLiteral("① 双幅：每屏只渲染一次（A=%1 / B=%2，屏数=%3）")
                      .arg(updA).arg(updB).arg(screens));
        }

        // ══ ② 单幅 / 0ms / L=0：预取深度 0 也得照常播 ══
        {
            fetch::ViewerModel vm(0);
            vm.setSequence(&sq);
            vm.setIntervalMs(0);
            const PlayResult r = play(vm, 20000);
            const int lastStart = sq.count() - 1;
            check(r.stopped,
                  QStringLiteral("② 单幅 / 0ms / L=0：播到末尾自己停播（推进 %1 屏、用时 %2 ms）")
                      .arg(r.advanced).arg(r.ms));
            check(r.reached == lastStart,
                  QStringLiteral("② 单幅 / L=0：停在最后一屏（cursor=%1，期望 %2）")
                      .arg(r.reached).arg(lastStart));
        }

        // ══ ③ 截断图：有字节、解不出 ⇒ 占位图，**不跳屏** ══
        {
            const QString rootB = tmp.filePath(QStringLiteral("broken"));
            check(makeImages(rootB, 12), QStringLiteral("③ 夹具：12 张 PNG 写入成功"));
            check(makeBrokenPng(QStringLiteral("%1/p005.png").arg(rootB),
                                QStringLiteral("%1/p006.png").arg(rootB)),
                  QStringLiteral("③ 夹具：截断图写入成功（IDAT 数据区被涂坏、结构仍完整）"));

            Sequence sqB;
            const bool okB = scanAll(sqB, rootB);
            check(okB && sqB.count() == 12,
                  QStringLiteral("③ 夹具：扫描到 12 条（实际 %1）").arg(sqB.count()));
            if (sqB.count() == 12) {
                check(sqB.at(6).size.isValid() && !sqB.at(6).missing,
                      QStringLiteral("③ 夹具：截断图的尺寸仍读得到（否则测的是「缺」，不是残图）"));
                fetch::ViewerModel vm(8);
                vm.setSequence(&sqB);
                vm.setIntervalMs(0);
                vm.jump(6);
                const bool gotImage = waitUntil([&] { return !vm.imageA().isNull(); }, 5000);
                check(gotImage, QStringLiteral("③ 截断图：显示出一张图（残图或占位图）"));
                check(vm.cursor() == 6,
                      QStringLiteral("③ 截断图：**没有跳屏**（cursor=%1，期望 6）").arg(vm.cursor()));
                //   ★ 占位图尺寸规则（用户 2026-11-06 定）：**有原图尺寸 ⇒ 等比装进
                //     1920×1080**（"1080P 级别"），所以这里**不再等于原图尺寸**。
                const QSize expectPh = placeholder::screenSize(sqB.at(6).size);
                check(vm.imageA().size() == expectPh,
                      QStringLiteral("③ 截断图：占位图尺寸 = 等比装进 1920×1080（%1×%2，期望 %3×%4）")
                          .arg(vm.imageA().width()).arg(vm.imageA().height())
                          .arg(expectPh.width()).arg(expectPh.height()));
                //   尺寸未知 ⇒ 1080×1080 方图（方图靠 `narrowSize(invalid)==false`
                //   天然独占一屏，不会跟邻图配对显示）
                check(placeholder::screenSize(QSize()) == QSize(1080, 1080),
                      QStringLiteral("③ 占位图：拿不到尺寸 ⇒ 1080×1080 方图"));
            }
        }

        // ══ ④ "缺"：文件删了 + 元数据标 missing ⇒ 该屏跳过、不卡住 ══
        {
            const QString rootC = tmp.filePath(QStringLiteral("missing"));
            check(makeImages(rootC, 12), QStringLiteral("④ 夹具：12 张 PNG 写入成功"));
            Sequence sqC;
            const bool okC = scanAll(sqC, rootC);
            check(okC && sqC.count() == 12,
                  QStringLiteral("④ 夹具：扫描到 12 条（实际 %1）").arg(sqC.count()));
            QFile::remove(QStringLiteral("%1/p005.png").arg(rootC));
            const int marked = sqC.markMissing();
            check(marked == 1, QStringLiteral("④ 夹具：markMissing 标出 1 条（实际 %1）").arg(marked));
            fetch::ViewerModel vm(8);
            vm.setSequence(&sqC);
            vm.setIntervalMs(0);
            vm.jump(5);
            const bool moved = waitUntil([&] { return vm.cursor() == 6; }, 5000);
            check(moved, QStringLiteral("④ 缺：该屏自动跳过、落到下一屏（cursor=%1，期望 6）")
                             .arg(vm.cursor()));
            //   落到下一屏后还要等它自己的图（跳屏只是改位置，解码是异步的）
            const bool gotImage = waitUntil([&] { return !vm.imageA().isNull(); }, 5000);
            check(gotImage, QStringLiteral("④ 缺：跳过去之后有新的一屏图"));
        }

        // ══ ⑦ 预览条：前端调度 / 空闲门控 / 失败算已了结（用户 2026-11-06 定的模型）══
        //   ★ 这三条以前是"组件自己调度"（批次号 + 跑完采样最新），坏处是组件得判断
        //     "我这批还用得上吗" —— 那是前端的知识。现在：组件只回一个 `ready` 和一条
        //     "我空闲了"的通知，**派不派活由前端决定**。
        //     这里钉住 C++ 侧的三条契约（QML 侧的判定在 `FullscreenBottomBar.decidePreview`）。
        {
            const QString rootD = tmp.filePath(QStringLiteral("preview"));
            check(makeImages(rootD, 8), QStringLiteral("⑦ 夹具：8 张 PNG 写入成功"));
            check(makeBrokenPng(QStringLiteral("%1/p003.png").arg(rootD),
                                QStringLiteral("%1/p004.png").arg(rootD)),
                  QStringLiteral("⑦ 夹具：第 4 张写成截断图（有字节、解不出）"));
            Sequence sqD;
            const bool okD = scanAll(sqD, rootD);
            check(okD && sqD.count() == 8,
                  QStringLiteral("⑦ 夹具：扫描到 8 条（实际 %1）").arg(sqD.count()));
            if (sqD.count() == 8) {
                auto store = std::make_shared<PreviewStore>();
                fetch::ViewerModel vm(1);
                vm.setPreviewStore(store);
                vm.setSequence(&sqD);
                int idle = 0;
                QObject::connect(&vm, &fetch::ViewerModel::previewIdle, &vm,
                                 [&idle] { ++idle; });

                const int H = 100, W = 600, G = 6;
                const QVariantMap cold = vm.previewStrip(4, H, W, G);
                check(cold.value(QStringLiteral("items")).toList().size() >= 5,
                      QStringLiteral("⑦ 预览条：条目 + 定位框几何一次算完（%1 张）")
                          .arg(cold.value(QStringLiteral("items")).toList().size()));
                check(!cold.value(QStringLiteral("ready")).toBool(),
                      QStringLiteral("⑦ 冷缓存：ready=false（前端据此**不换**显示）"));
                check(vm.previewEnsure(4, H, W, G),
                      QStringLiteral("⑦ 空闲 ⇒ 派活（`previewEnsure` 返回 true）"));
                check(!vm.previewEnsure(4, H, W, G),
                      QStringLiteral("⑦ 忙 ⇒ 不再派（只有空闲才发，不排队）"));
                check(waitUntil([&] { return idle > 0; }, 30000),
                      QStringLiteral("⑦ 一批跑完 ⇒ 发 `previewIdle`（组件回到空闲）"));
                const QVariantMap warm = vm.previewStrip(4, H, W, G);
                check(warm.value(QStringLiteral("ready")).toBool(),
                      QStringLiteral("⑦ 解完 ⇒ ready=true（可以显示）"));
                check(!vm.previewEnsure(4, H, W, G),
                      QStringLiteral("⑦ 全部命中 ⇒ 不再派活"));
                //   ★ 截断图（解不出）必须算"已了结"：否则这一批**永远不就绪** ⇒ 预览条永远
                //     停在上一次的内容；而且"未就绪 ⇒ 再派"会绕成死循环（派 → 失败 → 再派）。
                check(idle == 1,
                      QStringLiteral("⑦ 坏图算已了结：只发一次通知、没有反复重派（实际 %1 次）")
                          .arg(idle));
                //   ★ 坏图在缩略图上**也必须有个东西**（用户 2026-11-06：不能空），
                //     所以缓存里是 8 张 —— 7 张真图 + 1 张**按目标尺寸直接画**的占位图
                //     （绝不"画 1080 再缩到 90px"，那是 40 张一起时的内存灾难）。
                check(store->images.size() == 8,
                      QStringLiteral("⑦ 缓存里 8 张（7 张真图 + 1 张坏图占位，实际 %1）")
                          .arg(store->images.size()));
                bool allNonNull = true;
                for (const QImage &img : store->images) {
                    if (img.isNull()) allNonNull = false;
                }
                check(allNonNull, QStringLiteral("⑦ 条上不留空位：每一格都有图（坏图 = 占位）"));
            }
        }
    }

    // ══ ⑧ 换屏后的位置：向前 ⇒ 页顶，向后 ⇒ 页底；「锁定缩放」只锁 zoom ══
    //   issue #9：锁定缩放后翻页，新一页还停在同一位置（读到页尾 ⇒ 下一页也显示页尾）。
    //   根因 = 锁定把 `pan` 一起原样带过去了。这里钉住三件事：
    //     · 锁定后 zoom 不变（0.5 而不是 fit 出来的 0.25）；
    //     · 向前翻 ⇒ pan 回到页顶；向后翻 ⇒ pan 到页底；
    //     · 未锁定时 zoom 仍按 fit 重算，pan 同样按方向归位。
    {
        const QString rootC = tmp.filePath(QStringLiteral("pan"));
        //   p0 400×800 ⇒ 适应宽度 zoom 0.5、纵向余量 200；p1 800×800 ⇒ 适应宽度 zoom 0.25。
        //   用"锁定后仍是 0.5"来区分"锁住了 zoom"和"没锁、被 fit 重算成 0.25"。
        const QSize sizes[3] = { QSize(400, 800), QSize(800, 800), QSize(400, 800) };
        bool made = QDir().mkpath(rootC);
        for (int i = 0; made && i < 3; ++i) {
            QImage img(sizes[i], QImage::Format_RGB32);
            img.fill(QColor::fromHsv((i * 80) % 360, 150, 190));
            made = img.save(QStringLiteral("%1/p%2.png").arg(rootC).arg(i), "PNG");
        }
        check(made, QStringLiteral("⑧ 夹具：三张不同尺寸的图写入成功"));

        Sequence sq;
        //   ★ 先落成变量再断言：`check(expr, msg)` 的两个实参求值顺序未定义，
        //     在 `msg` 里读 `sq.count()` 会读到扫描前的 0（日志会自相矛盾）。
        const bool scanned = scanAll(sq, rootC);
        const int  scannedCount = sq.count();
        check(scanned && scannedCount == 3,
              QStringLiteral("⑧ 夹具：扫描到 3 条（实际 %1）").arg(scannedCount));

        fetch::ViewerModel vm(2);
        vm.setSequence(&sq);
        vm.setViewport(200, 200, 1.0);            // 设备像素 200×200
        check(waitUntil([&] { return vm.cursor() == 0 && !vm.imageA().isNull(); }, 30000),
              QStringLiteral("⑧ 第一屏上屏"));
        vm.setFitMode(2);                          // 适应宽度
        check(qAbs(vm.zoom() - 0.5) < 1e-6 && qAbs(vm.panY()) < 1e-6,
              QStringLiteral("⑧ 适应宽度：zoom=0.5、位置在顶部（zoom %1，panY %2）")
                  .arg(vm.zoom()).arg(vm.panY()));

        // ① 锁定 + 向前翻：zoom 保留，位置回到**新一页顶部**
        vm.setPanY(200);                           // 模拟已经读到页尾
        vm.setZoomLocked(true);
        vm.stepPage(+1);
        check(waitUntil([&] { return vm.cursor() == 1; }, 30000),
              QStringLiteral("⑧ 锁定 + 向前：翻到第 2 屏"));
        check(qAbs(vm.zoom() - 0.5) < 1e-6,
              QStringLiteral("⑧ 锁定保住 zoom（期望 0.5，实际 %1）").arg(vm.zoom()));
        check(qAbs(vm.panY()) < 1e-6,
              QStringLiteral("⑧ 锁定 + 向前：位置回到页顶（panY %1）").arg(vm.panY()));

        // ② 锁定 + 向后翻：位置到**上一页底部**
        vm.stepPage(-1);
        check(waitUntil([&] { return vm.cursor() == 0; }, 30000),
              QStringLiteral("⑧ 锁定 + 向后：退回第 1 屏"));
        check(qAbs(vm.panY() - 200) < 1.0,
              QStringLiteral("⑧ 锁定 + 向后：位置到页底（期望 200，实际 %1）").arg(vm.panY()));

        // ③ 未锁定：zoom 由 fit 重算（0.25），位置同样按方向归位
        vm.setPanY(200);
        vm.setZoomLocked(false);
        vm.stepPage(+1);
        check(waitUntil([&] { return vm.cursor() == 1; }, 30000),
              QStringLiteral("⑧ 未锁定 + 向前：翻到第 2 屏"));
        check(qAbs(vm.zoom() - 0.25) < 1e-6,
              QStringLiteral("⑧ 未锁定：zoom 按 fit 重算（期望 0.25，实际 %1）").arg(vm.zoom()));
        check(qAbs(vm.panY()) < 1e-6,
              QStringLiteral("⑧ 未锁定 + 向前：位置在页顶（panY %1）").arg(vm.panY()));
    }

    // ══ ⑨ 换屏后的横向位置：向前 ⇒ 左端，向后 ⇒ 右端（与纵向同一规则）══
    //   用户 2026-12-08 实测：只归位 y 不够 —— 放大到左右也有余量时，x 会停在原位。
    //   夹具用**宽图**（800×400）+ 适应高度：zoom 0.5 ⇒ 400×200，横向余量 200、纵向 0。
    {
        const QString rootW = tmp.filePath(QStringLiteral("panx"));
        bool made = QDir().mkpath(rootW);
        for (int i = 0; made && i < 2; ++i) {
            QImage img(QSize(800, 400), QImage::Format_RGB32);
            img.fill(QColor::fromHsv((i * 110) % 360, 150, 190));
            made = img.save(QStringLiteral("%1/p%2.png").arg(rootW).arg(i), "PNG");
        }
        check(made, QStringLiteral("⑨ 夹具：两张宽图写入成功"));

        Sequence sq;
        const bool scanned = scanAll(sq, rootW);
        const int  n = sq.count();
        check(scanned && n == 2, QStringLiteral("⑨ 夹具：扫描到 2 条（实际 %1）").arg(n));

        fetch::ViewerModel vm(2);
        vm.setSequence(&sq);
        vm.setViewport(200, 200, 1.0);
        check(waitUntil([&] { return vm.cursor() == 0 && !vm.imageA().isNull(); }, 30000),
              QStringLiteral("⑨ 第一屏上屏"));
        vm.setFitMode(3);                          // 适应高度：800×400 ⇒ zoom 0.5
        check(qAbs(vm.zoom() - 0.5) < 1e-6 && qAbs(vm.panX()) < 1e-6,
              QStringLiteral("⑨ 适应高度：zoom=0.5、位置在左端（zoom %1，panX %2）")
                  .arg(vm.zoom()).arg(vm.panX()));

        // 读到右端再向前翻 ⇒ 回到左端
        vm.setPanX(200);
        vm.setZoomLocked(true);
        vm.stepPage(+1);
        check(waitUntil([&] { return vm.cursor() == 1; }, 30000),
              QStringLiteral("⑨ 锁定 + 向前：翻到第 2 屏"));
        check(qAbs(vm.panX()) < 1e-6,
              QStringLiteral("⑨ 锁定 + 向前：横向回到左端（panX %1）").arg(vm.panX()));

        // 向后翻 ⇒ 到右端
        vm.stepPage(-1);
        check(waitUntil([&] { return vm.cursor() == 0; }, 30000),
              QStringLiteral("⑨ 锁定 + 向后：退回第 1 屏"));
        check(qAbs(vm.panX() - 200) < 1.0,
              QStringLiteral("⑨ 锁定 + 向后：横向到右端（期望 200，实际 %1）").arg(vm.panX()));
    }

    // ══ ⑩ 改窗口大小后「适应宽度 / 适应高度」要重算（与「锁定缩放」无关）══
    //   用户 2026-12-08 实测：锁定缩放时把窗口放大，「适应宽度」没有重新适应 ——
    //   图仍停在旧尺寸、两边留白。根因 = `setViewport` 里的 `!m_zoomLocked` 条件：
    //   锁定的语义是"换页不重算倍率"，不是"窗口变了也不管"。
    {
        const QString rootF = tmp.filePath(QStringLiteral("fitresize"));
        bool made = QDir().mkpath(rootF);
        { QImage img(QSize(400, 600), QImage::Format_RGB32); img.fill(Qt::red);
          made = made && img.save(rootF + QStringLiteral("/p0.png"), "PNG"); }
        check(made, QStringLiteral("⑩ 夹具：一张 400×600 写入成功"));

        Sequence sq;
        const bool scanned = scanAll(sq, rootF);
        const int  n = sq.count();
        check(scanned && n == 1, QStringLiteral("⑩ 夹具：扫描到 1 条（实际 %1）").arg(n));

        fetch::ViewerModel vm(1);
        vm.setSequence(&sq);
        vm.setViewport(200, 200, 1.0);
        check(waitUntil([&] { return vm.cursor() == 0 && !vm.imageA().isNull(); }, 30000),
              QStringLiteral("⑩ 第一屏上屏"));

        vm.setFitMode(2);                                   // 适应宽度：200/400
        check(qAbs(vm.zoom() - 0.5) < 1e-6,
              QStringLiteral("⑩ 适应宽度 @200 宽：zoom 0.5（实际 %1）").arg(vm.zoom()));

        //   ★ 锁定之后改窗口：仍然要按 fit 重算（这条就是 bug 本身）
        vm.setZoomLocked(true);
        vm.setViewport(400, 200, 1.0);
        check(qAbs(vm.zoom() - 1.0) < 1e-6,
              QStringLiteral("⑩ 锁定 + 窗口变宽到 400：zoom 跟着变成 1.0（实际 %1）").arg(vm.zoom()));

        vm.setFitMode(3);                                   // 适应高度：200/600
        check(qAbs(vm.zoom() - 200.0 / 600.0) < 1e-9,
              QStringLiteral("⑩ 适应高度 @200 高：zoom %1（期望 %2）")
                  .arg(vm.zoom()).arg(200.0 / 600.0));
        vm.setViewport(400, 600, 1.0);
        check(qAbs(vm.zoom() - 1.0) < 1e-6,
              QStringLiteral("⑩ 锁定 + 窗口变高到 600：zoom 跟着变成 1.0（实际 %1）").arg(vm.zoom()));

        //   真·自由缩放（滚轮改过倍率）⇒ fit 让位，改窗口也不许动它
        vm.setZoomLocked(false);
        vm.zoomAtPoint(2.0, 0, 0);
        const qreal zf = vm.zoom();
        vm.setViewport(800, 600, 1.0);
        check(qAbs(vm.zoom() - zf) < 1e-6,
              QStringLiteral("⑩ 自由缩放后改窗口：倍率不动（%1 → %2）").arg(zf).arg(vm.zoom()));
    }

    // ══ ⑪ 双幅 = **一张画布**：尺寸 = 两页拼接，fit / pan 都按整幅算 ══
    //   用户 2026-12-08：以前按"半宽的盒子"分别算，两页各自夹在自己的半幅里，
    //   永远拼不到一起（看着就是"两张分开的"）。
    {
        const QString rootP = tmp.filePath(QStringLiteral("paircanvas"));
        bool made = QDir().mkpath(rootP);
        const QSize sz[2] = { QSize(400, 800), QSize(600, 800) };
        for (int i = 0; made && i < 2; ++i) {
            QImage img(sz[i], QImage::Format_RGB32);
            img.fill(QColor::fromHsv((i * 90) % 360, 140, 200));
            made = img.save(QStringLiteral("%1/p%2.png").arg(rootP).arg(i), "PNG");
        }
        check(made, QStringLiteral("⑪ 夹具：两张不同宽度的竖图写入成功"));

        Sequence sq;
        const bool scanned = scanAll(sq, rootP);
        const int  n = sq.count();
        check(scanned && n == 2, QStringLiteral("⑪ 夹具：扫描到 2 条（实际 %1）").arg(n));

        fetch::ViewerModel vm(2);
        vm.setSequence(&sq);
        vm.setDoublePage(true);
        vm.setViewport(200, 200, 1.0);
        check(waitUntil([&] { return vm.keyCount() == 2 && !vm.imageA().isNull()
                                   && !vm.imageB().isNull(); }, 30000),
              QStringLiteral("⑪ 双幅两页都上屏"));

        check(vm.canvasWidth() == 1000 && vm.canvasHeight() == 800,
              QStringLiteral("⑪ 画布 = 两页拼接（%1×%2，期望 1000×800）")
                  .arg(vm.canvasWidth()).arg(vm.canvasHeight()));

        vm.setFitMode(1);                        // 适应窗口：整幅塞进 200×200
        check(qAbs(vm.zoom() - 0.2) < 1e-6,
              QStringLiteral("⑪ 适应窗口按**整幅**算：zoom 0.2（实际 %1）").arg(vm.zoom()));

        vm.setFitMode(3);                        // 适应高度：200/800 = 0.25 ⇒ 画布 250×200
        check(qAbs(vm.zoom() - 0.25) < 1e-6,
              QStringLiteral("⑪ 适应高度按整幅算：zoom 0.25（实际 %1）").arg(vm.zoom()));
        vm.panBy(-1000, 0);                      // 往左拖到头 ⇒ 横向余量 = 250-200 = 50
        check(qAbs(vm.panX() - 50) < 1.0,
              QStringLiteral("⑪ 横向余量按**整幅**算（期望 50，实际 %1）").arg(vm.panX()));

        //   单幅：画布就只是那一条（同样是这一个口径）
        vm.setDoublePage(false);
        check(waitUntil([&] { return vm.keyCount() == 1; }, 10000),
              QStringLiteral("⑪ 单幅：一屏一条"));
        check(vm.canvasWidth() == 400,
              QStringLiteral("⑪ 单幅画布 = 那一条的宽（%1，期望 400）").arg(vm.canvasWidth()));
    }

    // ══ ⑫ 条漫（Webtoon）：纵向流 = 等比缩放到列宽、无间隙、滚动 / 位置 ══
    {
        const QString rootW = tmp.filePath(QStringLiteral("webtoon"));
        bool made = QDir().mkpath(rootW);
        for (int i = 0; made && i < 3; ++i) {
            QImage img(QSize(400, 800), QImage::Format_RGB32);
            img.fill(QColor::fromHsv((i * 70) % 360, 140, 190));
            made = img.save(QStringLiteral("%1/w%2.png").arg(rootW).arg(i), "PNG");
        }
        check(made, QStringLiteral("⑫ 夹具：三张 400×800 写入成功"));

        Sequence sq;
        const bool scanned = scanAll(sq, rootW);
        const int  n = sq.count();
        check(scanned && n == 3, QStringLiteral("⑫ 夹具：扫描到 3 条（实际 %1）").arg(n));

        fetch::ViewerModel vm(2);
        vm.setSequence(&sq);
        vm.setViewport(200, 200, 1.0);
        check(waitUntil([&] { return vm.cursor() == 0 && !vm.imageA().isNull(); }, 30000),
              QStringLiteral("⑫ 第一屏上屏"));
        //   ★ 上传格式在**工作线程**就转好（GUI 线程不再整图 `convertToFormat`，
        //     那是"新一页进入视口卡一下"的来源）
        check(vm.imageA().format() == QImage::Format_RGBA8888_Premultiplied,
              QStringLiteral("⑫ 解码结果已是上传格式（RGBA8888 预乘，实际 %1）")
                  .arg(int(vm.imageA().format())));

        vm.setWebtoon(true);
        check(vm.webtoon(), QStringLiteral("⑫ 进入条漫模式"));
        //   窗口里的条目要真的被派活/解码（`reconcile` 的条漫分支），槽位里才有图
        check(waitUntil([&] {
                  QObject *q = vm.slot0();
                  return q && q->property("used").toBool()
                         && !q->property("image").value<QImage>().isNull();
              }, 30000),
              QStringLiteral("⑫ 槽位 0 拿到图（解码窗口已按条漫派活）"));
        //   满宽：列宽 200 ⇒ 每条 400×800 → 200×400；三条总高 1200
        check(qAbs(vm.webtoonTotalH() - 1200.0) < 1.0,
              QStringLiteral("⑫ 总高 = 3 × 400 = 1200（实际 %1）").arg(vm.webtoonTotalH()));

        vm.setWebtoonScrollY(0);
        check(vm.webtoonIndex() == 0, QStringLiteral("⑫ 顶部 ⇒ 第 0 条"));
        QObject *s0 = vm.slot0();
        check(s0 && s0->property("used").toBool() && qAbs(s0->property("index").toInt()) == 0,
              QStringLiteral("⑫ 槽位 0 装的是第 0 条"));
        check(qAbs(s0->property("h").toDouble() - 400.0) < 0.5,
              QStringLiteral("⑫ 槽 0 高 400（实际 %1）").arg(s0->property("h").toDouble()));

        //   滚到 350：第 0 条还剩 50 在屏上，第 1 条从 50 开始 —— 两条同时在窗口里
        vm.setWebtoonScrollY(350);
        check(qAbs(vm.slot0()->property("y").toDouble() + 350.0) < 0.5,
              QStringLiteral("⑫ 滚动后槽 0 的 y = -350（实际 %1）")
                  .arg(vm.slot0()->property("y").toDouble()));
        check(vm.slot1()->property("used").toBool() && qAbs(vm.slot1()->property("y").toDouble() - 50.0) < 0.5,
              QStringLiteral("⑫ 第 1 条接在第 0 条后面（y = 50）"));
        check(vm.webtoonIndex() == 0,
              QStringLiteral("⑫ 视口顶部仍在第 0 条里（index %1）").arg(vm.webtoonIndex()));

        //   存档口径：条目内**源像素** y（350 逻辑 / 0.5 倍 = 700 源像素）
        check(qAbs(vm.webtoonItemOffsetPx() - 700.0) < 1.0,
              QStringLiteral("⑫ 条目内源像素偏移 = 700（实际 %1）").arg(vm.webtoonItemOffsetPx()));
        vm.webtoonSeekOffset(0, 200);        // 恢复：第 0 条、源像素 200 ⇒ 滚动 100
        check(qAbs(vm.webtoonScrollY() - 100.0) < 0.5,
              QStringLiteral("⑫ 按偏移恢复 ⇒ 滚动 100（实际 %1）").arg(vm.webtoonScrollY()));
        vm.setWebtoonScrollY(350);
        //   ★ 上限 = 窗口宽（1.0）：再大就要横向 pan，滚动模式不做
        vm.setWebtoonZoom(2.0);
        check(qAbs(vm.webtoonZoom() - 1.0) < 1e-6,
              QStringLiteral("⑫ 倍率上限 = 窗口宽（实际 %1）").arg(vm.webtoonZoom()));
        //   ★ 位置是 (条目, 源像素偏移) 这一份事实 ⇒ 改倍率**不移动阅读位置**
        vm.setWebtoonZoom(0.5);              // 列宽 100 ⇒ 每条 100×200
        check(qAbs(vm.webtoonItemOffsetPx() - 700.0) < 1.0,
              QStringLiteral("⑫ 改倍率后位置不动：偏移 %1（该是 700）")
                  .arg(vm.webtoonItemOffsetPx()));
        vm.setWebtoonZoom(1.0);

        //   滚过第一条的底边 ⇒ 当前条目变成第 1 条
        vm.setWebtoonScrollY(420);
        check(vm.webtoonIndex() == 1,
              QStringLiteral("⑫ 滚过 400 ⇒ 当前条目变第 1 条（实际 %1）").arg(vm.webtoonIndex()));

        //   ★ 槽位粘条目：滚动只挪位置，不换图 / 不换槽（换图 = 一次纹理上传 = 卡顿）
        vm.setWebtoonScrollY(0);
        {
            const int idx0 = vm.slot0()->property("index").toInt();
            const quint64 key0 = vm.slot0()->property("image").value<QImage>().cacheKey();
            vm.setWebtoonScrollY(120);
            check(vm.slot0()->property("index").toInt() == idx0
                      && vm.slot0()->property("image").value<QImage>().cacheKey() == key0,
                  QStringLiteral("⑫ 滚动只挪位置（槽位条目与图都不变）"));
        }

        //   ★ 条漫里 OSD 只讲**当前条目**（不进双幅那套"两列"逻辑）
        vm.setDoublePage(true);
        vm.setWebtoon(true);
        vm.setWebtoonScrollY(0);
        {
            const QVariantList cols = vm.osdRows();
            check(cols.size() == 1,
                  QStringLiteral("⑫ 条漫 OSD 只有一列（双幅进入也是；实际 %1）").arg(cols.size()));
        }
        vm.setWebtoon(false);
        vm.setDoublePage(false);
        check(waitUntil([&] { return vm.cursor() == 0; }, 20000),
              QStringLiteral("⑫ 回到单幅"));
        vm.setWebtoon(true);                 // 后面的断言都在条漫里跑
        vm.setWebtoonScrollY(0);

        //   到底：1200 - 视口 200 = 1000
        vm.setWebtoonScrollY(99999);
        check(qAbs(vm.webtoonScrollY() - 1000.0) < 0.5,
              QStringLiteral("⑫ 滚到底被夹到 1000（实际 %1）").arg(vm.webtoonScrollY()));

        //   翻页动作 = 滚一屏；seek = 滚到某条顶部
        vm.setWebtoonScrollY(0);
        vm.stepPage(1);
        check(qAbs(vm.webtoonScrollY() - 200.0) < 0.5,
              QStringLiteral("⑫ stepPage(1) = 滚一屏（200，实际 %1）").arg(vm.webtoonScrollY()));
        vm.webtoonSeek(2);
        check(qAbs(vm.webtoonScrollY() - 800.0) < 0.5,
              QStringLiteral("⑫ seek 到第 2 条 ⇒ 800（实际 %1）").arg(vm.webtoonScrollY()));

        //   ↑↓ = ¼ 屏；文件夹另给键（这里只验几何入口）
        vm.setWebtoonScrollY(0);
        vm.webtoonScrollStep(0.25);
        check(qAbs(vm.webtoonScrollY() - 50.0) < 0.5,
              QStringLiteral("⑫ ↑↓ 滚 ¼ 屏 = 50（实际 %1）").arg(vm.webtoonScrollY()));
        vm.webtoonScrollStep(-0.25);
        check(qAbs(vm.webtoonScrollY()) < 0.5,
              QStringLiteral("⑫ 反向 ¼ 屏回到 0（实际 %1）").arg(vm.webtoonScrollY()));

        //   自动滚动速度 = **逻辑像素/秒**（与幻灯片间隔是两个量）
        vm.setWebtoonSpeed(300);
        check(vm.webtoonSpeed() == 300,
              QStringLiteral("⑫ 滚动速度 300 px/s（实际 %1）").arg(vm.webtoonSpeed()));
        //   档位网格：加速 / 减速严格互逆（与幻灯片间隔同一套 `ladderNext`）
        {
            const int up = app::webtoonNextSpeed(120, +1);
            const int back = app::webtoonNextSpeed(up, -1);
            check(up > 120 && back <= 120,
                  QStringLiteral("⑫ 速度档位互逆（120 → %1 → %2）").arg(up).arg(back));
        }
        vm.setWebtoonSpeed(1);               // 低于下限 ⇒ 夹到 10
        check(vm.webtoonSpeed() == 10,
              QStringLiteral("⑫ 速度下限 10 px/s（实际 %1）").arg(vm.webtoonSpeed()));
        vm.setWebtoonSpeed(300);

        //   ←→ = 按 index 精确跳一条（顶部对齐）；倍率下限 = 屏宽 1/4
        vm.setWebtoonScrollY(0);
        vm.webtoonSeek(1);
        check(vm.cursor() == 1 && qAbs(vm.webtoonScrollY() - 400.0) < 1.0,
              QStringLiteral("⑫ seek 到下一条 ⇒ cursor 1、滚动 400（实际 %1 / %2）")
                  .arg(vm.cursor()).arg(vm.webtoonScrollY()));
        vm.setWebtoonZoom(0.05);             // 低于下限 ⇒ 夹到 0.25
        check(qAbs(vm.webtoonZoom() - 0.25) < 1e-6,
              QStringLiteral("⑫ 列宽倍率下限 = 屏宽 1/4（实际 %1）").arg(vm.webtoonZoom()));
        vm.webtoonZoomBy(1.1);
        check(vm.webtoonZoom() > 0.25 && vm.webtoonZoom() < 0.3,
              QStringLiteral("⑫ 倍率按 1.1 连续步进（实际 %1）").arg(vm.webtoonZoom()));
        vm.setWebtoonZoom(1.0);
        vm.setWebtoonScrollY(0);

        //   自动滚动：每帧推进 = `速度(px/s) × dt`
        vm.setWebtoonScrollY(0);
        vm.setPlaying(true);
        check(vm.playing(), QStringLiteral("⑫ 条漫里能开自动滚动"));
        vm.framePresented();
        {
            const qreal before = vm.webtoonScrollY();
            QThread::msleep(30);
            vm.framePresented();
            check(vm.webtoonScrollY() > before + 0.5,
                  QStringLiteral("⑫ 自动滚动推进了（%1 → %2）").arg(before).arg(vm.webtoonScrollY()));
        }
        vm.setPlaying(false);

        //   退出：位置回到"当前条目"（先回到第 2 条）
        vm.webtoonSeek(2);
        vm.setWebtoon(false);
        //   ★ 退出去以后 `cursor` 要等那一屏**备好**才更新（`updateDisplay` 才写）⇒ 等一下
        check(waitUntil([&] { return vm.cursor() == 2; }, 20000),
              QStringLiteral("⑫ 退出条漫 ⇒ 落在第 2 条（cursor %1）").arg(vm.cursor()));
    }

    // ══ ⑬ 条漫与页模式的视图态交接：zoom 口径不同，别互相污染 ══
    {
        const QString rootH = tmp.filePath(QStringLiteral("wt-handover"));
        QDir().mkpath(rootH);
        for (int i = 0; i < 2; ++i) {
            QImage img(QSize(400, 800), QImage::Format_RGB32);
            img.fill(Qt::darkCyan);
            img.save(QStringLiteral("%1/h%2.png").arg(rootH).arg(i), "PNG");
        }
        Sequence sq;
        const bool scanned = scanAll(sq, rootH);
        const int  n = sq.count();
        check(scanned && n == 2, QStringLiteral("⑬ 夹具：2 条（实际 %1）").arg(n));

        fetch::ViewerModel vm(2);
        vm.setSequence(&sq);
        vm.setViewport(200, 200, 1.0);
        check(waitUntil([&] { return vm.cursor() == 0 && !vm.imageA().isNull(); }, 30000),
              QStringLiteral("⑬ 第一屏上屏"));

        vm.setZoom(0.75);                       // 页模式：绝对倍率 0.75
        const qreal pageZoom = vm.zoom();
        vm.setWebtoon(true);
        //   ★ 单一事实源：两个倍率**各存各的**，切模式不拷贝 ⇒ 页模式那个原封不动
        check(qAbs(vm.zoom() - pageZoom) < 1e-6 && qAbs(vm.webtoonZoom() - 1.0) < 1e-6,
              QStringLiteral("⑬ 进条漫：页模式倍率不动（%1）、列宽倍率独立（%2）")
                  .arg(vm.zoom()).arg(vm.webtoonZoom()));

        //   条漫里改窗口大小：列宽倍率不跟着变（fit 与它无关）
        vm.setViewport(300, 300, 1.0);
        check(qAbs(vm.webtoonZoom() - 1.0) < 1e-6,
              QStringLiteral("⑬ 条漫里改窗口不改列宽倍率（实际 %1）").arg(vm.webtoonZoom()));

        vm.setPlaying(true);
        vm.setWebtoon(false);
        check(!vm.playing(), QStringLiteral("⑬ 退出条漫会停掉自动滚动"));
        check(qAbs(vm.zoom() - pageZoom) < 1e-6,
              QStringLiteral("⑬ 退出条漫 ⇒ 页模式倍率还原（%1 → %2）").arg(pageZoom).arg(vm.zoom()));
    }

    // ══ ⑭ 条漫的"进来 / 出去"与文件夹：进度不跳、文件夹能反复切 ══
    {
        const QString rootF = tmp.filePath(QStringLiteral("wt-folder"));
        QDir().mkpath(rootF + QStringLiteral("/a"));
        QDir().mkpath(rootF + QStringLiteral("/b"));
        for (const QString &sub : { QStringLiteral("a"), QStringLiteral("b") }) {
            QImage img(QSize(400, 800), QImage::Format_RGB32);
            img.fill(Qt::darkMagenta);
            img.save(QStringLiteral("%1/%2/p.png").arg(rootF, sub), "PNG");
        }
        Sequence sq;
        const bool scanned = scanAll(sq, rootF);
        const int  n = sq.count();
        check(scanned && n == 2, QStringLiteral("⑭ 夹具：两个文件夹各一条（实际 %1）").arg(n));

        fetch::ViewerModel vm(2);
        vm.setSequence(&sq);
        vm.setViewport(200, 200, 1.0);
        check(waitUntil([&] { return vm.cursor() == 0 && !vm.imageA().isNull(); }, 30000),
              QStringLiteral("⑭ 第一屏上屏"));

        vm.setZoom(0.4);                        // 页模式倍率 ≠ 1（正是"进度会跳"的那个条件）
        vm.jump(1);                             // ★ 从**第 1 条**进条漫：第 0 条的 y 恒为 0，测不出跳
        check(waitUntil([&] { return vm.cursor() == 1; }, 10000),
              QStringLiteral("⑭ 页模式跳到第 1 条"));
        vm.setWebtoon(true);
        check(vm.cursor() == 1,
              QStringLiteral("⑭ 进条漫：位置不跳（cursor %1，期望 1）").arg(vm.cursor()));
        vm.setWebtoon(false);
        check(waitUntil([&] { return vm.cursor() == 1; }, 20000),
              QStringLiteral("⑭ 出条漫：位置不跳（cursor %1，期望 1）").arg(vm.cursor()));

        //   文件夹：连续切两次都要生效（旧实现用 m_pos 当锚点 ⇒ 只会动一次）
        vm.setWebtoon(true);
        vm.stepFolder(+1);
        check(vm.cursor() == 1, QStringLiteral("⑭ 条漫 +1 文件夹 ⇒ 第 1 条（%1）").arg(vm.cursor()));
        vm.stepFolder(-1);
        check(vm.cursor() == 0, QStringLiteral("⑭ 条漫 -1 文件夹 ⇒ 回第 0 条（%1）").arg(vm.cursor()));
        vm.stepFolder(+1);
        check(vm.cursor() == 1, QStringLiteral("⑭ 再 +1 仍生效 ⇒ 第 1 条（%1）").arg(vm.cursor()));
        vm.setWebtoon(false);
    }

    // ══ ⑤ 真素材（`-d <目录>`）：可选，用真实图集跑同一件事 ══
    //   ★ 只读素材：不写进度文件、不改设置。用途 = 手工验收（第 9 节清单）。
    if (!realDir.isEmpty()) {
        Sequence sq;
        QElapsedTimer scanClock;
        scanClock.start();
        const bool scanned = scanAll(sq, realDir);
        check(scanned, QStringLiteral("⑤ 真素材：扫描跑完（%1 条，用时 %2 ms）")
                           .arg(sq.count()).arg(scanClock.elapsed()));
        if (scanned && sq.count() > 100) {
            for (int layout = 0; layout < 2; ++layout) {
                fetch::ViewerModel vm(8);
                vm.setSequence(&sq);
                vm.setDoublePage(layout == 1);
                vm.setIntervalMs(0);
                //   只播 10 秒：这里要看的是"**一直在动**"，不是"播到末尾"（真图集有上万条）
                PlayResult r;
                int last = vm.cursor();
                QObject::connect(&vm, &fetch::ViewerModel::currentChanged, &vm, [&] {
                    if (vm.cursor() != last) {
                        ++r.advanced;
                        last = vm.cursor();
                    }
                });
                QElapsedTimer t;
                t.start();
                vm.setPlaying(true);
                const int half = 5000;
                QElapsedTimer pump;
                pump.start();
                while (pump.elapsed() < half) {             // 前一半（每轮喂一帧）
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
                    vm.framePresented();
                    QThread::msleep(0);
                }
                const int firstHalf = r.advanced;
                pump.restart();
                while (pump.elapsed() < half) {             // 后一半
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
                    vm.framePresented();
                    QThread::msleep(0);
                }
                r.ms = t.elapsed();
                r.reached = vm.cursor();
                vm.setPlaying(false);
                const QString mode = (layout == 1) ? QStringLiteral("双幅") : QStringLiteral("单幅");
                check(r.advanced > 20,
                      QStringLiteral("⑤ 真素材 / %1 / 0ms：10 秒内推进 %2 屏（不再冻结）")
                          .arg(mode).arg(r.advanced));
                check(r.advanced - firstHalf > 0,
                      QStringLiteral("⑤ 真素材 / %1：后半程仍在推进（后半 %2 屏）")
                          .arg(mode).arg(r.advanced - firstHalf));
            }
        } else if (scanned) {
            qInfo().noquote() << QStringLiteral("[viewerselftest] 跳过⑤：素材太少（%1 条）")
                                     .arg(sq.count());
        }
    }

    // ══ ⑥ 设置：预取张数（= viewer 的 `L`）的落盘与范围 ══
    //   ★ 用户 2026-11-05 报的 bug：设置页选 0，重启后是 3、运行时也不生效 ——
    //     根因是 `UiModel::setPrefetchWindow` 里**自己又夹了一次** `qBound(3, …)`，
    //     和 `AppSettings` 的 `qBound(0, …)` 不一致（选 0 被夹成 3；3 早就存过 ⇒
    //     "没变就 return" 直接命中 ⇒ 既没落盘、也没通知 viewer）。
    //   ⇒ 这里钉住"边界只有一处（AppSettings）、改完立刻落盘、读回来还是那个值"。
    //   ★ 隔离用 Qt 自己的 test mode（`QStandardPaths::setTestModeEnabled`）：
    //     产品里没有设置文件 env 后门（用户 2026-11-04 定），而 `XDG_CONFIG_HOME`
    //     在 Windows 上不生效 ⇒ 绝不能让测试写到用户的真设置里。
    {
        QStandardPaths::setTestModeEnabled(true);
        const QString settingsPath =
            QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation)
            + QStringLiteral("/settings.json");
        QFile::remove(settingsPath);
        qInfo().noquote() << QStringLiteral("[viewerselftest] ⑥ 设置文件（测试隔离）：%1")
                                 .arg(QDir::toNativeSeparators(settingsPath));
        {
            //   边界只有一处（AppSettings），且 setter **不写盘**（2026-11-06 用户定）。
            app::AppSettings s;
            s.load();
            check(s.prefetchWindow() == 1,
                  QStringLiteral("⑥ 设置：默认预取 1（实际 %1）").arg(s.prefetchWindow()));
            s.setPrefetchWindow(0);
            check(s.prefetchWindow() == 0,
                  QStringLiteral("⑥ 设置：选 0 **不被夹成 3**（实际 %1）").arg(s.prefetchWindow()));
            s.setPrefetchWindow(-5);
            check(s.prefetchWindow() == 0,
                  QStringLiteral("⑥ 设置：下限 0（实际 %1）").arg(s.prefetchWindow()));
            s.setPrefetchWindow(999);
            check(s.prefetchWindow() == 8,
                  QStringLiteral("⑥ 设置：上限 8（实际 %1）").arg(s.prefetchWindow()));
            s.setPrefetchWindow(6);
            check(s.dirty(), QStringLiteral("⑥ 设置：setter 只标脏、不写盘"));
            s.saveNow();
            check(!s.dirty(), QStringLiteral("⑥ 设置：saveNow 清脏标记"));
        }
        {
            app::AppSettings after;
            after.load();
            check(after.prefetchWindow() == 6,
                  QStringLiteral("⑥ 设置：saveNow 之后文件里是 6（实际 %1）")
                      .arg(after.prefetchWindow()));
        }
        {
            //   ★ 草稿模型（用户 2026-11-06 定）：对话框打开时拷一份，编辑只改拷贝；
            //     「确定」才应用成生效设置并写盘；「取消」什么都不做（不需要回滚）。
            app::UiModel ui;
            ui.setPrefetchWindow(8);
            check(ui.prefetchWindow() == 8,
                  QStringLiteral("⑥ 设置：UiModel 收到 8（实际 %1）").arg(ui.prefetchWindow()));
            {
                app::AppSettings unwritten;
                unwritten.load();
                check(unwritten.prefetchWindow() == 6,
                      QStringLiteral("⑥ 设置：经 UiModel 改也不自动写盘（文件仍是 6，实际 %1）")
                          .arg(unwritten.prefetchWindow()));
            }

            //   ★ 底栏的「加速 / 减速」调的是 `ui.stepWebtoonSpeed(dir)`：
            //     它必须是 **Q_INVOKABLE**，否则 QML 那边调不到（静默失败，2026-12-08 踩到）
            check(QMetaObject::invokeMethod(&ui, "stepWebtoonSpeed", Q_ARG(int, +1))
                      && QMetaObject::invokeMethod(&ui, "stepSlideshowInterval", Q_ARG(int, -1)),
                  QStringLiteral("⑥ 加速 / 减速在 QML 侧可达（Q_INVOKABLE）"));

            ui.beginSettingsEdit();
            ui.settingsDraft()->setPrefetchWindow(4);
            check(ui.prefetchWindow() == 8,
                  QStringLiteral("⑥ 草稿：编辑**不影响生效设置**（仍是 8，实际 %1）")
                      .arg(ui.prefetchWindow()));
            {
                app::AppSettings untouched;
                untouched.load();
                check(untouched.prefetchWindow() == 6,
                      QStringLiteral("⑥ 草稿：编辑**不写盘**（文件仍是 6，实际 %1）")
                          .arg(untouched.prefetchWindow()));
            }
            //   丢弃草稿 = 「取消」：重新拷一份即可，没有"还原"动作
            ui.beginSettingsEdit();
            check(ui.prefetchWindow() == 8 && ui.settingsDraft()->prefetchWindow() == 8,
                  QStringLiteral("⑥ 草稿：取消 = 重新拷贝，生效值与文件都不变"));

            ui.settingsDraft()->setPrefetchWindow(4);
            ui.applySettingsEdit();                     // = 「确定」
            check(ui.prefetchWindow() == 4,
                  QStringLiteral("⑥ 草稿：确定后生效值是 4（实际 %1）").arg(ui.prefetchWindow()));
            {
                app::AppSettings fresh;
                fresh.load();
                check(fresh.prefetchWindow() == 4,
                      QStringLiteral("⑥ 草稿：确定后文件里是 4（实际 %1）")
                          .arg(fresh.prefetchWindow()));
            }

            //   「恢复默认」只重置表单（草稿）：不关框、不写盘；「确定」才生效
            ui.beginSettingsEdit();
            ui.settingsDraft()->setPrefetchWindow(7);
            ui.resetSettingsEditToDefaults();
            check(ui.settingsDraft()->prefetchWindow() == 1 && ui.prefetchWindow() == 4,
                  QStringLiteral("⑥ 恢复默认：只重置草稿（草稿 1、生效仍 4）"));
            ui.applySettingsEdit();
            check(ui.prefetchWindow() == 1,
                  QStringLiteral("⑥ 恢复默认：确定后生效（预取 1，实际 %1）")
                      .arg(ui.prefetchWindow()));
            app::AppSettings afterReset;
            afterReset.load();
            check(afterReset.prefetchWindow() == 1 && afterReset.intervalMs() == 1000,
                  QStringLiteral("⑥ 草稿：恢复默认落盘（预取 %1，间隔 %2 ms）")
                      .arg(afterReset.prefetchWindow()).arg(afterReset.intervalMs()));
        }
        QFile::remove(settingsPath);
    }

    return check.finish();
}

}  // namespace

int main(int argc, char *argv[])
{
    const QString dir = testsupport::dirArg(argc, argv);
    return testsupport::suiteMain(argc, argv, [dir] { return runViewerSelfTest(dir); });
}
