#include "gtest/gtest.h"

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

import std;
import ylog;
import test_support;

TEST(RegistryTest, FreshInstanceHoldsReservedNameBeforeLazyCreation) {
    // 可构造的 Registry：不再需要独立进程来拿未受污染的命名表。
    auto registry = ylog::Registry{};

    // 新实例上槽位还没人用过，如实为 false。
    EXPECT_FALSE(registry.contains("default"));

    EXPECT_THROW(
        registry.create_async(std::string(ylog::default_logger_name), ylog::AsyncLoggerConfig{}),
        std::invalid_argument);

    // 失败的注册不留下任何槽位：既没有异步组件，也没有被预占的同步条目。
    EXPECT_FALSE(registry.contains("default"));
    EXPECT_EQ(registry.get_async("default"), nullptr);

    // 随后懒创建定型：恰好一个 StdoutSink，且 get 拿到的是同一实例。
    EXPECT_THROW(
        registry.create(ylog::LoggerConfig{.name = std::string(ylog::default_logger_name)}),
        std::invalid_argument);
    auto& logger = registry.default_logger();
    EXPECT_EQ(registry.default_logger().sink_count(), 1u);
    EXPECT_EQ(registry.get("default").get(), &logger);

    // 常驻：不可摘除。
    EXPECT_FALSE(registry.drop("default"));
    EXPECT_TRUE(registry.contains("default"));
}

TEST(RegistryTest, CreateAndGet) {
    auto& registry = ylog::Registry::instance();
    auto logger = registry.create(ylog::LoggerConfig{.name = "test-app"});
    logger->set_level(ylog::Level::Debug);

    EXPECT_EQ(registry.get("test-app")->name(), "test-app");
    EXPECT_EQ(registry.get("missing"), nullptr);
    EXPECT_TRUE(registry.contains("test-app"));

    // 一条后置条件：名字已占用就抛，不再静默忽略新配置。
    EXPECT_THROW(registry.create(ylog::LoggerConfig{.name = "test-app"}), std::invalid_argument);
    EXPECT_EQ(registry.get("test-app"), logger);

    EXPECT_TRUE(registry.drop("test-app"));
    EXPECT_FALSE(registry.contains("test-app"));
}

TEST(RegistryTest, DefaultLoggerIsRegistrySlot) {
    auto& registry = ylog::Registry::instance();
    auto& logger = ylog::default_logger();

    // 保留名只能经 default_logger() 获得，create 一律拒绝。
    EXPECT_THROW(
        registry.create(ylog::LoggerConfig{.name = std::string(ylog::default_logger_name)}),
        std::invalid_argument);
    EXPECT_EQ(registry.get("default").get(), &logger);
    EXPECT_EQ(logger.name(), ylog::default_logger_name);
}

TEST(RegistryTest, DefaultSlotOwnsItsSinkSet) {
    auto& registry = ylog::Registry::instance();

    // 初始集合由 Registry 在创建期给定：恰好一个 StdoutSink。
    EXPECT_EQ(ylog::default_logger().sink_count(), 1u);

    // 保留名的集合不接受外部指定：给了 sink 就报错，而不是静默丢弃。
    EXPECT_THROW(registry.create(ylog::LoggerConfig{
                     .name = std::string(ylog::default_logger_name),
                     .sinks = ylog::make_sinks(ylog::AnySink{ylog::NullSink{}, "%v"})}),
                 std::invalid_argument);

    // 级别同属创建期定型：显式指定同样报错，而不是静默丢弃；改级别的唯一入口是
    // set_level（见 FreeFunctionsTargetDefaultSlot）。
    EXPECT_THROW(registry.create(ylog::LoggerConfig{.name = std::string(ylog::default_logger_name),
                                                    .level = ylog::Level::Debug}),
                 std::invalid_argument);
}

TEST(RegistryTest, DefaultLoggerIsPermanent) {
    auto& registry = ylog::Registry::instance();
    auto* logger = &ylog::default_logger();

    EXPECT_FALSE(registry.drop("default"));
    EXPECT_TRUE(registry.contains("default"));
    EXPECT_EQ(&ylog::default_logger(), logger);

    registry.create(ylog::LoggerConfig{.name = "doomed"});
    registry.drop_all();
    EXPECT_FALSE(registry.contains("doomed"));
    EXPECT_TRUE(registry.contains("default"));
    EXPECT_EQ(&ylog::default_logger(), logger);
}

TEST(RegistryTest, FreeFunctionsTargetDefaultSlot) {
    auto& registry = ylog::Registry::instance();

    ylog::set_level(ylog::Level::Warning);
    EXPECT_EQ(ylog::default_logger().level(), ylog::Level::Warning);

    // 按名字配置与自由函数作用于同一实例，两条路径可互换。
    EXPECT_TRUE(registry.set_level(ylog::default_logger_name, ylog::Level::Error));
    EXPECT_EQ(ylog::default_logger().level(), ylog::Level::Error);
}

