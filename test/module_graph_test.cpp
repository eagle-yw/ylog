// module-graph 检查器的纯文本行为：声明表解析、源码解析、双向比对与视图生成。
#include <gtest/gtest.h>

import std;
import module_graph;

namespace {

auto parse_ok(std::string_view text) -> module_graph::declaration {
    auto parsed = module_graph::parse_declaration(text);
    EXPECT_TRUE(parsed.has_value());
    return parsed.has_value() ? *parsed : module_graph::declaration{};
}

auto parse_errors(std::string_view text) -> std::vector<module_graph::diagnostic> {
    auto parsed = module_graph::parse_declaration(text);
    EXPECT_FALSE(parsed.has_value()) << "这段文本本该被拒绝";
    return parsed.has_value() ? std::vector<module_graph::diagnostic>{} : parsed.error();
}

}  // namespace

TEST(ModuleGraphDeclarationTest, ParsesSortedEdgesAndKeepsWhyReasons) {
    constexpr auto text = std::string_view{
        "# 注释行不产生边\n"
        "\n"
        "ylog:async.queue -> ylog:logger.base   # why: FlushRequest 定义在 BasicLogger 分区\n"
        "ylog:async.queue -> ylog:message\n"
        "ylog:message -> ylog:level\n"};

    const auto declared = parse_ok(text);

    ASSERT_EQ(declared.edges.size(), 3U);
    EXPECT_EQ(declared.edges[0].from, "ylog:async.queue");
    EXPECT_EQ(declared.edges[0].to, "ylog:logger.base");
    EXPECT_EQ(declared.reasons[0], "FlushRequest 定义在 BasicLogger 分区");
    EXPECT_EQ(declared.edges[1].to, "ylog:message");
    EXPECT_EQ(declared.reasons[1], "");
    EXPECT_EQ(declared.edges[2].to, "ylog:level");
}

TEST(ModuleGraphDeclarationTest, RejectsEdgesOutOfOrder) {
    const auto problems = parse_errors("ylog:message -> ylog:level\nylog:async -> ylog:level\n");

    ASSERT_FALSE(problems.empty());
    EXPECT_NE(problems.front().text.find("顺序"), std::string::npos);
    EXPECT_EQ(problems.front().line, 2U);
}

TEST(ModuleGraphDeclarationTest, RejectsDuplicateEdges) {
    const auto problems = parse_errors("ylog:async -> ylog:level\nylog:async -> ylog:level\n");

    ASSERT_FALSE(problems.empty());
    EXPECT_NE(problems.front().text.find("重复"), std::string::npos);
}

TEST(ModuleGraphDeclarationTest, RejectsMalformedLines) {
    EXPECT_FALSE(parse_errors("ylog:async ylog:level\n").empty());
    EXPECT_FALSE(parse_errors("ylog:async -> notylog:level\n").empty());
    EXPECT_FALSE(parse_errors("ylog:async -> ylog:level -> ylog:sink\n").empty());
}

TEST(ModuleGraphDeclarationTest, RejectsEmptyWhyReason) {
    const auto problems = parse_errors("ylog:async -> ylog:level   # why:\n");

    ASSERT_FALSE(problems.empty());
    EXPECT_NE(problems.front().text.find("理由"), std::string::npos);
}

TEST(ModuleGraphUnitTest, ExpandsRelativeImportsAgainstPrimaryName) {
    constexpr auto text = std::string_view{
        "module ylog:async.queue;\n"
        "\n"
        "import std;\n"
        "import :message;\n"
        "import :async.types;\n"
        "import ylog:logger.base;\n"
        "// import :sink;  注释里的 import 不算边\n"};

    const auto parsed = module_graph::parse_unit(text);

    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->module, "ylog:async.queue");
    ASSERT_EQ(parsed->imports.size(), 3U);
    EXPECT_EQ(parsed->imports[0], "ylog:message");
    EXPECT_EQ(parsed->imports[1], "ylog:async.types");
    EXPECT_EQ(parsed->imports[2], "ylog:logger.base");
    EXPECT_TRUE(parsed->exported.empty());
}

TEST(ModuleGraphUnitTest, FacadeDeclarationSeparatesExportsFromPlainImports) {
    constexpr auto text = std::string_view{
        "export module ylog;\n"
        "\n"
        "export import :level;\n"
        "import :staging;\n"};

    const auto parsed = module_graph::parse_unit(text);

    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->module, "ylog");
    ASSERT_EQ(parsed->imports.size(), 2U);
    ASSERT_EQ(parsed->exported.size(), 1U);
    EXPECT_EQ(parsed->exported.front(), "ylog:level");
}

