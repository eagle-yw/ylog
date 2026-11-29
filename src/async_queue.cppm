module;

// assert 是宏，`import std;` 带不进来；内部不变量要用它，只能在全局模块片段里取。
#include <cassert>

// 队列与 Flush 屏障的内部 owner。实现分区、且不导出任何名字：同一模块的 :async
// 能用它，模块外既看不见也命名不了（同 :logger.base）。公开面因此只有 AsyncLogger。
module ylog:async.queue;

import std;
import :message;

namespace ylog {
namespace detail {

// 队列里的消息：Message 只是视图（ADR-0012），而文本必须活到工作线程投递，
// 因此队列持有 OwnedMessage——header 保存元信息，text 是唯一需要拥有的部分。
// header 里的 logger 名视图指向 logger 的常驻名字；组件在排空完成后才析构，
// 所以工作线程访问期间它始终有效。
//
// 来源是例外：SourceLocation 显式构造时借用调用方的字符串，生产者可能先于 worker
// 销毁它们。此时 OwnedMessage 复制 file / function，投递时再接到副本上。
class OwnedMessage {
public:
    OwnedMessage(Message header, std::string text)
        : header_(header),
          text_(std::move(text)) {
        if (header_.location().transient()) {
            file_.emplace(header_.location().file());
            function_.emplace(header_.location().function());
        }
    }

    auto level() const -> Level { return header_.level(); }

    // 投递时的视图：文本指向 text_，来源指向本对象的副本（如有），其余元信息
    // （含生产者线程 id）原样带回。
    auto view() const -> Message {
        auto result = header_.with_text(text_);
        if (file_) {
            // 副本随本对象存活；这里重新构造视图，不保存指向自身成员的 string_view。
            result = result.with_location(
                SourceLocation{std::string_view(*file_), header_.location().line(),
                               std::string_view(*function_)});
        }
        return result;
    }

    // 丢弃/覆盖上报用：把文本移出去，丢失路径不再多拷一份。
    auto take_text() -> std::string { return std::move(text_); }

private:
    Message header_;
    std::string text_;
    // 仅当来源借用调用方存储时非空；为空时 view() 直接用 header_ 里的静态来源。
    std::optional<std::string> file_;
    std::optional<std::string> function_;
};

// 队列溢出策略的内部拼写。公开的 OverflowPolicy 是配置面上的拼写，留在 :async；
// 两者的对应关系只出现在 AsyncLogger 构造前的那一对映射函数里。
enum class AdmissionPolicy {
    block,
    overrun_oldest,
    discard_new,
};

// 一次入队的后果。丢失条目的文本从 OwnedMessage 移出，上报因此可以留在锁外。
// 用列表而不是单个串：OverrunOldest 在多生产者下重试期间可能连续驱逐多条，
// 每条丢失都要各自上报（既有口径是「每丢一条通知一次」）。入队成功时为空。
struct Admission {
    enum class Outcome {
        enqueued,
        overran,
        discarded,
        rejected,
    };

    Outcome result = Outcome::enqueued;
    // 丢失条目的文本。常见情况一轮只丢一条：直接移动到 optional 里，不分配；
    // 多生产者下重试期间可能连续丢多条，才落到 extra。
    std::optional<std::string> first_lost;
    std::vector<std::string> extra_lost;

    auto add_lost(std::string text) -> void {
        if (!first_lost) {
            first_lost.emplace(std::move(text));
        } else {
            extra_lost.push_back(std::move(text));
        }
    }
};

// 工作线程的下一步：唯一判定「该投递、该落盘、还是该退出」的地方。
// deliver 只交出一批消息——消息本身由调用方提供的缓冲承接，这样每批只分配一次、
// 也不在锁内销毁上一批；flush 带出待结算的目标。两种后续动作都在锁外进行：
// flush 完成后由 note_flushed 回报，投递结果则由下一次 next_work 在入口处结算。
struct Work {
    enum class Kind {
        deliver,
        flush,
        finished,
    };

