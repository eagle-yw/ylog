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

// 策略自己持有的配置：不含 handler——失败出口由 target 提供，避免同一份 handler
// 在 sink 里出现第三、第四份副本。
struct rotating_options {
    std::string filename;
    std::size_t max_size;
    std::size_t max_files;
    bool truncate_on_open;
};

// 大小轮转：阈值按「当前大小 + 本行大小」判断；改名在旧流关闭之后进行。
// 状态（配置与当前大小）是策略的成员，移动策略即完成移动，无需重绑。
struct rotating_strategy {
    rotating_options options;
    std::size_t current_size{0};

    auto initial_plan() const -> rotation_plan {
        return {.next_path = options.filename, .truncate_on_open = options.truncate_on_open};
    }

    auto decide(std::size_t incoming) const -> std::optional<rotation_plan> {
        if (current_size + incoming <= options.max_size) {
            return std::nullopt;
        }
        // max_files == 0：没有备份可留，主动截断活动文件是独立语义，不需要改名。
        return rotation_plan{.next_path = options.filename,
                             .truncate_on_open = options.max_files == 0};
    }

    auto prepare_rotation(rotation_plan plan, rotation_exit& exit) -> rotation_plan {
        if (options.max_files == 0) {
            return plan;
        }

        for (std::size_t index = options.max_files; index > 0; --index) {
            auto source = index == 1 ? std::filesystem::path(options.filename)
                                     : backup_path(options.filename, index - 1);
            auto target = backup_path(options.filename, index);
            auto error = std::error_code{};
            if (index == options.max_files) {
                std::filesystem::remove(target, error);
                if (error) {
                    exit.report("remove oldest backup", target, error.message());
                    error.clear();
                }
            }
            auto exists_error = std::error_code{};
            if (!std::filesystem::exists(source, exists_error)) {
                continue;
            }
            std::filesystem::rename(source, target, error);
            if (error) {
                exit.report("rotate rename", target, error.message());
                error.clear();
            }
        }

        // 活动文件改名失败时它仍在原位。用截断模式重开会清空这段没能轮转的历史日志，
        // 因此按它是否还在原位选择模式：还在就追加，已移走才从空文件写起。
        plan.truncate_on_open = !path_exists(options.filename);
        return plan;
    }

    auto on_opened(const rotation_plan& plan) -> void {
        // 大小在流打开之后测量：truncate_on_open 时旧内容已清空。
        current_size = plan.truncate_on_open ? 0 : file_size_or_zero(plan.next_path);
    }

    auto on_written(std::size_t bytes, rotation_exit&) -> void { current_size += bytes; }
};

inline auto make_rotating_target(RotatingFileConfig config) -> file_target<rotating_strategy> {
    auto validated = validate_rotating_config(std::move(config));
    auto strategy = rotating_strategy{
        .options = rotating_options{.filename = std::move(validated.filename),
                                    .max_size = validated.max_size,
                                    .max_files = validated.max_files,
                                    .truncate_on_open = validated.truncate_on_open}};
    return file_target<rotating_strategy>{file_target_config{
                                              .sink_name = rotating_sink_name,
                                              .rotate_on_open = validated.rotate_on_open,
                                              .on_config_failure = fail_rotating_config,
                                              .handler = std::move(validated.err_handler),
                                              .policy = failure_policy::every,
                                          },
                                          std::move(strategy)};
}

}  // namespace detail

export class RotatingFileSink {
public:
    explicit RotatingFileSink(RotatingFileConfig config)
        : target_(detail::make_rotating_target(std::move(config))) {}

    RotatingFileSink(const RotatingFileSink&) = delete ("sink 独占输出流，不可拷贝");
    auto operator=(const RotatingFileSink&)
        -> RotatingFileSink& = delete ("sink 独占输出流，不可拷贝赋值");

    // 策略按值持有状态，移动即默认移动：没有指向兄弟成员的指针，也没有重绑步骤。
    RotatingFileSink(RotatingFileSink&&) noexcept = default;
    auto operator=(RotatingFileSink&&) noexcept -> RotatingFileSink& = default;
    ~RotatingFileSink() = default;

    auto write(std::string_view line) -> void { target_.write(line); }
    auto flush() -> void { target_.flush(); }

private:
    detail::file_target<detail::rotating_strategy> target_;
};

}  // namespace ylog
