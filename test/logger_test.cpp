#include "gtest/gtest.h"

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

import std;
import ylog;
import test_support;

TEST(LoggerTest, SharedBaseIsNameableThroughPublicImport) {
    // 接口的唯一声明点在公开基类上：只 import ylog 就能命名它。
    static_assert(std::is_base_of_v<ylog::BasicLogger<ylog::Logger>, ylog::Logger>);
    static_assert(std::is_base_of_v<ylog::BasicLogger<ylog::AsyncLogger>, ylog::AsyncLogger>);

    // 18 个共享成员经公开继承可见，调用方不必打开实现分区。
    static_assert(requires(ylog::Logger& logger) {
        logger.name();
        logger.level();
        logger.set_level(ylog::Level::Info);
        logger.should_log(ylog::Level::Info);
        logger.sink_count();
        logger.sink_pattern(0);
        logger.set_sink_pattern(0, "%v");
        logger.sink_time_mode(0);
        logger.set_sink_time_mode(0, ylog::TimeMode::Utc);
        logger.set_sink_level(0, ylog::Level::Info);
        logger.sink_level(0);
        logger.set_sink_formatter(0, std::unique_ptr<ylog::Formatter>{});
        logger.flush_on(ylog::Level::Error);
        logger.flush_level();
        logger.set_pattern("%v");
        logger.set_time_mode(ylog::TimeMode::Utc);
        logger.set_formatter(std::unique_ptr<ylog::Formatter>{});
    });
}

namespace {

// 依赖上下文的探测：非模板的 requires-expression 在成员不存在时是硬错误。
template <typename T>
concept HasOwnerRebase =
    requires(const T& message, std::string_view text, ylog::SourceLocation location) {
        message.with_text(text);
        message.with_location(location);
    };

}  // namespace

TEST(MessageTest, OwnerRebaseIsNotPartOfPublicSurface) {
    // with_text / with_location 只服务拥有型消息，已由 MessageFields 构造取代。
    static_assert(!HasOwnerRebase<ylog::Message>);
}

TEST(MessageTest, FieldsSnapshotRebuildsViewWithSameMetadata) {
    auto source = ylog::SourceLocation::borrowed("file.cpp", 7, "function");
    auto original = ylog::Message(ylog::Level::Warning, "logger", source, "text",
                                  std::chrono::system_clock::now());

    auto fields = original.fields();
    auto rebuilt = ylog::Message(fields, "other");

    EXPECT_EQ(rebuilt.level(), ylog::Level::Warning);
    EXPECT_EQ(rebuilt.logger_name(), "logger");
    EXPECT_EQ(rebuilt.location().file(), "file.cpp");
    EXPECT_EQ(rebuilt.location().line(), 7u);
    EXPECT_EQ(rebuilt.formatted(), "other");
    EXPECT_EQ(rebuilt.thread_id(), original.thread_id());
    EXPECT_EQ(rebuilt.timestamp(), original.timestamp());
}

TEST(LoggerTest, LevelNamesFromTable) {
    static_assert(ylog::level_name(ylog::Level::Trace) == "Trace");
    static_assert(ylog::level_name(ylog::Level::Debug) == "Debug");
    static_assert(ylog::level_name(ylog::Level::Info) == "Info");
    static_assert(ylog::level_name(ylog::Level::Warning) == "Warning");
    static_assert(ylog::level_name(ylog::Level::Error) == "Error");
    static_assert(ylog::level_name(ylog::Level::Critical) == "Critical");
    static_assert(ylog::level_name(ylog::Level::Off) == "Off");

    EXPECT_EQ(ylog::level_from_string("Info"), ylog::Level::Info);
    EXPECT_EQ(ylog::level_from_string("unknown"), ylog::Level::Info);
}

TEST(LoggerTest, FieldFormatReturnsStringView) {
    static_assert(std::same_as<decltype(ylog::field_format<Point>()), std::string_view>);
    EXPECT_EQ(ylog::field_format<Point>(), "x={} y={}");
}

