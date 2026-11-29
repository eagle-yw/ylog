// 实现分区（不带 export）：只由 ylog:clock 的工厂使用。
module ylog:clock.user;

import std;
import :clock.types;

namespace ylog::detail {

// 用户时钟：把 UserClockSource 给出的纳秒时间戳换算成墙钟。
// 持有引用而不是拷贝：时钟源的取值可能随测试推进而变化。
// 调用方必须保证源比本对象（进而比 logger）活得久；这里不延长其生命周期。
class UserClock final : public TimestampClock {
public:
    explicit UserClock(UserClockSource& source)
        : source_(source) {}

    auto now() -> Timestamp override {
        auto nanoseconds = static_cast<std::int64_t>(source_.now());
        return Timestamp::from_wall_clock(std::chrono::system_clock::time_point{
            std::chrono::duration_cast<std::chrono::system_clock::duration>(
                std::chrono::nanoseconds{nanoseconds})});
    }

private:
    UserClockSource& source_;
};

}  // namespace ylog::detail
