#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/base.h>

#include "helpers/astgen.hh"

namespace ghoti::tests {

namespace {

auto check_uir(std::string_view source, std::string_view expected) -> void {
    const auto actual{helpers::dump_uir(source)};
    if (actual != expected) { fmt::println("actual UIR:\n{}", actual); }
    CHECK(actual == expected);
}

} // namespace

TEST_CASE("Locals are values, places, or comptime bodies") {
    check_uir(R"(const f = fn(a: i32): i32 {
    let b = a + 1;
    let mut c: i32 = b;
    c += 2;
    const d = 3;
    return c * d;
};)",
              R"(decl#0 VALUE f CONSTANT
    value {
        %27 = func conv=AUTO
            params {
                %1 = param name="a", modifier=VALUE
                    type {
                        yield @i32_type
                    }
            }
            ret {
                yield @i32_type
            }
            body {
                %3 = temps
                %4 = int_value 1
                %5 = add %1, %4
                %6 = let_value name="b", init=%5
                %7 = drop_temps temps=%3, flags=ends
                %9 = alloc_mut name="c", type=@i32_type
                store %9, %6
                %11 = temps
                %12 = load %9
                %13 = int_value 2
                %14 = add %12, %13
                store %9, %14
                %16 = drop_temps temps=%11, flags=ends
                %19 = const_local name="d"
                    value {
                        %17 = int_value 3
                        yield %17
                    }
                %20 = temps
                %21 = load %9
                %22 = mul %21, %19
                %23 = drop_temps temps=%20, carried=(%22)
                %24 = drops carried=%22, locals=(%6)
                ret %22
                %26 = drop_temps temps=%20, flags=ends
            }
        yield %27
    }
)");
}

TEST_CASE("A labeled loop is the target of break and continue") {
    check_uir(R"(const f = fn(n: i32): i32 {
    let mut i: i32 = 0;
    outer: while (i < n) : (i += 1) {
        if (i == 3) { break :outer; }
        continue :outer;
    }
    return i;
};)",
              R"(decl#0 VALUE f CONSTANT
    value {
        %38 = func conv=AUTO
            params {
                %1 = param name="n", modifier=VALUE
                    type {
                        yield @i32_type
                    }
            }
            ret {
                yield @i32_type
            }
            body {
                %4 = alloc_mut name="i", type=@i32_type
                %5 = int_value 0
                store %4, %5
                %7 = temps
                %12 = loop label="outer", flags=has_cond
                    cond {
                        %9 = load %4
                        %10 = cmp_lt %9, %1
                        yield %10
                    }
                    body {
                        %21 = load %4
                        %22 = int_value 3
                        %23 = cmp_eq %21, %22
                        %31 = condbr cond=%23
                            then {
                                %28 = block
                                    body {
                                        %25 = drop_temps temps=%24
                                        %26 = drop_temps temps=%19
                                        break_to %12, @void_value
                                    }
                                yield @void_value
                            }
                            else {
                                yield @void_value
                            }
                        repeat %12
                    }
                    cont {
                        %13 = temps
                        %14 = load %4
                        %15 = int_value 1
                        %16 = add %14, %15
                        store %4, %16
                        %18 = drop_temps temps=%13, flags=ends
                    }
                %33 = drop_temps temps=%7, flags=ends
                %35 = load %4
                %36 = drop_temps temps=%34, carried=(%35)
                ret %35
            }
        yield %38
    }
)");
}

