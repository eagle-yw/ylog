module;

// assert 是宏，`import std;` 带不进来；owning view 的不变量要用它。
#include <cassert>

export module ylog:message;

import std;
import :level;
import :clock.types;
import :detail.platform;
// MessageFields 携带 MDC 快照，所以值类型要出现在本分区的接口上；但记录类型不该
// 顺带把 put / get / get_context / clear 那套线程局部设施塞给每个导入方——设施的名字
// 由 facade 的 :mdc 独家导出（见卡 #2）。
import :mdc;
export import :mdc.types;

namespace ylog {

namespace detail {

class OwnedMessage;

}  // namespace detail

// 源位置。默认构造即在调用点捕获位置，无需宏。
// 用法：logger.info({}, "msg {}", value) —— {} 触发默认构造捕获。
//
// 生命周期用两种构造形态表达，不是一个公开布尔：`std::source_location` 与 `stable()`
// 交出的字符串在消息投递期间保持有效，`borrowed()` 与 set_* 交出的字符串只借用到
// log() 返回。异步路径据此把借用来源复制进队列，工作线程因此不会读到悬垂字符串。
export class SourceLocation {
public:
    SourceLocation(std::source_location loc = std::source_location::current())
        : file_(loc.file_name()),
          line_(loc.line()),
          function_(loc.function_name()) {}

    // 稳定形态：字符串的生命周期不短于这条消息（静态存储，或拥有型消息里的副本）。
    // 无来源等价于 stable({}, 0, {})。
    static auto stable(std::string_view file, std::uint32_t line, std::string_view function)
        -> SourceLocation {
        auto location = SourceLocation{};
        location.file_ = file;
        location.line_ = line;
        location.function_ = function;
        return location;
    }

    // 借用形态：字符串只在本次 log() 调用期间有效，跨线程使用（AsyncLogger）时由
    // 队列复制。入参不能假定静态存储。
    static auto borrowed(std::string_view file, std::uint32_t line, std::string_view function)
        -> SourceLocation {
        auto location = stable(file, line, function);
        location.lifetime_ = lifetime::borrowed;
        return location;
    }

    auto file() const -> std::string_view { return file_; }
    auto line() const -> std::uint32_t { return line_; }
    auto function() const -> std::string_view { return function_; }

    // 修改来源字符串即变成借用：只能经 setter 改，所有权形态因此不会与字段脱节。
    auto set_file(std::string_view file) -> void {
        file_ = file;
        lifetime_ = lifetime::borrowed;
    }
    auto set_function(std::string_view function) -> void {
        function_ = function;
        lifetime_ = lifetime::borrowed;
    }
    // 行号不影响字符串生命周期。
    auto set_line(std::uint32_t line) -> void { line_ = line; }

    // 与 spdlog 的 source_loc::empty() 同义：无行号即视为无来源。
    auto empty() const -> bool { return line_ == 0 || file_.empty(); }

private:
    // 借用事实只服务拥有型消息的复制决策，不进入公开面。
    friend class detail::OwnedMessage;

    enum class lifetime {
        stable,
        borrowed,
    };

    auto is_borrowed() const -> bool { return lifetime_ == lifetime::borrowed; }

    std::string_view file_;
    std::uint32_t line_{0};
    std::string_view function_;
    lifetime lifetime_{lifetime::stable};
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

// 一次记录的元信息。公开聚合，供拥有型消息重建视图时原样带走；
// 字段都是捕获值或借用视图，不引入额外生命周期。
export struct MessageFields {
    Level level = Level::Info;
    std::string_view logger_name;
    // 默认是无来源：不能触发 SourceLocation 的默认构造，否则会捕获本文件的位置。
    SourceLocation location = SourceLocation::stable({}, 0, {});
    // 原始 TSC 或已经换算好的墙钟，由时钟模块决定。同步路径把取时推迟到
    // Message::timestamp()，此时这里可能是零值——读时间请走 timestamp()。
    Timestamp timestamp{};
    std::size_t thread_id{0};
    // 构造点的 MDC 快照。字段带默认值，旧的聚合构造点因此不必改动即可编译；
    // 空态不分配。同步路径借用线程局部上下文，异步路径由 detail::owned_mdc
    // 复制，视图与副本同生共死。
    MdcSnapshot mdc;
};

// 日志消息：一次记录的元信息与已格式化文本的结合体，是格式化与输出之间的传递单位。
//
// 非拥有视图：logger_name 指向 logger 的常驻名字；formatted 的存储由
// 调用方保证——同步路径是本次 write 期间的 payload 缓冲，异步路径是队列里的
// OwnedMessage 文本。同步路径因此不必为文本分配，异步投递由 detail::OwnedMessage
// 用自己的副本重建视图。
//
// 元信息以 MessageFields 公开：拥有型消息与测试可以构造完整记录，但文本与来源
// 仍是借用视图，只在本次投递期间有效。
//
// thread_id 与 MDC 快照都在构造点捕获：异步投递报告的是生产者线程与其上下文，
// 而不是 worker 线程投递时的线程局部状态。
// timestamp 的取时点由投递路径决定：异步路径在构造点取一次（消息可能晚于生产者
// 很久才投递）；同步路径只带时钟，第一次读 timestamp() 时才取，纯文本 pattern
// 因此一次都不读。两种形态的换算时机相同——读取时才把 TSC 变成墙钟并缓存。
export class Message {
public:
    // 完整记录：任何真实捕获都可以用它重建视图，不重新取时、不重新捕获线程 id。
    Message(MessageFields fields, std::string_view formatted)
        : fields_(fields),
          formatted_(formatted) {}