TEST(LoggerTest, ReflectedFromReflection) {
    auto point = Point{10, 20.5};
    // 反射自动展开字段并用编译期格式串格式化
    EXPECT_EQ(std::format("{}", ylog::reflected(point)), "x=10 y=20.5");

    // to_tuple 可单独使用
    auto fields = ylog::to_tuple(point);
    EXPECT_EQ(std::get<0>(fields), 10);
    EXPECT_EQ(std::get<1>(fields), 20.5);
}

TEST(LoggerTest, ReflectedInLogger) {
    auto oss = std::ostringstream();
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "struct-test",
        .sinks =
            ylog::make_sinks(ylog::AnySink{ylog::OstreamSink{ylog::OstreamConfig{.stream = &oss}}}),
    });
    logger.set_level(ylog::Level::Info);
    auto point = Point{3, 4.0};
    logger.info({}, "{}", ylog::reflected(point));

    EXPECT_TRUE(oss.str().contains("x=3 y=4"));
}

TEST(LoggerTest, SourceLocationNoMacro) {
    // {} 默认构造在调用点捕获位置（无需宏）
    auto oss = std::ostringstream();
    auto* original = std::cout.rdbuf();
    std::cout.rdbuf(oss.rdbuf());

    ylog::set_level(ylog::Level::Debug);
    int current_line = __LINE__ + 1;
    ylog::debug({}, "location test");

    std::cout.rdbuf(original);
    auto output = oss.str();
    // 验证位置包含本 TU 的文件名和行号（套件拆分后文件不再叫 unit_test.cpp）
    EXPECT_TRUE(output.contains("logger_test.cpp"));
    EXPECT_TRUE(output.contains(std::to_string(current_line)));
}

TEST(LoggerTest, DefaultLogger) {
    auto oss = std::ostringstream();
    auto* original_buffer = std::cout.rdbuf();
    std::cout.rdbuf(oss.rdbuf());

    ylog::set_level(ylog::Level::Debug);
    ylog::debug({}, "default logger level is {}", "debug");

    auto log_output = oss.str();
    EXPECT_TRUE(log_output.ends_with("default logger level is debug\n"));

    std::cout.rdbuf(original_buffer);
}

TEST(LoggerTest, ConfiguredSinkReceivesLines) {
    struct TestSink {
        std::string* output;
        auto write(std::string_view msg) -> void { *output += msg; }
    };

    auto output = std::string{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "test",
        .level = ylog::Level::Debug,
        .sinks = ylog::make_sinks(ylog::AnySink{TestSink{&output}}),
    });
    logger.debug({}, "configured sink test {}", 42);

    EXPECT_TRUE(output.ends_with("configured sink test 42\n"));
}

TEST(LoggerTest, ZeroSinksDiscardsMessages) {
    // 零 sink 是合法状态：没有目的地，flush 也不因此失败。
    auto logger = ylog::Logger(ylog::LoggerConfig{.name = "no-sinks"});
    EXPECT_EQ(logger.sink_count(), 0u);

    EXPECT_NO_THROW(logger.info({}, "dropped"));
    EXPECT_NO_THROW(logger.flush());
}

TEST(LoggerTest, ShouldLogFollowsLevel) {
    auto logger = ylog::Logger(ylog::LoggerConfig{.name = "should-log"});

    EXPECT_EQ(logger.level(), ylog::Level::Info);
    EXPECT_FALSE(logger.should_log(ylog::Level::Debug));
    EXPECT_TRUE(logger.should_log(ylog::Level::Info));
    EXPECT_TRUE(logger.should_log(ylog::Level::Critical));

    logger.set_level(ylog::Level::Debug);
    EXPECT_FALSE(logger.should_log(ylog::Level::Trace));
    EXPECT_TRUE(logger.should_log(ylog::Level::Debug));

    logger.set_level(ylog::Level::Off);
    EXPECT_FALSE(logger.should_log(ylog::Level::Critical));
}

