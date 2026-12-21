#pragma once

#include <string_view>

#include <stdx/option.hh>
#include <stdx/types.hh>

namespace ghoti::target {

// What an inline asm operand's constraint makes it
enum class asm_constraint_kind : u8 {
    INPUT,
    OUTPUT,
    CLOBBER,
    LABEL,
};

// What `text` is as exactly one constraint in LLVM's syntax, or none for a malformed one or several
[[nodiscard]] auto parse_asm_constraint(std::string_view text) -> stdx::option<asm_constraint_kind>;

} // namespace ghoti::target
