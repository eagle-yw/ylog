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
        logger.set_sink_formatter(0, std::unique_ptr<ylog::Formatter>{});
        logger.flush_on(ylog::Level::Error);
        logger.flush_level();
        logger.set_pattern("%v");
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
    auto source = ylog::SourceLocation{"file.cpp", 7, "function"};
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
