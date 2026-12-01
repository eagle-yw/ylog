export module ylog:logging;

import std;
import :level;
import :logger;
import :registry;

namespace ylog {

// 默认 logger 就是 Registry 中名为 default 的常驻槽位。槽位与它的初始 sink 集合都由
// Registry::default_logger() 建立，实例归 Registry 持有，且 drop("default") 被拒绝。
//
// 这里不缓存引用：槽位可以被替换（Registry::replace_default_logger），函数内静态引用
// 会一直指着替换之前那个对象。热路径的无锁取用改由 Registry 内部维护的当前对象指针
// 提供——缓存只有放在替换发生的地方，才能在替换时原子更新。
//
// 分区名不能叫 default：它是关键字，模块分区名只接受标识符。本分区与 :logger 分开，
// 是因为 :registry 依赖 :logger，写进 :logger 会造成分区循环。
export auto default_logger() -> Logger& { return Registry::instance().default_logger(); }

export auto set_level(Level target) -> void { default_logger().set_level(target); }
export auto set_pattern(std::string_view pattern) -> void { default_logger().set_pattern(pattern); }

export template <typename... Args>
auto log(SourceLocation loc, Level level, std::format_string<Args...> fmt, Args&&... args) -> void {
    default_logger().log(loc, level, fmt, std::forward<Args>(args)...);
}

export template <typename... Args>
auto trace(SourceLocation loc, std::format_string<Args...> fmt, Args&&... args) -> void {
    // 六个自由函数只做名字转发：级别映射唯一一份在 BasicLogger 的成员里。
    default_logger().trace(loc, fmt, std::forward<Args>(args)...);
}

export template <typename... Args>
auto debug(SourceLocation loc, std::format_string<Args...> fmt, Args&&... args) -> void {
    default_logger().debug(loc, fmt, std::forward<Args>(args)...);
}

export template <typename... Args>
auto info(SourceLocation loc, std::format_string<Args...> fmt, Args&&... args) -> void {
    default_logger().info(loc, fmt, std::forward<Args>(args)...);
}

export template <typename... Args>
auto warning(SourceLocation loc, std::format_string<Args...> fmt, Args&&... args) -> void {
    default_logger().warning(loc, fmt, std::forward<Args>(args)...);
}

export template <typename... Args>
auto error(SourceLocation loc, std::format_string<Args...> fmt, Args&&... args) -> void {
    default_logger().error(loc, fmt, std::forward<Args>(args)...);
}

export template <typename... Args>
auto critical(SourceLocation loc, std::format_string<Args...> fmt, Args&&... args) -> void {
    default_logger().critical(loc, fmt, std::forward<Args>(args)...);
}

}  // namespace ylog
