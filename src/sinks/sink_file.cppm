export module ylog:sink.file;

import std;
import :sink;
import :sink.failure;
import :sink.file.target;
import :detail.errors;

namespace ylog {

namespace detail {

inline auto fail_file_config(std::string_view reason) -> void {
    ylog::detail::errors::fail_config(std::format("FileSink: {}", reason));
}

}  // namespace detail

// 单个文件的配置。默认追加写，truncate_on_open 打开时清空已有内容。
export struct FileConfig {
    std::string filename;
    bool truncate_on_open{false};
    ErrorHandler err_handler{ylog::detail::errors::make_default_err_handler()};
};

namespace detail {

inline auto validate_file_config(FileConfig config) -> FileConfig {
    if (config.filename.empty()) {
        fail_file_config("filename must not be empty");
    }
    return config;
}

// 校验后的 FileConfig 转成「策略 + target 配置」：FileSink 只提供「不轮转」策略，
// 失败策略固定 latch；路径与截断模式归策略，target 只留失败出口。
inline auto make_file_target(FileConfig config) -> file_target<no_rotation> {
    auto validated = validate_file_config(std::move(config));
    return file_target<no_rotation>{
        file_target_config{
            .sink_name = "file sink",
            .on_config_failure = fail_file_config,
            .handler = std::move(validated.err_handler),
            .policy = failure_policy::latch,
        },
        no_rotation{.path = std::move(validated.filename), .truncate = validated.truncate_on_open}};
}

}  // namespace detail

// 输出到文件。与轮转 / 按日共用 file_target：父目录创建、失败策略与打开顺序都只有一份。
// 本 sink 只提供「不轮转」策略。
export class FileSink {
public:
    // 便捷构造：等价于只给文件名的 FileConfig（追加写）。
    explicit FileSink(std::string_view filename)
        : FileSink(FileConfig{.filename = std::string(filename)}) {}

    explicit FileSink(FileConfig config) : target_(detail::make_file_target(std::move(config))) {}

    FileSink(const FileSink&) = delete ("FileSink 独占一条输出流，不可拷贝");
    auto operator=(const FileSink&) -> FileSink& = delete ("FileSink 独占一条输出流，不可拷贝赋值");
    FileSink(FileSink&&) noexcept = default;
    auto operator=(FileSink&&) noexcept -> FileSink& = default;
    ~FileSink() = default;

    auto write(std::string_view line) -> void { target_.write(line); }
    auto flush() -> void { target_.flush(); }

private:
    detail::file_target<detail::no_rotation> target_;
};

}  // namespace ylog
