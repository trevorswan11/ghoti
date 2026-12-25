#include <algorithm>
#include <filesystem>
#include <initializer_list>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "module/fingerprint.hh"
#include "module/module.hh"
#include "module/overlay_loader.hh"
#include "module/source_loader.hh"
#include "module/stdlib.hh"
#include "sema/astgen/astgen.hh"
#include "sema/cfg_evaluator.hh"
#include "sema/context.hh"
#include "sema/sema.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

struct program_source {
    std::string_view name;
    std::string_view text;
};

// One analysis with what it points into: over a parent's when it has one, else from nothing
struct analysis {
    stdx::box<mod::module_manager>  modules;
    stdx::box<sema::context>        ctx;
    stdx::nullable_box<sema::layer> layer{};

    analysis(mod::source_loader& loader, stdx::option<analysis&> parent)
        : modules{parent ? stdx::make_box<mod::module_manager>(loader, *parent->modules)
                         : stdx::make_box<mod::module_manager>(loader)},
          ctx{parent ? stdx::make_box<sema::context>(*modules, std::cerr, false, *parent->ctx)
                     : stdx::make_box<sema::context>(*modules, std::cerr, false)} {
        if (!parent) { REQUIRE(modules->add_library_module("std", UNWRAP(mod::find_stdlib()))); }
    }

    auto run(const std::filesystem::path& root, stdx::option<analysis&> parent) -> void {
        run(std::vector{root}, parent);
    }

    // Lowers what the roots reach of this analysis's own modules, then checks all of it
    auto run(const std::vector<std::filesystem::path>& roots, stdx::option<analysis&> parent)
        -> void {
        std::vector<gsl::not_null<mod::module_t*>> loaded;
        sema::layer_input                          input;
        for (const auto& root : roots) {
            const auto found{modules->try_get_file_module(root)};
            REQUIRE(found);
            loaded.emplace_back(*found);
            input.roots.emplace_back(found->get());
        }
        const auto cfg{sema::cfg_context::from(*ctx)};
        input.modules = sema::astgen::lower_reachable(loaded, {.cfg = cfg, .modules = *modules});
        for (const auto& item : input.modules) {
            INFO(fmt::format("{}", item.result.diagnostics));
            REQUIRE(item.result.diagnostics.empty());
        }
        const sema::analyze_options opts{
            .check_all = true, .index = true, .test_all = ctx->testing};
        layer =
            parent
                ? stdx::make_nullable_box<sema::layer>(*ctx, std::move(input), opts, *parent->layer)
                : stdx::make_nullable_box<sema::layer>(*ctx, std::move(input), opts);
    }

    // Every error and warning, in an order that doesn't depend on how the analysis got to them
    [[nodiscard]] auto reported() const -> std::vector<std::string> {
        std::vector<std::string> lines;
        const auto&              out{layer->result()};
        for (usize i{0}; i < out.diagnostics.size(); ++i) {
            lines.emplace_back(fmt::format("{}", out.diagnostics[i]));
        }
        for (usize i{0}; i < out.warnings.size(); ++i) {
            lines.emplace_back(fmt::format("{}", out.warnings[i]));
        }
        std::ranges::sort(lines);
        return lines;
    }
};

[[nodiscard]] auto joined(const std::vector<std::string>& lines) -> std::string {
    return fmt::format("{}", fmt::join(lines, "\n"));
}

// Each root analyzed over a frozen std reports what it does analyzed with std from nothing
auto check_layered(mod::overlay_loader& loader, const std::vector<std::filesystem::path>& roots)
    -> void {
    analysis base{loader, stdx::none};
    base.run(UNWRAP(mod::find_stdlib()), stdx::none);
    const auto std_reported{base.reported()};
    base.layer->freeze();
    const auto sealed{base.layer->digest()};

    for (const auto& root : roots) {
        INFO("program: " << root.generic_string());
        analysis layered{loader, base};
        layered.run(root, base);

        analysis flat{loader, stdx::none};
        flat.run(root, stdx::none);

        // A flat analysis reports std's own diagnostics too, which the layer leaves to the base
        auto expected{flat.reported()};
        auto got{layered.reported()};
        got.insert(got.end(), std_reported.begin(), std_reported.end());
        std::ranges::sort(got);
        INFO("layered:\n" << joined(got));
        INFO("flat:\n" << joined(expected));
        CHECK(got == expected);
        // The layer wrote nothing the base holds
        CHECK(base.layer->digest() == sealed);
    }
}

