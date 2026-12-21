#pragma once

#include <string>
#include <vector>

#include <clang/AST/ASTContext.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "translate_c/model.hh"

namespace ghoti::translate_c {

// A macro the header defines, to be read through the declarations that probe it
struct macro {
    std::string name;
    origin      from{};
    // Whether a system header defines it, where what isn't translated goes unlisted
    bool in_system_header{false};
    // Why nothing can be asked of its expansion, when nothing can
    stdx::option<std::string> unreadable{};
    // The one identifier it expands to, when that is all it is
    stdx::option<std::string> names{};
    // The 0-based lines its probes are on, and whether clang took issue with each
    usize value_line{0};
    usize type_line{0};
    bool  value_failed{false};
    bool  type_failed{false};
};

// The names of the declarations that ask clang what macro `index` expands to
[[nodiscard]] auto value_probe_name(usize index) -> std::string;
[[nodiscard]] auto type_probe_name(usize index) -> std::string;

// Everything the translation unit declares, in ghoti's terms, with the `macros` it probes
[[nodiscard]] auto lower(clang::ASTContext&        context,
                         const lower_options&      options,
                         const std::vector<macro>& macros) -> module_t;

} // namespace ghoti::translate_c
