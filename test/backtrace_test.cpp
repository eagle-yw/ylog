// 回溯的公开行为：固定容量与捕获顺序、捕获点快照（文本 / 来源 / MDC / 线程 id）、
// dump 时才应用的 sink 级别与 pattern 过滤、关闭后不再记录，以及捕获与 dump 并发。
#include <gtest/gtest.h>

import std;
import ylog;
import test_support;

namespace {

// 每条用例自己收尾：线程局部上下文会活到线程结束，不清理就会跨用例泄漏。
struct MdcScope {
    ~MdcScope() { ylog::mdc::clear(); }
};

// 同步 logger 直写 sink：dump 之前先把实时写出的行清掉，剩下的才是重放。
auto capture_logger(std::string& out,
                    std::string_view pattern = "%v",
                    ylog::Level level = ylog::Level::Info) -> ylog::Logger {
    return ylog::Logger(ylog::LoggerConfig{
        .name = "backtrace",
        .level = level,
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&out}, pattern}),
    });
}

}  // namespace

TEST(BacktraceTest, DumpReplaysTheMostRecentEntriesInCaptureOrder) {
    auto out = std::string{};
    auto logger = capture_logger(out);

    logger.enable_backtrace(3);
    for (auto index = 1; index <= 5; ++index) {
        logger.info({}, "m{}", index);
    }

    out.clear();
    logger.dump_backtrace();
    EXPECT_EQ(out, "m3\nm4\nm5\n");
}

TEST(BacktraceTest, DisabledLoggerDumpsNothing) {
    auto out = std::string{};
    auto logger = capture_logger(out);

    // 未开启是默认状态：热路径只有一次标志读，dump 不产出任何行。
    logger.info({}, "live");
    out.clear();
    logger.dump_backtrace();
    EXPECT_EQ(out, "");
}

TEST(BacktraceTest, ZeroCapacityIsAConfigurationError) {
    auto out = std::string{};
    auto logger = capture_logger(out);

    EXPECT_THROW(logger.enable_backtrace(0), std::invalid_argument);
}

TEST(BacktraceTest, DisableStopsRecordingAndDumping) {
    auto out = std::string{};
    auto logger = capture_logger(out);

    logger.enable_backtrace(4);
    logger.info({}, "kept");
    logger.disable_backtrace();
    logger.info({}, "after-disable");

    out.clear();
    logger.dump_backtrace();
    EXPECT_EQ(out, "");
}

TEST(BacktraceTest, EnablingAgainDiscardsPreviousEntries) {
    auto out = std::string{};
    auto logger = capture_logger(out);

    logger.enable_backtrace(4);
    logger.info({}, "old");
    logger.enable_backtrace(4);
    logger.info({}, "new");

    out.clear();
    logger.dump_backtrace();
    EXPECT_EQ(out, "new\n");
}

TEST(BacktraceTest, DumpCarriesTheCaptureTimeMdc) {
    auto scope = MdcScope{};
    auto out = std::string{};
    auto logger = capture_logger(out, "[%&] %v");

    logger.enable_backtrace(4);
    ylog::mdc::put("request", "42");
    logger.info({}, "one");
    ylog::mdc::clear();

    out.clear();
    logger.dump_backtrace();
    EXPECT_EQ(out, "[request:42] one\n");
}

TEST(BacktraceTest, DumpHonorsSinkLevel) {
    auto out = std::string{};
    auto logger = capture_logger(out, "%v", ylog::Level::Debug);
    logger.set_sink_level(0, ylog::Level::Info);

    logger.enable_backtrace(4);
    logger.debug({}, "hidden");
    logger.info({}, "shown");

    // 捕获不受 sink 级别影响：debug 那条进了环；dump 才按 sink 级别过滤。
    out.clear();
    logger.dump_backtrace();
    EXPECT_EQ(out, "shown\n");
}

