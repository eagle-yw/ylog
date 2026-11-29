module;

// assert 是宏，`import std;` 带不进来；owning view 的不变量要用它。
#include <cassert>

export module ylog:message;

import std;
import :level;
import :clock.types;
import :detail.platform;

namespace ylog {

// 拥有型消息定义在本分区末尾；前向声明供 Message 的私有重建构造函数授权。
namespace detail {
class OwnedMessage;
}

// 源位置。默认构造即在调用点捕获位置，无需宏。
// 用法：logger.info({}, "msg {}", value) —— {} 触发默认构造捕获。
//
// 字段是封装的：来源字符串可能指向调用方的临时存储，而 std::source_location 给出的
// 是静态存储。修改来源只能经 set_file / set_function，它们会同时把来源标记为借用，
// 避免「字段改了、所有权标记没改」导致异步路径漏掉复制。
export class SourceLocation {
public:
    SourceLocation(std::source_location loc = std::source_location::current())
        : file_(loc.file_name()),
          line_(loc.line()),
          function_(loc.function_name()) {}

    // 显式指定位置：用于构造“无来源”的位置（line 为 0）或测试。
    // 入参按借用处理——跨线程使用（AsyncLogger）时由队列复制，不能假定静态存储。
    SourceLocation(std::string_view file, std::uint32_t line, std::string_view function)
        : file_(file),
          line_(line),
          function_(function),
          transient_(true) {}

    auto file() const -> std::string_view { return file_; }
    auto line() const -> std::uint32_t { return line_; }
    auto function() const -> std::string_view { return function_; }

    // file / function 是否借用调用方的存储。std::source_location 给出的是静态存储，
    // 生命周期与进程一致；显式构造或 set_* 后的来源只能活到 log() 返回，异步路径
    // 据此把来源复制进队列，工作线程因此不会读到悬垂字符串。
    auto transient() const -> bool { return transient_; }

    // 修改来源字符串必须与「借用」标记一起更新，因此只暴露 setter。
    auto set_file(std::string_view file) -> void {
        file_ = file;
        transient_ = true;
    }
    auto set_function(std::string_view function) -> void {
        function_ = function;
        transient_ = true;
    }
    // 行号不影响字符串所有权。
    auto set_line(std::uint32_t line) -> void { line_ = line; }

    // 与 spdlog 的 source_loc::empty() 同义：无行号即视为无来源。
    auto empty() const -> bool { return line_ == 0 || file_.empty(); }

private:
    std::string_view file_;
    std::uint32_t line_{0};
    std::string_view function_;
    bool transient_{false};
};

// 编译期由反射生成的字段格式串元信息。
// 例如 struct Point { int x; double y; }; -> "x={} y={}"
namespace detail {

consteval auto make_field_format(std::meta::info type_info) -> std::meta::info {
    std::string result;
    auto members =
        std::meta::nonstatic_data_members_of(type_info, std::meta::access_context::unchecked());
    bool first = true;
    for (std::meta::info member : members) {
        if (!first) {
            result += " ";
        }
        result += std::meta::identifier_of(member);
        result += "={}";
        first = false;
    }
    return std::meta::reflect_constant_string(result);
}

template <typename T>
inline constexpr auto field_format_value = std::string_view([:make_field_format(^^T):]);

// 结构体字段数量（编译期）。
template <typename T>
consteval auto member_count() -> std::size_t {
    return std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::unchecked()).size();
}

// 第 N 个字段的反射信息（供 splice 使用）。
template <typename T, std::size_t N>
consteval auto nth_member() -> std::meta::info {
    auto members =
        std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::unchecked());
    return members[N];
}

template <typename T>
auto to_tuple_impl(const T& object) {
    return [&]<std::size_t... Is>(std::index_sequence<Is...>) {
        return std::tuple{object.[:nth_member<T, Is>():]...};
    }(std::make_index_sequence<member_count<T>()>{});
}

}  // namespace detail

// 供用户调用的编译期格式串生成器；反射信息留在 detail 内部。
export template <typename T>
consteval auto field_format() -> std::string_view {
    return detail::field_format_value<T>;
}

