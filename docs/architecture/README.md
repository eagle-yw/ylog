# Ylog 架构设计

本文面向维护者与集成方，描述 Ylog 的模块边界、运行时结构、并发模型与不变量。图使用
Mermaid，GitHub 可直接渲染。

配套文档：

- [数据流时序图](data-flow.md)：同步日志、异步入队/投递、flush 屏障、stop 排空、Registry
  懒创建、文件轮转与按日轮转。
- [流程图](flowcharts.md)：日志入口判定、溢出策略、worker 调度、失败上报与颜色决策。

## 1. 设计基线

| 决策 | 含义 | 依据 |
| --- | --- | --- |
| 单一模块入口 | 调用方只 `import ylog;`，内部按 partition 拆分 | [ylog.cppm](../../src/ylog.cppm) |
| Sink 是唯一输出目的地接缝 | `Sink` concept 只要求 `write(std::string_view)`；`flush` / `color_mode` 由 `detail::sink_traits` 统一探测；内置 sink 的 I/O 失败（含轮转策略的设备动作）由 `failure_reporter` 按 latch / every 策略上报 | [sink.cppm](../../src/sinks/sink.cppm) |
| sink 集合创建期定型 | 构造后不可增删，只能逐 sink 改 pattern / 级别 / formatter；空集合合法，语义是丢弃 | [registry.cppm](../../src/registry.cppm) |
| `Message` 是非拥有视图 | 同步路径借用 thread_local payload；异步路径由队列中的 `OwnedMessage` 拥有文本；元信息以公开聚合 `MessageFields` 交换 | [message.cppm](../../src/message.cppm) |
| 窗口化文本只有一个拥有者 | `detail::owned_text` 同时持有缓冲与「本次已提交长度」，两条路径共用；`SourceLocation` 用 `stable()` / `borrowed()` 两种构造形态表达生命周期 | [message.cppm](../../src/message.cppm) |
| MDC 快照在构造点捕获 | `MessageFields::mdc` 是视图：同步路径借用线程局部上下文，异步路径由 `detail::owned_mdc` 复制副本；空上下文不分配、不引用计数，`%&` 因此打印生产者上下文 | [mdc.cppm](../../src/mdc.cppm) |
| 异步是独立组件 | `AsyncLogger` 不实现 `Sink`，每个实例独占一个工作线程与有界队列 | [async.cppm](../../src/async.cppm) |
| Registry 持有共享句柄 | `create`/`get` 交出 `shared_ptr`，`adopt` 接管调用方已构造的同步 `Logger`；`drop` 只摘除表项，最后一个句柄释放时才析构（异步组件此时排空） | [registry.cppm](../../src/registry.cppm) |
| 默认 logger 是 Registry 槽位 | `default` 保留、懒创建、常驻；初始集合恰好一个 `StdoutSink` | [registry.cppm](../../src/registry.cppm) |
| 环境变量级别是显式入口 | `load_env_levels()` 只在调用时读一次 `name=level` 列表；不自动读取，非法项与未知名字跳过并限频上报，不终止进程。解析（`parse_level_overrides`，纯函数）在 `:config`，读环境与应用在 `:logging` | [config.cppm](../../src/config.cppm) · [logging.cppm](../../src/logging.cppm) |

## 2. 分层架构

