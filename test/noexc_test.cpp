// 无异常构建（-fno-exceptions + YLOG_NO_EXCEPTIONS）的独立 ctest target。
// 只覆盖不抛异常的路径：正常配置、级别过滤、异步组件与并发冒烟，
// 以及热路径失败交给 err_handler。
// 不使用 gtest：gtest 的 GTEST_HAS_EXCEPTIONS 口径须与整份库一致，混用会引入 ODR 风险。

// 环境变量的设值与恢复与 config_test 共用一份平台分支。
#include "env_support.hpp"

import std;
import ylog;

// 开关由 CMake 以 PUBLIC 宏传播；两者都必须在编译期确认，缺一个口径就与库不一致。
#if !defined(YLOG_NO_EXCEPTIONS)
#error "noexc_test 必须以 YLOG_NO_EXCEPTIONS 编译"
#endif

#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
#error "noexc_test 必须以 -fno-exceptions 编译"
#endif

namespace {

auto failures = int{0};

auto check(bool condition, std::string_view what) -> void {
    if (!condition) {
        std::println(std::cerr, "FAILED: {}", what);
        ++failures;
    }
}

struct Capture {
    std::string* out;
    auto write(std::string_view line) -> void { *out += line; }
};

auto temp_directory() -> std::filesystem::path {
    auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    auto path = std::filesystem::temp_directory_path() / std::format("ylog-noexc-{}", stamp);
    std::filesystem::create_directories(path);
    return path;
}

auto read_all(const std::filesystem::path& path) -> std::string {
    auto input = std::ifstream(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

// MDC 在无异常构建下同样可用：线程局部上下文、构造点快照与 %& 渲染都不依赖异常。
auto mdc_behaves() -> void {
    auto out = std::string{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "noexc-mdc",
        .sinks = ylog::make_sinks(ylog::AnySink{Capture{&out}, "[%&] %v"}),
    });

    ylog::mdc::put("k", "v");
    logger.info({}, "hello");
    check(out == "[k:v] hello\n", "MDC reaches the pattern under no exceptions");

    ylog::mdc::clear();
    out.clear();
    logger.info({}, "hello");
    check(out == "[] hello\n", "empty MDC renders as nothing");
}

// 回溯在无异常构建下同样可用：捕获、重放与关闭都不依赖异常。
auto backtrace_behaves() -> void {
    auto out = std::string{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "noexc-backtrace",
        .sinks = ylog::make_sinks(ylog::AnySink{Capture{&out}, "%v"}),
    });

    logger.enable_backtrace(2);
    logger.info({}, "one");
    logger.info({}, "two");
    logger.info({}, "three");

    out.clear();
    logger.dump_backtrace();
    check(out == "two\nthree\n", "backtrace replays the most recent entries");

    logger.disable_backtrace();
    out.clear();
    logger.dump_backtrace();
    check(out.empty(), "disabled backtrace dumps nothing");
}

// 热路径失败必须走 err_handler，而不是 throw / terminate。
auto reports_hot_path_failure() -> void {
    if (!std::filesystem::exists("/dev/full")) {
        std::println("skip: /dev/full unavailable");
        return;
    }

    auto reported = std::string{};
    auto config = ylog::RotatingFileConfig{};
    config.filename = "/dev/full";
    config.err_handler = [&reported](std::string_view message) { reported = std::string(message); };

    auto sink = ylog::RotatingFileSink(config);
    sink.write("hello\n");
    sink.flush();
    check(!reported.empty(), "hot path failure reaches err_handler");
}

// 通用 sink 家族在无异常构建下同样只经 err_handler 上报：配置期失败会终止进程，
// 所以这里覆盖配置成功路径与热路径失败。
auto universal_sinks_behave() -> void {
    auto captured = std::ostringstream{};
    auto ostream_sink = ylog::OstreamSink(ylog::OstreamConfig{.stream = &captured});
    ostream_sink.write("ostream\n");
    ostream_sink.flush();
    check(captured.str() == "ostream\n", "ostream sink writes to the given stream");
    check(ostream_sink.color_mode() == ylog::ColorMode::Never, "ostream sink defaults to no color");

    auto null_output =
        ylog::AnySink(ylog::NullSink{}, std::make_unique<ylog::PatternFormatter>("%v"));
    null_output.write(
        ylog::Message(ylog::Level::Info, "n", {}, "dropped", std::chrono::system_clock::now()));
    null_output.flush();

    // 上色只发生在 `%^`/`%$` 的区间内，且只在 sink 接受颜色时。
    auto colored = std::ostringstream{};
    auto color_sink = ylog::OstreamSink(
        ylog::OstreamConfig{.stream = &colored, .color = ylog::ColorMode::Always});
    auto color_any =
        ylog::AnySink(std::move(color_sink), std::make_unique<ylog::PatternFormatter>("%^%v%$"));
    color_any.write(
        ylog::Message(ylog::Level::Warning, "n", {}, "warn", std::chrono::system_clock::now()));
    check(colored.str() == "\x1b[33mwarn\x1b[0m\n", "color mode wraps the marked range");

    // Automatic 在配置期定型，因此这里能读到确定的两态之一。
    check(ylog::StdoutSink{}.color_mode() != ylog::ColorMode::Automatic,
          "stdout sink resolves Automatic at configuration");

    if (!std::filesystem::exists("/dev/full")) {
        std::println("skip: /dev/full unavailable");
        return;
    }

    auto reports = std::make_shared<std::atomic<int>>(0);
    auto full = std::ofstream("/dev/full", std::ios::out | std::ios::binary);
    auto failing = ylog::OstreamSink(ylog::OstreamConfig{
        .stream = &full,
        .err_handler =
            [reports](std::string_view) { reports->fetch_add(1, std::memory_order_relaxed); },
    });
    failing.write("first\n");
    failing.flush();
    failing.write("second\n");
    failing.flush();
    check(reports->load(std::memory_order_relaxed) == 1, "ostream sink reports a failure once");
}

// 公共面在无异常构建下同样可用：should_log 守门、sink 下标接口、set_formatter 扇出、
// flush_on 的计数。
auto logger_public_surface_behaves() -> void {
    struct CountingFlushSink {
        std::shared_ptr<std::atomic<int>> flushes;
        auto write(std::string_view) -> void {}
        auto flush() -> void { flushes->fetch_add(1, std::memory_order_relaxed); }
    };

    auto first = std::string{};
    auto second = std::string{};
    auto flushes = std::make_shared<std::atomic<int>>(0);

    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "noexc-surface",
        .sinks = ylog::make_sinks(ylog::AnySink{Capture{&first}}, ylog::AnySink{Capture{&second}},
                                  ylog::AnySink{CountingFlushSink{flushes}}),
    });
    check(!logger.should_log(ylog::Level::Debug), "should_log rejects below the level");
    check(logger.should_log(ylog::Level::Info), "should_log accepts at the level");
    check(logger.sink_count() == 3, "sink_count() sees exactly the configured sinks");

    logger.set_formatter(std::make_unique<ylog::PatternFormatter>("%l|%v"));
    logger.info({}, "hello");
    check(first == "Info|hello\n" && second == "Info|hello\n",
          "set_formatter fans out to every sink");

    // 每 sink 级别闸门同样只在配置期改元素，不依赖异常。
    logger.set_sink_level(1, ylog::Level::Warning);
    check(logger.sink_level(1) == ylog::Level::Warning, "per-sink level is readable");
    logger.info({}, "filtered-by-sink");
    check(first == "Info|hello\nInfo|filtered-by-sink\n" && second == "Info|hello\n",
          "per-sink level filters only that sink");

    logger.flush_on(ylog::Level::Error);
    logger.warning({}, "below the threshold");
    check(flushes->load(std::memory_order_relaxed) == 0,
          "flush_on does not flush below the threshold");
    logger.error({}, "at the threshold");
    check(flushes->load(std::memory_order_relaxed) == 1, "flush_on flushes at the threshold");
}