TEST(LoggerTest, SinksAreFixedAtConstruction) {
    auto first = std::string{};
    auto second = std::string{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "sinks",
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&first}, "%v"},
                                  ylog::AnySink{CaptureSink{&second}, "%v"}),
    });
    logger.set_level(ylog::Level::Info);

    EXPECT_EQ(logger.sink_count(), 2u);

    // 元素可配置：单个 sink 的 pattern 只影响自己。
    logger.set_sink_pattern(0, "%l: %v");
    logger.set_sink_pattern(1, "[%v]");

    logger.info({}, "hello");
    logger.flush();

    EXPECT_EQ(first, "Info: hello\n");
    EXPECT_EQ(second, "[hello]\n");
}

TEST(LoggerTest, SetFormatterFansOutToEverySink) {
    auto first = std::string{};
    auto second = std::string{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "set-formatter",
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&first}},
                                  ylog::AnySink{CaptureSink{&second}}),
    });
    logger.set_level(ylog::Level::Info);

    logger.set_formatter(std::make_unique<ylog::PatternFormatter>("%l|%v"));
    logger.info({}, "hello");
    EXPECT_EQ(first, "Info|hello\n");
    EXPECT_EQ(second, "Info|hello\n");

    // formatter 归属 sink：扇出的是各自的 clone，改一个不影响另一个。
    logger.set_sink_pattern(0, "%v");
    logger.info({}, "again");
    EXPECT_EQ(first, "Info|hello\nagain\n");
    EXPECT_EQ(second, "Info|hello\nInfo|again\n");
}

TEST(LoggerTest, SetFormatterRejectsEmptyFormatter) {
    auto logger = ylog::Logger(ylog::LoggerConfig{.name = "empty-formatter"});

    EXPECT_THROW(logger.set_formatter(nullptr), std::invalid_argument);
}

TEST(LoggerTest, FlushOnTriggersOnlyForConfiguredLevels) {
    auto flushes = std::atomic<int>{0};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "flush-on",
        .level = ylog::Level::Trace,
        .sinks = ylog::make_sinks(ylog::AnySink{FlushCountingSink{&flushes}}),
    });

    // 默认 Off：日志路径一次都不 flush。
    EXPECT_EQ(logger.flush_level(), ylog::Level::Off);
    logger.info({}, "default is off");
    logger.critical({}, "default is off");
    EXPECT_EQ(flushes.load(), 0);

    logger.flush_on(ylog::Level::Warning);
    EXPECT_EQ(logger.flush_level(), ylog::Level::Warning);

    logger.info({}, "below the threshold");
    EXPECT_EQ(flushes.load(), 0);

    logger.warning({}, "at the threshold");
    EXPECT_EQ(flushes.load(), 1);

    logger.error({}, "above the threshold");
    EXPECT_EQ(flushes.load(), 2);
}

TEST(LoggerTest, SetPatternRejectsNonPatternFormatter) {
    struct PlainFormatter final : ylog::Formatter {
        auto format(const ylog::Message&, std::string& dest) -> ylog::ColorRange override {
            dest.append("plain\n");
            return {};
        }
        auto clone() const -> std::unique_ptr<ylog::Formatter> override {
            return std::make_unique<PlainFormatter>();
        }
        auto pattern() const -> std::string_view override { return ""; }
    };

    auto out = std::string{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "plain-formatter",
        .sinks =
            ylog::make_sinks(ylog::AnySink{CaptureSink{&out}, std::make_unique<PlainFormatter>()}),
    });
    logger.set_level(ylog::Level::Info);

    EXPECT_THROW(logger.set_pattern("%v"), std::invalid_argument);
    logger.info({}, "msg");
    EXPECT_EQ(out, "plain\n");
}

