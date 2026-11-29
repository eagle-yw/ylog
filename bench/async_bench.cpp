// 异步队列基准 —— 对应 spdlog 1.17.0 的 bench/async_bench.cpp。
//
// 多线程生产者向异步组件入队的吞吐，并校验溢出策略的可见后果：
//   - Block：一条不丢，行数必须等于入队条数；
//   - OverrunOldest：队列满时覆盖最旧，行数只少不多。
// 用法：
//   bench_async [消息数] [线程数] [队列容量] [迭代次数] [--sink=file|devnull] [--latency]
//
// pattern 与其它基准统一为 "%v"：本程序量的是入队与交接，不是格式化。
// 用默认 pattern 时消费者要多付时间戳格式化的成本，队满阻塞的次数随之变化，
// 数字会混进 formatter 的差价。
//
// --sink=devnull 与火焰图同口径（FileSink 写 /dev/null，不落盘），代价是无法用
// 行数校验「Block 一条不丢」——覆盖策略与丢消息的行为仍由 --sink=file（默认）
// 和单元测试保证。
//
// --latency 每 64 条采样一次单条入队耗时，输出 p50/p90/p99。采样本身会多两次
// 时钟读取，读数因此略高于真实入队耗时，适合做改动前后对比而不是绝对值。
//
// 队列交接计数（YLOG_ASYNC_DIAGNOSTICS=ON 时有效）随结果一起打印：准入次数、
// 实际唤醒次数、批次数与平均批大小。诊断字段的含义见 ADR-0014。

import std;
import ylog;
import bench.support;

namespace {

constexpr auto bench_directory = "bench_logs";
// 队列容量上限：无锁环按槽位预留内存（单槽约 224 字节），65536 约 14 MB。
// 再大就会变成几百 MB 的常驻内存，基准里没有必要（见 ADR-0014）。
constexpr auto max_queue_capacity = std::size_t{64 * 1024};
constexpr auto latency_stride = std::size_t{64};

struct Options {
    std::size_t messages{1'000'000};
    std::size_t threads{10};
    std::size_t queue_capacity{8192};
    std::size_t iterations{3};
    bool dev_null{false};
    bool latency{false};
};

// 一轮的结果：耗时、延迟采样与队列交接计数。
struct RoundResult {
    bench::Measurement measurement;
    std::vector<double> latency_ns;
    ylog::AsyncQueueStats stats;
};

auto produce(ylog::AsyncLogger& logger, std::size_t per_thread, double* latency_ns) -> void {
    auto log_one = [&logger](std::size_t index) {
        logger.info({}, "Hello logger: msg number {}", index);
    };
    if (latency_ns == nullptr) {
        for (auto i = std::size_t{0}; i < per_thread; ++i) {
            log_one(i);
        }
        return;
    }
    for (auto i = std::size_t{0}; i < per_thread; ++i) {
        if (i % latency_stride != 0) {
            log_one(i);
            continue;
        }
        auto start = std::chrono::steady_clock::now();
        log_one(i);
        latency_ns[i / latency_stride] =
            std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start)
                .count();
    }
}

auto make_sink(const Options& options, std::string_view name) -> ylog::AnySink {
    if (options.dev_null) {
        return ylog::AnySink{
            ylog::FileSink{ylog::FileConfig{.filename = "/dev/null", .truncate_on_open = true}},
            "%v"};
    }
    return ylog::AnySink{ylog::FileSink{ylog::FileConfig{
                             .filename = bench::log_path(bench_directory, name),
                             .truncate_on_open = true,
                         }},
                         "%v"};
}

