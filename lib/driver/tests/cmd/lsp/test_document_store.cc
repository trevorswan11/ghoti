#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ostream.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/document_store.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/rpc.hh"
#include "support/diagnostic.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

auto find(const lsp::document_store::touched_modules& results, const std::filesystem::path& path)
    -> stdx::option<const lsp::json&> {
    for (const auto& [touched, diagnostics] : results) {
        if (touched == std::filesystem::weakly_canonical(path)) { return diagnostics; }
    }
    return stdx::none;
}

} // namespace

TEST_CASE("document_store publishes and then clears diagnostics across an update") {
    lsp::document_store         store{std::cerr};
    const std::filesystem::path path{"test_document_store_scratch.gh"};

    const auto  broken{store.update(path, "pub const x = ;\n")};
    const auto& broken_diags{UNWRAP(find(broken, path))};
    CHECK(broken_diags.size() == 1);

    const auto  fixed{store.update(path, "pub const x = 5;\n")};
    const auto& fixed_diags{UNWRAP(find(fixed, path))};
    CHECK(fixed_diags.empty());
}

TEST_CASE("document_store close does not break a later update for the same path") {
    lsp::document_store         store{std::cerr};
    const std::filesystem::path path{"test_document_store_close.gh"};

    const auto first{store.update(path, "pub const x = 5;\n")};
    CHECK(find(first, path));
    store.close(path);

    const auto reopened{store.update(path, "pub const y = 5;\n")};
    CHECK(find(reopened, path));
}

TEST_CASE("document_store workspace_symbols indexes every top-level declaration touched") {
    lsp::document_store         store{std::cerr};
    const std::filesystem::path path{"test_document_store_workspace.gh"};
    CHECK(!store.update(path, "pub const alpha = 1;\npub const beta = 2;\n").empty());

    const auto all = store.workspace_symbols("");
    CHECK(lsp::has_field(all, "name", "alpha"));
    CHECK(lsp::has_field(all, "name", "beta"));
}

TEST_CASE("document_store workspace_symbols filters case-insensitively by substring") {
    lsp::document_store         store{std::cerr};
    const std::filesystem::path path{"test_document_store_workspace_filter.gh"};
    CHECK(!store.update(path, "pub const FooBar = 1;\npub const other = 2;\n").empty());

    const auto matched = store.workspace_symbols("foob");
    CHECK(lsp::has_field(matched, "name", "FooBar"));
    CHECK_FALSE(lsp::has_field(matched, "name", "other"));
}

TEST_CASE("document_store workspace_symbols falls back to a closed document's saved contents") {
    const tempdir dir{"workspace_closed"};
    dir.write("closed.gh", "pub const on_disk = 1;\n");
    const auto path{dir.path / "closed.gh"};

    lsp::document_store store{std::cerr};
    CHECK(!store.update(path, "pub const unsaved = 1;\n").empty());
    CHECK(lsp::has_field(store.workspace_symbols(""), "name", "unsaved"));

    store.close(path);
    CHECK(lsp::has_field(store.workspace_symbols(""), "name", "on_disk"));
    CHECK_FALSE(lsp::has_field(store.workspace_symbols(""), "name", "unsaved"));
}

TEST_CASE("document_store finds references in a file that imports the queried definition") {
    lsp::document_store         store{std::cerr};
    const std::filesystem::path helper_path{"test_ds_xmod_helper.gh"};
    const std::filesystem::path main_path{"test_ds_xmod_main.gh"};

    CHECK(!store.update(helper_path, "pub const value = 42;\n").empty());
    CHECK(!store
               .update(main_path,
                       "import \"test_ds_xmod_helper.gh\" as helper;\n"
                       "pub const x = helper.value;\n")
               .empty());

    const auto helper_module{UNWRAP(store.analyze(helper_path))};
    const auto definition{UNWRAP(lsp::definition_location_at(*helper_module, {0, 10}))};

    const auto refs{lsp::find_references(store.manager(), definition)};
    REQUIRE(refs.size() == 1);
    CHECK(refs[0].path == std::filesystem::weakly_canonical(main_path));
    CHECK(refs[0].span.start.line == 1);
    CHECK(refs[0].span.start.column == 21);
}

