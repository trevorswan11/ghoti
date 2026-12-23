#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/variant.hh>

namespace ghoti::translate_c {

// Where in the C sources something was declared, at a 1-based line
struct origin {
    std::string path{};
    usize       line{0};
    // Whether that file is a system header
    bool system{false};
};

struct parameter {
    std::string name;
    // The ghoti type, as it is written
    std::string type;
};

// A C function, declared `extern`
struct function_decl {
    std::vector<parameter> parameters{};
    std::string            result;
    bool                   variadic{false};
    // The calling convention as `callconv(.name)` takes it, empty for C's own
    std::string convention{};
};

// A C variable with external linkage
struct global_decl {
    std::string type;
    bool        is_const{false};
};

// A `typedef`, or anything else that only names a type
struct alias_decl {
    std::string type;
};

struct field {
    std::string name;
    std::string type;
    // Whether its own fields are reached from the record, as a C anonymous member's are
    bool flattened{false};
    // Where clang lays it out, in bytes from the record's start
    u64 offset{0};
    // The alignment C gives it that its type alone wouldn't, in bytes, 0 for none
    u64 alignment{0};
    // The comment C documents it with, a line to each entry
    std::vector<std::string> doc{};
};

// The attributes a field is written with, as `@[...] ` or nothing
[[nodiscard]] auto field_attributes(const field& member) -> std::string;

// A `struct` or `union`, opaque when C never defines it or ghoti can't lay it out
struct record_decl {
    bool is_union{false};
    bool is_opaque{false};
    // Whether its fields sit where the last ends unless one says otherwise, as C's `packed` are
    bool               is_packed{false};
    std::vector<field> fields{};
    // What clang lays it out as, in bytes
    u64 size{0};
    u64 alignment{0};
};

struct enumerator {
    std::string name;
    // The value in decimal, and the earlier enumerator of the same value when there is one
    std::string               value;
    stdx::option<std::string> alias_of{};
    std::vector<std::string>  doc{};
};

// An `enum`, whose enumerators are also names of the module as they are in C
struct enum_decl {
    std::string             backing;
    std::vector<enumerator> enumerators{};
};

// A value known when the header is read, as an unnamed enum's enumerators are
struct constant_decl {
    // Empty for a value that takes its type from where it is used
    std::string type{};
    std::string value;
};

struct declaration {
    using body_t = stdx::
        variant<function_decl, global_decl, alias_decl, record_decl, enum_decl, constant_decl>;

    // The name ghoti declares, and the one C links or spells it by
    std::string name;
    std::string c_name;
    origin      from{};
    body_t      body;
    // The declarations its types name, by their ghoti names
    std::vector<std::string> uses{};
    // The comment C documents it with, a line to each entry
    std::vector<std::string> doc{};
    // The library an `extern` declaration of it is linked from, none named when empty
    std::string library{};
};

// Something the header declares that isn't translated, or is only in part, and why
struct skipped {
    std::string c_name;
    std::string reason;
    origin      from{};
};

// How C's declarations are read into ghoti's
struct lower_options {
    // Whether a name can't be written bare in ghoti, so it is quoted as `@"name"`
    std::function<bool(std::string_view)> is_reserved{};
    // Whether a pointer C marks `_Nonnull` is a reference, which is never null
    bool nullability{true};
    // Whether the comments beside C's declarations are carried over as doc comments
    bool documentation{true};
};

// Everything a header declares, in ghoti's terms
struct module_t {
    std::vector<declaration> declarations{};
    std::vector<skipped>     skipped{};
    // How much of what system headers declare isn't translated, which is too much to list
    usize unlisted{0};
    // The target the header was read for
    std::string triple{};
};

// Which library each header's declarations are linked from
struct library_options {
    // The header being translated, whose library is that of every header beside or below it
    std::filesystem::path header{};
    std::string           library{};
    // The library the C library's own headers are linked from
    std::string runtime{};
    // The folders system headers were searched for in, should the header be one itself
    std::vector<std::string> system_dirs{};
};

// Names the library each declaration of `translated` is linked from, where `options` has one
auto assign_libraries(module_t& translated, const library_options& options) -> void;

// The library a program for `triple` reaches the C library through when it has to name one
[[nodiscard]] auto c_runtime_library(std::string_view triple) -> std::string_view;

// Keeps the declarations `allow` names, all of them when it is empty, less the ones `block` names
auto filter(module_t&                       translated,
            const std::vector<std::string>& allow,
            const std::vector<std::string>& block) -> void;

} // namespace ghoti::translate_c