auto run_round(const Options& options, std::string_view name, ylog::OverflowPolicy policy)
    -> RoundResult {
    auto logger = bench::make_async_logger(std::string{name}, make_sink(options, name),
                                           options.queue_capacity, policy);

    auto per_thread = options.messages / options.threads;
    auto expected = per_thread * options.threads;
    auto samples_per_thread =
        options.latency ? (per_thread + latency_stride - 1) / latency_stride : std::size_t{0};
    auto latency = std::vector<std::vector<double>>(options.threads);

    auto result = bench::timed(std::string{name}, expected, [&] {
        auto workers = std::vector<std::thread>{};
        workers.reserve(options.threads);
        for (auto index = std::size_t{0}; index < options.threads; ++index) {
            if (options.latency) {
                latency[index].assign(samples_per_thread, 0.0);
            }
            auto* samples = options.latency ? latency[index].data() : nullptr;
            workers.emplace_back(produce, std::ref(*logger), per_thread, samples);
        }
        for (auto& worker : workers) {
            worker.join();
        }
    });

    // 屏障：返回时先前入队的消息都已写出，且所有 sink 已 flush 到磁盘。
    logger->flush();
    logger->stop();
    bench::print(result);

    auto round = RoundResult{.measurement = std::move(result), .stats = logger->diagnostics()};
    if (options.latency) {
        auto total_samples = samples_per_thread * options.threads;
        round.latency_ns.reserve(total_samples);
        for (auto& thread_samples : latency) {
            round.latency_ns.insert(round.latency_ns.end(), thread_samples.begin(),
                                    thread_samples.end());
        }
        std::ranges::sort(round.latency_ns);
    }

    if (options.dev_null) {
        // /dev/null 无法回读行数：Block 的不丢性质由默认的 file 模式与单元测试保证。
        return round;
    }

    auto lines = bench::count_lines(bench::log_path(bench_directory, name));
    if (policy == ylog::OverflowPolicy::Block) {
        if (lines != expected) {
            throw std::runtime_error{
                std::format("{}: 期望 {} 行，实际 {} 行", name, expected, lines)};
        }
        std::println("{:<34} 行数校验通过：{} 行", name, lines);
    } else if (lines > expected) {
        throw std::runtime_error{std::format("{}: 行数 {} 超过入队条数 {}", name, lines, expected)};
    } else {
        std::println("{:<34} 写出 {} / {} 行，覆盖 {} 条", name, lines, expected, expected - lines);
    }
    return round;
}

auto percentile(const std::vector<double>& sorted, double fraction) -> double {
    if (sorted.empty()) {
        return 0.0;
    }
    auto index = static_cast<std::size_t>(fraction * static_cast<double>(sorted.size() - 1));
    return sorted[index];
}

auto median_of(std::vector<double> values) -> double {
    if (values.empty()) {
        return 0.0;
    }
    std::ranges::sort(values);
    auto middle = values.size() / 2;
    if (values.size() % 2 == 0) {
        return (values[middle - 1] + values[middle]) / 2.0;
    }
    return values[middle];
}

// 均值：分母为 0 时返回 0，避免三处各写一遍同样的判断。
auto average_of(double total, std::uint64_t count) -> double {
    return count > 0 ? total / static_cast<double>(count) : 0.0;
}

