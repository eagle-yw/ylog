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

    D -- "AsyncLogger" --> J["std::format 生成拥有型文本"]
    J --> K["构造 Message header<br/>移入 OwnedMessage"]
    K --> L["QueueBarrier::admit"]
    L --> M{"入队结果"}
    M -- "成功 / 覆盖" --> N["通知 worker"]
    M -- "丢弃 / 拒绝" --> O["锁外 err_handler 上报"]
    N --> P["worker next_work"]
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
    D -- "Logger" --> E["格式化到 payload_buffer"]
    E --> F["Message(level, name, loc, payload)"]
    F --> G["sink_set().write(message)"]
    G --> H{"level >= flush_level()"}
    H -- "是" --> I["flush()"]
    H -- "否" --> J["返回"]
    I --> J

    D -- "AsyncLogger" --> K["std::format 生成文本"]
    K --> L["Message header + OwnedMessage"]
    L --> M["queue_.admit(...)"]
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
    A["admit(message, flush_on_arrival)"] --> B{"stopping_ ?"}
    B -- "是" --> R1["outcome = rejected<br/>take_text()"]
    B -- "否" --> C{"overflow_policy"}

    C -- "Block" --> D{"队列有空位?"}
    D -- "是" --> PUSH["push_locked：分配序号 seq++"]
    D -- "否" --> E["cv_space_.wait<br/>等待 stopping_ 或空位"]
    E --> F{"stopping_ ?"}
    F -- "是" --> R1
    F -- "否" --> D

    C -- "OverrunOldest" --> G{"队列已满?"}
    G -- "否" --> PUSH
    G -- "是" --> H["evict_oldest_locked<br/>outcome = overran<br/>lost = 被覆盖文本"]
    H --> PUSH

    C -- "DiscardNew" --> I{"队列已满?"}
    I -- "否" --> PUSH
    I -- "是" --> R2["outcome = discarded<br/>take_text()"]

    PUSH --> J{"flush_on_arrival?"}
    J -- "是" --> K["flush_target_ = max(flush_target_, seq + 1)"]
    J -- "否" --> L["解锁"]
    K --> L
    L --> M["notify worker"]
    M --> N["返回 admission"]
    R1 --> N
    R2 --> N
    N --> P{"result == enqueued ?"}
    P -- "是" --> Q["返回，无上报"]
    P -- "否" --> O["AsyncLogger 在锁外上报 lost"]
```

## 4. 工作线程调度

```mermaid
flowchart TD
    A["next_work(token, batch)"] --> B["lock mutex_"]
    B --> C["cv_ready_.wait<br/>队列非空 或 有未结算屏障目标"]
    C --> D{"最早的待结算边界<br/>(flush_requests_ 最早项 / flush_target_)<br/>processed_sequence_ >= 边界?"}
    D -- "是" --> E["unlock<br/>返回 flush(boundary)"]
    D -- "否" --> F{"队列非空?"}
    F -- "是" --> G["count = min(size, 64, 边界 - 队首序号)"]
    G --> H["取 count 条到 batch<br/>记录 last_sequence"]
    H --> I["unlock<br/>notify 空间<br/>返回 deliver"]
    F -- "否" --> J{"stop_requested?"}
    J -- "否" --> C
    J -- "是" --> K["worker_finished_ = true"]
    K --> L["unlock<br/>notify_all<br/>返回 finished"]
```

## 5. Flush 与 flush_on

```mermaid
flowchart TD
    A["flush()"] --> B["arm_barrier：target = next_sequence_"]
    B --> C{"worker_finished_ ?"}
    C -- "是" --> D["worker_gone<br/>调用线程直接 flush_sinks()"]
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

    B -- "异步路径：sink write / flush 抛错" --> G["guard_call 捕获<br/>或 sink 内部流状态检查"]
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
    A["AnySink::write(message)"] --> B["formatter_->format(message, scratch)"]
    B --> C["取 formatter_->color_range()"]
    C --> D{"sink.color_mode() != Never ?"}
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
    A["RotatingFileSink::write(line)"] --> B{"current_size_ + line.size() > max_size ?"}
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
    K -- "否" --> L["reopen(filename, truncate)<br/>current_size_ = 0"]
    L --> M["write(line)"]
    B -- "否" --> M
    M --> N{"写成功?"}
    N -- "是" --> O["current_size_ += line.size()"]
    N -- "否" --> P["err_handler 上报<br/>不累加大小"]

    Q["DailyFileSink::write(line)"] --> R{"now >= next_rotation_ ?"}
    R -- "是" --> S["close<br/>切换 {stem}_{YYYY-MM-DD}{ext}<br/>reopen<br/>计算下一个 00:00"]
    R -- "否" --> T["write(line)"]
    S --> T
    T --> U{"写成功?"}
    U -- "是" --> V["apply_retention_：<br/>created_files_ 超过 max_files 时删最旧"]
    U -- "否" --> W["err_handler 上报"]
```
