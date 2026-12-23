#include "viewermodel.h"

#include "sessioninhibit.h"
#include "logging.h"

#include "exifmeta.h"
#include "gpuscale.h"
#include "placeholder.h"
#include "prefetchdepth.h"
#include "hugeimage.h"
#include "archivesource.h"
#include "decode/capabilities.h"
#include "memstats.h"

#include <QCoreApplication>
#include <QDebug>
#include <QColor>
#include <QDir>
#include <QPainter>
#include <QPen>
#include <QStandardPaths>
#include <QTemporaryFile>
#include <QVariantMap>
#include <QMetaObject>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <QtConcurrent>
#include <QFutureWatcher>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <atomic>
#include <memory>
#include <functional>
#include <mutex>
#include <thread>

namespace fetch {

//   ★ 生产的时间源 = **单调时钟**（`steady_clock`）：系统时间跳变不影响节拍；
//     自检可以 `setNowFn` 注入虚拟时钟（节奏精确验证，不靠真实 sleep）。
static qint64 steadyNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ══ 构造 / 析构 ═════════════════════════════════════════════════════════════
ViewerModel::ViewerModel(bool prefetchEnabled, bool downsampleOnLoad, SessionInhibit *inhibit,
                         QObject *parent)
    : QObject(parent),
      m_prefetchOn(prefetchEnabled),
      m_downsampleOnLoad(downsampleOnLoad),
      m_inhibit(inhibit),
      m_poster(std::make_shared<Poster>())
{
    m_poster->target = this;
    m_pipe = std::make_unique<DecodePipeline>();
    m_pipe->setPrefetchEnabled(m_prefetchOn);
    //   预取 target 与正式 request 用同一显示层算式；模块只决定预取哪些 index。
    m_pipe->setPrefetchTargetResolver(
        [this](int index) { return prefetchTargetForItem(index); });
    connect(m_pipe.get(), &DecodePipeline::indexStateChanged, this,
            &ViewerModel::onIndexStateChanged);
    connect(m_pipe.get(), &DecodePipeline::passwordRequired, this,
            [this](quint64 id, bool retry) { emit passwordRequired(id, retry); });

    m_dir = 0;
    ensureSlotCapacity(kSlotMin);
    m_now = steadyNowMs;

    qCDebug(lcUi).noquote() << QStringLiteral("[ui] viewer: prefetch %1")
                                   .arg(m_prefetchOn ? QStringLiteral("on") : QStringLiteral("off"));
    qCDebug(lcUi).noquote() << QStringLiteral("[ui] viewer: downsample on load %1")
                                   .arg(m_downsampleOnLoad ? QStringLiteral("on")
                                                           : QStringLiteral("off"));

    m_beat = new QTimer(this);
    m_beat->setSingleShot(true);
    //   ★ 停留闹钟是**每屏最小停留**：必须用 PreciseTimer，CoarseTimer 可以早醒最多 5%
    //     （500ms 实测约 474ms 就 fire，等于把"至少停留 500ms"变成 474ms）。
    m_beat->setTimerType(Qt::PreciseTimer);
    connect(m_beat, &QTimer::timeout, this, &ViewerModel::onBeat);

    m_stat = new QTimer(this);
    m_stat->setInterval(1000);
    m_stat->setTimerType(Qt::CoarseTimer);
    connect(m_stat, &QTimer::timeout, this, &ViewerModel::onStatTick);
    m_stat->start();
}

ViewerModel::~ViewerModel()
{
    if (m_playing && m_inhibit) m_inhibit->setActive(false);
    for (auto &job : m_bigJobs)
        if (job.cancel) job.cancel->store(true);
    m_bigJobs.clear();
    m_bigStores.clear();
    m_bigTried.clear();
    m_directItems.clear();
    m_poster->valid = false;
    m_poster->target = nullptr;
}

//   设置里改「预取」开关：**即时生效**，不重建 viewmodel、不重扫。
//   ★ 关掉 ⇒ 只备本屏（前端行为不变，用户 2026-11-05 对旧 `L=0` 的要求）。
void ViewerModel::setPrefetchEnabled(bool on)
{
    if (on == m_prefetchOn) return;
    m_prefetchOn = on;
    //   验收用（`--log-level debug`）：改设置时能看到它真的传到了 viewer
    qCInfo(lcUi).noquote() << QStringLiteral("[ui] viewer: prefetch %1")
                                  .arg(on ? QStringLiteral("on") : QStringLiteral("off"));
    if (m_pipe) m_pipe->setPrefetchEnabled(on);
    evaluateScreen();
}

//   ★ 载入降采样开关（设置项）：只影响**还没解**的条目。
//     P1 不做"放大越过解码档就重解"，所以已解好的图保持原样；关掉也不会把已降的图
//     变清楚（要等下次打开 / 翻页）。这是有意的：不做"改设置就整屏重解"的抖动。
void ViewerModel::setDownsampleOnLoad(bool on)
{
    if (on == m_downsampleOnLoad) return;
    m_downsampleOnLoad = on;
    qCInfo(lcUi).noquote() << QStringLiteral("[ui] viewer: downsample on load %1")
                                  .arg(on ? QStringLiteral("on") : QStringLiteral("off"));
    scheduleDecodeWindow();      // 重拍：窗口里还没解的按新策略派；已解的不动
}

// ══ 来源 / 序列长进了 ═══════════════════════════════════════════════════════
//   换来源 ⇒ **换个记号就走**：条目表 + 两张结论表整张换掉、在飞计数归零，回到起始（位置 0）。
void ViewerModel::setSequence(const Sequence *seq)
{
    ++m_epoch;                       // 换来源记号：在飞的回来时记号不符 ⇒ 丢
    m_seq = seq;
    m_states.clear();
    m_stateOrder.clear();
    m_requested.clear();
    m_upgradeRequested.clear();
    //   换来源：在飞超大图流全部作废（sink 下一带即停）。
    ++m_bigEpoch;
    for (auto &job : m_bigJobs)
        if (job.cancel) job.cancel->store(true);
    m_bigJobs.clear();
    m_bigStores.clear();
    m_bigTried.clear();
    m_directItems.clear();
    m_tileCoverageDataReady = false;
    m_presentation = Presentation::None;
    m_tileSrc[0] = m_tileSrc[1] = QRect();
    m_pipe->setSequence(seq);
    m_wtSeq.reset();
    m_wtContentIds.clear();
    m_wtLayoutValid = false;
    m_wtColWidth = 0;
    //   ★ 预览也换代（2026-11-06）：键里带代号 ⇒ 上一个来源的缩略图/结论一律不再命中。
    ++m_previewGen;
    m_previewFailed.clear();
    m_skipped  = 0;
    m_osdDetail.clear();             // OSD 的 probe/EXIF 结论按条目缓存，换来源必须清
    m_osdFast = false;
    //   新来源 ⇒ 画面上还没有任何一屏：旧屏的停留闹钟作废（屏由下面的 evaluateScreen 重新上）
    cancelBeat();
    clearPendingNav();
    m_keyCount   = 0;
    m_shownItemA = -1;
    m_shownItemB = -1;
    m_shownAtMs  = nowMs();
    //   ★ 初始位置由上层在**装序列之前**给（`setStartPosition`）：恢复进度/从第 N 条开始
    //     都是"初始化时就在那儿"，不是装载完再跳一次（用户 2026-11-04）。
    const int n = m_seq ? m_seq->count() : 0;
    m_pos      = (n > 0) ? qBound(0, m_startIndex, n - 1) : 0;
    m_cursor   = m_pos;
    m_startIndex = 0;                // 一次性：之后换序列默认还是第 0 条
    m_dir = 0;                       // 换来源 ⇒ 方向回未知（不假设）
    emit currentChanged();           // 条目总数变了（QML 的 count / totalPages 跟它）
    evaluateScreen();
    reconcile();
    emit presentationPendingChanged();
}

//   序列长进了：条目总数可能变了 ⇒ 通知一次，再判一次（可能这一条现在有了 / 能往后走了）。
void ViewerModel::sequenceChanged()
{
    //   序列长进：布局（colWidth / itemHeight / offset）与 S 都要重建
    m_wtLayoutValid = false;
    m_wtColWidth = 0;
    if (m_pipe) m_pipe->sequenceAppended();
    emit currentChanged();
    evaluateScreen();
    reconcile();
}

// ══ 版面 / 屏 ══════════════════════════════════════════════════════════════
//   版面 = `app::Layout`（一份枚举）：**单幅** ⇒ 一屏就是这一条；**双幅** ⇒ 一屏是"这一对"。
//   双幅那一对的位置由**序列的配对表**给（`pairStart` / `pairAt`），本类不自己配对、不算张数。
// 这一条所在那一屏的起点（双幅下落在配对第二张 ⇒ 回到它所属的那一对）。
int ViewerModel::screenStart(int item) const
{
    if (!m_seq) return 0;
    if (m_layout == app::Layout::Single) return qBound(0, item, qMax(0, m_seq->count() - 1));
    const int s = m_seq->pairStart(item);
    return (s < 0) ? 0 : s;
}

// 本屏的位置（单幅 1 条 / 双幅 = 本对，宽图或末尾也是 1 条）——**照抄序列的配对表**，不挑不滤。
QVector<int> ViewerModel::screenItems(int start) const
{
    if (!m_seq) return QVector<int>();
    if (m_layout == app::Layout::Single) return QVector<int>{ qBound(0, start, qMax(0, m_seq->count() - 1)) };
    return m_seq->pairAt(start).members;
}

// ★★ **换一屏 = 唯一的"换屏算术"**（`stepPage` 与"整屏坏 ⇒ 跳过"共用这一处）：
//   先问序列要"相邻的那一屏"；到头（序列尽头 **或** 目标 index 出了本次循环的区间）
//   再按循环模式回绕。判定**只看 index**（用户 2026-10-18："不需要按屏讨论问题，
//   当前 index 是谁就以谁为准"）。
int ViewerModel::nextScreen(int start, int dir) const
{
    if (!m_seq) return -1;
    const int n = m_seq->count();
    if (n <= 0) return -1;

    int next = (m_layout == app::Layout::Double)
                   ? ((dir > 0) ? m_seq->nextPairStart(start) : m_seq->prevPairStart(start))
                   : ((dir > 0) ? ((start + 1 < n) ? start + 1 : -1)
                                : ((start - 1 >= 0) ? start - 1 : -1));
    //   文件夹循环：目标出了区间也算到头
    if (next >= 0 && !inLoopScope(next)) next = -1;
    if (next >= 0) return next;
    if (m_loop == Loop::None) return -1;

    const int target = (m_loop == Loop::All)
                           ? ((dir > 0) ? 0 : lastScreenStart())
                           : wrapTarget(dir);
    if (target < 0 || screenStart(target) == start) return -1;   // 回绕到同一屏 ⇒ 当到头
    return target;
}

//   ★ 循环的区间 = **当前那一条所在容器**的子树区间（O(1)，序列的 `ownerRange` 给）。
QPair<int, int> ViewerModel::loopScope() const
{
    const int n = m_seq ? m_seq->count() : 0;
    if (!m_seq || n <= 0) return { 0, 0 };
    return m_seq->ownerRange(qBound(0, m_pos, n - 1));
}

bool ViewerModel::inLoopScope(int item) const
{
    if (m_loop != Loop::Folder) return true;        // 不循环 / 全部循环：整个序列都是区间
    const QPair<int, int> r = loopScope();
    return item >= r.first && item < r.first + r.second;
}

int ViewerModel::lastScreenStart() const
{
    const int n = m_seq ? m_seq->count() : 0;
    if (n <= 0) return -1;
    return screenStart(n - 1);
}

//   文件夹循环的回绕目标 = **区间里那一条**（第一条 / 最后一条）。
//   ★ 回的是**条目**而不是屏起点：跨边界那一屏的起点可能落在区间外，
//     若把 m_pos 落在那里，下一次"当前 index 所在容器"就会算到隔壁文件夹去。
//     屏照旧由它派生（`screenStart(m_pos)`），区间外那一格留空。
int ViewerModel::wrapTarget(int dir) const
{
    const QPair<int, int> r = loopScope();
    if (r.second <= 0) return -1;
    return (dir > 0) ? r.first : (r.first + r.second - 1);
}

// ══ 上一个 / 下一个文件夹（**规则在视图**：序列只给事实 + 两个序）══════════
//
//   候选 = `Sequence::containers()`（根不在里面）；**包含当前 index 的容器距离是负数/零**
//   ⇒ 排除（你正躺在它里面）⇒ "在深层"与"在上层"候选集合本来就不同（看当前状态）。
//      · 下一个 = `first_index > 当前 index` 里**最近**的（first 最小）；
//      · 上一个 = `last_index < 当前 index` 里**最近**的（last 最大）；
//      · 距离并列（同一个 first / 同一个 last ⇒ 嵌套链）⇒ 取**最上层**（`level` 最小）
//        —— 两个序都把并列的**最上层排在块首**，所以取块首就是它；
//      · 落点 = 那个容器的**第一条图**；名字 = 那个容器**自己**的 label。
//   两个序都在序列里**建好**（容器收尾那一刻）⇒ 这里只做二分，O(log 容器数)。
int ViewerModel::adjacentFolderNode(int dir) const
{
    if (!m_seq) return -1;
    const int n = m_seq->count();
    if (n <= 0) return -1;
    //   条漫里滚动**不改** `m_pos` ⇒ 必须用"窗口顶部那一条"当锚点，否则连续切文件夹只会生效一次
    const int cur = qBound(0, m_webtoon ? webtoonIndex() : m_pos, n - 1);
    const QVector<Sequence::Container> &cs = m_seq->containers();

    if (dir > 0) {
        const QVector<int> &idx = m_seq->containersByFirst();
        const auto it = std::upper_bound(idx.cbegin(), idx.cend(), cur,
                                         [&cs](int value, int ci) { return value < cs.at(ci).first; });
        if (it == idx.cend()) return -1;
        return cs.at(*it).node;                    // 并列块的**块首** = 最上层
    }
    const QVector<int> &idx = m_seq->containersByLast();
    const auto it = std::lower_bound(idx.cbegin(), idx.cend(), cur,
                                     [&cs](int ci, int value) { return cs.at(ci).last < value; });
    if (it == idx.cbegin()) return -1;
    int pos = int(it - idx.cbegin()) - 1;          // 最后一个 last < cur
    const int key = cs.at(idx.at(pos)).last;
    while (pos > 0 && cs.at(idx.at(pos - 1)).last == key) --pos;   // 回到并列块的块首
    return cs.at(idx.at(pos)).node;
}

//   全部循环的回绕目标：第一个 / 最后一个容器（块首同样是最上层）。
int ViewerModel::edgeFolderNode(int dir) const
{
    if (!m_seq) return -1;
    const QVector<Sequence::Container> &cs = m_seq->containers();
    const QVector<int> &idx = (dir > 0) ? m_seq->containersByFirst() : m_seq->containersByLast();
    if (idx.isEmpty()) return -1;
    return cs.at(dir > 0 ? idx.first() : idx.last()).node;
}

QString ViewerModel::folderNameOfNode(int node) const
{
    if (!m_seq || node < 0 || node >= m_seq->tree().size()) return QString();
    return m_seq->tree().at(node).label;            // 容器**自己**那一层的名字（单段）
}

QString ViewerModel::currentName() const
{
    if (!m_webtoon) return m_screenName;
    const int i = cursor();
    return (m_seq && i >= 0 && i < m_seq->count()) ? m_seq->at(i).displayName : QString();
}

QString ViewerModel::prevFolderName() const
{
    // ★ **文件夹内循环 ⇒ 两个按钮禁用置灰**（用户 2026-10-19）：既然只看这一个文件夹，
    //   就没有"上一个 / 下一个文件夹"可切（以前这里会拿当前文件夹名顶上、
    //   还会跳到区间外）。区间内回绕照旧由 ← → / ⏮⏭（换屏）承担。
    if (!m_seq || m_seq->count() <= 0 || m_loop == Loop::Folder) return QString();
    const int node = adjacentFolderNode(-1);
    if (node >= 0) return folderNameOfNode(node);
    if (m_loop == Loop::All) return folderNameOfNode(edgeFolderNode(-1));
    return QString();
}

QString ViewerModel::nextFolderName() const
{
    if (!m_seq || m_seq->count() <= 0 || m_loop == Loop::Folder) return QString();
    const int node = adjacentFolderNode(1);
    if (node >= 0) return folderNameOfNode(node);
    if (m_loop == Loop::All) return folderNameOfNode(edgeFolderNode(1));
    return QString();
}

//   跳相邻容器的第一条（到头按循环模式；`delta` = ±1）
void ViewerModel::stepFolder(int delta)
{
    if (!m_seq || m_seq->count() <= 0) { evaluateScreen(); return; }
    if (m_loop == Loop::Folder) { evaluateScreen(); return; }   // ★ 文件夹内循环：不许切文件夹
    if (m_playing && !m_webtoon) {
        foldOrRun(Want::Folder, (delta > 0) ? +1 : -1);
        return;
    }
    int node = adjacentFolderNode(delta);
    if (node < 0) {
        if (m_loop == Loop::All) node = edgeFolderNode(delta);
        else { evaluateScreen(); return; }              // 不循环：到头（按钮本来就是灰的）
    }
    if (node < 0) { evaluateScreen(); return; }
    const int target = m_seq->subtreeFirst(node);       // 落点 = 那个容器的第一条图
    if (target < 0) { evaluateScreen(); return; }
    if (m_webtoon) { webtoonSeek(target); return; }     // 条漫：滚到那个文件夹的第一条
    act(target, 0);
}

//   换循环模式：会话级、不写盘；**只重判一次**（不动方向）。
void ViewerModel::setLoopMode(int mode)
{
    const Loop want = (mode == int(Loop::All))    ? Loop::All
                    : (mode == int(Loop::Folder)) ? Loop::Folder
                                                  : Loop::None;
    if (m_loop == want) return;
    m_loop = want;
    emit loopModeChanged();
    evaluateScreen();
    reconcile();
}

// ══ 幻灯片 ════════════════════════════════════════════════════════════════
//
//   只有一个 `playing` 状态和一个单发停留闹钟：
//     · 当前屏拿到呈现回执（`framePresented()` 的第一帧）后才挂闹钟，到点推一屏；
//     · 当前屏未就绪 / 还没呈现时压根没有闹钟；
//     · 播放中手动翻页 / 跳转 / 切文件夹：能执行就立即执行；当前屏未就绪/未呈现
//       则压进唯一折叠槽（后到覆盖先到），优先于自动推进并在屏幕到位时消费；
//     · 推进后下一屏图没就绪 ⇒ 画面保持上一屏，等它就绪、呈现后再挂闹钟。

void ViewerModel::cancelBeat()
{
    if (m_beat) m_beat->stop();
}

bool ViewerModel::waitingForCache() const
{
    if (!m_seq || m_seq->count() <= 0) return true;
    return !screenSettled() || !currentScreenPresented();
}

void ViewerModel::clearPendingNav()
{
    m_want = Want::None;
    m_wantArg = 0;
}

void ViewerModel::foldOrRun(Want w, int arg)
{
    if (waitingForCache()) {
        m_want = w;
        m_wantArg = arg;
        cancelBeat();                   // 手动意图优先于自动闹钟
        return;
    }
    clearPendingNav();
    runWanted(w, arg, /*folded=*/false);
}

void ViewerModel::runWanted(Want w, int arg, bool folded)
{
    if (!m_seq || m_seq->count() <= 0) return;
    switch (w) {
    case Want::Step: {
        const int next = nextScreen(screenStart(m_pos), arg);
        if (next < 0) {
            if (folded) emit notice(tr("End of list"));
            return;
        }
        act(next, arg);
        return;
    }
    case Want::Jump:
        act(qBound(0, arg, m_seq->count() - 1), 0);
        return;
    case Want::Folder: {
        const int node = adjacentFolderNode(arg);
        if (node < 0) return;
        const int target = m_seq->subtreeFirst(node);
        if (target < 0) return;
        act(target, 0);
        return;
    }
    case Want::None:
        return;
    }
}

bool ViewerModel::consumePendingNav()
{
    if (m_want == Want::None) return false;
    const Want w = m_want;
    const int arg = m_wantArg;
    clearPendingNav();
    runWanted(w, arg, /*folded=*/true);
    return true;
}

//   挂单发闹钟：**剩余 = 最小停留 − 这一屏已经停留的时间**。
//   ★ 锚点是"拿到呈现回执的时刻"（`m_shownAtMs`）：慢页不吃停留、快页不早退；改间隔时只补差额。
//   ★ 当前屏还没呈现过一帧（没收到回执）时压根不挂；`interval == 0` 时挂 0ms 单发。
//   ★ 只在上屏回执 / 开播 / 改间隔 / 同屏循环几处调。补图与每条解码结果都不许重挂
//     （否则停留被后推）。
void ViewerModel::armBeat()
{
    if (!m_beat) return;
    const int cur = screenStart(m_pos);
    if (!m_playing || m_want != Want::None || m_cursor != cur || m_keyCount == 0) {
        m_beat->stop();
        return;
    }
    if (!currentScreenPresented()) {
        if (lcUi().isDebugEnabled()) {
            qCDebug(lcUi).noquote()
                << QStringLiteral("[ui] beat hold: pos=%1 cursor=%2 tile=%3 frame=%4")
                       .arg(m_pos).arg(m_cursor)
                       .arg(m_tileCoverageDataReady ? 1 : 0).arg(m_presentedFrameCount);
        }
        m_beat->stop();
        return;
    }
    const qint64 elapsed = nowMs() - m_shownAtMs;
    const qint64 remain = qint64(m_intervalMs) - elapsed;
    //   ★ 诊断（debug）：挂钟时刻/剩余，用于核对"回执 → 挂钟"和改间隔后的重挂。
    if (lcUi().isDebugEnabled()) {
        qCDebug(lcUi).noquote()
            << QStringLiteral("[ui] beat arm: pos=%1 interval=%2 remaining=%3 elapsed=%4")
                   .arg(m_pos).arg(m_intervalMs)
                   .arg(remain > 0 ? remain : 0).arg(elapsed);
    }
    m_beat->start(remain > 0 ? int(remain) : 0);
}

//   每秒体检（**只打日志**，不参与调度）：用户自己跑 5 秒对比预取 0 / 8 时看这一行。
//   `ready` = 这秒解出几张、`screens` = 这秒上几屏、`started` = 这秒派了几条、
//   `inflight` = 现在还在飞、`pending` = 本屏还差几张。空闲不打，避免刷屏。
void ViewerModel::onStatTick()
{
    qint64 imgBytes = 0;
    int imgN = 0;
    for (auto it = m_states.cbegin(); it != m_states.cend(); ++it) {
        if (it->image.isNull()) continue;
        imgBytes += it->image.sizeInBytes();
        ++imgN;
    }
    const qint64 rssMb = memstats::processRssBytes() / (1024 * 1024);
    const qint64 hwmMb = memstats::processPeakRssBytes() / (1024 * 1024);
    const qint64 availMb = memstats::systemAvailableBytes() / (1024 * 1024);
    const qint64 imgMb = imgBytes / (1024 * 1024);
    if (qAbs(rssMb - m_memLogRss) >= 8 || hwmMb != m_memLogHwm
        || qAbs(availMb - m_memLogAvail) >= 256
        || imgMb != m_memLogPage || imgN != m_memLogPageN) {
        m_memLogRss = rssMb; m_memLogHwm = hwmMb; m_memLogAvail = availMb;
        m_memLogPage = imgMb; m_memLogPageN = imgN;
        qCDebug(lcUi).noquote()
            << QStringLiteral("[ui] mem: rss=%1MB hwm=%2MB avail=%3MB activeImages=%4MB/%5")
                   .arg(rssMb).arg(hwmMb).arg(availMb).arg(imgMb).arg(imgN);
    }

    const int ready = m_statReady, screens = m_statScreens, frames = m_statFrames;
    m_statReady = m_statScreens = m_statFrames = 0;

    maybeUpgradeCurrent();

    int pending = 0;
    if (m_seq) {
        const QVector<int> here = m_webtoon ? webtoonPlacedItems()
                                            : screenItems(screenStart(m_pos));
        for (int i : here) {
            if (!inLoopScope(i)) continue;
            if (isMissing(i)) continue;
            if (waitsPassword(i)) continue;
            if (entryReady(i)) continue;
            ++pending;
        }
    }
    const int inflight = inFlightCount();
    if (ready == 0 && screens == 0 && inflight == 0 && pending == 0) return;
    qCInfo(lcUi).noquote()
        << QStringLiteral("[ui] viewer: 1s ready=%1 screens=%2 fps=%3 inflight=%4 pending=%5")
               .arg(ready).arg(screens).arg(frames).arg(inflight).arg(pending);
}

//   闹钟到点 = **最小停留满足**。只调唯一的推进者。
void ViewerModel::onBeat()
{
    if (!m_playing) return;
    if (m_want != Want::None) return;   // 手动意图优先于自动推进
    //   ★ 诊断（debug）：闹钟真正到点才打；到点后 `advanceSlideshow()` 还会复核回执。
    if (lcUi().isDebugEnabled()) {
        qCDebug(lcUi).noquote()
            << QStringLiteral("[ui] beat fire: pos=%1 cursor=%2 interval=%3")
                   .arg(m_pos).arg(m_cursor).arg(m_intervalMs);
    }
    advanceSlideshow();
}

//   当前屏已交给 QML、但还没收到它的第一帧回调 ⇒ 正在等呈现回执。
bool ViewerModel::presentationPending() const
{
    return !m_webtoon && m_keyCount > 0
           && m_presentation == Presentation::WaitingFrame;
}

//   还没有接受回执时的就绪条件：DirectTile 必须等源行覆盖视口，再等渲染帧。
bool ViewerModel::screenPresentationReady() const
{
    return !m_webtoon && m_seq && m_keyCount > 0
           && m_cursor == screenStart(m_pos)
           && m_presentation == Presentation::WaitingFrame;
}

bool ViewerModel::currentScreenPresented() const
{
    //   回执状态只有 Presented 一个真值；换屏 / 回退普通图 / 换模式都会重新入态。
    return !m_webtoon && m_seq && m_keyCount > 0
           && m_cursor == screenStart(m_pos)
           && m_presentation == Presentation::Presented;
}

void ViewerModel::beginPresentation()
{
    if (m_webtoon || m_keyCount <= 0) {
        m_presentation = Presentation::None;
        return;
    }
    const Presentation old = m_presentation;
    if (m_tileRender && screenHasVisibleDirectTile())
        m_presentation = m_tileCoverageDataReady ? Presentation::WaitingFrame
                                                 : Presentation::WaitingCoverage;
    else
        m_presentation = Presentation::WaitingFrame;
    if (m_presentation != old)
        emit presentationPendingChanged();
}

//   ★ **呈现回执**：条漫由 `FrameAnimation` 每帧调一次；页模式由窗口
//     `afterFrameEnd` 在**这一帧真正提交渲染之后**调（人工翻页与幻灯片共用）。
//     不再用 `FrameAnimation.triggered` 当页模式回执：它在本帧渲染之前触发，
//     实测会在新屏真正上屏前 48–74ms 就把停留闹钟挂早。
void ViewerModel::framePresented()
{
    ++m_statFrames;                     // 每秒体检：区分"渲染没给帧"和"被帧门挡了"
    //   条漫：自动滚动 = 每帧推进 `速度 × dt`（匀速；速度由"一屏用多久"换算）
    if (m_webtoon) {
        if (!m_playing) return;
        const qint64 now = nowMs();
        if (m_wtLastMs <= 0) { m_wtLastMs = now; return; }
        const qint64 dt = now - m_wtLastMs;
        m_wtLastMs = now;
        if (dt <= 0 || m_viewportPx.isEmpty()) return;
        //   速度 = `webtoonSpeed`（**逻辑像素/秒**，与幻灯片间隔是两个量）
        const qreal v = m_wtSpeedPx;
        const qreal before = webtoonScrollY();
        QElapsedTimer clock;
        clock.start();
        setWebtoonScrollY(before + v * qreal(dt) / 1000.0);
        //   ★ 诊断用（`--log-level debug`）：**只在慢帧上打**，一条不多。
        //     自动滚动的卡顿如果出现在"滚动本身"还是"两帧之间"，看这两列即可分辨。
        const qint64 costMs = clock.nsecsElapsed() / 1000000;
        //   ★ 诊断（2026-12-09 用户报"高速自动滚动仍有轻微跳动"）：以前只在
        //     `dt > 20ms || cost > 2ms` 时打一行 —— 轻微跳动**正好低于这个门槛**，
        //     所以日志里看不见。现在 debug 级别下**每帧一行**（默认级别是 warning ⇒
        //     产品日志量不变；诊断开关打开时会自动把级别设成 debug）。
        //     ★ 取数和格式化都放进 `isDebugEnabled()` 里：关掉时一个函数都不调。
        if (lcUi().isDebugEnabled()) {
            const int vis = webtoonVisibleItems().size();
            const int placed = webtoonPlacedItems().size();
            qCDebug(lcUi).noquote()
                << QStringLiteral("[ui] webtoon frame: dt=%1ms scrollCost=%2ms dy=%3px vis=%4 placed=%5 inflight=%6")
                       .arg(dt).arg(costMs)
                       .arg(webtoonScrollY() - before, 0, 'f', 2)
                       .arg(vis).arg(placed).arg(inFlightCount());
        }
        if (qAbs(webtoonScrollY() - before) < 0.01)
            stopPlaying(tr("End reached · auto-scroll stopped"));
        return;
    }
    //   页模式：帧号 +1（唯一写点）。交出屏幕后的第一帧 = 它的呈现回执；
    //   该调用来自窗口 `afterFrameEnd`（真正渲染之后），不是 QML `FrameAnimation`。
    ++m_presentedFrameCount;
    if (m_presentation != Presentation::WaitingFrame) return;
    if (!screenPresentationReady()) return;
    m_presentation = Presentation::Presented;
    //   停留计时从**真正被呈现**这一刻起算；回执到了才允许挂闹钟。
    m_shownAtMs = nowMs();
    //   ★ 诊断（debug）：呈现回执与目标/游标，和 `beat arm` 对照看挂钟时机。
    if (lcUi().isDebugEnabled()) {
        qCDebug(lcUi).noquote()
            << QStringLiteral("[ui] receipt: pos=%1 cursor=%2 frame=%3")
                   .arg(m_pos).arg(m_cursor).arg(m_presentedFrameCount);
    }
    if (m_playing && m_want != Want::None)
        consumePendingNav();
    if (m_playing) armBeat();
    emit presentationPendingChanged();
}

bool ViewerModel::screenPresented() const
{
    if (m_webtoon) return true;
    return currentScreenPresented();
}

//   幻灯片推进一屏：单发停留闹钟到点后走这里。闹钟只在当前屏拿到呈现回执之后挂，
//   所以正常情况下这里看到的当前屏就是画面上那一屏；没就绪 / 没回执时不挂钟。
//   推进后下一屏交给画面并拿到它的回执时，`framePresented()` 会重新挂停留闹钟。
void ViewerModel::advanceSlideshow()
{
    if (!m_playing || m_webtoon) return;
    if (m_want != Want::None) return;   // 槽里有手动意图：等它消费，不让自动闹钟抢跑
    const int cur = screenStart(m_pos);
    if (m_cursor != cur || m_keyCount == 0) {
        if (lcUi().isDebugEnabled())
            qCDebug(lcUi).noquote()
                << QStringLiteral("[ui] slideshow advance rejected: pos=%1 cursor=%2 cur=%3 (cursor mismatch)")
                       .arg(m_pos).arg(m_cursor).arg(cur);
        return;
    }
    if (!currentScreenPresented()) {
        if (lcUi().isDebugEnabled())
            qCDebug(lcUi).noquote()
                << QStringLiteral("[ui] slideshow advance rejected: pos=%1 cursor=%2 (no receipt)")
                       .arg(m_pos).arg(m_cursor);
        return;
    }
    const int next = nextScreen(cur, +1);
    if (next < 0) { stopPlaying(tr("End reached · slideshow stopped")); return; }
    act(next, +1);
    //   循环到同一屏（只有一屏时）没有换屏 ⇒ 重新起一段停留。
    if (m_playing && next == cur && m_cursor == cur && m_keyCount > 0) {
        m_shownAtMs = nowMs();
        armBeat();
    }
}

//   播放状态**唯一出口**：改完 `m_playing` 就调这里。
//   先同步申请/归还系统抑制，再发信号（顺序固定：抑制不会晚于 QML 的状态）。
void ViewerModel::notifyPlayingChanged()
{
    if (m_inhibit) m_inhibit->setActive(m_playing);
    emit playingChanged();
}

void ViewerModel::stopPlaying(const QString &noticeText)
{
    if (!m_playing) return;
    m_playing = false;
    cancelBeat();
    clearPendingNav();
    notifyPlayingChanged();
    if (!noticeText.isEmpty()) emit notice(noticeText);
}

void ViewerModel::setPlaying(bool on)
{
    if (!on) {
        //   ★ 任何一次 `setPlaying(false)` 都**先清闹钟**（不管当时是不是在播放）
        //     —— 不依赖"闹钟只在播放态存在"这条不变量。
        cancelBeat();
        clearPendingNav();
        if (m_playing) stopPlaying(QString());
        return;
    }
    if (m_playing) return;
    clearPendingNav();
    if (!m_seq || m_seq->count() <= 0) return;
    //   条漫：自动滚动（匀速）。判据是"还在不在底部"，与翻页无关。
    if (m_webtoon) {
        const qreal dpr = (m_dpr > 0) ? m_dpr : 1.0;
        const qreal vh = m_viewportPx.isEmpty() ? 0 : m_viewportPx.height() / dpr;
        if (webtoonDocScroll() >= webtoonScrollMaxDoc() - 1e-9) {
            emit notice(tr("End of list"));
            return;
        }
        m_playing = true;
        m_wtLastMs = 0;
        notifyPlayingChanged();
        return;
    }
    //   已经在最后一屏（不循环 / 区间到头）⇒ **不回到开头**，只给"到头"的瞬时提示
    if (nextScreen(screenStart(m_pos), +1) < 0) {
        emit notice(tr("End of list"));
        return;
    }
    m_playing = true;
    //   屏幕上这一屏已经拿到呈现回执 ⇒ 停留从开播这一刻起算；
    //   还没呈现则等它的回执到了再挂钟（framePresented 里）。
    if (currentScreenPresented()) {
        m_shownAtMs = nowMs();
        armBeat();
    }
    notifyPlayingChanged();
}

void ViewerModel::togglePlaying()
{
    setPlaying(!m_playing);
}

//   改间隔：**立即生效** —— 按这一屏已经停留的时间用新间隔重算剩余。
void ViewerModel::setIntervalMs(int ms)
{
    const int want = qMax(app::kMinSlideshowIntervalMs, ms);
    if (m_intervalMs == want) return;
    const int old = m_intervalMs;
    m_intervalMs = want;
    //   ★ 诊断（debug）：记录当前 viewer 的调速；全局默认的改动见 UiModel。
    if (lcUi().isDebugEnabled()) {
        qCDebug(lcUi).noquote()
            << QStringLiteral("[ui] viewer interval: %1 -> %2 ms (playing=%3 pos=%4 cursor=%5)")
                   .arg(old).arg(want).arg(m_playing ? 1 : 0).arg(m_pos).arg(m_cursor);
    }
    emit intervalChanged();
    if (m_playing) armBeat();   // 按剩余时间重挂：改间隔不重启这一屏的停留
}

// ══ 视图态（viewer 领域）：fit 只是命令，状态只有 zoom + pan ════════════════
//   几何全部走 `gpuscale`（`zoomForFit` / `panForAnchoredZoom` / `makePlan`），本类只持有状态。
//   重算每个条目在窗口里的**可见切片**（几何**只有这一处**；QML 照着摆）。
//   `x/y/w/h` 逻辑像素（窗口坐标）；`panDevX/panDevY` 设备像素（= 切片在缩放后图像里的起点，
//   与 `m_panX/Y` 同一口径）。看不见的条目 ⇒ 宽高为 0。
void ViewerModel::recalcTiles()
{
    //   ★ 两个口径必须分开（用户 2026-12-09"双幅按高度对齐"）：
    //     · `kBase` = 画布口径（源像素 → 逻辑像素）= zoom/dpr：**画布整体**用它；
    //     · `k_i`   = 第 i 页自己的 = kBase × (画布高 / 本页高)：双幅时矮的那页放大到同高。
    //     等高时 k_i == kBase（老行为）。
    const QSize c = canvasSize();
    const qreal dpr = (m_dpr > 0) ? m_dpr : 1.0;
    const qreal kBase = (m_zoom > 0) ? m_zoom / dpr : 0.0;
    const bool  twoUp = (m_layout == app::Layout::Double) && m_keyCount > 1;
    const qreal cw = c.width() * kBase, ch = c.height() * kBase;
    const qreal winW = m_viewportPx.width() / dpr, winH = m_viewportPx.height() / dpr;
    const qreal offX = qMax<qreal>(0, (winW - cw) / 2);   // 画布比窗口小 ⇒ 居中
    const qreal offY = qMax<qreal>(0, (winH - ch) / 2);
    //   每页在画布里的 x：A 在左，B 接在 A 的实际显示宽度后面；
    //   空位（两页之一没图）仍然**占一半**，另一页不失位（用户 2026-12-08）。
    //   ★ 宽度按**源尺寸**（降采样图只是纹理小，几何不变）。
    const QSize srcA = itemSourceSize(m_shownItemA);
    const qreal wA = (!m_imageA.isNull() && kBase > 0 && !srcA.isEmpty())
                         ? srcA.width() * kBase * pageHeightAlign(0) : 0.0;

    for (int i = 0; i < 2; ++i) {
        m_tile[i] = TileGeom{};
        m_tileSrc[i] = QRect();
        m_tileScale[i] = 1.0;
        const QImage img = (i == 0) ? m_imageA : m_imageB;
        if (img.isNull() || m_viewportPx.isEmpty() || !(kBase > 0)) continue;
        //   ★ 几何用**源尺寸**；源尺寸未知才退回纹理尺寸（只为健壮性）。
        const QSize srcSize = (i == 0) ? srcA : itemSourceSize(m_shownItemB);
        const QSize geom = srcSize.isEmpty() ? img.size() : srcSize;
        const qreal k = kBase * pageHeightAlign(i);          // 源像素 → 逻辑像素（本页）
        const qreal w = geom.width() * k, h = geom.height() * k;
        const qreal cx = (i == 0) ? 0.0
                       : (twoUp ? ((m_imageA.isNull() || m_imageB.isNull()) ? cw / 2 : wA)
                                : 0.0);
        const qreal sx = offX + cx - m_panX / dpr;
        const qreal sy = offY + (ch - h) / 2 - m_panY / dpr;   // 按画布高垂直居中（对齐后为 0）
        const qreal l = qMax<qreal>(0, sx), t = qMax<qreal>(0, sy);
        const qreal r = qMin<qreal>(winW, sx + w), b = qMin<qreal>(winH, sy + h);
        if (r - l < 0.5 || b - t < 0.5) continue;
        m_tile[i].x = l;
        m_tile[i].y = t;
        m_tile[i].w = r - l;
        m_tile[i].h = b - t;
        m_tile[i].panDevX = (l - sx) * dpr;
        m_tile[i].panDevY = (t - sy) * dpr;
    }
    //   ★ 页模式也往**同一份留存清单**里填（用户 2026-12-09）：一页到了就填一条，
    //     不等两页齐 —— "缺图先不画、回来了再画一次"这条路本身就要靠它验证。
    //     口径与条漫一致：`scale` = 物理像素/源像素（= zoom），
    //     目标矩形 = 切片（物理像素），原图矩形 = 目标矩形按 scale 反推。
    if (!m_webtoon) {
        const qreal dpr = (m_dpr > 0) ? m_dpr : 1.0;
        int slot = 0;
        for (int i = 0; i < 2 && slot < m_slots.size(); ++i) {
            const QImage img = (i == 0) ? m_imageA : m_imageB;
            if (img.isNull() || m_tile[i].w <= 0.5 || m_tile[i].h <= 0.5) continue;
            //   每页**自己的**缩放（双幅按高对齐；单幅/等高时 = m_zoom）
            const qreal sc = ((m_zoom > 0) ? m_zoom : 1.0) * pageHeightAlign(i);
            const QSize srcSize = (i == 0) ? itemSourceSize(m_shownItemA)
                                           : itemSourceSize(m_shownItemB);
            const QSize geom = srcSize.isEmpty() ? img.size() : srcSize;
            QRect dst(qRound(m_tile[i].x * dpr), qRound(m_tile[i].y * dpr),
                      qRound(m_tile[i].w * dpr), qRound(m_tile[i].h * dpr));
            if (dst.width() < 1) dst.setWidth(1);
            if (dst.height() < 1) dst.setHeight(1);
            //   切片在源图里的起点 = 切片的 pan（设备像素）/ scale —— **源坐标**
            QRect src(qRound(m_tile[i].panDevX / sc), qRound(m_tile[i].panDevY / sc),
                      qRound(dst.width() / sc), qRound(dst.height() / sc));
            src = src.intersected(QRect(0, 0, geom.width(), geom.height()));
            if (src.isEmpty()) continue;
            m_tileSrc[i] = src;
            m_tileScale[i] = sc;
            //   精确源起点（带小数）：渲染侧据此算采样原点，不再从取整后的 src 反推
            //   ★ 整幅 = 这一页按 sc 缩放后的框；off = 整幅(0,0) 在画布里的位置（= pan − 切片左上）
            const QSize full(qMax(1, int(std::ceil(geom.width() * sc))),
                             qMax(1, int(std::ceil(geom.height() * sc))));
            const QPoint off(qRound(m_tile[i].panDevX) - dst.x(), qRound(m_tile[i].panDevY) - dst.y());
            //   ★ 传**源尺寸**：纹理可能是降采样图，渲染侧按 纹理/源 换算（2026-12-12）。
            m_slots[slot]->setTile(i, img, geom, src, dst, sc, full, off,
                                   hugeSourceForItem(i == 0 ? m_shownItemA : m_shownItemB));
            ++slot;
        }
        for (; slot < m_slots.size(); ++slot) m_slots[slot]->clear();
    }
    updateTileCoverageState();
    emit surfacesChanged();
}

bool ViewerModel::screenHasVisibleDirectTile() const
{
    if (!m_seq || m_webtoon) return false;
    for (int i = 0; i < 2; ++i) {
        if (m_tile[i].w <= 0.5 || m_tile[i].h <= 0.5) continue;
        const int item = (i == 0) ? m_shownItemA : m_shownItemB;
        if (item >= 0 && m_directItems.contains(item)) return true;
    }
    return false;
}

//   DirectTile 的源行是否已经覆盖当前视口（含 tile 核余量；顺序写，写完底部即含上方）。
bool ViewerModel::tileRowsCoverViewport() const
{
    if (!m_tileRender || m_webtoon) return true;
    for (int i = 0; i < 2; ++i) {
        if (m_tile[i].w <= 0.5 || m_tile[i].h <= 0.5) continue;
        const int item = (i == 0) ? m_shownItemA : m_shownItemB;
        if (!m_directItems.contains(item)) continue;
        const auto store = m_bigStores.value(item);
        if (!store) return false;
        const QRect src = m_tileSrc[i];
        if (src.isEmpty()) continue;
        qint64 need = qint64(src.bottom()) + 1;
        //   makeTilePlans 的源范围会在可见区上下再加核支撑（最大 Lanczos3 × 降采样比）。
        if (m_tileScale[i] > 0.0)
            need += qint64(std::ceil(3.0 / m_tileScale[i])) + 3;
        need = qMin<qint64>(need, store->size().height());
        if (qint64(store->writtenRows()) < need) return false;
    }
    return true;
}

void ViewerModel::updateTileCoverageState()
{
    const bool covered = m_tileRender && !m_webtoon
                         && screenHasVisibleDirectTile() && tileRowsCoverViewport();
    if (covered == m_tileCoverageDataReady) return;
    m_tileCoverageDataReady = covered;
    //   源行齐了不代表当前帧已经在渲染线程看到它：WaitingCoverage → WaitingFrame
    //   让 FrameAnimation 跑起来，下一帧回调（framePresented）才接受回执。
    const Presentation old = m_presentation;
    if (m_presentation == Presentation::WaitingCoverage && covered)
        m_presentation = Presentation::WaitingFrame;
    else if (m_presentation == Presentation::WaitingFrame && !covered
             && screenHasVisibleDirectTile())
        m_presentation = Presentation::WaitingCoverage;
    qCDebug(lcUi).noquote()
        << QStringLiteral("[ui] tile cover %1: pos=%2 cursor=%3 frame=%4")
               .arg(covered ? QStringLiteral("ready") : QStringLiteral("pending"))
               .arg(m_pos).arg(m_cursor).arg(m_presentedFrameCount);
    if (m_presentation != old)
        emit presentationPendingChanged();
}

//   画布尺寸（源像素口径，还没乘 zoom）：**双幅 = 两页拼成一张画布**。
//     · 单幅 = 那一条；
//     · 双幅 = 宽相加、高取大（两页不等高时按高的那个当画布，各自垂直居中）；
//     · 双幅但只有一页有图（另一格是坏的 / 还没到）= **空位照样占一半**，
//       否则有图那页会突然占满整幅（设计：坏的那一格留空，另一页不失位）。
//   ★ 用户 2026-12-08：双幅必须当成**一个画布**一起缩放/拖拽 —— 以前按"半宽的盒子"
//     分别算，两页各自夹在自己的半幅里，永远拼不到一起（看着就是"两张分开的"）。
//   某一条的**源尺寸**（几何口径）。条目未知 / 尺寸未知 ⇒ 空。
//   ★ 降采样只改纹理分辨率，不改这一页有多大 ⇒ 几何必须用它（2026-12-12）。
QSize ViewerModel::itemSourceSize(int item) const
{
    if (!m_seq || item < 0 || item >= m_seq->count()) return {};
    const QSize sz = m_seq->at(item).size;
    return (sz.isValid() && !sz.isEmpty()) ? sz : QSize();
}

//   一屏（1~2 条）的**源画布**：与下面 canvasSize() 同一组式子，但输入是源尺寸。
//   ★ 双幅**按高度对齐**（用户 2026-12-09）：两页显示**同高**，各自按自己的宽高比缩放，
//     合并成一张画布后再交给 fit 模式算整体 zoom。
//     ⇒ 画布高 H = max(hA, hB)；页 i 的宽贡献 = w_i × H/h_i。
QSize ViewerModel::screenSourceCanvas(const QVector<int> &items) const
{
    const QSize a = itemSourceSize(items.value(0, -1));
    const QSize b = itemSourceSize(items.value(1, -1));
    if (a.isEmpty() && b.isEmpty()) return QSize();
    const bool twoUp = (m_layout == app::Layout::Double) && items.size() > 1;
    if (a.isEmpty() || b.isEmpty()) {
        //   两页之一没有源尺寸（缺图 / 还没扫到）：空位仍占一半（用户 2026-12-08）。
        const QSize one = a.isEmpty() ? b : a;
        return twoUp ? QSize(one.width() * 2, one.height()) : one;
    }
    if (!twoUp) return a;
    const qreal H = qMax(a.height(), b.height());
    const qreal wa = a.width() * H / qreal(a.height());
    const qreal wb = b.width() * H / qreal(b.height());
    return QSize(int(std::ceil(wa + wb)), int(std::ceil(H)));
}

QSize ViewerModel::canvasSize() const
{
    //   ★ 只认**屏幕上那几条**的源尺寸；解码图可能只是降采样纹理。
    QVector<int> shown;
    if (m_shownItemA >= 0) shown << m_shownItemA;
    if (m_keyCount > 1 && m_shownItemB >= 0) shown << m_shownItemB;
    return screenSourceCanvas(shown);
}

//   双幅里第 i 页的**画布对齐系数**（相对"同一缩放"要多缩多少）：H/h_i。
//   两页等高时是 1（老行为）；不等高时矮的那页放大到同高（用户 2026-12-09）。
qreal ViewerModel::pageHeightAlign(int i) const
{
    //   ★ 对齐系数按**源尺寸**算（两页的源高比），与纹理是否降采样无关。
    const QSize sz = itemSourceSize((i == 0) ? m_shownItemA : m_shownItemB);
    if (sz.isEmpty() || sz.height() <= 0) return 1.0;
    const QSize a = itemSourceSize(m_shownItemA);
    const QSize b = itemSourceSize(m_shownItemB);
    if (a.isEmpty() || b.isEmpty()) return 1.0;
    const qreal H = qMax(a.height(), b.height());
    return H / qreal(sz.height());
}

void ViewerModel::setFitMode(int m)
{
    m = qBound(0, m, 3);
    if (m_fitMode != m) {
        m_fitMode = m;
        emit fitModeChanged();
    }
    applyFit();          // 点 fit = 命令：算一次 zoom、pan 归 0
}

void ViewerModel::setZoom(qreal v)
{
    if (!(v > 0) || qFuzzyCompare(m_zoom, v)) return;
    m_zoom = v;
    emit zoomChanged();
    recalcTiles();
    //   条漫的列宽不跟页模式 `zoom` 走（它有自己的 `m_wtScale`）⇒ 这里不用处理
}

void ViewerModel::setPanX(qreal v)
{
    if (qFuzzyCompare(m_panX, v)) return;
    m_panX = v;
    emit panChanged();
    recalcTiles();
}

void ViewerModel::setPanY(qreal v)
{
    if (qFuzzyCompare(m_panY, v)) return;
    m_panY = v;
    emit panChanged();
    recalcTiles();
}

void ViewerModel::setZoomLocked(bool on)
{
    if (m_zoomLocked == on) return;
    m_zoomLocked = on;
    emit zoomLockedChanged();
}

void ViewerModel::setOsdVisible(bool on)
{
    if (m_osdVisible == on) return;
    m_osdVisible = on;
    emit osdVisibleChanged();
}

void ViewerModel::setScaleAlgorithm(const QString &key)
{
    // 键串 → 枚举 → 规范化键（唯一映射在 gpuscale）
    const QString k = QLatin1String(gpuscale::algorithmKey(gpuscale::algorithmFromKey(key)));
    if (m_scaleAlgorithm == k) return;
    const auto isCpu = [](const QString &a) {
        return a == QStringLiteral("smooth") || a == QStringLiteral("nearest");
    };
    const bool wasSmooth = isCpu(m_scaleAlgorithm);
    m_scaleAlgorithm = k;
    emit scaleAlgorithmChanged();
    if (wasSmooth != isCpu(k)) {
        pruneBigDecode();
        reconcile();
    }
}

void ViewerModel::setTileRender(bool on)
{
    if (m_tileRender == on) return;
    m_tileRender = on;
    qCDebug(lcUi).noquote() << QStringLiteral("[ui] viewer: tile render -> %1")
                                   .arg(m_tileRender ? QStringLiteral("on") : QStringLiteral("off"));
    emit tileRenderChanged();
    pruneBigDecode();
    invalidateSurfaces();
    reconcile();
}

void ViewerModel::setRevealTilesAsTheyArrive(bool on)
{
    if (m_revealTilesAsTheyArrive == on) return;
    m_revealTilesAsTheyArrive = on;
    evaluateScreen();
    invalidateSurfaces();
}

void ViewerModel::setSoftwareBackend(bool on)
{
    if (m_softwareBackend == on) return;
    m_softwareBackend = on;
    pruneBigDecode();
    reconcile();
}

void ViewerModel::setViewport(qreal logicalW, qreal logicalH, qreal dpr)
{
    if (!(dpr > 0)) dpr = 1.0;
    const QSize vp(qMax(1, qRound(logicalW * dpr)), qMax(1, qRound(logicalH * dpr)));
    if (vp == m_viewportPx && qFuzzyCompare(dpr, m_dpr)) return;
    const QSize oldVp = m_viewportPx;
    //   ★ dpr 变了（窗口被拖到另一块屏）：`zoom` / `pan` 都是**设备像素**口径，
    //     按 dpr 的比例一起缩放 ⇒ **逻辑倍率不变**（同一张图在 1x / 2x 屏上看起来一样大）。
    //     不这么做的话，从 1x 屏拖到 2x 屏，图会缩成一半（"画面变了"）。
    const qreal oldDpr = m_dpr;
    if (!qFuzzyCompare(oldDpr, dpr) && !m_viewportPx.isEmpty()) {
        const qreal k = dpr / oldDpr;
        const qreal z0 = m_zoom;
        m_zoom   = qBound(qreal(0.02), m_zoom * k, qreal(64.0));
        m_panX  *= k;
        m_panY  *= k;
        //   验收用（PHOTOSET_LOG=debug）：跨 dpi 显示器时这一行能证明"视口交接收到了什么"
        qCDebug(lcUi).noquote()
            << QStringLiteral("[ui] viewport: %1x%2 dpr=%3 (was %4); zoom %5 -> %6")
                   .arg(vp.width()).arg(vp.height()).arg(dpr).arg(oldDpr)
                   .arg(z0).arg(m_zoom);
        emit zoomChanged();
        emit panChanged();
    }
    //   诊断（`--log-level debug`）：窗口缩放 / 换屏时看一眼"模型收到的视口"
    //   —— 画布组件的几何全由它推出来，这条日志是排"拖窗口几何不跟着变"的第一手证据。
    if (!qFuzzyCompare(qreal(vp.width()), qreal(oldVp.width()))
        || !qFuzzyCompare(qreal(vp.height()), qreal(oldVp.height()))) {
        qCDebug(lcUi).noquote()
            << QStringLiteral("[ui] viewport: %1x%2 dpr=%3 (was %4x%5 dpr=%6)")
                   .arg(vp.width()).arg(vp.height()).arg(dpr)
                   .arg(oldVp.width()).arg(oldVp.height()).arg(oldDpr);
    }
    m_viewportPx = vp;
    m_dpr = dpr;
    //   视口变了（窗口/版面/dpr）：**还没自由缩放** ⇒ 按当前 fit 重算。
    //   ★ 与「锁定缩放」**无关**（2026-12-08 修）：锁定的语义是"换页不重算倍率"，
    //     不是"窗口大小变了也不管" —— 否则「适应宽度 / 适应高度」在改窗口大小后就不再
    //     适应了（用户实测：放大窗口，图仍停在旧尺寸，两边留白）。
    //     真·自由缩放（滚轮 / 档位改过 zoom）才让 fit 让位，保持用户定的那个倍率。
    if (!m_freeZoom && !m_webtoon) applyFit();     // 条漫的 zoom 是列宽倍率，fit 无意义
    //   ★ **自由缩放/锁定时也要把 pan 夹回新范围**：渲染侧（`gpuscale::makePlan`）会自己夹，
    //     但 VM 里若留着越界的 pan，拖拽第一次就会把"差量"一次性补出来 = **画面跳变**
    //     （用户 2026-11-03 报的"放大后切换窗口再拖，画面会跳"就是这个）。
    clampPan();
    recalcTiles();                // 视口 / dpr 变了 ⇒ 切片几何与居中偏移都变了
    if (m_webtoon) {              // 条漫：布局与设备无关，换屏只改 colW ⇒ 只作废清单
        invalidateSurfaces();
        emit webtoonScrollYChanged();
        scheduleDecodeWindow();
    }
}

// ══ 条漫（Webtoon）模式（2026-12-08）═════════════════════════════════════════
//   **单一事实源**：位置只有一份 —— `m_pos`（条目）+ `m_wtOffsetPx`（条目内**源像素**）。
//     · 页模式：一屏 = 一条/一对 ⇒ 偏移恒为 0，位置就是 `m_pos`；
//     · 条漫：滚动量是**派生量**（`itemY(m_pos) + 偏移 × 列宽/源宽`），不另存一份；
//       UI 拖动/滚轮改的是滚动量，setter 反解成 (条目, 偏移) 写回同一份位置。
//   ⇒ 切模式**不需要同步任何状态**（以前存一份页模式 zoom、退出时再写回 `m_pos`，都是症状）。
//
//   缩放也各有各的基准，互不拷贝：
//     · 页模式 `m_zoom` = 设备像素/源像素（绝对倍率）；
//     · 条漫 `m_wtScale` = **列宽倍率**（1 = 满宽）。
//   列宽 `W = 视口宽 × m_wtScale`；每条等比缩放到列宽、高 `h_i = size.h × W / size.w`、无间隙堆叠。
//   ★ 尺寸用序列里的 `Item::size`（扫描期已知），不等解码 —— 滚动不会因为"还没解出来"而跳版；
//     尺寸未知的条目按方图占位（与占位图同口径）。
// ══ 条漫布局：**与设备无关**（用户 2026-12-09 定的稳定解）══════════════════════
//   colWidth           = max_i(srcW_i)                ← 最宽那条（顺序无关）
//   itemScale_i        = colWidth / srcW_i            ← 逐条
//   itemOffsetHeight_i = ceil(itemScale_i × srcH_i)   ← 整数网格
//   itemOffset_i       = 前序累加；totalHeight = 全部累加
//   到屏幕只有一个入口：globalScale = 视口宽 × 列宽倍率 / colWidth。
//   ★ 顶边换算**每条取整一次**、相邻两条共用同一个值，框高 = 两条顶边相减 ——
//     所以 1px 不会累积（把每条高度单独取整再累加，n 条就漂 ≤n 像素）。
int ViewerModel::webtoonColWidth() const
{
    if (m_wtColWidth > 0) return m_wtColWidth;
    int w = 0;
    const int n = m_seq ? m_seq->count() : 0;
    for (int i = 0; i < n; ++i) w = qMax(w, m_seq->at(i).size.width());
    m_wtColWidth = (w > 0) ? w : kPlaceholderW;
    return m_wtColWidth;
}

qreal ViewerModel::webtoonItemScale(int i) const
{
    const int sw = (m_seq && i >= 0 && i < m_seq->count()) ? m_seq->at(i).size.width() : 0;
    return qreal(webtoonColWidth()) / qreal(qMax(1, sw > 0 ? sw : kPlaceholderW));
}

void ViewerModel::webtoonEnsureLayout() const
{
    const int n = m_seq ? m_seq->count() : 0;
    //   ★ 条目数变了也必须重建（扫描期条目是**追加**的；漏掉一次就会越界读）
    if (m_wtLayoutValid && m_wtItemOffset.size() == n) return;
    m_wtItemOffset.resize(n);
    m_wtItemHeight.resize(n);
    qint64 acc = 0;
    const qreal kMax = 1e9;
    for (int i = 0; i < n; ++i) {
        const QSize sz = m_seq->at(i).size;
        const qreal sh = (sz.isValid() && sz.height() > 0) ? qreal(sz.height()) : qreal(kPlaceholderW);
        const int h = int(qBound<qreal>(1.0, std::ceil(webtoonItemScale(i) * sh), kMax));
        m_wtItemOffset[i] = int(qMin<qreal>(qreal(acc), kMax));
        m_wtItemHeight[i] = h;
        acc += h;
    }
    m_wtTotalHeight = int(qMin<qreal>(qreal(acc), kMax));
    m_wtLayoutValid = true;

    //   ── 业务状态快照的 `sequence`（设计 23 §1）：内容身份 + 源尺寸 + 文档单位几何 ──
    //   ★ 身份在**扫描期**确定：换源时 `setSequence` 清空 → 整份重新发号；扫描长进时
    //     只为新增的下标续号（已有条目的 contentId 不变 ⇒ 像素/纹理不被误当作废）。
    if (m_wtContentIds.size() > n) m_wtContentIds.resize(n);
    while (m_wtContentIds.size() < n) m_wtContentIds.push_back(m_wtNextContentId++);
    auto seq = std::make_shared<app::WtSequence>();
    seq->colWidth = webtoonColWidth();
    seq->items.reserve(n);
    for (int i = 0; i < n; ++i) {
        const QSize sz = m_seq->at(i).size;
        app::WtItem it;
        it.contentId = m_wtContentIds.at(i);
        it.srcSize = QSize((sz.isValid() && sz.width() > 0) ? sz.width() : kPlaceholderW,
                           (sz.isValid() && sz.height() > 0) ? sz.height() : kPlaceholderW);
        it.itemHeight = m_wtItemHeight.at(i);
        it.offset = m_wtItemOffset.at(i);
        seq->items.push_back(it);
    }
    m_wtSeq = std::move(seq);
}

//   列宽（设备像素）：**业务快照的 column.colW**（设计 23 §1）。
//   ★ 先取整再当几何起点（`G = colW / colWidth`），不是"用未取整的倍率算完再取整"——
//     设计里所有设备几何都从 `(S, colW)` 这一份现算，CPU 对照路径与 GPU 管线必须同源。
int ViewerModel::webtoonColWPx() const
{
    if (m_viewportPx.isEmpty()) return 1;
    const qreal zoom = (m_wtScale > 0) ? m_wtScale : 1.0;
    return qMax(1, qRound(qreal(m_viewportPx.width()) * zoom));
}

qreal ViewerModel::webtoonGlobalScale() const
{
    if (m_viewportPx.isEmpty()) return 1.0;
    return qreal(webtoonColWPx()) / qreal(webtoonColWidth());
}

//   ★★ 滚动位置 = (条目 + 条目内源像素 × itemScale)，**与设备无关**（用户 2026-12-09）。
//     到屏幕只有一次减法 + 一次乘法：`screen = (itemOffset − scroll) × globalScale`。
//     不许把滚动先换算成设备像素再减 —— 那是把两个层面搅在一起（"混用逻辑/物理像素"）。
qreal ViewerModel::webtoonDocScroll() const
{
    webtoonEnsureLayout();
    const int i = webtoonIndex();
    if (i < 0 || i >= m_wtItemOffset.size()) return 0.0;
    return m_wtItemOffset[i] + m_wtOffsetPx * webtoonItemScale(i);
}

qreal ViewerModel::webtoonScrollMaxDoc() const
{
    webtoonEnsureLayout();
    const int winH = m_viewportPx.isEmpty() ? 0 : m_viewportPx.height();
    const qreal G = webtoonGlobalScale();
    //   窗高在设备像素 ⇒ 换回不依赖设备的单位：winH / G
    return qMax<qreal>(0.0, qreal(m_wtTotalHeight) - (G > 0 ? qreal(winH) / G : 0.0));
}

//   ★★ 滚动在设备像素里**只取整一次**（2026-12-10 重写滚动缓冲时定）：
//     条目的文档位置与滚动位置各自取整，然后相减 ⇒ 条目之间的相对位置逐帧**不变**
//     （整窗刚性平移）。以前每条 `round((off − scroll) × G)`：滚动量带小数时，
//     相邻两条的舍入方向可能不同 ⇒ 它们每帧相对抖 ±1 行，画布就不是一块能平移的光栅。
qint64 ViewerModel::webtoonItemPxTop(int i) const
{
    webtoonEnsureLayout();
    if (i < 0 || i >= m_wtItemOffset.size()) return 0;
    return qRound64(qreal(m_wtItemOffset[i]) * webtoonGlobalScale());
}

qint64 ViewerModel::webtoonItemPxBottom(int i) const
{
    webtoonEnsureLayout();
    if (i < 0 || i >= m_wtItemOffset.size()) return 0;
    const qreal bottom = qreal(m_wtItemOffset[i]) + qreal(m_wtItemHeight[i]);
    return qRound64(bottom * webtoonGlobalScale());
}

qint64 ViewerModel::webtoonScrollPxValue() const
{
    return qRound64(webtoonDocScroll() * webtoonGlobalScale());
}

int ViewerModel::webtoonScreenTop(int i) const
{
    return int(webtoonItemPxTop(i) - webtoonScrollPxValue());
}

int ViewerModel::webtoonScreenBottom(int i) const
{
    return int(webtoonItemPxBottom(i) - webtoonScrollPxValue());
}

int ViewerModel::webtoonBoxH(int i) const
{
    return webtoonScreenBottom(i) - webtoonScreenTop(i);   // 两条边界相减（共用同一组取整）
}

//   框高（设备像素，采样几何用）：ceil —— 与布局的 `itemOffsetHeight = ceil(itemScale×srcH)`
//   同一口径（用户 2026-12-10）。**不能**拿两条 qRound 边相减：小数高时它每帧在
//   ⌊h⌋/⌈h⌉ 之间翻，渲染侧的 `full` 就每帧变 ⇒ 行带白重烘。
int ViewerModel::webtoonBoxHPx(int i) const
{
    webtoonEnsureLayout();
    if (i < 0 || i >= m_wtItemHeight.size())
        return 1;
    return qMax(1, int(std::ceil(double(m_wtItemHeight.at(i)) * webtoonGlobalScale())));
}

//   对 QML 的滚动量是**逻辑像素**（滚轮/拖拽的单位），内部一律设备像素。
qreal ViewerModel::webtoonScrollY() const
{
    const qreal dpr = (m_dpr > 0) ? m_dpr : 1.0;
    return webtoonDocScroll() * webtoonGlobalScale() / dpr;
}

//   拖 / 滚 / 跳：把滚动量**反解**回 (条目, 条目内源像素) 写进同一份位置
//   当前条目 = 位置本身（**不是**从滚动量反查出来的第二份状态）
int ViewerModel::webtoonIndex() const
{
    if (!m_seq || m_seq->count() <= 0) return 0;
    return qBound(0, m_pos, m_seq->count() - 1);
}

void ViewerModel::setWebtoonScrollY(qreal y)
{
    //   ★★ 用户 2026-12-09："**scroll 是一个单向的通知，每帧通知 offset，除此之外什么都不干**；
    //      解码基于 y 去解码；画布基于 y 去绘制。"
    //   ⇒ 这里只做三件事：夹取、写状态、发通知。**不重算清单、不重拍解码窗口**。
    if (!m_seq || m_seq->count() <= 0) return;
    const qreal dpr = (m_dpr > 0) ? m_dpr : 1.0;
    const qreal G = webtoonGlobalScale();
    if (!(G > 0)) return;
    //   QML 给的是**逻辑像素** ⇒ 换回不依赖设备的单位，夹在 [0, totalHeight − 窗高/G]
    const qreal want = qBound<qreal>(0.0, y * dpr / G, webtoonScrollMaxDoc());
    const qreal oldScroll = webtoonDocScroll();
    if (qAbs(want - oldScroll) < 1e-6) return;

    webtoonEnsureLayout();
    int lo = 0, hi = m_wtItemOffset.size() - 1, item = 0;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        if (qreal(m_wtItemOffset.at(mid)) <= want) { item = mid; lo = mid + 1; }
        else hi = mid - 1;
    }
    const int oldItem = m_pos;
    m_pos = item;
    const qreal k = webtoonItemScale(item);              // 不依赖设备的单位 / 源像素
    m_wtOffsetPx = (k > 0) ? (want - qreal(m_wtItemOffset.at(item))) / k : 0.0;

