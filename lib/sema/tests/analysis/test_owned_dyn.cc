#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "helpers/analysis.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

using sema::error;

// An owner of one value, and one of a value it knows as a `dyn` alone, made from the first
constexpr std::string_view PRELUDE{R"(
const Shape = interface { pub const area = fn(&self): u32; };
const Square = struct { side: u32 };
impl Shape for Square { pub const area = fn(&self): u32 { return self.side; }; }
const View = struct<'r> { side: &'r u32 };
impl Shape for View { pub const area = fn(&self): u32 { return *self.side; }; }
const Plain = struct { side: u32 };
@[move_only] const Own = fn(comptime T: type): type {
    return struct {
        ptr: ^mut T,
        pub const of = fn(ptr: ^mut T): @This() { return .{ .ptr = ptr }; };
        pub const holding = fn(value: T): @This() { _ = value; return .{ .ptr = nullptr }; };
    };
};
@[move_only] const OwnDyn = fn(comptime D: type): type {
    return struct {
        ptr: ^mut D,
        pub const get = fn(&self): &D { return @refFromPtr(self.ptr); };
    };
};
impl(D: type, T: type) builtin.ErasedFrom(Own(T)) for OwnDyn(D) {
    pub const erase = fn(from: Own(T)): OwnDyn(D) {
        let ptr = from.ptr;
        builtin.mem_forget(move from);
        return .{ .ptr = ptr };
    };
}
const Held = struct<'r> { s: OwnDyn(dyn (Shape + 'r)) };
const take = fn(s: OwnDyn(dyn Shape)): void { _ = s.get().area(); };
)"};

[[nodiscard]] auto raised(std::string_view source) -> std::vector<error> {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, fmt::format("{}{}\n", PRELUDE, source));
    const auto         found{helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {}, {})};
    std::vector<error> codes;
    for (const auto& at : found.errors) { codes.emplace_back(at.get_error()); }
    return codes;
}

} // namespace

TEST_CASE("An owner converts to one of the `dyn` it can be wherever that is wanted") {
    constexpr std::string_view MADE{"let mut one = Square{ .side = 3 }; "
                                    "let own: Own(Square) = .of(^mut one); "};
    for (const std::string_view use : {
             "let s: OwnDyn(dyn Shape) = move own; _ = s;",
             "take(move own);",
             "let o: builtin.Option(OwnDyn(dyn Shape)) = .some(move own); _ = o;",
             "let h: Held = .{ .s = move own }; _ = h.s.get().area();",
             "let give = fn(from: Own(Square)): OwnDyn(dyn Shape) { return move from; }; "
             "take(give(move own));",
             // As the success that a result is given bare
             "let give = fn(from: Own(Square)): builtin.Option(OwnDyn(dyn Shape)) { return move "
             "from; }; _ = give(move own);",
         }) {
        CAPTURE(use);
        CHECK(raised(fmt::format("pub const run = fn(): void {{ {}{} }};", MADE, use)).empty());
    }
}

TEST_CASE("An owner converts only to what its value is") {
    const auto mismatch{std::vector{error::TYPE_MISMATCH}};
    CHECK(raised("pub const run = fn(own: Own(Plain)): void { take(move own); };") == mismatch);
    // Without an impl of `ErasedFrom`, the two are only two types
    CHECK(
        raised("@[move_only] const Other = fn(comptime T: type): type { return struct { ptr: ^mut "
               "T }; }; pub const run = fn(own: Other(Square)): void { take(move own); };") ==
        mismatch);
    // Nor for what only holds one, which has to be released for it
    CHECK(
        raised("@[must_release] const Job = struct { side: u32 }; const Batch = struct { job: Job "
               "}; impl Shape for Batch { pub const area = fn(&self): u32 { return self.job.side; "
               "}; } pub const run = fn(own: Own(Batch)): void { take(move own); };") == mismatch);
    // Nothing could ask for the release of a value no one knows the type of
    CHECK(
        raised("@[must_release] const Job = struct { side: u32, @[releases] pub const end = "
               "fn(self): void { _ = self; }; }; impl Shape for Job { pub const area = fn(&self): "
               "u32 { return self.side; }; } pub const run = fn(own: Own(Job)): void { "
               "take(move own); };") == mismatch);
}

