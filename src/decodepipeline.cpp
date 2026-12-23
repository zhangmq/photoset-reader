#include "decodepipeline.h"

#include "cputopology.h"
#include "logging.h"
#include "prefetchdepth.h"

#include <QDebug>
#include <QFileInfo>
#include <QHash>
#include <QMetaObject>
#include <QSet>
#include <QTimer>
#include <QVector>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fetch {

namespace {

//   预取窗口的内部小上限（先保守，实测再调；不是对上层暴露的档位）。
constexpr int kMaxPrefetchAhead = 4;
constexpr qint64 kContainerOverheadBytes = 4LL * 1024 * 1024;
constexpr qint64 kUnknownOutputBytes = 48LL * 1024 * 1024;
constexpr double kDemandIdleResetMs = 1500.0;
constexpr int kMaxDemandRatePerS = 100;
constexpr int kJumpItemThreshold = 8;

//   worker 预算反馈控制（2026-12-17）：每 250ms 看一次实测吞吐/延迟/预取队列；
//   只在“所有已允许 worker 都忙、还有预取排队、延迟需求也顶到当前并发”时
//   试探性加 1 个，观察 1.5s 吞吐增益后保留或退回；队列空/无需求持续一段时间
//   再慢慢回收。硬上限仍由性能核数与预取窗口给出，不按机器型号写死。
constexpr int kWorkerBudgetTickMs = 250;
constexpr qint64 kIdleReclaimAfterMs = 3000;
constexpr qint64 kIdleDeepReclaimAfterMs = 8000;
constexpr qint64 kBudgetRecheckDeltaBytes = 4LL * 1024 * 1024;
constexpr qint64 kWorkerBudgetWindowMs = 1500;
constexpr qint64 kWorkerBudgetWarmupMs = kWorkerBudgetWindowMs;
constexpr qint64 kWorkerBudgetProbeMs = kWorkerBudgetWindowMs;
constexpr qint64 kWorkerBudgetShrinkMs = 1800;
constexpr double kWorkerBudgetGainFrac = 0.05;
constexpr double kWorkerBudgetGainAbs = 0.05;      // 张/秒；很小也要求有点绝对增益
constexpr double kWorkerBudgetCeilingRateFactor = 1.5;

struct Work {
    enum class State { Unread, Reading, ReadReady, Decoding, Done };

    quint64 id = 0;
    quint64 seq = 0;
    quint64 epoch = 0;
    quint64 gen = 0;                 // 上层请求代次（预取 = 0）
    int index = -1;
    QSize target;
    bool prefetch = true;
    int priority = 1000;
    imageread::Location loc;
    std::atomic<bool> stale{false};

    //   以下字段由 Core 的锁保护。
    State state = State::Unread;
    imageread::Raw raw;
    qint64 readMs = 0;
};

struct Completion {
    quint64 id = 0;
    quint64 epoch = 0;
    int index = -1;
    QSize target;
    quint64 gen = 0;
    bool prefetch = true;
    imageread::Location loc;
    imageread::Loaded loaded;
};

struct PrefetchSpec {
    int index = -1;
    QSize target;
    imageread::Location loc;
    int priority = 1000;
};

struct PoolStats {
    int workers = 0;
    int maxWorkers = 1;
    int busyWorkers = 0;
    int activeJobs = 0;
    int prefetchQueued = 0;
    int prefetchDecoding = 0;
};

bool sameLocation(const imageread::Location &a, const imageread::Location &b)
{
    return a.diskPath == b.diskPath && a.members == b.members && a.page == b.page
           && a.passwords == b.passwords
           && a.innerArchiveMaxMb == b.innerArchiveMaxMb;
}

class Core : public std::enable_shared_from_this<Core>
{
public:
    Core(std::function<void(Completion)> deliver, int maxWorkers)
        : m_deliver(std::move(deliver)), m_maxWorkers(qMax(1, maxWorkers)),
          m_extraPrefetchWorkers(qMax(1, maxWorkers) > 1 ? 1 : 0)
    {
        qCDebug(lcDecode).noquote()
            << QStringLiteral("pool: max=%1 initialExtraPrefetch=%2")
                   .arg(m_maxWorkers).arg(m_extraPrefetchWorkers);
    }

    void start()
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (m_started) return;
        m_started = true;
        auto self = shared_from_this();
        std::thread([self] { self->readLoop(); }).detach();
        std::thread([self] { self->gateLoop(); }).detach();
        spawnWorkerLocked();
    }

    //   允许预取额外占若干个 worker（产品默认由 Impl 的反馈控制器调；不进设置/QML）。
    void setExtraPrefetchWorkers(int count)
    {
        const int n = qMax(0, count);
        std::lock_guard<std::mutex> lk(m_mutex);
        if (m_extraPrefetchWorkers == n) return;
        m_extraPrefetchWorkers = n;
        if (n > 0) m_launchToken = true;
        m_cvGate.notify_all();
    }

    PoolStats poolStats() const
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        PoolStats s;
        s.workers = int(m_workers.size());
        s.maxWorkers = m_maxWorkers;
        s.busyWorkers = busyWorkerCountLocked();
        s.activeJobs = activeJobCountLocked();
        for (const auto &it : m_live) {
            const auto &job = it.second;
            if (!job || !job->prefetch || job->state == Work::State::Done) continue;
            if (job->state == Work::State::Decoding) ++s.prefetchDecoding;
            else ++s.prefetchQueued;
        }
        return s;
    }

    //   换来源 / 全量重置：作废所有在飞任务，但线程保留给新序列。
    void cancelAll()
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        for (auto &it : m_live) it.second->stale.store(true);
        m_unread.clear();
        m_ready.clear();
        m_launchToken = false;
        m_prefetchHold = false;
        //   只还在队列里的（Unread / ReadReady）现在就能移除；Reading / Decoding
        //   由对应线程跑完时自己清理。
        for (auto it = m_live.begin(); it != m_live.end(); ) {
            const Work::State st = it->second->state;
            if (st == Work::State::Unread || st == Work::State::ReadReady)
                it = m_live.erase(it);
            else
                ++it;
        }
        m_cvRead.notify_all();
        m_cvGate.notify_all();
    }

    //   析构：不 join（读盘 / 解码可能正在系统调用里）；线程持有 Core 的 shared_ptr，
    //   跑完手头这一个任务后自己退出。
    void shutdown()
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_stop = true;
        for (auto &it : m_live) it.second->stale.store(true);
        m_unread.clear();
        m_ready.clear();
        m_live.clear();
        m_launchToken = false;
        m_cvRead.notify_all();
        m_cvGate.notify_all();
        for (auto &w : m_workers) w->cv.notify_all();
    }

    quint64 enqueueActive(quint64 epoch, int index, const QSize &target,
                          const imageread::Location &loc, quint64 gen)
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (m_stop) return 0;
        auto w = std::make_shared<Work>();
        w->id = ++m_nextWorkId;
        w->seq = ++m_nextSeq;
        w->epoch = epoch;
        w->gen = gen;
        w->index = index;
        w->target = target;
        w->prefetch = false;
        w->priority = 0;
        w->loc = loc;
        m_live.emplace(w->id, w);
        m_unread.push_back(w);
        m_cvRead.notify_one();
        return w->id;
    }

    //   预取作业在飞时被上层正式请求：直接提升为活跃作业（不重复读 / 解）。
    quint64 promotePrefetch(int index, const QSize &target, quint64 gen,
                            const imageread::Location &loc)
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        for (auto &it : m_live) {
            Work *w = it.second.get();
            if (!w->prefetch || w->stale.load() || w->state == Work::State::Done)
                continue;
            if (w->index != index || w->target != target || !sameLocation(w->loc, loc))
                continue;
            w->prefetch = false;
            w->gen = gen;
            w->priority = 0;
            m_cvRead.notify_all();
            if (w->state == Work::State::ReadReady) {
                m_launchToken = true;
                m_cvGate.notify_one();
            }
            return w->id;
        }
        return 0;
    }

    void planPrefetch(quint64 epoch, const QVector<PrefetchSpec> &specs)
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (m_stop) return;

        std::vector<bool> used(size_t(specs.size()), false);
        for (auto it = m_live.begin(); it != m_live.end(); ) {
            auto &w = it->second;
            if (!w->prefetch || w->state == Work::State::Done) {
                ++it;
                continue;
            }
            bool matched = false;
            if (!w->stale.load()) {
                for (int i = 0; i < specs.size(); ++i) {
                    if (used[size_t(i)]) continue;
                    const PrefetchSpec &s = specs.at(i);
                    if (s.index == w->index && s.target == w->target
                        && sameLocation(s.loc, w->loc)) {
                        used[size_t(i)] = true;
                        w->priority = s.priority;
                        w->epoch = epoch;
                        matched = true;
                        break;
                    }
                }
            }
            if (!matched) {
                if (w->state == Work::State::Unread || w->state == Work::State::ReadReady) {
                    w->stale.store(true);
                    it = m_live.erase(it);
                    continue;
                }
                //   已经在读 / 解的预取不抢占：让它跑完（结果只进内部缓存，不出状态事件）。
                //   只有尚未开始（Unread / ReadReady）的旧预取才撤销。
            }
            ++it;
        }
        //   旧的 stale 从两个队列里摘掉（Reading / Decoding 仍由线程收尾）。
        dropStaleQueuedLocked();

        for (int i = 0; i < specs.size(); ++i) {
            if (used[size_t(i)]) continue;
            const PrefetchSpec &s = specs.at(i);
            if (s.index < 0) continue;
            auto w = std::make_shared<Work>();
            w->id = ++m_nextWorkId;
            w->seq = ++m_nextSeq;
            w->epoch = epoch;
            w->index = s.index;
            w->target = s.target;
            w->prefetch = true;
            w->priority = s.priority;
            w->loc = s.loc;
            m_live.emplace(w->id, w);
            m_unread.push_back(w);
        }
        m_cvRead.notify_all();
    }

    void cancelJob(quint64 id)
    {
        if (id == 0) return;
        std::lock_guard<std::mutex> lk(m_mutex);
        auto it = m_live.find(id);
        if (it == m_live.end()) return;
        auto &w = it->second;
        w->stale.store(true);
        const Work::State st = w->state;
        if (st == Work::State::Unread) {
            eraseQueuedLocked(m_unread, id);
            m_live.erase(it);
        } else if (st == Work::State::ReadReady) {
            eraseQueuedLocked(m_ready, id);
            m_live.erase(it);
        }
        m_cvRead.notify_all();
    }

    void wakeGate()
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_launchToken = true;
        m_cvGate.notify_one();
    }

    //   密码失败期间 readLoop 暂停读更远的预取；只有主线程登记了密码屏障
    //   （或密码已提交/拒绝）之后才恢复，不能被无关的 request/cancel 顺手清掉。
    void clearPrefetchHold()
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (!m_prefetchHold) return;
        m_prefetchHold = false;
        m_cvRead.notify_all();
    }

    int liveCount() const
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        //   被 cancel 的 Reading / Decoding 任务仍占着 worker，不能因为 stale 就从
        //   排空计数里消失；否则退出排空 / maybeUpgradeCurrent 会提前认为已空闲。
        return int(m_live.size());
    }

    int workerCount() const
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        return int(m_workers.size());
    }