    //   清单作废（画布下次取清单时现算）+ 通知画布重画
    invalidateSurfaces();
    emit webtoonScrollYChanged();
    if (item != oldItem) emit currentChanged();
    //   解码窗口：**合并到一次定时器**里重拍（不在滚动路径上做）
    scheduleDecodeWindow();
}

//   可见区间的首条目：按**屏幕顶边**二分（单调）。没有可见条目 ⇒ -1
int ViewerModel::webtoonFirstVisible(qreal docScroll) const
{
    webtoonEnsureLayout();
    const int n = m_wtItemOffset.size();
    if (n <= 0) return -1;
    int lo = 0, hi = n - 1, item = 0;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        if (qreal(m_wtItemOffset.at(mid)) <= docScroll) { item = mid; lo = mid + 1; }
        else hi = mid - 1;
    }
    return item;
}

//   窗口里可见的条目（按顺序）。滚动方向、解码窗口、并发上限都用这一份。
QVector<int> ViewerModel::webtoonVisibleItems() const
{
    QVector<int> vis;
    if (!m_seq || m_seq->count() <= 0 || m_viewportPx.isEmpty()) return vis;
    webtoonEnsureLayout();
    const int winH = m_viewportPx.height();
    const int start = qMax(0, webtoonFirstVisible(webtoonDocScroll()));
    const int n = qMin(m_seq->count(), m_wtItemOffset.size());
    for (int i = start; i < n; ++i) {
        if (webtoonScreenTop(i) >= winH) break;
        if (webtoonScreenBottom(i) > 0) vis << i;
        if (vis.size() >= kSlotMax) break;
    }
    return vis;
}

