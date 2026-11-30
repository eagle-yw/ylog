#include "gtest/gtest.h"

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

import std;
import ylog;
import test_support;

TEST(AsyncLoggerTest, ConfigDefaultsMatchTheSpec) {
    auto config = ylog::AsyncLoggerConfig{.name = "async"};

    EXPECT_EQ(config.level, ylog::Level::Info);
    EXPECT_EQ(config.queue_capacity, std::size_t{8192});
    EXPECT_EQ(config.overflow_policy, ylog::OverflowPolicy::Block);
    EXPECT_TRUE(static_cast<bool>(config.err_handler));
}

TEST(AsyncLoggerTest, RejectsZeroQueueCapacity) {
    auto config = ylog::AsyncLoggerConfig{.name = "async", .queue_capacity = 0};

    EXPECT_THROW(ylog::AsyncLogger{std::move(config)}, std::invalid_argument);
}

TEST(AsyncLoggerTest, RejectsUnknownOverflowPolicy) {
    auto config = ylog::AsyncLoggerConfig{.name = "async"};
    config.overflow_policy = static_cast<ylog::OverflowPolicy>(42);

    EXPECT_THROW(ylog::AsyncLogger{std::move(config)}, std::invalid_argument);
}

TEST(AsyncLoggerTest, ExposesNameAndLevel) {
    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{.name = "async"});

    EXPECT_EQ(logger.name(), "async");
    EXPECT_EQ(logger.level(), ylog::Level::Info);

    logger.set_level(ylog::Level::Warning);

    EXPECT_EQ(logger.level(), ylog::Level::Warning);
}

TEST(AsyncLoggerTest, ShouldLogFollowsLevel) {
    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{.name = "async-should-log"});

    EXPECT_FALSE(logger.should_log(ylog::Level::Debug));
    EXPECT_TRUE(logger.should_log(ylog::Level::Info));

    logger.set_level(ylog::Level::Trace);
    EXPECT_TRUE(logger.should_log(ylog::Level::Trace));
    EXPECT_TRUE(logger.should_log(ylog::Level::Critical));
}

TEST(AsyncLoggerTest, SinksAreFixedAtConstruction) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto view = AsyncRecordingSink{state};
    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async-sinks", .sinks = ylog::make_sinks(ylog::AnySink{view, "%v"})});

    EXPECT_EQ(logger.sink_count(), 1u);
    EXPECT_EQ(logger.sink_pattern(0), "%v");
}

TEST(AsyncLoggerTest, SinksConfigureIndividually) {
    auto first = std::make_shared<AsyncRecordingSink::State>();
    auto second = std::make_shared<AsyncRecordingSink::State>();
    auto first_sink = AsyncRecordingSink{first};
    auto second_sink = AsyncRecordingSink{second};

    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async-configure",
        .sinks =
            ylog::make_sinks(ylog::AnySink{first_sink, "%v"}, ylog::AnySink{second_sink, "%v"}),
    });

    // 扇出：配置期的 set_formatter 让每个 sink 拿到独立 clone。
    logger.set_formatter(std::make_unique<ylog::PatternFormatter>("%l|%v"));
    logger.info({}, "shared");
    ASSERT_TRUE(first_sink.wait_for(1, std::chrono::milliseconds(1000)));
    ASSERT_TRUE(second_sink.wait_for(1, std::chrono::milliseconds(1000)));
    EXPECT_EQ(first_sink.snapshot().back(), "Info|shared\n");
    EXPECT_EQ(second_sink.snapshot().back(), "Info|shared\n");

    // 逐 sink 配置：下标接口只改一个 sink，不影响另一个。
    logger.set_sink_pattern(0, "%v");
    logger.info({}, "own");
    ASSERT_TRUE(wait_until([&first] {
        std::lock_guard lock(first->mutex);
        return first->lines.size() >= 2;
    }));
    ASSERT_TRUE(wait_until([&second] {
        std::lock_guard lock(second->mutex);
        return second->lines.size() >= 2;
    }));
    EXPECT_EQ(first_sink.snapshot().back(), "own\n");
    EXPECT_EQ(second_sink.snapshot().back(), "Info|own\n");
}

TEST(AsyncLoggerTest, FlushOnFlushesWithoutAnExplicitFlush) {
    auto flushes = std::atomic<int>{0};
    auto recorded = std::make_shared<AsyncRecordingSink::State>();
    auto view = AsyncRecordingSink{recorded};
    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async-flush-on",
        .queue_capacity = 8,
        .sinks = ylog::make_sinks(ylog::AnySink{view, "%v"},
                                  ylog::AnySink{FlushCountingSink{&flushes}})});

    // 默认 Off：消息照常投递，但日志路径一次都不 flush。
    EXPECT_EQ(logger.flush_level(), ylog::Level::Off);
    logger.error({}, "default is off");
    ASSERT_TRUE(view.wait_for(1, std::chrono::milliseconds(1000)));
    EXPECT_EQ(flushes.load(), 0);

    logger.flush_on(ylog::Level::Warning);
    logger.info({}, "below the threshold");
    EXPECT_EQ(flushes.load(), 0);

    logger.warning({}, "at the threshold");
    EXPECT_TRUE(wait_until([&flushes] { return flushes.load() > 0; }));
}

TEST(AsyncLoggerTest, FlushOnDoesNotBlockTheProducer) {
    auto entered = std::atomic<bool>{false};
    auto release = std::counting_semaphore<1>{0};
    auto producer_done = std::atomic<bool>{false};

    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async-flush-on-blocking",
        .queue_capacity = 4,
        .sinks = ylog::make_sinks(ylog::AnySink{GatedFlushSink{&entered, &release}})});
    logger.flush_on(ylog::Level::Info);

    // 队列装得下这三条，所以生产者只可能在「等 flush」上被挡住。
    auto producer = std::thread([&logger, &producer_done] {
        for (int index = 0; index < 3; ++index) {
            logger.info({}, "line {}", index);
        }
        producer_done = true;
    });

    auto entered_in_time = wait_until([&entered] { return entered.load(); });
    auto finished_while_flushing = producer_done.load();

    release.release();
    producer.join();
    logger.stop();

    EXPECT_TRUE(entered_in_time);
    EXPECT_TRUE(finished_while_flushing);
}

TEST(AsyncLoggerTest, DeliversMessageToItsSink) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto view = AsyncRecordingSink{state};

    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async", .sinks = ylog::make_sinks(ylog::AnySink{view, "%v"})});
    logger.info({}, "hello {}", 42);

    ASSERT_TRUE(view.wait_for(1, std::chrono::milliseconds(1000)));

    auto lines = view.snapshot();
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines[0], "hello 42\n");
}

TEST(AsyncLoggerTest, FiltersBelowThresholdBeforeEnqueue) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto view = AsyncRecordingSink{state};

    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async", .sinks = ylog::make_sinks(ylog::AnySink{view, "%v"})});
    logger.set_level(ylog::Level::Warning);
    logger.info({}, "dropped");
    logger.warning({}, "kept");

    // 单工作线程按 FIFO 投递：看到 kept 时，若 dropped 曾入队必然已在其中。
    ASSERT_TRUE(view.wait_for(1, std::chrono::milliseconds(1000)));

    auto lines = view.snapshot();
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines[0], "kept\n");
}

