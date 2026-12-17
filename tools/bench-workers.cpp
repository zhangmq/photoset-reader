// ══ 自动 A/B：1 个 vs 2 个解码 worker（2026-12-17 实验）══════════════════════════
//   目的：在 245 上自动对比「只有活跃请求能增 worker」与「预取可额外多占 1 个 worker」
//   对两个场景的吞吐影响：
//     · heavy：8 张 8K 级 JPEG（横/竖交替，目标 1/2 或 1/4，模拟 8K 图集自动播放）
//     · light：40 张 6.4MP 级 JPEG（整解，模拟轻图集 0ms 高速切换）
//   同一批合成素材、同一视口、同一 60Hz 回执节拍；每轮用 fresh setSequence 清缓存，
//   两种策略 ABBA 交错。不改产品默认开关，仅调用 ViewerModel 的基准开关。
//   用法：ib-bench-workers --fixtures <cache-dir> [--rounds 4] [--fps 60]
//         ib-bench-workers --fixtures <cache-dir> --generate-only
//   素材放在 --fixtures 指定目录（不进 /tmp；测试完自行删）。
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QProcess>
#include <QThread>
#include <QVector>

#include <algorithm>
#include <cstdio>

#include "decode/capabilities.h"
#include "memstats.h"
#include "sequence.h"
#include "viewermodel.h"

namespace {

constexpr int kHeavyCount = 8;
constexpr int kLightCount = 40;
constexpr int kHeavyW = 7952;
constexpr int kHeavyH = 5304;
constexpr int kLightH = 2200;

const QSize kHeavyLandscape(kHeavyW, kHeavyH);
const QSize kHeavyPortrait(kHeavyH, kHeavyW);

QSize lightSize(int i)
{
    //   6.4MP 级、宽度略变（2870–2975），都仍按当前视口整解（不做降采样）。
    return QSize(2870 + (i % 8) * 15, kLightH);
}

QString fixturePath(const QString &base, bool heavy, int i)
{
    return QStringLiteral("%1/%2/%3_%4.jpg")
        .arg(base, heavy ? QStringLiteral("heavy") : QStringLiteral("light"))
        .arg(heavy ? QStringLiteral("h") : QStringLiteral("l"))
        .arg(i, 2, 10, QLatin1Char('0'));
}

bool fixturesReady(const QString &base)
{
    for (int i = 0; i < kHeavyCount; ++i)
        if (!QFileInfo::exists(fixturePath(base, true, i))) return false;
    for (int i = 0; i < kLightCount; ++i)
        if (!QFileInfo::exists(fixturePath(base, false, i))) return false;
    return true;
}

//   合成图要有足够高频细节，不能是纯色：解码成本接近真实照片。
//   逐像素 LCG 噪声 + 双向渐变；只在素材生成阶段跑，不进测量。
QImage makeImage(const QSize &size, quint32 seed)
{
    QImage img(size, QImage::Format_RGB32);
    if (img.isNull()) return img;
    const int w = size.width();
    const int h = size.height();
    for (int y = 0; y < h; ++y) {
        QRgb *line = reinterpret_cast<QRgb *>(img.scanLine(y));
        quint32 rng = seed * 2654435761u + quint32(y) * 2246822519u + 3266489917u;
        const int yg = (y * 255) / qMax(1, h - 1);
        quint32 xr = 0;
        const quint32 xStep = (255u << 16) / quint32(qMax(1, w - 1));
        for (int x = 0; x < w; ++x) {
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            const int xg = int(xr >> 16);
            const int n0 = int(rng & 31u) - 16;
            const int n1 = int((rng >> 5) & 31u) - 16;
            const int n2 = int((rng >> 10) & 31u) - 16;
            line[x] = qRgb(qBound(0, xg + n0, 255),
                           qBound(0, yg + n1, 255),
                           qBound(0, (xg + yg) / 2 + n2, 255));
            xr += xStep;
        }
    }
    return img;
}

bool generateOne(const QString &path, const QSize &size, quint32 seed)
{
    const QImage img = makeImage(size, seed);
    if (img.isNull()) return false;
    return img.save(path, "JPEG", 88);
}

bool generateFixtures(const QString &base)
{
    QDir dir(base);
    if (!dir.mkpath(QStringLiteral("heavy")) || !dir.mkpath(QStringLiteral("light"))) {
        std::fprintf(stderr, "[bench-workers] 无法创建素材目录 %s\n", qPrintable(base));
        return false;
    }
    bool ok = true;
    for (int i = 0; i < kHeavyCount && ok; ++i) {
        const QString path = fixturePath(base, true, i);
        if (QFileInfo::exists(path)) continue;
        const QSize sz = (i % 2 == 0) ? kHeavyLandscape : kHeavyPortrait;
        std::printf("[bench-workers] generate heavy %d/%d %dx%d\n",
                    i + 1, kHeavyCount, sz.width(), sz.height());
        std::fflush(stdout);
        ok = generateOne(path, sz, quint32(0x1000 + i * 97));
    }
    for (int i = 0; i < kLightCount && ok; ++i) {
        const QString path = fixturePath(base, false, i);
        if (QFileInfo::exists(path)) continue;
        const QSize sz = lightSize(i);
        std::printf("[bench-workers] generate light %d/%d %dx%d\n",
                    i + 1, kLightCount, sz.width(), sz.height());
        std::fflush(stdout);
        ok = generateOne(path, sz, quint32(0x9000 + i * 131));
    }
    if (!ok) std::fprintf(stderr, "[bench-workers] 素材生成失败\n");
    return ok;
}

bool scanAll(Sequence &sq, const QString &dir)
{
    sq.startScan(dir, 20, false);
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < 600000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        if (sq.drain()) continue;
        if (sq.scanFinished()) break;
        QThread::msleep(1);
    }
    while (sq.drain()) { }
    return sq.scanFinished();
}