```mermaid
flowchart TB
    subgraph Consumer["调用方"]
        APP["应用代码"]
    end

    subgraph Public["公开面"]
        LOGGING["ylog:logging<br/>自由函数 info / debug / ...<br/>load_env_levels"]
        CFG["ylog:config<br/>parse_level_overrides"]
        REG["Registry"]
        LOGGER["Logger"]
        ASYNC["AsyncLogger"]
    end

    subgraph Core["共享核心"]
        BASE["BasicLogger 模板基类（公开）<br/>name / level / flush_level / sinks / clock"]
        STAGING["detail::staging<br/>attach（窗口化写入）<br/>+ view / reclaim | owned"]
        SINKSET["detail::SinkSet<br/>顺序扇出 + 失败锁存"]
        ANYSINK["AnySink<br/>类型擦除 + formatter + 颜色"]
        FMT["Formatter / PatternFormatter"]
        MSG["Message / SourceLocation"]
        LEVEL["Level"]
        QUEUE["detail::QueueBarrier<br/>有界队列 + 序号屏障"]
        WORKER["工作线程 run()<br/>无锁环取批"]
    end

    subgraph Sinks["Sink 实现"]
        STDOUT["StdoutSink"]
        OSTREAM["OstreamSink"]
        FILE["FileSink"]
        ROT["RotatingFileSink"]
        DAILY["DailyFileSink"]
        CB["CallbackSink"]
        RING["RingBufferSink"]
        NULLS["NullSink"]
    end

    subgraph Support["内部支撑（实现分区，不导出）"]
        ERR["ylog:detail.errors<br/>fail_config / guard_call / failure_latch"]
        PLATFORM["ylog:detail.platform<br/>thread_id / pid / isatty / utc offset"]
        FAILURE["ylog:sink.failure<br/>failure_reporter / failure_policy"]
        TARGET["ylog:sink.file.target<br/>路径 / 流 / 轮转顺序 / 重试"]
        LIFE["ylog:sink.file.lifecycle<br/>父目录 / 流打开 / 失败文案"]
        BT["ylog:backtrace<br/>回溯环：捕获点复制 + dump 重放"]
    end

    APP --> LOGGING
    APP --> CFG
    APP --> REG
    APP --> LOGGER
    APP --> ASYNC

    LOGGING --> REG
    LOGGING --> LOGGER
    CFG --> REG
    CFG --> LEVEL
    CFG --> ERR
    REG --> LOGGER
    REG --> ASYNC

    LOGGER --> BASE
    ASYNC --> BASE
    LOGGER --> STAGING
    ASYNC --> STAGING
    STAGING --> MSG
    STAGING --> LEVEL
    BASE --> SINKSET
    BASE --> BT
    BT --> MSG
    BASE --> MSG
    LOGGER --> MSG

    ASYNC --> QUEUE
    QUEUE --> WORKER
    WORKER --> SINKSET

    SINKSET --> ANYSINK
    ANYSINK --> FMT
    ANYSINK --> STDOUT
    ANYSINK --> OSTREAM
    ANYSINK --> FILE
    ANYSINK --> ROT
    ANYSINK --> DAILY
    ANYSINK --> CB
    ANYSINK --> RING
    ANYSINK --> NULLS

    STDOUT --> OSTREAM
    ROT --> LIFE
    DAILY --> LIFE
    FILE --> ERR
    OSTREAM --> ERR
    OSTREAM --> FAILURE
    FILE --> FAILURE
    TARGET --> FAILURE
    FMT --> ERR
    FMT --> PLATFORM
    MSG --> PLATFORM
    FILE --> TARGET
    ROT --> TARGET
    DAILY --> TARGET
    TARGET --> LIFE
```

要点：

- `Logger` 与 `AsyncLogger` 共享公开基类 `BasicLogger`，差异只在写入路径：同步直写，
  异步入队。基类位于导出分区 `ylog:logger.base`，`import ylog` 即可看到完整成员表；
  实现仍只有一份。
- 两条 `log()` 的生产前导共用 `ylog:staging`：同步用 `borrowed_staging`，异步用
  `owned_staging`，级别门之后只保留投递决定。重入契约只在该分区陈述一次。
  两者的窗口协议（window / grow / commit 与有效长度）由 `detail::owned_text` 实现一次。
- 取时是惰性的：同步路径把时钟交给 `Message`，只有真正读时间戳的字段才触发一次读取；
  异步路径在生产者线程立即取一次。因此不存在「这条消息要不要取时」这条派生缓存。
- 每个 `AnySink` 持有独立 `Formatter` 克隆，因此同一个 logger 的不同 sink 可以有不同
  pattern，互不影响。
- 文件类 sink 共用 `ylog:sink.file.target`（流生命周期、轮转顺序、失败策略与重试）与
  `ylog:sink.file.lifecycle`（父目录、打开与失败文案）；轮转触发条件、命名和保留策略
  仍由各自策略决定。

## 3. 模块依赖图

下面这块由 `module_graph_check --emit --write` 生成，描述 `src/**/*.cppm` 的真实 import，不要手改。
箭头表示 `import` 方向（A → B 表示 A 依赖 B）。