// 通用 sink 的两种新目的地：回调与环形缓冲。无异常构建下回调不捕获异常
// （抛出即终止是既定口径），这里只覆盖配置成功的正常路径。
auto generic_sinks_behave() -> void {
    auto seen = std::string{};
    auto store = ylog::RingBufferStore(2);

    auto config = ylog::CallbackConfig{};
    config.fn = [&seen](std::string_view line) { seen += line; };

    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "noexc-generic",
        .sinks = ylog::make_sinks(ylog::AnySink{ylog::CallbackSink(config), "%v"},
                                  ylog::AnySink{ylog::RingBufferSink(store), "%v"}),
    });
    logger.info({}, "generic");
    logger.flush();

    check(seen == "generic\n", "callback sink receives the formatted line");
    auto lines = store.last(2);
    check(lines.size() == 1 && lines[0] == "generic\n", "ring buffer sink stores the line");
}

// 环境变量级别在无异常构建下同样只上报、不终止：非法项被跳过，合法项照常生效。
// 这正是「拼错一个环境变量不该杀掉宿主程序」的落点——配置失败会终止进程，所以
// 运行期输入必须在进入配置面之前就被分成「能配的」与「上报的」两类。
auto env_levels_behave() -> void {
    auto& registry = ylog::Registry::instance();
    auto logger = registry.create(ylog::LoggerConfig{.name = "noexc-env"});

    auto guard = test_env::Guard{"YLOG_LEVEL"};
    guard.set("noexc-env=Debug,noexc-env=Verbose");
    ylog::load_env_levels();

    check(logger->level() == ylog::Level::Debug, "env levels apply the legal entry");
    check(registry.drop("noexc-env"), "env levels leave the registry untouched");
}

