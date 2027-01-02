#include <filesystem>
#include <initializer_list>
#include <iterator>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "gir/dumper.hh"
#include "helpers/analysis.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

using file = std::pair<std::string, std::string>;

// Whether a program of in-memory files builds, the first being the root
[[nodiscard]] auto built_files(std::initializer_list<file> files) -> helpers::build_check {
    mod::memory_loader loader;
    for (const auto& [path, text] : files) { loader.add(path, text); }
    return helpers::check_program(loader, files.begin()->first);
}

// The raw GIR of a program of in-memory files
[[nodiscard]] auto files_gir(std::initializer_list<file> files) -> std::string {
    mod::memory_loader loader;
    for (const auto& [path, text] : files) { loader.add(path, text); }
    const auto  run{helpers::analyze_files(loader, files.begin()->first)};
    const auto& out{*run->out};
    REQUIRE(out.succeeded());
    std::ostringstream text;
    gir::dumper{text}.dump(*out.gir);
    return text.str();
}

} // namespace

TEST_CASE("An import's declarations are reached through its module") {
    const auto outcome{built_files({
        {"main.gh", R"(
            import "lib.gh" as lib;
            pub const main = fn(): i32 {
                lib.counter += 1;
                return lib.twice(lib.K) + lib.Point{ .x = 2 }.get() + lib.counter;
            };
        )"},
        {"lib.gh", R"(
            pub const K: i32 = 3;
            pub let mut counter: i32 = 0;
            pub const twice = fn(x: i32): i32 { return x * 2; };
            pub const Point = struct { pub x: i32, pub const get = fn(self): i32 { return self.x; }; };
        )"},
    })};
    CHECK(outcome.built);
}

TEST_CASE("A module is no value, and an import in a body takes no `pub`") {
    const auto codes_of{[](std::string_view body) {
        mod::memory_loader loader;
        loader.add("main.gh",
                   fmt::format(R"(
            import "lib.gh" as lib;
            import "other.gh" as other;
            const chosen = fn(): bool {{ return true; }};
            pub const main = fn(): void {{ {} }};
        )",
                               body));
        loader.add("lib.gh", "pub const K: i32 = 3;");
        loader.add("other.gh", "pub const K: i32 = 4;");

        std::vector<sema::error> codes;
        for (const auto& found : helpers::diagnostics_of(loader, "main.gh", {}, {}).errors) {
            codes.emplace_back(found.get_error());
        }
        return codes;
    }};
    using enum sema::error;
    CHECK(codes_of("const named = lib; let again = named; _ = again.K;").empty());
    CHECK(codes_of("const known = if (@sizeOf(u8) == 1) lib else other; _ = known.K;").empty());
    CHECK(codes_of("_ = lib == other;") == std::vector{OPERATOR_TYPE_MISMATCH});
    CHECK(codes_of("let x: void = lib; _ = x;") == std::vector{TYPE_MISMATCH});
    CHECK(codes_of("return lib;") == std::vector{RETURN_TYPE_MISMATCH});
    CHECK(codes_of("let x = if (chosen()) lib else other; _ = x;") == std::vector{TYPE_MISMATCH});
    CHECK(codes_of("_ = @TypeOf(lib);") == std::vector{TYPE_MISMATCH});
    CHECK(codes_of("lib;") == std::vector{UNUSED_RESULT});
    CHECK(codes_of("pub import \"lib.gh\" as inner; _ = inner.K;") ==
          std::vector{ILLEGAL_LOCAL_DECL_MODIFIER});
}