namespace {

// 固定时刻的用户时钟：%H 的断言不依赖真实时间，也不跨秒。
class fixed_clock_source final : public ylog::UserClockSource {
public:
    std::uint64_t nanoseconds{0};
    auto now() -> std::uint64_t override { return nanoseconds; }
};

// 同一时刻的本地 / UTC 小时，期望值直接取自标准库的 localtime / gmtime。
auto hour_text(std::chrono::system_clock::time_point time, bool utc) -> std::string {
    auto seconds = std::chrono::system_clock::to_time_t(time);
    auto value = std::tm{};
    auto* raw = utc ? std::gmtime(&seconds) : std::localtime(&seconds);
    if (raw != nullptr) {
        value = *raw;
    }
    return std::format("{:02d}\n", value.tm_hour);
}

}  // namespace

TEST(LoggerTest, SetTimeModeFansOutToEverySinkAndStaysPerSink) {
    auto time = std::chrono::system_clock::time_point{std::chrono::seconds{1'795'000'230}};
    auto clock = fixed_clock_source{};
    clock.nanoseconds = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count());

    auto first = std::string{};
    auto second = std::string{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "time-mode",
        .clock = ylog::ClockSpec(ylog::ClockSourceType::User, &clock),
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&first}, "%H"},
                                  ylog::AnySink{CaptureSink{&second}, "%H"}),
    });
    logger.set_level(ylog::Level::Info);

    EXPECT_EQ(logger.sink_time_mode(0), ylog::TimeMode::Local);

    // 扇出：一次配置两个 sink 都换口径。
    logger.set_time_mode(ylog::TimeMode::Utc);
    EXPECT_EQ(logger.sink_time_mode(0), ylog::TimeMode::Utc);
    EXPECT_EQ(logger.sink_time_mode(1), ylog::TimeMode::Utc);

    logger.info({}, "utc");
    EXPECT_EQ(first, hour_text(time, true));
    EXPECT_EQ(second, hour_text(time, true));

    // 逐 sink 配置：改一个不影响另一个，且沿用同一个已缓存的时间戳。
    logger.set_sink_time_mode(0, ylog::TimeMode::Local);
    logger.info({}, "local");

    EXPECT_EQ(first, hour_text(time, true) + hour_text(time, false));
    EXPECT_EQ(second, hour_text(time, true) + hour_text(time, true));
    EXPECT_EQ(logger.sink_time_mode(0), ylog::TimeMode::Local);
    EXPECT_EQ(logger.sink_time_mode(1), ylog::TimeMode::Utc);
}

TEST(LoggerTest, SetFormatterKeepsTimeModeAcrossClones) {
    auto out = std::string{};
    auto time = std::chrono::system_clock::time_point{std::chrono::seconds{1'795'000'230}};
    auto clock = fixed_clock_source{};
    clock.nanoseconds = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count());

    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "time-mode-clone",
        .clock = ylog::ClockSpec(ylog::ClockSourceType::User, &clock),
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&out}, "%H"}),
    });
    logger.set_level(ylog::Level::Info);

    auto prototype = std::make_unique<ylog::PatternFormatter>("%H");
    prototype->set_time_mode(ylog::TimeMode::Utc);
    logger.set_formatter(std::move(prototype));

    logger.info({}, "msg");
    EXPECT_EQ(out, hour_text(time, true));
    EXPECT_EQ(logger.sink_time_mode(0), ylog::TimeMode::Utc);
}

TEST(LoggerTest, SetTimeModeRejectsNonPatternFormatter) {
    struct PlainFormatter final : ylog::Formatter {
        auto format(const ylog::Message&, std::string& dest) -> ylog::ColorRange override {
            dest.append("plain\n");
            return {};
        }
        auto clone() const -> std::unique_ptr<ylog::Formatter> override {
            return std::make_unique<PlainFormatter>();
        }
        auto pattern() const -> std::string_view override { return ""; }
    };

    auto out = std::string{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "plain-time-mode",
        .sinks =
            ylog::make_sinks(ylog::AnySink{CaptureSink{&out}, std::make_unique<PlainFormatter>()}),
    });

    EXPECT_THROW(logger.set_time_mode(ylog::TimeMode::Utc), std::invalid_argument);
}

