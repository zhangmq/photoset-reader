#include "testsupport.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QThread>
#include <QVector>

//   `symlink()` 只有 POSIX 有（见下面的 `Q_OS_UNIX` 分支），头文件同理
#ifdef Q_OS_UNIX
#  include <unistd.h>
#endif
//   Windows 的"隐藏"是**文件属性**（`FILE_ATTRIBUTE_HIDDEN`），点开头的名字不算隐藏 ——
//   夹具要按各平台的定义打标记，否则 `scanHidden=false` 的判定对不上。
#ifdef Q_OS_WIN
#  define WIN32_LEAN_AND_MEAN
#  define NOMINMAX
#  include <windows.h>
#endif

#include "sequence.h"
#include "archivesource.h"

// ══ 目录枚举规则自检（ib-test-scan）══════════════════════════════════════════
//   ★ 2026-10-31：随「浏览 / 图集库」删除，这套件改成**只驱动 `Sequence`**
//     （以前要经 `LibraryCore::requestReset` 落库、再从库里读回行；库没了）。
//     覆盖的那些规则没有变，仍是「扫描该怎么走」这一层：
//     ① 一次遍历顺序（先根 DFS + 同级自然排序）、条目数、容器数、`note.txt` 不算条目；
//     ② `scanHidden=true`：隐藏目录 / 隐藏文件（`isHidden()` 判定）进来；
//     ③ `recurseDepth` 边界（`recurseDepth=1` 只扫根 + 一层）；
//     ④ 符号链接环：条目有界、扫描在合理时间内结束；
//     ⑤ 打不开的压缩包（假 zip）不产出条目；
//     ⑥ 根目录无图 ⇒ 照常结束 + 第一批从子目录拿到 + 最终条数正确；
//     ⑦ 根不可用 ⇒ 空跑完 `Scaned` + 0 条 + 原因只走 `unsupportedReason()`。
//   规则：只碰临时目录，**不写任何库 / 设置**。
// ── 夹具：现写一个**最小 tar**（含一个普通文件 + 一个 symlink 成员）────────────
//   为什么不打 .tar.gz：libarchive 两种都认，不压缩就不用为了测试引入 gzip 依赖。
//   为什么自己拼：测试不该依赖系统 `tar` 命令，也不该往仓库里塞二进制夹具。
static void tarHeader(char *h, const QByteArray &name, char type, qint64 size,
                      const QByteArray &link = {})
{
    memset(h, 0, 512);
    memcpy(h, name.constData(), size_t(qMin<qsizetype>(name.size(), 99)));
    memcpy(h + 100, "0000644", 7);
    memcpy(h + 108, "0000000", 7);
    memcpy(h + 116, "0000000", 7);
    snprintf(h + 124, 12, "%011llo", static_cast<unsigned long long>(size));
    snprintf(h + 136, 12, "%011llo", 0ULL);
    memset(h + 148, ' ', 8);               // 校验和先把这 8 字节当空格算
    h[156] = type;                         // '0' 普通文件 / '2' symlink
    if (!link.isEmpty())
        memcpy(h + 157, link.constData(), size_t(qMin<qsizetype>(link.size(), 99)));
    memcpy(h + 257, "ustar", 5);
    memcpy(h + 263, "00", 2);
    unsigned sum = 0;
    for (int i = 0; i < 512; ++i) sum += static_cast<unsigned char>(h[i]);
    snprintf(h + 148, 8, "%06o", sum);
}

static bool writeTarWithSymlink(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    char h[512];
    const QByteArray payload = "PNG!";      // 内容无所谓：扫描不解码
    tarHeader(h, "a.png", '0', payload.size());
    f.write(h, 512);
    f.write(payload);
    f.write(QByteArray(512 - payload.size(), '\0'));
    tarHeader(h, "link.png", '2', 0, "a.png");
    f.write(h, 512);
    f.write(QByteArray(1024, '\0'));       // 归档结束：两个全零块
    return true;
}

