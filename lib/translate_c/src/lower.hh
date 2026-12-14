#pragma once

#include <clang/AST/ASTContext.h>

#include "translate_c/model.hh"

namespace ghoti::translate_c {

// Everything the translation unit declares, in ghoti's terms
[[nodiscard]] auto lower(clang::ASTContext& context) -> module;

} // namespace ghoti::translate_c
