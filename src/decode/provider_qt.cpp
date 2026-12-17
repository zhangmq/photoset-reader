#include "provider_qt.h"

#include <QBuffer>
#include <QFile>
#include <QImageIOHandler>
#include <QImageReader>

#include <csetjmp>
#include <cstdio>
#include <cstring>

#ifdef IB_HAVE_LIBJPEG
#include <jpeglib.h>
#endif
#ifdef IB_HAVE_LIBPNG
#include <png.h>
#endif

namespace decode {
namespace {

#ifdef IB_HAVE_LIBJPEG
struct JpegErrorMgr {
    jpeg_error_mgr pub;
    jmp_buf jb;
    char msg[JMSG_LENGTH_MAX];
};

void jpegErrorExit(j_common_ptr cinfo)
{
    auto *e = reinterpret_cast<JpegErrorMgr *>(cinfo->err);
    (*cinfo->err->format_message)(cinfo, e->msg);
    longjmp(e->jb, 1);
}

//   只收基线（单 scan）JPEG，且要求无 EXIF 方向、无 ICC（避免颜色/方向与整解路径
//   不一致）。逐行交给 sink；不整图分配。
bool streamJpeg(const QString &path, const QSize &expectedSize,
                const Provider::StreamSink &sink, QString *why)
{
    const QByteArray encoded = QFile::encodeName(path);
    FILE *fp = std::fopen(encoded.constData(), "rb");
    if (!fp) {
        if (why) *why = QStringLiteral("cannot open");
        return false;
    }
    jpeg_decompress_struct cinfo{};
    JpegErrorMgr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpegErrorExit;
    bool created = false;
    bool ok = false;
    if (setjmp(jerr.jb)) {
        //   libjpeg 长跳到这里；下面只做不抛异常的清理。
        if (why) *why = QString::fromLocal8Bit(jerr.msg);
        goto done;
    }
    jpeg_create_decompress(&cinfo);
    created = true;
    jpeg_stdio_src(&cinfo, fp);
    jpeg_save_markers(&cinfo, JPEG_APP0 + 2, 0xFFFF);
    jpeg_read_header(&cinfo, TRUE);
    if (cinfo.image_width == 0 || cinfo.image_height == 0
        || expectedSize.width() != int(cinfo.image_width)
        || expectedSize.height() != int(cinfo.image_height)) {
        if (why) *why = QStringLiteral("size mismatch");
        goto done;
    }
    if (jpeg_has_multiple_scans(&cinfo)) {
        if (why) *why = QStringLiteral("progressive/multi-scan unsupported");
        goto done;
    }
    for (jpeg_saved_marker_ptr m = cinfo.marker_list; m; m = m->next) {
        if (m->marker == JPEG_APP0 + 2 && m->data_length >= 12
            && std::memcmp(m->data, "ICC_PROFILE\0", 12) == 0) {
            if (why) *why = QStringLiteral("ICC profile needs color conversion");
            goto done;
        }
    }
    if (cinfo.jpeg_color_space != JCS_YCbCr && cinfo.jpeg_color_space != JCS_RGB
        && cinfo.jpeg_color_space != JCS_GRAYSCALE) {
        if (why) *why = QStringLiteral("unsupported JPEG color space");
        goto done;
    }
    cinfo.out_color_space = JCS_RGB;
    cinfo.scale_num = 1;
    cinfo.scale_denom = 1;
    jpeg_start_decompress(&cinfo);
    {
        const int w = int(cinfo.output_width);
        const int h = int(cinfo.output_height);
        constexpr int bandH = 64;
        JSAMPARRAY rows = (*cinfo.mem->alloc_sarray)(
            reinterpret_cast<j_common_ptr>(&cinfo), JPOOL_IMAGE,
            JDIMENSION(w * 3), JDIMENSION(bandH));
        while (cinfo.output_scanline < cinfo.output_height) {
            const int y = int(cinfo.output_scanline);
            const int want = qMin(bandH, h - y);
            int got = 0;
            //   部分 libjpeg 构建一次只吐 1 行（rec_outbuf_height=1），这里自己攒满一条带。
            while (got < want) {
                const JDIMENSION n =
                    jpeg_read_scanlines(&cinfo, rows + got, JDIMENSION(want - got));
                if (n == 0) break;
                got += int(n);
            }
            if (got == 0) {
                if (why) *why = QStringLiteral("truncated JPEG");
                goto done;
            }
            QImage band(w, got, QImage::Format_RGBA8888);
            for (int r = 0; r < got; ++r) {
                const JSAMPLE *src = rows[r];
                uchar *dst = band.scanLine(r);
                for (int x = 0; x < w; ++x) {
                    dst[x * 4 + 0] = src[x * 3 + 0];
                    dst[x * 4 + 1] = src[x * 3 + 1];
                    dst[x * 4 + 2] = src[x * 3 + 2];
                    dst[x * 4 + 3] = 255;
                }
            }
            if (!sink(y, got, band)) {
                if (why) *why = QStringLiteral("sink stopped");
                goto done;
            }
        }
    }
    ok = true;
done:
    if (created) jpeg_destroy_decompress(&cinfo);
    std::fclose(fp);
    return ok;
}
#endif

#ifdef IB_HAVE_LIBPNG
void pngErrorFn(png_structp png, png_const_charp)
{
    longjmp(png_jmpbuf(png), 1);
}
void pngWarnFn(png_structp, png_const_charp) {}

//   非隔行、8-bit PNG；调色板/灰阶/透明由 libpng 展开成 RGBA8。带 iCCP 的图
//   回退整解（不在这里做 ICC 变换）。
bool streamPng(const QString &path, const QSize &expectedSize,
               const Provider::StreamSink &sink, QString *why)
{
    const QByteArray encoded = QFile::encodeName(path);
    FILE *fp = std::fopen(encoded.constData(), "rb");
    if (!fp) {
        if (why) *why = QStringLiteral("cannot open");
        return false;
    }
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr,
                                             pngErrorFn, pngWarnFn);
    png_infop info = nullptr;
    bool ok = false;
    if (!png) {
        std::fclose(fp);
        if (why) *why = QStringLiteral("png init failed");
        return false;
    }
    info = png_create_info_struct(png);
    if (!info) {
        png_destroy_read_struct(&png, nullptr, nullptr);
        std::fclose(fp);
        if (why) *why = QStringLiteral("png info failed");
        return false;
    }
    if (setjmp(png_jmpbuf(png))) {
        if (why) *why = QStringLiteral("PNG decode error");
        goto done;
    }
    png_init_io(png, fp);
    png_read_info(png, info);
    {
        const png_uint_32 w = png_get_image_width(png, info);
        const png_uint_32 h = png_get_image_height(png, info);
        const int bitDepth = png_get_bit_depth(png, info);
        const int colorType = png_get_color_type(png, info);
        if (w != png_uint_32(expectedSize.width()) || h != png_uint_32(expectedSize.height())) {
            if (why) *why = QStringLiteral("size mismatch");
            goto done;
        }
        if (png_get_interlace_type(png, info) != PNG_INTERLACE_NONE) {
            if (why) *why = QStringLiteral("interlaced PNG unsupported");
            goto done;
        }
        if (bitDepth != 8) {
            if (why) *why = QStringLiteral("non-8-bit PNG unsupported");
            goto done;
        }
        if (colorType != PNG_COLOR_TYPE_GRAY && colorType != PNG_COLOR_TYPE_RGB
            && colorType != PNG_COLOR_TYPE_PALETTE && colorType != PNG_COLOR_TYPE_GRAY_ALPHA
            && colorType != PNG_COLOR_TYPE_RGB_ALPHA) {
            if (why) *why = QStringLiteral("unsupported PNG color type");
            goto done;
        }
        png_charp iccName = nullptr;
        int iccCompression = 0;
        png_bytep iccProfile = nullptr;
        png_uint_32 iccLen = 0;
        if (png_get_iCCP(png, info, &iccName, &iccCompression, &iccProfile, &iccLen)) {
            if (why) *why = QStringLiteral("iCCP needs color conversion");
            goto done;
        }
        if (colorType == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
        if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
        if (colorType == PNG_COLOR_TYPE_GRAY || colorType == PNG_COLOR_TYPE_GRAY_ALPHA)
            png_set_gray_to_rgb(png);
        if (colorType == PNG_COLOR_TYPE_RGB || colorType == PNG_COLOR_TYPE_GRAY) {
            if (!png_get_valid(png, info, PNG_INFO_tRNS))
                png_set_add_alpha(png, 0xFF, PNG_FILLER_AFTER);
        }
        png_read_update_info(png, info);
        if (png_get_channels(png, info) != 4 || png_get_bit_depth(png, info) != 8) {
            if (why) *why = QStringLiteral("PNG did not expand to RGBA8");
            goto done;
        }
        const int rowBytes = int(png_get_rowbytes(png, info));
        if (rowBytes != int(w) * 4) {
            if (why) *why = QStringLiteral("PNG row layout mismatch");
            goto done;
        }
        constexpr int bandH = 64;
        int y = 0;
        while (y < int(h)) {
            const int rows = qMin(bandH, int(h) - y);
            QImage band(int(w), rows, QImage::Format_RGBA8888);
            for (int r = 0; r < rows; ++r)
                png_read_row(png, band.scanLine(r), nullptr);
            if (!sink(y, rows, band)) {
                if (why) *why = QStringLiteral("sink stopped");
                goto done;
            }
            y += rows;
        }
    }
    ok = true;
done:
    png_destroy_read_struct(&png, &info, nullptr);
    std::fclose(fp);
    return ok;
}
#endif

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

