#include <algorithm>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/analysis_config.hh"
#include "driver/cmd/lsp/base_layer.hh"
#include "driver/cmd/lsp/completion_context.hh"
#include "driver/cmd/lsp/document_store.hh"
#include "driver/cmd/lsp/hover.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/member_completion.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/relations.hh"
#include "driver/cmd/lsp/snapshot.hh"
#include "driver/cmd/lsp/verify.hh"
#include "module/fingerprint.hh"
#include "module/module.hh"
#include "module/parse_cache.hh"
#include "module/stdlib.hh"
#include "support/diagnostic.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view SHAPES{R"(
pub const Shape = interface {
    pub const area = fn(&self): i32;
    pub const doubled = fn(&self): i32 { return self.area() * 2; };
};

pub const Square = struct { pub side: i32 };

impl Shape for Square {
    pub const area = fn(&self): i32 { return self.side * self.side; };
}

const Tally = struct {
    count: i32,
    pub step: i32,

    const added = fn(&self, by: i32): i32 { return self.count + by; };
};

impl Shape for Tally {
    pub const area = fn(&self): i32 { return self.count * self.step; };
}

pub const largest = fn(shapes: []Square): i32 {
    let tally = Tally{ .count = 0, .step = 1 };
    let mut best: i32 = 0;
    for (shapes) |shape| {
        if (shape.area() > best) { best = shape.area(); }
    }
    return best + tally.count + tally.added(0) + tally.area();
};
)"};

constexpr std::string_view TABLE{R"(
pub const limit = fn(): i32 {
    let mut total: i32 = 0;
    let mut i: i32 = 0;
    while (i < 8) { total += i; i += 1; }
    return total;
};
)"};

// Reaches no std module but the one it imports by path, so a fresh analysis of it is quick
constexpr std::string_view PLAIN_MAIN{R"(
import "shapes.gh" as shapes;
import "table.gh" as table;
import "PROCESS" as process;

pub const limit: i32 = table.limit();
pub const Code = process.ExitCode;

pub const run = fn(): i32 {
    let first = shapes.Square{ .side = 2 };
    let second = shapes.Square{ .side = limit };
    let through: &dyn shapes.Shape = &first;
    return first.area() + second.area() + through.doubled();
};
)"};

constexpr std::string_view STD_MAIN{R"(
import std;
import "shapes.gh" as shapes;
import "table.gh" as table;

pub const limit: i32 = table.limit();
const Error = std.mem.AllocError;

pub const run = fn(allocator: std.mem.Allocator): std.Result(i32, Error) {
    let mut all: std.ArrayList(shapes.Square) = .new(allocator);
    all.push(.{ .side = 2 })?;
    all.push(.{ .side = limit })?;
    let same = all.items[0] == all.items[1];
    let through: &dyn shapes.Shape = &all.items[0];
    return .ok(shapes.largest(all.items) + through.doubled() + @intFromBool(same));
};
)"};

// `text` with the first `from` replaced by `to`, which must be there
[[nodiscard]] auto replaced(std::string_view text, std::string_view from, std::string_view to)
    -> std::string {
    const auto at{text.find(from)};
    REQUIRE(at != std::string_view::npos);
    std::string out{text};
    out.replace(at, from.size(), to);
    return out;
}

// A file of std, which the base holds until it is edited
[[nodiscard]] auto std_path(std::string_view relative) -> std::filesystem::path {
    const auto root{UNWRAP(mod::find_stdlib())};
    return std::filesystem::weakly_canonical(root.parent_path() / relative);
}

// The workspace's files, with the std file its edits reach and how `main.gh` names an addition
struct fixture {
    std::string           shapes;
    std::string           main;
    std::filesystem::path std_file;
    std::string           use_of_addition;
    std::string           impl_elsewhere;
    bool                  derives;
};

[[nodiscard]] auto plain_fixture() -> fixture {
    const auto process{std_path("process/mod.gh")};
    return {.shapes          = std::string{SHAPES},
            .main            = replaced(PLAIN_MAIN, "PROCESS", process.generic_string()),
            .std_file        = process,
            .use_of_addition = "pub const added: i32 = process.added_by_edit;\n",
            .impl_elsewhere  = "impl Shape for bool {\n"
                               "    pub const area = fn(&self): i32 { return 0; };\n}\n",
            .derives         = false};
}

