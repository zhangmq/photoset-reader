#include "provider_qt.h"

#include <QBuffer>
#include <QImageIOHandler>
#include <QImageReader>

namespace decode {
namespace {

class QtProvider final : public Provider
{
public:
    QString name() const override { return QStringLiteral("qt"); }
    int     rank() const override { return 10; }

    //   ★ 唯一的信息来源：Qt 自己报的插件列表（运行时）。
    //     注意 `QImageReader` 认的是**内容**不是后缀，所以这张表只用于"收录"，
    //     同名不同内容（`.jpg` 里其实是 PNG）照样能解。
    void probe() override
    {
        m_suffixes.clear();
        const QList<QByteArray> fmts = QImageReader::supportedImageFormats();
        for (const QByteArray &f : fmts) m_suffixes << QString::fromLatin1(f).toLower();
        m_suffixes.removeDuplicates();
        m_suffixes.sort();
    }

    bool        available() const override { return true; }
    QStringList advertisedSuffixes() const override { return m_suffixes; }

    QImage decode(const Source &src, int page, QString *why) override
    {
        QImageReader r;
        QBuffer buf;
        if (!open(src, r, buf, why)) return {};
        //   方向：仍由 `QImageReader` 按 EXIF 自己转（与阶段 A 之前逐位一致）。
        //   ★ 等 WIC / gdk 接入（阶段 B）时再统一成"provider 只报方向、外层施加"：
        //     那两种 API 没有 autoTransform 的等价物，届时一起改，避免现在先改一半。
        r.setAutoTransform(true);
        if (page > 0) r.jumpToImage(page);
        const QImage img = r.read();
        if (img.isNull() && why) *why = r.errorString();
        return img;
    }

    QSize querySize(const Source &src, int page, QString *fmt, int *frames) override
    {
        QImageReader r;
        QBuffer buf;
        if (!open(src, r, buf, nullptr)) return {};
        if (page > 0) r.jumpToImage(page);
        if (fmt) *fmt = QString::fromLatin1(r.format());
        if (frames) {
            const int n = r.imageCount();
            *frames = n > 0 ? n : 1;
        }
        return r.size();          // 只读头，不解码
    }

    //   ★ 覆盖默认实现：交给 Qt 的 `setScaledSize`，JPEG/PNG 这类会走**解码器自己的降采样**
    //     （libjpeg 的 DCT 缩放 = 1/2、1/4、1/8），比"解全图再缩"快几倍、峰值内存也小得多。
    //     这就是那个 thumbnail 钩子的全部意义 —— 缩略图**策略**仍然在调用方手里。
    QImage thumbnail(const Source &src, const QSize &target) override
    {
        if (!target.isValid()) return {};
        QImageReader r;
        QBuffer buf;
        if (!open(src, r, buf, nullptr)) return {};
        r.setAutoTransform(true);
        r.setScaledSize(target);
        return r.read();
    }

    //   ★ 显示解码（超大图 P1）：同样用 `setScaledSize`，但 target 是**显示坐标系**
    //     （EXIF 旋转之后），而 Qt 的 scaledSize 是**变换前**坐标系 —— 实测确认
    //     （400×300 + Orientation=6 的 JPEG，autoTransform 后 300×400；target 传 200×150
    //     得到 150×200）。所以 90°/270° 必须把 target 交换宽高再交给 Qt。
    QImage decodeScaled(const Source &src, int page, const QSize &target,
                        QSize *originalSize, QString *why) override
    {
        if (!target.isValid() || target.isEmpty()) return {};
        QImageReader r;
        QBuffer buf;
        if (!open(src, r, buf, why)) return {};
        //   ★ 只有 handler 真的支持 `ScaledSize` 才接这一单（JPEG 走 DCT；PNG 不支持）。
        //     不支持 ⇒ 返回空，让 `Capabilities` 退回整解链 —— 不做"整解 + 缩放"的假降采样。
        r.setAutoTransform(true);
        if (!r.supportsOption(QImageIOHandler::ScaledSize)) return {};
        if (page > 0) r.jumpToImage(page);
        const QSize raw = r.size();               // 变换前的像素尺寸（只读头）
        if (!raw.isValid() || raw.isEmpty()) return {};   // 报不出尺寸 ⇒ 交给整解链
        const bool rotate = bool(r.transformation() & QImageIOHandler::TransformationRotate90);
        if (originalSize) *originalSize = rotate ? raw.transposed() : raw;

        QSize scaled = rotate ? target.transposed() : target;   // ← 变换前坐标系
        scaled.setWidth(qBound(1, scaled.width(), raw.width())); // 解码只许缩，不许放大
        scaled.setHeight(qBound(1, scaled.height(), raw.height()));
        r.setScaledSize(scaled);
        const QImage img = r.read();
        if (img.isNull() && why) *why = r.errorString();
        return img;
    }

private:
    static bool open(const Source &src, QImageReader &r, QBuffer &buf, QString *why)
    {
        if (src.isDisk) {
            r.setFileName(src.path);
            return true;
        }
        if (src.bytes.isEmpty()) {
            if (why) *why = QStringLiteral("no bytes");
            return false;
        }
        buf.setData(src.bytes);
        if (!buf.open(QIODevice::ReadOnly)) {
            if (why) *why = QStringLiteral("buffer open failed");
            return false;
        }
        r.setDevice(&buf);
        return true;
    }

    QStringList m_suffixes;
};

}  // namespace

Provider *makeQtProvider()
{
    return new QtProvider;
}

}  // namespace decode
