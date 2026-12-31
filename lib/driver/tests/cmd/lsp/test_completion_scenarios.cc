#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <ios>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "helpers/lsp_session.hh"
#include "support/path_utils.hh"
#include "support/tempfile.hh"

namespace ghoti::tests {

namespace {

// Where the client's cursor is in a scenario's text, when it isn't at the end
constexpr std::string_view CURSOR{"$here"};
// The last statement of the probe's `main` before its `return`, with every local in scope
constexpr std::string_view IN_MAIN{"    acc += @as(i32, @intCast(sl.len));"};

// One line of the plan's table: what is typed where, and what completion must offer for it
struct scenario {
    std::string_view              typed;
    std::vector<std::string_view> wanted;
    // Whether each wanted item must be among the first five, as a client would order them
    bool first_five{true};
    // What must not be offered at all
    std::vector<std::string_view> unwanted{};
    // The line of the probe the text is typed after
    std::string_view after{IN_MAIN};
};

[[nodiscard]] auto read_file(const std::filesystem::path& path) -> std::string {
    const std::ifstream in{path, std::ios::binary};
    std::ostringstream  out;
    out << in.rdbuf();
    return out.str();
}

[[nodiscard]] auto lowered(std::string text) -> std::string {
    std::ranges::transform(text, text.begin(), [](char c) {
        return static_cast<char>(std::tolower(static_cast<u8>(c)));
    });
    return text;
}

// The word being typed where `typed` ends: its trailing letters, digits and underscores
[[nodiscard]] auto word_of(std::string_view typed) -> std::string_view {
    auto start{typed.size()};
    while (start > 0 &&
           (std::isalnum(static_cast<u8>(typed[start - 1])) != 0 || typed[start - 1] == '_')) {
        --start;
    }
    return typed.substr(start);
}

// The labels of `items` as a client shows them: the ones the word starts, by `sortText`
[[nodiscard]] auto shown(lsp::json_view items, std::string_view word) -> std::vector<std::string> {
    std::vector<std::pair<std::string, std::string>> kept;
    for (const auto& item : items) {
        const auto label{item.value("label", "")};
        auto       filter{item.value("filterText", label)};
        if (filter.starts_with('@')) { filter.erase(0, 1); }
        if (!lowered(filter).starts_with(lowered(std::string{word}))) { continue; }
        kept.emplace_back(item.value("sortText", label), label);
    }
    std::ranges::stable_sort(kept);

    std::vector<std::string> labels;
    labels.reserve(kept.size());
    for (auto& [order, label] : kept) { labels.emplace_back(std::move(label)); }
    return labels;
}

} // namespace

TEST_CASE("completion answers each scenario of the plan with what's wanted first") {
    const std::filesystem::path probe_dir{
        std::filesystem::weakly_canonical("lib/driver/tests/data/lsp/probe")};
    const auto probe{read_file(probe_dir / "probe.gh")};
    tempdir    dir{"completion_scenarios"};
    dir.write("util.gh", read_file(probe_dir / "util.gh"));
    dir.write("probe.gh", probe);

    lsp_session session{{.workspace = dir.path}};
    const auto  uri{path_utils::path_to_uri(dir.path / "probe.gh")};
    session.open(uri, probe);

    const auto scenarios{std::to_array<scenario>({
        // Members of a value
        {.typed = "b.", .wanted = {"w", "h", "area", "scaled"}},
        {.typed = "b.w", .wanted = {"w"}},
        {.typed = "p.", .wanted = {"x", "y", "dist"}},
        {.typed = "pr.", .wanted = {"first", "second", "swap"}},
        {.typed = "sl.", .wanted = {"len", "ptr"}},
        {.typed = "opt.", .wanted = {"unwrap_or", "map"}, .first_five = false},
        {.typed  = "        let ww = self.",
         .wanted = {"w", "h", "area", "scaled"},
         .after  = "    pub const scaled = fn(&self, by: i32): Box {"},
        {.typed = "util.Point.zero().", .wanted = {"x", "y", "dist"}},
        // In a header with its body still to be written
        {.typed  = "        if (self.$here)",
         .wanted = {"w", "h", "area", "scaled"},
         .after  = "    pub const scaled = fn(&self, by: i32): Box {"},
        {.typed = "if (b.$here)", .wanted = {"w", "h", "area", "scaled"}},
        {.typed = "if (b.w$here)", .wanted = {"w"}},
        {.typed = "if (b.", .wanted = {"w", "h", "area", "scaled"}},
        {.typed = "if (acc > 0 and b.$here)", .wanted = {"w", "h", "area", "scaled"}},
        {.typed  = "if (acc > 0) {\n        acc += 1;\n    } else if (b.$here)",
         .wanted = {"w", "h", "area", "scaled"}},
        {.typed = "while (b.$here)", .wanted = {"w", "h", "area", "scaled"}},
        {.typed = "for (sl.$here)", .wanted = {"len", "ptr"}},
        {.typed = "match (p.$here)", .wanted = {"x", "y", "dist"}},
        {.typed = "match (p.$here) {}", .wanted = {"x", "y", "dist"}},
        // A struct pattern's `.|` offers the fields its other entries leave out
        {.typed = "let .{ .y = |yy|, .|x$here| } = p;", .wanted = {"x"}, .unwanted = {"y"}},
        // One of a module or a type offers its names
        {.typed = "const .{ .LIMIT = |top|, .|add$here| } = util;", .wanted = {"add"}},
        {.typed    = "const .{ .Point = |P|, .|P$here| } = util;",
         .wanted   = {},
         .unwanted = {"Point"}},
        {.typed    = "const .{ .red = |r|, .|gr$here| } = util.Color;",
         .wanted   = {"green"},
         .unwanted = {"grow"}},
        {.typed = "const .{ .Point = .{ .|zero$here| } } = util;", .wanted = {"zero"}},
        // and a type taken that way has its own, as one named by a `const` does
        {.typed = "const .{ .|Point| } = util;\n    _ = Point.$here;", .wanted = {"zero"}},
        {.typed = "const .{ .Color = |C| } = util;\n    _ = C.$here;", .wanted = {"red", "green"}},
        {.typed = "import \"util.gh\" as .{ .|Point| };\n    _ = Point.$here;", .wanted = {"zero"}},
        {.typed    = "import std as .{ .math = |maths|, .|m$here| };",
         .wanted   = {"mem", "meta"},
         .unwanted = {"math"}},
        // So does a `with`'s override list
        {.typed    = "let moved = p with .{ .x = 3, .y$here = 4 };",
         .wanted   = {"y"},
         .unwanted = {"x"}},
        // Through a path
        {.typed = "util.", .wanted = {"add", "Point", "Color", "LIMIT"}},
        {.typed = "std.", .wanted = {"mem", "Option"}, .first_five = false},
        {.typed = "std.mem.", .wanted = {"Allocator"}, .first_five = false},
        {.typed = "Box.", .wanted = {"new"}},
        {.typed = "util.Color.", .wanted = {"red", "green", "blue"}},
        // From the type expected
        {.typed = "let cc: util.Color = .", .wanted = {"red", "green", "blue"}},
        {.typed = "let bb = Box{ .", .wanted = {"w", "h"}},
        {.typed = "let mm = match (v) {\n        .$here\n    };", .wanted = {"int", "flt", "none"}},
        {.typed = "let dd = describe(", .wanted = {"v"}},
        // Names
        {.typed = "let zz = ", .wanted = {"b", "acc", "describe"}, .first_five = false},
        {.typed = "let zz = de", .wanted = {"describe"}},
        {.typed      = "let zz: ",
         .wanted     = {"Box", "Value", "i32", "util"},
         .first_five = false,
         .unwanted   = {"b", "acc", "describe", "return", "@as"}},
        {.typed      = "let zz = @",
         .wanted     = {"@as", "@sizeOf"},
         .first_five = false,
         .unwanted   = {"b", "describe", "return"}},
        {.typed = "import \"", .wanted = {"util.gh"}, .after = "import std;"},
        // What already worked
        {.typed  = "    let aa = s.",
         .wanted = {"area"},
         .after  = "const total_area = fn(s: &impl Shape): i32 {"},
        {.typed      = "@[",
         .wanted     = {"inline", "deprecated"},
         .first_five = false,
         .after      = "const Cmp = builtin.Comparable;"},
    })};

    for (const auto& row : scenarios) {
        // The text is typed on a line of its own, indented as `main`'s body unless it says
        auto       typed{std::string{row.typed}};
        const bool placed{typed.contains(CURSOR)};
        if (!placed) { typed += CURSOR; }
        if (row.after == IN_MAIN) { typed.insert(0, "    "); }
        const auto anchor{probe.find(row.after)};
        REQUIRE(anchor != std::string::npos);
        const auto line_end{probe.find('\n', anchor)};
        auto       text{probe};
        text.insert(line_end + 1, typed + "\n");
        session.send_change(uri, text);

        const auto before{std::string_view{typed}.substr(0, typed.find(CURSOR))};
        const auto listed = session.request("textDocument/completion", session.at(uri, "here"));
        const auto labels{shown(listed["result"]["items"], word_of(before))};
        CAPTURE(row.typed);
        INFO(fmt::format("shown: {}", fmt::join(labels, ", ")));

        const auto limit{row.first_five ? std::min<usize>(5, labels.size()) : labels.size()};
        const auto offered{[&](std::string_view label, usize within) {
            return std::ranges::contains(
                labels.begin(), labels.begin() + static_cast<isize>(within), label);
        }};
        for (const auto wanted : row.wanted) {
            INFO(fmt::format("wanted: {}", wanted));
            CHECK(offered(wanted, limit));
        }
        for (const auto unwanted : row.unwanted) {
            INFO(fmt::format("unwanted: {}", unwanted));
            CHECK_FALSE(offered(unwanted, labels.size()));
        }
    }
}

} // namespace ghoti::tests
