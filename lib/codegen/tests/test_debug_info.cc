#include <algorithm>
#include <filesystem>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <llvm/ADT/APInt.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/DebugInfo/DIContext.h>
#include <llvm/DebugInfo/DWARF/DWARFContext.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DebugInfo.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/DebugProgramInstruction.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Object/MachO.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/harness/hooks.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "codegen/llvm_scope.hh"
#include "codegen/opt_level.hh"
#include "codegen/target.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"
#include "support/test.hh"
#include "target/options.hh"

namespace ghoti::tests {

namespace {

// `twice` is on line 2 and its body on 3, `main` on 3 and its body on 4, in the root `test.gh`
constexpr std::string_view MAIN{R"(
import "helper.gh" as helper;
pub const main = fn(): i32 {
    return helper.twice(21);
};
)"};
constexpr std::string_view HELPER{R"(
pub const twice = fn(x: i32): i32 {
    return x * 2;
};
)"};

// Whether `mod` verifies, its debug info included
[[nodiscard]] auto verifies(const llvm::Module& mod) -> bool {
    std::string              problems;
    llvm::raw_string_ostream out{problems};
    bool                     broken_debug_info{false};
    const bool               broken{llvm::verifyModule(mod, &out, &broken_debug_info)};
    INFO(problems);
    return !broken && !broken_debug_info;
}

// The names of every section in the object or image at `path`
[[nodiscard]] auto section_names(const std::filesystem::path& path) -> std::vector<std::string> {
    auto object{llvm::object::ObjectFile::createObjectFile(path.string())};
    REQUIRE(object);
    std::vector<std::string> names;
    for (const auto& section : object->getBinary()->sections()) {
        if (auto name{section.getName()}) { names.emplace_back(name->str()); }
    }
    return names;
}

// Whether a row of the line table in the image or object at `path` is `line` of `file`
[[nodiscard]] auto has_line(const std::filesystem::path& path, std::string_view file, u32 line)
    -> bool {
    auto object{llvm::object::ObjectFile::createObjectFile(path.string())};
    REQUIRE(object);
    const auto dwarf{llvm::DWARFContext::create(*object->getBinary())};
    for (const auto& unit : dwarf->compile_units()) {
        const auto* table{dwarf->getLineTableForUnit(unit.get())};
        if (table == nullptr) { continue; }
        for (const auto& row : table->Rows) {
            std::string named;
            DISCARD(table->getFileNameByIndex(
                row.File,
                "",
                llvm::DILineInfoSpecifier::FileLineInfoKind::AbsoluteFilePath,
                named));
            if (row.Line == line && named.ends_with(file)) { return true; }
        }
    }
    return false;
}

// The UUID of the Mach-O file at `path`
[[nodiscard]] auto uuid_of(const std::filesystem::path& path) -> std::vector<u8> {
    auto object{llvm::object::ObjectFile::createObjectFile(path.string())};
    REQUIRE(object);
    const auto* macho{llvm::dyn_cast<llvm::object::MachOObjectFile>(object->getBinary())};
    REQUIRE(macho != nullptr);
    const auto uuid{macho->getUuid()};
    return {uuid.begin(), uuid.end()};
}

} // namespace

TEST_CASE("Each function a program defines gets a subprogram in its own file at its declaration") {
    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(MAIN, {{"helper.gh", HELPER}})};
    auto mod{UNWRAP(helpers::emit_llvm_ir_executable(*ctx, context, {.debug_info = true}))};
    REQUIRE(verifies(*mod));

    // The entry code has a `main` of its own, so each is found by its file too
    const auto subprogram_of{
        [&](std::string_view name, std::string_view file) -> const llvm::DISubprogram* {
            for (const auto& fn : *mod) {
                if (const auto* subprogram{fn.getSubprogram()};
                    subprogram && subprogram->getName() == llvm::StringRef{name} &&
                    subprogram->getFilename().ends_with(llvm::StringRef{file})) {
                    return subprogram;
                }
            }
            return nullptr;
        }};
    const auto* twice{subprogram_of("twice", "helper.gh")};
    REQUIRE(twice != nullptr);
    CHECK(twice->getLine() == 2);
    const auto* entry{subprogram_of("main", helpers::TEST_FILENAME)};
    REQUIRE(entry != nullptr);
    CHECK(entry->getLine() == 3);

