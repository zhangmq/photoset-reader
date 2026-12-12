#include "viewermodel.h"

#include "sessioninhibit.h"
#include "logging.h"

#include "exifmeta.h"
#include "gpuscale.h"
#include "placeholder.h"
#include "cputopology.h"
#include "prefetchdepth.h"
#include "hugeimage.h"
#include "memstats.h"

#include <QCoreApplication>
#include <QDebug>
#include <QColor>
#include <QPainter>
#include <QPen>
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

//   ── 读/解流水线（2026-12-11）──────────────────────────────────────────────
//   **1 个读线程 + N 个解码线程**（N = 性能核数，见 `DecodePipe`）：读盘串行、解码并行。
//   读端领先量 = **级数**（解码线程各占一件 + 一件备用），由管道内部定，不按"需求速度"算：
//   需求只决定**取谁**（priority），不决定**取多少**。页模式与条漫共用这一条流水线。
//   条漫的基线并发上限 6 = 3 解 + 2 预读 + 1 在读（它自己的窗口语义，见 webtoonReconcile）。
static constexpr int kWtLookahead = 2;   // 条漫"多解几屏"（级数之外的前瞻策略数）
static void retirePipe();            // 定义在 DecodePipe 之后
static QObject *postSink();         // 结果投递的接收者（**必须在主线程创建**）

static QObject *postSink();         // 结果投递的接收者（**必须在主线程创建**）

//   ★ 生产的时间源 = **单调时钟**（`steady_clock`）：系统时间跳变不影响节拍；
//     自检可以 `setNowFn` 注入虚拟时钟（节奏精确验证，不靠真实 sleep）。
static qint64 steadyNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ══ 构造 / 析构 ═════════════════════════════════════════════════════════════
//   `prefetchEnabled` = 预取开关（关掉 = 只备本屏）。深度不是参数：它由
//   「翻页速度 × 单张耗时」算出来（`prefetch::depthFor`，用户 2026-12-09 定）。
//   `downsampleOnLoad` = 载入时按屏幕降采样（设置项）：首屏更快/预取更省内存；
//   预取静默后只给当前屏补原图（见 reconcile 里的 upgrade 分支）。
ViewerModel::ViewerModel(bool prefetchEnabled, bool downsampleOnLoad, SessionInhibit *inhibit,
                         QObject *parent)
    : QObject(parent),
      m_prefetchOn(prefetchEnabled),
      m_downsampleOnLoad(downsampleOnLoad),
      m_inhibit(inhibit),
      m_poster(std::make_shared<Poster>())
{
    //   ★ 接收者必须**在主线程创建**（worker 线程只投递）。在 worker 里 first-call
    //     会把 QObject 的线程归属定到那条线程，而它没有事件循环 ⇒ 结果永远送不到。
    (void)postSink();
    m_poster->target = this;
    m_dir = 0;                      // 起始方向：前向
    //   条漫模式的 4 个渲染槽（数量固定 ⇒ 滚动时不创建/销毁缩放项）
    ensureSlotCapacity(kSlotMin);        // 先给最小值；视口/缩放定了再按 1.5×n 长
    m_now = steadyNowMs;
    //   验收用（`--log-level debug`）：开关值与派生深度不在这里打（深度每拍都可能变），
    //   看 `[ui] prefetch:` 那一行。
    qCDebug(lcUi).noquote() << QStringLiteral("[ui] viewer: prefetch %1 (depth auto)")
                                   .arg(m_prefetchOn ? QStringLiteral("on") : QStringLiteral("off"));
    qCDebug(lcUi).noquote() << QStringLiteral("[ui] viewer: downsample on load %1")
                                   .arg(m_downsampleOnLoad ? QStringLiteral("on")
                                                           : QStringLiteral("off"));
    //   ★ 单发闹钟：只负责"到点叫醒"。**不是节拍器** —— 节奏由单调时钟算
    //     （`到期 = 请求时刻 + 间隔`），所以默认精度够用（Qt 定时器只会晚到、不会早到）。
    m_beat = new QTimer(this);
    m_beat->setSingleShot(true);
    m_beat->setTimerType(Qt::CoarseTimer);
    connect(m_beat, &QTimer::timeout, this, &ViewerModel::onBeat);
    //   ★ 每秒体检（用户自己跑 5 秒对比预取 0/8 时看这一行）：只打日志，不参与任何调度。
    m_stat = new QTimer(this);
    m_stat->setInterval(1000);
    m_stat->setTimerType(Qt::CoarseTimer);
    connect(m_stat, &QTimer::timeout, this, &ViewerModel::onStatTick);
    m_stat->start();
    //   ★ 条漫静止判定（设计 23 §2.2）：滚动每推进一拍就重启；停稳 kWtSettleMs 后
    //     补一拍 reconcile（此时 scroll 未变）⇒ 把 ahead 放掉并出一帧。
    //     不能在"scroll 没变"时立刻放：60 fps 下解码完成恰好落在两帧之间，会误判静止、
    //     把前方提前量擦掉又重解（抖动）。
    m_wtSettle = new QTimer(this);
    m_wtSettle->setSingleShot(true);
    m_wtSettle->setTimerType(Qt::CoarseTimer);
    connect(m_wtSettle, &QTimer::timeout, this, [this] {
        if (!m_webtoon) return;
        m_wtStationary = true;      // 从这里起算静止，直到下一次滚动
        webtoonReconcile();         // 擦 ahead：Ready 立即；InFlight 回填后由下一拍擦
        invalidateSurfaces();       // 像素表变了 ⇒ 出一帧
    });
}

//   **不 join 工作线程**（join 会把退出拖住几百毫秒）：**不加锁**地置失效记号 + 置空目标
//   —— 这两个写与在飞结果那条 lambda 里的读**同在主线程** ⇒ 不需要锁、不需要 atomic。
//   ★ 每个 `ViewerModel` 实例有**自己的一份 `Poster`**（由 `shared_ptr` 持有）：析构置完之后，
//     此后所有还在路上的结果**全部丢弃** —— 这是**正常路径**（`ViewerModel` 是短的、
//     随查看建了又毁；长期存在的只有 `preload` 里那个接收者）。
ViewerModel::~ViewerModel()
{
    //   兜底：viewer 在播放中被销毁（换来源时正常路径会先 setPlaying(false)）⇒ 必须归还抑制，
    //   否则"别让屏幕睡"会一直挂着，直到进程退出。
    if (m_playing && m_inhibit) m_inhibit->setActive(false);
    m_poster->valid  = false;
    m_poster->target = nullptr;
    //   不 join 工作线程：`Poster` 失效之后，在途结果回来时一律丢弃（正常路径）。
}

// ══ 占位图（2026-11-05）══════════════════════════════════════════════════════
//   有字节、但解码器给不出图 ⇒ 画占位图。**实现搬到了 `placeholder.h`**（2026-11-06）：
//   预览条也要给坏图画占位（按 90px 直接画，绝不"画 1080 再缩"），两处必须同一份几何。
//   尺寸规则也变了（用户定）：有原图尺寸 ⇒ 等比装进 1920×1080；没有 ⇒ 1080×1080 方图。
//   ★ 只读入参、不碰 `this` ⇒ 仍在**工作线程**里调（GUI 线程不做像素活）。

//   post 的接收者：**长期存在的主线程对象**（故意不析构 ⇒ 不会先死）。
//   `ViewerModel` 先死也不影响它；结果采不采用由 poster 的 valid/target 判。
static QObject *postSink()
{
    static QObject *const sink = new QObject;
    return sink;
}

namespace {

//   一条作业的**请求**（可拷贝，调用方按窗口顺序整份交进来）。
//   `key` 由模式决定（页模式 = 条目下标；条漫 = contentId），同一时刻只有一族在跑。
//   `priority` 0 = 最急（当前屏 / 基线），越大越靠后；同 priority 按入队顺序。
struct DecodeRequest {
    quint64 key = 0;
    int     priority = 10;
    imageread::Location loc;
    //   ★ 载入降采样：非空 ⇒ 按这个尺寸解（显示坐标系）。**在派活那一刻定**，之后不再重解
    //     （放大超过这一档先模糊上采样，细节归 P2 的可见区域切片）。
    QSize   target;
    qint64  submittedAtMs = 0;                                    // 派活时刻（诊断用）
    std::function<void(const imageread::Loaded &, qint64)> done;  // (结果, 派活时刻)
};

//   管道内部的作业（不外露）：带上"读到哪儿了"与"还该不该做"。
struct PipeJob {
    DecodeRequest req;
    imageread::Raw raw;                     // 读线程填
    quint64 seq = 0;                        // 同 priority 的 FIFO（= 入队顺序 ≈ 页序）
    std::atomic<bool> stale{false};         // 被取消 / 换代：不再读、不再解、不回调
    std::atomic<bool> finished{false};      // 已解完、结果已投递，等模型确认（`ack`）
};

class DecodePipe
{
public:
    static DecodePipe &instance()
    {
        static DecodePipe *p = new DecodePipe;   // 进程级；线程不 join（与其它解码线程同一约定）
        s_created = true;
        return *p;
    }
    static bool created() { return s_created; }

    //   作废**全部**未完成的作业（换来源 / 切模式时调）：在途的置 stale，结果不再回调。
    void retireAll();

    //   把"现在要做的作业"整份交进来（顺序即优先级，0 最急）。**幂等**。
    //   ★★ **稳定推进（±1 / 幻灯片）下从不取消**：作业一旦提交就走完，读/解都不中途作废。
    //     动态收缩靠"不再新建 + 深度逐步缩减"。
    //   ★★ **用户 jump 是另一回事**：`retireAll()` 一刀清零、重来（不是微操作取消）。
    //   返回新建了几条（`started` 统计用）。
    int  setWantedJobs(const QVector<DecodeRequest> &wanted);

    //   只管"加一条"（条漫那条路径在合并窗口前先用它；合并完成后一起走 `setWantedJobs`）。
    void submit(const DecodeRequest &request);

    //   模型拿到了这条结果（无论采纳与否）：把"已解完"的作业从表里摘掉。
    //   ★ 完成到采纳之间**必须留着**这条记录：否则这几十毫秒里任何一次重拍都会
    //     判定"既没作业、也没结果" ⇒ 再建一条（实测正好是 2× 创建）。
    void ack(quint64 key);

    //   本代已提交、还没有结果的作业数（**派生**，不另存计数器）。
    int  unfinishedJobCount() const;
    //   流水线容量 = 读 1 + 解 N（级数）。调用方要算"同时能有多少作业在飞"时用它，
    //   不要再自己写一个常数。
    int  pipelineDepth() const { return m_decoders + 1; }

private:
    DecodePipe();
    void readerLoop();
    void decoderLoop();
    //   读、解两段共用：本代 + 未 stale + priority 最小 + seq 最小。
    int  pickLocked(const std::deque<std::shared_ptr<PipeJob>> &queue) const;
    void retireLocked();

    mutable std::mutex m_mutex;
    std::condition_variable m_cvRead, m_cvDec;
    std::deque<std::shared_ptr<PipeJob>> m_unread;    // 还没读
    std::deque<std::shared_ptr<PipeJob>> m_read;      // 已读、等解码
    QHash<quint64, std::shared_ptr<PipeJob>> m_live;  // 本代所有未完成（含正在读/解的那一条）
    quint64 m_nextSeq = 0;
    int     m_decoders = 1;
    static bool s_created;
};

bool DecodePipe::s_created = false;

DecodePipe::DecodePipe()
{
    std::thread([this] { readerLoop(); }).detach();
    m_decoders = qMax(1, cputopology::decodeThreads());
    for (int i = 0; i < m_decoders; ++i)
        std::thread([this] { decoderLoop(); }).detach();
}

//   读端领先量 = **级数**：解码线程各占一件 + 一件备用（正在读的那一件另算）。
//   ★ 这是物理量（级数），不是"需求速度"算出来的数字：需求只决定**取谁**，不决定**取多少**。
void DecodePipe::readerLoop()
{
    for (;;) {
        std::shared_ptr<PipeJob> job;
        {
            std::unique_lock<std::mutex> lk(m_mutex);
            m_cvRead.wait(lk, [this] {
                return !m_unread.empty() && int(m_read.size()) < m_decoders + 1;
            });
            const int idx = pickLocked(m_unread);
            if (idx < 0) continue;
            job = m_unread[size_t(idx)];
            m_unread.erase(m_unread.begin() + idx);
        }
        if (job->stale.load()) continue;
        job->raw = imageread::readRaw(job->req.loc);       // ★ 唯一的读盘点（串行）
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            if (job->stale.load()) continue;               // 读的过程中被取消：字节直接丢
            m_read.push_back(job);
        }
        m_cvDec.notify_one();
    }
}