TEST_CASE("An erased owner holds what its value borrows") {
    const auto outlived{std::vector{error::BORROW_OUTLIVED}};
    CHECK(raised("pub const give = fn(): OwnDyn(dyn Shape) { let n = 1u32; "
                 "let own: Own(View) = .holding(.{ .side = &n }); return move own; };") ==
          outlived);
    CHECK(raised("pub const give = fn(): builtin.Option(OwnDyn(dyn Shape)) { let n = 1u32; "
                 "let own: Own(View) = .holding(.{ .side = &n }); return move own; };") ==
          outlived);
    // By way of an argument too, whose call the conversion isn't
    CHECK(raised("pub const give = fn(): builtin.Option(OwnDyn(dyn Shape)) { let n = 1u32; "
                 "let own: Own(View) = .holding(.{ .side = &n }); return .some(move own); };") ==
          outlived);
}

TEST_CASE("`@valueTable` reads the vtable of a `dyn` alone") {
    CHECK(raised("pub const run = fn(s: &dyn Shape): usize { return @valueTable(s).size; };")
              .empty());
    CHECK(raised("pub const run = fn(s: ^dyn Shape): usize { return @valueTable(s).align; };")
              .empty());
    CHECK(raised("pub const run = fn(s: &Square): usize { return @valueTable(s).size; };") ==
          std::vector{error::TYPE_MISMATCH});
}

TEST_CASE("An erased owner made of a value borrows what the value does (#1810)") {
    // It keeps its allocator, and finds the value by a raw pointer that says nothing of it
    constexpr std::string_view KEPT{R"(
        @[allocator] const Alloc = struct<'r> { at: ^mut opaque };
        @[move_only] const KeptDyn = fn(comptime D: type): type { return struct {
            ptr: ^mut D, from: Alloc<'self>,
            const Self = @This();
            pub const new = fn(from: Alloc, value: auto): Self {
                let mut own = move value; return .{ .ptr = ^mut own, .from = from }; };
            pub const get = fn(&self): &D { return @refFromPtr(self.ptr); };
        }; };
        const A: Alloc = .{ .at = nullptr };
    )"};
    const auto                 with{[&](std::string_view body) {
        return raised(fmt::format("{} pub const run = fn(): u32 {{ {} }};", KEPT, body));
    }};
    CHECK(with("let mut s: KeptDyn(dyn Shape) = undefined; { let n: u32 = 3;"
               "s = .new(A, View{ .side = &n }); } return s.get().area();") ==
          std::vector{error::BORROW_OUTLIVED});
    CHECK(with("let n: u32 = 3; let s: KeptDyn(dyn Shape) = .new(A, View{ .side = &n });"
               "return s.get().area();")
              .empty());
    CHECK(with("let mut s: KeptDyn(dyn Shape) = undefined; { let n: u32 = 3;"
               "s = .new(A, Square{ .side = n }); } return s.get().area();")
              .empty());

    // Nor does it keep what a list held before it grew
    constexpr std::string_view LIST{
        "const List = struct { p: ^mut u32, pub const at = fn(&self): &u32 { return "
        "@refFromPtr(self.p); };"
        " @[invalidates] pub const push = fn(&mut self): void { _ = self; }; };"
        "let mut x: u32 = 1; let mut l: List = .{ .p = ^mut x };"
        "let s: KeptDyn(dyn Shape) = .new(A, View{ .side = l.at() });"};
    CHECK(with(fmt::format("{} l.push(); return s.get().area();", LIST)) ==
          std::vector{error::BORROW_OUTLIVED});
    CHECK(with(fmt::format("{} let n = s.get().area(); l.push(); return n;", LIST)).empty());
}

} // namespace ghoti::tests