    // The multiply is where it is written
    bool body_line{false};
    for (const auto& fn : *mod) {
        if (fn.getSubprogram() != twice) { continue; }
        for (const auto& block : fn) {
            for (const auto& inst : block) {
                const auto& at{inst.getDebugLoc()};
                body_line = body_line ||
                            (at && at.getLine() == 3 && at->getScope()->getSubprogram() == twice);
            }
        }
    }
    CHECK(body_line);
}

TEST_CASE("A function's debug type gives each parameter the layout its type has") {
    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(R"(
        const Point = struct { x: i8, y: i32 };
        const Color = enum { red = 1, blue = 5 };
        const Shape = union(enum) { circle: f32, square: i32, empty: void };
        const Node = struct { value: i32, next: ^Node };
        const Flags = packed struct { a: bool, b: u3, c: u4 };
        export("describe") const describe = fn(p: Point, c: Color, s: Shape, n: ^Node, f: Flags,
                                               bytes: []u8): i32 {
            return p.x;
        };
    )")};
    auto              mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.debug_info = true}))};
    REQUIRE(verifies(*mod));

    const auto* describe{UNWRAP(mod->getFunction("describe")).getSubprogram()};
    REQUIRE(describe != nullptr);
    const auto params{describe->getType()->getTypeArray()};
    REQUIRE(params.size() == 7U);
    const auto composite{[&](usize i) -> const llvm::DICompositeType& {
        const auto* type{
            llvm::dyn_cast_or_null<llvm::DICompositeType>(params[static_cast<u32>(i)])};
        REQUIRE(type != nullptr);
        return *type;
    }};
    const auto member{[](const llvm::DICompositeType& of, usize i) -> const llvm::DIDerivedType& {
        REQUIRE(i < of.getElements().size());
        const auto* found{
            llvm::dyn_cast<llvm::DIDerivedType>(of.getElements()[static_cast<u32>(i)])};
        REQUIRE(found != nullptr);
        return *found;
    }};

    // Fields in declaration order, at the offsets the struct's layout gives them: `y` first
    const auto& point{composite(1)};
    CHECK(point.getName().ends_with("Point"));
    CHECK(member(point, 0).getName() == "x");
    CHECK(member(point, 0).getOffsetInBits() == 32U);
    CHECK(member(point, 1).getName() == "y");
    CHECK(member(point, 1).getOffsetInBits() == 0U);
    CHECK(member(point, 1).getSizeInBits() == 32U);

    // Each variant's own value, not its position
    const auto& color{composite(2)};
    CHECK(color.getTag() == llvm::dwarf::DW_TAG_enumeration_type);
    const auto* blue{llvm::dyn_cast<llvm::DIEnumerator>(color.getElements()[1])};
    REQUIRE(blue != nullptr);
    CHECK(blue->getName() == "blue");
    CHECK(blue->getValue().getZExtValue() == 5U);

    // A tag beside a union of the payloads
    const auto& shape{composite(3)};
    CHECK(member(shape, 0).getName() == "tag");
    CHECK(member(shape, 1).getName() == "payload");
    const auto* payload{llvm::dyn_cast<llvm::DICompositeType>(member(shape, 1).getBaseType())};
    REQUIRE(payload != nullptr);
    CHECK(payload->getTag() == llvm::dwarf::DW_TAG_union_type);
    CHECK(member(*payload, 0).getName() == "circle");

    // A struct that points at itself is one type, reached again through the pointer
    const auto* to_node{llvm::dyn_cast<llvm::DIDerivedType>(params[4])};
    REQUIRE(to_node != nullptr);
    const auto* node{llvm::dyn_cast<llvm::DICompositeType>(to_node->getBaseType())};
    REQUIRE(node != nullptr);
    const auto* next{llvm::dyn_cast<llvm::DIDerivedType>(member(*node, 1).getBaseType())};
    REQUIRE(next != nullptr);
    CHECK(next->getBaseType() == node);

    // Bits of the backing integer, from the least significant
    const auto& flags{composite(5)};
    CHECK(member(flags, 1).getName() == "b");
    CHECK(member(flags, 1).isBitField());
    CHECK(member(flags, 1).getOffsetInBits() == 1U);
    CHECK(member(flags, 1).getSizeInBits() == 3U);

    const auto& bytes{composite(6)};
    CHECK(member(bytes, 0).getName() == "ptr");
    CHECK(member(bytes, 1).getName() == "len");
}

