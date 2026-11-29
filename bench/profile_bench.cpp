// 火焰图采样基准：在进程内用 SIGPROF 采样日志路径，输出折叠栈，供
// flamegraph.py 渲染为 SVG。
//
// 用法：
//   bench_profile [folded 输出路径] [消息条数] [--wall] [--sync] [--capacity N] [--sink PATH]
//   bench_profile /tmp/profile.folded 20000000
//   bench_profile /tmp/wall.folded 20000000 --wall
//   bench_profile /tmp/sync.folded 20000000 --sync
//   bench_profile /tmp/sync.folded 2000000 --sync --sink /tmp/profile.log
//
// 默认 CPU 模式（ITIMER_PROF，精度 1/CLK_TCK，常见 10ms）：200 万条只有几百个
// 样本，默认 2000 万条才够；看的是 CPU 花在哪。--wall 改为每线程 CLOCK_MONOTONIC
// 定时器（1ms），阻塞在 cond_wait / futex 的时间也会出现，看的是墙钟时间花在哪。
// 墙钟模式约 2000 样本/秒，长时间跑要相应调大 --capacity（默认 65536）。
//
// 两条工作负载：
//   - 默认异步：AsyncLogger + FileSink(/dev/null)，一张图同时看到生产者的格式化与
//     入队、工作线程的取批与写出；
//   - --sync：同步 Logger + FileSink(/dev/null)，只看调用线程上的
//     格式化 → AnySink → file_stream → ofstream 链路。
//
// 缺省目标 /dev/null 是为了让采样跑得够久而不产生大文件；write(2) 的调用点仍在，
// 真实写盘只是把同一处系统调用的时间放大。要看真实文件系统上的写回成本时用
// --sink 指向一个文件，并相应调小消息条数。
//
// 依赖链接选项 -rdynamic：帧名来自动态符号表，否则火焰图里只有模块 + 偏移。

import std;
import ylog;
import bench.support;
import bench.profiler;

// 具名命名空间 + noinline：-rdynamic 只导出外部链接符号，匿名命名空间或内联掉的
// 函数不会按本名出现在火焰图里。
namespace profile_workload {

constexpr auto queue_capacity = std::size_t{8192};
constexpr auto default_sink_path = std::string_view{"/dev/null"};

enum class Workload {
    async,
    sync,
};

[[gnu::noinline]] auto make_sink(std::string_view path) -> ylog::AnySink {
    return ylog::AnySink{ylog::FileSink{ylog::FileConfig{
                             .filename = std::string{path},
                             .truncate_on_open = true,
                         }},
                         "%Y-%m-%d %T.%e %^%l%$ %n: %v"};
}

[[gnu::noinline]] auto make_async_logger(std::string_view path)
    -> std::unique_ptr<ylog::AsyncLogger> {
    return bench::make_async_logger("profile_async", make_sink(path), queue_capacity,
                                    ylog::OverflowPolicy::Block);
}

[[gnu::noinline]] auto make_sync_logger(std::string_view path) -> std::unique_ptr<ylog::Logger> {
    return bench::make_logger("profile_sync", make_sink(path));
}

[[gnu::noinline]] auto produce_async(ylog::AsyncLogger& logger, std::size_t messages) -> void {
    for (auto i = std::size_t{0}; i < messages; ++i) {
        logger.info({}, "Hello logger: msg number {}", i);
    }
    // flush 屏障 + stop：让工作线程把队列排空，采样覆盖到收尾阶段。
    logger.flush();
    logger.stop();
}

[[gnu::noinline]] auto produce_sync(ylog::Logger& logger, std::size_t messages) -> void {
    for (auto i = std::size_t{0}; i < messages; ++i) {
        logger.info({}, "Hello logger: msg number {}", i);
    }
    logger.flush();
}

auto run(Workload workload, std::size_t messages, std::string_view sink_path) -> void {
    if (workload == Workload::sync) {
        auto logger = make_sync_logger(sink_path);
        produce_sync(*logger, messages);
        return;
    }
    auto logger = make_async_logger(sink_path);
    produce_async(*logger, messages);
}

}  // namespace profile_workload

int main(int argc, char* argv[]) {
    auto folded_path = std::string{"flamegraph.folded"};
    auto messages = std::size_t{20'000'000};
    auto wall = false;
    auto capacity = std::size_t{0};
    auto workload = profile_workload::Workload::async;
    auto sink_path = std::string{profile_workload::default_sink_path};

    try {
        auto positional = std::vector<std::string>{};
        for (auto index = 1; index < argc; ++index) {
            auto argument = std::string_view{argv[index]};
            if (argument == "--wall") {
                wall = true;
            } else if (argument == "--sync") {
                workload = profile_workload::Workload::sync;
            } else if (argument == "--capacity" && index + 1 < argc) {
                capacity = static_cast<std::size_t>(std::stoul(argv[++index]));
            } else if (argument == "--sink" && index + 1 < argc) {
                sink_path = argv[++index];
            } else {
                positional.emplace_back(argument);
            }
        }
        if (!positional.empty()) {
            folded_path = positional[0];
        }
        if (positional.size() > 1) {
            messages = static_cast<std::size_t>(std::stoul(positional[1]));
        }
        if (messages == 0) {
            throw std::runtime_error{"消息条数必须大于 0"};
        }

        auto directory = std::filesystem::path{folded_path}.parent_path();
        if (!directory.empty()) {
            bench::prepare_directory(directory);
        }

        auto sampling = bench::SamplingOptions{};
        if (wall) {
            sampling.clock = bench::SampleClock::Wall;
            sampling.interval = std::chrono::milliseconds{1};
        }
        if (capacity != 0) {
            sampling.capacity = capacity;
        }
        auto sync = workload == profile_workload::Workload::sync;
        std::println("采样模式：{}；工作负载：{}；输出：{}",
                     wall ? "墙钟（每线程 1ms）" : "CPU（ITIMER_PROF）",
                     sync ? "同步 Logger" : "异步 AsyncLogger", sink_path);

        // 预热：先跑一小段，让分配器、页表与缓存的延迟初始化发生在采样之外。
        profile_workload::run(workload, messages / 20 + 1, sink_path);

        // 先建好组件，再开始采样：异步工作线程随构造启动，墙钟模式才采得到它。
        auto folded = std::string{};
        if (sync) {
            auto logger = profile_workload::make_sync_logger(sink_path);
            auto session = bench::SamplingSession{sampling};
            profile_workload::produce_sync(*logger, messages);
            folded = session.stop();
        } else {
            auto logger = profile_workload::make_async_logger(sink_path);
            auto session = bench::SamplingSession{sampling};
            profile_workload::produce_async(*logger, messages);
            folded = session.stop();
        }
        if (folded.empty()) {
            throw std::runtime_error{"未采集到样本：负载可能在第一个采样周期内就跑完了"};
        }

        auto stream = std::ofstream{folded_path};
        if (!stream) {
            throw std::runtime_error{std::format("无法写入 '{}'", folded_path)};
        }
        stream << folded;
        stream.close();
        if (!stream) {
            throw std::runtime_error{std::format("写入 '{}' 失败", folded_path)};
        }

        std::println("折叠栈已写入：{}", folded_path);
        std::println("渲染：python3 bench/flamegraph.py {} <输出.svg>", folded_path);
    } catch (const std::exception& error) {
        std::println(std::cerr, "错误: {}", error.what());
        return 1;  // EXIT_FAILURE 是宏，import std 带不进来
    }
    return 0;
}
