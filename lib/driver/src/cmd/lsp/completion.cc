#include "driver/cmd/lsp/completion.hh"

#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "compiler/ast/attribute_docs.hh"
#include "compiler/ast/attributes.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/module/sema/index.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/type/names.hh"
#include "compiler/syntax/builtins.hh"
#include "compiler/syntax/keywords.hh"
#include "compiler/syntax/token_type.hh"
#include "driver/cmd/lsp/completion_context.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/resolve.hh"
#include "driver/cmd/lsp/signature_help.hh"
#include "driver/cmd/lsp/symbol_record.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "support/diagnostic.hh"
#include "support/string_utils.hh"

namespace ghoti::lsp {

auto completion_kind_of(const mod::module_t& module, const ast::decl_stmt& decl)
    -> completion_kind {
    if (decl.value) {
        if (module.ast.get_as_opt<ast::function_expr>(*decl.value)) {
            return completion_kind::FUNCTION;
        }
        if (module.ast.get_as_opt<ast::enum_expr>(*decl.value)) { return completion_kind::ENUM; }
        if (module.ast.get_as_opt<ast::struct_expr>(*decl.value) ||
            module.ast.get_as_opt<ast::union_expr>(*decl.value)) {
            return completion_kind::STRUCT;
        }
    }
    return decl.has_modifier(ast::decl_modifiers::MUT) ? completion_kind::VARIABLE
                                                       : completion_kind::CONSTANT;
}

// Whether analysis found the name at `name` to stand for a type
[[nodiscard]] static auto is_type_valued(const mod::module_t& module, ast::node_id name) -> bool {
    const auto type{module.get_sema_type_opt(name)};
    return type && type->get_kind() == sema::type_kind::TYPE;
}

auto declares_type(const mod::module_t& module, const ast::decl_stmt& decl) -> bool {
    if (is_type_valued(module, ast::node_id{decl.name})) { return true; }
    if (!decl.value) { return false; }
    const auto& tree{module.ast};
    if (tree.get_as_opt<ast::struct_expr>(*decl.value) ||
        tree.get_as_opt<ast::union_expr>(*decl.value) ||
        tree.get_as_opt<ast::enum_expr>(*decl.value) ||
        tree.get_as_opt<ast::interface_expr>(*decl.value)) {
        return true;
    }
    // A function returning `type` makes one when called
    const auto fn{tree.get_as_opt<ast::function_expr>(*decl.value)};
    return fn && module.source_of(fn->explicit_return_type) == "type";
}

namespace {

auto at_or_before(source_location a, source_location b) -> bool {
    return a.line < b.line || (a.line == b.line && a.column <= b.column);
}

// LSP's `CompletionItemTag.Deprecated` and `InsertTextFormat.Snippet`
constexpr i32 COMPLETION_TAG_DEPRECATED{1};
constexpr i32 INSERT_TEXT_SNIPPET{2};

constexpr auto COMMON_INTEGERS{std::to_array<std::string_view>(
    {"i8", "i16", "i32", "i64", "i128", "u8", "u16", "u32", "u64", "u128"})};

// Whether analysis typed the name at `name` as exactly `expected`
[[nodiscard]] auto is_typed_as(const mod::module_t&            module,
                               ast::node_id                    name,
                               stdx::option<const sema::type&> expected) -> bool {
    const auto type{module.get_sema_type_opt(name)};
    return expected && type && &*type == &*expected;
}

// How the signature of a builtin that makes a type ends
constexpr std::string_view RETURNS_TYPE{"): type"};

// Where a bare name is being written, which decides the keywords and names that fit
enum class name_place : u8 {
    TOP,        // The first word of a module-level declaration
    STATEMENT,  // The first word of a statement in a body
    EXPRESSION, // Inside an expression
    TYPE,       // Where a type is written
};

[[nodiscard]] auto name_place_of(const completion_context& context) noexcept -> name_place {
    if (context.place == completion_place::TYPE) { return name_place::TYPE; }
    if (!context.statement_start) { return name_place::EXPRESSION; }
    return context.top_level ? name_place::TOP : name_place::STATEMENT;
}

// Whether a keyword can be the word written at `place`
[[nodiscard]] auto keyword_fits(syntax::token_type_t keyword, name_place place) noexcept -> bool {
    using enum syntax::token_type_t;
    const bool in_body{place == name_place::STATEMENT};
    switch (keyword) {
    // What declares, at the top level or in a body
    case LET:
    case CONSTANT:
    case IMPORT:              return place == name_place::TOP || in_body;
    case PUBLIC:
    case EXPORT:
    case THREADLOCAL:
    case WEAK:
    case TEST:                return place == name_place::TOP;
    // What only a statement starts with
    case RETURN:
    case DEFER:
    case ERRDEFER:
    case YIELD:
    case LOOP:
    case FOR:
    case WHILE:
    case UNROLL:
    case CONTINUE:
    case BREAK:
    case ELSE:
    case DO:                  return in_body;
    // What makes a value, and so starts a statement too
    case BOOLEAN_TRUE:
    case BOOLEAN_FALSE:
    case IF:
    case MATCH:
    case NULLPTR:
    case UNDEFINED:
    case UNREACHABLE:
    case ASM:                 return in_body || place == name_place::EXPRESSION;
    case COMPTIME:            return place != name_place::TYPE;
    // What writes a type, which is a value as well
    case FUNCTION:
    case STRUCT:
    case ENUM:
    case UNION:
    case INTERFACE:
    case PACKED:
    case ISIZE_TYPE:
    case USIZE_TYPE:
    case F16_TYPE:
    case F32_TYPE:
    case F64_TYPE:
    case F80_TYPE:
    case F128_TYPE:
    case COMPTIME_INT_TYPE:
    case COMPTIME_FLOAT_TYPE:
    case BOOL_TYPE:
    case VOID_TYPE:
    case TYPE_TYPE:
    case NORETURN:
    case OPAQUE_TYPE:         return place != name_place::TOP;
    case EXTERN:              return place != name_place::STATEMENT;
    case IMPL:                return place == name_place::TOP || place == name_place::TYPE;
    // What only a type is written with
    case AUTO_TYPE:
    case MUT:
    case VOLATILE:
    case DYN:                 return place == name_place::TYPE;
    // `as`, `where` and `callconv` follow what they belong to and start nothing
    default:                  return false;
    }
}

// Every local name a bare identifier at `target` can stand for, a shadowed one left out
auto local_scope_completions(const mod::module_t&            module,
                             source_location                 target,
                             bool                            types_only = false,
                             stdx::option<const sema::type&> expected   = stdx::none) -> json {
    auto                                           out = json::array();
    ankerl::unordered_dense::set<std::string_view> named;
    for (const auto s : module.index.symbols().visible_at(module, target)) {
        // The module's own declarations are listed with their kinds by the caller
        using sema::index::symbol_kind;
        if (!s->scope || s->kind == symbol_kind::LABEL || s->kind == symbol_kind::IMPORT) {
            continue;
        }
        const auto name{module.ast.get_as<ast::identifier_expr>(s->name).name};
        if (!named.insert(name).second) { continue; }
        // A `T: type` parameter is typed as what its first instance was given
        const bool type_param{s->annotation && module.source_of(*s->annotation) == "type"};
        if (types_only && !type_param && !is_type_valued(module, s->name)) { continue; }

        // A local function or type keeps its kind, and any other local is a variable
        const auto decl{s->decl ? module.ast.get_as_opt<ast::decl_stmt>(*s->decl) : stdx::none};
        const auto kind{decl ? completion_kind_of(module, *decl) : completion_kind::VARIABLE};
        json       item = {
            {"label", std::string{name}},
            {"kind",
             std::to_underlying(kind == completion_kind::CONSTANT ? completion_kind::VARIABLE
                                                                  : kind)},
        };
        attach_symbol(item, {.owner = &module, .name = s->name});
        const bool fits{is_typed_as(module, s->name, expected)};
        out.push_back(
            ranked(std::move(item), fits ? completion_rank::EXPECTED : completion_rank::LOCAL));
    }
    return out;
}

[[nodiscard]] auto attribute_completions(const attribute_context& context) -> json {
    auto out = json::array();
    if (context.in_args_of) {
        if (!context.after_dot) { return out; }
        for (const auto variant : ast::attribute_enum_variants(*context.in_args_of)) {
            out.push_back({{"label", std::string{variant}}, {"kind", completion_kind::MEMBER}});
        }
        return out;
    }
    for (const auto& attribute : ast::all_attribute_docs()) {
        out.push_back({
            {"label", std::string{attribute.name}},
            {"kind", completion_kind::PROPERTY},
            {"detail", std::string{attribute.signature}},
            {"documentation", std::string{attribute.doc}},
        });
    }
    return out;
}

} // namespace

auto attribute_context_at(std::string_view source, source_location target)
    -> stdx::option<attribute_context> {
    const auto cursor{offset_of(source, target)};

    // The word under the cursor extends both ways, so hover sees all of it
    usize word_start{cursor};
    while (word_start > 0 && is_word_char(source[word_start - 1])) { --word_start; }
    usize word_end{cursor};
    while (word_end < source.size() && is_word_char(source[word_end])) { ++word_end; }

    const auto open{source.rfind("@[", word_start)};
    if (open == std::string_view::npos) { return stdx::none; }

    // Replay the list up to the word, skipping strings, to see what is still open
    usize                             depth{0}, last_name_start{0}, last_name_end{0};
    stdx::option<ast::attribute_kind> in_args_of;
    for (usize i{open + 2}; i < word_start; ++i) {
        const auto c{source[i]};
        if (c == '"') {
            for (++i; i < word_start && source[i] != '"'; ++i) {
                if (source[i] == '\\') { ++i; }
            }
            continue;
        }
        if (c == ']' && depth == 0) { return stdx::none; }
        if (c == ';' || c == '{' || c == '}') { return stdx::none; }
        if (c == '(') {
            if (depth++ == 0) {
                const auto name{
                    stdx::string::substr(source, last_name_start, last_name_end - last_name_start)};
                const auto spec{ast::attribute_spec_of(name)};
                in_args_of = spec ? stdx::option<ast::attribute_kind>{spec->kind} : stdx::none;
            }
        } else if (c == ')') {
            if (depth > 0 && --depth == 0) { in_args_of = stdx::none; }
        } else if (is_word_char(c) && (i == 0 || !is_word_char(source[i - 1]))) {
            last_name_start = i;
            last_name_end   = i;
            while (last_name_end < word_start && is_word_char(source[last_name_end])) {
                ++last_name_end;
            }
        }
    }

    return attribute_context{
        .in_args_of = depth > 0 ? in_args_of : stdx::none,
        .word       = stdx::string::substr(source, word_start, word_end - word_start),
        .after_dot  = word_start > 0 && source[word_start - 1] == '.',
    };
}

namespace {

using type_ref = stdx::option<const sema::type&>;

// A pattern position's type with any reference looked through, as patterns look through one
[[nodiscard]] auto matched_type(const sema::type& type) -> type_ref {
    if (const auto ref{type.get_data().as_opt<sema::types::reference>()}) {
        return type_ref{ref->underlying};
    }
    return type_ref{type};
}

// The name an entry of `.{ ... }` gives, none for a positional one
[[nodiscard]] auto entry_name(const ast::AST& tree, const ast::initializer_expr::initializer& entry)
    -> stdx::option<std::string_view> {
    if (!entry.member) { return stdx::none; }
    const auto& implicit{tree.get_as<ast::implicit_access_expr>(*entry.member)};
    return tree.get_as<ast::identifier_expr>(implicit.member).name;
}

// The type of the field `name` of a struct or union, looked through
template <typename Aggregate>
[[nodiscard]] auto field_type(const Aggregate& aggregate, std::string_view name) -> type_ref {
    const auto field{std::ranges::find(aggregate.field_names, name)};
    if (field == aggregate.field_names.end()) { return stdx::none; }
    return matched_type(
        aggregate.type_at(static_cast<usize>(field - aggregate.field_names.begin())));
}

// Walks a match's pattern from its values down to the part written at `target`
class pattern_walk {
  public:
    pattern_walk(const mod::module_t& module, source_location target)
        : module_{module}, tree_{module.ast}, target_{target} {}

