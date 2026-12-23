#include "uimodel.h"

#include <QDesktopServices>
#include <QUrl>

#include "decode/capabilities.h"
#include "logging.h"

#include "appsettings.h"
#include "archivesource.h"                // ArchiveSource::isArchive（"是不是压缩包"的唯一实现）
#include "natural.h"                // imageSuffixes()：图片扩展名的唯一列表
#include "gpuscale.h"
#include "idleinhibitor.h"
#include "progressfile.h"
#include "progresslistmodel.h"
#include "sequence.h"
#include "viewermodel.h"

#include <QDateTime>
#include <QtConcurrent>
#include <QDir>
#include <QLocale>

#include <clocale>
#include <QTranslator>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImageReader>
#include <QMetaObject>
#include <QStyleHints>
#include <QElapsedTimer>
#include <QThread>
#include <QTimer>
#include <QUrl>

namespace app {

//   扫描结束提示的最短时长：低于它不弹（小目录瞬间扫完，弹 toast 只是噪音）
//   验收可调小：`PHOTOSET_SCAN_TOAST_MS`（同自动保存那个 env 的口径）。
constexpr qint64 kScanToastMinMs = 10000;

UiModel::UiModel(QObject *parent)
    : QObject(parent)
{
    // ★★ 运行期设置的**唯一实例**在这里 load（时机等价：本类被建出来之后才有人读设置）。
    m_settings.load();
    m_draft = new app::SettingsDraft(this);   // 设置对话框的草稿（拷贝生效设置，确定才应用）
    //   验收用（`--log-level debug`）：设置**从哪个文件读到了什么** —— 排查"改了不生效"时
    //   第一眼要看的就是这一行（是没存进去、还是读的不是同一个文件？）
    qCDebug(lcUi).noquote()
        << QStringLiteral("[ui] settings: path=%1 prefetch=%2 downsample=%3")
               .arg(m_settings.filePath())
               .arg(m_settings.prefetch() ? QStringLiteral("on") : QStringLiteral("off"))
               .arg(m_settings.downsampleOnLoad() ? QStringLiteral("on") : QStringLiteral("off"));
    //   ★ 翻译要在**任何 QML 加载之前**装好（本类在 `engine.load()` 之前构造）：
    //     否则首帧按源串（英文）渲染，切中文时整屏文字闪一下。
    applyLanguage();
    //   一次性迁移：默认收藏夹目录 2026-11-02 从 `<配置>/收藏` 改成 `<配置>/favorites`
    //   （用户要求默认路径不用中文）。**只搬一次**：旧目录在、新目录不在 ⇒ 整个改名，
    //   这样用户已有的进度文件不会"凭空消失"；搬不动就保持原样（下次启动还会再试）。
    if (m_settings.favoritesDir().isEmpty()) {
        const QString cfg = QFileInfo(m_settings.filePath()).absolutePath();
        const QString legacy = cfg + QStringLiteral("/收藏");
        const QString current = cfg + QStringLiteral("/favorites");
        if (QFileInfo::exists(legacy) && !QFileInfo::exists(current)) {
            if (QDir().rename(legacy, current))
                qCInfo(lcUi).noquote() << QStringLiteral("[ui] favorites dir migrated: %1 -> %2").arg(legacy, current);
            else
                qCWarning(lcUi).noquote() << QStringLiteral("[ui] favorites dir migration failed: %1").arg(legacy);
        }
    }

    // 来源失败 / 不支持 / 扫描期提示：`Sequence::unsupportedReason()` 与 `noticeText()`
    //   由**扫描线程**产出（7z / RAR 的探针很贵，绝不能放 GUI 线程）⇒ 这里起一个便宜的
    //   轮询定时器，扫完（或已经给出原因）就停。
    //   ★ 一律走 `notify`，**不是**失败状态：序列本身照常收尾（空序列 / 少几条）。
    m_sessionProbe = new QTimer(this);
    m_sessionProbe->setInterval(300);
    connect(m_sessionProbe, &QTimer::timeout, this, [this] {
        Sequence *seq = m_src.seq;
        if (!seq) { m_sessionProbe->stop(); return; }
        const QString why = seq->unsupportedReason();
        if (!why.isEmpty()) {
            qCWarning(lcUi).noquote()
                << QStringLiteral("[ui] source unsupported: %1")
                       .arg(seq->unsupportedLogReason().isEmpty() ? QStringLiteral("(see UI message)")
                                                                  : seq->unsupportedLogReason());
            notify(why);
            m_sessionProbe->stop();
            return;
        }
        const QString notice = seq->noticeText();
        if (!notice.isEmpty() && notice != m_sessionNotice) {
            m_sessionNotice = notice;
            //   通知**是界面文案**（可能是中文）⇒ 日志只记"有这条通知"，内容走界面
            qCInfo(lcUi).noquote() << QStringLiteral("[ui] source notice raised (see UI toast)");
            notify(notice);
        }
        if (seq->scanFinished()) m_sessionProbe->stop();
        refreshScanning();
    });

    //   自动保存（用户 2026-11-01）：**只对"已关联进度文件"的来源**生效，固定间隔写一次；
    //   切来源 / 退出前再补一次（见 `dropSource` / `~UiModel`）
    //   播放期间"别让屏幕睡"：平台通路都在 IdleInhibitor 里；**什么时候**申请/归还
    //   由 ViewerModel 的播放出口决定（见 sessioninhibit.h）——本类只负责建它、
    //   并把窗口交给它（Wayland 的 idle-inhibit 要 wl_surface）。
    m_idle = new IdleInhibitor(this);
    m_autosave = new QTimer(this);
    m_autosave->setInterval(kAutosaveMs);
    connect(m_autosave, &QTimer::timeout, this, &UiModel::autosaveProgress);
    //   ★ 退出必须**补写**（2026-12-09 用户报"关掉有几率不存档"）：
    //     定时器最长 30 s 一次，`dropSource()` 只有"UI 真的拆来源"时才走；
    //     进程直接退出（关最后一个窗口）时两条都不发生 ⇒ 最后一段位移 / 模式改动丢掉。
    //     这里不看 `m_progressDirty`，直接按当前状态覆盖写一次（只读 / 无来源 / 未扫完则跳过）。
    if (auto *app = QCoreApplication::instance()) {
        connect(app, &QCoreApplication::aboutToQuit, this, [this] {
            if (m_progressReadOnly || m_progressFile.isEmpty() || !m_src.seq || !m_src.vm)
                return;
            if (m_src.seq->state() != Sequence::State::Scaned)
                return;
            writeProgress(m_progressFile, /*quiet=*/true);
            m_progressDirty = false;
        });
    }

    //   收藏夹列表（QML 的 `ui.favorites`）：目录 = 收藏夹；只列文件名，内容按需读
    m_favorites = new ProgressListModel(this);
    m_favorites->setDirectory(favoritesDir());

    //   日志级别来自设置（默认 warning）：**尽早落地**，后面的日志才按它过滤
    {
        iblog::Level lv = iblog::Level::Warning;
        if (iblog::levelFromName(m_settings.logLevel(), &lv)) iblog::setLevel(lv);
    }

    // ★ `ui.viewer` 在**没打开来源时就是 null**（QML 一律先判非空）。
}

QImage UiModel::blankImage() const
{
    static const QImage blank(1, 1, QImage::Format_ARGB32_Premultiplied);
    return blank;
}

QObject *UiModel::viewer() const { return m_src.vm; }

// ══ 界面语言（i18n）═════════════════════════════════════════════════════════
//   · 只有**一份**翻译：换语言 = 摘掉旧的 + 装新的（`QTranslator` 生命周期归本类）；
//   · 语言代码来自设置（空 = 跟随系统）；实际要装的 .qm 是 `:/i18n/photoset-reader_<代码>.qm`，
//     先试完整代码（`zh_CN`）再试两字母前缀（`zh`）—— 与 vsr-player 同一套回退；
//   · **没有 .qm 就不装**：源串是英文，英文界面本来就不需要翻译文件
//     ⇒ 新增一种语言 = 往 `i18n/` 加一份 .ts，代码**零改动**。
QString UiModel::language() const
{
    return m_settings.language();
}

QString UiModel::effectiveLanguage() const
{
    const QString code = m_settings.language();
    return code.isEmpty() ? QLocale::system().name() : code;
}

void UiModel::setLanguage(const QString &code)
{
    if (m_settings.language() == code) return;
    m_settings.setLanguage(code);
    applyLanguage();
    emit languageChanged();
}

//   ★ libexif 的**值**（`未压缩` / `未闪光` / `自动` …）不是我们翻译的，是它自带的
//     gettext 目录 —— 而 gettext 看的是**进程 locale**（`LC_MESSAGES`），不是 `QTranslator`。
//     Qt 启动时会按 `LANG` 设一次 locale，所以"启动时是什么语言，这些值就永远是什么语言"；
//     用户在设置里换语言时必须**同步改 `LC_MESSAGES`**，否则 OSD 会出现
//     "标签中文、值还是英文"（用户 2026-11-02 实测到）。
static void applyMessageLocale(const QString &code)
{
#ifdef LC_MESSAGES
    if (code.isEmpty()) {          // 跟随系统 ⇒ 回到环境变量
        setlocale(LC_MESSAGES, "");
        return;
    }
    const QByteArray base = code.toUtf8();
    const QList<QByteArray> candidates = { base + ".UTF-8", base,
                                           base + ".utf8", code.toLower().toUtf8() + ".UTF-8" };
    for (const QByteArray &cand : candidates) {
        if (setlocale(LC_MESSAGES, cand.constData()))
            return;
    }
    setlocale(LC_MESSAGES, "C");   // 目标 locale 没装 ⇒ 值退回英文（标签仍按翻译走）
#else
    //   ★ Windows 的 CRT 没有 `LC_MESSAGES`；那边的 libexif 也不带 gettext 目录
    //     ⇒ 这些值本来就是英文，没什么可切的。
    Q_UNUSED(code);
#endif
}

void UiModel::applyLanguage()
{
    if (m_translator) {
        QCoreApplication::removeTranslator(m_translator);
        delete m_translator;
        m_translator = nullptr;
    }
    QString code = effectiveLanguage();
    applyMessageLocale(m_settings.language().isEmpty() ? QString() : code);
    for (const QString &cand : {code, code.left(2)}) {
        if (cand.isEmpty()) continue;
        auto *t = new QTranslator(this);
        if (t->load(QStringLiteral(":/i18n/photoset-reader_") + cand)) {
            QCoreApplication::installTranslator(t);
            m_translator = t;
            qCInfo(lcUi).noquote() << QStringLiteral("[ui] language: %1 (translation installed)").arg(cand);
            return;
        }
        delete t;
    }
    qCInfo(lcUi).noquote() << QStringLiteral("[ui] language: %1 (no translation, English source strings)").arg(code);
}

UiModel::~UiModel()
{
    cancelRescan();              // 退出时后台重扫作废
    //   ★ 退出前的**有界排空**（用户 2026-11-04：幻灯片播放中退出偶发段错误）：
    //     播放中随时有解码线程在跑；进程直接退会让它们撞上库的静态析构。
    //     这里最多等 300ms 让在飞的结果回来（等不到也照样退，不能卡住关窗）。
    if (m_src.vm) {
        m_src.vm->setPlaying(false);
        m_src.vm->shutdownPreviewWork();
        QElapsedTimer drain; drain.start();
        while (m_src.vm->inFlightCount() > 0 && drain.elapsed() < 300) {
            QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
            QThread::msleep(2);
        }
    }
    if (m_idle) m_idle->setActive(false);     // 兜底归还（正常路径由 playingChanged 归还）
    autosaveProgress();          // 退出前补一次（有变化且条件满足才写）
    flushProgressWrites();       // 它走的是异步路 ⇒ 必须等它落地再拆来源
    releaseNow(m_src);
}

// ── 来源的创建 / 释放 ────────────────────────────────────────────────────
void UiModel::releaseNow(Source &s)
{
    // 顺序：**先消费者**。`~ViewerModel` **不 join 工作线程**（只换个记号就走，见它自己的说明）
    //   ⇒ 这里立刻返回，之后才轮到序列。
    delete s.vm;    s.vm = nullptr;
    delete s.seq;   s.seq = nullptr;
}

void UiModel::releaseLater(const Source &s)
{
    if (!s.vm) {
        Source tmp = s;
        releaseNow(tmp);
        return;
    }
    // 序列随旧 viewer 的析构释放：`destroyed` 在 `~ViewerModel`（含 `~QObject`）之后发出。
    //   **不捕获 this**：即使 UiModel 先没了也要释放。
    Sequence *seq = s.seq;
    QObject::connect(s.vm, &QObject::destroyed, [seq] { delete seq; });
    s.vm->deleteLater();      // ★ 不许同步 delete（QML 绑定刚换绑，事件循环还没转到现在）
}

// 换来源 / 退出：先把旧组**同步**拆掉（`~ViewerModel` 只换记号，立刻返回）
void UiModel::dropSource()
{
    //   ★ 运行时序列要销毁了（切来源 / 退出）：先把进度补写一次（用户 2026-11-01）
    if (!m_scanSkips.isEmpty() || m_scanSkipsVisible) {
        m_scanSkips.clear();
        m_scanSkipsVisible = false;
        m_scanSkipsCollected = false;
        emit scanSkipsChanged();
    }
    m_passwordChallengeQueue.clear();
    ++m_passwordAskToken;
    cancelRescan();              // 后台重扫一并作废（不替换）
    autosaveProgress();
    stopTrackingProgress();      // 新来源会重新决定"关不关联"
    if (m_src.vm) m_src.vm->setPlaying(false);
    if (!m_src.vm && !m_src.seq) return;
    Source old = m_src;
    m_src = Source{};
    emit viewerChanged();
    releaseNow(old);
}

// ── 打开来源 ────────────────────────────────────────────────────────────
//   QML 的拖放入口：`drop.urls` 给的是 **file: URL**；只接本地路径（其它 scheme 一律忽略）
void UiModel::openPath(const QUrl &fileUrl)
{
    if (fileUrl.isLocalFile()) {
        openPath(fileUrl.toLocalFile(), -1);
        return;
    }
    if (fileUrl.scheme().isEmpty() && !fileUrl.toString().isEmpty())
        openPath(fileUrl.toString(), -1);      // 容错：调用方直接给了裸路径字符串
}

//   ★ 只有一种来源：**会话来源**（文件夹 / 压缩包 / 文件同一套：建序列 → 看）。
//     · 不写盘：进度与扫描结果都只在内存里（用户 2026-10-31）；
//     · 换来源 ⇒ 旧组同步拆掉（不等工作线程）；
//     · `index` = 调用方显式指定的起始位置（`>= 0` 才用）；**产品 CLI 没有对应开关**，
//       界面入口（拖放 / 打开对话框）一律传 `-1`。
void UiModel::openPath(const QString &path, int index)
{
    if (path.isEmpty()) return;
    //   ★ 2026-11-07（用户报的 bug）：`.prsave` 拖进窗口时被当成"一张图片"进了图片解码链
    //     （拖放走的是 `openPath()`，而 CLI 那条在 `main.cpp` 里另有 `.prsave` 分支 ⇒
    //     只有命令行双击能正确打开进度文件）。这里在**唯一入口**上补同样的分流：
    //     进度文件交给 `openProgress()`，其余（文件夹 / 压缩包 / 图片）照旧。
    //     ⚠️ 判断放在 `dropSource()` **之前**：`openProgress()` 自己会拆旧来源。
    if (path.endsWith(QLatin1String(".prsave"), Qt::CaseInsensitive)) {
        openProgress(path);
        return;
    }
    dropSource();
    m_path = QDir::cleanPath(path);      // ★ 统一形态（去掉尾随 `/`），见 Sequence::absClean
    //   ★ 2026-11-07（用户）：**收藏夹里已有这份来源的存档 ⇒ 直接续读**。
    //     以前打开文件夹一律从第一页开始（收藏夹只影响顶栏那颗星），用户拖回来的文件夹
    //     还得自己翻回去。现在：先按路径算出收藏夹里的存档文件，命中且**新鲜**就
    //     交给 `openProgress()`（它把 rows/位置整份还原，**连扫描都不需要**）。
    //
    //     "新鲜" = 存档里记的 `sourceMtime` 与当前目录/压缩包的 mtime 一致：
    //     目录增删文件会改 mtime ⇒ 存档过期就**不作数**，走正常扫描（否则会拿到
    //     一份和磁盘对不上、甚至指向已删除文件的行表）。
    //     `index >= 0` = 调用方明确指定位置 ⇒ 优先于自动续读（**当前没有调用方这样用**）。
    if (index < 0) {
        const QFileInfo srcInfo(m_path);
        const QString fav = currentFavoritesFile();
        if (!fav.isEmpty() && QFileInfo::exists(fav)) {
            progressfile::Meta meta;
            QString why;
            const bool fresh = progressfile::readMeta(fav, &meta, &why)
                               && meta.sourceMtime == srcInfo.lastModified().toSecsSinceEpoch()
                               && QDir::cleanPath(meta.sourcePath) == m_path
                               && QFileInfo::exists(meta.sourcePath);
            if (fresh) {
                qCInfo(lcUi).noquote()
                    << QStringLiteral("[ui] opening from favorites record (no scan): %1").arg(fav);
                m_sessionNotice.clear();
                openProgress(fav);
                return;
            }
            qCInfo(lcUi).noquote()
                << QStringLiteral("[ui] favorites record ignored (stale or unreadable): %1").arg(fav);
        }
    }
    m_sessionNotice.clear();                  // 换来源 ⇒ 瞬时提示重新计
    setOpenedFromProgress(false);             // 普通来源 ⇒ 收藏功能恢复（星标按收藏夹重新判定）
    buildViewer();
    refreshScanning();
    refreshFavorited();
    if (m_sessionProbe) m_sessionProbe->start();
    //   显式起始位置（`openPath(path, index >= 0)`）：扫描是异步的
    //   ⇒ 先记下来，等条目够了再跳（见 onSequenceChanged）
    m_pendingJump = index;
    if (m_pendingJump >= 0 && m_src.vm && m_src.seq && m_src.seq->count() > m_pendingJump) {
        m_src.vm->jumpNow(m_pendingJump);
        m_pendingJump = -1;
    }
}

void UiModel::buildViewer()
{
    if (m_path.isEmpty()) return;

    m_scanSkips.clear();
    m_scanSkipsVisible = false;
    m_scanSkipsCollected = false;
    emit scanSkipsChanged();

    Source s;
    s.seq = new Sequence;          // 新来源 ⇒ 空密码表（"密码随来源"）
    // ★★ **序列只有一个消费者 = 本类（GUI 线程）**：唤醒 = 序列自带的**发布钩子**
    //   （生产者放完一批 / 写终态时调）⇒ **合并成一次** queued 投递 ⇒ 一次 drain 到空。
    //   ⚠️ 必须**在 `startScan()` 之前**设好（此后生产者只读 ⇒ 无锁读安全）。
    s.seq->setPublishHook([this] {
        if (m_wakeQueued.exchange(true)) return;        // 合并：只投递一次
        QMetaObject::invokeMethod(this, [this] {
            m_wakeQueued.store(false);
            pumpSession();
        }, Qt::QueuedConnection);
    });
    // ★ **建序列只有一条路**：`Sequence::startScan`（目录 / 压缩包 / 单图 / 多页 同一套；
    //   条目里的**磁盘路径 + 容器成员链 + 页号**由它派生 —— 那是解码唯一认识的形态）。
    s.seq->startScan(m_path, m_settings.recurseDepth(), m_settings.scanHidden(),
                     Sequence::ScanOptions{ qint64(m_settings.innerArchiveMaxMb()),
                                                    m_settings.effectiveArchiveCacheDir() });
    // 本类只给 viewer **预取开关**（它不读设置；深度由 viewer 自己按速度/核数算）
    s.vm = new fetch::ViewerModel(m_settings.prefetch(), m_settings.downsampleOnLoad(),
                                  m_idle);
    s.vm->setTileRender(m_settings.tileRender());
    s.vm->setRevealTilesAsTheyArrive(m_settings.revealTilesAsTheyArrive());
    s.vm->setSoftwareBackend(m_softwareBackend);
    s.vm->setPreviewStore(m_previewStore);      // 时间轴预览：位置表归本类，provider 读它
    // 打开 ⇒ 看第 0 条：初始位置默认 0，装序列时就已经判屏（扫描还在跑时由 `loading` 表达）
    installViewer(s);
}

// 换 viewer（**接线只在这里**）：装新组 → emit viewerChanged → 旧组延迟释放
void UiModel::installViewer(Source s, int startIndex, int layout)
{
    //   视图态复位由 viewer 自己在上屏时做（`zoomLocked` 时保留）——不再从上层挂连接。
    // ★ 幻灯片：间隔由上层（设置）下发；到头等瞬时提示由上层转发到 `notify`
    s.vm->setIntervalMs(m_settings.intervalMs());
    connect(s.vm, &fetch::ViewerModel::notice, this, &UiModel::notify);
    //   自动保存的"有变化"：位置或版面变了 ⇒ 下一个间隔点写一次
    connect(s.vm, &fetch::ViewerModel::currentChanged, this, [this] { markProgressDirty(); });
    connect(s.vm, &fetch::ViewerModel::doublePageChanged, this, [this] { markProgressDirty(); });
    //   ★ 条漫（2026-12-09）：切模式 / 滚动都要标脏 —— 否则 30 s 的定时器在
    //     `if (!m_progressDirty) return;` 那里直接返回，模式与偏移永远进不了档。
    connect(s.vm, &fetch::ViewerModel::webtoonChanged, this, [this] { markProgressDirty(); });
    connect(s.vm, &fetch::ViewerModel::webtoonScrollYChanged, this, [this] { markProgressDirty(); });
    //   ★ 加密压缩包（设计 22 §5.3）：解码失败原因是"要密码" ⇒ 弹框（浏览进度文件那条路）
    connect(s.vm, &fetch::ViewerModel::passwordRequired, this,
            [this](quint64 id, bool retry) { onPasswordRequired(id, retry); });
    // ★ 本类与 viewer 之间只剩"**给序列 + 序列变了通知**"：位置 / 预取 / 上屏 / loading
    //   全归 viewer 自己。
    const Source old = m_src;
    m_src = s;
    emit viewerChanged();            // ★ 先让 QML 换绑到新 viewer
    //   ★ 顺序：**先摆好初始状态**（起始位置 / 版面），再装序列 —— 装序列那一刻就按它判屏，
    //     所以不需要"装完再 `jump()`"（用户 2026-11-04）。
    if (m_src.vm) m_src.vm->setStartPosition(startIndex);
    applyViewerDefaults(layout);     // ★ 新建 viewer ⇒ 起一份阅读态（版面可被进度覆盖）
    if (m_src.vm) m_src.vm->setSequence(m_src.seq);
    if (old.vm) releaseLater(old);   // ★ 再让旧组延迟释放
}

// ── 序列 / viewer 的通知（**只在 GUI 线程**）─────────────────────────────
// 会话序列：**本类是唯一消费者** —— 发布钩子唤醒（合并成一次）⇒ 一次 drain 到空 ⇒ 通知
void UiModel::pumpSession()
{
    Sequence *seq = m_src.seq;
    if (!seq) return;
    if (seq->drain()) onSequenceChanged();
    checkPasswordNeeded();
}

// 序列变了（放了新批 / 收尾）⇒ 通知 viewer（序列长进了）
void UiModel::onSequenceChanged()
{
    if (m_src.vm) m_src.vm->sequenceChanged();
    //   显式起始位置的延迟跳转：条目够了就跳一次；扫完了还没到 N 就放弃
    if (m_pendingJump >= 0 && m_src.vm && m_src.seq) {
        if (m_src.seq->count() > m_pendingJump) {
            m_src.vm->jumpNow(m_pendingJump);
            m_pendingJump = -1;
        } else if (m_src.seq->scanFinished()) {
            m_pendingJump = -1;
        }
    }
    refreshScanning();               // 顶栏 spin / 已发现数
}

// ── 打开对话框（**QFileDialog 只在这里**；入口随右键菜单那一批接上）──────────
//   起始目录：**上次成功选过的目录** ⇒ 当前来源的父目录 ⇒ home。
//   （不要每次都从 home 起：home 里若有几十万个文件，KDE 的对话框会先把子目录条目数算一遍，
//     表现就是"打开半天没反应"。会话级记忆，不写设置文件。）
QString UiModel::dialogStartDir() const
{
    if (!m_lastDialogDir.isEmpty()) return m_lastDialogDir;
    if (!m_path.isEmpty()) {
        const QFileInfo fi(m_path);
        return fi.isDir() ? fi.absoluteFilePath() : fi.absolutePath();
    }
    return QDir::homePath();
}

void UiModel::chooseOpenFolder()
{
    const qint64 t0 = QDateTime::currentMSecsSinceEpoch();
    const QString start = dialogStartDir();
    const QString dir = QFileDialog::getExistingDirectory(
        nullptr, tr("Open folder"), start);
    qCDebug(lcUi).noquote() << QStringLiteral("[ui] dialog open folder: %1 ms (start %2)")
                             .arg(QDateTime::currentMSecsSinceEpoch() - t0).arg(start);
    if (dir.isEmpty()) return;
    m_lastDialogDir = QFileInfo(dir).absolutePath();
    openPath(dir);
}

void UiModel::chooseOpenArchive()
{
    const QString filter = tr("Archives (*.zip *.cbz *.rar *.cbr *.7z *.cb7 *.tar *.cbt *.gz *.bz2 *.xz *.zst);;All files (*)");
    const qint64 t0 = QDateTime::currentMSecsSinceEpoch();
    const QString start = dialogStartDir();
    const QString path = QFileDialog::getOpenFileName(
        nullptr, tr("Open archive"), start, filter);
    qCDebug(lcUi).noquote() << QStringLiteral("[ui] dialog open archive: %1 ms (start %2)")
                             .arg(QDateTime::currentMSecsSinceEpoch() - t0).arg(start);
    if (path.isEmpty()) return;
    m_lastDialogDir = QFileInfo(path).absolutePath();
    openPath(path);
}

void UiModel::chooseOpenImage()
{
    //   过滤器 = **本机能解的全部后缀**（`decode::Capabilities`，运行时探测）。
    //   ★ 以前这里是"我们的静态表 ∩ `QImageReader` 的能力"：静态表列了 avif/jxl/heic/
    //     heif/qoi 却在本机解不出（永远只画占位），而 jfif/svgz/xbm/xpm 明明能解却
    //     一个都没列 —— 两个方向都错（2026-11-06 实测）。现在只有一个来源。
    QStringList pats;
    for (const QString &s : imageSuffixes()) pats << QStringLiteral("*.") + s;
    const QString filter = tr("Images (%1);;All files (*)").arg(pats.join(QLatin1Char(' ')));
    const qint64 t0 = QDateTime::currentMSecsSinceEpoch();
    const QString start = dialogStartDir();
    const QString path = QFileDialog::getOpenFileName(
        nullptr, tr("Open image"), start, filter);
    qCDebug(lcUi).noquote() << QStringLiteral("[ui] dialog open image: %1 ms (start %2)")
                             .arg(QDateTime::currentMSecsSinceEpoch() - t0).arg(start);
    if (path.isEmpty()) return;
    m_lastDialogDir = QFileInfo(path).absolutePath();
    openPath(path);
}

// ★ 瞬时提示（**不占位浮层**）：不写入磁盘、不进设置；`seq` 自增让同一条文案也能重新动画
void UiModel::notify(const QString &text)
{
    if (text.isEmpty()) return;
    m_notification = text;
    ++m_notificationSeq;
    qCDebug(lcUi).noquote() << QStringLiteral("[ui] toast: %1").arg(text);
    emit notificationChanged();
}

void UiModel::dismissScanSkips()
{
    if (!m_scanSkipsVisible) return;
    m_scanSkipsVisible = false;
    emit scanSkipsChanged();
}

// ── 幻灯片间隔（值全在 `m_settings`；本类只发通知）─────────────────────────
int UiModel::slideshowIntervalMs() const { return m_settings.intervalMs(); }

void UiModel::setSlideshowIntervalMs(int ms)
{
    const int v = qMax(app::kMinSlideshowIntervalMs, ms);   // 下限的**唯一来源**（appsettings.h）
    const int old = m_settings.intervalMs();
    if (old != v) {
        m_settings.setIntervalMs(v);
        //   ★ 诊断（debug）：全局默认的改动；它**不动**已经打开的 viewer。
        if (lcUi().isDebugEnabled()) {
            qCDebug(lcUi).noquote()
                << QStringLiteral("[ui] slideshow default interval: %1 -> %2 ms (global only; open viewer=%3 ms)")
                       .arg(old).arg(v)
                       .arg(m_src.vm ? m_src.vm->intervalMs() : -1);
        }
    }
    // ★ 这是**全局默认**：只落盘，不动当前 viewer（当前间隔在 `ui.viewer.intervalMs`）
    emit slideshowIntervalMsChanged();
}

void UiModel::stepSlideshowInterval(int dir)
{
    const int cur = m_src.vm ? m_src.vm->intervalMs() : m_settings.intervalMs();
    //   ★ 2026-11-07：走**档位网格**（加减速严格互逆），不再按当前值算步长。
    const int next = qBound(app::kMinSlideshowIntervalMs,
                            app::slideshowNextInterval(cur, dir),
                            app::kMaxSlideshowIntervalMs);
    if (m_src.vm) m_src.vm->setIntervalMs(next);
    else          setSlideshowIntervalMs(next);
}

// ── 全局默认 ───────────────────────────────────────────────────────────
int UiModel::fitMode() const { return m_settings.defaultFitMode(); }

int UiModel::webtoonSpeedPx() const { return m_settings.webtoonSpeedPx(); }

//   条漫滚动速度的加速 / 减速：改的是**当前 viewer 的会话值**（与幻灯片间隔一致）
void UiModel::stepWebtoonSpeed(int dir)
{
    const int cur = m_src.vm ? m_src.vm->webtoonSpeed() : m_settings.webtoonSpeedPx();
    const int next = qBound(app::kMinWebtoonSpeedPx,
                            app::webtoonNextSpeed(cur, dir),
                            app::kMaxWebtoonSpeedPx);
    if (m_src.vm) m_src.vm->setWebtoonSpeed(next);
    else          setWebtoonSpeedPx(next);
}

void UiModel::setWebtoonSpeedPx(int v)
{
    const int q = qBound(app::kMinWebtoonSpeedPx, v, app::kMaxWebtoonSpeedPx);
    if (m_settings.webtoonSpeedPx() == q) return;
    m_settings.setWebtoonSpeedPx(q);
    emit webtoonSpeedPxChanged();
    //   当前 viewer 的**会话值**跟着改（底栏调的是当前这一份）
    if (m_src.vm) m_src.vm->setWebtoonSpeed(q);
}

void UiModel::setFitMode(int m)
{
    m = qBound(0, m, 3);
    if (m_settings.defaultFitMode() == m) return;
    m_settings.setDefaultFitMode(m);
    emit fitModeChanged();
}

int UiModel::defaultLayout() const { return m_settings.defaultLayout(); }

void UiModel::setDefaultLayout(int v)
{
    v = qBound(0, v, 1);
    if (m_settings.defaultLayout() == v) return;
    m_settings.setDefaultLayout(v);
    emit defaultLayoutChanged();
}

int UiModel::defaultLoop() const { return m_settings.defaultLoop(); }

void UiModel::setDefaultLoop(int v)
{
    v = qBound(0, v, 2);
    if (m_settings.defaultLoop() == v) return;
    m_settings.setDefaultLoop(v);
    emit defaultLoopChanged();
}

// 新建 viewer ⇒ 把全局默认下发一次（之后 UI 怎么改都只改 viewer）
void UiModel::applyViewerDefaults(int layout)
{
    fetch::ViewerModel *vm = m_src.vm;
    if (!vm) return;
    vm->setFitMode(m_settings.defaultFitMode());          // 触发一次 applyFit（zoom 由 fit 算）
    vm->setIntervalMs(m_settings.intervalMs());
    vm->setWebtoonSpeed(m_settings.webtoonSpeedPx());
    vm->setDoublePage((layout >= 0 ? layout : m_settings.defaultLayout()) == 1);
    vm->setLoopMode(m_settings.defaultLoop());
    vm->setScaleAlgorithm(m_settings.scaleAlgorithm());
    vm->setOsdVisible(false);                             // OSD 是偶发使用，每次进来默认关
}

// ── UI 形态（会话级）────────────────────────────────────────────────────
void UiModel::setWindowFullscreen(bool on)
{
    if (m_windowFullscreen == on) return;
    m_windowFullscreen = on;
    emit windowFullscreenChanged();
}

//   看不见就停：不推进、不继续解码；重新可见也**不**自动继续（用户按播放才继续）。
//   ★ 是"停止"不是"暂停"：`setPlaying(false)` 本来就不会自己恢复，所以两者在行为上一致，
//     不额外引入状态。
void UiModel::setWindowHidden(bool hidden)
{
    if (!hidden || !m_src.vm) return;
    if (m_src.vm->playing()) m_src.vm->setPlaying(false);
}

void UiModel::setInputFromKeyboard(bool on)
{
    if (m_inputFromKeyboard == on) return;
    m_inputFromKeyboard = on;
    emit inputFromKeyboardChanged();
}

// ── 设置（**值都在本类持有的 `m_settings` 里**；本类只是接口 + 通知）────
int UiModel::themeMode() const { return m_settings.themeMode(); }

void UiModel::setThemeMode(int m)
{
    m = qBound(0, m, 2);
    if (m_settings.themeMode() == m) return;
    m_settings.setThemeMode(m);
    emit themeModeChanged();                 // 跟随系统 / 浅 / 深 —— Theme.qml 自己看
}

bool UiModel::systemDark() const
{
    // Qt 6.5+：跟随系统配色
    return QGuiApplication::styleHints()->colorScheme() == Qt::ColorScheme::Dark;
}

void UiModel::cycleThemeMode()
{
    setThemeMode((themeMode() + 1) % 3);     // 跟随系统 → 浅色 → 深色 → 跟随系统
}

bool UiModel::scanHidden() const { return m_settings.scanHidden(); }

void UiModel::setScanHidden(bool on)
{
    if (m_settings.scanHidden() == on) return;
    m_settings.setScanHidden(on);
    emit scanHiddenChanged();
    //   ★ 扫描参数**只在建序列时用一次** ⇒ 下一次打开来源 / 手动「重新扫描」时生效，
    //     改它不重建（用户 2026-11-03：设置项不该触发 rebuildViewer）。
}

bool UiModel::previewStrip() const { return m_settings.previewStrip(); }

QString UiModel::logLevel() const { return m_settings.logLevel(); }

void UiModel::setLogLevel(const QString &level)
{
    iblog::Level l;
    if (!iblog::levelFromName(level, &l)) return;      // 拼错：忽略（CLI / 界面都给固定选项）
    if (m_settings.logLevel() == iblog::levelName(l)) return;
    m_settings.setLogLevel(iblog::levelName(l));
    iblog::setLevel(l);
    emit logLevelChanged();
}

void UiModel::setPreviewStrip(bool on)
{
    if (m_settings.previewStrip() == on) return;
    m_settings.setPreviewStrip(on);
    emit previewStripChanged();
}

int UiModel::recurseDepth() const { return m_settings.recurseDepth(); }

void UiModel::setRecurseDepth(int v)
{
    v = qBound(1, v, 64);
    if (m_settings.recurseDepth() == v) return;
    m_settings.setRecurseDepth(v);
    emit recurseDepthChanged();
    //   ★ 同上：递归深度只在建序列时用一次 ⇒ 下一次打开来源 / 手动「重新扫描」时生效。
}

bool UiModel::prefetch() const { return m_settings.prefetch(); }

void UiModel::openDiagnosticsFolder()
{
    const QString dir = iblog::diagnosticsDir();
    if (dir.isEmpty() || !QDesktopServices::openUrl(QUrl::fromLocalFile(dir)))
        notify(tr("Cannot open the logs folder"));
}

bool UiModel::diagnostics() const
{
    return m_settings.diagnostics();
}

void UiModel::setDiagnostics(bool on)
{
    if (m_settings.diagnostics() == on) return;
    m_settings.setDiagnostics(on);
    qCInfo(lcUi).noquote() << QStringLiteral("[ui] diagnostics -> %1 (takes effect on next start)")
                                  .arg(on ? QStringLiteral("on") : QStringLiteral("off"));
    emit diagnosticsChanged();
}

void UiModel::setPrefetch(bool on)
{
    if (m_settings.prefetch() == on) return;
    m_settings.setPrefetch(on);
    qCInfo(lcUi).noquote() << QStringLiteral("[ui] prefetch -> %1")
                                  .arg(on ? QStringLiteral("on") : QStringLiteral("off"));
    emit prefetchChanged();
    //   ★ 设置值是全局的、由本类持有；viewer 只**用即时值** ⇒ 直接交给它，
    //     不重建（重建 = 重扫来源，既慢又会把密码表带丢，用户 2026-11-03）。
    if (m_src.vm) m_src.vm->setPrefetchEnabled(on);
}

bool UiModel::downsampleOnLoad() const { return m_settings.downsampleOnLoad(); }

void UiModel::setDownsampleOnLoad(bool on)
{
    if (m_settings.downsampleOnLoad() == on) return;
    m_settings.setDownsampleOnLoad(on);
    qCInfo(lcUi).noquote() << QStringLiteral("[ui] downsample on load -> %1")
                                  .arg(on ? QStringLiteral("on") : QStringLiteral("off"));
    emit downsampleOnLoadChanged();
    //   ★ 与预取一样：viewer 用即时值，不重建（重建 = 重扫来源）。
    //     只影响还没解的条目；已解好的不重解（P1 不做放大重解）。
    if (m_src.vm) m_src.vm->setDownsampleOnLoad(on);
}

bool UiModel::tileRender() const { return m_settings.tileRender(); }

void UiModel::setTileRender(bool on)
{
    if (m_settings.tileRender() == on) return;
    m_settings.setTileRender(on);
    qCInfo(lcUi).noquote() << QStringLiteral("[ui] tile render -> %1")
                                  .arg(on ? QStringLiteral("on") : QStringLiteral("off"));
    emit tileRenderChanged();
    if (m_src.vm) m_src.vm->setTileRender(on);
}

bool UiModel::revealTilesAsTheyArrive() const { return m_settings.revealTilesAsTheyArrive(); }

void UiModel::setRevealTilesAsTheyArrive(bool on)
{
    if (m_settings.revealTilesAsTheyArrive() == on) return;
    m_settings.setRevealTilesAsTheyArrive(on);
    qCInfo(lcUi).noquote() << QStringLiteral("[ui] reveal tiles as they arrive -> %1")
                                  .arg(on ? QStringLiteral("on") : QStringLiteral("off"));
    emit revealTilesAsTheyArriveChanged();
    if (m_src.vm) m_src.vm->setRevealTilesAsTheyArrive(on);
}

int UiModel::innerArchiveMaxMb() const { return m_settings.innerArchiveMaxMb(); }

void UiModel::setInnerArchiveMaxMb(int v)
{
    v = qBound(64, v, 8192);
    if (m_settings.innerArchiveMaxMb() == v) return;
    m_settings.setInnerArchiveMaxMb(v);
    emit innerArchiveMaxMbChanged();
    // ★ v7：**不重建 viewer**（避免无谓的重新扫描）；上限在"下一次展开"生效。
}

QString UiModel::effectiveArchiveCacheDir() const
{
    return m_settings.effectiveArchiveCacheDir();
}

void UiModel::setArchiveCacheDir(const QString &dir)
{
    const QString v = dir.isEmpty() ? QString() : QDir::cleanPath(dir);
    if (m_settings.archiveCacheDir() == v) return;
    m_settings.setArchiveCacheDir(v);
    emit archiveCacheDirChanged();
}

void UiModel::chooseArchiveCacheDirForDraft()
{
    const QString start = m_draft->effectiveArchiveCacheDir();
    const QString dir = QFileDialog::getExistingDirectory(
        nullptr, tr("Choose archive cache folder"), start);
    if (dir.isEmpty()) return;
    m_draft->setArchiveCacheDir(QDir::cleanPath(dir));
}

//   ★ **恢复所有设置为默认值**（2026-11-05 用户要求，设置对话框底部那个按钮）。
//     · 默认值的**唯一来源** = `AppSettings` 的成员初值（这里现场构造一份，不抄数字）；
//     · 逐项调**现有 setter**：写盘、发信号、各自的副作用（语言重装 / 日志级别 / 预取下发给
//       viewer）全都不用重复实现；setter 发现"已经是这个值"会自己 return，不会多写盘；
//     · 阅读进度 / 当前 viewer 的会话态（缩放、平移、位置、循环）**不动** —— 只重置设置。
void UiModel::beginSettingsEdit()
{
    m_draft->loadFrom(m_settings);            // 打开对话框：拿一份拷贝
}

void UiModel::applySettingsEdit()
{
    //   把草稿**逐个走 UiModel 的 setter** 应用：主题 / 语言 / 日志级别 / 预取那些副作用
    //   都挂在这些 setter 上，绕过去就会"值变了但没生效"。
    const AppSettings d = m_draft->values();
    setThemeMode(d.themeMode());
    setSlideshowIntervalMs(d.intervalMs());
    setFitMode(d.defaultFitMode());
    setDefaultLayout(d.defaultLayout());
    setDefaultLoop(d.defaultLoop());
    setScaleAlgorithm(d.scaleAlgorithm());
    setScanHidden(d.scanHidden());
    setPreviewStrip(d.previewStrip());
    setRecurseDepth(d.recurseDepth());
    setPrefetch(d.prefetch());
    setDownsampleOnLoad(d.downsampleOnLoad());
    setTileRender(d.tileRender());
    setRevealTilesAsTheyArrive(d.revealTilesAsTheyArrive());
    setDiagnostics(d.diagnostics());
    setInnerArchiveMaxMb(d.innerArchiveMaxMb());
    setArchiveCacheDir(d.archiveCacheDir());
    setFavoritesDir(d.favoritesDir());
    setLogLevel(d.logLevel());
    setLanguage(d.language());                // 最后：会重装翻译并重算界面
    m_settings.saveNow();                     // 「确定」= 整份写一次
    qCInfo(lcUi).noquote() << QStringLiteral("[ui] settings applied and written");
}

void UiModel::resetSettingsEditToDefaults()
{
    m_draft->resetToDefaults();               // 只重置表单；「确定」才生效/写盘
}

void UiModel::resetSettingsToDefaults()
{
    const AppSettings def;                        // 默认值（成员初值里的那一份）
    setThemeMode(def.themeMode());
    setSlideshowIntervalMs(def.intervalMs());
    setFitMode(def.defaultFitMode());
    setDefaultLayout(def.defaultLayout());
    setDefaultLoop(def.defaultLoop());
    setScaleAlgorithm(def.scaleAlgorithm());
    setPreviewStrip(def.previewStrip());
    setScanHidden(def.scanHidden());
    setRecurseDepth(def.recurseDepth());
    setPrefetch(def.prefetch());
    setDownsampleOnLoad(def.downsampleOnLoad());
    setTileRender(def.tileRender());
    setRevealTilesAsTheyArrive(def.revealTilesAsTheyArrive());
    setDiagnostics(def.diagnostics());
    setInnerArchiveMaxMb(def.innerArchiveMaxMb());
    setArchiveCacheDir(def.archiveCacheDir());
    setFavoritesDir(def.favoritesDir());
    setLogLevel(def.logLevel());
    setLanguage(def.language());                  // 语言最后：会重装翻译并重算界面
    //   * 2026-11-06: "reset to defaults" is destructive, so it writes immediately (the
    //     setters no longer write). One whole-file write, not fourteen.
    m_settings.saveNow();
    qCInfo(lcUi).noquote() << QStringLiteral("[ui] settings reset to defaults (written)");
}

// ── 图像（缩放）：唯一选项 = 算法 ──────────────────────────────────────────
QString UiModel::scaleAlgorithm() const { return m_settings.scaleAlgorithm(); }

void UiModel::setScaleAlgorithm(const QString &v)
{
    // 不认识的值一律回默认（lanczos3）：宁可"没改成"，也不要留下一个渲染不出的键
    const gpuscale::Algorithm a = gpuscale::algorithmFromKey(v);
    const QString key = QLatin1String(gpuscale::algorithmKey(a));
    if (m_settings.scaleAlgorithm() == key) return;
    m_settings.setScaleAlgorithm(key);
    emit scaleAlgorithmChanged();
}

void UiModel::setSoftwareBackend(bool on)
{
    if (m_softwareBackend == on) return;
    m_softwareBackend = on;
    if (m_src.vm) m_src.vm->setSoftwareBackend(on);
    emit softwareBackendChanged();
}

// ══ 加密压缩包（2026-11-03）：密码表住在 `Sequence` 里（**密码随来源**）══════════
//   · key = 容器**绝对路径**（外层 = 源路径；嵌套 = `源!/成员链`）；
//   · 本类只留**弹框瞬态**：正在问哪个 key / 错误文案 / 可见性；
//   · "本次会话新输入、尚未保存"由序列的 `m_enteredUnsaved` 管，保存进度时问一次。
bool UiModel::hasUnsavedPasswords() const
{
    return m_src.seq && m_src.seq->hasUnsavedPasswords();
}

//   弹框里显示"哪个文件要密码"：**相对来源的路径**（用户 2026-11-03，便于定位具体文件）。
//     · 文件夹来源 ⇒ 相对路径（`vol12/a.zip`）；
//     · 压缩包来源 ⇒ 归档内的成员链（`inner.zip` / `a.zip!/b.zip`）；
//     · 要密码的就是来源本身 ⇒ 只给文件名。
//   界面按宽度**中间省略**（头尾信息量最大）。
QString UiModel::passwordPromptLabel(const QString &key) const
{
    const QString root = QDir::cleanPath(QFileInfo(m_path).absoluteFilePath());
    if (root.isEmpty() || key.isEmpty()) return key;
    if (key == root) return QFileInfo(m_path).fileName();
    if (key.startsWith(root + QLatin1String("!/")))
        return key.mid(root.size() + 2);
    if (key.startsWith(root + QLatin1Char('/')))
        return key.mid(root.size() + 1);
    return key;
}

//   这次扫描卡在密码上 ⇒ 让 QML 弹框（同一个包已经在问的话不重复发通知）
void UiModel::checkPasswordNeeded()
{
    //   ★ 谁卡住就问谁：会话序列（打开来源 / 解码）或后台「重新扫描」那条。
    Sequence *owner = nullptr;
    QString key;
    if (m_src.seq) {
        key = m_src.seq->passwordNeeded();
        if (!key.isEmpty()) owner = m_src.seq;
    }
    if (!owner && m_rescanSeq) {
        key = m_rescanSeq->passwordNeeded();
        if (!key.isEmpty()) owner = m_rescanSeq;
    }
    if (!owner || key == m_pendingPasswordKey) return;

    m_pendingPasswordDecode = false;     // 扫描期
    m_pendingPasswordRequestId = 0;
    m_pendingPasswordKey = key;
    m_passwordOwner = owner;
    m_passwordPromptCanSave = false;      // 扫描期还没有关联进度文件 ⇒ 没地方存
    m_passwordPromptSaveDefault = false;
    const QString shown = passwordPromptLabel(key);
    m_passwordPromptPath = shown;
    //   试过才说"密码不正确"（第一次问的时候不能吓人）
    //   ★ 判据只有一条：**这个容器表里已经有密码、却还被追问** ⇒ 那个密码是错的。
    //     第一次问（表里没密码 / 只剩 sticky 候选）不吓人。
    m_passwordPromptError = owner->passwordToTry(key).isEmpty() ? QString() : tr("Wrong password");
    qCInfo(lcUi).noquote() << QStringLiteral("[ui] password required: %1").arg(shown);
    emit passwordPromptChanged();
}

void UiModel::submitPassword(const QString &pw, bool reuseForSubsequent, bool saveToFile)
{
    const QString key = m_pendingPasswordKey;
    if (key.isEmpty() || pw.isEmpty()) return;
    Sequence *owner = m_passwordOwner;
    m_passwordOwner = nullptr;
    //   ★ 后台「重新扫描」那条序列问的 ⇒ 写回它、重启它（不碰当前会话序列）
    if (m_rescanSeq && owner != m_rescanSeq && m_rescanSeq->passwordNeeded() == key) {
        //   取消的是"会话那条"问的框，但后台重扫也在等同一个包 ⇒ 一并放弃重扫
        delete m_rescanSeq;
        m_rescanSeq = nullptr;
        refreshScanning();
    }
    if (owner && owner == m_rescanSeq) {
        owner->notePasswordEntered(key, pw);
        if (reuseForSubsequent) owner->setPasswordDefault(pw);
        m_pendingPasswordDecode = false;
        m_pendingPasswordRequestId = 0;
        m_pendingPasswordKey.clear();
        m_passwordPromptPath.clear();
        m_passwordPromptError.clear();
        emit passwordPromptChanged();
        owner->startScan(m_path, m_settings.recurseDepth(), m_settings.scanHidden(),
                         Sequence::ScanOptions{ qint64(m_settings.innerArchiveMaxMb()),
                                                    m_settings.effectiveArchiveCacheDir() });
        qCInfo(lcUi).noquote() << QStringLiteral("[ui] password submitted (rescan restarted)");
        return;
    }
    if (m_src.seq) {
        //   ★ 密码表住在序列里（随来源）；解码期不重扫，`syncItemPasswords()` 从这里回填。
        m_src.seq->notePasswordEntered(key, pw);
        if (reuseForSubsequent) m_src.seq->setPasswordDefault(pw);
    }
    //   ★ 同一个来源的两条序列（会话 + 后台重扫）同时等同一个容器的密码 ⇒ 共享这份输入，
    //     否则重扫会一直停在"等密码"。来源没变 ⇒ 密码随来源走，只此一处共享。
    if (m_rescanSeq && m_rescanSeq->passwordNeeded() == key) {
        m_rescanSeq->notePasswordEntered(key, pw);
        if (reuseForSubsequent) m_rescanSeq->setPasswordDefault(pw);
        m_rescanSeq->startScan(m_path, m_settings.recurseDepth(), m_settings.scanHidden(),
                               Sequence::ScanOptions{ qint64(m_settings.innerArchiveMaxMb()),
                                                    m_settings.effectiveArchiveCacheDir() });
    }
    const bool decodeTime = m_pendingPasswordDecode;
    const quint64 requestId = m_pendingPasswordRequestId;
    m_pendingPasswordDecode = false;
    m_pendingPasswordRequestId = 0;
    m_pendingPasswordKey.clear();
    m_passwordPromptPath.clear();
    m_passwordPromptError.clear();
    m_passwordPromptCanSave = false;
    m_passwordPromptSaveDefault = false;
    emit passwordPromptChanged();
    if (decodeTime && requestId != 0 && m_src.seq && m_src.vm) {
        //   ★ 解码期（浏览进度文件）：只重填密码 + **重取这一条**（不重扫、不关来源）
        m_src.seq->syncItemPasswords();
        //   ★ 同一个容器作用域里等待中的活跃请求由模块一起恢复。
        m_src.vm->supplyPassword(requestId, pw);
        //   ★ 勾了"保存密码" ⇒ **立刻写进关联的进度文件**（这条路没有别的保存入口）
        if (saveToFile && !m_progressFile.isEmpty()) {
            const bool ok = writeProgress(m_progressFile, /*quiet=*/true, /*savePasswords=*/true);
            qCInfo(lcUi).noquote() << QStringLiteral("[ui] password saved to progress file: %1")
                                      .arg(ok ? QStringLiteral("ok") : QStringLiteral("failed"));
        }
        qCInfo(lcUi).noquote() << QStringLiteral("[ui] password submitted (retrying one item)");
        schedulePasswordQueue();
        return;
    }
    qCInfo(lcUi).noquote() << QStringLiteral("[ui] password submitted (retrying scan)");
    //   ★ **同一个序列对象**再扫一次（`startScan` 自己先 join + 重置行）；
    //     不新建序列 ⇒ 密码表（在序列里）自然带着，不必拷贝。
    restartScan();
    schedulePasswordQueue();
}

//   同一个来源重扫（提交密码后）：复用当前 `Sequence`，只把 viewer 的槽位/坏因复位
void UiModel::restartScan()
{
    if (!m_src.seq) return;
    m_src.seq->startScan(m_path, m_settings.recurseDepth(), m_settings.scanHidden(),
                         Sequence::ScanOptions{ qint64(m_settings.innerArchiveMaxMb()),
                                                    m_settings.effectiveArchiveCacheDir() });
    if (m_src.vm) m_src.vm->setSequence(m_src.seq);      // 槽位 / 坏因 / 位置复位
    m_pendingJump = -1;
    if (m_sessionProbe) m_sessionProbe->start();
    refreshScanning();
}

void UiModel::cancelPassword()
{
    if (m_pendingPasswordKey.isEmpty()) return;
    const QString key = m_pendingPasswordKey;
    const bool decodeTime = m_pendingPasswordDecode;
    const quint64 requestId = m_pendingPasswordRequestId;
    Sequence *owner = m_passwordOwner;
    m_passwordOwner = nullptr;
    m_pendingPasswordDecode = false;
    m_pendingPasswordRequestId = 0;
    m_pendingPasswordKey.clear();
    m_passwordPromptPath.clear();
    m_passwordPromptError.clear();
    m_passwordPromptCanSave = false;
    m_passwordPromptSaveDefault = false;
    emit passwordPromptChanged();
    if (owner && owner == m_rescanSeq) {
        //   ★ 后台「重新扫描」问的不想答 ⇒ 放弃这次重扫，**当前画面不动**
        owner->declinePassword(key);
        delete m_rescanSeq;
        m_rescanSeq = nullptr;
        refreshScanning();
        qCInfo(lcUi).noquote() << QStringLiteral("[ui] password cancelled; rescan abandoned");
        return;
    }
    if (decodeTime) {
        //   ★ 浏览进度文件时取消 ⇒ 只记"别再问"，**不关来源**（用户还在看图）
        if (m_src.seq) m_src.seq->declinePassword(key);
        //   模块把该作用域里等待中的活跃请求降级成"缺"并由状态事件重判。
        if (m_src.vm && requestId != 0) m_src.vm->declinePassword(requestId);
        qCInfo(lcUi).noquote() << QStringLiteral("[ui] password cancelled (item stays unreadable)");
        schedulePasswordQueue();
        return;
    }
    qCInfo(lcUi).noquote() << QStringLiteral("[ui] password cancelled; source closed");
    dropSource();                       // 扫描期取消 ⇒ 中止本次打开（不留残缺序列）
}

//   ★ 解码期挑战：浏览进度文件时，模块按容器作用域发一次密码挑战。
void UiModel::onPasswordRequired(quint64 requestId, bool retry)
{
    if (requestId == 0 || !m_src.seq || !m_src.vm) return;
    const QString key = m_src.vm->passwordScopeKey(requestId);
    if (key.isEmpty()) return;
    //   同一作用域的重试只替换队列里的 retry 状态；不同作用域全部保留，
    //   否则双幅/同一屏两个加密容器时，先到的那个 challenge 会被静默丢掉。
    for (auto &entry : m_passwordChallengeQueue) {
        if (m_src.vm->passwordScopeKey(entry.first) == key) {
            entry = { requestId, retry };
            schedulePasswordQueue();
            return;
        }
    }
    if (key == m_pendingPasswordKey) return;   // 这个包已经在弹框
    m_passwordChallengeQueue.append({ requestId, retry });
    schedulePasswordQueue();
}

void UiModel::schedulePasswordQueue()
{
    if (m_passwordChallengeQueue.isEmpty()) return;
    //   延迟一拍：打开进度文件时窗口会先落 0、再跳到链位置，瞬态那屏也可能"空着等密码"。
    const int token = ++m_passwordAskToken;
    QTimer::singleShot(300, this, [this, token] {
        if (token != m_passwordAskToken) return;
        processPasswordQueue();
    });
}

void UiModel::processPasswordQueue()
{
    if (!m_src.vm || !m_src.seq) return;
    if (!m_pendingPasswordKey.isEmpty()) return;       // 当前弹框关闭后由 submit/cancel 再调度
    if (!m_src.vm->screenNeedsPassword()) {
        m_passwordChallengeQueue.clear();
        return;
    }
    while (!m_passwordChallengeQueue.isEmpty()) {
        const auto entry = m_passwordChallengeQueue.takeFirst();
        const QString key = m_src.vm->passwordScopeKey(entry.first);
        if (key.isEmpty() || m_src.seq->isPasswordDeclined(key)) continue;
        askPasswordNow(entry.first, entry.second);
        return;
    }
}

//   真正弹框（延迟复核通过之后）
void UiModel::askPasswordNow(quint64 requestId, bool retry)
{
    if (requestId == 0 || !m_src.seq || !m_src.vm) return;
    const QString key = m_src.vm->passwordScopeKey(requestId);
    if (key.isEmpty()) return;
    if (m_src.seq->isPasswordDeclined(key)) return;  // 本次会话取消过 ⇒ 不再问
    if (key == m_pendingPasswordKey) return;         // 已经在问同一个包

    m_passwordOwner = nullptr;
    m_pendingPasswordDecode = true;
    m_pendingPasswordRequestId = requestId;
    m_pendingPasswordKey = key;
    //   ★ 打开进度文件 / 收藏这条路**没有"保存进度"入口**（用户 2026-11-03）⇒ 在密码框里给一个
    //     "保存密码"勾选：能写文件（有关联的进度文件）才给。
    //   ★ 默认值（用户 2026-11-03 改定）：
    //     · 文件里**没存过** ⇒ **不勾**（不替用户做主，他想存自己勾）；
    //     · 文件里**已经存过**（密码错了才又弹）⇒ **勾上**（沿用他原先"要保存"的选择）。
    m_passwordPromptCanSave = !m_progressFile.isEmpty();
    m_passwordPromptSaveDefault = m_passwordPromptCanSave && m_src.seq->isPasswordSaved(key);
    const QString shown = passwordPromptLabel(key);
    m_passwordPromptPath = shown;
    //   ★ 模块的 retry = 上次提交的密码没解开；第一次问且表里没有可用密码时不吓人。
    m_passwordPromptError = retry ? tr("Wrong password")
                                  : (m_src.seq->passwordToTry(key).isEmpty()
                                         ? QString() : tr("Wrong password"));
    qCInfo(lcUi).noquote() << QStringLiteral("[ui] password required (while browsing): %1").arg(shown);
    emit passwordPromptChanged();
}

// ══ 收藏夹 / 进度文件（设计 20）═════════════════════════════════════════════
QString UiModel::favoritesDir() const
{
    QString dir = m_settings.favoritesDir();
    if (dir.isEmpty())
        dir = QFileInfo(m_settings.filePath()).absolutePath() + QStringLiteral("/favorites");
    return QDir::cleanPath(dir);
}

void UiModel::setFavoritesDir(const QString &dir)
{
    const QString v = QDir::cleanPath(dir);
    if (favoritesDir() == v)
        return;
    m_settings.setFavoritesDir(v);
    emit favoritesDirChanged();
    if (m_favorites) m_favorites->setDirectory(favoritesDir());
    refreshFavorited();                 // 换了目录 ⇒ "已收藏"的判断跟着变
}

//   本次启动探到的能力表（设置 → 解码支持）：
//   一个后缀可能被多个 provider 认领（链条），这里**每个后缀一行**，provider 取 rank 最靠前的那个
//   （= 真正会用它解码的那个），其余只进 detail 的日志，不再刷屏。
QVariantList UiModel::decodeProviders() const
{
    QVariantList rows;
    const QList<decode::Report> reports = decode::Capabilities::instance().report();
    for (const decode::Report &r : reports) {
        QVariantMap row;
        row.insert(QStringLiteral("name"), r.name);
        row.insert(QStringLiteral("available"), r.available);
        row.insert(QStringLiteral("suffixCount"), r.suffixes.size());
        row.insert(QStringLiteral("component"), r.component);
        rows.append(row);
    }
    return rows;
}

QVariantList UiModel::decodeSupport() const
{
    const decode::Capabilities &caps = decode::Capabilities::instance();
    const QList<decode::Report> reports = caps.report();
    QHash<QString, QString> componentOf;       // provider id -> 具体组件（.so/.dll/exe）
    for (const decode::Report &r : reports)
        componentOf.insert(r.name, r.component);

    QVariantList rows;
    const QHash<QString, QStringList> owners = caps.owners();
    QStringList suffixes = caps.suffixes();
    suffixes.sort();
    for (const QString &sfx : suffixes) {
        const QStringList who = owners.value(sfx);
        const QString provider = who.isEmpty() ? QString() : who.first();
        QVariantMap row;
        row.insert(QStringLiteral("suffix"), sfx);
        row.insert(QStringLiteral("provider"), provider);
        row.insert(QStringLiteral("component"), componentOf.value(provider));
        row.insert(QStringLiteral("builtin"), provider == QLatin1String("qt"));
        rows.append(row);
    }
    return rows;
}

//   生效的收藏路径（设置里存空 = 用默认目录；界面要显示**实际**路径，不能是空串）
QString UiModel::effectiveFavoritesDir() const
{
    return favoritesDir();
}

//   设置对话框里的「更改…」：**只改草稿**，等「确定」才生效（与草稿模型一致）
void UiModel::chooseFavoritesDirForDraft()
{
    const QString start = m_draft->favoritesDir().isEmpty() ? favoritesDir()
                                                            : m_draft->favoritesDir();
    const QString dir = QFileDialog::getExistingDirectory(
        nullptr, tr("Choose favorites folder"), start);
    if (dir.isEmpty())
        return;                       //   用户取消 ⇒ 草稿不动
    m_draft->setFavoritesDir(QDir::cleanPath(dir));
}

void UiModel::chooseFavoritesDir()
{
    const QString dir = QFileDialog::getExistingDirectory(
        nullptr, tr("Choose favorites folder"), favoritesDir());
    if (dir.isEmpty())
        return;
    setFavoritesDir(dir);
}

bool UiModel::scanning() const
{
    if (m_rescanSeq) return true;                       // 后台重扫也算"在扫"
    return m_src.seq && !m_src.seq->scanFinished();
}

int UiModel::discoveredCount() const
{
    if (m_rescanSeq) return m_rescanSeq->discoveredCount();
    return m_src.seq ? m_src.seq->discoveredCount() : 0;
}

void UiModel::setWindow(QWindow *window)
{
    if (m_idle) m_idle->setWindow(window);
}

void UiModel::refreshScanning()
{
    const bool now = scanning();
    const int  n = discoveredCount();
    //   扫描时长 ≥ 10 s 才弹完成提示（用户 2026-11-02）：小目录瞬间扫完，弹 toast 只是噪音。
    if (now && !m_scanning) {
        m_scanStartedMs = QDateTime::currentMSecsSinceEpoch();
        m_scanSkipsCollected = false;
        if (!m_scanSkips.isEmpty() || m_scanSkipsVisible) {
            m_scanSkips.clear();
            m_scanSkipsVisible = false;
            emit scanSkipsChanged();
        }
    } else if (!now && m_scanning && m_scanStartedMs > 0) {
        const qint64 ms = QDateTime::currentMSecsSinceEpoch() - m_scanStartedMs;
        m_scanStartedMs = 0;
        const qint64 threshold = kScanToastMinMs;
        if (ms >= threshold)
            notify(tr("Scan finished: %1 files").arg(m_src.seq ? m_src.seq->count() : 0));
    }
    //   即使扫描在第一次刷新前就结束，也要收一次（快扫不能漏驻留提示）。
    if (m_src.seq && m_src.seq->scanFinished() && !m_scanSkipsCollected) {
        m_scanSkipsCollected = true;
        const QVector<Sequence::ScanSkip> skips = m_src.seq->scanSkips();
        QVariantList rows;
        for (const Sequence::ScanSkip &s : skips) {
            QVariantMap row;
            row.insert(QStringLiteral("path"), s.path);
            row.insert(QStringLiteral("reason"),
                       s.reason == QLatin1String("recursion-depth")
                           ? tr("Recursion depth limit")
                           : (s.reason == QLatin1String("inner-depth")
                                  ? tr("Inner package depth limit")
                                  : (s.reason == QLatin1String("inner-size")
                                         ? tr("Inner package size limit")
                                         : s.reason)));
            row.insert(QStringLiteral("detail"), s.detail);
            rows.append(row);
        }
        m_scanSkips = rows;
        m_scanSkipsVisible = !rows.isEmpty();
        emit scanSkipsChanged();
    }
    //   被用户停下的扫描 = **不完整**（ScanStoped；ScanStoped 也算 scanFinished）
    const bool incomplete = m_src.seq && m_src.seq->state() == Sequence::State::ScanStoped;
    const bool canRescan = canRescanNow();
    if (now != m_scanning || n != m_discovered || canRescan != m_canRescan) {
        m_scanning = now;
        m_discovered = n;
        m_canRescan = canRescan;
        emit scanningChanged();
    }
    if (incomplete != m_scanIncomplete) {
        m_scanIncomplete = incomplete;
        emit scanIncompleteChanged();
    }
}

bool UiModel::canRescan() const { return m_canRescan; }

//   内部用的实时判断（`m_canRescan` 只是缓存给 QML 的那份）
bool UiModel::canRescanNow() const
{
    if (!m_src.seq || !m_src.vm || m_path.isEmpty())
        return false;
    if (scanning())
        return false;
    const QFileInfo fi(m_path);
    return fi.isDir() || ArchiveSource::isArchive(m_path);
}

//   重新扫描当前来源（右键菜单）：**后台单开一条序列**，扫完再替换当前浏览的
void UiModel::rescanSource()
{
    startRescan();
}

void UiModel::startRescan()
{
    if (m_path.isEmpty() || m_rescanSeq || !m_src.vm || !m_src.seq)
        return;
    if (!m_src.seq->scanFinished()) {      // 当前这条还在扫 ⇒ 先别再来一条
        notify(tr("Scanning; try again when it finishes"));
        return;
    }
    if (!canRescanNow())
        return;

    //   记下当前位置（**链 + 页号**，不是下标：扫完条目集合可能变）
    const int cursor = m_src.vm->cursor();
    m_rescanChain = m_src.seq->chainAt(cursor);
    m_rescanPage = m_src.seq->pageAt(cursor);

    m_rescanSeq = new Sequence;
    //   与会话序列同一套唤醒：生产者放完一批 / 写终态 ⇒ 合并成一次 queued 投递
    //   ★ 重扫 = 同一个来源的另一次扫描 ⇒ 来源已知的密码跟着表走（不再重复问）
    m_rescanSeq->copyPasswordStateFrom(*m_src.seq);
    m_rescanSeq->setPublishHook([this] {
        if (m_rescanQueued.exchange(true)) return;
        QMetaObject::invokeMethod(this, [this] {
            m_rescanQueued.store(false);
            onRescanChanged();
        }, Qt::QueuedConnection);
    });
    m_rescanSeq->startScan(m_path, m_settings.recurseDepth(), m_settings.scanHidden(),
                           Sequence::ScanOptions{ qint64(m_settings.innerArchiveMaxMb()),
                                                    m_settings.effectiveArchiveCacheDir() });
    qCInfo(lcUi).noquote() << QStringLiteral("[ui] rescan started: %1").arg(m_path);
    refreshScanning();
}

//   后台重扫的消费点（GUI 线程；合并投递）：drain 到空，**扫完才替换**
void UiModel::onRescanChanged()
{
    if (!m_rescanSeq)
        return;
    m_rescanSeq->drain();
    if (!m_rescanSeq->scanFinished()) {
        refreshScanning();                 // spin 的"已发现 N"
        return;
    }
    if (!m_rescanSeq->passwordNeeded().isEmpty()) {
        //   ★ 重扫卡在密码上 ⇒ **先别替换**（否则等于把这次重扫当"没扫到"），
        //     保留这条序列，等用户输密码后重启它（设计 22 §5.1）。
        checkPasswordNeeded();
        return;
    }
    applyRescan();
}

void UiModel::applyRescan()
{
    Sequence *fresh = m_rescanSeq;
    m_rescanSeq = nullptr;
    if (!fresh)
        return;
    if (!m_src.vm || !m_src.seq) {
        delete fresh;
        refreshScanning();
        return;
    }
    if (fresh->count() <= 0) {
        //   一条都没有（源不在了 / 打不开）⇒ **保留原来的**，不把画面变空
        const QString why = fresh->unsupportedReason();
        delete fresh;
        notify(why.isEmpty() ? tr("Rescan found nothing; keeping the previous result")
                             : why);
        refreshScanning();
        return;
    }

    Sequence *old = m_src.seq;
    m_src.seq = fresh;
    m_scanSkipsCollected = false;          // 重扫结果要重新收一次限制跳过表
    m_src.vm->setSequence(fresh);          // 位置归零 + 清槽（版面/缩放/循环保持）
    const int idx = m_rescanChain.isEmpty()
                        ? -1
                        : fresh->indexOfChain(m_rescanChain, m_rescanPage);
    m_src.vm->jumpNow(idx >= 0 ? idx : 0);
    delete old;                            // 旧序列已不被 viewer 引用
    qCInfo(lcUi).noquote() << QStringLiteral("[ui] rescan finished, sequence replaced: %1 items, cursor %2")
                             .arg(fresh->count()).arg(qMax(0, idx));
    m_rescanChain.clear();
    markProgressDirty();                   // 内容可能变了 ⇒ 让自动保存按新 rows 更新
    refreshFavorited();
    refreshScanning();
}

//   作废：停止 + 析构，**不做替换**（取消 / 退出时走这里）
void UiModel::cancelRescan()
{
    if (!m_rescanSeq)
        return;
    Sequence *s = m_rescanSeq;
    m_rescanSeq = nullptr;
    s->requestStop();
    delete s;                              // 析构里 join 生产者（已置停止位，通常立刻退出）
    m_rescanChain.clear();
    qCInfo(lcUi).noquote() << QStringLiteral("[ui] rescan cancelled");
    refreshScanning();
}


// ══ 收藏夹 / 进度文件（设计 20）═════════════════════════════════════════════
//   当前来源在收藏夹里对应的文件（空 = 没来源 / 来源不是文件夹或压缩包）
QString UiModel::currentFavoritesFile() const
{
    if (m_path.isEmpty())
        return QString();
    const QFileInfo fi(m_path);
    if (!fi.isDir() && !ArchiveSource::isArchive(m_path))
        return QString();               // 单张图没有"进度"可说
    return favoritesDir() + QLatin1Char('/')
           + progressfile::fileNameFor(progressfile::titleOf(m_path), m_path);
}

void UiModel::refreshFavorited()
{
    //   ★ 2026-11-07（用户）：从**另一份**进度存档打开时一律显示"未收藏" —— 那份存档与收藏夹里
    //     的记录同源不同进度，此时 ★ 禁用（见 `favoriteDisabled`），所以状态也必须是"未收藏"。
    const QString file = currentFavoritesFile();
    const bool now = !m_openedFromProgress && !file.isEmpty() && QFileInfo::exists(file);
    if (now == m_sourceFavorited)
        return;
    m_sourceFavorited = now;
    emit sourceFavoritedChanged();
}

//   进入/离开"从存档打开"这个状态（唯一改动点，保证两件事同步：禁用标志 + 星标状态）
void UiModel::setOpenedFromProgress(bool on)
{
    if (m_openedFromProgress == on)
        return;
    m_openedFromProgress = on;
    emit favoriteDisabledChanged();
    refreshFavorited();
}

//   把当前来源写成 filePath。**元数据里所有"进度相关"的字段都按**当前浏览状态**取**
//   —— 位置（label 链 + 页号）、第 N 条 / 共 M 条、版面（单/双）；不用任何缓存值。
bool UiModel::writeProgress(const QString &filePath, bool quiet, bool savePasswords, bool async)
{
    //   * 只读模式只锁"当前关联的那一份"；另存 / 收藏写的是别的路径，照常（各自过锁）。
    if (m_progressReadOnly && filePath == m_progressFile) {
        if (!quiet) notify(tr("Opened read-only: another window is using this progress file"));
        return false;
    }
    if (!m_src.seq || !m_src.vm) {
        if (!quiet) notify(tr("No source is open"));
        return false;
    }
    if (!m_src.seq->scanFinished()) {
        //   只有**扫描完**的才能收藏（用户 2026-10-31）—— 点的时候会先弹框告知，这里是兜底
        if (!quiet) notify(tr("Scan not finished; wait for it before saving"));
        return false;
    }
    const QFileInfo fi(m_path);
    const bool isDir = fi.isDir();
    if (!isDir && !ArchiveSource::isArchive(m_path)) {
        if (!quiet) notify(tr("Only folders and archives can save progress"));
        return false;
    }

    m_src.seq->drain();                 // 收尾那一批可能还没取（保证 rows 完整）

    const int cursor = m_src.vm->cursor();

    progressfile::Data d;
    d.meta.savedAt = QDateTime::currentSecsSinceEpoch();
    d.meta.title = progressfile::titleOf(m_path);
    d.meta.sourcePath = QDir::cleanPath(fi.absoluteFilePath());   // ★ 统一形态（见 Sequence::absClean）
    d.meta.sourceKind = isDir ? Sequence::Kind::Folder : Sequence::Kind::Archive;
    d.meta.sourceMtime = fi.lastModified().toSecsSinceEpoch();
    d.meta.hidden = m_settings.scanHidden();
    d.meta.depth = m_settings.recurseDepth();
    d.meta.innerArchiveMaxMb = m_settings.innerArchiveMaxMb();
    //   ★ 进度相关：全部取**当前浏览状态**
    d.meta.layout = m_src.vm->doublePage() ? 1 : 0;
    //   条漫（2026-12-08）：记**模式 + 条目内源像素偏移**（恢复能精确到行）
    d.meta.mode = m_src.vm->webtoon() ? 1 : 0;
    d.meta.offset = d.meta.mode ? qRound64(m_src.vm->webtoonItemOffsetPx()) : 0;
    d.meta.chain = m_src.seq->chainAt(cursor);
    d.meta.page = m_src.seq->pageAt(cursor);
    d.meta.done = cursor + 1;
    d.meta.total = m_src.seq->count();
    d.rows = m_src.seq->rows();
    //   ★ 加密压缩包（2026-11-03）：密码**按容器条目**写进行里（明文，用户已确认）。
    //     · 已经保存过的（`Sequence::isPasswordSaved`）⇒ 每次都写（自动保存不能把密码弄丢）；
    //     · 本次会话新输入的 ⇒ **只有用户同意**（`savePasswords`）才写。
    //   ★ 源本身是加密容器（根压缩包没有行）⇒ 密码写在元数据段
    //   ★ 密码只有**两个载体**（用户 2026-11-03 定的更简形态）：
    //     ① **来源默认密码**（= 弹框里「后续压缩包使用相同密码」）⇒ 元数据段一行，管所有容器；
    //     ② **按容器的例外**（这个包用了别的密码）⇒ 那一行自己的属性。
    //     ⇒ 不需要"把同一个密码复制到每个容器行"：那样会越存越长，还会给没加密的包塞密码。
    {
        const QString rootKey = m_src.seq->rootIsArchive()
                                    ? QDir::cleanPath(QFileInfo(m_path).absoluteFilePath()) : QString();
        const bool rootKnown = !rootKey.isEmpty() && m_src.seq->hasStoredPassword(rootKey);
        const QString def = m_src.seq->passwordDefault();
        if (rootKnown && (m_src.seq->isPasswordSaved(rootKey) || savePasswords))
            d.meta.sourcePassword = m_src.seq->passwordToTry(rootKey);   // 根容器自己的密码优先
        else if (!def.isEmpty() && (savePasswords || m_src.seq->isPasswordDefaultSaved()))
            d.meta.sourcePassword = def;                                  // 来源默认密码
    }
    for (const auto &row : m_src.seq->containerRows()) {   // 只写"例外"
        const QString &key = row.second;
        if (!m_src.seq->hasStoredPassword(key)) continue;
        if (!m_src.seq->isPasswordSaved(key) && !savePasswords) continue;
        //   和来源默认密码相同的**不写**（默认已经管它了）⇒ 文件里只留真正的例外
        if (m_src.seq->passwordToTry(key) == m_src.seq->passwordDefault()) continue;
        if (row.first >= 0 && row.first < d.rows.size())
            d.rows[row.first].password = m_src.seq->passwordToTry(key);
    }

    //   ★★ 写盘分两条路（2026-12-10）：
    //     · 显式保存（收藏 / 另存 / 提交密码 / 退出）**同步** —— 调用方紧接着要用结果；
    //     · 自动保存**异步** —— 30 秒一次的 2685 行写盘会挡住 GUI 线程 28–132 ms，
    //       正好落在高速滚动的帧里。挪到一条独立线程（`QThreadPool` 上限 1 ⇒ 串行）。
    if (async) {
        //   快照已经取好了：之后的变化会重新把 dirty 打上
        m_progressDirty = false;
        if (m_writeBusy) {                       // 在飞 ⇒ 合并成"写完再拍一次最新的"
            m_writePending = true;
            m_pendingPath = filePath;
            m_pendingQuiet = quiet;
            m_pendingSavePasswords = savePasswords;
            return true;
        }
        if (!m_writePool) {
            m_writePool = new QThreadPool(this);
            m_writePool->setMaxThreadCount(1);
            m_writeWatch = new QFutureWatcher<QPair<bool, QString>>(this);
            connect(m_writeWatch, &QFutureWatcher<QPair<bool, QString>>::finished,
                    this, &UiModel::finishProgressWrite);
        }
        m_writeBusy = true;
        m_writingMeta = d.meta;
        m_writingRows = d.rows.size();
        m_writingPath = filePath;
        m_writingSavePasswords = savePasswords;
        m_writeClock.start();
        m_writingEpoch = ++m_writeEpoch;
        m_writeWatch->setFuture(QtConcurrent::run(
            m_writePool, [data = std::move(d), filePath]() -> QPair<bool, QString> {
                QString err;
                const bool ok = progressfile::write(filePath, data, &err);
                return {ok, err};
            }));
        return true;
    }

    //   同步路：先把还在飞的写等完（同一个文件不许两条线程一起写）
    flushProgressWrites();
    QString err;
    if (!progressfile::write(filePath, d, &err)) {
        if (!quiet) notify(err.isEmpty() ? tr("Failed to save progress") : err);
        else qCWarning(lcUi).noquote()
                 << QStringLiteral("[ui] autosave failed: %1 (details in the UI message)").arg(filePath);
        return false;
    }
    qCInfo(lcUi).noquote() << QStringLiteral("[ui] progress saved: %1 (%2 rows)")
                             .arg(filePath).arg(d.rows.size());
    snapshotSavedState(d.meta, d.rows.size());
    if (savePasswords && m_src.seq)            // 用户同意保存 ⇒ 之后不再问
        m_src.seq->markPasswordsSaved();
    return true;
}

//   把在飞的异步写等完。**同步写 / 换关联文件 / 退出之前必须调** —— 否则两条路会抢
//   同一个文件，或者退出时那次写还在跑。等完之后旧 future 的收尾一律作废（epoch 变了）。
void UiModel::flushProgressWrites()
{
    if (!m_writeBusy && !m_writePending)
        return;
    if (m_writePool)
        m_writePool->waitForDone();
    ++m_writeEpoch;                 // 作废在途的 finished
    m_writeBusy = false;
    m_writePending = false;
}

//   异步写完成（GUI 线程）：记"已保存状态"、按结果决定是否重试、处理排队的那一次。
void UiModel::finishProgressWrite()
{
    if (!m_writeWatch || m_writingEpoch != m_writeEpoch)
        return;                     // 已被 flush 作废
    m_writeBusy = false;
    const QPair<bool, QString> r = m_writeWatch->result();
    const qint64 ms = m_writeClock.isValid() ? m_writeClock.elapsed() : 0;
    if (r.first) {
        qCInfo(lcUi).noquote()
            << QStringLiteral("[ui] progress saved: %1 (%2 rows, async %3ms)")
                   .arg(m_writingPath).arg(m_writingRows).arg(ms);
        snapshotSavedState(m_writingMeta, m_writingRows);
        if (m_writingSavePasswords && m_src.seq)
            m_src.seq->markPasswordsSaved();
    } else {
        qCWarning(lcUi).noquote()
            << QStringLiteral("[ui] autosave failed: %1 (%2)").arg(m_writingPath, r.second);
        m_progressDirty = true;     // 失败 ⇒ 下一拍再试
    }
    if (m_writePending) {
        m_writePending = false;
        //   路径换了（切来源 / 另存）⇒ 丢掉这次排队：那是旧来源的存档，
        //   把当前来源的内容写进去就是错的。
        if (m_pendingPath == m_progressFile)
            writeProgress(m_pendingPath, m_pendingQuiet, m_pendingSavePasswords,
                          /*async=*/true);
    }
}


bool UiModel::saveProgressToFavorites(bool savePasswords)
{
    //   ★ 2026-11-07（用户）：从"另一份"进度存档打开时，收藏会与那份存档打架 ⇒ 禁用。
    //     界面已经把 ★ 置灰；这里再兜一层（命令行/快捷键/脚本都不会绕过去）。
    if (m_openedFromProgress) {
        notify(tr("Favorites are disabled: this source was opened from a progress file"));
        qCWarning(lcUi).noquote() << QStringLiteral("[ui] saveProgressToFavorites refused: opened from a progress file");
        return false;
    }
    const QString file = currentFavoritesFile();
    if (file.isEmpty()) {
        notify(m_path.isEmpty() ? tr("No source is open")
                                : tr("Only folders and archives can save progress"));
        return false;
    }
    //   * 收藏写的是**收藏目录里的另一份** .prsave，与"当前打开的那份"不是同一个文件，
    //     但同样要独占：先把它接管为当前关联（顺带加锁），抢不到就失败、不写。
    startTrackingProgress(file);
    if (m_progressReadOnly) {
        notify(tr("Opened read-only: another window is using this progress file"));
        return false;
    }
    if (!writeProgress(file, false, savePasswords)) {
        stopTrackingProgress();
        return false;
    }
    refreshFavorited();
    if (m_favorites) m_favorites->reload();      // 列表里能立刻看到
    //   ★ 2026-11-07（用户）：保存完**按新存档重新载入** —— 之后这个会话就是
    //     "打开着收藏夹里那份存档"的状态：`m_openedFromProgress` 归位、星标/位置都从文件来。
    //     位置其实一样，但状态机必须一致，否则会出现"已保存却仍显示未收藏/禁用"。
    notify(tr("Added to favorites"));
    openProgress(file);
    return true;
}

bool UiModel::saveProgressToFile(bool savePasswords)
{
    if (!m_src.seq || !m_src.vm) {
        notify(tr("No source is open"));
        return false;
    }
    const QString start = m_lastProgressDir.isEmpty()
                              ? QDir::homePath()
                              : m_lastProgressDir + QLatin1Char('/')
                                    + progressfile::titleOf(m_path) + QLatin1String(".prsave");
    const QString picked = QFileDialog::getSaveFileName(
        nullptr, tr("Save progress to file"), start,
        tr("Progress files (*.prsave)"));
    if (picked.isEmpty())
        return false;
    QString file = picked;
    if (!file.endsWith(QLatin1String(".prsave"), Qt::CaseInsensitive))
        file += QLatin1String(".prsave");
    //   * 同上：先把目标路径接管成"当前关联"（= 加锁），抢不到就不写。
    startTrackingProgress(file);
    if (m_progressReadOnly) {
        notify(tr("Opened read-only: another window is using this progress file"));
        return false;
    }
    if (!writeProgress(file, false, savePasswords)) {
        stopTrackingProgress();
        return false;
    }
    m_lastProgressDir = QFileInfo(file).absolutePath();
    //   ★ 2026-11-07（用户）：同 `saveProgressToFavorites` —— 保存完按这份新存档重新载入。
    notify(tr("Progress saved"));
    openProgress(file);
    return true;
}

void UiModel::openProgressFile()
{
    const QString picked = QFileDialog::getOpenFileName(
        nullptr, tr("Open progress file"),
        m_lastProgressDir.isEmpty() ? QDir::homePath() : m_lastProgressDir,
        tr("Progress files (*.prsave)"));
    if (picked.isEmpty())
        return;
    m_lastProgressDir = QFileInfo(picked).absolutePath();
    openProgress(picked);
}

//   打开一份进度文件：**只按快照恢复，不扫描**（用户 2026-10-31）
bool UiModel::openProgress(const QString &filePath)
{
    progressfile::Data d;
    QString err;
    if (!progressfile::read(filePath, &d, &err)) {
        notify(err.isEmpty() ? tr("Cannot open progress file") : err);
        return false;
    }
    if (!QFileInfo::exists(d.meta.sourcePath)) {
        notify(tr("Source is gone: %1").arg(d.meta.sourcePath));
        return false;
    }

    dropSource();

    Source s;
    s.seq = new Sequence;
    //   ★ 恢复 = 行 → 序列（**同一份 `Sequence::Row`**，与扫描共用一套表示）
    s.seq->restore(d.meta.sourcePath, d.rows, d.meta.sourceKind == Sequence::Kind::Archive,
                   QString(), Sequence::ScanOptions{
                       qint64(m_settings.innerArchiveMaxMb()),
                       m_settings.effectiveArchiveCacheDir() });
    //   ★ 加密压缩包（2026-11-03）：进度文件里存了密码的容器行 ⇒ 灌进序列（条目已建好，
    //     `applyRowPasswords()` 会把每个条目的 `loc.passwords` 一并补齐）⇒ 浏览时不再弹框。
    const QString srcKey = QDir::cleanPath(QFileInfo(d.meta.sourcePath).absoluteFilePath());
    if (!d.meta.sourcePassword.isEmpty()) {
        //   ★ 文件里那个密码 = **这个来源的默认密码**（所有容器先拿它试），不是"只给根容器"。
        //     根容器把它同时记到自己名下（根没有行，靠元数据段，写回时原样带着）。
        s.seq->setPasswordDefault(d.meta.sourcePassword);
        s.seq->setSavedPasswordDefault(d.meta.sourcePassword);
        if (d.meta.sourceKind == Sequence::Kind::Archive)
            s.seq->setPassword(srcKey, d.meta.sourcePassword);
    }
    s.seq->applyRowPasswords();
    s.seq->markPasswordsSaved();      // 文件里已有 ⇒ 不再问"是否保存"
    s.seq->syncItemPasswords();
    s.vm = new fetch::ViewerModel(m_settings.prefetch(), m_settings.downsampleOnLoad(),
                                  m_idle);
    s.vm->setTileRender(m_settings.tileRender());
    s.vm->setRevealTilesAsTheyArrive(m_settings.revealTilesAsTheyArrive());
    s.vm->setSoftwareBackend(m_softwareBackend);
    s.vm->setPreviewStore(m_previewStore);      // 时间轴预览：位置表归本类，provider 读它
    m_path = QDir::cleanPath(d.meta.sourcePath);   // ★ 统一形态
    //   ★ 恢复 = **初始化时就落在进度位置**（位置 + 版面一起交给 `installViewer`），
    //     不再"装完再 `jump()`"（用户 2026-11-04：那会先闪 1/总数）。
    const int idx = qMax(0, s.seq->indexOfChain(d.meta.chain, d.meta.page));
    installViewer(s, idx, d.meta.layout);
    //   条漫存档：恢复模式 + 条目内偏移（视口还没推上来，`ViewerModel` 会先记着）
    if (d.meta.mode == 1) {
        s.vm->setWebtoon(true);
        s.vm->webtoonSeekOffset(idx, qreal(d.meta.offset));
    }
    m_pendingJump = -1;
    startTrackingProgress(filePath);                   // 之后按间隔 / 切来源自动保存
    snapshotSavedState(d.meta, d.rows.size());         // 文件里记着的就是这份
    //   ★ 2026-11-08（用户）：收藏夹里**一个源最多一份存档**（文件名 = `<title>-<hash8>`，
    //     hash8 = 源**绝对路径**的 SHA-256 前 8 位，不解析符号链接）⇒ 判"同源"不需要读元数据：
    //     按命名规则算出该源的规范文件名（`currentFavoritesFile()` 内部统一成绝对路径），
    //     它存在、且不是正在打开的这份 ⇒ 冲突。
    //     （以前比"文件路径 != 规范名"却不检查存在性，导致任何 .prsave 都被判同源，已修。）
    const QString favored = currentFavoritesFile();
    const bool conflict = !favored.isEmpty() && QFileInfo::exists(favored)
                          && QDir::cleanPath(QFileInfo(favored).absoluteFilePath())
                                 != QDir::cleanPath(QFileInfo(filePath).absoluteFilePath());
    setOpenedFromProgress(conflict);
    if (m_sessionProbe) m_sessionProbe->stop();        // 恢复的序列已经收尾，不需要探测
    m_sessionNotice.clear();
    refreshScanning();
    refreshFavorited();
    qCInfo(lcUi).noquote() << QStringLiteral("[ui] progress restored: %1 (%2 rows, entry %3)")
                             .arg(filePath).arg(d.rows.size()).arg(d.meta.done);
    return true;
}

//   收藏夹列表里的"移除"：删文件（不动源）⇒ 刷新"已收藏" + 列表
//   ★ 2026-11-07（用户）：收藏夹里**存在这份存档**就是"已收藏"的判据，所以"移除条目"与
//     "取消收藏"是同一件事——都要把存档文件删掉。删除属于**写**，必须与 `removeFavorite()`
//     同一套规矩：先拿锁，别的窗口正在用就绝不删（数据在别人进程里）。
bool UiModel::removeProgressFile(const QString &filePath)
{
    if (filePath.isEmpty() || !QFileInfo::exists(filePath))
        return false;
    const QString target = QFileInfo(filePath).absoluteFilePath();
    //   如果是**自己**正关联的那份：先解除关联（= 放掉我们手里的锁），再重新取一次锁来删。
    if (target == QFileInfo(m_progressFile).absoluteFilePath())
        stopTrackingProgress();
    progresslock::Guard guard;
    QString holder;
    QString reason;
    if (!guard.acquire(target, &holder, &reason)) {
        notify(tr("Opened read-only: another window is using this progress file"));
        return false;
    }
    if (!QFile::remove(target)) {
        notify(tr("Cannot delete: %1").arg(target));
        return false;
    }
    qCInfo(lcUi).noquote() << QStringLiteral("[ui] progress file removed: %1").arg(target);
    stopTrackingProgress();                        // 别在下一个间隔点把它"复活"
    refreshFavorited();
    if (m_favorites) m_favorites->reload();
    return true;
}

bool UiModel::removeFavorite()
{
    const QString file = currentFavoritesFile();
    if (file.isEmpty() || !QFileInfo::exists(file))
        return false;
    const QString target = QFileInfo(file).absoluteFilePath();
    //   * 删也是写：先拿锁。若这份文件正被**别的窗口**用着，绝不删（数据在别人的进程里）。
    //     如果它恰好就是当前关联的那份，先解除关联（= 释放自己手里的锁）再取一次。
    progresslock::Guard guard;
    QString holder;
    QString reason;
    if (target == QFileInfo(m_progressFile).absoluteFilePath())
        stopTrackingProgress();
    if (!guard.acquire(target, &holder, &reason)) {
        notify(tr("Opened read-only: another window is using this progress file"));
        return false;
    }
    if (!QFile::remove(target)) {
        notify(tr("Cannot delete: %1").arg(target));
        return false;
    }
    refreshFavorited();
    if (m_favorites) m_favorites->reload();
    qCInfo(lcUi).noquote() << QStringLiteral("[ui] favorite removed, progress file deleted: %1").arg(target);
    stopTrackingProgress();
    return true;
}

// ══ 自动保存（用户 2026-11-01）═══════════════════════════════════════════════
void UiModel::autosaveProgress()
{
    if (m_progressReadOnly)               // * 只读模式：一个字都不写
        return;
    if (m_progressFile.isEmpty() || !m_progressDirty)
        return;
    if (!m_src.seq || !m_src.vm)
        return;
    if (m_src.seq->state() != Sequence::State::Scaned)
        return;
    if (!QFileInfo::exists(m_progressFile)) {
        qCWarning(lcUi).noquote() << QStringLiteral("[ui] autosave stopped, progress file is gone: %1")
                                 .arg(m_progressFile);
        stopTrackingProgress();
        return;
    }
    if (!progressChangedSinceSave()) {      // 只是被标记过，内容没变 ⇒ 不重写
        m_progressDirty = false;
        return;
    }
    if (!writeProgress(m_progressFile, /*quiet=*/true, /*savePasswords=*/false,
                       /*async=*/true))
        return;
    m_progressDirty = false;
    qCDebug(lcUi).noquote() << QStringLiteral("[ui] autosave: %1").arg(m_progressFile);
}

//   文件里"已经记着"的状态 = **刚写进文件 / 刚从文件读出**的那一份（不是运行态：
//   恢复时 viewer 的位置是异步落定的，读运行态会把 0 误记成"已保存"）
void UiModel::snapshotSavedState(const progressfile::Meta &m, int rowCount)
{
    m_savedChain = m.chain;
    m_savedPage = m.page;
    m_savedLayout = m.layout;
    m_savedRows = rowCount;
    m_savedMode = m.mode;                 // ★ 条漫模式 / 条目内偏移也要记（2026-12-09）
    m_savedOffset = m.offset;
}

bool UiModel::progressChangedSinceSave() const
{
    if (!m_src.seq || !m_src.vm)
        return false;
    const int cursor = m_src.vm->cursor();
    //   ★ 条漫（2026-12-09）：**模式与条目内偏移**也是存档内容 —— 少了这两项，
    //     "刚切完模式就退出"那天会被判成"什么都没变"，一个字节都不写。
    const int mode = m_src.vm->webtoon() ? 1 : 0;
    const qint64 offset = m_src.vm->webtoon() ? qint64(qRound(m_src.vm->webtoonItemOffsetPx())) : 0;
    return m_src.seq->chainAt(cursor) != m_savedChain
           || m_src.seq->pageAt(cursor) != m_savedPage
           || (m_src.vm->doublePage() ? 1 : 0) != m_savedLayout
           || m_src.seq->rows().size() != m_savedRows
           || mode != m_savedMode
           || offset != m_savedOffset;
}

void UiModel::startTrackingProgress(const QString &file)
{
    //   换关联文件之前把在飞的写等完（否则那次写可能落在"刚被换掉的"路径上）
    flushProgressWrites();
    m_progressFile = file;
    m_progressDirty = false;              // 刚写过 / 刚读过 ⇒ 不算有变化

    //   * 2026-11-06: take the exclusive lock on this .prsave. Two windows on the same
    //     progress file would otherwise overwrite each other every 30 s. This function is
    //     the ONLY place that sets m_progressFile, so open / save-as / favorites all pass
    //     through here and get the lock for free.
    QString holder;
    QString reason;
    const bool locked = file.isEmpty() ? true : m_progressLock.acquire(file, &holder, &reason);
    setProgressReadOnly(!locked, locked ? QString() : reason);
    if (!locked) {
        qCWarning(lcUi).noquote()
            << QStringLiteral("[ui] progress file is %1 (%2), opening READ-ONLY: %3")
                   .arg(reason, holder, file);
    }

    if (m_autosave && !file.isEmpty() && locked)
        m_autosave->start();
    else if (m_autosave)
        m_autosave->stop();
}

void UiModel::stopTrackingProgress()
{
    flushProgressWrites();       // 放开锁之前先让它写完
    m_progressFile.clear();
    m_progressDirty = false;
    m_progressLock.release();
    setProgressReadOnly(false, QString());
    if (m_autosave) m_autosave->stop();
}

void UiModel::setProgressReadOnly(bool on, const QString &reasonKey)
{
    if (m_progressReadOnly == on && m_progressReadOnlyReason == reasonKey)
        return;
    m_progressReadOnly = on;
    m_progressReadOnlyReason = reasonKey;
    emit progressReadOnlyChanged();
}

void UiModel::cancelScan()
{
    if (m_rescanSeq) {                   // 后台重扫在跑 ⇒ 作废它（当前视图不受影响）
        cancelRescan();
        return;
    }
    if (!m_src.seq || m_src.seq->scanFinished())
        return;
    m_src.seq->requestStop();            // 只是请求：生产者自己退，已有内容照旧可看
    qCInfo(lcUi).noquote() << QStringLiteral("[ui] scan stop requested");
}

} // namespace app
