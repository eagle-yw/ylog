export module ylog:logger.base;

import std;
import :level;
import :message;
import :formatter;
import :sink;
// 只经 enable / disable / dump 三个动作使用回溯环（协议写在 :backtrace 的头注释里）：
// 这条边是公开面到实现分区的最窄形状，别让它长回去。
import :backtrace;
import :clock.types;
import :clock;
import :detail.errors;
// FlushRequest 的 owner 是叶子分区 :flush：产出方（本分区）与消费方（:async.queue）
// 都只 import 它，队列因此不必再认识整个公开基类。
export import :flush;

namespace ylog {

// 一条消息触发的 flush 请求（`FlushRequest`）定义在 `ylog:flush`：触发规则的唯一定义点
// 是本类的 `flush_request()`，执行时机由投递路径决定，值本身与两个消费方平级。

// Logger 与 AsyncLogger 的公共面：名称、级别、创建期定型的 sink 集合、时钟与六个级别便捷方法。
// 派生类只保留差异部分（同步直写 / 异步入队），公开继承让这些成员直接长在派生类上。
//
// 它属于公开面（不是 detail）：接口的唯一声明点就在这里，调用方只 import ylog 即可看到
// 两个组件的完整成员表。实现仍然只有这一份；detail 命名空间不承载 Logger 基类。
// 公开成员不暴露实现类型（detail::SinkSet / detail::make_clock 仍不可命名）。
export template <typename Derived>
class BasicLogger {
public:
    auto name() const -> std::string_view { return name_; }
    auto level() const -> Level { return level_.load(std::memory_order_relaxed); }
    auto set_level(Level target) -> void { level_.store(target, std::memory_order_relaxed); }

    // 调用方的守门函数：跳过昂贵的参数构造与 std::format。
    auto should_log(Level msg_level) const -> bool {
        return msg_level >= level_.load(std::memory_order_relaxed);
    }

    // 逐 sink 的配置与查询接口。不交出可移动的 AnySink 视图：元素被移走后原槽位
    // 会在下一次写入解引用空 model_。pattern 查询返回快照，可跨线程使用。
    auto sink_count() const -> std::size_t { return sinks_.size(); }
    auto sink_pattern(std::size_t index) const -> std::string { return sinks_.pattern(index); }
    auto set_sink_pattern(std::size_t index, std::string_view pattern) -> void {
        sinks_.set_pattern(index, pattern);
    }
    // 逐 sink 的级别闸门：低于该级别的消息不进入这个 sink，logger 自身的 should_log
    // 仍然先守门。运行期可改，与写入并发安全（atomic + relaxed）。
    auto sink_level(std::size_t index) const -> Level { return sinks_.level(index); }
    auto set_sink_level(std::size_t index, Level level) -> void { sinks_.set_level(index, level); }
    // 逐 sink 的取时口径：与 pattern 同一条链路，改一个 sink 不影响另一个。
    auto sink_time_mode(std::size_t index) const -> TimeMode { return sinks_.time_mode(index); }
    auto set_sink_time_mode(std::size_t index, TimeMode mode) -> void {
        sinks_.set_time_mode(index, mode);
    }
    auto set_sink_formatter(std::size_t index, std::unique_ptr<Formatter> formatter) -> void {
        if (!formatter) {
            ylog::detail::errors::fail_config<std::invalid_argument>(
                "set_sink_formatter 需要一个非空的 formatter");
        }
        sinks_.set_formatter(index, std::move(formatter));
    }

    // flush 阈值：达到该级别的消息写出后主动 flush sink，默认 Off 表示从不触发。
    // 与 set_level 同属运行期可改的原子配置，热路径只做一次 relaxed 读。
    auto flush_on(Level target) -> void { flush_level_.store(target, std::memory_order_relaxed); }
    auto flush_level() const -> Level { return flush_level_.load(std::memory_order_relaxed); }

    // 「这条消息是否触发阈值」的唯一回答：基类给出请求值，投递路径决定何时执行。
    // 同步与异步因此不再各自折算一次阈值（旧实现一处内联比较、一处折成 bool）。
    auto flush_request(Level msg_level) const -> std::optional<FlushRequest> {
        if (msg_level < flush_level()) {
            return std::nullopt;
        }
        return FlushRequest{.level = msg_level};
    }

    // 回溯：把最近 capacity 条记录留成拥有型副本，dump_backtrace() 时按捕获顺序重放。
    //
    // 「写入点是 log() 内部、sink 写出之前」是它和 sink 级别的关系所在：被 sink 挡下的
    // 记录同样进环，级别与 pattern 只在 dump 时由各 sink 施加。未开启时热路径只多一次
    // 标志读（relaxed），不取锁、不分配。开启会丢弃既有条目；容量为 0 是配置错误。
    auto enable_backtrace(std::size_t capacity) -> void { backtrace_.enable(capacity); }
    auto disable_backtrace() -> void { backtrace_.disable(); }