图是视图：只画传递归约后的边（`a → c` 若能由 `a → b → c` 推出就不画），并按最长路径秩分组。
完整契约在 [`module-graph.txt`](module-graph.txt)——一条边一行，跨公开/实现边界的边带理由，
检查器双向比对，多一行少一行都会让 `ctest` 变红。

<!-- module-graph:begin -->
```mermaid
flowchart BT
    subgraph L0["L0 · 1 个单元"]
        ylog["ylog"]
    end
    subgraph L1["L1 · 6 个单元"]
        ylog_logging["ylog:logging"]
        ylog_sink_callback["ylog:sink.callback"]
        ylog_sink_file["ylog:sink.file"]
        ylog_sink_file_daily["ylog:sink.file.daily"]
        ylog_sink_file_rotating["ylog:sink.file.rotating"]
        ylog_sink_ringbuffer["ylog:sink.ringbuffer"]
    end
    subgraph L2["L2 · 3 个单元"]
        ylog_config["ylog:config"]
        ylog_registry["ylog:registry"]
        ylog_sink_file_target["ylog:sink.file.target"]
    end
    subgraph L3["L3 · 4 个单元"]
        ylog_async["ylog:async"]
        ylog_logger["ylog:logger"]
        ylog_sink_file_lifecycle["ylog:sink.file.lifecycle"]
        ylog_sink_stdout["ylog:sink.stdout"]
    end
    subgraph L4["L4 · 4 个单元"]
        ylog_async_queue["ylog:async.queue"]
        ylog_logger_base["ylog:logger.base"]
        ylog_sink_ostream["ylog:sink.ostream"]
        ylog_staging["ylog:staging"]
    end
    subgraph L5["L5 · 5 个单元"]
        ylog_async_types["ylog:async.types"]
        ylog_backtrace["ylog:backtrace"]
        ylog_clock["ylog:clock"]
        ylog_flush["ylog:flush"]
        ylog_sink_failure["ylog:sink.failure"]
    end
    subgraph L6["L6 · 3 个单元"]
        ylog_clock_system["ylog:clock.system"]
        ylog_clock_user["ylog:clock.user"]
        ylog_sink["ylog:sink"]
    end
    subgraph L7["L7 · 1 个单元"]
        ylog_formatter["ylog:formatter"]
    end
    subgraph L8["L8 · 2 个单元"]
        ylog_clock_now["ylog:clock.now"]
        ylog_message["ylog:message"]
    end
    subgraph L9["L9 · 4 个单元"]
        ylog_clock_tsc["ylog:clock.tsc"]
        ylog_detail_platform["ylog:detail.platform"]
        ylog_level["ylog:level"]
        ylog_mdc["ylog:mdc"]
    end
    subgraph L10["L10 · 2 个单元"]
        ylog_clock_types["ylog:clock.types"]
        ylog_detail_mdc_text["ylog:detail.mdc_text"]
    end
    subgraph L11["L11 · 2 个单元"]
        ylog_detail_errors["ylog:detail.errors"]
        ylog_mdc_types["ylog:mdc.types"]
    end
    ylog --> ylog_logging
    ylog --> ylog_sink_callback
    ylog --> ylog_sink_file
    ylog --> ylog_sink_file_daily
    ylog --> ylog_sink_file_rotating
    ylog --> ylog_sink_ringbuffer
    ylog_async --> ylog_async_queue
    ylog_async --> ylog_logger_base
    ylog_async --> ylog_staging
    ylog_async_queue --> ylog_async_types
    ylog_async_queue --> ylog_flush
    ylog_async_queue --> ylog_message
    ylog_backtrace --> ylog_message
    ylog_clock --> ylog_clock_system
    ylog_clock --> ylog_clock_tsc
    ylog_clock --> ylog_clock_user
    ylog_clock_now --> ylog_clock_tsc
    ylog_clock_system --> ylog_clock_types
    ylog_clock_tsc --> ylog_clock_types
    ylog_clock_types --> ylog_detail_errors
    ylog_clock_user --> ylog_clock_types
    ylog_config --> ylog_level
    ylog_detail_mdc_text --> ylog_mdc_types
    ylog_flush --> ylog_level
    ylog_formatter --> ylog_clock_now
    ylog_formatter --> ylog_message
    ylog_logger --> ylog_logger_base
    ylog_logger --> ylog_staging
    ylog_logger_base --> ylog_backtrace
    ylog_logger_base --> ylog_clock
    ylog_logger_base --> ylog_flush
    ylog_logger_base --> ylog_sink
    ylog_logging --> ylog_config
    ylog_logging --> ylog_registry
    ylog_mdc --> ylog_detail_mdc_text
    ylog_message --> ylog_clock_types
    ylog_message --> ylog_detail_platform
    ylog_message --> ylog_level
    ylog_message --> ylog_mdc
    ylog_registry --> ylog_async
    ylog_registry --> ylog_logger
    ylog_registry --> ylog_sink_stdout
    ylog_sink --> ylog_formatter
    ylog_sink_callback --> ylog_sink
    ylog_sink_failure --> ylog_sink
    ylog_sink_file --> ylog_sink_file_target
    ylog_sink_file_daily --> ylog_sink_file_target
    ylog_sink_file_lifecycle --> ylog_sink_failure
    ylog_sink_file_rotating --> ylog_sink_file_target
    ylog_sink_file_target --> ylog_sink_file_lifecycle
    ylog_sink_ostream --> ylog_sink_failure
    ylog_sink_ringbuffer --> ylog_sink
    ylog_sink_stdout --> ylog_sink_ostream
    ylog_staging --> ylog_message
```
<!-- module-graph:end -->