// Uses std's containers, derives and results, so each fresh analysis reads much of std
[[nodiscard]] auto std_fixture() -> fixture {
    const auto derived{
        replaced(SHAPES, "pub const Square", "@[derive(std.cmp.Equatable)]\npub const Square")};
    return {.shapes          = "import std;\n" + derived,
            .main            = std::string{STD_MAIN},
            .std_file        = std_path("sort/mod.gh"),
            .use_of_addition = "pub const added: i32 = std.sort.added_by_edit;\n",
            .impl_elsewhere  = "impl Shape for std.ArrayList(Square) {\n"
                               "    pub const area = fn(&self): i32 { return 0; };\n}\n",
            .derives         = true};
}

// The base and parses every workspace here shares, as one server's analyses do
struct shared_layers {
    mod::parse_cache cache;
    mod::parse_cache base_parses;
    lsp::base_cache  bases;
};

[[nodiscard]] auto layers() -> shared_layers& {
    static shared_layers kept;
    return kept;
}

// Where an identifier of a module sits, with what it resolves to
struct resolved_use {
    source_location            at;
    stdx::option<located_span> definition;
    std::string                hover;
    // Whether the instances of a generic type it differently, which hover shows the first read of
    bool per_instance;

    auto operator==(const resolved_use&) const -> bool = default;
};

[[nodiscard]] auto describe(const resolved_use& use) -> std::string {
    return fmt::format("{}:{} -> {} | {}",
                       use.at.line + 1,
                       use.at.column + 1,
                       use.definition ? use.definition->path.filename().string() : "none",
                       use.hover);
}

// A workspace whose every revision is analyzed over the kept base and afresh, to answer alike
class edited_workspace {
  public:
    edited_workspace(std::string_view                     tag,
                     fixture                              files,
                     stdx::rc<const lsp::analysis_config> config = lsp::default_analysis_config())
        : dir_{tag}, files_{std::move(files)}, config_{std::move(config)} {
        store_.configure(config_);
        dir_.write("shapes.gh", files_.shapes);
        dir_.write("table.gh", TABLE);
        dir_.write("main.gh", files_.main);
        store_.add_known_roots({shapes(), table(), main()});
        check();
        INFO(shown_in(shapes()));
        INFO(shown_in(main()));
        REQUIRE(reported_.empty());
    }

    [[nodiscard]] auto files() const noexcept -> const fixture& { return files_; }
    [[nodiscard]] auto shapes() const -> std::filesystem::path { return path("shapes.gh"); }
    [[nodiscard]] auto table() const -> std::filesystem::path { return path("table.gh"); }
    [[nodiscard]] auto main() const -> std::filesystem::path { return path("main.gh"); }

    auto edit(const std::filesystem::path& file, const std::string& text) -> void {
        opened_.emplace(file);
        store_.edit(file, text);
        check();
    }

    // Another file of the workspace, read from disk
    auto add_root(const std::filesystem::path& file) -> void {
        store_.add_known_roots({file});
        check();
    }

    auto close(const std::filesystem::path& file) -> void {
        store_.close(file);
        check();
    }

    auto save(std::string_view name, std::string_view text) -> void {
        dir_.write(name, text);
        check();
    }

    [[nodiscard]] auto text_of(const std::filesystem::path& file) -> std::string {
        return UNWRAP(store_.text_of(file));
    }

    // Whether the last revision's analysis reported anything in `file`
    [[nodiscard]] auto reported_in(const std::filesystem::path& file) const -> bool {
        return reported_.contains(file);
    }
    // What it reported there, for a failing check to print
    [[nodiscard]] auto shown_in(const std::filesystem::path& file) const -> std::string {
        const auto found{reported_.find(file)};
        return found == reported_.end() ? "[]" : found->second;
    }
    // Everything it reported, file by file
    [[nodiscard]] auto shown() const -> std::string {
        std::string all;
        for (const auto& [file, text] : reported_) {
            all += fmt::format("{}: {}; ", file.filename().string(), text);
        }
        return all;
    }
    [[nodiscard]] auto base_holds(const std::filesystem::path& file) const -> bool {
        return held_.contains(file);
    }
    // How many revisions were analyzed over a kept analysis, only where bodies changed
    [[nodiscard]] auto revisions() const noexcept -> usize { return revisions_; }
    // Drops the kept analysis, as the worker does once no edit has come for a while
    auto settle() -> void {
        kept_.reset();
        check();
    }

    [[nodiscard]] auto path(std::string_view name) const -> std::filesystem::path {
        return std::filesystem::weakly_canonical(dir_.path / name);
    }