TEST(AsyncLoggerTest, ReturnsWithoutWaitingForSink) {
    auto gate = SinkGate{};
    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async", .sinks = ylog::make_sinks(ylog::AnySink{BlockingSink{&gate}, "%v"})});

    std::binary_semaphore returned{0};
    auto producer = std::jthread([&logger, &returned] {
        logger.log({}, ylog::Level::Info, "blocked");
        returned.release();
    });

    bool logged_without_waiting = returned.try_acquire_for(std::chrono::milliseconds(500));
    gate.release.release();

    EXPECT_TRUE(logged_without_waiting) << "log() 等到了 sink 写完，说明投递仍在调用线程上";
}

TEST(AsyncLoggerTest, ConcurrentProducersDeliverEveryLineIntact) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto view = AsyncRecordingSink{state};

    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async", .sinks = ylog::make_sinks(ylog::AnySink{view, "%v"})});

    constexpr int thread_count = 4;
    constexpr int per_thread = 200;
    auto produce = [&logger](int tid) {
        for (int i = 0; i < per_thread; ++i) {
            logger.info({}, "{}-{:04d}-{}", tid, i, std::string(40, 'x'));
        }
    };

    auto pool = std::vector<std::jthread>{};
    for (int tid = 0; tid < thread_count; ++tid) {
        pool.emplace_back(produce, tid);
    }
    for (auto& worker : pool) {
        worker.join();
    }

    ASSERT_TRUE(view.wait_for(thread_count * per_thread, std::chrono::milliseconds(2000)));

    auto lines = view.snapshot();
    ASSERT_EQ(lines.size(), static_cast<std::size_t>(thread_count) * per_thread);

    auto seen = std::set<std::pair<int, int>>{};
    for (const auto& line : lines) {
        auto parsed = parse_probe_line(line);
        ASSERT_TRUE(parsed.has_value()) << "clobbered line: " << line;
        EXPECT_EQ(parsed->payload, std::string(40, 'x')) << "payload corrupted in " << line;
        EXPECT_TRUE(seen.emplace(parsed->producer, parsed->sequence).second)
            << "duplicate line " << line;
    }
    EXPECT_EQ(seen.size(), static_cast<std::size_t>(thread_count) * per_thread);
}

TEST(AsyncLoggerTest, DrainsQueueInOrderOnDestruction) {
    constexpr int message_count = 200;
    auto state = std::make_shared<AsyncRecordingSink::State>();
    {
        auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
            .name = "async",
            .sinks = ylog::make_sinks(ylog::AnySink{AsyncRecordingSink{state}, "%v"})});
        for (int i = 0; i < message_count; ++i) {
            logger.info({}, "line-{}", i);
        }
    }

    auto view = AsyncRecordingSink{state};
    auto lines = view.snapshot();
    ASSERT_EQ(lines.size(), static_cast<std::size_t>(message_count));
    for (int i = 0; i < message_count; ++i) {
        ASSERT_EQ(lines[static_cast<std::size_t>(i)], std::format("line-{}\n", i));
    }
}

TEST(AsyncLoggerTest, BlocksProducerWhenQueueIsFull) {
    auto gate = SinkGate{};
    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async",
        .queue_capacity = 1,
        .sinks = ylog::make_sinks(ylog::AnySink{BlockingSink{&gate}, "%v"})});

    logger.info({}, "first");
    ASSERT_TRUE(gate.entered.try_acquire_for(std::chrono::milliseconds(1000)));
    logger.info({}, "second");  // 占满容量为 1 的队列

    std::binary_semaphore third_returned{0};
    auto producer = std::jthread([&logger, &third_returned] {
        logger.info({}, "third");
        third_returned.release();
    });

    EXPECT_FALSE(third_returned.try_acquire_for(std::chrono::milliseconds(100)))
        << "队列已满时生产者没有等待";

    gate.release.release();
    EXPECT_TRUE(third_returned.try_acquire_for(std::chrono::milliseconds(1000)))
        << "工作线程空出槽位后生产者没有被唤醒";

    gate.release.release();
    gate.release.release();
}

// 小容量 + 多生产者：notify_one 与半水位唤醒必须让每个生产者都能继续推进。
// 丢唤醒会让 join 挂住，由 ctest 超时兜底。
TEST(AsyncLoggerTest, ManyProducersOnSmallQueueAllDeliver) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto view = AsyncRecordingSink{state};
    auto logger = ylog::AsyncLogger(
        ylog::AsyncLoggerConfig{.name = "async-small-burst",
                                .queue_capacity = 8,
                                .sinks = ylog::make_sinks(ylog::AnySink{view, "%v"})});

    constexpr auto thread_count = 8;
    constexpr auto per_thread = 500;
    auto pool = std::vector<std::jthread>{};
    pool.reserve(thread_count);
    for (auto tid = 0; tid < thread_count; ++tid) {
        pool.emplace_back([&logger, tid] {
            for (auto index = 0; index < per_thread; ++index) {
                logger.info({}, "t{}-{}", tid, index);
            }
        });
    }
    for (auto& worker : pool) {
        worker.join();
    }
    logger.flush();

    EXPECT_EQ(view.snapshot().size(), thread_count * per_thread);
}

TEST(AsyncLoggerTest, OverrunOldestDropsOldestMessageAndReports) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto reports = ErrorReports{std::make_shared<ErrorReports::State>()};
    auto entered = std::counting_semaphore<64>{0};
    auto release = std::counting_semaphore<64>{0};

    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async",
        .queue_capacity = 1,
        .overflow_policy = ylog::OverflowPolicy::OverrunOldest,
        .err_handler = reports.handler(),
        .sinks =
            ylog::make_sinks(ylog::AnySink{GatedRecordingSink{state, &entered, &release}, "%v"})});

    logger.info({}, "a");
    ASSERT_TRUE(entered.try_acquire_for(std::chrono::milliseconds(1000)));
    logger.info({}, "b");  // 占满容量为 1 的队列
    logger.info({}, "c");  // 覆盖 b

    auto reported = reports.snapshot();
    ASSERT_EQ(reported.size(), 1u);
    EXPECT_NE(reported[0].find("b"), std::string::npos) << reported[0];

    release.release();
    ASSERT_TRUE(entered.try_acquire_for(std::chrono::milliseconds(1000)));
    release.release();

    auto lines = AsyncRecordingSink{state}.snapshot();
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(lines[0], "a\n");
    EXPECT_EQ(lines[1], "c\n");
}

TEST(AsyncLoggerTest, DiscardNewDropsIncomingMessageAndReports) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto reports = ErrorReports{std::make_shared<ErrorReports::State>()};
    auto entered = std::counting_semaphore<64>{0};
    auto release = std::counting_semaphore<64>{0};

    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async",
        .queue_capacity = 1,
        .overflow_policy = ylog::OverflowPolicy::DiscardNew,
        .err_handler = reports.handler(),
        .sinks =
            ylog::make_sinks(ylog::AnySink{GatedRecordingSink{state, &entered, &release}, "%v"})});

    logger.info({}, "a");
    ASSERT_TRUE(entered.try_acquire_for(std::chrono::milliseconds(1000)));
    logger.info({}, "b");
    logger.info({}, "c");  // 被丢弃

    auto reported = reports.snapshot();
    ASSERT_EQ(reported.size(), 1u);
    EXPECT_NE(reported[0].find("c"), std::string::npos) << reported[0];

    release.release();
    ASSERT_TRUE(entered.try_acquire_for(std::chrono::milliseconds(1000)));
    release.release();

    auto lines = AsyncRecordingSink{state}.snapshot();
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(lines[0], "a\n");
    EXPECT_EQ(lines[1], "b\n");
}