    //   ★ 超大图顺序流（P2）：只接磁盘路径上的基线 JPEG / 非隔行 8-bit PNG；
    //     多页、EXIF 方向、渐进 JPEG、带 ICC 的图都返回 false，让调用方回退。
    bool decodeStream(const Source &src, int page, const QSize &expectedSize,
                      const StreamSink &sink, QString *why) override
    {
        if (!src.isDisk || page != 0) {
            if (why) *why = QStringLiteral("stream needs disk page 0");
            return false;
        }
        if (!expectedSize.isValid() || expectedSize.isEmpty()) {
            if (why) *why = QStringLiteral("stream needs expected size");
            return false;
        }
        QImageReader r(src.path);
        if (!r.canRead()) {
            if (why) *why = r.errorString();
            return false;
        }
        if (r.transformation() != QImageIOHandler::TransformationNone) {
            if (why) *why = QStringLiteral("EXIF orientation unsupported");
            return false;
        }
        const QByteArray fmt = r.format().toLower();
#ifdef IB_HAVE_LIBJPEG
        if (fmt == "jpeg" || fmt == "jpg")
            return streamJpeg(src.path, expectedSize, sink, why);
#endif
#ifdef IB_HAVE_LIBPNG
        if (fmt == "png")
            return streamPng(src.path, expectedSize, sink, why);
#endif
        if (why) *why = QStringLiteral("format has no sequential decoder");
        return false;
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