  private:
    // Worker-built revision: over kept analysis if only bodies changed, else base; kept after
    [[nodiscard]] auto analyzed(const lsp::shared_base& base) -> stdx::rc<lsp::analysis_snapshot> {
        auto inputs{store_.inputs()};
        if (const auto changed{kept_ ? kept_->changed_since(inputs) : stdx::none}) {
            const auto sealed{kept_->digest()};
            auto       revised{lsp::analysis_snapshot::revise(
                store_.inputs(), layers().cache, std::cerr, stdx::none, kept_, *changed)};
            // The revision wrote nothing the kept analysis holds
            CHECK(kept_->digest() == sealed);
            if (revised) {
                ++revisions_;
                return stdx::rc<lsp::analysis_snapshot>{revised->release()};
            }
        }

        auto built{UNWRAP(lsp::analysis_snapshot::build(
            std::move(inputs), layers().cache, std::cerr, stdx::none, base, true))};
        kept_ = stdx::rc<lsp::analysis_snapshot>{built.release()};
        return kept_;
    }

    auto check() -> void {
        INFO("check " << ++checks_);
        auto       inputs{store_.inputs()};
        const auto base{UNWRAP(layers().bases.serving(
            inputs.files, layers().base_parses, std::cerr, stdx::none, config_))};
        const auto sealed{base->digest()};
        const auto layered{analyzed(base)};

        mod::parse_cache fresh_cache;
        auto fresh{UNWRAP(lsp::analysis_snapshot::build(store_.inputs(), fresh_cache, std::cerr))};

        compare_diagnostics(*layered, *fresh);
        // What the server's own check of a revision would write
        const auto differences{lsp::incremental_differences(*layered, *fresh)};
        INFO(fmt::format("{}", fmt::join(differences, "; ")));
        CHECK(differences.empty());
        compare_uses(*layered, *fresh, *base);
        compare_members(*layered, *fresh);
        // The analysis over the base wrote nothing the base holds
        CHECK(base->digest() == sealed);

        held_.clear();
        for (const auto& [file, symbols] : base->workspace_index()) { held_.emplace(file); }
    }

    auto compare_diagnostics(lsp::analysis_snapshot& layered, lsp::analysis_snapshot& fresh)
        -> void {
        ankerl::unordered_dense::map<std::filesystem::path, std::string> over_base;
        for (const auto& [file, shown] : layered.diagnostics()) {
            over_base.try_emplace(file, shown.dump());
        }

        reported_.clear();
        for (const auto& [file, shown] : fresh.diagnostics()) {
            INFO("diagnostics of " << file.generic_string());
            const auto found{over_base.find(file)};
            REQUIRE(found != over_base.end());
            CHECK(found->second == shown.dump());
            if (shown.dump() != "[]") { reported_.try_emplace(file, shown.dump()); }
        }
    }

    // Every identifier of `module`, in the order it was indexed
    [[nodiscard]] static auto uses_in(lsp::analysis_snapshot& snapshot, const mod::module_t& module)
        -> std::vector<resolved_use> {
        std::vector<resolved_use> uses;
        for (const auto& name : module.index.occurrences()) {
            const auto               at{name.span.start};
            const lsp::hover_context context{
                .manager   = &snapshot.manager(),
                .ctx       = &snapshot.ctx(),
                .relations = [&snapshot] -> const lsp::relation_index& {
                    return snapshot.relations();
                },
            };
            const auto hover{lsp::hover_at(context, module, at)};
            // A module under a revision names symbols of the old text of a file revised over it
            const auto definition{lsp::definition_location_at(snapshot.manager(), module, at)};
            const auto node{name.node()};
            uses.emplace_back<resolved_use>({
                .at           = at,
                .definition   = definition,
                .hover        = hover ? hover->dump() : "none",
                .per_instance = node && module.index.per_instance(node->get_index()),
            });
        }
        return uses;
    }

    // Where `definition` is used outside the base, whose modules a flat analysis only half reads
    [[nodiscard]] static auto uses_outside(lsp::analysis_snapshot& snapshot,
                                           const located_span&     definition,
                                           const lsp::base_layer&  base)
        -> std::vector<std::string> {
        std::vector<std::string> found;
        for (const auto& use : snapshot.references().uses_of(snapshot.manager(), definition)) {
            if (base.holds(use.path)) { continue; }
            found.emplace_back(fmt::format("{}:{}:{}",
                                           use.path.filename().string(),
                                           use.span.start.line + 1,
                                           use.span.start.column + 1));
        }
        std::ranges::sort(found);
        return found;
    }