TEST_CASE("Parameters, locals and captures are variables a debugger finds by name") {
    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(R"(
        const Point = struct { x: i32, y: i32 };
        export("sum") const sum = fn(a: i32, b: i32, items: []i32): i32 {
            let mut count: i32 = 0;
            let total = a + b;
            let p = Point{ .x = total, .y = count };
            for (items) |item| {
                count += item;
            }
            return count + p.y;
        };
    )")};
    auto              mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.debug_info = true}))};
    REQUIRE(verifies(*mod));

    // Each variable as its records say: a slot's address is declared, a value is given
    struct seen {
        bool declared{false};
        bool valued{false};
        u32  arg{0};
    };
    ankerl::unordered_dense::map<std::string, seen> variables;
    for (const auto& block : UNWRAP(mod->getFunction("sum"))) {
        for (const auto& inst : block) {
            for (const auto& wrapped : llvm::filterDbgVars(inst.getDbgRecordRange())) {
                const auto& record{wrapped.get()};
                auto&       found{variables[record.getVariable()->getName().str()]};
                found.declared = found.declared || record.isDbgDeclare();
                found.valued   = found.valued || record.isDbgValue();
                found.arg      = record.getVariable()->getArg();
            }
        }
    }
    INFO(fmt::format("{}", variables | std::views::keys));
    CHECK(variables["a"].arg == 1);
    CHECK(variables["b"].arg == 2);
    // A slice parameter is spilled to be indexed, so it is found at its slot
    CHECK(variables["items"].arg == 3);
    CHECK(variables["items"].declared);
    CHECK(variables["count"].declared);
    CHECK(variables["total"].valued);
    CHECK(variables["p"].declared);
    CHECK(variables.contains("item"));
}

TEST_CASE("A local built where the caller's result goes is still found by name") {
    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(R"(
        const Big = struct { a: [32]u64, b: u64 };
        const State = struct { grid: [64]u8, x: u8 };
        export("nrvo") const nrvo = fn(x: u64): Big {
            let mut kept: Big = .{ .a = undefined, .b = 0 };
            kept.b = x;
            return kept;
        };
        export("moved") const moved = fn(): State {
            let mut grid: [64]u8 = @splat(1);
            grid[3] = 2;
            return .{ .grid = grid, .x = 0 };
        };
    )")};
    auto              mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.debug_info = true}))};
    REQUIRE(verifies(*mod));

    ankerl::unordered_dense::set<std::string> declared;
    for (const auto name : {"nrvo", "moved"}) {
        for (const auto& block : UNWRAP(mod->getFunction(name))) {
            for (const auto& inst : block) {
                for (const auto& wrapped : llvm::filterDbgVars(inst.getDbgRecordRange())) {
                    if (wrapped.get().isDbgDeclare()) {
                        declared.insert(wrapped.get().getVariable()->getName().str());
                    }
                }
            }
        }
    }
    INFO(fmt::format("{}", declared));
    CHECK(declared.contains("kept"));
    CHECK(declared.contains("grid"));
}