//   槽位池按需增长（上限 kSlotMax）。**播放中只增不减**：滚动时视口内条数会 ±1，
//   一减就会让 QML 的 Repeater 重建委托（比重画一遍贵得多）。停下后再收。
void ViewerModel::ensureSlotCapacity(int want)
{
    want = qBound(int(kSlotMin), want, int(kSlotMax));
    if (want > m_slots.size()) {
        while (m_slots.size() < want) m_slots.push_back(new WebtoonSlot(this));
    } else if (want < m_slots.size() && !m_playing) {
        while (m_slots.size() > want) {
            WebtoonSlot *sl = m_slots.takeLast();
            sl->clear();
            sl->deleteLater();               // QML 可能还持有引用
        }
    }
}

//   这一帧"要"的条目 = 可见 + **下一条**（用户 2026-12-09："只向前多上传一张"）。
//   屏外只此一张：不向上预取（向上是用户不可控的进度），也不多备一屏。
//   它是**派生量**（由 scroll 现算），同时是"解码结果不许释放"和"源纹理池 wanted"的判据。
QVector<int> ViewerModel::webtoonPlacedItems() const
{
    QVector<int> out = webtoonVisibleItems();
    const int n = m_seq ? m_seq->count() : 0;
    if (!out.isEmpty()) {
        const int next = out.last() + 1;
        if (next < n && out.size() < kSlotMax) out << next;
    }
    return out;
}