TEST_CASE("Every exit runs a copy of the defers it owes") {
    check_uir(R"(const a = fn(): void {};
const b = fn(): void {};
const c = fn(): bool { return true; };
const f = fn(): void {
    defer a();
    {
        defer b();
        if (c()) { return; }
    }
    loop {
        defer b();
        break;
    }
};)",
              R"(decl#0 VALUE a CONSTANT
    value {
        %1 = func conv=AUTO
            ret {
                yield @void_type
            }
        yield %1
    }
decl#1 VALUE b CONSTANT
    value {
        %4 = func conv=AUTO
            ret {
                yield @void_type
            }
        yield %4
    }
decl#2 VALUE c CONSTANT
    value {
        %10 = func conv=AUTO
            ret {
                yield @bool_type
            }
            body {
                %8 = drop_temps temps=%7
                ret @bool_true
            }
        yield %10
    }
decl#3 VALUE f CONSTANT
    value {
        %61 = func conv=AUTO
            ret {
                yield @void_type
            }
            body {
                %43 = block
                    body {
                        %13 = temps
                        %14 = temps
                        %15 = decl_val decl#2
                        %16 = call callee=%15
                        %17 = drop_temps temps=%14, carried=(%16), flags=ends
                        %36 = condbr cond=%16
                            then {
                                %33 = block
                                    body {
                                        %18 = temps
                                        %19 = drop_temps temps=%18
                                        %20 = drop_temps temps=%13
                                        %21 = temps
                                        %22 = decl_val decl#1
                                        %23 = call callee=%22
                                        unused %23
                                        %25 = drop_temps temps=%21, flags=ends
                                        %26 = temps
                                        %27 = decl_val decl#0
                                        %28 = call callee=%27
                                        unused %28
                                        %30 = drop_temps temps=%26, flags=ends
                                        ret @void_value
                                        %32 = drop_temps temps=%18, flags=ends
                                    }
                                yield @void_value
                            }
                            else {
                                yield @void_value
                            }
                        %37 = drop_temps temps=%13, flags=ends
                        %38 = temps
                        %39 = decl_val decl#1
                        %40 = call callee=%39
                        unused %40
                        %42 = drop_temps temps=%38, flags=ends
                    }
                %44 = temps
                %45 = loop
                    body {
                        %46 = temps
                        %47 = drop_temps temps=%46
                        %48 = temps
                        %49 = decl_val decl#1
                        %50 = call callee=%49
                        unused %50
                        %52 = drop_temps temps=%48, flags=ends
                        break_to %45, @void_value
                        %54 = drop_temps temps=%46, flags=ends
                    }
                %55 = drop_temps temps=%44, flags=ends
                %56 = temps
                %57 = decl_val decl#0
                %58 = call callee=%57
                unused %58
                %60 = drop_temps temps=%56, flags=ends
            }
        yield %61
    }
)");
}

TEST_CASE("An errdefer runs on a ? propagation and on a failing return") {
    check_uir(R"(const log = fn(e: u8): void {};
const f = fn(x: u8): u8 {
    errdefer |e| log(e);
    const v = x?;
    return v;
};)",
              R"(decl#0 VALUE log CONSTANT
    value {
        %3 = func conv=AUTO
            params {
                %1 = param name="e", modifier=VALUE
                    type {
                        yield @u8_type
                    }
            }
            ret {
                yield @void_type
            }
        yield %3
    }
decl#1 VALUE f CONSTANT
    value {
        %34 = func conv=AUTO, flags=has_errdefer
            params {
                %6 = param name="x", flags=comptime, modifier=VALUE
                    type {
                        yield @u8_type
                    }
            }
            ret {
                yield @u8_type
            }
            body {
                %17 = const_local name="v"
                    value {
                        %15 = unwrap operand=%6, kind=PROPAGATE
                            failure {
                                %8 = residual
                                %9 = temps
                                %10 = decl_val decl#0
                                %11 = call callee=%10, args=(%8)
                                unused %11
                                %13 = drop_temps temps=%9, flags=ends
                                ret_residual %8
                            }
                        yield %15
                    }
                %18 = temps
                %19 = ret_value %17
                %20 = ret_failure %19
                %21 = failure_is_set %20
                %32 = condbr cond=%21
                    then {
                        %22 = failure_residual %20
                        %23 = drop_temps temps=%18, carried=(%19)
                        %24 = temps
                        %25 = decl_val decl#0
                        %26 = call callee=%25, args=(%22)
                        unused %26
                        %28 = drop_temps temps=%24, flags=ends
                        ret %19
                    }
                    else {
                        %30 = drop_temps temps=%18, carried=(%19)
                        ret %19
                    }
                %33 = drop_temps temps=%18, flags=ends
            }
        yield %34
    }
)");
}

