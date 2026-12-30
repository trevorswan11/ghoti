#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <gsl/pointers>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "ast/expression.hh"
#include "ast/id.hh"
#include "helpers/analysis.hh"
#include "module/memory_loader.hh"
#include "module/module.hh"
#include "module/sema/index.hh"
#include "sema/declaration.hh"
#include "support/diagnostic.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

// Sema's run of `files` with the LSP index on
[[nodiscard]] auto indexed(mod::memory_loader& loader) -> stdx::box<helpers::analyzed_program> {
    auto run{helpers::analyze_files(loader, "main.gh", {.index = true})};
    REQUIRE(run->out->succeeded());
    return run;
}

// The `nth` name spelled `name` that the index found, in source order
[[nodiscard]] auto occurrence(const mod::module_t& m, std::string_view name, usize nth = 0)
    -> const sema::index::occurrence& {
    std::vector<gsl::not_null<const sema::index::occurrence*>> found;
    for (const auto& seen : m.index.occurrences()) {
        if (m.source_between(seen.span.start, seen.span.end) == name) { found.emplace_back(&seen); }
    }
    REQUIRE(nth < found.size());
    return *found[nth];
}

[[nodiscard]] auto identifier(const mod::module_t& m, std::string_view name, usize nth = 0)
    -> ast::node_id {
    return UNWRAP(occurrence(m, name, nth).node());
}

// Where the `nth` name spelled `name` is declared
[[nodiscard]] auto declared_at(const mod::module_t& m, std::string_view name, usize nth = 0)
    -> std::pair<gsl::not_null<const mod::module_t*>, source_location> {
    const auto symbol{UNWRAP(occurrence(m, name, nth).symbol)};
    return {symbol.owner, symbol.owner->ast.location_of(symbol.name)};
}

// The `nth` symbol named `name` that the module declares, in source order
[[nodiscard]] auto declared(const mod::module_t& m, std::string_view name, usize nth = 0)
    -> const sema::index::symbol& {
    std::vector<gsl::not_null<const sema::index::symbol*>> found;
    for (const auto& s : m.index.symbols().all()) {
        if (m.ast.get_as<ast::identifier_expr>(s.name).name == name) { found.emplace_back(&s); }
    }
    REQUIRE(nth < found.size());
    return *found[nth];
}

[[nodiscard]] auto path_of(const mod::module_t& m, std::string_view name, usize nth = 0)
    -> std::string {
    return m.index.symbols().path_of(m, declared(m, name, nth));
}

// The type of the `nth` node of one kind, in the order the parser made them.
// A call or an index starts at its bracket, so its text doesn't pick it out
template <typename Node>
[[nodiscard]] auto typed_nth(const mod::module_t& m, usize nth) -> std::string {
    for (const auto id : m.ast.nodes_of<Node>()) {
        if (nth-- != 0) { continue; }
        const auto type{m.get_sema_type_opt(id)};
        return type ? type->to_string() : std::string{"<none>"};
    }
    return "<missing>";
}

[[nodiscard]] auto type_name(const mod::module_t& m, ast::node_id id) -> std::string {
    const auto type{m.get_sema_type_opt(id)};
    return type ? type->to_string() : std::string{"<none>"};
}

} // namespace

TEST_CASE("The LSP index types declared names and their uses") {
    mod::memory_loader loader;
    loader.add("main.gh", R"(
        let mut small: i8 = 1;
        let mut wide: i64 = 2;
        const twice = fn(w: i32): i32 { return w * 2; };
        pub const main = fn(): i32 {
            let sum = small + wide;
            return twice(@intCast(i32, sum));
        };
    )");
    const auto  run{indexed(loader)};
    const auto& m{*run->modules->find_file_module("main.gh")};
    CHECK(type_name(m, identifier(m, "sum")) == "i64");
    CHECK(type_name(m, identifier(m, "sum", 1)) == "i64");
    CHECK(type_name(m, identifier(m, "w")) == "i32");
    CHECK(type_name(m, identifier(m, "w", 1)) == "i32");
    CHECK(type_name(m, identifier(m, "small", 1)) == "i8");
}

