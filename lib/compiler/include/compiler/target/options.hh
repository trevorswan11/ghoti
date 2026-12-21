#pragma once

#include <string>

#include <stdx/option.hh>
#include <stdx/types.hh>

namespace ghoti::target {

enum class opt_level : u8 {
    O0, // Default: no optimization
    O1, // Basic optimization
    O2, // Release default: balanced optimization
    O3, // Aggressive optimization
    Os, // Size optimization
    Oz, // Aggressive size optimization
};

enum class reloc_model : u8 {
    STATIC,
    PIC_,
    DYNAMIC_NO_PIC,
    ROPI,
    RWPI,
    ROPI_RWPI,
};

enum class code_model : u8 {
    TINY,
    SMALL,
    KERNEL,
    MEDIUM,
    LARGE,
};

struct target_options {
    stdx::option<std::string> triple_str{};
    std::string               cpu{"generic"};
    std::string               features{};
    opt_level                 level{opt_level::O0};
    stdx::option<reloc_model> reloc{reloc_model::PIC_};
    stdx::option<code_model>  code{};
};

} // namespace ghoti::target