    // What the pattern written at `target` matches, if it's inside a match's pattern
    [[nodiscard]] auto type_at() const -> type_ref {
        for (const auto id : tree_.nodes_of<ast::match_expr>()) {
            const auto& match{tree_.get_as<ast::match_expr>(id)};
            for (const auto& arm : match.arms) {
                for (const auto p : arm.patterns) {
                    if (holds(ast::node_id{p})) { return walk(match, ast::node_id{p}); }
                }
            }
        }
        return stdx::none;
    }

  private:
    [[nodiscard]] auto holds(ast::node_id id) const -> bool {
        return at_or_before(tree_.location_of(id), target_) &&
               at_or_before(target_, tree_.end_location_of(id));
    }

    [[nodiscard]] auto type_of(ast::node_id id) const -> type_ref {
        const auto known{module_.get_sema_type_opt(id)};
        if (!known) { return stdx::none; }
        return matched_type(*known);
    }

    [[nodiscard]] auto walk(const ast::match_expr& match, ast::node_id pattern) const -> type_ref {
        // A match on several values has no type until a pattern picks one of them
        const auto listed{tree_.get_as_opt<ast::initializer_expr>(ast::node_id{match.matcher})};
        const auto values{listed && !listed->object_type && !listed->initializers.empty()
                              ? stdx::option<const ast::initializer_expr&>{*listed}
                              : stdx::none};
        type_ref   type{values ? stdx::none : type_of(ast::node_id{match.matcher})};
        // Only the outermost pattern lists the values
        bool         listing{values.has_value()};
        ast::node_id at{pattern};
        while (true) {
            if (const auto bound{tree_.get_as_opt<ast::bound_pattern_expr>(at)}) {
                at = ast::node_id{bound->pattern};
            } else if (const auto through{tree_.get_as_opt<ast::reference_expr>(at)}) {
                at = ast::node_id{through->rhs};
            } else if (const auto init{tree_.get_as_opt<ast::initializer_expr>(at)}) {
                const auto [entry, element]{entry_at(*init, listing ? values : stdx::none, type)};
                if (!entry) { return element; }
                at      = *entry;
                type    = element;
                listing = false;
            } else if (const auto call{tree_.get_as_opt<ast::call_expr>(at)}; call && !listing) {
                const auto payload{payload_at(*call, type)};
                if (!payload) { return type; }
                at   = payload->first;
                type = payload->second;
            } else {
                return listing ? stdx::none : type;
            }
        }
    }