TEST(AsyncLoggerTest, NonBlockingPoliciesDoNotWaitForConsumer) {
    for (auto policy : {ylog::OverflowPolicy::OverrunOldest, ylog::OverflowPolicy::DiscardNew}) {
        auto state = std::make_shared<AsyncRecordingSink::State>();
        auto reports = ErrorReports{std::make_shared<ErrorReports::State>()};
        auto entered = std::counting_semaphore<64>{0};
        auto release = std::counting_semaphore<64>{0};

        auto logger = ylog::AsyncLogger(
            ylog::AsyncLoggerConfig{.name = "async",
                                    .queue_capacity = 1,
                                    .overflow_policy = policy,
                                    .err_handler = reports.handler(),
                                    .sinks = ylog::make_sinks(ylog::AnySink{
                                        GatedRecordingSink{state, &entered, &release}, "%v"})});

        logger.info({}, "seed");
        ASSERT_TRUE(entered.try_acquire_for(std::chrono::milliseconds(1000)));

        std::binary_semaphore produced{0};
        auto producer = std::jthread([&logger, &produced] {
            for (int i = 0; i < 50; ++i) {
                logger.info({}, "burst-{}", i);
            }
            produced.release();
        });

        EXPECT_TRUE(produced.try_acquire_for(std::chrono::milliseconds(500)))
            << "非阻塞策略下生产者被消费者拖住了";

        release.release(2);
        producer.join();
    }
}

TEST(AsyncLoggerTest, FlushDoesNotOccupyQueueCapacity) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto reports = ErrorReports{std::make_shared<ErrorReports::State>()};
    auto entered = std::counting_semaphore<64>{0};
    auto release = std::counting_semaphore<64>{0};

    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async",
        .queue_capacity = 1,
        .overflow_policy = ylog::OverflowPolicy::DiscardNew,
        .err_handler = reports.handler(),
        .sinks =
            ylog::make_sinks(ylog::AnySink{GatedRecordingSink{state, &entered, &release}, "%v"})});

    logger.info({}, "a");
    ASSERT_TRUE(entered.try_acquire_for(std::chrono::milliseconds(1000)));
    logger.info({}, "b");  // 占满队列

    std::binary_semaphore flushed{0};
    auto flusher = std::jthread([&logger, &flushed] {
        logger.flush();
        flushed.release();
    });

    release.release();
    ASSERT_TRUE(entered.try_acquire_for(std::chrono::milliseconds(1000)));
    release.release();

    EXPECT_TRUE(flushed.try_acquire_for(std::chrono::milliseconds(2000)))
        << "队列满时 flush 卡住了：屏障不该占用队列容量";
}

TEST(AsyncLoggerTest, BlockPolicyReportsNothing) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto reports = ErrorReports{std::make_shared<ErrorReports::State>()};
    auto entered = std::counting_semaphore<64>{0};
    auto release = std::counting_semaphore<64>{0};

    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async",
        .queue_capacity = 1,
        .err_handler = reports.handler(),
        .sinks =
            ylog::make_sinks(ylog::AnySink{GatedRecordingSink{state, &entered, &release}, "%v"})});

    logger.info({}, "a");
    ASSERT_TRUE(entered.try_acquire_for(std::chrono::milliseconds(1000)));
    logger.info({}, "b");
    release.release();
    ASSERT_TRUE(entered.try_acquire_for(std::chrono::milliseconds(1000)));
    release.release();

    EXPECT_TRUE(reports.snapshot().empty()) << "Block 策略下不应有丢弃上报";
}

TEST(AsyncLoggerTest, FlushReturnsAfterMessageIsWritten) {
    auto directory = temp_test_path("async-flush");
    std::filesystem::create_directories(directory);
    auto path = directory / "flush.log";

    {
        auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
            .name = "async",
            .sinks = ylog::make_sinks(ylog::AnySink{ylog::FileSink(path.string()), "%v"})});
        logger.info({}, "persisted");
        logger.flush();

        EXPECT_EQ(read_all(path), "persisted\n");
    }

    std::filesystem::remove_all(directory);
}

// 屏障目标可能落在被覆盖的消息上：被覆盖的那条永远不会写出，屏障只能靠后续消息
// 把已处理序号推过目标来结清。这条路径此前没有被显式构造过。
TEST(AsyncLoggerTest, FlushSettlesWhenItsTargetWasOverrun) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto reports = ErrorReports{std::make_shared<ErrorReports::State>()};
    auto entered = std::counting_semaphore<64>{0};
    auto release = std::counting_semaphore<64>{0};

    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async",
        .queue_capacity = 1,
        .overflow_policy = ylog::OverflowPolicy::OverrunOldest,
        .err_handler = reports.handler(),
        .sinks =
            ylog::make_sinks(ylog::AnySink{GatedRecordingSink{state, &entered, &release}, "%v"})});

    logger.info({}, "a");
    ASSERT_TRUE(entered.try_acquire_for(std::chrono::milliseconds(1000)))
        << "worker 没有进入 write";
    logger.info({}, "b");  // 占满容量为 1 的队列，随后成为屏障目标的一部分
    logger.info({}, "c");  // 覆盖 b

    auto flushed = std::binary_semaphore{0};
    auto flusher = std::jthread([&logger, &flushed] {
        logger.flush();
        flushed.release();
    });

    release.release(2);  // 放行剩下的 a 与 c

    EXPECT_TRUE(flushed.try_acquire_for(std::chrono::milliseconds(2000)))
        << "屏障目标被覆盖后 flush() 没有结清";
    flusher.join();

    auto lines = AsyncRecordingSink{state}.snapshot();
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(lines[0], "a\n");
    EXPECT_EQ(lines[1], "c\n");

    auto reported = reports.snapshot();
    ASSERT_EQ(reported.size(), 1u);
    EXPECT_NE(reported[0].find("b"), std::string::npos) << reported[0];
}

// 三个入口交叠：覆盖让屏障目标指向一条不会写出的消息，同时停止请求要求排空。
// 停止必须既让 flush() 结清、又不把排空丢在半路。
TEST(AsyncLoggerTest, StopSettlesPendingFlushThatOverrunMadeUnreachable) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto reports = ErrorReports{std::make_shared<ErrorReports::State>()};
    auto entered = std::counting_semaphore<64>{0};
    auto release = std::counting_semaphore<64>{0};

    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async",
        .queue_capacity = 1,
        .overflow_policy = ylog::OverflowPolicy::OverrunOldest,
        .err_handler = reports.handler(),
        .sinks =
            ylog::make_sinks(ylog::AnySink{GatedRecordingSink{state, &entered, &release}, "%v"})});

    logger.info({}, "a");
    ASSERT_TRUE(entered.try_acquire_for(std::chrono::milliseconds(1000)))
        << "worker 没有进入 write";
    logger.info({}, "b");
    logger.info({}, "c");  // 覆盖 b：屏障目标里有一条不会再写出

    auto flushed = std::binary_semaphore{0};
    auto flusher = std::jthread([&logger, &flushed] {
        logger.flush();
        flushed.release();
    });

    auto stopped = std::binary_semaphore{0};
    auto stopper = std::jthread([&logger, &stopped] {
        logger.stop();
        stopped.release();
    });

    release.release(2);  // 放行 a 与 c，排空随即可以走完

    EXPECT_TRUE(flushed.try_acquire_for(std::chrono::milliseconds(2000)))
        << "停止期间未结清的屏障没有唤醒等待者";
    EXPECT_TRUE(stopped.try_acquire_for(std::chrono::milliseconds(2000)))
        << "stop() 没有排空并返回";

    flusher.join();
    stopper.join();

    auto lines = AsyncRecordingSink{state}.snapshot();
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(lines[0], "a\n");
    EXPECT_EQ(lines[1], "c\n");

    auto reported = reports.snapshot();
    ASSERT_EQ(reported.size(), 1u);
    EXPECT_NE(reported[0].find("b"), std::string::npos) << reported[0];
}

