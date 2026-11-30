// 两个轮转 sink 共用的文件生命周期：路径拆分、父目录创建、流打开与热路径的
// 写/刷失败上报。实现分区、且不导出任何名字：同一模块的 :sink.file.daily 与
// :sink.file.rotating 能用它，模块外既看不见也命名不了（同 :async.queue）。
//
// 这里只放「一个追加/截断的二进制输出流怎么活」与「失败怎么报」；轮转触发条件、
// 文件命名与保留策略留在各自 sink。
module ylog:sink.file.lifecycle;

import std;
import :sink;
import :sink.failure;
import :detail.errors;

namespace ylog {

namespace detail {

// 文件名拆成「主干 + 扩展名」。前导点是主干的一部分（`.log` 没有扩展名），
// 两种命名规则（`_YYYY-MM-DD` 与 `.N`）都靠它拼目标路径。
inline auto split_stem_and_extension(const std::string& filename)
    -> std::pair<std::string, std::string> {
    auto name = std::filesystem::path(filename).filename().string();
    auto dot = name.find_last_of('.');
    if (dot != std::string::npos && dot > 0 && dot + 1 < name.size()) {
        return {name.substr(0, dot), name.substr(dot)};
    }
    return {name, {}};
}

// 路径存在性：问不出来就算不存在，调用方不需要错误分支。
inline auto path_exists(const std::filesystem::path& path) -> bool {
    auto error = std::error_code{};
    auto result = std::filesystem::exists(path, error);
    return error ? false : result;
}

// 文件大小：问不出来就按 0 处理（首次写入会重新长出来）。
inline auto file_size_or_zero(const std::filesystem::path& path) -> std::size_t {
    auto error = std::error_code{};
    auto size = std::filesystem::file_size(path, error);
    return error ? std::size_t{0} : static_cast<std::size_t>(size);
}

// 热路径失败的唯一文案出口：sink 名 + 操作 + 路径 + 原因。
// 流失败与 sink 自己的文件系统失败（删旧文件、改备份名）共用它。
// handler 有两种来源：文件系统失败按次传入，流失败由 failure_reporter 持有一份副本；
// 两者都不抓 config_ 成员地址，sink 按值移动后不会悬垂。
inline auto format_io_failure(std::string_view sink,
                              std::string_view operation,
                              const std::filesystem::path& path,
                              std::string_view reason) -> std::string {
    return std::format("{} {} failed for '{}': {}", sink, operation, path.string(), reason);
}

inline auto report_io_failure(std::string_view sink,
                              const ErrorHandler& handler,
                              std::string_view operation,
                              const std::filesystem::path& path,
                              std::string_view reason) -> void {
    ylog::detail::errors::safe_err_handler(handler,
                                           format_io_failure(sink, operation, path, reason));
}

inline auto report_io_failure(std::string_view sink,
                              failure_reporter& reporter,
                              std::string_view operation,
                              const std::filesystem::path& path,
                              std::string_view reason) -> void {
    reporter.report(format_io_failure(sink, operation, path, reason));
}

// 配置期失败的出口：各 sink 的 fail_*_config，负责加自己的类型前缀。
using config_failure = void (*)(std::string_view);

// 打开流：递归创建父目录，按 truncate 选 trunc / app，二进制模式。
// 失败经 expected 的错误通道返回而不是抛——配置期与热路径对同一个失败有两种处置。
// 已知偏差（与合并前一致）：父目录建不出来时也报成「打开文件失败」，
// 路径给的是文件而不是父目录。
inline auto try_open_stream(const std::filesystem::path& path, bool truncate)
    -> std::expected<std::ofstream, std::error_code> {
    if (auto parent = path.parent_path(); !parent.empty()) {
        auto error = std::error_code{};
        std::filesystem::create_directories(parent, error);
        if (error) {
            return std::unexpected(error);
        }
    }
    auto mode = std::ios::out | std::ios::binary | (truncate ? std::ios::trunc : std::ios::app);
    auto stream = std::ofstream(path, mode);
    if (!stream.is_open()) {
        return std::unexpected(std::make_error_code(std::errc::io_error));
    }
    return stream;
}

// 一个 sink 的输出流，连同它在上报里的名字。失败策略与 handler 在构造期定型
// （两个轮转 sink 都用 every：每次失败都上报，frequency 由默认 handler 限制）。
class file_stream {
public:
    // 配置期打开：失败交给调用方的配置期出口（各 sink 的 fail_*_config），
    // 打开失败与校验失败因此共用同一个类型前缀，而不是热路径里的 sink 名。
    static auto open(std::string_view sink,
                     const std::filesystem::path& path,
                     bool truncate,
                     config_failure on_config_failure,
                     ErrorHandler handler,
                     failure_policy policy) -> file_stream {
        auto result = file_stream(sink, std::move(handler), policy);
        result.path_ = path;
        auto opened = try_open_stream(path, truncate);
        if (!opened) {
            on_config_failure(
                std::format("failed to open '{}': {}", path.string(), opened.error().message()));
        } else {
            result.stream_ = std::move(*opened);
        }
        return result;
    }

