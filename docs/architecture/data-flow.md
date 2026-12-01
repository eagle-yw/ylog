# 数据流时序图

本文用 Mermaid 时序图描述 Ylog 的关键数据流。正常路径在这里展开；溢出、失败与颜色等
分支决策见[流程图](flowcharts.md)。

## 1. 同步日志：Logger::log

同步路径在调用线程完成格式化、上色与 I/O，不创建线程。`Message` 只借用 thread_local
payload 缓冲，sink 集合同步消费完才返回。

```mermaid
sequenceDiagram
    autonumber
    participant C as 调用方
    participant L as Logger
    participant B as BasicLogger
    participant P as owned_text（payload_text）
    participant S as SinkSet
    participant A as AnySink
    participant F as PatternFormatter
    participant K as 底层 Sink

    C->>L: log(loc, level, fmt, args...)
    L->>B: should_log(level)
    B-->>L: true / false
    alt 级别不足
        L-->>C: 直接返回
    else 需要记录
        L->>P: window() + format_to_n<br/>复用常驻容量
        P-->>L: 文本视图
        L->>L: Message(level, name(), loc, payload, current_time())<br/>捕获 timestamp、thread_id 与 MDC 快照
        L->>S: write(message)
        loop 每个 AnySink，按创建顺序
            S->>A: write(message)
            A->>A: scratch.clear()
            A->>F: format(message, scratch)<br/>持有 AnySink 锁<br/>返回上色区间
            F-->>A: 整行文本与 ColorRange
            A->>A: 若 color_mode != Never<br/>按区间插入 ANSI
            A->>K: write(scratch)
        end
        opt level >= flush_level()
            L->>S: flush()
            S->>K: 逐 sink flush
        end
        L-->>C: 返回
    end
```

关键点：

- 级别检查在格式化之前，`should_log` 只做一次 relaxed atomic 读。
- payload 与 `AnySink` 的 scratch 是两块独立的 thread_local 缓冲，不能共用，否则
  `AnySink` 会先清掉 payload。
- 同步路径的 sink 异常会沿 `SinkSet::write` 向上传播，剩余 sink 不再执行。

## 2. 异步日志：入队

`AsyncLogger::log` 与同步路径共用 `ylog:staging` 的 `produce`：文本用
`std::format_to_n` 写进线程局部的 staging `OwnedMessage` 的写入窗口，接上只带元信息的
`MessageFields`，再与队列槽位互换文本缓冲。窗口装不下时按报告的长度扩容并重跑一次
formatter——这条「短消息一次、超长消息首次两次」的契约写在 `log()` 的公开注释里。
生产者不等待 sink 落盘。

- staging 是线程局部的：同一线程重入 `log()`（formatter 或 `err_handler` 里再记一条）
  会覆盖它。重入契约只在 `ylog:staging` 陈述，同步与异步路径一致。
- 时间戳由 logger 创建期选定的时钟给出（默认 TSC）；`Message` 只存 `Timestamp`，
  `timestamp()` 首次读取时才换算并缓存。异步路径因此把 TSC 换算留给
  工作线程，System / User 时钟则已经是墙钟。
- MDC 在 `attach` 时按生产者线程的上下文复制进 `OwnedMessage`：worker 的线程局部
  上下文与生产者无关，格式期读它只会得到 worker 自己的（通常为空的）上下文。

