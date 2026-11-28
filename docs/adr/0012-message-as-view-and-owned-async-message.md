# Message 是非拥有视图，异步队列持有 OwnedMessage

`Message` 过去同时拥有 `logger_name_` 与 `formatted_` 两份 `std::string`。但同步路径上这两份数据都来自调用栈：logger 名是 `LoggerBase::name_` 的稳定内容，文本是 `std::format` 的临时串；`SinkSet::write` 又是同步消费完才返回。因此同步路径的两次拷贝没有语义价值，只是把「一条日志两次文本分配」固化下来。

## 决策

- `Message` 的 `logger_name_` 与 `formatted_` 改为 `std::string_view`。构造仍是原来的五参数签名，语义从「拷贝」变成「借用」：两者只在本次同步投递期间有效。这与 `Sink::write(std::string_view)` 已有的借用契约一致。
- 同步 `Logger::log` 把格式化结果写进 `:logger` 的 thread_local `payload_buffer()`；预热后每条消息不再为文本分配。该缓冲与 `:sink` 的 `scratch_buffer` 必须分开：`AnySink` 会在自己的 scratch 上格式化整行，共用会先清掉 payload。
  - 写入用一次 `std::format_to(std::back_inserter(payload), …)`：`clear()` 保留容量，稳态不分配。早期版本用 `std::format_to_n` + `resize_and_overwrite` 换取约 10ns 的快速路径，但该回调不允许抛异常（用户 formatter 可以抛），且缓冲不足时会第二次调用 formatter——若两次输出长度不同，结果会被静默截断。正确性优先，快速路径已移除；如需恢复，必须先解决这两个语义问题并补上可变长度 formatter 的回归用例。
  - `payload_buffer()` 刻意写成非 inline：`Logger::log` 是导出模板，inline 的 `thread_local` 会把 `__cxa_thread_atexit` 守卫编进每个实例化它的 TU；调用方若先 include `<cxxabi.h>`（gtest 就是这样）会与导入的声明冲突。
- 异步 `:async.queue` 引入 `detail::OwnedMessage`：header 保存级别、来源、时间戳与生产者线程 id，`text_` 是唯一需要拥有的部分。入队时 `AsyncLogger::log` 先 `std::format`，再用 `Message(..., {})` 捕获元信息，最后 `OwnedMessage(std::move(header), std::move(text))`。
- 投递时用 `Message::with_text()` 把拥有型文本接回视图，不重新捕获线程 id；`%t` 因此仍报告生产者线程。
- 丢弃/覆盖上报的文本由 `OwnedMessage::take_text()` 移出，丢失路径不再多一次拷贝。

## 生命周期

- `formatted`：同步路径指向 thread_local payload 缓冲，`SinkSet::write` 返回后不再有效；异步路径指向 `OwnedMessage::text_`，在工作线程投递期间有效。
- `logger_name`：指向 `LoggerBase::name_`。组件不可移动且名字不可变；异步组件在析构时先排空队列再释放成员，因此工作线程访问期间它始终有效。
- `location`：`std::source_location` 的 `file` / `function` 是静态存储，可跨线程长期借用；显式构造或经 `set_file` / `set_function` 修改后的 `SourceLocation` 一律视为借用调用方存储（`transient == true`），`OwnedMessage` 在入队时复制这两段字符串，投递视图接到副本上。来源字段因此是封装的：修改字符串与更新所有权标记不能分开，避免「字段改了、标记没改」让 worker 读到悬垂内存。
- 公开接口不发布 `Message` 的所有权：没有 API 返回或保存 `Message`，测试与调用方只在构造后立即消费。把临时 `std::string` 的视图传进来再延后使用会悬垂，这一点写进类注释。

## Considered Options

- **只把 formatted 改成按值移动**：省一次拷贝，但同步路径仍为每条消息分配一次文本缓冲。
- **保留拥有型 Message，改用 pmr / 单块 arena**：两次分配变一次，复杂度高，收益只覆盖长 logger 名。
- **让 Message 持有 `std::string` 但格式化直接写进成员**：少一次临时串，但同步路径仍有每条的缓冲分配，达不到零分配。

## Consequences

- 同步路径预热后文本分配为 0；异步路径仍需一次（队列必须拥有文本）。
- 线程局部缓冲按历史最大消息保留容量：偶发的长消息会让该线程此后一直持有一块较大的缓冲，这是零分配的代价。
- 本会话单机 A/B（`bench_latency`，7 次重复的中位数）：`null_sink_st` 89 → 83 ns。数值随负载波动，只用于确认方向。
- `Message` 体积变小，批量出队与队列缓存更友好。
- 公开构造语义变为借用；外部调用方若持有 `Message` 超过调用期即为悬垂。0.x 无兼容承诺（ADR-0001）。
- 重入约束仍是「不支持」：sink 的 write 回调或 formatter 若在同一线程上再次记录日志（无论哪个 logger），会覆盖 thread_local payload；这与 `:sink` 的 `scratch_buffer` 和 `CallbackSink` 的既有约定一致，不是新增能力。
- 与 ADR-0003 的队列契约不冲突：队列只换了消息的存储形态，屏障、停止与上报口径不变。

## Known Divergences

- 无。spdlog 的 `log_msg` / `log_msg_buffer` 是同一形状的两种消息；这里是 `Message` / `detail::OwnedMessage`。
