# 异步文本缓冲在 staging / 槽位 / 批次之间互换

> 本 ADR 只改 `OwnedMessage` 的文本所有权传递方式，不改 ADR-0014 的无锁环、位置即序号、
> 槽位戳与内存序。容量唤醒策略在 [ADR-0016](0016-capacity-wakeup-policy.md) 中单独记录。

阶段 3 的无锁环把单生产者推进到约 4.3 M 条/秒（1M、devnull），但 CPU 与墙钟火焰图
显示瓶颈换到了内存管理：

| 观察 | 生产者 | 消费者 |
|---|---|---|
| `std::vformat` | 54.6% 墙钟 | — |
| `string::_M_mutate` / `operator new` | 39.9% / 38.5% | — |
| glibc malloc/free 内部 | 37.8% | 36.1% |
| futex（`__lll_lock_*`） | 24.9% | 39.9% |

原因是 `AsyncLogger::log` 用 `std::format` 返回一条新 `std::string`（约 46 B，超过 SSO，
`vformat` 内部按 15→30→60 扩容），文本随 `OwnedMessage` move 进队列，最终由工作线程在
`batch.clear()` 时释放。生产者分配、消费者释放构成跨线程 remote free，命中 glibc arena
锁，于是两侧各有一大块时间在 malloc 内部与 futex 上。

阶段 2b 曾尝试「线程局部缓冲 + 回收池 `assign`」，实测回退：`assign` 在队列锁内，
回收池元数据跨线程来回弹缓存行（见 `specs/async-handoff-tax.md`）。本 ADR 复用其
「零分配」目标，但换掉所有权传递方式。

## 决策

- **三段缓冲互换**：文本缓冲只在三个持有者之间用 `std::string::swap` 传递——
  1. 生产者的线程局部 staging `OwnedMessage`；
  2. 无锁环的槽位 `OwnedMessage`；
  3. 工作线程的**预分配批次条目** `OwnedMessage`（`max_batch` 份）。

  没有任何一方销毁缓冲；`swap` 是 noexcept，不分配、不拷贝。
- **生产者**：`std::format_to` 直接追加进 staging 的文本缓冲（清空但保留容量），
  再用 `Message` header 接上时间戳/线程 id/来源。入队成功时 `try_push` 把 staging 与
  槽位互换：槽位拿到新文本，staging 拿到该槽位上一代留下、仍保有容量的缓冲。
- **消费者**：`try_pop` 认领位置后把槽位消息与批次条目互换，**随后立刻**把槽位戳写回
  `writable_stamp(position + capacity)`。认领即释放，槽位对生产者立即可写，因此：
  - `reserved()` / `empty()` / `Block` 的容量谓词与 `stop()` 判据**保持原语义**；
  - 不存在「已认领未释放」的第三态，也不需要改 `2p / 2p+1` 的槽位戳编码；
  - `OverrunOldest` 仍可在环满时由生产者驱逐未被认领的最旧一条。
- **批次跨批保留**：工作线程 `run()` 的批次数组在栈上（每个 worker 一份）一次分配、
  跨批复用；投递完不销毁条目，下一批从下标 0 开始互换覆盖。消费者稳态因此不再
  `free` 文本。
- **来源字符串随缓冲互换**：临时 `SourceLocation` 的 file / function 由 `OwnedMessage`
  复制；互换时连同文本一起交换。投递视图在互换之后从批次条目重建，因此不会指向
  已被生产者复用的槽位存储。
- **长消息不保留容量**：文本容量超过 512 B 时，批次条目在投递后收缩（与空串互换），
  避免 `queue_capacity × 最大消息长度` 的内存放大。超过 512 B 的消息允许逐条分配。
- **丢弃路径**：`DiscardNew` / 停机后拒绝 / `OverrunOldest` 驱逐会把文本从 staging 或
  槽位移出用于上报，这一条路径允许分配，且不保留该缓冲。

## 内存序

沿用 ADR-0014 的表，不新增原子量。关键是互换发生在**槽位戳发布/回收的临界区内**：

| 操作 | 序 | 理由 |
|---|---|---|
| `try_push`：CAS 抢占位置 → 与 staging 互换 → 发布 `readable_stamp` | 发布 `seq_cst`（不变） | 工作线程只有在看到发布后才会读槽位内容；互换先于发布完成。 |
| `try_pop`：CAS 抢占位置 → 与批次条目互换 → 写回 `writable_stamp(position + capacity)` | 写回 `release`（不变） | 互换先于写回完成；生产者看到可写戳时，槽位已经腾空。 |
| `try_evict`：CAS 抢占位置 → 移出文本 → 写回可写戳 | 同上 | 与既有驱逐路径一致。 |

`swap` 本身是普通内存操作，不需要额外栅栏；可见性由槽位戳的 `seq_cst` 发布与
`release` 写回承担。

## Considered Options

- **保持 `std::format` + move（现状）**：每条 2–3 次分配 + 一次跨线程 free；火焰图已证明
  它是两侧最大单项之一。
- **延迟释放槽位（认领后等投递完再写回可写戳）**：能省掉 move，但会引入「已认领」第三态，
  容量 1 时生产者会提前阻塞（现有 `BlocksProducerWhenQueueIsFull` 会挂），`OverrunOldest`
  也无法驱逐在飞槽位；且 `2p / 2p+1` 的戳编码没有空位可放第三态。
- **线程局部缓冲 + 回收池（阶段 2b）**：已实测回退，跨线程池元数据争用大于省下的分配。
- **每槽内原位读、投递完再释放**：同样破坏容量语义，理由同上。

## Consequences

- 稳态（消息 ≤ 512 B）生产者与消费者均无 `malloc/free`；生产者不再出现 `_M_mutate`。
  验收另加「替换全局 `operator new` 计数」的测试，而不是只看火焰图。
- **线程局部 staging 不支持同线程重入**：自定义 formatter 或 `err_handler` 在同一线程
  再次 `log()` 会复用并覆盖 staging，与同步路径的 `payload_buffer` 约定一致。该约束
  写入 `AsyncLogger::log` 注释与 GLOSSARY。
- 消息文本在 staging、槽位、批次条目之间流转，最多同时存在
  `queue_capacity + max_batch + 生产者数` 份缓冲。常驻内存按
  `queue_capacity × (sizeof(Cell) + 保留容量 + 2 × SSO)` 估算；8192 容量、512 B 上限
  约 4–5 MiB。
- 容量、覆盖、丢弃、屏障与停机的可观察语义全部不变；`Message` 仍是视图，
  `OwnedMessage` 仍是文本在队列期间的唯一持有者。
- 异长消息会在容量不足时增长一次分配；超过 512 B 的消息**投递后**不保留容量。
  积压期间，队列里仍可能同时存在最多 `queue_capacity` 条长消息的真实文本，这部分
  内存不因收缩而消失；收缩只保证「历史长消息不会永久抬高常驻容量」。
