export module ylog:async;

import std;
import :level;
import :message;
import :sink;
import :logger.base;
import :async.queue;
export import :async.types;
import :clock.types;
import :detail.errors;

namespace ylog {

namespace detail {

// 生产者的文本 staging：跨调用保留容量，format_to 直接追加，入队时与槽位互换
// （ADR-0015）。与同步路径的 payload_buffer 一样，不支持同一线程重入 log()。
auto staging_message() -> OwnedMessage& {
    thread_local OwnedMessage message;
    return message;
}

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
        ylog_detail_errors::safe_err_handler(handler,
                                             describe_loss(admitted.result, *admitted.first_lost));
    }
    for (const auto& text : admitted.extra_lost) {
        ylog_detail_errors::safe_err_handler(handler, describe_loss(admitted.result, text));
    }
}

}  // namespace detail

// 默认 handler 的公开工厂：`AsyncLoggerConfig` 的默认值出现在导出类型的声明面上，
// 那里不能写 detail 限定名，所以把构造收进这个公开函数。实体在 `detail::errors`，
// 与各 sink 配置结构体的默认值共用同一份实现（ADR-0009）。
export auto default_error_handler() -> ErrorHandler {
    return ylog_detail_errors::make_default_err_handler();
}

// 字段顺序即指定初始化的书写顺序：sinks 放最后，调用方按名字、队列、handler 的顺序
// 写配置时不必回头补 sink 集合。
export struct AsyncLoggerConfig {
    std::string name{};  // Registry 创建时按名覆盖
    Level level = Level::Info;
    // 队列容量。既是严格上界，也是**预留内存**：无锁环的槽位一次成型（ADR-0014），
    // 槽位本身 264 字节（`sizeof(detail::Cell)`，内部含一份 OwnedMessage）；文本缓冲
    // 另有上限 512 B（ADR-0015），合计约
    // queue_capacity × (sizeof(Cell) + 保留容量 + 2 × SSO) + max_batch 份批次缓冲，
    // 默认 8192 约 6.5 MB（改 Message / OwnedMessage 的字段后这个数字要同步复核）。
    std::size_t queue_capacity = 8192;
    OverflowPolicy overflow_policy = OverflowPolicy::Block;
    ErrorHandler err_handler = default_error_handler();
    // 时间戳来源在创建期定型；取时发生在生产者线程（见 AsyncLogger::log），
    // ClockSpec 在构造时校验「User 必须带源」。
    ClockSpec clock{};
    std::vector<AnySink> sinks{};  // 默认空：零 sink 合法，语义是丢弃
};

