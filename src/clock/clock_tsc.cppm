// TSC 时钟：前端只读一次 rdtsc（约 7ns），全局维护 TSC → 墙钟映射，
// 读取方（同步路径同线程、异步路径是工作线程）再换算。
//
// 非 x86_64 或 CPU 不支持 invariant TSC 时，capture() 直接返回系统时钟值；调用方
// 不需要区分两种来源——`resolve()` 按 tsc 是否为零判断。
module;

#include <cassert>

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
#define YLOG_TSC_CLOCK 1
#include <cpuid.h>
#include <x86intrin.h>
#endif

// 实现分区（不带 export）：TSC 的平台相关代码与校准状态只服务模块内部。
module ylog:clock.tsc;

import std;
import :clock.types;

namespace ylog::detail {

#if defined(YLOG_TSC_CLOCK)

// __int128 是 GCC/Clang 扩展，-pedantic 下直接用会报错；__extension__ 只关闭这一处诊断。
__extension__ using wide_int = __int128;

inline constexpr auto calibration_window = std::chrono::milliseconds{2};
inline constexpr auto resync_interval = std::chrono::milliseconds{500};
inline constexpr auto fractional_bits = 32u;

inline auto system_now_ns() -> std::int64_t {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

inline auto from_ns(std::int64_t nanoseconds) -> std::chrono::system_clock::time_point {
    return std::chrono::system_clock::time_point{
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::nanoseconds{nanoseconds})};
}

inline auto tsc_supported() -> bool {
    static const auto supported = []() -> bool {
        auto eax = 0u;
        auto ebx = 0u;
        auto ecx = 0u;
        auto edx = 0u;
        // CPUID.1:EDX.TSC（bit 4）表示支持 rdtsc；bit 24 是 TSC-deadline，不是 TSC。
        if (__get_cpuid(1, &eax, &ebx, &ecx, &edx) == 0 || (edx & (1u << 4)) == 0) {
            return false;
        }
        if (__get_cpuid_max(0x80000000u, nullptr) < 0x80000007u) {
            return false;
        }
        if (__get_cpuid(0x80000007u, &eax, &ebx, &ecx, &edx) == 0) {
            return false;
        }
        return (edx & (1u << 8)) != 0;
    }();
    return supported;
}

// 全局映射用 seqlock 发布：奇数为写入中，偶数为稳定快照。
inline std::atomic<std::uint64_t> mapping_sequence{0};
inline std::atomic<std::uint64_t> mapping_base_tsc{0};
inline std::atomic<std::int64_t> mapping_base_ns{0};
inline std::atomic<std::uint64_t> mapping_ratio{0};
inline std::atomic<std::uint64_t> last_resync_tsc{0};
inline std::atomic<std::uint64_t> resync_ticks{0};
inline std::atomic<bool> resyncing{false};
inline std::once_flag calibration_once;

// `mapping_ratio` 同时是「已校准」的发布标志：快路径在 seqlock 外用 acquire 读它，
// 因此这里用 release 写，保证看到非零比值的线程也能看到校准阶段写入的
// `resync_ticks` / `last_resync_tsc`（见 ensure_calibrated 的写入顺序）。
inline auto publish_mapping(std::uint64_t base_tsc, std::int64_t base_ns, std::uint64_t ratio)
    -> void {
    mapping_sequence.fetch_add(1, std::memory_order_acq_rel);  // 奇数：写入中
    mapping_base_tsc.store(base_tsc, std::memory_order_relaxed);
    mapping_base_ns.store(base_ns, std::memory_order_relaxed);
    mapping_ratio.store(ratio, std::memory_order_release);
    mapping_sequence.fetch_add(1, std::memory_order_release);  // 偶数：稳定
}

// 忙等 2ms 测一次比值；只在进程首次换算时间戳时执行。用 steady_clock 计区间，
// 避免 NTP 调整污染比值。
inline auto calibrate_ns_per_tsc() -> std::uint64_t {
    auto start = std::chrono::steady_clock::now();
    auto start_tsc = __rdtsc();
    volatile std::uint64_t sink = 0;
    do {
        for (auto index = 0; index < 256; ++index) {
            sink = sink + __rdtsc();
        }
    } while (std::chrono::steady_clock::now() - start < calibration_window);
    auto end_tsc = __rdtsc();
    auto elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now() - start)
                          .count();
    auto ticks = end_tsc - start_tsc;
    if (elapsed_ns <= 0 || ticks == 0) {
        return 0;
    }
    return (static_cast<std::uint64_t>(elapsed_ns) << fractional_bits) / ticks;
}

