// 三个文件 sink 共用的 target：当前路径、流、轮转顺序、失败策略与重试。
// 实现分区、不导出名字：策略与 target 都只服务模块内的文件 sink。
module ylog:sink.file.target;

import std;
import :sink;
import :sink.failure;
import :sink.file.lifecycle;

namespace ylog {

namespace detail {

// 轮转后要打开的目标。truncate_on_open 由策略决定（大小轮转要看活动文件是否还在原位）。
struct rotation_plan {
    std::filesystem::path next_path;
    bool truncate_on_open{false};
};

// file target 的打开配置：三个文件 sink 都以同一组字段构造 target，
// 打包成一个结构，避免 7 个位置参数在三个调用点各自排布。
struct file_target_config {
    std::string_view sink_name;
    std::filesystem::path path;
    bool truncate{false};
    config_failure on_config_failure{};
    ErrorHandler handler{};
    failure_policy policy{failure_policy::latch};
};

// 不轮转的策略：FileSink 用。
struct no_rotation {
    auto should_rotate(std::size_t) const -> bool { return false; }
    auto prepare_rotation() const -> rotation_plan { return {}; }
    auto on_opened(const rotation_plan&) const -> void {}
    auto on_written(std::size_t) const -> void {}
};

// file target 的策略协议（编译期注入，无 std::function 与虚调用）：
//   should_rotate(incoming)   写这一行之前是否轮转
//   prepare_rotation()        旧流已关闭、新流未打开时执行设备动作并给出目标
//   on_opened(plan)           新流打开成功后提交策略状态
//   on_written(bytes)         写成功后推进计数 / 触发保留清理
//
// 用 concept 表达而不是在构造函数体里 static_assert：违反协议时，报错落在
// file_target 的模板参数上，而不是一个「实例化到一半才发现」的函数体里。
template <typename T>
concept RotationStrategy = requires(T& strategy, std::size_t incoming, const rotation_plan& plan) {
    { strategy.should_rotate(incoming) } -> std::same_as<bool>;
    { strategy.prepare_rotation() } -> std::same_as<rotation_plan>;
    strategy.on_opened(plan);
    strategy.on_written(incoming);
};

class file_target_base {
protected:
    explicit file_target_base(file_target_config config)
        : stream_(file_stream::open(config.sink_name,
                                    config.path,
                                    config.truncate,
                                    config.on_config_failure,
                                    std::move(config.handler),
                                    config.policy)) {}

public:
    file_target_base(const file_target_base&) = delete ("target 独占输出流，不可拷贝");
    auto operator=(const file_target_base&)
        -> file_target_base& = delete ("target 独占输出流，不可拷贝赋值");
    file_target_base(file_target_base&&) noexcept = default;
    auto operator=(file_target_base&&) noexcept -> file_target_base& = default;
    ~file_target_base() = default;

    // 轮转的固定顺序：flush（忽略结果）→ close → 策略动作 → reopen。
    // reopen 失败只上报并返回，下一次写入会再次 should_rotate，重试与提交顺序同源。
    template <RotationStrategy Strategy>
    auto rotate(Strategy& strategy) -> void {
        stream_.flush("flush before rotate");
        stream_.close();
        auto plan = strategy.prepare_rotation();
        if (!stream_.reopen(plan.next_path, plan.truncate_on_open, "open after rotate")) {
            return;
        }
        strategy.on_opened(plan);
    }

    auto stream() -> file_stream& { return stream_; }

private:
    file_stream stream_;
};

template <RotationStrategy Strategy>
class file_target final : private file_target_base {
public:
    file_target(file_target_config config, Strategy strategy)
        : file_target_base(std::move(config)),
          strategy_(std::move(strategy)) {}

    auto write(std::string_view line) -> void {
        if (strategy_.should_rotate(line.size())) {
            this->rotate(strategy_);
        }
        if (!this->stream().write(line)) {
            return;
        }
        strategy_.on_written(line.size());
    }

    auto flush() -> void { this->stream().flush(); }

    // 构造期显式轮转（rotate_on_open）。与写入路径共用同一条顺序。
    auto rotate_now() -> void { this->rotate(strategy_); }

    // 供 sink 在移动后重绑策略里的状态指针。
    auto strategy() -> Strategy& { return strategy_; }

private:
    Strategy strategy_;
};

}  // namespace detail

}  // namespace ylog