    // Whether `file` is one the editor has or the workspace holds, whose every answer is compared
    [[nodiscard]] auto is_edited(const std::filesystem::path& file) const -> bool {
        return file.parent_path() == path("") || opened_.contains(file);
    }

    // Whether a file the editor has open doesn't parse as it is now
    [[nodiscard]] auto has_unparsed(lsp::analysis_snapshot& snapshot) const -> bool {
        return std::ranges::any_of(opened_, [&](const auto& file) {
            const auto module{snapshot.module_of(file)};
            return module && !module->parse_diagnostics.empty();
        });
    }

    auto compare_uses(lsp::analysis_snapshot& layered,
                      lsp::analysis_snapshot& fresh,
                      const lsp::base_layer&  base) -> void {
        for (const auto& [file, symbols] : fresh.workspace_index()) {
            if (base.holds(file) || !is_edited(file)) { continue; }
            INFO("identifiers of " << file.generic_string());
            const auto& expected_module{UNWRAP(fresh.module_of(file))};
            const auto& module{UNWRAP(layered.module_of(file))};
            const auto  expected{uses_in(fresh, expected_module)};
            const auto  got{uses_in(layered, module)};

            // Kept analysis also lays out unused types, so it may index extra fields; shared match
            usize at{0};
            for (const auto& wanted : expected) {
                while (at < got.size() && got[at].at < wanted.at) { ++at; }
                REQUIRE(at < got.size());
                INFO("flat:    " << describe(wanted));
                INFO("layered: " << describe(got[at]));
                if (got[at].per_instance || wanted.per_instance) {
                    CHECK(got[at].at == wanted.at);
                    CHECK(got[at].definition == wanted.definition);
                } else {
                    CHECK(got[at] == wanted);
                }
                if (!wanted.definition) { continue; }
                // Kept analysis may instantiate generics a fresh one skips, finding more uses
                const auto layered_uses{uses_outside(layered, *wanted.definition, base)};
                auto       fresh_uses{uses_outside(fresh, *wanted.definition, base)};
                // How much is read of what imports a file that doesn't parse depends on the order
                if (has_unparsed(fresh)) {
                    const auto own{fmt::format("{}:", file.filename().string())};
                    std::erase_if(fresh_uses,
                                  [&](const auto& use) { return !use.starts_with(own); });
                }
                INFO("layered uses: " << fmt::format("{}", fmt::join(layered_uses, ", ")));
                INFO("fresh uses:   " << fmt::format("{}", fmt::join(fresh_uses, ", ")));
                CHECK(std::ranges::includes(layered_uses, fresh_uses));
            }
        }
    }

    // What completion offers after the `.` at `dot`, by name
    [[nodiscard]] static auto members_after(lsp::analysis_snapshot& snapshot,
                                            const mod::module_t&    module,
                                            source_location dot) -> std::vector<std::string> {
        const auto context{lsp::completion_context_at(std::string_view{module.source},
                                                      {dot.line, dot.column + 1})};
        if (context.place != lsp::completion_place::MEMBER) { return {}; }
        const auto items = lsp::receiver_member_completions(snapshot.manager(),
                                                            snapshot.relations(),
                                                            snapshot.ctx().user_type_names,
                                                            module,
                                                            context,
                                                            snapshot.ctx().applied_impls);
        std::vector<std::string> names;
        for (const auto item : items) { names.emplace_back(item.value("label", "")); }
        std::ranges::sort(names);
        return names;
    }

    // Every `.` of the workspace's own files offers the members a fresh analysis finds there
    auto compare_members(lsp::analysis_snapshot& layered, lsp::analysis_snapshot& fresh) const
        -> void {
        for (const auto& file : {shapes(), table(), main()}) {
            const auto&            module{UNWRAP(layered.module_of(file))};
            const auto&            expected{UNWRAP(fresh.module_of(file))};
            const std::string_view text{module.source};
            source_location        at{0, 0};
            for (const char c : text) {
                if (c == '.') {
                    INFO(fmt::format("members at {}:{}:{}",
                                     file.filename().string(),
                                     at.line + 1,
                                     at.column + 1));
                    // The base read all of std, so it may know of more impls that apply
                    const auto offered{members_after(layered, module, at)};
                    const auto wanted{members_after(fresh, expected, at)};
                    INFO(fmt::format("{}\n{}", fmt::join(offered, ", "), fmt::join(wanted, ", ")));
                    CHECK(std::ranges::includes(offered, wanted));
                    // What the workspace itself declares is offered only where it still applies
                    for (const auto& name : offered) {
                        if (std::ranges::contains(wanted, name)) { continue; }
                        CHECK_FALSE(files_.shapes.contains(fmt::format("const {} = fn", name)));
                    }
                }
                at = c == '\n' ? source_location{at.line + 1, 0}
                               : source_location{at.line, at.column + 1};
            }
        }
    }

