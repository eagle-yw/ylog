// MDC 的公开行为：线程局部上下文、%& 渲染，以及异步路径在 Message 构造点的快照语义。
#include <gtest/gtest.h>

import std;
import ylog;
import test_support;

namespace {

// 每条用例自己收尾：线程局部上下文会活到线程结束，不清理就会跨用例泄漏。
struct MdcScope {
    ~MdcScope() { ylog::mdc::clear(); }
};

}  // namespace

TEST(MdcTest, ContextRoundTripsThroughThePublicApi) {
    auto scope = MdcScope{};
    ylog::mdc::clear();

    EXPECT_EQ(ylog::mdc::get_context(), "");
    EXPECT_EQ(ylog::mdc::get("missing"), "");

    ylog::mdc::put("request", "42");
    EXPECT_EQ(ylog::mdc::get("request"), "42");
    EXPECT_EQ(ylog::mdc::get_context(), "request:42");

    // 覆盖已有 key 不改变顺序，新 key 按字典序插入——与 spdlog 的 std::map 同序。
    ylog::mdc::put("user", "alice");
    EXPECT_EQ(ylog::mdc::get_context(), "request:42 user:alice");
    ylog::mdc::put("request", "43");
    EXPECT_EQ(ylog::mdc::get_context(), "request:43 user:alice");

    ylog::mdc::clear();
    EXPECT_EQ(ylog::mdc::get_context(), "");
}

TEST(MdcTest, ContextIsPerThread) {
    auto scope = MdcScope{};
    ylog::mdc::put("main", "0");

    constexpr auto thread_count = 4;
    auto contexts = std::array<std::string, thread_count>{};
    auto workers = std::vector<std::jthread>{};
    for (auto index = 0; index < thread_count; ++index) {
        workers.emplace_back([&contexts, index] {
            ylog::mdc::put("t", std::to_string(index));
            contexts[static_cast<std::size_t>(index)] = ylog::mdc::get_context();
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }

    for (auto index = 0; index < thread_count; ++index) {
        EXPECT_EQ(contexts[static_cast<std::size_t>(index)], std::format("t:{}", index));
    }
    // 每个线程一份上下文：工作线程的写入不影响主线程。
    EXPECT_EQ(ylog::mdc::get_context(), "main:0");
}

TEST(MdcTest, PatternFlagRendersTheContext) {
    auto scope = MdcScope{};
    auto out = std::string{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "mdc-sync",
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&out}, "[%&] %v"}),
    });

    ylog::mdc::put("trace", "abc");
    logger.info({}, "hello");
    EXPECT_EQ(out, "[trace:abc] hello\n");

    // 空上下文输出空串：既不留裸 flag，也不留分隔符。
    ylog::mdc::clear();
    out.clear();
    logger.info({}, "hello");
    EXPECT_EQ(out, "[] hello\n");
}

// 投递发生在调用线程时最容易暴露「格式期读线程局部」的实现：两条消息在同一个
// 线程上生产、在同一个线程上投递，线程局部上下文在投递前已经被改成第二条的值。
TEST(MdcTest, AsyncSnapshotKeepsTheProducerContext) {
    auto scope = MdcScope{};
    auto out = std::string{};
    auto logger = ylog::ManualPumpLogger(ylog::AsyncLoggerConfig{
        .name = "mdc-async",
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&out}, "[%&] %v"}),
    });

    ylog::mdc::put("k", "first");
    logger.info({}, "one");
    ylog::mdc::put("k", "second");
    logger.info({}, "two");

    logger.pump();
    EXPECT_EQ(out, "[k:first] one\n[k:second] two\n");
}

TEST(MdcTest, AsyncWorkerPrintsTheProducerContext) {
    auto scope = MdcScope{};
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto sink = AsyncRecordingSink{state};
    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "mdc-workers",
        .sinks = ylog::make_sinks(ylog::AnySink{sink, "%v|%&"}),
    });

    constexpr auto thread_count = 4;
    constexpr auto per_thread = 8;
    auto workers = std::vector<std::jthread>{};
    for (auto index = 0; index < thread_count; ++index) {
        workers.emplace_back([&logger, index] {
            auto name = std::to_string(index);
            ylog::mdc::put("t", name);
            for (auto round = 0; round < per_thread; ++round) {
                logger.info({}, "{}-{}", name, round);
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    logger.flush();

    auto lines = sink.snapshot();
    ASSERT_EQ(lines.size(), static_cast<std::size_t>(thread_count * per_thread));
    for (const auto& line : lines) {
        auto separator = line.find('|');
        ASSERT_NE(separator, std::string::npos);
        // 载荷是生产者号-序号；上下文必须属于同一个生产者。
        auto payload = line.substr(0, separator);
        auto producer = payload.substr(0, payload.find('-'));
        EXPECT_EQ(line.substr(separator + 1), std::format("t:{}\n", producer));
    }
}

// clear 只影响当前线程的后续记录，已入队的消息保留各自的生产者快照。
TEST(MdcTest, ClearDoesNotRewriteQueuedMessages) {
    auto scope = MdcScope{};
    auto out = std::string{};
    auto logger = ylog::ManualPumpLogger(ylog::AsyncLoggerConfig{
        .name = "mdc-clear",
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&out}, "[%&] %v"}),
    });

    ylog::mdc::put("k", "v");
    logger.info({}, "before");
    ylog::mdc::clear();
    logger.pump();

    EXPECT_EQ(out, "[k:v] before\n");
}
