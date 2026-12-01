export module ylog:logger;

import std;
import :level;
import :message;
import :sink;
import :staging;
import :logger.base;
import :clock.types;

namespace ylog {

// 创建期输入：sink 集合在这里定型，之后只可逐 sink 改 pattern 与级别，不可增删。
// 集合为空是合法状态，语义等同于丢弃（与 NullSink 一致）。
export struct LoggerConfig {
    std::string name{};
    Level level = Level::Info;
    // 时间戳来源在创建期定型；ClockSpec 在构造时校验「User 必须带源」。
    ClockSpec clock{};
    std::vector<AnySink> sinks{};  // 默认空：零 sink 合法，语义是丢弃
};

// 同步日志组件：log() 在调用线程直接格式化并扇出到 sink。
// 名称、级别、sink 集合与级别便捷方法都在公开基类 BasicLogger 里，这里只留差异。
export class Logger : public BasicLogger<Logger> {
public:
    explicit Logger(LoggerConfig config)
        : BasicLogger(std::move(config.name), config.level, std::move(config.sinks), config.clock) {
    }

    auto flush() -> void { sink_set().flush(); }

    // 核心日志入口。SourceLocation 默认参数在调用点捕获位置。
    // Logger 只负责生成 Message，格式化由各 sink 自己的 formatter 完成。
    //
    // 公开契约（与实现一致，不在不可见分区里）：用户提供的 std::formatter::format
    // 对**短消息**恰好执行一次，对**超过初始窗口（256 字节）的消息首次出现**执行两次
    // ——先按窗口截断测量所需长度，扩容后重跑一次。因此 formatter 必须无副作用。
    // 取时是惰性的：只有真正读时间戳的 formatter 才会触发一次时钟读取。
    template <typename... Args>
    auto log(SourceLocation location,
             Level level,
             std::format_string<Args...> format,
             Args&&... args) -> void {
        if (!should_log(level)) {
            return;
        }
        // 文本写进线程局部 payload，Message 只借用它：sink 集合同步消费完才返回，
        // 视图不会活过本次调用。重入契约见 :staging。
        auto staging = detail::borrowed_staging{};
        detail::produce(staging, level, name(), location, *current_clock(), format,
                        std::forward<Args>(args)...);
        // 回溯条目在 sink 写出之前捕获：被 sink 级别挡下的记录同样进环。
        record_backtrace(staging.view());
        sink_set().write(staging.view());
        staging.reclaim();
        // flush_on：同步路径在写出后立刻落盘；flush 失败照常向调用方抛出。
        if (flush_request(level)) {
            flush();
        }
    }
};

}  // namespace ylog