```mermaid
sequenceDiagram
    autonumber
    participant C as 调用方
    participant A as AsyncLogger
    participant B as BasicLogger
    participant Q as QueueBarrier

    C->>A: log(loc, level, fmt, args...)
    A->>B: should_log(level)
    B-->>A: true / false
    alt 级别不足
        A-->>C: 直接返回
    else 需要记录
        A->>A: std::format_to_n(staging.window())（容量跨次复用）
        A->>A: staging.attach(MessageFields)<br/>生产者线程取一次 timestamp，捕获 thread_id 并复制 MDC 快照
        A->>A: reached_flush = level >= flush_level()
        A->>Q: admit(staging, FlushRequest)
        Q->>Q: inflight_++（seq_cst）
        alt stopping_ 已置位
            Q->>Q: outcome = rejected<br/>take_text()
        else 未停止，按溢出策略处理
            alt Block
                Q->>Q: try_push（无锁环 CAS，位置即序号）
                alt 环满
                    Q->>Q: 进屏障锁，cv_space_.wait(stopping_ 或 reserved < capacity)
                    alt 等待期间收到停止
                        Q->>Q: outcome = rejected<br/>take_text()
                    else 获得空位
                        Q->>Q: 重试 try_push
                    end
                end
            else OverrunOldest
                alt 环满
                    Q->>Q: try_pop() 摘掉最旧一条 → lost（重试期间可能摘多条，逐条记录）
                end
                Q->>Q: 重试 try_push
            else DiscardNew
                alt 环满
                    Q->>Q: outcome = discarded<br/>take_text()
                else 有空位
                    Q->>Q: try_push
                end
            end
            opt 入队成功且 flush_on_arrival
                Q->>Q: 屏障锁内登记 flush_target_ = position + 1
            end
        end
        Q->>Q: inflight_--（seq_cst）；最后一个在途且已停机会唤醒工作线程
        opt 入队成功且工作线程正在睡（worker_waiting_）
            Q->>Q: 屏障锁内 notify_one（锁内通知，避免丢唤醒）
        end
        Q-->>A: admission{result, lost}
        opt 本次有丢弃 / 覆盖 / 拒绝
            A->>A: EnqueueOutcome.report(err_handler_)<br/>在锁外调用，逐条上报
        end
        A-->>C: 返回，不等待落盘
    end
```

关键点：

- 队列是有界无锁环：入队/出队各自 CAS 一个单调递增的位置计数器，位置本身
  就是消息序号；入队快路径不取任何互斥量，屏障锁只在「每批一次」「每次 flush」
  「满队列等待」「停机」时出现。
- 队列中只有消息，flush 请求不占槽位，长度严格受 `queue_capacity` 约束。内存有两笔账：
  **槽位**约 `queue_capacity × (sizeof(Cell) + 2 × SSO + 保留文本容量)`（`Cell` 约
  224 B，保留上限 512 B），**批次与 staging** 约 `max_batch + 生产者数` 份同量级缓冲。
  默认配置下合计约 4–5 MB。超过 512 B 的长消息投递后收缩，
  但积压期间仍按真实文本占用内存。
- `Block` 的生产者等待空位时也会被停止请求唤醒，转为 `rejected`，避免排空期间永远等不到
  空位。
- 每次丢失都上报，输出量由默认 `ErrorHandler` 的限频控制，而不是在入队路径里静默后续丢失。
  `OverrunOldest` 在多生产者下重试期间可能连续驱逐多条，每条都各自上报。

## 3. 异步日志：工作线程投递

工作线程每轮只做一次调度判定：该投递、该落盘、还是该退出。屏障锁内只结算水位与边界，
取批、sink I/O 与上报都在锁外（无锁环）。

```mermaid
sequenceDiagram
    autonumber
    participant W as 工作线程
    participant Q as QueueBarrier
    participant S as SinkSet
    participant K as 底层 Sink

    W->>Q: run(deliver, flush_sinks)
    loop 直到 finished
        Q->>Q: 屏障锁：结算上一批水位<br/>算最早待结算边界
        alt 屏障目标之内已全部写出
            Q->>W: flush_sinks 回调
            W->>S: flush_sinks()
            S->>K: 逐 sink flush
            Q->>Q: note_flushed(target)
        else 队列非空
            Q->>Q: 锁外 try_pop，逐条与批次条目 swap 缓冲<br/>上限 = min(64, 边界 - 队首位置)
            Q->>W: deliver(message)
            W->>S: write_to_sinks(message)
        else 队列空且无待结算目标
            Q->>Q: 先等 inflight_ 归零（停机时才走）
            Q->>Q: worker_finished_ = true
            Q-->>W: 循环结束
        end
    end
```

关键点：

- 一批最多 64 条，把「每条一次锁 + 一次唤醒」摊薄成「每批一次」。
- 投递完成才推进 `processed_sequence_`；提前推进会破坏 flush 屏障语义。
- 覆盖策略只删队首，因此一批消息的序号仍连续，只需回报末尾序号。

## 4. Flush 屏障