private:
    struct Worker {
        std::thread th;
        std::condition_variable cv;
        std::shared_ptr<Work> job;
    };

    bool hasActiveUnreadLocked() const
    {
        for (const auto &w : m_unread)
            if (!w->stale.load() && !w->prefetch) return true;
        return false;
    }

    int readyBoundLocked() const
    {
        return qMax(2, int(m_workers.size()) + 1);
    }

    void eraseQueuedLocked(std::deque<std::shared_ptr<Work>> &q, quint64 id)
    {
        for (auto it = q.begin(); it != q.end(); ++it) {
            if ((*it)->id == id) {
                q.erase(it);
                return;
            }
        }
    }

    void dropStaleQueuedLocked()
    {
        for (auto it = m_unread.begin(); it != m_unread.end(); ) {
            if ((*it)->stale.load()) {
                m_live.erase((*it)->id);
                it = m_unread.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = m_ready.begin(); it != m_ready.end(); ) {
            if ((*it)->stale.load()) {
                m_live.erase((*it)->id);
                it = m_ready.erase(it);
            } else {
                ++it;
            }
        }
    }

    std::shared_ptr<Work> bestUnreadLocked() const
    {
        std::shared_ptr<Work> best;
        for (const auto &w : m_unread) {
            if (w->stale.load()) continue;
            if (!best || w->priority < best->priority
                || (w->priority == best->priority && w->seq < best->seq))
                best = w;
        }
        return best;
    }

    std::shared_ptr<Work> bestReadyLocked() const
    {
        std::shared_ptr<Work> best;
        for (const auto &w : m_ready) {
            if (w->stale.load()) continue;
            if (!best || w->priority < best->priority
                || (w->priority == best->priority && w->seq < best->seq))
                best = w;
        }
        return best;
    }

    std::shared_ptr<Worker> idleWorkerLocked() const
    {
        for (const auto &w : m_workers)
            if (!w->job) return w;
        return {};
    }

    int busyWorkerCountLocked() const
    {
        int n = 0;
        for (const auto &w : m_workers)
            if (w->job) ++n;
        return n;
    }

    int activeJobCountLocked() const
    {
        int n = 0;
        for (const auto &it : m_live) {
            const auto &w = it.second;
            if (!w->prefetch && !w->stale.load() && w->state != Work::State::Done) ++n;
        }
        return n;
    }

    //   活跃并发上限：按活跃作业数变化，但线程池自身只增不减。
    //   ★ 需求下降只降低这个上限，不销毁 worker：线程退出后 glibc 为它分配的
    //     malloc arena 不会还回系统；反复建/退会把 RSS 推到 GB 级（2026-12-17 实测
    //     91 个 64MiB 对齐 arena ≈4.5GiB）。预取不单独增线程，上限里的 1 允许
    //     没有活跃请求时仍有一个 worker 跑预取；预取可额外多占 1 个（2026-12-17）。
    int workLimitLocked() const
    {
        const int active = activeJobCountLocked();
        int limit = qBound(1, active, m_maxWorkers);
        if (m_extraPrefetchWorkers > 0 && active > 0 && limit < m_maxWorkers)
            limit = qMin(m_maxWorkers, limit + m_extraPrefetchWorkers);
        return limit;
    }

    //   预取也能在活跃请求之外多占 worker（上限仍由 workLimit / m_maxWorkers 管）；
    //   extra=0 时退回「只有活跃请求能增 worker」。
    bool maySpawnForLocked(const Work &job) const
    {
        return (m_extraPrefetchWorkers > 0 || !job.prefetch)
                && int(m_workers.size()) < m_maxWorkers;
    }

    std::shared_ptr<Worker> spawnWorkerLocked()
    {
        auto w = std::make_shared<Worker>();
        m_workers.push_back(w);
        qCDebug(lcDecode).noquote()
            << QStringLiteral("pool: threads=%1 max=%2 busy=%3 limit=%4")
                   .arg(int(m_workers.size()))
                   .arg(m_maxWorkers)
                   .arg(busyWorkerCountLocked())
                   .arg(workLimitLocked());
        auto self = shared_from_this();
        std::thread th([self, w] { self->workerLoop(w); });
        w->th = std::move(th);
        w->th.detach();
        return w;
    }

    void readLoop()
    {
        std::unique_lock<std::mutex> lk(m_mutex);
        for (;;) {
            dropStaleQueuedLocked();
            m_cvRead.wait(lk, [this] {
                if (m_stop) return true;
                if (hasActiveUnreadLocked()) return true;
                if (m_prefetchHold) return false;
                return !m_unread.empty() && int(m_ready.size()) < readyBoundLocked();
            });
            if (m_stop) return;
            std::shared_ptr<Work> job = bestUnreadLocked();
            if (!job) continue;
            eraseQueuedLocked(m_unread, job->id);
            job->state = Work::State::Reading;
            lk.unlock();

            imageread::Raw raw = imageread::readRaw(job->loc);

            lk.lock();
            job->raw = std::move(raw);
            job->readMs = job->raw.readMs;
            job->state = Work::State::ReadReady;
            if (m_stop) {
                m_live.erase(job->id);
                return;
            }
            if (job->stale.load()) {
                m_live.erase(job->id);
                continue;
            }
            //   读到密码失败：不再继续读更远的预取；等主线程把该作用域登记成屏障后重新规划。
            if (job->raw.passwordLevel >= 0) m_prefetchHold = true;
            m_ready.push_back(job);
            m_launchToken = true;
            m_cvGate.notify_one();
        }
    }

    void gateLoop()
    {
        std::unique_lock<std::mutex> lk(m_mutex);
        for (;;) {
            dropStaleQueuedLocked();
            m_cvGate.wait(lk, [this] {
                if (m_stop) return true;
                if (!m_launchToken || m_ready.empty()) return false;
                auto job = bestReadyLocked();
                if (!job) return false;
                if (busyWorkerCountLocked() >= workLimitLocked()) return false;
                if (idleWorkerLocked()) return true;
                return maySpawnForLocked(*job);
            });
            if (m_stop) return;
            dropStaleQueuedLocked();
            std::shared_ptr<Work> job = bestReadyLocked();
            if (!job) {
                m_launchToken = false;
                continue;
            }
            if (busyWorkerCountLocked() >= workLimitLocked()) continue;
            std::shared_ptr<Worker> idle = idleWorkerLocked();
            if (!idle) {
                if (maySpawnForLocked(*job)) {
                    idle = spawnWorkerLocked();
                } else {
                    continue;
                }
            }
            eraseQueuedLocked(m_ready, job->id);
            job->state = Work::State::Decoding;
            idle->job = job;
            m_launchToken = false;
            idle->cv.notify_one();
            m_cvRead.notify_all();
        }
    }

    void workerLoop(std::shared_ptr<Worker> worker)
    {
        for (;;) {
            std::unique_lock<std::mutex> lk(m_mutex);
            worker->cv.wait(lk, [this, &worker] {
                return m_stop || bool(worker->job);
            });
            if (m_stop) return;
            std::shared_ptr<Work> job = worker->job;
            lk.unlock();

            imageread::Loaded res;
            if (!job->stale.load()) {
                res = imageread::decodeRaw(job->raw, job->loc.page, job->target);
                res.readMs = job->readMs;
            }
            job->raw = imageread::Raw();

            lk.lock();
            worker->job.reset();
            job->state = Work::State::Done;
            m_live.erase(job->id);
            std::optional<Completion> done;
            if (!m_stop && !job->stale.load()) {
                Completion c;
                c.id = job->id;
                c.epoch = job->epoch;
                c.index = job->index;
                c.target = job->target;
                c.gen = job->gen;
                c.prefetch = job->prefetch;
                c.loc = job->loc;
                c.loaded = res;
                done = std::move(c);
            }
            m_launchToken = true;
            m_cvGate.notify_one();
            m_cvRead.notify_all();
            lk.unlock();

            if (done && m_deliver) m_deliver(*done);
        }
    }

    mutable std::mutex m_mutex;
    std::condition_variable m_cvRead;
    std::condition_variable m_cvGate;
    bool m_started = false;
    bool m_stop = false;
    bool m_launchToken = false;
    bool m_prefetchHold = false;
    std::deque<std::shared_ptr<Work>> m_unread;
    std::deque<std::shared_ptr<Work>> m_ready;
    std::unordered_map<quint64, std::shared_ptr<Work>> m_live;
    std::vector<std::shared_ptr<Worker>> m_workers;
    quint64 m_nextWorkId = 0;
    quint64 m_nextSeq = 0;
    int m_maxWorkers = 1;
    int m_extraPrefetchWorkers = 1;   // 初值仅占位；构造后由预算控制器/覆盖接口写
    std::function<void(Completion)> m_deliver;
};

}  // namespace