    Kind next = Kind::finished;
    std::size_t target = 0;  // flush：待结算的落盘目标
};

// flush() 的入口判定：目标之内已全部落盘、工作线程还在、或工作线程已退出。
struct BarrierRequest {
    enum class Kind {
        satisfied,
        wait,
        worker_gone,
    };

    Kind next = Kind::satisfied;
    std::size_t target = 0;
};

// 队列交接的诊断快照。只在 YLOG_ASYNC_DIAGNOSTICS 构建里累加；默认构建下字段恒为 0，
// 热路径不产生任何额外操作。它不是稳定接口，只用于回答「每条消息付了几次交接」
// ——见 ADR-0014 的「内存序」与诊断计数说明。
struct QueueDiagnostics {
    std::uint64_t admits = 0;      // 准入调用次数（含被拒绝、覆盖与丢弃）
    std::uint64_t wakeups = 0;     // 实际发给工作线程的唤醒次数
    std::uint64_t batches = 0;     // 工作线程成功取批的次数
    std::uint64_t delivered = 0;   // 已投递的消息条数
    std::uint64_t admit_ns = 0;    // 准入入口到结论的累计纳秒（含 CAS 重试与等待）
    std::uint64_t admit_slow = 0;  // 其中超过 1µs 的次数
    std::uint64_t pop_ns = 0;      // 工作线程取一批的累计纳秒
    std::uint64_t pop_count = 0;   // 对应的取批次数
};

inline constexpr bool diagnostics_enabled =
#if defined(YLOG_ASYNC_DIAGNOSTICS)
    true;
#else
    false;
#endif

// 诊断计数的写法约定：计数本身一律用 `if constexpr (diagnostics_enabled)`，让编译器
// 直接删掉分支；只有「需要一个只在诊断构建里存在的时钟变量」时才用
// `#if defined(YLOG_ASYNC_DIAGNOSTICS)`。新增字段时两处都要过一遍，不要只改一种。

// 有界队列与 Flush 屏障的 owner。三条转换规则都在这里：入队（谁进来、满了怎么办）、
// 屏障（等什么、什么时候结清）、停止（排空到哪为止）。
//
// 队列本身是无锁环（ADR-0014）：位置计数器即序号，入队与出队各自 CAS 一个单调递增
// 的位置。屏障 / 停止 / 等待仍由一把互斥量保护，但它只在「每批一次」「每次 flush」
// 「停机」时获取，不再出现在每条消息的路径上。
//
// 接口的每个出口都把「需要调用方在锁外做的事」交出去：投递消息、落盘、上报。
// 屏障/停止的结算规则见 ADR-0003（含「工作线程批量出队」与冻结目标两节）；
// 存储与内存序见 ADR-0014。锁内不做 sink I/O，也不调 ErrorHandler。
class QueueBarrier {
public:
    QueueBarrier(std::size_t capacity, AdmissionPolicy policy)
        : cells_(std::make_unique<Cell[]>(capacity)),
          capacity_(capacity),
          policy_(policy) {
        assert(capacity_ > 0);
        // 无锁环要求槽位一次成型：每个槽位在自己位置上是「可写」的。
        for (auto index = std::size_t{0}; index < capacity_; ++index) {
            cells_[index].sequence.store(writable_stamp(index), std::memory_order_relaxed);
        }
        // 生产者唤醒的低水位：积压降到四分之三以下才叫醒等待中的生产者。
        // 容量很小时它退化为「每批都叫」，与旧行为一致。
        producer_wake_below_ = capacity_ - capacity_ / 4;
    }

    QueueBarrier(const QueueBarrier&) = delete;
    auto operator=(const QueueBarrier&) -> QueueBarrier& = delete;
    QueueBarrier(QueueBarrier&&) = delete;
    auto operator=(QueueBarrier&&) -> QueueBarrier& = delete;

    ~QueueBarrier() = default;

    auto capacity() const -> std::size_t { return capacity_; }
    auto policy() const -> AdmissionPolicy { return policy_; }