//   清单作废：下一次画布取清单时**现算**（用户 2026-12-09："画布基于 y 去绘制"）
void ViewerModel::invalidateSurfaces()
{
    m_surfValid = false;
    emit surfacesChanged();
}

//   解码窗口重拍**合并**：一帧内多次通知（滚动 + 缩放）只跑一次 reconcile。
//   ★ 绝不能放在 `setWebtoonScrollY()` 里同步跑 —— 那是滚动路径上的语法糖债
//     （要遍历条目表、算并发上限、派活）。
void ViewerModel::scheduleDecodeWindow()
{
    if (m_decodeWindowPending) return;
    m_decodeWindowPending = true;
    QMetaObject::invokeMethod(this, [this] {
        m_decodeWindowPending = false;
        reconcile();
    }, Qt::QueuedConnection);
}

// ══ 条漫：业务状态快照 + 解码节点用的几何（设计 23）════════════════════════════
//   ★ 设备几何只有一组式子（§1.3）：G = colW/colWidth、docTop = round(offset×G)、
//     docH = docTop[i+1]−docTop[i]、boxH = ceil(itemHeight×G)、srcPerDst = srcW/colW。
//     CPU 对照路径（`recalcSlots`）与 GPU 管线都从这份 (S, colW) 派生 —— 单一事实源。
app::WtSnapshot ViewerModel::webtoonSnapshot() const
{
    app::WtSnapshot s;
    if (!m_webtoon || !m_seq || m_viewportPx.isEmpty()) return s;
    webtoonEnsureLayout();
    s.scrollPx = webtoonScrollPxValue();
    s.viewport = m_viewportPx;
    s.colW = webtoonColWPx();
    s.sequence = m_wtSeq;
    s.pixels.reserve(m_states.size());
    const int n = qMin(m_seq->count(), int(m_wtContentIds.size()));
    for (int i = 0; i < n; ++i) {
        const auto it = m_states.constFind(i);
        if (it == m_states.cend() || it->image.isNull()) continue;
        if (it->direct) {
            const auto store = m_bigStores.value(i);
            if (!store) continue;
            if (effectiveRevealTilesAsTheyArrive() ? store->writtenRows() <= 0
                                                     : !store->complete())
                continue;
        }
        app::WtPixel p;
        p.placeholder = it->placeholder;
        if (it->direct) {
            p.image = QImage();
            p.huge = m_bigStores.value(i);
        } else {
            p.image = it->placeholder ? QImage() : it->image;
        }
        s.pixels.insert(m_wtContentIds.at(i), p);
    }
    return s;
}

void ViewerModel::recalcSlots()
{
    if (!m_webtoon || !m_seq || m_viewportPx.isEmpty()) {
        for (WebtoonSlot *sl : m_slots) sl->clear();
        return;
    }
    webtoonEnsureLayout();
    const qreal G = webtoonGlobalScale();
    const int winW = m_viewportPx.width();
    const int winH = m_viewportPx.height();
    const int colWpx = qMax(1, qRound(webtoonColWidth() * G));
    const int x = qRound((winW - colWpx) / 2.0);

    const QVector<int> placed = webtoonPlacedItems();
    ensureSlotCapacity(int(std::ceil(webtoonVisibleItems().size() * 1.5)));

    int slot = 0;
    for (int i : placed) {
        if (slot >= m_slots.size()) break;
        const QSize sz = m_seq->at(i).size;
        const qreal k = webtoonItemScale(i) * G;             // 设备像素 / 源像素
        const int top = webtoonScreenTop(i);                 // (itemOffset − scroll) × G，一次减法
        //   ★ 条目**自己的**屏幕高用 ceil —— 与布局的 `itemOffsetHeight = ceil(itemScale×srcH)`
        //     同一口径（用户 2026-12-10）。**不能**拿两条 `qRound` 边相减：小数高时它每帧
        //     在 ⌊h⌋/⌈h⌉ 之间翻，渲染侧的 `full`（= 采样几何）就每帧变 ⇒ 行带白重烘。
        //     相邻两条的**目标矩形**仍由 `top`/`bottom`（同一组取整）决定，拼接不靠这个值。
        const int boxH = webtoonBoxHPx(i);
        const int y0 = qMax(0, top);
        //   ★ 画到屏上的矩形**必须止步于下一条的顶边**（`webtoonScreenBottom`）：
        //     `boxH` 是 ceil 出来的采样几何，可能比"两条顶边相减"多 1 px；
        //     不夹的话相邻两条会**重叠 1 行**（用户 2026-12-10 复现的接缝用例）。
        const int y1 = qMin(winH, qMin(top + boxH, webtoonScreenBottom(i)));
        QRect srcRect, dstRect;
        if (y1 > y0 && k > 0) {
            const int srcW = (sz.isValid() && sz.width() > 0) ? sz.width() : kPlaceholderW;
            const int srcH = (sz.isValid() && sz.height() > 0) ? sz.height() : kPlaceholderW;
            dstRect = QRect(x, y0, colWpx, y1 - y0);
            const int sy0 = qBound(0, int(std::floor((y0 - top) / k)), srcH);
            const int sy1 = qBound(sy0, int(std::ceil((y1 - top) / k)), srcH);
            srcRect = QRect(0, sy0, srcW, sy1 - sy0);
        }
        //   ★ 没解出来就留空（矩形照旧占位）：图到了发信号再画一次。
        m_slots[slot]->setTile(i, imageOf(i), sz, srcRect, dstRect, k,
                               QSize(colWpx, boxH), QPoint(-x, -top));
        ++slot;
    }
    for (; slot < m_slots.size(); ++slot) m_slots[slot]->clear();
}

//   切模式：**只切开关**。位置是同一份（`m_pos` + 偏移），缩放各有各的基准 ⇒ 没有要同步的东西。
void ViewerModel::setWebtoon(bool on)
{
    if (m_webtoon == on) return;
    if (m_playing) setPlaying(false);          // 幻灯片 ↔ 自动滚动 不跨模式
    clearPendingNav();
    m_webtoon = on;
    m_presentation = Presentation::None;
    pruneBigDecode();
    emit presentationPendingChanged();         // 模式变了 ⇒ 页模式的等回执状态作废/重来
    //   ★ OSD 的在途 probe 换代（模式切换后结论不混用）；解码请求由 reconcile 按新窗口同步。
    ++m_epoch;
    //   换模式：布局要按当前序列重算（页模式期间序列可能变过）。
    m_wtLayoutValid = false;
    m_wtColWidth = 0;
    if (on) {
        m_wtOffsetPx = 0;                      // 页模式没有"条目内位置" ⇒ 从条目顶部开始
        for (WebtoonSlot *sl : m_slots) sl->clear();   // 先清（页模式的清单不许残留）
        invalidateSurfaces();
    } else {
        for (WebtoonSlot *sl : m_slots) sl->clear();
        m_wtOffsetPx = 0;
        clampPan();
        evaluateScreen();                      // 页模式按 `m_pos` 重判屏（位置本来就是它）
        //   ★ 切回页模式必须**重算清单**（用户 2026-12-09 报"切换后视图未更新"）：
        //     上面清空了槽位，而 `evaluateScreen()` 未必重发一次屏幕（同一屏不会重复宣布）
        //     ⇒ 清单空着 ⇒ 画布什么都不画（或还留着切之前那份）。
        recalcTiles();
        //   若切换回来时这一屏内容没变，updateDisplay 不会重发；显式重新进入待回执态。
        if (m_presentation == Presentation::None && m_keyCount > 0
            && m_cursor == screenStart(m_pos))
            beginPresentation();
    }
    emit webtoonChanged();
    emit webtoonScrollYChanged();
    reconcile();
    if (on) invalidateSurfaces();
}

//   存档：条目内**源像素** y（与列宽/倍率无关 ⇒ 换分辨率、改倍率都能精确恢复）
qreal ViewerModel::webtoonItemOffsetPx() const
{
    return (m_webtoon && m_seq && m_seq->count() > 0) ? m_wtOffsetPx : 0.0;
}

void ViewerModel::webtoonSeekOffset(int item, qreal srcOffsetPx)
{
    if (!m_seq || m_seq->count() <= 0) return;
    m_pos = qBound(0, item, m_seq->count() - 1);
    m_wtOffsetPx = qMax<qreal>(0, srcOffsetPx);
    if (m_webtoon) {
        invalidateSurfaces();
        emit webtoonScrollYChanged();
        emit currentChanged();
        scheduleDecodeWindow();
    }
}

//   条漫自动滚动速度（逻辑像素/秒）
void ViewerModel::setWebtoonSpeed(int pxPerSec)
{
    const int v = qBound(app::kMinWebtoonSpeedPx, pxPerSec, app::kMaxWebtoonSpeedPx);
    if (v == m_wtSpeedPx) return;
    m_wtSpeedPx = v;
    emit webtoonSpeedChanged();
}

//   列宽倍率（条漫）：只改列宽，位置按"条目 + 偏移"保持不动
//   范围：**屏宽的 1/4 ～ 1 倍**（用户 2026-12-08 定；超过 1 倍就要横向 pan，不做）
void ViewerModel::webtoonZoomBy(qreal factor)
{
    if (!(factor > 0)) return;
    setWebtoonZoom(m_wtScale * factor);
}

void ViewerModel::setWebtoonZoom(qreal s)
{
    const qreal v = qBound(kWebtoonMinZoom, s, kWebtoonMaxZoom);
    if (qFuzzyCompare(v + 1.0, m_wtScale + 1.0)) return;
    m_wtScale = v;                     // 只改 globalScale ⇒ 布局（与设备无关）不动
    emit webtoonZoomChanged();
    if (m_webtoon) {
        invalidateSurfaces();
        emit webtoonScrollYChanged();
        scheduleDecodeWindow();
    }
}

//   按"屏的比例"滚动：↑↓ 给 0.25，PgUp/PgDn 给 1（用户 2026-12-08 定）
void ViewerModel::webtoonScrollStep(qreal screens)
{
    if (!m_webtoon || m_viewportPx.isEmpty()) return;
    const qreal dpr = (m_dpr > 0) ? m_dpr : 1.0;
    const qreal vh = m_viewportPx.height() / dpr;
    setWebtoonScrollY(webtoonScrollY() + screens * vh);
}

void ViewerModel::webtoonSeek(int item)
{
    if (!m_webtoon || !m_seq) return;
    m_wtOffsetPx = 0;
    m_pos = qBound(0, item, qMax(0, m_seq->count() - 1));
    invalidateSurfaces();
    emit webtoonScrollYChanged();
    emit currentChanged();
    scheduleDecodeWindow();
}

