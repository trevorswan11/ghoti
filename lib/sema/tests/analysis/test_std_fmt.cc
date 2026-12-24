#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "helpers/analysis.hh"
#include "helpers/common.hh"
#include "module/file_loader.hh"
#include "module/sema/error.hh"
#include "module/stdlib.hh"
#include "support/diagnostic.hh"
#include "support/tempfile.hh"

namespace ghoti::tests {

namespace {

// The errors of `source` analyzed with the real std
[[nodiscard]] auto errors_with_std(std::string_view source) -> helpers::program_diagnostics {
    const tempfile root{"std_fmt.gh"};
    {
        std::ofstream out{root.path};
        out << source;
    }
    mod::file_loader                                    loader;
    const std::pair<std::string, std::filesystem::path> std_lib{"std", UNWRAP(mod::find_stdlib())};
    return helpers::diagnostics_of(loader, root.path, {}, {&std_lib, 1});
}

} // namespace

TEST_CASE("A struct with no Debug under {:?} is an error that offers to derive it") {
    const auto found{errors_with_std(R"(
import std;
const P = struct { x: i32 };
pub const main = fn(): i32 {
    let p: P = .{ .x = 1 };
    std.io.print("{:?}", p)!;
    return 0;
};
)")};
    REQUIRE(found.errors.size() == 1);
    const auto& error{found.errors[0]};
    CHECK(error.get_error() == sema::error::UNSATISFIED_BOUND);
    CHECK(error.get_error() == sema::error::UNSATISFIED_BOUND);
    REQUIRE(error.get_fixes().size() == 1);
    const auto& fix{error.get_fixes()[0]};
    CHECK(fix.title == "Derive 'std.fmt.Debug'");
    REQUIRE(fix.edits.size() == 1);
    CHECK(fix.edits[0].replacement == "@[derive(std.fmt.Debug)] ");
    CHECK(fix.edits[0].span.start == source_location{2, 0});
}

TEST_CASE("A {} on a type with only Debug says to use {:?}") {
    const auto found{errors_with_std(R"(
import std;
@[derive(std.fmt.Debug)]
const P = struct { x: i32 };
pub const main = fn(): i32 {
    let p: P = .{ .x = 1 };
    std.io.print("{}", p)!;
    return 0;
};
)")};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors[0].get_error() == sema::error::COMPILE_ERROR_REACHED);
}

TEST_CASE("A tuple formats with {:?} when its elements do, and never with {}") {
    const auto display{errors_with_std(R"(
import std;
pub const main = fn(): i32 {
    let t = .{ 1, true };
    std.io.print("{}", t)!;
    return 0;
};
)")};
    REQUIRE(display.errors.size() == 1);
    CHECK(display.errors[0].get_error() == sema::error::COMPILE_ERROR_REACHED);

    const auto element{errors_with_std(R"(
import std;
const Plain = struct { x: i32 };
pub const main = fn(): i32 {
    let t = .{ 1, Plain{ .x = 1 } };
    std.io.print("{:?}", t)!;
    return 0;
};
)")};
    REQUIRE(element.errors.size() == 1);
    CHECK(element.errors[0].get_error() == sema::error::UNSATISFIED_BOUND);
    CHECK(element.errors[0].get_error() == sema::error::UNSATISFIED_BOUND);
    CHECK(element.errors[0].get_fixes().empty());
}

TEST_CASE("A derived Debug needs each field to have one, except those std.fmt.Skip marks") {
    const auto unmet{errors_with_std(R"(
import std;
const Inner = struct { v: i32 };
@[derive(std.fmt.Debug)]
pub const Outer = struct { inner: Inner };
pub const main = fn(): i32 { return 0; };
)")};
    REQUIRE(unmet.errors.size() == 1);
    CHECK(unmet.errors[0].get_error() == sema::error::UNMET_BOUND);

    const auto skipped{errors_with_std(R"(
import std;
const Inner = struct { v: i32 };
@[derive(std.fmt.Debug)]
pub const Outer = struct { @[mark(std.fmt.Skip)] inner: Inner, n: u8 };
pub const main = fn(): i32 { return 0; };
)")};
    CHECK(skipped.errors.empty());

    // `std.cmp.Skip` is for the comparisons and the hash, so the field still needs `Debug`
    const auto compared{errors_with_std(R"(
import std;
const Inner = struct { v: i32 };
@[derive(std.fmt.Debug)]
pub const Outer = struct { @[mark(std.cmp.Skip)] inner: Inner };
pub const main = fn(): i32 { return 0; };
)")};
    CHECK(compared.errors.size() == 1);
}

TEST_CASE("A move-only value is formatted through a reference with no copy") {
    const auto found{errors_with_std(R"(
import std;
@[move_only, derive(std.fmt.Debug)]
const Token = struct { id: u32 };
@[derive(std.fmt.Debug)]
const Session = struct { token: Token, hits: std.Atomic(u32), user: u32 };
pub const main = fn(): i32 {
    let t: Token = .{ .id = 7 };
    let s: Session = .{ .token = .{ .id = 3 }, .hits = .new(1), .user = 9 };
    let held: std.Option(Token) = .some(.{ .id = 6 });
    std.io.print("{:?} {:?} {:?} {:?}", &t, &s, &held, &s.hits)!;
    return 0;
};
)")};
    CHECK(found.errors.empty());
}

TEST_CASE("A move-only value passed to print by value is one error, at the call") {
    const auto found{errors_with_std(R"(
import std;
@[move_only, derive(std.fmt.Debug)]
const Token = struct { id: u32 };
pub const main = fn(): i32 {
    let t: Token = .{ .id = 7 };
    std.io.print("{:?}", t)!;
    return 0;
};
)")};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors[0].get_error() == sema::error::MOVE_ONLY_COPY);
    CHECK(UNWRAP(found.errors[0].get_span()).start == source_location{6, 16});
}

TEST_CASE("A move-only value moved into print is reported at the call, with the copy in a note") {
    const auto found{errors_with_std(R"(
import std;
@[move_only, derive(std.fmt.Debug)]
const Token = struct { id: u32 };
pub const main = fn(): i32 {
    let t: Token = .{ .id = 7 };
    std.io.print("{:?}", move t)!;
    return 0;
};
)")};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors[0].get_error() == sema::error::MOVE_ONLY_COPY);
    CHECK(UNWRAP(found.errors[0].get_span()).start == source_location{6, 16});
    CHECK_FALSE(found.errors[0].get_notes().empty());
}

} // namespace ghoti::tests