  private:
    tempdir                              dir_;
    fixture                              files_;
    stdx::rc<const lsp::analysis_config> config_;
    lsp::document_store                  store_{std::cerr};
    // Each file the last revision reported in, with what it showed
    ankerl::unordered_dense::map<std::filesystem::path, std::string> reported_;
    ankerl::unordered_dense::set<std::filesystem::path>              held_;
    // Each file the editor has had open, whose every answer is compared
    ankerl::unordered_dense::set<std::filesystem::path> opened_;
    stdx::rc<lsp::analysis_snapshot>                    kept_;
    usize                                               revisions_{0};
    usize                                               checks_{0};
};

// Typing, a type error and its fix inside functions, at both ends of the import graph
auto body_edits(std::string_view tag, fixture files) -> void {
    edited_workspace workspace{tag, std::move(files)};
    const auto&      shapes{workspace.files().shapes};
    const auto&      main{workspace.files().main};
    const auto       built{layers().bases.builds()};

    const std::string_view start{"let mut best: i32 = 0;"};
    workspace.edit(workspace.shapes(), replaced(shapes, start, "let mut best: i32 = 1;"));
    CHECK_FALSE(workspace.reported_in(workspace.shapes()));
    workspace.edit(workspace.shapes(), replaced(shapes, start, "let mut best: i32 = true;"));
    CHECK(workspace.reported_in(workspace.shapes()));
    workspace.edit(workspace.shapes(), shapes);
    CHECK_FALSE(workspace.reported_in(workspace.shapes()));

    workspace.edit(workspace.main(), replaced(main, "through.doubled()", "through.area()"));
    CHECK_FALSE(workspace.reported_in(workspace.main()));
    workspace.edit(workspace.main(), replaced(main, "through.doubled()", "through.missing()"));
    CHECK(workspace.reported_in(workspace.main()));
    CHECK(layers().bases.builds() == built);
    // Each of these changed only bodies, so none was analyzed from the base up
    CHECK(workspace.revisions() == 5);

    // Lines added to a body move what follows it, which other files still find
    const auto grown{replaced(shapes, start, "let mut best: i32 = 0;\n\n    let unused = best;")};
    workspace.edit(workspace.shapes(), grown);
    workspace.edit(workspace.main(), replaced(main, "through.doubled()", "through.area()"));
    CHECK(workspace.revisions() == 7);

    // Once the kept analysis has caught up, bodies revise over what it holds now
    workspace.settle();
    workspace.edit(workspace.shapes(), replaced(grown, "let unused = best;", "best = true;"));
    CHECK(workspace.reported_in(workspace.shapes()));
    workspace.edit(workspace.shapes(), shapes);
    CHECK_FALSE(workspace.reported_in(workspace.shapes()));
    CHECK(workspace.revisions() == 9);

    // Comments and blank lines change no token, wherever they are written
    const auto noted{"// shapes and what they hold\n\n" + shapes};
    workspace.edit(workspace.shapes(), noted);
    workspace.edit(workspace.shapes(), replaced(noted, start, "let mut best: i32 = 0; // none"));
    workspace.edit(workspace.shapes(), replaced(noted, start, "let mut best: i32 = true;"));
    CHECK(workspace.reported_in(workspace.shapes()));
    workspace.edit(workspace.main(), replaced(main, "through.doubled()", "through.area()"));
    CHECK(workspace.revisions() == 13);

    // A name declared outside the bodies is unused or not by what a changed body names
    const auto spare{shapes + "const spare: i32 = 0;\n"};
    workspace.edit(workspace.shapes(), spare);
    CHECK(workspace.reported_in(workspace.shapes()));
    workspace.edit(workspace.shapes(), replaced(spare, start, "let mut best: i32 = spare;"));
    CHECK_FALSE(workspace.reported_in(workspace.shapes()));
    workspace.edit(workspace.shapes(), spare);
    CHECK(workspace.reported_in(workspace.shapes()));
    CHECK(workspace.revisions() == 15);
}

