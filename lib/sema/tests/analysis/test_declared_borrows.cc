#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/analysis.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"
#include "sema/warnings.hh"

namespace ghoti::tests {

namespace {

using sema::error;

[[nodiscard]] auto analyzed(std::string_view source) -> helpers::program_diagnostics {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, std::string{source});
    return helpers::diagnostics_of(
        loader, helpers::TEST_FILENAME, {.regions_policy = sema::warning_level::WARN}, {});
}

[[nodiscard]] auto warned(std::string_view source) -> std::vector<error> {
    const auto found{analyzed(source)};
    helpers::check_errors<sema::diagnostic>(found.errors);
    std::vector<error> codes;
    for (const auto& warning : found.warnings) { codes.emplace_back(warning.get_error()); }
    return codes;
}

// A list that owns its items, one that borrows them, and what makes the first
constexpr std::string_view LIST{R"(
pub const List = struct {
    items: []'self mut u8,

    pub const all = fn(&self): []u8 { return self.items; };
    pub const take = fn(self): []mut u8 {
        let items = self.items;
        builtin.mem_forget(move self);
        return items;
    };
    pub const cut = fn(&mut self): void { self.items = self.items[1..]; };
};
impl builtin.Drop for List { pub const drop = fn(&mut self): void { _ = self; }; }
const made = fn(items: []mut u8): List { return .{ .items = items }; };
const text = fn(s: []u8): void { _ = s; };
)"};

[[nodiscard]] auto with_list(std::string_view source) -> std::vector<error> {
    return warned(std::string{LIST} + std::string{source});
}

} // namespace

TEST_CASE("A field that borrows and names no region warns, and either fix settles it") {
    const auto [plain,
                plain_declared,
                plain_owned]{GENERATE(table<std::string_view, std::string_view, std::string_view>({
        {"pub const S = struct { p: &i32 }; pub let s: S = undefined;",
         "pub const S = struct<'r> { p: &'r i32 }; pub let s: S = undefined;",
         "pub const S = struct { p: &'self i32 }; pub let s: S = undefined;"},
        {"pub const S = struct { p: []mut u8 }; pub let s: S = undefined;",
         "pub const S = struct<'r> { p: []'r mut u8 }; pub let s: S = undefined;",
         "pub const S = struct { p: []'self mut u8 }; pub let s: S = undefined;"},
        {"pub const S = struct<'a> { p: []'a u8, q: &mut i32 }; pub let s: S = undefined;",
         "pub const S = struct<'a> { p: []'a u8, q: &'a mut i32 }; pub let s: S = undefined;",
         "pub const S = struct<'a> { p: []'a u8, q: &'self mut i32 }; pub let s: S = undefined;"},
        {"pub const S = union(enum) { p: &i32, q: i32 }; pub let s: S = undefined;",
         "pub const S = union<'r>(enum) { p: &'r i32, q: i32 }; pub let s: S = undefined;",
         "pub const S = union(enum) { p: &'self i32, q: i32 }; pub let s: S = undefined;"},
        {"pub const S = struct { p: struct { []u8, i32 } }; pub let s: S = undefined;",
         "pub const S = struct<'r> { p: struct { []'r u8, i32 } }; pub let s: S = undefined;",
         "pub const S = struct { p: struct { []'self u8, i32 } }; pub let s: S = undefined;"},
        {"const W = struct<'a> { p: []'a u8 }; pub const S = struct { w: W }; pub let s: S = "
         "undefined;",
         "const W = struct<'a> { p: []'a u8 }; pub const S = struct<'r> { w: W<'r> }; pub let s: S "
         "= undefined;",
         "const W = struct<'a> { p: []'a u8 }; pub const S = struct { w: W<'self> }; pub let s: S "
         "= undefined;"},
        {"pub const L = fn(comptime T: type): type { return struct { p: []T }; }; pub let s: L(u8) "
         "= undefined;",
         "pub const L = fn<'r>(comptime T: type): type { return struct { p: []'r T }; }; pub let "
         "s: L(u8) = undefined;",
         "pub const L = fn(comptime T: type): type { return struct { p: []'self T }; }; pub let s: "
         "L(u8) = undefined;"},
    }))};
    CAPTURE(plain);
    // Only a type with a `drop` can own memory, so only one is offered `'self`
    const auto unowned{analyzed(plain)};
    helpers::check_errors<sema::diagnostic>(unowned.errors);
    REQUIRE(unowned.warnings.size() == 1);
    CHECK(unowned.warnings.begin()->get_error() == error::MISSING_REGION);
    REQUIRE(unowned.warnings.begin()->get_fixes().size() == 1);
    CHECK(helpers::edited(plain, unowned.warnings.begin()->get_fixes()[0].edits) == plain_declared);
    CHECK(warned(plain_declared).empty());

    const auto dropped{[&](std::string_view program) {
        const bool generic{plain.contains("L(u8)")};
        return fmt::format("{} impl{} builtin.Drop for {} {{ pub const drop = fn(&mut self): void "
                           "{{ _ = self; }}; }}",
                           program,
                           generic ? "(T: type)" : "",
                           generic ? "L(T)" : "S");
    }};
    const auto source{dropped(plain)};
    const auto found{analyzed(source)};
    helpers::check_errors<sema::diagnostic>(found.errors);
    REQUIRE(found.warnings.size() == 1);
    const auto& fixes{found.warnings.begin()->get_fixes()};
    REQUIRE(fixes.size() == 2);
    CHECK(helpers::edited(source, fixes[0].edits) == dropped(plain_declared));
    CHECK(helpers::edited(source, fixes[1].edits) == dropped(plain_owned));
    CHECK(warned(dropped(plain_declared)).empty());
    CHECK(warned(dropped(plain_owned)).empty());
}

