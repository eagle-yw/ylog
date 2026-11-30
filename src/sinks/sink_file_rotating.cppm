export module ylog:sink.file.rotating;

import std;
import :sink;
import :sink.failure;
import :sink.file.target;
import :sink.file.lifecycle;
import :detail.errors;

namespace ylog {

namespace detail {

// 热路径上报文案里的 sink 名（如 "rotating file sink write failed for ..."）。
// 配置期前缀是另一套文本，由下面的 fail_rotating_config 给出类型名 "RotatingFileSink"。
inline constexpr std::string_view rotating_sink_name{"rotating file sink"};

inline auto fail_rotating_config(std::string_view reason) -> void {
    ylog::detail::errors::fail_config(std::format("RotatingFileSink: {}", reason));
}

inline auto backup_path(const std::string& filename, std::size_t index) -> std::filesystem::path {
    auto path = std::filesystem::path(filename);
    auto [stem, extension] = split_stem_and_extension(filename);
    return path.parent_path() / std::format("{}.{}{}", stem, index, extension);
}

}  // namespace detail

export struct RotatingFileConfig {
    std::string filename;
    std::size_t max_size{10 * 1024 * 1024};
    std::size_t max_files{7};
    bool rotate_on_open{false};
    bool truncate_on_open{false};
    ErrorHandler err_handler{ylog::detail::errors::make_default_err_handler()};
};

namespace detail {

inline auto validate_rotating_config(RotatingFileConfig config) -> RotatingFileConfig {
    if (config.max_size == 0) {
        fail_rotating_config("max_size must be greater than 0");
    }
    if (config.max_files > 200000) {
        fail_rotating_config(std::format("max_files must be <= 200000 (got {})", config.max_files));
    }
    return config;
}

// file target 的策略状态：大小是策略唯一的私有状态。
struct rotating_state {
    RotatingFileConfig config;
    std::size_t current_size{0};
};

// 大小轮转：阈值按「当前大小 + 本行大小」判断；改名在旧流关闭之后进行。
struct rotating_strategy {
    rotating_state* state;

    auto should_rotate(std::size_t incoming) const -> bool {
        return state->current_size + incoming > state->config.max_size;
    }

    auto prepare_rotation() -> rotation_plan {
        auto& config = state->config;
        // max_files == 0：没有备份可留，主动截断活动文件是独立语义。
        if (config.max_files == 0) {
            return {config.filename, true};
        }

        for (std::size_t index = config.max_files; index > 0; --index) {
            auto source = index == 1 ? std::filesystem::path(config.filename)
                                     : backup_path(config.filename, index - 1);
            auto target = backup_path(config.filename, index);
            auto error = std::error_code{};
            if (index == config.max_files) {
                std::filesystem::remove(target, error);
                if (error) {
                    report_io_failure(rotating_sink_name, config.err_handler,
                                      "remove oldest backup", target, error.message());
                    error.clear();
                }
            }
            auto exists_error = std::error_code{};
            if (!std::filesystem::exists(source, exists_error)) {
                continue;
            }
            std::filesystem::rename(source, target, error);
            if (error) {
                report_io_failure(rotating_sink_name, config.err_handler, "rotate rename", target,
                                  error.message());
                error.clear();
            }
        }

        // 活动文件改名失败时它仍在原位。用截断模式重开会清空这段没能轮转的历史日志，
        // 因此按它是否还在原位选择模式：还在就追加，已移走才从空文件写起。
        auto active_exists = path_exists(config.filename);
        return {config.filename, !active_exists};
    }

    auto on_opened(const rotation_plan& plan) -> void {
        state->current_size = plan.truncate_on_open ? 0 : file_size_or_zero(plan.next_path);
    }

    auto on_written(std::size_t bytes) -> void { state->current_size += bytes; }
};

inline auto make_rotating_state(RotatingFileConfig config) -> rotating_state {
    auto state = rotating_state{};
    state.config = validate_rotating_config(std::move(config));
    return state;
}

}  // namespace detail

export class RotatingFileSink {
public:
    explicit RotatingFileSink(RotatingFileConfig config)
        : state_(detail::make_rotating_state(std::move(config))),
          target_(
              detail::file_target_config{
                  .sink_name = detail::rotating_sink_name,
                  .path = state_.config.filename,
                  .truncate = state_.config.truncate_on_open,
                  .on_config_failure = detail::fail_rotating_config,
                  .handler = state_.config.err_handler,
                  .policy = detail::failure_policy::every,
              },
              detail::rotating_strategy{&state_}) {
        // 大小在流打开之后测量：truncate_on_open 时旧内容已清空。
        state_.current_size = detail::file_size_or_zero(state_.config.filename);
        if (state_.config.rotate_on_open && state_.current_size > state_.config.max_size) {
            target_.rotate_now();
        }
    }

    RotatingFileSink(const RotatingFileSink&) =
        delete ("sink 独占输出流，策略持有自身状态地址，不可拷贝");
    auto operator=(const RotatingFileSink&)
        -> RotatingFileSink& = delete ("sink 独占输出流，策略持有自身状态地址，不可拷贝赋值");

    // 策略里保存了 state_ 的地址，移动后必须重绑。
    RotatingFileSink(RotatingFileSink&& other) noexcept
        : state_(std::move(other.state_)),
          target_(std::move(other.target_)) {
        rebind_strategy();
    }

    auto operator=(RotatingFileSink&& other) noexcept -> RotatingFileSink& {
        if (this != &other) {
            state_ = std::move(other.state_);
            target_ = std::move(other.target_);
            rebind_strategy();
        }
        return *this;
    }

    ~RotatingFileSink() = default;

    auto write(std::string_view line) -> void { target_.write(line); }
    auto flush() -> void { target_.flush(); }

private:
    auto rebind_strategy() -> void { target_.strategy().state = &state_; }

    detail::rotating_state state_;
    detail::file_target<detail::rotating_strategy> target_;
};

}  // namespace ylog
