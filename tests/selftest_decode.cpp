#include "testsupport.h"

//   ★ 这些是**产品契约**，不是实现细节：解码链的输出格式、能力表的一致性、
//     占位图的几何规则。三条都是"错了会直接看见（黑屏 / 列表说假话 / 占位大小离谱）"的东西。
#include "decode/capabilities.h"
#include "hugeimage.h"
#include "hugeimage_stream.h"
#include "imageread.h"
#include "placeholder.h"

#include <QBuffer>
#include <QColor>
#include <QDir>
#include <QFile>
#include <QImageReader>
#include <QImageWriter>

#include <cstdlib>
#include <cstring>

namespace {

//   ① 能力表自洽：**列出来的都能解、解不了的不会列**
void testCapabilityConsistency(testsupport::Check &check)
{
    decode::Capabilities &caps = decode::Capabilities::instance();
    caps.probe();

    const QStringList sfx = caps.suffixes();
    check(!sfx.isEmpty(), QStringLiteral("① 能力表非空（本机 %1 个后缀）").arg(sfx.size()));

    bool allDecodable = true;
    for (const QString &s : sfx) {
        if (!caps.canDecodeSuffix(s)) allDecodable = false;
    }
    check(allDecodable, QStringLiteral("① 列出来的后缀 `canDecodeSuffix()` 全部为真"));

    //   ★ 策略排除：PDF 不做（用户 2026-11-06）——即便本机的 Qt 插件能解，也不许出现
    check(!sfx.contains(QStringLiteral("pdf")) && !sfx.contains(QStringLiteral("pdd")),
          QStringLiteral("① PDF 被策略排除（不进图片列表）"));
    check(!caps.canDecodeSuffix(QStringLiteral("pdf")),
          QStringLiteral("① `canDecodeSuffix(pdf)` 为假"));

    //   owners() 的键必须都在 suffixes() 里（不能有"只认领不列出"的后缀）
    const QHash<QString, QStringList> owners = caps.owners();
    bool ownersSubset = true;
    for (auto it = owners.cbegin(); it != owners.cend(); ++it) {
        if (!sfx.contains(it.key())) ownersSubset = false;
    }
    check(ownersSubset, QStringLiteral("① `owners()` 的键都在 `suffixes()` 里"));

    //   探测幂等：重复 probe 不改变结果（`main` 会显式探一次，测试再探一次）
    const QStringList again = caps.suffixes();
    check(again == sfx, QStringLiteral("① 探测幂等（两次结果一致）"));
}

//   ② 链式解码：一张真图必须解得出，而且报得出 provider
void testChainDecode(testsupport::Check &check, const QString &dir)
{
    const QString p = dir + QStringLiteral("/tiny.png");
    QImage src(40, 60, QImage::Format_RGB32);
    src.fill(QColor(20, 120, 200));
    check(src.save(p, "PNG"), QStringLiteral("② 夹具：写一张 40x60 PNG"));

    decode::Source s;
    s.isDisk = true;
    s.path = p;
    const decode::Result r = decode::Capabilities::instance().decode(s);
    check(r.outcome == decode::Outcome::Image, QStringLiteral("② 链上解出图（不是占位/缺图）"));
    check(!r.provider.isEmpty(), QStringLiteral("② 报出了 provider（%1）").arg(r.provider));
    check(r.image.size() == QSize(40, 60), QStringLiteral("② 尺寸 40x60（实际 %1x%2）")
                                               .arg(r.image.width()).arg(r.image.height()));

    //   尺寸查询也走同一条链
    const QSize q = decode::Capabilities::instance().querySize(s);
    check(q == QSize(40, 60), QStringLiteral("② querySize = 40x60（实际 %1x%2）")
                                  .arg(q.width()).arg(q.height()));
}

//   ③ ★ 回归：**16-bit 输入必须变成 32-bit 上屏**
//      2026-11-06 实测：Linux 的 kimg_raw 解 ARW 给 `Format_RGBX64`（depth=64），
//      我们整条链路只认 8-bit ⇒ 窗口全黑、GUI 线程被拖住。这里用 16-bit PNG 复现同一件事
//      （不需要 RAW 素材，任何平台都能跑）。
void testBitDepthNormalized(testsupport::Check &check, const QString &dir)
{
    const QString p = dir + QStringLiteral("/sixteen.png");
    QImage wide(120, 160, QImage::Format_RGBX64);
    wide.fill(QColor(30, 60, 90));
    check(wide.save(p, "PNG"), QStringLiteral("③ 夹具：写一张 16-bit PNG"));

    //   夹具自检：真的要能读成 16-bit，否则这条测试是空的
    {
        QImageReader r(p);
        const QImage raw = r.read();
        check(!raw.isNull() && raw.depth() > 32,
              QStringLiteral("③ 夹具确实是 16-bit（depth=%1）").arg(raw.depth()));
    }

    imageread::Location loc;
    loc.diskPath = p;
    const imageread::Loaded loaded = imageread::load(loc);
    check(!loaded.image.isNull(), QStringLiteral("③ 16-bit 图解出来了"));
    check(loaded.image.depth() == 32,
          QStringLiteral("③ ★ 上屏路径拿到的必须是 32-bit（实际 %1）").arg(loaded.image.depth()));
    check(loaded.image.size() == QSize(120, 160),
          QStringLiteral("③ 尺寸没被改（%1x%2）").arg(loaded.image.width()).arg(loaded.image.height()));
}

//   ④ 占位图几何：三条规则都是用户定的口径
void testPlaceholderGeometry(testsupport::Check &check)
{
    check(placeholder::screenSize(QSize(1200, 1800)) == QSize(720, 1080),
          QStringLiteral("④ 大图等比装进 1920x1080（1200x1800 => 720x1080）"));
    //   ★ 只缩不放：40x60 的图不许被"装进 1080p"放大
    check(placeholder::screenSize(QSize(40, 60)) == QSize(40, 60),
          QStringLiteral("④ ★ 小图不放大（40x60 保持 40x60）"));
    check(placeholder::screenSize(QSize()) == QSize(1080, 1080),
          QStringLiteral("④ 尺寸未知 => 1080x1080 方图"));

    const QImage thumb = placeholder::draw(QSize(90, 60));
    check(!thumb.isNull() && thumb.size() == QSize(90, 60),
          QStringLiteral("④ 缩略图直接按目标尺寸画（90x60）"));
}

//   ⑤ 三态：缺图 / 占位 / 有图 —— 判据只有"读到字节了吗 + 拿到非空图了吗"
void testThreeStates(testsupport::Check &check, const QString &dir)
{
    //   缺图：文件不在
    {
        imageread::Location loc;
        loc.diskPath = dir + QStringLiteral("/does-not-exist.png");
        const imageread::Loaded l = imageread::load(loc);
        check(l.image.isNull() && !l.hasBytes,
              QStringLiteral("⑤ 缺图：没有字节、也没有图"));
    }
    //   占位：有字节、解不出
    {
        const QString p = dir + QStringLiteral("/garbage.png");
        QFile f(p);
        check(f.open(QIODevice::WriteOnly), QStringLiteral("⑤ 夹具：写垃圾文件"));
        f.write(QByteArray(2048, '\x5A'));
        f.close();
        imageread::Location loc;
        loc.diskPath = p;
        const imageread::Loaded l = imageread::load(loc);
        check(l.image.isNull() && l.hasBytes,
              QStringLiteral("⑤ 占位：有字节但解不出（不当缺图）"));
    }
    //   占位（0 字节）：**文件在**就算有字节（用户 2026-11-28）
    //     真机事故：两张 0 字节 svg 被当"缺图" ⇒ 查看屏跳过 + 时间轴空白。
    {
        const QString p = dir + QStringLiteral("/empty.png");
        QFile f(p);
        check(f.open(QIODevice::WriteOnly), QStringLiteral("⑤ 夹具：写 0 字节文件"));
        f.close();
        imageread::Location loc;
        loc.diskPath = p;
        const imageread::Loaded l = imageread::load(loc);
        check(l.image.isNull() && l.hasBytes,
              QStringLiteral("⑤ 占位：文件在但 0 字节（不当缺图）"));
    }
    //   有图
    {
        const QString p = dir + QStringLiteral("/good.png");
        QImage img(20, 30, QImage::Format_RGB32);
        img.fill(Qt::darkGreen);
        check(img.save(p, "PNG"), QStringLiteral("⑤ 夹具：写一张好图"));
        imageread::Location loc;
        loc.diskPath = p;
        const imageread::Loaded l = imageread::load(loc);
        check(!l.image.isNull() && l.hasBytes, QStringLiteral("⑤ 有图：解出来了"));
    }
}

//   ⑥ 大图路由阈值 / P1 档位（纯函数，不用素材）
//      ★ 这是"普通图必须整解"的回归闸：阈值/档位写错，就会把所有页都解成缩略图。
void testHugeImagePlan(testsupport::Check &check)
{
    const QSize hd(20000, 15000);                 // 300 MP（基线里的 d_300mp.jpg）

    check(hugeimage::decodedBytes(hd) == 1200000000LL,
          QStringLiteral("⑥ 300 MP 整解 = 1.2e9 字节（实际 %1）").arg(hugeimage::decodedBytes(hd)));
    check(hugeimage::isLargeImage(hd), QStringLiteral("⑥ 300 MP 最长边 ≥3840 ⇒ 大图路由"));
    check(hugeimage::isLargeImage(QSize(3840, 2160)), QStringLiteral("⑥ 4K 也走大图路由"));
    check(hugeimage::isLargeImage(QSize(2160, 3840)), QStringLiteral("⑥ 竖图按最长边判断"));
    check(hugeimage::isLargeImage(QSize(3839, 4000)),
          QStringLiteral("⑥ 最长边 4000 ≥3840"));
    check(!hugeimage::isLargeImage(QSize(3000, 2000)),
          QStringLiteral("⑥ 最长边 3000 <3840 不走大图路由"));

    //   档位：取"不小于显示倍率的最小档"；上限 1（允许整解），下限 1/8（JPEG DCT）。
    //   ★ 5% 容差：0.1267 只比 1/8 高 1.3% ⇒ 允许 1/8（不动内存 ×4 跳到 1/4）。
    check(qFuzzyCompare(hugeimage::levelFor(0.15), 0.25),
          QStringLiteral("⑥ 0.15 ⇒ 1/4 档（实际 %1）").arg(hugeimage::levelFor(0.15)));
    check(qFuzzyCompare(hugeimage::levelFor(0.10), 0.125),
          QStringLiteral("⑥ 0.10 ⇒ 1/8 档（下限）"));
    check(qFuzzyCompare(hugeimage::levelFor(0.1267), 0.125),
          QStringLiteral("⑥ 0.1267 ⇒ 1/8 档（容差内，实际 %1）")
              .arg(hugeimage::levelFor(0.1267)));
    check(qFuzzyCompare(hugeimage::levelFor(0.90), 1.0),
          QStringLiteral("⑥ 0.90 ⇒ 整解档（不再有 1/2 硬上限）"));
    check(qFuzzyCompare(hugeimage::levelFor(0.52), 0.5),
          QStringLiteral("⑥ 0.52 ⇒ 1/2 档（5% 容差内）"));
    check(qFuzzyCompare(hugeimage::levelFor(0.0), 0.125),
          QStringLiteral("⑥ 视口未知 ⇒ 1/8 档（仅档位函数）"));

    //   目标尺寸
    check(hugeimage::targetFor(hd, 0.144) == QSize(5000, 3750),
          QStringLiteral("⑥ 300 MP @0.144 ⇒ 5000x3750（实际 %1x%2）")
              .arg(hugeimage::targetFor(hd, 0.144).width())
              .arg(hugeimage::targetFor(hd, 0.144).height()));
    check(hugeimage::targetFor(hd, 0.1267) == QSize(2500, 1875),
          QStringLiteral("⑥ 300 MP @0.1267 ⇒ 1/8 档（容差，不跳到 1/4）"));
    check(hugeimage::targetFor(hd, 0.90).isEmpty(),
          QStringLiteral("⑥ 显示期望就是整解 ⇒ 不再被硬压档"));
    check(hugeimage::targetFor(QSize(8000, 8000), 0.90).isEmpty(),
          QStringLiteral("⑥ 普通图放得下 ⇒ 整解（行为不变）"));
    check(hugeimage::targetFor(QSize(8000, 8000), 0.50) == QSize(4000, 4000),
          QStringLiteral("⑥ 设置开 ⇒ 按屏幕 1/2"));
    check(hugeimage::targetFor(QSize(8000, 8000), 0.0).isEmpty(),
          QStringLiteral("⑥ 视口未知 ⇒ 不猜，整解"));
    check(hugeimage::targetFor(hd, 0.0).isEmpty(),
          QStringLiteral("⑥ 视口未知的大图也不预先降档"));

    //   ★ 向下取整：20004/8 = 2500.5 —— qRound 会给出 2501，Qt 就会选细一档（1/8→1/4）
    check(hugeimage::targetFor(QSize(20004, 15003), 0.1) == QSize(2500, 1875),
          QStringLiteral("⑥ 档位换算向下取整（20004x15003 ⇒ 2500x1875）"));

    //   ★ 去掉单张预算 1/4 上限：0.5 显示倍率就是 1/2 档，不再被内存预算压到 1/8。
    check(hugeimage::targetFor(hd, 0.5) == QSize(10000, 7500),
          QStringLiteral("⑥ 0.5 ⇒ 1/2 档（无预算压档）"));
}

//   在 JPEG 的 SOI 之后插一段最小 EXIF APP1（Orientation=6，顺时针 90°）。
//   ★ 不依赖 exiftool / ImageMagick：EXIF 就是"TIFF 头 + 一个 IFD"，自己拼更稳
//     （CI 上也没有这些工具），而且这条测试要的就是**真实 EXIF 通路**。
bool saveJpegWithOrientation(const QImage &img, const QString &path, quint16 orientation)
{
    QByteArray jpeg;
    QBuffer out(&jpeg);
    if (!out.open(QIODevice::WriteOnly)) return false;
    if (!img.save(&out, "JPEG")) return false;
    out.close();
    if (jpeg.size() < 2 || uchar(jpeg[0]) != 0xFF || uchar(jpeg[1]) != 0xD8) return false;

    QByteArray tiff;
    const auto u16 = [&tiff](quint16 v) {
        tiff.append(char(v & 0xFF));
        tiff.append(char(v >> 8));
    };
    const auto u32 = [&tiff](quint32 v) {
        tiff.append(char(v & 0xFF));
        tiff.append(char((v >> 8) & 0xFF));
        tiff.append(char((v >> 16) & 0xFF));
        tiff.append(char((v >> 24) & 0xFF));
    };
    tiff.append("II", 2);          // 小端
    u16(42);                       // TIFF magic
    u32(8);                        // IFD0 偏移
    u16(1);                        // 一个条目
    u16(0x0112);                   // Orientation
    u16(3);                        // SHORT
    u32(1);                        // 1 个值
    u16(orientation);              // 值（SHORT 左对齐进 4 字节）
    u16(0);
    u32(0);                        // 没有下一个 IFD

    QByteArray app1;
    app1.append("Exif\0\0", 6);
    app1.append(tiff);
    QByteArray segment;
    segment.append(char(0xFF));
    segment.append(char(0xE1));
    const quint16 len = quint16(app1.size() + 2);
    segment.append(char(len >> 8));
    segment.append(char(len & 0xFF));
    segment.append(app1);

    QFile f(path);
    if (!f.open(QIODevice::WriteOnly)) return false;
    if (f.write(jpeg.left(2)) != 2) return false;
    if (f.write(segment) != segment.size()) return false;
    return f.write(jpeg.mid(2)) == jpeg.size() - 2;
}

//   ⑦ 按目标尺寸的显示解码（超大图 P1 的 provider 契约）
//      · 目标尺寸是**显示坐标系**（EXIF 旋转后），Qt 的 scaledSize 是变换前 ⇒ 必须交换宽高；
//      · `originalSize` 必须还是源尺寸（OSD / 几何用它）；
//      · 不传 target 时行为与以前逐位相同（整解）。
void testScaledDecode(testsupport::Check &check, const QString &dir)
{
    decode::Capabilities &caps = decode::Capabilities::instance();

    //   ── 普通图：target 可选，输出就是 target；不传 target 仍整解 ──
    {
        const QString p = dir + QStringLiteral("/scaled.jpg");
        QImage src(400, 300, QImage::Format_RGB32);
        src.fill(QColor(90, 40, 160));
        check(src.save(p, "JPEG"), QStringLiteral("⑦ 夹具：写一张 400x300 JPEG"));

        decode::Source s;
        s.isDisk = true;
        s.path = p;
        const decode::Result small = caps.decode(s, 0, QSize(100, 75));
        check(small.outcome == decode::Outcome::Image && small.image.size() == QSize(100, 75),
              QStringLiteral("⑦ 按 target 解码 ⇒ 100x75（实际 %1x%2）")
                  .arg(small.image.width()).arg(small.image.height()));
        check(small.originalSize == QSize(400, 300),
              QStringLiteral("⑦ originalSize 仍是源尺寸 400x300（实际 %1x%2）")
                  .arg(small.originalSize.width()).arg(small.originalSize.height()));

        const decode::Result full = caps.decode(s, 0);
        check(full.image.size() == QSize(400, 300),
              QStringLiteral("⑦ 不传 target ⇒ 整解 400x300（实际 %1x%2）")
                  .arg(full.image.width()).arg(full.image.height()));
    }

    //   ── EXIF Orientation=6（顺时针 90°）：源 400x300 ⇒ 显示 300x400 ──
    //       target 用**显示**尺寸 150x200；若没交换宽高，输出会是 200x150 ⇒ 这条会红。
    {
        const QString p = dir + QStringLiteral("/rotated.jpg");
        QImage src(400, 300, QImage::Format_RGB32);
        src.fill(QColor(30, 120, 60));
        check(saveJpegWithOrientation(src, p, 6),
              QStringLiteral("⑦ 夹具：写一张 Orientation=6 的 400x300 JPEG"));

        //   夹具自检：EXIF 真的要生效（否则这条测试是空的）
        QImageReader r(p);
        r.setAutoTransform(true);
        const QSize shown = r.read().size();
        check(shown == QSize(300, 400),
              QStringLiteral("⑦ 夹具显示尺寸 300x400（实际 %1x%2）")
                  .arg(shown.width()).arg(shown.height()));

        decode::Source s;
        s.isDisk = true;
        s.path = p;
        const decode::Result rot = caps.decode(s, 0, QSize(150, 200));
        check(rot.image.size() == QSize(150, 200),
              QStringLiteral("⑦ 旋转图按**显示** target 解码 ⇒ 150x200（实际 %1x%2）")
                  .arg(rot.image.width()).arg(rot.image.height()));
        check(rot.originalSize == QSize(300, 400),
              QStringLiteral("⑦ 旋转图 originalSize = 显示尺寸 300x400（实际 %1x%2）")
                  .arg(rot.originalSize.width()).arg(rot.originalSize.height()));
    }

    //   ── 不支持缩比解码的格式（PNG）：**不假装降采样**，退回整解 ──
    //       ★ 契约：target 只是"省内存的请求"，不是正确性要求；Qt 的 PNG handler 没有
    //         ScaledSize，若走"整解 + 缩放"会既费内存又多一遍全图缩放 ⇒ 必须整解。
    {
        const QString p = dir + QStringLiteral("/scaled.png");
        QImage src(400, 300, QImage::Format_RGB32);
        src.fill(QColor(10, 90, 170));
        check(src.save(p, "PNG"), QStringLiteral("⑦ 夹具：写一张 400x300 PNG"));
        decode::Source s;
        s.isDisk = true;
        s.path = p;
        const decode::Result r = caps.decode(s, 0, QSize(100, 75));
        check(r.image.size() == QSize(400, 300),
              QStringLiteral("⑦ PNG 不支持缩比 ⇒ 整解 400x300（实际 %1x%2）")
                  .arg(r.image.width()).arg(r.image.height()));
        check(r.originalSize == QSize(400, 300),
              QStringLiteral("⑦ PNG originalSize = 400x300"));
    }
}

//   ⑧ 超大图顺序流（P2 provider）：只收能真正逐行输出的磁盘基线 JPEG / 8-bit PNG；
//      band 连续覆盖整幅、格式/尺寸正确、与正常解码像素一致；sink 停止能中止；
//      渐进 JPEG / 带方向 JPEG 必须返回 false（由调用方回退整解）。
void testStreamDecode(testsupport::Check &check, const QString &dir)
{
    decode::Capabilities &caps = decode::Capabilities::instance();
    const QSize sz(137, 180);
    QImage src(sz, QImage::Format_RGBA8888);
    for (int y = 0; y < sz.height(); ++y) {
        for (int x = 0; x < sz.width(); ++x) {
            src.setPixelColor(x, y, QColor((x * 7 + y * 3) % 256, (x * 13 + 17) % 256,
                                           (y * 5 + 9) % 256, (x + y) % 256));
        }
    }
    auto compare = [](const QImage &a, const QImage &b, double *meanAbs, int *maxAbs) {
        if (a.size() != b.size()) { *meanAbs = 1e9; *maxAbs = 999; return; }
        double sum = 0;
        int mx = 0;
        const int n = a.width() * a.height() * 4;
        for (int y = 0; y < a.height(); ++y) {
            const uchar *pa = a.constScanLine(y);
            const uchar *pb = b.constScanLine(y);
            for (int i = 0; i < a.width() * 4; ++i) {
                const int d = abs(int(pa[i]) - int(pb[i]));
                sum += d;
                mx = qMax(mx, d);
            }
        }
        *meanAbs = sum / qMax(1, n);
        *maxAbs = mx;
    };
    auto run = [&](const QString &path, bool expectOk, const char *label,
                   double meanTol, int maxTol) {
        decode::Source s;
        s.isDisk = true;
        s.path = path;
        const QSize expected = caps.querySize(s);
        if (expectOk)
            check(expected == sz, QStringLiteral("⑧ %1：querySize = 137x180（实际 %2x%3）")
                                      .arg(QString::fromLatin1(label))
                                      .arg(expected.width()).arg(expected.height()));
        int last = 0, bands = 0;
        bool shape = true;
        QImage streamed(sz, QImage::Format_RGBA8888);
        streamed.fill(Qt::transparent);
        QString why;
        const bool ok = caps.decodeStream(
            s, 0, expected,
            [&](int y, int rows, const QImage &band) {
                if (y != last || rows <= 0 || y + rows > sz.height()
                    || band.format() != QImage::Format_RGBA8888
                    || band.size() != QSize(sz.width(), rows))
                    shape = false;
                if (!shape) return false;
                for (int r = 0; r < rows; ++r)
                    std::memcpy(streamed.scanLine(y + r), band.constScanLine(r),
                                size_t(sz.width()) * 4);
                last = y + rows;
                ++bands;
                return true;
            },
            &why);
        if (!expectOk) {
            check(!ok, QStringLiteral("⑧ %1：应回退（%2）")
                           .arg(QString::fromLatin1(label))
                           .arg(why.isEmpty() ? QStringLiteral("unsupported")
                                              : why));
            return;
        }
        if (!ok) {
            //   这些用例在编译期已确认有对应 libjpeg/libpng；仍返回 false 是回归，
            //   不能把“应当支持却回退”伪装成跳过。
            check(false, QStringLiteral("⑧ %1：期望顺序流但 provider 返回 false（%2）")
                             .arg(QString::fromLatin1(label))
                             .arg(why.isEmpty() ? QStringLiteral("unsupported") : why));
            return;
        }
        decode::Result normal = caps.decode(s, 0);
        const QImage want = normal.image.convertToFormat(QImage::Format_RGBA8888);
        double meanAbs = 0;
        int maxAbs = 0;
        compare(streamed, want, &meanAbs, &maxAbs);
        check(last == sz.height() && bands >= 2,
              QStringLiteral("⑧ %1：band 连续覆盖且至少 2 条（bands=%2, end=%3）")
                  .arg(QString::fromLatin1(label)).arg(bands).arg(last));
        check(shape, QStringLiteral("⑧ %1：每条 band 是全宽 RGBA8").arg(QString::fromLatin1(label)));
        check(meanAbs <= meanTol && maxAbs <= maxTol,
              QStringLiteral("⑧ %1：与正常解码一致（mean=%2, max=%3）")
                  .arg(QString::fromLatin1(label))
                  .arg(meanAbs, 0, 'f', 3).arg(maxAbs));

        //   sink 要求停止 ⇒ provider 必须中止。
        int calls = 0;
        bool stopped = false;
        const bool aborted = caps.decodeStream(
            s, 0, expected,
            [&](int, int, const QImage &) {
                ++calls;
                if (calls == 1) return true;
                stopped = true;
                return false;
            },
            nullptr);
        check(!aborted && stopped,
              QStringLiteral("⑧ %1：sink 返回 false 能中止流（calls=%2）")
                  .arg(QString::fromLatin1(label)).arg(calls));
    };

#if defined(IB_HAVE_LIBJPEG)
    {
        const QString p = dir + QStringLiteral("/stream.jpg");
        QImage rgb = src.convertToFormat(QImage::Format_RGB32);
        check(rgb.save(p, "JPEG", 92), QStringLiteral("⑧ 夹具：基线 JPEG"));
        run(p, true, "JPEG", 2.5, 24);
    }
    {
        //   渐进 JPEG：不能真流式 ⇒ 必须回退。
        const QString p = dir + QStringLiteral("/stream_progressive.jpg");
        QImageWriter w(p, "jpeg");
        w.setQuality(92);
        w.setProgressiveScanWrite(true);
        if (w.write(src.convertToFormat(QImage::Format_RGB32)))
            run(p, false, "progressive JPEG", 0, 0);
    }
#endif
#if defined(IB_HAVE_LIBPNG)
    {
        const QString p = dir + QStringLiteral("/stream.png");
        check(src.save(p, "PNG"), QStringLiteral("⑧ 夹具：8-bit RGBA PNG"));
        run(p, true, "PNG", 1.0, 8);
    }
    {
        //   调色板 PNG（无 tRNS）：libpng 展开成 RGB 后必须补 alpha 才能流式。
        QImage pal(sz, QImage::Format_Indexed8);
        QVector<QRgb> colors;
        for (int i = 0; i < 256; ++i)
            colors << qRgb(i, (i * 3) % 256, (i * 7) % 256);
        pal.setColorTable(colors);
        for (int y = 0; y < sz.height(); ++y)
            for (int x = 0; x < sz.width(); ++x)
                pal.setPixel(x, y, (x + y * 3) % 256);
        const QString p = dir + QStringLiteral("/stream_palette.png");
        check(pal.save(p, "PNG"), QStringLiteral("⑧ 夹具：8-bit 调色板 PNG（无 tRNS）"));
        run(p, true, "palette PNG", 0.0, 0);
    }
#endif
    {
        //   带 EXIF 方向的 JPEG（测试里别处已经生成过）：流式不支持方向、必须回退。
        const QString p = dir + QStringLiteral("/rotated.jpg");
        if (QFile::exists(p)) run(p, false, "rotated JPEG", 0, 0);
    }
    if (!caps.suffixes().isEmpty()) {
        //   明确不支持的格式：不能声称能流式。
        const QString p = dir + QStringLiteral("/stream.bmp");
        if (src.convertToFormat(QImage::Format_RGB32).save(p, "BMP")) {
            decode::Source s;
            s.isDisk = true;
            s.path = p;
            check(!caps.decodeStream(s, 0, sz, [](int, int, const QImage &) { return true; },
                                     nullptr),
                  QStringLiteral("⑧ BMP 不假装流式"));
        }
    }
}

//   ⑨ 超大图临时行存储：顺序 append、随机矩形读、未写行拒绝、销毁即删除。
void testTempRowStore(testsupport::Check &check, const QString &dir)
{
    const QSize sz(37, 70);
    QImage src(sz, QImage::Format_RGBA8888);
    for (int y = 0; y < sz.height(); ++y) {
        for (int x = 0; x < sz.width(); ++x) {
            const int a = (x * 9 + y * 5) % 256;
            src.setPixelColor(x, y, QColor((x * 3) % 256, (y * 7) % 256, (x + y) % 256, a));
        }
    }
    QString why;
    std::unique_ptr<hugeimage::TempRowStore> store =
        hugeimage::TempRowStore::create(sz, &why, dir + QStringLiteral("/huge-store"));
    if (!store) {
        qInfo().noquote() << QStringLiteral("[decodetest] 跳过⑨：临时存储不可用（%1）").arg(why);
        return;
    }
    check(store->size() == sz, QStringLiteral("⑨ 临时存储尺寸 37x70"));
    check(store->totalBytes() == qint64(sz.width()) * sz.height() * 4,
          QStringLiteral("⑨ totalBytes = 37×70×4"));
    QImage tmp;
    check(!store->readRect(QRect(0, 0, 4, 4), &tmp),
          QStringLiteral("⑨ 还没写的行不能读"));

    const int chunks[] = { 7, 20, 43 };
    int y = 0;
    bool appended = true;
    for (int h : chunks) {
        QImage band = src.copy(0, y, sz.width(), h);
        if (band.format() != QImage::Format_RGBA8888) band = band.convertToFormat(QImage::Format_RGBA8888);
        if (!store->appendRows(y, band, &why)) {
            appended = false;
            qInfo().noquote() << QStringLiteral("[decodetest] ⑨ append 失败：%1").arg(why);
            break;
        }
        y += h;
    }
    check(appended && store->writtenRows() == sz.height() && store->complete(),
          QStringLiteral("⑨ 顺序行带写满（written=%1, complete=%2）")
              .arg(store->writtenRows()).arg(store->complete() ? 1 : 0));
    check(!store->appendRows(0, src.copy(0, 0, sz.width(), 1), &why),
          QStringLiteral("⑨ 写完后再从中间追加被拒绝"));

    bool same = true;
    const QRect rects[] = {
        QRect(0, 0, sz.width(), sz.height()),
        QRect(5, 10, 11, 13),
        QRect(36, 69, 1, 1),
        QRect(0, 35, sz.width(), 35),
    };
    for (const QRect &r : rects) {
        QImage got;
        if (!store->readRect(r, &got, &why)) {
            same = false;
            qInfo().noquote() << QStringLiteral("[decodetest] ⑨ readRect 失败：%1").arg(why);
            continue;
        }
        if (got.size() != r.size() || got.format() != QImage::Format_RGBA8888) {
            same = false;
            continue;
        }
        for (int row = 0; row < r.height(); ++row) {
            const uchar *a = src.constScanLine(r.y() + row) + r.x() * 4;
            const uchar *b = got.constScanLine(row);
            if (std::memcmp(a, b, size_t(r.width()) * 4) != 0) {
                same = false;
                break;
            }
        }
    }
    check(same, QStringLiteral("⑨ 随机矩形读与源 RGBA 逐字节一致"));

    //   ⑩ 组合：provider 顺序流 → TempRowStore → 随机读回（ctest 覆盖实际接线形态）。
#if defined(IB_HAVE_LIBPNG)
    {
        const QString p = dir + QStringLiteral("/stream_store.png");
        if (src.save(p, "PNG")) {
            std::unique_ptr<hugeimage::TempRowStore> streamed =
                hugeimage::TempRowStore::create(sz, &why,
                                                dir + QStringLiteral("/huge-store-stream"));
            if (!streamed) {
                qInfo().noquote() << QStringLiteral("[decodetest] 跳过⑩：临时存储不可用（%1）").arg(why);
            } else {
                decode::Source source;
                source.isDisk = true;
                source.path = p;
                bool appendedOk = true;
                const bool streamOk = decode::Capabilities::instance().decodeStream(
                    source, 0, sz,
                    [&](int y, int rows, const QImage &band) {
                        if (!streamed->appendRows(y, band, &why)) {
                            appendedOk = false;
                            return false;
                        }
                        return true;
                    },
                    &why);
                QImage got;
                const bool readOk = streamed->readRect(QRect(0, 0, sz.width(), sz.height()),
                                                       &got, &why);
                bool same = readOk && appendedOk && streamOk && streamed->complete()
                            && got.size() == sz && got.format() == QImage::Format_RGBA8888;
                if (same) {
                    for (int row = 0; row < sz.height(); ++row) {
                        if (std::memcmp(src.constScanLine(row), got.constScanLine(row),
                                        size_t(sz.width()) * 4) != 0) {
                            same = false;
                            break;
                        }
                    }
                }
                check(same, QStringLiteral("⑩ 顺序流写入临时存储后逐字节读回一致（ok=%1, read=%2）")
                                .arg(streamOk ? 1 : 0).arg(readOk ? 1 : 0));
            }
        }
    }
#endif
}

}  // namespace

int main(int argc, char *argv[])
{
    return testsupport::suiteMain(argc, argv, [] {
        testsupport::Check check(QStringLiteral("decodetest"));

        testsupport::TempFixture tmp;
        if (!tmp.isValid()) {
            return testsupport::skip(QStringLiteral("decodetest"),
                                     QStringLiteral("临时目录建不出来"));
        }

        testCapabilityConsistency(check);
        testChainDecode(check, tmp.path());
        testBitDepthNormalized(check, tmp.path());
        testPlaceholderGeometry(check);
        testThreeStates(check, tmp.path());
        testHugeImagePlan(check);
        testScaledDecode(check, tmp.path());
        testStreamDecode(check, tmp.path());
        testTempRowStore(check, tmp.path());

        return check.finish();
    });
}