// Where the programs a test writes are held, none of them on disk
[[nodiscard]] auto program_dir() -> std::filesystem::path {
    return std::filesystem::current_path() / "layered_programs";
}

auto check_layered(std::initializer_list<program_source> programs) -> void {
    mod::overlay_loader                loader;
    std::vector<std::filesystem::path> roots;
    for (const auto& program : programs) {
        REQUIRE(loader.add(program_dir() / program.name, std::string{program.text}));
        roots.emplace_back(program_dir() / program.name);
    }
    check_layered(loader, roots);
}

// The diagnostics of several analyses as one sorted list
[[nodiscard]] auto reported_by(std::initializer_list<gsl::not_null<const analysis*>> analyses)
    -> std::vector<std::string> {
    std::vector<std::string> lines;
    for (const auto each : analyses) {
        const auto more{each->reported()};
        lines.insert(lines.end(), more.begin(), more.end());
    }
    std::ranges::sort(lines);
    return lines;
}

} // namespace

TEST_CASE("A program analyzed over a frozen std layer matches a flat analysis") {
    check_layered({
        {"plain.gh", R"(
            import std;
            pub const version = std.VERSION;
            pub const add = fn(a: i32, b: i32): i32 { return a + b; };
        )"},
        {"mismatch.gh", R"(
            import std;
            pub const bad = fn(): i32 { return "text"; };
            pub const worse = fn(): bool { return std.VERSION; };
            pub const missing = std.no_such_name;
        )"},
        // Std generics instantiated for the program's own types, with impls std's code calls
        {"own_types.gh", R"(
            import std;
            @[derive(std.cmp.Equatable, std.hash.Hashable)] const Point = struct { x: i32, y: i32 };
            const Named = interface { pub const name = fn(&self): []u8; };
            impl Named for Point { pub const name = fn(&self): []u8 { return "point"; }; }
            impl Named for i32 { pub const name = fn(&self): []u8 { return "i32"; }; }
            impl Named for std.ArrayList(Point) {
                pub const name = fn(&self): []u8 { return "points"; };
            }
            const Error = std.mem.AllocError;
            pub const run = fn(allocator: std.mem.Allocator): std.Result(usize, Error) {
                let mut points: std.ArrayList(Point) = .new();
                defer points.deinit(allocator);
                points.push(allocator, .{ .x = 1, .y = 2 })?;
                let n: i32 = 3;
                let same = points.items[0] == Point{ .x = 1, .y = 2 };
                let through: &dyn Named = &points.items[0];
                return points.name().len + n.name().len + through.name().len + @intFromBool(same);
            };
        )"},
        // What an impl gets wrong on a type a parent made
        {"bad_impls.gh", R"(
            import std;
            impl i32 { pub const twice = fn(&self): i32 { return *self * 2; }; }
            impl std.ArrayList(u8) { pub const first = fn(&self): u8 { return self.items[0]; }; }
            impl builtin.ExitCode for i32 { pub const to_exit_code = fn(&self): i32 { return *self; }; }
            const Sized = interface { pub const size = fn(&self): usize; };
            impl Sized for std.ArrayList(u8) {}
            impl Sized for u8 { pub const size = fn(&self): bool { return true; }; }
            pub const run = fn(list: &std.ArrayList(u8)): usize {
                let n: u8 = 1;
                return list.size() + n.size();
            };
        )"},
        // Values std computes at compile time, and reflection over what std declares
        {"comptime.gh", R"(
            import std;
            const limit = std.math.max_int(u8) + 1;
            const fields = @typeInfo(std.ArrayList(u16)).struct.fields.len;
            const info = @typeInfo(@TypeOf(std.math.min));
            pub const table: [limit]u8 = undefined;
            pub const count: usize = fields;
            pub const too_big: u8 = limit;
            comptime { @compileLog(limit, fields); }
        )"},
        // An error inside a std generic's body, reached only for the program's type
        {"std_body.gh", R"(
            import std;
            const Opaque = struct { inner: fn(): void };
            pub const run = fn(a: []Opaque, b: []Opaque): bool {
                return std.mem.eql(Opaque, a, b);
            };
            pub const least = fn(): i32 { return std.math.min(1i32, "two"); };
        )"},
        // Names std also declares, and symbols an outside contract fixes
        {"same_names.gh", R"(
            import std;
            pub const ArrayList = fn(comptime T: type): type { return struct { item: T }; };
            pub const push = fn(list: &mut ArrayList(u8), item: u8): void { list.item = item; };
            pub const version = 3;
            export const exported_once = fn(): i32 { return version; };
            const Option = std.Option(ArrayList(u8));
            pub const none: Option = .none;
        )"},
    });
}

