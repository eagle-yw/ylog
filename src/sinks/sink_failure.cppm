// 内置 sink 的热路径失败上报：抑制规则只在这里实现。
// 实现分区、不导出名字：策略与上报器都只服务模块内的 sink 实现。
module ylog:sink.failure;

import std;
import :sink;
import :detail.errors;

namespace ylog {

namespace detail {

// latch：同一次故障 episode 只上报一次，成功一次后由调用方复位。
// every：每次失败都上报（默认 handler 另有频率限制，两者互补）。
enum class failure_policy {
    latch,
    every,
};

// 唯一的失败上报出口。持有 handler 副本与构造期选定的策略；
// 调用方只负责在成功时 reset()，不必各自维护锁存状态。
class failure_reporter {
public:
    failure_reporter(ErrorHandler handler, failure_policy policy)
        : handler_(std::move(handler)),
          policy_(policy) {}

    auto report(std::string_view message) -> void {
        if (policy_ == failure_policy::latch && !latch_.enter_failure()) {
            return;
        }
        ylog::detail::errors::safe_err_handler(handler_, message);
    }

    // 一次成功之后复位锁存；every 策略下无状态。
    auto reset() -> void {
        if (policy_ == failure_policy::latch) {
            latch_.reset();
        }
    }

private:
    ErrorHandler handler_;
    failure_policy policy_;
    ylog::detail::errors::failure_latch latch_;
};

}  // namespace detail

}  // namespace ylog