// 无异常构建下配置失败是 assert + println + terminate：断言只表达前置条件，
// NDEBUG 下会被编译掉，终止是无条件的。这条路径无法在进程内自检（一旦触发就没了），
// 只能靠文件顶部的 static_assert 确认开关口径；此处不构造非法配置。

// 只解析非负整数：行格式由本文件的生产者决定，不用 std::stoi（它靠异常报错）。
auto parse_non_negative(std::string_view text) -> int {
    if (text.empty()) {
        return -1;
    }
    auto value = 0;
    for (auto ch : text) {
        if (ch < '0' || ch > '9') {
            return -1;
        }
        value = value * 10 + (ch - '0');
    }
    return value;
}

// 计量 sink：记录每条落盘行的 (生产者, 序号)，用于总量与 FIFO 断言。
struct MeasuredSink {
    struct State {
        std::mutex mutex;
        std::vector<std::pair<int, int>> lines;
    };

    std::shared_ptr<State> state;

    auto write(std::string_view line) -> void {
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
            line.remove_suffix(1);
        }
        auto separator = line.find('-');
        if (separator == std::string_view::npos) {
            return;
        }
        auto producer = parse_non_negative(line.substr(0, separator));
        auto sequence = parse_non_negative(line.substr(separator + 1));
        std::lock_guard lock(state->mutex);
        state->lines.emplace_back(producer, sequence);
    }

    auto flush() -> void {}
};

auto snapshot(MeasuredSink::State& state) -> std::vector<std::pair<int, int>> {
    std::lock_guard lock(state.mutex);
    return state.lines;
}

// 上报计数：err_handler 可能被多个生产者线程并发调用。每次冒烟只跑一种策略、
// 场景里也没有别的失败来源，所以只数次数，不对文案做子串匹配——文案不是契约。
struct ReportCounter {
    std::shared_ptr<std::atomic<int>> count = std::make_shared<std::atomic<int>>(0);

    auto handler() const -> ylog::ErrorHandler {
        auto captured = count;
        return [captured](std::string_view) { captured->fetch_add(1, std::memory_order_relaxed); };
    }