    // 生产者构造：timestamp 已取好（拥有型路径），或交给 lazy_clock 在第一次
    // 真正读取时取（同步路径，lazy_clock 非空）。时钟必须活过本条消息的投递：
    // 同步路径在同一次 log() 调用内消费完，拥有型消息不携带它。
    Message(Level level,
            std::string_view logger_name,
            SourceLocation location,
            std::string_view formatted,
            Timestamp timestamp,
            TimestampClock* lazy_clock = nullptr)
        : Message(MessageFields{.level = level,
                                .logger_name = logger_name,
                                .location = location,
                                .timestamp = timestamp,
                                .thread_id = ylog::detail::platform::thread_id(),
                                .mdc = ylog::mdc::snapshot()},
                  formatted,
                  lazy_clock) {}

    // 显式墙钟时间：固定时间用例与 pattern oracle 使用。
    Message(Level level,
            std::string_view logger_name,
            SourceLocation location,
            std::string_view formatted,
            std::chrono::system_clock::time_point timestamp)
        : Message(level, logger_name, location, formatted, Timestamp::from_wall_clock(timestamp)) {}

    // 元信息快照：拥有型消息据此重建视图。
    auto fields() const -> MessageFields { return fields_; }

    auto level() const -> Level { return fields_.level; }
    auto logger_name() const -> std::string_view { return fields_.logger_name; }
    // 按值返回：来源可能是拥有型消息里的副本，引用会诱使调用方保存。
    auto location() const -> SourceLocation { return fields_.location; }
    auto formatted() const -> std::string_view { return formatted_; }
    // 取时。带 lazy_clock 的消息（同步路径）在这里才读一次时钟：纯文本 pattern
    // 永不读它，于是不必为没人要的时间戳付 TSC 读数。TSC 形态只在第一次读取时
    // 换算，之后复用（multiple sinks / 多个时间字段）。
    // Message 是单次投递视图，不要在多个线程同时调用 timestamp()。
    auto timestamp() const -> std::chrono::system_clock::time_point {
        if (!resolved_timestamp_) {
            resolved_timestamp_ =
                ylog::resolve(lazy_clock_ != nullptr ? lazy_clock_->now() : fields_.timestamp);
        }
        return *resolved_timestamp_;
    }
    auto thread_id() const -> std::size_t { return fields_.thread_id; }
    // 构造点的 MDC 快照；空上下文返回默认构造。按值返回，理由同 location()。
    auto mdc_snapshot() const -> MdcSnapshot { return fields_.mdc; }

private:
    Message(MessageFields fields, std::string_view formatted, TimestampClock* lazy_clock)
        : fields_(fields),
          formatted_(formatted),
          lazy_clock_(lazy_clock) {}

    MessageFields fields_;
    std::string_view formatted_;
    // 非空表示时间戳尚未取：第一次 timestamp() 才向它要一份。
    TimestampClock* lazy_clock_{nullptr};
    // 首次 timestamp() 的换算结果；只用于避免同一消息被多个 sink / 字段重复换算。
    mutable std::optional<std::chrono::system_clock::time_point> resolved_timestamp_;
};

namespace detail {

// 槽位与批次条目保留的文本容量上限。超过它的消息投递后不保留容量，
// 避免长时间运行时内存随最大消息放大；超过上限的消息仍允许逐条分配。
inline constexpr std::size_t max_retained_text_capacity{512};

// 同步 payload 的初始写入窗口：覆盖常见日志行；更长的消息按需扩容并留在容量里。
// 它与 OwnedMessage 的窗口是同一个规则，因此和 owned_text 放在一起，
// 不再由 staging 定义、却由拥有型消息使用。
inline constexpr auto min_payload_window = std::size_t{256};

// 窗口化文本的唯一拥有者：缓冲与「本次已提交长度」是同一个值。
// 旧实现把这套协议写了两遍（borrowed_staging::used_ 与 OwnedMessage::text_length_），
// 有效长度是缓冲旁边的兄弟字段，view / take / shrink / swap 四处都必须记得它——
// 漏一处，填充字节就变成消息正文。现在窗口三动作与取走/收缩/交换只实现一次，
// 同步路径（借用线程局部实例）与异步路径（节点自带实例）共用同一个类型。
class owned_text {
public:
    owned_text() = default;
    owned_text(const owned_text&) = delete ("窗口化文本独占缓冲，不可拷贝");
    auto operator=(const owned_text&) -> owned_text& = delete ("窗口化文本独占缓冲，不可拷贝赋值");
    owned_text(owned_text&&) noexcept = default;
    auto operator=(owned_text&&) noexcept -> owned_text& = default;
    ~owned_text() = default;

