# 流程图

本文用 Mermaid 流程图描述 Ylog 的判定与分支。时序细节见[数据流时序图](data-flow.md)。

## 1. 端到端数据流总览

```mermaid
flowchart TD
    A["ylog::info / logger.info"] --> B{"should_log(level)?"}
    B -- "否" --> Z["返回，不格式化"]
    B -- "是" --> C["格式化文本"]
    C --> D{"组件类型"}
    D -- "Logger" --> E["构造 Message 视图<br/>借用 thread_local payload"]
    E --> F["SinkSet 同步扇出"]
    F --> G{"level >= flush_level()?"}
    G -- "是" --> H["flush 全部 sink"]
    G -- "否" --> I["返回"]
    H --> I

    D -- "AsyncLogger" --> J["format_to 写 staging 缓冲"]
    J --> K["attach MessageFields<br/>与槽位 swap 缓冲"]
    K --> L["QueueBarrier::admit"]
    L --> M{"入队结果"}
    M -- "成功 / 覆盖" --> N["通知 worker"]
    M -- "丢弃 / 拒绝" --> O["锁外 err_handler 上报"]
    N --> P["QueueBarrier::run 循环"]
    P --> Q{"下一步"}
    Q -- "deliver" --> R["批量 write_to_sinks"]
    Q -- "flush" --> S["flush_sinks"]
    Q -- "finished" --> T["线程退出"]
    R --> P
    S --> P
```

## 2. 日志入口与级别过滤

```mermaid
flowchart TD
    A["log(loc, level, fmt, args...)"] --> B{"level >= level_ ?<br/>relaxed atomic 读"}
    B -- "否" --> C["直接返回"]
    B -- "是" --> D{"同步还是异步"}
    D -- "Logger" --> E["format_to_n 写进窗口"]
    E --> F["Message(level, name, loc, payload, 惰性时钟)"]
    F --> G["sink_set().write(message)"]
    G --> H{"flush_request(level) 有值？"}
    H -- "是" --> I["flush()"]
    H -- "否" --> J["返回"]
    I --> J

    D -- "AsyncLogger" --> K["format_to_n 写进窗口 + 生产者线程取时"]
    K --> L["MessageFields + OwnedMessage"]
    L --> M["queue_.admit(..., FlushRequest)"]
    M --> N{"admission.outcome"}
    N -- "enqueued" --> O["无上报"]
    N -- "overran" --> P["上报：覆盖最旧"]
    N -- "discarded" --> Q["上报：丢弃新消息"]
    N -- "rejected" --> R["上报：组件已停止"]
    O --> S["返回"]
    P --> S
    Q --> S
    R --> S
```

## 3. 异步入队与溢出策略

```mermaid
flowchart TD
    A["admit(message, flush_on_arrival)"] --> A0["inflight_++（seq_cst）"]
    A0 --> B{"stopping_ ?"}
    B -- "是" --> R1["outcome = rejected<br/>take_text()"]
    B -- "否" --> C{"overflow_policy"}

    C -- "Block" --> D{"try_push 成功?"}
    D -- "是" --> PUSH["已发布：位置即序号"]
    D -- "否" --> E["进屏障锁<br/>cv_space_.wait(stopping_ 或 reserved < capacity)"]
    E --> F{"stopping_ ?"}
    F -- "是" --> R1
    F -- "否" --> D

    C -- "OverrunOldest" --> G{"try_push 成功?"}
    G -- "是" --> PUSH
    G -- "否" --> H["try_evict 摘掉最旧一条<br/>outcome = overran<br/>lost 逐条记录"]
    H --> G

    C -- "DiscardNew" --> I{"try_push 成功?"}
    I -- "是" --> PUSH
    I -- "否" --> R2["outcome = discarded<br/>take_text()"]

    PUSH --> J{"flush_on_arrival?"}
    J -- "是" --> K["屏障锁内登记 flush_target_ = position + 1"]
    J -- "否" --> L["inflight_--（seq_cst）"]
    K --> L
    L --> L0{"最后一个在途且已停机?"}
    L0 -- "是" --> L1["屏障锁内 notify_all<br/>叫醒等 inflight_ 归零的工作线程"]
    L0 -- "否" --> M{"worker_waiting_ ?"}
    L1 --> M
    M -- "是" --> M1["屏障锁内 notify_one<br/>（锁内通知，避免丢唤醒）"]
    M -- "否" --> N["返回 admission"]
    M1 --> N
    M1 --> N
    R1 --> N
    R2 --> N
    N --> P{"result == enqueued ?"}
    P -- "是" --> Q["返回，无上报"]
    P -- "否" --> O["AsyncLogger 在锁外逐条上报 lost"]
```