TEST(AsyncLoggerTest, FlushIsABarrierForEachProducingThread) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto view = AsyncRecordingSink{state};

    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async", .sinks = ylog::make_sinks(ylog::AnySink{view, "%v"})});

    auto pool = std::vector<std::jthread>{};
    for (int tid = 0; tid < 4; ++tid) {
        pool.emplace_back([&logger, &view, tid] {
            auto payload = std::format("tid-{}", tid);
            logger.info({}, "{}", payload);
            logger.flush();

            auto lines = view.snapshot();
            EXPECT_NE(std::find(lines.begin(), lines.end(), payload + "\n"), lines.end())
                << "flush 返回时本条消息尚未落盘";
        });
    }
    for (auto& worker : pool) {
        worker.join();
    }

    EXPECT_EQ(view.snapshot().size(), 4u);
}

TEST(AsyncLoggerTest, StopDrainsQueueAndEveryLaterLogIsReported) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto view = AsyncRecordingSink{state};
    auto reports = ErrorReports{std::make_shared<ErrorReports::State>()};

    auto logger = ylog::AsyncLogger(
        ylog::AsyncLoggerConfig{.name = "async",
                                .err_handler = reports.handler(),
                                .sinks = ylog::make_sinks(ylog::AnySink{view, "%v"})});
    for (int i = 0; i < 100; ++i) {
        logger.info({}, "line-{}", i);
    }

    logger.stop();
    EXPECT_EQ(view.snapshot().size(), 100u) << "stop() 没有排空已入队的消息";

    std::binary_semaphore returned{0};
    auto producer = std::jthread([&logger, &returned] {
        logger.info({}, "after-stop-1");
        logger.info({}, "after-stop-2");
        returned.release();
    });

    EXPECT_TRUE(returned.try_acquire_for(std::chrono::milliseconds(200)))
        << "停止后的 log() 阻塞了调用线程";

    auto reported = reports.snapshot();
    ASSERT_EQ(reported.size(), 2u) << "停止后每次入队都应上报，后续丢弃不得静默";
    EXPECT_NE(reported[0].find("after-stop-1"), std::string::npos) << reported[0];
    EXPECT_NE(reported[1].find("after-stop-2"), std::string::npos) << reported[1];
    EXPECT_EQ(view.snapshot().size(), 100u);
}

// 显式来源借用调用方的字符串：生产者先销毁它们，工作线程仍必须拿到副本。
TEST(AsyncLoggerTest, TransientSourceLocationIsCopiedForTheWorker) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto entered = std::counting_semaphore<64>{0};
    auto release = std::counting_semaphore<64>{0};

    auto logger = ylog::AsyncLogger(
        ylog::AsyncLoggerConfig{.name = "async-source",
                                .sinks = ylog::make_sinks(ylog::AnySink{
                                    GatedRecordingSink{state, &entered, &release}, "%v|%s|%!"})});

    logger.info({}, "a");
    ASSERT_TRUE(entered.try_acquire_for(std::chrono::milliseconds(1000)))
        << "worker 没有进入 write";

    {
        // 连续多条临时来源：staging→槽位→批次条目的多次 swap 之后，视图仍须指向副本。
        for (auto index = 0; index < 4; ++index) {
            auto file = std::format("dynamic_source_{}.cpp", index);
            auto function = std::format("dynamic_function_{}", index);
            logger.info(ylog::SourceLocation::borrowed(file, 42, function), "b{}", index);
        }
    }  // 来源字符串在这里销毁，worker 尚未处理这些消息

    release.release(5);
    logger.flush();

    auto lines = AsyncRecordingSink{state}.snapshot();
    ASSERT_EQ(lines.size(), 5u);
    for (auto index = std::size_t{0}; index < 4; ++index) {
        EXPECT_EQ(lines[index + 1], std::format("b{}|dynamic_source_{}.cpp|dynamic_function_{}\n",
                                                index, index, index));
    }
}

// 长消息跨 staging→槽位→批次条目的缓冲互换后内容不变；超过保留上限的容量在投递后收缩。
TEST(AsyncLoggerTest, LongMessagesRoundTripAcrossBufferSwaps) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto view = AsyncRecordingSink{state};

    auto logger = ylog::AsyncLogger(
        ylog::AsyncLoggerConfig{.name = "async-long",
                                .queue_capacity = 8,
                                .sinks = ylog::make_sinks(ylog::AnySink{view, "%v"})});

    auto medium = std::string(500, 'm');
    auto large = std::string(64 * 1024, 'L');
    for (auto index = 0; index < 8; ++index) {
        logger.info({}, "{}", medium);
        logger.info({}, "{}", large);
    }
    logger.flush();

    auto lines = view.snapshot();
    ASSERT_EQ(lines.size(), 16u);
    for (auto index = std::size_t{0}; index < lines.size(); index += 2) {
        EXPECT_EQ(lines[index], medium + "\n");
        EXPECT_EQ(lines[index + 1], large + "\n");
    }
}

TEST(AsyncLoggerTest, FlushIsABarrierForEveryCallerUnderConcurrency) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto view = AsyncRecordingSink{state};

    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async", .sinks = ylog::make_sinks(ylog::AnySink{view, "%v"})});

    constexpr auto thread_count = 4;
    constexpr auto per_thread = 20;
    auto missing = std::atomic<int>{0};

    auto produce = [&logger, &view, &missing](int tid) {
        for (int i = 0; i < per_thread; ++i) {
            auto line = std::format("t{}-{}", tid, i);
            logger.info({}, "{}", line);
            logger.flush();
            // flush() 返回后，本线程刚写的那条必须已在落盘集合里：
            // 多条并发 flush 合并到同一条控制消息时，也不能被提前结清。
            auto lines = view.snapshot();
            if (std::find(lines.begin(), lines.end(), line + "\n") == lines.end()) {
                ++missing;
            }
        }
    };

    auto pool = std::vector<std::jthread>{};
    for (int tid = 0; tid < thread_count; ++tid) {
        pool.emplace_back(produce, tid);
    }
    for (auto& worker : pool) {
        worker.join();
    }

    EXPECT_EQ(missing.load(), 0) << "有调用方的 flush() 在消息落盘前就返回了";
}

TEST(AsyncLoggerTest, StopRejectsQueuedProducersAndLaterLogs) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto view = AsyncRecordingSink{state};
    auto reports = ErrorReports{std::make_shared<ErrorReports::State>()};

    auto entered = std::counting_semaphore<64>{0};
    auto release = std::counting_semaphore<64>{0};
    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async",
        .queue_capacity = 2,
        .err_handler = reports.handler(),
        .sinks =
            ylog::make_sinks(ylog::AnySink{GatedRecordingSink{state, &entered, &release}, "%v"})});

    logger.info({}, "m0");
    ASSERT_TRUE(entered.try_acquire_for(std::chrono::milliseconds(1000)))
        << "worker 没有进入 write";
    logger.info({}, "m1");
    logger.info({}, "m2");

    // 队列已满且 worker 被钉住：这个生产者会停在 Block 的容量等待上。
    auto blocked = std::binary_semaphore{0};
    auto blocked_producer = std::jthread([&logger, &blocked] {
        logger.info({}, "m3");
        blocked.release();
    });

    auto stopper = std::jthread([&logger] { logger.stop(); });

    // 停止请求必须立刻让卡在容量等待上的生产者放弃入队，而不是等队列腾出空位。
    EXPECT_TRUE(blocked.try_acquire_for(std::chrono::seconds(2)))
        << "停止请求之后，卡在 Block 上的生产者仍在等待容量";

    // 闸门对每次 write 都生效，多放几张通行证让排空能走完（多余许可留在计数器里）。
    for (int i = 0; i < 8; ++i) {
        release.release();
    }

    logger.info({}, "late");

    stopper.join();
    blocked_producer.join();

    auto reported = reports.snapshot();
    ASSERT_EQ(reported.size(), 2u) << "停止之后每次拒绝都应上报";
    EXPECT_NE(reported[0].find("m3"), std::string::npos) << reported[0];
    EXPECT_NE(reported[1].find("late"), std::string::npos) << reported[1];
    EXPECT_EQ(view.snapshot().size(), 3u) << "停止请求之后仍有多余消息落盘";
}

