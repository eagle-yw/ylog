// 模块依赖图的纯文本层：解析 `src/**/*.cppm` 与 `docs/architecture/module-graph.txt`，
// 双向比对两者，并生成文档用的 mermaid 视图。
//
// 这个模块不碰文件系统、不抛异常：诊断一律以值返回，好让 ctest 条目与文档生成共用同一份
// 判定逻辑，而无异常构建里也能照常编译（见 test/CMakeLists.txt 的说明）。
export module module_graph;

import std;

export namespace module_graph {

// 一条 import 边：from 依赖 to，两端都是完整模块名（`ylog:async.queue`）。
struct edge {
    std::string from;
    std::string to;

    friend auto operator<=>(const edge&, const edge&) = default;
};

// line 为 0 表示该诊断不针对某一行。
struct diagnostic {
    std::size_t line{};
    std::string text;
};

// 声明表：边按 (源, 目标) 升序排列，reasons 与之平行，空串表示该边没写理由。
struct declaration {
    std::vector<edge> edges;
    std::vector<std::string> reasons;
};

// 解析声明表文本。语法错误、乱序、重复、空 `why:` 都是诊断，不是异常。
auto parse_declaration(std::string_view text)
    -> std::expected<declaration, std::vector<diagnostic>>;

// 一个模块单元。imports 里是展开后的完整模块名，`import :message` 按主模块名补齐；
// exported 是其中带 `export` 的那部分，主接口单元靠它声明公开面。
struct unit {
    std::string module;
    std::vector<std::string> imports;
    std::vector<std::string> exported;
};

// 解析单个 `.cppm` 的 `module` 与 `import` 行。
//
// 三条隐式前提在这里变成硬诊断，因为它们一旦破了，检查器会安静地少看一条边：
// `import` 出现在 `#if` 块内、缺 `module` 声明、两次 `module` 声明。
auto parse_unit(std::string_view text) -> std::expected<unit, std::vector<diagnostic>>;

// 全部单元合并后的实际依赖图。partitions 只含真有 `module` 声明的单元，
// public_partitions 是主接口单元（`ylog`）导出的那批；边按 (源, 目标) 升序去重。
struct graph {
    std::vector<std::string> partitions;
    std::vector<edge> edges;
    std::vector<std::string> public_partitions;
};

auto build_graph(const std::vector<unit>& units) -> graph;

// 双向比对声明与代码，并检查跨公开/实现边界的边是否写了 `why:`。
// `detail.*` 与主接口单元自身不参与边界判定：前者是内部支撑，后者就是公开面本身。
auto check(const declaration& declared, const graph& actual) -> std::vector<diagnostic>;

// 文档视图：按最长路径秩分组的传递归约图。图是视图，声明表才是契约——
// 归约掉的冗余边（`a → c` 由 `a → b → c` 推出）仍然留在声明表里。
auto emit_mermaid(const graph& actual) -> std::string;

// README 里由 emit 维护的那一块的边界标记；`check` 比对这两行之间的内容。
inline constexpr auto block_begin = std::string_view{"<!-- module-graph:begin -->"};
inline constexpr auto block_end = std::string_view{"<!-- module-graph:end -->"};

// 把 body 塞进哨兵之间，其余原文不动；找不到哨兵时返回空。
auto replace_generated_block(std::string_view document, std::string_view body)
    -> std::optional<std::string>;

// `src/CMakeLists.txt` 的模块表与实际文件必须一一对应：漏登记一个 `.cppm`，
// 它的边就永远不会被检查看到。
auto check_module_list(const std::vector<std::string>& listed,
                       const std::vector<std::string>& present) -> std::vector<diagnostic>;

// `src/` 之外的调用方只许 `import ylog`，不得直接 import 具体分区。
auto find_external_partition_imports(std::string_view text) -> std::vector<std::string>;

// 注释里用反引号写出的分区名，例如 `` `ylog:clock.now` ``。
// 只认反引号包裹的完整名：散文里不带反引号的提及不检查，`ylog::detail::foo` 这种
// 命名空间限定名也不算——它们不指向分区。
struct mention {
    std::size_t line{};
    std::string name;
};

auto find_partition_mentions(std::string_view text) -> std::vector<mention>;

// 提及必须指向存在的分区：注释写着「定义在 `:foo`」而 foo 已被改名或删掉时，这里会红。
// 这是 import 图管不到的那一半——它管边，这条管叙述。
auto check_mentions(const std::vector<mention>& mentions, const graph& actual)
    -> std::vector<diagnostic>;

}  // namespace module_graph

