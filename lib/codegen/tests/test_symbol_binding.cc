#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/CallingConv.h>
#include <llvm/IR/Constant.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/Casting.h>
#include <llvm/Target/TargetMachine.h>

#include "codegen/backend.hh"
#include "codegen/opt_level.hh"
#include "codegen/target.hh"
#include "helpers/codegen.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "support/test.hh"
#include "target/options.hh"

namespace ghoti::tests {

TEST_CASE("Extern link-name override renames the imported symbol") {
    llvm::LLVMContext context;

    auto ctx{helpers::checked_program(R"(
        extern("c", "__errno_location") const errno_loc: fn(): ^mut i32;
        pub const main = fn(args: [][:0]u8): void {
            let p = errno_loc();
        };
    )")};

    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod));

    CHECK(llvm_mod->getFunction("__errno_location"));
    CHECK_FALSE(llvm_mod->getFunction("errno_loc"));
}

TEST_CASE("One extern symbol bound under different names across modules") {
    llvm::LLVMContext context;

    auto ctx{helpers::checked_program(
        R"(
            import "b.gh" as b;
            import "a.gh" as a;
            pub const main = fn(args: [][:0]u8): void {
                b.f();
                a.f();
            };
        )",
        {helpers::mock_file{"a.gh",
                            R"(
                                extern("c", "calloc") const calloc: fn(n: usize, size: usize): ^mut u8;
                                pub const f = fn(): void { _ = calloc(1uz, 4uz); };
                            )",
                            "a"},
         helpers::mock_file{"b.gh",
                            R"(
                                extern("c", "calloc") const c_calloc: fn(n: usize, size: usize): ^mut u8;
                                pub const f = fn(): void { _ = c_calloc(1uz, 4uz); };
                            )",
                            "b"}})};

    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod));

    const auto& calloc_fn{UNWRAP(llvm_mod->getFunction("calloc"))};
    CHECK(calloc_fn.isDeclaration());
    CHECK(calloc_fn.getNumUses() == 2);
    CHECK_FALSE(llvm_mod->getFunction("c_calloc"));
}

TEST_CASE("A wrapper named like the extern it wraps calls the extern, not itself") {
    llvm::LLVMContext context;

    auto ctx{helpers::checked_program(
        R"(
            import "wrap.gh" as ext;
            pub const main = fn(args: [][:0]u8): void {
                _ = ext.abs(-3);
                ext.errno = 1;
            };
        )",
        {helpers::mock_file{"c.gh",
                            R"(
                                pub extern const abs: fn(x: c_int): c_int;
                                pub extern let mut errno: c_int;
                            )",
                            "c"},
         helpers::mock_file{"wrap.gh",
                            R"(
                                import "c.gh" as ext;
                                pub let mut errno: i32 = 0;
                                pub const abs = fn(x: i32): i32 {
                                    ext.errno = errno;
                                    return ext.abs(x);
                                };
                            )",
                            "wrap"}})};

    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod));

    // The C symbol stays a declaration, and the wrapper calls it rather than recursing
    auto& c_abs{UNWRAP(llvm_mod->getFunction("abs"))};
    CHECK(c_abs.isDeclaration());
    CHECK(c_abs.getNumUses() == 1);
    for (const auto* user : c_abs.users()) {
        const auto* call{llvm::dyn_cast<llvm::CallBase>(user)};
        REQUIRE(call);
        CHECK(call->getFunction() != &c_abs);
        CHECK(call->getFunction()->getName() != "abs");
    }

    const auto& c_errno{UNWRAP(llvm_mod->getGlobalVariable("errno"))};
    CHECK(c_errno.isDeclaration());
}

TEST_CASE("Export link-name override renames the exported symbol") {
    llvm::LLVMContext context;

    auto ctx{helpers::checked_program(R"(
        export("ghoti_add") const add = fn(a: i32, b: i32): i32 { return a + b; };
    )")};

    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod));

    const auto& renamed{UNWRAP(llvm_mod->getFunction("ghoti_add"))};
    CHECK(renamed.getLinkage() == llvm::GlobalValue::ExternalLinkage);
    CHECK_FALSE(llvm_mod->getFunction("add"));
}