    // The entry of `.{ ... }` holding the target, and the type it matches. With no entry
    // holding it, the type of the gap the target is in
    [[nodiscard]] auto entry_at(const ast::initializer_expr&               init,
                                stdx::option<const ast::initializer_expr&> values,
                                type_ref                                   type) const
        -> std::pair<stdx::option<ast::node_id>, type_ref> {
        const auto& entries{init.initializers};
        usize       index{0};
        while (index < entries.size() && !holds(ast::node_id{entries[index].value}) &&
               at_or_before(tree_.end_location_of(ast::node_id{entries[index].value}), target_)) {
            ++index;
        }
        const bool inside{index < entries.size() && holds(ast::node_id{entries[index].value})};
        const auto name{inside ? entry_name(tree_, entries[index]) : stdx::none};
        const auto entry{inside ? stdx::option<ast::node_id>{ast::node_id{entries[index].value}}
                                : stdx::none};

        // One of the values a match lists, by name or by place
        if (values) {
            for (usize i{0}; i < values->initializers.size(); ++i) {
                const auto& value{values->initializers[i]};
                if (name ? entry_name(tree_, value) == name : i == index) {
                    return {entry, type_of(ast::node_id{value.value})};
                }
            }
            return {stdx::none, stdx::none};
        }

        // An array's element, or a struct's field
        if (!type) { return {stdx::none, stdx::none}; }
        if (const auto arr{type->get_data().as_opt<sema::types::array>()}) {
            return {entry, matched_type(arr->underlying)};
        }
        if (const auto st{type->get_data().as_opt<sema::types::struct_t>()}; st && name) {
            return {entry, field_type(*st, *name)};
        }
        return {stdx::none, stdx::none};
    }