inline auto ensure_calibrated() -> std::uint64_t {
    auto ratio = mapping_ratio.load(std::memory_order_acquire);
    if (ratio != 0) {
        return ratio;
    }
    std::call_once(calibration_once, [] {
        if (!tsc_supported()) {
            return;
        }
        auto ratio = calibrate_ns_per_tsc();
        if (ratio == 0) {
            return;
        }
        auto tsc = __rdtsc();
        auto nanoseconds = system_now_ns();
        auto ticks =
            (static_cast<std::uint64_t>(
                 std::chrono::duration_cast<std::chrono::nanoseconds>(resync_interval).count())
             << fractional_bits) /
            ratio;
        // 先写重同步判据、最后发布映射：mapping_ratio 是快路径判断「已校准」的标志，
        // 一旦它对其他线程可见，resync_ticks / last_resync_tsc 必须已经就绪，
        // 否则对方会在 maybe_resync 里读到 0 并试图并发发布映射（seqlock 出现双写者）。
        resync_ticks.store(ticks, std::memory_order_relaxed);
        last_resync_tsc.store(tsc, std::memory_order_relaxed);
        publish_mapping(tsc, nanoseconds, ratio);
    });
    return mapping_ratio.load(std::memory_order_acquire);
}

// 每 500ms 由第一个到达的调用方重同步一次；其余线程继续用旧映射。
//
// 只负责发布新映射，不返回换算结果：新映射的基准点是「当前 tsc ↔ 当前墙钟」，
// 拿它去换算这条消息自己的 tsc 才有意义；把采样时刻的墙钟直接交出去，等于把
// 积压期间产生的时间戳抬到「现在」，同批消息的时间顺序会因此倒挂。
inline auto maybe_resync(std::uint64_t tsc) -> void {
    auto last = last_resync_tsc.load(std::memory_order_relaxed);
    auto ticks = resync_ticks.load(std::memory_order_relaxed);
    auto delta = static_cast<std::int64_t>(tsc - last);
    if (delta < static_cast<std::int64_t>(ticks)) {
        return;
    }
    if (resyncing.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    auto nanoseconds = system_now_ns();
    publish_mapping(tsc, nanoseconds, mapping_ratio.load(std::memory_order_acquire));
    last_resync_tsc.store(tsc, std::memory_order_relaxed);
    resyncing.store(false, std::memory_order_release);
}

// 把 TSC 换算成墙钟。允许 tsc 早于当前基准点（异步消息晚于下次重同步才被格式化）。
inline auto convert(std::uint64_t tsc) -> std::int64_t {
    for (;;) {
        auto sequence = mapping_sequence.load(std::memory_order_acquire);
        if ((sequence & 1u) != 0) {
            continue;
        }
        auto base_tsc = mapping_base_tsc.load(std::memory_order_relaxed);
        auto base_ns = mapping_base_ns.load(std::memory_order_relaxed);
        auto ratio = mapping_ratio.load(std::memory_order_relaxed);
        if (mapping_sequence.load(std::memory_order_acquire) != sequence) {
            continue;
        }
        auto delta = static_cast<std::int64_t>(tsc - base_tsc);
        // 128 位中间量：空闲很久的线程也不会溢出。
        auto offset =
            static_cast<std::int64_t>((static_cast<wide_int>(delta) * ratio) >> fractional_bits);
        return base_ns + offset;
    }
}

#endif  // YLOG_TSC_CLOCK

// 生产者路径：只读一次 TSC，不做换算。TSC 不可用时返回系统时钟。
auto capture() noexcept -> Timestamp {
#if defined(YLOG_TSC_CLOCK)
    if (tsc_supported()) {
        return Timestamp::from_tsc(__rdtsc());
    }
#endif
    return Timestamp::from_wall_clock(std::chrono::system_clock::now());
}

// 读取方路径：把 capture() 的原始 TSC 换算成墙钟。首次调用触发一次 2ms 校准。
// 前提 tsc != 0：零是「已经带墙钟」的标记，由唯一的换算入口 resolve() 截住。
auto resolve_tsc(std::uint64_t tsc) noexcept -> std::chrono::system_clock::time_point {
#if defined(YLOG_TSC_CLOCK)
    assert(tsc != 0);
    auto ratio = ensure_calibrated();
    if (ratio == 0) {
        return std::chrono::system_clock::now();
    }
    // 重同步只更新映射；换算始终用这条消息自己的 tsc，基准点新不新都不影响语义。
    maybe_resync(tsc);
    return from_ns(convert(tsc));
#else
    (void)tsc;
    return std::chrono::system_clock::now();
#endif
}

// 默认时钟：前端只捕获原始 TSC，读取方换算。
class TscClock final : public TimestampClock {
public:
    auto now() -> Timestamp override { return capture(); }
};

}  // namespace ylog::detail