TEST(AsyncLoggerTest, FlushAfterStopStillFlushesSinks) {
    auto directory = temp_test_path("async-flush-after-stop");
    std::filesystem::create_directories(directory);
    auto path = directory / "stopped.log";

    {
        auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
            .name = "async",
            .sinks = ylog::make_sinks(ylog::AnySink{ylog::FileSink(path.string()), "%v"})});
        logger.info({}, "kept");
        logger.stop();

        std::binary_semaphore returned{0};
        auto flusher = std::jthread([&logger, &returned] {
            logger.flush();
            returned.release();
        });
        EXPECT_TRUE(returned.try_acquire_for(std::chrono::milliseconds(500)))
            << "停止后的 flush() 没有立即返回";
        EXPECT_EQ(read_all(path), "kept\n");
    }

    std::filesystem::remove_all(directory);
}

TEST(AsyncLoggerTest, ConcurrentFlushAfterStopIsSafeAndComplete) {
    auto directory = temp_test_path("async-flush-after-stop-concurrent");
    std::filesystem::create_directories(directory);
    auto path = directory / "stopped.log";

    {
        auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
            .name = "async",
            .sinks = ylog::make_sinks(ylog::AnySink{ylog::FileSink(path.string()), "%v"})});
        for (int i = 0; i < 100; ++i) {
            logger.info({}, "line-{}", i);
        }
        logger.stop();

        // 停止后没有 worker 可排队，多个调用线程会各自 flush sink；AnySink 的
        // AnySink 的单锁保证同一 sink 串行。这里断言这条路径既不死锁也不丢内容。
        auto pool = std::vector<std::jthread>{};
        for (int tid = 0; tid < 4; ++tid) {
            pool.emplace_back([&logger] {
                for (int i = 0; i < 20; ++i) {
                    logger.flush();
                }
            });
        }
        for (auto& worker : pool) {
            worker.join();
        }
    }

    auto content = read_all(path);
    auto lines = std::count(content.begin(), content.end(), '\n');
    EXPECT_EQ(lines, static_cast<std::ptrdiff_t>(100)) << "停止后的并发 flush 丢行";

    std::filesystem::remove_all(directory);
}

TEST(AsyncLoggerTest, SinkFailureIsReportedAndOtherSinksKeepWorking) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto view = AsyncRecordingSink{state};
    auto reports = ErrorReports{std::make_shared<ErrorReports::State>()};

    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async",
        .err_handler = reports.handler(),
        .sinks = ylog::make_sinks(ylog::AnySink{ThrowingSink{}, "%v"}, ylog::AnySink{view, "%v"})});

    logger.info({}, "a");
    logger.info({}, "b");

    ASSERT_TRUE(view.wait_for(2, std::chrono::milliseconds(1000)))
        << "第一个 sink 抛异常后工作线程没有继续投递";

    auto reported = reports.snapshot();
    ASSERT_EQ(reported.size(), 1u) << "连续失败只应在进入失败状态时上报一次";
    EXPECT_NE(reported[0].find("boom"), std::string::npos) << reported[0];
    EXPECT_EQ(view.snapshot().size(), 2u);
}

TEST(AsyncLoggerTest, SinkFailureReportsAgainAfterSuccessfulWrite) {
    struct FlakySink {
        std::shared_ptr<int> calls = std::make_shared<int>(0);

        auto write(std::string_view) -> void {
            if (++*calls % 2 == 1) {
                throw std::runtime_error("boom");
            }
        }
        auto flush() -> void {}
    };

    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto view = AsyncRecordingSink{state};
    auto reports = ErrorReports{std::make_shared<ErrorReports::State>()};

    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async",
        .err_handler = reports.handler(),
        .sinks = ylog::make_sinks(ylog::AnySink{FlakySink{}, "%v"}, ylog::AnySink{view, "%v"})});

    // 失败 → 成功 → 失败：成功那次应解除「已上报」状态，于是第二段失败再报一次。
    logger.info({}, "a");
    logger.info({}, "b");
    logger.info({}, "c");

    ASSERT_TRUE(view.wait_for(3, std::chrono::milliseconds(1000)));

    auto reported = reports.snapshot();
    ASSERT_EQ(reported.size(), 2u) << "两段失败应各上报一次，中间的成功要复位状态";
    EXPECT_NE(reported[0].find("boom"), std::string::npos) << reported[0];
    EXPECT_EQ(view.snapshot().size(), 3u);
}

// 失败的判据是「投递有没有完成」，不是「诊断文本非空」：适配器抛 std::runtime_error("")
// 时文本为空，按文本判定的实现会把它当成功——既不上报，又顺手复位连续失败锁存。
TEST(AsyncLoggerTest, EmptyDiagnosticIsStillADeliveryFailure) {
    struct EmptyDiagnosticSink {
        auto write(std::string_view) -> void { throw std::runtime_error(""); }
        auto flush() -> void {}
    };

    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto view = AsyncRecordingSink{state};
    auto reports = ErrorReports{std::make_shared<ErrorReports::State>()};

    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async",
        .err_handler = reports.handler(),
        .sinks = ylog::make_sinks(ylog::AnySink{EmptyDiagnosticSink{}, "%v"},
                                  ylog::AnySink{view, "%v"})});

    logger.info({}, "a");
    logger.info({}, "b");
    logger.info({}, "c");

    ASSERT_TRUE(view.wait_for(3, std::chrono::milliseconds(1000)))
        << "空诊断异常后工作线程没有继续投递";

    auto reported = reports.snapshot();
    ASSERT_EQ(reported.size(), 1u) << "空诊断的失败被当成成功：没有上报";
    EXPECT_NE(reported[0].find("sink 写入失败"), std::string::npos) << reported[0];
    EXPECT_EQ(view.snapshot().size(), 3u);
}

// 锁存只在投递真的成功时复位：空诊断的失败不算成功，所以分界落在成功的那一次。
TEST(AsyncLoggerTest, EmptyDiagnosticFailureKeepsTheFailureLatch) {
    struct FlakyDiagnosticSink {
        std::shared_ptr<int> calls = std::make_shared<int>(0);

        auto write(std::string_view) -> void {
            if (++*calls != 2) {  // 1、3 失败且不带文本，2 成功
                throw std::runtime_error("");
            }
        }
        auto flush() -> void {}
    };

    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto view = AsyncRecordingSink{state};
    auto reports = ErrorReports{std::make_shared<ErrorReports::State>()};

    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async",
        .err_handler = reports.handler(),
        .sinks = ylog::make_sinks(ylog::AnySink{FlakyDiagnosticSink{}, "%v"},
                                  ylog::AnySink{view, "%v"})});

    logger.info({}, "a");
    logger.info({}, "b");
    logger.info({}, "c");

    ASSERT_TRUE(view.wait_for(3, std::chrono::milliseconds(1000)));

    auto reported = reports.snapshot();
    ASSERT_EQ(reported.size(), 2u) << "两段空诊断失败应各上报一次，中间的成功才复位状态";
    EXPECT_EQ(view.snapshot().size(), 3u);
}