// Bodies holding functions of their own, which take fewer and more parameters than they do
auto closure_edits(std::string_view tag, fixture files) -> void {
    edited_workspace workspace{tag, std::move(files)};
    const auto       built{layers().bases.builds()};
    const auto       nested{
        replaced(replaced(workspace.files().shapes,
                          "let mut best: i32 = 0;",
                          "let scaled = fn(n: i32, by: i32): i32 { return n * by; };\n"
                          "    let offset = fn(n: i32): i32 { return n + tally.count; };\n"
                          "    let mut best: i32 = scaled(offset(0), 2);"),
                 "{ return self.count + by; }",
                 "{\n        let twice = fn(n: i32): i32 { return n * 2; };\n"
                 "        return self.count + twice(by) - by;\n    }")};
    workspace.edit(workspace.shapes(), nested);
    INFO(workspace.shown());
    CHECK_FALSE(workspace.reported_in(workspace.shapes()));

    // The kept analysis now holds the functions written inside the two bodies
    workspace.settle();
    const auto before{workspace.revisions()};
    const auto edited{[&](std::string_view from, std::string_view to) {
        workspace.edit(workspace.shapes(), replaced(nested, from, to));
        return workspace.reported_in(workspace.shapes());
    }};
    CHECK_FALSE(edited("scaled(offset(0), 2);", "scaled(offset(0), 3);"));
    CHECK_FALSE(edited("twice(by) - by;", "twice(by) - by - by;"));
    CHECK(edited("twice(by) - by;", "twice() - by;"));
    CHECK(edited("return n * by;", "return n * missing;"));
    CHECK(edited("return n * 2;", "return n.missing;"));
    CHECK_FALSE(edited("return n + tally.count;", "return n + tally.step;"));
    CHECK(edited("let twice = fn(n: i32): i32 {", "let twice = fn(n: i32, m: i32): i32 {"));
    CHECK_FALSE(edited("scaled(offset(0), 2);", "scaled(offset(0), 2); // none"));
    CHECK(workspace.revisions() == before + 8);
    CHECK(layers().bases.builds() == built);
}

// A statement typed a piece at a time, most of the pieces not yet syntax
auto unfinished_edits(std::string_view tag, fixture files) -> void {
    edited_workspace workspace{tag, std::move(files)};
    const auto&      shapes{workspace.files().shapes};
    const auto       built{layers().bases.builds()};

    const std::string_view start{"let mut best: i32 = 0;"};
    const auto             typed{[&](std::string_view statement) {
        return replaced(shapes, start, fmt::format("{}\n    {}", start, statement));
    }};
    usize                  revisions{0};
    for (const std::string_view unfinished : {"let d",
                                              "let d = ",
                                              "let d = best.",
                                              "let d = tally.",
                                              "tally.",
                                              "let d = best +",
                                              "let d = (best + 1",
                                              "let d = best + 1",
                                              "if (best == 0) {",
                                              "missing(best,",
                                              // A string left open ends with its line
                                              "let s = \"text"}) {
        INFO(unfinished);
        workspace.edit(workspace.shapes(), typed(unfinished));
        CHECK(workspace.reported_in(workspace.shapes()));
        // The broken statement is inside a body, so only that body was checked again
        CHECK(workspace.revisions() == ++revisions);
    }
    workspace.edit(workspace.shapes(), typed("let _d = best + 1;"));
    CHECK_FALSE(workspace.reported_in(workspace.shapes()));
    workspace.edit(workspace.shapes(), shapes);
    CHECK(workspace.revisions() == revisions + 2);
    CHECK(layers().bases.builds() == built);
}

// A return type, a new field, and a declaration made private, each read by another file
auto signature_edits(std::string_view tag, fixture files) -> void {
    edited_workspace workspace{tag, std::move(files)};
    const auto&      shapes{workspace.files().shapes};
    const auto       built{layers().bases.builds()};

    workspace.edit(workspace.shapes(),
                   replaced(shapes, "(shapes: []Square): i32 {", "(shapes: []Square): u8 {"));
    CHECK(workspace.reported_in(workspace.shapes()));
    workspace.edit(workspace.shapes(),
                   replaced(shapes, "{ pub side: i32 }", "{ pub side: i32, pub tag: u8 }"));
    CHECK(workspace.reported_in(workspace.main()));
    workspace.edit(workspace.shapes(), replaced(shapes, "pub const Shape", "const Shape"));
    CHECK(workspace.reported_in(workspace.main()));
    workspace.edit(workspace.shapes(), shapes);
    CHECK_FALSE(workspace.reported_in(workspace.main()));
    CHECK(layers().bases.builds() == built);
}