// 异步日志组件：调用线程只做级别检查、Message 构造与入队，
// 由独占的工作线程把消息投递给自己的 sink。
// 契约：不实现 Sink concept，也不修改 Logger；名称/级别/sink 集合与级别便捷方法
// 来自 detail::LoggerBase，这里只追加队列、工作线程与上报口径。
//
// 队列与 Flush 屏障的转换规则归 detail::QueueBarrier：本组件只负责「把消息交给队列」
// 与「把队列交出来的东西送到 sink」。锁内不做 sink I/O，也不调 err_handler。
//
// sink 集合在构造期定型，worker 启动后不存在「被追加」的可能，因此不需要封板断言；
// set_pattern 逐 sink 加 formatter 锁，可与 worker 的遍历并存。
// err_handler 在 worker 线程（sink 失败）与调用线程（丢弃/停止）上同步调用，多个生产者
// 也可能同时触发同一 handler，因此实现必须自身线程安全。worker 上的 handler 不得重入
// 本组件的 log()/flush()/stop()，否则等的是自己。见 ADR-0003。
export class AsyncLogger : public detail::LoggerBase<AsyncLogger> {
public:
    explicit AsyncLogger(AsyncLoggerConfig config)
        : LoggerBase(std::move(config.name), config.level, std::move(config.sinks), config.clock),
          queue_(make_queue(config.queue_capacity, config.overflow_policy)),
          err_handler_(std::move(config.err_handler)) {
        worker_ = std::jthread([this] { run(); });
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
        std::lock_guard lock(join_mutex_);
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    auto queue_capacity() const -> std::size_t { return queue_.capacity(); }
    auto overflow_policy() const -> OverflowPolicy { return queue_.policy(); }

    // 测试/诊断接缝：已登记、尚未结算的显式 flush() 请求数。用来确定性地观察
    // 「请求已登记」，不属于稳定接口，生产代码不应依赖。
    auto pending_flush_requests() const -> std::size_t { return queue_.pending_requests(); }

    // 诊断接口：队列交接计数快照。字段只服务交接成本的度量（ADR-0014），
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
        auto request = queue_.arm_barrier();
        switch (request.kind) {
            case detail::BarrierRequest::Kind::satisfied:
                return;  // 目标之内没有新消息，sink 也已经是 flush 过的状态
            case detail::BarrierRequest::Kind::worker_gone:
                // 工作线程已退出，没人会把 sink flush 到目标：调用线程自己来。
                // 同一 sink 的并发 flush 由 AnySink 的 output_mutex_ 串行化。
                flush_sinks();
                return;
            case detail::BarrierRequest::Kind::wait:
                queue_.await_barrier(request.target);
                return;
        }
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
        // 文本直接写进线程局部的 staging 缓冲（容量跨次复用），不再由 std::format
        // 返回新字符串。入队成功时 staging 与槽位互换，拿回可复用的旧缓冲
        // （ADR-0015）；文本必须被拥有，Message 只是视图（ADR-0012）。
        // staging 是线程局部的：同一线程重入 log()（例如 formatter 或 err_handler 里
        // 再记一条）会覆盖它，与同步路径 payload_buffer 的重入约束一致。
        auto& staged = detail::staging_message();
        auto& text = staged.begin();
        std::format_to(std::back_inserter(text), format, std::forward<Args>(args)...);
        // 时间戳在文本生成之后捕获，与改动前一致。
        staged.attach(Message(level, name(), location, {}, current_time()));
        // Flush 阈值在入队前折算：入队成功后由队列把屏障目标推到这一条。
        auto reached_flush_level = level >= flush_level();
        auto admitted = queue_.admit(staged, reached_flush_level);
        detail::notify_lost(admitted, err_handler_);
    }

private:
    // 配置期校验。在工作线程启动之前完成：构造失败不会留下半个组件（Registry 依赖）。
    static auto make_queue(std::size_t capacity, OverflowPolicy policy) -> detail::QueueBarrier {
        if (capacity == 0) {
            ylog_detail_errors::fail_config<std::invalid_argument>("queue_capacity 必须大于 0");
        }
        switch (policy) {
            case OverflowPolicy::Block:
            case OverflowPolicy::OverrunOldest:
            case OverflowPolicy::DiscardNew:
                break;  // 已知策略：队列在准入路径上直接分派
            default:
                ylog_detail_errors::fail_config<std::invalid_argument>("未知的 overflow_policy");
        }
        return detail::QueueBarrier(capacity, policy);
    }

    auto report(std::string text) -> void {
        if (err_handler_) {
            ylog_detail_errors::safe_err_handler(err_handler_, text);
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

    // 工作线程：整批认领、逐条投递，再由下一次 next_work 在锁内结算进度。
    // 批次条目一次分配、跨批保留：认领时与槽位互换缓冲，投递后只按上限收缩，
    // 不销毁条目（ADR-0015）。投递与落盘都在队列锁外。
    auto run() -> void {
        auto batch = std::array<detail::OwnedMessage, detail::QueueBarrier::max_batch>{};
        for (;;) {
            auto step = queue_.next_work(batch);
            switch (step.kind) {
                case detail::Work::Kind::deliver:
                    for (auto index = std::size_t{0}; index < step.count; ++index) {
                        write_to_sinks(batch[index].view());
                        // 长消息不保留容量，避免内存随最大消息放大。
                        batch[index].shrink_if_large();
                    }
                    break;
                case detail::Work::Kind::flush:
                    flush_sinks();
                    queue_.note_flushed(step.target);
                    break;
                case detail::Work::Kind::finished:
                    return;
            }
        }
    }

    detail::QueueBarrier queue_;
    ErrorHandler err_handler_;
    std::mutex join_mutex_;
    std::jthread worker_;
};

}  // namespace ylog