TEST(RegistryAsyncTest, CreatesAndFindsAsyncLogger) {
    auto& registry = ylog::Registry::instance();
    auto logger = registry.create_async("async-registry", ylog::AsyncLoggerConfig{});

    EXPECT_EQ(logger->name(), "async-registry");
    EXPECT_EQ(registry.get_async("async-registry"), logger);
    EXPECT_EQ(registry.get("async-registry"), nullptr);
    EXPECT_EQ(registry.get_async("missing"), nullptr);
    EXPECT_TRUE(registry.contains("async-registry"));

    registry.drop_all();
    EXPECT_FALSE(registry.contains("async-registry"));
}

TEST(RegistryAsyncTest, RejectsNameCollisionAcrossTypes) {
    auto& registry = ylog::Registry::instance();
    registry.create(ylog::LoggerConfig{.name = "collision-sync"});

    EXPECT_THROW(registry.create_async("collision-sync", ylog::AsyncLoggerConfig{}),
                 std::invalid_argument);

    registry.create_async("collision-async", ylog::AsyncLoggerConfig{});
    EXPECT_THROW(registry.create(ylog::LoggerConfig{.name = "collision-async"}),
                 std::invalid_argument);

    registry.drop_all();
}

TEST(RegistryAsyncTest, RejectsReservedDefaultName) {
    auto& registry = ylog::Registry::instance();

    // default 是保留名：异步注册一律拒绝，与槽位是否已经懒创建无关。
    EXPECT_THROW(
        registry.create_async(std::string(ylog::default_logger_name), ylog::AsyncLoggerConfig{}),
        std::invalid_argument);
    EXPECT_EQ(registry.get_async("default"), nullptr);

    // 这次拒绝没有把 default 变成异步组件；同步侧也只能经 default_logger() 获得。
    EXPECT_THROW(
        registry.create(ylog::LoggerConfig{.name = std::string(ylog::default_logger_name)}),
        std::invalid_argument);
    auto& default_ref = ylog::default_logger();
    EXPECT_EQ(registry.get("default").get(), &default_ref);
}

TEST(RegistryAsyncTest, SetLevelByNameFiltersAsyncMessages) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto view = AsyncRecordingSink{state};

    auto& registry = ylog::Registry::instance();
    auto logger = registry.create_async(
        "async-level",
        ylog::AsyncLoggerConfig{.sinks = ylog::make_sinks(ylog::AnySink{view, "%v"})});

    EXPECT_TRUE(registry.set_level("async-level", ylog::Level::Warning));
    EXPECT_FALSE(registry.set_level("missing", ylog::Level::Warning));
    EXPECT_EQ(logger->level(), ylog::Level::Warning);

    logger->info({}, "dropped");
    logger->warning({}, "kept");

    ASSERT_TRUE(view.wait_for(1, std::chrono::milliseconds(1000)));

    auto lines = view.snapshot();
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines[0], "kept\n");

    registry.drop_all();
}

TEST(RegistryAsyncTest, FlushAllIsBarrierForAsyncLoggers) {
    auto directory = temp_test_path("registry-async-flush");
    std::filesystem::create_directories(directory);
    auto path = directory / "flush.log";

    auto& registry = ylog::Registry::instance();
    auto logger = registry.create_async(
        "async-flush-all", ylog::AsyncLoggerConfig{.sinks = ylog::make_sinks(ylog::AnySink{
                                                      ylog::FileSink(path.string()), "%v"})});
    logger->info({}, "persisted");

    registry.flush_all();
    EXPECT_EQ(read_all(path), "persisted\n");

    registry.drop_all();
    std::filesystem::remove_all(directory);
}

TEST(RegistryAsyncTest, DropDrainsWithoutExplicitStop) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto view = AsyncRecordingSink{state};

    auto& registry = ylog::Registry::instance();
    registry.create_async("async-drop",
                          ylog::AsyncLoggerConfig{.sinks = ylog::make_sinks(
                                                      ylog::AnySink{view, "%v"})});
    // 不持有句柄：drop 后表项是最后一个持有者，排空必须在 drop 返回前完成。
    for (int i = 0; i < 100; ++i) {
        registry.get_async("async-drop")->info({}, "line-{}", i);
    }

    EXPECT_TRUE(registry.drop("async-drop"));
    EXPECT_FALSE(registry.contains("async-drop"));

    EXPECT_EQ(view.snapshot().size(), 100u) << "drop() 时没有排空已入队的消息";
}

TEST(RegistryAsyncTest, HandlesOutliveDropUntilLastRelease) {
    auto state = std::make_shared<AsyncRecordingSink::State>();
    auto view = AsyncRecordingSink{state};

    auto& registry = ylog::Registry::instance();
    auto logger = registry.create_async(
        "async-outlive",
        ylog::AsyncLoggerConfig{.sinks = ylog::make_sinks(ylog::AnySink{view, "%v"})});
    logger->info({}, "before-drop");

    // drop 只摘除表项；调用方仍持有的句柄让组件继续存活。
    EXPECT_TRUE(registry.drop("async-outlive"));
    EXPECT_FALSE(registry.contains("async-outlive"));
    logger->info({}, "after-drop");
    ASSERT_TRUE(view.wait_for(2, std::chrono::milliseconds(1000)));

    // 最后一个句柄释放时才停机排空。
    logger.reset();
    EXPECT_EQ(view.snapshot().size(), 2u);
}
