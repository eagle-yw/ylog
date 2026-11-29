// 异步组件的公开类型：队列策略与诊断快照。
// 单独成区是为了让内部 owner（`:async.queue`）与公开组件（`:async`）共用同一份定义，
// 避免公开面与实现面各写一份、再手抄映射。
export module ylog:async.types;

import std;

namespace ylog {

// 队列溢出策略。构造后不可变，避免热路径读取配置时产生竞态。
export enum class OverflowPolicy {
    Block,          // 队列满时生产者等待空位
    OverrunOldest,  // 队列满时覆盖最旧的一条消息
    DiscardNew,     // 队列满时丢弃新来的消息
};

// 队列交接的诊断快照：准入次数、实际唤醒次数、批次数与已投递条数。默认构建
// （未开 YLOG_ASYNC_DIAGNOSTICS）恒为 0，热路径没有额外操作。
//
// 它是 `AsyncLogger::diagnostics()` 的公开返回类型，只服务诊断：字段随 ADR-0014
// 的交接成本度量演进，不属于配置面，也不承诺跨版本布局稳定。
export struct AsyncQueueStats {
    std::uint64_t admits{0};
    std::uint64_t wakeups{0};
    std::uint64_t batches{0};
    std::uint64_t delivered{0};
    std::uint64_t admit_ns{0};    // 准入入口到结论的累计纳秒（含 CAS 重试与等待）
    std::uint64_t admit_slow{0};  // 其中超过 1µs 的次数
    std::uint64_t pop_ns{0};      // 工作线程取一批的累计纳秒
    std::uint64_t pop_count{0};   // 对应的取批次数
};

}  // namespace ylog
