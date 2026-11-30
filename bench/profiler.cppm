// 进程内采样剖析器：用 SIGPROF + backtrace 采集调用栈，输出 FlameGraph 的折叠栈
// （folded）格式。
//
// 两种时钟：
// - Cpu（默认）：ITIMER_PROF，按进程 CPU 时间计时。请求的周期会被内核向上取整到
//   调度 tick（HZ=250 时实测最小 4ms），信号可能投递给任意未阻塞线程，因此阻塞帧
//   与线程占比是近似值。回答「CPU 花在哪」。
// - Wall：为每个线程各建一个 CLOCK_MONOTONIC 定时器（SIGEV_THREAD_ID，可到毫秒级），
//   线程被独立采样，阻塞在 futex / cond_wait 的时间也会出现。回答「墙钟时间花在哪」。
//   启动后新建的线程由扫描线程在约 100ms 内补建定时器（扫描线程自身不采样）；
//   短命线程可能整段错过。
//
// 每个样本会带一个线程根（`main` / `thread <tid>`），火焰图最底层就是线程拆分。
//
// 为什么不用 perf：FlameGraph 采集通常走 `perf record`，但它需要
// CAP_PERFMON / CAP_SYS_PTRACE，或在 kernel.perf_event_paranoid <= 1 下运行；
// 受限容器里连 task-clock 都打不开。本模块把采样放进被测进程，权限要求降到普通
// 用户即可，代价是只采用户态栈。
//
// 已知取舍：
// - 符号名取自动态符号表，可执行文件必须用 -rdynamic 链接，否则只能看到
//   `[模块+偏移]`。匿名命名空间的函数是内部链接，不会出现在火焰图里。
// - backtrace() 严格来说不是 async-signal-safe，这也是 gperftools 等采样器的
//   常规做法；采样回调里不做任何分配，把风险限制在 backtrace 自身。
// - 不对 kernel 帧采样，系统调用只作为 libc 里的调用点出现。

module;

#include <cxxabi.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <signal.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

export module bench.profiler;

import std;

