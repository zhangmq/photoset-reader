#include "cpuscaleritem.h"

#include <QPainter>
#include <QQuickWindow>

CpuScalerItem::CpuScalerItem(QQuickItem *parent)
    : QQuickPaintedItem(parent)
{
    setFlag(ItemHasContents, true);
    setOpaquePainting(false);        // 图可能比视口小（画布底色要透出来）
    setAntialiasing(false);          // 只是贴一张已缩放的图，不需要抗锯齿
}

void CpuScalerItem::setCanvasSource(QObject *o)
{
    if (o == m_sourceObj) return;
    if (m_sourceConn) disconnect(m_sourceConn);
    m_sourceObj = o;
    if (o) m_sourceConn = connect(o, SIGNAL(surfacesChanged()), this, SLOT(markDirty()),
                                 Qt::UniqueConnection);
    emit canvasSourceChanged();
    update();
}

void CpuScalerItem::setAlgorithm(const QString &key)
{
    const QString k = key.trimmed().toLower();
    if (k == m_algorithm) return;
    m_algorithm = k;
    emit algorithmChanged();
    update();
}

void CpuScalerItem::paint(QPainter *painter)
{
    //   画布：逐条 `drawImage(目标矩形, 图, 原图矩形)`。
    //   目标矩形是**窗口物理像素** ⇒ 除以 dpr 换成 QPainter 的逻辑像素（Qt 会再乘回去）。
    auto *src = dynamic_cast<app::CanvasSource *>(m_sourceObj);
    if (!src) return;
    const qreal dpr = (window() ? window()->effectiveDevicePixelRatio() : 1.0);
    //   ★ nearest = Qt 的最近邻（不插值）；smooth = Qt 的平滑缩放。
    painter->setRenderHint(QPainter::SmoothPixmapTransform, m_algorithm != QLatin1String("nearest"));
    const int n = src->surfaceCount();
    for (int i = 0; i < n; ++i) {
        const QImage img = src->surfaceImage(i);
        const QRect s = src->surfaceSrcRect(i);          // **源坐标**
        const QRect d = src->surfaceDstRect(i);          // 窗口物理像素
        if (img.isNull() || s.isEmpty() || d.isEmpty()) continue;    // 缺图：跳过
        //   ★ 纹理可能是降采样图：把源矩形换算到纹理像素（2026-12-12）。
        QRect si = s;
        const QSize geom = src->surfaceSrcSize(i);
        if (!geom.isEmpty() && img.size() != geom) {
            const qreal rx = qreal(img.width()) / qreal(geom.width());
            const qreal ry = qreal(img.height()) / qreal(geom.height());
            si = QRect(qRound(s.x() * rx), qRound(s.y() * ry),
                       qMax(1, qRound(s.width() * rx)), qMax(1, qRound(s.height() * ry)))
                     .intersected(img.rect());
        }
        if (si.isEmpty()) continue;
        painter->drawImage(QRectF(d.x() / dpr, d.y() / dpr, d.width() / dpr, d.height() / dpr),
                           img, si);
    }
}
