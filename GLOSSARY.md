# Ylog

Ylog 是一个基于 C++26 模块构建的日志库。它把日志级别、消息、格式化与输出目的地组织成可组合的模块，供调用方通过稳定的接口记录日志。

## 语言

**Level**：日志的严重性等级，如 trace、debug、info、warning、error、critical。
_Avoid_: 严重度、日志等级

**Message**：一次日志记录的内容与其来源位置的结合体，是格式化与输出之间的传递单位。内容与 logger 名都是借用视图，只在同步投递期间有效；异步投递由内部拥有型消息保证文本存活，文本缓冲在 staging / 槽位 / 批次条目之间互换。取时是惰性的：同步路径只在 `timestamp()` 第一次被读取时才向 logger 的时钟要一份 `Timestamp`，换算结果同时缓存；异步路径在生产者线程取一次。
_Avoid_: 日志条目、LogEntry、record

**MessageFields**：一条记录的元信息聚合（`Level`、logger 名、`SourceLocation`、`Timestamp`、线程 id、MDC 快照），公开只读构造与访问。`Message` 与拥有型消息用它交换元信息，不参与文本所有权。
_Avoid_: 消息头、header、metadata

**MDC**：线程局部的映射诊断上下文。`ylog::mdc::put` / `get` / `get_context` / `clear` 维护当前线程的 `key:value` 集合，`snapshot()` 另外交出它的只读视图（见「MDC 快照」），按 key 升序渲染为 `k1:v1 k2:v2`（与 spdlog 的 `std::map` 同序）；空上下文不分配、不引用计数、不做原子操作。`%&` 输出它，且每条 `key:value` 各自参与 padding；`%+` 在上下文非空时插入 `[k1:v1 k2:v2] ` 段。三种渲染共用同一条 `key:value` 拼法，分隔符与 padding 各自决定。`clear()` 只清空当前线程，不影响已入队的消息。
_Avoid_: 诊断上下文、context map、MDC 容器

**MDC 快照**：一条 `Message` 在构造点捕获的 MDC 视图（`MdcSnapshot`），元素是 `MdcField` 给出的 `key` / `value` 借用视图；捕获入口是 `ylog::mdc::snapshot()`，随 `MessageFields` 公开只读交出。同步路径借用线程局部上下文，异步路径由拥有型消息复制副本，因此 worker 线程输出的是生产者上下文而不是自己的线程局部状态。
_Avoid_: 上下文副本、context 快照

**SourceLocation**：一条日志产生处的源文件、行号与函数信息。生命周期由两种构造形态表达：`stable()`（`std::source_location` 的静态存储，或拥有型消息里的副本）与 `borrowed()`（只活到 `log()` 返回，异步路径据此复制）；改来源的 setter 会把形态变为借用。
_Avoid_: 调用点、调用位置

**Sink**：日志条目的输出目的地；通过 `Sink` concept 约束，决定一条已格式化的消息送往何处。
_Avoid_: 输出器、handler、destination

**Sink Set**：一个 logger 在创建期定型的 sink 集合，由 `LoggerConfig` / `AsyncLoggerConfig` 的 `sinks` 字段给出，用 `make_sinks(AnySink{...})` 拼装。创建后不可增删，只能逐 sink 改 pattern 与级别；空集合是合法状态，语义是丢弃。结构不可变由类型保证（`AnySink` 不可移动赋值）。
_Avoid_: sink 列表、输出列表、sink 注册表

**Sink 级别**：单个 sink 的级别闸门（`AnySink::set_level`，公开入口 `set_sink_level(i, …)` / `sink_level(i)`），默认 `Trace` 即不过滤。低于它的消息不进入这个 sink，连格式化都不做，其它 sink 不受影响；logger 的 `should_log` 仍然先守门，因此一个 sink 的实际门槛是 logger 级别与 sink 级别中更高的那个。它是运行期可改配置（`std::atomic<Level>` + relaxed），与写入并发安全。
_Avoid_: sink 阈值、sink filter、每 sink 日志级别

**ColorMode**：Sink 对颜色的态度。`Never` 永不着色，`Always` 始终着色，`Automatic` 在配置期按输出是否连着终端定型为前两者之一。上色由 `AnySink` 执行，Sink 只用可选的 `color_mode()` 声明模式。
_Avoid_: 彩色输出、color scheme

**NullSink**：丢弃所有行的 Sink，无配置、无状态；用于基准测试，或临时关掉某个目的地。它是 Sink 协议可选部分（如 `flush()`）的验证点。
_Avoid_: 空 sink、noop sink

