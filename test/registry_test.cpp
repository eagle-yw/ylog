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
    registry.create_async("async-drop", ylog::AsyncLoggerConfig{
                                            .sinks = ylog::make_sinks(ylog::AnySink{view, "%v"})});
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

// 控制面收成一条 interface：set_level / flush_all / set_pattern 对两种组件各走一圈，
// 不再为每种操作写一遍 if/else 与两份列表。
TEST(RegistryTest, ControlSurfaceCoversBothComponentTypes) {
    auto& registry = ylog::Registry::instance();
    auto sync = registry.create(ylog::LoggerConfig{
        .name = "control-sync", .sinks = ylog::make_sinks(ylog::AnySink{ylog::NullSink{}, "%v"})});
    auto async = registry.create_async(
        "control-async",
        ylog::AsyncLoggerConfig{.sinks = ylog::make_sinks(ylog::AnySink{ylog::NullSink{}, "%v"})});

    registry.set_level(ylog::Level::Warning);
    EXPECT_EQ(sync->level(), ylog::Level::Warning);
    EXPECT_EQ(async->level(), ylog::Level::Warning);

    registry.set_pattern("%l:%v");
    EXPECT_EQ(sync->sink_pattern(0), "%l:%v");
    EXPECT_EQ(async->sink_pattern(0), "%l:%v");

    // flush_all 是屏障：对异步组件也成立（不抛、不阻塞在已停机的组件上）。
    EXPECT_NO_THROW(registry.flush_all());

    registry.drop_all();
}

namespace {

// 默认槽位是进程级全局状态：替换类用例必须换回原对象，否则后面的用例看到的
// 是上一个用例装的 sink。构造时先把槽位逼出来，替换才有一个旧句柄可交回。
struct DefaultSlotGuard {
    ylog::Registry& registry = ylog::Registry::instance();
    std::shared_ptr<ylog::Logger> original;

    DefaultSlotGuard() {
        registry.default_logger();
        original = registry.get(ylog::default_logger_name);
    }

    DefaultSlotGuard(const DefaultSlotGuard&) = delete;
    auto operator=(const DefaultSlotGuard&) -> DefaultSlotGuard& = delete;

    ~DefaultSlotGuard() {
        if (original) {
            registry.replace_default_logger(std::move(original));
        }
    }
};

// 只记录行的 logger：替换的断言只看「写到了哪个对象的 sink」。
auto capturing_logger(std::string_view name, std::string* out) -> std::shared_ptr<ylog::Logger> {
    return std::make_shared<ylog::Logger>(ylog::LoggerConfig{
        .name = std::string(name),
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{out}, "%v"}),
    });
}

}  // namespace

// 替换默认槽位：自由函数与两条配置入口都路由到新对象，保留名的其它约束不变。
TEST(RegistryTest, ReplacingDefaultRoutesFreeFunctions) {
    auto guard = DefaultSlotGuard{};
    auto& registry = guard.registry;
    auto captured = std::string{};
    auto replacement = capturing_logger("replacement", &captured);

    auto previous = registry.replace_default_logger(replacement);
    ASSERT_EQ(previous, guard.original) << "替换把旧句柄交回调用方";

    ylog::info({}, "routed");
    EXPECT_EQ(captured, "routed\n") << "自由函数写进了新对象的 sink";
    EXPECT_EQ(&ylog::default_logger(), replacement.get());
    EXPECT_EQ(registry.get(ylog::default_logger_name), replacement);

    // 槽位的名字是 default，对象自己的名字是 replacement：日志行里带的是后者。
    EXPECT_EQ(registry.default_logger().name(), "replacement");

    ylog::set_level(ylog::Level::Warning);
    EXPECT_EQ(replacement->level(), ylog::Level::Warning);
    ylog::set_pattern("%l:%v");
    EXPECT_EQ(replacement->sink_pattern(0), "%l:%v");

    // 替换不改写保留名的规则：普通创建照旧拒绝，槽位照旧不可摘除。
    EXPECT_THROW(registry.create(ylog::LoggerConfig{.name = "default"}), std::invalid_argument);
    EXPECT_FALSE(registry.drop(ylog::default_logger_name));
}