namespace module_graph {

namespace {

auto trim(std::string_view text) -> std::string_view {
    constexpr auto blanks = std::string_view{" \t\r\n"};
    const auto first = text.find_first_not_of(blanks);
    if (first == std::string_view::npos) {
        return {};
    }
    const auto last = text.find_last_not_of(blanks);
    return text.substr(first, last - first + 1);
}

auto is_partition_char(char value) -> bool {
    return (value >= 'a' && value <= 'z') || (value >= '0' && value <= '9') || value == '.' ||
           value == '_';
}

// 合法名只有两种：主接口单元 `ylog`，或 `ylog:<分区>`（分区用小写字母、数字、点、下划线）。
auto is_valid_name(std::string_view name) -> bool {
    if (name == "ylog") {
        return true;
    }
    constexpr auto prefix = std::string_view{"ylog:"};
    if (!name.starts_with(prefix)) {
        return false;
    }
    const auto partition = name.substr(prefix.size());
    if (partition.empty()) {
        return false;
    }
    return std::ranges::all_of(partition, is_partition_char);
}

}  // namespace

auto parse_declaration(std::string_view text)
    -> std::expected<declaration, std::vector<diagnostic>> {
    auto result = declaration{};
    auto lines = std::vector<std::size_t>{};
    auto problems = std::vector<diagnostic>{};
    auto line_number = std::size_t{0};

    while (!text.empty()) {
        ++line_number;
        const auto break_at = text.find('\n');
        const auto line = text.substr(0, break_at);
        text = break_at == std::string_view::npos ? std::string_view{} : text.substr(break_at + 1);

        const auto hash = line.find('#');
        const auto body = trim(hash == std::string_view::npos ? line : line.substr(0, hash));
        const auto comment =
            hash == std::string_view::npos ? std::string_view{} : trim(line.substr(hash + 1));
        if (body.empty()) {
            continue;
        }

        const auto arrow = body.find("->");
        if (arrow == std::string_view::npos) {
            problems.push_back({line_number, "缺少 `->`"});
            continue;
        }
        if (body.find("->", arrow + 2) != std::string_view::npos) {
            problems.push_back({line_number, "一行只能声明一条边"});
            continue;
        }
        const auto from = trim(body.substr(0, arrow));
        const auto to = trim(body.substr(arrow + 2));
        if (!is_valid_name(from) || !is_valid_name(to)) {
            problems.push_back({line_number, "边两端必须是 `ylog` 或 `ylog:<分区>`"});
            continue;
        }

        constexpr auto why = std::string_view{"why:"};
        auto reason = std::string{};
        if (comment.starts_with(why)) {
            reason = std::string{trim(comment.substr(why.size()))};
            if (reason.empty()) {
                problems.push_back({line_number, "`why:` 后必须写理由"});
                continue;
            }
        }

        result.edges.push_back({std::string{from}, std::string{to}});
        result.reasons.push_back(std::move(reason));
        lines.push_back(line_number);
    }

    // 文件顺序即声明顺序：机械排序让这 122 行长期可 diff，「加一条」永远是最小改动。
    for (auto index = std::size_t{1}; index < result.edges.size(); ++index) {
        if (result.edges[index] == result.edges[index - 1]) {
            problems.push_back({lines[index], "重复的边"});
        } else if (result.edges[index] < result.edges[index - 1]) {
            problems.push_back({lines[index], "边的顺序必须是 (源, 目标) 字典序"});
        }
    }

    if (!problems.empty()) {
        return std::unexpected(std::move(problems));
    }
    return result;
}

namespace {

// 取出 `[export ]keyword` 之后的剩余文本；不是这条语句时返回空。
auto take_keyword(std::string_view head, std::string_view keyword)
    -> std::optional<std::string_view> {
    auto rest = head;
    if (rest.starts_with("export")) {
        rest = trim(rest.substr(std::string_view{"export"}.size()));
    }
    if (!rest.starts_with(keyword)) {
        return std::nullopt;
    }
    const auto tail = rest.substr(keyword.size());
    if (!tail.empty() && tail.front() != ' ' && tail.front() != '\t' && tail.front() != ';') {
        return std::nullopt;
    }
    return tail;
}

// 语句名：到 `;` 或 `//` 为止，去掉两端空白。
auto statement_name(std::string_view tail) -> std::string_view {
    auto rest = trim(tail);
    for (const auto stop : {rest.find(';'), rest.find("//")}) {
        if (stop != std::string_view::npos) {
            rest = rest.substr(0, stop);
        }
    }
    return trim(rest);
}

}  // namespace

auto parse_unit(std::string_view text) -> std::expected<unit, std::vector<diagnostic>> {
    auto result = unit{};
    auto problems = std::vector<diagnostic>{};
    auto line_number = std::size_t{0};
    auto conditional_depth = std::size_t{0};
    auto seen_module = false;

    while (!text.empty()) {
        ++line_number;
        const auto break_at = text.find('\n');
        const auto line = text.substr(0, break_at);
        text = break_at == std::string_view::npos ? std::string_view{} : text.substr(break_at + 1);

        const auto head = trim(line);
        if (head.empty()) {
            continue;
        }
        if (head.starts_with('#')) {
            if (head.starts_with("#if")) {
                ++conditional_depth;
            } else if (head.starts_with("#endif") && conditional_depth > 0) {
                --conditional_depth;
            }
            continue;
        }

        if (const auto module_tail = take_keyword(head, "module")) {
            const auto name = statement_name(*module_tail);
            if (name.empty()) {
                continue;  // `module;` 是全局模块片段，不构成模块声明。
            }
            if (seen_module) {
                problems.push_back({line_number, "一个单元只能有一条 module 声明"});
                continue;
            }
            result.module = std::string{name};
            seen_module = true;
            continue;
        }

        const auto import_tail = take_keyword(head, "import");
        if (!import_tail.has_value()) {
            continue;
        }
        if (conditional_depth > 0) {
            problems.push_back({line_number, "`import` 不得出现在 `#if` 块内：行级解析会漏边"});
            continue;
        }
        if (!seen_module) {
            problems.push_back({line_number, "`import` 出现在 `module` 声明之前"});
            continue;
        }

        const auto name = statement_name(*import_tail);
        if (name.empty()) {
            problems.push_back({line_number, "`import` 后缺少模块名"});
            continue;
        }

        auto target = std::string{};
        if (name.starts_with(':')) {
            const auto colon = result.module.find(':');
            const auto primary =
                colon == std::string::npos ? result.module : result.module.substr(0, colon);
            target = primary + std::string{name};
        } else if (name.starts_with("ylog")) {
            target = std::string{name};
        } else {
            continue;  // 外部模块（`std` 等）不进入本图。
        }

        if (!is_valid_name(target)) {
            problems.push_back({line_number, "无法识别的模块名 `" + target + "`"});
            continue;
        }

        result.imports.push_back(target);
        if (head.starts_with("export")) {
            result.exported.push_back(std::move(target));
        }
    }

    if (!seen_module) {
        problems.push_back({0, "缺少 module 声明"});
    }
    if (!problems.empty()) {
        return std::unexpected(std::move(problems));
    }
    return result;
}

namespace {

auto is_detail(std::string_view name) -> bool { return name.starts_with("ylog:detail."); }

// 主接口单元不是「公共面/实现面」二分里的一员：它的边就是导出表本身。
auto is_primary(std::string_view name) -> bool { return name == "ylog"; }

auto contains(const std::vector<std::string>& sorted, std::string_view value) -> bool {
    return std::ranges::binary_search(sorted, value);
}

auto format_edge(const edge& e) -> std::string { return e.from + " -> " + e.to; }

}  // namespace

auto build_graph(const std::vector<unit>& units) -> graph {
    auto result = graph{};
    constexpr auto primary = std::string_view{"ylog"};

    auto exported_by = std::map<std::string, std::vector<std::string>>{};
    auto public_set = std::set<std::string>{};

    for (const auto& entry : units) {
        result.partitions.push_back(entry.module);
        exported_by[entry.module] = entry.exported;
        if (entry.module == primary) {
            public_set.insert(entry.exported.begin(), entry.exported.end());
        }
        for (const auto& target : entry.imports) {
            result.edges.push_back({entry.module, target});
        }
    }

    // `export import` 是传递的：facade 导出 `:async`，而 `:async` 自己又 `export import
    // :async.types`，于是 `async.types` 也在公开面上。只认 facade 的直接导出会把它误判成
    // 实现面，理由就从「真实的边界」退化成检查器的口径 bug。
    auto pending = std::vector<std::string>{public_set.begin(), public_set.end()};
    while (!pending.empty()) {
        const auto current = pending.back();
        pending.pop_back();
        for (const auto& next : exported_by[current]) {
            if (public_set.insert(next).second) {
                pending.push_back(next);
            }
        }
    }
    result.public_partitions.assign(public_set.begin(), public_set.end());

    std::ranges::sort(result.partitions);
    result.partitions.erase(std::unique(result.partitions.begin(), result.partitions.end()),
                            result.partitions.end());
    std::ranges::sort(result.edges);
    result.edges.erase(std::unique(result.edges.begin(), result.edges.end()), result.edges.end());

    return result;
}

auto check(const declaration& declared, const graph& actual) -> std::vector<diagnostic> {
    auto problems = std::vector<diagnostic>{};

    // 公开面是从主接口单元的导出推出来的：它一旦为空，下面那条「边界边必须写理由」
    // 就一条都不会触发，检查器会安静地全绿通过。这比没有检查更危险，所以先钉死。
    constexpr auto primary = std::string_view{"ylog"};
    if (!contains(actual.partitions, primary)) {
        problems.push_back({0, "缺少主接口单元 `ylog`：公开面无从判定"});
    } else if (actual.public_partitions.empty()) {
        problems.push_back({0, "主接口单元没有导出任何分区：公开/实现边界无从判定"});
    }

    // 空表同样是「表不可用」，不是 122 条缺席的边：一句话说清，别让一行笔误或一次
    // 误清空变成上百行噪音。
    if (declared.edges.empty() && !actual.edges.empty()) {
        problems.push_back({0, "声明表里没有任何边：多半是空文件，先用 --suggest 建基线"});
        return problems;
    }

    for (const auto& e : declared.edges) {
        if (!contains(actual.partitions, e.from)) {
            problems.push_back({0, "未定义的分区：`" + e.from + "`"});
        }
        if (!contains(actual.partitions, e.to)) {
            problems.push_back({0, "未定义的分区：`" + e.to + "`"});
        }
    }

    // 双向差集：多声明的边意味着表过时，少声明的边意味着有人偷偷加了依赖。
    for (const auto& e : declared.edges) {
        if (!std::ranges::binary_search(actual.edges, e)) {
            problems.push_back({0, "声明了但代码里没有：" + format_edge(e) + "（删掉这一行）"});
        }
    }
    for (const auto& e : actual.edges) {
        if (!std::ranges::binary_search(declared.edges, e)) {
            problems.push_back(
                {0, "代码里有但没声明：" + format_edge(e) + "（在 module-graph.txt 补一行）"});
        }
    }

    // 跨公开/实现边界的边必须写明理由：边界就是技术债清单。
    for (auto index = std::size_t{0}; index < declared.edges.size(); ++index) {
        const auto& e = declared.edges[index];
        if (is_primary(e.from) || is_primary(e.to) || is_detail(e.from) || is_detail(e.to)) {
            continue;
        }
        const auto from_public = contains(actual.public_partitions, e.from);
        const auto to_public = contains(actual.public_partitions, e.to);
        if (from_public == to_public) {
            continue;
        }
        if (declared.reasons[index].empty()) {
            problems.push_back({0, "跨公开/实现边界的边缺少 `why:`：" + format_edge(e)});
        }
    }

    return problems;
}

namespace {

// mermaid 节点 id：模块名里的 `:` 与 `.` 不是合法 id 字符。
auto mermaid_id(std::string_view name) -> std::string {
    auto id = std::string{};
    id.reserve(name.size());
    for (const auto value : name) {
        const auto keep = (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
                          (value >= '0' && value <= '9');
        id.push_back(keep ? value : '_');
    }
    return id;
}

// 秩 = 从任何不被依赖的单元出发、沿依赖方向的最长路径长度；主接口单元因此是 0。
auto ranks_of(const graph& actual) -> std::map<std::string, std::size_t> {
    auto dependents = std::map<std::string, std::vector<std::string>>{};
    auto pending = std::map<std::string, std::size_t>{};
    for (const auto& name : actual.partitions) {
        pending[name] = 0;
    }
    for (const auto& e : actual.edges) {
        dependents[e.from].push_back(e.to);
        ++pending[e.to];
    }

    auto ranks = std::map<std::string, std::size_t>{};
    for (const auto& name : actual.partitions) {
        ranks[name] = 0;
    }

    auto ready = std::vector<std::string>{};
    for (const auto& [name, count] : pending) {
        if (count == 0) {
            ready.push_back(name);
        }
    }
    while (!ready.empty()) {
        const auto current = ready.back();
        ready.pop_back();
        for (const auto& next : dependents[current]) {
            ranks[next] = std::max(ranks[next], ranks[current] + 1);
            if (--pending[next] == 0) {
                ready.push_back(next);
            }
        }
    }
    return ranks;
}

// 传递归约：目标还能从源经另一条路走到时，这条边不画。
auto is_implied(const std::map<std::string, std::vector<std::string>>& adjacency, const edge& e)
    -> bool {
    auto seen = std::set<std::string>{};
    auto stack = std::vector<std::string>{};
    for (const auto& next : adjacency.at(e.from)) {
        if (next != e.to) {
            stack.push_back(next);
        }
    }
    while (!stack.empty()) {
        const auto current = std::move(stack.back());
        stack.pop_back();
        if (!seen.insert(current).second) {
            continue;
        }
        if (current == e.to) {
            return true;
        }
        for (const auto& next : adjacency.at(current)) {
            stack.push_back(next);
        }
    }
    return false;
}

}  // namespace

auto emit_mermaid(const graph& actual) -> std::string {
    auto adjacency = std::map<std::string, std::vector<std::string>>{};
    for (const auto& name : actual.partitions) {
        adjacency[name];
    }
    for (const auto& e : actual.edges) {
        adjacency[e.to];
        adjacency[e.from].push_back(e.to);
    }

    const auto ranks = ranks_of(actual);
    auto grouped = std::map<std::size_t, std::vector<std::string>>{};
    for (const auto& name : actual.partitions) {
        grouped[ranks.at(name)].push_back(name);
    }

    auto out = std::string{"```mermaid\nflowchart BT\n"};
    for (auto& [rank, names] : grouped) {
        std::ranges::sort(names);
        const auto label = std::to_string(rank);
        out += "    subgraph L" + label + "[\"L" + label + " · " + std::to_string(names.size()) +
               " 个单元\"]\n";
        for (const auto& name : names) {
            out += "        " + mermaid_id(name) + "[\"" + name + "\"]\n";
        }
        out += "    end\n";
    }

    for (const auto& e : actual.edges) {
        if (is_implied(adjacency, e)) {
            continue;
        }
        out += "    " + mermaid_id(e.from) + " --> " + mermaid_id(e.to) + "\n";
    }
    out += "```\n";
    return out;
}

auto replace_generated_block(std::string_view document, std::string_view body)
    -> std::optional<std::string> {
    const auto begin = document.find(block_begin);
    if (begin == std::string_view::npos) {
        return std::nullopt;
    }
    const auto end = document.find(block_end, begin);
    if (end == std::string_view::npos) {
        return std::nullopt;
    }
    const auto after_begin = begin + block_begin.size();
    const auto before_end = end;

    auto replaced = std::string{document.substr(0, after_begin)};
    replaced += '\n';
    replaced += body;
    if (!body.empty() && body.back() != '\n') {
        replaced += '\n';
    }
    replaced += std::string{document.substr(before_end)};
    return replaced;
}

auto check_module_list(const std::vector<std::string>& listed,
                       const std::vector<std::string>& present) -> std::vector<diagnostic> {
    auto sorted_listed = listed;
    auto sorted_present = present;
    std::ranges::sort(sorted_listed);
    std::ranges::sort(sorted_present);

    auto problems = std::vector<diagnostic>{};
    for (const auto& entry : sorted_listed) {
        if (!std::ranges::binary_search(sorted_present, entry)) {
            problems.push_back({0, "模块表登记了不存在的文件：" + entry});
        }
    }
    for (const auto& entry : sorted_present) {
        if (!std::ranges::binary_search(sorted_listed, entry)) {
            problems.push_back({0, "文件没有登记进 src/CMakeLists.txt 的模块表：" + entry});
        }
    }
    return problems;
}

auto find_external_partition_imports(std::string_view text) -> std::vector<std::string> {
    auto found = std::vector<std::string>{};
    while (!text.empty()) {
        const auto break_at = text.find('\n');
        const auto line = trim(text.substr(0, break_at));
        text = break_at == std::string_view::npos ? std::string_view{} : text.substr(break_at + 1);

        const auto tail = take_keyword(line, "import");
        if (!tail.has_value()) {
            continue;
        }
        const auto name = statement_name(*tail);
        if (name.starts_with("ylog:")) {
            found.push_back(std::string{name});
        }
    }
    return found;
}

auto find_partition_mentions(std::string_view text) -> std::vector<mention> {
    auto found = std::vector<mention>{};
    auto line_number = std::size_t{0};

    while (!text.empty()) {
        ++line_number;
        const auto break_at = text.find('\n');
        auto line = text.substr(0, break_at);
        text = break_at == std::string_view::npos ? std::string_view{} : text.substr(break_at + 1);

        // 逐对吃掉反引号：markdown 的 `` `x` `` 会先配出一对空串，随后那对正好落在真名字上。
        // 落单的反引号到此为止——它后面不再有边界，剩下的全是散文。
        while (true) {
            const auto open = line.find('`');
            if (open == std::string_view::npos) {
                break;
            }
            const auto close = line.find('`', open + 1);
            if (close == std::string_view::npos) {
                break;
            }
            const auto inner = trim(line.substr(open + 1, close - open - 1));
            // 只要分区：`ylog` 是主接口单元本身，`ylog::detail::foo` 连名字都过不了校验。
            if (is_valid_name(inner) && inner.find(':') != std::string_view::npos) {
                found.push_back({line_number, std::string{inner}});
            }
            line = line.substr(close + 1);
        }
    }
    return found;
}

auto check_mentions(const std::vector<mention>& mentions, const graph& actual)
    -> std::vector<diagnostic> {
    auto problems = std::vector<diagnostic>{};
    for (const auto& entry : mentions) {
        if (!contains(actual.partitions, entry.name)) {
            problems.push_back(
                {entry.line,
                 "注释提到的分区不存在：`" + entry.name + "`（分区改名或删除后没改注释）"});
        }
    }
    return problems;
}

}  // namespace module_graph