    auto load() const -> int { return count->load(std::memory_order_relaxed); }
};

// 并发冒烟：4 个生产者 × 50 条，队列容量 16。口径是「投递数 + 丢弃/覆盖数 == 生产数」，
// 外加同一生产者内序号严格递增（单工作线程取出即队列顺序）。
// 注意：总产量大于容量不代表队列一定填满——worker 及时取走时零丢弃是合法结果，
// 所以这里不断言 dropped > 0；确定性溢出由 deterministic_overflow 用阻塞 sink 覆盖。
auto smoke_concurrent_producers(ylog::OverflowPolicy policy, std::string_view label) -> void {
    constexpr auto producer_count = 4;
    constexpr auto per_producer = 50;
    constexpr auto total = producer_count * per_producer;

    auto state = std::make_shared<MeasuredSink::State>();
    auto reports = ReportCounter{};

    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = std::string(label),
        .queue_capacity = 16,
        .overflow_policy = policy,
        .err_handler = reports.handler(),
        .sinks = ylog::make_sinks(ylog::AnySink{MeasuredSink{state}, "%v"}),
    });

    auto producers = std::vector<std::jthread>{};
    for (int producer = 0; producer < producer_count; ++producer) {
        producers.emplace_back([&logger, producer] {
            for (int sequence = 0; sequence < per_producer; ++sequence) {
                logger.info({}, "{}-{}", producer, sequence);
            }
        });
    }
    // Block 策略下若唤醒丢失，这里会挂住而不是失败；ctest 的 TIMEOUT 是兜底。
    for (auto& producer : producers) {
        producer.join();
    }

    logger.flush();  // 屏障：返回时已入队的行全部落盘

    auto lines = snapshot(*state);
    // 本场景里唯一的上报来源就是溢出丢弃，计数即丢弃数。
    auto dropped = reports.load();

    check(lines.size() + static_cast<std::size_t>(dropped) == static_cast<std::size_t>(total),
          std::format("{}: 投递数 + 丢弃数 == 生产数", label));
    if (policy == ylog::OverflowPolicy::Block) {
        check(lines.size() == static_cast<std::size_t>(total), "Block: 一条不丢");
        check(dropped == 0, "Block: 不应有任何溢出上报");
    }

    auto last_sequence = std::array<int, producer_count>{};
    last_sequence.fill(-1);
    auto ordered = true;
    for (const auto& [producer, sequence] : lines) {
        if (producer < 0 || producer >= producer_count ||
            sequence <= last_sequence[static_cast<std::size_t>(producer)]) {
            ordered = false;
            break;
        }
        last_sequence[static_cast<std::size_t>(producer)] = sequence;
    }
    check(ordered, std::format("{}: 同一生产者内按 FIFO 落盘", label));
}

// 第一个 write 卡住 worker，之后的入队不可能被及时取走：容量 2 再加 3 条，
// 两种非阻塞策略都必然丢弃。不依赖产出速度与调度。
struct GatedCountingSink {
    std::shared_ptr<std::atomic<bool>> entered = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::binary_semaphore> release = std::make_shared<std::binary_semaphore>(0);
    std::shared_ptr<std::atomic<int>> lines = std::make_shared<std::atomic<int>>(0);

    auto write(std::string_view) -> void {
        lines->fetch_add(1, std::memory_order_relaxed);
        if (!entered->exchange(true, std::memory_order_acq_rel)) {
            release->acquire();
        }
    }
    auto flush() -> void {}
};

