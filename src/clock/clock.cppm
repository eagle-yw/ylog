// 时钟模块的聚合面：把三种时钟实现收在一个入口后面，并提供
// 「Timestamp → 墙钟」的唯一换算点。它是实现分区，只服务模块内部的 Message /
// BasicLogger / formatter / 按日 sink；公开面只有 `:clock.types` 的类型与配置枚举。
module ylog:clock;

import std;
import :clock.types;
import :clock.tsc;
import :clock.system;
import :clock.user;
import :detail.errors;

namespace ylog {

// ylog:clock.types 中声明的公开换算入口。tsc 为零表示捕获时已经换算好
// （System / User / TSC 回退）；真实换算留在本实现分区的 tsc 里。
auto resolve(Timestamp timestamp) noexcept -> std::chrono::system_clock::time_point {
    return timestamp.is_tsc() ? detail::resolve_tsc(timestamp.tsc) : timestamp.value;
}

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

// 给不是 Message 的调用方（按日 sink、formatter 初始化）直接取墙钟。
// TSC 实现只在模块内部可见，这里是唯一的取时入口。
auto now() noexcept -> std::chrono::system_clock::time_point { return resolve(capture()); }

}  // namespace detail
}  // namespace ylog