// ══ 外层模块状态（只在主线程写）════════════════════════════════════════════
struct DecodePipeline::DeliveryGate {
    std::mutex mutex;
    bool alive = true;
};

struct DecodePipeline::Impl {
    struct Timing {
        double read = 0.0;
        double decode = 0.0;
        int n = 0;
    };
    struct CacheEntry {
        imageread::Loaded loaded;
        quint64 stamp = 0;
    };
    struct Scope {
        bool locked = false;
        int level = -1;
        bool declined = false;
        bool passwordFailed = false;
        bool challenged = false;
        QString password;
        quint64 challengeId = 0;
        quint64 challengeVersion = 0;
    };
    struct Active {
        enum class Phase { Pending, Ready, Placeholder, Missing, Password };
        QSize target;
        quint64 gen = 0;
        quint64 jobId = 0;
        quint64 version = 0;
        Phase phase = Phase::Pending;
        imageread::Loaded loaded;
        bool hasEmitted = false;
        int emittedKind = -1;
        QSize emittedTarget;
        qint64 emittedCacheKey = 0;
        int emittedPasswordLevel = -1;
    };

    Impl(DecodePipeline *owner, std::function<void(Completion)> deliver)
        : q(owner)
    {
        core = std::make_shared<Core>(std::move(deliver),
                                      qMax(1, cputopology::performanceCores()));
        core->start();
        extraWorkers = initialWorkerBudget(core->poolStats().maxWorkers);
        core->setExtraPrefetchWorkers(extraWorkers);
        lastActivityMs = monotonicNowMs();
        lastBudgetBytes = prefetch::budgetBytes();
        budgetTimer = new QTimer(q);
        budgetTimer->setInterval(kWorkerBudgetTickMs);
        QObject::connect(budgetTimer, &QTimer::timeout, q, [this] {
            tickIdleReclaim();
            tickWorkerBudget();
        });
        budgetTimer->start();
    }

    ~Impl()
    {
        if (budgetTimer) {
            budgetTimer->stop();
            delete budgetTimer;
            budgetTimer = nullptr;
        }
    }

    DecodePipeline *q = nullptr;
    std::shared_ptr<Core> core;
    const Sequence *seq = nullptr;
    quint64 epoch = 0;
    bool prefetchEnabled = true;
    std::function<QSize(int)> prefetchTarget;

    QHash<int, Active> active;
    QHash<int, QHash<QSize, CacheEntry>> cache;
    QSet<int> plannedPrefetch;          // 当前预取窗口的条目下标
    QSet<int> missing;
    qint64 cacheBytes = 0;
    quint64 cacheClock = 0;
    quint64 nextGen = 0;

    QHash<QString, Scope> scopes;
    QHash<quint64, QString> challengeScope;
    quint64 nextChallengeId = 0;

    bool haveLastDemand = false;
    int lastDemandCenter = 0;
    qint64 lastDemandMs = 0;
    qint64 lastDemandMoveMs = 0;
    qint64 lastActivityMs = 0;
    qint64 lastBudgetBytes = 0;
    int idleReclaimStage = 0;          // 0 活跃 / 1 只留 1 张预取 / 2 清空预取窗口
    int direction = 0;                 // 0 = 还没从连续需求里推断出方向
    double demandRate = 0.0;           // 张/秒
    bool demandScheduled = false;

    bool haveTiming = false;
    double readEma = 0.0;
    double decodeEma = 0.0;
    QHash<QString, Timing> groupTiming;

    //   ── worker 额外预算：运行期反馈控制 ──────────────────────────────
    //   `extraWorkers` = 活跃请求之外允许预取多占的 worker 数。
    //   初始/fixed 下限：有 >1 个性能核时可先给 1 个（否则预取没有 worker 可用）。
    //   上限：min(kMaxPrefetchAhead, maxWorkers − 活跃请求数)；不按设备型号分档。
    bool adaptiveWorkerBudget = true;
    int extraWorkers = 0;
    QTimer *budgetTimer = nullptr;
    bool budgetProbeActive = false;
    int budgetProbeFrom = 0;
    qint64 budgetProbeStartMs = 0;
    double budgetProbeBaselineRate = 0.0;
    int budgetProbeCeiling = INT_MAX;
    double budgetCeilingRate = 0.0;
    qint64 budgetQuietSinceMs = 0;
    qint64 demandEpisodeStartMs = 0;
    bool wasDemandActive = false;
    //   实测“已交付屏/条目”时间戳（finalizeDemand 里记；窗口速率用于探针验收）。
    std::deque<qint64> deliveryMoveMs;

    // ── 基础小工具 ────────────────────────────────────────────────────────
    static int stateKind(const imageread::Loaded &l)
    {
        if (!l.image.isNull()) return 1;      // Ready
        if (l.passwordLevel >= 0) return 4;   // Password
        if (l.hasBytes) return 2;             // Placeholder
        return 3;                             // Missing
    }