auto deterministic_overflow(ylog::OverflowPolicy policy, std::string_view label) -> void {
    auto gate = GatedCountingSink{};
    auto reports = ReportCounter{};
    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = std::string(label),
        .queue_capacity = 2,
        .overflow_policy = policy,
        .err_handler = reports.handler(),
        .sinks = ylog::make_sinks(ylog::AnySink{gate, "%v"}),
    });

    logger.info({}, "0");  // worker 取走这一条并卡在 write
    for (auto spin = 0; spin < 1000 && !gate.entered->load(std::memory_order_acquire); ++spin) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(gate.entered->load(std::memory_order_acquire), "worker 进入被闸门卡住的 write");

    for (int index = 1; index <= 5; ++index) {
        logger.info({}, "{}", index);
    }
    auto dropped = reports.load();
    check(dropped > 0, std::format("{}: 阻塞 worker 时小容量必然溢出", label));

    gate.release->release();
    logger.flush();
    check(gate.lines->load(std::memory_order_relaxed) + dropped == 6,
          std::format("{}: 投递数 + 丢弃数 == 生产数", label));
}

// 无异常构建下 sink 不抛，写失败只能经 sink 自己的 err_handler 上报；
// 关键在于工作线程不被这种失败杀掉，flush 仍能作为屏障返回。
auto async_survives_sink_write_failure() -> void {
    if (!std::filesystem::exists("/dev/full")) {
        std::println("skip: /dev/full unavailable");
        return;
    }

    auto state = std::make_shared<MeasuredSink::State>();
    auto sink_reports = std::make_shared<std::atomic<int>>(0);
    auto logger_reports = ReportCounter{};

    auto sink_config = ylog::RotatingFileConfig{};
    sink_config.filename = "/dev/full";
    sink_config.max_size = std::size_t{1} << 20;  // 够大，避免触发 rotate 分支
    sink_config.err_handler = [sink_reports](std::string_view) {
        sink_reports->fetch_add(1, std::memory_order_relaxed);
    };

    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async-sink-failure",
        .err_handler = logger_reports.handler(),
        .sinks = ylog::make_sinks(ylog::AnySink{ylog::RotatingFileSink(sink_config), "%v"},
                                  ylog::AnySink{MeasuredSink{state}, "%v"}),
    });

    logger.info({}, "0-0");
    logger.info({}, "0-1");
    logger.flush();

    check(sink_reports->load(std::memory_order_relaxed) > 0,
          "sink 写失败经注入的 err_handler 上报");
    check(snapshot(*state).size() == 2, "另一个 sink 不受失败影响");
    check(logger_reports.load() == 0, "sink 失败不经 AsyncLogger 的 err_handler 转手");
}

}  // namespace