    // The payload pattern of `.name(p)` holding the target, and the type it matches
    [[nodiscard]] auto payload_at(const ast::call_expr& call, type_ref type) const
        -> stdx::option<std::pair<ast::node_id, type_ref>> {
        const auto ut{type ? type->get_data().as_opt<sema::types::union_t>() : stdx::none};
        if (!ut) { return stdx::none; }

        const ast::node_id             callee{call.function};
        stdx::option<std::string_view> variant;
        if (const auto implicit{tree_.get_as_opt<ast::implicit_access_expr>(callee)}) {
            variant = tree_.get_as<ast::identifier_expr>(implicit->member).name;
        } else if (const auto dot{tree_.get_as_opt<ast::dot_expr>(callee)}) {
            variant = tree_.get_as<ast::identifier_expr>(dot->member).name;
        }
        if (!variant) { return stdx::none; }

        for (const auto& arg : call.arguments) {
            const auto value{arg.as_opt<ast::expr_handle>()};
            if (value && holds(ast::node_id{*value})) {
                return std::pair{ast::node_id{*value}, field_type(*ut, *variant)};
            }
        }
        return stdx::none;
    }

    const mod::module_t& module_;
    const ast::AST&      tree_;
    source_location      target_;
};

// After a `.` in a match pattern, the variants of the union or enum written there, else null
[[nodiscard]] auto pattern_completions(const mod::module_t& module, source_location target)
    -> json {
    const std::string_view source{module.source};
    auto                   word{offset_of(source, target)};
    while (word > 0 && is_word_char(source[word - 1])) { --word; }
    if (word == 0 || source[word - 1] != '.') { return nullptr; }

    const auto type{pattern_walk{module, target}.type_at()};
    if (!type) { return nullptr; }
    gsl::span<const std::string_view> names;
    if (const auto ut{type->get_data().as_opt<sema::types::union_t>()}) {
        names = ut->field_names;
    } else if (const auto et{type->get_data().as_opt<sema::types::enum_t>()}) {
        names = et->variant_names;
    } else {
        return nullptr;
    }

    auto out = json::array();
    for (const auto name : names) {
        out.push_back({{"label", std::string{name}}, {"kind", completion_kind::MEMBER}});
    }
    return out;
}

} // namespace

// Whether `target` is inside a closure's capture clause, which only names enclosing locals
[[nodiscard]] auto in_capture_clause(const mod::module_t& module, source_location target) -> bool {
    const auto& tree{module.ast};
    return std::ranges::any_of(tree.nodes_of<ast::function_expr>(), [&](ast::node_id id) {
        const auto& fn{tree.get_as<ast::function_expr>(id)};
        if (fn.captures.empty() || !fn.body) { return false; }
        const auto first{tree.location_of(ast::node_id{fn.captures.front().name})};
        const auto body{tree.location_of(ast::node_id{*fn.body})};
        return at_or_before(source_location{first.line, first.column > 5 ? first.column - 5 : 0},
                            target) &&
               !at_or_before(body, target);
    });
}

auto completion_items(const mod::module_t& module, source_location target) -> json {
    return completion_items(
        module, target, completion_context_at(std::string_view{module.source}, target));
}

auto expected_argument_type(const mod::module_manager& manager,
                            const mod::module_t&       module,
                            source_location            target) -> stdx::option<const sema::type&> {
    const auto call{call_context_at(std::string_view{module.source}, target)};
    if (!call) { return stdx::none; }
    std::vector<std::string_view> path;
    for (usize from{0}; from <= call->callee.size();) {
        const auto dot{std::min(call->callee.find('.', from), call->callee.size())};
        path.emplace_back(call->callee.substr(from, dot - from));
        from = dot + 1;
    }

    // The declaration is read as written, so a call still being typed finds it too
    const auto found{resolve_declaration(manager, module, path)};
    if (!found || !found->decl->value) { return stdx::none; }
    const auto& owner{*found->owner};
    const auto  fn{owner.ast.get_as_opt<ast::function_expr>(*found->decl->value)};
    if (!fn || call->active_parameter >= fn->parameters.size()) { return stdx::none; }
    // The parameter's name is typed as what it takes, where its annotation is typed as `type`
    return owner.get_sema_type_opt(ast::node_id{fn->parameters[call->active_parameter].name});
}

auto completion_items(const mod::module_t&            module,
                      source_location                 target,
                      const completion_context&       context,
                      stdx::option<const sema::type&> expected) -> json {
    PROFILE_FUNCTION();
    if (context.place == completion_place::NOWHERE ||
        context.place == completion_place::IMPORT_PATH) {
        return json::array();
    }
    // A library is imported by its name, and `std` is the one every build has
    if (context.import_name) {
        auto libraries = json::array();
        libraries.push_back({{"label", "std"}, {"kind", completion_kind::MODULE}});
        return libraries;
    }
    if (const auto attribute{attribute_context_at(std::string_view{module.source}, target)}) {
        return attribute_completions(*attribute);
    }

    // A builtin replaces what's typed of it, `@` included, which a client's own word leaves out
    const std::string_view source{module.source};
    const json             replaced = {{"start", client_position(source, context.replaced.start)},
                                       {"end", client_position(source, context.replaced.end)}};
    auto                   out      = json::array();
    const auto             add_builtin{[&](const syntax::builtin_doc& builtin) {
        // Its documentation is long, and comes when the client resolves the item
        out.push_back(ranked(
            {
                {"label", std::string{builtin.name}},
                {"kind", completion_kind::FUNCTION},
                {"detail", std::string{builtin.signature}},
                {"filterText", std::string{builtin.name}},
                {"textEdit", {{"range", replaced}, {"newText", std::string{builtin.name}}}},
                {"data", {{"builtin", std::string{builtin.name}}}},
            },
            completion_rank::BUILTIN));
    }};
    const auto             add_builtins{[&](bool types_only) {
        for (const auto& builtin : syntax::all_builtin_docs()) {
            if (!types_only || builtin.signature.ends_with(RETURNS_TYPE)) { add_builtin(builtin); }
        }
    }};

    switch (context.place) {
    case completion_place::BUILTIN:  add_builtins(false); return out;
    case completion_place::MEMBER:
    case completion_place::IMPLICIT:
    case completion_place::FIELD_NAME:
        // A `for` loop's captures are followed only by `.await`, which walks a stream
        if (context.after_for_captures) {
            out.push_back(ranked({{"label", "await"}, {"kind", completion_kind::KEYWORD}},
                                 completion_rank::KEYWORD));
            return out;
        }
        // Only what the `.` can name is offered, so nothing is when that isn't known
        if (auto variants = pattern_completions(module, target); !variants.is_null()) {
            return variants;
        }
        return out;
    default: break;
    }

    if (in_capture_clause(module, target)) { return local_scope_completions(module, target); }

    const auto place{name_place_of(context)};
    const bool types_only{place == name_place::TYPE};
    for (const auto& keyword : syntax::ALL_KEYWORDS) {
        if (!keyword_fits(keyword.type, place)) { continue; }
        out.push_back(
            ranked({{"label", std::string{keyword.name}}, {"kind", completion_kind::KEYWORD}},
                   completion_rank::KEYWORD));
    }
    // `async` and `gen` are words only before `fn`, so they're offered with it
    if (keyword_fits(syntax::token_type_t::FUNCTION, place)) {
        for (const auto kinded : {"async fn", "gen fn", "async gen fn"}) {
            out.push_back(ranked({{"label", kinded}, {"kind", completion_kind::KEYWORD}},
                                 completion_rank::KEYWORD));
        }
    }
    // `move` is a word only before the name it takes the value of
    if (keyword_fits(syntax::token_type_t::COMPTIME, place)) {
        out.push_back(ranked({{"label", "move"}, {"kind", completion_kind::KEYWORD}},
                             completion_rank::KEYWORD));
    }
    // A sized integer is a name, not a keyword, and these are the widths written most
    if (place != name_place::TOP) {
        for (const auto width : COMMON_INTEGERS) {
            out.push_back(
                ranked({{"label", std::string{width}}, {"kind", completion_kind::KEYWORD}},
                       completion_rank::KEYWORD));
        }
    }
    // A module's top level holds declarations, which name nothing but what `@cfg` gates
    if (place == name_place::TOP) {
        if (const auto cfg{syntax::builtin_doc_of(syntax::builtins::CFG.name)}) {
            add_builtin(*cfg);
        }
        return out;
    }
    add_builtins(types_only);

    // A module is named for what's in it, so it fits wherever a path can start
    out.push_back(
        ranked({{"label", "builtin"}, {"kind", completion_kind::MODULE}}, completion_rank::MODULE));
    for (const auto root_id : module.ast) {
        if (const auto import_node{module.ast.get_as_opt<ast::import_stmt>(root_id)}) {
            if (const auto named{import_node->get_name(module.ast)}) {
                out.push_back(ranked(
                    {{"label", std::string{named->second}}, {"kind", completion_kind::MODULE}},
                    completion_rank::MODULE));
            }
            continue;
        }
        const auto decl{module.ast.get_as_opt<ast::decl_stmt>(root_id)};
        if (!decl || decl->is_synthesized) { continue; }
        const auto name_ident{module.ast.get_as_opt<ast::identifier_expr>(decl->name)};
        if (!name_ident || (types_only && !declares_type(module, *decl))) { continue; }
        json item = {
            {"label", std::string{name_ident->name}},
            {"kind", std::to_underlying(completion_kind_of(module, *decl))},
        };
        attach_symbol(item, {.owner = &module, .name = ast::node_id{decl->name}});
        const bool fits{is_typed_as(module, ast::node_id{decl->name}, expected)};
        out.push_back(
            ranked(std::move(item), fits ? completion_rank::EXPECTED : completion_rank::DECLARED));
    }

    for (const auto item : local_scope_completions(module, target, types_only, expected)) {
        out.push_back(item);
    }
    return out;
}

auto ranked(json item, completion_rank rank) -> json {
    const auto label{item.value("label", "")};
    item.set("sortText", fmt::format("{}{}", std::to_underlying(rank), label));
    return item;
}

auto attach_symbol(json& item, const sema::index::symbol_ref& symbol) -> void {
    const auto& owner{*symbol.owner};
    const auto& symbols{owner.index.symbols()};
    // A key is 64 bits, which a JSON number doesn't hold exactly
    item.set("data",
             {{"path", owner.path.string()},
              {"key", std::to_string(symbols.key_of(owner, symbol.name))}});

    const auto declared{symbols.find(symbol.name)};
    const auto decl{declared && declared->decl
                        ? owner.ast.get_as_opt<ast::decl_stmt>(*declared->decl)
                        : stdx::none};
    if (decl && decl->attributes && decl->attributes->find(ast::attribute_kind::DEPRECATED)) {
        item.set("tags", json::array({COMPLETION_TAG_DEPRECATED}));
    }
}

auto symbol_of_data(const mod::module_manager& manager, json_view data)
    -> stdx::option<sema::index::symbol_ref> {
    const auto path{data.member("path").get_as_opt<std::string>()};
    const auto key{data.member("key").get_as_opt<std::string>()};
    if (!path || !key) { return stdx::none; }
    const auto owner{manager.find_loaded(std::filesystem::path{*path})};
    const auto parsed{string_utils::parse_int<u64>(*key)};
    if (!owner || !parsed) { return stdx::none; }
    const auto symbol{owner->index.symbols().find(*parsed)};
    if (!symbol) { return stdx::none; }
    return sema::index::symbol_ref{.owner = owner.get(), .name = symbol->name};
}

auto resolve_completion(const mod::module_manager& manager,
                        const sema::type_name_map& type_names,
                        json_view                  item,
                        bool                       markdown) -> json {
    PROFILE_FUNCTION();
    json       out{item};
    const auto data{item.member("data")};
    const auto document{[&](std::string text) {
        if (!text.empty()) {
            out.set("documentation",
                    {{"kind", markdown ? "markdown" : "plaintext"}, {"value", std::move(text)}});
        }
    }};

    if (const auto builtin{data.member("builtin").get_as_opt<std::string>()}) {
        if (const auto doc{syntax::builtin_doc_of(*builtin)}) { document(std::string{doc->doc}); }
        return out;
    }

    const auto symbol{symbol_of_data(manager, data)};
    const auto record{symbol ? record_of(*symbol) : stdx::none};
    if (!record) { return out; }

    // The list gave a signature where it had one, and anything else shows its type and value
    if (!item.contains("detail") || item.value("detail", "").empty()) {
        auto detail{record->type ? record->type->to_string(type_names) : std::string{}};
        if (record->value) { detail += fmt::format(" = {}", *record->value); }
        if (!detail.empty()) { out.set("detail", std::move(detail)); }
    }

    std::string text{record->doc.value_or(std::string_view{})};
    if (record->deprecation) {
        text += fmt::format("{}**Deprecated**{}{}",
                            text.empty() ? "" : "\n\n",
                            record->deprecation->empty() ? "" : ": ",
                            *record->deprecation);
    }
    document(std::move(text));
    return out;
}

auto with_call_snippets(json_view items, std::string_view source, source_location target) -> json {
    const auto cursor{offset_of(source, target)};
    const bool called{cursor < source.size() && source[cursor] == '('};
    auto       out = json::array();
    for (const auto item : items) {
        json       copy{item};
        const auto kind{item.value("kind", 0)};
        const bool callable{kind == std::to_underlying(completion_kind::FUNCTION) ||
                            kind == std::to_underlying(completion_kind::METHOD)};
        const auto label{item.value("label", "")};
        // A special form such as `@cfg` isn't called with its name's `(`
        const bool takes_parens{!label.starts_with('@') ||
                                item.value("detail", "").starts_with(label + "(")};
        if (callable && takes_parens && !called) {
            const auto text{fmt::format("{}($0)", label)};
            if (const auto edit{item.at_opt("textEdit")}) {
                json replaced{*edit};
                replaced.set("newText", text);
                copy.set("textEdit", std::move(replaced));
            } else {
                copy.set("insertText", text);
            }
            copy.set("insertTextFormat", INSERT_TEXT_SNIPPET);
        }
        out.push_back(std::move(copy));
    }
    return out;
}

} // namespace ghoti::lsp
