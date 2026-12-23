#include "imageread.h"
#include "logging.h"

#include "archivesource.h"
#include "decode/capabilities.h"

#include <QBuffer>
#include <QColorSpace>
#include <QElapsedTimer>
#include <QFile>
#include <QHash>
#include <QFileInfo>
#include <QImageIOHandler>
#include <QImageReader>
#include <QMutex>
#include <QSemaphore>
#include <QThreadPool>
#include <QRunnable>

#include <array>
#include <memory>
#include <QPair>
#include <QVector>

namespace imageread {

namespace {

// ── 压缩包句柄：**每线程一个最近用过的**（连续读同一个压缩包时不必反复开）
//   ★ v5：只缓存**最外层**（盘上的那个）；嵌套层用局部 `ArchiveSource::openBytes`
//     （取出来的字节再当容器打开，逐层向下）。
struct ArchiveSlot {
    QString            path;
    QString            password;     // ★ 缓存键的一部分：不同密码的句柄不能混用
    std::shared_ptr<ArchiveSource> src;
    QHash<QString, int> index;      // 条目名 → 下标（开一次建一次）
};
//   ★ 两个槽：读线程在卷边界经常先读下一卷、再回到当前卷；只留 1 个槽会把
//     另一个卷 close 掉，下一页又得重开并重新列出整个包。这里保留最近两卷。
constexpr int kArchiveSlots = 2;
thread_local std::array<ArchiveSlot, kArchiveSlots> t_archives;
thread_local int t_archiveVictim = 0;
thread_local bool t_lastOpenNeedsPassword = false;

//   ★★ 伪随机 wrapper 的后台预开：下一卷在后台线程 open，读线程到边界直接用
//     已打开的 ArchiveSource（solid RAR 的抽出仍由它内部的按需后台线程做）。
struct PreparedArchive {
    std::shared_ptr<ArchiveSource> src;
    QHash<QString, int> index;
    qint64 fileSize = -1;
    qint64 mtimeMs = -1;
};
QMutex g_preparedMutex;
QHash<QString, PreparedArchive> g_prepared;
QSet<QString> g_warming;
constexpr int kPreparedMax = 2;

struct CachedListing {
    QStringList names;
    QVector<qint64> sizes;
    QVector<int> archiveOrder;
    QString format;
    bool encrypted = false;
    bool solid = false;
    qint64 fileSize = -1;
    qint64 mtimeMs = -1;
};
//   只缓存读路径会反复打开的容器元数据（不含密码）。读线程切卷时直接复用，
//   不必再让 libunrar 把整包头部列一遍。扫描线程不经过这里，故不会被旧表污染。
thread_local QHash<QString, CachedListing> t_listings;

QString listingKey(const QString &path, const QString &password)
{
    return path + QLatin1Char('\n') + password;
}

QPair<qint64, qint64> fileFingerprint(const QString &path)
{
    const QFileInfo fi(path);
    return { fi.size(), fi.lastModified().toMSecsSinceEpoch() };
}

void rememberListing(const QString &path, const QString &password,
                     const ArchiveSource &src)
{
    CachedListing c;
    for (int i = 0; i < src.count(); ++i) {
        c.names << src.nameAt(i);
        c.sizes << src.sizeAt(i);
    }
    c.archiveOrder = src.archiveOrder();
    c.format = src.formatName();
    c.encrypted = src.isEncrypted();
    c.solid = src.isSolid();
    const auto fp = fileFingerprint(path);
    c.fileSize = fp.first;
    c.mtimeMs = fp.second;
    //   简单上限：一个读线程同时记住最近 64 个容器，避免大图库无限涨内存。
    if (t_listings.size() >= 64) t_listings.clear();
    t_listings.insert(listingKey(path, password), c);
}

ArchiveSlot *openCachedArchive(const QString &path, const QString &password = QString(),
                               const QString &archiveCacheDir = QString())
{
    const QString key = listingKey(path, password);
    const auto fp = fileFingerprint(path);
    auto cit = t_listings.find(key);
    ArchiveSlot *slot = nullptr;
    for (ArchiveSlot &s : t_archives) {
        if (s.path == path && s.password == password && s.src && s.src->isOpen()) {
            //   ★★ 已打开的句柄必须**直接复用**：solid RAR 的顺序游标/解码缓存
            //     都挂在这个 ArchiveSource 上；每读一页重开 = 游标和缓存全丢，
            //     会从该卷开头重复解码（用户 2026-12-23 报“解码很慢”的根因）。
            //     只有文件确实换了才重新打开。
            const bool fileSame = (cit == t_listings.end()
                                   || (cit->fileSize == fp.first && cit->mtimeMs == fp.second));
            if (fileSame) return &s;
            slot = &s;
            break;
        }
    }

    //   ★ 后台预开好的下一卷：直接拿来用，读线程不做 open。
    {
        std::shared_ptr<ArchiveSource> preparedSrc;
        QHash<QString, int> preparedIndex;
        {
            QMutexLocker gl(&g_preparedMutex);
            auto pit = g_prepared.find(key);
            if (pit != g_prepared.end()) {
                if (pit->src && pit->src->isOpen()
                    && pit->fileSize == fp.first && pit->mtimeMs == fp.second) {
                    preparedSrc = pit->src;
                    preparedIndex = pit->index;
                } else {
                    g_prepared.erase(pit);
                }
            }
        }
        if (preparedSrc) {
            if (!slot) {
                for (ArchiveSlot &s : t_archives) {
                    if (!s.src || !s.src->isOpen()) {
                        slot = &s;
                        break;
                    }
                }
            }
            if (!slot) {
                t_archiveVictim = (t_archiveVictim + 1) % kArchiveSlots;
                slot = &t_archives[t_archiveVictim];
            }
            if (slot->src && slot->src != preparedSrc)
                slot->src->close();
            slot->path = path;
            slot->password = password;
            slot->src = std::move(preparedSrc);
            slot->index = std::move(preparedIndex);
            t_lastOpenNeedsPassword = false;
            rememberListing(path, password, *slot->src);
            return slot;
        }
    }

    if (!slot) {
        for (ArchiveSlot &s : t_archives) {
            if (!s.src || !s.src->isOpen()) {
                slot = &s;
                break;
            }
        }
    }
    if (!slot) {
        t_archiveVictim = (t_archiveVictim + 1) % kArchiveSlots;
        slot = &t_archives[t_archiveVictim];
    }
    //   有元数据就只恢复可读状态，不再让 libunrar 重新枚举整包头部。
    //   文件大小/mtime 变了 ⇒ 旧表作废，回退普通 open。
    if (cit != t_listings.end()
        && cit->fileSize == fp.first && cit->mtimeMs == fp.second) {
        slot->index.clear();
        slot->path.clear();
        slot->password.clear();
        if (slot->src) slot->src->close();
        slot->src = std::make_shared<ArchiveSource>();
        if (slot->src->adoptListing(path, password, cit->names, cit->sizes,
                                    cit->archiveOrder, cit->format, cit->encrypted,
                                    cit->solid)) {
            slot->path = path;
            slot->password = password;
            for (int i = 0; i < slot->src->count(); ++i)
                slot->index.insert(slot->src->nameAt(i), i);
            slot->src->enableDecodedCache(archiveCacheDir, true);
            t_lastOpenNeedsPassword = false;
            return slot;
        }
        t_listings.erase(cit);
    } else if (cit != t_listings.end()) {
        t_listings.erase(cit);
    }

    if (slot->src) slot->src->close();
    slot->src = std::make_shared<ArchiveSource>();
    slot->index.clear();
    slot->path.clear();
    slot->password.clear();
    t_lastOpenNeedsPassword = false;
    // ★ 必须列出**全部**条目：解码一条嵌套条目时要逐层下钻（只列图片会看不到内层容器）
    if (!slot->src->open(path, password, ArchiveSource::Entries::All)) {
        t_lastOpenNeedsPassword = slot->src->needsPassword();
        return nullptr;
    }
    slot->path = path;
    slot->password = password;
    for (int i = 0; i < slot->src->count(); ++i)
        slot->index.insert(slot->src->nameAt(i), i);
    slot->src->enableDecodedCache(archiveCacheDir, true);
    rememberListing(path, password, *slot->src);
    return slot;
}

class PrewarmTask : public QRunnable
{
public:
    explicit PrewarmTask(std::function<void()> fn) : m_fn(std::move(fn)) {}
    void run() override { m_fn(); }

private:
    std::function<void()> m_fn;
};

void prewarmArchiveImpl(const Location &loc)
{
    //   目前只预开“盘上容器的一级成员”；内层包仍走原有单槽物化路径。
    if (loc.members.size() != 1 || !ArchiveSource::isArchive(loc.diskPath))
        return;
    const QString path = loc.diskPath;
    const QString password = loc.passwords.value(0);
    const QString key = listingKey(path, password);
    const auto fp = fileFingerprint(path);
    {
        QMutexLocker gl(&g_preparedMutex);
        auto pit = g_prepared.find(key);
        if (pit != g_prepared.end()) {
            if (pit->src && pit->src->isOpen()
                && pit->fileSize == fp.first && pit->mtimeMs == fp.second)
                return;
            g_prepared.erase(pit);
        }
        if (g_warming.contains(key)) return;
        g_warming.insert(key);
    }

    const QString cacheDir = loc.archiveCacheDir;
    QThreadPool::globalInstance()->start(new PrewarmTask(
        [key, path, password, cacheDir, fp] {
            auto src = std::make_shared<ArchiveSource>();
            const bool opened = src->open(path, password, ArchiveSource::Entries::All);
            if (opened && !src->needsPassword()) {
                src->enableDecodedCache(cacheDir, true);
                QHash<QString, int> index;
                for (int i = 0; i < src->count(); ++i)
                    index.insert(src->nameAt(i), i);
                QMutexLocker gl(&g_preparedMutex);
                auto pit = g_prepared.find(key);
                if (pit != g_prepared.end()) g_prepared.erase(pit);
                while (g_prepared.size() >= kPreparedMax) {
                    auto ev = g_prepared.begin();
                    g_prepared.erase(ev);
                }
                g_prepared.insert(key, PreparedArchive{src, index, fp.first, fp.second});
            }
            QMutexLocker gl(&g_preparedMutex);
            g_warming.remove(key);
        }));
}

int indexOfName(ArchiveSource *a, const QString &name)
{
    for (int i = 0; i < a->count(); ++i)
        if (a->nameAt(i) == name) return i;
    return -1;
}

// ── ★★ v7：**内层包的单槽物化**（用户 2026-10-14 定案）────────────────────
//   物化产物的生命周期 = 该容器在序列里的**区间**（深度优先线性序 ⇒ 一个容器的子项
//   是连续一段）：
//     · 进入区间**物化一次**，区间内反复复用（翻页 / 缩略图 / 预取都走这里）；
//     · **离开区间就释放**（换容器时先 close 旧的 ⇒ 内存丢弃 / RAR 临时文件删除）；
//     · 同一时刻**只有一个内层包被物化**（进程级单槽）；
//     · **不做**确定性命名 / 存在性检查 / LRU / 跨会话保留 —— 一律不做。
//
//   锁：`ArchiveSource::dataAt` 本来就串行（对象内 mutex），所以这里用一把进程级
//   mutex 把"换容器 + 取字节"整体串起来 —— 不新增状态，也不会两个内层包并存。
struct InnerSlot {
    QString       diskPath;      // 最外层盘上容器
    QStringList   chain;         // 到这个内层包**自身**的成员链（空 = 还没物化）
    QStringList   passwords;     // ★ 每层密码（与 chain 同口径；变化即视为换容器）
    ArchiveSource src;           // 物化出来的内层包（RAR 时它自己拥有临时文件）
};
QMutex    g_innerMutex;
InnerSlot g_inner;

// ★★ **沿链读字节的唯一实现**（链式解析）：
//   `diskPath` = 最外层盘上容器；`containerChain` = 到那个内层包自身的成员链
//   （空 = 目标就在盘上容器里）；`leaf` = 目标成员名。
//   `innerArchiveLimitBytes` = 「内层压缩包上限」（字节）—— **解压前**从归档条目元数据判定；
//     ★ 设计 14 §9.3：**参数传入**（随 `Location` 带），不读设置。
//   空 = 读不到（容器打不开 / 成员不存在 / 超过内层包上限）。
//   带密码的实现（见下方定义）；四参版本是它的简写（无密码）
//   `foundEntry`（2026-11-28）：目标条目**在容器里存在**（哪怕它 0 字节 —— 例如 tar 里的
//     symlink 成员）。调用方用它区分"缺图"与"条目在但没有字节"：后者要画占位、不许跳过。
QByteArray readBytesAt(const QString &diskPath, const QStringList &containerChain,
                       const QString &leaf, qint64 innerArchiveLimitBytes,
                       const QStringList &passwords, int *failedLevel = nullptr,
                       bool *foundEntry = nullptr,
                       const QString &archiveCacheDir = QString());

QByteArray readBytesAt(const QString &diskPath, const QStringList &containerChain,
                       const QString &leaf, qint64 innerArchiveLimitBytes)
{
    return readBytesAt(diskPath, containerChain, leaf, innerArchiveLimitBytes, QStringList());
}

QByteArray readBytesAt(const QString &diskPath, const QStringList &containerChain,
                       const QString &leaf, qint64 innerArchiveLimitBytes,
                       const QStringList &passwords, int *failedLevel, bool *foundEntry,
                       const QString &archiveCacheDir)
{
    if (failedLevel) *failedLevel = -1;
    if (foundEntry) *foundEntry = false;
    //   用户 2026-12-23 定案：内层包只支持一层（顶层包直接包含的那一层）。
    if (containerChain.size() > 1) return {};
    const qint64 limit = innerArchiveLimitBytes;
    //   `passwords` 与**层**对齐：`[0]` = 最外层（diskPath），`[i]` = 第 i 层嵌套容器。
    const auto pwAt = [&passwords](int level) {
        return (level >= 0 && level < passwords.size()) ? passwords.at(level) : QString();
    };
    // ① 目标就在**盘上那个容器**里（没有内层包要物化）—— **不需要全局锁**：
    //   句柄缓存是 thread_local，每个解码线程各自一份 ⇒ 批量并行解码才能真正并行
    //   （用户 2026-11-04 实测：包内 13 张缩略图串行要 1–2s）
    if (containerChain.isEmpty()) {
        ArchiveSlot *slot = openCachedArchive(diskPath, pwAt(0), archiveCacheDir);
        if (!slot) {
            if (failedLevel && t_lastOpenNeedsPassword) *failedLevel = 0;
            return {};
        }
        ArchiveSource *outer = slot->src.get();
        if (failedLevel && outer->needsPassword()) *failedLevel = 0;
        const int idx = slot->index.value(leaf, -1);
        if (idx < 0) return {};
        if (foundEntry) *foundEntry = true;      // ★ 条目在（0 字节 / symlink 也算在）
        const QByteArray bytes = outer->dataAt(idx);
        //   ★ 打开成功但**读条目失败且是密码原因**（密码错 / 没给）⇒ 带出层号
        if (bytes.isEmpty() && failedLevel && outer->needsPassword()) *failedLevel = 0;
        return bytes;
    }

    // ② 区间内 ⇒ 复用已物化的内层包（**共享单槽**，从这里开始才需要全局锁）
    QMutexLocker lk(&g_innerMutex);
    // ② 区间内 ⇒ 复用已物化的内层包（翻页 / 缩略图 / 预取反复读都靠这条）
    if (g_inner.src.isOpen() && g_inner.diskPath == diskPath && g_inner.chain == containerChain
        && g_inner.passwords == passwords) {
        const int idx = indexOfName(&g_inner.src, leaf);
        if (idx < 0) return {};
        if (foundEntry) *foundEntry = true;
        const QByteArray bytes = g_inner.src.dataAt(idx);
        //   ★ 条目加密（中央目录明文、数据加密）：打开成功、**读条目时才失败** ⇒ 这里也要带出
        //     层号，否则上层只看到"空字节"，弹框 / 重取都没有入口（实测：zip 里套加密 zip）
        if (bytes.isEmpty() && failedLevel && g_inner.src.needsPassword())
            *failedLevel = int(containerChain.size());
        return bytes;
    }

    // ③ 换容器 ⇒ **离开区间就释放**（旧的内存 / 临时文件在这里丢掉）
    g_inner.src.close();
    g_inner.chain.clear();
    g_inner.diskPath.clear();

    // ④ 取出**直接内层包**的字节（只允许一层；更深的链在上面已拒绝）。
    ArchiveSlot *slot = openCachedArchive(diskPath, pwAt(0), archiveCacheDir);
    if (!slot) {
        //   ★ 打不开且是密码原因 ⇒ 带出层号（0 = 最外层盘上容器）
        if (failedLevel && t_lastOpenNeedsPassword) *failedLevel = 0;
        return {};
    }
    ArchiveSource *outer = slot->src.get();
    QByteArray cur;
    {
        const int idx = slot->index.value(containerChain.first(), -1);
        if (idx < 0) return {};
        if (outer->sizeAt(idx) > limit) {
            qCWarning(lcDecode).noquote()
                << QStringLiteral("[decode] inner archive over limit, not expanded: %1 (%2 MB > %3 MB)")
                       .arg(containerChain.first())
                       .arg(outer->sizeAt(idx) / 1048576.0, 0, 'f', 1)
                       .arg(limit / 1048576);
            return {};
        }
        cur = outer->dataAt(idx);
        //   最外层那个包装着内层包，读它也可能因为"条目加密"失败 ⇒ 层号 0
        if (cur.isEmpty() && failedLevel && outer->needsPassword()) *failedLevel = 0;
    }
    if (cur.isEmpty()) return {};

    // ⑤ 物化：**同一个 openBytes**（RAR 由 ArchiveSource 自己在内部落临时文件）
    if (!g_inner.src.openBytes(cur, containerChain.last(),
                               pwAt(containerChain.size()),
                               ArchiveSource::Entries::ImagesOnly, {}, archiveCacheDir)) {
        //   物化失败也可能是密码原因（最内层容器）
        if (failedLevel && g_inner.src.needsPassword())
            *failedLevel = containerChain.size();
        return {};
    }
    g_inner.diskPath = diskPath;
    g_inner.chain = containerChain;
    g_inner.passwords = passwords;
    g_inner.src.enableDecodedCache(archiveCacheDir, false);
    const int idx = indexOfName(&g_inner.src, leaf);
    if (idx < 0) return {};
    if (foundEntry) *foundEntry = true;
    const QByteArray leafBytes = g_inner.src.dataAt(idx);
    //   ★ 同上：最内层容器"打开成功、读条目失败且是密码原因" ⇒ 带出层号
    if (leafBytes.isEmpty() && failedLevel && g_inner.src.needsPassword())
        *failedLevel = int(containerChain.size());
    return leafBytes;
}

// ── 正确显示色彩（**唯一一处**）：非 sRGB 的输入按它自己的 ICC 转到 sRGB ─────────
//   ★ 用户 2026-10-20 校正口径：**"不做色彩处理"指的是编辑/调色**（白平衡、饱和度、HDR 调色
//     这些不在本项目），**不是"色彩可以不正确显示"**。文件声明了什么色域，就按它如实呈现。
//   · 只在解码这一处做一次 ⇒ 缓存里存的就是 sRGB，GPU 与 CPU 两条渲染路径看到的是同一批像素；
//   · 没有任何"处理"：不调白平衡、不调饱和、不做风格化；
//   · Qt 因 ICC 头非法而丢弃 profile 的情况（日志 `qt.gui.icc: Invalid ICC illuminant`）
//     无从转换 —— 此时按 sRGB 处理（也就是 Qt 的默认假设）。
QImage toSrgb(const QImage &in)
{
    if (in.isNull()) return in;
    const QColorSpace cs = in.colorSpace();
    if (!cs.isValid() || cs == QColorSpace::SRgb) return in;
    const QImage out = in.convertedToColorSpace(QColorSpace::SRgb);
    return out.isNull() ? in : out;      // 转换失败（Qt 不支持的 profile）⇒ 保持原样
}

//   统一成 **8-bit 显示格式**（2026-11-06 实测，必须有）：我们的渲染 / 缩放链路
//   （GPU shader、cpuscaler、预览条）只认 8-bit，而 **RAW 类解码器给 16-bit**：
//   Linux 上 `kimg_raw`（kimageformats → libraw）解 ARW 得到 `Format_RGBX64`
//   （5496×3672，depth=64，161 MB/张）⇒ 直接上屏是**全黑**，而且把 GUI 线程拖住
//   （实测：窗口出来了、每秒体检日志停在第一行、截图全黑）。
//   ★ 这是"解码"而不是"处理"：不改变任何像素取值，只把精度降到链路能承载的宽度。
//     色彩转换仍在前面（`toSrgb`）用 16-bit 精度做完，再降位深，质量最好。
QImage toDisplayable(const QImage &in)
{
    if (in.isNull()) return in;
    switch (in.format()) {
    case QImage::Format_RGB32:
    case QImage::Format_ARGB32:
    case QImage::Format_ARGB32_Premultiplied:
        return in;                              // 已经是链路认的格式，零拷贝
    default:
        break;
    }
    QImage out = in.convertToFormat(QImage::Format_ARGB32);
    return out.isNull() ? in : out;
}

//   ★ 交给 Qt 之前先**认魔数**（2026-11-04，防段错误）：
//     从压缩包里读出的字节若非已知图片格式（并发读 / 损坏导致的垃圾），
//     `QImageReader` 会逐个插件试，Qt 的 RAW 插件（libraw）在非法输入上**段错误**
//     （用户那份 core 的出错地址就在 kimg_raw.so）。认不出来 ⇒ 当作不可读。
bool looksLikeImage(const QByteArray &b)
{
    if (b.size() < 18) return false;
    const auto *p = reinterpret_cast<const uchar *>(b.constData());
    const auto at = [p](int i) { return int(p[i]); };
    if (at(0) == 0xFF && at(1) == 0xD8 && at(2) == 0xFF) return true;                 // JPEG
    if (at(0) == 0x89 && at(1) == 0x50 && at(2) == 0x4E && at(3) == 0x47) return true; // PNG
    if (b.startsWith("GIF87a") || b.startsWith("GIF89a")) return true;
    if (at(0) == 'B' && at(1) == 'M') return true;                                     // BMP
    if ((at(0) == 'I' && at(1) == 'I' && at(2) == 0x2A && at(3) == 0) ||
        (at(0) == 'M' && at(1) == 'M' && at(2) == 0 && at(3) == 0x2A)) return true;    // TIFF 家族（含多数 RAW）
    if (b.startsWith("RIFF") && b.mid(8, 4) == "WEBP") return true;
    if (b.mid(4, 4) == "jP  " || b.mid(4, 4) == "jxl ") return true;                   // JP2 / JXL
    if (at(0) == 0xFF && at(1) == 0x0A) return true;                                   // JXL codestream
    if (at(0) == 0x76 && at(1) == 0x2F && at(2) == 0x31 && at(3) == 0x01) return true;  // EXR
    if (b.startsWith("8BPS")) return true;                                             // PSD
    if (b.startsWith("qoif")) return true;                                             // QOI
    if (b.startsWith("DDS ")) return true;
    if (at(0) == 0 && at(1) == 0 && at(2) == 1 && at(3) == 0) return true;              // ICO
    if (b.startsWith("icns")) return true;
    if (b.mid(4, 4) == "ftyp") return true;                                            // HEIF/AVIF/CR3
    if (b.startsWith("FUJIFILM")) return true;                                         // RAF
    if (at(0) == 'P' && at(1) >= '1' && at(1) <= '6') return true;                      // PNM
    if (b.startsWith("/* XPM */") || b.startsWith("<?xml") || b.startsWith("<svg")) return true;
    const int tgaType = at(2);      // TGA 无魔数：头部字段保守判断
    if ((tgaType == 1 || tgaType == 2 || tgaType == 3 || tgaType == 9 || tgaType == 10 || tgaType == 11)
        && (at(16) == 8 || at(16) == 15 || at(16) == 16 || at(16) == 24 || at(16) == 32))
        return true;
    return false;
}

//   读字节（**不做解码**）：`load()` 与条漫的单读线程共用这一份。
//   `diskBytes` = 磁盘文件也读进内存（条漫的读线程要真正串行读盘；页模式仍按路径解码）。
struct Prepared {
    decode::Source source;
    QString path;                 // 磁盘路径（0 字节 / 读失败时让解码器自己按路径试）
    bool hasBytes = false;
    bool ok = false;              // 与旧 `EntryReader::m_ok` 同一口径
    int passwordLevel = -1;
};

static Prepared prepareSource(const Location &loc, bool diskBytes)
{
    Prepared p;
    if (loc.members.isEmpty()) {
        //   ★★ 2026-11-28（用户定）：**文件在，就算"有字节"** —— 包括 0 字节 / 读不出内容的文件。
        //     判据从"size > 0"改成"路径存在且是普通文件"：前者把 0 字节文件当**缺图**，
        //     于是在查看屏被跳过、时间轴上留空白 —— 真机上就是"两张 svg 看不了，上一个/下一个
        //     直接跳过"。用户口径：**物理存在的图不跳过、画占位；只有缺图（路径没了）才跳过**。
        //     （0 字节自然解不出 ⇒ provider 链全失败 ⇒ `Placeholder` ⇒ `placeholder::draw`。）
        const QFileInfo fi(loc.diskPath);
        p.hasBytes = fi.isFile();
        p.path = loc.diskPath;
        if (p.hasBytes && diskBytes) {
            QFile f(loc.diskPath);
            if (f.open(QIODevice::ReadOnly))
                p.source.bytes = f.readAll();
        }
        if (p.source.bytes.isEmpty()) {
            p.source.isDisk = true;
            p.source.path = loc.diskPath;
        }
        p.ok = p.hasBytes;
        return p;
    }
    // ★ v7：沿链取字节 = `readBytesAt`（**内层包单槽物化**：区间内复用、离开即释放）
    bool foundEntry = false;
    p.source.bytes = readBytesAt(loc.diskPath, loc.members.mid(0, loc.members.size() - 1),
                                 loc.members.last(), loc.innerArchiveMaxMb * 1024 * 1024,
                                 loc.passwords, &p.passwordLevel, &foundEntry,
                                 loc.archiveCacheDir);
    if (p.source.bytes.isEmpty()) {
        //   ★★ 2026-11-28：**条目在容器里存在**（0 字节 / tar 里的 symlink 成员）
        //     也算"有字节" ⇒ 画占位，不跳屏。真机案例：breezy tar.gz 里
        //     `gnome/src/textures/*.png` 是 symlink（条目大小 0），原先 bytes 空 ⇒
        //     当缺图 ⇒ 上一张/下一张直接跳过，时间轴也空白。
        p.hasBytes = foundEntry;
        return p;
    }
    p.hasBytes = true;                // 字节拿到了（下面"认不出格式"也算有字节）
    if (!looksLikeImage(p.source.bytes)) {   // 不是已知图片格式 ⇒ 不交给解码器（防插件崩）
        qCDebug(lcDecode).noquote()
            << QStringLiteral("[decode] unrecognised member bytes, skipped: %1")
                   .arg(loc.members.last());
        p.source.bytes.clear();
        return p;
    }
    p.ok = true;
    return p;
}

class EntryReader
{
public:
    int passwordLevel = -1;          // ★ 读失败的原因是"要密码"时的层号（-1 = 不是）
    //   ★ 这一条**有没有字节可读**（2026-11-05，见 `Loaded`）：有字节却解不出图
    //     ≠ 没有这一条。查看屏前者画占位图、后者才当"缺"跳过去。
    bool hasBytes = false;

