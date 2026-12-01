// 时钟模块的聚合面：把三种时钟实现收在一个入口后面，按配置创建时钟。
// 它是实现分区，只服务模块内部的创建期分派（BasicLogger 构造时选一次源）；
// 公开面只有 `:clock.types` 的类型与配置枚举，取时与换算在 `:clock.now`。
module ylog:clock;

import std;
import :clock.types;
import :clock.tsc;
import :clock.system;
import :clock.user;
import :detail.errors;

namespace ylog {

namespace detail {

// 按配置创建时钟。User 与源的配对已由 ClockSpec 在配置面校验，这里只做类型分派。
auto make_clock(ClockSpec spec) -> std::unique_ptr<TimestampClock> {
    switch (spec.source()) {
        case ClockSourceType::Tsc:
            return std::make_unique<TscClock>();
        case ClockSourceType::System:
            return std::make_unique<SystemClock>();
        case ClockSourceType::User:
            return std::make_unique<UserClock>(*spec.user());
    }
    // fail_config 只会抛异常或终止，从不返回；这里显式声明控制流终止，
    // 不再留一个永远不会走到的 return nullptr。
    ylog::detail::errors::fail_config<std::invalid_argument>("未知的 ClockSourceType");
    std::unreachable();
}

}  // namespace detail
}  // namespace ylog