static bool writeTarTwoImages(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    char h[512];
    const QByteArray a = "AAAA";
    const QByteArray b = "BBBB";
    tarHeader(h, "a.png", '0', a.size());
    f.write(h, 512);
    f.write(a);
    f.write(QByteArray(512 - a.size(), '\0'));
    tarHeader(h, "b.png", '0', b.size());
    f.write(h, 512);
    f.write(b);
    f.write(QByteArray(512 - b.size(), '\0'));
    f.write(QByteArray(1024, '\0'));
    return true;
}

static int runScanSelfTest()
{
    QTemporaryDir tmp;
    if (!tmp.isValid()) {
        qWarning() << "[scanselftest] 无法建临时目录";
        return 1;
    }

    testsupport::Check check(QStringLiteral("scanselftest"));

    // ── 夹具工具（内容无所谓：扫描**不解码**，只按扩展名列条目）──
    auto mkFile = [](const QString &path) -> bool {
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly)) return false;
        f.write("x");
        return true;
    };
    auto mkLink = [](const QString &target, const QString &linkPath) -> bool {
#ifdef Q_OS_UNIX
        QDir().mkpath(QFileInfo(linkPath).absolutePath());
        return ::symlink(target.toLocal8Bit().constData(),
                         linkPath.toLocal8Bit().constData()) == 0;
#else
        //   Windows 上不建符号链接（要特权）⇒ 环夹具**整块跳过**，不算夹具失败。
        //   其余规则照测；环那条断言在空目录上同样成立。
        Q_UNUSED(target); Q_UNUSED(linkPath);
        qInfo().noquote() << QStringLiteral("[scanselftest] 跳过：符号链接环（非 POSIX 平台）");
        return true;
#endif
    };
    //   把"隐藏"按平台写进夹具：POSIX 靠名字（点开头），Windows 靠文件属性。
    auto mkHidden = [](const QString &path) -> bool {
#ifdef Q_OS_WIN
        const QString native = QDir::toNativeSeparators(path);
        return ::SetFileAttributesW(reinterpret_cast<LPCWSTR>(native.utf16()),
                                    FILE_ATTRIBUTE_HIDDEN) != 0;
#else
        Q_UNUSED(path);
        return true;
#endif
    };

    // ── 小树 S：根 / 子目录 / 隐藏 / 深层 / 符号链接环 / 假压缩包 ──
    const QString rootS = tmp.filePath(QStringLiteral("scanS"));
    bool fixtureOk = QDir().mkpath(rootS);
    for (const QString &n : {QStringLiteral("p2.png"), QStringLiteral("p10.png"),
                             QStringLiteral("p1.png"), QStringLiteral(".hiddenfile.png")})
        fixtureOk = mkFile(rootS + QLatin1Char('/') + n) && fixtureOk;
    fixtureOk = mkFile(rootS + QStringLiteral("/sub/q1.png")) && fixtureOk;
    fixtureOk = mkFile(rootS + QStringLiteral("/sub/q2.png")) && fixtureOk;
    fixtureOk = mkFile(rootS + QStringLiteral("/.hidden/h.png")) && fixtureOk;
    //   ★ 隐藏标记：Windows 上必须打属性（点名字在那边不算隐藏）
    fixtureOk = mkHidden(rootS + QStringLiteral("/.hiddenfile.png")) && fixtureOk;
    fixtureOk = mkHidden(rootS + QStringLiteral("/.hidden")) && fixtureOk;
    fixtureOk = mkHidden(rootS + QStringLiteral("/.hidden/h.png")) && fixtureOk;
    fixtureOk = mkFile(rootS + QStringLiteral("/deep/l1/l2/l3/deep.png")) && fixtureOk;   // 层 4
    fixtureOk = mkFile(rootS + QStringLiteral("/deep/l1/l2/l3/l4/l5/tooDeep.png")) && fixtureOk; // 层 6
    fixtureOk = mkFile(rootS + QStringLiteral("/loop/li.png")) && fixtureOk;
    fixtureOk = mkFile(rootS + QStringLiteral("/zip/vol01.cbz")) && fixtureOk;             // 假压缩包
    // ★ 符号链接环：`back` 指回祖先（`ln -s ../../a` 的形态）、`self` 自指
    fixtureOk = mkLink(QStringLiteral(".."), rootS + QStringLiteral("/loop/back")) && fixtureOk;
    fixtureOk = mkLink(QStringLiteral("."), rootS + QStringLiteral("/loop/self")) && fixtureOk;

    // ── 小树 M：m1 / m2 / sub/m3 + 一个非图片文件 ──
    const QString rootM = tmp.filePath(QStringLiteral("scanM"));
    fixtureOk = QDir().mkpath(rootM) && fixtureOk;
    fixtureOk = mkFile(rootM + QStringLiteral("/m1.png")) && fixtureOk;
    fixtureOk = mkFile(rootM + QStringLiteral("/m2.png")) && fixtureOk;
    fixtureOk = mkFile(rootM + QStringLiteral("/sub/m3.png")) && fixtureOk;
    fixtureOk = mkFile(rootM + QStringLiteral("/note.txt")) && fixtureOk;

    // ── 小树 N：**根目录一张图都没有**，图都在子目录（40 张 ⇒ 第一批在扫完前到达）──
    const QString rootN = tmp.filePath(QStringLiteral("scanN"));
    fixtureOk = QDir().mkpath(rootN + QStringLiteral("/inner")) && fixtureOk;
    fixtureOk = mkFile(rootN + QStringLiteral("/note.txt")) && fixtureOk;
    const int innerN = 40;
    for (int i = 0; i < innerN; ++i)
        fixtureOk = mkFile(rootN + QStringLiteral("/inner/in%1.png").arg(i, 3, 10, QLatin1Char('0')))
                    && fixtureOk;

    check(fixtureOk, QStringLiteral("夹具：临时目录树（含符号链接环）写入成功"));

    // ── 扫一遍（**唯一入口 = `Sequence::startScan`**；本套件不碰库）──
    auto runScan = [](Sequence &sq, const QString &path, int depth, bool hidden,
                      int timeoutMs = 60000) -> bool {
        sq.startScan(path, depth, hidden);
        const bool done = testsupport::waitFor([&] {
            sq.drain();
            return sq.scanFinished();
        }, timeoutMs);
        while (sq.drain()) { }         // 收尾那一批（放批与写终态可能挨着）
        return done;
    };
    // 条目表里的**图的相对路径**（盘上 = 相对根；包内 = 最外层容器!/成员链）
    auto pathsOf = [](const Sequence &sq) {
        QStringList out;
        const QVector<Sequence::Item> &items = sq.items();
        for (const Sequence::Item &it : items) {
            if (it.kind != Sequence::Kind::Image) continue;
            if (it.loc.members.isEmpty())
                out << QDir(sq.rootPath()).relativeFilePath(it.loc.diskPath);
            else
                out << (QFileInfo(it.loc.diskPath).fileName() + QStringLiteral("!/")
                        + it.loc.members.join(QStringLiteral("!/")));
        }
        return out;
    };

    // ══ ① 小树 S：条目数 / 一次遍历顺序 / 容器 / 符号链接环 / 隐藏 / 深度 / 假 zip ══
    {
        Sequence sq;
        QElapsedTimer clock;
        clock.start();
        check(runScan(sq, rootS, 5, false),
              QStringLiteral("① 扫描跑完（符号链接环没挂死：等待有超时）"));
        //   * 2026-11-07：阈值 5000 → 30000。这条要证的是「符号链接环不会挂死」，不是性能；
        //     GitHub 的 Windows runner 冷缓存下同一次扫描实测 10453 ms，5 s 会偶发假红
        check(clock.elapsed() < 30000,
              QStringLiteral("① 符号链接环：整体扫描在合理时间内结束（%1 ms，上限 30 s）")
                  .arg(clock.elapsed()));

        const QStringList ks = pathsOf(sq);
        //   ★ 2026-10-19 用户定案：遍历 = **名称序先根遍历**（preorder DFS）—— 同层按名称排、
        //     **图片与子目录同序**，遇到子目录**当场下钻**（不是"先出完这一层的图再看下一层"）。
        const QStringList expectedS = {
            QStringLiteral("deep/l1/l2/l3/deep.png"), QStringLiteral("loop/li.png"),
            QStringLiteral("p1.png"), QStringLiteral("p2.png"), QStringLiteral("p10.png"),
            QStringLiteral("sub/q1.png"), QStringLiteral("sub/q2.png"),
        };
        check(ks.size() == 7 && sq.containers().size() == 6,
              QStringLiteral("① 条目数 = 7、容器（不含根 / 空容器）= 6（实际 %1 / %2）")
                  .arg(ks.size()).arg(sq.containers().size()));
        check(ks == expectedS,
              QStringLiteral("① 顺序 = **名称序先根遍历**（同层同序 + 遇到目录当场下钻）：%1")
                  .arg(ks.join(QLatin1Char(','))));
        check(!ks.contains(QStringLiteral(".hidden/h.png"))
                  && !ks.contains(QStringLiteral(".hiddenfile.png")),
              QStringLiteral("① 隐藏目录 / 隐藏文件默认不扫（scanHidden=false）"));
        check(ks.contains(QStringLiteral("deep/l1/l2/l3/deep.png")),
              QStringLiteral("① recurseDepth=5 内的目录照常进去"));
        check(!ks.contains(QStringLiteral("deep/l1/l2/l3/l4/l5/tooDeep.png")),
              QStringLiteral("① 超过 recurseDepth 的目录不进去（层 6 不在结果里）"));
        const QVector<Sequence::ScanSkip> skips = sq.scanSkips();
        check(skips.size() == 1
                  && skips.first().path == QStringLiteral("deep/l1/l2/l3/l4/l5")
                  && skips.first().reason == QLatin1String("recursion-depth"),
              QStringLiteral("① 因递归深度未进入的目录被列入驻留提示（实际 %1 条：%2）")
                  .arg(skips.size())
                  .arg(skips.isEmpty() ? QString() : skips.first().path));
        check(ks.count(QStringLiteral("loop/li.png")) == 1,
              QStringLiteral("① 符号链接环：整体扫描在合理时间内结束（%1 ms，上限 30 s）")
                  .arg(clock.elapsed()));
        check(!ks.contains(QStringLiteral("zip/vol01.cbz")),
              QStringLiteral("① **打不开**的压缩包（夹具是假 zip）不产出条目；目录节点照旧"));
    }

    // ══ ② scanHidden=true：隐藏项被扫进来 ══════════════════════
    {
        Sequence sq;
        const bool done = runScan(sq, rootS, 5, true);
        const QStringList ks = pathsOf(sq);
        check(done && ks.size() == 9 && sq.containers().size() == 7
                  && ks.contains(QStringLiteral(".hidden/h.png"))
                  && ks.contains(QStringLiteral(".hiddenfile.png")),
              QStringLiteral("② scanHidden=true：隐藏目录与隐藏文件都按 isHidden() 判定进来"
                             "（条目 %1 / 容器 %2）").arg(ks.size()).arg(sq.containers().size()));
    }

    // ══ ③ recurseDepth=1：只扫根 + 一层 ═══════════════════════════════
    {
        Sequence sq;
        const bool done = runScan(sq, rootS, 1, false);
        const QStringList ks = pathsOf(sq);
        check(done && ks.size() == 6
                  && !ks.contains(QStringLiteral("deep/l1/l2/l3/deep.png")),
              QStringLiteral("③ recurseDepth=1：只扫根 + 一层（%1 条，一层以外不进去）")
                  .arg(ks.size()));
        check(sq.containers().size() == 2,
              QStringLiteral("③ 容器只剩 loop / sub 两个（实际 %1）").arg(sq.containers().size()));
    }

    // ══ ④ 树 M：note.txt 不算条目；删文件重扫 ⇒ 条目少一条 ═══════════════
    {
        Sequence sq;
        const bool first = runScan(sq, rootM, 5, false);
        const int count1 = pathsOf(sq).size();
        check(first && count1 == 3,
              QStringLiteral("④ 扫描 M 跑完：条目数 = 3（note.txt 不算条目，实际 %1）").arg(count1));

        const bool removed = QFile::remove(rootM + QStringLiteral("/sub/m3.png"));
        Sequence again;
        const bool second = removed && runScan(again, rootM, 5, false);
        const QStringList ks = pathsOf(again);
        //   ★ `sub` 变空 ⇒ 它**不再是元素**（空容器不算）⇒ 容器数从 1 变成 0
        check(second && ks.size() == 2 && again.containers().size() == 0,
              QStringLiteral("④ 删掉 sub/m3.png 后重扫：条目 = 2、容器 = 0（空容器不算；实际 %1 / %2）")
                  .arg(ks.size()).arg(again.containers().size()));
        check(ks == QStringList({QStringLiteral("m1.png"), QStringLiteral("m2.png")}),
              QStringLiteral("④ 剩下的条目仍是 m1 / m2：%1").arg(ks.join(QLatin1Char(','))));
    }

    // ══ ⑤ 根目录无图：照常结束 + **第一批从子目录拿到**（扫完前）+ 最终条数正确 ══
    {
        Sequence sq;
        int  firstProgress = -1;
        bool firstBeforeFinish = false;
        sq.startScan(rootN, 5, false);
        QElapsedTimer clock;
        clock.start();
        while (!sq.scanFinished() && clock.elapsed() < 60000) {
            sq.drain();
            if (firstProgress < 0 && sq.discoveredCount() > 0 && !sq.scanFinished()) {
                firstProgress = sq.discoveredCount();
                firstBeforeFinish = true;
            }
            QThread::msleep(2);
        }
        while (sq.drain()) { }
        check(sq.scanFinished() && sq.state() == Sequence::State::Scaned,
              QStringLiteral("⑤ 加入来源（根目录无图，子目录 %1 张）且扫描照常结束").arg(innerN));
        //   ★ 这条是**时序**断言：只有在"扫描还没结束"时观察到部分发现才算验证过。
        //     机器够快（Windows runner 只建 40 个小文件）时，第一轮 drain 之前扫描就已经
        //     结束 ⇒ 这个性质**观测不到**，此时报"跳过"而不是失败（2026-11-05，Windows CI 实测）。
        if (!firstBeforeFinish) {
            qInfo().noquote()
                << QStringLiteral("[scanselftest] 跳过 ⑤ 增量发现：扫描在第一次 drain 前就结束，无法观测");
        } else {
            check(firstProgress > 0 && firstProgress < innerN,
                  QStringLiteral("⑤ **第一批从子目录拿到**：扫完前已发现 %1 张（< %2）")
                      .arg(firstProgress).arg(innerN));
        }
        const QStringList ks = pathsOf(sq);
        check(ks.size() == innerN && sq.containers().size() == 1,
              QStringLiteral("⑤ 最终 %1 条图 + 1 个容器（note.txt 不算，实际 %2 / %3）")
                  .arg(innerN).arg(ks.size()).arg(sq.containers().size()));
    }

    // ══ ⑥ 根不可用：空跑完 Scaned + 0 条 + 原因只走 `unsupportedReason()` ═══════
    {
        const QString rootGone = tmp.filePath(QStringLiteral("scanGone"));   // 刻意不创建
        Sequence sq;
        const bool done = runScan(sq, rootGone, 5, false, 30000);
        check(done && sq.state() == Sequence::State::Scaned && sq.items().isEmpty(),
              QStringLiteral("⑥ 根不存在 ⇒ 空跑完 Scaned + 0 条（状态 %1 / 条目 %2）")
                  .arg(int(sq.state())).arg(sq.items().size()));
        check(sq.unsupportedReason().contains(rootGone),
              QStringLiteral("⑥ 原因只走瞬时通道（不写盘）：%1").arg(sq.unsupportedReason()));
    }

    // ══ ⑦ 包内 symlink **不纳入序列**（用户 2026-11-28）════════════════════════
    //   真机案例：breezy tar.gz 里 `gnome/src/textures/*.png` 是 symlink 成员（大小 0），
    //   按名字收进序列 ⇒ 解不出、计数多一条。包内的一律不收；**文件系统上的 symlink 照旧处理**。
    {
        const QString tarPath = tmp.filePath(QStringLiteral("with-link.tar"));
        if (!writeTarWithSymlink(tarPath)) {
            check(false, QStringLiteral("⑦ 夹具：最小 tar 写不出来"));
        } else {
            ArchiveSource src;
            const bool ok = src.open(tarPath, QString(), ArchiveSource::Entries::ImagesOnly);
            QStringList got;
            for (int i = 0; ok && i < src.count(); ++i) got << src.nameAt(i);
            check(ok && got == QStringList{QStringLiteral("a.png")},
                  QStringLiteral("⑦ 包内 symlink 不入序列（实得 %1）").arg(got.join(QLatin1Char(','))));
        }
    }

    //   顺序解包流（DirectTile 压缩包成员）：分块回调拼出的字节必须与成员一致。
    {
        const QString tarPath = tmp.filePath(QStringLiteral("stream.tar"));
        if (!writeTarWithSymlink(tarPath)) {
            check(false, QStringLiteral("⑦b 夹具：流式 tar 写不出来"));
        } else {
            ArchiveSource src;
            const bool opened = src.open(tarPath, QString(), ArchiveSource::Entries::ImagesOnly);
            QByteArray got;
            QString why;
            bool password = false;
            const bool ok = opened && src.count() == 1
                            && src.extractAt(0, [&got](const char *d, qint64 n) {
                                   got.append(d, int(n));
                                   return true;
                               }, &password, &why);
            check(ok && got == QByteArrayLiteral("PNG!") && !password,
                  QStringLiteral("⑦b 顺序解包流按字节完整（ok=%1 size=%2 why=%3）")
                      .arg(ok ? 1 : 0).arg(got.size()).arg(why));
        }
    }

    //   顺序解包流被 sink 取消：游标必须作废；下一次仍能完整取下一项。
    {
        const QString tarPath = tmp.filePath(QStringLiteral("stream-cancel.tar"));
        if (!writeTarTwoImages(tarPath)) {
            check(false, QStringLiteral("⑦c 夹具：双成员 tar 写不出来"));
        } else {
            ArchiveSource src;
            QString why;
            bool password = false;
            bool opened = src.open(tarPath, QString(), ArchiveSource::Entries::ImagesOnly);
            int calls = 0;
            const bool cancelled = opened && src.count() == 2
                                   && !src.extractAt(0, [&](const char *, qint64) {
                                          ++calls;
                                          return false;
                                      }, &password, &why);
            check(cancelled && calls == 1 && why == QLatin1String("cancelled") && !password,
                  QStringLiteral("⑦c sink 取消（why=%1 calls=%2）").arg(why).arg(calls));
            QByteArray got;
            const bool next = opened && src.count() == 2
                              && src.extractAt(1, [&](const char *d, qint64 n) {
                                     got.append(d, int(n));
                                     return true;
                                 }, &password, &why);
            check(next && got == QByteArrayLiteral("BBBB") && !password,
                  QStringLiteral("⑦c 取消后下一项仍完整（ok=%1 size=%2 why=%3）")
                      .arg(next ? 1 : 0).arg(got.size()).arg(why));
        }
    }

    return check.finish();
}

int main(int argc, char *argv[])
{
    return testsupport::suiteMain(argc, argv, &runScanSelfTest);
}