struct RoundResult {
    int policy = 0;
    bool completed = false;
    int screens = 0;
    qint64 ms = 0;
};

RoundResult runRound(fetch::ViewerModel &vm, const Sequence &seq, int policy, int fps)
{
    const int want = seq.count();
    RoundResult r;
    r.policy = policy;
    vm.setPlaying(false);
    vm.setExtraPrefetchWorkerForBenchmark(policy == 2);
    vm.setSequence(&seq);
    vm.setIntervalMs(0);

    const qint64 frameNs = 1000000000LL / qMax(1, fps);
    qint64 nextFrame = frameNs;
    QElapsedTimer clock;
    clock.start();
    vm.setPlaying(true);
    while (clock.elapsed() < 120000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
        const qint64 now = clock.nsecsElapsed();
        if (now >= nextFrame) {
            vm.framePresented();
            while (nextFrame <= now) nextFrame += frameNs;
        }
        if (!vm.playing()) break;
        QThread::msleep(1);
    }
    r.ms = clock.elapsed();
    r.completed = !vm.playing();
    if (!r.completed) vm.setPlaying(false);
    //   完成时游标应到达最后一屏；超时也按已走到的屏计数，但单独标出。
    r.screens = qBound(0, vm.cursor() + 1, want);
    return r;
}

void printMem(const char *where)
{
    const qint64 rss = memstats::processRssBytes() / (1024 * 1024);
    const qint64 peak = memstats::processPeakRssBytes() / (1024 * 1024);
    std::printf("[bench-workers] mem %s: rss=%lldMB peak=%lldMB\n",
                where, static_cast<long long>(rss), static_cast<long long>(peak));
    std::fflush(stdout);
}

