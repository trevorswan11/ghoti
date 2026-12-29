#pragma once

#include <string_view>
#include <vector>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "support/diagnostic.hh"

namespace ghoti::lsp {

// What can be written at a position, which decides the items completion offers there
enum class completion_place : u8 {
    NOWHERE,      // Inside a comment, a string, a character or a number
    BUILTIN,      // An `@name` being typed
    MEMBER,       // After the `.` of a receiver, as `value.`
    IMPLICIT,     // After a `.` with no receiver, as `= .variant`
    FIELD_NAME,   // After the `.` that opens an entry of `Type{ ... }`
    STRUCT_FIELD, // After a pattern's `.|` or a `with .{`'s `.`, naming the fields analysis noted
    TYPE,         // Where a type is written, as after the `:` of a declaration
    IMPORT_PATH,  // Inside the string of an `import`
    REGION,       // After the `'` of a region that a type or a bound names
    NAME,         // Anywhere a bare name can go
};

struct completion_context {
    completion_place place{completion_place::NAME};
    std::string_view word{};     // The name typed up to the position, without a builtin's `@`
    source_span      replaced{}; // What an accepted item replaces, a builtin's `@` included
    bool             statement_start{false}; // A `NAME` that begins a statement
    bool             top_level{false};       // Outside every brace
    bool             import_name{false};     // A `NAME` right after `import`, naming a library
    bool             region_bound{false};    // A `REGION` that says what something outlives
    // An `IMPORT_PATH`'s folders written so far, which `word` is the next part after
    std::string_view import_folder{};
    // The last character of a `MEMBER`'s receiver
    stdx::option<source_location> receiver_end{};
    // Where the `.` of a `MEMBER`, an `IMPLICIT` or a `STRUCT_FIELD` is written
    stdx::option<source_location> dot{};
    // The name `match (name) {` is over, for an `IMPLICIT` that starts one of its arms
    std::string_view match_subject{};
    // An `IMPLICIT` right after a `for` loop's captures, where only `.await` goes
    bool after_for_captures{false};
    // `FIELD_NAME`'s written path type, plus fields already named in it or `STRUCT_FIELD`
    std::vector<std::string_view> initialized{};
    std::vector<std::string_view> written{};
};

[[nodiscard]] auto completion_context_at(std::string_view source, source_location target)
    -> completion_context;

} // namespace ghoti::lsp
