#include "env_support.hpp"
#include "gtest/gtest.h"

import std;
import ylog;

namespace {

// 只关心级别的 logger：sink 集合留空（空集合合法，语义是丢弃）。
auto make_logger(std::string_view name) -> std::shared_ptr<ylog::Logger> {
    return ylog::Registry::instance().create(ylog::LoggerConfig{.name = std::string(name)});
}

// 上报走 stderr：把缓冲换掉，断言「用户能看到的字节」而不是某个内部接口。
class StderrCapture {
public:
    StderrCapture() : previous_(std::cerr.rdbuf(buffer_.rdbuf())) {}
    ~StderrCapture() { std::cerr.rdbuf(previous_); }

    StderrCapture(const StderrCapture&) = delete;
    auto operator=(const StderrCapture&) -> StderrCapture& = delete;

    auto text() -> std::string { return buffer_.str(); }

private:
    std::ostringstream buffer_;
    std::streambuf* previous_;
};

// 默认上报器是进程级约 1 秒的窗口，窗口状态在用例之间共享。本文件是唯一读这个窗口
// 的地方，凡断言「有上报」的用例都先等窗口过去——否则 --gtest_repeat 或前一个用例
// 的窗口会让断言空转。
auto settle_report_window() -> void {
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
}

}  // namespace

// 不调用就不改变任何东西：环境变量的存在本身没有副作用。
TEST(ConfigTest, AbsentVariableChangesNothing) {
    auto guard = test_env::Guard{"YLOG_LEVEL"};
    auto logger = make_logger("env-absent");

    ylog::load_env_levels();

    EXPECT_EQ(logger->level(), ylog::Level::Info);

    ylog::Registry::instance().drop_all();
}

// 显式入口 + 默认变量名：设置后按名字生效，同步与异步组件同一条路径。
TEST(ConfigTest, AppliesLevelsByNameFromTheDefaultVariable) {
    auto guard = test_env::Guard{"YLOG_LEVEL"};
    auto sync = make_logger("env-sync");
    auto async = ylog::Registry::instance().create_async("env-async", ylog::AsyncLoggerConfig{});

    guard.set("env-sync=Debug,env-async=Warning");
    ylog::load_env_levels();

    EXPECT_EQ(sync->level(), ylog::Level::Debug);
    EXPECT_EQ(async->level(), ylog::Level::Warning);

    ylog::Registry::instance().drop_all();
}

// 名字与级别两侧的空白不算内容；级别名不区分大小写，环境变量里手写的大小写混排
// 因此不会变成「非法值」。
TEST(ConfigTest, TrimsEntriesAndIgnoresLevelNameCase) {
    auto guard = test_env::Guard{"YLOG_LEVEL"};
    auto logger = make_logger("env-trim");

    guard.set("  env-trim = debug  ");
    ylog::load_env_levels();

    EXPECT_EQ(logger->level(), ylog::Level::Debug);

    ylog::Registry::instance().drop_all();
}

// 变量名可换：默认参数只是默认，多实例/多进程共用一个环境变量时由调用方指定。
TEST(ConfigTest, HonorsCustomVariableName) {
    auto custom = test_env::Guard{"YLOG_LEVEL_TEST_CUSTOM"};
    auto guard = test_env::Guard{"YLOG_LEVEL"};
    auto logger = make_logger("env-custom");

    // 默认变量里有值也不读：入口只认调用方给的变量名。
    guard.set("env-custom=Critical");
    custom.set("env-custom=Trace");
    ylog::load_env_levels("YLOG_LEVEL_TEST_CUSTOM");

    EXPECT_EQ(logger->level(), ylog::Level::Trace);

    ylog::Registry::instance().drop_all();
}

// 未知名字被忽略：拼错的 logger 名不是错误，也不触发上报。
TEST(ConfigTest, IgnoresUnknownLoggerNames) {
    auto guard = test_env::Guard{"YLOG_LEVEL"};
    auto logger = make_logger("env-known");
    auto capture = StderrCapture{};

    guard.set("env-typo=Debug");
    ylog::load_env_levels();

    EXPECT_EQ(logger->level(), ylog::Level::Info);
    EXPECT_TRUE(capture.text().empty());

    ylog::Registry::instance().drop_all();
}

// 同名项后者覆盖前者：一行里改两次，生效的是右边那个。
TEST(ConfigTest, LaterEntryOverridesEarlier) {
    auto guard = test_env::Guard{"YLOG_LEVEL"};
    auto logger = make_logger("env-dup");

    guard.set("env-dup=Debug,env-dup=Warning");
    ylog::load_env_levels();

    EXPECT_EQ(logger->level(), ylog::Level::Warning);

    ylog::Registry::instance().drop_all();
}

