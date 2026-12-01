#include "gtest/gtest.h"

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

import std;
import ylog;
import test_support;

namespace {

// 只数 format 次数、固定输出一行的 formatter：用来证明被过滤的消息没进格式化。
class CountingFormatter final : public ylog::Formatter {
public:
    explicit CountingFormatter(std::atomic<int>* calls) : calls_(calls) {}

    auto format(const ylog::Message&, std::string& dest) -> ylog::ColorRange override {
        calls_->fetch_add(1, std::memory_order_relaxed);
        dest += "formatted\n";
        return {};
    }

    auto clone() const -> std::unique_ptr<ylog::Formatter> override {
        return std::make_unique<CountingFormatter>(*this);
    }

    auto pattern() const -> std::string_view override { return "%v"; }

private:
    std::atomic<int>* calls_;
};

auto make_message(ylog::Level level) -> ylog::Message {
    return ylog::Message(level, "n", {}, "msg", std::chrono::system_clock::now());
}

}  // namespace

TEST(SinkTest, FormatterSeamRejectsEmptyFormatter) {
    auto captured = std::string{};
    auto any =
        ylog::AnySink(CaptureSink{&captured}, std::make_unique<ylog::PatternFormatter>("%v"));

    EXPECT_THROW(any.set_formatter(nullptr), std::invalid_argument);

    // 拒绝之后原 formatter 仍在：这次违约不改变 sink 的可用状态。
    any.write(ylog::Message(ylog::Level::Info, "n", {}, "still", std::chrono::system_clock::now()));
    EXPECT_EQ(captured, "still\n");
}

TEST(GenericSinkTest, FanOutKeepsConfiguredSinkOrder) {
    auto order = std::string{};
    auto store = ylog::RingBufferStore(4);

    auto first = ylog::CallbackConfig{};
    first.fn = [&order](std::string_view) { order += "first;"; };
    auto second = ylog::CallbackConfig{};
    second.fn = [&order](std::string_view) { order += "second;"; };

    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "fan-out",
        .sinks = ylog::make_sinks(ylog::AnySink{ylog::CallbackSink(first), "%v"},
                                  ylog::AnySink{ylog::RingBufferSink(store), "%v"},
                                  ylog::AnySink{ylog::CallbackSink(second), "%v"}),
    });

    logger.info({}, "msg");

    EXPECT_EQ(order, "first;second;");
    EXPECT_EQ(store.last(1), std::vector<std::string>{"msg\n"});
}

TEST(SinkLevelTest, BelowThresholdSinkIsSkipped) {
    auto all = std::string{};
    auto warnings = std::string{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "per-sink-level",
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&all}, "%v"},
                                  ylog::AnySink{CaptureSink{&warnings}, "%v"}),
    });

    // 新 sink 默认 Trace：不过滤，既有配置的写入行为不变。
    EXPECT_EQ(logger.sink_level(1), ylog::Level::Trace);

    logger.set_sink_level(1, ylog::Level::Warning);
    EXPECT_EQ(logger.sink_level(1), ylog::Level::Warning);

    logger.info({}, "info");
    logger.warning({}, "warn");
    logger.flush();

    // 同一条消息只进入满足阈值的那一个 sink。
    EXPECT_EQ(all, "info\nwarn\n");
    EXPECT_EQ(warnings, "warn\n");
}

TEST(SinkLevelTest, LoggerLevelGatesBeforeSinkLevel) {
    auto out = std::string{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "logger-level-first",
        .level = ylog::Level::Warning,
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&out}, "%v"}),
    });
    // sink 闸门放到最宽，logger 的 should_log 仍然先拦下低于 logger 级别的消息。
    logger.set_sink_level(0, ylog::Level::Trace);

    logger.info({}, "filtered by logger");
    logger.warning({}, "kept");
    logger.flush();

    EXPECT_EQ(out, "kept\n");
}

