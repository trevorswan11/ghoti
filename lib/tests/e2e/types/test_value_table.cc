#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "helpers/codegen.hh"

namespace ghoti::tests {

namespace {

// Interfaces where one requires two others, and an object that counts its drops
constexpr std::string_view PRELUDE{R"(
const Named = interface { pub const name = fn(&self): i32; };
const Sized = interface { pub const len = fn(&self): i32; };
const Both = interface : Named + Sized { pub const own = fn(&self): i32; };
let mut drops: i32 = 0;
const Big = struct { a: u64, b: u16 };
impl Named for Big { pub const name = fn(&self): i32 { _ = self; return 3; }; }
impl Sized for Big { pub const len = fn(&self): i32 { return @intCast(self.b); }; }
impl Both for Big { pub const own = fn(&self): i32 { _ = self; return 5; }; }
impl builtin.Drop for Big { pub const drop = fn(&mut self): void { drops += @intCast(self.b); }; }
impl Named for u8 { pub const name = fn(&self): i32 { return @intCast(*self); }; }
const pick = fn(second: bool, a: &dyn Named, b: &dyn Named): &dyn Named { return if (second) b else a; };
)"};

[[nodiscard]] auto holds(std::string_view body) -> bool {
    CAPTURE(body);
    return helpers::compile_and_run(fmt::format(
               "{}pub const main = fn(): i32 {{ let mut big = Big{{ .a = 1, .b = 4 }}; let byte = "
               "9u8; let far = pick(big.b == 4, &byte, &big); let near = pick(big.b == 5, &byte, "
               "&big); _ = near; _ = far; {} }};",
               PRELUDE,
               body)) == 7;
}

} // namespace

TEST_CASE("A vtable says how large its object is, how it is aligned and how it is dropped") {
    CHECK(holds("let t = @valueTable(far); return if (t.size == @sizeOf(Big) and t.align == "
                "@alignOf(Big) and t.drop != .none) 7 else 1;"));
    CHECK(holds("let t = @valueTable(near); return if (t.size == 1 and t.align == 1 and "
                "t.drop == .none) 7 else 1;"));
    // The dropped object is the one behind the pointer, and nothing else is dropped until the end
    CHECK(holds("let d: &mut dyn Named = &mut big; builtin.mem_drop_in_place(d); "
                "return if (drops == 4) 7 else 1;"));
}

TEST_CASE("A vtable's methods and requirements are still found past its value table") {
    CHECK(holds("let d: &dyn Both = &big; let n: &dyn Named = d; let s: &dyn Sized = d; "
                "return if (d.own() == 5 and d.name() == 3 and d.len() == 4 and n.name() == 3 and "
                "s.len() == 4 and @valueTable(s).size == @sizeOf(Big)) 7 else 1;"));
}

TEST_CASE("A value table is known at compile time where the `dyn` is") {
    CHECK(holds("const measure = fn(): usize { let b = 3u8; let d: &dyn Named = &b; "
                "return @valueTable(d).size + @valueTable(d).align; }; "
                "return if (comptime (measure() == 2)) 7 else 1;"));
    // One over a global, which knows its object by the vtable alone
    CHECK(helpers::compile_and_run(fmt::format(
              "{}const kept: u8 = 3; const over: ^dyn Named = ^kept; const size = @valueTable(over)"
              ".size; pub const main = fn(): i32 {{ return if (size == 1) 7 else 1; }};",
              PRELUDE)) == 7);
    // A read-only pointer gives a read-only reference to the same object
    CHECK(
        holds("const area = fn(): i32 { let b = 3u8; let p: ^dyn Named = ^b; let d: &dyn Named = "
              "@refFromPtr(p); return d.name(); }; return if (comptime (area() == 3)) 7 else 1;"));
}

} // namespace ghoti::tests