void ViewerModel::applyFit()
{
    const QSize c = canvasSize();
    if (c.isEmpty() || m_viewportPx.isEmpty()) return;
    const qreal z = gpuscale::zoomForFit(c, m_viewportPx, gpuscale::Fit(m_fitMode));
    m_freeZoom = false;
    setZoom(z);
    setPanX(0.0);
    setPanY(0.0);
}

//   换屏后**位置**归位（用户 2026-12-08 / issue #9）：
//     · 向前翻 ⇒ 新一页的**左上角**（这一页是读完了才翻的，接着从头读）；
//     · 向后翻 ⇒ 上一页的**右下角**（退回去接着看它尾巴）；
//     · 横向与纵向**同一个规则**：`panX` / `panY` 都按 `m_dir` 取 0 或该方向的余量
//       （2026-12-08 用户实测：只归位 y 不够，放大到左右也有余量时 x 会停在原位）。
//   ★ 「锁定缩放」只锁 `zoom`，**不锁 pan**：以前锁定把 pan 一起原样带过去，于是从页尾
//     翻到下一页还停在页尾（issue #9 报的就是这个）。锁定的语义是"别按 fit 重算倍率"，
//     不是"冻结视图位置"。
void ViewerModel::placePanForNewScreen()
{
    const QSize c = canvasSize();
    if (c.isEmpty() || m_viewportPx.isEmpty()) return;
    const QSize full(qRound(c.width() * m_zoom), qRound(c.height() * m_zoom));
    const qreal slackX = qMax(0, full.width() - m_viewportPx.width());
    const qreal slackY = qMax(0, full.height() - m_viewportPx.height());
    const bool forward = m_dir >= 0;      // 0（未知）按前向归位，纯 UI 细节
    setPanX(forward ? 0.0 : slackX);
    setPanY(forward ? 0.0 : slackY);
}

//   把 pan 夹回"当前 zoom × 视口"允许的范围内。
//   `panBy` 里也夹，但那是**拖拽时**才夹；窗口/dpr 变化后不夹的话，VM 状态与渲染结果不一致
//   （渲染侧 makePlan 会夹），下一次拖拽就会跳。
//   ⚠️ 单位：`m_zoom` 与 `m_viewportPx` 都是**设备像素** ⇒ 这里的 slack 也是设备像素。
void ViewerModel::clampPan()
{
    const QSize c = canvasSize();
    if (c.isEmpty() || m_viewportPx.isEmpty()) return;
    const QSize full(qRound(c.width() * m_zoom), qRound(c.height() * m_zoom));
    const qreal slackX = qMax(0, full.width() - m_viewportPx.width());
    const qreal slackY = qMax(0, full.height() - m_viewportPx.height());
    setPanX(qBound(qreal(0), m_panX, slackX));
    setPanY(qBound(qreal(0), m_panY, slackY));
}

void ViewerModel::panBy(qreal dx, qreal dy)
{
    const QSize c = canvasSize();
    if (c.isEmpty() || m_viewportPx.isEmpty()) return;
    const QSize full(qRound(c.width() * m_zoom), qRound(c.height() * m_zoom));
    const qreal slackX = qMax(0, full.width() - m_viewportPx.width());
    const qreal slackY = qMax(0, full.height() - m_viewportPx.height());
    // 先把旧 pan 夹回当前范围，再叠加本次位移 ⇒ 不会"空走一段"
    const qreal baseX = qBound(qreal(0), m_panX, slackX);
    const qreal baseY = qBound(qreal(0), m_panY, slackY);
    // 内容跟着指针走 ⇒ pan 减小。★ pan 不取消 fit（适应高度/宽度/原始都要平移余量）
    const qreal nx = qBound(qreal(0), baseX - dx * m_dpr, slackX);
    const qreal ny = qBound(qreal(0), baseY - dy * m_dpr, slackY);
    setPanX(nx);
    setPanY(ny);
}

void ViewerModel::zoomAtPoint(qreal factor, qreal anchorX, qreal anchorY)
{
    if (!(factor > 0)) return;
    const QSize c = canvasSize();
    if (c.isEmpty() || m_viewportPx.isEmpty()) return;
    const qreal oldZoom = m_zoom;
    const qreal newZoom = qBound(qreal(0.02), oldZoom * factor, qreal(64.0));
    if (qFuzzyCompare(newZoom, oldZoom)) return;
    const QPointF np = gpuscale::panForAnchoredZoom(c, m_viewportPx, oldZoom, newZoom,
                                                    m_panX, m_panY,
                                                    anchorX * m_dpr, anchorY * m_dpr);
    m_freeZoom = true;              // 只有 **zoom** 变化才让 fit 让位
    setZoom(newZoom);
    setPanX(np.x());
    setPanY(np.y());
}

//   绝对倍率缩放：直接给 zoom（不是乘系数），pan 归零 ⇒ 居中；并让 fit 让位
//   （`m_freeZoom = true`，否则下一次视口变化会被 applyFit 覆盖回去）。
//   Chrome 的缩放档位（110% / 125% / 150% …）。以**当前 zoom × 100** 找相邻档，
//   而不是按倍率连乘 —— 这样从 43%（fit）按一次“放大”会落到 50%，符合预期。
//   页模式的自适应下限（用户 2026-12-23）：
//     · 整幅适配比例 fitWindow；半屏缩放 = fitWindow / 2；
//     · 若 25% 已经小于半屏（fitWindow >= 50%），下限保持 25%；
//     · 否则下限 = fitWindow / 2（不低于绝对硬下限 2%）。
//   整幅 fit 本身也作为档位；否则从 fit 放大后再按缩小会跳过 fit，
//   回不到用户那个"自适应"大小。
//   档位表里 `dir` 方向的**下一个**倍率（0 = 已经到头，不动）。
qreal ViewerModel::nextZoomStep(qreal cur, int dir, qreal fitWindow)
{
    static const qreal steps[] = {0.25, 0.33, 0.50, 0.67, 0.75, 0.80, 0.90, 1.00,
                                  1.10, 1.25, 1.50, 1.75, 2.00, 2.50, 3.00, 4.00, 5.00};
    constexpr qreal kHardMin = 0.02;
    qreal floor = 0.25;
    if (fitWindow > 0)
        floor = qMin(floor, fitWindow * 0.5);
    floor = qMax(floor, kHardMin);

    qreal best = 0;
    const auto consider = [&](qreal s) {
        if (!(s >= floor - 1e-9)) return;
        if (dir > 0) {
            if (s > cur * 1.001 && (best == 0 || s < best)) best = s;
        } else if (s < cur * 0.999 && s > best) {
            best = s;
        }
    };
    for (qreal s : steps) consider(s);
    consider(floor);
    if (fitWindow > 0) consider(fitWindow);
    return best;
}

void ViewerModel::zoomStep(int dir)
{
    //   条漫：`zoom` 是列宽倍率 ⇒ 连续步进（用户 2026-12-08："档位太少"），只改列宽、不动 pan。
    //   列始终居中 ⇒ 条漫的缩放天然以**窗口中心线**为锚点（没有指针锚点这回事）。
    if (m_webtoon) {
        webtoonZoomBy(dir > 0 ? 1.1 : (1.0 / 1.1));
        return;
    }
    //   键盘 / 菜单缩放没有指针锚点 ⇒ 以**视口中心**为锚点；
    //   不能再走 `zoomToRatio()`：那会把 pan 归零（放大后跳回左上角）。
    const qreal anchorX = (m_dpr > 0) ? m_viewportPx.width() / (2.0 * m_dpr) : 0.0;
    const qreal anchorY = (m_dpr > 0) ? m_viewportPx.height() / (2.0 * m_dpr) : 0.0;
    zoomStepAt(dir, anchorX, anchorY);
}

//   页模式滚轮缩放：**以指针为锚点**（设计 01 §591）—— 缩放前后，锚点下面的内容不动。
//   ★ 条漫没有指针锚点（缩放 = 列宽倍率，列居中）⇒ 直接走 `zoomStep`。
void ViewerModel::zoomStepAt(int dir, qreal anchorX, qreal anchorY)
{
    if (m_webtoon) {
        zoomStep(dir);
        return;
    }
    const QSize c = canvasSize();
    const qreal fitWindow = (!c.isEmpty() && !m_viewportPx.isEmpty())
                                ? gpuscale::zoomForFit(c, m_viewportPx,
                                                       gpuscale::Fit::Window)
                                : 0.0;
    const qreal t = nextZoomStep(m_zoom, dir, fitWindow);
    if (!(t > 0) || !(m_zoom > 0)) return;
    zoomAtPoint(t / m_zoom, anchorX, anchorY);
}

void ViewerModel::zoomToRatio(qreal ratio)
{
    if (!(ratio > 0)) return;
    if (m_webtoon) { setWebtoonZoom(ratio); return; }
    const QSize c = canvasSize();
    if (c.isEmpty() || m_viewportPx.isEmpty()) return;
    m_freeZoom = true;
    setZoom(qBound(qreal(0.02), ratio, qreal(64.0)));
    setPanX(0);
    setPanY(0);
    clampPan();
}

// ══ 每个动作（stepPage / jump / 换版面）═════════════════════════════════════
//   就三件：改位置 → 当场判 → 就位就上屏、没就位就派活再等。
//   不做排队：一切走主线程正常的 Qt 事件逻辑，一次按键事件处理一次。
//   翻页 / 跳转 / 切换文件夹都过这一条：**当前屏还有位置没结论（既没备好、也不是坏）**
//   ⇒ 非播放期这次推进作废；播放期进入唯一折叠槽（优先于自动推进）。
//   **坏算"有结论"** ⇒ 那时放行。
//   ★ 这一条**当场算**，不看 `loading`：`loading` 只管界面浮层（等图片缓存时是假），
//     拿它来挡按键会让等待期间全放行 ⇒ 一路跳着上屏（跳过一整串）。
void ViewerModel::stepPage(int delta)
{
    if (!m_seq || m_seq->count() <= 0) {
        if (lcUi().isDebugEnabled())
            qCDebug(lcUi).noquote()
                << QStringLiteral("[ui] stepPage dir=%1 -> dropped (no sequence)").arg(delta);
        evaluateScreen(); return;
    }
    //   条漫：没有"翻页"，同一个动作 = **滚一屏**（上/下键、PgUp/PgDn、底栏 ⏮⏭ 全部沿用）
    if (m_webtoon) {
        const qreal dpr = (m_dpr > 0) ? m_dpr : 1.0;
        const qreal vh = m_viewportPx.isEmpty() ? 0 : m_viewportPx.height() / dpr;
        setWebtoonScrollY(webtoonScrollY() + (delta > 0 ? vh : -vh));
        return;
    }
    const int dir = (delta > 0) ? +1 : -1;

    //   ★ 幻灯片：等闹钟时立刻执行，等缓存/回执时压进唯一折叠槽（后到覆盖先到）。
    if (m_playing) {
        foldOrRun(Want::Step, dir);
        return;
    }

    //   非播放：当前屏还没结论（既没备好、也不是坏）⇒ 这次推进丢掉（旧口径）。
    if (!screenSettled()) {
        //   ★ 诊断（debug）：每次按键调用都记录结果/原因（含自动重复），用于核对接受时机。
        if (lcUi().isDebugEnabled()) {
            qCDebug(lcUi).noquote()
                << QStringLiteral("[ui] stepPage dir=%1 pos=%2 cursor=%3 -> dropped (settled=0 presented=%4 tile=%5)")
                       .arg(delta).arg(m_pos).arg(m_cursor)
                       .arg(currentScreenPresented() ? 1 : 0)
                       .arg(m_tileCoverageDataReady ? 1 : 0);
        }
        evaluateScreen(); return;
    }

    const int start = screenStart(m_pos);
    const int next = nextScreen(start, dir);      // 到头 ⇒ -1（位置不动）
    if (next < 0) {
        if (lcUi().isDebugEnabled()) {
            qCDebug(lcUi).noquote()
                << QStringLiteral("[ui] stepPage dir=%1 pos=%2 cursor=%3 -> dropped (end)")
                       .arg(delta).arg(m_pos).arg(m_cursor);
        }
        evaluateScreen(); return;
    }
    if (lcUi().isDebugEnabled()) {
        qCDebug(lcUi).noquote()
            << QStringLiteral("[ui] stepPage dir=%1 pos=%2 cursor=%3 -> accepted next=%4 playing=%5")
                   .arg(delta).arg(m_pos).arg(m_cursor).arg(next).arg(m_playing ? 1 : 0);
    }
    act(next, dir);
}

void ViewerModel::setStartPosition(int imageIndex)
{
    m_startIndex = qMax(0, imageIndex);
}

void ViewerModel::jump(int imageIndex)
{
    //   进度条点击 = 明确的绝对目标：非播放期始终立即接受；
    //   播放期走同一个折叠槽（优先于自动推进，不停止播放）。
    if (m_playing && !m_webtoon && m_seq && m_seq->count() > 0) {
        foldOrRun(Want::Jump, qBound(0, imageIndex, m_seq->count() - 1));
        return;
    }
    jumpNow(imageIndex);
}

//   程序性跳转（打开指定条目 / 重扫恢复位置）：不是用户事件，不受等待期的丢弃门限制。
void ViewerModel::jumpNow(int imageIndex)
{
    if (!m_seq) { evaluateScreen(); return; }
    if (m_webtoon) { webtoonSeek(imageIndex); return; }
    const int n = m_seq->count();
    if (n <= 0) { evaluateScreen(); return; }
    act(qBound(0, imageIndex, n - 1), 0);     // 跳转 ⇒ 方向回前向
}

//   换版面：**保留当前位置**，屏由序列按新版面重算（不重新分组）⇒ 再判一次。
//   ★ 换版面**不改方向**（用户 2026-11-05 定）：预取份额只跟"往哪边翻"有关。
void ViewerModel::setDoublePage(bool on)
{
    const app::Layout want = on ? app::Layout::Double : app::Layout::Single;
    if (m_layout == want) return;
    m_layout = want;
    emit doublePageChanged();
    //   ★ 幻灯片：换版面**不停播**（设计 13 §九·补·二 28）；版面变了这一屏要重新上屏，
    //     新屏的呈现回执到了再按新屏挂闹钟。
    if (m_playing) cancelBeat();
    clearPendingNav();
    m_keyCount   = 0;
    m_shownItemA = -1;
    m_shownItemB = -1;
    m_presentation = Presentation::None;
    evaluateScreen();
    reconcile();
    emit presentationPendingChanged();
}

//   `stepDir` = 这次是"换一屏"（±1）；0 = 跳转 / 换版面。
void ViewerModel::act(int target, int stepDir)
{
    const bool moved = (target != m_pos);
    if (moved) {
        //   离开当前屏 ⇒ 旧屏的停留闹钟作废；下一屏拿到呈现回执时会重新挂。
        cancelBeat();
        //   ★ 方向只看这一次动作：换屏取那一次的方向；跳转 / 换版面（`stepDir == 0`）回前向。
        if (stepDir != 0) {               // ★ 跳转 / 换版面（0）**不改方向**（用户 2026-12-11）
            m_dir = (stepDir > 0) ? +1 : -1;
        }
        m_pos = target;
        const qint64 advNow = nowMs();
        if (m_osdLastAdvanceMs > 0) {
            const qint64 dt = advNow - m_osdLastAdvanceMs;
            if (dt > 0 && dt < 5000) {
                const double inst = qMin(double(qMax(1, screenItems(screenStart(target)).size()))
                                             * 1000.0 / double(dt), 100.0);
                m_osdFlipRate = (m_osdFlipRate > 0.0) ? m_osdFlipRate * 0.7 + inst * 0.3 : inst;
            }
        }
        m_osdLastAdvanceMs = advNow;
    }
    evaluateScreen();
    reconcile();
    //   用户动作（手动翻页 / 跳转 / 换文件夹）可能把位置落在当前已上屏的那一屏内，
    //   也可能目标还没就绪；armBeat() 自己判断"当前屏是否已拿到呈现回执"。
    if (m_playing && moved) armBeat();
}

qreal ViewerModel::decodeDisplayScale(int item) const
{
    if (!m_seq || item < 0 || item >= m_seq->count()) return 0.0;
    const QSize src = m_seq->at(item).size;
    if (!src.isValid() || src.isEmpty()) return 0.0;
    if (m_webtoon) {
        if (m_viewportPx.isEmpty() || src.width() <= 0) return 0.0;
        return qreal(webtoonColWPx()) / qreal(src.width());
    }
    if (m_viewportPx.isEmpty()) return 0.0;
    if (m_zoomLocked && m_zoom > 0) {
        //   锁定缩放时仍要乘本页的高度对齐系数；双幅不等高时，
        //   矮页在画面上被放大到与高页同高，解码目标也必须跟上。
        qreal align = 1.0;
        if (item == m_shownItemA && !m_imageA.isNull()) {
            align = pageHeightAlign(0);
        } else if (item == m_shownItemB && !m_imageB.isNull()) {
            align = pageHeightAlign(1);
        } else {
            const QVector<int> screen = screenItems(screenStart(item));
            const QSize a = itemSourceSize(screen.value(0, -1));
            const QSize b = itemSourceSize(screen.value(1, -1));
            if (screen.size() > 1 && !a.isEmpty() && !b.isEmpty() && src.height() > 0) {
                const qreal H = qMax(a.height(), b.height());
                align = H / qreal(src.height());
            }
        }
        return m_zoom * align;
    }
    //   ★ 已经在屏幕上：用**实际**显示倍率（源像素/设备像素；双幅含对高）。
    if (item == m_shownItemA && !m_imageA.isNull())
        return m_zoom * pageHeightAlign(0);
    if (item == m_shownItemB && !m_imageB.isNull())
        return m_zoom * pageHeightAlign(1);
    //   还没上屏：预测"它所在那一屏按 fit 会显示多大"（双幅的高度对齐也算进去）。
    //   ★ 按 **item 自己所在的屏**（不是当前 m_pos 的屏）：预取计划提前为下一屏
    //     算 target 时，必须和它将来成为当前屏后正式请求的 target 完全一致。
    const QVector<int> screen = screenItems(screenStart(item));
    if (screen.contains(item)) {
        const QSize canvas = screenSourceCanvas(screen);
        if (!canvas.isEmpty()) {
            const qreal fit = gpuscale::zoomForFit(canvas, m_viewportPx,
                                                   gpuscale::Fit(m_fitMode));
            qreal align = 1.0;
            const QSize a = itemSourceSize(screen.value(0, -1));
            const QSize b = itemSourceSize(screen.value(1, -1));
            if (screen.size() > 1 && !a.isEmpty() && !b.isEmpty() && src.height() > 0) {
                const qreal H = qMax(a.height(), b.height());
                align = H / qreal(src.height());
            }
            return fit * align;
        }
    }
    return gpuscale::zoomForFit(src, m_viewportPx, gpuscale::Fit(m_fitMode));
}

//   ★ 载入降采样的**策略**（单一入口）：P1 档位只看设置 + 视口显示倍率；
//     不看内存、不看大图路由阈值。大图若走 DirectTile，根本不向这里请求。
QSize ViewerModel::decodeTargetForSize(const QSize &src, qreal displayScale) const
{
    if (!src.isValid() || src.isEmpty()) return {};
    if (!m_downsampleOnLoad) return {};
    return hugeimage::targetFor(src, displayScale);
}

//   ★ 这一条**该解到多大**（显示坐标系；空 = 整解）。判据全在 `hugeimage.h`；
//     这里只负责量显示倍率 + 记一行"为什么降、降到多少"（验收用；target 为空不刷屏）。
//     · 视口还没量出来（启动早期）⇒ scale = 0：普通图不猜（整解）；
//       超大图取最小档 1/8 —— 宁可先模糊，也不要在窗口还没显示时先整解 2 GB；
//     · 解码期间用户再放大**不会立即重解**；预取静默后会给当前屏补原图
//       （用户 2026-12-12："只要预取静默就可以开始解原图，不用等缩放"）。
QSize ViewerModel::decodeTargetForItem(int item) const
{
    const QSize target = prefetchTargetForItem(item);
    if (!target.isEmpty() && lcUi().isDebugEnabled() && m_seq
        && item >= 0 && item < m_seq->count()) {
        const QSize src = m_seq->at(item).size;
        qCDebug(lcUi).noquote()
            << QStringLiteral("[ui] decode target item=%1 %2x%3 -> %4x%5")
                   .arg(item).arg(src.width()).arg(src.height())
                   .arg(target.width()).arg(target.height());
    }
    return target;
}

