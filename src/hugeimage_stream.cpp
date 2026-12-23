#include "hugeimage_stream.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStandardPaths>
#include <QStorageInfo>

#include <atomic>
#include <cstring>

#ifdef Q_OS_UNIX
#include <unistd.h>
#endif

namespace hugeimage {
namespace {

//   预留余量（不是画质阈值）：避免把文件系统写到只剩几 MB，导致后续翻页/日志写失败。
constexpr qint64 kReserveBytes = 64LL * 1024 * 1024;
std::atomic<quint64> g_nextStoreId{ 1 };

QString storeDir()
{
    QString base = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    if (base.isEmpty())
        base = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    if (base.isEmpty())
        base = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
    return base + QStringLiteral("/huge-image");
}

}  // namespace

std::unique_ptr<TempRowStore> TempRowStore::create(const QSize &size, QString *why,
                                                   const QString &dirOverride)
{
    if (!size.isValid() || size.isEmpty()) {
        if (why) *why = QStringLiteral("invalid image size");
        return nullptr;
    }
    const qint64 total = qint64(size.width()) * qint64(size.height()) * 4;
    if (total <= 0 || total > (qint64(1) << 50)) {
        if (why) *why = QStringLiteral("image too large for temporary store");
        return nullptr;
    }
    const QString dirPath = dirOverride.isEmpty() ? storeDir() : dirOverride;
    QDir dir(dirPath);
    const bool existed = dir.exists();
    if (!existed && !QDir().mkpath(dirPath)) {
        if (why) *why = QStringLiteral("cannot create temporary directory");
        return nullptr;
    }
    if (!existed) {
        QFile::setPermissions(dirPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                           | QFileDevice::ExeOwner);
    }
    const QStorageInfo storage(dirPath);
    if (!storage.isValid() || !storage.isReady()) {
        if (why) *why = QStringLiteral("temporary storage is not ready");
        return nullptr;
    }
    if (storage.bytesAvailable() < total + kReserveBytes) {
        if (why) {
            *why = QStringLiteral("not enough disk space (need %1 MB, available %2 MB)")
                       .arg((total + kReserveBytes) / (1024 * 1024))
                       .arg(storage.bytesAvailable() / (1024 * 1024));
        }
        return nullptr;
    }
    auto store = std::unique_ptr<TempRowStore>(new TempRowStore);
    store->m_size = size;
    store->m_id = g_nextStoreId.fetch_add(1, std::memory_order_relaxed);
    store->m_totalBytes = total;
    store->m_file.setFileTemplate(dirPath + QStringLiteral("/huge-XXXXXX"));
    store->m_file.setAutoRemove(true);
    if (!store->m_file.open()) {
        if (why) *why = QStringLiteral("cannot create temporary file");
        return nullptr;
    }
    store->m_file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
#ifdef Q_OS_UNIX
    //   打开后立刻 unlink（进程内匿名）：崩溃/退出也不会留下大文件。
    ::unlink(QFile::encodeName(store->m_file.fileName()).constData());
#endif
    return store;
}

TempRowStore::~TempRowStore()
{
    QMutexLocker lk(&m_mutex);
    if (m_file.isOpen()) m_file.close();
}

int TempRowStore::writtenRows() const
{
    QMutexLocker lk(&m_mutex);
    return m_writtenRows;
}

bool TempRowStore::complete() const
{
    QMutexLocker lk(&m_mutex);
    return m_writtenRows >= m_size.height();
}

bool TempRowStore::appendRows(int y, const QImage &rgba, QString *why)
{
    if (rgba.format() != QImage::Format_RGBA8888 || rgba.width() != m_size.width()) {
        if (why) *why = QStringLiteral("band must be full-width RGBA8888");
        return false;
    }
    QMutexLocker lk(&m_mutex);
    if (m_failed) {
        if (why) *why = QStringLiteral("temporary store failed earlier");
        return false;
    }
    if (y != m_writtenRows || y < 0 || y + rgba.height() > m_size.height()) {
        if (why) *why = QStringLiteral("rows are not sequential or out of range");
        return false;
    }
    if (!m_file.seek(qint64(y) * m_size.width() * 4)) {
        m_failed = true;
        if (why) *why = QStringLiteral("temporary file seek failed");
        return false;
    }
    const int rowBytes = m_size.width() * 4;
    for (int r = 0; r < rgba.height(); ++r) {
        const char *src = reinterpret_cast<const char *>(rgba.constScanLine(r));
        if (m_file.write(src, rowBytes) != rowBytes) {
            m_failed = true;
            if (why) *why = QStringLiteral("temporary file write failed");
            return false;
        }
    }
    if (!m_file.flush()) {
        m_failed = true;
        if (why) *why = QStringLiteral("temporary file flush failed");
        return false;
    }
    m_writtenRows += rgba.height();
    return true;
}

bool TempRowStore::readRect(const QRect &src, QImage *out, QString *why) const
{
    if (!out) return false;
    if (!src.isValid() || src.isEmpty() || src.x() < 0 || src.y() < 0
        || src.right() >= m_size.width() || src.bottom() >= m_size.height()) {
        if (why) *why = QStringLiteral("source rect outside image");
        return false;
    }
    QMutexLocker lk(&m_mutex);
    if (src.bottom() >= m_writtenRows) {
        if (why) *why = QStringLiteral("requested rows are not decoded yet");
        return false;
    }
    if (m_failed) {
        if (why) *why = QStringLiteral("temporary store failed earlier");
        return false;
    }
    QImage tmp(src.size(), QImage::Format_RGBA8888);
    const int bytes = src.width() * 4;
    for (int r = 0; r < src.height(); ++r) {
        const qint64 off = (qint64(src.y() + r) * m_size.width() + src.x()) * 4;
        if (!m_file.seek(off)) {
            if (why) *why = QStringLiteral("temporary file seek failed");
            return false;
        }
        if (m_file.read(reinterpret_cast<char *>(tmp.scanLine(r)), bytes) != bytes) {
            if (why) *why = QStringLiteral("temporary file read failed");
            return false;
        }
    }
    *out = std::move(tmp);
    return true;
}

}  // namespace hugeimage