export namespace bench {

enum class SampleClock {
    Cpu,   // ITIMER_PROF：进程 CPU 时间，精度 1/CLK_TCK
    Wall,  // 每线程 CLOCK_MONOTONIC 定时器：含阻塞时间
};

// 采样参数。Cpu 模式下 interval 受内核调度 tick 限制：实际周期是 tick 的整数倍
// （HZ=250 时实测最小 4ms），更小的取值会被向上取整。Wall 模式走 POSIX 定时器，
// 可以按毫秒级工作。
struct SamplingOptions {
    std::chrono::microseconds interval{10'000};
    std::size_t capacity{65'536};
    SampleClock clock{SampleClock::Cpu};
};

// 开始采样。同一时刻只允许一个采样会话：SIGPROF 是进程级信号。
auto start_sampling(SamplingOptions options = {}) -> void;

// 停止采样，返回形如 "root;child;leaf  12\n" 的折叠栈文本（按栈字典序排列）。
// 未在采样时返回空串。
auto stop_sampling() -> std::string;

// 当前会话已请求的样本数（含超过容量被丢弃的部分）；未采样时为 0。
// 采样进行中即可读取，供调用方判断样本量是否已经足够。
auto sampled_count() -> std::size_t;

// RAII 包装：析构时若未显式 stop() 也会停止采样，避免定时器残留。
class SamplingSession {
public:
    explicit SamplingSession(SamplingOptions options = {}) { start_sampling(options); }

    SamplingSession(const SamplingSession&) = delete;
    auto operator=(const SamplingSession&) -> SamplingSession& = delete;

    ~SamplingSession() {
        if (!stopped_) {
            (void)stop_sampling();
        }
    }

    auto stop() -> std::string {
        stopped_ = true;
        return stop_sampling();
    }

private:
    bool stopped_{false};
};

}  // namespace bench

namespace {

constexpr auto max_frames = std::size_t{64};

// 信号处理器只能访问这块预分配内存，不得在其中分配或抛异常。
struct sample_storage {
    std::vector<void*> frames;
    std::vector<std::uint32_t> depths;
    std::vector<std::int32_t> tids;
    std::atomic<std::size_t> count{0};
    std::size_t capacity{0};
};

// 处理器读取的当前存储；nullptr 表示未在采样。
std::atomic<sample_storage*> active_storage{nullptr};

// 存储的实际持有者，只在主线程的 start/stop 中读写。
std::unique_ptr<sample_storage> g_storage;

// Wall 模式下每线程一个 POSIX 定时器，stop 时逐个删除。
std::vector<timer_t> g_timers;
bool g_wall_clock{false};

// 处理器安装一次后不再还原：还原成 SIG_DFL 后，残留的 SIGPROF 会直接终止进程。
bool g_handler_installed{false};

// Wall 模式的线程定时器与补建扫描线程。
std::mutex g_timer_mutex;
std::unordered_set<std::int32_t> g_known_tids;
std::jthread g_scanner;
std::atomic<bool> g_scanner_stop{false};
std::atomic<std::int32_t> g_scanner_tid{0};

extern "C" auto bench_sample_handler(int) -> void {
    auto* storage = active_storage.load(std::memory_order_relaxed);
    if (storage == nullptr) {
        return;
    }
    auto slot = storage->count.fetch_add(1, std::memory_order_relaxed);
    if (slot >= storage->capacity) {
        return;
    }
#if defined(__linux__)
    storage->tids[slot] = static_cast<std::int32_t>(::gettid());
#endif
    auto* out = storage->frames.data() + slot * max_frames;
    auto depth = ::backtrace(out, static_cast<int>(max_frames));
    storage->depths[slot] = depth > 0 ? static_cast<std::uint32_t>(depth) : std::uint32_t{0};
}

auto demangle(std::string_view name) -> std::string {
    auto status = 0;
    auto* result = ::abi::__cxa_demangle(std::string{name}.c_str(), nullptr, nullptr, &status);
    if (status != 0 || result == nullptr) {
        std::free(result);
        return std::string{name};
    }
    auto demangled = std::string{result};
    std::free(result);
    return demangled;
}

// 把一个地址变成帧名：优先取动态符号并还原；退化时给「模块 + 偏移」。
auto frame_name(void* address) -> std::string {
    auto info = ::Dl_info{};
    if (::dladdr(address, &info) == 0) {
        return "[unknown]";
    }
    if (info.dli_sname != nullptr) {
        return demangle(info.dli_sname);
    }
    if (info.dli_fname != nullptr) {
        auto base = reinterpret_cast<std::uintptr_t>(info.dli_fbase);
        auto offset = reinterpret_cast<std::uintptr_t>(address) - base;
        auto module = std::filesystem::path{info.dli_fname}.filename().string();
        return std::format("[{} + 0x{:x}]", module, offset);
    }
    return "[unknown]";
}

// 这些帧属于信号投递机制本身，不是被采样的调用栈。
auto is_signal_noise(std::string_view name) -> bool {
    return name.contains("bench_sample_handler") || name.contains("backtrace") ||
           name.contains("__restore_rt") || name.contains("__libc_sigaction") ||
           name.contains("raise");
}

// 给指定线程建一个定向投递的 CLOCK_MONOTONIC 定时器；已建过则跳过。
// SIGEV_THREAD_ID 与 _sigev_un._tid 是 Linux/glibc 扩展，其它平台返回空实现。
auto add_thread_timer(std::int32_t tid, long interval_ns) -> void {
#if defined(__linux__)
    auto lock = std::lock_guard{g_timer_mutex};
    if (!g_known_tids.insert(tid).second) {
        return;
    }
    struct sigevent event{};
    event.sigev_notify = SIGEV_THREAD_ID;
    event.sigev_signo = SIGPROF;
    event._sigev_un._tid = tid;
    timer_t timer{};
    if (::timer_create(CLOCK_MONOTONIC, &event, &timer) != 0) {
        g_known_tids.erase(tid);
        return;
    }
    struct itimerspec spec{};
    spec.it_interval.tv_sec = 0;
    spec.it_interval.tv_nsec = interval_ns;
    spec.it_value = spec.it_interval;
    if (::timer_settime(timer, 0, &spec, nullptr) != 0) {
        ::timer_delete(timer);
        g_known_tids.erase(tid);
        return;
    }
    g_timers.push_back(timer);
#else
    (void)tid;
    (void)interval_ns;
#endif
}

// 枚举 /proc/self/task，为尚未覆盖的线程补建定时器（跳过扫描线程自身）。
auto scan_threads(long interval_ns) -> void {
#if defined(__linux__)
    auto error = std::error_code{};
    auto directory = std::filesystem::directory_iterator{"/proc/self/task", error};
    if (error) {
        return;
    }
    auto scanner_tid = g_scanner_tid.load(std::memory_order_relaxed);
    for (auto& entry : directory) {
        auto tid = 0;
        try {
            tid = std::stoi(entry.path().filename().string());
        } catch (const std::exception&) {
            continue;
        }
        if (tid == scanner_tid) {
            continue;
        }
        add_thread_timer(tid, interval_ns);
    }
#else
    (void)interval_ns;
#endif
}

}  // namespace

namespace bench {

auto start_sampling(SamplingOptions options) -> void {
    if (active_storage.load(std::memory_order_acquire) != nullptr) {
        throw std::runtime_error{"采样已在运行：SIGPROF 不能叠加"};
    }
    if (options.interval.count() <= 0) {
        throw std::runtime_error{"采样间隔必须大于 0"};
    }
    if (options.capacity == 0) {
        throw std::runtime_error{"采样容量必须大于 0"};
    }

    auto storage = std::make_unique<sample_storage>();
    storage->capacity = options.capacity;
    storage->frames.resize(options.capacity * max_frames);
    storage->depths.resize(options.capacity);
    storage->tids.resize(options.capacity);

    // 预热：首次 backtrace 可能触发 libgcc 延迟加载，必须在信号处理器之外完成。
    auto warmup = std::array<void*, 1>{};
    (void)::backtrace(warmup.data(), 1);

    if (!g_handler_installed) {
        // sigaction 的结构体名与同名函数冲突，必须用 struct 说明符。
        struct sigaction action{};
        action.sa_handler = &bench_sample_handler;
        action.sa_flags = SA_RESTART;
        ::sigemptyset(&action.sa_mask);
        if (::sigaction(SIGPROF, &action, nullptr) != 0) {
            throw std::runtime_error{"安装 SIGPROF 处理器失败"};
        }
        g_handler_installed = true;
    }

    g_wall_clock = options.clock == SampleClock::Wall;
    g_storage = std::move(storage);
    active_storage.store(g_storage.get(), std::memory_order_release);

    if (options.clock == SampleClock::Cpu) {
        // ITIMER_PROF 按进程 CPU 时间计时；精度 1/CLK_TCK，信号可能落到任意线程。
        struct itimerval timer{};
        timer.it_interval.tv_sec = 0;
        timer.it_interval.tv_usec = static_cast<suseconds_t>(options.interval.count());
        timer.it_value = timer.it_interval;
        if (::setitimer(ITIMER_PROF, &timer, nullptr) != 0) {
            active_storage.store(nullptr, std::memory_order_release);
            g_storage.reset();
            throw std::runtime_error{"启动 ITIMER_PROF 失败"};
        }
        return;
    }

    // Wall：每线程一个 CLOCK_MONOTONIC 定时器，信号定向投递。线程可能在本会话
    // 启动后才创建（例如异步组件的工作线程），所以另起扫描线程定期补建。
#if defined(__linux__)
    auto interval_ns = static_cast<long>(options.interval.count() * 1000);
    {
        auto lock = std::lock_guard{g_timer_mutex};
        for (auto timer : g_timers) {
            ::timer_delete(timer);
        }
        g_timers.clear();
        g_known_tids.clear();
    }
    scan_threads(interval_ns);
    if (g_timers.empty()) {
        active_storage.store(nullptr, std::memory_order_release);
        g_storage.reset();
        g_wall_clock = false;
        throw std::runtime_error{"Wall 采样未创建任何定时器"};
    }
    g_scanner_stop.store(false, std::memory_order_relaxed);
    g_scanner = std::jthread{[interval_ns](std::stop_token token) {
        // 扫描线程自身不采样；周期 100ms，短命线程可能整段错过。
        g_scanner_tid.store(static_cast<std::int32_t>(::gettid()), std::memory_order_relaxed);
        while (!token.stop_requested() && !g_scanner_stop.load(std::memory_order_relaxed)) {
            scan_threads(interval_ns);
            std::this_thread::sleep_for(std::chrono::milliseconds{100});
        }
    }};
#else
    active_storage.store(nullptr, std::memory_order_release);
    g_storage.reset();
    g_wall_clock = false;
    throw std::runtime_error{"Wall 采样仅支持 Linux（SIGEV_THREAD_ID + /proc/self/task）"};
#endif
}

auto stop_sampling() -> std::string {
    auto* storage = active_storage.load(std::memory_order_acquire);
    if (storage == nullptr) {
        return {};
    }
    active_storage.store(nullptr, std::memory_order_release);

    if (g_wall_clock) {
        g_scanner_stop.store(true, std::memory_order_relaxed);
        if (g_scanner.joinable()) {
            g_scanner.join();
        }
        auto lock = std::lock_guard{g_timer_mutex};
        for (auto timer : g_timers) {
            ::timer_delete(timer);
        }
        g_timers.clear();
        g_known_tids.clear();
        g_scanner_tid.store(0, std::memory_order_relaxed);
    } else {
        struct itimerval timer{};
        ::setitimer(ITIMER_PROF, &timer, nullptr);
    }

    auto total = storage->count.load(std::memory_order_acquire);
    auto capacity = storage->capacity;
    auto count = std::min(total, capacity);
    auto dropped = total - count;
    auto main_tid = static_cast<std::int32_t>(::getpid());
    auto labels = std::unordered_map<std::int32_t, std::string>{};

    auto cache = std::unordered_map<void*, std::string>{};
    cache.reserve(4096);
    auto folded = std::map<std::string, std::size_t>{};

    for (auto slot = std::size_t{0}; slot < count; ++slot) {
        auto depth = std::size_t{storage->depths[slot]};
        if (depth == 0) {
            continue;
        }

        // backtrace 是叶到根：0 是处理器自身，1 是信号 trampoline，2 起才是
        // 被打断的调用点。按名字定位处理器帧，跳过它与 trampoline 两帧。
        auto names = std::vector<std::string>{};
        names.reserve(depth);
        for (auto index = std::size_t{0}; index < depth; ++index) {
            auto* address = storage->frames[slot * max_frames + index];
            if (address == nullptr) {
                names.emplace_back();
                continue;
            }
            if (auto it = cache.find(address); it != cache.end()) {
                names.push_back(it->second);
            } else {
                auto [entry, inserted] = cache.emplace(address, frame_name(address));
                names.push_back(entry->second);
            }
        }

        auto begin = std::size_t{2};
        for (auto index = std::size_t{0}; index < names.size(); ++index) {
            if (names[index].contains("bench_sample_handler")) {
                begin = index + 2;
                break;
            }
        }
        begin = std::min(begin, names.size());

        auto frames = std::vector<std::string>{};
        frames.reserve(depth + 1);
        // 折叠栈要求根到叶，这里从根（栈顶）反向往下取，叶是 begin 处。
        for (auto index = names.size(); index > begin; --index) {
            auto& name = names[index - 1];
            if (name.empty() || is_signal_noise(name)) {
                continue;
            }
            frames.push_back(name);
        }
        if (frames.empty()) {
            continue;
        }

        // 线程根：底部第一层直接给出 main / thread <tid> 的拆分。
        auto tid = storage->tids[slot];
        if (tid != 0) {
            auto it = labels.find(tid);
            if (it == labels.end()) {
                auto label = tid == main_tid ? std::string{"main"} : std::format("thread {}", tid);
                it = labels.emplace(tid, std::move(label)).first;
            }
            frames.insert(frames.begin(), it->second);
        }

        auto key = std::string{};
        for (auto& frame : frames) {
            if (!key.empty()) {
                key.push_back(';');
            }
            key += frame;
        }
        ++folded[key];
    }

    // 采样已停，存储可以释放；处理器此时读到 nullptr 会直接返回。
    g_storage.reset();
    g_wall_clock = false;

    auto text = std::string{};
    for (auto& [stack, hits] : folded) {
        std::format_to(std::back_inserter(text), "{} {}\n", stack, hits);
    }
    if (dropped > 0) {
        std::println(std::cerr,
                     "警告：采样缓冲已满，丢弃 {} 个样本（capacity={}）；"
                     "增大 SamplingOptions::capacity 或缩短采样时间",
                     dropped, capacity);
    }
    return text;
}

auto sampled_count() -> std::size_t {
    auto* storage = active_storage.load(std::memory_order_acquire);
    return storage == nullptr ? 0 : storage->count.load(std::memory_order_relaxed);
}

}  // namespace bench
