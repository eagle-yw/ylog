export module ylog:logging;

import std;
import :config;
import :level;
import :logger;
import :registry;
import :detail.errors;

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

// 把一批已解析的覆盖落到 Registry 上。未知的名字不是错误：查不到就跳过，不上报。
// 显式接住 Registry&，让「解析」与「应用」之间那条边界是看得见的参数。
export auto apply_level_overrides(Registry& registry, const LevelOverrides& overrides) -> void {
    for (const auto& entry : overrides.entries) {
        if (entry.name == default_logger_name) {
            registry.default_logger().set_level(entry.level);
        } else {
            static_cast<void>(registry.set_level(entry.name, entry.level));
        }
    }
}

// 从环境变量加载按名字的级别配置，格式 `name=level,name=level`。
//
// 为什么是显式入口而不是构造期自动读取：自动读取会把 Registry 的初始化顺序与进程
// 环境绑在一起，启动行为变得不可预期（该读谁的表、何时读、测试里怎么隔离）。这里
// 把时机交给调用方，默认路径因此完全不变。
//
// 为什么非法值不终止进程：配置期错误在 YLOG_NO_EXCEPTIONS 下是 assert + 终止，
// 而环境变量是运行期输入——一个拼错的变量名不该杀掉宿主程序。因此只认「能配的」：
// 非法项与未知级别跳过并上报，未知 logger 名跳过（拼错的名字不是错误），其余合法项
// 照常生效。上报走默认 ErrorHandler：写 stderr，约每秒一条，一次调用里的多个非法项
// 汇总成一条，既不刷屏也不至于被自己的限频吃掉后面的项。
export auto load_env_levels(std::string_view var = "YLOG_LEVEL") -> void {
    // std::getenv 要 NUL 结尾的键；这里为一次配置期查找分配一个字符串是可接受的。
    auto key = std::string(var);
    auto* value = std::getenv(key.c_str());
    if (value == nullptr) {
        return;  // 没设置等于没配置，不是错误
    }

    const auto overrides = parse_level_overrides(value);
    apply_level_overrides(Registry::instance(), overrides);

    if (overrides.rejected.empty()) {
        return;
    }
    // 静态持有一份限频状态：反复调用（例如测试里循环加载）也只按窗口上报。
    static auto report = ylog::detail::errors::make_default_err_handler();
    report(describe_rejected(var, overrides));
}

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
