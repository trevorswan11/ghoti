#pragma once

#include "module/module.hh"

namespace ghoti::sema {

// Indexes the members `m` names in code no analysis reached, as far as written types tell them
auto index_unread_names(mod::module_t& m, const mod::module_manager& manager) -> void;

} // namespace ghoti::sema