TEST_CASE("The LSP index resolves fields and module members to their declarations") {
    mod::memory_loader loader;
    loader.add("main.gh", R"(
        import "lib.gh" as lib;
        const P = struct { x: i32, y: i32 };
        pub const main = fn(): i32 {
            let p: P = .{ .x = 1, .y = 2 };
            return p.y + lib.get();
        };
    )");
    loader.add("lib.gh", "pub const get = fn(): i32 { return 3; };");
    const auto  run{indexed(loader)};
    const auto& m{*run->modules->find_file_module("main.gh")};
    const auto& lib{*run->modules->find_file_module("lib.gh")};

    // `p.y` is defined at the field `y`, on the line that declares `P`
    const auto declared{identifier(m, "y")};
    const auto field{declared_at(m, "y", 1)};
    CHECK(field.first == &m);
    CHECK(field.second == m.ast.location_of(declared));
    CHECK(field.second.line == m.ast.location_of(identifier(m, "P")).line);
    CHECK(type_name(m, identifier(m, "y", 1)) == "i32");
    CHECK(type_name(m, declared) == "i32");

    CHECK(declared_at(m, "get").first == &lib);
    const auto declaration{sema::declaration_at(m, identifier(m, "get"))};
    REQUIRE(declaration);
    CHECK(&*declaration->owner == &lib);
}

TEST_CASE("A member an impl's instances resolve to different types is per instance") {
    const auto kind{GENERATE(std::string_view{""}, std::string_view{"async "})};
    CAPTURE(kind);
    mod::memory_loader loader;
    loader.add("main.gh",
               fmt::format(R"(
        const Source = interface {{ pub const read = {0}fn(&self): i64; }};
        const A = struct {{ pub const get = fn(&self): i32 {{ return 1; }}; }};
        const B = struct {{ pub const get = fn(&self): i64 {{ return 2; }}; }};
        const Wrap = fn(comptime T: type): type {{ return struct {{ inner: T }}; }};
        impl(T: type) Source for Wrap(T) {{
            pub const read = {0}fn(&self): i64 {{ return self.inner.get(); }};
        }}
        pub const main = fn(): i32 {{
            const a: Wrap(A) = .{{ .inner = .{{}} }};
            const b: Wrap(B) = .{{ .inner = .{{}} }};
            _ = a.read();
            _ = b.read();
            return 0;
        }};
    )",
                           kind));
    const auto  run{indexed(loader)};
    const auto& m{*run->modules->find_file_module("main.gh")};

    // `get` in `read` is `A.get` in one instance and `B.get` in the other
    CHECK(m.index.per_instance(identifier(m, "get", 2).get_index()));
}

TEST_CASE("A field default from another module is indexed in the module that declares it") {
    std::string root{"import \"dep.gh\" as dep;\n"};
    for (usize i{0}; i < 64; ++i) { root += fmt::format("const pad_{0} = {0} + {0};\n", i); }
    root += "pub const f = fn(): i32 { const o: dep.Outer = .{}; return o.inner.n; };\n";

    mod::memory_loader loader;
    loader.add("main.gh", root);
    loader.add("dep.gh", R"(
        pub const Inner = struct { pub n: i32, pub const empty: Inner = .{ .n = 0 }; };
        pub const Outer = struct { pub inner: Inner = .empty };
    )");
    const auto  run{indexed(loader)};
    const auto& dep{*run->modules->find_file_module("dep.gh")};

    // The default's `.empty` names the declaration `empty`, in the module that writes it
    const auto definition{declared_at(dep, "empty", 1)};
    CHECK(definition.first == &dep);
    CHECK(definition.second == dep.ast.location_of(identifier(dep, "empty")));
}