void DecodePipe::decoderLoop()
{
    for (;;) {
        std::shared_ptr<PipeJob> job;
        {
            std::unique_lock<std::mutex> lk(m_mutex);
            m_cvDec.wait(lk, [this] { return !m_read.empty(); });
            const int idx = pickLocked(m_read);            // ★ 不再取队首：按 priority 取
            if (idx < 0) continue;
            job = m_read[size_t(idx)];
            m_read.erase(m_read.begin() + idx);
        }
        m_cvRead.notify_one();                             // 腾出一个预读位
        if (job->stale.load()) continue;
        imageread::Loaded res = imageread::decodeRaw(job->raw, job->req.loc.page,
                                                     job->req.target);
        res.readMs = job->raw.readMs;
        job->raw = imageread::Raw();                       // 字节解完立刻放（不留 ×N）
        const bool wanted = !job->stale.load();
        if (wanted) {
            job->finished.store(true);                     // 留在表里，等模型 ack
        } else {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_live.remove(job->req.key);                   // 被取消的：到此为止
        }
        if (wanted && job->req.done)
            job->req.done(res, job->req.submittedAtMs);
    }
}

int DecodePipe::pickLocked(const std::deque<std::shared_ptr<PipeJob>> &queue) const
{
    int best = -1;
    for (int i = 0; i < int(queue.size()); ++i) {
        const PipeJob *a = queue[size_t(i)].get();
        if (a->stale.load()) continue;
        if (best < 0) { best = i; continue; }
        const PipeJob *b = queue[size_t(best)].get();
        if (a->req.priority < b->req.priority
            || (a->req.priority == b->req.priority && a->seq < b->seq))
            best = i;
    }
    return best;
}

void DecodePipe::retireLocked()
{
    for (auto &job : m_live)
        job->stale.store(true);
    m_live.clear();
    m_unread.clear();
    m_read.clear();
    m_cvRead.notify_all();
    m_cvDec.notify_all();
}

void DecodePipe::retireAll()
{
    std::lock_guard<std::mutex> lk(m_mutex);
    retireLocked();
}

void DecodePipe::submit(const DecodeRequest &request)
{
    std::lock_guard<std::mutex> lk(m_mutex);
    if (m_live.contains(request.key)) return;               // 同 key 至多一条（幂等）
    auto job = std::make_shared<PipeJob>();
    job->req = request;
    job->seq = ++m_nextSeq;
    m_unread.push_back(job);
    m_live.insert(request.key, job);
    m_cvRead.notify_one();
}

int DecodePipe::setWantedJobs(const QVector<DecodeRequest> &wanted)
{
    std::lock_guard<std::mutex> lk(m_mutex);
    QHash<quint64, int> wantPrio;
    wantPrio.reserve(wanted.size());
    for (const DecodeRequest &r : wanted)
        wantPrio.insert(r.key, r.priority);

    //   ① 改顺序：窗口里的作业按新顺序。**窗口外的什么都不做**（不取消、不改优先级）
    for (auto it = m_live.begin(); it != m_live.end(); ++it) {
        const auto prio = wantPrio.constFind(it.key());
        if (prio != wantPrio.cend()) it.value()->req.priority = prio.value();
    }

    //   ② 新增：窗口里还没有作业的（幂等：同一局面重复调用不产生新作业）
    int created = 0;
    for (const DecodeRequest &r : wanted) {
        if (m_live.contains(r.key)) continue;
        auto job = std::make_shared<PipeJob>();
        job->req = r;
        job->seq = ++m_nextSeq;
        m_unread.push_back(job);
        m_live.insert(r.key, job);
        ++created;
    }
    if (created > 0) m_cvRead.notify_all();
    return created;
}

void DecodePipe::ack(quint64 key)
{
    std::lock_guard<std::mutex> lk(m_mutex);
    auto it = m_live.find(key);
    if (it != m_live.end() && it.value()->finished.load())
        m_live.erase(it);
}

int DecodePipe::unfinishedJobCount() const
{
    std::lock_guard<std::mutex> lk(m_mutex);
    int n = 0;
    for (auto it = m_live.cbegin(); it != m_live.cend(); ++it)
        if (!it.value()->finished.load()) ++n;
    return n;
}

}  // namespace

