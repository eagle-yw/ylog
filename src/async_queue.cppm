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
enum class admission_policy {
    block,
    overrun_oldest,
    discard_new,
};

// 一次入队的后果。丢失条目的文本从 OwnedMessage 移出，上报因此可以留在锁外：
// 覆盖是被覆盖的那条，丢弃与拒绝是来件本身。入队成功时为空。
struct admission {
    enum class outcome {
        enqueued,
        overran,
        discarded,
        rejected,
    };

    outcome result = outcome::enqueued;
    std::string lost;
};

// 工作线程的下一步：唯一判定「该投递、该落盘、还是该退出」的地方。
// deliver 只交出一批消息的「最后一条序号」——消息本身由调用方提供的缓冲承接，
// 这样每批只分配一次、也不在锁内销毁上一批；flush 带出待结算的目标。
// 两种后续动作都在锁外进行，完成后分别用 note_delivered / note_flushed 回报。
struct work {
    enum class kind {
        deliver,
        flush,
        finished,
    };

    kind next = kind::finished;
    std::size_t last_sequence = 0;  // deliver：本批最后一条的序号
    std::size_t target = 0;         // flush：待结算的落盘目标
};

// flush() 的入口判定：目标之内已全部落盘、工作线程还在、或工作线程已退出。
struct barrier_request {
    enum class kind {
        satisfied,
        wait,
        worker_gone,
    };

    kind next = kind::satisfied;
    std::size_t target = 0;
};

// 有界队列与 Flush 屏障的 owner。三条转换规则都在这里：入队（谁进来、满了怎么办）、
// 屏障（等什么、什么时候结清）、停止（排空到哪为止）。
//
// 接口的每个出口都把「需要调用方在锁外做的事」交出去：投递消息、落盘、上报。
// 锁内不做 sink I/O，也不调 ErrorHandler（ADR-0003）。见 ADR-0003 的机制追加一节。
class QueueBarrier {
public:
    QueueBarrier(std::size_t capacity, admission_policy policy)
        : capacity_(capacity),
          policy_(policy) {
        assert(capacity_ > 0);
    }

    QueueBarrier(const QueueBarrier&) = delete;
    auto operator=(const QueueBarrier&) -> QueueBarrier& = delete;
    QueueBarrier(QueueBarrier&&) = delete;
    auto operator=(QueueBarrier&&) -> QueueBarrier& = delete;

    ~QueueBarrier() = default;

    auto capacity() const -> std::size_t { return capacity_; }
    auto policy() const -> admission_policy { return policy_; }

    // 一次出队的上限：把「每条一次锁 + 一次唤醒」摊薄成「每批一次」。
    // 64 是折中——交接成本降到 1/64；flush_on 的落盘仍被屏障目标截断（见 next_work），
    // 不额外推迟；停机排空只多走一趟循环。改动这个值要重跑 bench_async。
    static constexpr std::size_t max_batch{64};

    // 生产者的唯一入口。Block 在内部等空位，另外两种当场决定后果。
    // flush_on_arrival：本条达到 Flush 阈值，入队成功后把屏障目标推到它——
    // 生产者不等落盘、不占槽位，与 flush() 共用同一套结算点。
    auto admit(OwnedMessage message, bool flush_on_arrival) -> admission;

    // 工作线程的唯一判定点。返回 flush 时调用方落盘后须 note_flushed，
    // 返回 deliver 时须把 batch 里的消息全部投递后 note_delivered(最后一条序号)，
    // 返回 finished 时停止完成已记账并唤醒所有等待者。
    // 前置条件：batch 为空，且其容量已由调用方保留（通常 reserve(max_batch)）。
    auto next_work(const std::stop_token& token, std::vector<OwnedMessage>& batch) -> work;
    auto note_delivered(std::size_t last_sequence) -> void;
    auto note_flushed(std::size_t target) -> void;

    // 屏障：arm 决定这次 flush 等什么，await 等它结清。
    auto arm_barrier() -> barrier_request;
    auto await_barrier(std::size_t target) -> void;

    // 测试/诊断接缝：已登记、尚未结算的显式 flush 目标数。不参与热路径，也不构成
    // 稳定接口；用来确定性地观察「请求已登记」。
    auto pending_requests() const -> std::size_t {
        std::lock_guard lock(mutex_);
        return flush_requests_.size();
    }

