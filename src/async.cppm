export module ylog:async;

import std;
import :level;
import :message;
import :sink;
import :staging;
import :logger.base;
import :async.queue;
export import :async.types;
import :clock.types;
import :detail.errors;

namespace ylog {

namespace detail {

// 异步路径的文本 staging：跨调用保留容量，format_to 直接追加，入队时与槽位互换。
auto staging_message() -> OwnedMessage& {
    thread_local OwnedMessage message;
    return message;
}

// 拥有型 adapter：异步路径。文本与元信息写进线程局部的 OwnedMessage，
// 入队时由队列与槽位互换缓冲。
class owned_staging {
public:
    owned_staging() : message_(staging_message()) {}
    owned_staging(const owned_staging&) = delete;
    auto operator=(const owned_staging&) -> owned_staging& = delete;

    auto begin() -> std::string& { return message_.begin(); }

    auto attach(Level level,
                std::string_view name,
                SourceLocation location,
                Timestamp timestamp) -> void {
        message_.attach(Message(level, name, location, {}, timestamp));
    }

    auto view() const -> Message { return message_.view(); }

    // 容量回收就是队列的缓冲互换，这里没有额外状态。
    auto reclaim() -> void {}

    // 入队需要拥有型对象本身。
    auto owned() -> OwnedMessage& { return message_; }

private:
    OwnedMessage& message_;
};

// 一次入队丢失的上报文案与分发。Admission 已经带了「为什么丢 + 丢了哪些」，
// 这里不再包一层同形结构，也不再另立一份同义枚举。
auto describe_loss(Admission::Outcome result, const std::string& text) -> std::string {
    switch (result) {
        case Admission::Outcome::overran:
            return std::format("溢出：覆盖最旧消息 {}（策略 OverrunOldest）", text);
        case Admission::Outcome::discarded:
            return std::format("溢出：丢弃新消息 {}（策略 DiscardNew）", text);
        case Admission::Outcome::rejected:
            return std::format("组件已停止，丢弃消息 {}", text);
        case Admission::Outcome::enqueued:
            break;
    }
    return {};
}

// 每次丢失都上报：spec 的通知面只有 err_handler，靠默认 handler 的限频控制输出量，
// 而不是在这里把后续的丢失静默掉。
auto notify_lost(const Admission& admitted, const ErrorHandler& handler) -> void {
    if (admitted.result == Admission::Outcome::enqueued || !handler) {
        return;
    }
    if (admitted.first_lost) {
        ylog::detail::errors::safe_err_handler(
            handler, describe_loss(admitted.result, *admitted.first_lost));
    }
    for (const auto& text : admitted.extra_lost) {
        ylog::detail::errors::safe_err_handler(handler, describe_loss(admitted.result, text));
    }
}

}  // namespace detail

// 默认 handler 的公开工厂：`AsyncLoggerConfig` 的默认值出现在导出类型的声明面上，
// 那里不能写 detail 限定名，所以把构造收进这个公开函数。实体在 `detail::errors`，
// 与各 sink 配置结构体的默认值共用同一份实现。
export auto default_error_handler() -> ErrorHandler {
    return ylog::detail::errors::make_default_err_handler();
}

// 字段顺序即指定初始化的书写顺序：sinks 放最后，调用方按名字、队列、handler 的顺序
// 写配置时不必回头补 sink 集合。
export struct AsyncLoggerConfig {
    std::string name{};  // Registry 创建时按名覆盖
    Level level = Level::Info;
    // 队列容量。既是严格上界，也是**预留内存**：无锁环的槽位一次成型，
    // 槽位本身 264 字节（`sizeof(detail::Cell)`，内部含一份 OwnedMessage）；文本缓冲
    // 另有上限 512 B，合计约
    // queue_capacity × (sizeof(Cell) + 保留容量 + 2 × SSO) + max_batch 份批次缓冲，
    // 默认 8192 约 6.5 MB（改 Message / OwnedMessage 的字段后这个数字要同步复核）。
    std::size_t queue_capacity = 8192;
    OverflowPolicy overflow_policy = OverflowPolicy::Block;
    ErrorHandler err_handler = default_error_handler();
    // 时间戳来源在创建期定型；取时发生在生产者线程（见 AsyncLogger::log），
    // ClockSpec 在构造时校验「User 必须带源」。
    ClockSpec clock{};
    std::vector<AnySink> sinks{};  // 默认空：零 sink 合法，语义是丢弃
    // 测试/诊断接缝：false 时不启动工作线程，由 pump() 在调用线程同步驱动。
    // 默认 true；同步模式不改变消息语义，只改变谁来消费队列。
    bool start_worker = true;
};

// 异步日志组件：调用线程只做级别检查、Message 构造与入队，
// 由独占的工作线程把消息投递给自己的 sink。
// 契约：不实现 Sink concept，也不修改 Logger；名称/级别/sink 集合与级别便捷方法
// 来自公开基类 BasicLogger，这里只追加队列、工作线程与上报口径。
//
// 队列与 Flush 屏障的转换规则归 detail::QueueBarrier：本组件只负责「把消息交给队列」
// 与「把队列交出来的东西送到 sink」。锁内不做 sink I/O，也不调 err_handler。
//
// sink 集合在构造期定型，worker 启动后不存在「被追加」的可能，因此不需要封板断言；
// set_pattern 逐 sink 加 formatter 锁，可与 worker 的遍历并存。
// err_handler 在 worker 线程（sink 失败）与调用线程（丢弃/停止）上同步调用，多个生产者
// 也可能同时触发同一 handler，因此实现必须自身线程安全。worker 上的 handler 不得重入
// 本组件的 log()/flush()/stop()，否则等的是自己。
export class AsyncLogger : public BasicLogger<AsyncLogger> {
public:
    explicit AsyncLogger(AsyncLoggerConfig config)
        : BasicLogger(std::move(config.name), config.level, std::move(config.sinks), config.clock),
          queue_(make_queue(config.queue_capacity, config.overflow_policy)),
          err_handler_(std::move(config.err_handler)),
          worker_enabled_(config.start_worker) {
        if (worker_enabled_) {
            worker_ = std::jthread([this] { run(); });
        }
    }

