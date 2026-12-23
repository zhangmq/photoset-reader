#include "provider_qt.h"

#include <QBuffer>
#include <QFile>
#include <QImageIOHandler>
#include <QImageReader>
#include <QLibrary>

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
//   流式解码用的 libjpeg 全部运行期解析：主程序不链接 libjpeg，
//   缺库时只有顺序流不可用，Qt 整解/降采样路径照常。
struct JpegApi {
    decltype(&::jpeg_std_error) std_error = nullptr;
    decltype(&::jpeg_stdio_src) stdio_src = nullptr;
    decltype(&::jpeg_save_markers) save_markers = nullptr;
    decltype(&::jpeg_read_header) read_header = nullptr;
    decltype(&::jpeg_has_multiple_scans) has_multiple_scans = nullptr;
    decltype(&::jpeg_start_decompress) start_decompress = nullptr;
    decltype(&::jpeg_read_scanlines) read_scanlines = nullptr;
    decltype(&::jpeg_destroy_decompress) destroy_decompress = nullptr;
    decltype(&::jpeg_CreateDecompress) create_decompress = nullptr;
    bool loaded = false;
};

template <typename T>
bool jpegResolve(QLibrary &lib, const char *name, T &slot)
{
    slot = reinterpret_cast<T>(lib.resolve(name));
    return slot != nullptr;
}

JpegApi makeJpegApi()
{
    JpegApi api;
    static QLibrary lib;
    //   发行版里的 soname 不一致；先按常见 soname 试，最后让 QLibrary 走系统搜索。
    static const char *const names[] = {
        "libjpeg.so.8", "libjpeg.so.62", "libjpeg.so", "jpeg",
        "libjpeg", "jpeg62", "jpeg8"
    };
    for (const char *name : names) {
        lib.setFileName(QString::fromLatin1(name));
        if (!lib.load()) continue;
        if (!jpegResolve(lib, "jpeg_std_error", api.std_error)
            || !jpegResolve(lib, "jpeg_stdio_src", api.stdio_src)
            || !jpegResolve(lib, "jpeg_save_markers", api.save_markers)
            || !jpegResolve(lib, "jpeg_read_header", api.read_header)
            || !jpegResolve(lib, "jpeg_has_multiple_scans", api.has_multiple_scans)
            || !jpegResolve(lib, "jpeg_start_decompress", api.start_decompress)
            || !jpegResolve(lib, "jpeg_read_scanlines", api.read_scanlines)
            || !jpegResolve(lib, "jpeg_destroy_decompress", api.destroy_decompress)
            || !jpegResolve(lib, "jpeg_CreateDecompress", api.create_decompress)) {
            lib.unload();
            continue;
        }
        api.loaded = true;
        return api;
    }
    return api;
}

JpegApi &jpegApi()
{
    static JpegApi api = makeJpegApi();
    return api;
}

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
    JpegApi &api = jpegApi();
    if (!api.loaded) {
        if (why) *why = QStringLiteral("libjpeg unavailable");
        return false;
    }
    const QByteArray encoded = QFile::encodeName(path);
    FILE *fp = std::fopen(encoded.constData(), "rb");
    if (!fp) {
        if (why) *why = QStringLiteral("cannot open");
        return false;
    }
    jpeg_decompress_struct cinfo{};
    JpegErrorMgr jerr{};
    cinfo.err = api.std_error(&jerr.pub);
    jerr.pub.error_exit = jpegErrorExit;
    bool created = false;
    bool ok = false;
    if (setjmp(jerr.jb)) {
        //   libjpeg 长跳到这里；下面只做不抛异常的清理。
        if (why) *why = QString::fromLocal8Bit(jerr.msg);
        goto done;
    }
    api.create_decompress(&cinfo, JPEG_LIB_VERSION, sizeof(cinfo));
    created = true;
    api.stdio_src(&cinfo, fp);
    api.save_markers(&cinfo, JPEG_APP0 + 2, 0xFFFF);
    api.read_header(&cinfo, TRUE);
    if (cinfo.image_width == 0 || cinfo.image_height == 0
        || expectedSize.width() != int(cinfo.image_width)
        || expectedSize.height() != int(cinfo.image_height)) {
        if (why) *why = QStringLiteral("size mismatch");
        goto done;
    }
    if (api.has_multiple_scans(&cinfo)) {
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
    api.start_decompress(&cinfo);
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
                    api.read_scanlines(&cinfo, rows + got, JDIMENSION(want - got));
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
    if (created) api.destroy_decompress(&cinfo);
    std::fclose(fp);
    return ok;
}
#endif