`flush()` 用「序号 + 条件变量」实现，不往队列里塞控制消息。它是**处理屏障**而不是送达或
持久化确认：返回时调用前已入队的消息都已交给 sink（排队期间被 `OverrunOldest` 覆盖或
`DiscardNew` 丢弃的除外），且各 sink 的 `flush` 已被调用。sink 写入失败只上报，普通文件流的
`flush` 也不做 `fsync`；`stop()` 排空后不会隐式 flush。

```mermaid
sequenceDiagram
    autonumber
    participant C as 调用方
    participant Q as QueueBarrier
    participant W as 工作线程
    participant S as SinkSet

    C->>Q: flush(flush_sinks)
    Q->>Q: target = enqueue_pos_（位置即序号）
    alt worker_finished_
        Q-->>C: worker_gone
        C->>S: flush_sinks()<br/>调用线程直接落盘
        C-->>C: 返回
    else flushed_sequence_ >= target
        Q-->>C: satisfied
        C-->>C: 直接返回
    else 目标之内仍有未落盘消息
        Q->>Q: flush_requests_.insert(target)
        Q->>W: cv_ready_.notify_one()
        Q-->>C: wait(target)
        C->>Q: await_barrier(target)
        Q->>Q: cv_flushed_.wait<br/>flushed_sequence_ >= target
        loop worker 继续处理
            Q->>W: flush_sinks 回调
            W->>S: flush_sinks()
            Q->>Q: note_flushed(boundary)<br/>flushed = max(...)
            Q->>C: cv_flushed_.notify_all()
        end
        C-->>C: 屏障满足，返回
    end
```

`flush_on(Level)` 复用同一套结算点：入队成功时，若当前没有待刷目标，就把
`flush_target_` 冻结在该条之后（`seq + 1`）；冻结期间后续达标的入队只合并到
`deferred_flush_target_`，等当前目标结清后才作为下一轮目标。这样目标不会被持续推高而
无限延期。显式 `flush()` 的目标单独记在 `flush_requests_` 中，worker 按最早的一个结算，
因此不会被后续 `flush_on` 抬高的目标拖住。

## 5. 停止与排空

`stop()` 的顺序固定为「固定排空集合 → 打断工作线程 → join」。`begin_stop()` 之后的
入队一律拒绝，停止前已入队的消息按 FIFO 排空。

```mermaid
sequenceDiagram
    autonumber
    participant C as 调用方
    participant A as AsyncLogger
    participant Q as QueueBarrier
    participant W as 工作线程
    participant S as SinkSet

    C->>A: stop()
    A->>Q: begin_stop()
    Q->>Q: stopping_ = true（持锁）
    Q->>W: cv_ready_.notify_all()
    Q->>C: cv_space_.notify_all()<br/>Block 生产者改走 rejected
    A->>A: lock join_mutex_
    A->>W: join()
    loop 直到队列排空且屏障结清
        Q->>Q: 工作循环内部结算水位、算待结算边界
        alt 有未结算屏障目标且已写出
            Q->>W: flush_sinks 回调
            W->>S: flush_sinks()
            Q->>Q: note_flushed(target)
        else 队列非空
            Q->>W: deliver(message)
            W->>S: write_to_sinks(message)
        else 队列空、无待结算、且 inflight_ 归零
            Q-->>W: 循环结束
            Q->>Q: worker_finished_ = true
            Q->>C: notify_all<br/>唤醒 space / flushed / ready 等待者
        end
    end
    W-->>A: 线程退出
    A-->>C: join 返回，stop() 返回
```

关键点：

- `stop()` 可重复调用，析构只是复用 `stop()`。
- 停止后的每次 `log()` 都立即失败并各自上报（`Rejected`），不会静默丢弃。
- `join` 使用独立的 `join_mutex_`，不与队列锁嵌套。

## 6. Registry：default logger 懒创建

`ylog::default_logger()` 只是转发到 `Registry::default_logger()`；缓存放在 Registry 里：热路径
读一个原子指针 `default_current_`，既不查表也不取锁。槽位由 `Registry::default_logger()` 懒创建，
初始 sink 集合恰好一个 `StdoutSink`；替换（`replace_default_logger()`）时同一个指针原子换向新
对象。缓存不能留在 `ylog:logging`：函数内静态引用会一直指着替换之前那个对象。

