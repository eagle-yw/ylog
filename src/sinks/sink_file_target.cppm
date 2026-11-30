// 三个文件 sink 共用的 target：当前路径、流、轮转顺序、失败策略与重试。
// 实现分区、不导出名字：策略与 target 都只服务模块内的文件 sink。
module ylog:sink.file.target;

import std;
import :sink;
import :sink.failure;
import :sink.file.lifecycle;

namespace ylog {

namespace detail {

// 一次轮转决策的全部结果。写前判据与「旧流关闭之后的设备动作」仍然是两步——
// 中间必须关流才能改名——但两步之间只传这一个值，策略不再持有「刚才那次判断」
// 的隐式状态（旧实现的 pending_now / pending_existed 就是这份隐式状态）。
struct rotation_plan {
    std::filesystem::path next_path;
    bool truncate_on_open{false};
    // 决策时刻。按日轮转据此推算下一边界；其余策略忽略。
    std::chrono::system_clock::time_point decided_at{};
    // 决策时目标文件是否已经存在。按日轮转据此决定要不要记入本进程创建的文件；
    // 其余策略忽略。
    bool existed{false};
};

// 策略的设备动作失败出口：由 target 提供，策略因此不携带 handler 副本。
// 它与 write / flush / reopen 的失败走同一个 failure_reporter，latch / every 的
// 覆盖范围是整个 sink，而不是「流失败」或「文件系统失败」各自一半。
class rotation_exit {
public:
    explicit rotation_exit(file_stream& stream) : stream_(stream) {}

    auto report(std::string_view operation,
                const std::filesystem::path& path,
                std::string_view reason) -> void {
        stream_.report(operation, path, reason);
    }

private:
    file_stream& stream_;
};

// file target 的构造配置：三个文件 sink 都以同一组字段构造 target。
// 首个流的路径与截断模式归策略（initial_plan 交出），这里只剩失败出口与失败策略，
// 因此配置期与热路径各一个 handler，不再有第三、第四份副本。
struct file_target_config {
    std::string_view sink_name;
    // 构造期打开后，若策略的当前状态已越过触发条件就立刻轮转一次。
    bool rotate_on_open{false};
    config_failure on_config_failure{};
    ErrorHandler handler{};
    failure_policy policy{failure_policy::latch};
};

// 不轮转的策略：FileSink 用。只记住首个目标，此后永不轮转。
struct no_rotation {
    std::filesystem::path path;
    bool truncate{false};

    auto initial_plan() const -> rotation_plan {
        return {.next_path = path, .truncate_on_open = truncate};
    }
    auto decide(std::size_t) const -> std::optional<rotation_plan> { return std::nullopt; }
    auto prepare_rotation(rotation_plan plan, rotation_exit&) const -> rotation_plan {
        return plan;
    }
    auto on_opened(const rotation_plan&) const -> void {}
    auto on_written(std::size_t, rotation_exit&) const -> void {}
};

// file target 的策略协议（编译期注入，无 std::function 与虚调用）：
//   initial_plan()                构造期首个流的打开目标（路径 + 截断模式）
//   decide(incoming)              写这一行之前是否轮转，并一次给出转到哪里
//   prepare_rotation(plan, exit)  旧流已关闭、新流未打开时执行设备动作，给出最终 plan
//   on_opened(plan)               新流打开成功后提交策略状态（构造期的第一次也走它）
//   on_written(bytes, exit)       写成功后推进计数 / 触发保留清理
//
// 「要不要轮转」与「下一个路径」由 decide 一次给出：调用方不必按固定顺序先问一个
// 再问另一个，策略因此也没有「上一次判断」这类隐式状态。构造期的 rotate_on_open
// 就是「0 字节的写前判断」——当前状态是否已经越线——走的仍是同一个 decide。
//
// 用 concept 表达而不是在构造函数体里 static_assert：违反协议时，报错落在
// file_target 的模板参数上，而不是一个「实例化到一半才发现」的函数体里。
template <typename T>
concept RotationStrategy =
    requires(T& strategy, std::size_t incoming, rotation_plan plan, rotation_exit& exit) {
        { strategy.initial_plan() } -> std::same_as<rotation_plan>;
        { strategy.decide(incoming) } -> std::same_as<std::optional<rotation_plan>>;
        { strategy.prepare_rotation(plan, exit) } -> std::same_as<rotation_plan>;
        strategy.on_opened(plan);
        strategy.on_written(incoming, exit);
    };

// 一条打开、写入与轮转的顺序，加上策略本身。策略按值持有状态：
// 移动 = default，不存在「指向兄弟成员的指针」与随之而来的重绑责任。
template <RotationStrategy Strategy>
class file_target final {
public:
    file_target(file_target_config config, Strategy strategy)
        : strategy_(std::move(strategy)),
          initial_(strategy_.initial_plan()),
          stream_(file_stream::open(config.sink_name,
                                    initial_.next_path,
                                    initial_.truncate_on_open,
                                    config.on_config_failure,
                                    std::move(config.handler),
                                    config.policy)) {
        // 打开成功后只在一处提交「打开了什么」：策略钩子与构造函数不再各写一遍。
        strategy_.on_opened(initial_);
        if (config.rotate_on_open) {
            // 判据与写入路径同一个 decide：0 字节的「写前判断」就是「当前状态是否已越线」，
            // 不需要一个跳过判据的强制入口。
            if (auto plan = strategy_.decide(0)) {
                rotate(*plan);
            }
        }
    }

    file_target(const file_target&) = delete ("target 独占输出流，不可拷贝");
    auto operator=(const file_target&) -> file_target& = delete ("target 独占输出流，不可拷贝赋值");
    file_target(file_target&&) noexcept = default;
    auto operator=(file_target&&) noexcept -> file_target& = default;
    ~file_target() = default;

    auto write(std::string_view line) -> void {
        if (auto plan = strategy_.decide(line.size())) {
            rotate(*plan);
        }
        if (!stream_.write(line)) {
            return;
        }
        auto exit = rotation_exit{stream_};
        strategy_.on_written(line.size(), exit);
    }

    auto flush() -> void { stream_.flush(); }

private:
    // 轮转的固定顺序：flush（忽略结果）→ close → 策略动作 → reopen。
    // reopen 失败只上报并返回，下一次写入会再次 decide，重试与提交顺序同源。
    auto rotate(rotation_plan plan) -> void {
        stream_.flush("flush before rotate");
        stream_.close();
        auto exit = rotation_exit{stream_};
        auto final_plan = strategy_.prepare_rotation(plan, exit);
        if (!stream_.reopen(final_plan.next_path, final_plan.truncate_on_open,
                            "open after rotate")) {
            return;
        }
        strategy_.on_opened(final_plan);
    }

    Strategy strategy_;
    rotation_plan initial_;
    file_stream stream_;
};

}  // namespace detail

}  // namespace ylog
