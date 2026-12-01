#include "gtest/gtest.h"

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#include <cstdlib>
#include <ctime>
#endif

import std;
import ylog;
import test_support;

TEST(DailyFileSinkTest, WritesDatedFileAtConstruction) {
    static_assert(ylog::Sink<ylog::DailyFileSink>);

    auto directory = temp_test_path("daily-basic");
    std::filesystem::create_directories(directory);
    auto now = std::make_shared<std::chrono::system_clock::time_point>(
        local_time_point(2026, 11, 18, 10, 0, 0));

    auto config = ylog::DailyFileConfig{};
    config.filename = (directory / "app.log").string();
    config.clock = [now] { return *now; };

    auto sink = ylog::DailyFileSink(config);
    sink.write("hello\n");
    sink.flush();

    EXPECT_EQ(read_all(directory / "app_2026-11-18.log"), "hello\n");
    std::filesystem::remove_all(directory);
}

TEST(DailyFileSinkTest, RotatesAtLocalMidnight) {
    auto directory = temp_test_path("daily-boundary");
    std::filesystem::create_directories(directory);
    auto now = std::make_shared<std::chrono::system_clock::time_point>(
        local_time_point(2026, 11, 18, 23, 59, 59));

    auto config = ylog::DailyFileConfig{};
    config.filename = (directory / "app.log").string();
    config.clock = [now] { return *now; };

    auto sink = ylog::DailyFileSink(config);
    sink.write("before\n");
    sink.flush();

    *now = local_time_point(2026, 11, 19, 0, 0, 0);
    sink.write("after\n");
    sink.flush();

    EXPECT_EQ(read_all(directory / "app_2026-11-18.log"), "before\n");
    EXPECT_EQ(read_all(directory / "app_2026-11-19.log"), "after\n");
    std::filesystem::remove_all(directory);
}

TEST(DailyFileSinkTest, AppendsByDefaultAndCanTruncate) {
    auto directory = temp_test_path("daily-modes");
    std::filesystem::create_directories(directory);
    auto dated = directory / "app_2026-11-18.log";
    {
        auto seed = std::ofstream(dated, std::ios::binary);
        seed << "old\n";
    }
    auto now = std::make_shared<std::chrono::system_clock::time_point>(
        local_time_point(2026, 11, 18, 10, 0, 0));

    auto append_config = ylog::DailyFileConfig{};
    append_config.filename = (directory / "app.log").string();
    append_config.clock = [now] { return *now; };
    auto append_sink = ylog::DailyFileSink(append_config);
    append_sink.write("new\n");
    append_sink.flush();
    EXPECT_EQ(read_all(dated), "old\nnew\n");

    auto truncate_config = ylog::DailyFileConfig{};
    truncate_config.filename = (directory / "app.log").string();
    truncate_config.clock = [now] { return *now; };
    truncate_config.truncate_on_open = true;
    auto truncate_sink = ylog::DailyFileSink(truncate_config);
    truncate_sink.write("fresh\n");
    truncate_sink.flush();
    EXPECT_EQ(read_all(dated), "fresh\n");

    std::filesystem::remove_all(directory);
}

TEST(DailyFileSinkTest, CreatesParentDirectories) {
    auto directory = temp_test_path("daily-dirs");
    auto now = std::make_shared<std::chrono::system_clock::time_point>(
        local_time_point(2026, 11, 18, 10, 0, 0));

    auto config = ylog::DailyFileConfig{};
    config.filename = (directory / "nested" / "logs" / "app.log").string();
    config.clock = [now] { return *now; };
    auto sink = ylog::DailyFileSink(config);
    sink.write("ok\n");
    sink.flush();

    EXPECT_EQ(read_all(directory / "nested" / "logs" / "app_2026-11-18.log"), "ok\n");
    std::filesystem::remove_all(directory);
}

TEST(DailyFileSinkTest, ValidatesConfiguration) {
    auto config = ylog::DailyFileConfig{};
    config.max_files = 200001;
    EXPECT_THROW({ auto sink = ylog::DailyFileSink(config); }, std::invalid_argument);

    auto no_clock = ylog::DailyFileConfig{};
    no_clock.clock = {};
    EXPECT_THROW({ auto sink = ylog::DailyFileSink(no_clock); }, std::invalid_argument);
}