```mermaid
sequenceDiagram
    autonumber
    participant C as 调用方
    participant LG as ylog:logging
    participant R as Registry
    participant D as DefaultSlot
    participant L as Logger
    participant S as StdoutSink

    C->>LG: info({}, ...)
    LG->>R: default_logger()
    alt default_current_ 非空
        R-->>LG: *default_current_
    else 首次调用
        R->>R: lock mutex_
        R->>D: obtain(entries_)
        alt entries_ 中没有 default
            D->>L: 创建 Logger<br/>name = "default"<br/>sinks = {AnySink{StdoutSink, default_pattern}}
            L->>S: 构造 StdoutSink / OstreamSink(std::cout)
            D->>R: 插入 entries_["default"].synchronous
        else 已存在
            D-->>R: 返回既有 Logger
        end
        R->>R: default_current_.store(&logger, release)
        R-->>LG: Logger 引用
    end
    LG->>L: log(loc, Level::Info, fmt, args...)
```

关键点：

- `default` 是保留名：`create_async("default", ...)` 无条件拒绝，且不留槽位。
- 槽位懒创建：首次使用前 `contains("default")` 为 `false`。
- 槽位常驻：`drop("default")` 返回 `false`，`drop_all()` 跳过它。
- 槽位可替换：`replace_default_logger()` 装进新句柄、交回旧句柄；替换既不销毁也不改写旧对象，
  所以替换之前取到的引用在调用方握着旧句柄期间仍然有效。
- Registry 不保活旧对象：所有权随交回的句柄回到调用方，句柄一丢，替换前取到的引用随之作废。

## 7. Registry：创建、接管与摘除

Registry 持有表项，创建、接管与查找交出共享句柄（`shared_ptr`）。创建失败不会留下空槽位；
`adopt(handle)` 走同一条名字检查，只是不构造对象——外部已经构造好的同步 `Logger` 按自己的名字
进表，表项与调用方共用同一份所有权。摘除只移出表项：没有其它句柄时析构（含异步排空）发生在
`drop()` 返回之前，仍有句柄时推迟到最后一个句柄释放。

```mermaid
sequenceDiagram
    autonumber
    participant C as 调用方
    participant R as Registry
    participant A as AsyncLogger
    participant Q as QueueBarrier
    participant W as 工作线程

    C->>R: create_async(name, config)
    R->>R: 检查 name 是否为保留名
    alt 保留名 default
        R-->>C: fail_config
    else 普通名字
        R->>R: lock mutex_
        alt 名字已被任何组件占用
            R-->>C: fail_config
        else 名字可用
            R->>A: 创建 AsyncLogger(config)
            A->>Q: 构造有界队列
            A->>W: 启动 jthread
            R->>R: entries_.try_emplace(name).asynchronous = ...
            R-->>C: shared_ptr<AsyncLogger>
        end
    end

    C->>R: drop(name)
    R->>R: lock mutex_
    R->>R: 从 entries_ 移出 Entry
    R->>R: unlock
    alt 没有其它句柄
        R->>A: Entry 在锁外释放 → 析构
        A->>Q: begin_stop()
        A->>W: join()
        R-->>C: true（排空已完成）
    else 调用方仍持有句柄
        R-->>C: true（析构推迟到最后一个句柄释放）
    end
```

## 8. 大小轮转：RotatingFileSink

大小轮转由 `AnySink` 在锁内调用。三个文件 sink 共用 `file_target`，轮转顺序固定为
flush 旧文件 → close → 策略删备份/改名 → reopen；reopen 失败只上报，下一次写入会再次
触发轮转。打开成功后才由策略重置大小，再写本条消息。

策略按值持有自己的状态（配置与当前大小），因此移动 sink 是 default 移动：不存在
「指向兄弟成员的指针」与随之而来的重绑责任。`decide(incoming, forced)` 一次给出
「是否轮转」与「下一个路径」，构造期的首次打开也走同一个 `on_opened`。