TEST_CASE("document_store finds references in generic code that nothing instantiates") {
    lsp::document_store         store{std::cerr};
    const std::filesystem::path types_path{"test_ds_unread_types.gh"};
    const std::filesystem::path user_path{"test_ds_unread_user.gh"};
    CHECK(!store.update(types_path, "pub const T = struct { x: i32 };\n").empty());
    CHECK(!store
               .update(user_path,
                       "import \"test_ds_unread_types.gh\" as types;\n"
                       "const J = interface { const j = fn(&self, w: i32): i32; };\n"
                       "const made = fn(comptime U: type, v: types.T): i32 {\n"
                       "    let w: types.T = v;\n"
                       "    return w.x;\n"
                       "};\n"
                       "const Ctor = fn(comptime U: type): type {\n"
                       "    return struct { y: types.T, const go = fn(&self): i32 { return "
                       "self.y.x; }; };\n"
                       "};\n"
                       "impl(comptime U: type) J for Ctor(U) {\n"
                       "    const j = fn(&self, w: i32): i32 { let t: types.T = .{ .x = w }; "
                       "return t.x; };\n"
                       "}\n")
               .empty());

    const auto types{UNWRAP(store.analyze(types_path))};
    const auto lines_using{[&](source_location declared) {
        const auto         found{UNWRAP(lsp::definition_location_at(*types, declared))};
        std::vector<usize> lines;
        for (const auto& use : lsp::find_references(store.manager(), found)) {
            lines.emplace_back(use.span.start.line);
        }
        return lines;
    }};
    CHECK(lines_using({0, 10}) == std::vector<usize>{2, 3, 7, 10});
    CHECK(lines_using({0, 23}) == std::vector<usize>{4, 7, 10});
}

TEST_CASE("document_store follows what an unread call returns, unless that is the call itself") {
    lsp::document_store         store{std::cerr};
    const std::filesystem::path path{"test_ds_unread_call.gh"};
    CHECK(!store
               .update(path,
                       "const f = fn(comptime n: usize): f(n) { return .x; };\n"
                       "const @\"type\" = struct { x: i32 };\n"
                       "const make = fn(): @\"type\" { let x: i32 = 0; return .{ .x = x }; };\n"
                       "const unused = fn(comptime U: type): i32 { return make().x; };\n")
               .empty());

    const auto module{UNWRAP(store.analyze(path))};
    const auto lines_using{[&](source_location declared) {
        const auto         found{UNWRAP(lsp::definition_location_at(*module, declared))};
        std::vector<usize> lines;
        for (const auto& use : lsp::find_references(store.manager(), found)) {
            lines.emplace_back(use.span.start.line);
        }
        return lines;
    }};
    CHECK(lines_using({1, 25}) == std::vector<usize>{2, 3});
    CHECK(lines_using({2, 33}) == std::vector<usize>{2});
}

TEST_CASE("document_store resolves a test's subject to the declaration it names") {
    lsp::document_store         store{std::cerr};
    const std::filesystem::path path{"test_ds_test_subject.gh"};
    CHECK(!store
               .update(path,
                       "pub const free = fn(): void {};\n"
                       "pub const S = struct { pub const get = fn(): i32 { return 1; }; };\n"
                       "test free \"releases\" { free(); }\n"
                       "test S.get { _ = S.get(); }\n")
               .empty());

    const auto module{UNWRAP(store.analyze(path))};
    const auto freed{UNWRAP(lsp::definition_location_at(*module, {2, 6}))};
    CHECK(freed.span.start.line == 0);
    CHECK(freed.span.start.column == 10);
    const auto got{UNWRAP(lsp::definition_location_at(*module, {3, 8}))};
    CHECK(got.span.start.line == 1);
    CHECK(got.span.start.column == 33);
}

TEST_CASE("document_store finds the upstream reference regardless of which file was opened first") {
    lsp::document_store         store{std::cerr};
    const std::filesystem::path helper_path{"test_ds_xmod_order_helper.gh"};
    const std::filesystem::path main_path{"test_ds_xmod_order_main.gh"};

    // main opened before helper, the reverse of the previous test
    CHECK(!store
               .update(main_path,
                       "import \"test_ds_xmod_order_helper.gh\" as helper;\n"
                       "pub const x = helper.value;\n")
               .empty());
    CHECK(!store.update(helper_path, "pub const value = 42;\n").empty());

    const auto helper_module{UNWRAP(store.analyze(helper_path))};
    const auto definition{UNWRAP(lsp::definition_location_at(*helper_module, {0, 10}))};

    const auto refs{lsp::find_references(store.manager(), definition)};
    REQUIRE(refs.size() == 1);
    CHECK(refs[0].path == std::filesystem::weakly_canonical(main_path));
}

