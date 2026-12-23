#include "testsupport.h"

#include "cputopology.h"
#include "decodepipeline.h"
#include "sequence.h"
#include "viewermodel.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QImage>
#include <QProcess>
#include <QSet>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThread>

namespace {

bool makeSet(const QString &dir, const QSize &size = QSize(40, 60))
{
    if (!QDir().mkpath(dir)) return false;
    for (int i = 0; i < 5; ++i) {
        QImage img(size, QImage::Format_RGB32);
        img.fill(QColor::fromHsv((i * 47) % 360, 150, 200));
        if (!img.save(QStringLiteral("%1/p%2.jpg").arg(dir).arg(i), "JPEG", 95)) return false;
    }
    return true;
}

//   噪声内容：避免纯色 JPEG 解码太快，用于需要稳定占住 worker 的测试。
bool makeNoiseSet(const QString &dir, int count, const QSize &size)
{
    if (!QDir().mkpath(dir)) return false;
    for (int i = 0; i < count; ++i) {
        QImage img(size, QImage::Format_RGB32);
        if (img.isNull()) return false;
        for (int y = 0; y < size.height(); ++y) {
            QRgb *line = reinterpret_cast<QRgb *>(img.scanLine(y));
            quint32 rng = quint32(0x13579bdfu + i * 7919u + y * 104729u);
            for (int x = 0; x < size.width(); ++x) {
                rng ^= rng << 13;
                rng ^= rng >> 17;
                rng ^= rng << 5;
                line[x] = qRgb(int(rng & 255u),
                               int((rng >> 8) & 255u),
                               int((rng >> 16) & 255u));
            }
        }
        if (!img.save(QStringLiteral("%1/n%2.jpg").arg(dir).arg(i), "JPEG", 90))
            return false;
    }
    return true;
}

bool scanAll(Sequence &sq, const QString &root)
{
    sq.startScan(root, 5, false);
    const bool done = testsupport::waitFor([&] {
        sq.drain();
        return sq.scanFinished();
    }, 120000);
    while (sq.drain()) { }
    return done;
}

struct Recorder {
    QHash<int, QVector<imageread::Loaded>> states;
    QVector<QPair<quint64, bool>> passwords;
};

void connectRecorder(fetch::DecodePipeline &pipe, Recorder &rec)
{
    QObject::connect(&pipe, &fetch::DecodePipeline::indexStateChanged, &pipe,
                     [&rec](int index, const imageread::Loaded &loaded) {
                         rec.states[index].push_back(loaded);
                     });
    QObject::connect(&pipe, &fetch::DecodePipeline::passwordRequired, &pipe,
                     [&rec](quint64 id, bool retry) {
                         rec.passwords.push_back({ id, retry });
                     });
}

imageread::Loaded lastState(const Recorder &rec, int index)
{
    const auto it = rec.states.constFind(index);
    return (it == rec.states.constEnd() || it->isEmpty()) ? imageread::Loaded{} : it->last();
}

bool waitState(const Recorder &rec, int index, const std::function<bool(const imageread::Loaded &)> &ok,
               int timeoutMs = 10000)
{
    return testsupport::waitFor([&] {
        const auto it = rec.states.constFind(index);
        return it != rec.states.constEnd() && !it->isEmpty() && ok(it->last());
    }, timeoutMs);
}

QString createEncryptedZip(const QString &dir, const QStringList &names, const QString &password)
{
    const QString tool = QStandardPaths::findExecutable(QStringLiteral("7z"));
    if (tool.isEmpty()) return {};
    QProcess p;
    p.setWorkingDirectory(dir);
    QStringList args{ QStringLiteral("a"), QStringLiteral("-tzip"),
                      QStringLiteral("-p%1").arg(password), QStringLiteral("-mem=AES256"),
                      QStringLiteral("enc.zip") };
    args += names;
    args << QStringLiteral("-y") << QStringLiteral("-bd");
    p.start(tool, args);
    if (!p.waitForFinished(30000) || p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0)
        return {};
    const QString zip = dir + QStringLiteral("/enc.zip");
    return QFileInfo::exists(zip) ? zip : QString();
}

int runPipelineSelfTest()
{
    testsupport::Check check(QStringLiteral("pipelineselftest"));
    QTemporaryDir tmp;
    if (!tmp.isValid()) {
        qWarning() << "[pipelineselftest] 无法建临时目录";
        return 1;
    }

    // ── ① 基本契约：目标替换 / 取消 / 缺失 / 占位 / 预取不产生事件 ──
    {
        const QString root = tmp.filePath(QStringLiteral("pages"));
        check(makeSet(root), QStringLiteral("① 夹具：5 张 JPEG"));
        Sequence sq;
        const bool scanned = scanAll(sq, root);
        check(scanned && sq.count() == 5,
              QStringLiteral("① 扫描到 5 条（实际 %1）").arg(sq.count()));
        QFile::remove(root + QStringLiteral("/p4.jpg"));
        check(sq.markMissing() == 1, QStringLiteral("① p4 标缺"));
        {
            //   扫描期拿到了尺寸；随后把内容换成一堆不是图片的字节 ⇒ 真·有字节但解不出。
            QFile bad(root + QStringLiteral("/p2.jpg"));
            if (bad.open(QIODevice::WriteOnly)) {
                bad.write(QByteArray(512, char(0x5A)));
                bad.close();
            }
        }
        fetch::DecodePipeline pipe;
        Recorder rec;
        connectRecorder(pipe, rec);
        QSet<int> targetAsked;
        pipe.setPrefetchTargetResolver([&](int index) {
            targetAsked.insert(index);
            return QSize(20, 30);
        });
        pipe.setSequence(&sq);

        pipe.request(0, QSize(20, 30));
        check(waitState(rec, 0, [](const imageread::Loaded &l) {
                  return !l.image.isNull() && l.image.size() == QSize(20, 30);
              }), QStringLiteral("① 请求按目标尺寸出图"));
        check(lastState(rec, 0).passwordLevel < 0 && lastState(rec, 0).hasBytes,
              QStringLiteral("① 有图状态字段正确"));

        //   同一 index 换目标：旧目标的结果不得再成为“当前状态”。
        rec.states[0].clear();
        pipe.request(0, QSize(12, 18));
        check(waitState(rec, 0, [](const imageread::Loaded &l) {
                  return !l.image.isNull() && l.image.size() == QSize(12, 18);
              }), QStringLiteral("① 同一 index 替换目标"));
        check(rec.states.value(0).size() == 1,
              QStringLiteral("① 旧目标事件没有混进来（事件数 %1）").arg(rec.states.value(0).size()));
        check(testsupport::waitFor([&] { return targetAsked.contains(1); }, 1000),
              QStringLiteral("① 预取目标由显示层 resolver 给出（问过 index 1）"));

        //   旧 Completion 已排队、主线程还没消费时，同 index 又发新请求：
        //   旧结果不能改写新 active 的状态（尤其 image==null 的占位/缺图结果）。
        {
            fetch::DecodePipeline stalePipe;
            stalePipe.setPrefetchEnabled(false);
            Recorder staleRec;
            connectRecorder(stalePipe, staleRec);
            stalePipe.setSequence(&sq);
            stalePipe.request(0, QSize(20, 30));
            QElapsedTimer waited;
            waited.start();
            //   不 processEvents：让旧结果留在主线程事件队列里。
            while (stalePipe.inFlightCount() > 0 && waited.elapsed() < 10000)
                QThread::msleep(2);
            QThread::msleep(80);
            check(stalePipe.inFlightCount() == 0 && staleRec.states.value(0).isEmpty(),
                  QStringLiteral("①b 夹具：旧完成已排队但尚未消费"));
            stalePipe.request(0, QSize(20, 30));
            check(testsupport::waitFor([&] {
                      return !staleRec.states.value(0).isEmpty();
                  }, 5000),
                  QStringLiteral("①b 新请求能正常完成"));
            testsupport::waitFor([] { return false; }, 300);
            check(staleRec.states.value(0).size() == 1,
                  QStringLiteral("①b 旧 completion 不覆盖新请求（事件数 %1）")
                      .arg(staleRec.states.value(0).size()));
        }

        //   预取由模块内做，但不产生上层状态事件。
        QElapsedTimer settle;
        settle.start();
        while (settle.elapsed() < 400) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            QThread::msleep(2);
        }
        testsupport::waitFor([&] { return pipe.inFlightCount() == 0; }, 3000);
        check(rec.states.value(1).isEmpty(),
              QStringLiteral("① 预取不产生状态事件（index 1 事件 %1）")
                  .arg(rec.states.value(1).size()));

        //   取消后旧请求不再有事件（即使结果在缓存里 / 已排队）。
        rec.states[3].clear();
        pipe.request(3, QSize(20, 30));
        pipe.cancel(3);
        settle.restart();
        while (settle.elapsed() < 400) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            QThread::msleep(2);
        }
        check(rec.states.value(3).isEmpty(), QStringLiteral("① cancel 后无旧状态事件"));