void runScenario(fetch::ViewerModel &vm, const char *name, const Sequence &seq,
                 int rounds, int fps)
{
    const int n = seq.count();
    std::printf("[bench-workers] scenario=%s images=%d\n", name, n);
    if (n > 1) {
        const QSize s0 = seq.at(0).size;
        const QSize s1 = seq.at(1).size;
        std::printf("[bench-workers] source0=%dx%d source1=%dx%d\n",
                    s0.width(), s0.height(), s1.width(), s1.height());
    }

    QVector<int> order;
    for (int b = 0; b < rounds; ++b) {
        if (b % 2 == 0) { order << 1 << 2; }
        else            { order << 2 << 1; }
    }
    QVector<RoundResult> all;
    int roundNo = 0;
    for (int policy : order) {
        const RoundResult r = runRound(vm, seq, policy, fps);
        all.push_back(r);
        ++roundNo;
        std::printf("[bench-workers] %s round=%d policy=%d screens=%d ms=%lld rate=%.3f/s%10s\n",
                    name, roundNo, r.policy, r.screens, static_cast<long long>(r.ms),
                    r.ms > 0 ? 1000.0 * r.screens / double(r.ms) : 0.0,
                    r.completed ? "" : " (timeout)");
        std::fflush(stdout);
    }

    double rate[3] = { 0.0, 0.0, 0.0 };
    qint64 ms[3] = { 0, 0, 0 };
    int screens[3] = { 0, 0, 0 };
    int bad[3] = { 0, 0, 0 };
    for (const RoundResult &r : all) {
        if (r.policy < 1 || r.policy > 2) continue;
        ms[r.policy] += r.ms;
        screens[r.policy] += r.screens;
        if (!r.completed) ++bad[r.policy];
    }
    for (int p = 1; p <= 2; ++p)
        if (ms[p] > 0) rate[p] = 1000.0 * screens[p] / double(ms[p]);
    const double gain = (rate[1] > 0) ? (rate[2] / rate[1] - 1.0) * 100.0 : 0.0;
    std::printf("[bench-workers] %s summary policy=1 screens=%d ms=%lld rate=%.3f/s timeouts=%d\n",
                name, screens[1], static_cast<long long>(ms[1]), rate[1], bad[1]);
    std::printf("[bench-workers] %s summary policy=2 screens=%d ms=%lld rate=%.3f/s timeouts=%d\n",
                name, screens[2], static_cast<long long>(ms[2]), rate[2], bad[2]);
    std::printf("[bench-workers] %s compare policy2-vs-policy1=%+.1f%%\n", name, gain);
    std::fflush(stdout);
}

}  // namespace

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("ib-bench-workers"));
    decode::Capabilities::instance().probe();

    QCommandLineParser cli;
    cli.setApplicationDescription(QStringLiteral("自动 A/B：1 vs 2 解码 worker（合成 heavy/light 场景）"));
    cli.addHelpOption();
    const QCommandLineOption optFixtures({ "d", "fixtures" },
        QStringLiteral("素材缓存目录（测试后自行删除；不要用 /tmp）"), QStringLiteral("dir"));
    const QCommandLineOption optGenerateOnly(QStringLiteral("generate-only"),
        QStringLiteral("只生成素材，不跑基准"));
    const QCommandLineOption optRounds({ "r", "rounds" },
        QStringLiteral("每个策略的轮数（默认 4）"), QStringLiteral("n"), QStringLiteral("4"));
    const QCommandLineOption optFps({ "f", "fps" },
        QStringLiteral("模拟的上屏帧率（默认 60）"), QStringLiteral("n"), QStringLiteral("60"));
    cli.addOption(optFixtures);
    cli.addOption(optGenerateOnly);
    cli.addOption(optRounds);
    cli.addOption(optFps);
    cli.process(app);

    const QString base = cli.value(optFixtures);
    if (base.isEmpty()) {
        std::fprintf(stderr, "[bench-workers] 需要 --fixtures <dir>\n");
        return 2;
    }
    QDir().mkpath(base);

    if (cli.isSet(optGenerateOnly)) {
        return generateFixtures(base) ? 0 : 1;
    }
    if (!fixturesReady(base)) {
        std::printf("[bench-workers] 素材不完整，先在子进程中生成（避免污染本进程 peak RSS）\n");
        std::fflush(stdout);
        QProcess gen;
        gen.setProcessChannelMode(QProcess::ForwardedChannels);
        gen.start(QCoreApplication::applicationFilePath(),
                  { QStringLiteral("--fixtures"), base, QStringLiteral("--generate-only") });
        if (!gen.waitForFinished(900000) || gen.exitCode() != 0) {
            std::fprintf(stderr, "[bench-workers] 素材生成子进程失败\n");
            return 1;
        }
    }

    const int rounds = qMax(1, cli.value(optRounds).toInt());
    const int fps = qMax(1, cli.value(optFps).toInt());

    Sequence heavySeq;
    Sequence lightSeq;
    if (!scanAll(heavySeq, base + QStringLiteral("/heavy")) || heavySeq.count() != kHeavyCount) {
        std::fprintf(stderr, "[bench-workers] 扫描 heavy 失败或数量不符（%d）\n", heavySeq.count());
        return 1;
    }
    if (!scanAll(lightSeq, base + QStringLiteral("/light")) || lightSeq.count() != kLightCount) {
        std::fprintf(stderr, "[bench-workers] 扫描 light 失败或数量不符（%d）\n", lightSeq.count());
        return 1;
    }

    fetch::ViewerModel vm(true, true, nullptr);
    vm.setViewport(1440, 960, 1.5);          // 与 245 播放日志同口径（设备像素 2160×1440）
    vm.setIntervalMs(0);
    vm.setLoopMode(0);

    std::printf("[bench-workers] viewport=1440x960 dpr=1.5 fps=%d rounds=%d fixtures=%s\n",
                fps, rounds, qPrintable(base));
    printMem("start");

    //   让 prefetchTargetForItem() 先有当前 Sequences；再按策略切（setSequence 会清缓存）。
    vm.setSequence(&heavySeq);
    printMem("heavy-scanned");
    runScenario(vm, "heavy", heavySeq, rounds, fps);
    vm.setSequence(&lightSeq);
    printMem("light-scanned");
    runScenario(vm, "light", lightSeq, rounds, fps);
    printMem("end");
    return 0;
}