TEST_CASE("A symbol goes by the names of the declarations that hold it") {
    mod::memory_loader loader;
    loader.add("main.gh", R"(
        const Shape = interface { pub const area = fn(&self): i32; };
        const Box = struct {
            w: i32,
            pub const scaled = fn(&self, by: i32): i32 {
                let w = self.w * by;
                return w;
            };
        };
        impl Shape for Box { pub const area = fn(&self): i32 { return self.w; }; }
        const Color = enum { red, green };
        pub const main = fn(): i32 {
            let b = Box{ .w = 2 };
            let c: Color = .green;
            for (0..2) |i| { _ = i; }
            return b.scaled(3) + b.area() + (if (c == .green) 1 else 0);
        };
    )");
    const auto  run{indexed(loader)};
    const auto& m{*run->modules->find_file_module("main.gh")};
    CHECK(path_of(m, "Box") == "Box");
    CHECK(path_of(m, "w") == "Box.w");
    CHECK(path_of(m, "scaled") == "Box.scaled");
    CHECK(path_of(m, "by") == "Box.scaled.by");
    CHECK(path_of(m, "w", 1) == "Box.scaled.w");
    CHECK(path_of(m, "i") == "main.i");
    CHECK(path_of(m, "green") == "Color.green");
    CHECK(path_of(m, "area") == "Shape.area");
    CHECK(path_of(m, "area", 1) == "area");

    using enum sema::index::symbol_kind;
    CHECK(declared(m, "Box").kind == CONSTANT);
    CHECK(declared(m, "w").kind == FIELD);
    CHECK(declared(m, "by").kind == PARAMETER);
    CHECK(declared(m, "w", 1).kind == VARIABLE);
    CHECK(declared(m, "green").kind == VARIANT);
    CHECK(declared(m, "i").kind == BINDING);
    CHECK(declared(m, "area").kind == INTERFACE_MEMBER);
    CHECK(declared(m, "self", 1).kind == PARAMETER);

    // An impl's member is told from another impl's by the block that holds it
    CHECK(declared(m, "area").key != declared(m, "area", 1).key);

    // The local `w` is another symbol than the field it's computed from
    const auto symbol_of{[&](std::string_view name, usize nth) {
        const auto found{UNWRAP(occurrence(m, name, nth).symbol)};
        return m.index.symbols().path_of(m, UNWRAP(m.index.symbols().find(found.name)));
    }};
    CHECK(symbol_of("w", 1) == "Box.scaled.w");
    CHECK(symbol_of("w", 2) == "Box.w");
    CHECK(symbol_of("w", 3) == "Box.scaled.w");
}

TEST_CASE("A symbol table says what a position is written in and what a declaration holds") {
    mod::memory_loader loader;
    loader.add("main.gh", R"(
        const Box = struct {
            w: i32,
            pub const scaled = fn(&self, by: i32): i32 {
                let grown = self.w * by;
                return grown;
            };
        };
        pub const main = fn(): i32 { return 0; };
    )");
    const auto  run{indexed(loader)};
    const auto& m{*run->modules->find_file_module("main.gh")};
    const auto& table{m.index.symbols()};
    const auto  name_of{[&](const sema::index::symbol& s) {
        return m.ast.get_as<ast::identifier_expr>(s.name).name;
    }};

    // The use of `grown` is written in the local's own function, past the local itself
    const auto use{m.ast.location_of(identifier(m, "grown", 1))};
    CHECK(name_of(UNWRAP(table.enclosing(use))) == "scaled");
    CHECK(name_of(UNWRAP(table.enclosing(m.ast.location_of(identifier(m, "w"))))) == "Box");
    CHECK_FALSE(table.enclosing({0, 0}));

    std::vector<std::string_view> held;
    for (const auto child : table.children(declared(m, "Box"))) {
        held.emplace_back(name_of(*child));
    }
    CHECK(held == std::vector<std::string_view>{"w", "scaled"});
    CHECK(name_of(UNWRAP(table.container(declared(m, "by")))) == "scaled");
    CHECK_FALSE(table.container(declared(m, "Box")));
}

