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
    participant B as LoggerBase
    participant P as payload_buffer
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
        L->>P: clear + format_to(back_inserter)<br/>复用已有容量
        P-->>L: 文本视图
        L->>L: Message(level, name(), loc, payload, current_time())<br/>捕获 timestamp 与 thread_id
        L->>S: write(message)
        loop 每个 AnySink，按创建顺序
            S->>A: write(message)
            A->>A: scratch.clear()
            A->>F: format(message, scratch)<br/>持有 formatter_mutex_
            F-->>A: 整行文本与 color_range
            A->>A: 取 output_mutex_<br/>若 color_mode != Never<br/>按区间插入 ANSI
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

`AsyncLogger::log` 把文本用 `std::format_to` 写进线程局部的 staging `OwnedMessage`，
接上只带元信息的 `Message` header，再与队列槽位互换文本缓冲（ADR-0015）。生产者不等待
sink 落盘。

- staging 是线程局部的：同一线程重入 `log()`（formatter 或 `err_handler` 里再记一条）
  会覆盖它，与同步路径 payload 缓冲的约束一致。
- 时间戳由 logger 创建期选定的时钟给出（默认 TSC）；`Message` 只存 `Timestamp`，
  `timestamp()` 首次读取时才换算并缓存（ADR-0017）。异步路径因此把 TSC 换算留给
  工作线程，System / User 时钟则已经是墙钟。

```mermaid
sequenceDiagram
    autonumber
    participant C as 调用方
    participant A as AsyncLogger
    participant B as LoggerBase
    participant Q as QueueBarrier

    C->>A: log(loc, level, fmt, args...)
    A->>B: should_log(level)
    B-->>A: true / false
    alt 级别不足
        A-->>C: 直接返回
    else 需要记录
        A->>A: std::format_to(staging.text)（容量跨次复用）
        A->>A: staging.attach(Message(level, name(), loc, {}, current_time()))<br/>捕获 timestamp 与 thread_id
        A->>A: reached_flush = level >= flush_level()
        A->>Q: admit(staging, reached_flush)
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

- 队列是有界无锁环（ADR-0014）：入队/出队各自 CAS 一个单调递增的位置计数器，位置本身
  就是消息序号；入队快路径不取任何互斥量，屏障锁只在「每批一次」「每次 flush」
  「满队列等待」「停机」时出现。
- 队列中只有消息，flush 请求不占槽位，长度严格受 `queue_capacity` 约束。内存有两笔账：
  **槽位**约 `queue_capacity × (sizeof(Cell) + 2 × SSO + 保留文本容量)`（`Cell` 约
  224 B，保留上限 512 B），**批次与 staging** 约 `max_batch + 生产者数` 份同量级缓冲
  （ADR-0014 / ADR-0015）。默认配置下合计约 4–5 MB。超过 512 B 的长消息投递后收缩，
  但积压期间仍按真实文本占用内存。
- `Block` 的生产者等待空位时也会被停止请求唤醒，转为 `rejected`，避免排空期间永远等不到
  空位。
- 每次丢失都上报，输出量由默认 `ErrorHandler` 的限频控制，而不是在入队路径里静默后续丢失。
  `OverrunOldest` 在多生产者下重试期间可能连续驱逐多条，每条都各自上报。

## 3. 异步日志：工作线程投递

工作线程每轮只做一次调度判定：该投递、该落盘、还是该退出。屏障锁内只结算水位与边界，
取批、sink I/O 与上报都在锁外（无锁环，ADR-0014）。

```mermaid
sequenceDiagram
    autonumber
    participant W as 工作线程
    participant Q as QueueBarrier
    participant S as SinkSet
    participant K as 底层 Sink

    loop 直到 finished
        W->>Q: next_work(batch)
        Q->>Q: cv_ready_.wait<br/>队列非空 或 有未结算屏障目标
        alt 屏障目标之内已全部写出
            Q-->>W: flush(target)
            W->>S: flush_sinks()
            S->>K: 逐 sink flush
            W->>Q: note_flushed(target)
        else 队列非空
            Q->>Q: 锁外 try_pop，逐条与批次条目 swap 缓冲<br/>上限 = min(64, 边界 - 队首位置)
            Q-->>W: deliver(count)
            W->>S: 逐条 write_to_sinks(batch[i].view())
            W->>Q: 下一轮入口结算 pending_delivered_
        else 队列空且无待结算目标
            Q-->>W: finished
            Q->>Q: 先等 inflight_ 归零（停机时才走）
            Q->>Q: worker_finished_ = true
            Q->>W: notify_all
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

    C->>Q: arm_barrier()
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
            W->>Q: next_work()
            alt 已写序号 >= 最早的待结算边界
                Q-->>W: flush(boundary)
                W->>S: flush_sinks()
                W->>Q: note_flushed(boundary)<br/>flushed = max(...)
                Q->>C: cv_flushed_.notify_all()
            else 队列非空
                Q-->>W: deliver(batch)
                W->>S: write_to_sinks(...)
                W->>Q: 下一轮入口结算 pending_delivered_
            end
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
        W->>Q: next_work(batch)
        alt 有未结算屏障目标且已写出
            Q-->>W: flush(target)
            W->>S: flush_sinks()
            W->>Q: note_flushed(target)
        else 队列非空
            Q-->>W: deliver(batch)
            W->>S: 逐条 write_to_sinks()
            W->>Q: 下一轮入口结算 pending_delivered_
        else 队列空、无待结算、且 inflight_ 归零
            Q-->>W: finished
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