#ifdef IB_HAVE_LIBPNG
struct PngApi {
    decltype(&::png_create_read_struct) create_read_struct = nullptr;
    decltype(&::png_create_info_struct) create_info_struct = nullptr;
    decltype(&::png_destroy_read_struct) destroy_read_struct = nullptr;
    decltype(&::png_init_io) init_io = nullptr;
    decltype(&::png_read_info) read_info = nullptr;
    decltype(&::png_get_image_width) get_image_width = nullptr;
    decltype(&::png_get_image_height) get_image_height = nullptr;
    decltype(&::png_get_bit_depth) get_bit_depth = nullptr;
    decltype(&::png_get_color_type) get_color_type = nullptr;
    decltype(&::png_get_interlace_type) get_interlace_type = nullptr;
    decltype(&::png_get_iCCP) get_iCCP = nullptr;
    decltype(&::png_get_valid) get_valid = nullptr;
    decltype(&::png_set_palette_to_rgb) set_palette_to_rgb = nullptr;
    decltype(&::png_set_tRNS_to_alpha) set_tRNS_to_alpha = nullptr;
    decltype(&::png_set_gray_to_rgb) set_gray_to_rgb = nullptr;
    decltype(&::png_set_add_alpha) set_add_alpha = nullptr;
    decltype(&::png_read_update_info) read_update_info = nullptr;
    decltype(&::png_get_channels) get_channels = nullptr;
    decltype(&::png_get_rowbytes) get_rowbytes = nullptr;
    decltype(&::png_read_row) read_row = nullptr;
    decltype(&::png_set_longjmp_fn) set_longjmp_fn = nullptr;
    bool loaded = false;
};

template <typename T>
bool pngResolve(QLibrary &lib, const char *name, T &slot)
{
    slot = reinterpret_cast<T>(lib.resolve(name));
    return slot != nullptr;
}

PngApi makePngApi()
{
    PngApi api;
    static QLibrary lib;
    static const char *const names[] = {
        "libpng16.so.16", "libpng16.so", "libpng.so", "libpng",
        "png16", "libpng16", "png"
    };
    for (const char *name : names) {
        lib.setFileName(QString::fromLatin1(name));
        if (!lib.load()) continue;
        if (!pngResolve(lib, "png_create_read_struct", api.create_read_struct)
            || !pngResolve(lib, "png_create_info_struct", api.create_info_struct)
            || !pngResolve(lib, "png_destroy_read_struct", api.destroy_read_struct)
            || !pngResolve(lib, "png_init_io", api.init_io)
            || !pngResolve(lib, "png_read_info", api.read_info)
            || !pngResolve(lib, "png_get_image_width", api.get_image_width)
            || !pngResolve(lib, "png_get_image_height", api.get_image_height)
            || !pngResolve(lib, "png_get_bit_depth", api.get_bit_depth)
            || !pngResolve(lib, "png_get_color_type", api.get_color_type)
            || !pngResolve(lib, "png_get_interlace_type", api.get_interlace_type)
            || !pngResolve(lib, "png_get_iCCP", api.get_iCCP)
            || !pngResolve(lib, "png_get_valid", api.get_valid)
            || !pngResolve(lib, "png_set_palette_to_rgb", api.set_palette_to_rgb)
            || !pngResolve(lib, "png_set_tRNS_to_alpha", api.set_tRNS_to_alpha)
            || !pngResolve(lib, "png_set_gray_to_rgb", api.set_gray_to_rgb)
            || !pngResolve(lib, "png_set_add_alpha", api.set_add_alpha)
            || !pngResolve(lib, "png_read_update_info", api.read_update_info)
            || !pngResolve(lib, "png_get_channels", api.get_channels)
            || !pngResolve(lib, "png_get_rowbytes", api.get_rowbytes)
            || !pngResolve(lib, "png_read_row", api.read_row)
            || !pngResolve(lib, "png_set_longjmp_fn", api.set_longjmp_fn)) {
            lib.unload();
            continue;
        }
        api.loaded = true;
        return api;
    }
    return api;
}