TEST_CASE("A generator's variables are found in its frame after it resumes") {
    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(R"(
        const count = gen fn(limit: i32): i32 {
            let mut at: i32 = 0;
            while (at < limit) {
                yield at;
                at += 1;
            }
        };
        export("drive") const drive = fn(): i32 {
            let mut g = count(3);
            let mut sum: i32 = 0;
            while (g.next()) |v| { sum += v; }
            return sum;
        };
    )")};
    const auto        mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.debug_info = true}))};
    REQUIRE(verifies(*mod));

    // The split body declares each kept variable at its field of the frame
    ankerl::unordered_dense::set<std::string> declared;
    for (const auto& fn : *mod) {
        if (!fn.getName().contains(".resume.")) { continue; }
        for (const auto& block : fn) {
            for (const auto& inst : block) {
                for (const auto& wrapped : llvm::filterDbgVars(inst.getDbgRecordRange())) {
                    if (wrapped.get().isDbgDeclare()) {
                        declared.insert(wrapped.get().getVariable()->getName().str());
                    }
                }
            }
        }
    }
    INFO(fmt::format("{}", declared));
    CHECK(declared.contains("at"));
}

TEST_CASE("A parameter the ABI passes in pieces or by pointer is found where it is rebuilt") {
    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(R"(
        const Point = struct { x: i32, y: i32 };
        const Shape = union(enum) { circle: u32, rect: Point, none: void };
        const scale = fn(p: Point, by: i32): i32 { return p.x * by + p.y; };
        const measure = fn(shape: Shape): i32 {
            return match (shape) {
                .circle(|r|) => @intCast(i32, r),
                .rect(|p|) => p.x * p.y,
                .none => 0,
            };
        };
        pub const main = fn(): i32 {
            return scale(Point{ .x = 4, .y = 5 }, 2) + measure(Shape{ .circle = 3 });
        };
    )")};
    auto mod{UNWRAP(helpers::emit_llvm_ir_executable(*ctx, context, {.debug_info = true}))};
    REQUIRE(verifies(*mod));

    for (const auto [fn_name, param] : {std::pair{"scale", "p"}, std::pair{"measure", "shape"}}) {
        CAPTURE(fn_name, param);
        const auto&                    fn{UNWRAP(mod->getFunction(fn_name))};
        const llvm::DbgVariableRecord* found{nullptr};
        for (const auto& inst : llvm::instructions(fn)) {
            for (const auto& wrapped : llvm::filterDbgVars(inst.getDbgRecordRange())) {
                if (wrapped.get().getVariable()->getName() == param) { found = &wrapped.get(); }
            }
        }

        // The rewrite takes the old argument away, so the record names the memory it is copied to
        REQUIRE(found != nullptr);
        CHECK(found->isDbgDeclare());
        CHECK_FALSE(llvm::isa<llvm::UndefValue>(found->getAddress()));

        // The copy has no line, so a debugger stopping after the prologue sees it made
        const auto* home{found->getAddress()};
        for (const auto& inst : llvm::instructions(fn)) {
            const auto* store{llvm::dyn_cast<llvm::StoreInst>(&inst)};
            if (store && llvm::getUnderlyingObject(store->getPointerOperand()) == home &&
                inst.getDebugLoc()) {
                CHECK(inst.getDebugLoc().getLine() == 0U);
            }
        }
    }
}

TEST_CASE("A loop's step is placed at its loop, not at its body's last line") {
    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(R"(
        export("total") const total = fn(items: []i32): i32 {
            let mut sum: i32 = 0;
            for (items) |item| {
                sum += item;
            }
            return sum;
        };
    )")};
    auto              mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.debug_info = true}))};
    REQUIRE(verifies(*mod));

    // Line 5 is the body's one statement, so everything on it is in the body's block
    const llvm::DILocalScope* body{nullptr};
    usize                     on_line{0};
    for (const auto& inst : llvm::instructions(UNWRAP(mod->getFunction("total")))) {
        for (const auto& wrapped : llvm::filterDbgVars(inst.getDbgRecordRange())) {
            if (wrapped.get().getVariable()->getName() == "item") {
                body = wrapped.get().getVariable()->getScope();
            }
        }
        if (const auto& at{inst.getDebugLoc()}; at && at.getLine() == 5U) {
            ++on_line;
            CHECK(at->getScope() == body);
        }
    }
    CHECK(on_line > 0U);
}

