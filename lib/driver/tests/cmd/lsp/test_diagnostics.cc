#include <algorithm>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/module/overlay_loader.hh"
#include "compiler/module/sema/error.hh"
#include "compiler/sema/type.hh"
#include "driver/cmd/lsp/diagnostics.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/session.hh"
#include "helpers/json_read.hh"
#include "support/diagnostic.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("to_lsp_diagnostics is empty for a clean module") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_diagnostics_clean.gh"};
    CHECK(loader.add(path, "pub const x = 5;\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    CHECK(lsp::to_lsp_diagnostics(*module).empty());
}

TEST_CASE("to_lsp_diagnostics reports a bounded body using more than its bounds (#814)") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_diagnostics_bounded.gh"};
    CHECK(loader.add(path, R"(
pub const heaviest = fn(comptime T: type, items: []T): T where T: builtin.Comparable {
    _ = items[0].weight();
    return items[0];
};
)"));
    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    const auto diagnostics = lsp::to_lsp_diagnostics(*module);
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0]["code"] == "BODY_EXCEEDS_BOUNDS");
    CHECK(diagnostics[0]["range"]["start"]["line"] == 2);
}

TEST_CASE("to_lsp_diagnostics reports a syntax error with a code, message, and range") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_diagnostics_broken.gh"};
    CHECK(loader.add(path, "pub const x = ;\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    const auto diagnostics = lsp::to_lsp_diagnostics(*module);
    REQUIRE(diagnostics.size() == 1);

    const auto& diag{diagnostics[0]};
    CHECK(diag["severity"] == 1);
    CHECK(diag["source"] == "ghoti");
    CHECK(diag["code"] == "MISSING_PREFIX_PARSER");
    CHECK_FALSE(read<std::string>(diag["message"]).empty());
    CHECK(diag["range"]["start"]["line"] == 0);
}

TEST_CASE("to_lsp_diagnostics reports a deprecated use as a tagged warning") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_diagnostics_deprecated.gh"};
    CHECK(loader.add(path, R"(
@[deprecated("use `newer`")]
const older = fn(): i32 { return 1; };
pub const x = older();
)"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    CHECK(module->is_ok());

    const auto diagnostics = lsp::to_lsp_diagnostics(*module);
    REQUIRE(diagnostics.size() == 1);
    const auto& diag{diagnostics[0]};
    CHECK(diag["severity"] == 2);
    CHECK(diag["code"] == "DEPRECATED_USE");
    CHECK(diag["tags"] == lsp::json::array({lsp::diagnostic_tag::DEPRECATED_USE}));
    CHECK(diag["message"] == "'older' is deprecated: use `newer`");
    CHECK(diag["range"]["start"]["line"] == 3);
}

TEST_CASE("to_lsp_diagnostics fades an unused name and offers to remove it") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_diagnostics_unused.gh"};
    CHECK(loader.add(path, R"(
pub const run = fn(): i32 {
    const spare = 1;
    return 0;
};
)"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    CHECK(module->is_ok());

    const auto diagnostics = lsp::to_lsp_diagnostics(*module);
    REQUIRE(diagnostics.size() == 1);
    const auto& diag{diagnostics[0]};
    CHECK(diag["severity"] == 2);
    CHECK(diag["code"] == "UNUSED_DECLARATION");
    CHECK(diag["tags"] == lsp::json::array({lsp::diagnostic_tag::UNNECESSARY}));
    CHECK(diag["message"] == "Local 'spare' is never used");
    CHECK(diag["range"]["start"]["line"] == 2);
    CHECK(diag["data"]["fixes"][0]["title"] == "Remove 'spare'");
    CHECK(diag["data"]["fixes"][1]["title"] == "Rename it '_spare'");
}

TEST_CASE("An error in an imported module's code is placed at the import that leads to it") {
    mod::overlay_loader loader;
    CHECK(loader.add(std::filesystem::path{"test_diagnostics_dep.gh"}, "pub const one = 1;\n"));
    const std::filesystem::path path{"test_diagnostics_user.gh"};
    CHECK(loader.add(path, R"(
import "test_diagnostics_dep.gh" as dep;
pub const x = dep.one;
)"));

    auto session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    auto module{UNWRAP(session->analyze(path))};

    // The imported module, as the alias's type names it
    stdx::option<mod::module_t&> dep;
    for (const auto id : module->ast.nodes_of<ast::import_stmt>()) {
        const auto named{module->ast.get_as<ast::import_stmt>(id).get_name(module->ast)};
        REQUIRE(named);
        const auto type{module->get_sema_type_opt(named->first)};
        REQUIRE(type);
        dep = type->get_data().as<sema::types::module_t>().imported;
    }
    REQUIRE(dep);

    // An error written in the imported file, which that file doesn't report itself
    sema::diagnostics list;
    sema::diagnostic  foreign{"wrong", sema::error::TYPE_MISMATCH, source_span{{0, 10}, {0, 13}}};
    foreign.set_origin(*dep);
    list.push_back(foreign);
    module->diagnostics.emplace<sema::diagnostics>(std::move(list));

    const auto diagnostics = lsp::to_lsp_diagnostics(*module);
    REQUIRE(diagnostics.size() == 1);
    const auto& diag{diagnostics[0]};
    CHECK(read<std::string>(diag["message"]).ends_with("test_diagnostics_dep.gh:1:11: wrong"));
    CHECK(diag["range"]["start"]["line"] == 1);
    const auto& related{diag["relatedInformation"][0]};
    CHECK(read<std::string>(related["location"]["uri"]).ends_with("test_diagnostics_dep.gh"));
    CHECK(related["location"]["range"]["start"]["character"] == 10);
}

TEST_CASE("An error in an instance made from this file is placed at the call that made it") {
    mod::overlay_loader loader;
    CHECK(loader.add(std::filesystem::path{"test_diagnostics_lib.gh"}, "pub const one = 1;\n"));
    const std::filesystem::path path{"test_diagnostics_caller.gh"};
    CHECK(loader.add(path, R"(
import "test_diagnostics_lib.gh" as lib;
pub const x = lib.one;
)"));

    auto                         session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    auto                         module{UNWRAP(session->analyze(path))};
    stdx::option<mod::module_t&> dep;
    for (const auto id : module->ast.nodes_of<ast::import_stmt>()) {
        const auto named{module->ast.get_as<ast::import_stmt>(id).get_name(module->ast)};
        REQUIRE(named);
        dep = module->get_sema_type_opt(named->first)
                  ->get_data()
                  .as<sema::types::module_t>()
                  .imported;
    }
    REQUIRE(dep);

    // The library's error names this file's call through its instance note
    sema::diagnostics list;
    sema::diagnostic  foreign{"wrong", sema::error::TYPE_MISMATCH, source_span{{0, 10}, {0, 13}}};
    foreign.set_origin(*dep);
    foreign.with_note("in the instance of 'lib.f' called here",
                      located_span{module->path, source_span{{2, 14}, {2, 21}}});
    list.push_back(foreign);
    module->diagnostics.emplace<sema::diagnostics>(std::move(list));

    const auto diagnostics = lsp::to_lsp_diagnostics(*module);
    REQUIRE(diagnostics.size() == 1);
    CHECK(diagnostics[0]["range"]["start"]["line"] == 2);
    CHECK(diagnostics[0]["range"]["start"]["character"] == 14);
}

TEST_CASE("to_lsp_diagnostics reports a `@compileLog` as information") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_diagnostics_compile_log.gh"};
    CHECK(loader.add(path, R"(
pub const main = fn(): i32 {
    @compileLog("built " ++ "here");
    return 0;
};
)"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    CHECK(module->is_ok());

    const auto diagnostics = lsp::to_lsp_diagnostics(*module);
    REQUIRE(diagnostics.size() == 1);
    const auto& diag{diagnostics[0]};
    CHECK(diag["severity"] == 3);
    CHECK(diag["code"] == "COMPILE_LOG");
    CHECK(diag["message"] == "built here");
    CHECK(diag["range"]["start"]["line"] == 2);
}

TEST_CASE("a shared session that analyzes two impls of one interface keeps inherited defaults") {
    mod::overlay_loader loader;
    CHECK(loader.add(std::filesystem::path{"reader.gh"}, R"(
        pub const Result = fn(comptime T: type, comptime E: type): type { return union(enum) { ok: T, err: E }; };
        impl(T: type, E: type) builtin.Unwrappable for Result(T, E) {
            const Output = T;
            const Residual = E;
            pub const branch = fn(&mut? self): builtin.Flow(&mut? T, E) {
                return match (self) {
                    .ok(|&mut? v|) => .{ .@"continue" = v },
                    .err(|e|) => .{ .@"break" = e },
                };
            };
        }
        impl(T: type, E: type) builtin.Rewrappable for Result(T, E) {
            const From = E;
            pub const from_residual = fn(r: E): @This() { return .{ .err = r }; };
        }
        pub const Reader = interface {
            Error: type;
            pub const read = fn(&mut self, buf: []mut u8): Result(usize, Error);
            pub const readAll = fn(&mut self, buf: []mut u8): Result(usize, Error) {
                let mut i: usize = 0;
                loop {
                    if (i == buf.len) { break; }
                    let n = self.read(buf[i..])?;
                    if (n == 0) { break; }
                    i += n;
                };
                return .{ .ok = i };
            };
        };
    )"));
    constexpr std::string_view impl_body{R"(
        import "reader.gh" as reader;
        pub const {0} = struct {{ pub data: []mut u8, pub pos: usize = 0 }};
        impl reader.Reader for {0} {{
            const Error = u8;
            pub const read = fn(&mut self, buf: []mut u8): reader.Result(usize, Error) {{
                let rem = self.data.len - self.pos;
                let n = if (buf.len < rem) buf.len else rem;
                self.pos += n;
                return .{{ .ok = n }};
            }};
        }}
        pub const drain = fn(s: &mut {0}, out: []mut u8): usize {{
            return match (s.readAll(out)) {{ .ok(|n|) => n, .err => 0uz }};
        }};
    )"};

    // `early.gh` resolves `reader::Reader` first
    CHECK(loader.add(std::filesystem::path{"early.gh"}, fmt::format(impl_body, "Early")));
    CHECK(loader.add(std::filesystem::path{"late.gh"}, fmt::format(impl_body, "Late")));

    auto session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    DISCARD(session->analyze(std::filesystem::path{"early.gh"}));

    // `late.gh` then implements the cached interface.
    const auto late{UNWRAP(session->analyze(std::filesystem::path{"late.gh"}))};
    CHECK(lsp::to_lsp_diagnostics(*late).empty());
}

TEST_CASE("to_lsp_diagnostics spans a parse error's whole token") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_diagnostics_token_span.gh"};
    CHECK(loader.add(path, "pub const x = else;\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    const auto diagnostics = lsp::to_lsp_diagnostics(*module);
    REQUIRE_FALSE(diagnostics.empty());

    const auto& range{diagnostics[0]["range"]};
    CHECK(range["start"]["character"] == 14);
    CHECK(range["end"]["character"] == 18);
}

TEST_CASE("to_lsp_diagnostics leaves out uses of a declaration a syntax error dropped") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_diagnostics_dropped.gh"};
    CHECK(loader.add(path,
                     "pub const helper = fn(): i32 { return 1 +; };\n"
                     "pub const main = fn(): i32 { return helper() + missing; };\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    const auto diagnostics = lsp::to_lsp_diagnostics(*module);

    // The syntax error, and the real mistake `missing`, but nothing about `helper`
    std::vector<std::string> messages;
    for (const auto d : diagnostics) { messages.emplace_back(read<std::string>(d["message"])); }
    CAPTURE(messages);
    REQUIRE(messages.size() == 2);
    CHECK(diagnostics[0]["range"]["start"]["line"] == 0);
    CHECK(messages[1].find("missing") != std::string::npos);
}

TEST_CASE("to_lsp_diagnostics sorts and carries labels and notes") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_diagnostics_related.gh"};
    const std::filesystem::path other{"test_diagnostics_related_other.gh"};
    CHECK(loader.add(path, "pub const a = 1;\npub const b = 2;\n"));

    auto session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    auto module{UNWRAP(session->analyze(path))};

    sema::diagnostics list;
    sema::diagnostic  late{"late", sema::error::TYPE_MISMATCH, source_span{{1, 6}, {1, 7}}};
    late.with_primary_label("this one")
        .with_label({other, source_span{{0, 2}, {0, 4}}}, "declared here")
        .with_note("unlocated context")
        .with_note("located context", located_span{path, source_span{{0, 0}, {0, 5}}});
    list.push_back(late);
    list.emplace_back("early", sema::error::TYPE_MISMATCH, source_location{0, 6});
    module->diagnostics.emplace<sema::diagnostics>(std::move(list));

    const auto diagnostics = lsp::to_lsp_diagnostics(*module);
    REQUIRE(diagnostics.size() == 2);
    CHECK(diagnostics[0]["message"] == "early");
    CHECK_FALSE(diagnostics[0].contains("relatedInformation"));

    const auto& diag{diagnostics[1]};
    CHECK(diag["message"] == "late\nnote: unlocated context");
    CHECK(diag["range"]["start"]["character"] == 6);
    CHECK(diag["range"]["end"]["character"] == 7);

    const auto& related{diag["relatedInformation"]};
    REQUIRE(related.size() == 3);
    CHECK(related[0]["message"] == "this one");
    CHECK(related[1]["message"] == "declared here");
    CHECK(read<std::string>(related[1]["location"]["uri"])
              .ends_with("test_diagnostics_related_other.gh"));
    CHECK(related[1]["location"]["range"]["end"]["character"] == 4);
    CHECK(related[2]["message"] == "located context");
}

TEST_CASE("A redeclaration sends its earlier declaration as related information") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_diagnostics_redeclared.gh"};
    CHECK(loader.add(path, "const a = 1;\nconst a = 2;\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    const auto diagnostics = lsp::to_lsp_diagnostics(*module);
    const auto found{std::ranges::find_if(
        diagnostics, [](lsp::json_view d) { return d["code"] == "IDENTIFIER_REDECLARATION"; })};
    REQUIRE(found != diagnostics.end());

    const auto& diag{*found};
    CHECK(diag["message"] == "Redeclaration of symbol 'a'");
    CHECK(diag["range"]["start"]["line"] == 1);
    const auto& related{diag["relatedInformation"]};
    REQUIRE(related.size() == 1);
    CHECK(related[0]["message"] == "previous declaration is here");
    CHECK(related[0]["location"]["range"]["start"]["line"] == 0);
    CHECK(related[0]["location"]["range"]["start"]["character"] == 6);
    CHECK(related[0]["location"]["range"]["end"]["character"] == 7);
}

namespace {

// Each diagnostic of `text` as `line:code`, in the order the editor shows them
[[nodiscard]] auto reported_for(std::string_view text) -> std::vector<std::string> {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_diagnostics_recovery.gh"};
    CHECK(loader.add(path, std::string{text}));
    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    std::vector<std::string> out;
    for (const auto d : lsp::to_lsp_diagnostics(*module)) {
        out.emplace_back(fmt::format(
            "{}:{}", read<i64>(d["range"]["start"]["line"]), read<std::string>(d["code"])));
    }
    return out;
}

} // namespace

TEST_CASE("A syntax error in a body leaves the rest of the function checked") {
    using reported = std::vector<std::string>;
    // The statement after the broken one has a mistake of its own, and `b` is quiet where used
    CHECK(reported_for("pub const main = fn(): i32 {\n"
                       "    let a = 1;\n"
                       "    let b = a +;\n"
                       "    let c: bool = a;\n"
                       "    return a + b + c;\n"
                       "};\n") == reported{"2:MISSING_PREFIX_PARSER", "3:TYPE_MISMATCH"});
    CHECK(reported_for("pub const main = fn(): i32 {\n"
                       "    let a = 1;\n"
                       "    let d = a +;\n"
                       "    return a;\n"
                       "};\n") == reported{"2:MISSING_PREFIX_PARSER"});
    CHECK(reported_for("pub const main = fn(): i32 {\n"
                       "    let a = 1;\n"
                       "    if (a == 1) {\n"
                       "        let d = a +;\n"
                       "    }\n"
                       "    return missing;\n"
                       "};\n") == reported{"3:MISSING_PREFIX_PARSER", "5:UNDECLARED_IDENTIFIER"});
}

TEST_CASE("A declaration with an unreadable value is quiet where it is used") {
    using reported = std::vector<std::string>;
    CHECK(reported_for("const X: i32 = ;\n"
                       "const Y = X + 1;\n"
                       "pub const main = fn(): i32 { return X + Y + missing; };\n") ==
          reported{"0:MISSING_PREFIX_PARSER", "2:UNDECLARED_IDENTIFIER"});
    CHECK(reported_for("const f = fn(a: i32, : i32): i32 { return a; };\n"
                       "pub const main = fn(): i32 { return f(1, 2) + missing; };\n") ==
          reported{"0:ILLEGAL_IDENTIFIER", "1:UNDECLARED_IDENTIFIER"});
}

TEST_CASE("A name that is not declared is reported once") {
    using reported = std::vector<std::string>;
    CHECK(reported_for("const one = fn(): i32 { return 1; };\n"
                       "pub const main = fn(): i32 { return one() + missing; };\n") ==
          reported{"1:UNDECLARED_IDENTIFIER"});
}

} // namespace ghoti::tests
