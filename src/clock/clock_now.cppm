// 取时与换算的窄叶子：给「不是 Message 的调用方」一次墙钟，以及 `Timestamp` → 墙钟的
// 唯一换算点。
//
// 公开面（formatter 的 `%e` 族初值、按日 sink 的换日判断）只需要这两个函数，不需要
// 认识 `ylog:clock` 那个把三种实现收在一起的聚合分区——聚合只为创建期分派服务
// （见卡 #4）。所以取时留在这里，聚合与实现分区反过来都不依赖它。
//
// 它是实现分区：`now()` 与 `resolve()` 的名字由 `:clock.types` 的导出声明给出，
// 模块外看不到这个分区。
module ylog:clock.now;

import std;

import :clock.types;
import :clock.tsc;

namespace ylog {

// `ylog:clock.types` 中声明的公开换算入口。tsc 为零表示捕获时已经换算好
// （System / User / TSC 回退）；真实换算留在 :clock.tsc 里。
auto resolve(Timestamp timestamp) noexcept -> std::chrono::system_clock::time_point {
    return timestamp.is_tsc() ? detail::resolve_tsc(timestamp.tsc) : timestamp.value;
}

namespace detail {

// 给不是 Message 的调用方（按日 sink、formatter 初始化）直接取墙钟。
// TSC 实现只在模块内部可见，这里是唯一的取时入口。
auto now() noexcept -> std::chrono::system_clock::time_point { return resolve(capture()); }

}  // namespace detail
}  // namespace ylog