TEST(SinkLevelTest, LoggerSetLevelDoesNotTouchSinkLevels) {
    auto out = std::string{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "level-independence",
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&out}, "%v"}),
    });
    logger.set_sink_level(0, ylog::Level::Error);

    // 全体 set_level 仍然只改 logger 自己的闸门，sink 阈值各管各的。
    logger.set_level(ylog::Level::Trace);
    logger.warning({}, "warn");
    EXPECT_EQ(out, "");
    logger.error({}, "error");
    EXPECT_EQ(out, "error\n");
}

TEST(SinkLevelTest, FilteredMessageIsNotFormatted) {
    auto calls = std::atomic<int>{0};
    auto out = std::string{};
    auto sink = ylog::AnySink(CaptureSink{&out}, std::make_unique<CountingFormatter>(&calls));
    sink.set_level(ylog::Level::Warning);

    sink.write(make_message(ylog::Level::Info));
    EXPECT_EQ(calls.load(std::memory_order_relaxed), 0);
    EXPECT_TRUE(out.empty());

    sink.write(make_message(ylog::Level::Warning));
    EXPECT_EQ(calls.load(std::memory_order_relaxed), 1);
    EXPECT_EQ(out, "formatted\n");
}

TEST(SinkLevelTest, OutOfRangeIndexIsRejected) {
    auto out = std::string{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "sink-level-index",
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&out}, "%v"}),
    });

    EXPECT_THROW(logger.set_sink_level(1, ylog::Level::Info), std::invalid_argument);
    EXPECT_THROW(logger.sink_level(1), std::invalid_argument);
}

TEST(SinkLevelTest, GateAppliesOnAsyncWorker) {
    auto verbose = AsyncRecordingSink{std::make_shared<AsyncRecordingSink::State>()};
    auto severe = AsyncRecordingSink{std::make_shared<AsyncRecordingSink::State>()};

    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async-per-sink-level",
        .sinks = ylog::make_sinks(ylog::AnySink{verbose, "%v"}, ylog::AnySink{severe, "%v"}),
    });
    logger.set_sink_level(1, ylog::Level::Error);

    logger.info({}, "info");
    logger.error({}, "error");
    logger.flush();  // 屏障：返回时两行都已投递给 sink

    EXPECT_EQ(verbose.snapshot(), (std::vector<std::string>{"info\n", "error\n"}));
    EXPECT_EQ(severe.snapshot(), (std::vector<std::string>{"error\n"}));
}

TEST(SinkLevelConcurrencyTest, LevelChangesRaceFreeWithWrites) {
    auto out = std::string{};
    auto sink = ylog::AnySink(CaptureSink{&out}, std::make_unique<ylog::PatternFormatter>("%v"));

    constexpr int thread_count = 4;
    constexpr int per_thread = 200;

    auto writers = std::vector<std::jthread>{};
    for (int tid = 0; tid < thread_count; ++tid) {
        writers.emplace_back([&sink] {
            for (int i = 0; i < per_thread; ++i) {
                sink.write(make_message(ylog::Level::Info));
            }
        });
    }
    // 配置与写入并发：TSan 构建下这条用例的红线是数据竞争，而不是写入了多少行。
    auto flip = std::jthread([&sink] {
        for (int i = 0; i < 2000; ++i) {
            sink.set_level(i % 2 == 0 ? ylog::Level::Warning : ylog::Level::Trace);
        }
    });
    flip.join();
    for (auto& writer : writers) {
        writer.join();
    }

    // 末态可读、且只可能是两个阈值之一；被过滤的行不会出现在输出里。
    auto final_level = sink.level();
    EXPECT_TRUE(final_level == ylog::Level::Warning || final_level == ylog::Level::Trace);
    for (auto pos = std::size_t{0}; pos < out.size();) {
        auto end = out.find('\n', pos);
        ASSERT_NE(end, std::string::npos) << "unterminated line at offset " << pos;
        EXPECT_EQ(std::string_view(out).substr(pos, end - pos), "msg");
        pos = end + 1;
    }
}

TEST(SinkTest, SinkSetIsStructurallyImmutable) {
    // 「结构不可变」由类型保证：可移动构造（vector 扩容需要），不可移动赋值
    // （集合只能经下标接口配置元素）。
    static_assert(std::is_move_constructible_v<ylog::AnySink>);
    static_assert(!std::is_move_assignable_v<ylog::AnySink>);
}