TEST_CASE("A field of a type parameter, a raw pointer or a value needs no region") {
    CHECK(warned("pub const L = fn(comptime T: type): type { return struct { a: T, b: ^T, c: [2]T, "
                 "d: fn(x: &T): &T }; }; pub let s: L([]u8) = undefined;")
              .empty());
}

TEST_CASE("A field whose type declares several regions warns once, and an opaque type never does") {
    const auto found{analyzed("const P = struct<'x, 'y> { l: []'x u8, r: []'y u8 };\n"
                              "pub const S = struct { p: P }; pub let s: S = undefined;")};
    REQUIRE(found.warnings.size() == 1);
    CHECK(found.warnings.begin()->get_error() == error::MISSING_REGION);
    CHECK(found.warnings.begin()->get_fixes().empty());
    CHECK(warned("const P = struct<'x, 'y> { l: []'x u8, r: []'y u8 };\n"
                 "pub const S = struct<'r> { p: P<'r, 'r> }; pub let s: S = undefined;")
              .empty());
    CHECK(warned("pub const O = opaque { pub const f = fn(x: &i32): i32 { return *x; }; };\n"
                 "pub const g = fn(o: ^O): i32 { _ = o; return O.f(&1); };")
              .empty());
}

TEST_CASE("Reading memory a value owns borrows the value") {
    const auto [source, expected]{GENERATE(table<std::string_view, std::vector<error>>({
        {"pub const f = fn(b: []mut u8): []u8 { let l = made(b); return l.items; };",
         {error::BORROW_OUTLIVED}},
        {"pub const f = fn(b: []mut u8): []u8 { let l = made(b); return l.items[1..]; };",
         {error::BORROW_OUTLIVED}},
        {"pub const f = fn(b: []mut u8): []u8 { let l = made(b); return l.all(); };",
         {error::BORROW_OUTLIVED}},
        {"pub const f = fn(b: []mut u8): void { let l = made(b); let s = l.items; let m = move l; "
         "_ = m; text(s); };",
         {error::BORROW_OUTLIVED}},
        {"pub const f = fn(l: &List): []u8 { return l.items[1..]; };", {}},
        {"pub const f = fn(l: &mut List): void { l.cut(); l.items = l.items[1..]; };", {}},
        // Taken out of a by-value `self`, it borrows nothing
        {"pub const f = fn(b: []mut u8): []mut u8 { let l = made(b); return l.take(); };", {}},
        {"pub const f = fn(b: []mut u8): usize { let l = made(b); let s = l.items; text(s); return "
         "s.len; };",
         {}},
    }))};
    CAPTURE(source);
    CHECK(with_list(source) == expected);
}