TEST_CASE("An import in a body or among a type's members reaches the same module") {
    const auto outcome{built_files({
        {"main.gh", R"(
            import "lib.gh" as lib;
            const Held = struct {
                pub a: i32,
                import "lib.gh" as held;
                pub const go = fn(&self): i32 { return self.a + held.K; };
            };
            const local = fn(comptime T: type, x: T): T {
                import "lib.gh" as inner;
                let point: inner.Point = lib.Point{ .x = 1 };
                inner.counter += point.x;
                return x;
            };
            pub const main = fn(): i32 {
                let held: Held = .{ .a = local(i32, 1) };
                let n = blk: { import "lib.gh" as inner; break :blk inner.K; };
                return held.go() + n + lib.counter;
            };
        )"},
        {"lib.gh", R"(
            pub const K: i32 = 3;
            pub let mut counter: i32 = 0;
            pub const Point = struct { pub x: i32 };
        )"},
    })};
    CHECK(outcome.built);
}

TEST_CASE("A name declared with storage in two scopes is qualified by each") {
    const std::initializer_list<file> files{
        {"main.gh", R"(
            import "lib.gh" as lib;
            const helper = fn(x: i32): i32 { return x + 1; };
            const K: i32 = 4;
            const T = i32;
            pub const main = fn(): i32 { return helper(K) + lib.helper(lib.K); };
        )"},
        {"lib.gh", R"(
            pub const helper = fn(x: i32): i32 { return x * 2; };
            pub const K: i32 = 5;
            pub const T = u8;
        )"},
    };
    const auto outcome{built_files(files)};
    CHECK(outcome.built);

    // Two scopes, two qualified symbols each, while the type aliases claim none
    const auto       gir{files_gir(files)};
    const std::regex helper{R"(fn m\d+\.helper\()"};
    const std::regex constant{R"(const m\d+\.K: i32)"};
    const auto       count{[&](const std::regex& re) {
        return std::distance(std::sregex_iterator{gir.begin(), gir.end(), re}, {});
    }};
    CHECK(count(helper) == 2);
    CHECK(count(constant) == 2);
    CHECK(gir.contains("fn main()"));
}

TEST_CASE("Same-named generics of two modules number their instances apart") {
    const std::initializer_list<file> files{
        {"main.gh", R"(
            import "lib.gh" as lib;
            const id = fn(x: auto): auto { return x; };
            pub const main = fn(): i32 { return id(1i32) + lib.id(2i32); };
        )"},
        {"lib.gh", "pub const id = fn(x: auto): auto { return x + 1; };"},
    };
    const auto outcome{built_files(files)};
    CHECK(outcome.built);
    const auto gir{files_gir(files)};
    CHECK(gir.contains("fn id__i32("));
    CHECK(gir.contains("fn id_v2__i32("));
}

TEST_CASE("Each impl's inherited default methods are qualified by the impl") {
    const auto outcome{built_files({
        {"main.gh", R"(
            import "a.gh" as a;
            import "b.gh" as b;
            pub const main = fn(): i32 {
                let x = a.A{ .v = 1 };
                return x.add_three();
            };
        )"},
        {"iface.gh", R"(
            pub const Base = interface {
                pub const base = fn(&self): i32;
                pub const add_three = fn(&self): i32 { return self.base() + 3; };
            };
        )"},
        {"a.gh", R"(
            import "iface.gh" as iface;
            pub const A = struct { pub v: i32 };
            impl iface.Base for A { pub const base = fn(&self): i32 { return self.v; }; }
        )"},
        {"b.gh", R"(
            import "iface.gh" as iface;
            pub const B = struct { pub v: i32 };
            impl iface.Base for B { pub const base = fn(&self): i32 { return self.v * 2; }; }
        )"},
    })};
    CHECK(outcome.built);
}

TEST_CASE("A private declaration of another module is reported where it is used") {
    mod::memory_loader loader;
    loader.add("main.gh", R"(
        import "lib.gh" as lib;
        pub const main = fn(): i32 { return lib.hidden; };
    )");
    loader.add("lib.gh", "const hidden: i32 = 1;");
    const auto run{helpers::analyze_files(loader, "main.gh")};
    REQUIRE(run->out->diagnostics.size() == 1);
    for (const auto& d : run->out->diagnostics) {
        CHECK(d.get_error() == sema::error::ILLEGAL_PRIVATE_ACCESS);
    }
}

} // namespace ghoti::tests