    // 窗口写入：size 常驻等于容量（只有容量增长时零填充一次），稳态每条不填充。
    auto window(std::size_t minimum) -> std::span<char> {
        if (buffer_.capacity() < minimum) {
            buffer_.reserve(minimum);
        }
        if (buffer_.size() != buffer_.capacity()) {
            buffer_.resize(buffer_.capacity());
        }
        return {buffer_.data(), buffer_.size()};
    }

    // 第一条超过窗口的消息：扩到所需长度并交出新的窗口。
    auto grow(std::size_t needed) -> std::span<char> {
        buffer_.resize(needed);
        return {buffer_.data(), buffer_.size()};
    }

    // 记录本次消息的有效长度；缓冲区本身仍是写入窗口。
    auto commit(std::size_t used) -> void {
        assert(used <= buffer_.size());
        committed_ = used;
    }

    auto view() const -> std::string_view {
        assert(committed_ <= buffer_.size());
        return {buffer_.data(), committed_};
    }

    // 丢弃/覆盖上报用：把文本移出去，丢失路径不再多拷一份。
    // 拥有型路径专用；借用实例（线程局部缓冲）不调用它。
    auto take() -> std::string {
        buffer_.resize(committed_);
        committed_ = 0;
        return std::move(buffer_);
    }

    // 投递完成后调用：超过保留上限的缓冲不留在节点里，避免内存随最大消息放大。
    auto shrink_if_large() -> void {
        if (buffer_.capacity() > max_retained_text_capacity) {
            std::string{}.swap(buffer_);
            committed_ = 0;
        }
    }

    auto swap(owned_text& other) noexcept -> void {
        buffer_.swap(other.buffer_);
        std::swap(committed_, other.committed_);
    }

private:
    std::string buffer_;
    std::size_t committed_{0};  // 有效长度；buffer_ 的 size 是常驻写入窗口
};

// 拥有型 MDC 快照：字段副本与指向副本的视图成对保存。
// 视图在副本全部就位之后一次性重建（复制会让指向旧缓冲的视图悬垂），swap 时
// 副本与视图一起交换，因此视图始终指向本对象持有的那份副本。
// 空上下文只把 optional 复位，不持有任何容量之外的资源。
class owned_mdc {
public:
    owned_mdc() = default;
    owned_mdc(const owned_mdc&) = delete ("MDC 快照独占副本，不可拷贝");
    auto operator=(const owned_mdc&) -> owned_mdc& = delete ("MDC 快照独占副本，不可拷贝赋值");
    owned_mdc(owned_mdc&&) noexcept = default;
    auto operator=(owned_mdc&&) noexcept -> owned_mdc& = default;
    ~owned_mdc() = default;

    // 生产者构造点调用：空快照只复位，不分配。
    auto assign(const MdcSnapshot& snapshot) -> void {
        if (snapshot.empty()) {
            reset();
            return;
        }
        if (!fields_) {
            fields_.emplace();
        }
        fields_->clear();
        for (const auto& field : snapshot.fields()) {
            fields_->emplace_back(std::string{field.key}, std::string{field.value});
        }
        // 副本已稳定，这里重建的视图在本对象存活期间不再失效。
        views_.clear();
        views_.reserve(fields_->size());
        for (const auto& [key, value] : *fields_) {
            views_.push_back(MdcField{key, value});
        }
    }

    auto view() const -> MdcSnapshot { return MdcSnapshot{views_}; }

    auto swap(owned_mdc& other) noexcept -> void {
        fields_.swap(other.fields_);
        views_.swap(other.views_);
    }