    // 停机：先在锁内置位，把「要排空的集合」固定在此刻之前已入队的消息，
    // 再唤醒两处等待者，让它们走停止分支而不是继续睡。
    auto begin_stop() -> void;

private:
    struct queued_message {
        OwnedMessage message;
        std::size_t sequence;
    };

    // 调用方持有 mutex_。
    auto push_locked(OwnedMessage message, bool flush_on_arrival) -> void;
    // 调用方必须持有 mutex_。摘掉最旧的一条（OverrunOldest），返回它的文本供上报。
    auto evict_oldest_locked() -> std::string;

    mutable std::mutex mutex_;
    std::condition_variable_any cv_ready_;
    std::condition_variable_any cv_space_;
    std::condition_variable_any cv_flushed_;
    // 队列里只有消息：序号在入队时分配，屏障用它表达「刷到哪一条为止」。
    std::deque<queued_message> queue_;
    std::size_t capacity_;
    admission_policy policy_;
    std::size_t next_sequence_{0};       // 下一个待分配的序号 = 已入队条数
    std::size_t processed_sequence_{0};  // 已投递到的水位：小于它的序号都已结算
    // flush_on 当前这一轮的待结算目标（0 表示无）。目标一旦登记就冻结：后续入队
    // 即使也达阈值，也不能把它继续推高，否则 worker 永远追不上，自动刷写被无限延期。
    std::size_t flush_target_{0};
    // 冻结期间到达的 flush_on 目标合并到这里，等当前目标结清后作为下一轮目标。
    std::size_t deferred_flush_target_{0};
    // 显式 flush() 的待结算目标，按序号升序。与 flush_on 分开：显式请求必须按最早的
    // 目标独立结清，否则会被后续 flush_on 抬高的目标一直拖住。
    std::set<std::size_t> flush_requests_;
    std::size_t flushed_sequence_{0};  // 已确认落盘的水位
    bool stopping_{false};
    bool worker_finished_{false};
};

inline auto QueueBarrier::admit(OwnedMessage message, bool flush_on_arrival) -> admission {
    auto result = admission{};
    {
        std::unique_lock lock(mutex_);
        if (stopping_) {
            result.result = admission::outcome::rejected;
            result.lost = message.take_text();
        } else {
            switch (policy_) {
                case admission_policy::block:
                    // 停止请求也要唤醒等容量的生产者：让它放弃入队，而不是等到
                    // 队列腾出空位——排空期间队列可能永远不空。
                    cv_space_.wait(lock, [this] { return stopping_ || queue_.size() < capacity_; });
                    if (stopping_) {
                        result.result = admission::outcome::rejected;
                        result.lost = message.take_text();
                    } else {
                        push_locked(std::move(message), flush_on_arrival);
                    }
                    break;
                case admission_policy::overrun_oldest:
                    if (queue_.size() >= capacity_) {
                        result.result = admission::outcome::overran;
                        result.lost = evict_oldest_locked();
                    }
                    push_locked(std::move(message), flush_on_arrival);
                    break;
                case admission_policy::discard_new:
                    if (queue_.size() >= capacity_) {
                        result.result = admission::outcome::discarded;
                        result.lost = message.take_text();
                    } else {
                        push_locked(std::move(message), flush_on_arrival);
                    }
                    break;
            }
        }
    }
    // 唤醒放在锁外：worker 被叫醒后要立刻拿这把锁，持锁通知只多一次交接。
    if (result.result == admission::outcome::enqueued ||
        result.result == admission::outcome::overran) {
        cv_ready_.notify_one();
    }
    return result;
}

