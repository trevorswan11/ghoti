#pragma once

#include <string_view>
#include <vector>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/module/module.hh"
#include "compiler/sema/type.hh"
#include "driver/cmd/lsp/json.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// The call the cursor is inside: where its callee is written and which argument it's on
struct call_context {
    // `f`, `std.mem.eql`, `p.dist` or `.of`, as written before the `(`
    std::string_view callee;
    // Where the callee's last name starts
    source_location callee_at;
    usize           active_parameter{0};
    // Where the name before the callee's last starts, like `p` in `p.dist`
    stdx::option<source_location> receiver_at{};
    // A member of a call's or an index's result, like `.b` in `a().b(`
    bool on_value{false};
};

// The innermost unclosed call around `target`, none outside any call. Read from tokens, so a
// bracket or comma in a string or a comment doesn't count
[[nodiscard]] auto call_context_at(std::string_view source, source_location target)
    -> stdx::option<call_context>;

// The struct initializer the cursor is inside, like `Point{ .x = 1, .y = |` or `.{ .x = |`
struct initializer_context {
    // Where the `.` of an anonymous `.{` is, or the `{` after a type
    source_location open_at;
    // Where the type's last name starts: the one before `{`, or a declaration's annotation
    stdx::option<source_location> type_at{};
    bool                          anonymous{false};
    // The field whose value the cursor is in, or that it's naming
    stdx::option<std::string_view> field{};
    // The fields earlier entries name
    std::vector<std::string_view> written{};
};

// The innermost unclosed `Type{` or `.{` around `target`, none outside one
[[nodiscard]] auto initializer_context_at(std::string_view source, source_location target)
    -> stdx::option<initializer_context>;

// The `SignatureHelp` for the call or struct initializer the cursor is inside, null outside one
// or when what it calls can't be found
// How the client takes a signature: markdown docs, and parameters as offsets into the label
struct signature_format {
    bool markdown{true};
    bool label_offsets{true};
};

[[nodiscard]] auto signature_help(const mod::module_manager& manager,
                                  const sema::type_name_map& type_names,
                                  const mod::module_t&       module,
                                  source_location            target,
                                  signature_format           format = {}) -> json;

} // namespace ghoti::lsp
