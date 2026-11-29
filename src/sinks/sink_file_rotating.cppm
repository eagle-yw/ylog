export module ylog:sink.file.rotating;

import std;
import :sink;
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

}  // namespace detail

export class RotatingFileSink {
public:
    explicit RotatingFileSink(RotatingFileConfig config)
        : config_(detail::validate_rotating_config(std::move(config))),
          stream_(detail::file_stream::open(detail::rotating_sink_name,
                                            config_.filename,
                                            config_.truncate_on_open,
                                            detail::fail_rotating_config,
                                            config_.err_handler,
                                            detail::failure_policy::every)),
          current_size_(detail::file_size_or_zero(config_.filename)) {
        if (config_.rotate_on_open && current_size_ > config_.max_size) {
            rotate_();
        }
    }

    RotatingFileSink(const RotatingFileSink&) = delete;
    auto operator=(const RotatingFileSink&) -> RotatingFileSink& = delete;
    RotatingFileSink(RotatingFileSink&&) noexcept = default;
    auto operator=(RotatingFileSink&&) noexcept -> RotatingFileSink& = default;
    ~RotatingFileSink() = default;

    auto write(std::string_view line) -> void {
        if (current_size_ + line.size() > config_.max_size) {
            rotate_();
        }
        if (!stream_.write(line)) {
            return;
        }
        current_size_ += line.size();
    }

    auto flush() -> void { stream_.flush(); }

private:
    auto rotate_() -> void {
        stream_.flush("flush before rotate");
        stream_.close();

        // max_files == 0：没有备份可留，主动截断活动文件是独立语义。
        if (config_.max_files == 0) {
            stream_.reopen(config_.filename, true, "reopen after rotate");
            current_size_ = 0;
            return;
        }

        for (std::size_t index = config_.max_files; index > 0; --index) {
            auto source = index == 1 ? std::filesystem::path(config_.filename)
                                     : detail::backup_path(config_.filename, index - 1);
            auto target = detail::backup_path(config_.filename, index);
            auto error = std::error_code{};
            if (index == config_.max_files) {
                std::filesystem::remove(target, error);
                if (error) {
                    detail::report_io_failure(detail::rotating_sink_name, config_.err_handler,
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
                detail::report_io_failure(detail::rotating_sink_name, config_.err_handler,
                                          "rotate rename", target, error.message());
                error.clear();
            }
        }

        // 活动文件改名失败时它仍在原位。用截断模式重开会清空这段没能轮转的历史日志，
        // 因此按它是否还在原位选择模式：还在就追加，已移走才从空文件写起。
        auto active_exists = detail::path_exists(config_.filename);
        stream_.reopen(config_.filename, !active_exists, "reopen after rotate");
        current_size_ =
            active_exists ? detail::file_size_or_zero(config_.filename) : std::size_t{0};
    }

    RotatingFileConfig config_;
    detail::file_stream stream_;
    std::size_t current_size_{0};
};

}  // namespace ylog