TEST(DailyFileSinkTest, ReopenFailureKeepsStateAndRetries) {
    auto directory = temp_test_path("daily-reopen-failure");
    std::filesystem::create_directories(directory);
    auto now = std::make_shared<std::chrono::system_clock::time_point>(
        local_time_point(2026, 11, 18, 10, 0, 0));

    auto reports = 0;
    auto config = ylog::DailyFileConfig{};
    config.filename = (directory / "app.log").string();
    config.max_files = 1;
    config.clock = [now] { return *now; };
    config.err_handler = [&reports](std::string_view) { ++reports; };

    auto sink = ylog::DailyFileSink(config);
    sink.write("day1\n");
    sink.flush();

    // 次日目标路径被非空目录占住：reopen 失败，状态不得提交。
    *now = local_time_point(2026, 11, 19, 10, 0, 0);
    auto blocked = directory / "app_2026-11-19.log";
    std::filesystem::create_directories(blocked);
    {
        auto blocker = std::ofstream(blocked / "blocker", std::ios::binary);
        blocker << "x";
    }

    sink.write("lost\n");
    EXPECT_GE(reports, 1) << "reopen 失败应经 err_handler 上报";
    EXPECT_EQ(read_all(directory / "app_2026-11-18.log"), "day1\n");

    // 移除障碍后，同一时间点会再次尝试轮转并成功：证明上次失败没有提交状态。
    std::filesystem::remove_all(blocked);
    sink.write("day2\n");
    sink.flush();
    EXPECT_EQ(read_all(blocked), "day2\n");

    std::filesystem::remove_all(directory);
}

TEST(DailyFileSinkTest, ReportsOpenFailureAtConfiguration) {
    auto directory = temp_test_path("daily-open-failure");
    // 用同名目录占住当天的文件路径，打开必然失败。
    std::filesystem::create_directories(directory / "app_2026-11-18.log");
    auto now = std::make_shared<std::chrono::system_clock::time_point>(
        local_time_point(2026, 11, 18, 10, 0, 0));

    auto config = ylog::DailyFileConfig{};
    config.filename = (directory / "app.log").string();
    config.clock = [now] { return *now; };
    try {
        auto sink = ylog::DailyFileSink(config);
        FAIL() << "opening a directory should be rejected at configuration";
    } catch (const std::invalid_argument& error) {
        // 配置期失败与校验失败共用一个类型前缀；文案是公开契约的一部分。
        auto expected = std::format("DailyFileSink: failed to open '{}': ",
                                    (directory / "app_2026-11-18.log").string());
        EXPECT_NE(std::string_view(error.what()).find(expected), std::string_view::npos)
            << error.what();
    }

    std::filesystem::remove_all(directory);
}

TEST(DailyFileSinkTest, ReportsHotPathFailureToHandler) {
    if (!std::filesystem::exists("/dev/full")) {
        GTEST_SKIP() << "/dev/full is unavailable";
    }

    auto directory = temp_test_path("daily-error");
    std::filesystem::create_directories(directory);
    auto dated = directory / "app_2026-11-18.log";
    auto error = std::error_code{};
    std::filesystem::create_symlink("/dev/full", dated, error);
    if (error) {
        GTEST_SKIP() << "symlinks are unavailable";
    }
    auto now = std::make_shared<std::chrono::system_clock::time_point>(
        local_time_point(2026, 11, 18, 10, 0, 0));

    std::string reported;
    auto config = ylog::DailyFileConfig{};
    config.filename = (directory / "app.log").string();
    config.clock = [now] { return *now; };
    config.err_handler = [&reported](std::string_view message) { reported = std::string(message); };

    auto sink = ylog::DailyFileSink(config);
    EXPECT_NO_THROW({
        sink.write("hello\n");
        sink.flush();
    });
    EXPECT_FALSE(reported.empty());
    std::filesystem::remove_all(directory);
}

