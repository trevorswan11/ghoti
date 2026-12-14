#pragma once

#include <string>
#include <string_view>

#include <stdx/result.hh>

namespace ghoti::package {

// `text` with a dependency `name` at `path` added, the rest as written, or what it can't follow
[[nodiscard]] auto with_dependency(std::string_view text,
                                   std::string_view name,
                                   std::string_view path) -> stdx::result<std::string, std::string>;

} // namespace ghoti::package
