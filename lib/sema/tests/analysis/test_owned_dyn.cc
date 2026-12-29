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

} // namespace ghoti::tests