// 旧对象由调用方保有：替换既不销毁它，也不改写它。
TEST(RegistryTest, ReplacingDefaultLeavesPreviousLoggerUsable) {
    auto guard = DefaultSlotGuard{};
    auto& registry = guard.registry;

    auto old_output = std::string{};
    auto old_logger = capturing_logger("old-default", &old_output);
    registry.replace_default_logger(old_logger);

    auto new_output = std::string{};
    auto previous = registry.replace_default_logger(capturing_logger("new-default", &new_output));
    ASSERT_EQ(previous, old_logger);

    previous->info({}, "still alive");
    EXPECT_EQ(old_output, "still alive\n");
    EXPECT_EQ(new_output, "");

    ylog::info({}, "to the new one");
    EXPECT_EQ(new_output, "to the new one\n");
    EXPECT_EQ(old_output, "still alive\n");
}

// 空句柄是调用方违约：槽位必须始终指向一个对象，拒绝时不留任何改动。
TEST(RegistryTest, ReplacingDefaultRejectsNullHandle) {
    auto guard = DefaultSlotGuard{};
    auto& registry = guard.registry;

    EXPECT_THROW(registry.replace_default_logger(nullptr), std::invalid_argument);
    EXPECT_EQ(&registry.default_logger(), guard.original.get());
}

// 槽位尚未懒创建时，替换等价于安装：没有旧句柄可交回。
TEST(RegistryTest, ReplacingDefaultInstallsOnEmptySlot) {
    auto registry = ylog::Registry{};
    auto captured = std::string{};
    auto replacement = capturing_logger("installed", &captured);

    EXPECT_FALSE(registry.contains(ylog::default_logger_name));
    EXPECT_EQ(registry.replace_default_logger(replacement), nullptr);
    EXPECT_TRUE(registry.contains(ylog::default_logger_name));
    EXPECT_EQ(&registry.default_logger(), replacement.get());
}

// 替换与写入并发：TSan 下不得有数据竞争。旧句柄留在调用方手里，热路径刚取到的
// 引用因此在替换之后仍指向活对象——这正是替换的契约。
TEST(RegistryTest, ReplacingDefaultUnderConcurrentLogging) {
    auto guard = DefaultSlotGuard{};
    auto& registry = guard.registry;

    auto first_output = std::string{};
    auto second_output = std::string{};
    auto first = capturing_logger("first", &first_output);
    auto second = capturing_logger("second", &second_output);
    registry.replace_default_logger(first);

    auto stop = std::atomic<bool>{false};
    auto writer = std::jthread([&stop] {
        while (!stop.load(std::memory_order_relaxed)) {
            ylog::info({}, "line");
        }
    });

    // 交回的旧句柄全部留在本用例里：没有它们，写入线程可能正指着一个已析构的对象。
    auto retired = std::vector<std::shared_ptr<ylog::Logger>>{};
    for (auto round = 0; round < 200; ++round) {
        retired.push_back(registry.replace_default_logger(round % 2 == 0 ? second : first));
    }
    stop.store(true, std::memory_order_relaxed);
    writer.join();

    EXPECT_GT(first_output.size() + second_output.size(), 0u);
    EXPECT_EQ(&ylog::default_logger(), first.get()) << "最后一轮装的是 first";
}

// drop 的后置条件只有一条：表项被摘除。析构与排空归最后一个句柄——这条口径
// 与 HandlesOutliveDropUntilLastRelease 成对，注释与行为因此一致。
TEST(RegistryTest, DropOnlyRemovesTheEntry) {
    auto& registry = ylog::Registry::instance();
    auto logger = registry.create(ylog::LoggerConfig{.name = "drop-entry"});

    EXPECT_TRUE(registry.drop("drop-entry"));
    EXPECT_FALSE(registry.contains("drop-entry"));
    EXPECT_EQ(registry.get("drop-entry"), nullptr);

    // 句柄仍然有效：对象没有随表项一起消失。
    EXPECT_EQ(logger->name(), "drop-entry");
    EXPECT_FALSE(registry.drop("drop-entry")) << "已摘除的名字不能再次摘除";
}