    file_stream(const file_stream&) = delete ("file_stream 独占一条流与失败锁存，不可拷贝");
    auto operator=(const file_stream&)
        -> file_stream& = delete ("file_stream 独占一条流与失败锁存，不可拷贝赋值");
    file_stream(file_stream&&) noexcept = default;
    auto operator=(file_stream&&) noexcept -> file_stream& = default;
    ~file_stream() = default;

    // 热路径重开：失败只上报并返回 false，调用方继续工作（流保持关闭，
    // 下一次写入会再次失败、再次上报）。旧流由调用方先 close()——轮转要在
    // 重开之前完成改名与删文件，顺序不能收进这里。
    auto reopen(const std::filesystem::path& path, bool truncate, std::string_view operation)
        -> bool {
        path_ = path;
        // 失败时不改动 stream_：旧流已由调用方 close()，下面的 clear() 会把它恢复成
        // 「关闭且状态良好」，与重新赋一个空流的结果一致。
        auto opened = try_open_stream(path, truncate);
        if (opened) {
            stream_ = std::move(*opened);
            reporter_.reset();
            return true;
        }
        stream_.clear();
        report_(operation, opened.error().message());
        return false;
    }

    // 写一行；失败时上报并返回 false，调用方据此跳过与写入绑定的后续动作
    // （大小累加、按日保留）。成功不在这里复位锁存：写入成功可能只是进了缓冲，
    // 真正的恢复判据是 flush 成功。
    auto write(std::string_view line) -> bool {
        auto size = static_cast<std::streamsize>(line.size());
        auto written = stream_.rdbuf()->sputn(line.data(), size);
        if (written == size) {
            return true;
        }
        stream_.clear();
        report_("write", "stream error");
        return false;
    }

    // 落盘；失败时上报并返回 false。轮转前的 flush 不看结果：关掉旧文件、
    // 改名、重开这条链要继续走到底。
    auto flush(std::string_view operation = "flush") -> bool {
        stream_.flush();
        if (stream_) {
            reporter_.reset();
            return true;
        }
        stream_.clear();
        report_(operation, "stream error");
        return false;
    }

    auto close() -> void { stream_.close(); }

private:
    file_stream(std::string_view sink, ErrorHandler handler, failure_policy policy)
        : sink_(sink),
          reporter_(std::move(handler), policy) {}

    auto report_(std::string_view operation, std::string_view reason) -> void {
        report_io_failure(sink_, reporter_, operation, path_, reason);
    }

    std::string_view sink_;  // 字面量，指向静态存储
    std::filesystem::path path_;
    std::ofstream stream_;
    failure_reporter reporter_;
};

}  // namespace detail

}  // namespace ylog
