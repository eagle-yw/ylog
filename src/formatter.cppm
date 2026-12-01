module;

// assert 是宏，import std 带不进来；时间字段缓存的缓冲区大小靠它守前置条件。
#include <cassert>

export module ylog:formatter;

import std;
import :level;
import :message;
import :clock;
import :detail.errors;
import :detail.platform;

namespace ylog {

export inline constexpr std::string_view default_pattern = "%Y-%m-%d %H:%M:%S.%e [%l] [%@] %v";

// 一次 format 调用标出的上色区间，左闭右开。[start, end) 为空时表示没有可上色的区间。
// 它随 format() 的返回值交出，颜色与文本因此由同一次调用同时给出，不再需要
// 「先 format、再取上一次的区间」这条调用顺序约束。
export struct ColorRange {
    std::size_t start{0};
    std::size_t end{0};
};

// 日期时间 flag 的取时口径：`Local` 走 localtime，`Utc` 走 gmtime。
// 它只决定 pattern 怎么解释同一个时间戳；按日 sink 的日界仍按本地零点。
export enum class TimeMode {
    Local,
    Utc,
};

// 自定义 pattern flag 的公开契约：可复制、非常量 format、固定三参数。
export template <typename T>
concept PatternFlag =
    std::copy_constructible<T> &&
    requires(T& handler, const Message& message, const std::tm& time, std::string& dest) {
        { handler.format(message, time, dest) } -> std::same_as<void>;
    } &&
    (!requires(const T& handler, const Message& message, const std::tm& time, std::string& dest) {
        handler.format(message, time, dest);
    });

namespace detail {

// 十进制数字的公共提取：反序写进 out（个位在前），返回位数。
inline auto render_digits_backward(char* out, std::uint64_t magnitude) -> std::size_t {
    auto count = std::size_t{0};
    do {
        out[count++] = static_cast<char>('0' + magnitude % 10);
        magnitude /= 10;
    } while (magnitude != 0);
    return count;
}

// 整数直接写成数字字符。std::to_string 每调用一次分配一份字符串，而一条带时间的
// pattern 要为 %m/%d/%H/%S… 各调用一次，分配成本占了字段耗时的大头（基准里
// %m 从 4ns 量级掉到几十 ns 就是这个原因，对比 spdlog 的 append_int）。
template <typename T>
inline auto append_int(std::string& dest, T value) -> void {
    static_assert(std::is_integral_v<T>, "append_int 只接受整数类型");
    auto magnitude = static_cast<std::uint64_t>(value);
    if constexpr (std::is_signed_v<T>) {
        if (value < 0) {
            dest.push_back('-');
            magnitude = 0 - magnitude;  // 取绝对值；对 INT64_MIN 也成立
        }
    }
    char digits[20];
    auto count = render_digits_backward(digits, magnitude);
    for (auto index = count; index > 0; --index) {
        dest.push_back(digits[index - 1]);
    }
}

// 把定宽补零的整数渲染进调用方缓冲，语义与 append_zero_padded 相同。
// 调用方保证 out 至少容纳 21 字节（符号 + int64 的最长十进制 + 补零）。
// 时间字段按秒缓存时用它一次算好，之后每条消息只做一次 append。
inline auto render_zero_padded(char* out, std::int64_t value, int width) -> std::size_t {
    assert(width >= 0 && width <= 20);
    char digits[20];
    auto negative = value < 0;
    auto magnitude =
        negative ? 0 - static_cast<std::uint64_t>(value) : static_cast<std::uint64_t>(value);
    auto count = render_digits_backward(digits, magnitude);

    auto size = std::size_t{0};
    // 与 append_zero_padded 一致：零补在符号之前（{:0>N} 语义）。
    auto total = static_cast<int>(negative) + static_cast<int>(count);
    for (auto written = total; written < width; ++written) {
        out[size++] = '0';
    }
    if (negative) {
        out[size++] = '-';
    }
    for (auto index = count; index > 0; --index) {
        out[size++] = digits[index - 1];
    }
    return size;
}

// 定宽补零，用于 %m/%d/%H 等两位字段与 %e/%f/%F 的小数位。
// 零补在符号之前，与 std::format("{:0>N}") 同语义；调用点的取值本应非负，
// 负值分支只是不让行为无声改变。
inline auto append_zero_padded(std::string& dest, std::int64_t value, int width) -> void {
    auto start = dest.size();
    append_int(dest, value);
    auto written = static_cast<int>(dest.size() - start);
    if (written < width) {
        dest.insert(start, static_cast<std::size_t>(width - written), '0');
    }
}

// 时间字段缓存的键：整秒 + 取时口径。
// 同一秒内 `%H` 这类字段取值不变，但换成 UTC 口径后同一个整秒的取值不同，
// 因此缓存必须按「秒 + 口径」判定，而不是只按秒——否则切口径会吐出口径混用的文本。
struct time_key {
    std::int64_t second{std::numeric_limits<std::int64_t>::min()};
    TimeMode mode{TimeMode::Local};

    auto operator==(const time_key&) const -> bool = default;
};

// 「同一秒内不变」的定宽数字字段缓存：整段渲染一次，之后每条消息只 append。
// 与 int_time_formatter / clock_hms_formatter 共用一个实现，避免三件套散落。
class second_field_cache {
public:
    // Fill 签名：size_t(char* out)，把内容写进缓冲并返回长度。
    template <typename Fill>
    auto get(const time_key& key, Fill&& fill) const -> std::string_view {
        if (key_ != key) {
            key_ = key;
            size_ = fill(data_);
        }
        return {data_, size_};
    }

private:
    static constexpr std::size_t buffer_size{24};
    // int64 的最长十进制表示是 20 位（含符号），留出补零余量。
    static_assert(buffer_size >= 21, "second_field_cache 缓冲放不下 int64");
    mutable time_key key_{};
    mutable std::size_t size_{0};
    mutable char data_[buffer_size]{};
};

// 秒以下部分（纳秒），%e/%f/%F 与 %+ 共用；与 spdlog 的 time_fraction 同义。
// 直接对纳秒取一秒的余数：比「转成秒再乘回去相减」少一次常量除法与一次乘法。
inline auto nanosecond_fraction(std::chrono::system_clock::time_point timestamp) -> std::int64_t {
    auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(timestamp.time_since_epoch());
    return (nanos % std::chrono::seconds{1}).count();
}

// 路径最后一段；%@/%s 与 %+ 使用。
inline auto basename(std::string_view path) -> std::string_view {
    auto position = path.find_last_of("/\\");
    return position == std::string_view::npos ? path : path.substr(position + 1);
}

// 与 spdlog 的 source_loc::empty() 同义。
inline auto source_empty(const Message& message) -> bool { return message.location().empty(); }

// 对齐/宽度/截断信息，解析 pattern 时填充。
struct padding_info {
    // 空白补在值的哪一侧：left = 值左侧（默认，值右对齐）、right = 值右侧（前缀 '-'）、
    // center = 两侧（前缀 '='）。
    enum class side { left, right, center };