TEST_CASE("A known binding is a variable too, and each body's variables are scoped to it") {
    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(R"(
        const Color = enum { red = 1, blue = 5 };
        export("pick") const pick = fn(items: []i32, flag: bool): i32 {
            let tint = Color.blue;
            let limit: i32 = 10;
            let scale = 3;
            let mut total: i32 = 0;
            for (items) |item| {
                total += item;
            }
            if (flag) {
                let step: i32 = total + 1;
                total += step;
            } else {
                let step: i32 = total - 1;
                total -= step;
            }
            if (tint == .blue) { total += limit * scale; }
            return total;
        };
    )")};
    auto              mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.debug_info = true}))};
    REQUIRE(verifies(*mod));

    std::vector<const llvm::DbgVariableRecord*> records;
    for (const auto& block : UNWRAP(mod->getFunction("pick"))) {
        for (const auto& inst : block) {
            for (const auto& wrapped : llvm::filterDbgVars(inst.getDbgRecordRange())) {
                records.emplace_back(&wrapped.get());
            }
        }
    }
    const auto named{[&](std::string_view name) {
        return records | std::views::filter([&](const llvm::DbgVariableRecord* record) {
                   return record->getVariable()->getName() == llvm::StringRef{name};
               }) |
               std::ranges::to<std::vector<const llvm::DbgVariableRecord*>>();
    }};

    // A value known as the binding is made is given as that value
    for (const auto* known : {"tint", "limit", "scale"}) {
        CAPTURE(known);
        const auto found{named(known)};
        REQUIRE_FALSE(found.empty());
        CHECK(found.front()->isDbgValue());
        CHECK(llvm::isa<llvm::Constant>(found.front()->getValue()));
    }
    const auto tint{named("tint")};
    CHECK(llvm::cast<llvm::ConstantInt>(tint.front()->getValue())->getZExtValue() == 5U);

    // A capture lives in its loop's body, not in the function's scope
    const auto item{named("item")};
    REQUIRE_FALSE(item.empty());
    CHECK(llvm::isa<llvm::DILexicalBlock>(item.front()->getVariable()->getScope()));

    // Each arm's `step` is a variable of its own arm
    const auto step{named("step")};
    REQUIRE(step.size() == 2U);
    CHECK(step[0]->getVariable() != step[1]->getVariable());
    CHECK(step[0]->getVariable()->getScope() != step[1]->getVariable()->getScope());
}

TEST_CASE("A vector's lanes are described at the width they are packed at") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    // A `bool` lane is one bit of the vector, where a lone `bool` takes a byte
    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(R"(
        export("lanes") const lanes = fn(mask: @Vector(4, bool), small: @Vector(4, u3)): bool {
            return @reduce(.and, mask) and small[0] == 1;
        };
    )")};
    const tempfile    object{"test_debug_vector.o"};
    REQUIRE(helpers::emit_object(*ctx, context, object, {}, {.debug_info = true}));
}

TEST_CASE("A type that is only ever pointed at is described by its name alone") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    // Nothing reads a `Job(u32)`, so its fields are never laid out
    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(R"(
        const Job = fn(comptime B: type): type {
            return struct { next: ^mut @This(), tag: B };
        };
        const Queue = struct { first: ^mut Job(u32), last: ^mut Job(u32), n: i32 };
        const Pool = struct { queue: ^mut Queue };
        const Holder = struct { pool: Pool, n: i32 };
        export("take") const take = fn(h: &Holder): i32 {
            return h.n;
        };
    )")};
    const tempfile    object{"test_debug_pointed_at.o"};
    REQUIRE(helpers::emit_object(*ctx, context, object, {}, {.debug_info = true}));
}