TEST_CASE("A `'static` field takes only what lives as long as the program") {
    constexpr std::string_view held{"const Name = struct { text: []'static u8 };\n"};
    const auto                 with{
        [&](std::string_view source) { return warned(std::string{held} + std::string{source}); }};
    CHECK(with("pub const f = fn(): []u8 { let b: [2]u8 = .{ 1, 2 }; "
               "let n: Name = .{ .text = b[..] }; return n.text; };") ==
          std::vector{error::UNDECLARED_OUTLIVES});
    CHECK(with("pub const f = fn(n: &mut Name): void { let b: [2]u8 = .{ 1, 2 }; "
               "n.text = b[..]; };") == std::vector{error::UNDECLARED_OUTLIVES});
    CHECK(with("pub const f = fn(s: []u8): Name { return .{ .text = s }; };") ==
          std::vector{error::UNDECLARED_OUTLIVES});
    CHECK(with("pub const f = fn(s: []'static u8): Name { return .{ .text = s }; };").empty());
    CHECK(with("pub const f = fn(): Name { return .{ .text = \"ab\" }; };").empty());
    CHECK(with("pub const f = fn(n: Name): []'static u8 { return n.text; };").empty());
}

TEST_CASE("A field whose type is an alias warns, with no fix that would change the alias") {
    const std::string_view source{
        GENERATE("const T = []u8; pub const S = struct { p: T }; pub let s: S = undefined;",
                 "const T = &i32; pub const S = struct { p: T }; pub let s: S = undefined;",
                 "const L = fn<'a>(comptime T: type): type { return struct { t: []'a T }; };\n"
                 "const B = L(u8); pub const S = struct { p: B }; pub let s: S = undefined;")};
    CAPTURE(source);
    const auto found{analyzed(source)};
    helpers::check_errors<sema::diagnostic>(found.errors);
    REQUIRE(found.warnings.size() == 1);
    CHECK(found.warnings.begin()->get_error() == error::MISSING_REGION);
    CHECK(found.warnings.begin()->get_fixes().empty());
}

TEST_CASE("A field whose type a condition picks takes its region from the arms") {
    constexpr std::string_view text{
        "const Text = fn<'r>(comptime Z: bool): type { return struct { t: if (Z) [:0]'r u8 else "
        "[]'r u8 }; };\n"};
    const auto of{[&](std::string_view function) {
        return warned(fmt::format("{}pub const f = {};\n", text, function));
    }};
    CHECK(of("fn<'a>(t: Text<'a>(false)): []'a u8 { return t.t; }").empty());
    CHECK(of("fn<'a>(t: Text<'a>(true)): [:0]'a u8 { return t.t; }").empty());
    CHECK(of("fn<'a, 'b>(t: Text<'a>(false), u: []'b u8): []'b u8 { _ = u; return t.t; }") ==
          std::vector{error::UNDECLARED_OUTLIVES});

    // Arms that name different regions, or none, are told apart by the one the instance took
    const std::string_view other{GENERATE("[]'static u8", "[]u8")};
    CHECK(warned(fmt::format("const T = fn<'r>(comptime Z: bool): type {{ return struct {{ t: if "
                             "(Z) {} else []'r u8 }}; }};\npub const f = fn<'a, 'b>(t: "
                             "T<'a>(false), u: []'b u8): []'b u8 {{ _ = u; return t.t; }};\n",
                             other)) == std::vector{error::UNDECLARED_OUTLIVES});

    // Either arm gives its own region, and one that names none is reported where it's written
    const auto taken{[&](std::string_view first, std::string_view function) {
        return warned(fmt::format("const T = fn<'r, 's>(comptime Z: bool): type {{ return struct "
                                  "{{ t: if (Z) {} else []'s u8 }}; }};\npub const f = {};\n",
                                  first,
                                  function));
    }};
    CHECK(taken("[]'r u8", "fn<'a, 'b>(t: T<'a, 'b>(true)): []'a u8 { return t.t; }").empty());
    CHECK(taken("[]'r u8", "fn<'a, 'b>(t: T<'a, 'b>(false)): []'b u8 { return t.t; }").empty());
    CHECK(taken("[]'r u8", "fn<'a, 'b>(t: T<'a, 'b>(true)): []'b u8 { return t.t; }") ==
          std::vector{error::UNDECLARED_OUTLIVES});
    CHECK(std::ranges::contains(
        taken("[]u8", "fn<'a, 'b>(t: T<'a, 'b>(true)): i32 { _ = t; return 0; }"),
        error::MISSING_REGION));
}