`logging` 单独成区是为了避免 `registry` 与 `logger` 的分区循环（`default_logger()` 需要同时用到两者）。
这条判断只能写在这里：图上只看得到边，看不到「否则会成环」。

## 4. 核心类型职责

| 类型 | 位置 | 职责 | 不负责 |
| --- | --- | --- | --- |
| `Level` | [level.cppm](../../src/level.cppm) | 严重性枚举、名称表与字符串解析 | 过滤决策 |
| `SourceLocation` | [message.cppm](../../src/message.cppm) | 在调用点捕获文件/行号/函数 | 持有字符串 |
| `Message` | [message.cppm](../../src/message.cppm) | 元信息 + 已格式化文本的只读视图 | 文本生命周期 |
| `MdcField` / `MdcSnapshot` | [mdc_types.cppm](../../src/mdc_types.cppm) | 字段借用视图与构造点快照视图（空态不分配） | 线程局部存储、输出格式与 padding |
| `ylog::mdc` | [mdc.cppm](../../src/mdc.cppm) | 线程局部上下文的 put / get / get_context / clear / snapshot | 类型的形状 |
| `TimestampClock` / `Timestamp` | [clock_types.cppm](../../src/clock/clock_types.cppm) | 时钟源接口与时间戳捕获类型 | 具体取时方式 |
| `TscClock` / `SystemClock` / `UserClock` | [clock/](../../src/clock) | 三种内置时钟的实现 | 时钟选择 |
| `PatternFormatter` | [formatter.cppm](../../src/formatter.cppm) | pattern 编译、时间缓存、颜色区间 | 写输出设备 |
| `AnySink` | [sink.cppm](../../src/sinks/sink.cppm) | 类型擦除、格式化、上色、单锁、每 sink 级别闸门 | 选择目的地 |
| `SinkSet` | [sink.cppm](../../src/sinks/sink.cppm) | 顺序扇出、逐 sink 失败锁存 | 具体 I/O |
| `BasicLogger` | [logger_base.cppm](../../src/logger_base.cppm) | 名称/级别/flush 阈值/sink 集合/级别便捷方法 | 写入策略 |
| `detail::staging` | [staging.cppm](../../src/staging.cppm) | 生产前导、两个 adapter、重入契约 | 具体 logger 的投递决定 |
| `Logger` | [logger.cppm](../../src/logger.cppm) | 调用线程格式化并同步扇出 | 队列、线程 |
| `AsyncLogger` | [async.cppm](../../src/async.cppm) | 入队、工作线程、丢弃上报、flush 屏障 | Sink 协议实现 |
| `ManualPumpLogger` | [async.cppm](../../src/async.cppm) | 与 `AsyncLogger` 同一份队列/投递实现，消费方是调用线程（诊断接缝） | 生产代码 |
| `QueueBarrier` | [async_queue.cppm](../../src/async_queue.cppm) | 有界队列、序号、溢出策略、停止排空 | 格式化与 I/O |
| `Registry` | [registry.cppm](../../src/registry.cppm) | 按名称创建/接管/查找/摘除、default 槽位、控制面（level / flush / pattern） | 热路径写入 |
| `parse_level_overrides` | [config.cppm](../../src/config.cppm) | `name=level` 的纯解析、非法项汇总 | 读环境、碰 Registry |
| `load_env_levels` | [logging.cppm](../../src/logging.cppm) | 读环境、应用解析结果、限频上报 | 解析规则本身 |