TEST(ModuleGraphUnitTest, RejectsImportHiddenInsideConditionalBlock) {
    const auto parsed = module_graph::parse_unit(
        "module ylog:clock.tsc;\n#if defined(YLOG_TSC_CLOCK)\nimport :clock.user;\n#endif\n");

    ASSERT_FALSE(parsed.has_value());
    EXPECT_NE(parsed.error().front().text.find("#if"), std::string::npos);
}

TEST(ModuleGraphUnitTest, RejectsUnitWithoutModuleDeclaration) {
    const auto parsed = module_graph::parse_unit("import std;\n");

    ASSERT_FALSE(parsed.has_value());
    EXPECT_NE(parsed.error().front().text.find("module"), std::string::npos);
}

TEST(ModuleGraphUnitTest, RejectsSecondModuleDeclaration) {
    const auto parsed = module_graph::parse_unit("module ylog:a;\nmodule ylog:b;\n");

    ASSERT_FALSE(parsed.has_value());
    EXPECT_NE(parsed.error().front().text.find("module"), std::string::npos);
}

namespace {

auto unit_of(std::string_view text) -> module_graph::unit {
    auto parsed = module_graph::parse_unit(text);
    EXPECT_TRUE(parsed.has_value());
    return parsed.has_value() ? *parsed : module_graph::unit{};
}

// 一个最小的假库：ylog 导出 logger 与 sink，staging 与 detail.errors 只在内部。
auto sample_units() -> std::vector<module_graph::unit> {
    return {
        unit_of("export module ylog;\nexport import :logger;\nexport import :sink;\n"),
        unit_of("export module ylog:logger;\nimport :staging;\n"),
        unit_of("export module ylog:sink;\nimport :detail.errors;\n"),
        unit_of("module ylog:staging;\nimport :detail.errors;\n"),
        unit_of("module ylog:detail.errors;\n"),
    };
}

auto check_problems(std::string_view table) -> std::vector<module_graph::diagnostic> {
    return module_graph::check(parse_ok(table), module_graph::build_graph(sample_units()));
}

auto find_problem(const std::vector<module_graph::diagnostic>& problems, std::string_view needle)
    -> bool {
    return std::ranges::any_of(problems, [&](const module_graph::diagnostic& problem) {
        return problem.text.find(needle) != std::string::npos;
    });
}

}  // namespace

TEST(ModuleGraphBuildTest, CollectsPartitionsEdgesAndPublicSurface) {
    const auto graph = module_graph::build_graph(sample_units());

    ASSERT_EQ(graph.partitions.size(), 5U);
    EXPECT_EQ(graph.partitions.front(), "ylog");
    ASSERT_EQ(graph.public_partitions.size(), 2U);
    EXPECT_EQ(graph.public_partitions[0], "ylog:logger");
    EXPECT_EQ(graph.public_partitions[1], "ylog:sink");
    ASSERT_EQ(graph.edges.size(), 5U);
}

TEST(ModuleGraphCheckTest, ReportsEdgeMissingFromTheTable) {
    const auto problems = check_problems(
        "ylog -> ylog:logger\n"
        "ylog -> ylog:sink\n"
        "ylog:logger -> ylog:staging   # why: 共享生产前导\n"
        "ylog:staging -> ylog:detail.errors\n");

    ASSERT_FALSE(problems.empty());
    EXPECT_TRUE(find_problem(problems, "代码里有但没声明"));
    EXPECT_TRUE(find_problem(problems, "ylog:sink -> ylog:detail.errors"));
}

TEST(ModuleGraphCheckTest, ReportsStaleTableEntry) {
    const auto problems = check_problems(
        "ylog -> ylog:logger\n"
        "ylog -> ylog:sink\n"
        "ylog:logger -> ylog:sink\n"
        "ylog:logger -> ylog:staging   # why: 共享生产前导\n"
        "ylog:sink -> ylog:detail.errors\n"
        "ylog:staging -> ylog:detail.errors\n");

    ASSERT_FALSE(problems.empty());
    EXPECT_TRUE(find_problem(problems, "声明了但代码里没有"));
    EXPECT_TRUE(find_problem(problems, "ylog:logger -> ylog:sink"));
}