TEST_CASE("A layer over a layer over std matches a flat analysis") {
    mod::overlay_loader loader;
    REQUIRE(loader.add(program_dir() / "shapes.gh", R"(
        import std;
        pub const Area = interface {
            pub const area = fn(&self): u32;
            pub const doubled = fn(&self): u32 { return self.area() * 2; };
        };
        @[derive(std.cmp.Equatable)] pub const Square = struct { side: u32 };
        impl Area for Square { pub const area = fn(&self): u32 { return self.side * self.side; }; }
        pub const Pair = fn(comptime T: type): type {
            return struct {
                first: T,
                second: T,
                pub const swapped = fn(&self): Pair(T) {
                    return .{ .first = self.second, .second = self.first };
                };
            };
        };
        pub const peek = fn(pair: &Pair(u64)): void { _ = pair; };
        pub const total = fn(comptime T: type, shapes: []T): u32 where T: Area {
            let mut sum: u32 = 0;
            for (shapes) |shape| { sum += shape.area(); }
            return sum;
        };
        pub const unused: Pair(Square) = undefined;
        pub const wrong = fn(): u32 { return Square{ .side = 2 }; };
    )"));
    REQUIRE(loader.add(program_dir() / "app.gh", R"(
        import std;
        import "shapes.gh" as shapes;
        const Circle = struct { radius: u32 };
        impl shapes.Area for Circle {
            pub const area = fn(&self): u32 { return 3 * self.radius * self.radius; };
        }
        impl shapes.Area for shapes.Square { pub const area = fn(&self): u32 { return 0; }; }
        pub const run = fn(squares: []shapes.Square, circles: []Circle): u32 {
            let both: shapes.Pair(shapes.Square) = .{ .first = squares[0], .second = squares[1] };
            let twins: shapes.Pair(Circle) = .{ .first = circles[0], .second = circles[1] };
            // A member, a default method and a vtable the library's own code never asked for
            let same: u32 = @intFromBool(both.swapped().first == both.second);
            let wide: shapes.Pair(u64) = .{ .first = 1, .second = 2 };
            let through: &dyn shapes.Area = &squares[0];
            _ = wide.swapped();
            _ = squares[0].doubled() + through.area();
            return shapes.total(shapes.Square, squares) + shapes.total(Circle, circles) +
                   twins.first.radius + same + shapes.total(u32, &.{ 1, 2 });
        };
    )"));

    analysis base{loader, stdx::none};
    base.run(UNWRAP(mod::find_stdlib()), stdx::none);
    base.layer->freeze();
    analysis library{loader, base};
    library.run(program_dir() / "shapes.gh", base);
    library.layer->freeze();
    const auto sealed{std::pair{base.layer->digest(), library.layer->digest()}};
    analysis   app{loader, library};
    app.run(program_dir() / "app.gh", library);

    analysis flat{loader, stdx::none};
    flat.run(program_dir() / "app.gh", stdx::none);
    const auto got{reported_by({&base, &library, &app})};
    const auto expected{flat.reported()};
    INFO("layered:\n" << joined(got));
    INFO("flat:\n" << joined(expected));
    CHECK(got == expected);
    CHECK_FALSE(expected.empty());
    CHECK(std::pair{base.layer->digest(), library.layer->digest()} == sealed);
}

TEST_CASE("Programs analyzed together over a frozen std layer stay apart as they do flat") {
    constexpr std::string_view               PROGRAM{R"(
        import std;
        const Doubles = interface {{ pub const doubled = fn(&self): i32; }};
        impl Doubles for i32 {{ pub const doubled = fn(&self): i32 {{ return *self * {}; }}; }}
        export const shared_name = fn(): i32 {{
            let n: i32 = 2;
            return n.doubled();
        }};
        pub const typo = fn(): bool {{ return {}; }};
    )"};
    mod::overlay_loader                      loader;
    const std::vector<std::filesystem::path> roots{program_dir() / "first.gh",
                                                   program_dir() / "second.gh"};
    REQUIRE(loader.add(roots[0], fmt::format(PROGRAM, 2, 1)));
    REQUIRE(loader.add(roots[1], fmt::format(PROGRAM, 4, 2)));

    analysis base{loader, stdx::none};
    base.run(UNWRAP(mod::find_stdlib()), stdx::none);
    base.layer->freeze();
    analysis layered{loader, base};
    layered.run(roots, base);

    analysis flat{loader, stdx::none};
    flat.run(roots, stdx::none);
    const auto got{reported_by({&base, &layered})};
    const auto expected{flat.reported()};
    INFO("layered:\n" << joined(got));
    INFO("flat:\n" << joined(expected));
    CHECK(got == expected);
    CHECK(expected.size() == 2);
}

TEST_CASE("Freezing std leaves each module's indexed names in order with no repeats") {
    mod::overlay_loader loader;
    analysis            base{loader, stdx::none};
    base.ctx->testing = true;
    base.run(UNWRAP(mod::find_stdlib()), stdx::none);
    // Freezing lays out every frame, analyzing the bodies nothing had, which indexes their names
    base.layer->freeze();

    base.modules->each_module([](const std::filesystem::path& path, const mod::module_t& m) {
        const auto names{m.index.occurrences()};
        const auto out_of_order{std::ranges::adjacent_find(
            names, [](const auto& a, const auto& b) { return !(a.span.start < b.span.start); })};
        INFO(path.generic_string());
        CHECK(out_of_order == names.end());
    });
}

TEST_CASE("A test build's tests over a frozen std layer match a flat analysis") {
    mod::overlay_loader loader;
    REQUIRE(loader.add(program_dir() / "tested.gh", R"(
        import std;
        const half = fn(n: u32): u32 { return n / 2; };
        test "halves" {
            @expect(half(4) == 2);
            let allocator = std.testing.allocator;
            let mut list: std.ArrayList(u32) = .new();
            defer list.deinit(allocator);
            list.push(allocator, half(6))?;
            @expect(list.items.len == 1);
        }
        test "wrong" { @expect(half(4) == "two"); }
    )"));

    analysis base{loader, stdx::none};
    base.ctx->testing = true;
    base.run(UNWRAP(mod::find_stdlib()), stdx::none);
    base.layer->freeze();
    analysis layered{loader, base};
    layered.run(program_dir() / "tested.gh", base);

    analysis flat{loader, stdx::none};
    flat.ctx->testing = true;
    flat.run(program_dir() / "tested.gh", stdx::none);
    const auto got{reported_by({&base, &layered})};
    const auto expected{flat.reported()};
    INFO("layered:\n" << joined(got));
    INFO("flat:\n" << joined(expected));
    CHECK(got == expected);
    CHECK_FALSE(expected.empty());
}

TEST_CASE("A program awaits an `async fn` a frozen std layer made") {
    check_layered({
        {"awaits_std.gh", R"(
            import std;
            const Error = std.io.Error;
            pub const first = async fn(listener: &mut std.net.TcpListener): std.Result(void, Error) {
                let conn = listener.accept().await?;
                _ = conn;
                return .ok;
            };
            pub const bad = fn(): i32 { return "text"; };
        )"},
    });
}

TEST_CASE("The repository's example programs match over a frozen std layer") {
    const auto examples{UNWRAP(mod::find_stdlib()).parent_path().parent_path().parent_path() /
                        "examples"};
    std::vector<std::filesystem::path> roots;
    for (const auto& entry : std::filesystem::directory_iterator{examples}) {
        if (entry.path().extension() == ".gh") { roots.emplace_back(entry.path()); }
    }
    std::ranges::sort(roots);
    REQUIRE_FALSE(roots.empty());
    mod::overlay_loader loader;
    check_layered(loader, roots);
}

TEST_CASE("An analysis records the functions whose bodies ran at compile time") {
    mod::overlay_loader loader;
    const auto          root{program_dir() / "reads.gh"};
    REQUIRE(loader.add(root, R"(
        const compute = fn(): i32 { return helper() + 1; };
        const helper = fn(): i32 { return 6; };
        pub const plain = fn(): i32 { return compute(); };
        pub const limit: i32 = compute();
    )"));
    analysis flat{loader, stdx::none};
    flat.run(root, stdx::none);
    REQUIRE(flat.reported().empty());

    const auto& module{UNWRAP(flat.modules->find_file_module(root))};
    const auto& reads{flat.layer->comptime_read()};
    const auto  found{reads.find(&module)};
    REQUIRE(found != reads.end());
    CHECK(found->second.contains("compute"));
    CHECK(found->second.contains("helper"));
    // Called only at runtime, so its body decides nothing another module can see
    CHECK_FALSE(found->second.contains("plain"));

    // A layer over this one starts from what it read
    flat.layer->freeze();
    const auto other{program_dir() / "over.gh"};
    REQUIRE(loader.add(other, "pub const x: i32 = 1;"));
    analysis over{loader, flat};
    over.run(other, flat);
    CHECK(over.layer->comptime_read().contains(&module));
}

namespace {

constexpr std::string_view REVISED_SHAPES{R"(
pub const Shape = interface {
    const area = fn(&self): i32;
};

pub const Square = struct {
    pub side: i32,

    pub const grown = fn(&self, by: i32): i32 { return self.side + by; };
    pub const twice = fn(&self): i32 { return self.grown(0) + self.grown(0); };
};

impl Shape for Square {
    pub const area = fn(&self): i32 { return self.side * self.side; };
}

const Tally = struct {
    count: i32,

    const added = fn(&self, by: i32): i32 { return self.count + by; };
};

const helper = fn(n: i32): i32 { return n + 1; };

pub const largest = fn(shapes: []Square): i32 {
    let tally = Tally{ .count = 0 };
    let mut best: i32 = tally.added(0);
    for (shapes) |shape| {
        if (shape.area() > best) { best = helper(shape.area()); }
    }
    return best;
};

test "squares" {
    let one = Square{ .side = 1 };
    @assert(one.twice() == 2);
}
)"};

constexpr std::string_view REVISED_MAIN{R"(
import "revised_shapes.gh" as shapes;

pub const run = fn(): i32 {
    let first = shapes.Square{ .side = 2 };
    return first.area() + first.twice();
};
)"};

// `text` with the first `from` replaced by `to`, which must be there
[[nodiscard]] auto with(std::string_view text, std::string_view from, std::string_view to)
    -> std::string {
    const auto at{text.find(from)};
    REQUIRE(at != std::string_view::npos);
    std::string out{text};
    out.replace(at, from.size(), to);
    return out;
}

// `shapes` analyzed over `whole` only where its bodies changed reports what a fresh analysis does
auto check_revised(mod::overlay_loader&         loader,
                   analysis&                    whole,
                   const std::filesystem::path& shapes,
                   const std::filesystem::path& main,
                   const std::string&           text) -> std::vector<std::string> {
    const auto sealed{whole.layer->digest()};
    REQUIRE(loader.add(shapes, text));

    analysis    revision{loader, whole};
    const auto& before{UNWRAP(std::as_const(*whole.modules).find_loaded(shapes))};
    const auto  after{UNWRAP(revision.modules->try_revise_file_module(shapes))};
    const auto  read{whole.layer->comptime_read().find(&before)};
    auto        revised{UNWRAP(sema::revised_bodies(
        before,
        mod::lex_tokens(before.source),
        *after,
        read != whole.layer->comptime_read().end() ? read->second : mod::comptime_read_set{}))};

    sema::layer_input input;
    input.roots.emplace_back(after.get());
    const auto cfg{sema::cfg_context::from(*revision.ctx)};
    input.modules = sema::astgen::lower_reachable(std::vector{after},
                                                  {.cfg = cfg, .modules = *revision.modules});
    REQUIRE(input.modules.size() == 1);
    input.revised.emplace_back(std::move(revised));
    const sema::analyze_options opts{
        .check_all = true, .index = true, .test_all = revision.ctx->testing};
    revision.layer =
        stdx::make_nullable_box<sema::layer>(*revision.ctx, std::move(input), opts, *whole.layer);
    REQUIRE_FALSE(revision.layer->result().misfit);

    analysis fresh{loader, stdx::none};
    fresh.ctx->testing = whole.ctx->testing;
    fresh.run(std::vector{main, shapes}, stdx::none);
    INFO("revised:\n" << joined(revision.reported()));
    INFO("fresh:\n" << joined(fresh.reported()));
    CHECK(revision.reported() == fresh.reported());
    CHECK(whole.layer->digest() == sealed);
    return fresh.reported();
}

} // namespace

TEST_CASE("A module revised inside its function bodies is analyzed again only there") {
    mod::overlay_loader loader;
    const auto          shapes{program_dir() / "revised_shapes.gh"};
    const auto          main{program_dir() / "revised_main.gh"};
    REQUIRE(loader.add(shapes, std::string{REVISED_SHAPES}));
    REQUIRE(loader.add(main, std::string{REVISED_MAIN}));

    analysis whole{loader, stdx::none};
    whole.run(std::vector{main, shapes}, stdx::none);
    REQUIRE(whole.reported().empty());
    whole.layer->freeze();

    SECTION("a body that still checks reports nothing") {
        check_revised(loader,
                      whole,
                      shapes,
                      main,
                      with(REVISED_SHAPES, "return n + 1;", "let more = n + 2;\n    return more;"));
    }
    SECTION("an error in a function's body is reported where it is now") {
        check_revised(loader,
                      whole,
                      shapes,
                      main,
                      with(REVISED_SHAPES, "return n + 1;", "\n\n    return n + true;"));
    }
    SECTION("a method reads its type's fields and sibling methods") {
        check_revised(loader,
                      whole,
                      shapes,
                      main,
                      with(REVISED_SHAPES,
                           "return self.grown(0) + self.grown(0);",
                           "return self.grown(self.side) + self.missing;"));
    }
    SECTION("an impl's method reads the type it is for") {
        check_revised(loader,
                      whole,
                      shapes,
                      main,
                      with(REVISED_SHAPES, "return self.side * self.side;", "return self.sides;"));
    }
    SECTION("comments written around a changed body move what follows") {
        check_revised(
            loader,
            whole,
            shapes,
            main,
            with(with(REVISED_SHAPES, "return n + 1;", "// adds\n    return n + helper.missing;"),
                 "const helper",
                 "// helps\n\nconst helper"));
    }
    SECTION("a body names what its own module declares without pub") {
        for (const std::string_view body : {
                 "let t = Tally{ .count = n };\n    return t.count;",
                 "let t: Tally = .{ .count = n };\n    return t.added(1);",
                 "let t = Tally{ .count = n };\n    let .{ .count = |c| } = t;\n    return c;",
                 "let s = Square{ .side = n };\n"
                 "    let shape: &dyn Shape = &s;\n    return shape.area();",
             }) {
            INFO(body);
            CHECK(check_revised(
                      loader, whole, shapes, main, with(REVISED_SHAPES, "return n + 1;", body))
                      .empty());
        }
    }
    SECTION("a body can't name what another module declares without pub") {
        for (const std::string_view body : {
                 "return shapes.helper(1);",
                 "let s: &dyn shapes.Shape = &first;\n    return s.area();",
             }) {
            INFO(body);
            CHECK_FALSE(
                check_revised(loader,
                              whole,
                              main,
                              shapes,
                              with(REVISED_MAIN, "return first.area() + first.twice();", body))
                    .empty());
        }
    }
    SECTION("a body naming a type declared inside it") {
        check_revised(loader,
                      whole,
                      shapes,
                      main,
                      with(REVISED_SHAPES,
                           "return n + 1;",
                           "const Pair = struct { a: i32, b: i32 };\n"
                           "    let pair = Pair{ .a = n, .b = 1 };\n    return pair.a + pair.c;"));
    }
}

TEST_CASE("A test revised inside its body is checked again in a test build") {
    mod::overlay_loader loader;
    const auto          shapes{program_dir() / "revised_test_shapes.gh"};
    const auto          main{program_dir() / "revised_test_main.gh"};
    REQUIRE(loader.add(shapes, std::string{REVISED_SHAPES}));
    REQUIRE(loader.add(main, with(REVISED_MAIN, "revised_shapes.gh", "revised_test_shapes.gh")));

    analysis whole{loader, stdx::none};
    whole.ctx->testing = true;
    whole.run(std::vector{main, shapes}, stdx::none);
    REQUIRE(whole.reported().empty());
    whole.layer->freeze();

    SECTION("a test's body is checked again") {
        CHECK_FALSE(
            check_revised(
                loader,
                whole,
                shapes,
                main,
                with(REVISED_SHAPES, "@assert(one.twice() == 2);", "@assert(one.thrice());"))
                .empty());
    }
    SECTION("a test's body is checked for undefined reads again") {
        CHECK_FALSE(check_revised(loader,
                                  whole,
                                  shapes,
                                  main,
                                  with(REVISED_SHAPES,
                                       "@assert(one.twice() == 2);",
                                       "let x: i32 = undefined; @assert(one.twice() == x);"))
                        .empty());
    }
}

TEST_CASE("A body revised around the functions written inside it makes them again") {
    constexpr std::string_view WALKER{R"(
pub const Walker = struct {
    pub at: i32,

    pub const step = fn(&mut self, by: i32, times: i32): void {
        let doubled = fn(n: i32): i32 { return n * 2; };
        let offset = fn(n: i32): i32 { return n + by; };
        self.at += doubled(by) * times + offset(1);
    };
};

pub const sum = fn(n: i32): i32 {
    let add = fn(a: i32, b: i32, c: i32): i32 { return a + b + c; };
    return add(n, n, n);
};

test "walker" {
    let twice = fn(n: i32): i32 { return n * 2; };
    @assert(twice(1) == 2);
}
)"};
    constexpr std::string_view MAIN{R"(
import "revised_walker.gh" as walker;

pub const run = fn(): i32 {
    let mut w = walker.Walker{ .at = 0 };
    w.step(1, 2);
    return w.at + walker.sum(1);
};
)"};
    mod::overlay_loader        loader;
    const auto                 walker{program_dir() / "revised_walker.gh"};
    const auto                 main{program_dir() / "revised_walker_main.gh"};
    REQUIRE(loader.add(walker, std::string{WALKER}));
    REQUIRE(loader.add(main, std::string{MAIN}));

    analysis whole{loader, stdx::none};
    whole.ctx->testing = true;
    whole.run(std::vector{main, walker}, stdx::none);
    REQUIRE(whole.reported().empty());
    whole.layer->freeze();

    const auto revised{[&](std::string_view from, std::string_view to) {
        return check_revised(loader, whole, walker, main, with(WALKER, from, to));
    }};
    SECTION("a statement beside a function taking fewer parameters than the body's own") {
        CHECK(revised("self.at += doubled(by)", "// stepped\n        self.at += doubled(by)")
                  .empty());

        // A call of one is reported by the name it is bound to, which no analysis numbers
        for (const std::string_view name : {"doubled", "offset"}) {
            const auto call{fmt::format("{}(true)", name)};
            const auto reported{revised(name == "doubled" ? "doubled(by)" : "offset(1)", call)};
            REQUIRE(reported.size() == 1);
            CHECK(reported.front().contains(fmt::format("in call to '{}'", name)));
        }
    }
    SECTION("a statement beside a function taking more parameters than the body's own") {
        CHECK(revised("return add(n, n, n);", "return add(n, 2, n);").empty());
        CHECK_FALSE(revised("return add(n, n, n);", "return add(n, n);").empty());
    }
    SECTION("a function written inside the body is checked where it is now") {
        CHECK_FALSE(revised("return n * 2; };\n        let offset",
                            "return n * true; };\n        let offset")
                        .empty());
        CHECK_FALSE(revised("return n + by;", "return n + by + times.missing;").empty());
        CHECK(revised("let doubled = fn(n: i32): i32 { return n * 2; };",
                      "let doubled = fn(n: i32, m: i32): i32 { return n * m; };\n"
                      "        _ = doubled(1, 2);")
                  .size() == 1);
    }
    SECTION("a test's body with a function written inside it") {
        CHECK(revised("@assert(twice(1) == 2);", "@assert(twice(2) == 4);").empty());
        CHECK_FALSE(revised("@assert(twice(1) == 2);", "@assert(twice(true) == 2);").empty());
    }
}

TEST_CASE("A change outside the bodies the interface leaves out is no body revision") {
    mod::overlay_loader loader;
    const auto          shapes{program_dir() / "unrevised_shapes.gh"};
    REQUIRE(loader.add(shapes, std::string{REVISED_SHAPES}));
    analysis whole{loader, stdx::none};
    whole.run(shapes, stdx::none);
    whole.layer->freeze();
    const auto& before{UNWRAP(std::as_const(*whole.modules).find_loaded(shapes))};

    const auto revised{[&](const std::string& text) {
        REQUIRE(loader.add(shapes, text));
        analysis   next{loader, whole};
        const auto after{UNWRAP(next.modules->try_revise_file_module(shapes))};
        // How many bodies changed, when nothing else did
        return sema::revised_bodies(before, mod::lex_tokens(before.source), *after, {})
            .transform([](const auto& revision) { return revision.bodies.size(); });
    }};
    CHECK(revised(with(REVISED_SHAPES, "return n + 1;", "return n + 2;")) == 1UZ);
    CHECK_FALSE(revised(with(REVISED_SHAPES, "fn(n: i32): i32", "fn(n: i64): i64")));
    CHECK_FALSE(revised(with(REVISED_SHAPES, "const helper", "const other = 1;\nconst helper")));

    SECTION("comments and spacing change no body") {
        CHECK(revised(std::string{REVISED_SHAPES}) == 0UZ);
        CHECK(revised(with(REVISED_SHAPES, "pub side: i32,", "pub side: i32, // wide")) == 0UZ);
        CHECK(revised(with(REVISED_SHAPES, "return n + 1;", "return n  +  1;")) == 0UZ);
        CHECK(revised(with(REVISED_SHAPES, "return best;", "return best; // most")) == 0UZ);
        CHECK(revised(with(REVISED_SHAPES, "const helper", "\n\n// helps\nconst helper")) == 0UZ);
    }
}

TEST_CASE("Types that name themselves and capturing interfaces match over a frozen layer") {
    mod::overlay_loader loader;
    const auto          links{program_dir() / "links.gh"};
    const auto          main{program_dir() / "links_main.gh"};
    const std::string   source{R"(
pub const Sized = fn(comptime n: i32): type {
    return interface { pub const size = fn(&self): i32 { return n; }; };
};
pub const List = fn(comptime T: type): type {
    const Link = struct {
        value: T,
        next: ^Link,
        pub const same = fn(&self, o: &Link): bool { return self.value == o.value; };
    };
    return Link;
};
pub const local = fn(): i32 {
    const N: i32 = 3;
    const I = interface { pub const more = fn(&self): i32 { return N; }; };
    @[derive(I)] const P = struct { pub const own = fn(p: &P): i32 { return p.more(); }; };
    return P.own(&P{});
};
pub const SizedOne = Sized(1);
@[derive(SizedOne)] pub const One = struct {};
pub const used = fn(l: &List(i32)): bool { return l.same(l); };
)"};
    REQUIRE(loader.add(links, source));
    REQUIRE(loader.add(main, R"(
import "links.gh" as links;
@[derive(links.Sized(2))] const Two = struct {};
pub const run = fn(a: &links.List(i32), b: &links.List(u8)): i32 {
    let through: &dyn links.SizedOne = &links.One{};
    let same: i32 = @intFromBool(a.same(a)) + @intFromBool(b.same(b));
    return same + through.size() + links.local() + (Two{}).missing();
};
)"));

    SECTION("used from the layer above") {
        analysis base{loader, stdx::none};
        base.run(links, stdx::none);
        base.layer->freeze();
        analysis app{loader, base};
        app.run(main, base);
        analysis flat{loader, stdx::none};
        flat.run(main, stdx::none);
        REQUIRE(flat.reported().size() == 1);
        CHECK(reported_by({&base, &app}) == flat.reported());
    }
    SECTION("revised in place") {
        analysis whole{loader, stdx::none};
        whole.run(std::vector{links}, stdx::none);
        REQUIRE(whole.reported().empty());
        whole.layer->freeze();
        for (const auto& [from, to] :
             std::initializer_list<std::pair<std::string_view, std::string_view>>{
                 {"return P.own(&P{});", "return P.own(&P{}) + 1;"},
                 {"return p.more();", "let q: &P = p;\n return q.more() + true;"},
                 {"return l.same(l);", "return l.next.same(l) and l.same(true);"}}) {
            DISCARD(check_revised(loader, whole, links, links, with(source, from, to)));
        }
    }
}

} // namespace ghoti::tests
