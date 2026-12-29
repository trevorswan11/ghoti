#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "helpers/codegen.hh"

namespace ghoti::tests {

namespace {

// Reaches the compile-time heap from functions that are also analyzed as runtime code
constexpr std::string_view HEAP{R"(
const heap = fn(len: usize, alignment: usize): ^mut u8 {
    if comptime { return @comptimeAlloc(len, alignment); }
    unreachable;
};
const alloc_of = fn(comptime T: type, n: usize): []mut T {
    return @sliceFromPtr(@ptrCast(^mut T, heap(@sizeOf(T) * n, @alignOf(T))), n);
};
)"};

[[nodiscard]] auto run(std::string_view body) -> u32 {
    return helpers::compile_and_run(std::string{HEAP} + std::string{body});
}

} // namespace

TEST_CASE("A table built on the compile-time heap is read by runtime code") {
    CHECK(run(R"(
        const squares = fn(n: usize): []u32 {
            let s = alloc_of(u32, n);
            for (0uz..n) |i| { s[i] = @intCast(i * i); }
            return s;
        };
        const table: []u32 = squares(10);
        const at = fn(i: usize): u32 { return table[i]; };
        pub const main = fn(): i32 {
            let mut i: usize = 0;
            i += 7;
            return @intCast(at(i) + @as(u32, @intCast(table.len)));
        };
    )") == 49 + 10);
}

TEST_CASE("Two addresses into one compile-time block share its global") {
    CHECK(run(R"(
        const Pair = struct<'r> { whole: []'r u32, tail: []'r u32 };
        const split = fn(): Pair {
            let s = alloc_of(u32, 3);
            s[0] = 1;
            s[1] = 2;
            s[2] = 3;
            return .{ .whole = s, .tail = s[1..] };
        };
        const pair: Pair = split();
        pub const main = fn(): i32 {
            let gap = @intFromPtr(pair.tail.ptr) - @intFromPtr(pair.whole.ptr);
            return @intCast(gap * 10 + pair.tail[1]);
        };
    )") == 43);
}

TEST_CASE("Compile-time blocks that point at each other become linked globals") {
    CHECK(run(R"(
        const Node = struct { value: i32, next: ^Node };
        const ring = fn(): ^Node {
            let a = @ptrCast(^mut Node, heap(@sizeOf(Node), @alignOf(Node)));
            let b = @ptrCast(^mut Node, heap(@sizeOf(Node), @alignOf(Node)));
            *a = .{ .value = 1, .next = b };
            *b = .{ .value = 2, .next = a };
            return a;
        };
        const start: ^Node = ring();
        pub const main = fn(): i32 {
            let mut at = start;
            let mut total: i32 = 0;
            for (0..5) |_| {
                total += at.value;
                at = at.next;
            }
            let back: i32 = if (start.next.next == start) 100 else 0;
            return total + back;
        };
    )") == 1 + 2 + 1 + 2 + 1 + 100);
}

TEST_CASE("Heap memory a `comptime` expression gives runtime code is frozen") {
    CHECK(run(R"(
        const fill = fn(): []u8 {
            let s = alloc_of(u8, 4);
            for (0uz..4uz) |i| { s[i] = @intCast(i + 1); }
            return s;
        };
        pub const main = fn(): i32 {
            let bytes = comptime fill();
            let mut total: i32 = 0;
            for (bytes) |b| { total += b; }
            return total;
        };
    )") == 10);
}

TEST_CASE("A heap block used as bytes becomes a global runtime code reads") {
    CHECK(run(R"(
        const table = fn(): []u32 {
            let raw = @sliceFromPtr(heap(24, 8), 24uz);
            let words = @ptrCast(^mut u32, raw.ptr + 8);
            for (0..4) |i| { *(words + i) = @intCast(i * 3); }
            raw[0] = 7;
            return @sliceFromPtr(words, 4uz);
        };
        const kept: []u32 = table();
        pub const main = fn(): i32 {
            let mut i: usize = 1;
            i += 1;
            return @intCast(kept[i] + @as(u32, @intCast(kept.len)));
        };
    )") == 10);
}

TEST_CASE("Values in one byte-addressed block that point at each other link up") {
    CHECK(run(R"(
        const Node = struct { value: i32, next: ^Node };
        const ring = fn(): ^Node {
            let raw = @sliceFromPtr(heap(2 * @sizeOf(Node), @alignOf(Node)), 2 * @sizeOf(Node));
            let a = @ptrCast(^mut Node, raw.ptr);
            let b = @ptrCast(^mut Node, raw.ptr + @sizeOf(Node));
            *a = .{ .value = 1, .next = b };
            *b = .{ .value = 2, .next = a };
            return a;
        };
        const start: ^Node = ring();
        pub const main = fn(): i32 {
            let mut at = start;
            let mut total: i32 = 0;
            for (0..3) |_| {
                total += at.value;
                at = at.next;
            }
            return total;
        };
    )") == 4);
}

} // namespace ghoti::tests