TEST_CASE("A closure captures what it writes by reference, the rest by value") {
    check_uir(R"(const f = fn(): i32 {
    let mut counted: i32 = 0;
    let seen: i32 = 1;
    let bump = fn(): void { counted += seen; };
    let copy = fn(): i32 |mut counted| { counted = 5; return counted; };
    bump();
    return copy() + counted;
};)",
              R"(decl#0 VALUE f CONSTANT
    value {
        %48 = func conv=AUTO
            ret {
                yield @i32_type
            }
            body {
                %2 = alloc_mut name="counted", type=@i32_type
                %3 = int_value 0
                store %2, %3
                %6 = int_value 1
                %7 = let_value name="seen", type=@i32_type, init=%6
                %8 = temps
                %18 = func conv=AUTO
                    ret {
                        yield @void_type
                    }
                    body {
                        %11 = temps
                        %12 = capture capture#0
                        %13 = load %12
                        %14 = capture capture#1
                        %15 = add %13, %14
                        store %12, %15
                        %17 = drop_temps temps=%11, flags=ends
                    }
                %19 = closure func=%18, captures=[value=%2, by_ref=1, name="counted"; value=%7, by_ref=0, name="seen"]
                %9 = let_value name="bump", init=%19
                %20 = drop_temps temps=%8, flags=ends
                %21 = temps
                %32 = func conv=AUTO
                    ret {
                        yield @i32_type
                    }
                    body {
                        %25 = capture capture#0
                        %26 = int_value 5
                        store %25, %26
                        %29 = capture capture#0
                        %30 = drop_temps temps=%28, carried=(%29)
                        ret %29
                    }
                %33 = load %2
                %34 = closure func=%32, captures=[value=%33, by_ref=8, name="counted"]
                %22 = let_value name="copy", init=%34
                %35 = drop_temps temps=%21, flags=ends
                %36 = temps
                %37 = call callee=%9
                unused %37
                %39 = drop_temps temps=%36, flags=ends
                %40 = temps
                %41 = call callee=%22
                %42 = load %2
                %43 = add %41, %42
                %44 = drop_temps temps=%40, carried=(%43)
                %45 = drops carried=%43, locals=(%22, %9)
                ret %43
                %47 = drop_temps temps=%40, flags=ends
            }
        yield %48
    }
)");
}

TEST_CASE("A type constructor's members capture its comptime parameter") {
    check_uir(R"(const Box = fn(comptime T: type): type {
    return struct {
        v: T,
        pub const get = fn(self): T { return self.v; };
    };
};)",
              R"(decl#0 VALUE Box CONSTANT
    value {
        %22 = func conv=AUTO
            params {
                %1 = param name="T", flags=comptime|comptime_written, modifier=VALUE
                    type {
                        yield @type_type
                    }
            }
            ret {
                yield @type_type
            }
            body {
                %3 = temps
                %4 = struct_decl captures=[value=%1, by_ref=0, name="T"], fields=[name="v"], decls=[decl#1]
                    fields[0].type {
                        %17 = capture capture#0
                        yield %17
                    }
                %19 = drop_temps temps=%3, carried=(%4)
                ret %4
                %21 = drop_temps temps=%3, flags=ends
            }
        yield %22
    }
decl#1 VALUE get PUBLIC CONSTANT in %4
    value {
        %13 = func conv=AUTO
            params {
                %5 = param name="self", flags=self, modifier=VALUE
            }
            ret {
                %6 = capture capture#0
                yield %6
            }
            body {
                %9 = field_val object=%5, name="v"
                %10 = drop_temps temps=%8, carried=(%9)
                %11 = drops carried=%9, locals=(%5)
                ret %9
            }
        %14 = capture capture#0
        %15 = closure func=%13, captures=[value=%14, by_ref=0, name="T"]
        yield %15
    }
)");
}