    // 一次出队的上限：把「每条一次交接」摊薄成「每批一次」。
    // 64 是折中——交接成本降到 1/64；flush_on 的落盘仍被屏障目标截断（见 next_work），
    // 不额外推迟；停机排空只多走一趟循环。改动这个值要重跑 bench_async。
    static constexpr std::size_t max_batch{64};

    // 生产者的唯一入口。Block 在内部等空位，另外两种当场决定后果。
    // flush_on_arrival：本条达到 Flush 阈值，入队成功后把屏障目标推到它——
    // 生产者不等落盘、不占槽位，与 flush() 共用同一套结算点。
    auto admit(OwnedMessage message, bool flush_on_arrival) -> Admission;

    // 工作线程的唯一判定点。返回 flush 时调用方落盘后须 note_flushed，
    // 返回 deliver 时须把 batch 里的消息全部投递后再调一次本函数（投递结果在入口结算），
    // 返回 finished 时停止完成已记账并唤醒所有等待者。
    // 前置条件：batch 为空，且其容量已由调用方保留（通常 reserve(max_batch)）。
    auto next_work(std::vector<OwnedMessage>& batch) -> Work;
    auto note_flushed(std::size_t target) -> void;

    // 屏障：arm 决定这次 flush 等什么，await 等它结清。
    auto arm_barrier() -> BarrierRequest;
    auto await_barrier(std::size_t target) -> void;

    // 测试/诊断接缝：已登记、尚未结算的显式 flush 目标数。不参与热路径，也不构成
    // 稳定接口；用来确定性地观察「请求已登记」。
    auto pending_requests() const -> std::size_t {
        std::lock_guard lock(mutex_);
        return flush_requests_.size();
    }

    // 测试/诊断接缝：交接计数快照。默认构建（未开 YLOG_ASYNC_DIAGNOSTICS）恒为 0。
    auto diagnostics() const -> QueueDiagnostics {
        return QueueDiagnostics{
            .admits = diag_admits_.load(std::memory_order_relaxed),
            .wakeups = diag_wakeups_.load(std::memory_order_relaxed),
            .batches = diag_batches_.load(std::memory_order_relaxed),
            .delivered = diag_delivered_.load(std::memory_order_relaxed),
            .admit_ns = diag_admit_ns_.load(std::memory_order_relaxed),
            .admit_slow = diag_admit_slow_.load(std::memory_order_relaxed),
            .pop_ns = diag_pop_ns_.load(std::memory_order_relaxed),
            .pop_count = diag_pop_count_.load(std::memory_order_relaxed),
        };
    }

    // 停机：先置位停止标志（原子量，入队快路径直接读），再唤醒两处等待者，
    // 让它们走停止分支而不是继续睡。
    auto begin_stop() -> void;

private:
    // 无锁环的一个槽位。sequence 是「位置 + 状态」的打包戳：2p 表示可写（位置 p 空），
    // 2p+1 表示已发布可读。多出来的那一位让 capacity == 1 时「已发布」与「可写」
    // 仍然可区分——单用 p / p+1 在容量为 1 时会退化成同一个值。
    struct Cell {
        std::atomic<std::size_t> sequence{0};
        std::optional<OwnedMessage> message;
    };

    // 槽位戳的打包与解包。
    static constexpr auto writable_stamp(std::size_t position) -> std::size_t {
        return position * 2;
    }
    static constexpr auto readable_stamp(std::size_t position) -> std::size_t {
        return position * 2 + 1;
    }

    // 无锁环的下标运算。capacity 是任意正整数，不做 2 的幂假设。
    auto index_of(std::size_t position) const -> std::size_t { return position % capacity_; }

    // 尝试入队；成功时返回位置。失败（环满）不动 message，调用方可重试。
    auto try_push(OwnedMessage& message) -> std::optional<std::size_t>;
    // 尝试出队；成功时返回位置与消息。空环或对端尚未发布时返回空。
    auto try_pop() -> std::optional<std::pair<std::size_t, OwnedMessage>>;

