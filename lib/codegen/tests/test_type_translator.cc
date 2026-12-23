#include <string_view>
#include <tuple>

#include <catch2/catch_test_macros.hpp>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Type.h>
#include <llvm/Support/Casting.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/types.hh>

#include "codegen/type_translator.hh"
#include "helpers/analysis_run.hh"
#include "support/arena.hh"
#include "types/type.hh"
#include "types/type_pool.hh"

namespace ghoti::tests {

TEST_CASE("Type translate primitive types") {
    llvm::LLVMContext        context;
    llvm::Module             mod{"test", context};
    codegen::type_translator translator{context, mod};

    ghoti::arena     arena;
    types::type_pool pool{arena};

    const auto& i32_t{*pool[{types::type_kind::INT, types::mut::CONSTANT, u16{32}, true}]};
    const auto& i64_t{*pool[{types::type_kind::INT, types::mut::CONSTANT, u16{64}, true}]};
    const auto& isize_t{*pool[{types::type_kind::ISIZE, types::mut::CONSTANT}]};
    const auto& u8_t{*pool[{types::type_kind::INT, types::mut::CONSTANT, u16{8}, false}]};
    const auto& u32_t{*pool[{types::type_kind::INT, types::mut::CONSTANT, u16{32}, false}]};
    const auto& u64_t{*pool[{types::type_kind::INT, types::mut::CONSTANT, u16{64}, false}]};
    const auto& usize_t{*pool[{types::type_kind::USIZE, types::mut::CONSTANT}]};
    const auto& f32_t{*pool[{types::type_kind::F32, types::mut::CONSTANT}]};
    const auto& f64_t{*pool[{types::type_kind::F64, types::mut::CONSTANT}]};
    const auto& bool_t{*pool[{types::type_kind::BOOL, types::mut::CONSTANT}]};
    const auto& void_t{*pool[{types::type_kind::VOID_, types::mut::CONSTANT}]};

    CHECK(translator.translate(i32_t) == llvm::Type::getInt32Ty(context));
    CHECK(translator.translate(i64_t) == llvm::Type::getInt64Ty(context));
    CHECK(translator.translate(isize_t) == llvm::Type::getInt64Ty(context));
    CHECK(translator.translate(u8_t) == llvm::Type::getInt8Ty(context));
    CHECK(translator.translate(u32_t) == llvm::Type::getInt32Ty(context));
    CHECK(translator.translate(u64_t) == llvm::Type::getInt64Ty(context));
    CHECK(translator.translate(usize_t) == llvm::Type::getInt64Ty(context));
    CHECK(translator.translate(f32_t) == llvm::Type::getFloatTy(context));
    CHECK(translator.translate(f64_t) == llvm::Type::getDoubleTy(context));
    CHECK(translator.translate(bool_t) == llvm::Type::getInt1Ty(context));
    CHECK(translator.translate(void_t) == llvm::Type::getVoidTy(context));
}

TEST_CASE("Type translate pointer and reference types") {
    llvm::LLVMContext        context;
    llvm::Module             mod{"test", context};
    codegen::type_translator translator{context, mod};

    ghoti::arena     arena;
    types::type_pool pool{arena};

    auto& i32_t{*pool[{types::type_kind::INT, types::mut::CONSTANT, u16{32}, true}]};
    auto& ptr_t{*pool[{types::type_kind::POINTER, types::mut::CONSTANT, &i32_t}]};
    ptr_t.resolve<types::pointer>(i32_t);

    auto& ref_t{*pool[{types::type_kind::REFERENCE, types::mut::CONSTANT, &i32_t}]};
    ref_t.resolve<types::reference>(i32_t);

    auto* ptr_llvm{translator.translate(ptr_t)};
    CHECK(ptr_llvm->isPointerTy());
    CHECK(ptr_llvm == llvm::PointerType::get(context, 0));

    auto* ref_llvm{translator.translate(ref_t)};
    CHECK(ref_llvm->isPointerTy());
    CHECK(ref_llvm == llvm::PointerType::get(context, 0));
}

TEST_CASE("Type translate array and slice types") {
    llvm::LLVMContext        context;
    llvm::Module             mod{"test", context};
    codegen::type_translator translator{context, mod};

    ghoti::arena     arena;
    types::type_pool pool{arena};

    auto& i32_t{*pool[{types::type_kind::INT, types::mut::CONSTANT, u16{32}, true}]};
    auto& arr_t{*pool[{types::type_kind::ARRAY, types::mut::CONSTANT, &i32_t, 5UZ}]};
    arr_t.resolve<types::array>(i32_t, 5UZ, false);

    auto* arr_llvm = translator.translate(arr_t);
    REQUIRE(arr_llvm->isArrayTy());
    const auto* arr_ty = llvm::cast<llvm::ArrayType>(arr_llvm);
    CHECK(arr_ty->getNumElements() == 5);
    CHECK(arr_ty->getElementType() == llvm::Type::getInt32Ty(context));

    auto& slice_t{*pool[{types::type_kind::SLICE, types::mut::CONSTANT, &i32_t}]};
    slice_t.resolve<types::slice>(i32_t, false);

    auto* slice_llvm = translator.translate(slice_t);
    REQUIRE(slice_llvm->isStructTy());
    const auto* slice_struct = llvm::cast<llvm::StructType>(slice_llvm);
    REQUIRE(slice_struct->getNumElements() == 2);
    CHECK(slice_struct->getElementType(0)->isPointerTy());
    CHECK(slice_struct->getElementType(1)->isIntegerTy(64));
}

TEST_CASE("Type translate function types") {
    llvm::LLVMContext        context;
    llvm::Module             mod{"test", context};
    codegen::type_translator translator{context, mod};

    ghoti::arena     arena;
    types::type_pool pool{arena};

    auto& i32_t{*pool[{types::type_kind::INT, types::mut::CONSTANT, u16{32}, true}]};
    auto& f64_t{*pool[{types::type_kind::F64, types::mut::CONSTANT}]};
    auto& bool_t{*pool[{types::type_kind::BOOL, types::mut::CONSTANT}]};

    const auto params{pool.get_many_unsafe(2)};
    params[0] = &i32_t;
    params[1] = &f64_t;

    auto& fn_t{*pool[{types::type_kind::FUNCTION, types::mut::CONSTANT}]};
    fn_t.resolve<types::function>(params, bool_t, false, false);
    const auto* fn_llvm{translator.translate(fn_t)};
    CHECK(fn_llvm->isPointerTy());

    const auto* fn_ty{translator.translate_function_type(fn_t.get_data().as<types::function>())};
    CHECK(fn_ty->getReturnType() == llvm::Type::getInt1Ty(context));
    REQUIRE(fn_ty->getNumParams() == 2);
    CHECK(fn_ty->getParamType(0) == llvm::Type::getInt32Ty(context));
    CHECK(fn_ty->getParamType(1) == llvm::Type::getDoubleTy(context));
    CHECK_FALSE(fn_ty->isVarArg());
}

TEST_CASE("Type translate struct and enum types from parsed programs") {
    llvm::LLVMContext        context;
    llvm::Module             mod{"test", context};
    codegen::type_translator translator{context, mod};

    const helpers::analysis_run run{helpers::analyze_accepted(R"(
        const Color = enum : i32 {
            RED,
            GREEN,
            BLUE,
        };

        const Point = struct {
            x: i32,
            y: i32,
            color: Color,
        };
    )")};

    const auto& color_type{run.type("Color")};
    auto*       color_llvm{translator.translate(color_type)};
    CHECK(color_llvm == llvm::Type::getInt32Ty(context));

    const auto& point_type{run.type("Point")};
    auto*       point_llvm{translator.translate(point_type)};
    REQUIRE(point_llvm->isStructTy());
    const auto* point_struct{llvm::cast<llvm::StructType>(point_llvm)};
    REQUIRE(point_struct->getNumElements() == 3);
    CHECK(point_struct->getElementType(0) == llvm::Type::getInt32Ty(context));
    CHECK(point_struct->getElementType(1) == llvm::Type::getInt32Ty(context));
    CHECK(point_struct->getElementType(2) == llvm::Type::getInt32Ty(context));
}

TEST_CASE("Type translate tagged union types from parsed programs") {
    llvm::LLVMContext        context;
    llvm::Module             mod{"test", context};
    codegen::type_translator translator{context, mod};

    const helpers::analysis_run run{helpers::analyze_accepted(R"(
        const Small = union(enum) {
            none: void,
            byte: u8,
            word: i32,
        };
        const Value = union(enum) {
            none: void,
            small: i32,
            big: f64,
        };
        const Quad = union(enum) {
            none: void,
            small: u8,
            big: f128,
        };
    )")};

    // The payload slot sits at its most aligned member's alignment, which the union then takes
    const auto& dl{mod.getDataLayout()};
    const auto  layout_of{[&](std::string_view name) {
        const auto& type{run.type(name)};
        auto*       llvm_ty{translator.translate(type)};
        REQUIRE(llvm_ty->isStructTy());
        auto* st{llvm::cast<llvm::StructType>(llvm_ty)};
        REQUIRE(st->getNumElements() == 2);
        CHECK(st->getElementType(0)->isIntegerTy(8));
        return std::tuple{st,
                          dl.getStructLayout(st)->getElementOffset(1).getFixedValue(),
                          dl.getTypeAllocSize(st).getFixedValue(),
                          dl.getABITypeAlign(st).value()};
    }};

    const auto [small, small_offset, small_size, small_align]{layout_of("Small")};
    REQUIRE(small->getElementType(1)->isArrayTy());
    const auto* payload_arr{llvm::cast<llvm::ArrayType>(small->getElementType(1))};
    CHECK(payload_arr->getNumElements() == 1);
    CHECK(payload_arr->getElementType()->isIntegerTy(32));
    CHECK(small_offset == 4);
    CHECK(small_size == 8);
    CHECK(small_align == 4);

    const auto [value, value_offset, value_size, value_align]{layout_of("Value")};
    CHECK(value_offset == 8);
    CHECK(value_size == 16);
    CHECK(value_align == 8);

    const auto [quad, quad_offset, quad_size, quad_align]{layout_of("Quad")};
    CHECK(quad_offset == 16);
    CHECK(quad_size == 32);
    CHECK(quad_align == 16);
}

TEST_CASE("Type translate untagged extern union types") {
    llvm::LLVMContext        context;
    llvm::Module             mod{"test", context};
    codegen::type_translator translator{context, mod};

    const helpers::analysis_run run{helpers::analyze_accepted(R"(
        const RawUnion = extern union {
            i: i32,
            f: f64,
        };
    )")};

    const auto& union_type{run.type("RawUnion")};
    auto*       union_llvm{translator.translate(union_type)};
    // Stored as its most aligned member like clang does
    REQUIRE(union_llvm->isStructTy());
    CHECK(union_llvm->getStructNumElements() == 1);
    CHECK(union_llvm->getStructElementType(0)->isDoubleTy());
    CHECK(mod.getDataLayout().getTypeAllocSize(union_llvm) == 8);
}

TEST_CASE("Untagged union payload size follows the module's target") {
    llvm::LLVMContext context;
    llvm::Module      mod{"test", context};
    mod.setTargetTriple(llvm::Triple{"i386-unknown-linux-gnu"}); // 32-bit pointers, unlike the host
    mod.setDataLayout("e-p:32:32");
    codegen::type_translator translator{context, mod};

    const helpers::analysis_run run{helpers::analyze_accepted(R"(
        const RawUnion = extern union {
            p: ^i32,
        };
    )")};

    const auto& union_type{run.type("RawUnion")};
    auto*       union_llvm{translator.translate(union_type)};
    REQUIRE(union_llvm->isStructTy());
    CHECK(mod.getDataLayout().getTypeAllocSize(union_llvm) == 4);
}

TEST_CASE("usize/isize/slice-length follow the module's target") {
    llvm::LLVMContext context;
    llvm::Module      mod{"test", context};
    mod.setTargetTriple(llvm::Triple{"i386-unknown-linux-gnu"}); // 32-bit pointers, unlike the host
    mod.setDataLayout("e-p:32:32");
    codegen::type_translator translator{context, mod};

    ghoti::arena     arena;
    types::type_pool pool{arena};

    const auto& isize_t{*pool[{types::type_kind::ISIZE, types::mut::CONSTANT}]};
    const auto& usize_t{*pool[{types::type_kind::USIZE, types::mut::CONSTANT}]};

    CHECK(translator.translate(isize_t) == llvm::Type::getInt32Ty(context));
    CHECK(translator.translate(usize_t) == llvm::Type::getInt32Ty(context));

    auto* slice_ty{translator.translate_slice_type()};
    REQUIRE(slice_ty->getNumElements() == 2);
    CHECK(slice_ty->getElementType(1)->isIntegerTy(32));
    CHECK(mod.getDataLayout().getTypeAllocSize(slice_ty).getFixedValue() == 8);
}

TEST_CASE("Type translate packed struct types") {
    llvm::LLVMContext        context;
    llvm::Module             mod{"test", context};
    codegen::type_translator translator{context, mod};

    const helpers::analysis_run run{helpers::analyze_accepted(R"(
        const PackedHeader = packed struct {
            flag: u8,
            val: u32,
        };
    )")};

    const auto& packed_type{run.type("PackedHeader")};
    auto*       packed_llvm{translator.translate(packed_type)};
    REQUIRE(packed_llvm->isIntegerTy());
    CHECK(llvm::cast<llvm::IntegerType>(packed_llvm)->getBitWidth() == 40);
}

} // namespace ghoti::tests
