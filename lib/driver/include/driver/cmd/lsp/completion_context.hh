#pragma once

#include <string_view>
#include <vector>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "support/diagnostic.hh"

namespace ghoti::lsp {

// What can be written at a position, which decides the items completion offers there
enum class completion_place : u8 {
    NOWHERE,    // Inside a comment, a string, a character or a number
    BUILTIN,    // An `@name` being typed
    MEMBER,     // After the `.` of a receiver, as `value.`
    IMPLICIT,   // After a `.` with no receiver, as `= .variant`
    FIELD_NAME, // After the `.` that opens an entry of `Type{ ... }`
    NAME,       // Anywhere a bare name can go
};

struct completion_context {
    completion_place place{completion_place::NAME};
    std::string_view word{};     // The name typed up to the position, without a builtin's `@`
    source_span      replaced{}; // What an accepted item replaces, a builtin's `@` included
    // The last character of a `MEMBER`'s receiver
    stdx::option<source_location> receiver_end{};
    // Where the `.` of a `MEMBER` or an `IMPLICIT` is written
    stdx::option<source_location> dot{};
    // A `FIELD_NAME`'s type as its path is written, and the fields its entries already name
    std::vector<std::string_view> initialized{};
    std::vector<std::string_view> written{};
};

[[nodiscard]] auto completion_context_at(std::string_view source, source_location target)
    -> completion_context;

} // namespace ghoti::lsp