TEST(DailyFileSinkTest, ReopenFailureKeepsStateAndRetriesNextWrite) {
    auto directory = temp_test_path("daily-reopen-failure");
    std::filesystem::create_directories(directory);
    auto now = std::make_shared<std::chrono::system_clock::time_point>(
        local_time_point(2026, 11, 18, 10, 0, 0));

    std::vector<std::string> reported;
    auto config = ylog::DailyFileConfig{};
    config.filename = (directory / "app.log").string();
    config.clock = [now] { return *now; };
    config.err_handler = [&reported](std::string_view message) { reported.emplace_back(message); };

    auto sink = ylog::DailyFileSink(config);
    sink.write("day1\n");
    sink.flush();

    // 用同名目录占住第二天的路径，让轮转时的重开失败。
    auto blocked = directory / "app_2026-11-19.log";
    std::filesystem::create_directories(blocked);
    *now = local_time_point(2026, 11, 19, 10, 0, 0);
    sink.write("day2\n");
    auto rotation_failed = std::any_of(reported.begin(), reported.end(), [](const std::string& m) {
        return m.find("open after rotate") != std::string::npos;
    });
    EXPECT_TRUE(rotation_failed) << (reported.empty() ? "(无上报)" : reported.front());

    // 障碍消失后同一天的下一次写入必须重试成功，而不是等到再下一个午夜。
    std::filesystem::remove_all(blocked);
    sink.write("day2-retry\n");
    sink.flush();

    EXPECT_EQ(read_all(directory / "app_2026-11-18.log"), "day1\n");
    EXPECT_EQ(read_all(blocked), "day2-retry\n");
    std::filesystem::remove_all(directory);
}

TEST(DailyFileSinkTest, RetainsOnlyRecentCurrentRunFiles) {
    auto directory = temp_test_path("daily-retention");
    std::filesystem::create_directories(directory);
    {
        auto historical = std::ofstream(directory / "app_2020-01-01.log", std::ios::binary);
        historical << "old-run\n";
    }
    auto now = std::make_shared<std::chrono::system_clock::time_point>(
        local_time_point(2026, 11, 18, 10, 0, 0));

    auto config = ylog::DailyFileConfig{};
    config.filename = (directory / "app.log").string();
    config.max_files = 2;
    config.clock = [now] { return *now; };

    auto sink = ylog::DailyFileSink(config);
    sink.write("day1\n");
    *now = local_time_point(2026, 11, 19, 10, 0, 0);
    sink.write("day2\n");
    *now = local_time_point(2026, 11, 20, 10, 0, 0);
    sink.write("day3\n");
    sink.flush();

    EXPECT_FALSE(std::filesystem::exists(directory / "app_2026-11-18.log"));
    EXPECT_TRUE(std::filesystem::exists(directory / "app_2026-11-19.log"));
    EXPECT_TRUE(std::filesystem::exists(directory / "app_2026-11-20.log"));
    EXPECT_EQ(read_all(directory / "app_2020-01-01.log"), "old-run\n");
    std::filesystem::remove_all(directory);
}

TEST(DailyFileSinkTest, NoRetentionWhenMaxFilesIsZero) {
    auto directory = temp_test_path("daily-zero-retention");
    std::filesystem::create_directories(directory);
    auto now = std::make_shared<std::chrono::system_clock::time_point>(
        local_time_point(2026, 11, 18, 10, 0, 0));

    auto config = ylog::DailyFileConfig{};
    config.filename = (directory / "app.log").string();
    config.max_files = 0;
    config.clock = [now] { return *now; };

    auto sink = ylog::DailyFileSink(config);
    sink.write("day1\n");
    *now = local_time_point(2026, 11, 19, 10, 0, 0);
    sink.write("day2\n");
    *now = local_time_point(2026, 11, 20, 10, 0, 0);
    sink.write("day3\n");
    sink.flush();

    EXPECT_TRUE(std::filesystem::exists(directory / "app_2026-11-18.log"));
    EXPECT_TRUE(std::filesystem::exists(directory / "app_2026-11-19.log"));
    EXPECT_TRUE(std::filesystem::exists(directory / "app_2026-11-20.log"));
    std::filesystem::remove_all(directory);
}