        //   预取结果命中：请求 cache 里已经备好的 index 1。
        pipe.request(1, QSize(20, 30));
        check(waitState(rec, 1, [](const imageread::Loaded &l) {
                  return !l.image.isNull() && l.image.size() == QSize(20, 30);
              }, 3000), QStringLiteral("① 预取缓存命中后请求交付"));
        check(rec.states.value(1).size() == 1,
              QStringLiteral("① 命中预取只补发一次当前状态（事件 %1）")
                  .arg(rec.states.value(1).size()));

        //   有字节但解不出 ⇒ 占位语义（image 空、hasBytes true）。
        pipe.request(2, QSize(20, 30));
        check(waitState(rec, 2, [](const imageread::Loaded &l) {
                  return l.image.isNull() && l.hasBytes && l.passwordLevel < 0;
              }), QStringLiteral("① 坏图 = 有字节但解不出（占位语义）"));

        //   元数据已标缺 ⇒ 终态 missing（image 空、hasBytes false、passwordLevel < 0）。
        pipe.request(4, QSize(20, 30));
        check(waitState(rec, 4, [](const imageread::Loaded &l) {
                  return l.image.isNull() && !l.hasBytes && l.passwordLevel < 0;
              }), QStringLiteral("① 缺图 = 终态 missing"));


