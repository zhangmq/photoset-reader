#pragma once

// ══ 解码流水线（解码模块对上层暴露的唯一契约）══════════════════════════════
//   · 上层只按 sequence 的 0-based index 声明「现在要什么」：request / cancel；
//     结果通过状态事件回去（没有 per-request callback）；
//   · 模块自己持有预取计划、缓存、启动门、密码作用域与线程；预取的**目标尺寸**
//     由显示层注册的回调给出（模块只决定预取哪些 index / 何时取，不再猜 target）；
//   · 模式（页 / 条漫 / 幻灯片）不在契约里，只体现为请求的数量与节奏。
//
//   事件都在对象的线程（主线程）上发出。`Loaded` 语义沿用 `imageread::Loaded`：
//     · image 非空                          = 有图
//     · image 空、hasBytes == false、pw < 0 = 缺（终态）
//     · image 空、passwordLevel >= 0        = 等密码
//     · image 空、hasBytes == true、pw < 0  = 有字节但解不出（上层画占位图）
//
//   ★ 取消承诺：`cancel()` 返回后，旧活跃请求不会再收到状态事件；
//     已开始读 / 解的底层任务可以继续跑完，但结果按请求代次丢弃。
#include "imageread.h"
#include "sequence.h"

#include <QMetaType>
#include <QObject>
#include <QSize>
#include <QString>

#include <functional>
#include <memory>

Q_DECLARE_METATYPE(imageread::Loaded)

namespace fetch {

class DecodePipeline : public QObject
{
    Q_OBJECT

public:
    explicit DecodePipeline(QObject *parent = nullptr);
    ~DecodePipeline() override;

    DecodePipeline(const DecodePipeline &) = delete;
    DecodePipeline &operator=(const DecodePipeline &) = delete;

    //   来源 / 重置：全量作废（缓存、活跃请求、密码作用域、预取计划）。
    void setSequence(const Sequence *sequence);
    //   正常扫描期间同一 Sequence 增量增长：不清缓存/状态/活跃请求，只重算预取计划。
    void sequenceAppended();

    //   当前需求：同一 index 只保留一个活跃请求；新 request 替换旧 target/状态。
    //   `target` 是显示坐标系（EXIF 旋转后）设备像素；空 = 整解。
    void request(int index, const QSize &target);
    void cancel(int index);

    //   密码作答：id 来自 `passwordRequired()`；上层按作用域提交/拒绝。
    void supplyPassword(quint64 passwordRequestId, const QString &password);
    void declinePassword(quint64 passwordRequestId);

    //   现有设置里的「预取」开关：只影响模块自己的推测性预取，不影响当前请求。
    void setPrefetchEnabled(bool on);
    bool prefetchEnabled() const;
    //   预取作业的目标尺寸（显示坐标系）由显示层决定：同一个 index 的预取 target
    //   必须与之后正式 request 的 target 完全一致，否则预取结果不能提升为当前请求。
    //   模块仍自己决定预取哪些 index / 何时取；回调在主线程同步调用。
    //   未设置 ⇒ 不预取（正式请求仍正常）。
    void setPrefetchTargetResolver(std::function<QSize(int)> resolve);

    //   弹框定位用（不参与解码）：challenge id → 容器 key（`diskPath!/成员链`）。
    QString passwordScopeKey(quint64 passwordRequestId) const;

    //   诊断 / 退出排空用：模块里还没完成的读 / 解任务数。
    int inFlightCount() const;
    //   诊断 / 测试用：常驻 worker 线程高水位（只读；不是上层调度契约）。
    int workerCount() const;
    //   允许预取在活跃请求之外多占 worker（上限仍受物理性能核数约束）。
    //   不是用户设置；默认由运行期反馈控制器调（见 DecodePipeline::Impl）。
    //   基准 / 排障可用显式数量覆盖；传 bool 的旧接口 true=1、false=0。
    void setExtraPrefetchWorker(bool on);       // 兼容旧接口：true=1、false=0
    void setExtraPrefetchWorkers(int count);
    //   切换回/关闭运行期反馈预算（基准用；产品默认开）。开启时重置到初始值。
    void setWorkerBudgetAdaptive(bool on);

signals:
    void indexStateChanged(int index, const imageread::Loaded &loaded);
    void passwordRequired(quint64 passwordRequestId, bool retry);

private:
    struct Impl;
    struct DeliveryGate;
    std::unique_ptr<Impl> m_impl;
    //   析构与工作线程投递的交接：回调持共享门投递；析构先关门再删对象。
    std::shared_ptr<DeliveryGate> m_delivery;

    friend struct Impl;
};

}  // namespace fetch