    // 已保留的位置数（含已发布与已保留未发布）。名字刻意不叫 occupied：它不是
    // 「实际占用槽位数」，比真实积压略大，因此 Block 的判满偏保守。
    auto reserved() const -> std::size_t {
        // 先读出队位置再读入队位置：dequeue 只增不减，先读它就能保证后读到的
        // enqueue 不小于它，两个无符号数相减不会回绕。
        auto dequeued = dequeue_pos_.load(std::memory_order_acquire);
        return enqueue_pos_.load(std::memory_order_acquire) - dequeued;
    }
    auto empty() const -> bool { return reserved() == 0; }
    // 队首位置是否已经发布（槽位戳为「可读」）。工作线程的等待谓词用它而不是
    // 单纯的位置差：位置可能已被保留但尚未发布，此时不能算有活可干。
    auto has_readable() const -> bool {
        auto position = dequeue_pos_.load(std::memory_order_acquire);
        if (enqueue_pos_.load(std::memory_order_acquire) == position) {
            return false;
        }
        return cells_[index_of(position)].sequence.load(std::memory_order_seq_cst) ==
               readable_stamp(position);
    }

    // 调用方持有 mutex_。最早的待结算边界（0 表示无）。
    auto earliest_boundary_locked() const -> std::size_t;