TEST_CASE(
    "document_store reflects a downstream edit in a later upstream-relative references query") {
    lsp::document_store         store{std::cerr};
    const std::filesystem::path helper_path{"test_ds_xmod_edit_helper.gh"};
    const std::filesystem::path main_path{"test_ds_xmod_edit_main.gh"};

    CHECK(!store.update(helper_path, "pub const value = 42;\n").empty());
    CHECK(!store
               .update(main_path,
                       "import \"test_ds_xmod_edit_helper.gh\" as helper;\n"
                       "pub const x = helper.value;\n")
               .empty());

    const auto definition_of = [&] {
        const auto helper_module{UNWRAP(store.analyze(helper_path))};
        return UNWRAP(lsp::definition_location_at(*helper_module, {0, 10}));
    };
    REQUIRE(lsp::find_references(store.manager(), definition_of()).size() == 1);

    // A second didChange adding a second usage of helper.value
    CHECK(!store
               .update(main_path,
                       "import \"test_ds_xmod_edit_helper.gh\" as helper;\n"
                       "pub const x = helper.value;\n"
                       "pub const y = helper.value;\n")
               .empty());

    CHECK(lsp::find_references(store.manager(), definition_of()).size() == 2);
}

TEST_CASE("document_store only finds references in files it has actually opened or queried") {
    lsp::document_store         store{std::cerr};
    const std::filesystem::path helper_path{"test_ds_xmod_unopened_helper.gh"};
    CHECK(!store.update(helper_path, "pub const value = 42;\n").empty());

    // No importer of `value` was ever opened via update() or queried via analyze()
    const auto helper_module{UNWRAP(store.analyze(helper_path))};
    const auto definition{UNWRAP(lsp::definition_location_at(*helper_module, {0, 10}))};
    CHECK(lsp::find_references(store.manager(), definition).empty());
}

TEST_CASE("an edit defers its rebuild until something reads the graph") {
    lsp::document_store         store{std::cerr};
    const std::filesystem::path path{"test_ds_edit_deferred.gh"};

    store.edit(path, "pub const x = 5;\n");
    CHECK(store.take_pending_diagnostics().empty());

    // The edit's rebuild runs on this read, and it must already see the latest text
    store.edit(path, "pub const x = 6; pub const y = 1;\n");
    const auto module{UNWRAP(store.analyze(path))};
    CHECK(!module->index.occurrences().empty());
    CHECK(lsp::has_field(store.workspace_symbols(""), "name", "y"));
    CHECK(find(store.take_pending_diagnostics(), path));
}

TEST_CASE("rebuild_if_dirty only rebuilds after an edit") {
    lsp::document_store         store{std::cerr};
    const std::filesystem::path path{"test_ds_rebuild_if_dirty.gh"};

    store.rebuild_if_dirty();
    CHECK(store.take_pending_diagnostics().empty());

    store.edit(path, "pub const x = ;\n");
    store.rebuild_if_dirty();
    CHECK(UNWRAP(find(store.take_pending_diagnostics(), path)).size() == 1);

    store.rebuild_if_dirty();
    CHECK(store.take_pending_diagnostics().empty());
}

TEST_CASE("seed_known_roots discovers cross-file references without ever opening either file") {
    const tempfile helper_file{"seed_helper"};
    {
        std::ofstream helper_out{helper_file.path};
        fmt::println(helper_out, "pub const value = 42;");
    }
    const tempfile main_file{"seed_main"};
    {
        std::ofstream main_out{main_file.path};
        fmt::println(main_out,
                     "import \"{}\" as helper;\npub const x = helper.value;",
                     helper_file.path.filename().string());
    }

    lsp::document_store store{std::cerr};
    const auto          seeded{store.seed_known_roots({helper_file.path, main_file.path})};
    CHECK(!seeded.empty());

    const auto helper_module{UNWRAP(store.analyze(helper_file.path))};
    const auto definition{UNWRAP(lsp::definition_location_at(*helper_module, {0, 10}))};
    const auto refs{lsp::find_references(store.manager(), definition)};
    REQUIRE(refs.size() == 1);
    CHECK(refs[0].path == std::filesystem::weakly_canonical(main_file.path));
}

