// 环境变量文本的解析：`name=level,name=level` 进，纯数据出。
//
// 本分区不读 getenv、不碰 `Registry`、不做 I/O——唯一有深度的逻辑（大小写、非法项
// 汇总、空段与同名覆盖）因此可以直接单测。带副作用的入口 `load_env_levels()` 在
// `:logging`：它只是「解析 + 应用 + 上报」的一次组合，读环境的时机由调用方决定。
export module ylog:config;

import std;

import :level;

namespace ylog {

// 一条可应用的级别覆盖。
export struct LevelOverride {
    std::string name;
    Level level{Level::Off};
};

// 一次解析的结果：能应用的按出现顺序排列（同名后者覆盖前者），认不出的留在 rejected。
export struct LevelOverrides {
    std::vector<LevelOverride> entries;
    std::vector<std::string> rejected;
};

// 纯解析。空段（末尾逗号、全空白）不算非法值；`name=` 或 `=level` 算。
export auto parse_level_overrides(std::string_view text) -> LevelOverrides;

// 非法项汇总成一条上报文本：一次调用只报一次，调用方拼错整串变量时也不会刷屏。
export auto describe_rejected(std::string_view var, const LevelOverrides& overrides) -> std::string;

}  // namespace ylog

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

}  // namespace detail

auto parse_level_overrides(std::string_view text) -> LevelOverrides {
    auto result = LevelOverrides{};

    for (auto part : std::views::split(text, ',')) {
        auto entry = detail::trim(std::string_view(part.begin(), part.end()));
        if (entry.empty()) {
            continue;
        }

        const auto separator = entry.find('=');
        if (separator == std::string_view::npos) {
            result.rejected.emplace_back(entry);
            continue;
        }

        const auto target = detail::trim(entry.substr(0, separator));
        const auto level = detail::parse_level(detail::trim(entry.substr(separator + 1)));
        if (target.empty() || !level.has_value()) {
            result.rejected.emplace_back(entry);
            continue;
        }

        result.entries.push_back({.name = std::string(target), .level = *level});
    }
    return result;
}

auto describe_rejected(std::string_view var, const LevelOverrides& overrides) -> std::string {
    auto listed = std::string{};
    for (const auto& entry : overrides.rejected) {
        listed += std::format("{}\"{}\"", listed.empty() ? "" : "、", entry);
    }
    return std::format("{} 中忽略 {} 个非法项（应为 name=level）: {}", var,
                       overrides.rejected.size(), listed);
}

}  // namespace ylog
