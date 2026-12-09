#pragma once

#include <string_view>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "support/diagnostic.hh"

namespace ghoti::lsp {

// What can be written at a position, which decides the items completion offers there
enum class completion_place : u8 {
    NOWHERE,  // Inside a comment, a string, a character or a number
    BUILTIN,  // An `@name` being typed
    MEMBER,   // After the `.` of a receiver, as `value.`
    IMPLICIT, // After a `.` with no receiver, as `= .variant`
    NAME,     // Anywhere a bare name can go
};

struct completion_context {
    completion_place place{completion_place::NAME};
    std::string_view word{};     // The name typed up to the position, without a builtin's `@`
    source_span      replaced{}; // What an accepted item replaces, a builtin's `@` included
    // The last character of a `MEMBER`'s receiver
    stdx::option<source_location> receiver_end{};
};

[[nodiscard]] auto completion_context_at(std::string_view source, source_location target)
    -> completion_context;

} // namespace ghoti::lsp
