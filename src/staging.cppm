module;

// assert 是宏，`import std;` 带不进来。
#include <cassert>

// 消息生产的唯一前导：级别门之后，两条 log() 都走 produce()，只差 adapter。
// 实现分区、不导出任何名字；本分区同时拥有两个 adapter 与两块线程局部缓冲，
// 因此是「一个 deep module，两个 adapter」的唯一归宿。
//
// 重入契约（整仓唯一陈述点）：两条路径的文本缓冲都是线程局部的。同一线程在
// formatter、err_handler 或 CallbackSink 回调里再次记录日志会覆盖同一块缓冲，
// 因此不受支持。AnySink 的 scratch 缓冲同样遵循这条约定。
module ylog:staging;

import std;
import :level;
import :message;
import :clock.types;

namespace ylog {

namespace detail {

// 生产端协议：两条路径共有，produce 只需要这一个动作。
template <typename T>
concept StagingSource = requires(T& staging,
                                 Level level,
                                 std::string_view name,
                                 SourceLocation location,
                                 TimestampClock& clock) {
    { staging.attach(level, name, location, clock) } -> std::same_as<void>;
};

// 借用型 adapter 的消费面：同步 sink 直接消费只读视图，随后归还状态。
template <typename T>
concept BorrowedStaging = StagingSource<T> && requires(T& staging) {
    { staging.view() } -> std::same_as<const Message&>;
    { staging.reclaim() } -> std::same_as<void>;
};

// 拥有型 adapter 的消费面：入队需要的是拥有型对象本身，没有 view / reclaim。
template <typename T>
concept OwnedStaging = StagingSource<T> && requires(T& staging) {
    { staging.owned() } -> std::same_as<OwnedMessage&>;
};

// 窗口写入的消费面：payload 缓冲按「常驻窗口」交出可写指针，commit() 记录本次消息
// 的有效长度。窗口大小等于缓冲的常驻 size，因此稳态每条不零填充。
// 它就是 produce 真正要求的全部动作——static_assert 断言的必须是这一个。
template <typename T>
concept WindowedStaging = StagingSource<T> && requires(T& staging, std::size_t size) {
    { staging.window() } -> std::same_as<std::span<char>>;
    { staging.grow(size) } -> std::same_as<std::span<char>>;
    { staging.commit(size) } -> std::same_as<void>;
};

// 同步路径的 payload 暂存：格式化结果直接写进它，Message 只持视图，
// 因此预热后每条消息不再为文本分配。
//
// 必须与 :sink 的 scratch_buffer 分开：AnySink 在自己的 scratch 里格式化整行，
// 若共用同一块缓冲，它会在读取 message.formatted() 之前先 clear 掉 payload。
//
// 刻意不写成 inline：Logger::log 是导出模板，inline 的 thread_local 会把
// __cxa_thread_atexit 守卫编进每个实例化它的 TU；调用方若先 include <cxxabi.h>
// （gtest 就是这样），会与导入的声明冲突。这里只在模块内定义一次。
auto payload_text() -> owned_text& {
    thread_local owned_text text;
    return text;
}

// 借用型 adapter：同步路径。sink 在本次调用内消费完视图，缓冲不转移所有权。
// 窗口协议本身由 owned_text 实现，这里只负责「借哪一块」与视图的存活期。
class borrowed_staging {
public:
    borrowed_staging() : text_(payload_text()) {}
    borrowed_staging(const borrowed_staging&) = delete ("adapter 借用线程局部缓冲，不可拷贝");
    auto operator=(const borrowed_staging&)
        -> borrowed_staging& = delete ("adapter 借用线程局部缓冲，不可拷贝赋值");

    auto window() -> std::span<char> { return text_.window(min_payload_window); }

    auto grow(std::size_t needed) -> std::span<char> { return text_.grow(needed); }

    auto commit(std::size_t used) -> void { text_.commit(used); }