TEST(AsyncLoggerTest, HandlerExceptionDoesNotKillWorker) {
    struct ThrowingHandler {
        auto operator()(std::string_view) const -> void { throw std::runtime_error("handler"); }
    };

    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto view = AsyncRecordingSink{state};

    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async",
        .err_handler = ThrowingHandler{},
        .sinks = ylog::make_sinks(ylog::AnySink{ThrowingSink{}, "%v"}, ylog::AnySink{view, "%v"})});

    logger.info({}, "a");
    logger.info({}, "b");

    EXPECT_TRUE(view.wait_for(2, std::chrono::milliseconds(1000)))
        << "err_handler 抛异常后工作线程停止了";
}

TEST(AsyncLoggerTest, DefaultHandlerIsRateLimited) {
    auto config = ylog::AsyncLoggerConfig{.name = "async"};
    auto captured = std::ostringstream{};
    auto* original = std::cerr.rdbuf(captured.rdbuf());

    for (int i = 0; i < 5; ++i) {
        config.err_handler("同一秒内的重复上报");
    }
    std::cerr.flush();
    std::cerr.rdbuf(original);

    auto text = captured.str();
    EXPECT_EQ(std::count(text.begin(), text.end(), '\n'), 1) << "默认 handler 没有限频，输出：\n"
                                                             << text;
    EXPECT_NE(text.find("同一秒内的重复上报"), std::string::npos);
}

// 默认构造后修改来源：setter 必须同步把来源标记为借用，worker 才会复制。
TEST(AsyncLoggerTest, MutatedSourceLocationIsCopiedForTheWorker) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto entered = std::counting_semaphore<64>{0};
    auto release = std::counting_semaphore<64>{0};

    auto logger = ylog::AsyncLogger(
        ylog::AsyncLoggerConfig{.name = "async-mutated-source",
                                .sinks = ylog::make_sinks(ylog::AnySink{
                                    GatedRecordingSink{state, &entered, &release}, "%v|%s|%!"})});

    logger.info({}, "a");
    ASSERT_TRUE(entered.try_acquire_for(std::chrono::milliseconds(1000)))
        << "worker 没有进入 write";

    auto location = ylog::SourceLocation{};  // 先是静态来源
    {
        auto file = std::string("mutated_source.cpp");
        auto function = std::string("mutated_function");
        location.set_file(file);
        location.set_function(function);
        logger.info(location, "b");
    }  // 来源字符串在这里销毁，worker 尚未处理这条消息

    release.release(2);
    logger.flush();

    auto lines = AsyncRecordingSink{state}.snapshot();
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(lines[1], "b|mutated_source.cpp|mutated_function\n");
}

namespace {

// 记录 write / flush 的先后顺序，并能在 "a" / "c" 两行卡住 worker。
struct OrderedGatedSink {
    struct State {
        std::mutex mutex;
        std::vector<std::string> events;
        std::counting_semaphore<64> entered_a{0};
        std::counting_semaphore<64> release_a{0};
        std::counting_semaphore<64> entered_c{0};
        std::counting_semaphore<64> release_c{0};
        bool block_c{false};  // 只有需要确认「c 尚未写完」的用例才打开
    };

    std::shared_ptr<State> state;

    auto write(std::string_view line) -> void {
        {
            std::lock_guard lock(state->mutex);
            state->events.emplace_back(std::format("write:{}", line));
        }
        if (line == "a\n") {
            state->entered_a.release();
            state->release_a.acquire();
        } else if (line == "c\n" && state->block_c) {
            state->entered_c.release();
            state->release_c.acquire();
        }
    }

    auto flush() -> void {
        std::lock_guard lock(state->mutex);
        state->events.emplace_back("flush");
    }

    auto snapshot() -> std::vector<std::string> {
        std::lock_guard lock(state->mutex);
        return state->events;
    }
};

}  // namespace

// 生产类型不再携带「谁来消费」的模式位：pump() 与 start_worker 都已从 AsyncLogger
// 的公开面消失，第二个消费者只可能经 ManualPumpLogger（诊断接缝）构造。
template <typename T>
concept HasPump = requires(T& logger) { logger.pump(); };
static_assert(!HasPump<ylog::AsyncLogger>);
static_assert(HasPump<ylog::ManualPumpLogger>);

// 调用线程消费 adapter：ManualPumpLogger 与 AsyncLogger 共用队列与投递实现，
// 只把「谁消费」换成调用线程，因此溢出、边界冻结与 flush 顺序都是单线程断言，
// 不再依赖 sleep 轮询，生产类型也不必带一个模式位。
TEST(ManualPumpLoggerTest, PumpDeliversBacklogInOrderThenFlushes) {
    auto state = std::make_shared<OrderedGatedSink::State>();
    auto logger = ylog::ManualPumpLogger(ylog::AsyncLoggerConfig{
        .name = "sync-pump-order",
        .sinks = ylog::make_sinks(ylog::AnySink{OrderedGatedSink{state}, "%v"}),

    });

    logger.info({}, "first");
    logger.info({}, "second");
    EXPECT_TRUE(OrderedGatedSink{state}.snapshot().empty()) << "没有工作线程时不应自动投递";

    logger.flush();  // pump + 直接落盘
    EXPECT_EQ(OrderedGatedSink{state}.snapshot(),
              (std::vector<std::string>{"write:first\n", "write:second\n", "flush"}));
}

TEST(ManualPumpLoggerTest, OverrunOldestReportsEvictedText) {
    auto reports = ErrorReports{std::make_shared<ErrorReports::State>()};
    auto out = std::string{};
    auto logger = ylog::ManualPumpLogger(ylog::AsyncLoggerConfig{
        .name = "sync-pump-overrun",
        .queue_capacity = 2,
        .overflow_policy = ylog::OverflowPolicy::OverrunOldest,
        .err_handler = reports.handler(),
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&out}, "%v"}),
    });

    logger.info({}, "a");
    logger.info({}, "b");
    logger.info({}, "c");  // 覆盖最旧的 a

    auto lost = reports.snapshot();
    ASSERT_EQ(lost.size(), 1u);
    EXPECT_NE(lost[0].find("a"), std::string::npos);

    logger.pump();
    EXPECT_EQ(out, "b\nc\n");
}

TEST(ManualPumpLoggerTest, DiscardNewReportsRejectedText) {
    auto reports = ErrorReports{std::make_shared<ErrorReports::State>()};
    auto out = std::string{};
    auto logger = ylog::ManualPumpLogger(ylog::AsyncLoggerConfig{
        .name = "sync-pump-discard",
        .queue_capacity = 2,
        .overflow_policy = ylog::OverflowPolicy::DiscardNew,
        .err_handler = reports.handler(),
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&out}, "%v"}),
    });

    logger.info({}, "a");
    logger.info({}, "b");
    logger.info({}, "c");  // 丢弃新来的 c

    auto lost = reports.snapshot();
    ASSERT_EQ(lost.size(), 1u);
    EXPECT_NE(lost[0].find("c"), std::string::npos);

    logger.pump();
    EXPECT_EQ(out, "a\nb\n");
}