    AsyncLogger(const AsyncLogger&) = delete;
    auto operator=(const AsyncLogger&) -> AsyncLogger& = delete;
    AsyncLogger(AsyncLogger&&) = delete;
    auto operator=(AsyncLogger&&) -> AsyncLogger& = delete;

    // 先请求停止，再由工作线程按 FIFO 排空队列，最后 join。
    ~AsyncLogger() { stop(); }

    // 显式停机：排空后返回。可重复调用；停止后的每次 log() 都立即失败并各自上报。
    //
    // 顺序固定为「先固定排空集合，再等工作线程排空并 join」：排空集合必须是停止
    // 请求之前已入队的消息，否则持续生产者会在排空窗口里继续追加，worker 永远看不到
    // 空队列，join 挂住。join 用自己的锁，不能跨到队列锁上——worker 每轮都要队列锁。
    // 工作线程观察的是队列内的停止标志，因此不需要再经 jthread 的 stop_token 唤醒。
    auto stop() -> void {
        queue_.begin_stop();
        if (!worker_enabled_) {
            // 同步模式：停止标志置位后排空积压，结束时队列会记下 finished。
            pump();
            return;
        }
        std::lock_guard lock(join_mutex_);
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    // 测试/诊断接缝：在调用线程处理当前积压，空队列立即返回。
    // start_worker == false 时用它替代工作线程；与 pending_flush_requests()、
    // diagnostics() 同口径，不属于稳定接口。
    auto pump() -> void {
        queue_.drain([this](const Message& message) { write_to_sinks(message); },
                     [this] { flush_sinks(); });
    }

    auto queue_capacity() const -> std::size_t { return queue_.capacity(); }
    auto overflow_policy() const -> OverflowPolicy { return queue_.policy(); }

    // 测试/诊断接缝：已登记、尚未结算的显式 flush() 请求数。用来确定性地观察
    // 「请求已登记」，不属于稳定接口，生产代码不应依赖。
    auto pending_flush_requests() const -> std::size_t { return queue_.pending_requests(); }

    // 诊断接口：队列交接计数快照。字段只服务交接成本的度量，
    // 生产代码不应把它当作配置或稳定布局的接口。
    auto diagnostics() const -> AsyncQueueStats { return queue_.diagnostics(); }

    // 处理屏障：返回时工作线程已把本次调用前入队的消息交给 sink（排队期间被
    // OverrunOldest 覆盖或 DiscardNew 丢弃的除外），并对各 sink 调用过 flush。
    // 它不是送达或持久化确认：sink 写入失败只上报，普通文件流的 flush 也不做 fsync；
    // stop() 排空消息后不会隐式 flush。
    //
    // 用「序号 + 条件变量」而不是往队列里塞控制消息：一条消息入队时拿到递增序号，
    // 这里记住当时的最大序号作为本次目标，等 worker 把 sink flush 到该序号之后返回。
    // 好处是队列里只有消息，长度严格受 capacity 约束，不随 flush 调用次数增长；
    // 并发 flush 各自等自己的目标，互不提前结清。
    auto flush() -> void {
        // 同步模式没有工作线程：先把积压处理完，再直接落盘。
        if (!worker_enabled_) {
            pump();
            flush_sinks();
            return;
        }
        // 屏障的登记、等待与「工作线程已退出」判定都在队列内部；调用方只提供
        // 工作线程不在时的落盘动作。
        queue_.flush([this] { flush_sinks(); });
    }

    // 核心日志入口。SourceLocation 默认参数在调用点捕获位置。
    // 上报在锁外进行：handler 可能在调用线程重入 log()，持锁回调会自锁。
    template <typename... Args>
    auto log(SourceLocation location,
             Level level,
             std::format_string<Args...> format,
             Args&&... args) -> void {
        if (!should_log(level)) {
            return;
        }
        // 文本与元信息写进线程局部 staging，入队时与槽位互换缓冲。
        // 重入契约见 :staging。
        auto staging = detail::owned_staging{};
        detail::produce(staging, level, name(), location, [this] { return current_time(); },
                        format, std::forward<Args>(args)...);
        // Flush 阈值在入队前折算：入队成功后由队列把屏障目标推到这一条。
        auto reached_flush_level = level >= flush_level();
        auto admitted = queue_.admit(staging.owned(), reached_flush_level);
        detail::notify_lost(admitted, err_handler_);
    }

private:
    // 配置期校验。在工作线程启动之前完成：构造失败不会留下半个组件（Registry 依赖）。
    static auto make_queue(std::size_t capacity, OverflowPolicy policy) -> detail::QueueBarrier {
        if (capacity == 0) {
            ylog::detail::errors::fail_config<std::invalid_argument>("queue_capacity 必须大于 0");
        }
        switch (policy) {
            case OverflowPolicy::Block:
            case OverflowPolicy::OverrunOldest:
            case OverflowPolicy::DiscardNew:
                break;  // 已知策略：队列在准入路径上直接分派
            default:
                ylog::detail::errors::fail_config<std::invalid_argument>("未知的 overflow_policy");
        }
        return detail::QueueBarrier(capacity, policy);
    }

    auto report(std::string text) -> void {
        if (err_handler_) {
            ylog::detail::errors::safe_err_handler(err_handler_, text);
        }
    }

    // 扇出交给 SinkSet：它负责守卫、跳过失败 sink、以及「连续失败只报一次」。
    // 无异常构建下 sink 不会抛，守卫退化为直接调用，失败由 sink 自己的 handler 上报。
    auto write_to_sinks(const Message& message) -> void {
        sink_set().write(message, [this](std::string_view why) {
            report(std::format("sink 写入失败：{}", why));
        });
    }

    // flush 失败算第三类触发点「某个 sink 投递失败」：数据没落盘同样是没送出去。
    // 这条路径每次都上报——只有显式 flush 才走到这儿，频率由调用方控制。
    auto flush_sinks() -> void {
        sink_set().flush(
            [this](std::string_view why) { report(std::format("sink flush 失败：{}", why)); });
    }

    // 工作线程：队列自己驱动取批、投递与结算，这里只提供两条动作。
    auto run() -> void {
        queue_.run([this](const Message& message) { write_to_sinks(message); },
                   [this] { flush_sinks(); });
    }

    detail::QueueBarrier queue_;
    ErrorHandler err_handler_;
    bool worker_enabled_{true};
    std::mutex join_mutex_;
    std::jthread worker_;
};

}  // namespace ylog