TEST_CASE("a known file that disappears leaves the index and has its diagnostics cleared") {
    const tempdir dir{"vanishing_root"};
    dir.write("gone.gh", "pub const vanishing: i32 = true;\n");
    const auto gone{dir.path / "gone.gh"};

    lsp::document_store store{std::cerr};
    const auto          seeded{store.seed_known_roots({gone})};
    CHECK(UNWRAP(find(seeded, gone)).size() == 1);
    CHECK(lsp::has_field(store.workspace_symbols(""), "name", "vanishing"));

    // As if its drive were unmounted: the next rebuild can't read it
    std::filesystem::remove_all(dir.path);
    const auto after{
        store.update(dir.path.parent_path() / "vanishing_other.gh", "pub const y = 1;\n")};
    CHECK(UNWRAP(find(after, gone)).empty());
    CHECK_FALSE(lsp::has_field(store.workspace_symbols(""), "name", "vanishing"));
}

TEST_CASE("an unchanged import keeps its diagnostics across rebuilds and reflects its edits") {
    const tempdir dir{"parse_cache_root"};
    dir.write("dep.gh", R"(
        pub const S = struct {
            @cfg(ptr_bits == 7) { unused: NoSuchType }
            else                { pub n: i32 }
        };
        pub const bad: i32 = true;
    )");
    const auto dep{dir.path / "dep.gh"};
    const auto root{dir.path / "root.gh"};

    // Each edit to the root rebuilds while `dep.gh` stays the same parse
    lsp::document_store store{std::cerr};
    for (const auto n : {1, 2, 3}) {
        const auto touched{store.update(
            root, fmt::format(R"(import "dep.gh" as dep; pub const s = dep.S{{ .n = {} }};)", n))};
        CHECK(UNWRAP(find(touched, dep)).size() == 1);
        // The root's own code is fine, so only the import reports
        CHECK(UNWRAP(find(touched, root)).empty());
    }

    const auto fixed{
        store.update(dep, "pub const S = struct { pub n: i32 }; pub const bad: i32 = 1;")};
    CHECK(UNWRAP(find(fixed, dep)).empty());
    CHECK(UNWRAP(find(fixed, root)).empty());
}

TEST_CASE("A known root another root already analyzed keeps its tests' diagnostics") {
    const tempdir dir{"covered_root"};
    dir.write("dep.gh", R"(
        pub const used = fn(): i32 { return 1; };
        test "t" { const _x: i32 = true; }
    )");
    dir.write("root.gh", R"(
        import "dep.gh" as dep;
        pub const f = fn(): i32 { return dep.used(); };
    )");
    const auto dep{dir.path / "dep.gh"};
    const auto root{dir.path / "root.gh"};

    // `root.gh` comes first, so its analysis checks `dep.gh` and `dep.gh` isn't analyzed again
    lsp::document_store store{std::cerr};
    const auto          touched{store.seed_known_roots({root, dep})};
    CHECK(UNWRAP(find(touched, dep)).size() == 1);
    CHECK(UNWRAP(find(touched, root)).empty());
}

TEST_CASE("Known roots sharing a session don't get each other's declared types") {
    const tempdir dir{"shared_types"};
    dir.write("a.gh", R"(
        const Meta = struct { t: type };
        pub const m: Meta = .{ .t = i32 };
        pub const run = fn(): i32 {
            const local = fn(x: i32): i32 { return x; };
            return local(1);
        };
    )");
    dir.write("b.gh", R"(
        const W = struct { n: i32 };
        pub const f = fn(): i32 {
            let w: W = .{ .n = 1 };
            const local = fn(x: u8): u8 { return x; };
            return w.n + @as(i32, local(2));
        };
    )");
    const auto a{dir.path / "a.gh"};
    const auto b{dir.path / "b.gh"};

    lsp::document_store store{std::cerr};
    const auto          touched{store.seed_known_roots({a, b})};
    CHECK(UNWRAP(find(touched, a)).empty());
    CHECK(UNWRAP(find(touched, b)).empty());
}

TEST_CASE("Known roots analyzed together keep their errors apart") {
    const tempdir dir{"errors_apart"};
    dir.write("shared.gh", "pub const one = fn(): i32 { return 1; };\n");
    dir.write("a.gh", R"(
        import "shared.gh" as shared;
        pub const a: bool = shared.one();
    )");
    dir.write("b.gh", R"(
        import "shared.gh" as shared;
        pub const first: i32 = shared.one();
        pub const b: i32 = "text";
        test "t" { const _c: u8 = true; }
    )");
    dir.write("c.gh", "pub const fine = 1;\n");
    const auto a{dir.path / "a.gh"};
    const auto b{dir.path / "b.gh"};

    lsp::document_store store{std::cerr};
    const auto          touched{store.seed_known_roots({a, b, dir.path / "c.gh"})};
    CHECK(UNWRAP(find(touched, a)).size() == 1);
    CHECK(UNWRAP(find(touched, b)).size() == 2);
    CHECK(UNWRAP(find(touched, dir.path / "c.gh")).empty());
    CHECK(UNWRAP(find(touched, dir.path / "shared.gh")).empty());
}

