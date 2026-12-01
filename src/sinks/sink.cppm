export module ylog:sink;

import std;
import :level;
import :message;
import :formatter;
import :detail.errors;

namespace ylog {

// Sink 概念：底层输出器只需写字符串。格式化由 AnySink 持有的 formatter 负责。
// 契约：line 是借用视图，只在 write 调用期间有效，实现不得保存。
export template <typename T>
concept Sink = requires(T& sink, std::string_view line) {
    { sink.write(line) } -> std::same_as<void>;
};

// 热路径失败的上报接口：入参是借用视图，只在调用期间有效（见 GLOSSARY）。
// 它是 sink 配置结构体的共同单元，因此落在 sink 层；`AsyncLoggerConfig` 也复用它。
export using ErrorHandler = std::function<void(std::string_view)>;

// 颜色是 sink 的配置而不是 sink 的种类。上色动作由 AnySink 执行（只有 formatter 知道
// 颜色区间，sink 只拿到一行字符串），sink 侧用可选协议 color_mode() 声明自己的意愿。
export enum class ColorMode {
    Never,
    Automatic,
    Always,
};

// 丢弃所有行。无配置、无状态：用于基准测试，或临时关掉某个目的地。
// 不提供 flush()，顺带验证 Sink 协议的可选部分。
export class NullSink {
public:
    auto write(std::string_view) -> void {}
};

namespace detail {

// Sink 的可选能力只在一处探测：Model<T> 读 traits，不再各自写 requires。
template <Sink T>
struct sink_traits {
    static constexpr bool has_flush = requires(T& sink) { sink.flush(); };
    static constexpr bool has_color = requires(const T& sink) { sink.color_mode(); };
};

// 每条日志落到本线程的暂存缓冲：AnySink 的格式化也在锁内完成，无法复用 sink 内的
// 共享缓冲；按线程复用，避免每条日志一次分配。
// 注意：自定义 flag 处理器不得在同一条消息的格式化过程中再次记录日志，
// 否则会覆盖本缓冲（重入不受支持）。
inline auto scratch_buffer() -> std::string& {
    thread_local std::string buffer;
    return buffer;
}

// 级别 → 前景色。区间本身由 `%^`/`%$` 决定，级别只决定用什么颜色包住它。
inline auto ansi_prefix(Level level) -> std::string_view {
    switch (level) {
        case Level::Trace:
            return "\x1b[90m";
        case Level::Debug:
            return "\x1b[36m";
        case Level::Info:
            return "\x1b[32m";
        case Level::Warning:
            return "\x1b[33m";
        case Level::Error:
            return "\x1b[31m";
        case Level::Critical:
            return "\x1b[1;31m";
        case Level::Off:
            break;
    }
    return {};
}

inline constexpr std::string_view ansi_reset{"\x1b[0m"};

// 在 [start, end) 两端插入转义序列。区间倒置或越界时宁可不写字节，也不产出半截转义。
// 就地插入：整行已经在 scratch 里，不需要为它再复制一份。
inline auto apply_color(std::string& line, Level level, ColorRange range) -> void {
    auto [start, end] = range;
    auto prefix = ansi_prefix(level);
    if (prefix.empty() || start >= end || end > line.size()) {
        return;
    }
    line.insert(end, ansi_reset);
    line.insert(start, prefix);
}

}  // namespace detail

// 类型擦除 sink，持有独立 formatter。
// 每个 AnySink 可有不同 pattern（spdlog 的"formatter 归属 sink"设计）。
//
// 并发契约（每 sink 单锁）：mutex_ 同时保护 formatter 实例、配置变更（set_pattern /
// set_formatter）与底层输出设备。write() 在锁内完成「格式化 → 上色 → 写出」。
// 级别闸门是唯一的例外：它先于取锁判定，配置为 std::atomic<Level>（见 set_level）。
//
// 单锁意味着某线程等 I/O 时其他线程不能并行格式化，这是有意识的取舍：
// PatternFormatter 缓存 tm，且自定义 flag 处理器按契约有状态（format 非 const），
// 同一个 formatter 实例本来就不能被多线程同时 format；而一次锁的往返在干净环境
// 实测约 10 ns（见 specs/any-sink-single-lock.md）。
export class AnySink {
public:
    template <Sink T>
    explicit AnySink(T&& sink,
                     std::unique_ptr<Formatter> formatter = std::make_unique<PatternFormatter>())
        : model_(std::make_unique<Model<std::remove_cvref_t<T>>>(std::forward<T>(sink))),
          formatter_(std::move(formatter)),
          color_mode_(model_->color_mode()) {
        // 空 formatter 会让 write / pattern 空解引用；与 set_formatter 一样在入口拒绝。
        if (!formatter_) {
            ylog::detail::errors::fail_config<std::invalid_argument>(
                "AnySink requires a non-null formatter");
        }
    }