**OstreamSink**：把行写进调用方给定的任意 `std::ostream` 的 Sink。不拥有 stream，生命周期由调用方保证；颜色按 `ColorMode` 配置，非 `std::cout` / `std::cerr` 的输出一律按非终端定型。
_Avoid_: stream sink、stderr sink

**CallbackSink**：把格式化后的整行交给调用方函数的 Sink。级别与 logger 名需由 pattern 自带；回调在 AnySink 的锁下调用，因此不得重入同一个 logger。
_Avoid_: handler sink、lambda sink

**RingBufferStore**：环形缓冲的读句柄，与被写入的 Sink 分离，由调用方持有。容量在构造期固定，读取方可在任意线程。它只存行，不参与格式化，也不属于 Sink。
_Avoid_: ring buffer、日志缓存

**RingBufferSink**：把行写进调用方持有的 `RingBufferStore` 的 Sink。store 必须比使用它的 logger 活得久；它无 I/O，因此没有 `err_handler`。
_Avoid_: memory sink、ringbuffer

**Formatter**：将 `Message` 按模式转换为输出文本的规则。
_Avoid_: 格式器、layout、pattern engine

**ColorRange**：一次 `Formatter::format` 调用标出的上色区间，左闭右开；随返回值交出，空区间表示不着色。`AnySink` 在写出前按它在文本两侧插入 ANSI 序列。
_Avoid_: 颜色位置、高亮区间

**FieldFormat**：由聚合类型字段生成的格式串，供 Formatter 展开 Message。
_Avoid_: 字段模板、format_info

**TimeMode**：pattern 渲染日期时间 flag 的取时口径，`Local`（默认，`localtime`）与 `Utc`（`gmtime`）二选一。它只解释同一个时间戳，经 `Formatter::set_time_mode` 生效；公开配置面是 `set_time_mode`（扇出到每个 sink）、`set_sink_time_mode(i, …)` / `sink_time_mode(i)`（逐 sink），以及 `set_formatter` 的 clone（口径随复制传下去）。UTC 下 `%z` 固定输出 `+00:00`（与 spdlog 一致）。它不改变按日 sink 的日界——那里仍按本地零点切日。
_Avoid_: 时区设置、pattern_time_type、UTC 开关

**PatternFlag**：调用方注册的单个 pattern flag 处理器，实现 `PatternFlag` concept，把 Message 与共享的 `std::tm` 写入输出文本。
_Avoid_: 自定义 flag、flag handler、add_flag

**BasicLogger**：`Logger` 与 `AsyncLogger` 的公开共享基类（模板，CRTP），承载名称、级别、Sink Set、时钟与六个级别便捷方法。它在导出分区 `ylog:logger.base` 中，`import ylog` 即可看到两个组件的完整成员表；实现只有一份，派生类只保留写入路径的差异。
_Avoid_: LoggerBase、日志基类

**Logger**：调用方记录日志时面对的模块；它持有级别、模式与创建期定型的 Sink Set，并把记录交给 sink。
_Avoid_: 记录器实例、log object

**AsyncLogger**：把 Message 入队、由工作线程投递给 Sink 的 Logger。
_Avoid_: 异步记录器、async sink

**回溯**：`BasicLogger` 上的可选固定容量缓存，公开面是 `enable_backtrace(n)` / `disable_backtrace()` / `dump_backtrace()`。捕获点在 `log()` 内部、sink 写出之前：每条通过 logger 级别闸门的记录留一份拥有型副本（文本、来源字符串、MDC 快照、线程 id、时间戳），因此被 sink 级别挡下的记录同样进环。`dump_backtrace()` 在调用线程按捕获顺序把最近 n 条重放到 sink 集合——级别与 pattern 此时才由各 sink 施加，不经过异步队列，不触发 flush，也不清空环（重复 dump 得到同一批记录，直到被新捕获覆盖或关闭）。未开启时热路径只多一次标志读，不取锁、不分配。
_Avoid_: backtracer、环形日志缓冲、replay buffer

**诊断接缝**：公开面上只为测试与诊断存在的成员，不构成稳定接口，默认路径不读取：`Registry` 默认构造、`ManualPumpLogger`（异步组件的调用线程消费 adapter）、`pending_flush_requests()` 与 `diagnostics()`。生产代码不得依赖它们；新增同类成员必须先评审核准并在此登记。
_Avoid_: 测试接口、debug API、后门

