#pragma once

#include "driver/cmd/lsp/json.hh"
#include "module/module.hh"
#include "support/diagnostic.hh"
#include "types/names.hh"
#include "types/type.hh"

namespace ghoti::lsp {

// Which hints to show, read from `initializationOptions.inlayHints`
struct inlay_hint_kinds {
    bool variable_types{true};  // `variableTypes`: an unannotated `let` or `const` local's type
    bool parameter_names{true}; // `parameterNames`: the parameter an argument is passed to
    bool capture_types{true};   // `captureTypes`: a `|v|` capture's or a pattern binding's type
    bool self_reference{false}; // `selfReference`: the `&` a method call takes its receiver by
    bool implicit_types{false}; // `implicitTypes`: the type a `.name` or `.{` stands for
    // `defaultedTypes`: what a leading `comptime` parameter a call left to its default is
    bool defaulted_types{false};
    bool drops{false}; // `drops`: the locals a `}` drops, in the order they go

    // `options` read over `base`, each key it leaves out keeping `base`'s choice
    [[nodiscard]] static auto from(json_view options, inlay_hint_kinds base) -> inlay_hint_kinds;

    auto operator==(const inlay_hint_kinds&) const -> bool = default;
};

// `InlayHint[]` for the part of `module` that `range` covers
[[nodiscard]] auto inlay_hints(const mod::module_t&        module,
                               const types::type_name_map& type_names,
                               source_span                 range,
                               inlay_hint_kinds            kinds) -> json;

} // namespace ghoti::lsp