// 将聚合类型展开为字段 tuple。
export template <typename T>
auto to_tuple(const T& object) {
    return detail::to_tuple_impl(object);
}

// 反射包装器：让任意聚合类型可直接用于 std::format / std::println。
// 用法：std::println("{}", ylog::reflected(point));
export template <typename T>
struct Reflected {
    const T& value;
};

export template <typename T>
auto reflected(const T& object) -> Reflected<T> {
    return Reflected<T>{object};
}

// 日志消息：一次记录的元信息与已格式化文本的结合体，是格式化与输出之间的传递单位。
//
// 非拥有视图：logger_name 指向 logger 的常驻名字；formatted 的存储由
// 调用方保证——同步路径是本次 write 期间的 payload 缓冲，异步路径是队列里的
// OwnedMessage 文本。同步路径因此不必为文本分配，异步投递由同分区的
// detail::OwnedMessage 重建视图。
//
// timestamp 与 thread_id 在构造点捕获：异步投递报告的是生产者线程与产生时刻。
// timestamp 在构造点取一次：默认构造只记录原始 TSC，读取 timestamp() 时才换算成
// 墙钟；logger 传入的 Timestamp 可能已经带墙钟（System / User 时钟）。
export class Message {
public:
    // 时钟模块给出的时间戳：TSC 形态只存原始计数，墙钟形态直接存值。
    // 真正的换算发生在读取 timestamp() 的线程（同步路径同线程，异步路径是 worker）。
    Message(Level level,
            std::string_view logger_name,
            SourceLocation location,
            std::string_view formatted,
            Timestamp timestamp)
        : level_(level),
          logger_name_(logger_name),
          location_(location),
          formatted_(formatted),
          timestamp_(timestamp),
          thread_id_(ylog::detail::platform::thread_id()) {}

    // 显式墙钟时间：固定时间用例与 pattern oracle 使用。
    Message(Level level,
            std::string_view logger_name,
            SourceLocation location,
            std::string_view formatted,
            std::chrono::system_clock::time_point timestamp)
        : Message(level, logger_name, location, formatted, Timestamp::from_wall_clock(timestamp)) {}

    // 以同一份元信息（含时间戳与线程 id）和新的文本视图复制一条消息。
    // 只有同分区的 detail::OwnedMessage 用它把拥有型文本与来源接回视图。
    auto level() const -> Level { return level_; }
    auto logger_name() const -> std::string_view { return logger_name_; }
    auto location() const -> const SourceLocation& { return location_; }
    auto formatted() const -> std::string_view { return formatted_; }
    // TSC 形态只在第一次读取时换算，之后复用（multiple sinks / 多个时间字段）；
    // 已经带墙钟的形态也走同一个 resolve() 并缓存结果。
    // Message 是单次投递视图，不要在多个线程同时调用 timestamp()。
    //
    auto timestamp() const -> std::chrono::system_clock::time_point {
        if (!resolved_timestamp_) {
            resolved_timestamp_ = ylog::resolve(timestamp_);
        }
        return *resolved_timestamp_;
    }
    auto thread_id() const -> std::size_t { return thread_id_; }

private:
    // 拥有型消息用私有构造函数替换文本与来源；时间戳、已换算结果与生产者线程 id
    // 原样保留，不重新取时、不重新捕获线程 id。
    friend class detail::OwnedMessage;

    Message(const Message& base, std::string_view text, SourceLocation location)
        : level_(base.level_),
          logger_name_(base.logger_name_),
          location_(location),
          formatted_(text),
          timestamp_(base.timestamp_),
          resolved_timestamp_(base.resolved_timestamp_),
          thread_id_(base.thread_id_) {}

    Level level_;
    std::string_view logger_name_;
    SourceLocation location_;
    std::string_view formatted_;
    // 原始 TSC 或已经换算好的墙钟，由时钟模块决定。
    Timestamp timestamp_;
    // 首次 timestamp() 的换算结果；只用于避免同一消息被多个 sink / 字段重复换算。
    mutable std::optional<std::chrono::system_clock::time_point> resolved_timestamp_;
    std::size_t thread_id_;
};