// An impl moved to another type, one added for a type the base holds, and a derive removed
auto impl_edits(std::string_view tag, fixture files) -> void {
    edited_workspace workspace{tag, std::move(files)};
    const auto&      shapes{workspace.files().shapes};
    const auto       built{layers().bases.builds()};

    workspace.edit(workspace.shapes(),
                   replaced(shapes, "impl Shape for Square", "impl Shape for i32"));
    CHECK(workspace.reported_in(workspace.main()));
    workspace.edit(workspace.shapes(), shapes + workspace.files().impl_elsewhere);
    INFO(workspace.shown());
    CHECK_FALSE(workspace.reported_in(workspace.shapes()));
    CHECK_FALSE(workspace.reported_in(workspace.main()));

    if (workspace.files().derives) {
        workspace.edit(workspace.shapes(), replaced(shapes, "@[derive(std.cmp.Equatable)]", ""));
        CHECK(workspace.reported_in(workspace.main()));
    }
    CHECK(layers().bases.builds() == built);
}

// The body and signature of a function another file evaluates at compile time
auto comptime_edits(std::string_view tag, fixture files) -> void {
    edited_workspace workspace{tag, std::move(files)};
    const auto       built{layers().bases.builds()};

    workspace.edit(workspace.table(), replaced(TABLE, "while (i < 8)", "while (i < 4)"));
    CHECK_FALSE(workspace.reported_in(workspace.main()));
    workspace.edit(workspace.table(), replaced(TABLE, "return total;", "return total / 0;"));
    workspace.edit(workspace.table(), replaced(TABLE, "limit = fn(): i32", "limit = fn(): bool"));
    INFO(workspace.shown());
    CHECK(workspace.reported_in(workspace.table()));
    CHECK(layers().bases.builds() == built);
}

// A std file opened, edited and closed: it leaves the base while its text isn't the disk's
auto std_edits(std::string_view tag, fixture files) -> void {
    edited_workspace workspace{tag, std::move(files)};
    const auto&      main{workspace.files().main};
    const auto&      file{workspace.files().std_file};
    const auto       built{layers().bases.builds()};
    REQUIRE(workspace.base_holds(file));

    // Opened with the text it has on disk, a std file stays where it is
    const auto saved{workspace.text_of(file)};
    workspace.edit(file, saved);
    CHECK(workspace.base_holds(file));
    CHECK(layers().bases.builds() == built);

    workspace.edit(file, saved + "\npub const added_by_edit: i32 = 7;\n");
    CHECK_FALSE(workspace.base_holds(file));
    CHECK_FALSE(workspace.base_holds(std_path("mod.gh")));
    CHECK(layers().bases.builds() == built + 1);

    // The workspace reads the edit, and typing in the file doesn't build another base
    workspace.edit(workspace.main(), main + workspace.files().use_of_addition);
    CHECK_FALSE(workspace.reported_in(workspace.main()));
    workspace.edit(file, saved + "\npub const added_by_edit: i32 = true;\n");
    CHECK(workspace.reported_in(file));
    CHECK(layers().bases.builds() == built + 1);

    workspace.close(file);
    CHECK(workspace.base_holds(file));
    CHECK(workspace.reported_in(workspace.main()));
    CHECK(layers().bases.builds() == built + 2);
}

// `text` with `written` at the start of the first function body its importers don't read
[[nodiscard]] auto in_first_body(const std::string& text, std::string_view written) -> std::string {
    mod::parse_cache cache;
    const auto       parsed{cache.get("edited.gh", text)};
    const auto       bodies{mod::elided_bodies(parsed->source, parsed->ast)};
    REQUIRE_FALSE(bodies.empty());
    auto out{text};
    out.insert(bodies.front().start + 1, written);
    return out;
}