TEST(LoggerTest, FileSink) {
    auto directory = temp_test_path("logger-file-sink");
    std::filesystem::create_directories(directory);
    auto path = directory / "sink.log";

    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "file-test",
        .level = ylog::Level::Debug,
        .sinks = ylog::make_sinks(ylog::AnySink{ylog::FileSink(path.string()), "%v"}),
    });

    logger.debug({}, "debug line");
    logger.info({}, "info line");
    logger.error({}, "error line");
    logger.flush();

    EXPECT_EQ(read_all(path), "debug line\ninfo line\nerror line\n");

    std::filesystem::remove_all(directory);
}

// 同步路径把文本写进线程局部缓冲：超过当前容量时按需增长并重写，不能截断。
TEST(LoggerTest, LongMessageGrowsTheSharedPayloadBufferWithoutTruncation) {
    auto out = std::string{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "long-message",
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&out}, "%v"}),
    });

    auto first = std::string(64, 'a');
    auto second = std::string(4096, 'b');

    logger.info({}, "{}", first);
    logger.info({}, "{}", second);
    // 长消息之后再来一条短消息：常驻窗口的尾部不能漏进下一行。
    logger.info({}, "tail");

    EXPECT_EQ(out, first + "\n" + second + "\ntail\n");
}

namespace {

// 让自定义 flag 在格式化时抛异常，验证同步热路径的异常语义。
struct ThrowingFlag {
    auto format(const ylog::Message&, const std::tm&, std::string&) -> void {
        throw std::runtime_error("formatter boom");
    }
};

}  // namespace

// 用户 formatter 可以抛异常；异常必须照常传给调用方，且不能把线程局部 payload
// 留在半写状态（下一次日志仍要正常）。
TEST(LoggerTest, ThrowingFormatterPropagatesAndLeavesBufferReusable) {
    auto out = std::string{};
    auto formatter = std::make_unique<ylog::PatternFormatter>("%Q");
    formatter->add_flag('Q', ThrowingFlag{});

    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "throwing",
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&out}, std::move(formatter)}),
    });

    EXPECT_THROW(logger.info({}, "boom"), std::runtime_error);

    logger.set_sink_formatter(0, std::make_unique<ylog::PatternFormatter>("%v"));
    logger.info({}, "after");
    EXPECT_EQ(out, "after\n");
}

namespace {

// 正文参数的自定义 formatter：先写出部分内容再抛，覆盖 Logger::log 的参数格式化路径。
struct ExplodingValue {};

}  // namespace

template <>
struct std::formatter<ExplodingValue> {
    template <typename ParseContext>
    constexpr auto parse(ParseContext& context) {
        return context.begin();
    }

    template <typename FormatContext>
    auto format(const ExplodingValue&, FormatContext& context) const ->
        typename FormatContext::iterator {
        (void)std::format_to(context.out(), "partial");
        throw std::runtime_error("argument formatter boom");
    }
};

// 参数 formatter 在写出部分正文后抛异常：异常照常外传，且半写状态不能污染下一条日志。
TEST(LoggerTest, ArgumentFormatterThrowsAfterPartialOutputAndNextLogWorks) {
    auto out = std::string{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "argument-throw",
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&out}, "%v"}),
    });

    EXPECT_THROW(logger.info({}, "{}", ExplodingValue{}), std::runtime_error);

    logger.info({}, "after");
    EXPECT_EQ(out, "after\n");
}

namespace {

// 用户时钟源：数 now() 被读了几次。惰性取时的判据就是「纯文本 pattern 一次都不读」。
struct CountingClockSource final : ylog::UserClockSource {
    explicit CountingClockSource(std::atomic<int>* counter) : calls(counter) {}

    std::atomic<int>* calls;