TEST(BacktraceTest, DumpUsesEachSinksOwnPattern) {
    auto plain = std::string{};
    auto leveled = std::string{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "backtrace-two-sinks",
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&plain}, "%v"},
                                  ylog::AnySink{CaptureSink{&leveled}, "<%l> %v"}),
    });

    logger.enable_backtrace(2);
    logger.warning({}, "w");

    plain.clear();
    leveled.clear();
    logger.dump_backtrace();
    EXPECT_EQ(plain, "w\n");
    EXPECT_EQ(leveled, "<Warning> w\n");
}

// 条目记录的是捕获点的线程 id，而不是 dump 线程的：dump 在另一个线程调用时，
// %t 必须仍是生产者那一个。
TEST(BacktraceTest, DumpKeepsTheCaptureThreadId) {
    auto out = std::string{};
    auto logger = capture_logger(out, "%t|%v");

    logger.enable_backtrace(4);
    logger.info({}, "live");
    auto live = out;
    out.clear();

    auto worker = std::jthread([&logger] { logger.dump_backtrace(); });
    worker.join();

    auto separator = live.find('|');
    ASSERT_NE(separator, std::string::npos);
    EXPECT_EQ(out, std::format("{}|live\n", live.substr(0, separator)));
}

// 异步组件的回溯同样在捕获点复制：dump 不经过队列，也不需要先 pump。
TEST(BacktraceTest, AsyncDumpIsSynchronousOnTheCallingThread) {
    auto scope = MdcScope{};
    auto out = std::string{};
    auto logger = ylog::ManualPumpLogger(ylog::AsyncLoggerConfig{
        .name = "backtrace-async",
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&out}, "[%&] %v"}),
    });

    logger.enable_backtrace(4);
    ylog::mdc::put("k", "captured");
    logger.info({}, "one");
    logger.info({}, "two");

    logger.dump_backtrace();
    EXPECT_EQ(out, "[k:captured] one\n[k:captured] two\n");

    // 队列里那两条仍在：dump 只读回溯环，不消费队列。
    out.clear();
    logger.pump();
    EXPECT_EQ(out, "[k:captured] one\n[k:captured] two\n");
}

TEST(BacktraceTest, AsyncLoggerCapturesOnTheProducerThread) {
    auto scope = MdcScope{};
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto sink = AsyncRecordingSink{state};
    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "backtrace-worker",
        .sinks = ylog::make_sinks(ylog::AnySink{sink, "[%&] %v"}),
    });

    logger.enable_backtrace(4);
    ylog::mdc::put("k", "producer");
    logger.info({}, "one");
    logger.flush();
    ylog::mdc::clear();

    logger.dump_backtrace();
    auto lines = sink.snapshot();
    // 第一条是 flush 之前的实时投递，第二条才是 dump 的重放。
    ASSERT_EQ(lines.size(), 2U);
    EXPECT_EQ(lines[1], "[k:producer] one\n");
}

// 并发验收：生产者持续捕获、另一线程持续 dump。TSan 下必须无报告，
// 且每条重放行的宽度合法（条目内容不会在半写状态下被读到）。
TEST(BacktraceTest, ConcurrentRecordAndDumpDoNotRace) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto sink = AsyncRecordingSink{state};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "backtrace-concurrent",
        .sinks = ylog::make_sinks(ylog::AnySink{sink, "%v"}),
    });

    logger.enable_backtrace(8);

    constexpr auto producer_count = 4;
    constexpr auto per_producer = 200;
    auto producers = std::vector<std::jthread>{};
    for (auto producer = 0; producer < producer_count; ++producer) {
        producers.emplace_back([&logger, producer] {
            for (auto sequence = 0; sequence < per_producer; ++sequence) {
                logger.info({}, "p{}-{}", producer, sequence);
            }
        });
    }

    for (auto round = 0; round < 200; ++round) {
        logger.dump_backtrace();
    }
    for (auto& producer : producers) {
        producer.join();
    }
    logger.dump_backtrace();

    auto lines = sink.snapshot();
    ASSERT_FALSE(lines.empty());
    for (const auto& line : lines) {
        // 重放行只能是完整的 "p<数字>-<数字>\n"，半写状态会破坏这个形状。
        EXPECT_TRUE(line.starts_with('p'));
        EXPECT_EQ(line.back(), '\n');
    }
}