## 4. 工作线程调度

```mermaid
flowchart TD
    A["QueueBarrier::run(deliver, flush_sinks)"] --> B["屏障锁：结算上一批水位<br/>算最早待结算边界"]
    B --> C{"processed_sequence_ >= 边界?"}
    C -- "是" --> E["flush_sinks() 后 note_flushed(boundary)"]
    C -- "否" --> D["锁外 try_pop 一批<br/>上限 = min(64, 边界 - 队首位置)"]
    D --> F{"取到消息?"}
    F -- "是" --> G["屏障锁：登记 pending_delivered_<br/>积压低水位时 notify 生产者"]
    G --> I["逐条 deliver(message)<br/>投递后 shrink_if_large"]
    I --> B
    E --> B
    F -- "否" --> J{"stopping_ ?"}
    J -- "是" --> K["等 inflight_ 归零"]
    K --> L{"环为空?"}
    L -- "否" --> B
    L -- "是" --> L0{"仍残留 flush 目标?"}
    L0 -- "是" --> B
    L0 -- "否" --> M["worker_finished_ = true<br/>notify_all<br/>返回 finished"]
    J -- "否" --> N["置 worker_waiting_<br/>cv_ready_.wait(可读 或 flush 目标 或 stopping_)"]
    N --> B
```

## 5. Flush 与 flush_on

```mermaid
flowchart TD
    A["flush(flush_sinks)"] --> B["arm_barrier：target = enqueue_pos_"]
    B --> C{"worker_finished_ ?"}
    C -- "是" --> D["worker_gone<br/>调用传入的 flush_sinks()"]
    C -- "否" --> E{"flushed_sequence_ >= target ?"}
    E -- "是" --> F["satisfied：直接返回"]
    E -- "否" --> G["flush_requests_.insert(target)<br/>notify worker"]
    G --> H["await_barrier(target)<br/>等待 flushed_sequence_ >= target"]
    H --> I["返回"]

    J["flush_on(Level)"] --> K["入队时 reached_flush = level >= flush_level()"]
    K --> L{"入队成功?"}
    L -- "是" --> M["首个达标目标冻结在 seq + 1<br/>后续触发合并到下一轮"]
    L -- "否" --> N["仍按丢失路径上报<br/>不推进屏障目标"]
    M --> O["worker 在冻结目标写出后 flush sink<br/>生产者不等待"]
```

## 6. Sink 扇出与失败处理

```mermaid
flowchart TD
    A["SinkSet::write(message)"] --> B{"同步还是异步重载"}

    B -- "同步 write(message)" --> C["for each AnySink"]
    C --> D["AnySink::write"]
    D --> E{"抛异常?"}
    E -- "是" --> F["向调用方传播<br/>剩余 sink 不再执行"]
    E -- "否" --> G{"还有 sink?"}
    G -- "是" --> D
    G -- "否" --> H["返回"]

    B -- "异步 write(message, on_failure)" --> I["for each AnySink + failing_[i]"]
    I --> J["guard_call 包裹 sink.write"]
    J --> K{"调用完成?"}
    K -- "是" --> L["failing_[i].reset()"]
    L --> M{"还有 sink?"}
    K -- "否" --> N{"failing_[i].enter_failure()"}
    N -- "首次失败" --> O["on_failure → AsyncLogger err_handler"]
    N -- "连续失败" --> P["不再重复上报"]
    O --> M
    P --> M
    M -- "是" --> J
    M -- "否" --> Q["本批投递结束"]
```

`guard_call` 的返回值是成败的唯一判据，诊断文本只用于上报。适配器抛出空文本异常时仍按
失败处理。

## 7. 失败上报路径