TEST_CASE("Threadlocal extern global gets a TLS model") {
    llvm::LLVMContext context;

    auto ctx{helpers::checked_program(R"(
        threadlocal extern let mut tls_errno: i32;
        pub const main = fn(args: [][:0]u8): void {};
    )")};

    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod));

    const auto& gv{UNWRAP(llvm_mod->getGlobalVariable("tls_errno"))};
    CHECK(gv.isThreadLocal());
    CHECK(gv.isDeclaration());
}

TEST_CASE("Weak extern function uses extern_weak linkage") {
    llvm::LLVMContext context;

    auto ctx{helpers::checked_program(R"(
        weak extern const maybe_present: fn(): void;
        pub const main = fn(args: [][:0]u8): void {
            maybe_present();
        };
    )")};

    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod));

    const auto& fn{UNWRAP(llvm_mod->getFunction("maybe_present"))};
    CHECK(fn.hasExternalWeakLinkage());
}

TEST_CASE("Weak definition uses weak_any linkage") {
    llvm::LLVMContext context;

    auto ctx{helpers::checked_program(R"(
        pub weak const overridable = fn(): i32 { return 1; };
        pub const main = fn(args: [][:0]u8): void {};
    )")};

    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod));

    const auto& fn{UNWRAP(llvm_mod->getFunction("overridable"))};
    CHECK(fn.hasWeakAnyLinkage());
}

TEST_CASE("A bounds check pulls in the weak default panic_handler") {
    llvm::LLVMContext context;

    auto ctx{helpers::checked_program(R"(
        pub const main = fn(args: [][:0]u8): void {
            let arr: [3]i32 = [3]i32{ 1, 2, 3 };
            let x = arr[args.len];
        };
    )")};

    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod));

    const auto& handler{UNWRAP(llvm_mod->getFunction("panic_handler"))};
    CHECK(handler.hasWeakAnyLinkage());
}

TEST_CASE("A non-weak panic_handler overrides the builtin default") {
    llvm::LLVMContext context;

    auto ctx{helpers::checked_program(R"(
        pub const panic_handler = fn(msg: []u8, loc: builtin.SourceLocation): noreturn {
            @trap();
        };
        pub const main = fn(args: [][:0]u8): void {
            let arr: [3]i32 = [3]i32{ 1, 2, 3 };
            let x = arr[args.len];
        };
    )")};

    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod));

    const auto& handler{UNWRAP(llvm_mod->getFunction("panic_handler"))};
    CHECK_FALSE(handler.isWeakForLinker());
}

TEST_CASE("A weak panic_handler in the program's root overrides the builtin default") {
    llvm::LLVMContext context;

    auto ctx{helpers::checked_program(R"(
        pub let mut hits: i32 = 0;
        pub weak const panic_handler = fn(msg: []u8, loc: builtin.SourceLocation): noreturn {
            hits = 1;
            @trap();
        };
        pub const main = fn(args: [][:0]u8): void {
            let arr: [3]i32 = [3]i32{ 1, 2, 3 };
            let x = arr[args.len];
        };
    )")};

    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod));

    // The program's own body, which stores to `hits`, is the one kept
    const auto& handler{UNWRAP(llvm_mod->getFunction("panic_handler"))};
    CHECK(handler.hasWeakAnyLinkage());
    CHECK(helpers::ir_text(*llvm_mod).contains("store i32 1, ptr @hits"));
}

TEST_CASE("@panic hands a runtime message to panic_handler as it is") {
    llvm::LLVMContext context;

    auto ctx{helpers::checked_program(R"(
        const fail = fn(m: []u8): void { @panic(m); };
        pub const main = fn(args: [][:0]u8): void {
            let why: []u8 = "unreachable";
            if (args.len > 9) { fail(why); }
        };
    )")};

    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod));

    // The handler's message is the parameter, not a constant baked in at the call
    auto&      handler{UNWRAP(llvm_mod->getFunction("panic_handler"))};
    const auto runtime_message{std::ranges::any_of(handler.users(), [](const llvm::User* user) {
        const auto* call{llvm::dyn_cast<llvm::CallBase>(user)};
        return call && call->getFunction()->getName().contains("fail") &&
               !llvm::isa<llvm::Constant>(call->getArgOperand(0));
    })};
    CHECK(runtime_message);
}