**OverflowPolicy**：`AsyncLogger` 队列满时的处置方式，构造后不可变。`Block` 等待空位，`OverrunOldest` 覆盖最旧的一条，`DiscardNew` 丢弃新来的一条。
_Avoid_: 背压策略、丢弃模式

**ErrorHandler**：热路径失败的通知回调，形如 `std::function<void(std::string_view)>`；既是 `AsyncLogger` 的配置，也是各 Sink 配置结构体的 `err_handler`。入参是借用视图，只在调用期间有效。默认实现按 sink 各持一份约 1 秒的限频窗口。内置 sink 的 I/O 失败由 `detail::failure_reporter` 统一上报：构造期选定 `latch`（同一次故障只报一次，flush 或 reopen 成功后复位；写入成功只进了流缓冲，不算恢复）或 `every`（每次失败都报，频率交给 handler）。
_Avoid_: 错误回调、日志回调

**无锁环**：`AsyncLogger` 的队列实现。入队与出队各自 CAS 一个单调递增的位置计数器，位置本身就是消息序号；生产与消费的快路径不取互斥量，屏障/停止/等待另用一把锁。取代了早期「环形槽 + 惰性扩容」的存储形态。
_Avoid_: 无锁队列（会与其它无锁结构混淆）、lock-free queue

**槽位戳**：无锁环里每个槽位的 `sequence` 原子量，取值为 `2 * 位置`（可写）或 `2 * 位置 + 1`（已发布可读），出队后回写 `2 * (位置 + 容量)`。打包出一位是为了让 `queue_capacity == 1` 时「可写」与「已发布」仍可区分。
_Avoid_: 序号、seq

**准入**：生产者把一条消息交给队列的整个过程（`QueueBarrier::admit`），包括按 `OverflowPolicy` 等待空位、覆盖最旧或丢弃。它的耗时是交接成本的直接度量（诊断字段 `admit_ns`）。
_Avoid_: 入队（只描述成功的那一支）、enqueue

**Staging**：消息生产的共享前导，`ylog:staging` 定义生产端协议 `StagingSource`（`attach`）与两个消费面：`BorrowedStaging`（+ `view / reclaim`，同步路径）与 `OwnedStaging`（+ `owned`，异步路径，入队时与队列槽位互换缓冲）；`produce` 只要求 `WindowedStaging`（`window / grow / commit`）。两个 adapter 分别是借用线程局部 payload 与拥有线程局部 `OwnedMessage`，窗口协议本身由 `detail::owned_text` 实现一次。同一线程重入 `log()`（例如 formatter 或 `err_handler` 里再记一条）会覆盖同一块缓冲，因此不受支持；该契约只在 staging 模块陈述。`produce` 对超过初始窗口的消息会重跑一次 formatter，这条语义同时写在 `Logger::log` / `AsyncLogger::log` 的公开注释里。
_Avoid_: 临时字符串、临时缓冲、scratch buffer

**秒内稳定段**：pattern 编译时把连续的、输出只由 `std::tm` 决定的内置时间 flag 与字面量折叠成一个 `second_segment_formatter`；整秒渲染一次，同一秒内后续消息只追加缓存视图。缓存键是「整秒 + `TimeMode`」，因此切口径后同一秒也会重新渲染。`%e/%f/%F`（秒以下）、`%u/%i/%o/%O`（跨消息）、`%E`（不置位 `need_time`）、自定义 flag 与 `%^/%$` 不参与，并会打断连续段。`%+` 是单个 formatter，不经过该路径。
_Avoid_: 时间前缀缓存（会把 `%e` 误包含进去）、前缀快照

**Timestamp**：一次时间戳捕获。`tsc != 0` 时是待换算的原始硬件周期计数，`tsc == 0` 时 `value` 已是墙钟。两种形态让 TSC 与直接取时的时钟共用同一个传递类型。
_Avoid_: 时间戳结构、clock time

**TimestampClock**：所有时钟源实现的接口，只有一个 `now() -> Timestamp`；取时方式由 `LoggerConfig` / `AsyncLoggerConfig` 的 `clock`（`ClockSpec`）在创建期选定；`ClockSpec` 构造时校验「User 必须带源」。实现按类型分文件放在 `src/clock/`，由 `ylog::detail::make_clock` 创建。
_Avoid_: 时钟、time source、clock backend