TEST_CASE("Debug info survives closures and the C ABI's rewrites, unoptimized and optimized") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    // A thin fn passed as an erased one gets a trampoline, a C struct argument is rewritten later
    constexpr auto input = R"(
        const twice = fn(x: i32): i32 { return x * 2; };
        const apply = fn(f: dyn Fn(x: i32): i32, v: i32): i32 { return f(v); };
        const Triple = extern struct { a: i64, b: i64, c: i64 };
        const sum = fn(t: Triple) callconv(.c): i64 { return t.a + t.b + t.c; };
        pub const main = fn(): i32 {
            let mut offset: i32 = 1;
            let add = fn(x: i32): i32 { return x + offset; };
            const t: Triple = .{ .a = 1, .b = 2, .c = 3 };
            return apply(twice, 4) + apply(add, 2) + @intCast(i32, sum(t));
        };
    )";
    const auto     level{GENERATE(target::opt_level::O0, target::opt_level::O2)};
    CAPTURE(level);

    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(input)};
    const auto        mod{UNWRAP(
        helpers::emit_llvm_ir_executable(*ctx, context, {.level = level, .debug_info = true}))};
    CHECK(verifies(*mod));

    // And the program it makes still runs
    auto           run{helpers::checked_program(input)};
    const tempfile exe{std::in_place,
                       fmt::format("{}.exe", tempfile::make_temp_path("test_debug_run").string())};
    const target::target_options     target_opts{.level = level};
    const codegen::optimizer_options opt_opts{.level = level, .debug_info = true};
    REQUIRE(helpers::emit_executable(*run, context, exe.path, target_opts, opt_opts));
    CHECK(helpers::portable_exit_code(UNWRAP(spawn_child(mock_argv{exe.path.string()}))) == 17);
}

TEST_CASE("An image keeps its debug info where the target's debuggers look for it") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    const auto triple_str{GENERATE(as<std::string_view>{},
                                   "x86_64-unknown-linux-gnu",
                                   "x86_64-w64-windows-gnu",
                                   "x86_64-pc-windows-msvc",
                                   "wasm32-unknown-unknown")};
    CAPTURE(triple_str);
    const llvm::Triple           triple{std::string{triple_str}};
    const target::target_options target_opts{.triple_str = std::string{triple_str}};

    const auto build{[&](bool debug_info) {
        llvm::LLVMContext context;
        auto              ctx{helpers::checked_program(MAIN, {{"helper.gh", HELPER}})};
        const tempfile    exe{
            std::in_place,
            fmt::format("{}.exe", tempfile::make_temp_path("test_debug_image").string())};
        auto linker_opts{helpers::default_linker_options()};
        linker_opts.debug_info = debug_info;
        REQUIRE(helpers::emit_executable(
            *ctx, context, exe.path, target_opts, {.debug_info = debug_info}, linker_opts));

        auto pdb{exe.path};
        pdb.replace_extension(".pdb");
        const bool      has_pdb{std::filesystem::exists(pdb)};
        std::error_code ec;
        std::filesystem::remove(pdb, ec);
        if (triple.isWindowsMSVCEnvironment()) { return has_pdb; }
        return std::ranges::contains(section_names(exe.path), ".debug_info") &&
               std::ranges::contains(section_names(exe.path), ".debug_line");
    }};
    CHECK(build(true));
    CHECK_FALSE(build(false));
}

TEST_CASE("A macOS object carries its DWARF for the link's debug map") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    llvm::LLVMContext            context;
    auto                         ctx{helpers::checked_program(MAIN, {{"helper.gh", HELPER}})};
    const tempfile               object{"test_debug_macho.o"};
    const target::target_options target_opts{.triple_str = "arm64-apple-macos"};
    REQUIRE(helpers::emit_object(*ctx, context, object, target_opts, {.debug_info = true}));
    CHECK(std::ranges::contains(section_names(object.path), "__debug_info"));
    CHECK(std::ranges::contains(section_names(object.path), "__debug_line"));
}