//   换一代（换来源 / 切模式）：管道里本代未完成的作业全部作废。
//   ★ 只有"真的用过流水线"才建它：纯浏览（不播放 / 不预取）的会话不必起线程。
static void retirePipe()
{
    if (DecodePipe::created())
        DecodePipe::instance().retireAll();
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
    evaluateScreen();
    reconcile();                 // 重拍：打开后照深度派活；关掉后丢多余的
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

// ══ 结果回主线程 ════════════════════════════════════════════════════════════
//   先比记号，再比"条目表里还要不要这一条"；任一条不符 ⇒ **直接丢**（白干，不算数）。
//   ★ 三种"没图"分开处理（2026-11-05）：**等密码 / 缺 / 占位图**（占位图已在工作线程画好，
//     到这里就是一张普通图）。
void ViewerModel::onLoaded(quint64 epoch, int item, const QImage &image, int passwordLevel,
                           bool passwordUsed, qint64 submittedAtMs, qint64 readMs, qint64 decodeMs,
                           bool placeholder)
{
    if (epoch != m_epoch) return;                        // 换来源 / 换代 ⇒ 丢
    //   先确认这条结果（管道据此把"已完成"的记录摘掉，避免重拍时重复建作业）。
    if (DecodePipe::created()) DecodePipe::instance().ack(quint64(item));
    //   预取自适应的输入（§15）：单张**有效耗时** = 取字节 + 解码，夹到 [5, 2000] ms 再取 EMA。
    {
        const double sample = qBound(5.0, double(readMs + decodeMs), 2000.0);
        m_decodeMs = m_decodeMs * 0.8 + sample * 0.2;
        m_decodeRing.push_back(int(sample));
        if (m_decodeRing.size() > 256) m_decodeRing.remove(0, m_decodeRing.size() - 256);
        m_decodePeakMs = *std::max_element(m_decodeRing.cbegin(), m_decodeRing.cend());
    }
    //   ★ 诊断（debug）：从**派活到就绪**多久、读 / 解各多久；窗口外的结果也打（看得出"白干"）。
    if (lcUi().isDebugEnabled() && m_seq && item >= 0 && item < m_seq->count()) {
        const qint64 total = (submittedAtMs > 0) ? nowMs() - submittedAtMs : 0;
        if (total >= 60)
            qCDebug(lcUi).noquote()
                << QStringLiteral("[ui] decode ready item=%1 %2ms (pinned=%3 inflight=%4 read=%5 decode=%6)")
                       .arg(item).arg(total)
                       .arg(screenItems(screenStart(m_pos)).contains(item) ? 1 : 0)
                       .arg(DecodePipe::instance().unfinishedJobCount())
                       .arg(readMs).arg(decodeMs);
    }
    //   窗口已经不要了 ⇒ 直接丢（不写表、不上屏；管道下一拍会把这条作业摘掉）。
    if (!m_window.contains(item)) {
        //   ★ 若是"补原图"的作业（屏幕上那一条已经翻走了）：作废并清掉"已试过"标记，
        //     下次它回到屏幕上、预取静默时还能再补（否则永远停在降采样图）。
        auto it = m_entries.find(item);
        if (it != m_entries.end()) it->upgradeTried = false;
        reconcile();
        return;
    }

    const auto old = m_entries.constFind(item);
    //   ★ 只允许"换成更清楚的"（2026-12-12，补原图）：
    //     · 升级前排队的旧作业（更粗）回来 ⇒ 丢掉；
    //     · 已经有真图时来了占位图 ⇒ 丢掉（别把能看的图换成占位）。
    if (old != m_entries.cend() && old->state == Entry::State::Ready && !old->image.isNull()
        && !old->placeholder && !image.isNull()) {
        const QSize src = itemSourceSize(item);
        if (placeholder) {
            scheduleDecodeWindow();                      // 让后面该补的继续补
            return;
        }
        if (!src.isEmpty()) {
            const qreal oldScale = qMax(qreal(old->image.width()) / qreal(src.width()),
                                        qreal(old->image.height()) / qreal(src.height()));
            const qreal newScale = qMax(qreal(image.width()) / qreal(src.width()),
                                        qreal(image.height()) / qreal(src.height()));
            if (oldScale >= newScale - 1e-6) {
                scheduleDecodeWindow();
                return;
            }
        }
    }
    const int  tries = (old != m_entries.cend()) ? old->tries : 0;
    const bool triedUpgrade = (old != m_entries.cend()) && old->upgradeTried;
    m_entries.remove(item);                              // 结果覆盖：先清掉可能存在的 Retry 记录
    if (!image.isNull()) {
        Entry e;
        e.state = Entry::State::Ready;
        e.image = image;
        e.placeholder = placeholder;
        //   ★ 这次结果仍比源图小（补原图没拿到原尺寸）⇒ 记下"已经试过"，不再重派
        //     （否则预取静默时每拍都会再派一次同一个整解）。
        const QSize src = itemSourceSize(item);
        const bool stillCoarse = !placeholder && !src.isEmpty()
                                 && (image.width() < src.width() || image.height() < src.height());
        e.upgradeTried = triedUpgrade && stillCoarse;
        m_entries.insert(item, e);
        ++m_statReady;                                   // 每秒体检：这一秒多解出一张
    } else if (passwordLevel >= 0) {
        //   ★ **要密码**：记结论（不能记成"缺" —— 那会被**永久跳过**），带上**层号**。
        //     但结果是在用户输入密码**之前**发起的 ⇒ 丢掉它，别误报、也别记成结论。
        const bool nowHasPw = m_seq && item >= 0 && item < m_seq->count()
                              && !m_seq->at(item).loc.passwords.value(passwordLevel).isEmpty();
        if (!passwordUsed && nowHasPw) {
            // 丢掉：拿到密码之后重派的新结果会再回来
        } else {
            markNeedsPassword(item, passwordLevel);
        }
    } else {
        //   走到这里只剩一种：**没有字节可读**（文件没了 / 容器打不开 / 成员不在）。
        //   ★ 冷盘第一次访问失败一次就永久判"缺"是错的 ⇒ 退避重试 3 次再判。
        constexpr int kMaxRetries = 3;
        if (tries < kMaxRetries) {
            const int backoffMs = 1000 << tries;         // 1s / 2s / 4s
            Entry e;
            e.state     = Entry::State::Retry;
            e.tries     = tries + 1;
            e.retryAtMs = nowMs() + backoffMs;
            m_entries.insert(item, e);
            qCWarning(lcUi).noquote()
                << QStringLiteral("[ui] read failed item=%1 (read=%2ms) -> retry %3/%4 in %5ms")
                       .arg(item).arg(readMs).arg(e.tries).arg(kMaxRetries).arg(backoffMs);
            //   ★ 退避到点必须有人叫醒：冷盘上黑屏又没人操作时不会自己发生 ⇒ 挂一只单发定时器。
            QTimer::singleShot(backoffMs, this, [this] { reconcile(); });
        } else {
            qCWarning(lcUi).noquote()
                << QStringLiteral("[ui] read failed item=%1 (read=%2ms) -> giving up after %3 tries, marked missing")
                       .arg(item).arg(readMs).arg(kMaxRetries);
            markMissing(item);
        }
    }
    //   ★ "它载入了再画一次"：图进了留存清单之后要**主动刷新一次**。
    if (m_webtoon) {
        invalidateSurfaces();
    } else {
        recalcTiles();
    }
    evaluateScreen();                                    // 这一条有结论了：重判当前屏（上屏 / 跳缺屏）
    reconcile();                                         // 接着按新的窗口派活
}

// ══ 来源 / 序列长进了 ═══════════════════════════════════════════════════════
//   换来源 ⇒ **换个记号就走**：条目表 + 两张结论表整张换掉、在飞计数归零，回到起始（位置 0）。
void ViewerModel::setSequence(const Sequence *seq)
{
    ++m_epoch;                       // 换来源记号：在飞的回来时记号不符 ⇒ 丢
    m_seq = seq;
    m_entries.clear();
    m_missing.clear();               // 结论的生命周期 = 一次查看（换来源一起清）
    m_needsPassword.clear();
    //   ── 条漫解码节点：换源 = 全换（contentId 不复用；在飞结果回来时找不到条目 ⇒ 丢）──
    retirePipe();                    // 旧源的读/解作业全部作废（在途结果按 poster + epoch 丢）
    m_wtEntries.clear();
    m_wtConclusions.clear();
    m_wtSeq.reset();
    m_wtContentIds.clear();
    m_wtLayoutValid = false;
    m_wtColWidth = 0;
    m_wtLastScrollPx = -1;
    m_wtStationary = false;
    if (m_wtSettle) m_wtSettle->stop();
    //   ★ 预览也换代（2026-11-06）：键里带代号 ⇒ 上一个来源的缩略图/结论一律不再命中。
    ++m_previewGen;
    m_previewFailed.clear();
    m_promptedItem = -1;
    m_skipped  = 0;
    m_osdDetail.clear();             // OSD 的 probe/EXIF 结论按条目缓存，换来源必须清
    m_osdFast = false;
    //   新来源 ⇒ 画面上还没有任何一屏：上屏数归零、回执不成立（屏由下面的 evaluateScreen 重新上）
    m_keyCount   = 0;
    m_shownItemA = -1;
    m_shownItemB = -1;
    m_shownFrame = m_frameNo;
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
}

//   序列长进了：条目总数可能变了 ⇒ 通知一次，再判一次（可能这一条现在有了 / 能往后走了）。
void ViewerModel::sequenceChanged()
{
    //   序列长进：布局（colWidth / itemHeight / offset）与 S 都要重建
    m_wtLayoutValid = false;
    m_wtColWidth = 0;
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
    if (m_playing && !m_webtoon) return foldOrRun(Want::Folder, (delta > 0) ? +1 : -1);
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

// ══ 幻灯片（规则见设计 13 §九·补·二）═══════════════════════════════════════
//
//   两种等待**必须分开**：
//     · **等闹钟**：本屏已就位，停留计时中 —— 能响应；
//     · **等缓存**：本屏还没上屏 —— 不能响应（进折叠器）。
//   节奏：**最小停留从"上屏时刻"起算**（`m_shownAtMs`），闹钟按剩余时间单发一次；
//     到点时若能力不够（下一屏没结论 / 还没有帧回执）⇒ 位置不动，等能力到位。
//   折叠器 = **一个槽**：等缓存期间的进度事件按类型覆盖成一条最终意图，上屏那一刻执行一次。

bool ViewerModel::waitingForCache() const
{
    if (!m_seq || m_seq->count() <= 0) return true;
    return !screenSettled();            // 本屏还没结论（既没备好、也不是缺 / 等密码）
}

void ViewerModel::cancelBeat()
{
    if (m_beat) m_beat->stop();
}

//   挂单发闹钟：**剩余 = 最小停留 − 这一屏已经停留的时间**。
//   ★ 锚点是"上屏时刻"（`m_shownAtMs`）：慢页不吃停留、快页不早退；改间隔时只补差额。
//   ★ `interval == 0`（无最小停留，纯设备速度）⇒ 不挂：0ms 定时器循环触发没有进度收益。
//   ★ 只在上屏那一刻 / 开播 / 改间隔三处调。刷新显示或每条解码结果调进来都会把停留后推
//     （`updateDisplay()` 会被"已上屏同屏"的补图反复调到）——所以挂载点必须唯一。
void ViewerModel::armBeat()
{
    if (!m_beat) return;
    if (!m_playing || m_intervalMs <= 0) { m_beat->stop(); return; }
    const qint64 remain = qint64(m_intervalMs) - (nowMs() - m_shownAtMs);
    m_beat->start(remain > 0 ? int(remain) : 0);
}

//   每秒体检（**只打日志**，不参与调度）：用户自己跑 5 秒对比预取 0 / 8 时看这一行。
//   `ready` = 这秒解出几张、`screens` = 这秒上几屏、`started` = 这秒派了几条、
//   `inflight` = 现在还在飞、`pending` = 本屏还差几张。空闲不打，避免刷屏。
void ViewerModel::onStatTick()
{
    //   ★ 内存体检（2026-12-11）：RSS/峰值/系统可用 + 解码图内存（条漫/页模式）。
    //     用户看到 6.4 GB 时无法分解；这条每秒一行（debug），GPU 侧另有一行 vram≈。
    {
        qint64 wtBytes = 0, pageBytes = 0;
        int wtN = 0, pageN = 0;
        for (auto it = m_wtEntries.cbegin(); it != m_wtEntries.cend(); ++it) {
            if (it->state != WtEntry::State::Ready || it->placeholder || it->image.isNull())
                continue;
            wtBytes += it->image.sizeInBytes();
            ++wtN;
        }
        for (auto it = m_entries.cbegin(); it != m_entries.cend(); ++it) {
            if (it->state != Entry::State::Ready || it->image.isNull())
                continue;
            pageBytes += it->image.sizeInBytes();
            ++pageN;
        }
        const qint64 rssMb   = memstats::processRssBytes() / (1024 * 1024);
        const qint64 hwmMb   = memstats::processPeakRssBytes() / (1024 * 1024);
        const qint64 availMb = memstats::systemAvailableBytes() / (1024 * 1024);
        const qint64 wtMb    = wtBytes / (1024 * 1024);
        const qint64 pageMb  = pageBytes / (1024 * 1024);
        //   ★ 只在**有变化**时打：播放停止后内存不再动，否则每秒一行纯噪音
        //     （用户 2026-12-12："播放停止这个还一直在刷新"）。阈值取"人眼关心的量级"：
        //     系统可用内存本来就会 ±几十 MB 抖动，8MB / 256MB 之下不值得记。
        if (qAbs(rssMb - m_memLogRss) >= 8 || hwmMb != m_memLogHwm
            || qAbs(availMb - m_memLogAvail) >= 256
            || wtMb != m_memLogWt || wtN != m_memLogWtN
            || pageMb != m_memLogPage || pageN != m_memLogPageN) {
            m_memLogRss = rssMb; m_memLogHwm = hwmMb; m_memLogAvail = availMb;
            m_memLogWt = wtMb; m_memLogWtN = wtN;
            m_memLogPage = pageMb; m_memLogPageN = pageN;
            qCDebug(lcUi).noquote()
                << QStringLiteral("[ui] mem: rss=%1MB hwm=%2MB avail=%3MB wt=%4MB/%5 page=%6MB/%7")
                       .arg(rssMb).arg(hwmMb).arg(availMb)
                       .arg(wtMb).arg(wtN).arg(pageMb).arg(pageN);
        }
    }

    const int ready = m_statReady, screens = m_statScreens, started = m_statStarted;
    const int frames = m_statFrames;
    m_statReady = m_statScreens = m_statStarted = m_statFrames = 0;

    int pending = 0;
    if (m_seq) {
        //   ★ 条漫没有"屏"：pending 要按**窗口里那几条**算（以前用页模式的 `screenItems`，
        //     条漫里那只是"当前 index 所在的那一对"，并发上限算错）
        const QVector<int> here = m_webtoon ? webtoonVisibleItems()
                                            : screenItems(screenStart(m_pos));
        for (int i : here) {
            if (!inLoopScope(i)) continue;
            if (isMissing(i)) continue;
            if (waitsPassword(i) && !passwordDeclined(i)) continue;
            if (entryReady(i)) continue;
            ++pending;
        }
    }
    //   ★ 停下就**每秒重拍一次**：速度归零 ⇒ 深度逐步缩回 1（每拍收 1/4），
    //     已经不要的结果在这一拍被释放 ⇒ 占用回落到最小。
    //     ★ 只在"明显多余"时才重拍是不够的：停下来的那一刻深度可能还在高位，
    //       之后没有任何事件会再触发重拍 ⇒ 占用会停在那个大值上（实测就是这个味道）。
    if (!m_playing) reconcile();

    const int inflight = inFlightCount();
    if (ready == 0 && screens == 0 && started == 0 && inflight == 0 && pending == 0) return;

    //   ★ `win` = 当前屏之后**已经解好**的条目数（= 真实窗口深度，被字节预算截过）。
    //     用户 2026-12-09 要看"到底备了几张"，光看 `Lmax`（需求值）会误解。
    int win = 0;
    for (auto it = m_entries.cbegin(); it != m_entries.cend(); ++it)
        if (it->state == Entry::State::Ready && it.key() > m_pos) ++win;

    qCInfo(lcUi).noquote()
        << QStringLiteral("[ui] viewer: 1s ready=%1 screens=%2 fps=%3 started=%4 inflight=%5 "
                          "win=%6 pending=%7 Lmax=%8 rate=%9/s D=%10ms peak=%11ms")
               .arg(ready).arg(screens).arg(frames).arg(started).arg(inflight).arg(win)
               .arg(pending).arg(m_depth).arg(demandRateItemsPerS(), 0, 'f', 2)
               .arg(m_decodeMs, 0, 'f', 1).arg(m_decodePeakMs);
}

//   闹钟到点 = **最小停留满足**。这里不做判断，交给唯一的推进者。
//   ★ 闹钟只负责"准时投递这个时刻"：帧回调属于显示层节奏（vsync / 合成器 / 渲染循环），
//     拿它采样截止时刻会让停留时间依赖渲染节奏。
void ViewerModel::onBeat()
{
    if (!m_playing) return;
    advanceSlideshow();
}

//   ★★ **显示时钟**：每呈现一帧调一次（QML 的 `FrameAnimation`）。
//   帧号在这里 +1（唯一写点），推进交给 `advanceSlideshow()`（唯一推进者，与闹钟共用）。
void ViewerModel::framePresented()
{
    if (!m_playing) return;
    ++m_statFrames;                     // 每秒体检：区分"渲染没给帧"和"被帧门挡了"
    //   条漫：自动滚动 = 每帧推进 `速度 × dt`（匀速；速度由"一屏用多久"换算）
    if (m_webtoon) {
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
    ++m_frameNo;                        // 唯一帧号写点："已呈现过一帧"由它比较得出
    advanceSlideshow();
}

//   幻灯片推进一屏：**唯一**位置推进者（帧回调与闹钟共用）。四条里任一成立就不动：
//   ① 画面还没到目标屏 ⇒ 先让它上屏（就绪就画；整屏缺就跳屏）——本拍不动位置；
//   ② 这一屏本帧才交给画布 ⇒ 还没被画过（`interval == 0` 的节拍就是这一条：每帧最多一屏）；
//   ③ 最小停留未满足（锚点是**上屏时刻**：慢页不吃停留、快页不早退）。
//   ★ **不检查下一屏有没有结论**：页模式是阻塞式 —— 位置可以先走、画面等图。
//     "不跳图"由两条保证：只有**已上屏且呈现过一帧**的屏才会被离开；画面永远只画有结论的屏。
//     加一道"下一屏必须有结论"会把手翻/幻灯片变成"先备好再走"，与阻塞语义相反。
void ViewerModel::advanceSlideshow()
{
    if (!m_playing || m_webtoon) return;
    const int cur = screenStart(m_pos);
    if (m_cursor != cur || m_keyCount == 0) { evaluateScreen(); return; }
    if (m_shownFrame >= m_frameNo) return;
    if (m_intervalMs > 0 && nowMs() - m_shownAtMs < qint64(m_intervalMs)) return;
    const int next = nextScreen(cur, +1);
    if (next < 0) { stopPlaying(tr("End reached · slideshow stopped")); return; }
    requestScreen(next, +1);
}

//   上屏那一刻（**唯一调用点 = `evaluateScreen()` 里 `updateDisplay()` 返回"换了一屏"时**）：
//   执行折叠器里那条最终意图（如果有）。闹钟由调用点按新屏挂好，这里不再挂。
void ViewerModel::onScreenUp()
{
    if (!m_playing) return;
    if (m_want == Want::None) return;   // 没有折叠的意图：闹钟已由调用点按新屏挂好
    const Want w = m_want;
    const int arg = m_wantArg;
    m_want = Want::None;
    m_wantArg = 0;
    runWanted(w, arg, /*folded=*/true);
}

//   进度事件的统一入口（只在播放态调用）。
void ViewerModel::foldOrRun(Want w, int arg)
{
    if (waitingForCache()) {            // 等缓存 ⇒ 折叠器（一个槽，后到覆盖先到）
        m_want = w;
        m_wantArg = arg;
        return;
    }
    //   等闹钟 ⇒ 立刻执行。换屏时由 `evaluateScreen()` 按新屏重挂闹钟；
    //   没换屏（例如到头）⇒ 当前这一屏的停留计时不受影响（它量的是"这一屏显示了多久"）。
    runWanted(w, arg, /*folded=*/false);
}

void ViewerModel::runWanted(Want w, int arg, bool folded)
{
    if (!m_seq || m_seq->count() <= 0) return;
    switch (w) {
    case Want::Step: {
        const int next = nextScreen(screenStart(m_pos), arg);
        if (next < 0) {                 // 到头：折起来的那一次给个瞬时提示
            if (folded) emit notice(tr("End of list"));
            return;
        }
        return requestScreen(next, arg);
    }
    case Want::Jump:
        return requestScreen(qBound(0, arg, m_seq->count() - 1), 0);
    case Want::Folder: {
        const int node = adjacentFolderNode(arg);
        if (node < 0) return;
        const int target = m_seq->subtreeFirst(node);
        if (target < 0) return;
        return requestScreen(target, 0);
    }
    case Want::None:
        return;
    }
}

//   换屏 + 记下**请求时刻**（计时起点 = 这次"成为当前屏"的动作被请求的时刻）。
void ViewerModel::requestScreen(int target, int stepDir)
{
    act(target, stepDir);               // 就位 ⇒ `evaluateScreen()`（上屏那一刻挂闹钟）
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
    m_want = Want::None;
    m_wantArg = 0;
    notifyPlayingChanged();
    if (!noticeText.isEmpty()) emit notice(noticeText);
}

void ViewerModel::setPlaying(bool on)
{
    if (!on) {
        //   ★ 任何一次 `setPlaying(false)` 都**先清闹钟**（不管当时是不是在播放）
        //     —— 不依赖"闹钟只在播放态存在"这条不变量。
        cancelBeat();
        if (m_playing) stopPlaying(QString());
        return;
    }
    if (m_playing) return;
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
        m_want = Want::None;
        m_wantArg = 0;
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
    m_want = Want::None;
    m_wantArg = 0;
    //   屏幕上这一屏算"已经呈现过一帧"，停留从开播这一刻起算。
    //   若目标屏还没上屏（刚换过来 / 刚开播），上屏那一刻会重设时刻并重挂闹钟。
    if (m_cursor == screenStart(m_pos) && m_keyCount > 0) {
        m_shownAtMs  = nowMs();
        m_shownFrame = m_frameNo;
        armBeat();
    }
    notifyPlayingChanged();
}

void ViewerModel::togglePlaying()
{
    setPlaying(!m_playing);
}

//   改间隔：**立即生效** —— 取消旧闹钟，按当时请求时刻用新间隔重算。
void ViewerModel::setIntervalMs(int ms)
{
    const int want = qMax(app::kMinSlideshowIntervalMs, ms);
    if (m_intervalMs == want) return;
    m_intervalMs = want;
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
            //   精确源起点（带小数）：渲染侧据此算采样原点，不再从取整后的 src 反推
            //   ★ 整幅 = 这一页按 sc 缩放后的框；off = 整幅(0,0) 在画布里的位置（= pan − 切片左上）
            const QSize full(qMax(1, int(std::ceil(geom.width() * sc))),
                             qMax(1, int(std::ceil(geom.height() * sc))));
            const QPoint off(qRound(m_tile[i].panDevX) - dst.x(), qRound(m_tile[i].panDevY) - dst.y());
            //   ★ 传**源尺寸**：纹理可能是降采样图，渲染侧按 纹理/源 换算（2026-12-12）。
            m_slots[slot]->setTile(i, img, geom, src, dst, sc, full, off);
            ++slot;
        }
        for (; slot < m_slots.size(); ++slot) m_slots[slot]->clear();
    }
    emit surfacesChanged();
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
    m_scaleAlgorithm = k;
    emit scaleAlgorithmChanged();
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
    if (item != oldItem) m_wtDir = (item > oldItem) ? +1 : -1;
    m_pos = item;
    const qreal k = webtoonItemScale(item);              // 不依赖设备的单位 / 源像素
    m_wtOffsetPx = (k > 0) ? (want - qreal(m_wtItemOffset.at(item))) / k : 0.0;

    noteWebtoonScroll(qAbs(want - oldScroll) * G);       // 预取自适应：按设备像素记位移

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
quint64 ViewerModel::wtContentIdOf(int index) const
{
    webtoonEnsureLayout();
    if (index < 0 || index >= m_wtContentIds.size()) return 0;
    return m_wtContentIds.at(index);
}

//   与文档行区间 [docA, docB) 相交的条目下标（按 docTop 升序）。
//   ★ 只给解码节点算基线用；渲染节点自己从 sequence 现算（设计 23 §2.2 的"同一个 need"）。
QVector<int> ViewerModel::wtItemsIn(qint64 docA, qint64 docB) const
{
    QVector<int> out;
    if (!m_webtoon || !m_seq || m_viewportPx.isEmpty() || docB <= docA) return out;
    webtoonEnsureLayout();
    const int n = qMin(m_seq->count(), m_wtItemOffset.size());
    if (n <= 0) return out;
    if (!(webtoonGlobalScale() > 0)) return out;
    int lo = 0, hi = n - 1, first = 0;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        if (webtoonItemPxTop(mid) <= docA) { first = mid; lo = mid + 1; }
        else hi = mid - 1;
    }
    for (int i = first; i < n; ++i) {
        const qint64 top = webtoonItemPxTop(i);
        if (top >= docB) break;
        const qint64 bottom = webtoonItemPxBottom(i);
        if (bottom <= docA || bottom <= top) continue;
        out << i;
    }
    return out;
}

//   业务状态快照（设计 23 §1）：几何事实 + 源序列 + 像素表。
//   ★ 没有代际号：`sequence` 的 shared_ptr 只在布局重建时换新；`colW` 是设备像素整数。
app::WtSnapshot ViewerModel::webtoonSnapshot() const
{
    app::WtSnapshot s;
    if (!m_webtoon || !m_seq || m_viewportPx.isEmpty()) return s;
    webtoonEnsureLayout();
    s.scrollPx = webtoonScrollPxValue();
    s.viewport = m_viewportPx;
    s.colW = webtoonColWPx();
    s.sequence = m_wtSeq;
    s.pixels.reserve(m_wtEntries.size());
    for (auto it = m_wtEntries.cbegin(); it != m_wtEntries.cend(); ++it) {
        if (it->state != WtEntry::State::Ready) continue;
        app::WtPixel p;
        p.placeholder = it->placeholder;
        p.image = it->image;
        s.pixels.insert(it.key(), p);
    }
    return s;
}

// ══ 条漫解码节点（设计 23 §2.4）════════════════════════════════════════════
//   每次业务快照变化（拖拽/滚轮/键/自动滚动帧时间片/解码完成）跑一次。
//   · 基线 = 渲染的 need（当前屏 ±0.5），解码自己不另定窗口；
//   · 先覆盖基线；基线覆盖完 + 自己空闲 ⇒ 向滚动方向多解，直到并发上限；
//   · 作废只看这一条自己的处境：contentId 不在 S 里 / 与基线无交集（在飞除外）。
void ViewerModel::webtoonReconcile()
{
    if (!m_webtoon || !m_seq || m_viewportPx.isEmpty()) {
        m_wtEntries.clear();
        m_wtConclusions.clear();
        return;
    }
    webtoonEnsureLayout();
    const int n = qMin(m_seq->count(), m_wtItemOffset.size());
    if (n <= 0) {
        m_wtEntries.clear();
        m_wtConclusions.clear();
        return;
    }

    const qint64 scroll = webtoonScrollPxValue();
    const gpuscale::DocRange need = gpuscale::webtoonNeed(scroll, m_viewportPx.height());
    //   这一拍滚动**真的推进了**吗 —— 多解的唯一触发（设计 23 §2.2，2026-12-11）。
    //   相等 = 原地不动（解码完成 / 静止补拍）⇒ 不多解。
    const bool scrollChanged = (m_wtLastScrollPx >= 0 && scroll != m_wtLastScrollPx);
    //   方向 = 前后两份快照的 scrollPx 差（相等时沿用上一次的方向）
    if (m_wtLastScrollPx >= 0) {
        if (scroll > m_wtLastScrollPx) m_wtDir = +1;
        else if (scroll < m_wtLastScrollPx) m_wtDir = -1;
    }
    m_wtLastScrollPx = scroll;
    if (scrollChanged) {
        m_wtStationary = false;            // 又动了 ⇒ 之前那次"静止"作废
        m_wtSettle->start(kWtSettleMs);    // 停稳后补一拍：放 ahead（设计 23 §2.2）
    }

    //   ① 逐条整理（设计 23 §2.4，A 口径）：
    //      · contentId 不在 S 里 ⇒ 擦除；
    //      · **滚动反方向**（已滚过去）且非在飞 ⇒ 只留最近的 kRetainedBehind 条
    //        **已解好的**（回滚用），其余擦除（结论保留）；
    //      · 基线内 ⇒ 保留；滚动方向（前方）⇒ 保留（多解的提前量），**静止时放掉**。
    {
        //   先量出反方向的 Ready 条目，按离基线的距离排，留最近 N 条
        QVector<QPair<qint64, quint64>> behind;   // (距离, contentId)
        for (auto it = m_wtEntries.cbegin(); it != m_wtEntries.cend(); ++it) {
            const WtEntry &e = it.value();
            const bool inS = e.index >= 0 && e.index < n
                             && m_wtContentIds.at(e.index) == it.key();
            if (!inS || e.state != WtEntry::State::Ready)
                continue;
            const qint64 top = webtoonItemPxTop(e.index);
            const qint64 bottom = webtoonItemPxBottom(e.index);
            if (bottom > need.a && top < need.b)
                continue;                                  // 基线内
            const bool isBehind = (m_wtDir >= 0) ? (bottom <= need.a) : (top >= need.b);
            if (!isBehind)
                continue;                                  // 前方：保留
            const qint64 dist = (m_wtDir >= 0) ? (need.a - bottom) : (top - need.b);
            behind << qMakePair(dist, it.key());
        }
        std::sort(behind.begin(), behind.end(),
                  [](const QPair<qint64, quint64> &a, const QPair<qint64, quint64> &b) {
                      return a.first < b.first;
                  });
        QSet<quint64> keepBehind;
        for (int k = 0; k < qMin(kRetainedBehind, behind.size()); ++k)
            keepBehind.insert(behind.at(k).second);

        for (auto it = m_wtEntries.begin(); it != m_wtEntries.end(); ) {
            const WtEntry &e = it.value();
            const bool inS = e.index >= 0 && e.index < n
                             && m_wtContentIds.at(e.index) == it.key();
            if (!inS) { it = m_wtEntries.erase(it); continue; }
            if (e.state == WtEntry::State::Retry) { ++it; continue; }   // 等重试的别擦
            const qint64 top = webtoonItemPxTop(e.index);
            const qint64 bottom = webtoonItemPxBottom(e.index);
            if (bottom > need.a && top < need.b) { ++it; continue; }   // 基线内
            const bool isBehind = (m_wtDir >= 0) ? (bottom <= need.a) : (top >= need.b);
            //   静止：前方的提前量放掉（Ready/Wait 立即；InFlight 回填后由下一拍擦）。
            //   滚动中前方照常保留 —— 那是多解的提前量。
            if (m_wtStationary && !isBehind) {
                it = m_wtEntries.erase(it);
                continue;
            }
            if (isBehind && !keepBehind.contains(it.key()))
                it = m_wtEntries.erase(it);
            else
                ++it;
        }
    }
    for (auto it = m_wtConclusions.begin(); it != m_wtConclusions.end(); ) {
        const WtConclusion &c = it.value();
        const bool inS = c.index >= 0 && c.index < n && m_wtContentIds.at(c.index) == it.key();
        if (!inS) it = m_wtConclusions.erase(it);
        else ++it;
    }

    const QVector<int> base = wtItemsIn(need.a, need.b);
    //   ★ 派发上限 = **流水线容量（读 1 + 解 N）+ 多解提前量**，不再是写死的 6：
    //     容量是级数（物理量），提前量是策略数（多解几屏）。
    const int cap = DecodePipe::created()
                        ? DecodePipe::instance().pipelineDepth() + kWtLookahead
                        : kWtLookahead;

    //   造一条条漫作业（**只构造**：位置 + 结果回调；要不要入队由窗口决定）。
    const auto makeWtJob = [this](quint64 id, int index, int priority) {
        const Sequence::Item meta = m_seq->at(index);
        const std::shared_ptr<Poster> poster = m_poster;
        const bool passwordUsed = std::any_of(meta.loc.passwords.cbegin(),
                                              meta.loc.passwords.cend(),
                                              [](const QString &pw) { return !pw.isEmpty(); });
        DecodeRequest job;
        job.key           = id;
        job.priority      = priority;
        job.loc           = meta.loc;
        job.target        = decodeTargetForItem(index);
        job.submittedAtMs = nowMs();
        job.done = [poster, id, index, passwordUsed](const imageread::Loaded &r, qint64) {
            QMetaObject::invokeMethod(postSink(), [poster, id, index, r, passwordUsed] {
                if (!poster->valid || !poster->target) return;
                poster->target->onWtLoaded(id, index, r.image, r.hasBytes, r.passwordLevel,
                                           passwordUsed, r.readMs, r.decodeMs);
            }, Qt::QueuedConnection);
        };
        return job;
    };

    QVector<DecodeRequest> jobs;
    QSet<quint64> wanted;
    jobs.reserve(cap);
    //   把一个条目加进本拍窗口（已有结论 / 已有结果 / 退避未到 / 已知缺 ⇒ 不进）。
    const auto wantJob = [&](int index, int priority) {
        const quint64 id = m_wtContentIds.at(index);
        if (wanted.contains(id)) return;
        if (m_wtConclusions.contains(id)) return;          // 有结论：不用再解
        auto e = m_wtEntries.find(id);
        if (e != m_wtEntries.end()) {
            if (e->state == WtEntry::State::Ready) return;
            if (nowMs() < e->retryAtMs) return;            // 退避还没到点
            m_wtEntries.remove(id);                        // 到点：重新派
        }
        if (m_seq->at(index).missing) {                    // 元数据已标缺失：只写结论
            WtConclusion c;
            c.kind = WtConclusion::Kind::Missing;
            c.index = index;
            m_wtConclusions.insert(id, c);
            return;
        }
        wanted.insert(id);
        jobs << makeWtJob(id, index, priority);
    };

    //   ② 覆盖基线：视口内先做（priority 0..k，按视口顺序）
    for (int i : base) {
        if (jobs.size() >= cap) break;
        wantJob(i, int(jobs.size()));
    }

    //   ③ 多解：向滚动方向再解几屏（只在该方向、且滚动推进过时做）
    //   ★ 只有在滚动推进后才做：解码完成触发的 reconcile 若也往前解，静止时会一路解到字节预算。
    if (scrollChanged && jobs.size() < cap) {
        int cursor = (m_wtDir >= 0) ? ((base.isEmpty() ? -1 : base.last()) + 1)
                                    : ((base.isEmpty() ? n : base.first()) - 1);
        //   多解也受**字节预算**约束（与页模式同一个 `prefetch::budgetBytes()`：
        //   物理内存/8，夹在 [128 MiB, 1 GiB]；至少放 1 条）。基线覆盖不受它约束。
        qint64 aheadBytes = 0;
        int    aheadTaken = 0;
        for (int guard = 0; jobs.size() < cap && guard < cap * 4; ++guard, cursor += m_wtDir) {
            if (cursor < 0 || cursor >= n) break;
            const quint64 id = m_wtContentIds.at(cursor);
            if (m_wtConclusions.contains(id)) continue;
            if (m_wtEntries.contains(id)) break;           // 前方已经有结果 ⇒ 到前沿
            const qint64 b = itemBytes(cursor);
            if (!prefetch::withinBudget(aheadBytes, b, aheadTaken)) break;
            const int before = int(jobs.size());
            wantJob(cursor, int(jobs.size()));
            if (int(jobs.size()) > before) {
                ++aheadTaken;
                aheadBytes += b;
            }
        }
    }

    //   ④ 派活：把本拍窗口**整份**交给管道（去重 / 取消 / 改顺序都在管道里一次完成）。
    m_statStarted += DecodePipe::instance().setWantedJobs(jobs);
    logWtDecode(need.a, need.b, base.size(), inFlightCount());
}

//   诊断（debug）：解码节点的状态变了才打一行（每帧 reconcile 不刷屏）。
void ViewerModel::logWtDecode(qint64 needA, qint64 needB, int baseItems, int inFlight)
{
    if (!lcUi().isDebugEnabled())
        return;
    int ahead = 0, behind = 0, ready = 0;
    qint64 aheadBytes = 0;
    for (auto it = m_wtEntries.cbegin(); it != m_wtEntries.cend(); ++it) {
        const WtEntry &e = it.value();
        const qint64 top = webtoonItemPxTop(e.index);
        const qint64 bottom = webtoonItemPxBottom(e.index);
        if (bottom > needA && top < needB) { /* 基线内 */ }
        else if ((m_wtDir >= 0) ? (bottom <= needA) : (top >= needB)) ++behind;
        else { ++ahead; aheadBytes += itemBytes(e.index); }
        if (e.state == WtEntry::State::Ready) ++ready;
    }
    const QString sig = QStringLiteral("%1|%2|%3|%4|%5|%6|%7|%8")
                            .arg(baseItems).arg(m_wtEntries.size()).arg(ready).arg(inFlight)
                            .arg(ahead).arg(behind).arg(aheadBytes).arg(m_wtConclusions.size());
    if (sig == m_wtDecodeSig)
        return;
    m_wtDecodeSig = sig;
    qCDebug(lcUi).noquote()
        << QStringLiteral("[ui] wt decode: baseline=%1 items, entries=%2 (%3 ready), "
                          "inflight=%4, ahead=%5 (%6 MB), behind=%7, conclusions=%8, "
                          "cap=%9, budget=%10 MB")
               .arg(baseItems).arg(m_wtEntries.size()).arg(ready).arg(inFlight)
               .arg(ahead).arg(aheadBytes / (1024 * 1024)).arg(behind)
               .arg(m_wtConclusions.size()).arg(cputopology::decodeThreads())
               .arg(prefetch::budgetBytes() / (1024 * 1024));
}

//   完成回填（主线程）：管道只投递**本世代、且仍在窗口里**的作业；
//   这里再校验一次"内容身份"（同一个 index 的 contentId 必须还是它）⇒ 换代/换源后的结果直接丢。
void ViewerModel::onWtLoaded(quint64 contentId, int index, const QImage &image, bool hasBytes,
                             int passwordLevel, bool passwordUsed,
                             qint64 readMs, qint64 decodeMs)
{
    if (!m_seq || index < 0 || index >= m_seq->count()) return;
    if (m_wtContentIds.value(index) != contentId) return;
    if (DecodePipe::created()) DecodePipe::instance().ack(contentId);   // 先确认（见 ack 的说明）
    //   诊断（debug）：读 / 解分开计时 —— 单读线程 + N 解码是不是真的把读慢分出来了
    if (lcUi().isDebugEnabled() && readMs + decodeMs >= 60)
        qCDebug(lcUi).noquote()
            << QStringLiteral("[ui] wt decode item=%1 read=%2ms decode=%3ms")
                   .arg(index).arg(readMs).arg(decodeMs);

    if (!image.isNull()) {
        WtEntry e;
        e.state = WtEntry::State::Ready;
        e.image = image;
        e.index = index;
        m_wtEntries.insert(contentId, e);
        ++m_statReady;
    } else if (passwordLevel >= 0) {
        //   结果是在输密码之前派出的：现在已有密码 ⇒ 丢掉这个结果，等新结果
        const bool nowHasPw = !m_seq->at(index).loc.passwords.value(passwordLevel).isEmpty();
        if (!passwordUsed && nowHasPw) {
            // 丢掉
        } else {
            m_wtEntries.remove(contentId);
            WtConclusion c;
            c.kind = WtConclusion::Kind::NeedPassword;
            c.level = passwordLevel;
            c.index = index;
            m_wtConclusions.insert(contentId, c);
        }
    } else if (hasBytes) {
        WtEntry e;
        e.state = WtEntry::State::Ready;
        e.placeholder = true;          // 有字节但解不出图 ⇒ 着色器画占位
        e.index = index;
        m_wtEntries.insert(contentId, e);
        ++m_statReady;
    } else {
        //   没有字节可读：退避重试 3 次再判缺（与页模式同一条规则）
        constexpr int kMaxRetries = 3;
        const int tries = m_wtEntries.value(contentId).tries;
        if (tries < kMaxRetries) {
            const int backoffMs = 1000 << tries;
            WtEntry e;
            e.state     = WtEntry::State::Retry;
            e.tries     = tries + 1;
            e.retryAtMs = nowMs() + backoffMs;
            e.index     = index;
            m_wtEntries.insert(contentId, e);
            QTimer::singleShot(backoffMs, this, [this] { webtoonReconcile(); });
        } else {
            m_wtEntries.remove(contentId);
            WtConclusion c;
            c.kind = WtConclusion::Kind::Missing;
            c.index = index;
            m_wtConclusions.insert(contentId, c);
        }
    }
    invalidateSurfaces();       // 业务状态变了 ⇒ 快照变 ⇒ 出一帧
    webtoonReconcile();         // 接着按新状态派活 / 多解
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
    m_webtoon = on;
    //   ★ 换代：另一模式的作业（排队 / 在途）一律作废 —— 它们的结果按 poster + epoch 丢。
    ++m_epoch;
    retirePipe();
    //   换模式：布局要按当前序列重算（页模式期间序列可能变过）；条漫的像素表保留
    //   （同一来源、同一 contentId；布局重建不会让它们错位）。
    m_wtLayoutValid = false;
    m_wtColWidth = 0;
    m_wtLastScrollPx = -1;
    m_wtStationary = false;
    if (m_wtSettle) m_wtSettle->stop();
    if (on) {
        m_wtOffsetPx = 0;                      // 页模式没有"条目内位置" ⇒ 从条目顶部开始
        for (WebtoonSlot *sl : m_slots) sl->clear();   // 先清（页模式的清单不许残留）
        //   页模式的解码图在条漫里没人看 ⇒ 当场放掉（设计 23 §3.4，2026-12-11：
        //   切条漫不清会把几百 MB 的 8K 条目一直背着；回页模式重新解）。
        m_entries.clear();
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
    }
    emit webtoonChanged();
    emit webtoonScrollYChanged();
    if (on) webtoonReconcile();
    else    reconcile();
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
    if (item != m_pos) m_wtDir = (item > m_pos) ? +1 : -1;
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
//   档位表里 `dir` 方向的**下一个**倍率（0 = 已经到头，不动）。
//   ★ 到头就是**到头**：旧实现在 cur < 25%（fit 到比最小档还小）按"缩小"会跳回 25%
//     —— 缩小反而变大；cur > 500% 按"放大"会跳到 500% —— 放大反而变小。
qreal ViewerModel::nextZoomStep(qreal cur, int dir)
{
    static const qreal steps[] = {0.25, 0.33, 0.50, 0.67, 0.75, 0.80, 0.90, 1.00,
                                  1.10, 1.25, 1.50, 1.75, 2.00, 2.50, 3.00, 4.00, 5.00};
    const int n = int(sizeof(steps) / sizeof(steps[0]));
    if (dir > 0) {
        for (int i = 0; i < n; ++i)
            if (steps[i] > cur * 1.001) return steps[i];
    } else {
        for (int i = n - 1; i >= 0; --i)
            if (steps[i] < cur * 0.999) return steps[i];
    }
    return 0;
}

void ViewerModel::zoomStep(int dir)
{
    //   条漫：`zoom` 是列宽倍率 ⇒ 连续步进（用户 2026-12-08："档位太少"），只改列宽、不动 pan。
    //   列始终居中 ⇒ 条漫的缩放天然以**窗口中心线**为锚点（没有指针锚点这回事）。
    if (m_webtoon) {
        webtoonZoomBy(dir > 0 ? 1.1 : (1.0 / 1.1));
        return;
    }
    const qreal t = nextZoomStep(m_zoom, dir);
    if (t > 0) zoomToRatio(t);
}

//   页模式滚轮缩放：**以指针为锚点**（设计 01 §591）—— 缩放前后，锚点下面的内容不动。
//   ★ 条漫没有指针锚点（缩放 = 列宽倍率，列居中）⇒ 直接走 `zoomStep`。
void ViewerModel::zoomStepAt(int dir, qreal anchorX, qreal anchorY)
{
    if (m_webtoon) {
        zoomStep(dir);
        return;
    }
    const qreal t = nextZoomStep(m_zoom, dir);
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
//   翻页多这一条判断：**本屏还有位置没结论（既没备好、也不是坏）** ⇒ 这次按键作废——
//   丢弃（不换屏、不算一次操作），不在之后补上屏。**坏算"有结论"** ⇒ 那时放行。
//   ★ 这一条**当场算**，不看 `loading`：`loading` 只管界面浮层（等图片缓存时是假），
//     拿它来挡按键会让等待期间全放行 ⇒ 一路跳着上屏（跳过一整串）。
void ViewerModel::stepPage(int delta)
{
    if (!m_seq || m_seq->count() <= 0) { evaluateScreen(); return; }
    //   条漫：没有"翻页"，同一个动作 = **滚一屏**（上/下键、PgUp/PgDn、底栏 ⏮⏭ 全部沿用）
    if (m_webtoon) {
        const qreal dpr = (m_dpr > 0) ? m_dpr : 1.0;
        const qreal vh = m_viewportPx.isEmpty() ? 0 : m_viewportPx.height() / dpr;
        setWebtoonScrollY(webtoonScrollY() + (delta > 0 ? vh : -vh));
        return;
    }
    const int dir = (delta > 0) ? +1 : -1;

    //   ★ 幻灯片：走"等闹钟 ⇒ 立刻执行 / 等缓存 ⇒ 进折叠器"（设计 13 §九·补·二 21–24）。
    if (m_playing) return foldOrRun(Want::Step, dir);

    //   ── 不播放：维持现状（本屏还没结论 ⇒ 这次按键丢掉）──
    if (!screenSettled()) { evaluateScreen(); return; }   // 还没结论 ⇒ 这次按键丢掉

    const int start = screenStart(m_pos);
    const int next = nextScreen(start, dir);      // 到头 ⇒ -1（位置不动）
    if (next < 0) { evaluateScreen(); return; }
    act(next, dir);
}

void ViewerModel::setStartPosition(int imageIndex)
{
    m_startIndex = qMax(0, imageIndex);
}

void ViewerModel::jump(int imageIndex)
{
    if (!m_seq) { evaluateScreen(); return; }
    if (m_webtoon) { webtoonSeek(imageIndex); return; }     // 条漫：滚到那一条的顶部
    const int n = m_seq->count();
    if (n <= 0) { evaluateScreen(); return; }
    if (m_playing) return foldOrRun(Want::Jump, qBound(0, imageIndex, n - 1));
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
    //     上屏那一刻按新屏重挂闹钟。
    if (m_playing) cancelBeat();
    m_keyCount   = 0;
    m_shownItemA = -1;
    m_shownItemB = -1;
    m_shownFrame = m_frameNo;
    evaluateScreen();
    reconcile();
}

//   `stepDir` = 这次是"换一屏"（±1）；0 = 跳转 / 换版面。
void ViewerModel::act(int target, int stepDir)
{
    if (target != m_pos) {
        //   ★ 方向只看这一次动作：换屏取那一次的方向；跳转 / 换版面（`stepDir == 0`）回前向。
        if (stepDir != 0) {               // ★ 跳转 / 换版面（0）**不改方向**（用户 2026-12-11）
            m_dir = (stepDir > 0) ? +1 : -1;
        } else {
            //   ★★ 用户 **jump / 换文件夹** = 位置瞬移 ⇒ 队列**一刀清零、重来**。
            //     这不是"取消某次读/解"，而是整盘重来：排队中的直接丢（还没开始读），
            //     在途的置 stale（系统调用停不下，但结果不再回主线程）。
            //     稳定推进（±1，含幻灯片）**永不取消** —— 两条规则，没有中间态。
            retirePipe();
        }
        m_pos = target;
        //   ★ 预取自适应的速度样本（§15）：只有"换屏"算；跳转 / 换版面清掉样本
        //     （否则从第 500 条跳回第 1 条会被当成一次极快的翻页）。
        if (stepDir != 0) noteScreenAdvance(screenItems(screenStart(target)).size());
        else              m_advanceMs = 0;
    }
    evaluateScreen();
    reconcile();
}

// ══ 后台线：预取（`reconcile`）══════════════════════════════════════════════

// ══ 预取深度：翻页速度 × 单张耗时（**唯一规则**，见 prefetchdepth.h / 设计 §15）═════
//   两个输入都是**实测**，不是设置项（用户 2026-12-09 定：预取只留一个开关）：
//     · 翻页速度：手翻 = 两次换屏的间隔 EMA；幻灯片 = 本屏张数 / 间隔（0 ms ⇒ 60 fps 的需求）；
//       条漫 = 滚动速度 / 条目高。
//     · 单张耗时：工作线程量的"取字节 + 解码" EMA（`onLoaded` 里更新）。
//   上界 = `min(核数, 内存预算 / 单张字节)`（`prefetch::depthFor`）。
//   ★ 不再有 `kBurstIntervalMs` / `kPrefetchWindow` 这类"按工况分档"的特例：
//     0 ms 幻灯片的需求速度自己会顶到核数（灌满管子），慢翻自己落到 1（最需要那张不排队）。

//   当前"消费速度"（张/秒）。双幅一屏按 2 张算 —— 深度按**图**计、不按屏计。
double ViewerModel::demandRateItemsPerS() const
{
    if (!m_seq) return 0.0;
    //   ① 幻灯片（页模式）**不单独算**：换屏同样走 `act() → noteScreenAdvance()`
    //      ⇒ 实测 EMA 已经覆盖它。这里刻意不读 `m_intervalMs`：间隔是"最小停留"，
    //      不是"需求速度"；用它推深度会得出 62.5/s 这种不对应任何物理量的数字。
    //   ② 条漫自动滚动：速度是设定值（逻辑 px/s）⇒ 换成条/s
    //   ★ 视口还没到（条目高算不出来）⇒ 不给速度：否则会拿"1 px"当条高，
    //     速度被放大成几百条/s、深度直接顶到内存上界。
    if (m_webtoon && m_playing) {
        const qreal dpr = (m_dpr > 0) ? m_dpr : 1.0;
        const qreal h = qreal(webtoonBoxH(m_pos)) / dpr;      // 逻辑像素（速度也是逻辑像素/秒）
        if (h <= 0.5) return 0.0;
        return double(m_wtSpeedPx) / h;
    }
    //   ③ 手动：实测 EMA；闲下来（> 1.5 s 没动）就当 0 ⇒ 深度回到下限 1
    if (m_advanceMs > 0 && nowMs() - m_advanceMs > kIdleResetMs) return 0.0;
    return m_rateItemsPerS;
}

int ViewerModel::prefetchDepth() const
{
    if (!m_prefetchOn || !m_seq || m_seq->count() <= 0) return 0;   // 关掉 ⇒ 只备本屏
    return prefetch::depthFor(cputopology::decodeThreads(), demandRateItemsPerS(),
                              qMax(double(m_decodePeakMs), m_decodeMs));
}

//   单条解码后字节数（RGBA8）。★ 尺寸未知时按固定值估：宁可少派，也不要放洪水。
//   ★ 仍按**整图**估，不按降采样后的尺寸估（2026-12-12）：target 只是请求，
//     PNG / WebP 这类没有原生缩比能力的格式会退回整解 ⇒ 按降采样估会把预算算小、
//     窗口排进多张整解图（真解出来是估值的几十倍）。**预算宁可保守**：少备几张，
//     也不要让"预取窗口"变成内存洪水（P1 交接文档 §5 的同一条口径）。
qint64 ViewerModel::itemBytes(int item) const
{
    if (!m_seq || item < 0 || item >= m_seq->count()) return prefetch::kUnknownItemBytes;
    const QSize sz = m_seq->at(item).size;               // 显示尺寸（已按 EXIF 旋转）
    if (!sz.isValid()) return prefetch::kUnknownItemBytes;
    return qint64(sz.width()) * qint64(sz.height()) * 4;
}

//   这一条**现在会显示多大**（设备像素 / 源像素）；0 = 视口还没量出来。
//     页模式：未锁定 ⇒ 按当前 fit 预测（`updateDisplay` 换页就是这么算的）；
//             锁定 ⇒ 换页沿用这个 zoom（`applyFit` 不跑），所以直接用 `m_zoom`；
//     条漫：列宽 / 源宽（滚动不改列宽 ⇒ 一次解码够用）。
//   ★ 双幅按**单页**预测（实际各占半幅）⇒ target 偏大一档；`hugeimage` 的
//     "单张 ≤ 预算 1/4"上界会把它收住，不值得为此复制一份画布几何。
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
    if (m_zoomLocked && m_zoom > 0) return m_zoom;              // 锁定：换页沿用
    //   ★ 已经在屏幕上：用**实际**显示倍率（源像素/设备像素；双幅含对高）。
    if (item == m_shownItemA && !m_imageA.isNull())
        return m_zoom * pageHeightAlign(0);
    if (item == m_shownItemB && !m_imageB.isNull())
        return m_zoom * pageHeightAlign(1);
    //   还没上屏：预测"这一屏按 fit 会显示多大"（双幅的高度对齐也算进去）。
    const QVector<int> screen = screenItems(screenStart(m_pos));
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

//   ★ 载入降采样的**策略**（单一入口）：设置关且不是超大图 ⇒ 空（整解）；
//     否则交给 `hugeimage.h`（档位 / 容差 / 内存上界都在那边）。
//     普通图允许整解（`allowFull`），超大图永远不允许（"解不动"的兜底，与设置无关）。
QSize ViewerModel::decodeTargetForSize(const QSize &src, qreal displayScale) const
{
    if (!src.isValid() || src.isEmpty()) return {};
    const qint64 budget = prefetch::budgetBytes();
    const bool huge = hugeimage::needsDownscale(src, budget);
    if (!huge && !m_downsampleOnLoad) return {};       // 设置关：普通图整解
    return hugeimage::targetFor(src, displayScale, budget, /*allowFull=*/!huge);
}

//   ★ 这一条**该解到多大**（显示坐标系；空 = 整解）。判据全在 `hugeimage.h`；
//     这里只负责量显示倍率 + 记一行"为什么降、降到多少"（验收用；target 为空不刷屏）。
//     · 视口还没量出来（启动早期）⇒ scale = 0：普通图不猜（整解）；
//       超大图取最小档 1/8 —— 宁可先模糊，也不要在窗口还没显示时先整解 2 GB；
//     · 解码期间用户再放大**不会立即重解**；预取静默后会给当前屏补原图
//       （用户 2026-12-12："只要预取静默就可以开始解原图，不用等缩放"）。
QSize ViewerModel::decodeTargetForItem(int item) const
{
    if (!m_seq || item < 0 || item >= m_seq->count()) return {};
    const QSize src = m_seq->at(item).size;              // 显示尺寸（已按 EXIF 旋转）
    if (!src.isValid() || src.isEmpty()) return {};
    const QSize target = decodeTargetForSize(src, decodeDisplayScale(item));
    if (!target.isEmpty() && lcUi().isDebugEnabled()) {
        qCDebug(lcUi).noquote()
            << QStringLiteral("[ui] decode target item=%1 %2x%3 -> %4x%5 (budget %6 MB)")
                   .arg(item).arg(src.width()).arg(src.height())
                   .arg(target.width()).arg(target.height())
                   .arg(prefetch::budgetBytes() / (1024 * 1024));
    }
    return target;
}

//   换屏采样（页模式手翻 / 幻灯片都走这里；跳转与换版面**不算**速度样本）。
//   EMA 0.7/0.3：一次很快的连按不该立刻把深度顶到核数，但持续快翻要跟得上。
void ViewerModel::noteScreenAdvance(int items)
{
    const qint64 now = nowMs();
    if (m_advanceMs > 0) {
        const qint64 dt = now - m_advanceMs;
        if (dt > 0 && dt < 5000) {                       // > 5 s = 早就闲着，不是样本
            //   ★ 物理上限：一屏至少要**一帧** ⇒ 瞬时速率不可能超过刷新率（60Hz ⇒ 62.5/s）。
            //     不夹的话，跨文件夹/跳转那一下 dt=1–2ms 会给出几百/s 的样本，
            //     把 EMA 推高、深度跟着炸（实测出现过 L=288），而那是假的速度。
            const double inst = qMin(double(qMax(1, items)) * 1000.0 / double(dt), 100.0);
            m_rateItemsPerS = (m_rateItemsPerS > 0.0)
                                  ? m_rateItemsPerS * 0.7 + inst * 0.3
                                  : inst;
        }
    }
    m_advanceMs = now;
}

//   条漫滚动采样：把 |Δy| 累到 200 ms 的窗口里再换算成"条/秒"（单帧位移太小，
//   逐帧算会被浮点噪声放大）。同时刷新 `m_advanceMs` ⇒ 停下 1.5 s 后速度归零。
void ViewerModel::noteWebtoonScroll(qreal dyPx)
{
    const qint64 now = nowMs();
    m_advanceMs = now;
    m_wtRateDy += qAbs(dyPx);
    if (m_wtRateMs <= 0) { m_wtRateMs = now; return; }
    const qint64 dt = now - m_wtRateMs;
    if (dt < 200) return;                                // 窗口太短：先攒着
    const qreal dpr = (m_dpr > 0) ? m_dpr : 1.0;
    const qreal h = qreal(webtoonBoxH(m_pos)) / dpr;               // 逻辑像素
    if (h <= 0.5) { m_wtRateDy = 0.0; m_wtRateMs = now; return; }   // 视口未到：没有条高可比
    const double inst = (double(m_wtRateDy) / h) * 1000.0 / double(dt);
    m_rateItemsPerS = (m_rateItemsPerS > 0.0) ? m_rateItemsPerS * 0.6 + inst * 0.4 : inst;
    m_wtRateDy = 0.0;
    m_wtRateMs = now;
}

//   每拍重算一次"现在该有哪些条目"，然后派缺失的、丢不要的。**幂等**，没有历史包袱。
//
//     desired（派）= 本屏（pinned：必取，**不占** L）++ 行进方向 `L` 张
//     keep   （留）= desired ++ 反方向**已经解好的** ≤ 2 张（不派活）
//
//   顺序 = 派活顺序（pinned 最前 ⇒ 并发满时永远先派本屏）。
//   ★ 只认"图"，不认"屏"：双幅的 `L` **不**×2，额度按张数算。
//   ★ **不做"预取 2 + 钉住 2"这类配额**（用户 2026-11-05 明确否掉）：并发上限只是资源上限，
//     靠"每完成一条就重拍"保证 pinned 永远排最前。
void ViewerModel::reconcile()
{
    //   条漫走独立解码节点（设计 23 §2）；页模式的预取/条目表原样保留。
    if (m_webtoon) { webtoonReconcile(); return; }
    if (!m_seq) { m_entries.clear(); m_depth = 0; return; }
    const int n = m_seq->count();
    if (n <= 0) { m_entries.clear(); m_depth = 0; return; }

    //   ★ 深度每拍算，但**提交要克制**：涨立即生效；缩只每 250ms 收 1/4（逐步缩减）。
    //     缩的时候**不取消**任何已提交的作业 —— 它们会自然走完，只是不再新建。
    const int depth = prefetchDepth();
    const bool idle = (demandRateItemsPerS() <= 0.0);   // 停下（>1.5s 没换屏）
    const qint64 now = nowMs();
    const int prevDepth = m_depth;
    if (depth > m_depth) {
        m_depth     = depth;                 // 涨：立即生效（翻得快就多备）
        m_depthAtMs = now;
    } else if (depth < m_depth && (idle || now - m_depthAtMs >= 250)) {
        //   缩：**逐步**收（每拍至多 1/4），不做任何取消；
        //   已经停下来了就没有"卡不卡"的问题 ⇒ 直接回落到最小值，占用立刻还回去。
        m_depth     = idle ? depth : qMax(depth, m_depth - qMax(1, m_depth / 4));
        m_depthAtMs = now;
    }
    const bool depthChanged = (m_depth != prevDepth);
    if (depthChanged) {
        //   验收用（`--log-level debug`）：一行看全"速度 → 深度"的换算
        qCDebug(lcUi).noquote()
            << QStringLiteral("[ui] prefetch: rate=%1/s D=%2ms cores=%3 Lmax=%4 budget=%5MB")
                   .arg(demandRateItemsPerS(), 0, 'f', 2)
                   .arg(m_decodeMs, 0, 'f', 1)
                   .arg(cputopology::decodeThreads())
                   .arg(m_depth)
                   .arg(prefetch::budgetBytes() / (1024 * 1024));
    }

    const int start = screenStart(m_pos);
    const QVector<int> members = screenItems(start);

    QVector<int> order;                 // desired 的顺序（= 派活顺序）
    QSet<int>    want;                  // 保留集合（= 判"还要不要"）
    bool learned = false;               // 本次有没有新写出"缺"

    const auto take = [&](int i) -> bool {
        if (i < 0 || i >= n) return false;
        if (!inLoopScope(i)) return false;               // 区间外：本次不显示，也不白解码
        if (want.contains(i)) return false;
        if (m_missing.contains(i)) return false;         // 已知缺 ⇒ 永不重派
        if (m_needsPassword.contains(i)) return false;   // 等密码 ⇒ 不重派（拿到密码会清）
        const Sequence::Item &it = m_seq->at(i);
        if (it.missing) {                                // 元数据已标缺失 ⇒ 只写结论，不派解码
            m_missing.insert(i);
            learned = true;
            return false;
        }
        want.insert(i);
        order << i;
        return true;
    };

    //   ① 本屏那 1~2 条：**必取**（不占 L —— 这就是 pinned 的独立槽位）
    for (int i : members) take(i);

    //   ② 行进方向 `L` 张（全部给方向；`L` 已按翻页速度算好）
    //   ★★ **累计字节预算**（2026-12-09 修窗口洪水）：按**要派的这几条**实际大小累加，
    //     不再用"当前屏平均"——一张小图不该把窗口放大成 20 张 180 MB。
    //     至少留 1 张：单张再大也要能往前解。
    qint64 aheadBytes = 0;
    int    aheadTaken = 0;
    //   ③ 反方向：**只保留、不派活**（用户 2026-12-09：「除了初始状态，反方向不需要预取，
    //      我们只需要保留已经经过的一两张即可」）。翻回去时它们就是 ahead，会照常解。
    //   ★ 2026-12-11：保留的**已解好**条目计入窗口字节预算（先扣），否则"2 张 8K"会
    //     把预算吃穿、前进方向还能照常放一大批。`m_dir == 0`（未知）⇒ 没有反方向。
    {
        int cur = start;
        int kept = 0;
        for (int guard = 0; kept < kRetainedBehind && guard < 16; ++guard) {
            const int prev = (m_dir != 0) ? nextScreen(cur, -m_dir) : -1;
            if (prev < 0) break;
            for (int i : screenItems(prev)) {
                if (kept >= kRetainedBehind) break;
                if (i < 0 || i >= n || !inLoopScope(i)) continue;
                if (m_missing.contains(i) || m_needsPassword.contains(i)) continue;
                if (m_seq->at(i).missing) continue;
                if (want.contains(i)) continue;
                want.insert(i);             // 只进 want：已解好的留着，没解的不派
                ++kept;
            }
            cur = prev;
        }
        for (int i : want) {
            auto it = m_entries.find(i);
            if (it != m_entries.end() && it->state == Entry::State::Ready && !it->image.isNull())
                aheadBytes += itemBytes(i);
        }
    }
    const auto walk = [&](int dir, int budget) {
        int cur = start;
        for (int guard = 0; budget > 0 && guard < 256; ++guard) {
            const int next = nextScreen(cur, dir);
            if (next < 0) return;
            const QVector<int> its = screenItems(next);
            if (its.isEmpty()) return;
            for (int i : its) {
                if (budget <= 0) return;
                const qint64 b = itemBytes(i);
                if (!prefetch::withinBudget(aheadBytes, b, aheadTaken)) return;
                if (take(i)) {              // 只数**真的要取**的图（缺 / 区间外不占额度）
                    --budget;
                    ++aheadTaken;
                    aheadBytes += b;
                }
            }
            cur = next;
        }
    };
    //   ★ 深度**跟着速度走**（用户 2026-12-09）：`m_depth` = ceil(rate × 最慢一张 × 余量)+2，
    //     停下（rate→0）就回到 1，会随 `onStatTick` 把窗口收缩掉。
    //     跨卷那张的 120–370 ms 已经体现在"最慢一张"里，所以不再需要"播放就拉满"。
    //   ★ 方向未知（刚打开 / 换来源 / 还没翻过页）⇒ 前瞻按**前向**：序列本身有正向阅读序。
    //     反方向保留仍然只在已知方向时做（`m_dir == 0` ⇒ 没有"已经经过的"）。
    walk(m_dir != 0 ? m_dir : +1, m_depth);



    //   ④ 丢：已经不要的**结果**（反方向的 ≤2 张在 `want` 里，属延迟卸载）。
    //      ★ 排队里的作业由管道按同一份窗口取消（`setWantedJobs()`），这里只管结果表。
    for (auto it = m_entries.begin(); it != m_entries.end(); ) {
        if (!want.contains(it.key()) && it->state == Entry::State::Ready)
            it = m_entries.erase(it);
        else
            ++it;
    }

    //   ⑤ 派活：把**窗口整份**交给管道 —— 顺序即优先级（0 最急）。
    //      · 去重 / 取消 / 改优先级都在管道里一次完成（幂等：同一局面重复调用不产生新作业）；
    //      · 已有结果、已知缺、等密码、退避未到的都不进清单；`Retry` 到点后自然重新进；
    //      · 在途的作业本来就在管道里，重复交进来只会更新它的优先级。
    //   造一条页模式作业（**只构造**：位置 + 结果回调；要不要入队由管道按窗口决定）。
    const auto makePageJob = [this](int item, int priority, bool fullRes) {
        DecodeRequest job;
        if (!m_seq || item < 0 || item >= m_seq->count()) return job;
        const Sequence::Item meta = m_seq->at(item);
        const quint64 epoch = m_epoch;                   // 记号在这一刻定下（主线程读）
        const std::shared_ptr<Poster> poster = m_poster;
        //   这次解码**手里有没有密码**（嵌套时密码可能只在某一层，不能只看第 0 项）
        const bool passwordUsed = std::any_of(meta.loc.passwords.cbegin(),
                                              meta.loc.passwords.cend(),
                                              [](const QString &pw) { return !pw.isEmpty(); });
        job.key           = quint64(item);
        job.priority      = priority;
        job.loc           = meta.loc;
        //   `fullRes` = 预取静默后补原图（用户 2026-12-12）：target 为空 = 整解。
        job.target        = fullRes ? QSize() : decodeTargetForItem(item);
        job.submittedAtMs = nowMs();
        //   解码线程只做"解 + 投递"：占位图（有字节但解不出）在这里画好；不碰 `ViewerModel`。
        job.done = [poster, epoch, item, meta, passwordUsed](const imageread::Loaded &r,
                                                             qint64 submittedAtMs) {
            QImage image = r.image;
            const int passwordLevel = r.passwordLevel;
            bool placeholder = false;
            if (image.isNull() && passwordLevel < 0 && r.hasBytes) {
                image = placeholder::forScreen(meta.size);
                placeholder = true;
            }
            QMetaObject::invokeMethod(postSink(), [poster, epoch, item, image, passwordLevel,
                                                   passwordUsed, submittedAtMs, placeholder,
                                                   readMs = r.readMs, decodeMs = r.decodeMs] {
                if (!poster->valid || !poster->target) return;
                poster->target->onLoaded(epoch, item, image, passwordLevel, passwordUsed,
                                         submittedAtMs, readMs, decodeMs, placeholder);
            }, Qt::QueuedConnection);
        };
        return job;
    };

    m_window = order;
    QVector<DecodeRequest> jobs;
    jobs.reserve(order.size());
    for (int idx = 0; idx < order.size(); ++idx) {
        const int item = order.at(idx);
        if (m_missing.contains(item) || m_needsPassword.contains(item)) continue;
        auto we = m_entries.find(item);
        if (we != m_entries.end()) {
            if (we->state == Entry::State::Ready) continue;
            if (nowMs() < we->retryAtMs) continue;       // 退避还没到点
            m_entries.erase(we);                         // 到点：重新派
        }
        jobs << makePageJob(item, members.contains(item) ? 0 : 10 + idx, /*fullRes=*/false);
    }

    //   ★★ 预取静默 ⇒ 给**当前屏**补原图（用户 2026-12-12：
    //     "只要预取静默就可以开始解原图，不用等缩放"；"仅针对当前屏幕上的图"）。
    //     条件：窗口里没有要派的活 + 管道没有未完成的作业 + 屏幕上那 1~2 条已经就绪
    //     但纹理还是降采样图。只补当前屏（预取/反方向的图不动），超大图不整解（P2 的 tiles）。
    if (jobs.isEmpty() && DecodePipe::created()
        && DecodePipe::instance().unfinishedJobCount() == 0) {
        for (int i = 0; i < 2; ++i) {
            if (i == 1 && m_keyCount <= 1) break;
            const int item = (i == 0) ? m_shownItemA : m_shownItemB;
            if (item < 0) continue;
            auto it = m_entries.find(item);
            if (it == m_entries.end() || it->state != Entry::State::Ready) continue;
            if (it->image.isNull() || it->placeholder || it->upgradeTried) continue;
            const QSize src = itemSourceSize(item);
            if (src.isEmpty()) continue;
            const QSize tex = it->image.size();
            if (tex.width() >= src.width() && tex.height() >= src.height())
                continue;                                  // 已经是原图
            if (hugeimage::needsDownscale(src, prefetch::budgetBytes()))
                continue;                                  // 超大图：不整解
            it->upgradeTried = true;
            qCDebug(lcUi).noquote()
                << QStringLiteral("[ui] upgrade current item=%1 %2x%3 -> %4x%5 (prefetch idle)")
                       .arg(item).arg(tex.width()).arg(tex.height())
                       .arg(src.width()).arg(src.height());
            jobs << makePageJob(item, 1000 + i, /*fullRes=*/true);
        }
    }
    m_statStarted += DecodePipe::instance().setWantedJobs(jobs);

    if (learned) evaluateScreen();       // 新写出"缺" ⇒ 前端可能能跳屏了
}

// ══ 条目表的小工具（后台线写、前端只读）════════════════════════════════════
bool ViewerModel::entryReady(int item) const
{
    const auto it = m_entries.constFind(item);
    return it != m_entries.constEnd() && it->state == Entry::State::Ready;
}

//   这一条备好时的那张图（缺 / 等密码 / 在飞 / 区间外 ⇒ 空图）。
//   "还没解出来"的占位：**一张 8×8 纯色，全应用复用**（不每帧画像素、不每帧传纹理）
QImage ViewerModel::imageOf(int item) const
{
    if (item < 0) return QImage();
    if (m_webtoon) {
        //   条漫的像素在解码节点（按 contentId）；占位不是像素，CPU 对照路径留空。
        const auto it = m_wtEntries.constFind(wtContentIdOf(item));
        if (it == m_wtEntries.constEnd() || it->state != WtEntry::State::Ready)
            return QImage();
        return it->image;
    }
    if (!inLoopScope(item)) return QImage();    // ★ 区间外 ⇒ **留空**（不是缺，只是本次不显示）
    const auto it = m_entries.constFind(item);
    if (it == m_entries.constEnd() || it->state != Entry::State::Ready) return QImage();
    return it->image;
}

//   在飞（派生）：管道里本代已提交、还没有结果的作业数；`uimodel` 退出排空也用它。
int ViewerModel::inFlightCount() const
{
    return DecodePipe::created() ? DecodePipe::instance().unfinishedJobCount() : 0;
}

//   "缺"：**不占额度、不重试**（写进小表就不再派活；这一条本次查看的命就到这儿）。
void ViewerModel::markMissing(int item)
{
    m_needsPassword.remove(item);
    m_missing.insert(item);
}

void ViewerModel::markNeedsPassword(int item, int level)
{
    m_missing.remove(item);
    m_needsPassword.insert(item, level);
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
//   ★ 加密压缩包（设计 22 §5.3）：用户提交密码后，清掉"等密码"的结论再判一次（重新派解码）。
//     **只有"提交密码"会调 `retryNeedingPassword()`** —— 不是自动重试。
void ViewerModel::retryNeedingPassword()
{
    //   ★ 同一个容器往往**不止一条**因为它失败（预取/本屏几条都在等同一个包）⇒
    //     拿到密码要**全部清掉**重新取，否则只重取"触发弹框的那一条"，
    //     本屏另一条仍然停在等密码 ⇒ 画面空白，翻页才出来（用户 2026-11-03 实测）。
    //     别的容器里的条目也会被重取一次：密码不对就再次失败、再次追问（符合"继续弹框即可"）。
    m_needsPassword.clear();
    m_promptedItem = -1;                  // 拿到密码了 ⇒ 以后（密码错时）可以再问
    evaluateScreen();
    reconcile();
}

//   用户**取消**了密码输入：`Sequence::declinePassword(key)` 之后那一格从"等密码"变成"缺"
//   （`passwordDeclined()` 判的），前端得重判一次才能跳屏 / 挂节拍。
//   ★ 不重取、不清别的结论：取消 ≠ 密码错，没有"再试一次"的意思。
void ViewerModel::passwordStateChanged()
{
    evaluateScreen();
    reconcile();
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
            if (waitsPassword(i) && !passwordDeclined(i)) { ++needsPw; continue; }  // 不是"没结论"，是等用户
            if (cellOf(i) == Cell::Pending) ++pending;
            else if (cellOf(i) == Cell::Ready) ++ready;
        }
        //   ★★ 等密码 ⇒ **先问、不挂节拍、也不渲染**（2026-11-05 用户定：见下面 pending 那段）。
        if (needsPw > 0) {
            maybeAskPassword(items);
            return;
        }
        if (pending > 0) {                // ★ 还有位置没结论 ⇒ 不渲染、不宣布、不挂节拍
            //   ★★ **双幅必须两幅都到稳定态才渲染一次**（2026-11-05 用户定）：
            //     以前"先出已就绪的一格"会在一屏里**刷两次**（一格到、两格到各一次），
            //     渲染压力翻倍；而且**两次提交挤在同一帧里，后一次（＝右半）会被刷新率吃掉**
            //     ⇒ 视觉上就是"左边在动、右边不动"。
            //   ⇒ 未稳定时**什么都不动**：画面上还是上一屏，页码也不跳（老口径一并回来了）。
            return;
        }
        if (ready > 0) {                  // 全屏稳定且有图 ⇒ **一次**上屏
            if (updateDisplay(start, items)) {   // 只有"换了一屏"才做这两件事
                ++m_statScreens;                 // 每秒体检：这一秒上新屏的屏数
                armBeat();                       // 新屏的停留从这里起算
                onScreenUp();                    // 折叠的用户意图（上屏那一刻执行一次）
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
    if (waitsPassword(item) && !passwordDeclined(item)) return Cell::Pending;
    if (waitsPassword(item)) return Cell::Missing;     // 用户取消过 ⇒ 当缺（跳屏）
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

//   本屏真需要密码才问：挑本屏第一条"等密码"，同一个条目只问一次。
//   ★ 为什么不在解码失败时直接弹：预取会让**别的卷/别的包**的条目也在飞，
//     那边缺密码就把框弹出来 ⇒ 打开一份多卷漫画会连着弹好几个（用户 2026-11-03 实测）。
//   ★★ 判据是"**本屏还有没解决的等密码格**"，**不是**"本屏一条图都没有"
//      （2026-11-05 用户纠正）：双幅里另一半有图、这一半等密码也要问，
//      否则那半页会永远空着却没人通知你。
void ViewerModel::maybeAskPassword(const QVector<int> &items)
{
    for (int i : items) {
        if (!waitsPassword(i)) continue;
        if (passwordDeclined(i)) continue;     // 用户已经取消过 ⇒ 不再问
        if (m_promptedItem == i) return;       // 这一条已经问过（不重复问）
        m_promptedItem = i;
        emit passwordRequired(i, m_needsPassword.value(i, 0));
        return;
    }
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
        if (waitsPassword(i) && !passwordDeclined(i)) return true;
    return false;
}

//   这一条的容器**本次会话已经被用户取消过密码** ⇒ 当"缺"处理。
//   ★ 不这么做的话：用户取消后这一屏永远"等密码" ⇒ 幻灯片停在这一页不动（假死）。
bool ViewerModel::passwordDeclined(int item) const
{
    if (!m_seq || item < 0 || item >= m_seq->count()) return false;
    if (!waitsPassword(item)) return false;
    const Sequence::Item &it = m_seq->at(item);
    const int level = qMax(0, m_needsPassword.value(item, 0));
    const QString key = Sequence::containerKey(it.loc.diskPath, it.loc.members.mid(0, level));
    return m_seq->isPasswordDeclined(key);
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
        //   画面上那一屏换了：记下**上屏时刻**与**帧号**（唯一写点）。
        //   "每屏至少呈现过一帧"由 `m_shownFrame < m_frameNo` 比较得出，不需要回执字段。
        m_shownAtMs  = nowMs();
        m_shownFrame = m_frameNo;
        if (!m_zoomLocked) applyFit();
        placePanForNewScreen();
        recalcTiles();
    } else if (imageChanged) {
        //   ★ 同一屏里**换了纹理**（补原图 / 密码重试后晚到的图）也要重填槽位：
        //     槽位里的 `image` 是留存状态，不刷新的话渲染侧还拿着旧纹理
        //     （2026-12-12 补原图实测：模型是原图、GPU srcpool 还停在降采样图）。
        recalcTiles();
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
    //   ★ 快翻（`m_rateItemsPerS > kOsdFastFlipRate`）时**降级**：只显示已知行，不派活 ——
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
    const bool fast = m_advanceMs > 0 && nowMs() - m_advanceMs < 1000
                      && m_rateItemsPerS > kOsdFastFlipRate;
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