    mutable std::mutex mutex_;
    // 三个等待都只用 unique_lock<std::mutex>，因此用不带内部互斥的标准条件变量：
    // condition_variable_any 的每次 notify / wait 都要额外锁一个 shared_ptr<mutex>。
    std::condition_variable cv_ready_;
    std::condition_variable cv_space_;
    std::condition_variable cv_flushed_;
    // 无锁环：位置计数器各占一条缓存行，避免入队与出队互相争用。
    std::unique_ptr<Cell[]> cells_;
    alignas(64) std::atomic<std::size_t> enqueue_pos_{0};
    alignas(64) std::atomic<std::size_t> dequeue_pos_{0};
    std::size_t capacity_;
    std::size_t producer_wake_below_{0};  // 积压降到该值以下才唤醒等容量的生产者
    AdmissionPolicy policy_;
    // 在途入队数：停机时用来确认「没有生产者正处在检查停止标志与发布之间」。
    // 它和 stopping_ 都只在入队快路径上被生产者触及，因此放在同一条缓存行；
    // worker_waiting_ 由工作线程写、生产者每条都读，单独占一条行避免互相失效。
    alignas(64) std::atomic<std::size_t> inflight_{0};
    // 停机标志。入队快路径直接读，不再经互斥量。
    std::atomic<bool> stopping_{false};
    // 工作线程正在等待就绪条件（「正在睡」）。生产者只读、只在锁内通知；清零点只有一个：
    // 工作线程醒来后在锁内清零。若让生产者清零，多个生产者会把标志耗光而丢唤醒。
    alignas(64) std::atomic<bool> worker_waiting_{false};
    std::size_t processed_sequence_{0};  // 已投递到的水位：小于它的序号都已结算
    // 已交给工作线程、尚未回报的批末水位（0 表示无）。下一次 next_work 在锁内结算，
    // 批末因此不再单独取一次锁。
    std::size_t pending_delivered_{0};
    // flush_on 当前这一轮的待结算目标（0 表示无）。目标一旦登记就冻结：后续入队
    // 即使也达阈值，也不能把它继续推高，否则 worker 永远追不上，自动刷写被无限延期。
    std::size_t flush_target_{0};
    // 冻结期间到达的 flush_on 目标合并到这里，等当前目标结清后作为下一轮目标。
    std::size_t deferred_flush_target_{0};
    // 显式 flush() 的待结算目标，按序号升序。与 flush_on 分开：显式请求必须按最早的
    // 目标独立结清，否则会被后续 flush_on 抬高的目标一直拖住。
    std::set<std::size_t> flush_requests_;
    std::size_t flushed_sequence_{0};  // 已确认落盘的水位
    bool worker_finished_{false};
    // 诊断计数；diagnostics_enabled 为 false 时下面的 if constexpr 分支全部消失。
    std::atomic<std::uint64_t> diag_admits_{0};
    std::atomic<std::uint64_t> diag_wakeups_{0};
    std::atomic<std::uint64_t> diag_batches_{0};
    std::atomic<std::uint64_t> diag_delivered_{0};
    std::atomic<std::uint64_t> diag_admit_ns_{0};
    std::atomic<std::uint64_t> diag_admit_slow_{0};
    std::atomic<std::uint64_t> diag_pop_ns_{0};
    std::atomic<std::uint64_t> diag_pop_count_{0};
};

inline auto QueueBarrier::try_push(OwnedMessage& message) -> std::optional<std::size_t> {
    auto position = enqueue_pos_.load(std::memory_order_relaxed);
    for (;;) {
        auto& slot = cells_[index_of(position)];
        auto stamp = slot.sequence.load(std::memory_order_acquire);
        auto diff = static_cast<std::intptr_t>(stamp) -
                    static_cast<std::intptr_t>(writable_stamp(position));
        if (diff == 0) {
            if (enqueue_pos_.compare_exchange_weak(position, position + 1,
                                                   std::memory_order_relaxed)) {
                slot.message.emplace(std::move(message));
                // 发布用 seq_cst，与工作线程 has_readable() 的 seq_cst 读配对：
                // 生产者的「预判工作线程在睡」读到旧值时，工作线程随后的判空一定能
                // 看到这次发布；若判空也没看到，则必然走锁内通知（不会丢唤醒）。
                slot.sequence.store(readable_stamp(position), std::memory_order_seq_cst);
                return position;
            }
        } else if (diff < 0) {
            return std::nullopt;  // 环满：该槽位还没被出队腾空
        } else {
            // 另一个生产者刚抢到位置但尚未发布：重读位置再试。
            position = enqueue_pos_.load(std::memory_order_relaxed);
        }
    }
}

inline auto QueueBarrier::try_pop() -> std::optional<std::pair<std::size_t, OwnedMessage>> {
    auto position = dequeue_pos_.load(std::memory_order_relaxed);
    for (;;) {
        auto& slot = cells_[index_of(position)];
        auto stamp = slot.sequence.load(std::memory_order_acquire);
        auto diff = static_cast<std::intptr_t>(stamp) -
                    static_cast<std::intptr_t>(readable_stamp(position));
        if (diff == 0) {
            if (dequeue_pos_.compare_exchange_weak(position, position + 1,
                                                   std::memory_order_relaxed)) {
                auto message = std::move(*slot.message);
                slot.message.reset();
                // 槽位对 position + capacity 重新可写。
                slot.sequence.store(writable_stamp(position + capacity_),
                                    std::memory_order_release);
                return std::pair{position, std::move(message)};
            }
        } else if (diff < 0) {
            return std::nullopt;  // 空：该槽位还没有被发布
        } else {
            position = dequeue_pos_.load(std::memory_order_relaxed);
        }
    }
}

inline auto QueueBarrier::earliest_boundary_locked() const -> std::size_t {
    // 最早的待结算边界：显式 flush() 取最早的目标；flush_on 取当前冻结目标
    // （后续触发已合并到 deferred_flush_target_，不会推高它）。
    // 0 表示没有待结算目标（显式请求的 0 会在 arm 时立即 satisfied，不会入表）。
    auto boundary = std::size_t{0};
    if (!flush_requests_.empty()) {
        boundary = *flush_requests_.begin();
    }
    if (flush_target_ != 0 && (boundary == 0 || flush_target_ < boundary)) {
        boundary = flush_target_;
    }
    return boundary;
}

inline auto QueueBarrier::admit(OwnedMessage message, bool flush_on_arrival) -> Admission {
    if constexpr (diagnostics_enabled) {
        diag_admits_.fetch_add(1, std::memory_order_relaxed);
    }
#if defined(YLOG_ASYNC_DIAGNOSTICS)
    auto admit_start = std::chrono::steady_clock::now();
#endif
    // 在途计数用 seq_cst：停机判据是「工作线程读 inflight」与「生产者读 stopping」的
    // store-buffer 形态，两边都允许读到旧值就会静默丢一条（见 ADR-0014 内存序一节）。
    inflight_.fetch_add(1, std::memory_order_seq_cst);
    auto result = Admission{};
    auto position = std::optional<std::size_t>{};

    if (stopping_.load(std::memory_order_seq_cst)) {
        result.result = Admission::Outcome::rejected;
        result.add_lost(message.take_text());
    } else {
        switch (policy_) {
            case AdmissionPolicy::block:
                for (;;) {
                    if (auto pushed = try_push(message)) {
                        position = pushed;
                        break;
                    }
                    // 环满：进入慢路径等空位。停止请求也要唤醒等待者，让它放弃入队。
                    auto lock = std::unique_lock{mutex_};
                    if (stopping_.load(std::memory_order_seq_cst)) {
                        result.result = Admission::Outcome::rejected;
                        result.add_lost(message.take_text());
                        break;
                    }
                    cv_space_.wait(lock, [this] {
                        return stopping_.load(std::memory_order_seq_cst) ||
                               reserved() < capacity_;
                    });
                }
                break;
            case AdmissionPolicy::overrun_oldest:
                for (;;) {
                    if (auto pushed = try_push(message)) {
                        position = pushed;
                        break;
                    }
                    // 环满：先出队摘掉最旧的一条，再重试。出队位置是原子的，生产者做
                    // 这一次出队与工作线程出队互不冲突。多生产者下重试期间可能被别的
                    // 生产者再抢占位，于是一轮里驱逐多条——每条都单独记下来，
                    // 保持「每丢一条就上报一次」的既有口径。
                    if (auto victim = try_pop()) {
                        result.result = Admission::Outcome::overran;
                        result.add_lost(victim->second.take_text());
                    }
                }
                break;
            case AdmissionPolicy::discard_new:
                if (auto pushed = try_push(message)) {
                    position = pushed;
                } else {
                    result.result = Admission::Outcome::discarded;
                    result.add_lost(message.take_text());
                }
                break;
        }
    }

#if defined(YLOG_ASYNC_DIAGNOSTICS)
    // 口径：从 admit 入口到「入队成功 / 被拒绝 / 被丢弃」的整段耗时（含 CAS 重试与
    // 满队列等待），而不是某一把锁的占用。被拒绝与丢弃的准入同样计入。
    {
        auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::steady_clock::now() - admit_start)
                           .count();
        diag_admit_ns_.fetch_add(static_cast<std::uint64_t>(elapsed), std::memory_order_relaxed);
        if (elapsed > 1000) {
            diag_admit_slow_.fetch_add(1, std::memory_order_relaxed);
        }
    }
#endif

