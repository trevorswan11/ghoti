#pragma once

#include <gsl/pointers>
#include <llvm/Support/Casting.h>
#include <stdx/option.hh>

namespace ghoti::translate_c {

// A node of clang's AST that is always there, as the ones it hands out in a range are
template <typename T> using node = gsl::not_null<const T*>;

// What a clang accessor found, which it says with a null pointer when there is nothing
template <typename T> [[nodiscard]] auto maybe(const T* found) noexcept -> stdx::option<const T&> {
    if (found == nullptr) { return stdx::none; }
    return *found;
}

// `from` as the `To` it is, none when it is some other kind of node
template <typename To, typename From>
[[nodiscard]] auto as(const From& from) noexcept -> stdx::option<const To&> {
    return maybe(llvm::dyn_cast<To>(&from));
}

} // namespace ghoti::translate_c