        //   正常序列追加不清缓存 / 活跃请求（这里只验证调用不惊动事件）。
        const int before0 = rec.states.value(0).size();
        pipe.sequenceAppended();
        QCoreApplication::processEvents();
        check(rec.states.value(0).size() == before0,
              QStringLiteral("① 序列增长不重发旧状态"));
    }

    // ── ② 密码作用域：多活跃项共用一个 challenge / 错密码 retry / 正确续跑 / 拒绝后不再问 ──
    {
        const QString root = tmp.filePath(QStringLiteral("enc"));
        QDir().mkpath(root);
        const QSize sz(64, 96);
        QImage a(sz, QImage::Format_RGB32);
        a.fill(QColor(10, 120, 200));
        QImage b = a;
        b.fill(QColor(200, 120, 10));
        const bool saved = a.save(root + QStringLiteral("/a.jpg"), "JPEG", 95)
                           && b.save(root + QStringLiteral("/b.jpg"), "JPEG", 95);
        const QString zip = saved ? createEncryptedZip(root, { QStringLiteral("a.jpg"),
                                                                QStringLiteral("b.jpg") },
                                                      QStringLiteral("secret"))
                                  : QString();
        if (zip.isEmpty()) {
            qInfo().noquote() << QStringLiteral("[pipelineselftest] 跳过：未找到 7z / 无法造加密 ZIP 夹具");
        } else {
            QVector<Sequence::Row> rows;
            for (int i = 0; i < 2; ++i) {
                Sequence::Row r;
                r.ord = i;
                r.parentOrd = -1;
                r.kind = Sequence::Kind::Image;
                r.label = (i == 0) ? QStringLiteral("a.jpg") : QStringLiteral("b.jpg");
                r.width = sz.width();
                r.height = sz.height();
                rows << r;
            }
            Sequence sq;
            sq.restore(zip, rows, /*rootIsArchive=*/true, QStringLiteral("enc.zip"));
            check(sq.count() == 2 && sq.at(0).loc.members == QStringList{ QStringLiteral("a.jpg") },
                  QStringLiteral("② 加密 ZIP 夹具：2 条（实际 %1）").arg(sq.count()));

            fetch::DecodePipeline pipe;
            Recorder rec;
            connectRecorder(pipe, rec);
            pipe.setSequence(&sq);
            pipe.request(0, QSize(20, 30));
            pipe.request(1, QSize(20, 30));
            check(testsupport::waitFor([&] {
                      return lastState(rec, 0).passwordLevel >= 0
                             && lastState(rec, 1).passwordLevel >= 0
                             && !rec.passwords.isEmpty();
                  }, 10000), QStringLiteral("② 同一容器两个活跃项都进入等密码"));
            QThread::msleep(50);
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            check(rec.passwords.size() == 1,
                  QStringLiteral("② 同一作用域只发一个 challenge（实际 %1）").arg(rec.passwords.size()));
            const quint64 id = rec.passwords.isEmpty() ? 0 : rec.passwords.first().first;
            check(id != 0 && !rec.passwords.first().second
                      && pipe.passwordScopeKey(id) == zip,
                  QStringLiteral("② challenge id / scope key / retry=false"));
            check(lastState(rec, 0).passwordLevel == 0 && lastState(rec, 1).passwordLevel == 0,
                  QStringLiteral("② 两个活跃项都报密码层 0"));

            pipe.supplyPassword(id, QStringLiteral("wrong"));
            check(testsupport::waitFor([&] {
                      return rec.passwords.size() >= 2 && rec.passwords.last().second
                             && rec.passwords.last().first == id;
                  }, 10000), QStringLiteral("② 错密码重发 challenge(retry=true, 同 id)"));
            QThread::msleep(50);
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            check(rec.passwords.size() == 2,
                  QStringLiteral("② 错密码一组并发失败只提醒一次（实际 %1）")
                      .arg(rec.passwords.size()));

            pipe.supplyPassword(id, QStringLiteral("secret"));
            check(waitState(rec, 0, [](const imageread::Loaded &l) {
                      return !l.image.isNull() && l.image.size() == QSize(20, 30);
                  }, 10000) && waitState(rec, 1, [](const imageread::Loaded &l) {
                      return !l.image.isNull() && l.image.size() == QSize(20, 30);
                  }, 10000), QStringLiteral("② 正确密码后两个活跃项自动继续"));
            check(rec.passwords.size() == 2,
                  QStringLiteral("② 正确密码不再发 challenge（实际 %1）").arg(rec.passwords.size()));

            //   ViewerModel 桥：挑战直接转发、密码按 id 注入后上屏。
            {
                fetch::ViewerModel vm(true, true, nullptr);
                QVector<QPair<quint64, bool>> vpw;
                QObject::connect(&vm, &fetch::ViewerModel::passwordRequired, &vm,
                                 [&vpw](quint64 id, bool retry) { vpw.push_back({ id, retry }); });
                vm.setSequence(&sq);
                check(testsupport::waitFor([&] { return !vpw.isEmpty(); }, 10000),
                      QStringLiteral("② ViewerModel 转发密码挑战"));
                const quint64 vid = vpw.isEmpty() ? 0 : vpw.first().first;
                check(vid != 0 && vm.passwordScopeKey(vid) == zip,
                      QStringLiteral("② ViewerModel 能取到 challenge 的作用域 key"));
                vm.supplyPassword(vid, QStringLiteral("secret"));
                check(testsupport::waitFor([&] {
                          return !vm.imageA().isNull() && !vm.imageA().size().isEmpty();
                      }, 10000), QStringLiteral("② ViewerModel 注入密码后上屏"));
            }

            //   拒绝：等待中的活跃项降级成 missing；之后重新请求不再自动提醒。
            fetch::DecodePipeline pipe2;
            Recorder rec2;
            connectRecorder(pipe2, rec2);
            pipe2.setSequence(&sq);
            pipe2.request(0, QSize(20, 30));
            pipe2.request(1, QSize(20, 30));
            check(testsupport::waitFor([&] {
                      return !rec2.passwords.isEmpty()
                             && lastState(rec2, 0).passwordLevel >= 0
                             && lastState(rec2, 1).passwordLevel >= 0;
                  }, 10000), QStringLiteral("② 拒绝夹具：出现 challenge"));
            const quint64 id2 = rec2.passwords.first().first;
            pipe2.declinePassword(id2);
            check(waitState(rec2, 0, [](const imageread::Loaded &l) {
                      return l.image.isNull() && !l.hasBytes && l.passwordLevel < 0;
                  }, 10000) && waitState(rec2, 1, [](const imageread::Loaded &l) {
                      return l.image.isNull() && !l.hasBytes && l.passwordLevel < 0;
                  }, 10000), QStringLiteral("② 拒绝后等待中的两条降级成 missing"));
            const int ev0 = rec2.states.value(0).size();
            pipe2.request(0, QSize(20, 30));
            check(testsupport::waitFor([&] {
                      return rec2.states.value(0).size() > ev0;
                  }, 5000), QStringLiteral("② 拒绝后再请求仍直接交付 missing"));
            check(lastState(rec2, 0).image.isNull() && !lastState(rec2, 0).hasBytes
                      && lastState(rec2, 0).passwordLevel < 0,
                  QStringLiteral("② 拒绝后新请求是 missing 终态"));
            QElapsedTimer settle;
            settle.start();
            while (settle.elapsed() < 300) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
                QThread::msleep(2);
            }
            check(rec2.passwords.size() == 1,
                  QStringLiteral("② 拒绝后不再自动提醒（challenge 数 %1）")
                      .arg(rec2.passwords.size()));
        }
    }

    // ── ③ 常驻 worker 池：并发增长、需求回落不减线程、预取不增线程 ──
    {
        const QString root = tmp.filePath(QStringLiteral("pool"));
        QDir().mkpath(root);
        const QSize imageSize(1600, 1200);
        bool saved = true;
        for (int i = 0; i < 6 && saved; ++i) {
            QImage img(imageSize, QImage::Format_RGB32);
            img.fill(QColor::fromHsv((i * 53) % 360, 140, 190));
            saved = img.save(QStringLiteral("%1/b%2.jpg").arg(root).arg(i),
                             "JPEG", 92);
        }
        check(saved, QStringLiteral("③ 常驻池夹具：6 张 %1x%2 JPEG")
                         .arg(imageSize.width()).arg(imageSize.height()));
        Sequence sq;
        const bool scanned = scanAll(sq, root);
        check(scanned && sq.count() == 6,
              QStringLiteral("③ 扫描到 6 条（实际 %1）").arg(sq.count()));
        const int maxWorkers = qMax(1, cputopology::performanceCores());

        {
            fetch::DecodePipeline pipe;
            pipe.setPrefetchTargetResolver([](int) { return QSize(320, 240); });
            check(pipe.workerCount() == 1,
                  QStringLiteral("③ 初始只有 1 个常驻 worker（实际 %1）")
                      .arg(pipe.workerCount()));
            Recorder rec;
            connectRecorder(pipe, rec);
            pipe.setSequence(&sq);
            for (int i = 0; i < 6; ++i) pipe.request(i, QSize(320, 240));
            const bool allReady = testsupport::waitFor([&] {
                for (int i = 0; i < 6; ++i) {
                    const imageread::Loaded l = lastState(rec, i);
                    if (l.image.isNull() || l.image.size() != QSize(320, 240))
                        return false;
                }
                return true;
            }, 20000);
            check(allReady, QStringLiteral("③ 6 个并发活跃请求全部完成"));
            const int grown = pipe.workerCount();
            check(grown <= maxWorkers,
                  QStringLiteral("③ worker 不超过性能核数 %1（实际 %2）")
                      .arg(maxWorkers).arg(grown));
            if (maxWorkers > 1)
                check(grown >= 2,
                      QStringLiteral("③ 并发活跃请求让常驻池增长（实际 %1）").arg(grown));

            QElapsedTimer settle;
            settle.start();
            while (settle.elapsed() < 300) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
                QThread::msleep(2);
            }
            check(pipe.workerCount() == grown,
                  QStringLiteral("③ 需求回落后不销毁 worker（%1 → %2）")
                      .arg(grown).arg(pipe.workerCount()));
        }

        {
            fetch::DecodePipeline pipe;
            pipe.setExtraPrefetchWorker(false);
            pipe.setPrefetchTargetResolver([](int) { return QSize(320, 240); });
            Recorder rec;
            connectRecorder(pipe, rec);
            pipe.setSequence(&sq);
            pipe.request(0, QSize(320, 240));
            const bool done = testsupport::waitFor([&] {
                return rec.states.value(0).size() > 0 && pipe.inFlightCount() == 0;
            }, 20000);
            check(done && pipe.workerCount() == 1,
                  QStringLiteral("③ 关掉预取额外 worker 时仍只有 1 个（实际 %1）")
                      .arg(pipe.workerCount()));
        }

        if (maxWorkers > 1) {
            //   用两张 4000x3000 的噪声 JPEG 把 worker1 的全尺寸解码占住，
            //   避免「图太小、活跃请求先完成，于是预取落到空闲 worker」的时序
            //   把测试变 flaky。
            const QString bigRoot = tmp.filePath(QStringLiteral("extra-worker"));
            check(makeNoiseSet(bigRoot, 2, QSize(4000, 3000)),
                  QStringLiteral("③b 夹具：2 张 4000x3000 噪声 JPEG"));
            Sequence bigSq;
            const bool scanned = scanAll(bigSq, bigRoot);
            check(scanned && bigSq.count() == 2,
                  QStringLiteral("③b 扫描到 2 条（实际 %1）").arg(bigSq.count()));
            fetch::DecodePipeline pipe;         // 默认开：预取可额外占 1 个 worker
            pipe.setPrefetchTargetResolver([](int) { return QSize(320, 240); });
            Recorder rec;
            connectRecorder(pipe, rec);
            pipe.setSequence(&bigSq);
            pipe.request(0, QSize(4000, 3000));
            const bool grew = testsupport::waitFor([&] {
                return pipe.workerCount() >= 2;
            }, 10000);
            check(grew, QStringLiteral("③b 默认允许预取额外 worker（至少 +1；实际 %1）")
                             .arg(pipe.workerCount()));
            testsupport::waitFor([&] {
                return rec.states.value(0).size() > 0 && pipe.inFlightCount() == 0;
            }, 20000);
        }
    }

    // ── ④ 预取目标只认显示层 resolver：同 target 的预取结果能直接命中缓存 ──
    {
        const QString root = tmp.filePath(QStringLiteral("prefetch-target"));
        check(makeSet(root, QSize(40, 60)), QStringLiteral("④ 夹具：5 张 JPEG"));
        Sequence sq;
        const bool scanned = scanAll(sq, root);
        check(scanned && sq.count() == 5,
              QStringLiteral("④ 扫描到 5 条（实际 %1）").arg(sq.count()));

        fetch::DecodePipeline pipe;
        Recorder rec;
        connectRecorder(pipe, rec);
        QSet<int> asked;
        //   故意让下一张的 target(10x15) ≠ 上一张按比例会猜到的 20x30：
        //   若模块还自己等比猜 target，预取结果就会与下面的正式请求对不上而重解。
        pipe.setPrefetchTargetResolver([&](int index) {
            asked.insert(index);
            return (index == 1) ? QSize(10, 15) : QSize(20, 30);
        });
        pipe.setSequence(&sq);
        pipe.request(0, QSize(20, 30));
        check(waitState(rec, 0, [](const imageread::Loaded &l) {
                  return !l.image.isNull() && l.image.size() == QSize(20, 30);
              }), QStringLiteral("④ 当前请求完成"));
        check(testsupport::waitFor([&] {
                  return asked.contains(1) && pipe.inFlightCount() == 0;
              }, 3000),
              QStringLiteral("④ 预取按 resolver 给出的 10x15 解 index 1"));

        pipe.request(1, QSize(10, 15));
        const int afterHit = pipe.inFlightCount();
        check(afterHit == 0,
              QStringLiteral("④ 同 target 的预取结果命中缓存、不再重解（inFlight=%1）")
                  .arg(afterHit));
        check(waitState(rec, 1, [](const imageread::Loaded &l) {
                  return !l.image.isNull() && l.image.size() == QSize(10, 15);
              }), QStringLiteral("④ 命中预取后交付 10x15"));
    }

    return check.finish();
}

}  // namespace

int main(int argc, char *argv[])
{
    return testsupport::suiteMain(argc, argv, [] { return runPipelineSelfTest(); });
}
