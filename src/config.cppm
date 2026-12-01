export module ylog:config;

import std;
import :level;
import :registry;
import :detail.errors;

namespace ylog {

namespace detail {

// 两端空白（空格 / 制表 / 换行）不算内容：环境变量里手写的空格不该让一项作废。
constexpr auto trim(std::string_view text) -> std::string_view {
    auto is_space = [](char ch) {
        return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\f' || ch == '\v';
    };
    while (!text.empty() && is_space(text.front())) {
        text.remove_prefix(1);
    }
    while (!text.empty() && is_space(text.back())) {
        text.remove_suffix(1);
    }
    return text;
}

// 严格解析级别名：认不出就交回空，绝不替调用方猜。
//
// 不复用 level_from_string：它把未知文本折算成 Info，正好会把「Verbose」这种拼写
// 错误静默变成一个合法级别——本函数的整个价值就在能把非法值识别出来。名称表只
// 有一份（level_name），大小写不敏感的差别只在这里解释，不在表里再抄一遍。
constexpr auto parse_level(std::string_view text) -> std::optional<Level> {
    auto lower = [](char ch) -> char {
        return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
    };
    auto equals_ignore_case = [lower](std::string_view left, std::string_view right) {
        if (left.size() != right.size()) {
            return false;
        }
        for (auto index = std::size_t{0}; index < left.size(); ++index) {
            if (lower(left[index]) != lower(right[index])) {
                return false;
            }
        }
        return true;
    };

    for (auto index = std::size_t{0}; index < level_count; ++index) {
        if (equals_ignore_case(text, level_name(static_cast<Level>(index)))) {
            return static_cast<Level>(index);
        }
    }
    return std::nullopt;
}

// 非法项汇总成一条上报文本：一次调用只报一次，调用方拼错整串变量时也不会刷屏。
auto describe_rejected(std::string_view var, const std::vector<std::string_view>& rejected)
    -> std::string {
    auto listed = std::string{};
    for (const auto& entry : rejected) {
        listed += std::format("{}\"{}\"", listed.empty() ? "" : "、", entry);
    }
    return std::format("{} 中忽略 {} 个非法项（应为 name=level）: {}", var, rejected.size(),
                       listed);
}

}  // namespace detail

// 从环境变量加载按名字的级别配置，格式 `name=level,name=level`。
//
// 为什么是显式入口而不是构造期自动读取：自动读取会把 Registry 的初始化顺序与进程
// 环境绑在一起，启动行为变得不可预期（该读谁的表、何时读、测试里怎么隔离）。这里
// 把时机交给调用方，默认路径因此完全不变。
//
// 为什么非法值不终止进程：配置期错误在 YLOG_NO_EXCEPTIONS 下是 assert + 终止，
// 而环境变量是运行期输入——一个拼错的变量名不该杀掉宿主程序。因此本函数只认
// 「能配的」：非法项与未知级别跳过并上报，未知 logger 名跳过（拼错的名字不是错误），
// 其余合法项照常生效。上报走默认 ErrorHandler：写 stderr，约每秒一条，一次调用里的
// 多个非法项汇总成一条，既不刷屏也不至于被自己的限频吃掉后面的项。
//
// 同名项后者覆盖前者；空段（末尾逗号、全空白）不是非法值。保留名 default 与其它
// 名字同等对待——它在进程开始时就是同步 Logger，槽位尚未创建时由 default_logger()
// 懒创建，级别随即落到槽位当前对象上。
export auto load_env_levels(std::string_view var = "YLOG_LEVEL") -> void {
    // std::getenv 要 NUL 结尾的键；这里为一次配置期查找分配一个字符串是可接受的。
    auto key = std::string(var);
    auto* value = std::getenv(key.c_str());
    if (value == nullptr) {
        return;  // 没设置等于没配置，不是错误
    }

    auto& registry = Registry::instance();
    auto rejected = std::vector<std::string_view>{};
    auto text = std::string_view(value);

    for (auto part : std::views::split(text, ',')) {
        auto entry = detail::trim(std::string_view(part.begin(), part.end()));
        if (entry.empty()) {
            continue;
        }

        auto separator = entry.find('=');
        if (separator == std::string_view::npos) {
            rejected.push_back(entry);
            continue;
        }

        auto target = detail::trim(entry.substr(0, separator));
        auto level = detail::parse_level(detail::trim(entry.substr(separator + 1)));
        if (target.empty() || !level.has_value()) {
            rejected.push_back(entry);
            continue;
        }

        if (target == default_logger_name) {
            registry.default_logger().set_level(*level);
        } else {
            // 查不到即未知名字：忽略，不上报。
            static_cast<void>(registry.set_level(target, *level));
        }
    }

    if (rejected.empty()) {
        return;
    }

    // 静态持有一份限频状态：反复调用（例如测试里循环加载）也只按窗口上报。
    static auto report = ylog::detail::errors::make_default_err_handler();
    report(detail::describe_rejected(var, rejected));
}

}  // namespace ylog