    explicit EntryReader(const Location &loc) : m_page(loc.page)
    {
        const Prepared p = prepareSource(loc, false);
        m_source = p.source;
        hasBytes = p.hasBytes;
        passwordLevel = p.passwordLevel;
        m_ok = p.ok;
    }

    bool ok() const { return m_ok; }

    //   ★★ 全部走 `decode::Capabilities`（**按 rank 链式回退**），不再只认 `QImageReader`。
    //     2026-11-06 的教训：能力表把 `arw` 列出来（WIC 广告），但解码还走 QImageReader
    //     ⇒ 列了 173 个条目、每一张都只能画占位。**"能列"和"能解"必须是同一条链**。
    QSize size()
    {
        return m_ok ? decode::Capabilities::instance().querySize(m_source, m_page) : QSize();
    }
    QImage read()
    {
        if (!m_ok) return {};
        return toDisplayable(toSrgb(decode::Capabilities::instance().decode(m_source, m_page).image));
    }
    //   缩略图：**按目标尺寸出图**（provider 可优化，默认是解码后我们自己的缩放）
    QImage readScaled(const QSize &target)
    {
        if (!m_ok || !target.isValid()) return {};
        return toDisplayable(toSrgb(decode::Capabilities::instance().thumbnail(m_source, target, m_page)));
    }

private:
    decode::Source m_source;
    int            m_page = 0;
    bool           m_ok = false;
};

}  // namespace

QByteArray readLocation(const Location &loc, int *passwordLevel)
{
    if (loc.members.isEmpty()) return {};
    return readBytesAt(loc.diskPath, loc.members.mid(0, loc.members.size() - 1),
                       loc.members.last(), loc.innerArchiveMaxMb * 1024 * 1024, loc.passwords,
                       passwordLevel, nullptr, loc.archiveCacheDir);
}

Probe probe(const Location &loc)
{
    Probe out;
    QByteArray all;
    if (loc.members.isEmpty()) {
        QFileInfo fi(loc.diskPath);
        out.bytes = fi.size();
    } else {
        all = readLocation(loc);
        out.bytes = all.isEmpty() ? -1 : all.size();
        out.memberBytes = all;          // 成员本来整份在内存：交给 EXIF 用（不截断）
    }

    QImageReader reader;
    QBuffer buf;
    if (loc.members.isEmpty()) {
        reader.setFileName(loc.diskPath);
    } else if (!all.isEmpty()) {
        buf.setData(all);
        if (!buf.open(QIODevice::ReadOnly)) return out;
        reader.setDevice(&buf);
    } else {
        return out;
    }
    if (loc.page > 0) reader.jumpToImage(loc.page);
    out.format = QString::fromLatin1(reader.format());
    const QSize raw = reader.size();
    const int pages = reader.imageCount();
    out.pages = pages > 1 ? pages : 1;
    // 显示尺寸 = 按 EXIF 方向旋转后的尺寸（用户看到的那一版）
    const auto t = reader.transformation();
    const bool swap = bool(t & QImageIOHandler::TransformationRotate90);
    out.rotated = t != QImageIOHandler::TransformationNone;
    out.size = swap ? QSize(raw.height(), raw.width()) : raw;
    return out;
}

// ★ 三种"读不到"分开报（见 imageread.h 的 `Loaded`）：密码 / 没有字节 / 有字节但解不出。
Loaded load(const Location &loc)
{
    Loaded out;
    QElapsedTimer clock;
    clock.start();
    EntryReader r(loc);              // ← 这一段 = 沿链取字节（容器是串行的，可能排队）
    out.readMs = clock.elapsed();
    clock.restart();
    out.image = r.read();            // ← 这一段 = 真正解码（各线程并行）
    out.decodeMs = clock.elapsed();
    out.hasBytes = r.hasBytes;
    //   图拿到了 ⇒ 没有失败原因（层号只对"失败"有意义；密码错时读字节那一步就会失败）
    out.passwordLevel = out.image.isNull() ? r.passwordLevel : -1;
    return out;
}

QSize imageSize(const Location &loc)
{
    return imageSize(loc, nullptr);
}

// ── 读 / 解分离（2026-12-11，条漫的单读线程用）──────────────────────────────
Raw readRaw(const Location &loc)
{
    Raw out;
    QElapsedTimer clock;
    clock.start();
    const Prepared p = prepareSource(loc, true);
    out.bytes = p.source.bytes;
    out.path = p.path;
    out.hasBytes = p.hasBytes;
    out.ok = p.ok;
    out.passwordLevel = p.passwordLevel;
    out.readMs = clock.elapsed();
    return out;
}

Loaded decodeRaw(const Raw &raw, int page, const QSize &target)
{
    Loaded out;
    out.hasBytes = raw.hasBytes;
    QElapsedTimer clock;
    clock.start();
    if (!raw.ok) {
        out.passwordLevel = raw.passwordLevel;
        return out;
    }
    decode::Source src;
    if (!raw.bytes.isEmpty()) {
        src.bytes = raw.bytes;            // 读线程已把字节读进内存 ⇒ 这里只解
    } else {
        src.isDisk = true;                // 0 字节 / 读失败：仍让解码器按路径试一次
        src.path = raw.path;
    }
    out.image = toDisplayable(
        toSrgb(decode::Capabilities::instance().decode(src, page, target).image));
    out.decodeMs = clock.elapsed();
    out.passwordLevel = out.image.isNull() ? raw.passwordLevel : -1;
    return out;
}

QImage imageScaled(const Location &loc, const QSize &target)
{
    EntryReader r(loc);
    return r.readScaled(target);
}

QImage imageScaled(const Location &loc, const QSize &target, bool *hasBytes)
{
    EntryReader r(loc);
    const QImage img = r.readScaled(target);
    if (hasBytes) *hasBytes = r.hasBytes;
    return img;
}

QSize imageSize(const Location &loc, int *passwordLevel)
{
    if (passwordLevel) *passwordLevel = -1;
    EntryReader r(loc);
    const QSize sz = r.size();
    if (!sz.isValid() && passwordLevel) *passwordLevel = r.passwordLevel;   // 读失败：层号
    return sz;
}

int pageCount(const QString &path)
{
    QImageReader r(path);
    const int n = r.imageCount();
    return n > 1 ? n : 1;
}

void releaseInnerSlot()
{
    QMutexLocker lk(&g_innerMutex);
    g_inner.src.close();
    g_inner.chain.clear();
    g_inner.diskPath.clear();
}

void prewarmArchive(const Location &loc)
{
    prewarmArchiveImpl(loc);
}

}  // namespace imageread