TEST_CASE("A fix picks a region that nothing around the type or inside it declares") {
    const std::string_view source{
        GENERATE("pub const O = struct<'r> { p: []'r u8, pub const I = struct { q: []u8 }; }; "
                 "pub let s: O.I = undefined;",
                 "pub const O = struct { p: []u8, pub const I = struct<'r> { q: []'r u8 }; }; "
                 "pub let s: O = undefined;")};
    CAPTURE(source);
    const auto found{analyzed(source)};
    helpers::check_errors<sema::diagnostic>(found.errors);
    REQUIRE(found.warnings.size() == 1);
    CHECK(warned(helpers::edited(source, found.warnings.begin()->get_fixes()[0].edits)).empty());
}

TEST_CASE("A fix finds a free region when every letter is taken") {
    std::string list;
    std::string fields;
    for (char letter{'a'}; letter <= 'z'; ++letter) {
        list += fmt::format("{}'{}", list.empty() ? "" : ", ", letter);
        fields += fmt::format("at_{0}: &'{0} i32, ", letter);
    }
    const auto source{
        fmt::format("pub const O = struct<{}> {{ {}pub const I = struct {{ q: []u8 }}; "
                    "}}; pub let s: O.I = undefined;",
                    list,
                    fields)};
    const auto found{analyzed(source)};
    helpers::check_errors<sema::diagnostic>(found.errors);
    REQUIRE(found.warnings.size() == 1);
    CHECK(warned(helpers::edited(source, found.warnings.begin()->get_fixes()[0].edits)).empty());
}

TEST_CASE("Memory a value owns can't be a local's") {
    CHECK(with_list("pub const f = fn(b: []mut u8): void { let mut l = made(b); "
                    "let mut c: [2]u8 = .{ 1, 2 }; let at = &mut l.items; at = c[..]; };") ==
          std::vector{error::UNDECLARED_OUTLIVES});
    CHECK(with_list("pub const f = fn(): void { let mut b: [2]u8 = .{ 1, 2 }; "
                    "let l: List = .{ .items = b[..] }; _ = l; };") ==
          std::vector{error::UNDECLARED_OUTLIVES});
    CHECK(with_list("pub const f = fn(l: &mut List): void { let mut b: [2]u8 = .{ 1, 2 }; "
                    "l.items = b[..]; };") == std::vector{error::UNDECLARED_OUTLIVES});
}