// 非法项：跳过并上报一次，其余合法项照常生效，进程不终止。
TEST(ConfigTest, ReportsInvalidEntriesAndAppliesTheRest) {
    auto guard = test_env::Guard{"YLOG_LEVEL"};
    auto good = make_logger("env-good");
    auto untouched = make_logger("env-untouched");

    settle_report_window();
    guard.set("env-good=Debug,env-untouched=Verbose,=Warning,env-no-equals");
    auto capture = StderrCapture{};
    ylog::load_env_levels();

    EXPECT_EQ(good->level(), ylog::Level::Debug) << "合法项不受非法项影响";
    EXPECT_EQ(untouched->level(), ylog::Level::Info) << "未知级别不得退化成某个默认级别";

    auto reported = capture.text();
    EXPECT_FALSE(reported.empty()) << "非法项必须有可见上报";
    EXPECT_NE(reported.find("env-untouched"), std::string::npos) << "上报指明是哪一项";
    EXPECT_EQ(reported.find("env-good"), std::string::npos) << "合法项不进上报";

    ylog::Registry::instance().drop_all();
}

// 限频：1 秒内第二次调用的上报被自己的窗口压住，同一进程反复加载不会刷屏。
TEST(ConfigTest, ReportIsRateLimitedAcrossCalls) {
    auto guard = test_env::Guard{"YLOG_LEVEL"};
    auto logger = make_logger("env-limit");
    settle_report_window();

    auto first = std::string{};
    {
        guard.set("env-limit=Bogus");
        auto capture = StderrCapture{};
        ylog::load_env_levels();
        first = capture.text();
    }
    EXPECT_FALSE(first.empty()) << "窗口外的第一次上报必须可见";

    guard.set("env-limit=AlsoBogus");
    auto capture = StderrCapture{};
    ylog::load_env_levels();
    EXPECT_TRUE(capture.text().empty()) << "窗口内的第二次上报应当被压住";

    // 被压住的是上报，不是配置：两次调用都没有改动级别。
    EXPECT_EQ(logger->level(), ylog::Level::Info);

    ylog::Registry::instance().drop_all();
}

// 反复调用是幂等的：同一份配置加载多次，结果不变、不上抛。
TEST(ConfigTest, RepeatedCallsAreIdempotent) {
    auto guard = test_env::Guard{"YLOG_LEVEL"};
    auto logger = make_logger("env-repeat");

    guard.set("env-repeat=Error");
    for (int round = 0; round < 3; ++round) {
        ylog::load_env_levels();
        EXPECT_EQ(logger->level(), ylog::Level::Error) << "第 " << round + 1 << " 次调用";
    }

    ylog::Registry::instance().drop_all();
}

// 空值与空白值是无配置，不是非法值：不改变级别，也不上报。
TEST(ConfigTest, EmptyVariableIsNotAnError) {
    auto guard = test_env::Guard{"YLOG_LEVEL"};
    auto logger = make_logger("env-empty");
    auto capture = StderrCapture{};

    guard.set("  , ,  ");
    ylog::load_env_levels();

    EXPECT_EQ(logger->level(), ylog::Level::Info);
    EXPECT_TRUE(capture.text().empty());

    ylog::Registry::instance().drop_all();
}

// 保留名 default 也是名字：槽位尚未创建时由本函数懒创建，再改级别。
TEST(ConfigTest, AppliesToReservedDefaultSlot) {
    auto guard = test_env::Guard{"YLOG_LEVEL"};
    auto& registry = ylog::Registry::instance();
    auto previous = registry.default_logger().level();

    guard.set("default=Debug");
    ylog::load_env_levels();

    EXPECT_EQ(registry.default_logger().level(), ylog::Level::Debug);

    registry.default_logger().set_level(previous);
}
// 纯解析：不读环境、不碰 Registry。这条接缝的存在就是卡 #3 的收获——解析逻辑
// 不再只能通过全局副作用观测。
TEST(ConfigParseTest, SplitsNamesAndLevelsInOrder) {
    const auto parsed = ylog::parse_level_overrides(" a = Debug , b=Warning ,, ");

    ASSERT_EQ(parsed.entries.size(), 2U);
    EXPECT_EQ(parsed.entries[0].name, "a");
    EXPECT_EQ(parsed.entries[0].level, ylog::Level::Debug);
    EXPECT_EQ(parsed.entries[1].name, "b");
    EXPECT_EQ(parsed.entries[1].level, ylog::Level::Warning);
    EXPECT_TRUE(parsed.rejected.empty());
}

TEST(ConfigParseTest, RejectsMalformedEntriesButKeepsTheRest) {
    const auto parsed = ylog::parse_level_overrides("good=Info,noequal,=Trace,bad=Verbose");

    ASSERT_EQ(parsed.entries.size(), 1U);
    EXPECT_EQ(parsed.entries.front().name, "good");
    ASSERT_EQ(parsed.rejected.size(), 3U);
    EXPECT_EQ(parsed.rejected[0], "noequal");
    EXPECT_EQ(parsed.rejected[1], "=Trace");
    EXPECT_EQ(parsed.rejected[2], "bad=Verbose");
}

// 同名项不在这里折叠：应用顺序决定结果，后者覆盖前者。
TEST(ConfigParseTest, KeepsDuplicateNamesSoApplyOrderDecides) {
    const auto parsed = ylog::parse_level_overrides("dup=Info,dup=Error");

    ASSERT_EQ(parsed.entries.size(), 2U);
    EXPECT_EQ(parsed.entries[0].level, ylog::Level::Info);
    EXPECT_EQ(parsed.entries[1].level, ylog::Level::Error);
}
