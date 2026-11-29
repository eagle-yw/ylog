# 时间戳抽成可插拔时钟模块，默认 TSC

阶段 2c 之后异步生产者只剩格式化、入队与时间戳三块；墙钟火焰图里
`system_clock::now()` 仍占生产者 6.8%（CPU 图 11.7%），单次约 16.6 ns。同一台机器上
裸 `__rdtsc()` 只要约 7 ns。参考 Quill 的做法，把时间戳来源做成**接口 + 独立目录 +
多种实现**，由日志组件在创建期选择，而不是把一种取时方式焊死在 `Message` 里。

## 决策

### 接口与目录

子模块 `ylog:clock.types`（`src/clock/clock_types.cppm`）定义公开契约：

- `struct Timestamp { std::uint64_t tsc; system_clock::time_point value; }`：两种形态互斥。
  `tsc != 0` 表示原始硬件周期计数，读取方负责换算；`tsc == 0` 表示 `value` 已经是墙钟。
- `enum class ClockSourceType { Tsc, System, User }`：配置面上选择时钟的唯一拼写。
- `class UserClockSource { virtual uint64_t now() = 0; }`：用户自定义时钟源，返回 Unix
  纪元以来的纳秒数。
- `class TimestampClock { virtual Timestamp now() = 0; }`：所有时钟源的接口。
- `class ClockSpec { ClockSourceType source; UserClockSource* user; }`：配置面上的
  选择值；构造时校验「`User` 必须带源」，两个配置结构体只带一个 `clock` 字段。
- `resolve(Timestamp) -> system_clock::time_point`：一次捕获到墙钟的公开换算入口。
  `Message::timestamp()` 是导出内联函数，只能引用可达的导出名字；把换算声明放在
  这里、定义留在实现分区，消费方 TU 因此能正常调用。

实现按类型分文件放在 `src/clock/`：

| 文件 | 模块 | 类型 | 前端开销 | 机制 |
|---|---|---|---|---|
| `clock_tsc.cppm` | `ylog:clock.tsc`（实现分区） | `TscClock`（默认） | 极低（一条 `rdtsc`） | 前端只存原始计数，读取方用全局映射换算 |
| `clock_system.cppm` | `ylog:clock.system`（实现分区） | `SystemClock` | 中等（`system_clock::now()`） | 前端直接取墙钟 |
| `clock_user.cppm` | `ylog:clock.user`（实现分区） | `UserClock` | 由用户决定 | 把 `UserClockSource` 的纳秒转成墙钟 |

`clock.cppm`（`ylog:clock`，实现分区）是聚合面：`resolve(Timestamp)`、
`make_clock(ClockSpec)` 与 `now()`。`Message`、formatter、按日 sink 只依赖它，不直接
依赖某个实现。`ylog` 主模块**只** `export import :clock.types`：`Timestamp` /
`ClockSourceType` / `UserClockSource` / `ClockSpec` / `TimestampClock` / `resolve` 是
公开契约，而聚合面与三个实现分区都是 `module` 声明不带 `export` 的实现分区，
`import ylog;` 看不到它们。

这是对 `CODING_STANDARDS.md`「`detail` 命名空间内的接缝只供模块自身测试使用，不进入
公开接口」的落实：`make_clock` / `now` 等是模块内部接缝，若把 `ylog:clock` 从主模块
导出，`import ylog;` 就能命名 `ylog::detail` 名字，等于把它们变成公开接口。只有
`resolve` 例外：它是 `Message::timestamp()` 这个导出内联体的唯一换算入口，必须可达，
因此以 `ylog::resolve`（公开命名空间）声明在 `:clock.types`。测试与基准改走
`Logger` / `AsyncLogger` 的 `clock`（`ClockSpec`）配置，不再需要内部取时函数。

### 按 logger 选择

- `LoggerConfig` 与 `AsyncLoggerConfig` 新增 `clock`（`ClockSpec`，默认 TSC）。
  `ClockSpec` 把「类型 + 用户源」收成一个值，并在构造时校验 `User` 必须带源——
  两个配置结构体与 `LoggerBase` 因此不再各带一对字段、各自漏检。
- `LoggerBase` 在构造期调用 `make_clock(ClockSpec)` 定型时钟；配置错误
  （`ClockSpec` 构造失败）发生在工作线程启动之前，不会拖到热路径。
- `Logger::log` / `AsyncLogger::log` 用 `clock_->now()` 构造 `Message`。异步路径在
  生产者线程取时，因此时钟实现必须线程安全；三种内置时钟都满足。
- 直接构造 `Message`（测试、固定时间用例）仍可显式传 `time_point`。

### TSC 实现

- **前端只捕获原始 TSC**（`capture()`），不换算；TSC 不可用时返回系统时钟值。
- **读取 `Message::timestamp()` 时才换算**（同步路径同线程、异步路径是 worker）。
  `Timestamp` 因此能同时表达「待换算」与「已换算」两种来源。
- **TSC 可用性**：x86_64 + GNU/Clang 下检查 `CPUID.1:EDX.TSC`（bit 4）与
  `CPUID.0x80000007:EDX` 的 invariant 位（bit 8）。任一不满足就整体回退系统时钟。
- **校准**：进程首次换算时忙等 2 ms，用 `steady_clock` 计区间，得到 `ns_per_tsc`
  的 Q32.32 定点比值（`elapsed_ns << 32 / ticks`）。校准用 `std::call_once`，只发生
  一次；生产者路径完全不参与校准。
- **映射发布**：全局 `(base_tsc, base_ns, ratio)` 用 seqlock 发布（奇数写入中、偶数稳定）。
  读取方只做少量原子读 + 乘移；写入方每 500 ms 由一个调用方重同步。