    // 一处构造 + 一个模式：取代过去 append_sink(sink, pattern) 的写法。
    template <Sink T>
    AnySink(T&& sink, std::string_view pattern)
        : AnySink(std::forward<T>(sink), std::make_unique<PatternFormatter>(pattern)) {}

    AnySink(const AnySink&) = delete ("sink 集合在创建期定型，AnySink 不可拷贝");
    auto operator=(const AnySink&)
        -> AnySink& = delete ("sink 集合在创建期定型，AnySink 不可拷贝赋值");

    // 移动只在配置期发生（构造 sink 集合时 vector 扩容），锁不参与移动。
    // 级别是元素配置，随元素一起搬走；atomic 不可移动，按值搬运。
    AnySink(AnySink&& other) noexcept
        : model_(std::move(other.model_)),
          formatter_(std::move(other.formatter_)),
          color_mode_(other.color_mode_),
          level_(other.level()) {}

    // 不提供移动赋值：sink 集合在创建期定型，结构不可变由类型保证，
    // 而不是靠调用方自觉不替换元素。
    auto operator=(AnySink&& other) noexcept
        -> AnySink& = delete ("sink 集合结构不可变由类型保证，不提供移动赋值");

    ~AnySink() = default;

    // 格式化、上色与写出在同一次临界区内：锁外的并发格式化不再存在。
    auto write(const Message& message) -> void {
        // 每 sink 的级别闸门先于格式化：被过滤的消息不取锁、不格式化、不分配。
        // 与 logger 的 should_log 同属运行期可改配置，热路径只做一次 relaxed 读。
        if (message.level() < level()) {
            return;
        }
        auto& scratch = detail::scratch_buffer();
        scratch.clear();
        std::lock_guard lock(mutex_);
        // 文本与颜色区间由同一次 format 交出，不需要第二次调用。
        auto range = formatter_->format(message, scratch);
        // 上色在这里：formatter 只交出区间，sink 只收一行字符串。
        if (color_mode_ != ColorMode::Never) {
            detail::apply_color(scratch, message.level(), range);
        }
        model_->write(scratch);
    }

    auto flush() -> void {
        std::lock_guard lock(mutex_);
        model_->flush();
    }

    auto set_pattern(std::string_view pattern) -> void {
        std::lock_guard lock(mutex_);
        formatter_->set_pattern(pattern);
    }

    // 取时口径与 pattern 同属 formatter 配置：与 write 共用把锁，切换不会撕裂一次格式化。
    auto set_time_mode(TimeMode mode) -> void {
        std::lock_guard lock(mutex_);
        formatter_->set_time_mode(mode);
    }

    auto time_mode() const -> TimeMode {
        std::lock_guard lock(mutex_);
        return formatter_->time_mode();
    }

    // 空 formatter 会让 write / pattern 空解引用，因此在唯一入口处就拒绝。
    auto set_formatter(std::unique_ptr<Formatter> formatter) -> void {
        if (!formatter) {
            ylog::detail::errors::fail_config<std::invalid_argument>(
                "set_formatter requires a formatter");
        }
        std::lock_guard lock(mutex_);
        formatter_ = std::move(formatter);
    }