QSize ViewerModel::prefetchTargetForItem(int item) const
{
    if (!m_seq || item < 0 || item >= m_seq->count()) return {};
    const QSize src = m_seq->at(item).size;              // 显示尺寸（已按 EXIF 旋转）
    if (!src.isValid() || src.isEmpty()) return {};
    return decodeTargetForSize(src, decodeDisplayScale(item));
}

void ViewerModel::reconcile()
{
    if (m_webtoon) pruneBigDecode();
    QHash<int, QSize> desired;
    if (m_seq && m_seq->count() > 0) {
        QVector<int> items;
        if (m_webtoon) {
            if (!m_viewportPx.isEmpty() && webtoonGlobalScale() > 0)
                items = webtoonPlacedItems();
        } else {
            items = screenItems(screenStart(m_pos));
        }
        for (int i : items) {
            if (i < 0 || i >= m_seq->count()) continue;
            if (!m_webtoon && !inLoopScope(i)) continue;
            desired.insert(i, decodeTargetForItem(i));
        }
    }
    syncRequests(desired);
}

void ViewerModel::syncRequests(const QHash<int, QSize> &desired)
{
    if (!m_pipe) return;
    for (auto it = m_requested.begin(); it != m_requested.end(); ) {
        if (!desired.contains(it.key())) {
            m_pipe->cancel(it.key());
            it = m_requested.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = desired.cbegin(); it != desired.cend(); ++it) {
        const int index = it.key();
        //   大图路由：超过最长边阈值的图在 tile 渲染开启时直接走顺序流，
        //   不向 P1 管线发解码请求（不依赖预览，也不受内存预算影响）。
        if (shouldUseDirectTile(index)) {
            if (m_directItems.contains(index)) continue;
            if (m_bigJobs.contains(index)) continue;
            if (startDirectTile(index)) continue;
            //   启动失败（磁盘等）：记入 tried，下面照常请求 P1 回退。
        } else if (m_directItems.contains(index)) {
            cancelDirectItem(index);
        }
        const QSize target = m_upgradeRequested.contains(index) ? QSize() : it.value();
        const auto old = m_requested.constFind(index);
        if (old != m_requested.cend()) {
            if (old.value() == target) continue;
            const auto st = m_states.constFind(index);
            const bool decided = st != m_states.cend()
                                 && (!st->image.isNull()
                                     || st->loaded.hasBytes
                                     || st->loaded.passwordLevel >= 0
                                     || (st->loaded.image.isNull() && !st->loaded.hasBytes));
            //   已就绪 / 缺 / 等密码的当前请求：target 变化不自动重解（补原图走专门路径）。
            if (decided && !m_upgradeRequested.contains(index)) continue;
        }
        m_pipe->request(index, target);
        m_requested.insert(index, target);
    }
    trimRetainedStates();
}

void ViewerModel::trimRetainedStates()
{
    //   页模式只保留当前屏（单幅 1 / 双幅 2）的渲染状态；旧页的 QImage 直接释放，
    //   不要把 32 张毫秒级用过的图留在上层（用户 2026-12-18：翻页后内存只涨不降）。
    constexpr int kMaxRetainedStates = 2;
    while (m_states.size() > kMaxRetainedStates) {
        bool removed = false;
        for (int i = 0; i < m_stateOrder.size(); ++i) {
            const int index = m_stateOrder.at(i);
            if (m_requested.contains(index) || m_directItems.contains(index)) continue;
            m_stateOrder.removeAt(i);
            m_states.remove(index);
            removed = true;
            break;
        }
        if (!removed) break;
    }
}

void ViewerModel::maybeUpgradeCurrent()
{
    if (!m_seq || m_seq->count() <= 0 || !m_pipe) return;
    if (m_playing) return;                 // 幻灯片期间不发起恢复原图（避免与翻页/预取抢读解）
    if (m_webtoon) return;                 // 补原图只服务页模式当前屏（条漫按列宽解，不整解）
    if (!m_downsampleOnLoad) return;
    if (m_pipe->inFlightCount() != 0) return;
    const QVector<int> items = screenItems(screenStart(m_pos));
    for (int i : items) {
        if (i < 0 || i >= m_seq->count()) continue;
        if (m_directItems.contains(i)) continue;
        if (!m_requested.contains(i) || m_upgradeRequested.contains(i)) continue;
        const auto st = m_states.constFind(i);
        if (st == m_states.cend() || st->image.isNull() || st->placeholder) continue;
        const QSize src = itemSourceSize(i);
        if (src.isEmpty()) continue;
        if (st->image.width() >= src.width() && st->image.height() >= src.height()) continue;
        m_upgradeRequested.insert(i);
        m_pipe->request(i, QSize());
        m_requested.insert(i, QSize());
    }
}

//   ══ 大图 DirectTile 路由：超过源尺寸阈值的大图直接走顺序流，不依赖 P1 预览。
//     tile 渲染是前提；页模式和条漫共用这条路线，CPU/Smooth/Nearest 不走。
bool ViewerModel::shouldUseDirectTile(int item) const
{
    if (!m_tileRender || m_softwareBackend || !m_seq || item < 0
        || item >= m_seq->count())
        return false;
    if (m_scaleAlgorithm == QStringLiteral("smooth")
        || m_scaleAlgorithm == QStringLiteral("nearest"))
        return false;
    if (m_bigTried.contains(item)) return false;
    const QSize src = itemSourceSize(item);
    if (!hugeimage::isLargeImage(src)) return false;
    const Sequence::Item &si = m_seq->at(item);
    if (si.missing) return false;
    //   压缩包成员：逐层顺序解包到临时文件（不整份进内存）；多页只支持第 0 页。
    if (si.loc.page != 0 || si.loc.diskPath.isEmpty())
        return false;
    return true;
}

bool ViewerModel::startDirectTile(int item)
{
    if (!m_seq || item < 0 || item >= m_seq->count()) return false;
    const Sequence::Item &si = m_seq->at(item);
    const QSize src = itemSourceSize(item);
    QString why;
    std::unique_ptr<hugeimage::TempRowStore> uniqueStore =
        hugeimage::TempRowStore::create(src, &why);
    if (!uniqueStore) {
        m_bigTried.insert(item);
        qCDebug(lcUi).noquote()
            << QStringLiteral("[ui] direct tile unavailable item=%1: %2")
                   .arg(item).arg(why);
        return false;
    }
    std::shared_ptr<hugeimage::TempRowStore> store(std::move(uniqueStore));
    BigDecodeJob job;
    job.index = item;
    job.token = m_bigNextToken++;
    job.epoch = m_bigEpoch;
    job.expected = src;
    job.store = store;
    job.cancel = std::make_shared<std::atomic_bool>(false);
    m_bigJobs.insert(item, job);
    m_bigStores.insert(item, store);

    //   DirectTile 不向 P1 管线要预览：给模型一个透明的 1×1 占位状态，
    //   使粗粒度屏判定为“有图”，真正可见内容由已到达的源 tile 提供。
    ViewState st;
    st.image = QImage(1, 1, QImage::Format_RGBA8888);
    st.image.fill(Qt::transparent);
    st.loaded.hasBytes = true;
    st.direct = true;
    m_states.insert(item, st);
    m_stateOrder.removeAll(item);
    m_stateOrder.append(item);
    m_directItems.insert(item);
    m_requested.remove(item);
    m_upgradeRequested.remove(item);
    if (m_pipe) m_pipe->cancel(item);

    decode::Source source;
    source.isDisk = true;
    source.path = si.loc.diskPath;
    const quint64 token = job.token;
    const quint64 epoch = job.epoch;
    auto cancel = job.cancel;
    const imageread::Location loc = si.loc;
    //   worker 不碰 ViewerModel：只把结果 post 给长期存在的主线程 sink，
    //   再在主线程通过 Poster 的 target 落回；析构后 target 为空，结果自然丢弃。
    const std::shared_ptr<Poster> poster = m_poster;
    static QObject *const sink = new QObject;
    qCDebug(lcUi).noquote()
        << QStringLiteral("[ui] direct tile start item=%1 %2x%3")
               .arg(item).arg(src.width()).arg(src.height());
    QtConcurrent::run([poster, item, token, epoch, source, src, cancel, store, loc]() mutable {
        QString error;
        QVector<std::shared_ptr<QTemporaryFile>> rawChain;
        if (!loc.members.isEmpty()) {
            QString base = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
            if (base.isEmpty())
                base = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
            const QString dirPath = base + QStringLiteral("/huge-image");
            QDir().mkpath(dirPath);
            QString containerPath = loc.diskPath;
            for (int level = 0; level < loc.members.size() && error.isEmpty(); ++level) {
                const QString leaf = loc.members.at(level);
                const QString suffix = QFileInfo(leaf).suffix();
                auto raw = std::make_shared<QTemporaryFile>();
                raw->setFileTemplate(dirPath + QStringLiteral("/member-XXXXXX")
                                     + (suffix.isEmpty() ? QString() : QLatin1Char('.') + suffix));
                raw->setAutoRemove(true);
                if (!raw->open()) {
                    error = QStringLiteral("cannot create temporary member file");
                    break;
                }
                ArchiveSource archive;
                if (!archive.open(containerPath, loc.passwords.value(level),
                                  ArchiveSource::Entries::All)) {
                    error = archive.needsPassword() ? QStringLiteral("password required")
                                                    : archive.openError();
                    break;
                }
                int memberIndex = -1;
                for (int i = 0; i < archive.count(); ++i)
                    if (archive.nameAt(i) == leaf) { memberIndex = i; break; }
                if (memberIndex < 0) {
                    error = QStringLiteral("archive member not found");
                    break;
                }
                const auto sink = [cancel, raw](const char *data, qint64 len) {
                    if (cancel->load(std::memory_order_relaxed)) return false;
                    return raw->write(data, len) == len;
                };
                QString why;
                bool passwordRequired = false;
                if (!archive.extractAt(memberIndex, sink, &passwordRequired, &why)) {
                    error = passwordRequired ? QStringLiteral("password required")
                                             : (why.isEmpty()
                                                    ? QStringLiteral("stream extraction failed")
                                                    : why);
                    break;
                }
                if (!raw->flush() || raw->error() != QFileDevice::NoError) {
                    error = QStringLiteral("temporary member write failed");
                    break;
                }
                rawChain.append(raw);
                containerPath = raw->fileName();
            }
            if (!error.isEmpty()) {
                QMetaObject::invokeMethod(
                    sink,
                    [poster, item, token, epoch, store, error]() {
                        if (!poster->valid || !poster->target) return;
                        poster->target->finishBigDecode(item, token, epoch, store, false, error);
                    },
                    Qt::QueuedConnection);
                return;
            }
            if (!rawChain.isEmpty()) source.path = rawChain.last()->fileName();
            source.isDisk = true;
        }
        QElapsedTimer progressClock;
        progressClock.start();
        int lastNotified = 0;
        const auto postProgress = [&]() {
            QMetaObject::invokeMethod(
                sink,
                [poster, item, token, epoch]() {
                    if (!poster->valid || !poster->target) return;
                    poster->target->bigProgress(item, token, epoch);
                },
                Qt::QueuedConnection);
        };
        const bool ok = decode::Capabilities::instance().decodeStream(
            source, 0, src,
            [cancel, store, &lastNotified, &progressClock, &postProgress]
            (int y, int rows, const QImage &band) {
                if (cancel->load(std::memory_order_relaxed)) return false;
                if (!store->appendRows(y, band, nullptr)) return false;
                if (lastNotified == 0 || y + rows - lastNotified >= 512
                    || progressClock.elapsed() >= 200) {
                    lastNotified = y + rows;
                    progressClock.restart();
                    postProgress();
                }
                return true;
            },
            &error);
        QMetaObject::invokeMethod(
            sink,
            [poster, item, token, epoch, store, ok, error]() {
                if (!poster->valid || !poster->target) return;
                poster->target->finishBigDecode(item, token, epoch, store, ok, error);
            },
            Qt::QueuedConnection);
    });
    scheduleDirectEval();
    return true;
}

void ViewerModel::cancelDirectItem(int item)
{
    const bool wasShown = (m_shownItemA == item || m_shownItemB == item);
    const auto jt = m_bigJobs.find(item);
    if (jt != m_bigJobs.end()) {
        if (jt->cancel) jt->cancel->store(true);
        m_bigJobs.erase(jt);
    }
    if (m_bigStores.remove(item) > 0) {
        qCDebug(lcUi).noquote()
            << QStringLiteral("[ui] direct tile release item=%1").arg(item);
    }
    m_directItems.remove(item);
    const auto st = m_states.find(item);
    if (st != m_states.end() && st->direct) {
        m_stateOrder.removeAll(item);
        m_states.erase(st);
    }
    //   DirectTile 占位已交给画面、又被撤掉（失败回退普通图等）：当前屏不再有可回执的
    //   内容，退出等待态；等普通图 `updateDisplay` 时再重新进入 WaitingFrame。
    if (wasShown && m_presentation != Presentation::None) {
        m_presentation = Presentation::None;
        emit presentationPendingChanged();
    }
}

void ViewerModel::scheduleDirectEval()
{
    if (m_directEvalPending) return;
    m_directEvalPending = true;
    QMetaObject::invokeMethod(
        this,
        [this]() {
            m_directEvalPending = false;
            evaluateScreen();
            invalidateSurfaces();
        },
        Qt::QueuedConnection);
}

std::shared_ptr<const hugeimage::TempRowStore>
ViewerModel::hugeSourceForItem(int item) const
{
    if (!m_tileRender || m_webtoon || !m_directItems.contains(item)) return {};
    return m_bigStores.value(item);
}

void ViewerModel::finishBigDecode(int index, quint64 token, quint64 epoch,
                                  const std::shared_ptr<hugeimage::TempRowStore> &store,
                                  bool ok, const QString &why)
{
    const auto it = m_bigJobs.find(index);
    if (it == m_bigJobs.cend() || it->token != token) return;
    m_bigJobs.erase(it);
    //   DirectTile 完成前还没上屏（entryReady=false），所以“当前”要按目标屏判断，
    //   不能只看已经显示的 m_shownItem* —— 否则失败回退 P1 的路径会被漏掉。
    const bool current = m_webtoon
                             ? webtoonPlacedItems().contains(index)
                             : screenItems(screenStart(m_pos)).contains(index);
    if (!ok || !store || !store->complete() || epoch != m_bigEpoch || !current
        || !m_tileRender) {
        if (m_bigStores.value(index) == store) m_bigStores.remove(index);
        //   流式路径不可用/失败：当前屏回退普通解码路径（P1 / 整解），本屏不再重试。
        //   离开页面后完成也一样：store 已丢弃，不能留下一个“有 direct 状态但没 store”
        //   的条目，否则回到这一条时 syncRequests 会跳过它、entryReady 永远 false。
        if (m_directItems.contains(index)) {
            cancelDirectItem(index);
            if (current) m_bigTried.insert(index);
            if (current) {
                QMetaObject::invokeMethod(this, [this]() { reconcile(); },
                                          Qt::QueuedConnection);
            }
        }
        qCDebug(lcUi).noquote()
            << QStringLiteral("[ui] direct tile drop item=%1 ok=%2 why=%3")
                   .arg(index).arg(ok ? 1 : 0)
                   .arg(why.isEmpty() ? QStringLiteral("incomplete") : why);
        if (current) {
            invalidateSurfaces();
            scheduleDirectEval();
        }
        updateTileCoverageState();
        return;
    }
    qCDebug(lcUi).noquote()
        << QStringLiteral("[ui] direct tile ready item=%1 %2x%3")
               .arg(index).arg(store->size().width()).arg(store->size().height());
    //   DirectTile 完成前不进入上屏判定（见 entryReady）；完成后由 evaluate 一次上屏。
    updateTileCoverageState();
    scheduleDirectEval();
}

void ViewerModel::bigProgress(int index, quint64 token, quint64 epoch)
{
    const auto it = m_bigJobs.constFind(index);
    if (it == m_bigJobs.cend() || it->token != token || epoch != m_bigEpoch) return;
    if (!m_tileRender || !m_directItems.contains(index))
        return;
    const bool target = m_webtoon
                            ? webtoonPlacedItems().contains(index)
                            : screenItems(screenStart(m_pos)).contains(index);
    if (!target)
        return;
    if (!m_webtoon && !entryReady(index)) return;   // DirectTile 未就绪：旧屏保持不动
    //   新行已落盘：让当前屏的重算/渲染看到更多可读 tile（渲染侧仍有预览垫底）。
    updateTileCoverageState();
    if (effectiveRevealTilesAsTheyArrive() && !m_webtoon) scheduleDirectEval();
    else invalidateSurfaces();
}

void ViewerModel::pruneBigDecode()
{
    QSet<int> keep;
    if (m_tileRender && !m_softwareBackend && m_scaleAlgorithm != QStringLiteral("smooth")
        && m_scaleAlgorithm != QStringLiteral("nearest")) {
        if (m_webtoon) {
            for (int i : webtoonPlacedItems()) keep.insert(i);
        } else {
            if (m_shownItemA >= 0) keep.insert(m_shownItemA);
            if (m_shownItemB >= 0) keep.insert(m_shownItemB);
        }
    }
    QSet<int> directToCancel;
    for (int item : m_directItems)
        if (!keep.contains(item)) directToCancel.insert(item);
    for (int item : directToCancel) cancelDirectItem(item);
    for (auto it = m_bigJobs.begin(); it != m_bigJobs.end(); ) {
        if (keep.contains(it.key())) { ++it; continue; }
        if (it->cancel) it->cancel->store(true);
        it = m_bigJobs.erase(it);
    }
    for (auto it = m_bigStores.begin(); it != m_bigStores.end(); ) {
        if (keep.contains(it.key())) { ++it; continue; }
        qCDebug(lcUi).noquote()
            << QStringLiteral("[ui] direct tile release item=%1").arg(it.key());
        it = m_bigStores.erase(it);
    }
    for (auto it = m_bigTried.begin(); it != m_bigTried.end(); ) {
        if (keep.contains(*it)) { ++it; continue; }
        it = m_bigTried.erase(it);
    }
    updateTileCoverageState();
}

bool ViewerModel::itemInPasswordScope(int index, const QString &key) const
{
    if (!m_seq || key.isEmpty() || index < 0 || index >= m_seq->count()) return false;
    const imageread::Location &loc = m_seq->at(index).loc;
    const int levels = qMax(1, int(loc.members.size()));
    for (int level = 0; level < levels; ++level) {
        if (Sequence::containerKey(loc.diskPath, loc.members.mid(0, level)) == key)
            return true;
    }
    return false;
}

void ViewerModel::onIndexStateChanged(int index, const imageread::Loaded &loaded)
{
    if (!m_seq || index < 0 || index >= m_seq->count()) return;
    if (!m_requested.contains(index)) return;
    if (m_directItems.contains(index)) return;
    ViewState st;
    st.loaded = loaded;
    st.placeholder = loaded.image.isNull() && loaded.passwordLevel < 0 && loaded.hasBytes;
    if (st.placeholder) st.image = placeholder::forScreen(itemSourceSize(index));
    else                st.image = loaded.image;
    if (!st.image.isNull()) ++m_statReady;
    m_states.insert(index, st);
    m_stateOrder.removeAll(index);
    m_stateOrder.append(index);

    if (loaded.passwordLevel >= 0) {
        qCDebug(lcUi).noquote()
            << QStringLiteral("[ui] decode waits password item=%1 level=%2")
                   .arg(index).arg(loaded.passwordLevel);
    }
    if (m_webtoon) invalidateSurfaces();
    else           recalcTiles();
    evaluateScreen();
    reconcile();
}

bool ViewerModel::entryReady(int item) const
{
    const auto it = m_states.constFind(item);
    if (it == m_states.constEnd() || it->image.isNull()) return false;
    if (it->direct) {
        //   DirectTile：默认等源流完成；渐进模式也只认“已真的解出第一批源行”，
        //   避免源流在头部就失败时先画出透明占位。
        const auto store = m_bigStores.value(item);
        if (!store) return false;
        return effectiveRevealTilesAsTheyArrive() ? store->writtenRows() > 0
                                                  : store->complete();
    }
    return true;
}

bool ViewerModel::isMissing(int item) const
{
    const auto it = m_states.constFind(item);
    if (it == m_states.constEnd()) return false;
    return it->loaded.image.isNull() && !it->loaded.hasBytes
           && it->loaded.passwordLevel < 0;
}

bool ViewerModel::waitsPassword(int item) const
{
    const auto it = m_states.constFind(item);
    return it != m_states.constEnd() && it->loaded.passwordLevel >= 0;
}

//   这一条备好时的那张图（缺 / 等密码 / 在飞 / 区间外 ⇒ 空图）。
//   "还没解出来"的占位：**一张 8×8 纯色，全应用复用**（不每帧画像素、不每帧传纹理）
QImage ViewerModel::imageOf(int item) const
{
    if (item < 0) return QImage();
    if (!m_webtoon && !inLoopScope(item)) return QImage();  // 区间外 ⇒ 留空
    const auto it = m_states.constFind(item);
    if (it == m_states.constEnd()) return QImage();
    return it->image;
}

//   在飞（派生）：管道里本代已提交、还没有结果的作业数；`uimodel` 退出排空也用它。
int ViewerModel::inFlightCount() const
{
    return m_pipe ? m_pipe->inFlightCount() : 0;
}

void ViewerModel::setExtraPrefetchWorker(bool on)
{
    if (m_pipe) m_pipe->setExtraPrefetchWorker(on);
}

void ViewerModel::setExtraPrefetchWorkers(int count)
{
    if (m_pipe) m_pipe->setExtraPrefetchWorkers(count);
}

void ViewerModel::setWorkerBudgetAdaptive(bool on)
{
    if (m_pipe) m_pipe->setWorkerBudgetAdaptive(on);
}

// ══ 时间轴悬停预览（用户 2026-11-03 / 2026-11-06 定稿）══════════════════════════
//   ★★ 分工 —— 这一节存在的理由就是"别再让组件自己调度"：
//     · **前端**（QML `FullscreenBottomBar`）= **唯一的调度者 + 唯一的显示决定者**。
//       它持有"指针指在哪一条"这个事实，在**两个事件**（进度变化 / 空闲通知）上跑同一段判定：
//       算当前位置要哪几张（`previewStrip`）⇒ 缺就 `previewEnsure`（幂等）⇒ `ready` 就换显示，
//       不 ready **保持上一份**（绝不显示半条 / 过期几何）。
//     · **本类**（组件）= 缓存 + pending + **一条"我空闲了"的通知**：
//       不知道"当前位置"、不比较新旧、不采样、**没有队列**。
//     · "忙"在前端只是一个布尔（派了活、还没收到 `previewIdle`）；前端是唯一的派活者 ⇒ 精确。
//   ★ 为什么没有批次号（2026-11-06 删掉 `m_previewBatch` / `m_previewBatchKeys` /
//     `previewBatchReady`）：批次号唯一的用途是让**组件**判断"我这批还用得上吗" ——
//     那正是把调度塞回组件里。通知不带批次 ⇒ 前端每次都按**当时**的位置重算，
//     "最新优先"是自然结果（旧请求的活照跑完、落缓存，只是没人再等它）。
//   ★ 用户报的 bug（2026-11-06）："停在某一位置时会先显示一个非当前状态的预览，再跳到正确的"。
//     成因两条，都在前端：① 请求被 600 ms 节流推迟（几何一直是旧的）；
//     ② 显示跟着"请求"走而不是跟着"就绪"走（`0e4f563` 把 2026-11-04 的就绪门控拆了）。

//   缩略图的缓存键 = **代 + 解码高度 + 条目下标**：换条高是另一张缩略图；
//   换来源后"代"变了 ⇒ 同序号也不会命中上一个来源的图（2026-11-06）。
//   缩略图的解码倍率：按**窗口 dpr** 向上取整（dpr=1 不做白工、dpr=2/3 也够锐）。
//   ★ 它进 key：换屏（dpr 变）⇒ 缓存自然失效，不会拿旧倍率的图冒充新的。
int ViewerModel::previewPxScale() const
{
    return qMax(1, int(std::ceil(m_dpr > 0 ? m_dpr : 1.0)));
}

QString ViewerModel::previewKeyOf(int heightPx, int index) const
{
    return QStringLiteral("%1-%2-%3-%4")
        .arg(m_previewGen).arg(previewPxScale()).arg(heightPx).arg(index);
}

//   以 `center` 为中心左右交替取，直到铺满 `maxWidthPx`（最多 40 张）。
//   ★ 纯几何：`previewStrip()`（要哪几张 → 给界面）与 `previewEnsure()`（派哪几张）共用，
//     两边的 key 集合必须一模一样，否则"算出来的"和"去解的"会对不上。
QVector<int> ViewerModel::previewNeighbors(int center, int heightPx, int maxWidthPx, int gapPx) const
{
    QVector<int> idx;
    const int n = m_seq ? m_seq->count() : 0;
    if (n <= 0 || heightPx <= 0 || maxWidthPx <= 0) return idx;

    center = qBound(0, center, n - 1);
    const auto widthOf = [this, heightPx](int i) { return previewItemWidth(i, heightPx); };

    const int half = maxWidthPx / 2 + heightPx;
    const int gap = qMax(0, gapPx);        // ★ 间距由调用方给（与 QML 的 Row spacing 同一个值）
    idx << center;
    int total = widthOf(center);
    int leftW = 0, rightW = 0;
    int li = center - 1, ri = center + 1;
    const auto takeLeft = [&] { if (li < 0) return false; idx << li; total += widthOf(li) + gap;
                                leftW += widthOf(li) + gap; --li; return true; };
    const auto takeRight = [&] { if (ri >= n) return false; idx << ri; total += widthOf(ri) + gap;
                                 rightW += widthOf(ri) + gap; ++ri; return true; };
    while ((leftW < half || rightW < half) && idx.size() < 40) {
        bool added = false;
        if (leftW < half)  added = takeLeft()  || added;
        if (rightW < half) added = takeRight() || added;
        if (!added) break;
    }
    while (total < maxWidthPx && idx.size() < 40) {
        bool added = takeLeft();
        added = takeRight() || added;
        if (!added) break;
    }
    std::sort(idx.begin(), idx.end());
    return idx;
}

//   时间轴悬停预览：一次算完 **条目表 + 整条偏移 + 居中的那一页 + 就绪与否**
//   ★ **不发活**：`ready=false` 时前端自己去调 `previewEnsure()`（而且只在它认为组件空闲时）。
//   ★ **不返回"框的坐标"**（用户 2026-11-06 定）：定位框的位置与宽度一律由前端
//     **按 `index`（这批居中那一页）/ `hoverIndex`（指针在条里指着那一页）现算** ——
//     `items` 每条都带 `index` / `x` / `w`，配上这里的 `stripX` 就够算了。
//     以前返回 `focusX` / `focusW`（= 居中那一页的绝对 x 和宽）是多余的**快照**：
//     条一隐藏、快照被清掉就变成兜底值 0，下次出现时定位框会从 0 "飞"过来。
QVariantMap ViewerModel::previewStrip(int center, int heightPx, int maxWidthPx, int gapPx)
{
    QVariantMap result;
    result.insert(QStringLiteral("items"), QVariantList());
    result.insert(QStringLiteral("stripX"), 0);
    result.insert(QStringLiteral("index"), -1);        // 这批居中那一页（没有 = -1）
    result.insert(QStringLiteral("ready"), false);
    if (!m_seq || m_seq->count() <= 0 || heightPx <= 0 || maxWidthPx <= 0 || !m_previewStore)
        return result;

    const QVector<int> idx = previewNeighbors(center, heightPx, maxWidthPx, gapPx);
    if (idx.isEmpty()) return result;

    center = qBound(0, center, m_seq->count() - 1);
    const auto widthOf = [this, heightPx](int i) { return previewItemWidth(i, heightPx); };
    const int gap = qMax(0, gapPx);

    //   整条该在哪（Row 的唯一来源）：
    //   `wanted` = 让居中那一页落在窗口中线所需的位置；两端凑不够图时钳在 [maxWidth-rowW, 0]
    //   ⇒ 定位框的 x 由前端算 `stripX + item(index).x`，中线情形自然就是"窗口宽/2 − 框宽/2"。
    int leftSum = 0, rowW = -gap;
    for (int i : idx) rowW += widthOf(i) + gap;
    for (int i : idx) { if (i == center) break; leftSum += widthOf(i) + gap; }
    const int w = widthOf(center);
    const double wanted = maxWidthPx / 2.0 - (leftSum + w / 2.0);
    const double stripX = qMin(0.0, qMax(double(maxWidthPx - rowW), wanted));
    result.insert(QStringLiteral("stripX"), int(qRound(stripX)));   // 整条该在哪
    result.insert(QStringLiteral("index"), center);                 // 居中那一页
    //   ★ 框**不夹取**（用户 2026-11-04）：边缘处的图可能被窗口裁掉一截，框必须跟着那张图的
    //     真实位置走（超出部分由容器的 clip 自然裁掉），否则会对不齐 —— 前端用同一份数据算，
    //     天然满足。

    QHash<QString, PreviewStore::Entry> entries;
    QVariantList items;
    int xAcc = 0;                       // 该条在"条内"的左偏移（数据，供定位框按 hoverIndex 取用）
    bool ready = true;
    for (int i : idx) {
        const int iw = widthOf(i);
        const int ix = xAcc;
        xAcc += iw + gap;
        const QString key = previewKeyOf(heightPx, i);
        PreviewStore::Entry e;
        e.loc    = m_seq->at(i).loc;
        e.target = QSize(iw * previewPxScale(), heightPx * previewPxScale());
        entries.insert(key, e);
        if (!previewSettled(key)) ready = false;    // 在飞 / 还没解 ⇒ 这一批**还不能显示**

        QVariantMap m;
        m.insert(QStringLiteral("index"), i);
        m.insert(QStringLiteral("x"), ix);        // 条内左偏移（**数据**，不是渲染位置）
        m.insert(QStringLiteral("w"), iw);
        m.insert(QStringLiteral("h"), heightPx);
        m.insert(QStringLiteral("url"), QStringLiteral("image://preview/") + key);
        items << m;
    }
    {
        QMutexLocker lk(&m_previewStore->mutex);
        //   表的规模上限；**先清后插** —— 以前是插完再清，会把刚放进去的这一批也抹掉，
        //   然后 provider 找不到位置 ⇒ 那一格报 "Failed to get image from provider"。
        if (m_previewStore->entries.size() + entries.size() > 512) m_previewStore->entries.clear();
        for (auto it = entries.constBegin(); it != entries.constEnd(); ++it)
            m_previewStore->entries.insert(it.key(), it.value());
    }
    result.insert(QStringLiteral("items"), items);
    result.insert(QStringLiteral("ready"), ready);
    return result;
}

//   批量并行解码：一批里的缩略图在**线程池**里并行解出来；**同一时刻只跑一批**
void ViewerModel::startPreviewBatch(const QVector<PreviewJob> &jobs)
{
    if (jobs.isEmpty() || !m_previewStore) return;
    m_previewBusy = true;
    for (const PreviewJob &j : jobs) m_previewInFlight.insert(j.key);

    const auto store = m_previewStore;
    if (!m_previewWatcher) {
        m_previewWatcher = new QFutureWatcher<QString>(this);
        //   ★ 唯一的通知入口（用户 2026-11-06）：跑完 = **组件回到空闲**。
        //     不带批次号 ⇒ 前端按"此刻"的位置重算：位置变了就是新需求，没变就把剩下的补上。
        //     ★ 也**不在这里继续起下一批**（以前那套"采样当前位置再起一批"就是组件在调度）。
        QObject::connect(m_previewWatcher, &QFutureWatcherBase::finished, this, [this] {
            m_previewBusy = false;
            m_previewInFlight.clear();                     // 同一时刻只有一批 ⇒ 全清
            const QList<QString> failed = m_previewWatcher->future().results();
            for (const QString &k : failed)
                if (!k.isEmpty()) m_previewFailed.insert(k);   // 解不出来：算已了结、永不重派
            emit previewIdle();
        });
    }
    m_previewWatcher->setFuture(QtConcurrent::mapped(jobs, [store](const PreviewJob &j) -> QString {
        bool hasBytes = false;
        QImage img = imageread::imageScaled(j.loc, j.target, &hasBytes);
        //   ★ 坏图（有字节、解不出）在条上**也要有个东西**（用户 2026-11-06：不能空）：
        //     按 `j.target` **直接画**占位（绝不"画 1080 再缩到 90px"）。
        //     缺图（读不到字节）才是真空位 —— 那种什么都不画。
        if (img.isNull() && hasBytes) img = placeholder::draw(j.target);
        if (img.isNull()) return j.key;                    // 真的没有 ⇒ 报给主线程记一笔
        QMutexLocker lk(&store->mutex);                    // 锁只护内存读写，锁里不解码
        if (store->images.size() >= 512) store->images.clear();   // **先清后插**（别抹掉刚写进去的）
        store->images.insert(j.key, img);
        return QString();
    }));
}

void ViewerModel::shutdownPreviewWork()
{
    //   不再派新活；在飞的那几个回来时照旧落缓存 + 发一次 `previewIdle`（这时已经没人在听了）。
    m_previewStopped = true;
}

//   "这一张有结论了吗" = **解出来了 ∨ 判了失败**（在飞**不算**）
//   ★ 失败必须算"有结论"：否则一张坏图能让整批永远不就绪 ⇒ 预览条永远停在上一次的内容；
//     而且"未就绪 ⇒ 再派"会绕成死循环（派 → 失败 → 未就绪 → 再派）。
bool ViewerModel::previewSettled(const QString &key) const
{
    if (key.isEmpty() || !m_previewStore) return false;
    if (m_previewFailed.contains(key)) return true;
    QMutexLocker lk(&m_previewStore->mutex);
    return m_previewStore->images.contains(key);
}

//   派活（用户 2026-11-06）：**只派此刻还缺的**，而且**忙的时候一概不派**。
//   ★ 幂等：已缓存 / 已判失败 / 正在解 都跳过 ⇒ 前端调多少次都不会重复解。
//   ★ 返回 false 的两种含义对前端是一样的："现在没有活能干，等通知 / 等下一次事件"。
bool ViewerModel::previewEnsure(int center, int heightPx, int maxWidthPx, int gapPx)
{
    if (!m_seq || !m_previewStore || m_previewStopped) return false;
    if (m_previewBusy) return false;                   // ★ 组件忙 ⇒ 不派（同一个时刻只有一批）
    const QVector<int> idx = previewNeighbors(center, heightPx, maxWidthPx, gapPx);
    if (idx.isEmpty()) return false;

    QVector<PreviewJob> jobs;
    jobs.reserve(idx.size());
    for (int i : idx) {
        const QString key = previewKeyOf(heightPx, i);
        if (previewSettled(key) || m_previewInFlight.contains(key)) continue;
        PreviewJob j;
        j.key    = key;
        j.loc    = m_seq->at(i).loc;
        j.target = QSize(previewItemWidth(i, heightPx) * previewPxScale(),
                         heightPx * previewPxScale());
        jobs.append(j);
    }
    if (jobs.isEmpty()) return false;
    startPreviewBatch(jobs);
    return true;
}

int ViewerModel::previewItemWidth(int index, int heightPx) const
{
    if (!m_seq || index < 0 || index >= m_seq->count() || heightPx <= 0) return 0;
    const QSize s = m_seq->at(index).size;
    const qreal ratio = (s.isValid() && s.height() > 0) ? qreal(s.width()) / s.height() : 0.7;
    return qMax(24, int(qRound(heightPx * ratio)));
}

// ══ 前端线（重判）：唯一决定「显示 / 宣布 / 跳屏 / 问密码」的地方 ══════════
//   · 这一屏**已经宣布过** ⇒ 只补图（**不许**再宣布、再挂节拍）；
//   · 还有位置没结论 ⇒ 先把已就绪的格显示出来（双幅可以先出一格），不宣布；
//   · 有结论但一条图都没有：等密码 ⇒ 停在原地问；否则整屏都缺 ⇒ 同方向跳屏；
//   · 全都有结论且至少一张图 ⇒ 显示 + 宣布（**节拍只在这一刻挂**）。
//   以前这里叫 `judge()`，且"上屏"就等于"重新挂节拍" ⇒ 0ms 间隔下闹钟被反复重启。
//
//   解码模块的密码挑战：上层按作用域 id 作答；模块负责重试 / 拒绝后的状态事件。
void ViewerModel::supplyPassword(quint64 passwordRequestId, const QString &password)
{
    const QString key = m_pipe ? m_pipe->passwordScopeKey(passwordRequestId) : QString();
    //   先把该作用域里"等密码"的渲染状态清成待定（结果回来再由模块事件补上）。
    for (auto it = m_states.begin(); it != m_states.end(); ) {
        if (it->loaded.passwordLevel >= 0 && itemInPasswordScope(it.key(), key)) {
            m_stateOrder.removeAll(it.key());
            it = m_states.erase(it);
        } else {
            ++it;
        }
    }
    if (m_pipe) m_pipe->supplyPassword(passwordRequestId, password);
    if (!key.isEmpty() && m_seq) {
        //   密码补上后允许大图重新走 DirectTile（此前因缺密码回退过 P1）。
        for (int i = 0; i < m_seq->count(); ++i)
            if (m_bigTried.contains(i) && itemInPasswordScope(i, key))
                m_bigTried.remove(i);
    }
    evaluateScreen();
    reconcile();
}

void ViewerModel::declinePassword(quint64 passwordRequestId)
{
    if (m_pipe) m_pipe->declinePassword(passwordRequestId);
}

QString ViewerModel::passwordScopeKey(quint64 passwordRequestId) const
{
    return m_pipe ? m_pipe->passwordScopeKey(passwordRequestId) : QString();
}

void ViewerModel::evaluateScreen()
{
    updateLoading();                      // 浮层按当前状态当场算（唯一更新入口）
    if (!m_seq || m_seq->count() <= 0) return;
    //   ★ 条漫模式没有"屏"：不宣布、不挂节拍、不跳屏 —— 只把窗口里的几条重新摊到槽位上
    if (m_webtoon) { invalidateSurfaces(); return; }

    const int origin = screenStart(m_pos);    // 跳屏绕一圈回到它就停
    for (int guard = 0; guard < 4096; ++guard) {
        const int start = screenStart(m_pos);
        const QVector<int> items = screenItems(start);
        if (items.isEmpty()) return;

        //   ① 数三种格：等密码 / 没结论 / 有图（"用户已取消密码"的按"缺"算，不进等密码）
        int pending = 0, ready = 0, needsPw = 0;
        for (int i : items) {
            if (waitsPassword(i)) { ++needsPw; continue; }   // 模块已经触发密码挑战
            if (cellOf(i) == Cell::Pending) ++pending;
            else if (cellOf(i) == Cell::Ready) ++ready;
        }
        //   ★★ 等密码 ⇒ **先问、不挂节拍、也不渲染**（2026-11-05 用户定：见下面 pending 那段）。
        if (needsPw > 0) return;
        if (pending > 0) {                // ★ 还有位置没结论 ⇒ 不渲染、不宣布、不挂节拍
            //   ★★ **双幅必须两幅都到稳定态才渲染一次**（2026-11-05 用户定）：
            //     以前"先出已就绪的一格"会在一屏里**刷两次**（一格到、两格到各一次），
            //     渲染压力翻倍；而且**两次提交挤在同一帧里，后一次（＝右半）会被刷新率吃掉**
            //     ⇒ 视觉上就是"左边在动、右边不动"。
            //   ⇒ 未稳定时**什么都不动**：画面上还是上一屏，页码也不跳（老口径一并回来了）。
            return;
        }
        if (ready > 0) {                  // 全屏稳定且有图 ⇒ **一次**上屏
            if (updateDisplay(start, items)) {   // 只有"换了一屏"才计上屏数
                ++m_statScreens;                 // 每秒体检：这一秒上新屏的屏数
                //   播放中若槽里压着手动意图：屏幕一到位就消费（优先于自动闹钟）。
                if (m_playing && m_want != Want::None)
                    consumePendingNav();
            }
            return;
        }

        //   ③ 整屏都缺 ⇒ 跳屏（同方向）。★ 不走 `act()`：跳屏不改方向、也不算一次"换屏操作"
        const int next = nextScreen(start, m_dir != 0 ? m_dir : +1);   // 0 只在这里回退前向
        if (next < 0 || next == origin) {     // 到头 / 绕一圈回到出发那屏 ⇒ 停
            qCWarning(lcUi).noquote()
                << QStringLiteral("[ui] viewer: screen at %1 is missing and no further screen "
                                  "exists (skipped %2)").arg(start).arg(m_skipped);
            if (m_playing) stopPlaying(tr("End reached · slideshow stopped"));
            return;
        }
        ++m_skipped;
        qCDebug(lcUi).noquote()
            << QStringLiteral("[ui] viewer: screen at %1 is missing, skipping (total skipped %2)")
                   .arg(start).arg(m_skipped);
        m_pos = next;
        reconcile();                      // 派新屏的活（可能当场写出新的"缺"）
    }
    qCWarning(lcUi) << QStringLiteral("[ui] viewer: evaluateScreen hit the skip guard");
}


//   本屏每一格的**前端口径**：
//     · 区间外（文件夹循环跨边界那一格）⇒ 缺（不显示、也不等它）；
//     · 已知缺 ⇒ 缺；有图（真图 / 占位图）⇒ 有图；
//     · **等密码 → 还没结论**（★ 2026-11-05 用户纠正）：它不是"缺"，也不能算"有结论"——
//       图还没拿到，用户也没答，节拍**不许**挂（否则会带着一个永远空着的半页往前翻）。
//       用户取消密码之后才降级成"缺"（那时才允许跳屏 / 挂节拍）。
ViewerModel::Cell ViewerModel::cellOf(int item) const
{
    if (item < 0) return Cell::Missing;
    if (!inLoopScope(item)) return Cell::Missing;
    if (isMissing(item)) return Cell::Missing;
    if (waitsPassword(item)) return Cell::Pending;
    if (entryReady(item)) return Cell::Ready;
    return Cell::Pending;
}

//   本屏每个位置都有结论（有图 / 缺）= **不在等缓存**（节拍能不能挂看它）。
//   ★★ **只看本屏**（`screenItems(screenStart(m_pos))`）：预取窗口 `L` 是**后台**的事，
//     从来不是"上屏/挂钟"的条件 —— 翻一屏只等这一屏那一两格（2026-11-05 用户强调）。
//   ★ "等密码（用户还没取消）"算 **没结论** ⇒ 不挂钟（它既不是缺、也不该被翻过去）。
bool ViewerModel::screenSettled() const
{
    if (!m_seq || m_seq->count() <= 0) return false;
    //   条漫：OSD 只讲**窗口顶部那一条**（+ 滚动位置），没有"本屏"
    const QVector<int> items = m_webtoon ? QVector<int>{ cursor() }
                                         : screenItems(screenStart(m_pos));
    for (int i : items)
        if (cellOf(i) == Cell::Pending) return false;
    return true;
}

//   本屏有"等密码"拿不到的图（派生）：界面据此显示"无密码，无法查看"的占位
bool ViewerModel::screenNeedsPassword() const
{
    if (!m_seq || m_seq->count() <= 0) return false;
    return screenWaitsPassword(screenItems(screenStart(m_pos)));
}

//   本屏有没有"要密码"的条目（有就**不跳屏**：停在原地等用户输密码，见设计 22 §5.3）
bool ViewerModel::screenWaitsPassword(const QVector<int> &items) const
{
    for (int i : items)
        if (waitsPassword(i)) return true;
    return false;
}

//   上屏：按**位置**写 `imageA` / `imageB`（有图 ⇒ 那张图；缺 ⇒ 空图），
//   写 `keyCount`（本屏位置数）、`cursor`（本屏起点）、文件名，**变了才** emit。
//   ★★ **一屏只调一次**（2026-11-05 用户定）：调用点只剩"全屏稳定、准备宣布"那一处 ——
//      双幅里绝不在"只到一半"时先刷一次（一屏两次渲染；两次提交挤同一帧，
//      **后一次＝右半**会被刷新率吃掉 ⇒ 看着像"左边更快"）。
//   ★ 还没稳定时**根本不动画面**（不清 `imageA` / `imageB`、不跳页码）：见 `evaluateScreen()`。
//   ★ 按幅判变化、只发变了的那一幅（别让没变的那半白重传一次纹理）。
bool ViewerModel::updateDisplay(int start, const QVector<int> &items)
{
    const QImage a = imageOf(items.value(0, -1));
    const QImage b = imageOf(items.value(1, -1));
    //   ★ 源坐标几何的锚点：几何只认这两条的 `Sequence::Item::size`，不认解码图尺寸
    //     （降采样换纹理不改"这一页多大"；2026-12-12）。
    m_shownItemA = items.value(0, -1);
    m_shownItemB = items.value(1, -1);
    //   换屏后旧屏的临时源/在流立即作废（用户：换图删除；不持久化）。
    pruneBigDecode();
    //   ★ **按幅判变化、按幅 emit**（2026-11-05 用户报"双幅时第一幅比第二幅刷得勤"）：
    //     以前只要任一格变了就两个信号都发 ⇒ 双幅里第二页晚到时，第一页（没变）也被重新
    //     赋值一次（QML 那边等于重传纹理 / 重画），看起来就是"第一幅一直在刷"。
    const bool aChanged = a.cacheKey() != m_imageA.cacheKey();
    const bool bChanged = b.cacheKey() != m_imageB.cacheKey();
    const bool imageChanged = aChanged || bChanged;
    const bool screenChanged = (m_cursor != start) || (m_keyCount != items.size());

    // 顶栏文件名：按**这一屏真实的条目**取（配对可能跳过缺条目，不能拿 cursor+1 推）
    QString name;
    if (m_seq) {
        const auto nameOf = [this](int idx) {
            return (idx >= 0 && idx < m_seq->count()) ? m_seq->at(idx).displayName : QString();
        };
        name = nameOf(items.value(0, -1));
        const QString bn = nameOf(items.value(1, -1));
        if (!bn.isEmpty()) name += QStringLiteral(" · ") + bn;
    }
    const QString path = relativePathOf(items.value(0, -1));
    const bool metaChanged = (name != m_screenName) || (path != m_screenPath);

    m_imageA     = a;
    m_imageB     = b;
    m_screenName = name;
    m_screenPath = path;
    m_keyCount   = items.size();
    m_cursor     = start;
    updateLoading();                          // 上屏之后也更新一次（浮层与其他状态无关）
    if (aChanged) emit imageAChanged();        // ★ 只发**变了的那一幅**（见上）
    if (bChanged) emit imageBChanged();
    if (!imageChanged && !screenChanged && !metaChanged) return false;
    emit currentChanged();
    //   换画面 ⇒ 视图态复位：
    //     · 未锁定：按当前 fit 重算 zoom；已锁定：**只保留 zoom**（不重算）。
    //     · pan 两种情况下都按**翻页方向**归位（`placePanForNewScreen`）。
    //   ★ 判据用 `screenChanged`（真的换了一屏），不用 `imageChanged`：同一屏里图晚到、
    //     或密码重试后换了图，不该把用户已经滚到的位置打回顶部（旧实现会）。
    if (screenChanged) {
        if (!m_zoomLocked) applyFit();
        placePanForNewScreen();
        recalcTiles();
        //   画面上那一屏换了（几何已按新屏算完）：重新进入回执状态。
        beginPresentation();
    } else if (imageChanged) {
        //   ★ 同一屏里**换了纹理**（补原图 / 密码重试后晚到的图）也要重填槽位：
        //     槽位里的 `image` 是留存状态，不刷新的话渲染侧还拿着旧纹理
        //     （2026-12-12 补原图实测：模型是原图、GPU srcpool 还停在降采样图）。
        recalcTiles();
        //   DirectTile 失败回退 / 同一屏晚到的图：如果当前没有待回执状态
        //   （DirectTile 占位已被撤掉），普通图交屏后必须重新等一帧回执。
        if (!m_webtoon && m_presentation == Presentation::None)
            beginPresentation();
    }
    return screenChanged;
}

// ══ OSD 信息行（**按需读取**，无状态；用户 2026-10-21 定案）═════════════════
//   · OSD / EXIF 不归 `Sequence`（它只描述序列），也不做 VM 状态 ⇒ 界面要时才读；
//   · 一次读 = 一次条目探测（格式 + 尺寸 + 页数，**不解码**）+ 元数据解析；
//   · 元数据不截头字节：磁盘文件把**路径**交给解析器（它自己 seek），
//     包内成员给整份字节（本来就在内存）—— 详见 exifmeta.h。
namespace {
const QString kSecFile  = QCoreApplication::translate("fetch::ViewerModel", "File");
const QString kSecImage = QCoreApplication::translate("fetch::ViewerModel", "Image");
const QString kSecExif  = QStringLiteral("EXIF");

QString humanBytes(qint64 n)
{
    if (n < 0) return {};
    if (n < 1024) return QStringLiteral("%1 B").arg(n);
    if (n < 1024 * 1024) return QStringLiteral("%1 KB").arg(n / 1024.0, 0, 'f', 1);
    if (n < qint64(1024) * 1024 * 1024) return QStringLiteral("%1 MB").arg(n / 1048576.0, 0, 'f', 1);
    return QStringLiteral("%1 GB").arg(n / 1073741824.0, 0, 'f', 2);
}
}  // namespace

//   相对图集根的路径：`文件夹/…/压缩包!/包内成员`（容器层数取自 `loc.members`）
QString ViewerModel::relativePathOf(int idx) const
{
    if (!m_seq || idx < 0 || idx >= m_seq->count()) return {};
    const QStringList chain = m_seq->chainAt(idx);
    if (chain.isEmpty()) return {};
    const int depth = qMax(0, m_seq->at(idx).members().size() - 1);   // 容器层数
    const int boundary = chain.size() - depth;                        // 第一个"包内"元素
    QString out;
    for (int i = 0; i < chain.size(); ++i) {
        if (i > 0) out += (i == boundary) ? QStringLiteral("!/") : QStringLiteral("/");
        out += chain.at(i);
    }
    return out;
}

QVariantList ViewerModel::osdColumn(int idx)
{
    QVariantList rows;
    if (!m_seq || idx < 0 || idx >= m_seq->count()) return rows;
    const Sequence::Item &it = m_seq->at(idx);
    const auto add = [&rows](const QString &k, const QString &v, const QString &section) {
        if (k.isEmpty() || v.isEmpty()) return;      // 没有的行不出现（不显示 "—"）
        QVariantMap m;
        m.insert(QStringLiteral("k"), k);
        m.insert(QStringLiteral("v"), v);
        m.insert(QStringLiteral("section"), section);
        rows.append(m);
    };

    // ── 文件（序列 + 上层给的上下文，不需要读盘）──
    add(tr("Index"), QStringLiteral("%1 / %2").arg(idx + 1).arg(totalPages()), kSecFile);
    add(tr("File"), it.displayName, kSecFile);
    const QString tail = relativePathOf(idx);
    if (tail != it.displayName) add(tr("Path"), tail, kSecFile);   // 根目录下与文件名相同 ⇒ 不重复
    add(tr("Folder"), it.folderLabel, kSecFile);
    //   ★ 2026-10-31：图集没了 ⇒ 这一行（图集标题）一并删掉

    // ── 图像 / EXIF（**工作线程读**，2026-12-09）──
    //   ★ 这里**绝不碰文件/容器**：GUI 线程上 probe + EXIF 实测 p50=16 ms / p90=129 ms
    //     （4103 张、成员在压缩包里的收藏库），换一屏就卡一下。
    //     ⇒ 只做两件事：把**已知**信息拼出来 + 派一次后台读取。
    //   ★ 快翻（`m_osdFlipRate > kOsdFastFlipRate`）时**降级**：只显示已知行，不派活 ——
    //     工作线程返回时图早翻过去了，那份数据没人看（用户 2026-12-09 定）。
    if (it.size.isValid()) {
        const QString dims = QStringLiteral("%1×%2").arg(it.size.width()).arg(it.size.height());
        add(tr("Resolution"), dims, kSecImage);          // 序列里就有，不必等 probe
    }
    if (!m_osdFast) {
        requestOsdDetail(idx);
        const auto dit = m_osdDetail.constFind(idx);
        if (dit != m_osdDetail.constEnd() && dit->ready) {
            const OsdDetail &d = *dit;
            if (d.size.isValid() && d.size != it.size) {
                const QString dims = QStringLiteral("%1×%2").arg(d.size.width()).arg(d.size.height());
                add(tr("Resolution"), d.rotated ? dims + tr(" (rotated by EXIF)") : dims,
                    kSecImage);
            }
            QString kind = d.format.toUpper();
            if (kind.isEmpty()) kind = tr("Unknown");
            if (d.pages > 1) kind += QStringLiteral(" %1/%2").arg(it.loc.page + 1).arg(d.pages);
            add(tr("Type"), kind, kSecImage);
            add(tr("Size"), humanBytes(d.bytes), kSecImage);
            add(tr("Color space"), d.colorSpace, kSecImage);
            for (const auto &row : d.exif) add(row.first, row.second, kSecExif);
            if (d.exifTotal > d.exif.size())
                add(tr("Other"),
                    tr("… %1 more").arg(d.exifTotal - d.exif.size()), kSecExif);
        }
    }
    return rows;
}

//   快翻判定（2026-12-09 用户定）：**只用一个阈值**，不做复杂状态机。
//   超过阈值 ⇒ OSD 降级成"只显示序列里已知的行"，不派 probe/EXIF 的活 ——
//   工作线程回来时图早翻过去了，那份详细数据没人看。
//   ★ 状态变化只 bump `m_osdRevision`、**不在这里 emit**：本函数会在 `osdRows()` 里被
//     QML 的 refresh() 间接调用，同步 emit 会立刻重入。QML 的 200 ms 兜底轮询拿
//     `osdRevision` 比 `screenKey()`，自然会把变化捡起来；详细数据到达时另有信号。
bool ViewerModel::updateOsdFast()
{
    const bool fast = m_osdLastAdvanceMs > 0 && nowMs() - m_osdLastAdvanceMs < 1000
                      && m_osdFlipRate > kOsdFastFlipRate;
    if (fast != m_osdFast) {
        m_osdFast = fast;
        ++m_osdRevision;
    }
    return fast;
}

//   "停下来补一下"：当前屏还有条目**从没派过** probe ⇒ true（前端重建一次，就会派活）。
//   ★ 已派过（含在飞占位）⇒ false，避免 200 ms 一次地反复重建；详细数据到达时由
//     `osdDetailReady` 触发那一次重建。
bool ViewerModel::osdNeedsDetail()
{
    if (!m_seq || m_seq->count() <= 0) return false;
    if (updateOsdFast()) return false;               // 还在快翻：不补（用户 2026-12-09 的降级）
    const QVector<int> items = m_webtoon ? QVector<int>{ cursor() }
                                         : screenItems(screenStart(m_pos));
    for (int i : items)
        if (!m_osdDetail.contains(i)) return true;
    return false;
}

//   OSD 的详细数据：**派一次后台读取**（幂等）。probe 对包内成员要把整份成员取出来，
//   EXIF 再解析一次 —— 两件都贵，所以只在这里做，且结果按条目缓存。
void ViewerModel::requestOsdDetail(int item)
{
    if (!m_seq || item < 0 || item >= m_seq->count()) return;
    if (m_osdDetail.contains(item)) return;          // 已缓存 / 已在飞（占位）
    OsdDetail d;
    d.epoch = m_epoch;
    d.ready = false;
    m_osdDetail.insert(item, d);                     // 先占位：同一拍里多次刷新不会重复派
    const Sequence::Item meta = m_seq->at(item);
    const quint64 epoch = m_epoch;
    const std::shared_ptr<Poster> poster = m_poster;
    static QObject *const sink = new QObject;        // 同 `preload`：长期存在的主线程接收者
    QtConcurrent::run([poster, epoch, item, meta] {
        OsdDetail out;
        out.epoch = epoch;
        out.ready = true;
        const imageread::Probe pb = imageread::probe(meta.loc);
        exifmeta::Source esrc;
        if (meta.loc.members.isEmpty()) esrc.path = meta.loc.diskPath;
        else                            esrc.bytes = pb.memberBytes;   // 只活到下面 `read` 完
        const exifmeta::Info info = exifmeta::read(esrc, pb.format);
        out.size       = pb.size.isValid() ? pb.size : meta.size;
        out.rotated    = pb.rotated;
        out.format     = pb.format;
        out.pages      = pb.pages;
        out.bytes      = pb.bytes;
        out.colorSpace = info.colorSpace;
        out.exifTotal  = info.total;
        for (const auto &row : info.rows) out.exif.append({ row.first, row.second });
        QMetaObject::invokeMethod(sink, [poster, item, out] {
            if (!poster->valid || !poster->target) return;           // 查看器已经关了
            poster->target->onOsdDetail(out.epoch, item, out);
        }, Qt::QueuedConnection);
    });
}

void ViewerModel::onOsdDetail(quint64 epoch, int item, const OsdDetail &d)
{
    if (epoch != m_epoch) return;                    // 换来源了：结论作废
    if (!m_seq || item < 0 || item >= m_seq->count()) return;
    m_osdDetail.insert(item, d);
    //   缓存上限：只挡"翻回去看一眼"，所以淘汰**离当前位置最远**的那条。
    while (m_osdDetail.size() > kOsdCacheMax) {
        int worst = -1, worstDist = -1;
        for (auto it = m_osdDetail.cbegin(); it != m_osdDetail.cend(); ++it) {
            if (!it->ready) continue;                // 在飞的占位不能删（否则会重复派）
            const int dist = qAbs(it.key() - m_pos);
            if (dist > worstDist) { worstDist = dist; worst = it.key(); }
        }
        if (worst < 0 || worst == item) break;
        m_osdDetail.remove(worst);
    }
    ++m_osdRevision;
    emit osdDetailReady();
}

//   一次调用 = 当前这一屏所有可见位置各一列（双幅两列）
QVariantList ViewerModel::osdRows()
{
    QVariantList cols;
    if (!m_seq || m_seq->count() <= 0) return cols;

    //   ★ 快翻判定见 `updateOsdFast()`：快翻时 OSD 降级成"只显示已知行"，不派 probe/EXIF。
    updateOsdFast();
    //   ★ 条漫：OSD 只讲**当前条目**（窗口顶部那一条）—— 不进双幅那套"两列"逻辑，
    //     从单幅还是双幅进都一样（用户 2026-12-08 明确）。
    const QVector<int> items = m_webtoon ? QVector<int>{ cursor() }
                                         : screenItems(screenStart(m_pos));
    for (int idx : items) {
        const QVariantList col = osdColumn(idx);
        if (col.isEmpty()) continue;
        QVariantMap column;
        column.insert(QStringLiteral("rows"), col);
        cols.append(column);
    }
    return cols;
}

//   loading（界面浮层）的**唯一写点**，当场按当前状态算：
//     还没有序列
//     或（还没扫完 且（还没有条目 或 位置已处在已知末尾））
//   · notReady 那一半：第一批条目到达（count > 0）就不再成立 ⇒ **自动解除**（不等解码）；
//   · 到达边界那一半：下一批把末尾推走、或扫描结束，就不再成立 ⇒ **自动解除**
//     —— 没有任何显式的进入 / 解除状态；
//   · 扫描结束哪怕末尾没变也不再显示（不用再等了）；扫完还没有条目（空目录）⇒ 假；
//   · **正常等图片缓存（当前这条还没解好）⇒ 假**。
void ViewerModel::updateLoading()
{
    bool on = true;                           // 还没有序列
    if (m_seq) {
        on = !m_seq->scanFinished()
             && (m_seq->count() <= 0 || m_pos >= m_seq->count() - 1);
    }
    if (m_loading == on) return;
    m_loading = on;
    emit loadingChanged();
}

} // namespace fetch