    static Active::Phase phaseOf(const imageread::Loaded &l)
    {
        switch (stateKind(l)) {
        case 1: return Active::Phase::Ready;
        case 2: return Active::Phase::Placeholder;
        case 4: return Active::Phase::Password;
        default: return Active::Phase::Missing;
        }
    }

    static imageread::Loaded missingLoaded()
    {
        return imageread::Loaded{};
    }

    static imageread::Loaded passwordLoaded(int level)
    {
        imageread::Loaded l;
        l.passwordLevel = level;
        l.hasBytes = false;
        return l;
    }

    static QString scopeKeyForLevel(const imageread::Location &loc, int level)
    {
        return Sequence::containerKey(loc.diskPath,
                                      loc.members.mid(0, qMax(0, level)));
    }

    static QVector<QString> itemScopes(const imageread::Location &loc)
    {
        QVector<QString> out;
        const int levels = qMax(1, int(loc.members.size()));
        out.reserve(levels);
        for (int level = 0; level < levels; ++level)
            out.push_back(scopeKeyForLevel(loc, level));
        return out;
    }

    static bool itemInScope(const imageread::Location &loc, const QString &key)
    {
        if (key.isEmpty()) return false;
        const int levels = qMax(1, int(loc.members.size()));
        for (int level = 0; level < levels; ++level)
            if (scopeKeyForLevel(loc, level) == key) return true;
        return false;
    }

    static QString formatGroupOf(const imageread::Location &loc)
    {
        const QString name = loc.members.isEmpty()
                                 ? QFileInfo(loc.diskPath).fileName()
                                 : QFileInfo(loc.members.last()).fileName();
        const QString s = QFileInfo(name).suffix().toLower();
        if (s == QLatin1String("jpg") || s == QLatin1String("jpeg"))
            return QStringLiteral("jpeg");
        if (s == QLatin1String("png")) return QStringLiteral("png");
        if (s == QLatin1String("webp")) return QStringLiteral("webp");
        if (s == QLatin1String("gif")) return QStringLiteral("gif");
        if (s == QLatin1String("bmp")) return QStringLiteral("bmp");
        if (s == QLatin1String("tif") || s == QLatin1String("tiff"))
            return QStringLiteral("tiff");
        if (s == QLatin1String("psd")) return QStringLiteral("psd");
        return QStringLiteral("unknown");
    }

    static double formatWeight(const QString &group)
    {
        if (group == QLatin1String("jpeg")) return 1.0;
        if (group == QLatin1String("png")) return 1.35;
        if (group == QLatin1String("webp")) return 1.15;
        if (group == QLatin1String("gif")) return 1.2;
        if (group == QLatin1String("bmp")) return 1.0;
        if (group == QLatin1String("tiff")) return 2.0;
        if (group == QLatin1String("psd")) return 2.5;
        return 2.0;                            // 未知格式：保守
    }

    bool waitForItem(const Sequence::Item &item, QString *scopeKey = nullptr,
                     int *passwordLevel = nullptr) const
    {
        const QVector<QString> keys = itemScopes(item.loc);
        for (const QString &key : keys) {
            const auto it = scopes.constFind(key);
            if (it == scopes.cend()) continue;
            if (it->declined) {
                if (scopeKey) *scopeKey = key;
                return true;
            }
            if (it->locked) {
                if (scopeKey) *scopeKey = key;
                if (passwordLevel) *passwordLevel = qMax(0, it->level);
                return true;
            }
        }
        return false;
    }

    bool scopeDeclined(const Sequence::Item &item) const
    {
        for (const QString &key : itemScopes(item.loc)) {
            const auto it = scopes.constFind(key);
            if (it != scopes.cend() && it->declined) return true;
        }
        return false;
    }

    bool scopeLocked(const Sequence::Item &item, int *level = nullptr) const
    {
        for (const QString &key : itemScopes(item.loc)) {
            const auto it = scopes.constFind(key);
            if (it != scopes.cend() && it->locked) {
                if (level) *level = qMax(0, it->level);
                return true;
            }
        }
        return false;
    }

    imageread::Location locForItem(const Sequence::Item &item) const
    {
        imageread::Location loc = item.loc;
        const int levels = qMax(1, int(loc.members.size()));
        for (int level = 0; level < levels; ++level) {
            const QString key = scopeKeyForLevel(loc, level);
            const auto it = scopes.constFind(key);
            if (it == scopes.cend() || it->password.isEmpty()) continue;
            while (loc.passwords.size() <= level) loc.passwords << QString();
            loc.passwords[level] = it->password;
        }
        return loc;
    }

    bool scopeHasWaitingActive(const QString &key) const
    {
        if (!seq) return false;
        for (auto it = active.constBegin(); it != active.constEnd(); ++it) {
            if (it->phase != Active::Phase::Password) continue;
            if (it.key() < 0 || it.key() >= seq->count()) continue;
            if (itemInScope(seq->at(it.key()).loc, key)) return true;
        }
        return false;
    }

    // ── 状态事件（按请求代次 / 状态版本校验；旧目标事件不再发）──────────────
    void postState(int index, quint64 gen, quint64 version,
                   const imageread::Loaded &loaded)
    {
        QMetaObject::invokeMethod(
            q, [this, index, gen, version, loaded] {
                const auto it = active.find(index);
                if (it == active.end()) return;
                Active &a = it.value();
                if (a.gen != gen || a.version != version) return;
                const int kind = stateKind(loaded);
                const qint64 cacheKey = loaded.image.cacheKey();
                if (a.hasEmitted && a.emittedKind == kind && a.emittedTarget == a.target
                    && a.emittedCacheKey == cacheKey
                    && a.emittedPasswordLevel == loaded.passwordLevel)
                    return;
                a.hasEmitted = true;
                a.emittedKind = kind;
                a.emittedTarget = a.target;
                a.emittedCacheKey = cacheKey;
                a.emittedPasswordLevel = loaded.passwordLevel;
                emit q->indexStateChanged(index, loaded);
            },
            Qt::QueuedConnection);
    }

    void setActiveLoaded(int index, const imageread::Loaded &loaded)
    {
        auto it = active.find(index);
        if (it == active.end()) return;
        Active &a = it.value();
        a.loaded = loaded;
        a.phase = phaseOf(loaded);
        ++a.version;
        postState(index, a.gen, a.version, loaded);
    }

    // ── 缓存 / 缺失 ───────────────────────────────────────────────────────
    static qint64 imageBytes(const QImage &img)
    {
        return img.isNull() ? 0 : qint64(img.sizeInBytes());
    }

    void evictCacheLocked()
    {
        const qint64 budget = prefetch::budgetBytes();
        while (cacheBytes > budget) {
            int bestIndex = -1;
            QSize bestTarget;
            quint64 bestStamp = 0;
            for (auto iit = cache.cbegin(); iit != cache.cend(); ++iit) {
                for (auto tit = iit->cbegin(); tit != iit->cend(); ++tit) {
                    if (bestIndex < 0 || tit->stamp < bestStamp) {
                        bestIndex = iit.key();
                        bestTarget = tit.key();
                        bestStamp = tit->stamp;
                    }
                }
            }
            if (bestIndex < 0) break;
            auto iit = cache.find(bestIndex);
            if (iit == cache.end()) break;
            auto tit = iit->find(bestTarget);
            if (tit != iit->end()) {
                cacheBytes -= imageBytes(tit->loaded.image);
                iit->erase(tit);
            }
            if (iit->isEmpty()) cache.erase(iit);
        }
    }

    //   只保留当前活跃屏 + 当前预取窗口的缓存；翻过去的页立即释放。
    //   内存预算管“能不能再放”，这里管“是不是已经离开窗口”——避免可用内存很大时
    //   旧页 QImage 一直攒着，翻页后 RSS 只涨不降。
    void pruneCacheToWindowLocked()
    {
        for (auto iit = cache.begin(); iit != cache.end(); ) {
            if (active.contains(iit.key()) || plannedPrefetch.contains(iit.key())) {
                ++iit;
                continue;
            }
            for (const CacheEntry &e : iit.value())
                cacheBytes -= imageBytes(e.loaded.image);
            iit = cache.erase(iit);
        }
    }

    void storeCache(int index, const QSize &target, const imageread::Loaded &loaded)
    {
        auto &byTarget = cache[index];
        auto it = byTarget.find(target);
        if (it != byTarget.end()) {
            cacheBytes -= imageBytes(it->loaded.image);
            byTarget.erase(it);
        }
        CacheEntry e;
        e.loaded = loaded;
        e.stamp = ++cacheClock;
        byTarget.insert(target, e);
        cacheBytes += imageBytes(loaded.image);
        evictCacheLocked();
        pruneCacheToWindowLocked();
    }