    auto now() -> std::uint64_t override {
        calls->fetch_add(1, std::memory_order_relaxed);
        return 1'700'000'000'000'000'000ULL;  // 固定的 Unix 纳秒
    }
};

// 正文参数：padding 决定格式化结果的长度，formats 数 formatter 被调用了几次。
struct CountedValue {
    static inline std::atomic<int> formats{0};
    std::size_t padding{0};
};

}  // namespace

template <>
struct std::formatter<CountedValue> {
    template <typename ParseContext>
    constexpr auto parse(ParseContext& context) {
        return context.begin();
    }

    template <typename FormatContext>
    auto format(const CountedValue& value, FormatContext& context) const ->
        typename FormatContext::iterator {
        CountedValue::formats.fetch_add(1, std::memory_order_relaxed);
        auto out = context.out();
        *out++ = 'x';
        for (auto index = std::size_t{0}; index < value.padding; ++index) {
            *out++ = '.';
        }
        return out;
    }
};

// 取时不再由 formatter 声明、也不再由 SinkSet 缓存：只有真正读时间戳的字段才会
// 触发一次时钟读取，而且同一消息的多个字段 / 多个 sink 共用这份结果。
TEST(LoggerTest, TimestampIsReadLazilyOnlyWhenAPatternNeedsIt) {
    auto calls = std::atomic<int>{0};
    auto source = CountingClockSource{&calls};

    auto plain_out = std::string{};
    auto plain = ylog::Logger(ylog::LoggerConfig{
        .name = "lazy-plain",
        .clock = ylog::ClockSpec{ylog::ClockSourceType::User, &source},
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&plain_out}, "%v"}),
    });
    plain.info({}, "a");
    plain.info({}, "b");
    EXPECT_EQ(calls.load(), 0) << "纯文本 pattern 不该读时钟";
    EXPECT_EQ(plain_out, "a\nb\n");

    auto time_out = std::string{};
    auto timed = ylog::Logger(ylog::LoggerConfig{
        .name = "lazy-timed",
        .clock = ylog::ClockSpec{ylog::ClockSourceType::User, &source},
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&time_out}, "%Y %T"},
                                  ylog::AnySink{CaptureSink{&time_out}, "%e"}),
    });
    timed.info({}, "c");
    EXPECT_EQ(calls.load(), 1) << "同一消息的两个时间字段 / 两个 sink 只应读一次时钟";
    // 时区无关的断言：只认年份，不把本机时区写进用例。
    EXPECT_NE(time_out.find("2023"), std::string::npos) << time_out;
}

// 公开契约：短消息的 formatter 只执行一次，超过当前窗口的消息首次出现执行两次
// （按窗口测量 + 扩容后重跑）。窗口是线程局部的常驻容量，所以「首次出现」只在
// 新线程上可复现——这正是契约的原文（之后同一尺寸只调用一次）。
TEST(LoggerTest, FormatterRunsAtMostTwicePerMessage) {
    auto out = std::string{};
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "counted",
        .sinks = ylog::make_sinks(ylog::AnySink{CaptureSink{&out}, "%v"}),
    });

    // 新线程 = 冷窗口（容量从 0 起，先 reserve 到 256）。
    auto worker = std::thread{[&logger] {
        CountedValue::formats.store(0);
        logger.info({}, "{}", CountedValue{.padding = 0});
        EXPECT_EQ(CountedValue::formats.load(), 1) << "短消息只应格式化一次";

        CountedValue::formats.store(0);
        logger.info({}, "{}", CountedValue{.padding = 400});
        EXPECT_EQ(CountedValue::formats.load(), 2) << "超长消息首次出现会格式化两次";

        CountedValue::formats.store(0);
        logger.info({}, "{}", CountedValue{.padding = 400});
        EXPECT_EQ(CountedValue::formats.load(), 1) << "同一尺寸的后续消息只格式化一次";
    }};
    worker.join();

    EXPECT_EQ(out.size(), 2u + 402u + 402u) << "超长消息仍必须完整落盘";
}