    std::size_t width{0};
    side align{side::left};
    bool truncate{false};
    bool enabled{false};
};

// 一次 format 调用期间的可变状态：本次的时间、被标出的颜色区间与本条消息的取时口径。
// 它随调用产生，不属于编译结果——编译只产出操作列表与时间依赖。
//
// 时间戳本身不放这里：要它的字段（%e/%f/%F/%E/%u/%+）直接调 message.timestamp()，
// Message 自己缓存首次换算结果，因此既不用为纯文本 pattern 付换算成本，也不会
// 因为多个字段而重复换算。
struct render_context {
    std::tm time{};
    // 时间字段格式化器的缓存键：消息时间戳的整秒数与取时口径。
    // 口径只此一份：%z 也从这里读，不另存一份可能与之漂移的副本。
    time_key key{};
    ColorRange color{};
};

// RAII：析构时补齐空格或截断，规则与 spdlog 的 scoped_padder 一致。
class scoped_padder {
public:
    // 表示“按实际写入长度计算”；固定字段宽度（如 %c 的 24）由 flag 传入。
    static inline constexpr std::size_t measure = static_cast<std::size_t>(-1);

    scoped_padder(std::string& dest, const padding_info& info, std::size_t fixed_size = measure)
        : dest_(dest),
          start_(dest.size()),
          info_(info),
          fixed_size_(fixed_size) {}

    scoped_padder(const scoped_padder&) = delete ("析构负责补齐或截断，拷贝会让缓冲被处理两次");
    auto operator=(const scoped_padder&)
        -> scoped_padder& = delete ("析构负责补齐或截断，拷贝会让缓冲被处理两次");

    ~scoped_padder() {
        if (!info_.enabled) {
            return;
        }
        auto written = dest_.size() - start_;
        auto content = fixed_size_ == measure ? written : fixed_size_;
        auto fill = static_cast<std::ptrdiff_t>(info_.width) - static_cast<std::ptrdiff_t>(content);
        if (fill > 0) {
            auto count = static_cast<std::size_t>(fill);
            switch (info_.align) {
                case padding_info::side::left:
                    dest_.insert(start_, count, ' ');
                    break;
                case padding_info::side::right:
                    dest_.append(count, ' ');
                    break;
                case padding_info::side::center: {
                    auto head = count / 2;
                    dest_.insert(start_, head, ' ');
                    dest_.append(count - head, ' ');
                    break;
                }
            }
        } else if (fill < 0 && info_.truncate) {
            // 与 spdlog 一致：从尾部截掉超出部分，保留最左侧 width 个字符。
            auto target = static_cast<std::ptrdiff_t>(dest_.size()) + fill;
            if (target < static_cast<std::ptrdiff_t>(start_)) {
                target = static_cast<std::ptrdiff_t>(start_);
            }
            dest_.resize(static_cast<std::size_t>(target));
        }
    }

private:
    std::string& dest_;
    std::size_t start_;
    padding_info info_;
    std::size_t fixed_size_;
};

// 单个 pattern flag 的格式化器。所有时间 flag 共享按秒缓存的 tm。
class flag_formatter {
public:
    explicit flag_formatter(padding_info info = {}, std::size_t fixed_size = scoped_padder::measure)
        : info_(info),
          fixed_size_(fixed_size) {}
    virtual ~flag_formatter() = default;

    auto format(const Message& message, render_context& ctx, std::string& dest) const -> void {
        scoped_padder pad(dest, info_, fixed_size_);
        format_value(message, ctx, dest);
    }

private:
    virtual auto format_value(const Message&, render_context&, std::string&) const -> void = 0;

