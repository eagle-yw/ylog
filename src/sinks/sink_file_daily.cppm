export module ylog:sink.file.daily;

import std;
import :sink;
import :sink.failure;
import :sink.file.target;
import :sink.file.lifecycle;
import :clock.now;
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

// 策略自己持有的配置：不含 handler——失败出口由 target 提供。
struct daily_options {
    std::string filename;
    std::size_t max_files;
    bool truncate_on_open;
    std::function<std::chrono::system_clock::time_point()> clock;
};

// 按日轮转：写前比较本进程时钟与边界；新文件打开成功后才提交路径与边界。
//
// 旧实现在 should_rotate() 里把「现在几点」暂存给 prepare_rotation()，于是两者只能
// 按固定顺序调用；任何绕过 should_rotate 的轮转入口都会按 epoch 取文件名。
// 现在「是否轮转」与「目标路径」由 decide 一次给出，决策时刻随 rotation_plan 一起
// 交到 on_opened，调用顺序因此不再隐含在成员里。
struct daily_strategy {
    daily_options options;
    std::chrono::system_clock::time_point next_rotation{};
    // 本进程创建的文件（保留记账）。启动前就存在的文件不属于本次进程，不计入。
    // 带默认成员初始化器（与 next_rotation 同一口径）：聚合初始化只点 options 时，
    // 这里才不会触发 -Wmissing-field-initializers（CI 以 -Werror 构建）。
    std::vector<std::filesystem::path> created_files{};

    auto initial_plan() -> rotation_plan {
        auto now = options.clock();
        auto path = daily_path(options.filename, now);
        return rotation_plan{.next_path = path,
                             .truncate_on_open = options.truncate_on_open,
                             .decided_at = now,
                             .existed = path_exists(path)};
    }

    auto decide(std::size_t) -> std::optional<rotation_plan> {
        auto now = options.clock();
        if (now < next_rotation) {
            return std::nullopt;
        }
        auto path = daily_path(options.filename, now);
        return rotation_plan{.next_path = path,
                             .truncate_on_open = options.truncate_on_open,
                             .decided_at = now,
                             .existed = path_exists(path)};
    }

    // 按日轮转没有设备动作：改名/删除都在保留清理里，路径由 decide 一次算出。
    auto prepare_rotation(rotation_plan plan, rotation_exit&) -> rotation_plan { return plan; }

    auto on_opened(const rotation_plan& plan) -> void {
        // 打开成功才提交：失败时保持旧状态，下一次写入会再次 decide 并重试。
        next_rotation = next_midnight(plan.decided_at);
        if (!plan.existed) {
            created_files.push_back(plan.next_path);
        }
    }

    auto on_written(std::size_t, rotation_exit& exit) -> void { apply_retention(exit); }

    auto apply_retention(rotation_exit& exit) -> void {
        if (options.max_files == 0) {
            return;
        }
        while (created_files.size() > options.max_files) {
            auto victim = created_files.front();
            created_files.erase(created_files.begin());
            auto error = std::error_code{};
            std::filesystem::remove(victim, error);
            if (error) {
                exit.report("remove old daily file", victim, error.message());
            }
        }
    }
};

inline auto make_daily_target(DailyFileConfig config) -> file_target<daily_strategy> {
    auto validated = validate_daily_config(std::move(config));
    auto strategy =
        daily_strategy{.options = daily_options{.filename = std::move(validated.filename),
                                                .max_files = validated.max_files,
                                                .truncate_on_open = validated.truncate_on_open,
                                                .clock = std::move(validated.clock)}};
    return file_target<daily_strategy>{file_target_config{
                                           .sink_name = daily_sink_name,
                                           .on_config_failure = fail_daily_config,
                                           .handler = std::move(validated.err_handler),
                                           .policy = failure_policy::every,
                                       },
                                       std::move(strategy)};
}

}  // namespace detail

export class DailyFileSink {
public:
    explicit DailyFileSink(DailyFileConfig config)
        : target_(detail::make_daily_target(std::move(config))) {}

    DailyFileSink(const DailyFileSink&) = delete ("sink 独占输出流，不可拷贝");
    auto operator=(const DailyFileSink&)
        -> DailyFileSink& = delete ("sink 独占输出流，不可拷贝赋值");

    // 策略按值持有状态，移动即默认移动：没有指向兄弟成员的指针，也没有重绑步骤。
    DailyFileSink(DailyFileSink&&) noexcept = default;
    auto operator=(DailyFileSink&&) noexcept -> DailyFileSink& = default;
    ~DailyFileSink() = default;

    auto write(std::string_view line) -> void { target_.write(line); }
    auto flush() -> void { target_.flush(); }

private:
    detail::file_target<detail::daily_strategy> target_;
};

}  // namespace ylog