    bool lookupCache(int index, const QSize &target, imageread::Loaded *out)
    {
        if (missing.contains(index)) {
            if (out) *out = missingLoaded();
            return true;
        }
        auto iit = cache.find(index);
        if (iit == cache.end()) return false;
        auto tit = iit->find(target);
        if (tit == iit->end()) return false;
        tit->stamp = ++cacheClock;
        if (out) *out = tit->loaded;
        return true;
    }

    void storeMissing(int index)
    {
        missing.insert(index);
        auto iit = cache.find(index);
        if (iit != cache.end()) {
            for (auto tit = iit->cbegin(); tit != iit->cend(); ++tit)
                cacheBytes -= imageBytes(tit->loaded.image);
            cache.erase(iit);
        }
    }

    // ── 密码挑战 ─────────────────────────────────────────────────────────
    void ensureChallenge(const QString &key)
    {
        auto sit = scopes.find(key);
        if (sit == scopes.end() || sit->declined || !sit->locked) return;
        Scope &s = sit.value();
        if (s.challengeId == 0) {
            s.challengeId = ++nextChallengeId;
            challengeScope.insert(s.challengeId, key);
        }
        if (s.challenged) return;
        if (!scopeHasWaitingActive(key)) return;
        s.challenged = true;
        const quint64 id = s.challengeId;
        const bool retry = s.passwordFailed;
        const quint64 ver = ++s.challengeVersion;
        QMetaObject::invokeMethod(
            q, [this, key, id, retry, ver] {
                auto it = scopes.find(key);
                if (it == scopes.end()) return;
                Scope &cs = it.value();
                if (cs.declined || !cs.locked || cs.challengeId != id
                    || cs.challengeVersion != ver)
                    return;
                if (!scopeHasWaitingActive(key)) {
                    cs.challenged = false;
                    return;
                }
                emit q->passwordRequired(id, retry);
            },
            Qt::QueuedConnection);
    }

    void unlockScopesForSuccess(const imageread::Location &loc)
    {
        const int levels = qMax(1, int(loc.members.size()));
        for (int level = 0; level < levels; ++level) {
            const QString usedPw = (level < loc.passwords.size())
                                       ? loc.passwords.at(level)
                                       : QString();
            if (usedPw.isEmpty()) continue;
            const QString key = scopeKeyForLevel(loc, level);
            auto it = scopes.find(key);
            if (it == scopes.end()) continue;
            Scope &s = it.value();
            if (s.challengeId != 0) challengeScope.remove(s.challengeId);
            s.locked = false;
            s.passwordFailed = false;
            s.challenged = false;
            s.challengeId = 0;
            s.challengeVersion = 0;
        }
    }

    // ── 单条活跃请求的推进 ───────────────────────────────────────────────
    void prepareActive(int index)
    {
        if (!seq || index < 0 || index >= seq->count()) return;
        const Sequence::Item meta = seq->at(index);
        if (meta.missing) {
            storeMissing(index);
            setActiveLoaded(index, missingLoaded());
            return;
        }
        if (scopeDeclined(meta)) {
            setActiveLoaded(index, missingLoaded());
            return;
        }
        int level = -1;
        if (scopeLocked(meta, &level)) {
            setActiveLoaded(index, passwordLoaded(qMax(0, level)));
            QString key;
            for (const QString &k : itemScopes(meta.loc)) {
                const auto sit = scopes.constFind(k);
                if (sit != scopes.cend() && sit->locked) {
                    key = k;
                    break;
                }
            }
            ensureChallenge(key);
            return;
        }

        auto it = active.find(index);
        if (it == active.end()) return;
        imageread::Loaded cached;
        if (lookupCache(index, it->target, &cached)) {
            setActiveLoaded(index, cached);
            return;
        }

        const imageread::Location loc = locForItem(meta);
        quint64 jobId = core->promotePrefetch(index, it->target, it->gen, loc);
        if (jobId == 0)
            jobId = core->enqueueActive(epoch, index, it->target, loc, it->gen);
        it->jobId = jobId;
    }

    // ── 需求节奏 / 预取计划 ───────────────────────────────────────────────
    void noteActivity()
    {
        lastActivityMs = monotonicNowMs();
        idleReclaimStage = 0;
        lastBudgetBytes = prefetch::budgetBytes();
    }

    //   250 ms 定时器：可用内存下降时立即重算；空闲 3 s / 8 s 两级逐步收缩预取窗口。
    //   只淘汰缓存/预取，不丢当前屏；当前屏的 active 与已显示 QImage 由显示层持有。
    void tickIdleReclaim()
    {
        if (!core) return;
        const qint64 now = monotonicNowMs();
        const qint64 budget = prefetch::budgetBytes();
        if (lastBudgetBytes <= 0) {
            lastBudgetBytes = budget;
        } else if (budget + kBudgetRecheckDeltaBytes < lastBudgetBytes) {
            lastBudgetBytes = budget;
            rebuildPrefetchPlan();
            evictCacheLocked();
        } else if (budget > lastBudgetBytes + kBudgetRecheckDeltaBytes) {
            lastBudgetBytes = budget;          // 空闲时不自动扩张；等用户活动再重算
        }

        const PoolStats st = core->poolStats();
        const bool busy = st.activeJobs > 0 || st.prefetchQueued > 0
                          || st.prefetchDecoding > 0;
        if (busy || now - lastActivityMs < kIdleReclaimAfterMs) return;
        if (idleReclaimStage == 0) {
            idleReclaimStage = 1;
            qCDebug(lcDecode).noquote()
                << QStringLiteral("[decode] idle reclaim: stage=1 prefetch window -> 1");
            rebuildPrefetchPlan();
        }
        if (idleReclaimStage == 1 && now - lastActivityMs >= kIdleDeepReclaimAfterMs) {
            idleReclaimStage = 2;
            qCDebug(lcDecode).noquote()
                << QStringLiteral("[decode] idle reclaim: stage=2 prefetch window -> 0");
            rebuildPrefetchPlan();
        }
    }

    void scheduleDemand()
    {
        if (demandScheduled) return;
        demandScheduled = true;
        QTimer::singleShot(0, q, [this] {
            demandScheduled = false;
            finalizeDemand();
        });
    }

    void finalizeDemand()
    {
        if (!seq || active.isEmpty()) {
            haveLastDemand = false;
            demandRate = 0.0;
            rebuildPrefetchPlan();
            return;
        }
        int lo = INT_MAX, hi = INT_MIN;
        for (auto it = active.constBegin(); it != active.constEnd(); ++it) {
            if (it.key() < 0 || it.key() >= seq->count()) continue;
            lo = qMin(lo, it.key());
            hi = qMax(hi, it.key());
        }
        if (lo > hi) {
            haveLastDemand = false;
            demandRate = 0.0;
            rebuildPrefetchPlan();
            return;
        }
        const int center = (lo + hi) / 2;
        const qint64 now = monotonicNowMs();
        if (!haveLastDemand) {
            haveLastDemand = true;
            lastDemandCenter = center;
            lastDemandMs = now;
            lastDemandMoveMs = now;
        } else if (center != lastDemandCenter) {
            const int delta = center - lastDemandCenter;
            const int moved = qAbs(delta);
            const double dt = double(now - lastDemandMs);
            if (moved > kJumpItemThreshold) {
                // 跳转不是"翻得快"：方向沿用旧值，速度归零，窗口回到最保守。
                demandRate = 0.0;
            } else if (dt > kDemandIdleResetMs) {
                demandRate = 0.0;
            } else {
                direction = (delta > 0) ? +1 : -1;
                const double inst = qBound(0.0, double(moved) * 1000.0 / qMax(1.0, dt),
                                           double(kMaxDemandRatePerS));
                demandRate = (demandRate > 0.0)
                                 ? demandRate * 0.7 + inst * 0.3
                                 : inst;
            }
            if (moved <= kJumpItemThreshold) {
                for (int n = 0; n < moved; ++n) deliveryMoveMs.push_back(now);
            }
            lastDemandCenter = center;
            lastDemandMs = now;
            lastDemandMoveMs = now;
        } else if (now - lastDemandMoveMs > qint64(kDemandIdleResetMs)) {
            demandRate = 0.0;
        }
        rebuildPrefetchPlan();
    }