TEST_CASE("A check codegen adds reports the file its function is written in") {
    llvm::LLVMContext context;

    auto ctx{helpers::checked_program(R"(
        import "helper.gh" as helper;
        pub const main = fn(args: [][:0]u8): void {
            _ = helper.add(args.len);
            _ = helper.div(args.len);
            _ = helper.checked(args.len);
        };
    )",
                                      {{"helper.gh", R"(
        pub const add = fn(n: usize): usize { return n + 1uz; };
        pub const div = fn(n: usize): usize { return 7uz / n; };
        pub const checked = fn(n: usize): usize {
            @verify(n > 1uz, "too few");
            return n;
        };
    )"}})};

    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod));

    // Every file a location names is the helper's, which holds all three checks
    std::vector<std::string> files;
    for (const auto& global : llvm_mod->globals()) {
        if (!global.hasInitializer()) { continue; }
        const auto* data{llvm::dyn_cast<llvm::ConstantDataSequential>(global.getInitializer())};
        if (!data || !data->isString()) { continue; }
        const auto text{data->getAsCString()};
        if (text.ends_with(".gh")) { files.emplace_back(text.str()); }
    }
    CAPTURE(files);
    REQUIRE_FALSE(files.empty());
    CHECK(std::ranges::all_of(files, [](std::string_view f) { return f.ends_with("helper.gh"); }));
}

TEST_CASE("Naked function carries the naked attribute and no synthesized return") {
    llvm::LLVMContext context;

    auto ctx{helpers::checked_program(R"(
        @[naked] pub const trap_stub = fn(): void {
            asm {
                template: "",
                options: (volatile, noreturn),
            };
        };
        pub const main = fn(args: [][:0]u8): void {};
    )")};

    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod));

    const auto& fn{UNWRAP(llvm_mod->getFunction("trap_stub"))};
    CHECK(fn.hasFnAttribute(llvm::Attribute::Naked));
    CHECK(fn.hasFnAttribute(llvm::Attribute::NoInline));

    bool has_ret{false};
    for (const auto& bb : fn) {
        for (const auto& inst : bb) {
            if (llvm::isa<llvm::ReturnInst>(&inst)) { has_ret = true; }
        }
    }
    CHECK_FALSE(has_ret);
}

TEST_CASE("Callconv sets the LLVM calling convention on the function and its call sites") {
    llvm::LLVMContext context;

    // `.win64` is only valid on an x86_64 target
    auto ctx{helpers::checked_program(R"(
        pub const handler = fn() callconv(.win64): void {};
        pub const main = fn(args: [][:0]u8): void {
            handler();
        };
    )",
                                      {},
                                      "x86_64-unknown-linux-gnu")};
    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod));

    auto& handler{UNWRAP(llvm_mod->getFunction("handler"))};
    CHECK(handler.getCallingConv() == llvm::CallingConv::Win64);

    auto& caller{UNWRAP(llvm_mod->getFunction("main"))};
    bool  found_call{false};
    for (auto& bb : caller) {
        for (auto& inst : bb) {
            if (const auto* call{llvm::dyn_cast<llvm::CallInst>(&inst)};
                call && (call->getCalledFunction() == &handler)) {
                found_call = true;
                CHECK(call->getCallingConv() == llvm::CallingConv::Win64);
            }
        }
    }
    CHECK(found_call);
}

TEST_CASE("An extern declaration calls with its type's convention, and winapi is "
          "stdcall only on 32-bit x86") {
    llvm::LLVMContext          context;
    constexpr std::string_view source{R"(
        extern("kernel32") const GetTickCount: extern fn() callconv(.winapi): u32;
        pub const ticks = fn(): u32 { return GetTickCount(); };
    )"};
    const auto                 conv_of{[&](std::string_view triple) {
        auto                             ctx{helpers::checked_program(source, {}, triple)};
        const target::target_options     target{.triple_str = std::string{triple}};
        const auto                       machine{UNWRAP(codegen::create_target_machine(target))};
        const codegen::optimizer_options opts{.target_machine = machine.get()};
        auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context, opts))};
        CHECK_FALSE(llvm::verifyModule(*llvm_mod));
        return UNWRAP(llvm_mod->getFunction("GetTickCount")).getCallingConv();
    }};
    CHECK(conv_of("i686-pc-windows-msvc") == llvm::CallingConv::X86_StdCall);
    CHECK(conv_of("x86_64-pc-windows-msvc") == llvm::CallingConv::C);
}

} // namespace ghoti::tests