    if (position && flush_on_arrival) {
        // 罕见路径（flush_on 默认为 Off）：在屏障锁里登记目标。
        auto lock = std::lock_guard{mutex_};
        if (flush_target_ == 0) {
            flush_target_ = *position + 1;
        } else {
            deferred_flush_target_ = std::max(deferred_flush_target_, *position + 1);
        }
    }

    auto remaining = inflight_.fetch_sub(1, std::memory_order_seq_cst);
    if (remaining == 1 && stopping_.load(std::memory_order_seq_cst)) {
        // 最后一个在途入队结束且已停机：叫醒工作线程重新评估退出条件，否则它可能
        // 永远等在一个「在途计数已归零」的就绪条件上。与其它通知一样必须在锁内发出：
        // 工作线程的「谓词为假 → 尚未挂起」之间收不到锁外通知（会丢唤醒、卡住 join）。
        auto lock = std::lock_guard{mutex_};
        cv_ready_.notify_all();
    }
    // 只有工作线程确实在等时才通知。通知必须在锁内发出：条件变量的「判空 → 进入
    // 等待」是持锁完成的，锁外的通知可能落在这两步之间而丢失（实测会挂死）。
    // 锁外先做一次 seq_cst 预判，避免每条消息都去抢屏障锁；预判为假时，工作线程
    // 随后的判空一定能看到这次发布（发布也是 seq_cst），因此不会睡死。
    //
    // 标志表示「工作线程正在睡」，由工作线程醒来后清零，生产者只读不清：否则多个
    // 生产者会把令牌耗光，而队首那条尚未发布时工作线程看不到后面已发布的条目，
    // 最后一个发布者又不再通知，导致睡死。
    if (position && worker_waiting_.load(std::memory_order_seq_cst)) {
        auto lock = std::lock_guard{mutex_};
        if (worker_waiting_.load(std::memory_order_relaxed)) {
            if constexpr (diagnostics_enabled) {
                diag_wakeups_.fetch_add(1, std::memory_order_relaxed);
            }
            cv_ready_.notify_one();
        }
    }
    return result;
}

inline auto QueueBarrier::next_work(std::vector<OwnedMessage>& batch) -> Work {
    for (;;) {
        // 结算上一批的投递结果，并取本批的条数上限：屏障锁每批只取一次。
        auto boundary = std::size_t{0};
        auto limit = max_batch;
        {
            auto lock = std::lock_guard{mutex_};
            if (pending_delivered_ != 0) {
                processed_sequence_ = pending_delivered_;
                pending_delivered_ = 0;
            }
            boundary = earliest_boundary_locked();
            if (boundary != 0 && processed_sequence_ >= boundary) {
                return Work{.next = Work::Kind::flush, .target = boundary};
            }
            if (boundary != 0) {
                // 本批不越过最早待结算边界：flush 才紧跟触发它那一条之后。
                auto head = dequeue_pos_.load(std::memory_order_acquire);
                limit = boundary > head ? std::min(max_batch, boundary - head) : 0;
            }
        }

        // 锁外取批。
#if defined(YLOG_ASYNC_DIAGNOSTICS)
        auto pop_start = std::chrono::steady_clock::now();
#endif
        auto last = std::size_t{0};
        auto count = std::size_t{0};
        while (count < limit) {
            auto item = try_pop();
            if (!item) {
                break;
            }
            last = item->first;
            batch.push_back(std::move(item->second));
            ++count;
        }

        if (count != 0) {
            {
                // 本批的水位先记账，退出锁后再由调用方真正写出；下一次 next_work
                // 入口才会把它提升为 processed_sequence_，flush 因此不会提前返回。
                auto lock = std::lock_guard{mutex_};
                pending_delivered_ = last + 1;
                // 空出的槽位叫醒等待的生产者，但只在积压明显下降时叫：批次变小之后，
                // 每批一次 notify_all 会让一批生产者反复醒来又堵回去。
                if (reserved() <= producer_wake_below_) {
                    cv_space_.notify_all();
                }
            }
            if constexpr (diagnostics_enabled) {
                diag_batches_.fetch_add(1, std::memory_order_relaxed);
                diag_delivered_.fetch_add(count, std::memory_order_relaxed);
            }
#if defined(YLOG_ASYNC_DIAGNOSTICS)
            diag_pop_ns_.fetch_add(
                static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - pop_start)
                        .count()),
                std::memory_order_relaxed);
            diag_pop_count_.fetch_add(1, std::memory_order_relaxed);
#endif
            return Work{.next = Work::Kind::deliver};
        }

