export module ylog:mdc;

import std;
import :detail.mdc_text;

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

namespace detail {

// 线程局部上下文的唯一存储：字段按 key 升序保存（裸 `std::map` 的迭代顺序与
// spdlog 的 `mdc_map_t` 一致），视图数组在每次改动后整体重建。
// 视图指向字段副本，复制或改写副本会让旧视图悬垂，因此重建点必须紧跟改动点。
class mdc_storage {
public:
    // 已存在的 key 覆盖值，不改变顺序。
    auto put(std::string_view key, std::string_view value) -> void {
        fields_.insert_or_assign(std::string{key}, std::string{value});
        rebuild_views();
    }

    // 不存在的 key 返回空串，与 spdlog 的 mdc::get 一致。
    auto get(std::string_view key) const -> std::string {
        if (auto found = fields_.find(key); found != fields_.end()) {
            return found->second;
        }
        return {};
    }

    auto context() const -> const std::map<std::string, std::string, std::less<>>& {
        return fields_;
    }

    auto clear() -> void {
        fields_.clear();
        views_.clear();
    }

    auto snapshot() const -> MdcSnapshot { return MdcSnapshot{views_}; }

private:
    auto rebuild_views() -> void {
        views_.clear();
        views_.reserve(fields_.size());
        for (const auto& [key, value] : fields_) {
            views_.push_back(MdcField{key, value});
        }
    }

    // 异质比较（std::less<>）让 get 不必为查找构造临时 std::string。
    std::map<std::string, std::string, std::less<>> fields_;
    std::vector<MdcField> views_;
};

// 线程局部的唯一入口。惰性构造：线程第一次访问时才创建空的 map / vector（都不分配
// 堆内存），此后空态捕获只多一次线程局部访问。刻意不写成 inline——inline 函数里的
// thread_local 会把 __cxa_thread_atexit 守卫编进每个调用方 TU（理由同 :staging 的
// payload_text）。
auto storage() -> mdc_storage& {
    thread_local mdc_storage context;
    return context;
}

}  // namespace detail

namespace mdc {

// 写入或覆盖当前线程的一条上下文。
export auto put(std::string_view key, std::string_view value) -> void {
    detail::storage().put(key, value);
}

// 读取当前线程的一条上下文；不存在时返回空串。
export auto get(std::string_view key) -> std::string { return detail::storage().get(key); }

// 当前线程上下文的渲染形式 `k1:v1 k2:v2`；空上下文返回空串。
// 单条 `key:value` 的拼法与 `%&` / `%+` 共用 detail::append_mdc_pair。
export auto get_context() -> std::string {
    auto result = std::string{};
    for (const auto& [key, value] : detail::storage().context()) {
        if (!result.empty()) {
            result.push_back(' ');
        }
        detail::append_mdc_pair(result, key, value);
    }
    return result;
}

// 清空当前线程的上下文。已入队的异步消息持有自己的快照，不受影响。
export auto clear() -> void { detail::storage().clear(); }

// 当前线程上下文的零拷贝快照：空上下文返回默认构造（不分配）。
// 快照借用线程局部上下文，在下一次 put / clear 之后失效；因此在 formatter、
// err_handler 这类投递期回调里改动上下文属于不支持的重入，与 staging 的缓冲约定一致。
export auto snapshot() -> MdcSnapshot { return detail::storage().snapshot(); }

}  // namespace mdc

}  // namespace ylog
