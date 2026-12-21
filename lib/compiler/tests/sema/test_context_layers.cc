#include <iostream>
#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "compiler/codegen/backend_hooks.hh"
#include "compiler/ip/pool.hh"
#include "compiler/module/memory_loader.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/type.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("A context layered over a frozen one shares its types and continues its numbering") {
    mod::memory_loader  loader;
    mod::module_manager base_modules{loader};
    sema::context       base{base_modules, std::cerr, false, codegen::llvm_backend_hooks()};
    base.testing = true;
    base.inject_prelude();
    auto& i32_type{base.get_int(32, true)};
    auto& i32_pointer{base.get_pointer(sema::types::mut::CONSTANT, i32_type)};
    auto& bool_type{base.get_builtin_resolved_type(sema::type_kind::BOOL)};
    auto& poison{base.get_poison()};
    base.user_type_names.insert_or_assign(i32_pointer, "Handle");
    base.declared_types    = 7;
    base.nominals_declared = 3;
    base.freeze();
    const auto base_size{base.pool.intern().size()};

    mod::module_manager layer_modules{loader, base_modules};
    sema::context       layer{layer_modules, std::cerr, false, base};

    // The settings and counters carry over, and the prelude isn't injected again
    CHECK(layer.testing);
    CHECK(layer.declared_types == 7);
    CHECK(layer.nominals_declared == 3);
    CHECK(layer.prelude_injected);
    CHECK(layer.c_types.size() == base.c_types.size());
    layer.inject_prelude();
    CHECK(&layer.modules.builtin_module() == &base_modules.builtin_module());

    // Every way of asking for a type the parent built gives the parent's, and creates nothing
    CHECK(&layer.get_int(32, true) == &i32_type);
    CHECK(&layer.get_pointer(sema::types::mut::CONSTANT, i32_type) == &i32_pointer);
    CHECK(&layer.get_builtin_resolved_type(sema::type_kind::BOOL) == &bool_type);
    CHECK(&layer.get_poison() == &poison);
    CHECK(layer.pool.intern().size() == base_size);
    CHECK(i32_type.is_sealed());
    CHECK(UNWRAP(layer.user_type_names.find(i32_pointer)) == "Handle");

    // A type only the layer asks for is its own, built from the parent's parts
    auto& slice{layer.get_slice(sema::types::mut::CONSTANT, false, i32_type)};
    CHECK(slice.is_resolved());
    CHECK_FALSE(slice.is_sealed());
    CHECK(std::to_underlying(slice.get_ip_index()) >= base_size);
    CHECK(base.pool.intern().size() == base_size);

    // A name the layer gives is the layer's alone
    layer.user_type_names.insert_or_assign(slice, "Ints");
    CHECK(UNWRAP(layer.user_type_names.find(slice)) == "Ints");
    CHECK_FALSE(base.user_type_names.find(slice));
}

} // namespace ghoti::tests