TEST_CASE("A symbol table says which names a position can use") {
    mod::memory_loader loader;
    loader.add("main.gh", R"(
        const limit = 10;
        const Box = struct { w: i32 };
        pub const main = fn(count: i32): i32 {
            let total = count;
            if (total > 1) {
                let inner = total;
                _ = inner;
            }
            for (0..2) |step| { _ = step; }
            let sum = total + limit;
            return sum;
        };
        const after = 1;
    )");
    const auto  run{indexed(loader)};
    const auto& m{*run->modules->find_file_module("main.gh")};
    const auto& table{m.index.symbols()};
    const auto  visible_at{[&](source_location at) {
        std::vector<std::string_view> names;
        for (const auto s : table.visible_at(m, at)) {
            names.emplace_back(m.ast.get_as<ast::identifier_expr>(s->name).name);
        }
        return names;
    }};

    // Inside the `if`: its local, then the function's, then the module's in any order
    const auto inner{visible_at(m.ast.location_of(identifier(m, "inner", 1)))};
    CHECK(inner.front() == "inner");
    CHECK(std::ranges::contains(inner, "total"));
    CHECK(std::ranges::contains(inner, "count"));
    CHECK(std::ranges::contains(inner, "limit"));
    CHECK(std::ranges::contains(inner, "after"));
    CHECK_FALSE(std::ranges::contains(inner, "step"));
    CHECK_FALSE(std::ranges::contains(inner, "w"));

    // At the `return`: neither block's names, and the function's locals latest first
    const auto last{visible_at(m.ast.location_of(identifier(m, "sum", 1)))};
    CHECK_FALSE(std::ranges::contains(last, "inner"));
    CHECK_FALSE(std::ranges::contains(last, "step"));
    REQUIRE(last.size() > 2);
    CHECK(last[0] == "sum");
    CHECK(last[1] == "total");

    // A local isn't in scope in its own initializer
    const auto initializing{visible_at(m.ast.location_of(identifier(m, "limit", 1)))};
    CHECK_FALSE(std::ranges::contains(initializing, "sum"));
    CHECK(std::ranges::contains(initializing, "total"));
}

TEST_CASE("A symbol keeps its key when an edit only moves its declaration") {
    const std::string_view body{R"(
        const Box = struct {
            w: i32,
            pub const get = fn(&self): i32 { let twice = self.w * 2; return twice; };
        };
    )"};
    const auto             keys_of{[&](const std::string& text) {
        mod::memory_loader loader;
        loader.add("main.gh", text);
        const auto  run{indexed(loader)};
        const auto& m{*run->modules->find_file_module("main.gh")};
        return std::array{declared(m, "Box").key,
                          declared(m, "w").key,
                          declared(m, "get").key,
                          declared(m, "twice").key};
    }};
    const auto             before{keys_of(std::string{body})};
    const auto moved{keys_of(fmt::format("const first = 1;\n\n{}\nconst last = 2;\n", body))};
    CHECK(before == moved);
    CHECK(before[0] != before[1]);
}

TEST_CASE("The LSP index types expressions that aren't names") {
    mod::memory_loader loader;
    loader.add("main.gh", R"(
        const Box = struct {
            w: i32,
            pub const doubled = fn(&self): i64 { return self.w * 2; };
        };
        const pick = fn(values: []u8, at: usize): u8 { return values[at]; };
        pub const main = fn(): i32 {
            let b = Box{ .w = 2 };
            let wide = b.doubled() + 1;
            let small = pick("abc", 1uz);
            let chosen = if (wide > 3) b.w else 0;
            _ = small;
            return chosen;
        };
    )");
    const auto  run{indexed(loader)};
    const auto& m{*run->modules->find_file_module("main.gh")};

    // `b.doubled()`, then `pick("abc", 1uz)`
    CHECK(typed_nth<ast::call_expr>(m, 0) == "i64");
    CHECK(typed_nth<ast::call_expr>(m, 1) == "u8");
    // `self.w * 2` is an `i32` its `return` widens, then `b.doubled() + 1` and `wide > 3`
    CHECK(typed_nth<ast::binary_expr>(m, 0) == "i32");
    CHECK(typed_nth<ast::binary_expr>(m, 1) == "i64");
    CHECK(typed_nth<ast::binary_expr>(m, 2) == "bool");
    CHECK(typed_nth<ast::index_expr>(m, 0) == "u8");
    CHECK(typed_nth<ast::if_expr>(m, 0) == "i32");
    CHECK(typed_nth<ast::initializer_expr>(m, 0) == "struct");
}

