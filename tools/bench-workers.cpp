// ══ 自动 A/B：额外预取 worker 数（0/1/2/…，2026-12-17 实验）══════════════════════
//   目的：对比「只有活跃请求能增 worker」与「预取在活跃请求之外额外多占 N 个 worker」
//   对两个场景的吞吐影响；N 默认 0,1（历史 A/B 的 1 vs 2 口径）；
//   产品默认由运行期反馈控制器调额外 worker 预算（DecodePipeline::Impl）。
//     · heavy：8 张 8K 级 JPEG（横/竖交替，目标 1/2 或 1/4，模拟 8K 图集自动播放）；
//       可在 heavy/ 里补软链/更多图延长回放，用来观察反馈控制器的稳态
//     · light：40 张 6.4MP 级 JPEG（整解，模拟轻图集 0ms 高速切换）
//   同一批素材、同一视口、同一 60Hz 回执节拍；每轮用 fresh setSequence 清缓存，
//   多策略按轮次正/反序交替。产品默认走反馈自适应；本工具用 --extra-workers
//   显式覆盖，或用 `auto` 跑反馈控制器本身。
//   用法：ib-bench-workers --fixtures <cache-dir> [--rounds 4] [--fps 60] [--extra-workers 0,1,2,3,auto]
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
#include "cputopology.h"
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

QString extraLabel(int extra)
{
    return extra < 0 ? QStringLiteral("auto") : QString::number(extra);
}

struct RoundResult {
    int extra = 0;
    bool completed = false;
    int screens = 0;
    qint64 ms = 0;
};

RoundResult runRound(fetch::ViewerModel &vm, const Sequence &seq, int extraWorkers, int fps)
{
    const int want = seq.count();
    RoundResult r;
    r.extra = extraWorkers;
    vm.setPlaying(false);
    if (extraWorkers < 0) vm.setWorkerBudgetAdaptive(true);
    else                  vm.setExtraPrefetchWorkers(extraWorkers);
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
                 const QVector<int> &extras, int rounds, int fps)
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
        if (b % 2 == 0) order += extras;
        else {
            for (int i = extras.size() - 1; i >= 0; --i) order << extras[i];
        }
    }
    QVector<RoundResult> all;
    int roundNo = 0;
    for (int extra : order) {
        const RoundResult r = runRound(vm, seq, extra, fps);
        all.push_back(r);
        ++roundNo;
        std::printf("[bench-workers] %s round=%d extra=%s screens=%d ms=%lld rate=%.3f/s%10s\n",
                    name, roundNo, qPrintable(extraLabel(r.extra)), r.screens,
                    static_cast<long long>(r.ms),
                    r.ms > 0 ? 1000.0 * r.screens / double(r.ms) : 0.0,
                    r.completed ? "" : " (timeout)");
        std::fflush(stdout);
    }

    for (int extra : extras) {
        double rate = 0.0;
        qint64 ms = 0;
        int screens = 0;
        int bad = 0;
        for (const RoundResult &r : all) {
            if (r.extra != extra) continue;
            ms += r.ms;
            screens += r.screens;
            if (!r.completed) ++bad;
        }
        if (ms > 0) rate = 1000.0 * screens / double(ms);
        std::printf("[bench-workers] %s summary extra=%s screens=%d ms=%lld rate=%.3f/s timeouts=%d\n",
                    name, qPrintable(extraLabel(extra)), screens,
                    static_cast<long long>(ms), rate, bad);
        std::fflush(stdout);
    }
    //   基准口径的历史对照：默认 extras 0,1（1 vs 2 worker）。
    if (extras.contains(0) && extras.contains(1)) {
        double rate0 = 0.0, rate1 = 0.0;
        for (int extra : {0, 1}) {
            qint64 ms = 0;
            int screens = 0;
            for (const RoundResult &r : all) {
                if (r.extra != extra) continue;
                ms += r.ms;
                screens += r.screens;
            }
            if (ms > 0) (extra == 0 ? rate0 : rate1) = 1000.0 * screens / double(ms);
        }
        const double gain = rate0 > 0 ? (rate1 / rate0 - 1.0) * 100.0 : 0.0;
        std::printf("[bench-workers] %s compare extra1-vs-extra0=%+.1f%%\n", name, gain);
        std::fflush(stdout);
    }
}

}  // namespace

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("ib-bench-workers"));
    decode::Capabilities::instance().probe();

    QCommandLineParser cli;
    cli.setApplicationDescription(QStringLiteral("自动 A/B：额外预取 worker 数（工具默认 0,1 = 1 vs 2 worker；heavy/light 场景）"));
    cli.addHelpOption();
    const QCommandLineOption optFixtures({ "d", "fixtures" },
        QStringLiteral("素材缓存目录（测试后自行删除；不要用 /tmp）"), QStringLiteral("dir"));
    const QCommandLineOption optGenerateOnly(QStringLiteral("generate-only"),
        QStringLiteral("只生成素材，不跑基准"));
    const QCommandLineOption optRounds({ "r", "rounds" },
        QStringLiteral("每个策略的轮数（默认 4）"), QStringLiteral("n"), QStringLiteral("4"));
    const QCommandLineOption optFps({ "f", "fps" },
        QStringLiteral("模拟的上屏帧率（默认 60）"), QStringLiteral("n"), QStringLiteral("60"));
    const QCommandLineOption optExtras({ "e", "extra-workers" },
        QStringLiteral("额外预取 worker 数列表（数字或 auto；默认 0,1）"),
        QStringLiteral("list"), QStringLiteral("0,1"));
    cli.addOption(optFixtures);
    cli.addOption(optGenerateOnly);
    cli.addOption(optRounds);
    cli.addOption(optFps);
    cli.addOption(optExtras);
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
    QVector<int> extras;
    for (const QString &part : cli.value(optExtras).split(QLatin1Char(','), Qt::SkipEmptyParts)) {
        const QString word = part.trimmed();
        if (word.compare(QLatin1String("auto"), Qt::CaseInsensitive) == 0) {
            if (!extras.contains(-1)) extras << -1;
            continue;
        }
        bool ok = false;
        const int n = word.toInt(&ok);
        if (ok && n >= 0 && !extras.contains(n)) extras << n;
    }
    if (extras.isEmpty()) {
        std::fprintf(stderr, "[bench-workers] --extra-workers 需要数字或 auto\n");
        return 2;
    }

    Sequence heavySeq;
    Sequence lightSeq;
    if (!scanAll(heavySeq, base + QStringLiteral("/heavy")) || heavySeq.count() < kHeavyCount) {
        std::fprintf(stderr, "[bench-workers] 扫描 heavy 失败或不足 %d 张（%d）\n",
                     kHeavyCount, heavySeq.count());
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

    std::printf("[bench-workers] viewport=1440x960 dpr=1.5 fps=%d rounds=%d extra_workers=%s max_workers=%d fixtures=%s\n",
                fps, rounds,
                qPrintable(QStringList([&extras] {
                    QStringList a;
                    for (int e : extras) a << extraLabel(e);
                    return a;
                }()).join(QLatin1Char(','))),
                qMax(1, cputopology::performanceCores()),
                qPrintable(base));
    printMem("start");

    //   让 prefetchTargetForItem() 先有当前 Sequences；再按策略切（setSequence 会清缓存）。
    vm.setSequence(&heavySeq);
    printMem("heavy-scanned");
    runScenario(vm, "heavy", heavySeq, extras, rounds, fps);
    vm.setSequence(&lightSeq);
    printMem("light-scanned");
    runScenario(vm, "light", lightSeq, extras, rounds, fps);
    printMem("end");
    return 0;
}