TEST_CASE("Known roots analyzed together are programs of their own to the linker") {
    const tempdir dir{"own_programs"};
    // Each file is a whole program: its own `main`, exports and C declarations
    constexpr std::string_view PROGRAM{R"(
        extern const abs: extern fn(v: i32): i32;
        export("entry_point") const start = fn() callconv(.c): i32 {{ return {0}; }};
        pub export const shared = fn() callconv(.c): i32 {{ return {0}; }};
        const hidden = fn() callconv(.c): i32 {{ return {0}; }};
        @export(hidden, .{{ .name = "by_builtin" }});
        pub const main = fn(): i32 {{ return start() + shared(); }};
    )"};
    dir.write("a.gh", fmt::format(PROGRAM, 1));
    dir.write("b.gh", fmt::format(PROGRAM, 2));
    const auto a{dir.path / "a.gh"};
    const auto b{dir.path / "b.gh"};

    SECTION("apart, their names never meet") {
        lsp::document_store store{std::cerr};
        const auto          touched{store.seed_known_roots({a, b})};
        INFO(UNWRAP(find(touched, a)).dump());
        INFO(UNWRAP(find(touched, b)).dump());
        CHECK(UNWRAP(find(touched, a)).empty());
        CHECK(UNWRAP(find(touched, b)).empty());
    }

    SECTION("a file importing both is one program holding both") {
        dir.write("both.gh", R"(
            import "a.gh" as a;
            import "b.gh" as b;
            pub const sum = fn(): i32 { return a.shared() + b.shared(); };
        )");
        lsp::document_store store{std::cerr};
        const auto          touched{store.seed_known_roots({a, b, dir.path / "both.gh"})};
        const auto reported{UNWRAP(find(touched, a)).size() + UNWRAP(find(touched, b)).size()};
        CHECK(reported > 0);
    }
}

TEST_CASE("Known roots analyzed together don't get each other's impls") {
    const tempdir dir{"own_impls"};
    // Each gives `i32` a `doubled` through an interface of its own
    constexpr std::string_view PROGRAM{R"(
        const Doubles = interface {{ pub const doubled = fn(&self): i32; }};
        impl Doubles for i32 {{
            pub const doubled = fn(&self): i32 {{ return *self * {}; }};
        }}
        pub const run = fn(): i32 {{
            let n: i32 = 2;
            return n.doubled();
        }};
    )"};
    dir.write("a.gh", fmt::format(PROGRAM, 2));
    dir.write("b.gh", fmt::format(PROGRAM, 4));
    const auto a{dir.path / "a.gh"};
    const auto b{dir.path / "b.gh"};

    lsp::document_store store{std::cerr};
    const auto          touched{store.seed_known_roots({a, b})};
    INFO(UNWRAP(find(touched, a)).dump());
    INFO(UNWRAP(find(touched, b)).dump());
    CHECK(UNWRAP(find(touched, a)).empty());
    CHECK(UNWRAP(find(touched, b)).empty());
}

} // namespace ghoti::tests

namespace ghoti::tests {

TEST_CASE("a closed import edited on disk is read again, and an untouched one is not") {
    const tempdir dir{"disk_stamp_root"};
    dir.write("dep.gh", "pub const n: i32 = true;\n");
    const auto dep{dir.path / "dep.gh"};
    const auto root{dir.path / "root.gh"};

    lsp::document_store store{std::cerr};
    const auto          source{[](int n) {
        return fmt::format("import \"dep.gh\" as dep; pub const m = dep.n + {};\n", n);
    }};
    CHECK(UNWRAP(find(store.update(root, source(1)), dep)).size() == 1);
    CHECK(UNWRAP(find(store.update(root, source(2)), dep)).size() == 1);

    // Saved by another program, with a different size and write time
    dir.write("dep.gh", "pub const n: i32 = 1;\n");
    CHECK(UNWRAP(find(store.update(root, source(3)), dep)).empty());
}

} // namespace ghoti::tests