TEST_CASE("The LSP index sends a method called on an `@field` to the method") {
    mod::memory_loader loader;
    loader.add("main.gh", R"(
        const Count = struct { n: i32, const next = fn(&self): i32 { return self.n + 1; }; };
        const Pair = struct { a: Count, b: Count };
        const total = fn(p: &Pair): i32 {
            let mut sum: i32 = 0;
            unroll for (@typeInfo(Pair).struct.fields) |field| {
                sum += @field(p, field.name).next();
            }
            return sum;
        };
        pub const main = fn(): i32 {
            let p: Pair = .{ .a = .{ .n = 1 }, .b = .{ .n = 2 } };
            return total(&p);
        };
    )");
    const auto  run{indexed(loader)};
    const auto& m{*run->modules->find_file_module("main.gh")};
    CHECK(declared_at(m, "next", 1).second == m.ast.location_of(identifier(m, "next")));
}

TEST_CASE("The LSP index finds a name written as a type") {
    mod::memory_loader loader;
    loader.add("main.gh", R"(
        const Box = struct { w: i32 };
        const widen = fn(b: Box): Box { return b; };
        pub const main = fn(): i32 { return widen(.{ .w = 1 }).w; };
    )");
    const auto  run{indexed(loader)};
    const auto& m{*run->modules->find_file_module("main.gh")};
    const auto  declared{m.ast.location_of(identifier(m, "Box"))};
    CHECK(declared_at(m, "Box", 1).second == declared);
    CHECK(declared_at(m, "Box", 2).second == declared);
}

TEST_CASE("The LSP index leaves a blanket impl's methods until something calls them") {
    // `twice` makes a type that meets the impl again, which `Pair` refuses past a few of them
    mod::memory_loader loader;
    loader.add("main.gh", R"(
        const Pair = fn(comptime T: type): type {
            if (@sizeOf(T) > 32) { @compileError("made for a pair of a pair of a pair"); }
            return struct {
                a: T,
                b: T,
                pub const of = fn(value: T): @This() { return .{ .a = value, .b = value }; };
            };
        };
        const Twice = interface { const twice = fn(&self): Pair(@This()); };
        impl(T: type) Twice for T where T: builtin.Copy {
            pub const twice = fn(&self): Pair(T) { return Pair(T).of(*self); };
        }
        pub const main = fn(): i32 {
            let x: i32 = 1;
            return x.twice().b;
        };
    )");
    const auto run{indexed(loader)};
    CHECK(run->out->succeeded());
}

TEST_CASE("The LSP index sends a method several impls give to the one a call picks (#1707)") {
    mod::memory_loader loader;
    loader.add("main.gh", R"(
        const From = fn(comptime S: type): type {
            return interface { pub const make = fn(value: S): @This(); };
        };
        const A = struct { v: i32 };
        const B = struct { v: i32 };
        const T = struct { v: i32 };
        impl From(A) for T { pub const make = fn(a: A): T { return .{ .v = a.v }; }; }
        impl From(B) for T { pub const make = fn(b: B): T { return .{ .v = b.v }; }; }
        pub const main = fn(): i32 {
            let t: T = .make(A{ .v = 1 });
            return T.make(B{ .v = 1 }).v + t.v;
        };
    )");
    const auto  run{indexed(loader)};
    const auto& m{*run->modules->find_file_module("main.gh")};
    // The interface's own comes first, then the two impls', then the calls
    CHECK(declared_at(m, "make", 3).second == m.ast.location_of(identifier(m, "make", 1)));
    CHECK(declared_at(m, "make", 4).second == m.ast.location_of(identifier(m, "make", 2)));
}

} // namespace ghoti::tests
