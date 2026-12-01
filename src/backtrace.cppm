// 回溯：把最近若干条记录留成拥有型副本，供 BasicLogger::dump_backtrace() 在调用线程重放。
// 这是实现分区，不导出任何名字——公开面只有 BasicLogger 上的三个方法。
//
// 对上契约（`logger.base → backtrace` 那条边的 interface，就是这个形状）：
// `enable(capacity)` / `disable()` / `dump(callback)` 三个动作，别的一个都不给。
// 不提供 size / peek / 遍历 / 取单条：环的内部形状不外泄，公开面因此长不出第二条取数
// 路径，也不会出现「基类顺手读一下环」这类让它重新变宽的需求。新增能力请先问
// 「这是不是第四个动作」——是的话，先把前三个收窄。
//
// 语义（整仓唯一陈述点）：
// - 条目就是拥有型消息（detail::OwnedMessage::assign）：文本、来源字符串、MDC 快照、
//   线程 id 与时间戳都在捕获点复制，因此 dump 看到的是捕获当时的状态，而不是 dump 时
//   调用线程的线程局部状态。
// - 捕获的是「通过 logger 级别闸门的记录」，与它后来有没有被 sink 级别挡下、有没有在
//   异步队列里被丢弃无关：这里不是第二个 sink，而是记录侧的旁路。
// - 写入环不受 sink 级别过滤；级别与 pattern 只在 dump 时由各 sink 施加。
// - dump 在调用线程同步写 sink：不进异步队列，不与 flush 屏障纠缠，也不自己触发 flush。
//   它与异步 worker 并发写同一批 sink 是安全的（每 sink 一把锁），相对顺序不作保证。
// - 捕获会强制取时（拥有型消息需要时间戳），所以开启回溯后，纯文本 pattern 的惰性取时
//   优化不再生效。这是回溯要准确时间的代价，且只在开启时发生。
module ylog:backtrace;

import std;
import :message;
import :detail.errors;

namespace ylog::detail {

// 固定容量环：捕获点写入、dump 时按捕获顺序重放。
//
// 并发契约：生产者（可多线程）与 dump（任意线程）共用一把锁，但锁只保护环本身。
// 条目不可变（构造后只读），因此 dump 在锁内只取一份 shared_ptr 快照，真正的 sink I/O
// 在锁外进行；捕获侧同样把复制（分配 + 拷贝）留在锁外，锁内只做一次槽位交换。
// dump 因此不会与生产者长时间互斥，也不会因为 formatter 里再次 log() 而自锁。
class backtrace_buffer {
public:
    backtrace_buffer() = default;
    backtrace_buffer(const backtrace_buffer&) = delete ("回溯环独占条目与锁，不可拷贝");
    auto operator=(const backtrace_buffer&)
        -> backtrace_buffer& = delete ("回溯环独占条目与锁，不可拷贝赋值");

    // 开启或改容量：丢弃既有条目。容量为 0 是配置错误（与 queue_capacity 同口径）。
    auto enable(std::size_t capacity) -> void {
        if (capacity == 0) {
            ylog::detail::errors::fail_config<std::invalid_argument>(
                "enable_backtrace 的容量必须大于 0");
        }
        auto lock = std::lock_guard(mutex_);
        slots_.assign(capacity, nullptr);
        next_ = 0;
        size_ = 0;
        enabled_.store(true, std::memory_order_relaxed);
    }

    // 关闭：先落标志再清槽位。并发的 record 在锁内看到空槽位后直接丢弃那一条。
    auto disable() -> void {
        enabled_.store(false, std::memory_order_relaxed);
        // retired 先于作用域声明：lock 先析构、retired 后析构，条目因此在锁外释放。
        auto retired = std::vector<std::shared_ptr<OwnedMessage>>{};
        {
            auto lock = std::lock_guard(mutex_);
            retired.swap(slots_);
            next_ = 0;
            size_ = 0;
        }
    }

    // 热路径唯一的前置判断：false 时不取锁、不分配。
    auto enabled() const -> bool { return enabled_.load(std::memory_order_relaxed); }

    // 捕获一条记录。调用方已经确认 enabled()。
    auto record(const Message& message) -> void {
        // 复制在锁外：多生产者下锁只保护槽位，不承担分配与拷贝的串行化。
        // 回溯是 log() 内的旁路，分配失败只能丢掉这一条——异常不能穿出日志热路径。
        // 但「丢掉」不等于「静默」：与 load_env_levels 同口径，经默认 ErrorHandler
        // 限频上报（静态持有一份窗口，OOM 风暴下每秒也只报一条）。
        auto entry = std::shared_ptr<OwnedMessage>{};
        auto captured = ylog::detail::errors::guard_call(
            [&entry, &message] {
                entry = std::make_shared<OwnedMessage>();
                entry->assign(message);
            },
            [](std::string_view what) {
                static auto report = ylog::detail::errors::make_default_err_handler();
                report(std::format("回溯条目捕获失败，本条记录未进环: {}", what));
            });
        if (!captured) {
            return;
        }
        auto lock = std::lock_guard(mutex_);
        // 标志读到 true 与 disable() 清空槽位之间无法原子化；唯一的不变量是「不写坏环」，
        // 因此这里丢掉这一条，而不是去写空槽位。
        if (slots_.empty()) {
            return;
        }
        slots_[next_] = std::move(entry);
        next_ = next_ + 1 == slots_.size() ? 0 : next_ + 1;
        if (size_ < slots_.size()) {
            ++size_;
        }
    }

    // 按捕获顺序（最旧到最新）重放最近的条目。emit 收到借用视图，只在本次调用内有效；
    // 它在锁外被调用，因此可以安全地写 sink、跑 formatter。
    template <typename Emit>
    auto dump(Emit&& emit) const -> void {
        auto snapshot = std::vector<std::shared_ptr<OwnedMessage>>{};
        {
            auto lock = std::lock_guard(mutex_);
            if (size_ == 0) {
                return;
            }
            snapshot.reserve(size_);
            // 最旧的一条：环里还剩 size_ 条时，它的下标是 next_ 往前数 size_ 个。
            auto first = (next_ + slots_.size() - size_) % slots_.size();
            for (auto index = std::size_t{0}; index < size_; ++index) {
                snapshot.push_back(slots_[(first + index) % slots_.size()]);
            }
        }
        for (const auto& entry : snapshot) {
            std::invoke(emit, entry->view());
        }
    }

private:
    mutable std::mutex mutex_;
    // 槽位只持有 shared_ptr：被覆盖或清空的条目由仍持有快照的 dump 负责释放。
    std::vector<std::shared_ptr<OwnedMessage>> slots_;
    std::size_t next_{0};  // 下一条要写的槽位
    std::size_t size_{0};  // 已填条目数，恒 ≤ slots_.size()
    // 热路径只读它。松弛序足够：读到 true 之后仍要取锁，槽位的可见性由锁的释放/获取
    // 关系保证，标志本身不承载数据。
    std::atomic<bool> enabled_{false};
};

}  // namespace ylog::detail