    padding_info info_;
    std::size_t fixed_size_;
};

// 固定字面量（含 %% 与未知 flag）。与 spdlog 一致，不受 padding 影响。
class literal_formatter final : public flag_formatter {
public:
    explicit literal_formatter(std::string text) : text_(std::move(text)) {}

private:
    auto format_value(const Message&, render_context&, std::string& dest) const -> void override {
        dest.append(text_);
    }
    std::string text_;
};

// 用户消息 payload（%v）。
class payload_formatter final : public flag_formatter {
public:
    using flag_formatter::flag_formatter;

private:
    auto format_value(const Message& msg, render_context&, std::string& dest) const
        -> void override {
        dest.append(msg.formatted());
    }
};

// logger 名（%n）。
class name_formatter final : public flag_formatter {
public:
    using flag_formatter::flag_formatter;

private:
    auto format_value(const Message& msg, render_context&, std::string& dest) const
        -> void override {
        dest.append(msg.logger_name());
    }
};

// 完整 level 名（%l）。名称表来自 ylog:level，与 spdlog 的小写名有意不同。
class level_formatter final : public flag_formatter {
public:
    using flag_formatter::flag_formatter;

private:
    auto format_value(const Message& msg, render_context&, std::string& dest) const
        -> void override {
        dest.append(level_name(msg.level()));
    }
};

// 单字符 level（%L）：与 spdlog 的短名一致（Info -> I）。
class short_level_formatter final : public flag_formatter {
public:
    using flag_formatter::flag_formatter;

private:
    auto format_value(const Message& msg, render_context&, std::string& dest) const
        -> void override {
        auto name = level_name(msg.level());
        if (!name.empty()) {
            dest.push_back(static_cast<char>(name.front()));
        }
    }
};

// 线程 id（%t）：构造 Message 时捕获，异步 sink 因此报告生产者线程。
class thread_id_formatter final : public flag_formatter {
public:
    using flag_formatter::flag_formatter;

private:
    auto format_value(const Message& msg, render_context&, std::string& dest) const
        -> void override {
        append_int(dest, msg.thread_id());
    }
};

// 进程 id（%P）。
class pid_formatter final : public flag_formatter {
public:
    using flag_formatter::flag_formatter;

private:
    auto format_value(const Message&, render_context&, std::string& dest) const -> void override {
        append_int(dest, ylog::detail::platform::process_id());
    }
};

// 星期/月份英文名，与 spdlog 的表一致。
inline constexpr std::array<std::string_view, 7> short_weekdays{"Sun", "Mon", "Tue", "Wed",
                                                                "Thu", "Fri", "Sat"};
inline constexpr std::array<std::string_view, 7> long_weekdays{
    "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
inline constexpr std::array<std::string_view, 12> short_months{
    "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
inline constexpr std::array<std::string_view, 12> long_months{
    "January", "February", "March",     "April",   "May",      "June",
    "July",    "August",   "September", "October", "November", "December"};

inline auto short_weekday(const std::tm& time) -> std::string_view {
    return short_weekdays[static_cast<std::size_t>(time.tm_wday)];
}
inline auto long_weekday(const std::tm& time) -> std::string_view {
    return long_weekdays[static_cast<std::size_t>(time.tm_wday)];
}
inline auto short_month(const std::tm& time) -> std::string_view {
    return short_months[static_cast<std::size_t>(time.tm_mon)];
}
inline auto long_month(const std::tm& time) -> std::string_view {
    return long_months[static_cast<std::size_t>(time.tm_mon)];
}

// 名字类时间字段（%a/%A/%b/%h/%B）。
class name_list_formatter final : public flag_formatter {
public:
    using getter = std::string_view (*)(const std::tm&);

    name_list_formatter(getter get_value, padding_info info)
        : flag_formatter(info),
          get_value_(get_value) {}

private:
    auto format_value(const Message&, render_context& ctx, std::string& dest) const
        -> void override {
        dest.append(get_value_(ctx.time));
    }
    getter get_value_;
};

// 整数时间字段（%C/%y/%m/%d/%H/%M/%S）。zero_width 为 0 时不补零（%Y）。
class int_time_formatter final : public flag_formatter {
public:
    using field_getter = int (*)(const std::tm&);

    int_time_formatter(field_getter getter, int zero_width, padding_info info)
        : flag_formatter(info),
          getter_(getter),
          zero_width_(zero_width) {}

private:
    auto format_value(const Message&, render_context& ctx, std::string& dest) const
        -> void override {
        // 同一秒、同一取时口径内字段不变：整段缓存的数字串，避免每条消息重复取模/补零。
        dest.append(cache_.get(ctx.key, [this, &ctx](char* out) {
            return render_zero_padded(out, getter_(ctx.time), zero_width_);
        }));
    }
    field_getter getter_;
    int zero_width_;
    mutable second_field_cache cache_;
};

// 12 小时制换算：0 点输出 00、12 点输出 12（与 spdlog 的 to12h 一致）。
inline auto to12h(const std::tm& time) -> int {
    return time.tm_hour > 12 ? time.tm_hour - 12 : time.tm_hour;
}
inline auto ampm(const std::tm& time) -> std::string_view {
    return time.tm_hour >= 12 ? "PM" : "AM";
}

// `%c`：Thu Nov 18 10:20:30 2026，日不补零。
class c_formatter final : public flag_formatter {
public:
    explicit c_formatter(padding_info info) : flag_formatter(info, 24) {}

private:
    auto format_value(const Message&, render_context& ctx, std::string& dest) const
        -> void override {
        dest.append(short_weekday(ctx.time));
        dest.push_back(' ');
        dest.append(short_month(ctx.time));
        dest.push_back(' ');
        append_int(dest, ctx.time.tm_mday);
        dest.push_back(' ');
        append_zero_padded(dest, ctx.time.tm_hour, 2);
        dest.push_back(':');
        append_zero_padded(dest, ctx.time.tm_min, 2);
        dest.push_back(':');
        append_zero_padded(dest, ctx.time.tm_sec, 2);
        dest.push_back(' ');
        append_int(dest, ctx.time.tm_year + 1900);
    }
};

// `%D`/`%x`：MM/DD/YY。
class date_formatter final : public flag_formatter {
public:
    explicit date_formatter(padding_info info) : flag_formatter(info, 8) {}

private:
    auto format_value(const Message&, render_context& ctx, std::string& dest) const
        -> void override {
        append_zero_padded(dest, ctx.time.tm_mon + 1, 2);
        dest.push_back('/');
        append_zero_padded(dest, ctx.time.tm_mday, 2);
        dest.push_back('/');
        append_zero_padded(dest, ctx.time.tm_year % 100, 2);
    }
};

// `%p`：AM/PM。
class ampm_formatter final : public flag_formatter {
public:
    explicit ampm_formatter(padding_info info) : flag_formatter(info, 2) {}

private:
    auto format_value(const Message&, render_context& ctx, std::string& dest) const
        -> void override {
        dest.append(ampm(ctx.time));
    }
};

// `%r`：hh:mm:ss AM/PM。
class clock12_formatter final : public flag_formatter {
public:
    explicit clock12_formatter(padding_info info) : flag_formatter(info, 11) {}

private:
    auto format_value(const Message&, render_context& ctx, std::string& dest) const
        -> void override {
        append_zero_padded(dest, to12h(ctx.time), 2);
        dest.push_back(':');
        append_zero_padded(dest, ctx.time.tm_min, 2);
        dest.push_back(':');
        append_zero_padded(dest, ctx.time.tm_sec, 2);
        dest.push_back(' ');
        dest.append(ampm(ctx.time));
    }
};

// `%R`：HH:MM。
class clock_hm_formatter final : public flag_formatter {
public:
    explicit clock_hm_formatter(padding_info info) : flag_formatter(info, 5) {}

private:
    auto format_value(const Message&, render_context& ctx, std::string& dest) const
        -> void override {
        append_zero_padded(dest, ctx.time.tm_hour, 2);
        dest.push_back(':');
        append_zero_padded(dest, ctx.time.tm_min, 2);
    }
};

// `%T`/`%X`：HH:MM:SS。
class clock_hms_formatter final : public flag_formatter {
public:
    explicit clock_hms_formatter(padding_info info) : flag_formatter(info, 8) {}

private:
    auto format_value(const Message&, render_context& ctx, std::string& dest) const
        -> void override {
        // HH:MM:SS 在同一秒、同一取时口径内不变，整段缓存。
        dest.append(cache_.get(ctx.key, [&ctx](char* out) {
            auto* cursor = out;
            cursor += render_zero_padded(cursor, ctx.time.tm_hour, 2);
            *cursor++ = ':';
            cursor += render_zero_padded(cursor, ctx.time.tm_min, 2);
            *cursor++ = ':';
            cursor += render_zero_padded(cursor, ctx.time.tm_sec, 2);
            return static_cast<std::size_t>(cursor - out);
        }));
    }
    mutable second_field_cache cache_;
};

// `%z`：±HH:MM 的 UTC 偏移。UTC 口径下是固定的 `+00:00`（与 spdlog 一致），
// 不再从 tm 反推偏移——换口径后的 tm 已不是本地时间。
class timezone_formatter final : public flag_formatter {
public:
    explicit timezone_formatter(padding_info info) : flag_formatter(info, 6) {}

private:
    auto format_value(const Message&, render_context& ctx, std::string& dest) const
        -> void override {
        if (ctx.key.mode == TimeMode::Utc) {
            dest.append("+00:00");
            return;
        }
        auto total_minutes = ylog::detail::platform::utc_offset_minutes(ctx.time);
        auto negative = total_minutes < 0;
        if (negative) {
            total_minutes = -total_minutes;
        }
        dest.push_back(negative ? '-' : '+');
        append_zero_padded(dest, total_minutes / 60, 2);
        dest.push_back(':');
        append_zero_padded(dest, total_minutes % 60, 2);
    }
};

// 秒以下字段（%e 毫秒 / %f 微秒 / %F 纳秒），整秒余数补 3/6/9 位。
// width 是编译期常量，divisor 因此能被编译器折叠成乘法-移位。
template <int width>
class fraction_formatter final : public flag_formatter {
public:
    explicit fraction_formatter(padding_info info) : flag_formatter(info) {}

private:
    auto format_value(const Message& msg, render_context&, std::string& dest) const
        -> void override {
        constexpr auto divisor = [] {
            std::int64_t result = 1;
            for (auto index = width; index < 9; ++index) {
                result *= 10;
            }
            return result;
        }();
        auto value = static_cast<std::uint64_t>(nanosecond_fraction(msg.timestamp()) / divisor);
        if constexpr (width == 3) {
            // 毫秒是最常用的小数字段：0..999 直接写三位，省掉 append_int 的
            // 取模循环与 insert 补零（火焰图里 %e 是 pattern 中最贵的单字段）。
            dest.push_back(static_cast<char>('0' + (value / 100) % 10));
            dest.push_back(static_cast<char>('0' + (value / 10) % 10));
            dest.push_back(static_cast<char>('0' + value % 10));
            return;
        }
        append_zero_padded(dest, static_cast<std::int64_t>(value), width);
    }
};

// `%E`：epoch 起的整秒数。
class epoch_formatter final : public flag_formatter {
public:
    explicit epoch_formatter(padding_info info) : flag_formatter(info, 10) {}

private:
    auto format_value(const Message& msg, render_context&, std::string& dest) const
        -> void override {
        auto seconds =
            std::chrono::duration_cast<std::chrono::seconds>(msg.timestamp().time_since_epoch());
        append_int(dest, seconds.count());
    }
};

// `%@`：完整文件名:行号。无来源时不输出。
class source_location_formatter final : public flag_formatter {
public:
    using flag_formatter::flag_formatter;

private:
    auto format_value(const Message& msg, render_context&, std::string& dest) const
        -> void override {
        if (source_empty(msg)) {
            return;
        }
        dest.append(msg.location().file());
        dest.push_back(':');
        append_int(dest, msg.location().line());
    }
};

// `%g`：完整源文件名。
class source_filename_formatter final : public flag_formatter {
public:
    using flag_formatter::flag_formatter;

private:
    auto format_value(const Message& msg, render_context&, std::string& dest) const
        -> void override {
        if (source_empty(msg)) {
            return;
        }
        dest.append(msg.location().file());
    }
};

// `%s`：去目录的短文件名。
class short_filename_formatter final : public flag_formatter {
public:
    using flag_formatter::flag_formatter;

private:
    auto format_value(const Message& msg, render_context&, std::string& dest) const
        -> void override {
        if (source_empty(msg)) {
            return;
        }
        dest.append(basename(msg.location().file()));
    }
};

// `%#`：源行号。
class source_line_formatter final : public flag_formatter {
public:
    using flag_formatter::flag_formatter;

private:
    auto format_value(const Message& msg, render_context&, std::string& dest) const
        -> void override {
        if (source_empty(msg)) {
            return;
        }
        append_int(dest, msg.location().line());
    }
};

// `%!`：源函数名。
class source_function_formatter final : public flag_formatter {
public:
    using flag_formatter::flag_formatter;

private:
    auto format_value(const Message& msg, render_context&, std::string& dest) const
        -> void override {
        if (source_empty(msg)) {
            return;
        }
        dest.append(msg.location().function());
    }
};

// `%^`/`%$`：只记录色彩区间，不写转义序列（与 spdlog 一致）。
// 区间写在本次调用的渲染上下文里，操作对象不再持有 Formatter 成员的指针。
class color_start_formatter final : public flag_formatter {
public:
    using flag_formatter::flag_formatter;

private:
    auto format_value(const Message&, render_context& ctx, std::string& dest) const
        -> void override {
        ctx.color.start = dest.size();
    }
};

class color_stop_formatter final : public flag_formatter {
public:
    using flag_formatter::flag_formatter;

private:
    auto format_value(const Message&, render_context& ctx, std::string& dest) const
        -> void override {
        ctx.color.end = dest.size();
    }
};

// `%u`/`%i`/`%o`/`%O`：距上一条消息的纳秒/微秒/毫秒/秒数。
// 每个 flag 实例独立计时，初始值为构造时刻（与 spdlog 一致）。
template <typename Units>
class elapsed_formatter final : public flag_formatter {
public:
    explicit elapsed_formatter(padding_info info)
        : flag_formatter(std::move(info)),
          last_message_time_(ylog::detail::now()) {}

private:
    auto format_value(const Message& msg, render_context&, std::string& dest) const
        -> void override {
        auto timestamp = msg.timestamp();
        auto delta =
            std::max(timestamp - last_message_time_, std::chrono::system_clock::duration::zero());
        last_message_time_ = timestamp;
        append_int(dest, std::chrono::duration_cast<Units>(delta).count());
    }
    mutable std::chrono::system_clock::time_point last_message_time_;
};

// `%&`：MDC。内容取自 Message 在构造点捕获的快照，因此异步投递打印的是生产者
// 上下文。padding 与 spdlog 一致：逐条 `key:value`（非末条带分隔空格）参与宽度
// 计算，空上下文按长度 0 参与——`%5&` 在空 MDC 下输出 5 个空格。
class mdc_formatter final : public flag_formatter {
public:
    // 基类那层 padding 会跨整段内容，而这里要逐条应用，因此交给基类一个禁用形态，
    // 原始参数留给自己。
    explicit mdc_formatter(padding_info info) : flag_formatter(padding_info{}), info_(info) {}

private:
    auto format_value(const Message& msg, render_context&, std::string& dest) const
        -> void override {
        auto fields = msg.mdc_snapshot().fields();
        if (fields.empty()) {
            scoped_padder pad(dest, info_, 0);
            return;
        }
        for (auto index = std::size_t{0}; index < fields.size(); ++index) {
            auto last = index + 1 == fields.size();
            // 内容长度 = key + ':' + value，非末条再加一个分隔空格。
            auto content =
                fields[index].key.size() + fields[index].value.size() + 1 + (last ? 0 : 1);
            scoped_padder pad(dest, info_, content);
            dest.append(fields[index].key);
            dest.push_back(':');
            dest.append(fields[index].value);
            if (!last) {
                dest.push_back(' ');
            }
        }
    }
    padding_info info_;
};

// 连续「秒内稳定」段的合并缓存：把若干个只依赖 std::tm 的字段（及其间字面量）
// 合成一个操作，同一个「整秒 + 取时口径」只渲染一次，之后每条消息只 append 一段。
// %e/%f/%F（秒以下）与 %u/%i/%o/%O（跨消息）不参与合并，颜色标记也会打断合并，
// 因此不会把每秒都会变化的内容错误地固化。
class second_segment_formatter final : public flag_formatter {
public:
    explicit second_segment_formatter(std::vector<std::unique_ptr<flag_formatter>> ops)
        : ops_(std::move(ops)) {}

private:
    auto format_value(const Message& message, render_context& ctx, std::string& dest) const
        -> void override {
        if (ctx.key != key_) {
            key_ = ctx.key;
            buffer_.clear();
            for (const auto& op : ops_) {
                op->format(message, ctx, buffer_);
            }
        }
        dest.append(buffer_);
    }

    std::vector<std::unique_ptr<flag_formatter>> ops_;
    mutable time_key key_{};
    mutable std::string buffer_;
};

// `%+`：默认完整格式，等价于
// `[%Y-%m-%d %H:%M:%S.%e] [%n] [%l] [%s:#] %v`（无来源/无 logger 名时省略对应段）。
// 与 spdlog 一致，`%+` 忽略 padding。
class full_formatter final : public flag_formatter {
public:
    using flag_formatter::flag_formatter;

private:
    auto format_value(const Message& msg, render_context& ctx, std::string& dest) const
        -> void override {
        dest.push_back('[');
        append_zero_padded(dest, ctx.time.tm_year + 1900, 4);
        dest.push_back('-');
        append_zero_padded(dest, ctx.time.tm_mon + 1, 2);
        dest.push_back('-');
        append_zero_padded(dest, ctx.time.tm_mday, 2);
        dest.push_back(' ');
        append_zero_padded(dest, ctx.time.tm_hour, 2);
        dest.push_back(':');
        append_zero_padded(dest, ctx.time.tm_min, 2);
        dest.push_back(':');
        append_zero_padded(dest, ctx.time.tm_sec, 2);
        dest.push_back('.');
        append_zero_padded(dest, nanosecond_fraction(msg.timestamp()) / 1'000'000, 3);
        dest.append("] ");

        if (!msg.logger_name().empty()) {
            dest.push_back('[');
            dest.append(msg.logger_name());
            dest.append("] ");
        }

        dest.push_back('[');
        ctx.color.start = dest.size();
        dest.append(level_name(msg.level()));
        ctx.color.end = dest.size();
        dest.append("] ");

        if (!source_empty(msg)) {
            dest.push_back('[');
            dest.append(basename(msg.location().file()));
            dest.push_back(':');
            append_int(dest, msg.location().line());
            dest.append("] ");
        }

        // 与 spdlog 一致：MDC 非空时插入 `[k1:v1 k2:v2] `，且不受 padding 影响。
        if (auto fields = msg.mdc_snapshot().fields(); !fields.empty()) {
            dest.push_back('[');
            for (auto index = std::size_t{0}; index < fields.size(); ++index) {
                if (index != 0) {
                    dest.push_back(' ');
                }
                dest.append(fields[index].key);
                dest.push_back(':');
                dest.append(fields[index].value);
            }
            dest.append("] ");
        }
        dest.append(msg.formatted());
    }
};

// 字段取值函数（供 int_time_formatter 使用）。
inline auto tm_year(const std::tm& t) -> int { return t.tm_year + 1900; }
inline auto tm_short_year(const std::tm& t) -> int { return t.tm_year % 100; }
inline auto tm_month(const std::tm& t) -> int { return t.tm_mon + 1; }
inline auto tm_day(const std::tm& t) -> int { return t.tm_mday; }
inline auto tm_hour(const std::tm& t) -> int { return t.tm_hour; }
inline auto tm_minute(const std::tm& t) -> int { return t.tm_min; }
inline auto tm_second(const std::tm& t) -> int { return t.tm_sec; }

// 解析 padding：可选 `-`/`=` 前缀、宽度（上限 64）与 `!` 截断标记。
// 与 spdlog 一致：前缀被消费但后面不是数字时，按无 padding 处理。
inline auto parse_padding(std::string_view pattern, std::size_t& index) -> padding_info {
    if (index >= pattern.size()) {
        return padding_info{};
    }
    auto align = padding_info::side::left;
    if (pattern[index] == '-') {
        align = padding_info::side::right;
        ++index;
    } else if (pattern[index] == '=') {
        align = padding_info::side::center;
        ++index;
    }

    auto is_digit = [](char value) { return value >= '0' && value <= '9'; };
    if (index >= pattern.size() || !is_digit(pattern[index])) {
        return padding_info{};
    }

    auto width = std::size_t{0};
    while (index < pattern.size() && is_digit(pattern[index])) {
        auto digit = static_cast<std::size_t>(pattern[index] - '0');
        width = std::min<std::size_t>(width * 10 + digit, 64);
        ++index;
    }

    auto truncate = false;
    if (index < pattern.size() && pattern[index] == '!') {
        truncate = true;
        ++index;
    }
    return padding_info{width, align, truncate, true};
}

// 单个 flag 的编译产物：操作对象，以及该 flag 是否需要换算后的时间（本地或 UTC）。
// 「是否取时」不再是编译期的附加表：只有真正读 message.timestamp() 的 formatter
// 才会触发时钟读取，这条事实由实现本身表达，不需要与 make_flag 手工同步。
struct compiled_flag {
    std::unique_ptr<flag_formatter> formatter;
    bool needs_time{false};
};

// 将单个 flag 编译为操作对象。时间依赖与操作对象一起返回，
// 因此编译不再改写调用方的任何状态。
inline auto make_flag(char flag, padding_info info) -> compiled_flag {
    switch (flag) {
        case 'v':
            return {std::make_unique<payload_formatter>(info)};
        case 'n':
            return {std::make_unique<name_formatter>(info)};
        case 'l':
            return {std::make_unique<level_formatter>(info)};
        case 'L':
            return {std::make_unique<short_level_formatter>(info)};
        case 't':
            return {std::make_unique<thread_id_formatter>(info)};
        case 'P':
            return {std::make_unique<pid_formatter>(info)};

        case '+':
            // spdlog 的 full_formatter 不使用 padding。
            return {std::make_unique<full_formatter>(), true};

        case 'a':
            return {std::make_unique<name_list_formatter>(short_weekday, info), true};
        case 'A':
            return {std::make_unique<name_list_formatter>(long_weekday, info), true};
        case 'b':
        case 'h':
            return {std::make_unique<name_list_formatter>(short_month, info), true};
        case 'B':
            return {std::make_unique<name_list_formatter>(long_month, info), true};
        case 'c':
            return {std::make_unique<c_formatter>(info), true};
        case 'C':
            return {std::make_unique<int_time_formatter>(tm_short_year, 2, info), true};
        case 'y':
            return {std::make_unique<int_time_formatter>(tm_short_year, 2, info), true};
        case 'Y':
            return {std::make_unique<int_time_formatter>(tm_year, 0, info), true};
        case 'D':
        case 'x':
            return {std::make_unique<date_formatter>(info), true};
        case 'm':
            return {std::make_unique<int_time_formatter>(tm_month, 2, info), true};
        case 'd':
            return {std::make_unique<int_time_formatter>(tm_day, 2, info), true};
        case 'H':
            return {std::make_unique<int_time_formatter>(tm_hour, 2, info), true};
        case 'I':
            return {std::make_unique<int_time_formatter>(
                        [](const std::tm& time) { return to12h(time); }, 2, info),
                    true};
        case 'M':
            return {std::make_unique<int_time_formatter>(tm_minute, 2, info), true};
        case 'S':
            return {std::make_unique<int_time_formatter>(tm_second, 2, info), true};
        case 'p':
            return {std::make_unique<ampm_formatter>(info), true};
        case 'r':
            return {std::make_unique<clock12_formatter>(info), true};
        case 'R':
            return {std::make_unique<clock_hm_formatter>(info), true};
        case 'T':
        case 'X':
            return {std::make_unique<clock_hms_formatter>(info), true};
        case 'z':
            return {std::make_unique<timezone_formatter>(info), true};

        case 'e':
            return {std::make_unique<fraction_formatter<3>>(info)};
        case 'f':
            return {std::make_unique<fraction_formatter<6>>(info)};
        case 'F':
            return {std::make_unique<fraction_formatter<9>>(info)};
        case 'E':
            return {std::make_unique<epoch_formatter>(info)};

        case '@':
            return {std::make_unique<source_location_formatter>(info)};
        case 'g':
            return {std::make_unique<source_filename_formatter>(info)};
        case 's':
            return {std::make_unique<short_filename_formatter>(info)};
        case '#':
            return {std::make_unique<source_line_formatter>(info)};
        case '!':
            return {std::make_unique<source_function_formatter>(info)};

        case '^':
            return {std::make_unique<color_start_formatter>()};
        case '$':
            return {std::make_unique<color_stop_formatter>()};

        case 'u':
            return {std::make_unique<elapsed_formatter<std::chrono::nanoseconds>>(info)};
        case 'i':
            return {std::make_unique<elapsed_formatter<std::chrono::microseconds>>(info)};
        case 'o':
            return {std::make_unique<elapsed_formatter<std::chrono::milliseconds>>(info)};
        case 'O':
            return {std::make_unique<elapsed_formatter<std::chrono::seconds>>(info)};

        case '&':
            return {std::make_unique<mdc_formatter>(info)};

        case '%':
            return {std::make_unique<literal_formatter>("%")};
        default:
            return {std::make_unique<literal_formatter>(std::string("%") + flag)};
    }
}

// 自定义 flag 的内部类型擦除：原型可复制，编译 pattern 时按出现次数复制处理器。
class custom_flag_holder {
public:
    virtual ~custom_flag_holder() = default;
    virtual auto clone() const -> std::unique_ptr<custom_flag_holder> = 0;
    virtual auto make_formatter(padding_info info) const -> std::unique_ptr<flag_formatter> = 0;
};

template <PatternFlag T>
class custom_flag_formatter final : public flag_formatter {
public:
    custom_flag_formatter(T handler, padding_info info)
        : flag_formatter(info),
          handler_(std::move(handler)) {}

private:
    auto format_value(const Message& message, render_context& ctx, std::string& dest) const
        -> void override {
        handler_.format(message, ctx.time, dest);
    }
    mutable T handler_;
};

template <PatternFlag T>
class custom_flag_holder_model final : public custom_flag_holder {
public:
    explicit custom_flag_holder_model(T handler) : handler_(std::move(handler)) {}

    auto clone() const -> std::unique_ptr<custom_flag_holder> override {
        return std::make_unique<custom_flag_holder_model>(handler_);
    }

    auto make_formatter(padding_info info) const -> std::unique_ptr<flag_formatter> override {
        return std::make_unique<custom_flag_formatter<T>>(handler_, info);
    }

private:
    T handler_;
};

// 该内置 flag 的输出是否只由 std::tm 决定（同一秒内不变）。
// 只列会置位 need_time 的 tm 字段；%E 虽然也按秒取值，但它不触发
// need_time，合并后拿不到 ctx.key，故排除；%& 的内容逐条消息不同，同样排除。
inline auto is_second_stable_flag(char flag) -> bool {
    switch (flag) {
        case 'a':
        case 'A':
        case 'b':
        case 'h':
        case 'B':
        case 'c':
        case 'C':
        case 'y':
        case 'Y':
        case 'D':
        case 'x':
        case 'm':
        case 'd':
        case 'H':
        case 'I':
        case 'M':
        case 'S':
        case 'p':
        case 'r':
        case 'R':
        case 'T':
        case 'X':
        case 'z':
            return true;
        default:
            return false;
    }
}

// 编译结果：只包含操作列表与本地时间依赖，不含任何调用期状态。
// 「要不要取时」不在编译结果里：取时由 Message 在第一次被真正读取时完成，
// 因此不存在「模式与它的派生属性分属两个 owner」。
struct compiled_pattern {
    std::vector<std::unique_ptr<flag_formatter>> formatters;
    bool need_time{false};
};

// 从「pattern + 注册表」一次性产出编译结果：换 pattern、注册 flag 与 clone 都只替换它。
// 时间依赖规则不变：注册表非空即需要换算后的时间（自定义 handler 总收 std::tm），
// 任一内置时间 flag 也置位。
inline auto compile_pattern(
    std::string_view pattern,
    const std::unordered_map<char, std::unique_ptr<custom_flag_holder>>& custom_flags)
    -> compiled_pattern {
    auto result = compiled_pattern{};
    result.need_time = !custom_flags.empty();

    // 先产出「操作 + 是否秒内稳定」，最后再折叠连续的稳定段。
    auto ops = std::vector<std::pair<std::unique_ptr<flag_formatter>, bool>>{};
    std::string literal;
    auto flush_literal = [&] {
        if (!literal.empty()) {
            ops.emplace_back(std::make_unique<literal_formatter>(literal), true);
            literal.clear();
        }
    };

    std::size_t index = 0;
    while (index < pattern.size()) {
        if (pattern[index] != '%') {
            literal.push_back(pattern[index++]);
            continue;
        }
        flush_literal();
        ++index;  // 跳过 '%'
        auto info = parse_padding(pattern, index);
        if (index >= pattern.size()) {
            break;  // 末尾单独的 '%' 被丢弃，与 spdlog 一致
        }
        auto flag = pattern[index++];
        if (auto custom = custom_flags.find(flag); custom != custom_flags.end()) {
            // 自定义 handler 拿到整条消息，不能假定秒内稳定。
            ops.emplace_back(custom->second->make_formatter(info), false);
            continue;
        }
        auto compiled = make_flag(flag, info);
        result.need_time = result.need_time || compiled.needs_time;
        ops.emplace_back(std::move(compiled.formatter), is_second_stable_flag(flag));
    }
    flush_literal();

    // 两个以上的稳定操作才合并；单个操作保持原样，省掉一次缓存判断。
    auto pending = std::vector<std::unique_ptr<flag_formatter>>{};
    auto flush_pending = [&] {
        if (pending.size() >= 2) {
            result.formatters.push_back(
                std::make_unique<second_segment_formatter>(std::move(pending)));
        } else {
            for (auto& op : pending) {
                result.formatters.push_back(std::move(op));
            }
        }
        pending.clear();
    };
    for (auto& [op, stable] : ops) {
        if (stable) {
            pending.push_back(std::move(op));
        } else {
            flush_pending();
            result.formatters.push_back(std::move(op));
        }
    }
    flush_pending();
    return result;
}

}  // namespace detail

// formatter 抽象基类：原型模式，每个 sink 持有独立 clone。
export class Formatter {
public:
    virtual ~Formatter() = default;
    // 把 message 渲染进 dest，并返回本次标出的上色区间（`%^`/`%$`，或 `%+` 的级别名）。
    // 文本与区间是同一次调用的产物，调用方不必再取一次「上一次 format 的状态」。
    virtual auto format(const Message& message, std::string& dest) -> ColorRange = 0;
    virtual auto set_pattern(std::string_view) -> void {
        ylog::detail::errors::fail_config(
            "this Formatter does not support set_pattern; use PatternFormatter or inject a "
            "replacement");
    }
    // 日期时间 flag 的取时口径。默认拒绝：不认识时间概念的自定义 formatter 静默接受
    // 配置，只会让调用方以为配置生效了。
    virtual auto set_time_mode(TimeMode) -> void {
        ylog::detail::errors::fail_config(
            "this Formatter does not support set_time_mode; use PatternFormatter or inject a "
            "replacement");
    }
    // 当前口径。不渲染时间的 formatter 报默认值，查询因此对任何 Formatter 都成立。
    virtual auto time_mode() const -> TimeMode { return TimeMode::Local; }
    virtual auto clone() const -> std::unique_ptr<Formatter> = 0;
    virtual auto pattern() const -> std::string_view = 0;
};

// 可编译的 pattern formatter。
// pattern 编译成一份「操作列表 + 时间依赖」；时间缓存（键为「整秒 + 取时口径」）、
// 取时口径与颜色区间属于调用期状态。
export class PatternFormatter final : public Formatter {
public:
    explicit PatternFormatter(std::string_view pattern = default_pattern) { set_pattern(pattern); }

    auto clone() const -> std::unique_ptr<Formatter> override {
        // 先复制注册表，再用「pattern + 已复制的注册表 + 口径」构造：只编译一次。
        auto flags = std::unordered_map<char, std::unique_ptr<detail::custom_flag_holder>>{};
        for (const auto& [flag, holder] : custom_flags_) {
            flags.emplace(flag, holder->clone());
        }
        return std::unique_ptr<Formatter>(
            new PatternFormatter(pattern_, std::move(flags), time_mode_));
    }

    auto pattern() const -> std::string_view override { return pattern_; }

    // 口径只影响调用期的取时，与编译结果无关：切换不重编译，自定义 flag 处理器与
    // `%o` 这类跨消息状态都保留。秒级缓存的键带着口径，切换后同一秒也会重新换算。
    auto set_time_mode(TimeMode mode) -> void override { time_mode_ = mode; }
    auto time_mode() const -> TimeMode override { return time_mode_; }

    template <PatternFlag T>
    auto add_flag(char flag, T handler) -> void {
        if (custom_flags_.contains(flag)) {
            ylog::detail::errors::fail_config(
                std::format("duplicate custom pattern flag '{}'", flag));
        }
        custom_flags_.emplace(
            flag, std::make_unique<detail::custom_flag_holder_model<T>>(std::move(handler)));
        if constexpr (ylog::detail::errors::exceptions_enabled) {
            try {
                recompile_();
            } catch (...) {
                // 编译成功才算注册完成：回滚，免得留下“已注册但未编译”的 flag。
                custom_flags_.erase(flag);
                throw;
            }
        } else {
            recompile_();
        }
    }

    auto set_pattern(std::string_view pattern) -> void override {
        // 先编译再一起提交：编译失败时 pattern() 与输出仍描述同一个 pattern。
        auto next = detail::compile_pattern(pattern, custom_flags_);
        pattern_ = pattern;
        compiled_ = std::move(next);
    }

    auto format(const Message& message, std::string& dest) -> ColorRange override {
        auto ctx = detail::render_context{};
        // 时间戳只在 pattern 真的需要时才换算：TSC 时钟的首次换算会触发一次 2ms
        // 校准，纯文本 pattern（如 "%v"）不该为它付钱。需要秒以下精度的字段自己
        // 调 message.timestamp()，那一次的换算结果由 Message 缓存。
        if (compiled_.need_time) {
            auto timestamp = message.timestamp();
            auto secs =
                std::chrono::duration_cast<std::chrono::seconds>(timestamp.time_since_epoch());
            // 缓存键带口径：切口径后同一秒必须重新换算，不能沿用旧口径的 tm。
            auto key = detail::time_key{.second = secs.count(), .mode = time_mode_};
            if (!last_log_time_key_ || *last_log_time_key_ != key) {
                auto clock_time = std::chrono::system_clock::to_time_t(timestamp);
                cached_tm_ = time_mode_ == TimeMode::Utc
                                 ? ylog::detail::platform::gmtime(clock_time)
                                 : ylog::detail::platform::localtime(clock_time);
                last_log_time_key_ = key;
            }
            ctx.time = cached_tm_;
            // 时间字段格式化器按这个键判断缓存是否仍然有效。
            ctx.key = key;
        }
        for (const auto& formatter : compiled_.formatters) {
            formatter->format(message, ctx, dest);
        }
        dest.append(eol_);
        return ctx.color;
    }

private:
    // clone 专用：注册表已复制好，构造时完成唯一一次编译。
    PatternFormatter(std::string_view pattern,
                     std::unordered_map<char, std::unique_ptr<detail::custom_flag_holder>> flags,
                     TimeMode mode)
        : pattern_(pattern),
          compiled_(detail::compile_pattern(pattern, flags)),
          custom_flags_(std::move(flags)),
          time_mode_(mode) {}

    // 唯一的重编译入口：整体替换编译结果，不触碰颜色区间与时间缓存。
    auto recompile_() -> void { compiled_ = detail::compile_pattern(pattern_, custom_flags_); }

    std::string pattern_{default_pattern};
    std::string eol_{"\n"};  // 当前不可配置；clone 不复制它是有意的
    detail::compiled_pattern compiled_;
    std::unordered_map<char, std::unique_ptr<detail::custom_flag_holder>> custom_flags_;
    TimeMode time_mode_{TimeMode::Local};

    // 调用期状态：按「整秒 + 口径」缓存的换算结果，避免每条日志都调用 localtime/gmtime。
    std::optional<detail::time_key> last_log_time_key_;  // 空表示尚未计算
    std::tm cached_tm_{};
};

}  // namespace ylog
