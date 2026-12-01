// 模块依赖图检查器的命令行外壳：文件系统在这一层，判定逻辑全在 module_graph 模块里。
//
// 用法：
//   module_graph_check <仓库根>              比对声明表与实际 import，失败退出 1
//   module_graph_check --emit                打印 README 用的 mermaid 视图
//   module_graph_check --emit --write        只重写 README 哨兵之间那一块，从不改声明表
//   module_graph_check --suggest             打印可粘进声明表的缺行（不含 why，理由只能人写）
import std;

import module_graph;

namespace {

auto read_text(const std::filesystem::path& path) -> std::optional<std::string> {
    auto stream = std::ifstream{path};
    if (!stream) {
        return std::nullopt;
    }
    return std::string{std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
}

auto write_text(const std::filesystem::path& path, std::string_view text) -> bool {
    auto stream = std::ofstream{path, std::ios::binary | std::ios::trunc};
    if (!stream) {
        return false;
    }
    stream.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(stream);
}

// `src/` 下的模块文件，路径相对 `src/`，与 `src/CMakeLists.txt` 的写法一致。
auto collect_sources(const std::filesystem::path& root) -> std::vector<std::string> {
    auto found = std::vector<std::string>{};
    const auto base = root / "src";
    auto error = std::error_code{};
    for (auto entry = std::filesystem::recursive_directory_iterator{base, error};
         !error && entry != std::filesystem::recursive_directory_iterator{}; ++entry) {
        if (entry->path().extension() != ".cppm") {
            continue;
        }
        found.push_back(std::filesystem::relative(entry->path(), base, error).generic_string());
    }
    std::ranges::sort(found);
    return found;
}

// `set(YLOG_MODULE_SOURCES ...)` 里的相对路径，去掉 `${CMAKE_CURRENT_SOURCE_DIR}/` 前缀。
auto parse_module_list(std::string_view text) -> std::vector<std::string> {
    constexpr auto prefix = std::string_view{"${CMAKE_CURRENT_SOURCE_DIR}/"};
    auto entries = std::vector<std::string>{};
    auto inside = false;

    while (!text.empty()) {
        const auto break_at = text.find('\n');
        auto line = text.substr(0, break_at);
        text = break_at == std::string_view::npos ? std::string_view{} : text.substr(break_at + 1);

        if (!inside) {
            inside = line.find("set(YLOG_MODULE_SOURCES") != std::string_view::npos;
            continue;
        }
        const auto first = line.find_first_not_of(" \t\r");
        if (first == std::string_view::npos) {
            continue;
        }
        line = line.substr(first);
        if (line.starts_with(')')) {
            break;
        }
        const auto last = line.find_last_not_of(" \t\r");
        line = line.substr(0, last + 1);
        if (line.starts_with(prefix)) {
            line = line.substr(prefix.size());
        }
        entries.push_back(std::string{line});
    }
    std::ranges::sort(entries);
    return entries;
}

// `src/` 之外的调用方（测试、示例、基准），只用来查「有没有人绕过 facade」。
auto collect_external(const std::filesystem::path& root)
    -> std::vector<std::pair<std::string, std::string>> {
    auto found = std::vector<std::pair<std::string, std::string>>{};
    for (const auto* directory : {"test", "example", "bench"}) {
        auto error = std::error_code{};
        const auto base = root / directory;
        if (!std::filesystem::exists(base)) {
            continue;
        }
        for (auto entry = std::filesystem::recursive_directory_iterator{base, error};
             !error && entry != std::filesystem::recursive_directory_iterator{}; ++entry) {
            const auto extension = entry->path().extension();
            if (extension != ".cpp" && extension != ".cppm") {
                continue;
            }
            if (auto text = read_text(entry->path())) {
                found.emplace_back(entry->path().generic_string(), std::move(*text));
            }
        }
    }
    return found;
}

auto emit_block(const std::filesystem::path& root) -> std::optional<std::string> {
    auto units = std::vector<module_graph::unit>{};
    for (const auto& relative : collect_sources(root)) {
        const auto text = read_text(root / "src" / relative);
        if (!text) {
            return std::nullopt;
        }
        auto parsed = module_graph::parse_unit(*text);
        if (!parsed) {
            return std::nullopt;
        }
        units.push_back(std::move(*parsed));
    }
    return module_graph::emit_mermaid(module_graph::build_graph(units));
}

}  // namespace

auto main(int argc, char** argv) -> int {
    auto root = std::filesystem::path{"."};
    auto emit = false;
    auto write = false;
    auto suggest = false;

    for (auto index = 1; index < argc; ++index) {
        const auto argument = std::string_view{argv[index]};
        if (argument == "--emit") {
            emit = true;
        } else if (argument == "--write") {
            write = true;
        } else if (argument == "--suggest") {
            suggest = true;
        } else {
            root = std::filesystem::path{std::string{argument}};
        }
    }

    if (emit) {
        const auto block = emit_block(root);
        if (!block) {
            std::cout << "生成模块图失败：src/ 下有无法解析的模块单元\n";
            return 1;
        }
        if (!write) {
            std::cout << *block;
            return 0;
        }
        const auto readme_path = root / "docs/architecture/README.md";
        const auto readme = read_text(readme_path);
        if (!readme) {
            std::cout << "读不到 " << readme_path.generic_string() << '\n';
            return 1;
        }
        auto replaced = module_graph::replace_generated_block(*readme, *block);
        if (!replaced) {
            std::cout << "README 里找不到 module-graph 哨兵\n";
            return 1;
        }
        if (!write_text(readme_path, *replaced)) {
            std::cout << "写不回 " << readme_path.generic_string() << '\n';
            return 1;
        }
        std::cout << "已重写 " << readme_path.generic_string() << " 的模块图\n";
        return 0;
    }

    auto problems = 0;
    auto report = [&problems](const std::vector<module_graph::diagnostic>& diagnostics) {
        for (const auto& problem : diagnostics) {
            std::cout << "  · " << problem.text << '\n';
            ++problems;
        }
    };

    std::cout << "== 模块单元 ==\n";
    auto units = std::vector<module_graph::unit>{};
    auto present = std::vector<std::string>{};
    auto sources = std::vector<std::pair<std::string, std::string>>{};
    for (const auto& relative : collect_sources(root)) {
        const auto text = read_text(root / "src" / relative);
        if (!text) {
            std::cout << "  · 读不到 src/" << relative << '\n';
            ++problems;
            continue;
        }
        sources.emplace_back(relative, *text);
        auto parsed = module_graph::parse_unit(*text);
        if (!parsed) {
            for (const auto& problem : parsed.error()) {
                std::cout << "  · src/" << relative;
                if (problem.line != 0) {
                    std::cout << ':' << problem.line;
                }
                std::cout << ": " << problem.text << '\n';
                ++problems;
            }
            continue;
        }
        units.push_back(std::move(*parsed));
        present.push_back(relative);
    }
    const auto actual = module_graph::build_graph(units);

    std::cout << "== 声明表 ==\n";
    auto declared = module_graph::declaration{};
    auto table_parsed = false;
    const auto table_path = root / "docs/architecture/module-graph.txt";
    if (const auto table = read_text(table_path)) {
        auto parsed = module_graph::parse_declaration(*table);
        if (!parsed) {
            for (const auto& problem : parsed.error()) {
                std::cout << "  · docs/architecture/module-graph.txt:" << problem.line << ": "
                          << problem.text << '\n';
                ++problems;
            }
        } else {
            declared = std::move(*parsed);
            table_parsed = true;
        }
    } else {
        std::cout << "  · 读不到 docs/architecture/module-graph.txt\n";
        ++problems;
    }

    std::cout << "== 比对 ==\n";
    if (table_parsed) {
        report(module_graph::check(declared, actual));
    } else {
        // 表没解析成功就别比对：否则一行笔误会放大成每条边都「没声明」。
        std::cout << "  · 声明表无法解析，跳过比对\n";
    }

    std::cout << "== 模块表 ==\n";
    if (const auto cmake = read_text(root / "src/CMakeLists.txt")) {
        report(module_graph::check_module_list(parse_module_list(*cmake), present));
    } else {
        std::cout << "  · 读不到 src/CMakeLists.txt\n";
        ++problems;
    }

    std::cout << "== 外部调用方 ==\n";
    for (const auto& [path, text] : collect_external(root)) {
        for (const auto& name : module_graph::find_external_partition_imports(text)) {
            std::cout << "  · " << path << " 直接 import 了 `" << name
                      << "`，src/ 之外只能 `import ylog`\n";
            ++problems;
        }
    }

    std::cout << "== 注释提及 ==\n";
    for (const auto& [relative, text] : sources) {
        const auto mentions = module_graph::find_partition_mentions(text);
        for (const auto& problem : module_graph::check_mentions(mentions, actual)) {
            std::cout << "  · src/" << relative;
            if (problem.line != 0) {
                std::cout << ':' << problem.line;
            }
            std::cout << ": " << problem.text << '\n';
            ++problems;
        }
    }

    std::cout << "== README 模块图 ==\n";
    if (const auto readme = read_text(root / "docs/architecture/README.md")) {
        const auto block = module_graph::emit_mermaid(actual);
        const auto expected = module_graph::replace_generated_block(*readme, block);
        if (!expected) {
            std::cout << "  · README 里找不到 module-graph 哨兵\n";
            ++problems;
        } else if (*expected != *readme) {
            std::cout << "  · 图与代码不同步（运行 module_graph_check --emit --write）\n";
            ++problems;
        }
    } else {
        std::cout << "  · 读不到 docs/architecture/README.md\n";
        ++problems;
    }

    if (suggest) {
        std::cout << "\n== 可粘进声明表的缺行（理由只能人写）==\n";
        if (!table_parsed) {
            std::cout << "声明表无法解析，没有可信的差集\n";
        } else {
            for (const auto& e : actual.edges) {
                if (!std::ranges::binary_search(declared.edges, e)) {
                    std::cout << e.from << " -> " << e.to << '\n';
                }
            }
        }
    }

    if (problems == 0) {
        std::cout << "\n模块依赖图检查通过：" << actual.partitions.size() << " 个单元，"
                  << actual.edges.size() << " 条边\n";
        return 0;
    }
    std::cout << "\n模块依赖图检查未通过：" << problems << " 项\n";
    return 1;
}