TEST(DailyFileSinkTest, ReportsRetentionFailureToHandler) {
    auto directory = temp_test_path("daily-retention-failure");
    std::filesystem::create_directories(directory);
    auto now = std::make_shared<std::chrono::system_clock::time_point>(
        local_time_point(2026, 11, 18, 10, 0, 0));
    std::string reported;

    auto config = ylog::DailyFileConfig{};
    config.filename = (directory / "app.log").string();
    config.max_files = 1;
    config.clock = [now] { return *now; };
    config.err_handler = [&reported](std::string_view message) { reported = std::string(message); };

    auto sink = ylog::DailyFileSink(config);
    sink.write("day1\n");
    sink.flush();

    auto old_file = directory / "app_2026-11-18.log";
    std::filesystem::remove(old_file);
    std::filesystem::create_directories(old_file);
    {
        auto blocker = std::ofstream(old_file / "busy", std::ios::binary);
        blocker << "keep";
    }

    *now = local_time_point(2026, 11, 19, 10, 0, 0);
    sink.write("day2\n");
    sink.flush();

    EXPECT_NE(reported.find("remove old daily file"), std::string::npos);
    EXPECT_TRUE(std::filesystem::exists(old_file / "busy"));
    std::filesystem::remove_all(directory);
}

#if !defined(_WIN32)

namespace {

// 把进程时区钉成固定偏移：POSIX TZ 串（"STD-8" 即 UTC+8）不依赖 tzdata，
// 因此「本地日期」与「UTC 日期」在任何机器上都真的可能不同。
class scoped_time_zone {
public:
    explicit scoped_time_zone(const char* zone) {
        if (auto* previous = std::getenv("TZ")) {
            previous_ = previous;
        }
        ::setenv("TZ", zone, 1);
        ::tzset();
    }

    scoped_time_zone(const scoped_time_zone&) = delete;
    auto operator=(const scoped_time_zone&) -> scoped_time_zone& = delete;

    ~scoped_time_zone() {
        if (previous_) {
            ::setenv("TZ", previous_->c_str(), 1);
        } else {
            ::unsetenv("TZ");
        }
        ::tzset();
    }

private:
    std::optional<std::string> previous_;
};

// 固定时刻的用户时钟：让 formatter 与 sink 看到同一个 timestamp。
class fixed_clock_source final : public ylog::UserClockSource {
public:
    std::uint64_t nanoseconds{0};
    auto now() -> std::uint64_t override { return nanoseconds; }
};

}  // namespace

// 按日 sink 的日界口径：文件按本地零点切日，与 Formatter 的取时口径无关。
TEST(DailyFileSinkTest, KeepsLocalDateBoundaryWhenFormatterRendersUtc) {
    auto zone = scoped_time_zone{"STD-8"};

    auto directory = temp_test_path("daily-utc-mode");
    std::filesystem::create_directories(directory);
    // 本地 2026-11-19 01:00 = UTC 2026-11-18 17:00：日期不同，口径混用一定会露出来。
    auto now = std::make_shared<std::chrono::system_clock::time_point>(
        local_time_point(2026, 11, 19, 1, 0, 0));
    auto clock = fixed_clock_source{};
    clock.nanoseconds = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now->time_since_epoch()).count());

    auto config = ylog::DailyFileConfig{};
    config.filename = (directory / "app.log").string();
    config.clock = [now] { return *now; };

    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "daily-utc",
        .level = ylog::Level::Info,
        .clock = ylog::ClockSpec(ylog::ClockSourceType::User, &clock),
        .sinks = ylog::make_sinks(ylog::AnySink{ylog::DailyFileSink(config), "%Y-%m-%d"}),
    });
    logger.set_time_mode(ylog::TimeMode::Utc);
    logger.info({}, "line");
    logger.flush();

    // 文件名取本地日期，行内容取 UTC 日期：两个口径各自成立，不互相污染。
    EXPECT_EQ(read_all(directory / "app_2026-11-19.log"), "2026-11-18\n");
    std::filesystem::remove_all(directory);
}

#endif  // !defined(_WIN32)