    void noteTiming(const imageread::Location &loc, const imageread::Loaded &r)
    {
        if (r.image.isNull() && !r.hasBytes) return;   // 缺 / 密码不算解码样本
        const double rd = qBound(0.0, double(r.readMs), 60000.0);
        const double dd = qBound(0.0, double(r.decodeMs), 60000.0);
        if (!haveTiming) {
            readEma = rd;
            decodeEma = dd;
            haveTiming = true;
        } else {
            readEma = readEma * 0.8 + rd * 0.2;
            decodeEma = decodeEma * 0.8 + dd * 0.2;
        }
        const QString group = formatGroupOf(loc);
        Timing &t = groupTiming[group];
        if (t.n == 0) {
            t.read = rd;
            t.decode = dd;
        } else {
            t.read = t.read * 0.8 + rd * 0.2;
            t.decode = t.decode * 0.8 + dd * 0.2;
        }
        ++t.n;
    }

    double predictedTotalMs(const imageread::Location &loc) const
    {
        const auto it = groupTiming.constFind(formatGroupOf(loc));
        if (it != groupTiming.cend() && it->n > 0)
            return it->read + it->decode;
        return haveTiming ? readEma + decodeEma : 0.0;
    }

    qint64 estimatePressureBytes(const Sequence::Item &item, const QSize &target) const
    {
        QSize out = (target.isValid() && !target.isEmpty()) ? target : item.size;
        qint64 bytes = kUnknownOutputBytes;
        if (out.isValid() && !out.isEmpty())
            bytes = qint64(out.width()) * qint64(out.height()) * 4;
        const double w = formatWeight(formatGroupOf(item.loc));
        qint64 cost = qint64(double(bytes) * w);
        if (!item.loc.members.isEmpty()) cost += kContainerOverheadBytes;
        return qMax<qint64>(1, cost);
    }

    void rebuildPrefetchPlan()
    {
        QVector<PrefetchSpec> specs;
        if (prefetchEnabled && prefetchTarget && seq && seq->count() > 0
            && !active.isEmpty()) {
            int lo = INT_MAX, hi = INT_MIN;
            for (auto it = active.constBegin(); it != active.constEnd(); ++it) {
                if (it.key() < 0 || it.key() >= seq->count()) continue;
                lo = qMin(lo, it.key());
                hi = qMax(hi, it.key());
            }
            if (lo <= hi) {
                const int dir = (direction != 0) ? direction : +1;
                const int boundary = (dir > 0) ? hi : lo;
                const int baseCap = (direction == 0) ? 1 : kMaxPrefetchAhead;
                const int idleCap = idleReclaimStage >= 2 ? 0
                                    : (idleReclaimStage == 1 ? 1 : kMaxPrefetchAhead);
                const int cap = qMin(baseCap, idleCap);
                int desired = cap > 0 ? 1 : 0;
                const qint64 now = monotonicNowMs();
                if (cap > 0 && haveTiming && demandRate > 0.0
                    && now - lastDemandMoveMs <= qint64(kDemandIdleResetMs)) {
                    const double totalMs = predictedTotalMs(seq->at(boundary).loc);
                    const int need = int(std::ceil(demandRate * totalMs / 1000.0)) + 1;
                    desired = qBound(1, need, cap);
                } else {
                    desired = 1;
                }
                if (desired > cap) desired = cap;

                const qint64 budget = prefetch::budgetBytes();
                qint64 pressure = 0;
                int added = 0;
                for (int idx = boundary + dir;
                     idx >= 0 && idx < seq->count() && added < desired;
                     idx += dir) {
                    if (active.contains(idx)) continue;
                    const Sequence::Item item = seq->at(idx);
                    if (item.missing) continue;             // 元数据已判缺：首屏自己会跳
                    if (waitForItem(item)) break;           // 未解锁 / 已拒绝 = 预取屏障
                    //   目标尺寸由显示层给出（与之后正式请求同一个 target，才能命中）。
                    const QSize target = prefetchTarget(idx);
                    const qint64 cost = estimatePressureBytes(item, target);
                    //   内存压力优先缩预取窗口（可缩到 0）；不再保留“至少一张”的例外。
                    if (pressure + cost > budget) break;
                    PrefetchSpec spec;
                    spec.index = idx;
                    spec.target = target;
                    spec.loc = locForItem(item);
                    spec.priority = 10 + added;
                    specs.push_back(spec);
                    pressure += cost;
                    ++added;
                }

                //   ★ 伪随机 solid RAR wrapper：跨容器前把下一卷的 open 提前到
                //     后台线程；解压仍由 ArchiveSource 按 dataAt 需求在后台做。
                if (direction != 0) {
                    const int look = qBound(8, int(std::ceil(qMax(1.0, demandRate) * 0.7)), 64);
                    const Sequence::Item base = seq->at(boundary);
                    const QString baseKey = scopeKeyForLevel(
                        base.loc, qMax(0, int(base.loc.members.size()) - 1));
                    for (int idx = boundary + dir, n = 0;
                         idx >= 0 && idx < seq->count() && n < look;
                         idx += dir, ++n) {
                        const Sequence::Item next = seq->at(idx);
                        if (next.missing) continue;
                        const QString key = scopeKeyForLevel(
                            next.loc, qMax(0, int(next.loc.members.size()) - 1));
                        if (key == baseKey) continue;
                        if (waitForItem(next)) break;
                        imageread::prewarmArchive(locForItem(next));
                        break;
                    }
                }
            }
        }
        plannedPrefetch.clear();
        for (const PrefetchSpec &s : specs) plannedPrefetch.insert(s.index);
        core->planPrefetch(epoch, specs);
        pruneCacheToWindowLocked();
    }

    // ── 请求 / 取消 / 密码作答 ────────────────────────────────────────────
    void request(int index, const QSize &target)
    {
        if (!seq || index < 0 || index >= seq->count()) return;
        noteActivity();
        auto old = active.find(index);
        if (old != active.end()) {
            if (old->jobId != 0) core->cancelJob(old->jobId);
            active.erase(old);
        }
        Active a;
        a.target = target;
        a.gen = ++nextGen;
        active.insert(index, a);
        prepareActive(index);
        scheduleDemand();
    }

    void cancel(int index)
    {
        auto it = active.find(index);
        if (it == active.end()) return;
        noteActivity();
        if (it->jobId != 0) core->cancelJob(it->jobId);
        active.erase(it);
        scheduleDemand();
    }

    void supplyPassword(quint64 id, const QString &password)
    {
        const auto cit = challengeScope.constFind(id);
        if (cit == challengeScope.constEnd()) return;
        noteActivity();
        const QString key = cit.value();
        auto sit = scopes.find(key);
        if (sit == scopes.end() || sit->declined) return;
        Scope &s = sit.value();
        s.password = password;
        s.locked = false;             // 乐观：先拿这份密码去试；错了解码失败会重新锁上
        s.passwordFailed = false;
        s.challenged = false;

        QVector<int> retry;
        for (auto it = active.constBegin(); it != active.constEnd(); ++it) {
            if (it->phase != Active::Phase::Password) continue;
            if (it.key() < 0 || it.key() >= seq->count()) continue;
            if (itemInScope(seq->at(it.key()).loc, key)) retry.push_back(it.key());
        }
        for (int idx : retry) {
            auto it = active.find(idx);
            if (it == active.end()) continue;
            if (it->jobId != 0) core->cancelJob(it->jobId);
            it->jobId = 0;
            it->phase = Active::Phase::Pending;
            it->loaded = imageread::Loaded();
            ++it->version;
            prepareActive(idx);
        }
        rebuildPrefetchPlan();
        core->clearPrefetchHold();
    }

    void declinePassword(quint64 id)
    {
        const auto cit = challengeScope.constFind(id);
        if (cit == challengeScope.constEnd()) return;
        noteActivity();
        const QString key = cit.value();
        challengeScope.remove(id);
        auto sit = scopes.find(key);
        if (sit == scopes.end()) return;
        Scope &s = sit.value();
        s.declined = true;
        s.locked = false;
        s.challenged = false;
        s.challengeId = 0;

        for (auto it = active.begin(); it != active.end(); ++it) {
            if (it.key() < 0 || it.key() >= seq->count()) continue;
            if (!itemInScope(seq->at(it.key()).loc, key)) continue;
            if (it->phase == Active::Phase::Ready || it->phase == Active::Phase::Missing)
                continue;
            if (it->jobId != 0) core->cancelJob(it->jobId);
            it->jobId = 0;
            setActiveLoaded(it.key(), missingLoaded());
        }
        rebuildPrefetchPlan();
        core->clearPrefetchHold();
    }

