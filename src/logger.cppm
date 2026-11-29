export module ylog:logger;

import std;
import :level;
import :message;
import :sink;
import :logger.base;
import :clock.types;

namespace ylog {

namespace detail {

// 同步路径的 payload 暂存：格式化结果直接写进它，Message 只持视图（ADR-0012），
// 因此预热后每条消息不再为文本分配。
//
// 必须与 :sink 的 scratch_buffer 分开：AnySink 在自己的 scratch 里格式化整行，
// 若共用同一块缓冲，它会在读取 message.formatted() 之前先 clear 掉 payload。
//
// 刻意不写成 inline：Logger::log 是导出模板，inline 的 thread_local 会把
// __cxa_thread_atexit 守卫编进每个实例化它的 TU；调用方若先 include <cxxabi.h>
// （gtest 就是这样），会与导入的声明冲突。这里只在模块内定义一次。
//
// 重入不受支持：sink 的 write 回调或 formatter 在同一线程上再次记录日志（无论
// 哪个 logger）都会覆盖本缓冲，与 :sink 的 scratch_buffer 及 CallbackSink 的
// 既有约定一致。
auto payload_buffer() -> std::string& {
    thread_local std::string buffer;
    return buffer;
}

}  // namespace detail

// 创建期输入：sink 集合在这里定型，之后只可逐 sink 改 pattern，不可增删。
// 集合为空是合法状态，语义等同于丢弃（与 NullSink 一致）。
export struct LoggerConfig {
    std::string name{};
    Level level = Level::Info;
    // 时间戳来源在创建期定型；ClockSpec 在构造时校验「User 必须带源」。
    ClockSpec clock{};
    std::vector<AnySink> sinks{};  // 默认空：零 sink 合法，语义是丢弃
};

// 同步日志组件：log() 在调用线程直接格式化并扇出到 sink。
// 名称、级别、sink 集合与级别便捷方法都在 detail::LoggerBase 里，这里只留差异。
export class Logger : public detail::LoggerBase<Logger> {
public:
    explicit Logger(LoggerConfig config)
        : LoggerBase(std::move(config.name), config.level, std::move(config.sinks), config.clock) {}

    auto flush() -> void { sink_set().flush(); }

    // 核心日志入口。SourceLocation 默认参数在调用点捕获位置。
    // Logger 只负责生成 Message，格式化由各 sink 自己的 formatter 完成。
    template <typename... Args>
    auto log(SourceLocation location,
             Level level,
             std::format_string<Args...> format,
             Args&&... args) -> void {
        if (!should_log(level)) {
            return;
        }
        // 文本写进线程局部缓冲，Message 只借用它：sink 集合同步消费完才返回，
        // 视图不会活过本次调用。
        //
        // 只格式化一次：format_to 直接追加进已清空的缓冲，复用它的容量。
        // 曾用 format_to_n + resize_and_overwrite 的快速路径，但该回调不允许抛异常
        // （用户 formatter 可以抛），且缓冲不足时会第二次调用 formatter——两次长度
        // 不一致会被静默截断。correctness 优先，性能取舍记录在 ADR-0012。
        auto& payload = detail::payload_buffer();
        payload.clear();
        std::format_to(std::back_inserter(payload), format, std::forward<Args>(args)...);
        auto message = Message(level, name(), location, payload, current_time());
        sink_set().write(message);
        // flush_on：同步路径在写出后立刻落盘；flush 失败照常向调用方抛出。
        if (level >= flush_level()) {
            flush();
        }
    }
};

}  // namespace ylog