    // 返回快照：字符串在锁内复制，调用方拿到的副本不会因并发的 set_pattern 失效。
    auto pattern() const -> std::string {
        std::lock_guard lock(mutex_);
        return std::string(formatter_->pattern());
    }

    // 底层 sink 声明的颜色模式；没有声明该协议的 sink 视为永不着色。
    // 颜色模式在 sink 构造期定型（Automatic 已解析成 Never/Always），热路径只读缓存。
    auto color_mode() const -> ColorMode { return color_mode_; }

    // 每 sink 的级别闸门：低于该级别的消息不写入这个 sink，其它 sink 不受影响。
    // 默认 Trace 表示不过滤，因此既有配置的行为不变。它与 logger 的级别是两把独立的
    // 闸门：logger 的 should_log 先守门，这里只决定这条消息要不要进某个 sink。
    // 配置期与热路径并发：atomic + relaxed，与 BasicLogger::level_ 同口径。
    auto level() const -> Level { return level_.load(std::memory_order_relaxed); }
    auto set_level(Level target) -> void { level_.store(target, std::memory_order_relaxed); }

private:
    struct Concept {
        virtual ~Concept() = default;
        virtual auto write(std::string_view) -> void = 0;
        virtual auto flush() -> void = 0;
        virtual auto color_mode() const -> ColorMode = 0;
    };

    template <Sink T>
    struct Model final : Concept {
        explicit Model(T sink) : sink_(std::move(sink)) {}
        auto write(std::string_view line) -> void override { sink_.write(line); }
        auto flush() -> void override {
            if constexpr (detail::sink_traits<T>::has_flush) {
                sink_.flush();
            }
        }
        auto color_mode() const -> ColorMode override {
            if constexpr (detail::sink_traits<T>::has_color) {
                return sink_.color_mode();
            } else {
                return ColorMode::Never;
            }
        }
        T sink_;
    };

    std::unique_ptr<Concept> model_;
    std::unique_ptr<Formatter> formatter_;
    ColorMode color_mode_;                    // 构造期定型，write 热路径不再做虚调用
    std::atomic<Level> level_{Level::Trace};  // 不进锁：与配置变更并发，只做 relaxed 读写
    mutable std::mutex mutex_;
};

namespace detail {

// sink 扇出集合：Logger 与 AsyncLogger 共用。
//
// 单锁与 formatter 归属都在 AnySink 里，这里只负责「按顺序对每个
// sink 做一次动作」。同步路径让异常照常外传；异步路径用带回调的重载把失败收敛成上报。
//
// 存储是两个等长向量：sinks_ 必须是 AnySink 的连续数组（下标接口按索引直接访问元素），
// 所以失败状态不能和它挤在同一个元素里。两者只在构造期一起定型。
class SinkSet {
public:
    // 集合在创建期定型：构造后不再增删，只有元素可配置。
    explicit SinkSet(std::vector<AnySink> sinks)
        : sinks_(std::move(sinks)),
          failing_(sinks_.size()) {}

    // 结构不可变、元素可配置。不交出可移动的 AnySink 视图：移动构造会把元素搬空，
    // 让后续写入解引用空 model_。逐 sink 的配置只经下标接口。
    auto size() const -> std::size_t { return sinks_.size(); }

    // pattern 快照，可在任意线程查询。
    auto pattern(std::size_t index) const -> std::string { return at(index).pattern(); }

    // 为所有 sink 设置 pattern（扇出）。
    auto set_pattern(std::string_view pattern) -> void {
        for (auto& sink : sinks_) {
            sink.set_pattern(pattern);
        }
    }

    // 单个 sink 的 pattern / formatter 配置。
    auto set_pattern(std::size_t index, std::string_view pattern) -> void {
        at(index).set_pattern(pattern);
    }

    // 为所有 sink 设置取时口径（扇出），以及逐 sink 的取时口径。
    auto set_time_mode(TimeMode mode) -> void {
        for (auto& sink : sinks_) {
            sink.set_time_mode(mode);
        }
    }

    auto set_time_mode(std::size_t index, TimeMode mode) -> void { at(index).set_time_mode(mode); }