## 5. 运行时结构与线程模型

### 5.1 同步 Logger

```mermaid
flowchart LR
    T["调用线程"] --> F["std::format<br/>写入 thread_local payload"]
    F --> M["Message（借用 payload）"]
    M --> S["SinkSet::write"]
    S --> S1["AnySink 1"]
    S --> S2["AnySink 2"]
    S --> S3["AnySink N"]
    S1 --> O1["输出设备"]
    S2 --> O2["输出设备"]
    S3 --> O3["输出设备"]
```

- 无额外线程；格式化、上色、I/O 都在调用线程完成。
- 同步路径上自定义 sink 抛出的异常会沿 `SinkSet::write` 向调用方传播，后续 sink 不再执行；
  内置 sink 的 I/O 失败不抛，走各自的 `err_handler`。
- 每个 `AnySink` 有自己的级别闸门（默认 `Trace`，即不过滤）：低于它的消息连格式化都不做。
  logger 的 `should_log` 仍是最先的守门人，某个 sink 的实际门槛是两者中更高的那个。
- `flush_on(Level)` 在本次写出后立即 `flush()`。

### 5.2 异步 AsyncLogger

```mermaid
flowchart LR
    P1["生产者线程 1"] --> Q["QueueBarrier<br/>有界队列 + 序号"]
    P2["生产者线程 2"] --> Q
    P3["生产者线程 N"] --> Q
    Q --> W["该实例独占的工作线程"]
    W --> S["SinkSet"]
    S --> D1["Sink 1"]
    S --> D2["Sink 2"]
    S --> D3["Sink N"]
    C["flush() 调用方"] -.->|"arm/await 屏障"| Q
```

- 每个 `AsyncLogger` 独占一个 `std::jthread`，线程数随组件数增长。「谁消费队列」是一条
  接缝，有两个真实 adapter：工作线程（`AsyncLogger`，生产路径）与调用线程
  （`ManualPumpLogger::pump()`，仅测试构造）。生产类型因此没有模式位，队列的
  `pending_delivered_` / `note_flushed` 单写者假设由类型保证。
- `ManualPumpLogger`、`Registry` 默认构造、`pending_flush_requests()` 与 `diagnostics()`
  同属「诊断接缝」：默认路径不读取，不构成稳定接口（见 `GLOSSARY.md`）。
- 队列有界，容量与溢出策略在构造期固定。队列里只有消息，flush 不占槽位。
- 生产者只做格式化（写入复用的 staging 缓冲）、swap 入队与锁外上报，不等待落盘。
- 工作线程把整条循环交给 `QueueBarrier::run(deliver, flush_sinks)`：队列自己取批、结算，
  按批回调投递（上限 `max_batch = 64`），`AsyncLogger` 只提供投递与落盘两个动作。

### 5.3 锁与同步点

| 位置 | 保护对象 | 规则 |
| --- | --- | --- |
| `BasicLogger::level_` / `flush_level_` | 运行期可改配置 | `std::atomic` + relaxed 读写，热路径只读一次 |
| `AnySink::level_` | 每 sink 的级别闸门 | 同口径：`std::atomic` + relaxed；`write` 在取锁与格式化之前读一次 |
| `AnySink::mutex_` | formatter 实例、pattern 变更、底层输出设备 | 格式化、上色与写出在同一次临界区；格式化与 I/O 不重叠 |
| `QueueBarrier::mutex_` | 队列、序号、屏障状态 | 锁内不做 sink I/O，不调 `ErrorHandler` |
| `QueueBarrier` 三个条件变量 | 有活可干 / 有空间 / 已落盘 | `cv_ready_`、`cv_space_`、`cv_flushed_` 各司其职 |
| `Registry::mutex_` | 名称表 | 不在持锁时 flush 或析构异步组件 |
| `AsyncLogger::join_mutex_` | `join` 串行化 | 不跨到队列锁上，避免与 worker 互等 |
| `RingBufferStore::mutex_` | 环形缓冲读写 | sink 家族中唯一的读侧锁 |
| `detail::platform` 的时间换算锁 | `std::localtime` / `std::gmtime` 的静态缓冲区 | formatter（两种取时口径）与按日 sink 共用同一把锁，锁因此只有一份 |