        // 队列为空且没有可投递的消息。若仍有残留目标，先落盘把它们结清，
        // 避免等待者饿死——队列已空，不会再有新的写入需要这次 flush 覆盖。
        if (boundary != 0) {
            return Work{.next = Work::Kind::flush, .target = boundary};
        }

        auto lock = std::unique_lock{mutex_};
        // 停机：先等在途入队全部结束，再回到外层排空它们可能刚发布的消息。
        // 这里只等 inflight 归零、不要求环为空——否则会一边持锁空转一边和收尾生产者
        // 抢这把锁。最后一个入队者归零时会通知，因此这里可以真睡。
        if (stopping_.load(std::memory_order_seq_cst)) {
            cv_ready_.wait(lock, [this] {
                return inflight_.load(std::memory_order_seq_cst) == 0;
            });
            if (empty()) {
                // 收尾与 flush() 并发时，可能刚有调用方在「上一轮判边界」之后登记了
                // 目标：此时不能直接退出，否则 await_barrier 永远等不到结算。
                if (earliest_boundary_locked() != 0) {
                    continue;
                }
                worker_finished_ = true;
                lock.unlock();
                // 唤醒可能仍卡在容量上或屏障上的调用方，让它们走停止分支而不是继续睡。
                cv_space_.notify_all();
                cv_ready_.notify_all();
                cv_flushed_.notify_all();
                return Work{.next = Work::Kind::finished};
            }
            continue;  // 停机窗口里仍有消息入队：回去把它排空
        }
        // 置位后才入睡；生产者在锁内看到标志才通知，工作线程醒来后清零。
        // 标志与「判空 → 进入等待」都在锁内完成，锁内通知保证不会丢唤醒。
        // 这两处赋值用 relaxed：它们不参与「配对」，锁内写的顺序由互斥量保证。
        // 生产者预判读到旧值时，靠「发布 seq_cst + 判空 seq_cst」兜底，不会睡死。
        worker_waiting_.store(true, std::memory_order_relaxed);
        cv_ready_.wait(lock, [this] {
            return has_readable() || !flush_requests_.empty() || flush_target_ != 0 ||
                   stopping_.load(std::memory_order_seq_cst);
        });
        worker_waiting_.store(false, std::memory_order_relaxed);
    }
}