TEST(ModuleGraphCheckTest, ReportsUnknownPartitionNamedInTheTable) {
    const auto problems = check_problems(
        "ylog -> ylog:logger\n"
        "ylog -> ylog:sink\n"
        "ylog:logger -> ylog:staging   # why: 共享生产前导\n"
        "ylog:sink -> ylog:detail.errors\n"
        "ylog:staging -> ylog:detail.errors\n"
        "ylog:staging -> ylog:ghost\n");

    EXPECT_TRUE(find_problem(problems, "未定义的分区"));
}

TEST(ModuleGraphCheckTest, RequiresWhyOnPublicToImplementationEdge) {
    const auto without_why = check_problems(
        "ylog -> ylog:logger\n"
        "ylog -> ylog:sink\n"
        "ylog:logger -> ylog:staging\n"
        "ylog:sink -> ylog:detail.errors\n"
        "ylog:staging -> ylog:detail.errors\n");

    EXPECT_TRUE(find_problem(without_why, "why"));

    const auto with_why = check_problems(
        "ylog -> ylog:logger\n"
        "ylog -> ylog:sink\n"
        "ylog:logger -> ylog:staging   # why: 共享生产前导\n"
        "ylog:sink -> ylog:detail.errors\n"
        "ylog:staging -> ylog:detail.errors\n");

    EXPECT_FALSE(find_problem(with_why, "why")) << "写了理由就不该再报";
}

TEST(ModuleGraphEmitTest, DropsEdgesImpliedByLongerPaths) {
    const auto units = std::vector<module_graph::unit>{
        unit_of("module ylog:a;\nimport :b;\nimport :c;\n"),
        unit_of("module ylog:b;\nimport :c;\n"),
        unit_of("module ylog:c;\n"),
    };

    const auto text = module_graph::emit_mermaid(module_graph::build_graph(units));

    EXPECT_NE(text.find("ylog_a --> ylog_b"), std::string::npos);
    EXPECT_NE(text.find("ylog_b --> ylog_c"), std::string::npos);
    EXPECT_EQ(text.find("ylog_a --> ylog_c"), std::string::npos) << "冗余边不该出现在视图里";
}

TEST(ModuleGraphEmitTest, GroupsPartitionsByLongestPathRank) {
    const auto units = std::vector<module_graph::unit>{
        unit_of("module ylog:a;\nimport :b;\n"),
        unit_of("module ylog:b;\nimport :c;\n"),
        unit_of("module ylog:c;\n"),
    };

    const auto text = module_graph::emit_mermaid(module_graph::build_graph(units));

    EXPECT_NE(text.find("subgraph L0"), std::string::npos);
    EXPECT_NE(text.find("subgraph L1"), std::string::npos);
    EXPECT_NE(text.find("subgraph L2"), std::string::npos);
    EXPECT_NE(text.find("ylog_a[\"ylog:a\"]"), std::string::npos);
}

TEST(ModuleGraphEmitTest, ReplacesOnlyTheGeneratedBlock) {
    constexpr auto document = std::string_view{
        "前言\n<!-- module-graph:begin -->\n旧内容\n<!-- module-graph:end -->\n后记\n"};

    const auto replaced = module_graph::replace_generated_block(document, "flowchart BT");

    ASSERT_TRUE(replaced.has_value());
    EXPECT_NE(replaced->find("前言"), std::string::npos);
    EXPECT_NE(replaced->find("后记"), std::string::npos);
    EXPECT_NE(replaced->find("flowchart BT"), std::string::npos);
    EXPECT_EQ(replaced->find("旧内容"), std::string::npos);
    EXPECT_FALSE(module_graph::replace_generated_block("没有哨兵", "x").has_value());
}

TEST(ModuleGraphModuleListTest, ReportsBothDirectionsOfDrift) {
    const auto listed = std::vector<std::string>{"async.cppm", "ghost.cppm"};
    const auto present = std::vector<std::string>{"async.cppm", "config.cppm"};

    const auto problems = module_graph::check_module_list(listed, present);

    ASSERT_EQ(problems.size(), 2U);
    EXPECT_NE(problems[0].text.find("ghost.cppm"), std::string::npos);
    EXPECT_NE(problems[1].text.find("config.cppm"), std::string::npos);
}

TEST(ModuleGraphModuleListTest, AcceptsIdenticalLists) {
    const auto both = std::vector<std::string>{"async.cppm", "config.cppm"};

    EXPECT_TRUE(module_graph::check_module_list(both, both).empty());
}