    auto time_mode(std::size_t index) const -> TimeMode { return at(index).time_mode(); }

    auto set_formatter(std::size_t index, std::unique_ptr<Formatter> formatter) -> void {
        at(index).set_formatter(std::move(formatter));
    }

    // formatter 归属 sink：每个 sink 拿独立 clone，改一个不影响另一个。
    auto set_formatter(const Formatter& prototype) -> void {
        for (auto& sink : sinks_) {
            sink.set_formatter(prototype.clone());
        }
    }

    // 逐 sink 的级别闸门：闸门本身落在 AnySink 上，这里只做下标访问与越界报告。
    auto set_level(std::size_t index, Level level) -> void { at(index).set_level(level); }

    auto level(std::size_t index) const -> Level { return at(index).level(); }

    // 同步路径：异常照常向外传播，行为与内联循环一致。
    auto write(const Message& message) -> void {
        for (auto& sink : sinks_) {
            sink.write(message);
        }
    }

    // 异步路径：单个 sink 失败只回调一次并跳过，不影响其它 sink。
    // 连续失败只上报一次，该 sink 下一次写成功即复位。
    //
    // 成败只看 guard_call 的返回值：诊断文本是描述，不是状态。按文本判定会把
    // 抛 std::runtime_error("") 的适配器当成成功，既不上报又复位失败锁存。
    template <typename OnFailure>
    auto write(const Message& message, OnFailure&& on_failure) -> void {
        // sinks_ 与 failing_ 等长且同序，逐项配对：前者负责写，后者负责「连续失败只报一次」。
        for (auto&& [sink, failing] : std::views::zip(sinks_, failing_)) {
            auto failure = std::string{};
            auto delivered = ylog::detail::errors::guard_call(
                [&sink, &message] { sink.write(message); },
                [&failure](std::string_view why) { failure = std::string(why); });
            if (delivered) {
                failing.reset();
                continue;
            }
            if (!failing.enter_failure()) {
                continue;
            }
            std::invoke(on_failure, std::string_view(failure));
        }
    }

    auto flush() -> void {
        for (auto& sink : sinks_) {
            sink.flush();
        }
    }

    // flush 失败每次都回调：只有显式 flush 才走到这里，频率由调用方控制。
    // 它不参与失败锁存，所以只看文本（保证非空）而不需要成败标志。
    template <typename OnFailure>
    auto flush(OnFailure&& on_failure) -> void {
        for (auto& sink : sinks_) {
            ylog::detail::errors::guard_call([&sink] { sink.flush(); }, on_failure);
        }
    }

private:
    // 下标入口：越界是调用方违约，与其它配置错误一样在入口报告。
    auto at(std::size_t index) -> AnySink& {
        if (index >= sinks_.size()) {
            ylog::detail::errors::fail_config<std::invalid_argument>(
                std::format("sink 下标越界: {}（共 {} 个）", index, sinks_.size()));
        }
        return sinks_[index];
    }

    auto at(std::size_t index) const -> const AnySink& {
        if (index >= sinks_.size()) {
            ylog::detail::errors::fail_config<std::invalid_argument>(
                std::format("sink 下标越界: {}（共 {} 个）", index, sinks_.size()));
        }
        return sinks_[index];
    }

    std::vector<AnySink> sinks_;
    std::vector<ylog::detail::errors::failure_latch>
        failing_;  // 与 sinks_ 等长，逐 sink 的上报锁存
};

}  // namespace detail

// 构造 sink 集合的唯一入口：AnySink 不可拷贝，花括号初始化式无法直接用于 vector。
// 零 sink 不必经它：省略 sinks 字段即可（默认空）。
export template <typename... Rest>
auto make_sinks(AnySink first, Rest... rest) -> std::vector<AnySink> {
    static_assert((std::same_as<Rest, AnySink> && ...), "make_sinks 只接受 AnySink");
    auto sinks = std::vector<AnySink>{};
    sinks.reserve(1 + sizeof...(rest));
    sinks.push_back(std::move(first));
    (sinks.push_back(std::move(rest)), ...);
    return sinks;
}

}  // namespace ylog