`default_logger()` 缓存 Registry 中 `default` 槽位的引用，热路径因此不需要查表加锁。
槽位由 `Registry::default_logger()` 懒创建，初始 sink 集合恰好一个 `StdoutSink`。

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
    LG->>LG: static Logger 引用 instance = ...
    alt 首次调用
        LG->>R: default_logger()
        R->>R: lock mutex_
        R->>D: obtain(entries_)
        alt entries_ 中没有 default
            D->>L: 创建 Logger<br/>name = "default"<br/>sinks = {AnySink{StdoutSink, default_pattern}}
            L->>S: 构造 StdoutSink / OstreamSink(std::cout)
            D->>R: 插入 entries_["default"].synchronous
        else 已存在
            D-->>R: 返回既有 Logger
        end
        R-->>LG: Logger 引用
        LG->>LG: 缓存引用
    end
    LG->>L: log(loc, Level::Info, fmt, args...)
```

关键点：

- `default` 是保留名：`create_async("default", ...)` 无条件拒绝，且不留槽位。
- 槽位懒创建：首次使用前 `contains("default")` 为 `false`。
- 槽位常驻：`drop("default")` 返回 `false`，`drop_all()` 跳过它，保证缓存的引用不悬垂。

## 7. Registry：创建与摘除

Registry 是唯一持有者。创建失败不会留下空槽位；摘除先把条目移出表，再在锁外析构，
因此异步组件的排空发生在 `drop()` 返回之前。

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
            R-->>C: AsyncLogger 引用
        end
    end

    C->>R: drop(name)
    R->>R: lock mutex_
    R->>R: 从 entries_ 移出 Entry
    R->>R: unlock
    R->>A: Entry 在锁外析构
    A->>Q: begin_stop()
    A->>W: request_stop()
    A->>W: join()
    R-->>C: true（排空已完成）
```

## 8. 大小轮转：RotatingFileSink

大小轮转由 `AnySink` 在输出锁下调用。超阈值时先 flush 旧文件、关闭、逐级改名、重开截断，
再写本条消息。

```mermaid
sequenceDiagram
    autonumber
    participant A as AnySink
    participant R as RotatingFileSink
    participant FS as file_stream
    participant OS as 文件系统

    A->>R: write(line)<br/>持有 output_mutex_
    R->>R: current_size_ + line.size() > max_size ?
    opt 超过阈值
        R->>FS: flush("flush before rotate")
        R->>FS: close()
        loop index = max_files 递减到 1
            alt index == max_files
                R->>OS: remove({stem}.{max_files}{ext})
            end
            R->>OS: exists(source)?
            R->>OS: rename(source → {stem}.{index}{ext})
        end
        R->>FS: reopen(filename, truncate = true)
        R->>R: current_size_ = 0
    end
    R->>FS: write(line)
    alt 写失败
        FS-->>R: false + err_handler 上报
        R-->>A: 返回，不累加大小
    else 写成功
        R->>R: current_size_ += line.size()
    end
```

## 9. 按日轮转：DailyFileSink

按日边界由写入时的 `clock_()` 判定，到达本地下一个 00:00 时切换到 `{stem}_{YYYY-MM-DD}{ext}`。
保留策略只清理本进程运行期间由该 sink 创建的文件。

```mermaid
sequenceDiagram
    autonumber
    participant A as AnySink
    participant D as DailyFileSink
    participant FS as file_stream
    participant OS as 文件系统
    participant CLK as clock_

    A->>D: write(line)<br/>持有 output_mutex_
    D->>CLK: now = clock_()
    alt now >= next_rotation_
        D->>FS: close()
        D->>D: current_path_ = {stem}_{YYYY-MM-DD}{ext}
        D->>OS: exists(current_path_)
        D->>FS: reopen(current_path_)
        D->>D: next_rotation_ = 本地下一个 00:00
        opt 新文件
            D->>D: created_files_.push_back(current_path_)
        end
    end
    D->>FS: write(line)
    alt 写成功
        D->>D: apply_retention_()
        loop created_files_.size() > max_files
            D->>OS: remove(最旧文件)
        end
    else 写失败
        FS-->>D: false + err_handler 上报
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

    Formatted --> OwnedMessage: 异步路径 format_to 写入 staging，入队时 swap 缓冲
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
| `formatted` | thread_local `payload_buffer()` | `OwnedMessage::text_` |
| `logger_name` | `LoggerBase::name_`（常驻） | 同一份常驻名字 |
| `timestamp` | `Message` 构造点 | 生产者构造 header 时 |
| `thread_id` | `Message` 构造点 | 生产者构造 header 时（`with_text()` 不重新捕获） |
| `location` | 调用点 `SourceLocation` | 同左 |