auto main() -> int {
    auto out = std::string{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "noexc",
        .sinks = ylog::make_sinks(ylog::AnySink{Capture{&out}, "%v"}),
    });
    logger.info({}, "hello {}", 42);
    check(out == "hello 42\n", "info message reaches sink");

    out.clear();
    logger.debug({}, "filtered");
    check(out.empty(), "below-level message is filtered");

    // 配置成功路径：无异常构建下正常构造并写出。
    auto directory = temp_directory();
    auto path = directory / "app.log";
    {
        auto sink = ylog::FileSink(path.string());
        sink.write("file\n");
        sink.flush();
    }
    check(read_all(path) == "file\n", "file sink writes");

    // FileConfig 路径：默认追加，truncate_on_open 时清空。
    {
        auto sink = ylog::FileSink(ylog::FileConfig{.filename = path.string()});
        sink.write("appended\n");
        sink.flush();
    }
    check(read_all(path) == "file\nappended\n", "file sink appends by default");

    {
        auto sink =
            ylog::FileSink(ylog::FileConfig{.filename = path.string(), .truncate_on_open = true});
        sink.write("truncated\n");
        sink.flush();
    }
    check(read_all(path) == "truncated\n", "file sink truncates on request");

    auto rotating_config = ylog::RotatingFileConfig{};
    rotating_config.filename = (directory / "rotating.log").string();
    rotating_config.max_size = 16;
    {
        auto sink = ylog::RotatingFileSink(rotating_config);
        sink.write("rotating\n");
        sink.flush();
    }
    check(read_all(directory / "rotating.log") == "rotating\n", "rotating sink writes");
    std::filesystem::remove_all(directory);

    auto& registry = ylog::Registry::instance();
    auto named = registry.create(ylog::LoggerConfig{.name = "noexc-app"});
    named->set_level(ylog::Level::Debug);
    check(registry.get("noexc-app") == named, "registry stores logger");

    // 异步组件在同一命名空间下注册，两个查找入口互不混淆。
    auto async_named = registry.create_async("noexc-async", ylog::AsyncLoggerConfig{});
    check(registry.get_async("noexc-async") == async_named, "registry stores async logger");
    check(registry.get("noexc-async") == nullptr, "async name is not a sync logger");

    check(registry.drop("noexc-app"), "registry drops logger");
    check(registry.drop("noexc-async"), "registry drops async logger");

    // 接管外部构造的同步 logger：同一个对象进表，drop 之后外部句柄仍然可用。
    auto adopted_output = std::string{};
    auto adopted = std::make_shared<ylog::Logger>(ylog::LoggerConfig{
        .name = "noexc-adopted",
        .sinks = ylog::make_sinks(ylog::AnySink{Capture{&adopted_output}, "%v"}),
    });
    registry.adopt(adopted);
    check(registry.get("noexc-adopted") == adopted, "adopt 交出同一个对象");
    check(registry.drop("noexc-adopted"), "接管的条目可摘除");
    adopted->info({}, "kept");
    check(adopted_output == "kept\n", "drop 之后外部句柄仍然可用");

    // 默认槽位可替换：旧句柄交回调用方，自由函数随即跟着原子缓存切到新对象。
    registry.default_logger();  // 先把旧槽位逼出来，替换才有对象可交回
    auto replaced_output = std::string{};
    auto replaced = std::make_shared<ylog::Logger>(ylog::LoggerConfig{
        .name = "noexc-default",
        .sinks = ylog::make_sinks(ylog::AnySink{Capture{&replaced_output}, "%v"}),
    });
    auto previous = registry.replace_default_logger(replaced);
    check(previous != nullptr, "replace_default_logger 交回旧句柄");

    ylog::info({}, "replaced");
    check(replaced_output == "replaced\n", "替换后自由函数写入新默认对象");
    check(&ylog::default_logger() == replaced.get(), "default_logger() 返回新对象");

    check(registry.replace_default_logger(std::move(previous)) == replaced,
          "换回原对象时交回的正是被替换掉的那个句柄");

    // 异步基础路径：构造 → 记录 → flush，flush 返回时行必须已落盘。
    auto async_state = std::make_shared<MeasuredSink::State>();
    {
        auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
            .name = "noexc-async-direct",
            .sinks = ylog::make_sinks(ylog::AnySink{MeasuredSink{async_state}, "%v"}),
        });
        logger.info({}, "0-0");
        logger.info({}, "0-1");
        logger.flush();
        check(snapshot(*async_state).size() == 2, "flush 返回时行已落盘");
    }
    check(snapshot(*async_state).size() == 2, "析构排空不重复投递");

    smoke_concurrent_producers(ylog::OverflowPolicy::Block, "block");
    smoke_concurrent_producers(ylog::OverflowPolicy::OverrunOldest, "overrun_oldest");
    smoke_concurrent_producers(ylog::OverflowPolicy::DiscardNew, "discard_new");
    deterministic_overflow(ylog::OverflowPolicy::OverrunOldest, "overrun_oldest_blocked");
    deterministic_overflow(ylog::OverflowPolicy::DiscardNew, "discard_new_blocked");
    async_survives_sink_write_failure();

    reports_hot_path_failure();
    mdc_behaves();
    env_levels_behave();
    backtrace_behaves();
    universal_sinks_behave();
    logger_public_surface_behaves();
    generic_sinks_behave();

    if (failures != 0) {
        std::println(std::cerr, "{} check(s) failed", failures);
        return 1;
    }
    std::println("noexc checks passed");
    return 0;
}