- **异步迟到**：换算允许 TSC **早于**当前基准点（消息捕获后，工作线程可能在下一次
  重同步之后才格式化）。用有符号差值 + 128 位中间量做负向外推，不会下溢。
- **Message 只存 `Timestamp`**：`timestamp()` 首次调用时换算并缓存到该消息对象
  （多个 sink / 多个时间字段只换算一次）。显式传入 `time_point` 的构造路径不变。
- **formatter 按需取时**：只有依赖时间字段的 pattern 才调用 `Message::timestamp()`；
  纯文本 pattern（如 `%v`）不付换算成本，也不会触发首次校准。`%e` / `%E` / `%u` 等
  字段各自直接读取 `Message::timestamp()`，共享它的一次换算缓存。
- **按日 sink 的默认 clock** 经公开工厂 `default_daily_clock()` 取得
  `ylog::detail::now`；测试仍可注入自定义 clock。导出类型的默认成员初始化器不能
  写 detail 限定名（ADR-0009），这里按同一规则把 detail 名字收进工厂体内——ADR-0005
  的「后续修正」也据此改为经工厂取时。

## 内存序

| 变量 | 序 | 理由 |
|---|---|---|
| `mapping_sequence` 写入（奇/偶） | `acq_rel` / `release` | seqlock 发布；读者以 `acquire` 读奇偶并校验前后一致 |
| `mapping_*` 的写入 | `relaxed` | 顺序由 seqlock 保证 |
| `mapping_ratio` 的写入 | `release` | 同时充当「已校准」发布标志：先写 `resync_ticks` / `last_resync_tsc`，再发布它 |
| `mapping_ratio` 的读取（快路径与重同步） | `acquire` | 与上面的 release 配对，看到非零比值即保证重同步判据已就绪 |
| 其余 `mapping_*` 的读取 | `relaxed`（seqlock 内） | 同上 |
| `last_resync_tsc` / `resync_ticks` | `relaxed` | 只是触发重同步的近似判据，竞态只会让重同步晚一次 |
| `resyncing` | `acq_rel` exchange | 保证同一时刻只有一个重同步者 |

生产者快路径不读任何全局原子量（除 `tsc_supported()` 的静态结果），只有 `rdtsc`。

## Considered Options

- **直接 `system_clock::now()`（原状）**：实现最简，单次约 16.6 ns；在生产者里占 6.8% 墙钟。
- **在生产者里立刻换算 TSC**：实测 18.2 ns，比系统时钟还慢——函数调用、TLS/全局读取与
  换算都落在生产者上，而 vDSO `clock_gettime` 本身已经很快。放弃。
- **只做 TSC、不设接口**：配置面无法切换到 System/User，测试与回放只能靠改代码。
- **把聚合面 `ylog:clock` 从主模块导出**：测试可以直接调 `make_clock` / `resolve`，
  写起来最省事；但会把 `ylog::detail` 的 6 个接缝名字带进 `import ylog;` 的公开面，
  违反「detail 接缝不进入公开接口」。放弃，改由 Logger 配置做黑盒测试。
- **Quill 的后端线程校准**：Quill 有常驻后端线程，校准与重同步都在后端；Ylog 的同步
  logger 没有后端，因此把校准放在「首次换算」、重同步放在「任一调用方」，并接受
  首次换算线程一次性 2 ms 停顿。
- **每线程一份映射**：TSC 是全局计数器，一份全局映射即可；每线程状态只会增加 TLS
  访问成本，也会让异步 worker 无法换算其他线程捕获的 TSC。

## Consequences

- 实测（同一台 AMD Ryzen 9 9950X，`bench_io --benchmark_filter=clock`）：

  | 场景 | 耗时 |
  |---|---|
  | `clock/logger_tsc`（Logger + NullSink + `%v`，默认 TSC） | **60.1 ns** |
  | `clock/logger_system`（同上，System 时钟） | 72.5 ns |
  | `clock/system`（裸 `system_clock::now()`） | 16.7 ns |

  前两项都走公开的 `Logger` 路径，且 `%v` 不触发换算：差值约 13 ns 是 TSC **捕获**
  相对 `system_clock::now()` 的节省。换算只发生在需要时间字段的 pattern 上，当前
  不做微基准；也不再调用内部 `capture()` / `resolve_tsc()`。

- 异步 1M 条 / 单生产者：5.81 → **6.72 M 条/秒**（+16%）；200k / 8 生产者、文件 sink：
  2.64 → **3.18 M 条/秒**（+20%）。
- 首次调用换算的线程会停顿约 2 ms（校准，仅发生在需要时间字段的 pattern 上）；
  之后稳态无系统时钟调用。
- TSC 在两次重同步之间可能有极小漂移；跨核心/跨重同步的日志时间戳理论上可能相差
  几微秒。需要严格时间顺序时可用 `System` 时钟或显式 `time_point` 构造 Message。
- `User` 时钟让仿真测试与日志回放可以完全控制时间；时钟源必须是线程安全的，
  并且必须比使用它的 logger 活得久（`ClockSpec` 只借用不拥有）。
- `Message` 只增加一个 `Timestamp` 与换算缓存字段；它是单次投递视图，不要在多个线程
  同时调用 `timestamp()`（与既有「只在投递期间有效」的约定一致）。
- 非 x86_64 / 无 invariant TSC 的平台行为与 `System` 时钟相同（直接系统时间）。
- 若首次校准得到的比值为 0（例如极端虚拟化环境），换算回退系统时钟：时间戳退化为
  读取时刻而不是捕获时刻。该失败路径有日志之外的可观察差异，但不会崩溃或阻塞。