PngApi &pngApi()
{
    static PngApi api = makePngApi();
    return api;
}

jmp_buf *pngJmpBuf(png_structp png)
{
    return (*pngApi().set_longjmp_fn)(png, longjmp, sizeof(jmp_buf));
}

void pngErrorFn(png_structp png, png_const_charp)
{
    longjmp(*pngJmpBuf(png), 1);
}
void pngWarnFn(png_structp, png_const_charp) {}

//   非隔行、8-bit PNG；调色板/灰阶/透明由 libpng 展开成 RGBA8。带 iCCP 的图
//   回退整解（不在这里做 ICC 变换）。
bool streamPng(const QString &path, const QSize &expectedSize,
               const Provider::StreamSink &sink, QString *why)
{
    PngApi &api = pngApi();
    if (!api.loaded) {
        if (why) *why = QStringLiteral("libpng unavailable");
        return false;
    }
    const QByteArray encoded = QFile::encodeName(path);
    FILE *fp = std::fopen(encoded.constData(), "rb");
    if (!fp) {
        if (why) *why = QStringLiteral("cannot open");
        return false;
    }
    png_structp png = api.create_read_struct(PNG_LIBPNG_VER_STRING, nullptr,
                                            pngErrorFn, pngWarnFn);
    png_infop info = nullptr;
    bool ok = false;
    if (!png) {
        std::fclose(fp);
        if (why) *why = QStringLiteral("png init failed");
        return false;
    }
    info = api.create_info_struct(png);
    if (!info) {
        api.destroy_read_struct(&png, nullptr, nullptr);
        std::fclose(fp);
        if (why) *why = QStringLiteral("png info failed");
        return false;
    }
    if (setjmp(*pngJmpBuf(png))) {
        if (why) *why = QStringLiteral("PNG decode error");
        goto done;
    }
    api.init_io(png, fp);
    api.read_info(png, info);
    {
        const png_uint_32 w = api.get_image_width(png, info);
        const png_uint_32 h = api.get_image_height(png, info);
        const int bitDepth = api.get_bit_depth(png, info);
        const int colorType = api.get_color_type(png, info);
        if (w != png_uint_32(expectedSize.width()) || h != png_uint_32(expectedSize.height())) {
            if (why) *why = QStringLiteral("size mismatch");
            goto done;
        }
        if (api.get_interlace_type(png, info) != PNG_INTERLACE_NONE) {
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
        if (api.get_iCCP(png, info, &iccName, &iccCompression, &iccProfile, &iccLen)) {
            if (why) *why = QStringLiteral("iCCP needs color conversion");
            goto done;
        }
        const bool hasTrns = api.get_valid(png, info, PNG_INFO_tRNS) != 0;
        if (colorType == PNG_COLOR_TYPE_PALETTE) api.set_palette_to_rgb(png);
        if (hasTrns) api.set_tRNS_to_alpha(png);
        if (colorType == PNG_COLOR_TYPE_GRAY || colorType == PNG_COLOR_TYPE_GRAY_ALPHA)
            api.set_gray_to_rgb(png);
        if ((colorType == PNG_COLOR_TYPE_RGB || colorType == PNG_COLOR_TYPE_GRAY
             || colorType == PNG_COLOR_TYPE_PALETTE) && !hasTrns)
            api.set_add_alpha(png, 0xFF, PNG_FILLER_AFTER);
        api.read_update_info(png, info);
        if (api.get_channels(png, info) != 4 || api.get_bit_depth(png, info) != 8) {
            if (why) *why = QStringLiteral("PNG did not expand to RGBA8");
            goto done;
        }
        const int rowBytes = int(api.get_rowbytes(png, info));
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
                api.read_row(png, band.scanLine(r), nullptr);
            if (!sink(y, rows, band)) {
                if (why) *why = QStringLiteral("sink stopped");
                goto done;
            }
            y += rows;
        }
    }
    ok = true;
done:
    api.destroy_read_struct(&png, &info, nullptr);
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