// 重入边界：丢弃上报的 err_handler 在同一调用线程再次 log()。内层与被丢弃的消息
// 共用线程局部 staging，但已入队的文本早已 swap 进槽位，因此队列中消息的内容不受
// 影响；递归只允许一层，由测试里的原子守卫截断。
TEST(ManualPumpLoggerTest, ReentrantLogFromLossHandlerLeavesQueuedTextIntact) {
    auto reports = ErrorReports{std::make_shared<ErrorReports::State>()};
    auto out = std::string{};
    auto reentered = std::make_shared<std::atomic<bool>>(false);
    auto* logger_ptr = static_cast<ylog::ManualPumpLogger*>(nullptr);
    auto record = reports.handler();

    auto logger = ylog::ManualPumpLogger(ylog::AsyncLoggerConfig{
        .name = "sync-pump-reentrant",
        .queue_capacity = 1,
        .overflow_policy = ylog::OverflowPolicy::DiscardNew,
        .err_handler =
            [&logger_ptr, record, reentered](std::string_view text) {
                record(text);
                if (!reentered->exchange(true)) {
                    logger_ptr->info({}, "inner");
                }
            },
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&out}, "%v"}),
    });
    logger_ptr = &logger;

    logger.info({}, "outer-1");  // 入队
    logger.info({}, "outer-2");  // 队列满：丢弃并向 err_handler 上报
    logger.pump();

    EXPECT_EQ(out, "outer-1\n") << "重入写 staging 不得污染已入队消息的文本";
    auto lost = reports.snapshot();
    ASSERT_EQ(lost.size(), 2u) << "outer-2 与 handler 里重入的 inner 都应各自上报";
    EXPECT_NE(lost[0].find("outer-2"), std::string::npos);
    EXPECT_NE(lost[1].find("inner"), std::string::npos);
}

TEST(ManualPumpLoggerTest, FlushOnTargetIsFrozenWithoutWorker) {
    auto state = std::make_shared<OrderedGatedSink::State>();
    auto logger = ylog::ManualPumpLogger(ylog::AsyncLoggerConfig{
        .name = "sync-pump-flush-on",
        .sinks = ylog::make_sinks(ylog::AnySink{OrderedGatedSink{state}, "%v"}),

    });
    logger.flush_on(ylog::Level::Error);

    logger.error({}, "e");  // 触发 flush 阈值
    logger.info({}, "i");   // 低于阈值，不能把目标推高

    logger.pump();
    EXPECT_EQ(OrderedGatedSink{state}.snapshot(),
              (std::vector<std::string>{"write:e\n", "flush", "write:i\n"}));
}

// flush_on 的目标一旦登记就冻结：后续达标入队只能合并到下一轮，不能把它推高。
// 否则 worker 每次检查都发现目标又远了，自动刷写会被无限延期。
TEST(AsyncLoggerTest, FlushOnTargetIsFrozenWhileNewMessagesArrive) {
    auto state = std::make_shared<OrderedGatedSink::State>();
    auto sink = OrderedGatedSink{state};
    auto logger = ylog::AsyncLogger(
        ylog::AsyncLoggerConfig{.name = "frozen-flush-on",
                                .queue_capacity = 8,
                                .sinks = ylog::make_sinks(ylog::AnySink{sink, "%v"})});

    logger.info({}, "a");  // flush_level 默认 Off：a 不产生目标
    // 让 worker 卡在 a 的 write 上，保证 b、c 在目标决策之前都已入队。
    EXPECT_TRUE(state->entered_a.try_acquire_for(std::chrono::milliseconds(1000)));

    logger.flush_on(ylog::Level::Info);
    logger.info({}, "b");  // 目标冻结在 2
    logger.info({}, "c");  // 只合并到下一轮（3），不能推高当前目标

    state->release_a.release();  // 失败路径也先放行闸门，避免 join 挂住
    logger.flush();
    logger.stop();

    auto events = sink.snapshot();
    auto flushed = std::find(events.begin(), events.end(), std::string("flush"));
    auto wrote_c = std::find(events.begin(), events.end(), std::string("write:c\n"));
    ASSERT_NE(flushed, events.end());
    ASSERT_NE(wrote_c, events.end());
    EXPECT_LT(flushed, wrote_c) << "flush_on 目标被后续入队推高，自动刷写被推迟到 c 之后";
}

// 早期显式 flush() 的独立保证：目标 2 结清后立即返回，即使目标 3 的消息仍卡在 sink 里。
// 先用 pending_flush_requests() 确认第一个请求已登记，再入队会卡住的 c 并登记第二个请求，
// 不依赖 sleep 猜线程调度。
TEST(AsyncLoggerTest, EarlyExplicitFlushReturnsBeforeLaterBlockedWrite) {
    auto state = std::make_shared<OrderedGatedSink::State>();
    state->block_c = true;
    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "early-explicit-flush",
        .queue_capacity = 8,
        .sinks = ylog::make_sinks(ylog::AnySink{OrderedGatedSink{state}, "%v"})});

    logger.info({}, "a");  // seq 0，worker 会停在它的 write 上
    auto a_entered = state->entered_a.try_acquire_for(std::chrono::milliseconds(1000));
    logger.info({}, "b");  // 位置 1；此时 enqueue_pos_ == 2

    auto early_done = std::counting_semaphore<64>{0};
    auto early = std::jthread([&logger, &early_done] {
        logger.flush();  // 目标 2
        early_done.release();
    });

    // 确认第一个请求已登记，再投递后续消息。
    auto registered = false;
    for (auto spin = 0; spin < 1000 && !registered; ++spin) {
        registered = logger.pending_flush_requests() >= 1;
        if (!registered) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    logger.info({}, "c");  // seq 2，worker 写入 c 时会卡住
    auto late_done = std::counting_semaphore<64>{0};
    auto late = std::jthread([&logger, &late_done] {
        logger.flush();  // 目标 3
        late_done.release();
    });

    // 放行 a 之前确认两个请求同时待结算。否则 worker 可能先结清目标 2、late 才登记
    // 目标 3——只保留最大目标的旧实现也能通过，测试就失去判别力。
    auto both_pending = false;
    for (auto spin = 0; spin < 1000 && !both_pending; ++spin) {
        both_pending = logger.pending_flush_requests() == 2;
        if (!both_pending) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    state->release_a.release();

    // 先等 c 进入被闸门卡住的 write，再检查两个请求的返回情况。
    auto c_blocked = state->entered_c.try_acquire_for(std::chrono::milliseconds(1000));
    auto early_returned = early_done.try_acquire_for(std::chrono::milliseconds(1000));
    auto late_returned_while_blocked = late_done.try_acquire_for(std::chrono::milliseconds(0));

    // 失败路径也先放行闸门，再 join；断言放在 join 之后，避免早退挂住线程。
    state->release_c.release();
    early.join();
    late.join();
    logger.stop();

    EXPECT_TRUE(a_entered) << "worker 没有进入 a 的 write";
    EXPECT_TRUE(registered) << "早期 flush 请求没有登记";
    EXPECT_TRUE(both_pending) << "两个 flush 目标没有同时待结算，用例不具备判别力";
    EXPECT_TRUE(c_blocked) << "worker 没有在 c 的 write 上停住";
    EXPECT_TRUE(early_returned) << "早期 flush() 没有在目标 2 结清后返回";
    EXPECT_FALSE(late_returned_while_blocked) << "目标 3 在 c 写入完成前就返回了";
}

// 容量不必是 2 的幂：无锁环的槽位下标用取模，注释里承诺过任意正整数。
TEST(AsyncLoggerTest, AcceptsNonPowerOfTwoCapacity) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto view = AsyncRecordingSink{state};
    auto logger = ylog::AsyncLogger(
        ylog::AsyncLoggerConfig{.name = "async-cap-3",
                                .queue_capacity = 3,
                                .sinks = ylog::make_sinks(ylog::AnySink{view, "%v"})});

    EXPECT_EQ(logger.queue_capacity(), 3u);
    EXPECT_EQ(logger.overflow_policy(), ylog::OverflowPolicy::Block);

    for (auto i = 0; i < 100; ++i) {
        logger.info({}, "c3-{}", i);
    }
    logger.flush();
    logger.stop();

    EXPECT_EQ(view.snapshot().size(), 100u) << "容量 3 时丢了消息";
}

