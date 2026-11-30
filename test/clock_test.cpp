// 时钟模块的公开接口测试：只通过 Logger / AsyncLogger 的 clock
// （ClockSpec）配置观察三种时钟的行为，不触碰 ylog::detail 的内部接缝。

#include <gtest/gtest.h>

import std;
import ylog;

namespace {

// 可递增的用户时钟源：既伪造时间，也验证每条消息在产生点各自取时。
class test_clock_source final : public ylog::UserClockSource {
public:
    std::uint64_t nanoseconds{0};
    std::uint64_t step{0};

    auto now() -> std::uint64_t override {
        auto value = nanoseconds;
        nanoseconds += step;
        return value;
    }
};

// 用指定 pattern 观察消息：%E 看时间戳，%v 看纯文本路径是否取时。
auto capturing_sink(std::vector<std::string>& lines, std::string_view pattern = "%E")
    -> std::vector<ylog::AnySink> {
    return ylog::make_sinks(
        ylog::AnySink{ylog::CallbackSink{ylog::CallbackConfig{
                          .fn = [&lines](std::string_view line) { lines.emplace_back(line); }}},
                      pattern});
}

auto epoch_seconds(std::string_view line) -> std::int64_t {
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
        line.remove_suffix(1);
    }
    auto value = std::int64_t{};
    auto result = std::from_chars(line.data(), line.data() + line.size(), value);
    return result.ec == std::errc{} ? value : std::numeric_limits<std::int64_t>::min();
}

auto distance(std::chrono::system_clock::time_point left,
              std::chrono::system_clock::time_point right) -> std::chrono::system_clock::duration {
    return left > right ? left - right : right - left;
}

auto system_epoch_seconds() -> std::int64_t {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

}  // namespace

TEST(ClockTest, MessageExposesTimestampThroughPublicInterface) {
    // 消费方 TU 直接调用 timestamp()：实现必须在库内可链接，不能依赖导出内联体
    // 对非导出 resolve() 的引用。
    auto expected = std::chrono::system_clock::now();
    auto message = ylog::Message(ylog::Level::Info, "clock", {}, "msg", expected);

    EXPECT_LT(distance(message.timestamp(), expected), std::chrono::seconds{1});
}

TEST(ClockTest, DefaultClockMatchesSystemTime) {
    // 默认是 TSC 时钟：前端只捕获原始计数，格式化时换算成墙钟。
    auto lines = std::vector<std::string>{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "clock-tsc",
        .sinks = capturing_sink(lines),
    });

    logger.info({}, "hello");
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NEAR(static_cast<double>(epoch_seconds(lines.front())),
                static_cast<double>(system_epoch_seconds()), 2);
}

TEST(ClockTest, SystemClockMatchesSystemTime) {
    auto lines = std::vector<std::string>{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "clock-system",
        .clock = ylog::ClockSpec{ylog::ClockSourceType::System},
        .sinks = capturing_sink(lines),
    });

    logger.info({}, "hello");
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NEAR(static_cast<double>(epoch_seconds(lines.front())),
                static_cast<double>(system_epoch_seconds()), 2);
}

TEST(ClockTest, UserClockUsesProvidedNanoseconds) {
    auto source = test_clock_source{};
    source.nanoseconds = 1'700'000'000ull * 1'000'000'000ull;
    auto lines = std::vector<std::string>{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "clock-user",
        .clock = ylog::ClockSpec{ylog::ClockSourceType::User, &source},
        .sinks = capturing_sink(lines),
    });

    logger.info({}, "hello");
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(epoch_seconds(lines.front()), 1'700'000'000);
}

