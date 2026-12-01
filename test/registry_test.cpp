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

// 替换前取到的引用有效期与旧句柄等长：Registry 不保活旧对象，句柄一丢引用就作废，
// 因此这里只断言「握着旧句柄期间」那一段——这与 :registry 类头的引用契约同口径。
TEST(RegistryTest, PriorReferenceStaysValidWhileTheOldHandleIsHeld) {
    auto guard = DefaultSlotGuard{};
    auto& registry = guard.registry;

    auto old_output = std::string{};
    auto old_logger = capturing_logger("pinned-default", &old_output);
    registry.replace_default_logger(old_logger);

    // 热路径视角：只留下引用，句柄在调用方手里。
    auto& pinned = registry.default_logger();
    auto next_output = std::string{};
    auto previous = registry.replace_default_logger(capturing_logger("next-default", &next_output));

    EXPECT_EQ(pinned.name(), "pinned-default");
    pinned.info({}, "through old reference");
    EXPECT_EQ(old_output, "through old reference\n");
    EXPECT_EQ(next_output, "");

    // Registry 不再为旧对象留第二份所有权：引用计数只有 old_logger 与 previous 两份。
    ASSERT_EQ(previous, old_logger);
    EXPECT_EQ(previous.use_count(), 2L) << "Registry 不应再保活被替换下来的 logger";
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

// 接管：外部构造的同步 logger 按自己的名字进表，get 交出的正是调用方手里那个对象。
TEST(RegistryTest, AdoptRegistersExistingLoggerUnderItsName) {
    auto registry = ylog::Registry{};
    auto captured = std::string{};
    auto logger = capturing_logger("adopted", &captured);

    registry.adopt(logger);

    EXPECT_EQ(registry.get("adopted"), logger);
    EXPECT_TRUE(registry.contains("adopted"));

    // 表项与调用方共用所有权：同一个对象，写入照旧落到它自己的 sink。
    logger->info({}, "kept");
    EXPECT_EQ(captured, "kept\n");

    // 表项的控制句柄与创建路径同源：按名字改级别、flush_all 也作用于这个对象。
    EXPECT_TRUE(registry.set_level("adopted", ylog::Level::Warning));
    EXPECT_EQ(logger->level(), ylog::Level::Warning);
    EXPECT_NO_THROW(registry.flush_all());
}

// 重名与 create 同一条后置条件：拒绝且不留改动，两条创建入口可互换。
TEST(RegistryTest, AdoptRejectsOccupiedName) {
    auto registry = ylog::Registry{};
    auto first_output = std::string{};
    auto second_output = std::string{};
    auto first = capturing_logger("taken", &first_output);

    registry.adopt(first);
    EXPECT_THROW(registry.adopt(capturing_logger("taken", &second_output)), std::invalid_argument);
    EXPECT_EQ(registry.get("taken"), first) << "失败的接管不改动已注册的对象";

    // 接管留下的也是普通条目：create 照旧拒绝这个已被占用的名字。
    EXPECT_THROW(registry.create(ylog::LoggerConfig{.name = "taken"}), std::invalid_argument);

    registry.create(ylog::LoggerConfig{.name = "created-first"});
    EXPECT_THROW(registry.adopt(capturing_logger("created-first", &second_output)),
                 std::invalid_argument);
}

// 保留名先于查表生效：名字叫 default 的对象不得经接管进入命名表。
TEST(RegistryTest, AdoptRejectsReservedDefaultName) {
    auto registry = ylog::Registry{};
    auto output = std::string{};

    EXPECT_THROW(registry.adopt(capturing_logger("default", &output)), std::invalid_argument);

    // 拒绝不留槽位：contains 仍为 false，槽位之后照旧由懒创建定型。
    EXPECT_FALSE(registry.contains(ylog::default_logger_name));
    EXPECT_EQ(registry.get(ylog::default_logger_name), nullptr);

    auto& slot = registry.default_logger();
    EXPECT_EQ(registry.get(ylog::default_logger_name).get(), &slot)
        << "接管没有把保留名变成普通条目";
}

// 空句柄是调用方违约：没有对象可接管，也没有名字可查。
TEST(RegistryTest, AdoptRejectsNullHandle) {
    auto registry = ylog::Registry{};

    EXPECT_THROW(registry.adopt(nullptr), std::invalid_argument);
    EXPECT_THROW(registry.adopt(std::shared_ptr<ylog::Logger>{}), std::invalid_argument);
}

// 表项只交还它那一份所有权：drop 之后调用方的句柄仍然指着活对象。
TEST(RegistryTest, AdoptedHandleOutlivesDrop) {
    auto registry = ylog::Registry{};
    auto output = std::string{};
    auto logger = capturing_logger("adopted-drop", &output);

    registry.adopt(logger);
    EXPECT_TRUE(registry.drop("adopted-drop"));
    EXPECT_FALSE(registry.contains("adopted-drop"));
    EXPECT_EQ(registry.get("adopted-drop"), nullptr);

    logger->info({}, "after-drop");
    EXPECT_EQ(output, "after-drop\n");
}

// 自由函数只走 default 槽位：接管的条目因此可以整个装进槽位，之后自由函数写到它。
TEST(RegistryTest, AdoptedLoggerCanTakeTheDefaultSlot) {
    auto guard = DefaultSlotGuard{};
    auto& registry = guard.registry;
    auto captured = std::string{};
    auto logger = capturing_logger("adopted-default", &captured);

    registry.adopt(logger);
    registry.replace_default_logger(registry.get("adopted-default"));

    ylog::info({}, "routed");
    EXPECT_EQ(captured, "routed\n");
    EXPECT_EQ(&ylog::default_logger(), logger.get());

    // 槽位另持一份句柄：摘除表项不影响已经装进槽位的对象。
    EXPECT_TRUE(registry.drop("adopted-default"));
    ylog::info({}, "still routed");
    EXPECT_EQ(captured, "routed\nstill routed\n");
}

// 接管只对同步 logger 开口：AsyncLogger 与 Logger 之间没有继承关系，类型层面就传不进来。
static_assert(std::is_invocable_v<decltype(&ylog::Registry::adopt),
                                  ylog::Registry&,
                                  std::shared_ptr<ylog::Logger>>,
              "同步 logger 可以接管");
static_assert(!std::is_invocable_v<decltype(&ylog::Registry::adopt),
                                   ylog::Registry&,
                                   std::shared_ptr<ylog::AsyncLogger>>,
              "异步组件不能接管：worker 生命周期与配置封板另开一单");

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
