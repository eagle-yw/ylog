module;

// assert 是宏，`import std;` 带不进来。
#include <cassert>

export module ylog:clock.types;

import std;
import :detail.errors;

namespace ylog {

// 一次时间戳捕获（ADR-0017）。两种形态互斥：
// - 带原始 TSC：读取时再换算成墙钟；
// - 带墙钟：System / User 时钟，或 TSC 不可用时的回退。
// 形态判断只经 is_tsc()，构造只经 from_tsc() / from_wall_clock()；外部不要直接
// 依赖 tsc 字段的零值约定。
export struct Timestamp {
    std::uint64_t tsc{0};
    std::chrono::system_clock::time_point value{};

    // tsc == 0 是「已带墙钟」的哨兵，所以这里禁止从 0 构造：否则这条时间戳会被
    // is_tsc() 判成墙钟，静默变成 1970。真实 rdtsc 不会给出 0。
    static auto from_tsc(std::uint64_t raw) noexcept -> Timestamp {
        assert(raw != 0 && "Timestamp：0 是墙钟形态的哨兵，不能当作原始 TSC");
        return Timestamp{.tsc = raw};
    }

    static auto from_wall_clock(std::chrono::system_clock::time_point time) noexcept -> Timestamp {
        return Timestamp{.value = time};
    }

    auto is_tsc() const noexcept -> bool { return tsc != 0; }
};

// 把一次捕获换算成墙钟。公开声明在这里、定义在模块内部的 ylog:clock：
// Message::timestamp() 是导出内联函数，只能引用可达的导出名字，不能直接调用
// 非导出分区里的实现（ADR-0017）。
export auto resolve(Timestamp timestamp) noexcept -> std::chrono::system_clock::time_point;

// 内置时钟类型。日志组件按此选择时钟源，见 `LoggerConfig::clock`（`ClockSpec`）。
export enum class ClockSourceType {
    Tsc,     // 默认：前端只读 TSC，读取方换算
    System,  // 前端直接取 system_clock::now()
    User,    // 由 UserClockSource 提供纳秒时间戳
};

// 用户时钟源：返回 Unix 纪元以来的纳秒数。仿真测试、日志回放用它伪造时间。
// 实现必须自身线程安全——同步 logger 在调用线程取值，异步 logger 在生产者线程取值。
export class UserClockSource {
public:
    virtual ~UserClockSource() = default;
    virtual auto now() -> std::uint64_t = 0;
};

// 配置面上的时钟选择：类型与用户源总是一起出现。
// 「User 必须同时给出源」在构造时校验，配置结构体与 LoggerBase 不再各带一对字段、
// 各自漏检；默认值就是 TSC 时钟。
//
// 生命周期：`user` 只借用不拥有，指向的源必须比使用它的 logger 活得久——logger
// 可能在工作线程（异步路径）持续调用 `now()`，源析构后再取时就是悬垂访问。
export class ClockSpec {
public:
    ClockSpec() = default;

    explicit ClockSpec(ClockSourceType source, UserClockSource* user = nullptr)
        : source_(source),
          user_(user) {
        if (source_ == ClockSourceType::User && user_ == nullptr) {
            ylog_detail_errors::fail_config<std::invalid_argument>(
                "ClockSourceType::User 需要提供 UserClockSource");
        }
    }

    auto source() const -> ClockSourceType { return source_; }
    auto user() const -> UserClockSource* { return user_; }

private:
    ClockSourceType source_ = ClockSourceType::Tsc;
    UserClockSource* user_ = nullptr;
};

// 所有时钟源实现的统一接口：`now()` 要么给原始 TSC，要么给已经换算好的墙钟。
// 具体实现在 `src/clock/` 下按类型分文件，由 `ylog:clock` 的工厂创建。
export class TimestampClock {
public:
    virtual ~TimestampClock() = default;
    virtual auto now() -> Timestamp = 0;
};

}  // namespace ylog