TEST(SinkTest, ConceptCheck) {
    static_assert(ylog::Sink<ylog::StdoutSink>);
    static_assert(ylog::Sink<ylog::FileSink>);

    struct GoodSink {
        auto write(std::string_view) -> void {}
    };
    struct BadSink {
        auto write(int) -> void {}
    };
    static_assert(ylog::Sink<GoodSink>);
    static_assert(!ylog::Sink<BadSink>);
}

TEST(SinkTest, NullSinkWritesNothingAnywhere) {
    static_assert(ylog::Sink<ylog::NullSink>);

    auto to_stdout = std::ostringstream{};
    auto to_stderr = std::ostringstream{};
    auto* saved_out = std::cout.rdbuf(to_stdout.rdbuf());
    auto* saved_err = std::cerr.rdbuf(to_stderr.rdbuf());

    auto sink = ylog::AnySink(ylog::NullSink{}, std::make_unique<ylog::PatternFormatter>("%v"));
    sink.write(
        ylog::Message(ylog::Level::Info, "n", {}, "dropped", std::chrono::system_clock::now()));
    sink.flush();

    std::cout.rdbuf(saved_out);
    std::cerr.rdbuf(saved_err);
    EXPECT_TRUE(to_stdout.str().empty());
    EXPECT_TRUE(to_stderr.str().empty());
}

TEST(SinkTest, NullSinkDoesNotChangeOtherLoggerBehaviour) {
    auto output = std::string{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "null-sink",
        .sinks = ylog::make_sinks(ylog::AnySink{ylog::NullSink{}, "%v"},
                                  ylog::AnySink{CaptureSink{&output}, "%v"}),
    });

    logger.debug({}, "filtered");
    logger.info({}, "kept");
    logger.flush();

    EXPECT_EQ(output, "kept\n");
}

TEST(SinkTest, ColorModeIsAnOptionalSinkProtocol) {
    struct ColoringSink {
        auto write(std::string_view) -> void {}
        auto color_mode() const -> ylog::ColorMode { return ylog::ColorMode::Always; }
    };

    auto plain = ylog::AnySink(ylog::NullSink{});
    EXPECT_EQ(plain.color_mode(), ylog::ColorMode::Never);

    auto coloring = ylog::AnySink(ColoringSink{});
    EXPECT_EQ(coloring.color_mode(), ylog::ColorMode::Always);
}

TEST(SinkConcurrencyTest, ConcurrentWritesKeepEveryLineIntact) {
    std::string output;
    auto sink = ylog::AnySink(CaptureSink{&output}, std::make_unique<ylog::PatternFormatter>("%v"));

    constexpr int thread_count = 4;
    constexpr int per_thread = 200;
    auto produce = [&sink](int tid) {
        for (int i = 0; i < per_thread; ++i) {
            auto payload = std::format("{}-{:04d}-{}", tid, i, std::string(40, 'x'));
            auto message = ylog::Message(ylog::Level::Info, "n", {}, payload,
                                         std::chrono::system_clock::now());
            sink.write(message);
        }
    };

    auto pool = std::vector<std::thread>{};
    for (int tid = 0; tid < thread_count; ++tid) {
        pool.emplace_back(produce, tid);
    }
    for (auto& worker : pool) {
        worker.join();
    }

    auto seen = std::set<std::pair<int, int>>{};
    std::size_t pos = 0;
    while (pos < output.size()) {
        auto end = output.find('\n', pos);
        ASSERT_NE(end, std::string::npos) << "unterminated line at offset " << pos;
        auto line = std::string_view(output).substr(pos, end - pos);
        auto parsed = parse_probe_line(line);
        ASSERT_TRUE(parsed.has_value()) << "clobbered line: " << std::string(line);
        EXPECT_EQ(parsed->payload, std::string(40, 'x')) << "payload corrupted in " << line;
        EXPECT_TRUE(seen.emplace(parsed->producer, parsed->sequence).second)
            << "duplicate line " << line;
        pos = end + 1;
    }
    EXPECT_EQ(seen.size(), static_cast<std::size_t>(thread_count) * per_thread);
}
