module;

// assert 是宏，`import std;` 带不进来。
#include <cassert>

// 消息生产的唯一前导：级别门之后，两条 log() 都走 produce()，只差 adapter。
// 实现分区、不导出任何名字；:logger 与 :async 各自构造自己的 adapter。
//
// 重入契约（整仓唯一陈述点）：三条路径的文本缓冲都是线程局部的。同一线程在
// formatter、err_handler 或 CallbackSink 回调里再次记录日志会覆盖同一块缓冲，
// 因此不受支持。AnySink 的 scratch 缓冲同样遵循这条约定。
module ylog:staging;

import std;
import :level;
import :message;

namespace ylog {

namespace detail {

// Staging 协议：begin 清空并交出文本缓冲；attach 接上元信息；view 交出只读
// Message（只在本次投递期间有效）；reclaim 在投递结束后归还状态。
template <typename T>
concept Staging = requires(T& staging, Level level, std::string_view name,
                           SourceLocation location, Timestamp timestamp) {
    { staging.begin() } -> std::same_as<std::string&>;
    { staging.attach(level, name, location, timestamp) } -> std::same_as<void>;
    { staging.view() } -> std::same_as<Message>;
    { staging.reclaim() } -> std::same_as<void>;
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
auto payload_buffer() -> std::string& {
    thread_local std::string buffer;
    return buffer;
}

// 借用型 adapter：同步路径。sink 在本次调用内消费完视图，缓冲不转移所有权。
class borrowed_staging {
public:
    borrowed_staging() : text_(payload_buffer()) {}
    borrowed_staging(const borrowed_staging&) = delete;
    auto operator=(const borrowed_staging&) -> borrowed_staging& = delete;

    auto begin() -> std::string& {
        text_.clear();
        return text_;
    }

    auto attach(Level level,
                std::string_view name,
                SourceLocation location,
                Timestamp timestamp) -> void {
        message_.emplace(level, name, location, text_, timestamp);
    }

    auto view() const -> Message {
        assert(message_);
        return *message_;
    }

    auto reclaim() -> void { message_.reset(); }

private:
    std::string& text_;
    std::optional<Message> message_;
};

// 唯一的生产前导：门之后由调用方决定投递方式。时间戳在格式化之后取，
// 与两条 log() 拆分前的捕获点一致。
//
// 只格式化一次：format_to 直接追加进已清空的缓冲，复用它的容量。不用
// format_to_n + resize_and_overwrite 的快速路径：该回调不允许抛异常（用户 formatter
// 可以抛），且缓冲不足时会第二次调用 formatter，两次长度不一致会被静默截断。
template <Staging S, typename TimeFn, typename... Args>
auto produce(S& staging,
             Level level,
             std::string_view name,
             SourceLocation location,
             TimeFn&& now,
             std::format_string<Args...> format,
             Args&&... args) -> void {
    auto& text = staging.begin();
    std::format_to(std::back_inserter(text), format, std::forward<Args>(args)...);
    staging.attach(level, name, location, std::invoke(now));
}

}  // namespace detail

}  // namespace ylog
