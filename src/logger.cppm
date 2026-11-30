export module ylog:logger;

import std;
import :level;
import :message;
import :sink;
import :staging;
import :logger.base;
import :clock.types;

namespace ylog {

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
// 名称、级别、sink 集合与级别便捷方法都在公开基类 BasicLogger 里，这里只留差异。
export class Logger : public BasicLogger<Logger> {
public:
    explicit Logger(LoggerConfig config)
        : BasicLogger(std::move(config.name), config.level, std::move(config.sinks), config.clock) {
    }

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
        // 文本写进线程局部 payload，Message 只借用它：sink 集合同步消费完才返回，
        // 视图不会活过本次调用。重入契约见 :staging。
        auto staging = detail::borrowed_staging{};
        // 所有 sink 的 formatter 都不读时间戳时（如 pattern "%v"）跳过取时；
        // 元信息仍带着零值 Timestamp，但没有任何字段会用到它。
        auto needs_timestamp = sink_set().needs_timestamp();
        detail::produce(
            staging, level, name(), location,
            [this, needs_timestamp] { return needs_timestamp ? current_time() : Timestamp{}; },
            format, std::forward<Args>(args)...);
        sink_set().write(staging.view());
        staging.reclaim();
        // flush_on：同步路径在写出后立刻落盘；flush 失败照常向调用方抛出。
        if (level >= flush_level()) {
            flush();
        }
    }
};

}  // namespace ylog