```mermaid
flowchart TD
    A["失败发生"] --> B{"发生阶段"}

    B -- "配置期" --> C["fail_config(reason)"]
    C --> D{"exceptions_enabled ?"}
    D -- "是" --> E["throw std::invalid_argument"]
    D -- "否" --> F["assert(false)<br/>stderr 输出<br/>std::terminate()"]

    B -- "同步路径：自定义 sink 抛出" --> G0["SinkSet 同步重载不捕获<br/>向调用方传播<br/>剩余 sink 不再执行"]

    B -- "异步路径：sink write / flush 抛错" --> G["guard_call 捕获"]
    B -- "内置 sink：流失败 + 轮转策略的设备动作" --> G1["failure_reporter 按构造期策略<br/>latch：一次 episode 只报<br/>every：每次失败都报"]
    G1 --> J
    G --> H{"失败?"}
    H -- "否" --> I["继续"]
    H -- "是" --> J["err_handler(message)"]
    J --> K["默认 rate_limited_reporter<br/>约每秒 1 条，计数被抑制条数"]
    J --> L["清掉流状态<br/>下一次写入仍可恢复"]

    B -- "异步生产者格式化抛错" --> M0["不受 worker 异常守卫覆盖<br/>向 log() 调用方传播"]

    B -- "异步丢弃 / 覆盖 / 停止后入队" --> M["admission 返回 lost"]
    M --> N["AsyncLogger 在锁外调用 err_handler"]
```

配置期失败在有异常构建中抛 `std::invalid_argument`；`YLOG_NO_EXCEPTIONS` 下走断言 +
终止。异步热路径失败不抛，统一交给 sink 的 `ErrorHandler` 或 `AsyncLogger` 的上报面。
同步路径上的自定义 sink 若抛异常，会原样向调用方传播；内置 sink 的 I/O 失败不抛，自己上报。

## 8. 颜色决策

```mermaid
flowchart TD
    A["AnySink::write(message)"] --> B["formatter_->format(message, scratch)<br/>返回 ColorRange"]
    B --> D{"sink.color_mode() != Never ?"}
    D -- "否" --> E["原样写出整行"]
    D -- "是" --> F{"区间有效?<br/>start < end 且 end <= size"}
    F -- "否" --> E
    F -- "是" --> G["在 start 插入 ANSI 前缀<br/>在 end 插入 reset"]
    G --> H["写出整行"]
    E --> H
```

`ColorMode::Automatic` 在 `OstreamSink` 配置期按 stream 是否为终端定型为 `Never` 或
`Always`，热路径只读结果，不再探测终端。上色动作只发生在 `AnySink`，具体 sink 只接收
一行字符串。

## 9. 文件轮转判定

```mermaid
flowchart TD
    A["file_target::write(line)"] --> B{"strategy.decide(line.size(), false)<br/>current_size + line.size() > max_size ?"}
    B -- "是" --> C["flush 旧文件"]
    C --> D["close"]
    D --> E["index 从 max_files 递减到 1"]
    E --> F{"index == max_files ?"}
    F -- "是" --> G["删除最旧备份"]
    F -- "否" --> H["跳过删除"]
    G --> I{"source 存在?"}
    H --> I
    I -- "是" --> J["rename(source → {stem}.{index}{ext})"]
    I -- "否" --> K{"index 还有下一个?"}
    J --> K
    K -- "是" --> E
    K -- "否" --> L["reopen(filename, truncate = !active_exists)<br/>成功后 on_opened 重置大小"]
    L --> M["write(line)"]
    B -- "否" --> M
    M --> N{"写成功?"}
    N -- "是" --> O["on_written：current_size += line.size()"]
    N -- "否" --> P["err_handler 上报<br/>不累加大小"]

    Q["file_target::write(line)"] --> R{"strategy.decide(line.size(), false)<br/>now >= next_rotation ?"}
    R -- "是" --> S["flush / close<br/>切到 {stem}_{YYYY-MM-DD}{ext}<br/>reopen 成功后 on_opened 提交边界"]
    R -- "否" --> T["write(line)"]
    S --> T
    T --> U{"写成功?"}
    U -- "是" --> V["on_written → apply_retention：<br/>created_files 超过 max_files 时删最旧"]
    U -- "否" --> W["err_handler 上报"]
```