inline auto QueueBarrier::note_flushed(std::size_t target) -> void {
    std::lock_guard lock(mutex_);
    // 这次 sink flush 发生在 processed_sequence_ 之前的所有写入之后（worker 是唯一
    // 写者），所以它同时结算了所有小于等于该水位的请求。
    flushed_sequence_ = std::max({flushed_sequence_, target, processed_sequence_});
    flush_requests_.erase(flush_requests_.begin(),
                          flush_requests_.upper_bound(flushed_sequence_));
    // 当前 flush_on 目标结清后，把冻结期间合并的下一轮目标提升上来；若它也已
    // 被这次 flush 覆盖，继续提升（或清空），不重复刷写。
    while (flush_target_ != 0 && flush_target_ <= flushed_sequence_) {
        flush_target_ = deferred_flush_target_;
        deferred_flush_target_ = 0;
    }
    cv_flushed_.notify_all();
}

inline auto QueueBarrier::arm_barrier() -> BarrierRequest {
    std::lock_guard lock(mutex_);
    // 位置即序号：目标就是「已分配到的最大位置 + 1」，与入队是否已发布无关——
    // 工作线程按位置顺序出队，因此目标之内的消息一定会在它之前被结算。
    auto target = enqueue_pos_.load(std::memory_order_acquire);
    if (worker_finished_) {
        // 工作线程已退出，没人会把 sink 推进到目标：调用方自己落盘。
        return BarrierRequest{.next = BarrierRequest::Kind::worker_gone, .target = target};
    }
    if (flushed_sequence_ >= target) {
        return BarrierRequest{.next = BarrierRequest::Kind::satisfied, .target = target};
    }
    flush_requests_.insert(target);
    cv_ready_.notify_one();
    return BarrierRequest{.next = BarrierRequest::Kind::wait, .target = target};
}

inline auto QueueBarrier::await_barrier(std::size_t target) -> void {
    std::unique_lock lock(mutex_);
    // 谓词而不是计数：arm 与 await 之间目标可能已被结算，此时立即返回。
    cv_flushed_.wait(lock, [this, target] { return flushed_sequence_ >= target; });
}

inline auto QueueBarrier::begin_stop() -> void {
    {
        std::lock_guard lock(mutex_);
        // seq_cst：停机判据与生产者的 stopping_ 读构成 store-buffer 形态的两半，
        // 任一侧降级都可能让两个读都拿到旧值（见 ADR-0014「内存序」）。
        stopping_.store(true, std::memory_order_seq_cst);
    }
    cv_ready_.notify_all();
    cv_space_.notify_all();
}

}  // namespace detail
}  // namespace ylog