// 多轮汇总：吞吐取中位数并给出极值范围；交接计数、耗时与延迟按各轮累加。
auto print_summary(std::string_view name, const std::vector<RoundResult>& rounds) -> void {
    auto rates = std::vector<double>{};
    rates.reserve(rounds.size());
    for (const auto& round : rounds) {
        rates.push_back(bench::per_second(round.measurement));
    }
    auto median = median_of(rates);
    auto [low, high] = std::ranges::minmax(rates);
    std::println("{:<34} 中位数 {:>14.0f}/sec（{:.0f} .. {:.0f}）", name, median, low, high);

    auto stats = ylog::AsyncQueueStats{};
    for (const auto& round : rounds) {
        stats.admits += round.stats.admits;
        stats.wakeups += round.stats.wakeups;
        stats.batches += round.stats.batches;
        stats.delivered += round.stats.delivered;
        stats.admit_ns += round.stats.admit_ns;
        stats.admit_slow += round.stats.admit_slow;
        stats.pop_ns += round.stats.pop_ns;
        stats.pop_count += round.stats.pop_count;
    }
    if (stats.admits > 0) {
        std::println("{:<34} 交接：准入 {} / 唤醒 {} / 批次 {}（平均批 {:.1f}）", name,
                     stats.admits, stats.wakeups, stats.batches,
                     average_of(static_cast<double>(stats.delivered), stats.batches));
        std::println("{:<34} 入队：平均 {:.0f} ns / 条，>1µs 的次数 {}", name,
                     average_of(static_cast<double>(stats.admit_ns), stats.admits),
                     stats.admit_slow);
        std::println("{:<34} 取批：平均 {:.0f} ns / 批（{} 次）", name,
                     average_of(static_cast<double>(stats.pop_ns), stats.pop_count),
                     stats.pop_count);
    }

    auto latency = std::vector<double>{};
    for (const auto& round : rounds) {
        latency.insert(latency.end(), round.latency_ns.begin(), round.latency_ns.end());
    }
    if (latency.empty()) {
        return;
    }
    std::ranges::sort(latency);
    std::println("{:<34} 入队延迟 p50 {:.0f} ns · p90 {:.0f} ns · p99 {:.0f} ns（每 {} 条采样）",
                 name, percentile(latency, 0.50), percentile(latency, 0.90),
                 percentile(latency, 0.99), latency_stride);
}

auto run_policy(const Options& options, std::string_view name, ylog::OverflowPolicy policy)
    -> void {
    auto rounds = std::vector<RoundResult>{};
    rounds.reserve(options.iterations);
    for (auto index = std::size_t{0}; index < options.iterations; ++index) {
        rounds.push_back(run_round(options, name, policy));
    }
    print_summary(name, rounds);
}

}  // namespace

int main(int argc, char* argv[]) {
    auto options = Options{};

    try {
        auto positional = std::vector<std::string>{};
        for (auto index = 1; index < argc; ++index) {
            auto argument = std::string_view{argv[index]};
            if (argument == "--latency") {
                options.latency = true;
            } else if (argument == "--sink=devnull") {
                options.dev_null = true;
            } else if (argument == "--sink=file") {
                options.dev_null = false;
            } else {
                positional.emplace_back(argument);
            }
        }
        if (positional.size() > 0) {
            options.messages = static_cast<std::size_t>(std::stoul(positional[0]));
        }
        if (positional.size() > 1) {
            options.threads = static_cast<std::size_t>(std::stoul(positional[1]));
        }
        if (positional.size() > 2) {
            options.queue_capacity = static_cast<std::size_t>(std::stoul(positional[2]));
        }
        if (positional.size() > 3) {
            options.iterations = static_cast<std::size_t>(std::stoul(positional[3]));
        }
        if (options.threads == 0 || options.iterations == 0) {
            throw std::runtime_error{"线程数与迭代次数必须大于 0"};
        }
        if (options.queue_capacity == 0 || options.queue_capacity > max_queue_capacity) {
            throw std::runtime_error{
                std::format("队列容量须在 1..{} 之间", max_queue_capacity)};
        }

        bench::prepare_directory(bench_directory);
        std::println("-------------------------------------------------");
        std::println("消息条数   : {}", options.messages);
        std::println("线程数     : {}", options.threads);
        std::println("队列容量   : {} 槽", options.queue_capacity);
        std::println("迭代次数   : {}", options.iterations);
        std::println("sink       : {}", options.dev_null ? "/dev/null（不校验行数）" : "文件");
        std::println("延迟采样   : {}", options.latency ? "每 64 条" : "关闭");
        std::println("-------------------------------------------------");

        bench::print_header("队列溢出策略：Block（生产者等待空位，不丢消息）");
        run_policy(options, "async_block", ylog::OverflowPolicy::Block);

        bench::print_header("队列溢出策略：OverrunOldest（覆盖最旧，不阻塞生产者）");
        run_policy(options, "async_overrun", ylog::OverflowPolicy::OverrunOldest);
    } catch (const std::exception& error) {
        std::println(std::cerr, "错误: {}", error.what());
        return 1;  // EXIT_FAILURE 是宏，import std 带不进来
    }
    return 0;
}