    // ── 完成回填 ─────────────────────────────────────────────────────────
    void handleCompletion(const Completion &c)
    {
        if (!seq || c.epoch != epoch) return;
        if (c.index < 0 || c.index >= seq->count()) return;
        //   活跃请求被同 index 的新 target 替换后，旧任务可能在取消前已经
        //   把 Completion 排进主线程事件队列。它不能改新请求的 active / scope 状态；
        //   预取（gen == 0）没有对应的正式请求，继续走缓存/缺失/密码处理。
        if (c.gen != 0) {
            const auto ait = active.constFind(c.index);
            if (ait == active.cend() || ait->gen != c.gen) return;
        }

        noteTiming(c.loc, c.loaded);

        if (c.loaded.passwordLevel >= 0) {
            const int level = qMax(0, c.loaded.passwordLevel);
            const QString key = scopeKeyForLevel(c.loc, level);
            const QString usedPw = (level >= 0 && level < c.loc.passwords.size())
                                       ? c.loc.passwords.at(level)
                                       : QString();
            Scope &s = scopes[key];
            if (s.declined) return;
            if (!s.password.isEmpty() && usedPw != s.password) {
                //   这是用旧密码 / 空密码派出的任务，在用户提交新密码之后才回来：
                //   不用它把新密码判错。
                return;
            }
            //   同一次失败可能由多个并发任务同时带回（同作用域的两张图）；只处理一次。
            if (s.locked && s.passwordFailed && s.password == usedPw && s.level == level)
                return;
            s.locked = true;
            s.level = level;
            s.passwordFailed = !usedPw.isEmpty();
            s.challenged = false;
            for (auto it = active.begin(); it != active.end(); ++it) {
                if (it.key() < 0 || it.key() >= seq->count()) continue;
                if (!itemInScope(seq->at(it.key()).loc, key)) continue;
                if (it->phase == Active::Phase::Ready
                    || it->phase == Active::Phase::Missing)
                    continue;
                if (it->jobId != 0) {
                    if (it->jobId != c.id) core->cancelJob(it->jobId);
                    it->jobId = 0;
                }
                setActiveLoaded(it.key(), passwordLoaded(level));
            }
            ensureChallenge(key);
            rebuildPrefetchPlan();
            core->clearPrefetchHold();
            return;
        }

        if (c.loaded.image.isNull() && !c.loaded.hasBytes) {
            storeMissing(c.index);
            auto ait = active.find(c.index);
            if (ait != active.end()) {
                if (ait->jobId == c.id) ait->jobId = 0;
                setActiveLoaded(c.index, missingLoaded());
            }
            return;
        }

        //   有图 / 有字节但解不出：容器链是打开的 ⇒ 清掉这些作用域的密码等待。
        unlockScopesForSuccess(c.loc);
        storeCache(c.index, c.target, c.loaded);

        //   预取完成（gen == 0）只进缓存，不能回写 active：它可能是活跃请求
        //   创建前就已在主线队列里的旧结果；回写会以一屏两次状态事件/两次渲染
        //   的竞态覆盖新的活跃结果（双幅 0ms 翻页压测可复现 A 多刷）。
        auto ait = active.find(c.index);
        if (c.gen != 0 && ait != active.end()) {
            if (ait->jobId == c.id) ait->jobId = 0;
            const bool matches = c.loaded.image.isNull() || ait->target == c.target;
            if (matches) setActiveLoaded(c.index, c.loaded);
        }
    }

    void setSequence(const Sequence *sequence)
    {
        core->cancelAll();
        ++epoch;
        seq = sequence;
        active.clear();
        cache.clear();
        missing.clear();
        cacheBytes = 0;
        cacheClock = 0;
        scopes.clear();
        challengeScope.clear();
        haveLastDemand = false;
        lastDemandCenter = 0;
        lastDemandMs = 0;
        lastDemandMoveMs = 0;
        direction = 0;
        demandRate = 0.0;
        haveTiming = false;
        readEma = 0.0;
        decodeEma = 0.0;
        groupTiming.clear();
        idleReclaimStage = 0;
        noteActivity();
        resetWorkerBudgetFeedback(true);
        rebuildPrefetchPlan();
    }

    void sequenceAppended()
    {
        if (!seq) return;
        noteActivity();
        rebuildPrefetchPlan();
    }

    void setPrefetchEnabled(bool on)
    {
        prefetchEnabled = on;
        noteActivity();
        rebuildPrefetchPlan();
    }

    void setPrefetchTargetResolver(std::function<QSize(int)> resolve)
    {
        prefetchTarget = std::move(resolve);
        noteActivity();
        rebuildPrefetchPlan();
    }

    static int initialWorkerBudget(int maxWorkers)
    {
        //   预取需要至少一个能跑的额外 worker；1 核设备没有可加的核。
        return maxWorkers > 1 ? 1 : 0;
    }

    void applyWorkerBudget(int count, const char *reason, const PoolStats &st,
                           double latencyMs, int need, bool demandActive)
    {
        const int n = qMax(0, count);
        if (n == extraWorkers) return;
        extraWorkers = n;
        if (core) core->setExtraPrefetchWorkers(n);
        qCDebug(lcDecode).noquote()
            << QStringLiteral("[decode] worker budget: extra=%1 total=%2 reason=%3 "
                              "max=%4 active=%5 busy=%6 queue=%7 need=%8 rate=%9 "
                              "latency=%10ms demand=%11")
                   .arg(n)
                   .arg(qMin(st.maxWorkers, qMax(1, st.activeJobs) + n))
                   .arg(QString::fromLatin1(reason))
                   .arg(st.maxWorkers).arg(st.activeJobs).arg(st.busyWorkers)
                   .arg(st.prefetchQueued).arg(need)
                   .arg(demandRate, 0, 'f', 2)
                   .arg(latencyMs, 0, 'f', 0)
                   .arg(demandActive ? 1 : 0);
    }

    void resetWorkerBudgetFeedback(bool resetBudget)
    {
        budgetProbeActive = false;
        budgetProbeFrom = 0;
        budgetProbeBaselineRate = 0.0;
        budgetProbeCeiling = INT_MAX;
        budgetCeilingRate = 0.0;
        budgetQuietSinceMs = 0;
        demandEpisodeStartMs = 0;
        wasDemandActive = false;
        deliveryMoveMs.clear();
        if (!resetBudget || !adaptiveWorkerBudget || !core) return;
        const PoolStats st = core->poolStats();
        const int init = initialWorkerBudget(st.maxWorkers);
        if (init != extraWorkers) {
            applyWorkerBudget(init, "reset", st,
                              haveTiming ? readEma + decodeEma : 0.0, 0, false);
        } else {
            core->setExtraPrefetchWorkers(init);
        }
    }

    double recentDeliveryRateMs(qint64 now)
    {
        while (!deliveryMoveMs.empty()
               && deliveryMoveMs.front() < now - kWorkerBudgetWindowMs) {
            deliveryMoveMs.pop_front();
        }
        return double(deliveryMoveMs.size()) * 1000.0 / double(kWorkerBudgetWindowMs);
    }

