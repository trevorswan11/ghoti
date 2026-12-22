#pragma once

#include <string>
#include <string_view>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "target/c_abi.hh"
#include "target/cpu.hh"
#include "target/layout.hh"
#include "target/triple.hh"

namespace ghoti::target {

// The object file format a target's linker reads
enum class object_format : u8 {
    ELF,
    COFF,
    MACHO,
    WASM,
    OTHER,
};

// Everything analysis asks about the target, resolved once per compilation
struct target_info {
    std::string                             triple; // normalized, as diagnostics name it
    target_facts                            facts;
    type_layout                             layout;
    object_format                           format;
    stdx::option<const cpu_feature_family&> cpu_family;

    [[nodiscard]] static auto resolve(stdx::option<std::string_view> triple_str) -> target_info;

    [[nodiscard]] auto is_wasm() const noexcept -> bool { return facts.family == "wasm"; }
};

// The C ABI model `conv` follows on `target`
[[nodiscard]] auto c_abi_model_for(const target_info& target, abi_conv conv) -> c_abi_model;

} // namespace ghoti::target
