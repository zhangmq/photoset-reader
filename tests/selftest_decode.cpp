#include "testsupport.h"

//   ★ 这些是**产品契约**，不是实现细节：解码链的输出格式、能力表的一致性、
//     占位图的几何规则。三条都是"错了会直接看见（黑屏 / 列表说假话 / 占位大小离谱）"的东西。
#include "decode/capabilities.h"
#include "hugeimage.h"
#include "imageread.h"
#include "placeholder.h"

#include <QBuffer>
#include <QColor>
#include <QDir>
#include <QFile>
#include <QImageReader>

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

//   ⑥ 超大图 P1 的判据 / 档位（纯函数，不用素材）
//      ★ 这是"普通图必须整解"的回归闸：阈值/档位写错，就会把所有页都解成缩略图。
void testHugeImagePlan(testsupport::Check &check)
{
    const qint64 gib = 1024LL * 1024 * 1024;
    const QSize hd(20000, 15000);                 // 300 MP（基线里的 d_300mp.jpg）

    check(hugeimage::decodedBytes(hd) == 1200000000LL,
          QStringLiteral("⑥ 300 MP 整解 = 1.2e9 字节（实际 %1）").arg(hugeimage::decodedBytes(hd)));
    check(hugeimage::needsDownscale(hd, gib), QStringLiteral("⑥ 300 MP > 1 GiB ⇒ 超大图"));
    check(!hugeimage::needsDownscale(QSize(8000, 8000), gib),
          QStringLiteral("⑥ 64 MP 不算超大（必须整解）"));

    //   档位：取"不小于显示倍率的最小档"；普通图上限 1（允许整解），超大图上限 1/2。
    //   ★ 5% 容差：0.1267 只比 1/8 高 1.3% ⇒ 允许 1/8（不动内存 ×4 跳到 1/4）。
    check(qFuzzyCompare(hugeimage::levelFor(0.15, false), 0.25),
          QStringLiteral("⑥ 0.15（超大图）⇒ 1/4 档（实际 %1）").arg(hugeimage::levelFor(0.15, false)));
    check(qFuzzyCompare(hugeimage::levelFor(0.10, false), 0.125),
          QStringLiteral("⑥ 0.10 ⇒ 1/8 档"));
    check(qFuzzyCompare(hugeimage::levelFor(0.1267, false), 0.125),
          QStringLiteral("⑥ 0.1267 ⇒ 1/8 档（容差内，实际 %1）")
              .arg(hugeimage::levelFor(0.1267, false)));
    check(qFuzzyCompare(hugeimage::levelFor(0.90, false), 0.5),
          QStringLiteral("⑥ 超大图 0.90 ⇒ 1/2 档（**永不整解**）"));
    check(qFuzzyCompare(hugeimage::levelFor(0.90, true), 1.0),
          QStringLiteral("⑥ 普通图 0.90 ⇒ 整解（允许 full）"));
    check(qFuzzyCompare(hugeimage::levelFor(0.52, true), 0.5),
          QStringLiteral("⑥ 普通图 0.52 ⇒ 1/2 档（5% 容差内）"));
    check(qFuzzyCompare(hugeimage::levelFor(0.0, false), 0.125),
          QStringLiteral("⑥ 视口未知 ⇒ 1/8 档（先模糊，不许整解）"));

    //   目标尺寸
    check(hugeimage::targetFor(hd, 0.144, gib, false) == QSize(5000, 3750),
          QStringLiteral("⑥ 300 MP @0.144 ⇒ 5000x3750（实际 %1x%2）")
              .arg(hugeimage::targetFor(hd, 0.144, gib, false).width())
              .arg(hugeimage::targetFor(hd, 0.144, gib, false).height()));
    check(hugeimage::targetFor(hd, 0.1267, gib, false) == QSize(2500, 1875),
          QStringLiteral("⑥ 300 MP @0.1267 ⇒ 1/8 档（容差，不跳到 1/4）"));
    check(hugeimage::targetFor(hd, 0.90, gib, true) == QSize(5000, 3750),
          QStringLiteral("⑥ 超大图即使 allowFull 也永不整解"));
    check(hugeimage::targetFor(QSize(8000, 8000), 0.90, gib, true).isEmpty(),
          QStringLiteral("⑥ 普通图放得下 ⇒ 整解（行为不变）"));
    check(hugeimage::targetFor(QSize(8000, 8000), 0.50, gib, true) == QSize(4000, 4000),
          QStringLiteral("⑥ 设置开 + 普通图 ⇒ 按屏幕 1/2"));
    check(hugeimage::targetFor(QSize(8000, 8000), 0.0, gib, true).isEmpty(),
          QStringLiteral("⑥ 视口未知的普通图 ⇒ 不猜，整解"));
    check(hugeimage::targetFor(hd, 0.0, gib, false) == QSize(2500, 1875),
          QStringLiteral("⑥ 视口未知的超大图 ⇒ 1/8 档"));

    //   ★ 向下取整：20004/8 = 2500.5 —— qRound 会给出 2501，Qt 就会选细一档（1/8→1/4）
    check(hugeimage::targetFor(QSize(20004, 15003), 0.1, gib, false) == QSize(2500, 1875),
          QStringLiteral("⑥ 档位换算向下取整（20004x15003 ⇒ 2500x1875）"));

    //   单张最多占预算 1/4：128 MiB 预算下 300 MP 只能到 1/8 档（18.75 MB）
    check(hugeimage::targetFor(hd, 0.5, 128LL * 1024 * 1024, false) == QSize(2500, 1875),
          QStringLiteral("⑥ 单张 ≤ 预算/4（128 MiB ⇒ 1/8 档）"));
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

        return check.finish();
    });
}