auto std_body_edits(std::string_view tag, fixture files, std::string_view edited) -> void {
    // The compiler's own workspace holds std, tests and all, and the source of `builtin`
    edited_workspace workspace{
        tag,
        std::move(files),
        stdx::make_rc<const lsp::analysis_config>(lsp::analysis_config{.library_tests = true})};
    workspace.add_root(std_path("../sema/builtin.gh"));
    const auto before{workspace.revisions()};
    const auto file{std_path(edited)};
    INFO(file.generic_string());
    const auto saved{workspace.text_of(file)};
    workspace.edit(file, saved);

    workspace.edit(file, in_first_body(saved, "\n    const added_by_edit: i32 = 1;"));
    workspace.edit(file, in_first_body(saved, "\n    const added_by_edit: i32 = true;"));
    CHECK(workspace.reported_in(file));
    workspace.edit(file,
                   in_first_body(saved,
                                 "\n    const added_by_edit: i32 = 1;"
                                 "\n    const pasted_by_edit: i32 = added_by_edit + 1;"
                                 "\n    @assert(pasted_by_edit == 2);"));
    // A statement still being written
    for (const std::string_view unfinished :
         {"\n    const added_by_edit: i32 = ", "\n    added_by_edit.", "\n    if (true) {"}) {
        workspace.edit(file, in_first_body(saved, unfinished));
        CHECK(workspace.reported_in(file));
    }
    workspace.edit(file, saved);
    INFO(workspace.shown_in(file));
    CHECK_FALSE(workspace.reported_in(file));
    workspace.close(file);
    // Most of these changed only a body, so they were checked over the analysis before them
    CHECK(workspace.revisions() > before);
}

// A file a module embeds, changed on disk under an analysis that already read it
auto embed_edits(std::string_view tag, fixture files) -> void {
    edited_workspace workspace{tag, std::move(files)};
    const auto&      main{workspace.files().main};
    const auto       built{layers().bases.builds()};

    workspace.save("data.txt", "four");
    const auto embedded{
        fmt::format("const data = @embed(\"{}\");\n", workspace.path("data.txt").generic_string())};
    workspace.edit(workspace.main(),
                   main + embedded + "pub const sized: [data.len]u8 = [4]u8{ 1, 2, 3, 4 };\n");
    INFO(workspace.shown());
    CHECK_FALSE(workspace.reported_in(workspace.main()));

    workspace.save("data.txt", "longer than four");
    INFO(workspace.shown());
    CHECK(workspace.reported_in(workspace.main()));
    CHECK(layers().bases.builds() == built);
}

} // namespace

TEST_CASE("Body edits over the base answer as a fresh analysis does") {
    body_edits("incremental_body", plain_fixture());
}

TEST_CASE("Edits to a body holding functions of its own answer as a fresh analysis does") {
    closure_edits("incremental_closure", plain_fixture());
}

TEST_CASE("A statement being typed in a body answers as a fresh analysis does") {
    unfinished_edits("incremental_unfinished", plain_fixture());
}

TEST_CASE("Signature edits over the base reach the files that import them") {
    signature_edits("incremental_signature", plain_fixture());
}

TEST_CASE("Impl edits over the base match a fresh analysis") {
    impl_edits("incremental_impl", plain_fixture());
}

TEST_CASE("An edit to a function evaluated at compile time over the base reaches its readers") {
    comptime_edits("incremental_comptime", plain_fixture());
}

TEST_CASE("An edited std file leaves the base with what imports it, and rejoins when closed") {
    std_edits("incremental_std", plain_fixture());
}

TEST_CASE("A change to an embedded file over the base is read by the next analysis") {
    embed_edits("incremental_embed", plain_fixture());
}

// The same scripts over a workspace that uses std throughout, each fresh analysis reading it all
TEST_CASE("Edit scripts over a workspace that uses std match fresh analyses",
          "[.lsp-incremental]") {
    SECTION("bodies") { body_edits("incremental_std_body", std_fixture()); }
    SECTION("signatures") { signature_edits("incremental_std_signature", std_fixture()); }
    SECTION("impls and derives") { impl_edits("incremental_std_impl", std_fixture()); }
    SECTION("compile-time") { comptime_edits("incremental_std_comptime", std_fixture()); }
    SECTION("std files") { std_edits("incremental_std_std", std_fixture()); }
    SECTION("embedded files") { embed_edits("incremental_std_embed", std_fixture()); }
    // Each takes minutes, so they are sections of their own to run side by side
    SECTION("bodies of std.sort") {
        std_body_edits("incremental_std_sort", std_fixture(), "sort/mod.gh");
    }
    SECTION("bodies of std.fmt") {
        std_body_edits("incremental_std_fmt", std_fixture(), "fmt/mod.gh");
    }
    SECTION("bodies of std.mem") {
        std_body_edits("incremental_std_mem", std_fixture(), "mem/allocator.gh");
    }
}

} // namespace ghoti::tests
