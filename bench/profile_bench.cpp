// 火焰图采样基准：在进程内用 SIGPROF 采样异步日志路径，输出折叠栈，供
// flamegraph.py 渲染为 SVG。
//
// 用法：
//   bench_profile [folded 输出路径] [消息条数] [--wall] [--capacity N]
//   bench_profile /tmp/profile.folded 20000000
//   bench_profile /tmp/wall.folded 20000000 --wall
//
// 默认 CPU 模式（ITIMER_PROF，精度 1/CLK_TCK，常见 10ms）：200 万条只有几百个
// 样本，默认 2000 万条才够；看的是 CPU 花在哪。--wall 改为每线程 CLOCK_MONOTONIC
// 定时器（1ms），阻塞在 cond_wait / futex 的时间也会出现，看的是墙钟时间花在哪。
// 墙钟模式约 2000 样本/秒，长时间跑要相应调大 --capacity（默认 65536）。
//
// 选异步组件 + 写 /dev/null 的 FileSink：一张图里同时能看到生产者的格式化与入队、
// 工作线程的取批与写出。走 /dev/null 是为了让采样跑得够久而不产生大文件；
// write(2) 的调用点仍在，真实写盘只是把同一处系统调用的时间放大。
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
constexpr auto sink_path = std::string_view{"/dev/null"};

[[gnu::noinline]] auto make_logger() -> std::unique_ptr<ylog::AsyncLogger> {
    return bench::make_async_logger("profile_async",
                                    ylog::AnySink{ylog::FileSink{ylog::FileConfig{
                                                      .filename = std::string{sink_path},
                                                      .truncate_on_open = true,
                                                  }},
                                                  "%Y-%m-%d %T.%e %^%l%$ %n: %v"},
                                    queue_capacity, ylog::OverflowPolicy::Block);
}

[[gnu::noinline]] auto produce(ylog::AsyncLogger& logger, std::size_t messages) -> void {
    for (auto i = std::size_t{0}; i < messages; ++i) {
        logger.info({}, "Hello logger: msg number {}", i);
    }
    // flush 屏障 + stop：让工作线程把队列排空，采样覆盖到收尾阶段。
    logger.flush();
    logger.stop();
}

auto run(std::size_t messages) -> void {
    auto logger = make_logger();
    produce(*logger, messages);
}

}  // namespace profile_workload

int main(int argc, char* argv[]) {
    auto folded_path = std::string{"flamegraph.folded"};
    auto messages = std::size_t{20'000'000};
    auto wall = false;
    auto capacity = std::size_t{0};

    try {
        auto positional = std::vector<std::string>{};
        for (auto index = 1; index < argc; ++index) {
            auto argument = std::string_view{argv[index]};
            if (argument == "--wall") {
                wall = true;
            } else if (argument == "--capacity" && index + 1 < argc) {
                capacity = static_cast<std::size_t>(std::stoul(argv[++index]));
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
        std::println("采样模式：{}", wall ? "墙钟（每线程 1ms）" : "CPU（ITIMER_PROF）");

        // 预热：先跑一小段，让分配器、页表与缓存的延迟初始化发生在采样之外。
        profile_workload::run(messages / 20 + 1);

        // 先建好 logger（工作线程随之启动），再开始采样，墙钟模式才采得到它。
        auto logger = profile_workload::make_logger();

        auto folded = std::string{};
        {
            auto session = bench::SamplingSession{sampling};
            profile_workload::produce(*logger, messages);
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