```mermaid
sequenceDiagram
    autonumber
    participant A as AnySink
    participant R as RotatingFileSink
    participant T as file_target
    participant FS as file_stream
    participant OS as 文件系统

    A->>R: write(line)<br/>持有 AnySink 锁
    R->>T: write(line)
    T->>R: strategy.decide(line.size(), forced = false)
    opt 返回 rotation_plan（超过阈值）
        T->>FS: flush("flush before rotate") → close()
        T->>R: strategy.prepare_rotation(plan, exit)
        R->>OS: remove({stem}.{max_files}{ext})<br/>rename(source → {stem}.{index}{ext})
        opt 文件系统动作失败
            R->>FS: exit.report(...)（与流失败同一个 failure_reporter）
        end
        T->>FS: reopen(plan.next_path, truncate = !active_exists)
        T->>R: strategy.on_opened：按是否截断重置 current_size
    end
    T->>FS: write(line)
    alt 写失败
        FS-->>T: false + err_handler 上报
        T-->>R: 返回，不累加大小
    else 写成功
        T->>R: strategy.on_written：current_size += line.size()
    end
```

## 9. 按日轮转：DailyFileSink

按日边界由写入时的 `config.clock()`（默认就是 `ylog::detail::now`）判定，到达本地下一个
00:00 时切换到 `{stem}_{YYYY-MM-DD}{ext}`。
保留策略只清理本进程运行期间由该 sink 创建的文件。与大小轮转共用 `file_target`：
reopen 成功后才由策略提交边界与创建列表；失败时保持旧状态，下一次写入再次尝试。

```mermaid
sequenceDiagram
    autonumber
    participant A as AnySink
    participant D as DailyFileSink
    participant T as file_target
    participant FS as file_stream
    participant OS as 文件系统
    participant CLK as clock

    A->>D: write(line)<br/>持有 AnySink 锁
    D->>T: write(line)
    T->>D: strategy.decide：now = clock()（决策时刻随 plan 交出）
    alt now >= next_rotation
        T->>FS: flush → close
        D->>OS: exists(next_path)（prepare_rotation）
        T->>FS: reopen(next_path, truncate_on_open)
        alt reopen 成功
            T->>D: strategy.on_opened：提交 next_rotation 与 created_files
        else reopen 失败
            T-->>D: 保持旧状态，下一次写入重试
        end
    end
    T->>FS: write(line)
    alt 写成功
        T->>D: strategy.on_written → apply_retention
        loop created_files > max_files
            D->>OS: remove(最旧文件)
        end
    else 写失败
        FS-->>T: false + err_handler 上报
    end
```

`max_files == 0` 表示不删除任何文件。按日边界使用写入时的系统时间，而不是
`Message::timestamp()`，这是与 spdlog 的一处已知偏差。

## 10. Message 生命周期

```mermaid
stateDiagram-v2
    [*] --> Formatted: log() 完成格式化
    Formatted --> BorrowedView: 同步路径借用 payload
    BorrowedView --> Delivered: SinkSet 同步消费完
    Delivered --> [*]

    Formatted --> OwnedMessage: 异步路径 format_to_n 写入 staging 窗口，入队时 swap 缓冲
    OwnedMessage --> Queued: admit 成功
    OwnedMessage --> Lost: DiscardNew 或停止后拒绝
    Queued --> Delivering: worker 取批
    Queued --> Lost: OverrunOldest 淘汰
    Delivering --> Delivered: 所有 sink write 完成
    Delivered --> [*]
    Lost --> [*]: err_handler 上报
```

| 字段 | 同步路径来源 | 异步路径来源 |
| --- | --- | --- |
| `formatted` | thread_local `owned_text`（`payload_text()`） | `OwnedMessage::text_`（同一个 `owned_text`） |
| `logger_name` | `BasicLogger::name_`（常驻） | 同一份常驻名字 |
| `timestamp` | 惰性：`Message::timestamp()` 第一次被读时向时钟要一份 | 生产者构造 `MessageFields` 时 |
| `thread_id` | `Message` 构造点 | 生产者构造 `MessageFields` 时（`OwnedMessage::view()` 不重新捕获） |
| `mdc` | `Message` 构造点，借用线程局部上下文 | 生产者构造 `MessageFields` 时复制（`detail::owned_mdc`），视图指向副本 |
| `location` | 调用点 `SourceLocation` | 同左 |