**ClockSourceType**：选择时钟源的公开枚举：`Tsc`（默认，生产者只读 TSC）、`System`（直接 `system_clock::now()`）、`User`（`UserClockSource` 提供的纳秒时间戳）。`User` 必须同时给出时钟源，否则是配置期错误。
_Avoid_: 时钟模式、clock kind

**UserClockSource**：用户实现的时钟源接口，`now()` 返回 Unix 纪元以来的纳秒数；用于仿真测试、日志回放与需要伪造时间的场景。它的 `now()` 在生产者线程被调用，必须线程安全；`ClockSpec` 只借用源，源必须比使用它的 logger 活得久。
_Avoid_: 假时钟、mock clock

**TSC 时钟**：`ClockSourceType::Tsc` 的实现。生产者只 `capture()` 一次 `rdtsc`，全局 TSC → 墙钟映射在读取 `Message::timestamp()` 时换算；首次换算校准 2 ms，每 500 ms 用系统时钟重同步，无 invariant TSC 时回退 `std::chrono::system_clock`。
_Avoid_: rdtsc 时间、硬件时钟、TSC 时间戳

**Flush 屏障**：`flush()` 的处理屏障语义——它返回时，此前入队的消息都已交给 sink（排队期间被覆盖或丢弃的除外），且每个 Sink 的 `flush` 都已被调用；不保证 sink 写入成功，也不保证持久化。
_Avoid_: 同步点、flush 完成

**Flush 阈值**：`flush_on(Level)` 设定的级别，达到该级别的消息写出后由组件主动调用 sink 的 `flush`，默认 `Off`（从不触发）。「这条消息是否触发」只由 `BasicLogger::flush_request()` 回答并交出一个 `FlushRequest`；执行时机归投递路径：同步组件立即 flush，异步组件把请求交给队列冻结目标（序号点在入队时补上），生产者不等 flush 完成。
_Avoid_: 自动 flush、flush 间隔

**丢弃上报 / 覆盖上报**：非阻塞策略每丢掉一条消息就经 ErrorHandler 通知一次；组件不提供丢弃计数器。
_Avoid_: 丢弃统计、溢出次数

**Registry**：按名称管理 `Logger` 实例的集中位置，负责创建、接管、查找与移除；创建是 sink 集合的定型点。表项由 `shared_ptr` 持有，`create` / `get` 交出共享句柄；`adopt` 接管调用方已经构造好的同步 `Logger`，按对象自己的名字进表、不复制也不改写，异步组件不在其列（worker 生命周期与配置封板另议）。`drop` 只摘除表项，最后一个句柄释放时才析构。已占用的名字（含保留名 `default`）一律拒绝，创建与接管共用这一条后置条件。控制面（`set_level` / `set_pattern` / `flush_all`）经 `detail::logger_control` 对所有条目各走一圈，不再为同步 / 异步各写一份分支。
_Avoid_: 日志管理器、factory

**Default 槽位**：Registry 中名为 `default` 的常驻条目，由 `Registry::default_logger()` 独家懒创建，初始 Sink Set 就是一个 `StdoutSink`；不可摘除，自由函数经它落到槽位当前对象。`Registry::replace_default_logger()` 可替换或安装它：新句柄装进槽位、旧句柄交回调用方且不被销毁也不被改写，热路径经 Registry 内部一个原子指针缓存切到新对象（自由函数分区不再缓存引用）。Registry 不保活旧对象——所有权随交回的句柄回到调用方，替换前取到的裸引用有效期等于调用方握着旧句柄的时间。`default` 是**保留名**：它先于槽位创建生效，`create` / `create_async` / `adopt` 带这个名字都无条件拒绝且不留槽位，而 `contains("default")` 在首次使用前仍为 `false`。
_Avoid_: 全局 logger、根 logger、默认实例

**环境变量级别**：`ylog::load_env_levels(std::string_view var = "YLOG_LEVEL")` 是唯一从环境变量读级别的入口，格式 `name=level,name=level`（两侧空白不算内容，级别名大小写不敏感，同名项后者覆盖前者）。只在显式调用时读一次，Registry 构造不自动读取——时机归调用方，默认路径因此不变。非法项与未知级别跳过、汇总成一条经默认 ErrorHandler 上报（stderr，约每秒一条），未知 logger 名跳过，两者都不终止进程；合法项照常生效。`default` 与其它名字同等对待，槽位尚未创建时由它懒创建。
_Avoid_: 配置加载、env config、YLOG_LEVEL 开关