**锁顺序约束**：`AnySink::mutex_` 在投递期间单独持有；`QueueBarrier::mutex_` 在
投递、flush、上报之前释放；`Registry::mutex_` 不跨到异步组件的排空与 sink I/O。

## 6. 关键不变量

1. **sink 集合结构不可变**：`SinkSet` 没有 append，也不交出可移动的 `AnySink` 视图；逐 sink
   只能经 `sink_count()` / `sink_pattern(i)` / `set_sink_pattern(i, …)` / `sink_level(i)` /
   `set_sink_level(i, …)` / `sink_time_mode(i)` / `set_sink_time_mode(i, …)` /
   `set_sink_formatter(i, …)` 配置，pattern 与口径查询返回快照。
2. **`Message` 只在投递期间有效**：同步路径活到 `SinkSet::write` 返回，异步路径活到
   `OwnedMessage` 析构。没有 API 返回或保存 `Message`。
3. **异步文本缓冲互换**：staging、槽位与批次条目用 `owned_text::swap` 传递缓冲与有效
   长度（两者不可分离）；任何一方都不销毁容量；丢弃/覆盖时用 `take_text()` 移出，不再复制。
4. **flush 屏障按序号结算**：`flush()` 是处理屏障——返回时，调用前已入队的消息都已交给
   sink（排队期间被覆盖或丢弃的除外），且各 sink 的 `flush` 已被调用；它不保证 sink 写入
   成功，也不保证持久化；`stop()` 不隐式 flush。
5. **停止先固定排空集合**：`begin_stop()` 之后的入队一律拒绝；停止前已入队的消息由 worker
   FIFO 排空后才退出。排空只保证交给 sink，不额外发起最终 flush。
6. **异步失败不上抛**：worker 上的 sink 失败、丢弃、覆盖、停止后入队都收敛到
   `ErrorHandler`；同步路径上自定义 sink 抛出的异常则照常传播（内置 sink 自行上报）。
   异步生产者线程上的格式化异常不受 worker 的异常守卫覆盖，会向 `log()` 调用方传播。
7. **default 槽位不可摘除**：`drop("default")` 恒为 `false`，`drop_all()` 跳过它；替换
   （`replace_default_logger()`）只换槽位指向的对象，不动表项，旧对象交回调用方。
8. **环境变量只在显式调用时生效**：`load_env_levels()` 是唯一读取环境变量的路径，Registry
   构造不读；非法项与未知名字既不改任何级别，也不终止进程，只留一条限频上报。

## 7. 扩展点

| 扩展点 | 接入方式 | 约束 |
| --- | --- | --- |
| 自定义 Sink | 实现 `write(std::string_view)`，经 `AnySink{sink, pattern}` 放进 `LoggerConfig::sinks` | 行视图只在 `write` 期间有效；实现本身无锁，由 `AnySink::mutex_` 串行化 |
| 自定义 pattern flag | `PatternFormatter::add_flag(char, handler)`，满足 `PatternFlag` concept | handler 可复制、`format` 非 const；同一 formatter 不会被多线程并发 format |
| 自定义 Formatter | 实现 `Formatter` 并 `clone()`，经 `AnySink{sink, std::unique_ptr<Formatter>}` 注入 | 必须提供 `pattern()`；`format()` 返回本次上色区间（无颜色时返回空区间） |
| 自定义颜色行为 | sink 提供可选 `color_mode()`，由 `AnySink` 执行上色 | 返回 `Never` 的 sink 永不着色 |
| 错误处理 | 各配置结构的 `err_handler` | 入参是借用视图；回调内不得重入同一组件的 `log()` / `flush()` / `stop()` |