    auto reset() -> void {
        fields_.reset();
        views_.clear();
    }

private:
    std::optional<std::vector<std::pair<std::string, std::string>>> fields_;
    std::vector<MdcField> views_;
};

// 队列里的消息：Message 只是视图，而文本必须活到工作线程投递，
// 因此队列持有 OwnedMessage——fields 保存元信息，owned_text 是唯一需要拥有的部分。
// fields 里的 logger 名视图指向 logger 的常驻名字；组件在排空完成后才析构，
// 所以工作线程访问期间它始终有效。
//
// 文本缓冲在 staging、槽位与批次条目之间用 swap 传递：任何一方都不销毁
// 缓冲，稳态下生产者与消费者都不分配、不释放。formatted 视图由 view() 在交换
// 之后重建，不保存指向自身成员的视图。
//
// 来源是例外：借用形态的 SourceLocation 指向调用方的字符串，生产者可能先于 worker
// 销毁它们。此时 OwnedMessage 复制 file / function，投递时再接到副本上。
class OwnedMessage {
public:
    OwnedMessage() = default;

    // 生产者：文本已经写进 text_，这里接上元信息并复制借用来源与 MDC 快照。
    // 直接就地构造 fields，省掉「先构造 Message 再整体拷一次」的中间副本。
    // 时间戳在生产者线程取一次：异步消息可能晚于生产者很久才投递，取时点必须在
    // 入队之前，这条理由也正是同步路径可以惰性取时的原因。
    // MDC 同理：worker 线程的线程局部上下文与生产者无关，必须在这里复制。
    auto attach(Level level,
                std::string_view logger_name,
                const SourceLocation& location,
                TimestampClock& clock) -> void {
        mdc_.assign(ylog::mdc::snapshot());
        fields_.emplace(MessageFields{.level = level,
                                      .logger_name = logger_name,
                                      .location = location,
                                      .timestamp = clock.now(),
                                      .thread_id = ylog::detail::platform::thread_id(),
                                      .mdc = mdc_.view()});
        if (location.is_borrowed()) {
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

    // 从一条 Message 视图复制出拥有型副本（回溯条目用）。与 attach() 的区别是来源：
    // 那里是「生产者刚写完文本」，这里是「已经有一条消息，要留一份活得比它久的副本」。
    // 因此来源字符串无条件复制——覆盖型来源的「稳定」只对原消息的投递期成立，副本的
    // 生命周期与它无关。取时也在复制点完成：副本可能晚于来源携带的惰性时钟被读取。
    auto assign(const Message& message) -> void {
        auto text = message.formatted();
        auto window = text_.window(text.size());
        std::memcpy(window.data(), text.data(), text.size());
        text_.commit(text.size());

        mdc_.assign(message.mdc_snapshot());

        // 两个副本都置为「已就位」，view() 才会按本对象持有的字符串重建来源；
        // 空字符串同样如此，否则会退回借用原消息的视图。
        if (!file_) {
            file_.emplace();
        }
        file_->assign(message.location().file());
        if (!function_) {
            function_.emplace();
        }
        function_->assign(message.location().function());

        fields_.emplace(message.fields());
        fields_->location = SourceLocation::stable(
            std::string_view(*file_), fields_->location.line(), std::string_view(*function_));
        fields_->mdc = mdc_.view();
        fields_->timestamp = Timestamp::from_wall_clock(message.timestamp());
    }

    auto window(std::size_t minimum) -> std::span<char> { return text_.window(minimum); }
    auto grow(std::size_t needed) -> std::span<char> { return text_.grow(needed); }
    auto commit(std::size_t used) -> void { text_.commit(used); }

    auto swap(OwnedMessage& other) noexcept -> void {
        fields_.swap(other.fields_);
        text_.swap(other.text_);
        mdc_.swap(other.mdc_);
        file_.swap(other.file_);
        function_.swap(other.function_);
    }

    // 投递时的视图：文本指向 text_ 的有效长度，来源与 MDC 指向本对象的副本（如有），
    // 其余元信息（含生产者线程 id）原样带回。无借用来源时直接借 fields_ 构造，只拷贝一次。
    auto view() const -> Message {
        assert(fields_);
        if (!file_ || !function_) {
            return Message(*fields_, text_.view());
        }
        // 副本随本对象存活，因此这里交出的是稳定形态，不再自称借用；
        // 不保存指向自身成员的 string_view。
        auto fields = *fields_;
        fields.location = SourceLocation::stable(std::string_view(*file_), fields.location.line(),
                                                 std::string_view(*function_));
        return Message(fields, text_.view());
    }

    // 丢弃/覆盖上报用。
    auto take_text() -> std::string {
        fields_.reset();
        mdc_.reset();
        file_.reset();
        function_.reset();
        return text_.take();
    }

    // 投递完成后调用：超过保留上限的缓冲不留在批次条目里。
    // 调用方不得再读取本对象。
    auto shrink_if_large() -> void { text_.shrink_if_large(); }

private:
    // MDC 副本先于 fields_ 声明：fields_ 里的快照视图指向它的 views_。
    owned_mdc mdc_;
    std::optional<MessageFields> fields_;
    owned_text text_;
    // 仅当来源借用调用方存储时非空；为空时 view() 直接用 fields 里的稳定来源。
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