    // 同步路径的取时推迟到 formatter：时间戳在这里只是「待取」状态，消息随本次
    // 调用一起消费，因此时钟的存活期由调用栈保证。
    auto attach(Level level, std::string_view name, SourceLocation location, TimestampClock& clock)
        -> void {
        message_.emplace(level, name, location, text_.view(), Timestamp{}, &clock);
    }

    // 视图按引用交出：Message 只在本 adapter 里存活到 reclaim()，sink 在同一次调用内消费。
    auto view() const -> const Message& {
        assert(message_);
        return *message_;
    }

    auto reclaim() -> void { message_.reset(); }

private:
    owned_text& text_;
    std::optional<Message> message_;
};

// 异步路径的文本 staging：跨调用保留容量，format_to 直接追加，入队时与槽位互换。
auto staging_message() -> OwnedMessage& {
    thread_local OwnedMessage message;
    return message;
}

// 拥有型 adapter：异步路径。文本与元信息写进线程局部的 OwnedMessage，
// 入队时由队列与槽位互换缓冲；窗口协议与同步路径是同一个 owned_text。
class owned_staging {
public:
    owned_staging() : message_(staging_message()) {}
    owned_staging(const owned_staging&) = delete ("adapter 借用线程局部缓冲，不可拷贝");
    auto operator=(const owned_staging&)
        -> owned_staging& = delete ("adapter 借用线程局部缓冲，不可拷贝赋值");

    auto window() -> std::span<char> { return message_.window(min_payload_window); }

    auto grow(std::size_t needed) -> std::span<char> { return message_.grow(needed); }

    auto commit(std::size_t used) -> void { message_.commit(used); }

    // 异步路径在生产者线程取时：消息可能晚于生产者很久才投递，取时点必须在入队之前。
    auto attach(Level level, std::string_view name, SourceLocation location, TimestampClock& clock)
        -> void {
        message_.attach(level, name, location, clock);
    }

    // 容量回收就是队列的缓冲互换，入队需要拥有型对象本身。
    auto owned() -> OwnedMessage& { return message_; }

private:
    OwnedMessage& message_;
};

// 唯一的生产前导：门之后由调用方决定投递方式。
//
// 两条路径都走「窗口 + format_to_n」：指针写入避免 back_insert_iterator 的逐字符
// push_back（实测约 12 ns/条）。窗口装不下时 format_to_n 报告所需长度，扩容后重跑
// 一次——**因此超长消息首次出现时 formatter 会被调用两次**。这是性能优化换来的
// 调用方可见语义，契约写在公开的 Logger::log / AsyncLogger::log 注释里，而不只住在
// 这个不可见分区：有副作用的 formatter 只会在这类消息上表现不同。
template <WindowedStaging S, typename... Args>
auto produce(S& staging,
             Level level,
             std::string_view name,
             SourceLocation location,
             TimestampClock& clock,
             std::format_string<Args...> format,
             Args&&... args) -> void {
    auto window = staging.window();
    auto result =
        std::format_to_n(window.data(), window.size(), format, std::forward<Args>(args)...);
    // result.size 是 format_to_n 的 iter_difference_t（有符号），window.size() 是无符号；
    // 直接比较会触发 -Wsign-compare，cmp_greater 在混合符号下给出与「>」一致的结果。
    if (std::cmp_greater(result.size, window.size())) {
        window = staging.grow(result.size);
        result =
            std::format_to_n(window.data(), window.size(), format, std::forward<Args>(args)...);
    }
    staging.commit(result.size);
    staging.attach(level, name, location, clock);
}

}  // namespace detail

// produce 要求的是窗口三动作；两个 adapter 都必须满足它。各自的消费面（view /
// reclaim 与 owned）另外断言，因为它们才决定 produce 之后拿到什么。
static_assert(detail::WindowedStaging<detail::borrowed_staging>);
static_assert(detail::WindowedStaging<detail::owned_staging>);
static_assert(detail::BorrowedStaging<detail::borrowed_staging>);
static_assert(detail::OwnedStaging<detail::owned_staging>);

}  // namespace ylog
