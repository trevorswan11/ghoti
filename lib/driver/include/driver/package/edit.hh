#pragma once

#include <string>
#include <string_view>

#include <stdx/result.hh>

namespace ghoti::package {

// The manifest `text` with a dependency called `name` at `path` added to it, everything else as
// it was written. Fails with what about the text it couldn't follow
[[nodiscard]] auto with_dependency(std::string_view text,
                                   std::string_view name,
                                   std::string_view path) -> stdx::result<std::string, std::string>;

} // namespace ghoti::package