    // 在调用线程同步写 sink：不进异步队列，因此与 flush 屏障无关，也不自己触发 flush。
    // 不清空环——重复 dump 得到同一批记录，直到被新的捕获覆盖或 disable_backtrace()。
    auto dump_backtrace() -> void {
        backtrace_.dump([this](const Message& message) { sinks_.write(message); });
    }

    // 为所有 sink 设置 pattern（扇出）。
    auto set_pattern(std::string_view pattern) -> void { sinks_.set_pattern(pattern); }

    // 为所有 sink 设置日期时间取时口径（扇出）。default 是本地时间，与既有输出一致。
    auto set_time_mode(TimeMode mode) -> void { sinks_.set_time_mode(mode); }

    // 给每个 sink 注入同一份 formatter 配置：逐 sink clone，之后各自独立演进。
    // 空入参先判：这是调用方违约，在唯一入口处拒绝。
    auto set_formatter(std::unique_ptr<Formatter> formatter) -> void {
        if (!formatter) {
            ylog::detail::errors::fail_config<std::invalid_argument>(
                "set_formatter 需要一个非空的 formatter");
        }
        sinks_.set_formatter(*formatter);
    }

    // 六个级别便捷方法的形状完全一致，只有级别不同：CRTP 调回派生类的 log()。
    template <typename... Args>
    auto trace(SourceLocation loc, std::format_string<Args...> fmt, Args&&... args) -> void {
        self().log(loc, Level::Trace, fmt, std::forward<Args>(args)...);
    }

    template <typename... Args>
    auto debug(SourceLocation loc, std::format_string<Args...> fmt, Args&&... args) -> void {
        self().log(loc, Level::Debug, fmt, std::forward<Args>(args)...);
    }

    template <typename... Args>
    auto info(SourceLocation loc, std::format_string<Args...> fmt, Args&&... args) -> void {
        self().log(loc, Level::Info, fmt, std::forward<Args>(args)...);
    }

    template <typename... Args>
    auto warning(SourceLocation loc, std::format_string<Args...> fmt, Args&&... args) -> void {
        self().log(loc, Level::Warning, fmt, std::forward<Args>(args)...);
    }

    template <typename... Args>
    auto error(SourceLocation loc, std::format_string<Args...> fmt, Args&&... args) -> void {
        self().log(loc, Level::Error, fmt, std::forward<Args>(args)...);
    }

    template <typename... Args>
    auto critical(SourceLocation loc, std::format_string<Args...> fmt, Args&&... args) -> void {
        self().log(loc, Level::Critical, fmt, std::forward<Args>(args)...);
    }

protected:
    // sink 集合在创建期定型：构造器之后再无增删接口，工作线程与配置期因此不必互斥。
    // 时钟同样是创建期定型：配置期校验 + 工厂创建都在这里完成，两条派生路径共用。
    BasicLogger(std::string name, Level level, std::vector<AnySink> sinks, ClockSpec clock)
        : name_(std::move(name)),
          level_(level),
          sinks_(std::move(sinks)),
          clock_(ylog::detail::make_clock(clock)) {}

    // 写入路径的入口：同步直写，或异步带失败回调。
    auto sink_set() -> detail::SinkSet& { return sinks_; }

    // 回溯的捕获点：两条 log() 在把消息交给 sink 之前各调一次，未开启时只有一次标志读。
    // 「先捕获、后写出」是这条接缝的全部约定，也是回溯能看到被 sink 级别挡下的记录的原因。
    auto record_backtrace(const Message& message) -> void {
        if (backtrace_.enabled()) {
            backtrace_.record(message);
        }
    }

    // 取时的来源，而不是取时结果：同步路径把时钟交给 Message，只有真正读时间戳的
    // formatter 才会触发一次读取；异步路径在生产者线程立即读一次（见 OwnedMessage）。
    // 时钟实现必须线程安全，且活过所有引用它的消息。
    auto current_clock() const -> TimestampClock* { return clock_.get(); }

private:
    auto self() -> Derived& { return static_cast<Derived&>(*this); }

    std::string name_;
    std::atomic<Level> level_;
    std::atomic<Level> flush_level_{Level::Off};
    detail::SinkSet sinks_;
    detail::backtrace_buffer backtrace_;
    std::unique_ptr<TimestampClock> clock_;
};

}  // namespace ylog
