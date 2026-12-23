#include "testsupport.h"

//   ★ 占位图的目标尺寸规则是**产品口径**（等比装进 1920×1080 / 1080×1080 方图），
//     测试直接引用实现，避免在测试里再抄一份常量。
#include "canvassource.h"
#include "gpuscale.h"
#include "placeholder.h"
#include "cputopology.h"
#include "prefetchdepth.h"

#include <QByteArray>
#include <QColor>
#include <QColorSpace>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QImage>
#include <QObject>
#include <QSet>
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
//     ① 双幅 / 0ms / 预取开 ⇒ 播到底（旧实现卡死）
//     ② 单幅 / 0ms / 预取关 ⇒ 播到底（关掉 = 只备本屏，前端行为不变）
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

//   大图路由夹具：只把长边做到 3840 阈值以上，像素只有一行（JPEG 仍很小）。
//   额外塞入合法 ICC：DirectTile 的顺序流明确拒绝 ICC（与真机触发条件一致），
//   回退普通整解仍可解；用最少资源覆盖 DirectTile 失败回退路径。
bool makeHugeImage(const QString &dir, const QString &name)
{
    if (!QDir().mkpath(dir)) return false;
    QImage img(QSize(3841, 1), QImage::Format_RGB32);
    img.fill(QColor(80, 120, 160));
    const QString path = dir + QLatin1Char('/') + name;
    if (!img.save(path, "JPG", 95)) return false;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return false;
    const QByteArray jpg = f.readAll();
    f.close();
    if (jpg.size() < 2 || quint8(jpg.at(0)) != 0xFF || quint8(jpg.at(1)) != 0xD8)
        return false;
    const QByteArray icc = QColorSpace(QColorSpace::SRgb).iccProfile();
    if (icc.isEmpty() || icc.size() > 65000) return false;
    QByteArray seg;
    seg.append(char(0xFF));
    seg.append(char(0xE2));
    const int len = 2 + 12 + 2 + icc.size();
    seg.append(char((len >> 8) & 0xFF));
    seg.append(char(len & 0xFF));
    seg.append("ICC_PROFILE\0", 12);
    seg.append(char(1));
    seg.append(char(1));
    seg.append(icc);
    const QByteArray out = jpg.left(2) + seg + jpg.mid(2);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
    return f.write(out) == out.size();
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

//   扮演显示器：给 viewer 一帧呈现回调。页模式下这一帧就是"当前屏已呈现过一帧"
//   的回执（人工翻页 / 幻灯片挂钟都以它为准）；不使用 QML 的测试要主动喂。
void presentFrame(fetch::ViewerModel &vm)
{
    vm.framePresented();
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
    //   页模式幻灯片由单发停留闹钟驱动，且要等呈现回执；这里扮演显示器，每拍喂一帧。
    while (t.elapsed() < timeoutMs && !r.stopped) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
        presentFrame(vm);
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

        // ══ ① 双幅 / 0ms / 预取开（深度自动顶到核数）：旧实现卡死的那一条 ══
        {
            fetch::ViewerModel vm(true, true, nullptr);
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
                  QStringLiteral("① 双幅 / 0ms / 预取开：播到末尾自己停播（推进 %1 屏、用时 %2 ms）")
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

        // ══ ② 单幅 / 0ms / 预取关：只备本屏也得照常播 ══
        {
            fetch::ViewerModel vm(false, true, nullptr);
            vm.setSequence(&sq);
            vm.setIntervalMs(0);
            const PlayResult r = play(vm, 20000);
            const int lastStart = sq.count() - 1;
            check(r.stopped,
                  QStringLiteral("② 单幅 / 0ms / 预取关：播到末尾自己停播（推进 %1 屏、用时 %2 ms）")
                      .arg(r.advanced).arg(r.ms));
            check(r.reached == lastStart,
                  QStringLiteral("② 单幅 / 预取关：停在最后一屏（cursor=%1，期望 %2）")
                      .arg(r.reached).arg(lastStart));
        }

        // ══ ②b 最小停留：两屏之间的间隔 ≈ interval（锚点是**上屏时刻**）══
        //   闹钟走真实事件循环。
        {
            fetch::ViewerModel vm(true, true, nullptr);
            vm.setSequence(&sq);
            vm.jumpNow(0);
            check(waitUntil([&] { return !vm.imageA().isNull(); }, 5000),
                  QStringLiteral("②b 先等第一屏上屏"));
            vm.setIntervalMs(120);
            const int start = vm.cursor();
            QElapsedTimer t;
            t.start();
            vm.setPlaying(true);
            while (t.elapsed() < 800 && vm.playing()) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
                presentFrame(vm);
                QThread::msleep(0);
            }
            vm.setPlaying(false);
            const int screens = vm.cursor() - start;
            check(screens >= 3 && screens <= 8,
                  QStringLiteral("②b 800ms / 最小停留 120ms ⇒ 约 6 屏（实际 %1）").arg(screens));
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
                fetch::ViewerModel vm(true, true, nullptr);
                vm.setSequence(&sqB);
                vm.setIntervalMs(0);
                vm.jumpNow(6);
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
            fetch::ViewerModel vm(true, true, nullptr);
            vm.setSequence(&sqC);
            vm.setIntervalMs(0);
            vm.jumpNow(5);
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
                fetch::ViewerModel vm(true, true, nullptr);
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

        fetch::ViewerModel vm(true, true, nullptr);
        vm.setSequence(&sq);
        vm.setViewport(200, 200, 1.0);            // 设备像素 200×200
        check(waitUntil([&] { return vm.cursor() == 0 && !vm.imageA().isNull(); }, 30000),
              QStringLiteral("⑧ 第一屏上屏"));
        presentFrame(vm);                           // 第一屏的呈现回执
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
        presentFrame(vm);
        check(qAbs(vm.zoom() - 0.5) < 1e-6,
              QStringLiteral("⑧ 锁定保住 zoom（期望 0.5，实际 %1）").arg(vm.zoom()));
        check(qAbs(vm.panY()) < 1e-6,
              QStringLiteral("⑧ 锁定 + 向前：位置回到页顶（panY %1）").arg(vm.panY()));

        // ② 锁定 + 向后翻：位置到**上一页底部**
        vm.stepPage(-1);
        check(waitUntil([&] { return vm.cursor() == 0; }, 30000),
              QStringLiteral("⑧ 锁定 + 向后：退回第 1 屏"));
        presentFrame(vm);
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

        fetch::ViewerModel vm(true, true, nullptr);
        vm.setSequence(&sq);
        vm.setViewport(200, 200, 1.0);
        check(waitUntil([&] { return vm.cursor() == 0 && !vm.imageA().isNull(); }, 30000),
              QStringLiteral("⑨ 第一屏上屏"));
        presentFrame(vm);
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
        presentFrame(vm);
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

        fetch::ViewerModel vm(true, true, nullptr);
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

        //   ★ 页模式滚轮缩放以**指针（逻辑像素）**为锚点（设计 01 §591，2026-12-10 接线）。
        //     判据：1:1、panX=100 时锚点 (50,50) 下的内容点在放大后仍在指针下。
        vm.setViewport(200, 200, 1.0);
        vm.zoomToRatio(1.0);                            // 1:1 ⇒ 全幅 400×600，横向余量 200
        vm.panBy(-100, 0);                              // 往左拖 100 ⇒ panX = 100（逻辑像素）
        check(qAbs(vm.panX() - 100.0) < 1.0,
              QStringLiteral("⑩ 锚点夹具：panX = 100（实际 %1）").arg(vm.panX()));
        //   放大一档（1.00 → 1.10）：内容点 = (100+50)/1 = 150 ⇒ 新 pan = 150×1.1 − 50 = 115
        vm.zoomStepAt(+1, 50, 50);
        check(qAbs(vm.zoom() - 1.10) < 1e-6 && qAbs(vm.panX() - 115.0) < 1.0,
              QStringLiteral("⑩ 滚轮以指针为锚点：zoom 1.1、panX 115（实际 %1 / %2）")
                  .arg(vm.zoom()).arg(vm.panX()));

        //   ★ 键盘/菜单的 +/- 没有指针 ⇒ 以**视口中心**为锚点；不能走 zoomToRatio
        //     （那会把 pan 归零，画面跳回左上角）。1:1、pan=(100,100) 时，
        //     中心 (100,100) 放大一档：内容中心 200×1.1=220 ⇒ pan 120。
        vm.zoomToRatio(1.0);
        vm.panBy(-100, -100);                       // panX=100, panY=100
        vm.zoomStep(+1);                            // 1.00 → 1.10，以视口中心为锚点
        check(qAbs(vm.zoom() - 1.10) < 1e-6
                  && qAbs(vm.panX() - 120.0) < 1.0
                  && qAbs(vm.panY() - 120.0) < 1.0,
              QStringLiteral("⑩ 键盘 +/- 以屏幕中心缩放且保留 pan：zoom 1.1、pan 120/120（实际 %1 / %2 / %3）")
                  .arg(vm.zoom()).arg(vm.panX()).arg(vm.panY()));

        //   ★ 缩放下限（用户 2026-12-23）：25% 已小于半屏时下限 25%，否则按半屏缩放。
        //     400×600 在 72×108 视口下 fit=18%，半屏=9%；fit 本身也要是档位。
        vm.setViewport(72, 108, 1.0);
        vm.setFitMode(1);                            // 适应窗口 ⇒ 18%
        check(qAbs(vm.zoom() - 0.18) < 1e-6,
              QStringLiteral("⑩ 下限夹具：fit=18%（实际 %1）").arg(vm.zoom()));
        vm.zoomStep(+1);
        check(qAbs(vm.zoom() - 0.25) < 1e-6,
              QStringLiteral("⑩ 18% 放大到 25%（实际 %1）").arg(vm.zoom()));
        vm.zoomStep(-1);
        check(qAbs(vm.zoom() - 0.18) < 1e-6,
              QStringLiteral("⑩ 25% 缩小回到整幅 fit=18%（实际 %1）").arg(vm.zoom()));
        vm.zoomStep(-1);
        check(qAbs(vm.zoom() - 0.09) < 1e-6,
              QStringLiteral("⑩ 18% 缩小到半屏下限 9%（实际 %1）").arg(vm.zoom()));
        vm.zoomStep(-1);
        check(qAbs(vm.zoom() - 0.09) < 1e-6,
              QStringLiteral("⑩ 半屏下限以下不再缩小（实际 %1）").arg(vm.zoom()));
        vm.zoomStep(+1);
        check(qAbs(vm.zoom() - 0.18) < 1e-6,
              QStringLiteral("⑩ 从半屏下限放大回 18%（实际 %1）").arg(vm.zoom()));

        //   fit=50% ⇒ 25% 正好是半屏，下限保持 25%，不再生成 12.5% 档
        vm.setViewport(200, 300, 1.0);
        vm.setFitMode(1);
        vm.zoomToRatio(0.25);
        vm.zoomStep(-1);
        check(qAbs(vm.zoom() - 0.25) < 1e-6,
              QStringLiteral("⑩ fit=50% 时下限保持 25%（实际 %1）").arg(vm.zoom()));

        //   fit=30%：档位表里没有 30%，它本身也必须可回（不然缩到 25% 后只能到 33%）。
        vm.setViewport(120, 180, 1.0);
        vm.setFitMode(1);
        check(qAbs(vm.zoom() - 0.30) < 1e-6,
              QStringLiteral("⑩ fit=30% 夹具（实际 %1）").arg(vm.zoom()));
        vm.zoomStep(-1);
        check(qAbs(vm.zoom() - 0.25) < 1e-6,
              QStringLiteral("⑩ 30% 缩小到 25%（实际 %1）").arg(vm.zoom()));
        vm.zoomStep(+1);
        check(qAbs(vm.zoom() - 0.30) < 1e-6,
              QStringLiteral("⑩ 25% 放大回到 fit=30%（实际 %1）").arg(vm.zoom()));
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

        fetch::ViewerModel vm(true, true, nullptr);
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
        //   ★ 双幅**按高度对齐**（用户 2026-12-09）：两页高矮不同时，矮的那页放大到同高、
        //     各自用自己的缩放；画布宽 = 各自缩放后的宽之和。
        //     夹具：400×800 与 600×600（第二页矮）⇒ 画布高 800、第二页放大 800/600
        //     ⇒ 宽 600×800/600 = 800 ⇒ 画布 400 + 800 = 1200
        {
            const QString root2 = tmp.filePath(QStringLiteral("pairheight"));
            QDir().mkpath(root2);
            QImage i0(QSize(400, 800), QImage::Format_RGB32); i0.fill(QColor(50, 90, 180));
            QImage i1(QSize(600, 600), QImage::Format_RGB32); i1.fill(QColor(180, 90, 50));
            i0.save(root2 + QStringLiteral("/h0.png"), "PNG");
            i1.save(root2 + QStringLiteral("/h1.png"), "PNG");
            Sequence sq2;
            const bool ok2 = scanAll(sq2, root2);
            check(ok2 && sq2.count() == 2, QStringLiteral("⑪ 夹具：两页不同高（%1 条）").arg(sq2.count()));
            fetch::ViewerModel vm2(true, true, nullptr);
            vm2.setSequence(&sq2);
            vm2.setDoublePage(true);
            vm2.setViewport(2000, 1000, 1.0);
            check(waitUntil([&] { return vm2.keyCount() == 2 && !vm2.imageA().isNull()
                                       && !vm2.imageB().isNull(); }, 30000),
                  QStringLiteral("⑪ 不同高两页都上屏"));
            check(vm2.canvasWidth() == 1200 && vm2.canvasHeight() == 800,
                  QStringLiteral("⑪ 双幅按高对齐：画布 %1×%2（期望 1200×800）")
                      .arg(vm2.canvasWidth()).arg(vm2.canvasHeight()));
            //   ★ 几何一律读**留存清单**（`CanvasSource`，设备像素）——模型的唯一事实源；
            //     逻辑像素那把尺子（tileA*/tileB*）已随 QML 一起删掉（2026-12-10）。
            auto *cs2 = dynamic_cast<app::CanvasSource *>(&vm2);
            //   清单是**图到了才填**的（缺图那条计划无效），等它两条都就位
            waitUntil([&] { return cs2 && !cs2->surfaceDstRect(0).isEmpty()
                                     && !cs2->surfaceDstRect(1).isEmpty(); }, 10000);
            const QRect a2 = cs2 ? cs2->surfaceDstRect(0) : QRect();
            const QRect b2 = cs2 ? cs2->surfaceDstRect(1) : QRect();
            check(cs2 && qAbs(a2.height() - b2.height()) <= 1,
                  QStringLiteral("⑪ 双幅两页显示同高（%1 / %2）")
                      .arg(a2.height()).arg(b2.height()));
            check(qAbs(double(b2.width()) / qMax(1, b2.height()) - 1.0) < 1e-3,
                  QStringLiteral("⑪ 矮页保持自己的宽高比（%1）")
                      .arg(double(b2.width()) / qMax(1, b2.height())));
        }

        //   ★ 窗口缩放（viewport 变化）⇒ 留存清单必须**跟着重算**（2026-12-09 用户抓到过：
        //     QML 侧漏了 pushViewport ⇒ 几何停在旧视口）。判据：fit 重算后
        //     scale 变小、目标矩形落进新窗口、并在新视口内。
        if (auto *cs = dynamic_cast<app::CanvasSource *>(&vm)) {
            const qreal sc0 = cs->surfaceScale(0);
            const QRect d0 = cs->surfaceDstRect(0);
            vm.setViewport(100, 100, 1.0);      // 视口减半
            const qreal sc1 = cs->surfaceScale(0);
            const QRect d1 = cs->surfaceDstRect(0);
            check(sc1 < sc0 - 1e-6 && d1.width() <= 100 && d1.height() <= 100 && !d1.isEmpty(),
                  QStringLiteral("⑪ 视口变小 ⇒ 清单重算（scale %1→%2，目标 %3×%4 ≤ 100）")
                      .arg(sc0, 0, 'f', 3).arg(sc1, 0, 'f', 3)
                      .arg(d1.width()).arg(d1.height()));
            vm.setViewport(200, 200, 1.0);      // 复原（后面的断言按 200 算）
            Q_UNUSED(d0);
        }

        //   ★ 留存清单（用户 2026-12-09）：页模式也往**同一份**"画面上的每张图"里填，
        //     口径与条漫一致（scale = zoom = 物理像素/源像素；目标矩形 = 切片物理像素；
        //     原图矩形 = 目标矩形按 scale 反推）。缺图先不填，图到了再填一次。
        {
            int withImage = 0;
            bool geomOk = true;
            QString detail;
            for (int k = 0; k < 6; ++k) {
                QObject *su = vm.slotAt(k);
                if (!su || !su->property("used").toBool()) continue;
                const QImage im = su->property("image").value<QImage>();
                if (im.isNull()) continue;
                ++withImage;
                const QRect src = su->property("srcRect").toRect();
                const QRect dst = su->property("dstRect").toRect();
                const qreal sc = su->property("scale").toDouble();
                //   反推关系：dst 的物理尺寸 ÷ 源尺寸 = scale（±0.5 px/±1e-3 容差）
                const bool ok = src.width() > 0 && src.height() > 0 && dst.width() > 0
                                && dst.height() > 0 && qAbs(double(dst.width()) / src.width() - sc) < 0.02
                                && qAbs(double(dst.height()) / src.height() - sc) < 0.02;
                if (!ok) {
                    geomOk = false;
                    detail = QStringLiteral("src %1×%2 dst %3×%4 scale %5")
                                 .arg(src.width()).arg(src.height())
                                 .arg(dst.width()).arg(dst.height()).arg(sc, 0, 'f', 3);
                }
            }
            check(withImage == 1 && geomOk,
                  QStringLiteral("⑪ 页模式也进留存清单（%1 条，几何%2 %3）")
                      .arg(withImage).arg(geomOk ? QStringLiteral("对") : QStringLiteral("错"))
                      .arg(detail));
        }

        //   ★ 拖拽口径（2026-12-10）：`panBy` 收**逻辑像素**，换算成设备像素只在模型里做一次。
        //     QML 侧不许再乘 dpr —— 那会让 dpr=2 的屏上拖拽 2 倍快（当天修掉的回归）。
        //     判据：dpr=2、1:1 缩放下拖 10 逻辑像素 ⇒ pan 变化 20 **设备**像素。
        {
            vm.setViewport(100, 100, 2.0);       // 逻辑 100×100 ⇒ 设备 200×200
            vm.zoomToRatio(1.0);                 // 1:1（设备口径）⇒ 画布 400×800，横纵都有余量
            const qreal before = vm.panX();
            vm.panBy(-10, 0);                    // 往左拖 10 逻辑像素
            check(qAbs(vm.panX() - (before + 20)) < 1.0,
                  QStringLiteral("⑪ panBy 收逻辑像素：dpr=2 拖 10 ⇒ pan +20（%1 → %2）")
                      .arg(before).arg(vm.panX()));
        }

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

        fetch::ViewerModel vm(true, true, nullptr);
        vm.setSequence(&sq);
        vm.setViewport(200, 200, 1.0);
        check(waitUntil([&] { return vm.cursor() == 0 && !vm.imageA().isNull(); }, 30000),
              QStringLiteral("⑫ 第一屏上屏"));

        vm.setWebtoon(true);
        check(vm.webtoon(), QStringLiteral("⑫ 进入条漫模式"));
        //   ★ 还没解出来的条目：**留空但占着位置**（用户 2026-12-09）——
        //     不画占位图，但矩形/高度照旧，所以滚动时版面不会因为"图没来"而挪动。
        {
            int used = 0, withRect = 0, prefetch = 0;
            for (int k = 0; k < 6; ++k) {
                QObject *sl = vm.slotAt(k);
                if (!sl || !sl->property("used").toBool()) continue;
                ++used;
                if (!sl->property("dstRect").toRect().isEmpty()) ++withRect;
                //   屏外"下一张"：只上传、不画（用户 2026-12-09："只向前多上传一张"），
                //   所以它占着槽位、目标矩形是空的 —— 只允许有一张，且必须是最后那槽。
                else if (k == used - 1) ++prefetch;
            }
            check(used > 0 && withRect + 1 == used && prefetch == 1,
                  QStringLiteral("⑫ 没解出来的条目也占着位置（画 %1 + 预取 %2 = %3 槽）")
                      .arg(withRect).arg(prefetch).arg(used));
        }

        //   窗口里的条目要真的被派活/解码（`reconcile` 的条漫分支），槽位里才有图
        check(waitUntil([&] {
                  QObject *q = vm.slot0();
                  return q && q->property("used").toBool()
                         && !q->property("image").value<QImage>().isNull();
              }, 30000),
              QStringLiteral("⑫ 槽位 0 拿到图（解码窗口已按条漫派活）"));
        //   满宽：列宽 200 ⇒ 每条 400×800 → 200×400；三条总高 2400（不依赖设备的单位，
        //   对 QML 是总高 1200 逻辑像素）。上限 = 总高 − 窗高/G = 2400 − 400 = 2000，
        //   换成逻辑像素 = 2000 × 0.5 / 1 = 1000。
        vm.setWebtoonScrollY(1e6);           // 推到底 ⇒ 被夹在上限
        check(qAbs(vm.webtoonScrollY() - 1000.0) < 1.0,
              QStringLiteral("⑫ 滚到底 = 上限 1000 逻辑像素（实际 %1）")
                  .arg(vm.webtoonScrollY()));

        vm.setWebtoonScrollY(0);
        check(vm.webtoonIndex() == 0, QStringLiteral("⑫ 顶部 ⇒ 第 0 条"));
        QObject *s0 = vm.slot0();
        check(s0 && s0->property("used").toBool() && qAbs(s0->property("index").toInt()) == 0,
              QStringLiteral("⑫ 槽位 0 装的是第 0 条"));
        //   ★ 渲染契约（用户 2026-12-09）：模型给出 (scale, 源矩形, 目标矩形)，全物理像素。
        //     视图 200×200 @dpr1、列宽 200、源 400×800 ⇒ scale = 屏宽物理 × 倍率 / 源宽 = 0.5
        {
            const QRect dst = s0->property("dstRect").toRect();
            const QRect src = s0->property("srcRect").toRect();
            const qreal sc = s0->property("scale").toDouble();
            check(qAbs(sc - 0.5) < 1e-6,
                  QStringLiteral("⑫ 缩放 = 屏宽×倍率/源宽 = 0.5（实际 %1）").arg(sc, 0, 'f', 4));
            check(dst == QRect(0, 0, 200, 200),
                  QStringLiteral("⑫ 目标矩形 = 窗口顶部整段（实际 %1,%2 %3×%4）")
                      .arg(dst.x()).arg(dst.y()).arg(dst.width()).arg(dst.height()));
            check(src == QRect(0, 0, 400, 400),
                  QStringLiteral("⑫ 源矩形 = 目标 200 行 ÷ 0.5 = 400 源行（实际 %1,%2 %3×%4）")
                      .arg(src.x()).arg(src.y()).arg(src.width()).arg(src.height()));
        }

        //   ★ 1:1 推进（用户 2026-12-09 的稳定解）：滚动 Δ 设备像素 ⇒ 内容在屏上移 Δ，
        //     画布顶对应的源行前进 Δ/scale；框高由两条顶边相减，所以误差不累积。
        {
            auto chain = [&](qreal y, int *offY, int *srcTop) {
                vm.setWebtoonScrollY(y);
                QObject *q = vm.slot0();
                *offY = q->property("off").toPoint().y();
                *srcTop = q->property("srcRect").toRect().top();
            };
            int o0 = 0, t0 = 0, o1 = 0, t1 = 0;
            chain(0.0, &o0, &t0);
            chain(100.0, &o1, &t1);          // dpr = 1 ⇒ 100 逻辑像素 = 100 设备像素
            check(o1 - o0 == 100 && t1 - t0 == 200,
                  QStringLiteral("⑫ 滚 100 ⇒ off %1→%2（应 +100）、源行 %3→%4（应 +200）")
                      .arg(o0).arg(o1).arg(t0).arg(t1));
        }
        //   总高（不依赖设备）= 3 × 800 = 2400；屏上 = ×0.5 = 1200；滚动上限 = 1200 − 200 = 1000
        vm.setWebtoonScrollY(99999);
        check(qAbs(vm.webtoonScrollY() - 1000.0) < 0.51,
              QStringLiteral("⑫ 滚动上限 = 总高 − 窗高 = 1000（实际 %1）").arg(vm.webtoonScrollY()));

        //   滚到 350：第 0 条只剩顶部 50 在屏上（源行 700 起 100 行），第 1 条从窗口第 50 行开始
        vm.setWebtoonScrollY(350);
        {
            const QRect dst0 = vm.slot0()->property("dstRect").toRect();
            const QRect src0 = vm.slot0()->property("srcRect").toRect();
            check(dst0 == QRect(0, 0, 200, 50),
                  QStringLiteral("⑫ 槽 0 目标矩形 = 窗口 0..50（实际 %1,%2 %3×%4）")
                      .arg(dst0.x()).arg(dst0.y()).arg(dst0.width()).arg(dst0.height()));
            check(src0.y() == 700 && src0.height() == 100,
                  QStringLiteral("⑫ 槽 0 源矩形 = 源行 700 起 100（实际 y=%1 h=%2）")
                      .arg(src0.y()).arg(src0.height()));
            const QRect dst1 = vm.slot1()->property("dstRect").toRect();
            check(dst1.y() == 50 && dst1.height() == 150,
                  QStringLiteral("⑫ 槽 1 目标矩形从 50 起 150 行（实际 y=%1 h=%2）")
                      .arg(dst1.y()).arg(dst1.height()));
        }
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
        vm.setWebtoonZoom(0.5);              // 列宽 100 ⇒ scale = 0.25
        check(qAbs(vm.webtoonItemOffsetPx() - 700.0) < 1.0,
              QStringLiteral("⑫ 改倍率后位置不动：偏移 %1（该是 700）")
                  .arg(vm.webtoonItemOffsetPx()));
        check(qAbs(vm.slot0()->property("scale").toDouble() - 0.25) < 1e-6,
              QStringLiteral("⑫ 倍率 0.5 ⇒ scale = 0.25（实际 %1）")
                  .arg(vm.slot0()->property("scale").toDouble()));
        vm.setWebtoonZoom(1.0);

        //   ★ 接缝：相邻两条的目标矩形必须**首尾相接**（不留 1 px 画布底色）。
        //     用非整数的列宽逼出取整（0.333 × 200 = 66.6 ⇒ 理想条高 133.2），
        //     模型把条高量化到物理像素、目标矩形用整数 ⇒ `slot0.bottom()+1 == slot1.top()`。
        {
            vm.setWebtoonScrollY(0);
            vm.setWebtoonZoom(0.333);
            //   ★ 槽位是**懒计算缓存**（用户 2026-12-09：画布按 y 现算）⇒ 先走一次取用点
            if (auto *c = dynamic_cast<app::CanvasSource *>(&vm)) c->surfaceCount();
            int joined = 0, pairs = 0;
            int prevBottom = -1;
            for (int k = 0; k < 6; ++k) {
                QObject *sl = vm.slotAt(k);
                if (!sl || !sl->property("used").toBool()) continue;
                const QRect dst = sl->property("dstRect").toRect();
                if (dst.isEmpty()) continue;
                if (prevBottom >= 0) { ++pairs; if (dst.top() == prevBottom + 1) ++joined; }
                prevBottom = dst.bottom();
            }
            check(pairs > 0 && joined == pairs,
                  QStringLiteral("⑫ 相邻槽位无接缝（%1/%2 对相接）").arg(joined).arg(pairs));
            vm.setWebtoonZoom(1.0);
            vm.setWebtoonScrollY(0);
        }

        //   滚过第一条的底边 ⇒ 当前条目变成第 1 条
        vm.setWebtoonScrollY(420);
        check(vm.webtoonIndex() == 1,
              QStringLiteral("⑫ 滚过 400 ⇒ 当前条目变第 1 条（实际 %1）").arg(vm.webtoonIndex()));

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
        vm.zoomStep(+1);                     // 条漫里 = 列宽倍率 ×1.1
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

        //   ★ 留存不变式（用户 2026-12-09）："只要图还会落在屏上，它的解码结果就不能释放"。
        //     停播后深度会降到 1、窗口会收缩 —— 但**会落到屏上的那些条目**必须还有图。
        //     （会落到屏上 = 可见 + 屏外半屏余量；深度/预算的变化不许把它们踢掉。）
        {
            vm.setWebtoonScrollY(vm.webtoonScrollY());   // 触发一次重算（幂等）
            vm.framePresented();
            if (auto *c = dynamic_cast<app::CanvasSource *>(&vm)) c->surfaceCount();  // 现算
            int onScreen = 0, withImage = 0;
            for (int k = 0; k < 6; ++k) {
                QObject *sl = vm.slotAt(k);
                if (!sl || !sl->property("used").toBool()) continue;
                const QRect dst = sl->property("dstRect").toRect();
                if (dst.isEmpty()) continue;
                ++onScreen;
                if (!sl->property("image").value<QImage>().isNull()) ++withImage;
            }
            check(onScreen > 0 && withImage == onScreen,
                  QStringLiteral("⑫ 屏上的条目都留着解码结果（%1/%2）").arg(withImage).arg(onScreen));
        }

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

        fetch::ViewerModel vm(true, true, nullptr);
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

        fetch::ViewerModel vm(true, true, nullptr);
        vm.setSequence(&sq);
        vm.setViewport(200, 200, 1.0);
        check(waitUntil([&] { return vm.cursor() == 0 && !vm.imageA().isNull(); }, 30000),
              QStringLiteral("⑭ 第一屏上屏"));
        presentFrame(vm);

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

    // ══ ⑯ 载入降采样：几何按**源尺寸**；预取静默后补当前屏原图 ══════════════
    //   ★ 2026-12-12 用户：降采样只改纹理分辨率；缩放/百分比/画布必须仍按源图；
    //     预取静默（窗口里没有要派的活）就开始补当前屏原图，不等缩放。
    {
        const QString root = tmp.filePath(QStringLiteral("downsample"));
        QDir().mkpath(root);
        QImage img(QSize(2000, 1500), QImage::Format_RGB32);
        img.fill(QColor(30, 120, 60));
        check(img.save(root + QStringLiteral("/d0.jpg"), "JPEG"),
              QStringLiteral("⑯ 夹具：2000x1500 JPEG"));
        Sequence sq;
        const bool scanned = scanAll(sq, root);
        check(scanned && sq.count() == 1,
              QStringLiteral("⑯ 夹具：1 条（实际 %1）").arg(sq.count()));

        fetch::ViewerModel vm(true, /*downsampleOnLoad=*/true, nullptr);
        //   ★ 先给视口再装序列：同步扫描完时 setSequence 会立刻 reconcile；
        //     视口为空会让"普通图视口未知 ⇒ 整解"生效，就测不到降采样了。
        vm.setViewport(400, 300, 1.0);
        QSize firstSeen;
        QObject::connect(&vm, &fetch::ViewerModel::imageAChanged, &vm, [&] {
            if (firstSeen.isEmpty() && !vm.imageA().isNull()) firstSeen = vm.imageA().size();
        });
        vm.setSequence(&sq);
        check(waitUntil([&] { return !vm.imageA().isNull(); }, 30000),
              QStringLiteral("⑯ 第一屏上屏"));
        check(firstSeen == QSize(500, 375),
              QStringLiteral("⑯ 首屏是 1/4 降采样图（实际 %1x%2）")
                  .arg(firstSeen.width()).arg(firstSeen.height()));
        //   几何：fit 按**源** 2000x1500 = 0.2（若按 500x375 的纹理算会是 0.8）
        check(qAbs(vm.zoom() - 0.2) < 0.01,
              QStringLiteral("⑯ fit 倍率按源尺寸 = 0.2（实际 %1）").arg(vm.zoom()));
        //   预取静默 ⇒ 补当前屏原图（2000x1500）；几何/倍率不动
        const bool upgraded = waitUntil([&] { return vm.imageA().size() == QSize(2000, 1500); },
                                        10000);
        const QSize afterUpgrade = vm.imageA().size();
        check(upgraded && afterUpgrade == QSize(2000, 1500),
              QStringLiteral("⑯ 预取静默后补成原图（实际 %1x%2）")
                  .arg(afterUpgrade.width()).arg(afterUpgrade.height()));
        check(qAbs(vm.zoom() - 0.2) < 0.01,
              QStringLiteral("⑯ 补原图不改变倍率/几何（实际 %1）").arg(vm.zoom()));
    }

    // ══ ⑲ 等待期：非播放翻页等当前屏有结论；进度条/切文件夹始终立即接受 ══
    //   ★ 播放中走唯一折叠槽（后到覆盖先到），不停止播放。
    {
        const QString rootG = tmp.filePath(QStringLiteral("gate"));
        check(makeImages(rootG, 4), QStringLiteral("⑲ 夹具：4 张 PNG 写入成功"));
        Sequence sqG;
        const bool okG = scanAll(sqG, rootG);
        check(okG && sqG.count() == 4,
              QStringLiteral("⑲ 夹具：扫描到 4 条（实际 %1）").arg(sqG.count()));

        //   不播放：当前屏还在解码时按键丢弃；进度条跳转是绝对目标，立即接受
        {
            fetch::ViewerModel vm(false, true, nullptr);   // 预取关：下一屏不会提前就绪
            vm.setSequence(&sqG);
            vm.stepPage(+1);
            vm.jump(2);
            check(waitUntil([&] { return !vm.imageA().isNull(); }, 5000),
                  QStringLiteral("⑲ 第一屏上屏"));
            check(vm.cursor() == 2,
                  QStringLiteral("⑲ 等待期进度条跳转立即接受（cursor=%1，期望 2）")
                      .arg(vm.cursor()));

            //   屏已显示（不要求呈现回执）：翻页接受；新屏未就绪时的翻页丢弃、跳转仍立即生效
            vm.stepPage(+1);
            vm.stepPage(-1);
            check(vm.cursor() == 2,
                  QStringLiteral("⑲ 新屏未就绪时翻页丢弃（cursor=%1，期望 2）").arg(vm.cursor()));
            check(waitUntil([&] { return vm.cursor() == 3; }, 5000),
                  QStringLiteral("⑲ 未等呈现回执也可翻页（cursor=%1，期望 3）").arg(vm.cursor()));
            vm.jump(0);
            const bool accepted = waitUntil([&] { return vm.cursor() == 0; }, 5000);
            check(accepted,
                  QStringLiteral("⑲ 新屏等待期也能跳转（cursor=%1，期望 0）")
                      .arg(vm.cursor()));
        }

        //   播放态：未就绪时事件压缩进一个槽，后到的 Jump 覆盖先到的 Step；不停播
        {
            fetch::ViewerModel vm(false, true, nullptr);
            vm.setSequence(&sqG);
            vm.setIntervalMs(0);
            vm.setPlaying(true);
            vm.stepPage(+1);
            vm.jump(2);
            check(waitUntil([&] { return !vm.imageA().isNull(); }, 5000),
                  QStringLiteral("⑲ 播放态：第一屏上屏"));
            check(vm.playing(), QStringLiteral("⑲ 播放态手动导航不停播"));
            check(waitUntil([&] { return vm.cursor() == 2; }, 5000),
                  QStringLiteral("⑲ 播放态折叠槽执行最后意图（cursor=%1，期望 2）")
                      .arg(vm.cursor()));
            vm.setPlaying(false);
        }

        //   非播放期切文件夹立即执行（不要求呈现回执）
        {
            const QString rootH = tmp.filePath(QStringLiteral("gate-folder"));
            QDir().mkpath(rootH + QStringLiteral("/a"));
            QDir().mkpath(rootH + QStringLiteral("/b"));
            for (const QString &sub : { QStringLiteral("a"), QStringLiteral("b") }) {
                QImage img(QSize(300, 450), QImage::Format_RGB32);
                img.fill(Qt::darkCyan);
                img.save(QStringLiteral("%1/%2/p.png").arg(rootH, sub), "PNG");
            }
            Sequence sqH;
            const bool okH = scanAll(sqH, rootH);
            check(okH && sqH.count() == 2,
                  QStringLiteral("⑲ 夹具：两个文件夹各一条（实际 %1）").arg(sqH.count()));
            fetch::ViewerModel vm(false, true, nullptr);
            vm.setSequence(&sqH);
            vm.stepFolder(+1);
            check(waitUntil([&] { return !vm.imageA().isNull(); }, 5000),
                  QStringLiteral("⑲ 文件夹夹具：第一屏上屏"));
            check(vm.cursor() == 1,
                  QStringLiteral("⑲ 未等呈现回执也可切文件夹（cursor=%1，期望 1）").arg(vm.cursor()));
        }
    }

    // ══ ⑲b 呈现回执门：自动幻灯片等回执；播放中手动意图压缩为一条并优先于闹钟 ══
    {
        const QString rootI = tmp.filePath(QStringLiteral("receipt"));
        check(makeImages(rootI, 4), QStringLiteral("⑲b 夹具：4 张 PNG 写入成功"));
        Sequence sqI;
        const bool okI = scanAll(sqI, rootI);
        check(okI && sqI.count() == 4,
              QStringLiteral("⑲b 夹具：扫描到 4 条（实际 %1）").arg(sqI.count()));

        //   非播放人工翻页：只等当前屏有结论（旧口径），不要求呈现回执；进度条绝对跳转随时立即接受
        {
            fetch::ViewerModel vm(false, true, nullptr);   // 预取关：一次只等一屏
            vm.setSequence(&sqI);
            check(waitUntil([&] { return vm.cursor() == 0 && !vm.imageA().isNull(); }, 5000),
                  QStringLiteral("⑲b 人工：第一屏交给画面"));
            vm.stepPage(+1);
            check(waitUntil([&] { return vm.cursor() == 1; }, 5000),
                  QStringLiteral("⑲b 人工：未等呈现回执也可翻页（cursor=%1）").arg(vm.cursor()));
            vm.stepPage(+1);
            vm.stepPage(-1);
            check(vm.cursor() == 1,
                  QStringLiteral("⑲b 人工：新屏未就绪时翻页仍丢弃（cursor=%1）")
                      .arg(vm.cursor()));
            vm.jump(3);
            check(waitUntil([&] { return vm.cursor() == 3; }, 5000),
                  QStringLiteral("⑲b 人工：新屏等待期跳转立即接受（cursor=%1）")
                      .arg(vm.cursor()));
        }

        //   幻灯片：回执前不挂钟；回执后 0ms 才会推一屏，再等下一屏的回执
        {
            fetch::ViewerModel vm(false, true, nullptr);
            vm.setSequence(&sqI);
            vm.setIntervalMs(0);
            vm.setPlaying(true);
            check(waitUntil([&] { return vm.cursor() == 0 && !vm.imageA().isNull(); }, 5000),
                  QStringLiteral("⑲b 幻灯片：第一屏交给画面"));
            waitUntil([] { return false; }, 300);
            check(vm.cursor() == 0,
                  QStringLiteral("⑲b 幻灯片：回执前不挂闹钟（cursor=%1）").arg(vm.cursor()));
            presentFrame(vm);
            check(waitUntil([&] { return vm.cursor() == 1; }, 5000),
                  QStringLiteral("⑲b 幻灯片：回执后才推一屏"));
            waitUntil([] { return false; }, 300);
            check(vm.cursor() == 1,
                  QStringLiteral("⑲b 幻灯片：下一屏回执前不再推进（cursor=%1）").arg(vm.cursor()));
            vm.setPlaying(false);
        }

        //   播放中手动事件压缩为一个槽：后到的 Jump(2) 覆盖 Step；优先于 0ms 自动闹钟，且不停播
        {
            fetch::ViewerModel vm(false, true, nullptr);
            vm.setSequence(&sqI);
            vm.setIntervalMs(0);
            vm.setPlaying(true);
            check(waitUntil([&] { return vm.cursor() == 0 && !vm.imageA().isNull(); }, 5000),
                  QStringLiteral("⑲b 幻灯片折叠：第一屏交给画面"));
            vm.stepPage(+1);
            vm.jump(2);
            check(vm.playing(), QStringLiteral("⑲b 幻灯片折叠：手动导航不停播"));
            presentFrame(vm);
            check(waitUntil([&] { return vm.cursor() == 2; }, 5000),
                  QStringLiteral("⑲b 幻灯片折叠：最后意图 Jump 覆盖 Step（cursor=%1）")
                      .arg(vm.cursor()));
            waitUntil([] { return false; }, 200);
            check(vm.playing() && vm.cursor() == 2,
                  QStringLiteral("⑲b 幻灯片折叠：手动目标呈现前自动闹钟不抢跑（cursor=%1）")
                      .arg(vm.cursor()));
            presentFrame(vm);
            check(waitUntil([&] { return vm.cursor() == 3; }, 5000),
                  QStringLiteral("⑲b 幻灯片折叠：手动目标呈现后恢复自动推进（cursor=%1）")
                      .arg(vm.cursor()));
            vm.setPlaying(false);
        }

        //   条漫 → 页模式：即使仍是同一屏，也必须重新等一帧回执；
        //   否则 m_screenReceipt 永远为 false，前进/后退会被 presented=0 卡死。
        {
            fetch::ViewerModel vm(false, true, nullptr);
            vm.setSequence(&sqI);
            check(waitUntil([&] { return vm.cursor() == 0 && !vm.imageA().isNull(); }, 5000),
                  QStringLiteral("⑲c 页模式夹具：第一屏上屏"));
            presentFrame(vm);
            check(vm.screenPresented(), QStringLiteral("⑲c 页模式首屏回执"));
            vm.setWebtoon(true);
            vm.setWebtoon(false);
            check(waitUntil([&] { return vm.cursor() == 0 && !vm.imageA().isNull(); }, 5000),
                  QStringLiteral("⑲c 条漫切回页模式：当前屏仍在"));
            check(vm.presentationPending(),
                  QStringLiteral("⑲c 条漫切回页模式后必须重新等呈现回执"));
            presentFrame(vm);
            check(vm.screenPresented(), QStringLiteral("⑲c 切回页模式后回执成立"));
            vm.stepPage(+1);
            check(waitUntil([&] { return vm.cursor() == 1; }, 5000),
                  QStringLiteral("⑲c 切回页模式后前进有效"));
        }

        //   DirectTile 失败回退普通图：占位状态曾经交屏、也消耗过一帧时，
        //   回退普通图后仍必须重新进入待回执态，不能因 presented=0 卡死翻页。
        {
            const QString rootHuge = tmp.filePath(QStringLiteral("huge"));
            check(makeHugeImage(rootHuge, QStringLiteral("a_huge.jpg"))
                      && makeImages(rootHuge, 1),
                  QStringLiteral("⑲d 大图夹具：3841x1 ICC JPEG + 小图写入成功"));
            Sequence sqHuge;
            check(scanAll(sqHuge, rootHuge) && sqHuge.count() == 2,
                  QStringLiteral("⑲d 大图夹具：扫描到 2 条（实际 %1）").arg(sqHuge.count()));
            fetch::ViewerModel vm(true, true, nullptr);
            vm.setTileRender(true);
            vm.setSequence(&sqHuge);
            check(waitUntil([&] {
                      return !vm.imageA().isNull();
                  }, 5000),
                  QStringLiteral("⑲d DirectTile 占位或回退图交屏"));
            //   占位图 1x1：模拟 QML 在 DirectTile 源行覆盖前先来了一帧。
            if (vm.imageA().size() == QSize(1, 1))
                presentFrame(vm);
            check(waitUntil([&] {
                      return !vm.imageA().isNull()
                             && vm.imageA().size() != QSize(1, 1);
                  }, 5000),
                  QStringLiteral("⑲d DirectTile 失败后普通图回退上屏"));
            presentFrame(vm);
            check(vm.screenPresented(),
                  QStringLiteral("⑲d 回退普通图后重新拿到呈现回执"));
            vm.stepPage(+1);
            check(waitUntil([&] { return vm.cursor() == 1; }, 5000),
                  QStringLiteral("⑲d 回退普通图后翻页有效"));
            vm.setTileRender(false);
        }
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
                fetch::ViewerModel vm(true, true, nullptr);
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
                while (pump.elapsed() < half) {             // 前一半
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
                    presentFrame(vm);
                    QThread::msleep(0);
                }
                const int firstHalf = r.advanced;
                pump.restart();
                while (pump.elapsed() < half) {             // 后一半
                    QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
                    presentFrame(vm);
                    QThread::msleep(0);
                }
                r.ms = t.elapsed();
                r.reached = vm.cursor();
                vm.setPlaying(false);
                const QString mode = (layout == 1) ? QStringLiteral("双幅") : QStringLiteral("单幅");
                check(r.advanced > 20,
                      QStringLiteral("⑤ 真素材 / %1 / 0ms：10 秒内推进 %2 屏（不再冻结）")
                          .arg(mode).arg(r.advanced));
                //   ★ 素材不够多时可能**已经播到底**（`-d` 给一个小目录）：那不算"冻结"。
                //     冻结的判据是"卡在半路、cursor 不再动"，所以播到底也算通过。
                const bool atEnd = r.reached >= sq.pairStart(sq.count() - 1);
                check(r.advanced - firstHalf > 0 || atEnd,
                      QStringLiteral("⑤ 真素材 / %1：后半程仍在推进（后半 %2 屏%3）")
                          .arg(mode).arg(r.advanced - firstHalf)
                          .arg(atEnd ? QStringLiteral("，已播到底") : QString()));
            }
        } else if (scanned) {
            qInfo().noquote() << QStringLiteral("[viewerselftest] 跳过⑤：素材太少（%1 条）")
                                     .arg(sq.count());
        }
    }

    // ══ ⑥ 设置：预取**开关**（旧的「窗口 0–8」已作废 → slideshow-cache §15）══
    //   ★ 2026-12-09 用户定：预取只剩一个开关，深度按「翻页速度 × 单张耗时」自动算。
    //     ⇒ 这里钉住四件事：默认开 / 能关 / 旧数字键能迁移 / 草稿与恢复默认仍走同一条路。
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

        const auto writeSettings = [&](const char *json) {
            QFile::remove(settingsPath);
            QFile f(settingsPath);
            if (!f.open(QIODevice::WriteOnly)) return false;
            f.write(QByteArray(json));
            f.close();
            return true;
        };

        {
            //   边界只有一处（AppSettings），且 setter **不写盘**（2026-11-06 用户定）。
            app::AppSettings s;
            s.load();                                   // 文件不存在 ⇒ 成员初值
            check(s.prefetch(), QStringLiteral("⑥ 设置：默认**开**"));
            check(!s.tileRender(), QStringLiteral("⑥ 设置：分块渲染默认**关**"));
            check(!s.revealTilesAsTheyArrive(),
                  QStringLiteral("⑥ 设置：分块到达即显示默认**关**（先等新屏就绪）"));
            s.setPrefetch(false);
            s.setTileRender(true);
            s.setRevealTilesAsTheyArrive(true);
            check(!s.prefetch(), QStringLiteral("⑥ 设置：可以关掉"));
            check(s.tileRender(), QStringLiteral("⑥ 设置：分块渲染可以打开"));
            check(s.revealTilesAsTheyArrive(),
                  QStringLiteral("⑥ 设置：分块到达即显示可以打开"));
            check(s.dirty(), QStringLiteral("⑥ 设置：setter 只标脏、不写盘"));
            s.saveNow();
            check(!s.dirty(), QStringLiteral("⑥ 设置：saveNow 清脏标记"));
        }
        {
            app::AppSettings after;
            after.load();
            check(!after.prefetch(), QStringLiteral("⑥ 设置：saveNow 之后文件里是**关**"));
            check(after.tileRender(), QStringLiteral("⑥ 设置：saveNow 之后分块渲染是**开**"));
            check(after.revealTilesAsTheyArrive(),
                  QStringLiteral("⑥ 设置：saveNow 之后分块到达即显示是**开**"));
        }
        //   ★ 旧键迁移（2026-12-23）：设置改名不能把用户已经打开的开关丢掉。
        if (writeSettings("{\"progressiveTileReveal\":true}")) {
            app::AppSettings mig;
            mig.load();
            check(mig.revealTilesAsTheyArrive(),
                  QStringLiteral("⑥ 迁移：旧键 progressiveTileReveal ⇒ 分块到达即显示"));
        }
        if (writeSettings("{\"progressiveTileReveal\":true,\"revealTilesAsTheyArrive\":false}")) {
            app::AppSettings both;
            both.load();
            check(!both.revealTilesAsTheyArrive(),
                  QStringLiteral("⑥ 迁移：新键 revealTilesAsTheyArrive 优先于旧键"));
        }
        //   ★ 迁移：旧键 `prefetchWindow`(0–8) ⇒ 开关（> 0 = 开）；旧键**不删**
        //     （用户自己的配置文件，不替人做清理）。
        if (writeSettings("{\"prefetchWindow\":0}")) {
            app::AppSettings mig;
            mig.load();
            check(!mig.prefetch(), QStringLiteral("⑥ 迁移：旧键 0 ⇒ 关"));
        }
        if (writeSettings("{\"prefetchWindow\":3}")) {
            app::AppSettings mig;
            mig.load();
            check(mig.prefetch(), QStringLiteral("⑥ 迁移：旧键 3 ⇒ 开"));
        }
        //   新键存在时以新键为准（哪怕旧键还在文件里）
        if (writeSettings("{\"prefetchWindow\":0,\"prefetch\":true}")) {
            app::AppSettings both;
            both.load();
            check(both.prefetch(), QStringLiteral("⑥ 迁移：新键优先于旧键"));
        }
        {
            //   ★ 草稿模型（用户 2026-11-06 定）：对话框打开时拷一份，编辑只改拷贝；
            //     「确定」才应用成生效设置并写盘；「取消」什么都不做（不需要回滚）。
            if (!writeSettings("{\"prefetch\":false}"))
                check(false, QStringLiteral("⑥ 夹具：写设置文件失败"));
            app::UiModel ui;                            // 构造时 load ⇒ 生效值 = 关
            check(!ui.prefetch(), QStringLiteral("⑥ 设置：UiModel 读到关"));
            ui.setPrefetch(true);
            check(ui.prefetch(), QStringLiteral("⑥ 设置：UiModel 收到开"));
            {
                app::AppSettings unwritten;
                unwritten.load();
                check(!unwritten.prefetch(),
                      QStringLiteral("⑥ 设置：经 UiModel 改也不自动写盘（文件仍是关）"));
            }

            //   ★ 底栏的「加速 / 减速」调的是 `ui.stepWebtoonSpeed(dir)`：
            //     它必须是 **Q_INVOKABLE**，否则 QML 那边调不到（静默失败，2026-12-08 踩到）
            check(QMetaObject::invokeMethod(&ui, "stepWebtoonSpeed", Q_ARG(int, +1))
                      && QMetaObject::invokeMethod(&ui, "stepSlideshowInterval", Q_ARG(int, -1)),
                  QStringLiteral("⑥ 加速 / 减速在 QML 侧可达（Q_INVOKABLE）"));

            ui.beginSettingsEdit();
            ui.settingsDraft()->setPrefetch(false);
            check(ui.prefetch(),
                  QStringLiteral("⑥ 草稿：编辑**不影响生效设置**（仍是开）"));
            {
                app::AppSettings untouched;
                untouched.load();
                check(!untouched.prefetch(),
                      QStringLiteral("⑥ 草稿：编辑**不写盘**（文件仍是关）"));
            }
            //   丢弃草稿 = 「取消」：重新拷一份即可，没有"还原"动作
            ui.beginSettingsEdit();
            check(ui.prefetch() && ui.settingsDraft()->prefetch(),
                  QStringLiteral("⑥ 草稿：取消 = 重新拷贝，生效值与文件都不变"));

            ui.settingsDraft()->setPrefetch(false);
            ui.applySettingsEdit();                     // = 「确定」
            check(!ui.prefetch(), QStringLiteral("⑥ 草稿：确定后生效值是**关**"));
            {
                app::AppSettings fresh;
                fresh.load();
                check(!fresh.prefetch(), QStringLiteral("⑥ 草稿：确定后文件里是**关**"));
            }

            //   「恢复默认」只重置表单（草稿）：不关框、不写盘；「确定」才生效
            ui.beginSettingsEdit();
            ui.settingsDraft()->setPrefetch(false);
            ui.resetSettingsEditToDefaults();
            check(ui.settingsDraft()->prefetch() && !ui.prefetch(),
                  QStringLiteral("⑥ 恢复默认：只重置草稿（草稿开、生效仍关）"));
            ui.applySettingsEdit();
            check(ui.prefetch(), QStringLiteral("⑥ 恢复默认：确定后生效（预取开）"));
            app::AppSettings afterReset;
            afterReset.load();
            check(afterReset.prefetch() && afterReset.intervalMs() == 1000,
                  QStringLiteral("⑥ 草稿：恢复默认落盘（预取 %1，间隔 %2 ms）")
                      .arg(afterReset.prefetch() ? QStringLiteral("开") : QStringLiteral("关"))
                      .arg(afterReset.intervalMs()));
        }
        QFile::remove(settingsPath);
    }

    // ══ ⑮ CPU 拓扑 / 共享内存预算（旧预取深度已内收到解码模块）══
    //   旧的 `depthFor / withinBudget` 测试随深层窗口算法一起删除；性能核与预算仍要自检。
    {
        check(cputopology::performanceCores() >= 1
                  && cputopology::performanceCores() <= cputopology::logicalCores(),
              QStringLiteral("⑮ CPU 拓扑：性能核 %1 / 逻辑核 %2 / 解码线程 %3 / 预算 %4 MiB")
                  .arg(cputopology::performanceCores()).arg(cputopology::logicalCores())
                  .arg(cputopology::decodeThreads())
                  .arg(prefetch::budgetBytes() / (1024 * 1024)));
        const qint64 GiB = 1024LL * 1024 * 1024;
        check(prefetch::budgetForBytes(16 * GiB, 32 * GiB) == 4 * GiB,
              QStringLiteral("⑮ 预算：大内存夹在 4 GiB 上限"));
        check(prefetch::budgetForBytes(1 * GiB, 3 * GiB) == 1 * GiB - 3 * GiB / 16,
              QStringLiteral("⑮ 预算：可用内存减去总内存 1/16 保留区"));
        check(prefetch::budgetForBytes(0, 32 * GiB) == 1 * GiB,
              QStringLiteral("⑮ 预算：读不到可用内存时退回旧口径"));
        check(prefetch::budgetForBytes(10LL * 1024 * 1024, 32 * GiB) == 64LL * 1024 * 1024,
              QStringLiteral("⑮ 预算：低于下限时夹到 64 MiB"));
    }

    // ══ ⑯ OSD：probe/EXIF 在**工作线程**读（GUI 线程 0 I/O）；快翻时降级 ══
    //   ★ 用户 2026-12-09 报"OSD 开着换屏卡"：实测 4103 张、成员在压缩包里的收藏库上，
    //     `osdRows()` 冷读 p50=16 ms / **p90=129 ms**（容器取成员 + 解 EXIF）——每屏卡一下。
    //     现在行先用序列里已知的信息拼，probe/EXIF 后台读完再补（`osdDetailReady`）。
    {
        const QString rootE = tmp.filePath(QStringLiteral("osd"));
        check(makeImages(rootE, 6), QStringLiteral("⑯ 夹具：6 张 PNG 写入成功"));
        Sequence sqE;
        const bool okE = scanAll(sqE, rootE);
        check(okE && sqE.count() == 6,
              QStringLiteral("⑯ 夹具：扫描到 6 条（实际 %1）").arg(sqE.count()));
        if (okE && sqE.count() == 6) {
            fetch::ViewerModel vm(true, true, nullptr);
            vm.setSequence(&sqE);
            check(waitUntil([&] { return !vm.imageA().isNull(); }, 10000),
                  QStringLiteral("⑯ 首屏上屏"));

            const auto rowCount = [](const QVariantList &cols) {
                int n = 0;
                for (const QVariant &c : cols)
                    n += c.toMap().value(QStringLiteral("rows")).toList().size();
                return n;
            };
            //   "停下来补一下"的判据：还没派过 ⇒ true；派过（含在飞）⇒ false
            check(vm.osdNeedsDetail(),
                  QStringLiteral("⑯ 还没派过 ⇒ `osdNeedsDetail()` 为真（前端会补一次）"));
            const int rev0 = vm.osdRevision();
            //   第一次：**不处理事件** ⇒ 后台还没回来 ⇒ 只有"已知"行
            const int rows0 = rowCount(vm.osdRows());
            check(!vm.osdNeedsDetail(),
                  QStringLiteral("⑯ 派过之后 ⇒ `osdNeedsDetail()` 为假（不会 200 ms 反复重建）"));
            check(rows0 > 0, QStringLiteral("⑯ 第一次读就有已知行（%1 行）").arg(rows0));
            check(waitUntil([&] { return vm.osdRevision() > rev0; }, 10000),
                  QStringLiteral("⑯ 详细数据由工作线程读完并通知（revision +1）"));
            const int rows1 = rowCount(vm.osdRows());
            check(rows1 > rows0,
                  QStringLiteral("⑯ 收到通知后行变多（%1 → %2，补上类型/大小/色彩/EXIF）")
                      .arg(rows0).arg(rows1));
        }
    }

    // ══ ⑰ 条漫：条目**自己的**屏幕高不随滚动变（小数高时不许在 ⌊h⌋/⌈h⌉ 之间翻）══
    //   以前用两条 `qRound` 边相减 ⇒ 每帧变 ±1 ⇒ 渲染侧 `full`（采样几何）每帧变、
    //   行带白重烘（2026-12-10 实测 refill 占比 68%）。改成 `ceil(itemOffsetHeight × G)`。
    {
        const QString rootH = tmp.filePath(QStringLiteral("stablebox"));
        bool made = QDir().mkpath(rootH);
        for (int i = 0; made && i < 3; ++i) {
            QImage img(QSize(400, 750), QImage::Format_RGB32);   // 400×750：设备高 201/400 倍 = 小数
            img.fill(QColor::fromHsv((i * 80) % 360, 120, 190));
            made = img.save(QStringLiteral("%1/s%2.png").arg(rootH).arg(i), "PNG");
        }
        check(made, QStringLiteral("⑰ 夹具：三张 400×750 写入成功"));

        Sequence sq;
        const bool scanned = scanAll(sq, rootH);
        check(scanned && sq.count() == 3, QStringLiteral("⑰ 夹具：扫描到 3 条（实际 %1）").arg(sq.count()));

        fetch::ViewerModel vm(true, true, nullptr);
        vm.setSequence(&sq);
        vm.setViewport(201, 200, 1.0);          // 列宽 400 ⇒ globalScale 0.5025，框高 376.875
        vm.setWebtoon(true);
        check(waitUntil([&] {
                  auto *cs = dynamic_cast<app::CanvasSource *>(&vm);
                  return cs && !cs->surfaceFullSize(0).isEmpty();
              }, 30000),
              QStringLiteral("⑰ 第一条进了留存清单"));

        auto *cs = dynamic_cast<app::CanvasSource *>(&vm);
        const int h0 = cs ? cs->surfaceFullSize(0).height() : 0;
        check(h0 == 377,
              QStringLiteral("⑰ 框高 = ceil(750 × 201/400) = 377（实际 %1）").arg(h0));
        bool stable = true;
        QString detail;
        for (int dy : {1, 2, 3, 7, 13, 29}) {
            vm.setWebtoonScrollY(dy);
            const int h = cs ? cs->surfaceFullSize(0).height() : -1;
            if (h != h0) {
                stable = false;
                detail = QStringLiteral("滚 %1px ⇒ 框高 %2").arg(dy).arg(h);
            }
        }
        check(stable, QStringLiteral("⑰ 滚动 ±29px 框高恒为 %1%2")
                          .arg(h0)
                          .arg(detail.isEmpty() ? QString() : QStringLiteral("（%1）").arg(detail)));
    }

    // ══ ⑱ 行带**网格对齐**：可见段平移几十行，行带（y/h）必须纹丝不动 ══
    //   只量化高度不够 —— 起点每帧跟着可见段 ±1 行地动 ⇒ 渲染侧 BandKey 每帧变、
    //   一条几百 MB 的带被白重烘（800 px/s 实测 refill 占 68% 的帧）。
    {
        gpuscale::Params p;
        const QSize src(7952, 12000);
        const QSize viewport(7680, 2160);          // 渲染目标（设备像素）
        gpuscale::ImagePlacement im;
        im.scale = 0.5;                             // 设备像素 / 源像素
        im.full  = QSize(3976, 6000);               // 整幅（= 框）
        im.dstRect = QRect(0, 0, 3976, 1080);       // 目标矩形（可见切片）
        im.off   = QPoint(0, 0);
        QSet<QPair<int, int>> seen;
        bool covered = true;
        for (int s = 0; s <= 100; ++s) {            // 可见段顶部从 0 滚到 100 源行
            im.srcRect = QRect(0, s, 7952, 4320);
            const gpuscale::Plan pl = gpuscale::makePlacementPlan(src, viewport, im, p);
            seen.insert({pl.srcBandY, pl.srcBandH});
            //   覆盖不变式：可见段 + 核支撑必须整个落在带内
            if (s < pl.srcBandY || s + 4320 > pl.srcBandY + pl.srcBandH)
                covered = false;
        }
        check(covered, QStringLiteral("⑱ 100 个滚动位置都完整覆盖可见段"));
        check(seen.size() == 1,
              QStringLiteral("⑱ 平移 100 源行，行带 (y,h) 只有 1 种（实际 %1 种）")
                  .arg(seen.size()));
    }

    // ══ ⑳ 降采样纹理 placement：scale 必须按"设备/纹理"换算 ══
    //   4× 降采样时，旧换算会把 srcPerDst 放大 16×（采样越出纹理 ⇒ 黑）。
    {
        gpuscale::Params p;
        const QSize sourceSize(2000, 1500);
        const QSize textureSize(500, 375);
        gpuscale::ImagePlacement base;
        base.srcRect = QRect(0, 0, 2000, 1500);
        base.dstRect = QRect(0, 0, 800, 600);
        base.scale = 0.4;                    // 设备像素 / 源像素
        base.full = QSize(800, 600);
        base.off = QPoint(0, 0);
        const gpuscale::ImagePlacement tex =
            gpuscale::placementForTexture(base, sourceSize, textureSize);
        check(tex.srcRect == QRect(0, 0, 500, 375),
              QStringLiteral("⑳ srcRect 换算到纹理坐标（实际 %1x%2）")
                  .arg(tex.srcRect.width()).arg(tex.srcRect.height()));
        check(qAbs(tex.scale - 1.6) < 1e-9,
              QStringLiteral("⑳ scale = 设备/纹理 = 1.6（实际 %1）").arg(tex.scale));
        const gpuscale::ImagePlacement same =
            gpuscale::placementForTexture(base, sourceSize, sourceSize);
        check(qAbs(same.scale - 0.4) < 1e-9,
              QStringLiteral("⑳ 纹理=源时 scale 不变（实际 %1）").arg(same.scale));
        const gpuscale::Plan pl = gpuscale::makePlacementPlan(textureSize, QSize(800, 600), tex, p);
        check(qAbs(double(pl.srcPerDstX) - 0.625) < 1e-5,
              QStringLiteral("⑳ srcPerDst = 纹理/设备 = 0.625（实际 %1）")
                  .arg(double(pl.srcPerDstX)));
    }

    // ══ ㉑ 分块几何：覆盖/不重叠/源余量/采样中心，与整图 Plan 同口径 ══
    //   渲染侧只按返回的 TileSpec 取图、上传、画；这里验证几何不重不漏，
    //   且每块的采样中心平移回整图后与整图那一趟完全相同。
    {
        struct Case {
            const char *name;
            QSize src, full, target;
            QRect dstRect;
            QPoint off;
            int maxTex;
        };
        const Case cases[] = {
            { "fit-preview", QSize(2000, 1000), QSize(1500, 750), QSize(1500, 950),
              QRect(0, 100, 1500, 750), QPoint(0, -100), 8192 },
            { "1:1-visible", QSize(4000, 3000), QSize(4000, 3000), QSize(1500, 950),
              QRect(0, 0, 1500, 950), QPoint(0, 0), 8192 },
            { "upscale", QSize(1000, 800), QSize(2000, 1600), QSize(1500, 950),
              QRect(0, 0, 1500, 950), QPoint(0, 0), 512 },
            { "small-maxtex", QSize(2000, 1000), QSize(1500, 750), QSize(1500, 950),
              QRect(0, 100, 1500, 750), QPoint(0, -100), 256 },
            { "panned", QSize(4000, 3000), QSize(4000, 3000), QSize(1500, 950),
              QRect(0, 0, 1500, 950), QPoint(371, 529), 8192 },
        };
        for (const Case &c : cases) {
            gpuscale::Params p;             // 默认 Lanczos 3（AR 最严）
            gpuscale::ImagePlacement im;
            im.srcRect = QRect(QPoint(0, 0), c.src);
            im.dstRect = c.dstRect;
            im.scale = double(c.full.width()) / double(c.src.width());
            im.full = c.full;
            im.off = c.off;
            const gpuscale::Plan whole =
                gpuscale::makePlacementPlan(c.src, c.target, im, p);
            check(whole.valid(), QStringLiteral("㉑ %1：整图 Plan 有效").arg(c.name));
            const QVector<gpuscale::TileSpec> tiles =
                gpuscale::makeTilePlans(whole, c.target, c.maxTex);
            check(!tiles.isEmpty(), QStringLiteral("㉑ %1：产生了 tile").arg(c.name));
            const QRect targetRect(QPoint(0, 0), c.target);
            const QRect visible = whole.dstRect.intersected(targetRect);
            QRegion cover;
            bool overlap = false, inside = true, shapeOk = true, texOk = true;
            bool centerOk = true;
            qint64 area = 0;
            const double baseScaleX = double(c.src.width()) / double(c.full.width());
            const double baseScaleY = double(c.src.height()) / double(c.full.height());
            const double wholeScaleX = whole.useAR ? baseScaleX : whole.srcPerDstX;
            const double wholeScaleY = whole.useAR ? baseScaleY : whole.srcPerDstY;
            for (const gpuscale::TileSpec &ts : tiles) {
                const gpuscale::Plan &tp = ts.plan;
                if (!tp.valid() || !tp.tile || tp.targetH != c.target.height()
                    || tp.targetRect.width() != tp.dst.width()
                    || tp.targetRect.height() != tp.dst.height()
                    || tp.targetRect.size() != tp.dst
                    || tp.src != ts.srcRect.size()
                    || ts.srcRect.width() > c.maxTex || ts.srcRect.height() > c.maxTex
                    || !QRect(QPoint(0, 0), whole.src).contains(ts.srcRect)) {
                    shapeOk = false;
                }
                if (tp.src.width() > c.maxTex || tp.src.height() > c.maxTex)
                    texOk = false;
                if (!targetRect.contains(tp.targetRect)
                    || !visible.contains(tp.targetRect))
                    inside = false;
                if (cover.intersects(tp.targetRect)) overlap = true;
                cover += tp.targetRect;
                area += qint64(tp.targetRect.width()) * tp.targetRect.height();
                //   每块取三个点：左上、右中、右下（覆盖 x/y 两端）
                const QPoint pts[3] = {
                    QPoint(0, 0),
                    QPoint(tp.dst.width() - 1, tp.dst.height() / 2),
                    QPoint(tp.dst.width() - 1, tp.dst.height() - 1),
                };
                for (const QPoint &q : pts) {
                    const double gx = tp.tileOutOrigin.x() + tp.offX + q.x();
                    const double gy = tp.tileOutOrigin.y() + tp.offY + q.y();
                    const double cx = (gx + 0.5) * wholeScaleX - 0.5;
                    const double cy = (gy + 0.5) * wholeScaleY - 0.5;
                    const double tcx = (tp.offX + q.x() + 0.5) * tp.srcPerDstX - 0.5
                                       + tp.srcShiftX + tp.tileTexOrigin.x();
                    const double tcy = (tp.offY + q.y() + 0.5) * tp.srcPerDstY - 0.5
                                       + tp.srcShiftY + tp.tileTexOrigin.y();
                    if (qAbs(cx - tcx) > 2e-3 || qAbs(cy - tcy) > 2e-3)
                        centerOk = false;
                }
            }
            check(shapeOk, QStringLiteral("㉑ %1：tile Plan/源/目标形状一致").arg(c.name));
            check(texOk, QStringLiteral("㉑ %1：每块源纹理不超过 maxTex").arg(c.name));
            check(inside, QStringLiteral("㉑ %1：tile 目标都在可见区内").arg(c.name));
            check(!overlap, QStringLiteral("㉑ %1：tile 目标互不重叠").arg(c.name));
            check(cover.boundingRect() == visible
                      && area == qint64(visible.width()) * visible.height(),
                  QStringLiteral("㉑ %1：恰好覆盖可见区（面积 %2，期望 %3）")
                      .arg(c.name).arg(area)
                      .arg(qint64(visible.width()) * visible.height()));
            check(centerOk, QStringLiteral("㉑ %1：采样中心平移回整图后一致").arg(c.name));
        }
    }

    // ══ ㉒ 条漫水平源条带：断行/覆盖/共享源块与整条 Plan 同采样 ══
    {
        gpuscale::Params p;                       // 默认 Lanczos 3
        const QSize src(800, 1200), full(600, 6000);
        const QSize target(800, 1800);            // ring：rows = 1800
        const int itemDocTop = 200, colX = 100;
        const gpuscale::Plan base = gpuscale::makeItemPlan(
            src, full, colX, float(src.width()) / float(full.width()), target.height(), p);
        const qint64 docA = 250, docB = 5500;
        const QVector<gpuscale::WtStripGeom> specs = gpuscale::makeWtStripPlans(
            base, target, itemDocTop, docA, docB, 512, 4096);
        check(!specs.isEmpty(), QStringLiteral("㉒ 条带几何非空"));
        qint64 cur = docA;
        bool contiguous = true, shapeOk = true, centersOk = true, capOk = true;
        const int rows = target.height();
        for (const gpuscale::WtStripGeom &g : specs) {
            if (g.docA != cur || g.docB <= g.docA) contiguous = false;
            cur = g.docB;
            const gpuscale::Plan &pl = g.plan;
            const int slot = int(g.docA % rows);
            const int len = int(g.docB - g.docA);
            if (!pl.crop || pl.tile || pl.src != g.srcRect.size()
                || pl.full != base.full || pl.dst != target
                || pl.dstRect != QRect(-base.offX, slot, base.full.width(), len)
                || g.srcRect.x() != 0 || g.srcRect.width() != src.width()
                || !QRect(QPoint(0, 0), src).contains(g.srcRect)
                || g.srcRect.height() > 512
                || pl.offY != int(g.docA - itemDocTop) - slot
                || g.slotA != slot)
                shapeOk = false;
            if (g.srcRect.height() > 512) capOk = false;
            //   源条带必须覆盖这一块在整图 bounds 里会用到的全部抽头：
            //   用整图 Plan 的边界公式取整段，再平移到 K 内；超出 K = 采样黑边。
            const gpuscale::Plan ref = gpuscale::makeStripPlan(base, target, itemDocTop,
                                                              g.docA, g.docB, g.slotA);
            if (!ref.valid()) shapeOk = false;
            const int samples[3] = {
                slot,
                slot + len / 2,
                slot + len - 1,
            };
            for (int ty : samples) {
                const double i = double(ty) + double(pl.offY);
                const double cropC = (i + 0.5) * double(pl.srcPerDstY) - 0.5
                                     + double(pl.srcShiftY) + double(pl.tileTexOrigin.y());
                const double refC = (double(ty) + double(ref.offY) + 0.5)
                                        * (ref.useAR ? double(src.height()) / double(full.height())
                                                     : double(ref.srcPerDstY))
                                    - 0.5;
                if (qAbs(refC - cropC) > 2e-3)
                    centersOk = false;
            }
            //   整图抽头边界（按 ref 的整图几何算）平移后必须全部落在源条带 K 内。
            const QByteArray vb = gpuscale::tapBoundsBytes(
                src.height(), full.height(), ref.offY, ref.dst.height(), p, !ref.useLinearize);
            if (vb.size() != ref.dst.height() * 16)
                shapeOk = false;
            else {
                const float *f = reinterpret_cast<const float *>(vb.constData());
                for (int ty = slot; ty < slot + len; ++ty) {
                    const int lo = int(f[ty * 4 + 0] + 0.5f);
                    const int hi = int(f[ty * 4 + 1] + 0.5f);
                    if (lo < g.srcRect.top() || hi > g.srcRect.bottom())
                        shapeOk = false;
                }
            }
        }
        check(contiguous && cur == docB, QStringLiteral("㉒ 断行覆盖 [docA,docB) 无缺口/重叠"));
        check(shapeOk, QStringLiteral("㉒ 每段是 crop Plan，dstRect/源条带/槽行一致"));
        check(capOk, QStringLiteral("㉒ 源条带高度不超过 maxSourceRows"));
        check(centersOk, QStringLiteral("㉒ 采样中心 = 整图 makeStripPlan 的中心"));
    }

    return check.finish();
}

}  // namespace

int main(int argc, char *argv[])
{
    const QString dir = testsupport::dirArg(argc, argv);
    return testsupport::suiteMain(argc, argv, [dir] { return runViewerSelfTest(dir); });
}
