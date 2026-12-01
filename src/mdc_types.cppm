// MDC 的值类型：一条字段的借用视图（`MdcField`）与一条消息捕获到的快照（`MdcSnapshot`）。
//
// 它们必须比三个消费方都低：线程局部设施 `ylog:mdc` 产出快照，`ylog:message` 把快照
// 放进 MessageFields，`ylog:detail.mdc_text` 只负责把一条字段拼成 `key:value`。
// 定义在接口分区 `:mdc` 会让拼接器反过来 import 整个线程局部设施，环只能靠 string_view
// 绕开（见卡 #2）；所以值类型自成叶子，只认识 std。
//
// 公开面仍然是 `:mdc` 一个入口：它 `export import` 本分区，facade 只导出 `:mdc`。
export module ylog:mdc.types;

import std;

namespace ylog {

// MDC 里一条字段的视图。key / value 借用快照的所有者——同步路径是线程局部上下文，
// 异步路径是拥有型消息里的副本——只在快照存活期间有效。
export struct MdcField {
    std::string_view key;
    std::string_view value;
};

// 一条消息携带的 MDC 快照：条目的借用视图，按 key 升序（与 spdlog 的 std::map 同序）。
// 空态就是默认构造：不分配、不引用计数、不做原子操作，捕获时只有一次线程局部访问。
export class MdcSnapshot {
public:
    MdcSnapshot() = default;
    explicit MdcSnapshot(std::span<const MdcField> fields) : fields_(fields) {}

    auto empty() const -> bool { return fields_.empty(); }
    auto size() const -> std::size_t { return fields_.size(); }
    auto fields() const -> std::span<const MdcField> { return fields_; }

private:
    std::span<const MdcField> fields_{};
};

}  // namespace ylog