TEST(ModuleGraphExternalImportTest, FlagsDirectPartitionImports) {
    constexpr auto text = std::string_view{
        "#include <gtest/gtest.h>\n"
        "import std;\n"
        "import ylog;\n"
        "export import ylog:async.queue;\n"};

    const auto found = module_graph::find_external_partition_imports(text);

    ASSERT_EQ(found.size(), 1U);
    EXPECT_EQ(found.front(), "ylog:async.queue");
}

TEST(ModuleGraphExternalImportTest, AcceptsTheFacadeOnly) {
    EXPECT_TRUE(
        module_graph::find_external_partition_imports("import ylog;\nimport std;\n").empty());
}

TEST(ModuleGraphBuildTest, ExportsAreTransitive) {
    // facade 导出 :logger，:logger 又 export import :staging —— staging 也在公开面上。
    const auto units = std::vector<module_graph::unit>{
        unit_of("export module ylog;\nexport import :logger;\n"),
        unit_of("export module ylog:logger;\nexport import :staging;\n"),
        unit_of("export module ylog:staging;\n"),
        unit_of("module ylog:helper;\n"),
    };

    const auto graph = module_graph::build_graph(units);

    EXPECT_EQ(graph.public_partitions, (std::vector<std::string>{"ylog:logger", "ylog:staging"}));
}

TEST(ModuleGraphCheckTest, ReportsEmptyDeclarationOnceInsteadOfPerEdge) {
    const auto problems =
        module_graph::check(module_graph::declaration{}, module_graph::build_graph(sample_units()));

    ASSERT_EQ(problems.size(), 1U) << "空表不该按每条边各报一次";
    EXPECT_TRUE(find_problem(problems, "没有任何边"));
}

TEST(ModuleGraphCheckTest, RejectsFacadeThatExportsNothing) {
    // 导出表一空，边界就无从判定；此时全绿等于把检查静默关掉。
    const auto units = std::vector<module_graph::unit>{
        unit_of("module ylog;\nimport :logger;\n"),
        unit_of("export module ylog:logger;\nimport :staging;\n"),
        unit_of("module ylog:staging;\n"),
    };

    const auto problems =
        module_graph::check(parse_ok("ylog -> ylog:logger\nylog:logger -> ylog:staging\n"),
                            module_graph::build_graph(units));

    EXPECT_TRUE(find_problem(problems, "没有导出任何分区"));
}

TEST(ModuleGraphCheckTest, RejectsGraphWithoutFacade) {
    const auto units = std::vector<module_graph::unit>{unit_of("module ylog:logger;\n")};

    const auto problems =
        module_graph::check(module_graph::declaration{}, module_graph::build_graph(units));

    EXPECT_TRUE(find_problem(problems, "缺少主接口单元"));
}

TEST(ModuleGraphMentionTest, FindsOnlyBacktickedPartitionNames) {
    constexpr auto text = std::string_view{
        "// 定义在 `ylog:clock.now`，散文里裸写的 ylog:clock.now 不算\n"
        "// 命名空间 `ylog::detail::foo` 不是分区\n"
        "// 主接口 `ylog` 不是分区\n"
        "// `` `ylog:flush` `` 双反引号也认得出\n"};

    const auto found = module_graph::find_partition_mentions(text);

    ASSERT_EQ(found.size(), 2U);
    EXPECT_EQ(found[0].line, 1U);
    EXPECT_EQ(found[0].name, "ylog:clock.now");
    EXPECT_EQ(found[1].line, 4U);
    EXPECT_EQ(found[1].name, "ylog:flush");
}

TEST(ModuleGraphMentionTest, FlagsMentionsOfRenamedOrDeletedPartitions) {
    const auto graph = module_graph::build_graph(sample_units());
    const auto mentions = std::vector<module_graph::mention>{
        {3, "ylog:staging"},
        {7, "ylog:ghost"},
    };

    const auto problems = module_graph::check_mentions(mentions, graph);

    ASSERT_EQ(problems.size(), 1U);
    EXPECT_EQ(problems.front().line, 7U);
    EXPECT_NE(problems.front().text.find("ylog:ghost"), std::string::npos);
}

TEST(ModuleGraphCheckTest, DoesNotDemandWhyForDetailOrFacadeEdges) {
    const auto problems = check_problems(
        "ylog -> ylog:logger\n"
        "ylog -> ylog:sink\n"
        "ylog:logger -> ylog:staging   # why: 共享生产前导\n"
        "ylog:sink -> ylog:detail.errors\n"
        "ylog:staging -> ylog:detail.errors\n");

    EXPECT_FALSE(find_problem(problems, "why"));
}