// OverrunOldest 的账必须平：每条被接受的消息要么写出、要么被覆盖并上报一次。
// 多生产者下重试期间可能一轮驱逐多条，这条用例专门盯「逐条上报」是否成立。
TEST(AsyncLoggerTest, OverrunOldestReportsEveryDroppedMessage) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto view = AsyncRecordingSink{state};
    auto reports = ErrorReports{std::make_shared<ErrorReports::State>()};

    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async-overrun-accounting",
        .queue_capacity = 1,
        .overflow_policy = ylog::OverflowPolicy::OverrunOldest,
        .err_handler = reports.handler(),
        .sinks = ylog::make_sinks(ylog::AnySink{view, "%v"}),
    });

    constexpr auto producer_count = 4;
    constexpr auto per_producer = 500;
    auto producers = std::vector<std::jthread>{};
    for (auto producer = 0; producer < producer_count; ++producer) {
        producers.emplace_back([&logger, producer] {
            for (auto index = 0; index < per_producer; ++index) {
                logger.info({}, "p{}-{}", producer, index);
            }
        });
    }
    for (auto& producer : producers) {
        producer.join();
    }
    logger.flush();
    logger.stop();

    auto normalize = [](std::string text) -> std::string {
        constexpr auto prefix = std::string_view{"溢出：覆盖最旧消息 "};
        constexpr auto suffix = std::string_view{"（策略 OverrunOldest）"};
        if (text.starts_with(prefix)) {
            text.erase(0, prefix.size());
        }
        if (text.ends_with(suffix)) {
            text.erase(text.size() - suffix.size());
        }
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
            text.pop_back();
        }
        return text;
    };

    auto seen = std::unordered_set<std::string>{};
    for (auto line : view.snapshot()) {
        EXPECT_TRUE(seen.insert(normalize(std::move(line))).second) << "同一条消息写了两遍";
    }
    for (const auto& report : reports.snapshot()) {
        EXPECT_TRUE(seen.insert(normalize(report)).second)
            << "同一条消息被上报两次或已写出却又上报：" << report;
    }
    EXPECT_EQ(seen.size(), static_cast<std::size_t>(producer_count) * per_producer)
        << "写出 + 上报不等于准入条数：有消息被覆盖后没有上报";
}

// flush() 与 stop() 并发时，flush() 必须在工作线程退出前拿到结算，不得永久阻塞。
TEST(AsyncLoggerTest, FlushRacingWithStopReturns) {
    auto gate = SinkGate{};
    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async-flush-stop-race",
        .queue_capacity = 16,
        .sinks = ylog::make_sinks(ylog::AnySink{BlockingSink{&gate}, "%v"})});

    logger.info({}, "held");
    ASSERT_TRUE(gate.entered.try_acquire_for(std::chrono::milliseconds{1000}))
        << "工作线程没有进入 write";
    logger.info({}, "queued");

    auto flushed = std::binary_semaphore{0};
    auto flusher = std::jthread([&logger, &flushed] {
        logger.flush();
        flushed.release();
    });
    auto stopper = std::jthread([&logger] { logger.stop(); });

    // 放行 worker：它先排空队列、结清这次 flush，再收尾退出。
    gate.release.release(8);

    EXPECT_TRUE(flushed.try_acquire_for(std::chrono::seconds{2}))
        << "flush() 与 stop() 并发时被永久阻塞";
    stopper.join();
    flusher.join();
}

// 交接诊断计数：只在 YLOG_ASYNC_DIAGNOSTICS 构建里累加，默认构建全部保持 0。
// 它不是稳定接口，只用来给「交接税」改进提供可重复的判据。
#if defined(YLOG_ASYNC_DIAGNOSTICS)
TEST(AsyncLoggerTest, DiagnosticsCountQueueHandoffs) {
    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async-diag",
        .sinks = ylog::make_sinks(ylog::AnySink{ylog::NullSink{}, "%v"}),
    });

    constexpr auto messages = std::uint64_t{200};
    for (auto i = std::uint64_t{0}; i < messages; ++i) {
        logger.info({}, "diag {}", i);
    }
    logger.flush();
    logger.stop();

    auto stats = logger.diagnostics();
    EXPECT_EQ(stats.admits, messages);
    EXPECT_EQ(stats.delivered, messages);
    EXPECT_GT(stats.batches, std::uint64_t{0});
    // 唤醒只发生在工作线程真的在等时，因此必然不多于准入次数；「一次睡眠最多一次」
    // 由 WakesTheWorkerAtMostOncePerSleep 用闸门确定性地验证。
    EXPECT_LE(stats.wakeups, stats.admits);
    EXPECT_GT(stats.pop_count, std::uint64_t{0});
    EXPECT_GT(stats.admit_ns, std::uint64_t{0});
    EXPECT_GT(stats.pop_ns, std::uint64_t{0});
}

// 工作线程被 sink 钉住期间，后续入队都不应再产生唤醒：一次睡眠周期最多一次通知。
// 用诊断计数观察，因为这条性质在外部行为上不可见。
TEST(AsyncLoggerTest, WakesTheWorkerAtMostOncePerSleep) {
    auto gate = SinkGate{};
    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async-wake-once",
        .sinks = ylog::make_sinks(ylog::AnySink{BlockingSink{&gate}, "%v"}),
    });

    constexpr auto queued = std::uint64_t{40};

    // 第一条把工作线程钉在 write 上；此后它不会再回到就绪等待。
    logger.info({}, "first");
    ASSERT_TRUE(gate.entered.try_acquire_for(std::chrono::milliseconds{2000}))
        << "工作线程没有进入 write";

    for (auto i = std::uint64_t{1}; i < queued; ++i) {
        logger.info({}, "rest {}", i);
    }

    // 放行全部写入；工作线程排空后回到等待，此时 flush / stop 的唤醒不计入 admit 计数。
    gate.release.release(static_cast<std::ptrdiff_t>(queued));
    logger.flush();
    logger.stop();

    auto stats = logger.diagnostics();
    EXPECT_EQ(stats.admits, queued);
    EXPECT_EQ(stats.delivered, queued);
    EXPECT_LE(stats.wakeups, std::uint64_t{1});
}
#else
TEST(AsyncLoggerTest, DiagnosticsAreCompiledOutWithoutTheBuildOption) {
    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "async-diag-off",
        .sinks = ylog::make_sinks(ylog::AnySink{ylog::NullSink{}, "%v"}),
    });

    for (auto i = 0; i < 8; ++i) {
        logger.info({}, "diag {}", i);
    }
    logger.flush();
    logger.stop();

    auto stats = logger.diagnostics();
    EXPECT_EQ(stats.admits, std::uint64_t{0});
    EXPECT_EQ(stats.delivered, std::uint64_t{0});
    EXPECT_EQ(stats.wakeups, std::uint64_t{0});
    EXPECT_EQ(stats.admit_ns, std::uint64_t{0});
    EXPECT_EQ(stats.pop_ns, std::uint64_t{0});
    EXPECT_EQ(stats.pop_count, std::uint64_t{0});
}
#endif
