// 实现分区（不带 export）：只由 ylog:clock 的工厂使用。
module ylog:clock.system;

import std;
import :clock.types;

namespace ylog::detail {

// 系统时钟：每次 now() 直接取 system_clock::now()。
// 前端开销中等（vDSO 调用，约 16 ns），但精度最高，也没有校准与重同步。
class SystemClock final : public TimestampClock {
public:
    auto now() -> Timestamp override {
        return Timestamp::from_wall_clock(std::chrono::system_clock::now());
    }
};

}  // namespace ylog::detail