TEST(ClockTest, UserClockIsReadPerMessage) {
    // 每条消息在构造点各自取时，而不是整批共用一个时间戳。
    auto source = test_clock_source{};
    source.nanoseconds = 1'700'000'000ull * 1'000'000'000ull;
    source.step = 1'000'000'000ull;
    auto lines = std::vector<std::string>{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "clock-user-tick",
        .clock = ylog::ClockSpec{ylog::ClockSourceType::User, &source},
        .sinks = capturing_sink(lines),
    });

    logger.info({}, "first");
    logger.info({}, "second");
    logger.info({}, "third");
    ASSERT_EQ(lines.size(), 3u);
    EXPECT_EQ(epoch_seconds(lines[0]), 1'700'000'000);
    EXPECT_EQ(epoch_seconds(lines[1]), 1'700'000'001);
    EXPECT_EQ(epoch_seconds(lines[2]), 1'700'000'002);
}

TEST(ClockTest, SyncLoggerSkipsClockWhenPatternNeedsNoTime) {
    // "%v" 不读时间戳：同步路径不应调用时钟源（step=1 时任何一次取时都会推进计数）。
    auto source = test_clock_source{};
    source.step = 1;
    auto lines = std::vector<std::string>{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "clock-skip",
        .clock = ylog::ClockSpec{ylog::ClockSourceType::User, &source},
        .sinks = capturing_sink(lines, "%v"),
    });

    logger.info({}, "first");
    logger.info({}, "second");
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(source.nanoseconds, 0u);
}

TEST(ClockTest, AggregatesTimestampNeedAcrossSinks) {
    // 聚合看「任一 sink 需要」：单个 sink 换成时间 pattern 后恢复取时，
    // 全部换回 "%v" 后再次跳过。
    auto source = test_clock_source{};
    source.step = 1;
    auto lines = std::vector<std::string>{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "clock-aggregate",
        .clock = ylog::ClockSpec{ylog::ClockSourceType::User, &source},
        .sinks = ylog::make_sinks(
            ylog::AnySink{ylog::CallbackSink{ylog::CallbackConfig{
                              .fn = [&lines](std::string_view line) { lines.emplace_back(line); }}},
                          "%v"},
            ylog::AnySink{ylog::CallbackSink{ylog::CallbackConfig{
                              .fn = [&lines](std::string_view line) { lines.emplace_back(line); }}},
                          "%v"}),
    });

    logger.info({}, "plain");
    EXPECT_EQ(source.nanoseconds, 0u);

    logger.set_sink_pattern(1, "%E");
    logger.info({}, "with-time");
    EXPECT_EQ(source.nanoseconds, 1u);

    logger.set_pattern("%v");
    logger.info({}, "plain-again");
    EXPECT_EQ(source.nanoseconds, 1u);
}

TEST(ClockTest, UserClockRequiresSource) {
    // 不变式在 ClockSpec 构造时校验：配置面拿到的是自洽的时钟选择。
    EXPECT_THROW(ylog::ClockSpec(ylog::ClockSourceType::User), std::invalid_argument);
}

TEST(ClockTest, AsyncLoggerUsesConfiguredUserClock) {
    auto source = test_clock_source{};
    source.nanoseconds = 1'700'000'000ull * 1'000'000'000ull;
    auto lines = std::vector<std::string>{};
    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "clock-user-async",
        .clock = ylog::ClockSpec{ylog::ClockSourceType::User, &source},
        .sinks = capturing_sink(lines),
    });

    logger.info({}, "hello");
    logger.flush();
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(epoch_seconds(lines.front()), 1'700'000'000);
}

TEST(ClockTest, AsyncLoggerCapturesTimestampPerMessage) {
    // 异步路径在生产者线程取时：同批消息也不能共用一个时间戳。
    auto source = test_clock_source{};
    source.nanoseconds = 1'700'000'000ull * 1'000'000'000ull;
    source.step = 1'000'000'000ull;
    auto lines = std::vector<std::string>{};
    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "clock-user-async-tick",
        .clock = ylog::ClockSpec{ylog::ClockSourceType::User, &source},
        .sinks = capturing_sink(lines),
    });

    logger.info({}, "first");
    logger.info({}, "second");
    logger.flush();
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(epoch_seconds(lines[0]), 1'700'000'000);
    EXPECT_EQ(epoch_seconds(lines[1]), 1'700'000'001);
}
