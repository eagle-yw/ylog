export module ylog:sink.file.daily;

import std;
import :sink;
import :sink.failure;
import :sink.file.target;
import :sink.file.lifecycle;
import :clock;
import :detail.errors;
import :detail.platform;

namespace ylog {

namespace detail {

// 热路径上报文案里的 sink 名（如 "daily file sink write failed for ..."）。
// 配置期前缀是另一套文本，由下面的 fail_daily_config 给出类型名 "DailyFileSink"。
inline constexpr std::string_view daily_sink_name{"daily file sink"};

inline auto fail_daily_config(std::string_view reason) -> void {
    ylog::detail::errors::fail_config(std::format("DailyFileSink: {}", reason));
}

inline auto daily_path(const std::string& filename, std::chrono::system_clock::time_point now)
    -> std::filesystem::path {
    auto path = std::filesystem::path(filename);
    auto [stem, extension] = split_stem_and_extension(filename);
    auto value = ylog::detail::platform::localtime(std::chrono::system_clock::to_time_t(now));
    auto date =
        std::format("{:04d}-{:02d}-{:02d}", value.tm_year + 1900, value.tm_mon + 1, value.tm_mday);
    return path.parent_path() / std::format("{}_{}{}", stem, date, extension);
}

inline auto next_midnight(std::chrono::system_clock::time_point now)
    -> std::chrono::system_clock::time_point {
    auto value = ylog::detail::platform::localtime(std::chrono::system_clock::to_time_t(now));
    value.tm_hour = 0;
    value.tm_min = 0;
    value.tm_sec = 0;
    value.tm_isdst = -1;
    auto candidate = std::chrono::system_clock::from_time_t(std::mktime(&value));
    if (candidate <= now) {
        auto next = value;
        next.tm_mday += 1;
        next.tm_isdst = -1;
        candidate = std::chrono::system_clock::from_time_t(std::mktime(&next));
    }
    return candidate;
}

}  // namespace detail

// 默认取时工厂：导出类型的默认成员初始化器不能写 detail 限定名，
// 与 `default_error_handler()` 同一模式——把 detail 名字收进公开函数体里。
export auto default_daily_clock() -> std::function<std::chrono::system_clock::time_point()> {
    return ylog::detail::now;
}

export struct DailyFileConfig {
    std::string filename;
    std::size_t max_files{7};
    bool truncate_on_open{false};
    ErrorHandler err_handler{ylog::detail::errors::make_default_err_handler()};
    std::function<std::chrono::system_clock::time_point()> clock{default_daily_clock()};
};

namespace detail {

inline auto validate_daily_config(DailyFileConfig config) -> DailyFileConfig {
    if (config.max_files > 200000) {
        fail_daily_config(std::format("max_files must be <= 200000 (got {})", config.max_files));
    }
    if (!config.clock) {
        fail_daily_config("clock must be callable");
    }
    return config;
}

// file target 的策略状态：构造期首个流的路径、下次边界与本进程创建的文件（保留记账）。
// initial_path 只在构造时用来打开首个流；轮转后的路径由 rotation_plan 交给 target。
struct daily_state {
    DailyFileConfig config;
    std::filesystem::path initial_path;
    std::chrono::system_clock::time_point next_rotation{};
    std::vector<std::filesystem::path> created_files;
};

// 按日轮转：写前比较本进程时钟与边界；新文件打开成功后才提交路径与边界。
struct daily_strategy {
    daily_state* state;
    std::chrono::system_clock::time_point pending_now{};
    bool pending_existed{false};

    auto should_rotate(std::size_t) -> bool {
        pending_now = state->config.clock();
        return pending_now >= state->next_rotation;
    }

    auto prepare_rotation() -> rotation_plan {
        auto next_path = daily_path(state->config.filename, pending_now);
        pending_existed = path_exists(next_path);
        return {next_path, state->config.truncate_on_open};
    }

    auto on_opened(const rotation_plan& plan) -> void {
        // 打开成功才提交：失败时保持旧状态，下一次写入会再次尝试。
        state->next_rotation = next_midnight(pending_now);
        if (!pending_existed) {
            state->created_files.push_back(plan.next_path);
        }
    }

    auto on_written(std::size_t) -> void { apply_retention(); }

    auto apply_retention() -> void {
        if (state->config.max_files == 0) {
            return;
        }
        while (state->created_files.size() > state->config.max_files) {
            auto victim = state->created_files.front();
            state->created_files.erase(state->created_files.begin());
            auto error = std::error_code{};
            std::filesystem::remove(victim, error);
            if (error) {
                report_io_failure(daily_sink_name, state->config.err_handler,
                                  "remove old daily file", victim, error.message());
            }
        }
    }
};

inline auto make_daily_state(DailyFileConfig config) -> daily_state {
    auto state = daily_state{};
    state.config = validate_daily_config(std::move(config));
    // 与重构前一致：构造期取两次时钟（首个流的路径与下次边界各一次）。
    state.initial_path = daily_path(state.config.filename, state.config.clock());
    state.next_rotation = next_midnight(state.config.clock());
    if (!path_exists(state.initial_path)) {
        state.created_files.push_back(state.initial_path);
    }
    return state;
}

}  // namespace detail

export class DailyFileSink {
public:
    explicit DailyFileSink(DailyFileConfig config)
        : state_(detail::make_daily_state(std::move(config))),
          target_(
              detail::file_target_config{
                  .sink_name = detail::daily_sink_name,
                  .path = state_.initial_path,
                  .truncate = state_.config.truncate_on_open,
                  .on_config_failure = detail::fail_daily_config,
                  .handler = state_.config.err_handler,
                  .policy = detail::failure_policy::every,
              },
              detail::daily_strategy{&state_}) {}

    DailyFileSink(const DailyFileSink&) =
        delete ("sink 独占输出流，策略持有自身状态地址，不可拷贝");
    auto operator=(const DailyFileSink&)
        -> DailyFileSink& = delete ("sink 独占输出流，策略持有自身状态地址，不可拷贝赋值");

    // 策略里保存了 state_ 的地址，移动后必须重绑。
    DailyFileSink(DailyFileSink&& other) noexcept
        : state_(std::move(other.state_)),
          target_(std::move(other.target_)) {
        rebind_strategy();
    }

    auto operator=(DailyFileSink&& other) noexcept -> DailyFileSink& {
        if (this != &other) {
            state_ = std::move(other.state_);
            target_ = std::move(other.target_);
            rebind_strategy();
        }
        return *this;
    }

    ~DailyFileSink() = default;

    auto write(std::string_view line) -> void { target_.write(line); }
    auto flush() -> void { target_.flush(); }

private:
    auto rebind_strategy() -> void { target_.strategy().state = &state_; }

    detail::daily_state state_;
    detail::file_target<detail::daily_strategy> target_;
};

}  // namespace ylog