TEST_CASE("Match arms bind their captures once for every alternative") {
    check_uir(R"(const Shape = union(enum) { circle: i32, square: i32 };
const area = fn(s: Shape): i32 {
    return match (s) {
        .circle(|r|), .square(|r|) if r > 0 => r * r,
        _ => 0,
    };
};)",
              R"(decl#0 VALUE Shape CONSTANT
    value {
        %0 = union_decl tag=INFERRED, fields=[name="circle"; name="square"]
            fields[0].type {
                yield @i32_type
            }
            fields[1].type {
                yield @i32_type
            }
        yield %0
    }
decl#1 VALUE area CONSTANT
    value {
        %39 = func conv=AUTO
            params {
                %6 = param name="s", modifier=VALUE
                    type {
                        %4 = decl_val decl#0
                        yield %4
                    }
            }
            ret {
                yield @i32_type
            }
            body {
                %8 = temps
                %10 = match operand=%6, catch_all=1, arms=[patterns=(%14, %18); patterns=(%30)]
                    arms[0].pattern_body {
                        %13 = pat_capture name="r", slot=0, modifier=VALUE
                        %14 = pat_call args=(%13)
                            callee {
                                %11 = implicit_access "circle"
                                yield %11
                            }
                        %17 = pat_capture name="r", slot=0, modifier=VALUE
                        %18 = pat_call args=(%17)
                            callee {
                                %15 = implicit_access "square"
                                yield %15
                            }
                        %19 = bind name="r", slot=0, modifier=VALUE
                    }
                    arms[0].guard {
                        %21 = int_value 0
                        %22 = cmp_gt %19, %21
                        yield %22
                    }
                    arms[0].body {
                        %24 = temps
                        %25 = mul %19, %19
                        %26 = drop_temps temps=%24, carried=(%25), flags=ends
                        %28 = drops carried=%25, locals=(%19)
                        %29 = drop_subject of=%10, arm=0
                        yield %25
                    }
                    arms[1].pattern_body {
                        %30 = pat_wildcard
                    }
                    arms[1].body {
                        %32 = int_value 0
                        %34 = drop_subject of=%10, arm=1
                        yield %32
                    }
                %35 = drop_temps temps=%8, carried=(%10)
                %36 = drops carried=%10, locals=(%6)
                ret %10
                %38 = drop_temps temps=%8, flags=ends
            }
        yield %39
    }
)");
}

TEST_CASE("An unwrap capture splits into a payload and a residual body") {
    check_uir(R"(const f = fn(x: u8): u8 {
    return if (x) |v| v else |e| 0;
};)",
              R"(decl#0 VALUE f CONSTANT
    value {
        %19 = func conv=AUTO
            params {
                %1 = param name="x", modifier=VALUE
                    type {
                        yield @u8_type
                    }
            }
            ret {
                yield @u8_type
            }
            body {
                %5 = unwrap_branch operand=%1
                    then {
                        %6 = bind name="v", slot=0, modifier=VALUE
                        %9 = drops carried=%6, locals=(%6)
                        %10 = drop_subject of=%5, arm=0
                        yield %6
                    }
                    else {
                        %11 = bind name="e", slot=1, modifier=VALUE
                        %13 = int_value 0
                        %15 = drops carried=%13, locals=(%11)
                        %16 = drop_subject of=%5, arm=1
                        yield %13
                    }
                %17 = drop_temps temps=%3, carried=(%5)
                ret %5
            }
        yield %19
    }
)");
}

TEST_CASE("A bodyless function type is a func flagged type_expr") {
    check_uir("const n = @typeName(fn(x: i32): bool);", R"(decl#0 VALUE n CONSTANT
    value {
        %3 = func conv=AUTO, flags=type_expr|bodyless
            params {
                %1 = param name="x", modifier=VALUE
                    type {
                        yield @i32_type
                    }
            }
            ret {
                yield @bool_type
            }
        %4 = builtin builtin=@typeName, args=(%3)
        yield %4
    }
)");
}

} // namespace ghoti::tests