inline auto QueueBarrier::next_work(const std::stop_token& token,
                                    std::vector<OwnedMessage>& batch) -> work {
    for (;;) {
        std::unique_lock lock(mutex_);
        cv_ready_.wait(lock, token, [this] {
            return !queue_.empty() || !flush_requests_.empty() || flush_target_ != 0;
        });

        // 覆盖只删队首，因此队列里的序号连续；队首之前的序号要么已写出、要么被覆盖
        // 丢失。两者都算结算过，把水位推到队首，屏障才不会被缺口卡住。
        if (!queue_.empty() && queue_.front().sequence > processed_sequence_) {
            processed_sequence_ = queue_.front().sequence;
        }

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
        if (boundary != 0 && processed_sequence_ >= boundary) {
            lock.unlock();
            return work{.next = work::kind::flush, .target = boundary};
        }
        if (!queue_.empty()) {
            // 本批不越过最早待结算边界：flush 才紧跟触发它那一条之后，而不是被整批
            // 推迟。条数按实际队首序号算，覆盖造成的缺口不会让批次越过目标。
            auto count = std::min(queue_.size(), max_batch);
            if (boundary != 0) {
                count = std::min(count, boundary - queue_.front().sequence);
            }

            auto last = std::size_t{0};
            for (auto index = std::size_t{0}; index < count; ++index) {
                last = queue_.front().sequence;
                batch.push_back(std::move(queue_.front().message));
                queue_.pop_front();
            }
            lock.unlock();
            // 空出的槽位一次叫醒所有等待的生产者。逐条 notify_one 是 Block 吞吐被
            // 拖到十万条/秒以下的原因：每条消息一次交接、一次上下文切换。
            if (count > 1) {
                cv_space_.notify_all();
            } else {
                cv_space_.notify_one();
            }
            return work{.next = work::kind::deliver, .last_sequence = last};
        }
        // 走到这里队列为空且没有可投递的消息。正常路径下目标都已被结清（目标总是
        // 入队成功后取刚分配的序号，processed_ 必定追上它）；若仍有残留目标，先落盘
        // 把它们结清，避免等待者饿死——队列已空，不会再有新的写入需要这次 flush 覆盖。
        if (boundary != 0) {
            lock.unlock();
            return work{.next = work::kind::flush, .target = boundary};
        }
        if (!token.stop_requested()) {
            continue;  // 谓词为真却无活可干：回去等下一个转换
        }
        worker_finished_ = true;
        lock.unlock();
        // 唤醒可能仍卡在容量上或屏障上的调用方，让它们走停止分支而不是继续睡。
        cv_space_.notify_all();
        cv_ready_.notify_all();
        cv_flushed_.notify_all();
        return work{.next = work::kind::finished};
    }
}

inline auto QueueBarrier::note_delivered(std::size_t last_sequence) -> void {
    std::lock_guard lock(mutex_);
    // 写入在锁外完成之后才推进：提前推进会让 flush() 在消息没写完时返回。
    // 一批消息的序号连续（FIFO 出队、覆盖只删队首），因此一批只需报一次末尾序号。
    processed_sequence_ = last_sequence + 1;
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

inline auto QueueBarrier::arm_barrier() -> barrier_request {
    std::lock_guard lock(mutex_);
    auto target = next_sequence_;
    if (worker_finished_) {
        // 工作线程已退出，没人会把 sink 推进到目标：调用方自己落盘。
        return barrier_request{.next = barrier_request::kind::worker_gone, .target = target};
    }
    if (flushed_sequence_ >= target) {
        return barrier_request{.next = barrier_request::kind::satisfied, .target = target};
    }
    flush_requests_.insert(target);
    cv_ready_.notify_one();
    return barrier_request{.next = barrier_request::kind::wait, .target = target};
}

inline auto QueueBarrier::await_barrier(std::size_t target) -> void {
    std::unique_lock lock(mutex_);
    // 谓词而不是计数：arm 与 await 之间目标可能已被结算，此时立即返回。
    cv_flushed_.wait(lock, [this, target] { return flushed_sequence_ >= target; });
}

inline auto QueueBarrier::begin_stop() -> void {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    cv_ready_.notify_all();
    cv_space_.notify_all();
}

inline auto QueueBarrier::push_locked(OwnedMessage message, bool flush_on_arrival) -> void {
    queue_.push_back(queued_message{std::move(message), next_sequence_++});
    if (flush_on_arrival) {
        // Flush 阈值折算成一次屏障请求：生产者不等落盘，也不占队列槽位。
        // 当前目标冻结；后续触发只登记到下一轮，避免目标被持续推高而永不结算。
        if (flush_target_ == 0) {
            flush_target_ = next_sequence_;
        } else {
            deferred_flush_target_ = std::max(deferred_flush_target_, next_sequence_);
        }
    }
    // 不变量：队列里只有消息，长度受容量约束，flush 不占用队列空间。
    assert(queue_.size() <= capacity_);
}

inline auto QueueBarrier::evict_oldest_locked() -> std::string {
    auto text = queue_.front().message.take_text();
    queue_.pop_front();
    return text;
}

}  // namespace detail
}  // namespace ylog