TEST_CASE("`Owned` asks of memory a value owns only what it asks of the elements") {
    helpers::expect_accepted(R"(
const Owned = builtin.Owned;
const List = fn(comptime T: type): type { return struct { items: []'self mut T, n: usize }; };
const Deep = struct { rows: []'self []'self u8, one: &'self i32 };
const Word = struct<'r> { text: []'r u8 };
const Mixed = struct<'r> { own: []'self u8, lent: []'r u8 };
const Rows = struct { p: [2][]'self u8 };
const Tupled = struct { p: struct { []'self u8, i32 } };
const Lent = struct { p: [2][]'self []u8 };
const Half = struct { p: struct { []'self u8, []u8 } };
impl(T: type) builtin.Drop for List(T) { pub const drop = fn(&mut self): void { _ = self; }; }
impl builtin.Drop for Deep { pub const drop = fn(&mut self): void { _ = self; }; }
impl builtin.Drop for Mixed { pub const drop = fn(&mut self): void { _ = self; }; }
impl builtin.Drop for Rows { pub const drop = fn(&mut self): void { _ = self; }; }
impl builtin.Drop for Tupled { pub const drop = fn(&mut self): void { _ = self; }; }
impl builtin.Drop for Lent { pub const drop = fn(&mut self): void { _ = self; }; }
impl builtin.Drop for Half { pub const drop = fn(&mut self): void { _ = self; }; }
comptime {
    @assert(@implements(List(u8), Owned));
    @assert(@implements(List(List(u8)), Owned));
    @assert(@implements(Deep, Owned));
    @assert(!@implements(List([]u8), Owned));
    @assert(!@implements(List(Word), Owned));
    @assert(!@implements(Mixed, Owned));
    @assert(@implements(Rows, Owned));
    @assert(@implements(Tupled, Owned));
    @assert(!@implements(Lent, Owned));
    @assert(!@implements(Half, Owned));
}
)");
}

TEST_CASE("A result whose type is computed borrows only from what computes it") {
    const auto of{[](std::string_view source) {
        return warned(fmt::format("const View = struct<'r> {{ t: []'r u8 }};\n"
                                  "const seen: View = .{{ .t = \"x\" }};\n{}\n",
                                  source));
    }};
    CHECK(of("const f = fn(v: []u8, x: auto): @TypeOf(x) { _ = x; return .{ .t = v }; };\n"
             "pub const g = fn(v: []u8): void { _ = f(v, seen); };") ==
          std::vector{error::UNDECLARED_OUTLIVES});
    CHECK(of("const f = fn(v: auto, x: &auto): @typeInfo(@TypeOf(x)).reference.child { _ = x; "
             "return .{ .t = v }; };\n"
             "pub const g = fn(v: []u8): void { _ = f(v, &seen); };") ==
          std::vector{error::UNDECLARED_OUTLIVES});
    CHECK(of("const f = fn(v: []u8, x: auto): @TypeOf(x) { _ = v; return x; };\n"
             "pub const g = fn(v: []u8): void { _ = f(v, seen); };")
              .empty());
    // Arguments of one type are borrowed from alike
    CHECK(of("const max = fn(a: auto, b: auto): @TypeOf(a) { return if (*a > *b) a else b; };\n"
             "pub const g = fn(a: &i32, b: &i32): void { _ = max(a, b); };")
              .empty());
    // What a call in the type makes may borrow from each argument it is given
    CHECK(of("const join = fn(a: View, b: []u8): struct { View, []u8 } { return .{ a, b }; };\n"
             "const f = fn(a: View, b: auto): @TypeOf(join(a, b)) { return join(a, b); };\n"
             "pub const g = fn(v: []u8): void { _ = f(seen, v); };")
              .empty());
    CHECK(of("const wrap = fn(a: View): struct { View } { return .{a}; };\n"
             "const f = fn(a: View, b: []u8): @TypeOf(wrap(a)) { _ = a; return wrap(.{ .t = b }); "
             "};\n"
             "pub const g = fn(v: []u8): void { _ = f(seen, v); };") ==
          std::vector{error::UNDECLARED_OUTLIVES});
}

TEST_CASE("What an `async fn` or a generator gives borrows only what its signature says") {
    const std::vector undeclared{error::UNDECLARED_OUTLIVES};
    CHECK(
        warned("pub const f = async fn<'a>(x: &'a i32, y: &i32): &'a i32 { _ = x; return y; };") ==
        undeclared);
    CHECK(warned("pub const f = async fn<'a>(x: &'a i32, y: &i32): &'a i32 { _ = y; return x; };")
              .empty());
    CHECK(warned("pub const f = gen fn<'a>(x: &'a i32, y: &i32): &'a i32 { yield x; yield y; };") ==
          undeclared);
    CHECK(warned("pub const f = gen fn<'a>(x: &'a i32, y: &i32): &'a i32 { _ = y; yield x; };")
              .empty());

    // So awaiting one leaves the other arguments alone
    const auto awaits{[&](std::string_view given) {
        return with_list(
            fmt::format("const pick = async fn<'a>(x: []'a u8, y: []u8): []'a u8 "
                        "{{ _ = y; return x; }}; "
                        "pub const f = async fn(a: []mut u8, b: []mut u8): void {{ "
                        "let kept = made(a); let gone = made(b); "
                        "let got = pick({}).await; builtin.drop(move gone); text(got); }};",
                        given));
    }};
    CHECK(awaits("kept.all(), gone.all()").empty());
    CHECK(awaits("gone.all(), kept.all()") == std::vector{error::BORROW_OUTLIVED});
}

} // namespace ghoti::tests