    //   运行期 worker 预算反馈控制器（主线程定时器调用）：
    //     · 吞吐：demandRate（实测换页/条目速率，张/s）；
    //     · 延迟：readEma + decodeEma（实测每张读+解码耗时，ms）；
    //     · 队列：Core 里已读/未读、还没开始解码的预取作业数。
    //   当前并发饱和（所有已允许 worker 都忙、预取队列至少有 2 张在等、延迟需求
    //   >= 当前并发）时，试探 +1 个额外 worker；1.5s 后只有实测吞吐涨 >=5% 才保留，否则
    //   退回并把该项作为本需求段的上限，避免来回抖。队列空/无需求一段时间后慢慢
    //   回收，最低保留初始 1 个（预取能启动所需）。
    void tickWorkerBudget()
    {
        if (!adaptiveWorkerBudget || !core) return;
        const qint64 now = monotonicNowMs();
        const PoolStats st = core->poolStats();
        const int activeBase = qMax(1, st.activeJobs);
        const int cap = qMin(kMaxPrefetchAhead, qMax(0, st.maxWorkers - activeBase));
        const int floor = qMin(initialWorkerBudget(st.maxWorkers), cap);
        const double latencyMs = haveTiming ? readEma + decodeEma : 0.0;
        const bool demandActive = demandRate > 0.0
                && (now - lastDemandMoveMs) <= qint64(kDemandIdleResetMs);
        const int need = (latencyMs > 0.0 && demandRate > 0.0)
                ? int(std::ceil(demandRate * latencyMs / 1000.0)) : 0;
        const double deliveryRate = recentDeliveryRateMs(now);

        const int clamped = qBound(floor, extraWorkers, cap);
        if (clamped != extraWorkers) {
            applyWorkerBudget(clamped, "cap", st, latencyMs, need, demandActive);
        }

        if (demandActive && !wasDemandActive) {
            demandEpisodeStartMs = now;
            budgetProbeCeiling = INT_MAX;
            budgetCeilingRate = 0.0;
            budgetQuietSinceMs = 0;
        }
        wasDemandActive = demandActive;

        if (budgetProbeCeiling != INT_MAX && budgetCeilingRate > 0.0
            && deliveryRate > budgetCeilingRate * kWorkerBudgetCeilingRateFactor) {
            budgetProbeCeiling = INT_MAX;
            budgetCeilingRate = 0.0;
        }

        const int limitBase = qBound(1, st.activeJobs, st.maxWorkers);
        int allowed = limitBase;
        if (extraWorkers > 0 && st.activeJobs > 0 && allowed < st.maxWorkers)
            allowed = qMin(st.maxWorkers, allowed + extraWorkers);
        const bool saturated = st.activeJobs > 0 && st.busyWorkers >= allowed;

        if (budgetProbeActive) {
            if (now - budgetProbeStartMs < kWorkerBudgetProbeMs) return;
            const bool gain = demandActive && budgetProbeBaselineRate > 0.0
                    && deliveryRate >= budgetProbeBaselineRate * (1.0 + kWorkerBudgetGainFrac)
                    && deliveryRate - budgetProbeBaselineRate >= kWorkerBudgetGainAbs;
            budgetProbeActive = false;
            if (!gain) {
                const int back = qBound(floor, budgetProbeFrom, cap);
                applyWorkerBudget(back, "probe-no-gain", st, latencyMs, need, demandActive);
                budgetProbeCeiling = qMin(budgetProbeCeiling, back);
                budgetCeilingRate = deliveryRate;
            } else {
                budgetQuietSinceMs = 0;
            }
            qCDebug(lcDecode).noquote()
                << QStringLiteral("[decode] worker budget probe: %1 extra=%2 "
                                  "deliveryRate=%3 baseline=%4 emaRate=%5")
                       .arg(gain ? QStringLiteral("accepted") : QStringLiteral("rejected"))
                       .arg(extraWorkers)
                       .arg(deliveryRate, 0, 'f', 2)
                       .arg(budgetProbeBaselineRate, 0, 'f', 2)
                       .arg(demandRate, 0, 'f', 2);
            return;
        }

        if (demandActive
            && (now - demandEpisodeStartMs) >= kWorkerBudgetWarmupMs
            && st.activeJobs > 0 && saturated && st.prefetchQueued > 1
            && extraWorkers < cap && extraWorkers < budgetProbeCeiling
            && latencyMs > 0.0 && need >= allowed && deliveryRate > 0.0) {
            budgetProbeFrom = extraWorkers;
            budgetProbeBaselineRate = deliveryRate;
            budgetProbeStartMs = now;
            budgetProbeActive = true;
            budgetQuietSinceMs = 0;
            applyWorkerBudget(extraWorkers + 1, "probe-start", st,
                              latencyMs, need, demandActive);
            return;
        }

        if (extraWorkers > floor) {
            const bool quiet = !demandActive || st.prefetchQueued == 0;
            if (quiet) {
                if (budgetQuietSinceMs == 0) {
                    budgetQuietSinceMs = now;
                } else if (now - budgetQuietSinceMs >= kWorkerBudgetShrinkMs) {
                    applyWorkerBudget(extraWorkers - 1, "quiet-shrink", st,
                                      latencyMs, need, demandActive);
                    budgetQuietSinceMs = now;
                    if (!demandActive) {
                        budgetProbeCeiling = INT_MAX;
                        budgetCeilingRate = 0.0;
                    }
                }
            } else {
                budgetQuietSinceMs = 0;
            }
        } else {
            budgetQuietSinceMs = 0;
        }
    }

    void setExtraPrefetchWorker(bool on)
    {
        setExtraPrefetchWorkers(on ? 1 : 0);
    }

    void setExtraPrefetchWorkers(int count)
    {
        adaptiveWorkerBudget = false;
        resetWorkerBudgetFeedback(false);
        const int n = qMax(0, count);
        const PoolStats st = core ? core->poolStats() : PoolStats{};
        applyWorkerBudget(n, "manual", st, haveTiming ? readEma + decodeEma : 0.0,
                          0, false);
    }

    void setWorkerBudgetAdaptive(bool on)
    {
        if (adaptiveWorkerBudget == on) {
            if (on) resetWorkerBudgetFeedback(true);
            return;
        }
        adaptiveWorkerBudget = on;
        resetWorkerBudgetFeedback(on);
    }
};

// ══ 公开类（薄壳；所有状态在 Impl，事件在主线程）═══════════════════════════
DecodePipeline::DecodePipeline(QObject *parent)
    : QObject(parent)
{
    qRegisterMetaType<imageread::Loaded>("imageread::Loaded");
    m_delivery = std::make_shared<DeliveryGate>();
    auto gate = m_delivery;
    auto deliver = [this, gate](Completion c) {
        std::lock_guard<std::mutex> lk(gate->mutex);
        if (!gate->alive) return;
        QMetaObject::invokeMethod(
            this, [this, c = std::move(c)] { m_impl->handleCompletion(c); },
            Qt::QueuedConnection);
    };
    m_impl = std::make_unique<Impl>(this, std::move(deliver));
}

DecodePipeline::~DecodePipeline()
{
    if (m_delivery) {
        std::lock_guard<std::mutex> lk(m_delivery->mutex);
        m_delivery->alive = false;
    }
    if (m_impl && m_impl->core) m_impl->core->shutdown();
}

void DecodePipeline::setSequence(const Sequence *sequence)
{
    m_impl->setSequence(sequence);
}

void DecodePipeline::sequenceAppended()
{
    m_impl->sequenceAppended();
}

void DecodePipeline::request(int index, const QSize &target)
{
    m_impl->request(index, target);
}

void DecodePipeline::cancel(int index)
{
    m_impl->cancel(index);
}

void DecodePipeline::supplyPassword(quint64 passwordRequestId, const QString &password)
{
    m_impl->supplyPassword(passwordRequestId, password);
}

void DecodePipeline::declinePassword(quint64 passwordRequestId)
{
    m_impl->declinePassword(passwordRequestId);
}

void DecodePipeline::setPrefetchEnabled(bool on)
{
    m_impl->setPrefetchEnabled(on);
}

bool DecodePipeline::prefetchEnabled() const
{
    return m_impl->prefetchEnabled;
}

void DecodePipeline::setPrefetchTargetResolver(std::function<QSize(int)> resolve)
{
    m_impl->setPrefetchTargetResolver(std::move(resolve));
}

void DecodePipeline::setExtraPrefetchWorker(bool on)
{
    m_impl->setExtraPrefetchWorker(on);
}

void DecodePipeline::setExtraPrefetchWorkers(int count)
{
    m_impl->setExtraPrefetchWorkers(count);
}

void DecodePipeline::setWorkerBudgetAdaptive(bool on)
{
    m_impl->setWorkerBudgetAdaptive(on);
}

QString DecodePipeline::passwordScopeKey(quint64 passwordRequestId) const
{
    return m_impl->challengeScope.value(passwordRequestId);
}

int DecodePipeline::inFlightCount() const
{
    return m_impl ? m_impl->core->liveCount() : 0;
}

int DecodePipeline::workerCount() const
{
    return m_impl ? m_impl->core->workerCount() : 0;
}

}  // namespace fetch