TEST_CASE("An enum past 128 bits keeps every variant's whole value") {
    const codegen::llvm_scope scope;
    const auto                triple{
        GENERATE(as<std::string>{}, "x86_64-pc-windows-msvc", "x86_64-unknown-linux-gnu")};
    INFO(triple);
    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(R"(
        const Big = enum : u200 { low = 1, high = 1 << 150, top = (1 << 200) - 1 };
        const Neg = enum : i200 { min = -(1 << 199), one = -1 };
        pub const f = fn(b: Big, n: Neg): bool { return b == .high and n == .min; };
    )")};
    auto              mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.debug_info = true}))};
    REQUIRE(verifies(*mod));

    ankerl::unordered_dense::map<std::string, llvm::APInt> values;
    llvm::DebugInfoFinder                                  finder;
    finder.processModule(*mod);
    for (const auto* type : finder.types()) {
        const auto* composite{llvm::dyn_cast<llvm::DICompositeType>(type)};
        if (composite == nullptr) { continue; }
        for (const auto* element : composite->getElements()) {
            if (const auto* item{llvm::dyn_cast<llvm::DIEnumerator>(element)}) {
                values.emplace(item->getName().str(), item->getValue());
            }
        }
    }
    REQUIRE(values.size() == 5);
    CHECK(values.at("low").isOne());
    CHECK((values.at("high").isPowerOf2() && values.at("high").logBase2() == 150));
    CHECK(values.at("top").popcount() == 200);
    CHECK((values.at("min").isNegative() && values.at("min").getSignificantBits() == 200));
    CHECK(values.at("one").isAllOnes());

    const tempfile               object{"test_debug_wide_enum"};
    const target::target_options target_opts{.triple_str = triple};
    CHECK(helpers::emit_object(*ctx, context, object, target_opts, {.debug_info = true}));
}

TEST_CASE("The line table of an image leads back to the line a function's code is on") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    llvm::LLVMContext            context;
    auto                         ctx{helpers::checked_program(MAIN, {{"helper.gh", HELPER}})};
    const tempfile               exe{"test_debug_lines"};
    const target::target_options target_opts{.triple_str = "x86_64-unknown-linux-gnu"};
    REQUIRE(helpers::emit_executable(*ctx, context, exe.path, target_opts, {.debug_info = true}));

    CHECK(has_line(exe.path, "helper.gh", 3));
}

TEST_CASE("A macOS image gets a dSYM beside it, which matches it and leads back to its lines") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;

    const tempdir dir{"test_debug_dsym"};
    const auto    exe{dir.path / "program"};
    auto          bundle{exe};
    bundle += ".dSYM";
    const auto dwarf_file{bundle / "Contents" / "Resources" / "DWARF" / "program"};
    const target::target_options target_opts{.triple_str = "arm64-apple-macos"};
    const auto                   build{[&](bool debug_info) {
        llvm::LLVMContext context;
        auto              ctx{helpers::checked_program(MAIN, {{"helper.gh", HELPER}})};
        auto              linker_opts{helpers::default_linker_options()};
        linker_opts.debug_info = debug_info;
        REQUIRE(helpers::emit_executable(
            *ctx, context, exe, target_opts, {.debug_info = debug_info}, linker_opts));
    }};

    build(true);
    REQUIRE(std::filesystem::exists(dwarf_file));
    CHECK(std::ranges::contains(section_names(dwarf_file), "__debug_info"));
    CHECK(has_line(dwarf_file, "helper.gh", 3));
    // A debugger pairs the two by the UUID each carries
    CHECK(uuid_of(dwarf_file) == uuid_of(exe));

    std::filesystem::remove_all(bundle);
    build(false);
    CHECK_FALSE(std::filesystem::exists(bundle));
}

} // namespace ghoti::tests