namespace detail {

// 槽位与批次条目保留的文本容量上限。超过它的消息投递后不保留容量，
// 避免长时间运行时内存随最大消息放大；超过上限的消息仍允许逐条分配。
inline constexpr std::size_t max_retained_text_capacity{512};

// 队列里的消息：Message 只是视图，而文本必须活到工作线程投递，
// 因此队列持有 OwnedMessage——header 保存元信息，text 是唯一需要拥有的部分。
// header 里的 logger 名视图指向 logger 的常驻名字；组件在排空完成后才析构，
// 所以工作线程访问期间它始终有效。
//
// 文本缓冲在 staging、槽位与批次条目之间用 swap 传递：任何一方都不销毁
// 缓冲，稳态下生产者与消费者都不分配、不释放。header 里的 formatted_ 视图由
// view() 在交换之后重建，不保存指向自身成员的视图。
//
// 来源是例外：SourceLocation 显式构造时借用调用方的字符串，生产者可能先于 worker
// 销毁它们。此时 OwnedMessage 复制 file / function，投递时再接到副本上。
//
// 定义在 Message 所在分区，是为了用同一个私有构造函数重建视图而不扩大公开接口。
class OwnedMessage {
public:
    OwnedMessage() = default;

    // 生产者：文本已经写进 text_，这里接上 header 并复制临时来源。
    auto attach(Message header) -> void {
        auto location = header.location();
        header_.emplace(header);
        if (location.transient()) {
            if (!file_) {
                file_.emplace();
            }
            file_->assign(location.file());
            if (!function_) {
                function_.emplace();
            }
            function_->assign(location.function());
        } else {
            file_.reset();
            function_.reset();
        }
    }

    // 生产者：清空并交回可写缓冲，随后由 std::format_to 直接追加。
    auto begin() -> std::string& {
        text_.clear();
        return text_;
    }

    auto swap(OwnedMessage& other) noexcept -> void {
        header_.swap(other.header_);
        text_.swap(other.text_);
        file_.swap(other.file_);
        function_.swap(other.function_);
    }

    // 投递时的视图：文本指向 text_，来源指向本对象的副本（如有），其余元信息
    // （含生产者线程 id）原样带回。
    auto view() const -> Message {
        assert(header_);
        auto location = header_->location();
        if (file_ && function_) {
            // 副本随本对象存活；这里重新构造视图，不保存指向自身成员的 string_view。
            location = SourceLocation{std::string_view(*file_), header_->location().line(),
                                      std::string_view(*function_)};
        }
        return Message(*header_, text_, location);
    }

    // 丢弃/覆盖上报用：把文本移出去，丢失路径不再多拷一份。
    auto take_text() -> std::string {
        header_.reset();
        file_.reset();
        function_.reset();
        return std::move(text_);
    }

    // 投递完成后调用：超过保留上限的缓冲不留在批次条目里，避免内存随最大消息放大。
    // 调用方不得再读取本对象。
    auto shrink_if_large() -> void {
        if (text_.capacity() > max_retained_text_capacity) {
            std::string{}.swap(text_);
        }
    }

private:
    std::optional<Message> header_;
    std::string text_;
    // 仅当来源借用调用方存储时非空；为空时 view() 直接用 header_ 里的静态来源。
    std::optional<std::string> file_;
    std::optional<std::string> function_;
};

}  // namespace detail

}  // namespace ylog

// std::formatter 特化：让 Reflected<T> 可直接用于 std::format / println。
template <typename T>
struct std::formatter<ylog::Reflected<T>> {
    template <typename ParseContext>
    constexpr auto parse(ParseContext& context) {
        return context.begin();
    }

    template <typename FormatContext>
    auto format(const ylog::Reflected<T>& reflected, FormatContext& context) const {
        auto fields = ylog::to_tuple(reflected.value);
        return std::apply(
            [&context](auto&&... args) {
                return std::vformat_to(context.out(), ylog::detail::field_format_value<T>,
                                       std::make_format_args(args...));
            },
            fields);
    }
};
