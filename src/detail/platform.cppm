// 平台差异的唯一集中点：线程 id、进程 id、UTC 偏移。
// 标准库不提供可用的数值接口（std::thread::id 不可取数且哈希不保证不碰撞、
// 没有进程设施、std::tm 没有标准偏移字段），因此平台宏只出现在本模块。
module;

#if defined(_WIN32)
#include <io.h>
#include <process.h>
#include <stdio.h>
#include <time.h>
#include <windows.h>
#else
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#endif

// 实现分区（不带 export）：只在模块内部可见，不由 ylog 主模块导出。
module ylog:detail.platform;

import std;

namespace ylog::detail::platform {

// 线程 id（%t）：与 spdlog 的 os::thread_id() 一致，Linux 上取内核 TID，
// 可与 ps -T/top -H 对照；异步 sink 因此报告生产者线程而不是工作线程。
//
// 每条 Message 构造都要取一次，而 Linux 的 gettid 是系统调用（实测约 116ns/次，
// 是一条空日志的 5 倍）。tid 在同一线程内恒定，因此按线程缓存：与 spdlog
// 的 `static thread_local` 做法一致（os-inl.h 的 thread_id()）。
auto thread_id() -> std::size_t {
    static thread_local const auto cached = []() -> std::size_t {
#if defined(_WIN32)
        return static_cast<std::size_t>(::GetCurrentThreadId());
#elif defined(__linux__)
        return static_cast<std::size_t>(::syscall(SYS_gettid));
#else
        // 兜底：仅保证同一线程稳定，可能与其它线程碰撞，也不对应内核 TID。
        return static_cast<std::size_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
#endif
    }();
    return cached;
}

// 进程 id（%P）：与 spdlog 一致，每次格式化时读取。
auto process_id() -> std::uint32_t {
#if defined(_WIN32)
    return static_cast<std::uint32_t>(::_getpid());
#else
    return static_cast<std::uint32_t>(::getpid());
#endif
}

// 时间转换（秒 → std::tm）。std::localtime / std::gmtime 都返回同一块静态缓冲区，
// 标准不保证线程安全。时间格式化（formatter）、按日 sink 与 UTC 口径都要用它，
// 锁因此必须只有一份——各处各自持一把锁等于没有互斥，仍会并发读写同一个结果。
namespace {

auto time_conversion_mutex() -> std::mutex& {
    static std::mutex mutex;
    return mutex;
}

template <typename Convert>
auto convert_time(std::time_t seconds, Convert convert) -> std::tm {
    auto lock = std::lock_guard(time_conversion_mutex());
    auto result = std::tm{};
    if (auto* value = convert(&seconds); value != nullptr) {
        result = *value;
    }
    return result;
}

}  // namespace

// 本地时间：`TimeMode::Local` 与按日 sink 的日界都走这里。
auto localtime(std::time_t seconds) -> std::tm {
    return convert_time(seconds, [](const std::time_t* value) { return std::localtime(value); });
}

// UTC 时间：`TimeMode::Utc` 的取时口径。
auto gmtime(std::time_t seconds) -> std::tm {
    return convert_time(seconds, [](const std::time_t* value) { return std::gmtime(value); });
}

// UTC 偏移（分钟），%z 使用。
// 不用 C++20 tzdb：MSVC 未实现，且依赖运行时 tzdata、取不到时会抛异常；
// 这里与 spdlog 同为 POSIX 的 tm_gmtoff（Windows 用 mktime/_mkgmtime 差值）。
auto utc_offset_minutes(const std::tm& time) -> int {
#if defined(_WIN32)
    auto local_tm = time;
    auto local_seconds = std::mktime(&local_tm);
    auto utc_seconds = ::_mkgmtime(&local_tm);
    if (local_seconds == -1 || utc_seconds == -1) {
        return 0;
    }
    return static_cast<int>((utc_seconds - local_seconds) / 60);
#else
    return static_cast<int>(time.tm_gmtoff / 60);
#endif
}

// stdout / stderr 是否连着终端。颜色只在终端上有意义，所以 Automatic 在配置期用这里
// 定型一次，热路径不再调用 isatty；不区分终端是否支持颜色（不做 Windows 控制台 API）。
auto stdout_is_tty() -> bool {
#if defined(_WIN32)
    return ::_isatty(::_fileno(stdout)) != 0;
#else
    return ::isatty(STDOUT_FILENO) != 0;
#endif
}

auto stderr_is_tty() -> bool {
#if defined(_WIN32)
    return ::_isatty(::_fileno(stderr)) != 0;
#else
    return ::isatty(STDERR_FILENO) != 0;
#endif
}

}  // namespace ylog::detail::platform
