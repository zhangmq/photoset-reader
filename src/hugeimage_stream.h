#pragma once

#include <QImage>
#include <QMutex>
#include <QRect>
#include <QSize>
#include <QString>
#include <QTemporaryFile>

#include <memory>

// ══ 超大图 P2：顺序整图流的临时行存储（2026-12-17）══════════════════════════
//   后台 provider 按行带顺序解码（Provider::decodeStream），这里只做：
//     · 把全宽 RGBA8888 行带顺序写入一个**用户私有、0600、进程内匿名**的临时文件；
//     · 提供按源矩形读取已完成行的随机访问（渲染侧 tile 取源用）；
//     · 生命周期归调用方（通常由 ViewerModel/渲染源持有）；析构自动删除；
//     · 不持久化、不共享、不做缓存策略（缓存由上层 tile 池决定）。
//
//   ★ 为什么不收整张 RGBA：写入端只拿 64 行左右的 band，内存上界与图大小无关。
//   ★ 文件布局是行连续（row-major）；读一个源矩形时逐行 seek/read 对应列。
//     这不是"区域解码"——provider 仍必须从头顺序产出行；随机访问只由本文件提供。
namespace hugeimage {

class TempRowStore
{
public:
    //   totalBytes = width × height × 4；启动前会检查目标文件系统剩余空间
    //   （要求 totalBytes + kReserveBytes 可用）。失败返回 nullptr 并写 why。
    //   `dirOverride` 只给测试/调用方显式指定目录；空 = 用户 CacheLocation/huge-image。
    static std::unique_ptr<TempRowStore> create(const QSize &size, QString *why,
                                                const QString &dirOverride = QString());

    ~TempRowStore();
    TempRowStore(const TempRowStore &) = delete;
    TempRowStore &operator=(const TempRowStore &) = delete;

    QSize size() const { return m_size; }
    quint64 id() const { return m_id; }
    qint64 totalBytes() const { return m_totalBytes; }
    int writtenRows() const;
    bool complete() const;

    //   `y` 必须紧接上次写入（严格顺序）；band 必须是全宽 RGBA8888。
    bool appendRows(int y, const QImage &rgba, QString *why = nullptr);

    //   读取源矩形（必须在已写入行范围内）。失败不写 out。
    bool readRect(const QRect &src, QImage *out, QString *why = nullptr) const;

private:
    TempRowStore() = default;
    QSize m_size;
    quint64 m_id = 0;
    qint64 m_totalBytes = 0;
    mutable QTemporaryFile m_file;
    mutable QMutex m_mutex;
    int m_writtenRows = 0;
    bool m_failed = false;
};

}  // namespace hugeimage
