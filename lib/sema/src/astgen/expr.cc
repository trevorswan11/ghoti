#include <algorithm>
#include <array>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/util>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/expression.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/kind.hh"
#include "ast/primitive.hh"
#include "ast/statement.hh"
#include "module/sema/error.hh"
#include "sema/astgen/astgen.hh"
#include "sema/astgen/internal.hh"
#include "sema/fixes.hh"
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "support/diagnostic.hh"
#include "support/float128.hh"
#include "support/int128.hh"
#include "syntax/builtins.hh"
#include "syntax/keywords.hh"
#include "syntax/token_type.hh"

namespace ghoti::sema::astgen {

namespace {

using syntax::token_type_t;

[[nodiscard]] auto binary_tag(token_type_t op) -> stdx::option<tag> {
    switch (op) {
    case token_type_t::PLUS:          return tag::add;
    case token_type_t::MINUS:         return tag::sub;
    case token_type_t::STAR:          return tag::mul;
    case token_type_t::SLASH:         return tag::div;
    case token_type_t::PERCENT:       return tag::mod;
    case token_type_t::PLUS_PERCENT:  return tag::add_wrap;
    case token_type_t::MINUS_PERCENT: return tag::sub_wrap;
    case token_type_t::STAR_PERCENT:  return tag::mul_wrap;
    case token_type_t::PLUS_PIPE:     return tag::add_sat;
    case token_type_t::MINUS_PIPE:    return tag::sub_sat;
    case token_type_t::STAR_PIPE:     return tag::mul_sat;
    case token_type_t::SHL_PIPE:      return tag::shl_sat;
    case token_type_t::SHL_PERCENT:   return tag::shl_wrap;
    case token_type_t::SHL:           return tag::shl;
    case token_type_t::SHR:           return tag::shr;
    case token_type_t::BW_AND:        return tag::bit_and;
    case token_type_t::BW_OR:         return tag::bit_or;
    case token_type_t::CARET:         return tag::bit_xor;
    case token_type_t::EQ:            return tag::cmp_eq;
    case token_type_t::NEQ:           return tag::cmp_ne;
    case token_type_t::LT:            return tag::cmp_lt;
    case token_type_t::LT_EQ:         return tag::cmp_le;
    case token_type_t::GT:            return tag::cmp_gt;
    case token_type_t::GT_EQ:         return tag::cmp_ge;
    case token_type_t::PIPE_PIPE:     return tag::merge_enums;
    case token_type_t::PLUS_PLUS:     return tag::concat;
    default:                          return stdx::none;
    }
}

[[nodiscard]] auto unary_tag(token_type_t op) -> tag {
    switch (op) {
    case token_type_t::MINUS:         return tag::neg;
    case token_type_t::MINUS_PERCENT: return tag::neg_wrap;
    case token_type_t::BANG:          return tag::bool_not;
    case token_type_t::NOT:           return tag::bit_not;
    default:                          return tag::pos;
    }
}

[[nodiscard]] auto is_mut_reference(token_type_t t) -> bool {
    return t == token_type_t::AND_MUT || t == token_type_t::CARET_MUT ||
           t == token_type_t::AND_MUT_POLY || t == token_type_t::CARET_MUT_POLY;
}

[[nodiscard]] auto reference_flags(token_type_t t) -> u32 {
    u32 out{0};
    if (is_mut_reference(t)) { out |= flags::MUT; }
    if (t == token_type_t::AND_MUT_POLY || t == token_type_t::CARET_MUT_POLY) {
        out |= flags::POLY;
    }
    return out;
}

[[nodiscard]] auto limbs_of(u128 value) -> std::vector<u32> {
    std::vector<u32> limbs;
    for (u32 i{0}; i < 4; ++i) {
        limbs.emplace_back(static_cast<u32>((value >> (32U * i)) & u128{0xFFFFFFFFU}));
    }
    while (limbs.size() > 1 && limbs.back() == 0) { limbs.pop_back(); }
    return limbs;
}

[[nodiscard]] auto limbs_of(const big_int& value) -> std::vector<u32> {
    std::vector<u32> limbs;
    const auto       width{value.unsigned_bits().value_or(value.signed_bits())};
    for (const auto word : value.to_words(width)) {
        limbs.emplace_back(static_cast<u32>(word & 0xFFFFFFFFU));
        limbs.emplace_back(static_cast<u32>(word >> 32U));
    }
    while (limbs.size() > 1 && limbs.back() == 0) { limbs.pop_back(); }
    return limbs;
}

[[nodiscard]] auto well_known_int(std::string_view name) -> stdx::option<well_known> {
    if (name == "u8") { return well_known::u8_type; }
    if (name == "i8") { return well_known::i8_type; }
    if (name == "u16") { return well_known::u16_type; }
    if (name == "i16") { return well_known::i16_type; }
    if (name == "u32") { return well_known::u32_type; }
    if (name == "i32") { return well_known::i32_type; }
    if (name == "u64") { return well_known::u64_type; }
    if (name == "i64") { return well_known::i64_type; }
    if (name == "u128") { return well_known::u128_type; }
    if (name == "i128") { return well_known::i128_type; }
    return stdx::none;
}

[[nodiscard]] auto c_type(std::string_view name) -> stdx::option<well_known> {
    if (name == "c_char") { return well_known::c_char_type; }
    if (name == "c_short") { return well_known::c_short_type; }
    if (name == "c_ushort") { return well_known::c_ushort_type; }
    if (name == "c_int") { return well_known::c_int_type; }
    if (name == "c_uint") { return well_known::c_uint_type; }
    if (name == "c_long") { return well_known::c_long_type; }
    if (name == "c_ulong") { return well_known::c_ulong_type; }
    if (name == "c_longlong") { return well_known::c_longlong_type; }
    if (name == "c_ulonglong") { return well_known::c_ulonglong_type; }
    if (name == "c_longdouble") { return well_known::c_longdouble_type; }
    if (name == "c_va_list") { return well_known::c_va_list_type; }
    return stdx::none;
}

[[nodiscard]] auto keyword_type(token_type_t t) -> stdx::option<well_known> {
    switch (t) {
    case token_type_t::ISIZE_TYPE:          return well_known::isize_type;
    case token_type_t::USIZE_TYPE:          return well_known::usize_type;
    case token_type_t::F16_TYPE:            return well_known::f16_type;
    case token_type_t::F32_TYPE:            return well_known::f32_type;
    case token_type_t::F64_TYPE:            return well_known::f64_type;
    case token_type_t::F80_TYPE:            return well_known::f80_type;
    case token_type_t::F128_TYPE:           return well_known::f128_type;
    case token_type_t::COMPTIME_INT_TYPE:   return well_known::comptime_int_type;
    case token_type_t::COMPTIME_FLOAT_TYPE: return well_known::comptime_float_type;
    case token_type_t::BOOL_TYPE:           return well_known::bool_type;
    case token_type_t::VOID_TYPE:           return well_known::void_type;
    case token_type_t::TYPE_TYPE:           return well_known::type_type;
    case token_type_t::AUTO_TYPE:           return well_known::auto_type;
    case token_type_t::OPAQUE_TYPE:         return well_known::opaque_type;
    case token_type_t::NORETURN:            return well_known::noreturn_type;
    case token_type_t::UNDEFINED:           return well_known::undefined_type;
    case token_type_t::NULLPTR:             return well_known::nullptr_type;
    default:                                return stdx::none;
    }
}

// A pattern node that refines rather than compares
[[nodiscard]] auto is_structural_pattern(ast::node_id id) -> bool {
    using ast::node_kind;
    switch (id.get_kind()) {
    case node_kind::DISCARDED:
    case node_kind::CAPTURE_PATTERN_EXPRESSION:
    case node_kind::BOUND_PATTERN_EXPRESSION:
    case node_kind::INITIALIZER_EXPRESSION:
    case node_kind::RANGE_EXPRESSION:           return true;
    default:                                    return false;
    }
}

// Whether a pattern captures by reference or pointer anywhere inside it
[[nodiscard]] auto pattern_aliases(const ast::AST& tree, ast::node_id id) -> bool {
    const auto aliasing{
        [](const ast::capture_t& c) { return c.modifier.is_ref() || c.modifier.is_ptr(); }};
    if (const auto capture{tree.get_as_opt<ast::capture_pattern_expr>(id)}) {
        return aliasing(capture->capture);
    }

    if (const auto bound{tree.get_as_opt<ast::bound_pattern_expr>(id)}) {
        return aliasing(bound->capture) || pattern_aliases(tree, bound->pattern);
    }

    if (const auto init{tree.get_as_opt<ast::initializer_expr>(id)}) {
        return std::ranges::any_of(init->initializers, [&](const auto& entry) {
            return pattern_aliases(tree, entry.value);
        });
    }

    if (const auto call{tree.get_as_opt<ast::call_expr>(id)}) {
        return std::ranges::any_of(call->arguments, [&](const auto& arg) {
            const auto value{arg.template as_opt<ast::expr_handle>()};
            return value && pattern_aliases(tree, *value);
        });
    }

    return false;
}

} // namespace

// By spelling, since no user name can be spelled like a primitive type and some positions hand
// a primitive over as a plain identifier
auto generator::primitive_named(std::string_view name, token_type_t type, source src)
    -> stdx::option<ref> {
    if (syntax::token_type::is_int_type_lexeme(name)) {
        if (const auto known{well_known_int(name)}) { return to_ref(*known); }
        const bool is_signed{name.front() == 'i'};
        u32        bits{0};
        for (const char c : stdx::string::substr(name, 1)) {
            bits = (bits * 10) + static_cast<u32>(c - '0');
        }
        return add_pl(
            tag::int_type, writer().u32_field(bits).u32_field(is_signed ? 1U : 0U), std::move(src));
    }
    if (const auto known{c_type(name)}) { return to_ref(*known); }
    if (const auto known{keyword_type(type)}) { return to_ref(*known); }
    if (const auto keyword{syntax::get_keyword_opt(name)}) {
        if (const auto known{keyword_type(*keyword)}) { return to_ref(*known); }
    }
    return stdx::none;
}

auto generator::synthesized_location(const ast::decl_stmt& decl) const
    -> stdx::option<source_location> {
    if (!decl.is_synthesized || !ast::wrapped_name(name_of(decl.name))) { return stdx::none; }
    return location_of(decl.name);
}

auto generator::is_synthesized_name(const source& at) const -> bool {
    return synthesized_at_ &&
           at.visit([&](auto id) { return ast_.location_of(id) == *synthesized_at_; });
}

auto generator::note_name(const source& use, const binding& b) -> void {
    if (is_synthesized_name(use)) { return; }
    if (b.kind == binding_kind::DECL) {
        const auto node{out_.decl_at(*b.decl).node};
        if (!node) { return; }
        if (const auto stmt{ast_.get_as_opt<ast::decl_stmt>(*node)}) {
            names_.emplace_back(name_use{.use = use, .name = ast::node_id{stmt->name}});
        } else if (const auto import{ast_.get_as_opt<ast::import_stmt>(*node)}) {
            if (const auto named{import->get_binding(ast_)}) {
                names_.emplace_back(name_use{.use = use, .name = ast::node_id{named->first}});
            }
        }
        return;
    }

    if (!b.name_node) { return; }
    names_.emplace_back(name_use{.use = use, .name = b.name_node});
}

auto generator::note_declared(ast::node_id name) -> void {
    if (is_synthesized_name(name)) { return; }
    names_.emplace_back(name_use{.use = source{name}, .name = stdx::none});
}

auto generator::identifier(const source& src, source_location at, std::string_view name, use u)
    -> place_result {
    const auto found{lookup(name)};
    if (const auto hit{found.as_opt<lookup_hit>()}) {
        const auto& b{hit->found};
        note_name(src, b);
        if (!step_frames_.empty()) { ++step_frames_.back().uses[name]; }
        switch (b.kind) {
        case binding_kind::DECL:
            if (u != use::VALUE && b.mutable_decl) {
                return {add_un(tag::decl_ref, stdx::none, std::to_underlying(*b.decl), src), true};
            }
            return {add_un(tag::decl_val, stdx::none, std::to_underlying(*b.decl), src), false};
        case binding_kind::FIELD:
            report(at,
                   sema::error::UNDECLARED_IDENTIFIER,
                   "'{0}' is a field; access it through an instance, e.g. `self.{0}`",
                   name);
            return {add(tag::poison, {}, src), false};
        case binding_kind::LABEL: break;
        case binding_kind::VALUE:
        case binding_kind::PLACE: {
            const bool is_place{b.kind == binding_kind::PLACE};
            if (u == use::MUTATE && !in_match_alias_) {
                // A capture listed as a copy or a shared read can't be written
                const auto listed{std::ranges::find_if(hit->crossed, [&](const auto& boundary) {
                    const auto entry{boundary->listed.find(name)};
                    if (entry == boundary->listed.end()) { return false; }
                    // A part may be a `mut` field, or reached through a reference, which Sema knows
                    const auto how{entry->second.how};
                    return !writing_part_ && (how == ast::closure_capture::mode::COPY ||
                                              how == ast::closure_capture::mode::MOVE ||
                                              how == ast::closure_capture::mode::SHARED);
                })};
                if (listed != hit->crossed.end() ||
                    (b.is_capture_copy && hit->crossed.empty() && !writing_part_)) {
                    const bool shared{listed != hit->crossed.end() &&
                                      (*listed)->listed.at(name).how ==
                                          ast::closure_capture::mode::SHARED};
                    report(at,
                           sema::error::ASSIGNMENT_TO_CONST,
                           "'{0}' is captured {1}; capture 'mut {0}' to keep a copy the closure "
                           "can change, or '&mut {0}' to change the original",
                           name,
                           shared ? "shared read-only" : "by copy");
                    if (!hit->crossed.empty()) { DISCARD(capture_ref(*hit, use::VALUE, src)); }
                    return {add(tag::poison, {}, src), false};
                }
                note_write(b, at);
            }
            note_closure_use(b, at);
            // An impl applies wherever its target is used, so it can't reach into a function
            if (std::ranges::any_of(hit->crossed, [](const auto& s) { return s->is_impl; })) {
                report(at,
                       sema::error::ORPHAN_IMPL,
                       "An `impl` is a module-level item, so it can't name '{}', which is local "
                       "to the enclosing function; declare it at module level",
                       name);
                return {add(tag::poison, {}, src), false};
            }
            if (!hit->crossed.empty()) {
                const bool loaded{is_place && u == use::VALUE};
                return {capture_ref(*hit, u, src), is_place && !loaded};
            }
            if (is_place && u == use::VALUE) { return {add_un(tag::load, b.value, 0, src), false}; }
            const auto inst{as_inst(b.value)};
            if (inst && out_.tag_of(*inst) == tag::param) { ++param_reads_; }
            return {bound_value(b, src), is_place};
        }
        }
    }
    if (const auto early{found.as_opt<used_before_declaration>()}) {
        sema::diagnostic reported{fmt::format("'{}' is used before its declaration", name),
                                  sema::error::ILLEGAL_FIELD_ORDER_DEPENDENCY,
                                  at};
        if (early->from_type && !early->from_type->empty()) {
            reported.with_note(fmt::format(
                "declare '{}' before '{}', or both inside one struct if each names the other as a "
                "struct's members can name each other in any order",
                name,
                *early->from_type));
        }
        diags_.emplace_back(std::move(reported));
        return {add(tag::poison, {}, src), false};
    }
    if (name == "builtin") {
        names_.emplace_back(name_use{.use = src, .undeclared = true});
        return {to_ref(well_known::builtin_module), false};
    }
    if (prunable_depth_ > 0 || impl_depth_ > 0) {
        return {add_str(tag::undeclared, name, src), false};
    }
    // A name one slip away from one in scope is offered, and `std` is one import away
    std::vector<std::string_view> candidates;
    for (const auto& enclosing : scopes_) {
        for (const auto& bound : enclosing->bindings) { candidates.emplace_back(bound.name); }
        for (const auto& [later, declared_at] : enclosing->later) {
            candidates.emplace_back(later);
        }
    }
    sema::diagnostic reported{fmt::format("Use of undeclared identifier '{}'", name),
                              sema::error::UNDECLARED_IDENTIFIER,
                              at};
    const auto help{spelling_help_for(name, {at, {at.line, at.column + name.size()}}, candidates)};
    if (test_only_names_.contains(name)) {
        reported.with_note(
            fmt::format("'{}' is declared `@[testing]`, so only test builds compile it", name));
    } else if (help.note) {
        reported.with_note(help.note->text);
    }
    for (const auto& fix : help.fixes) {
        reported.with_fix(fix.title, fix.edits, fix.applicability);
    }
    if (name == "std") { reported.with_fix("Import std", {import_edit(mod_, "import std;")}); }
    diags_.emplace_back(std::move(reported));
    return {add(tag::poison, {}, src), false};
}

auto generator::identifier_node(ast::node_id id, use u) -> place_result {
    const auto& ident{ast_.get_as<ast::identifier_expr>(id)};
    const auto  token{id.get_token_type()};
    if (token == token_type_t::IDENT && lookup(ident.name).is<lookup_hit>()) {
        return identifier(id, location_of(id), ident.name, u);
    }
    if (const auto prim{primitive_named(ident.name, token, id)}) { return {*prim, false}; }
    if (const auto builtin{id.get_builtin()}) {
        return {add_un(tag::builtin_ref, {}, static_cast<u32>(*builtin), id), false};
    }
    return identifier(id, location_of(id), ident.name, u);
}

auto generator::move_expr(ast::node_id id, const ast::move_expr& node) -> ref {
    const auto at{location_of(id)};
    // `move p.a.b` takes a field out of the local `p`
    auto root{node.rhs};
    while (const auto part{ast_.get_as_opt<ast::dot_expr>(root)}) { root = part->object; }
    const bool whole{node.rhs.is<ast::identifier_expr>()};
    const auto named{ast_.get_as_opt<ast::identifier_expr>(root)};
    if (!named) {
        report(at,
               sema::error::ILLEGAL_MOVE,
               "`move` takes a local, a parameter or a field of one; take an element with "
               "`std.mem.replace`, which leaves a value in its place");
        DISCARD(expr(node.rhs));
        return add(tag::poison, {}, id);
    }

    const auto found{lookup(named->name)};
    const auto hit{found.as_opt<lookup_hit>()};
    const bool is_local{
        hit && (hit->found.kind == binding_kind::VALUE || hit->found.kind == binding_kind::PLACE)};
    const auto binding{is_local ? as_inst(hit->found.value) : stdx::none};
    const bool movable{binding && hit->crossed.empty() &&
                       (out_.tag_of(*binding) == tag::alloc_mut ||
                        out_.tag_of(*binding) == tag::let_value ||
                        out_.tag_of(*binding) == tag::param || out_.tag_of(*binding) == tag::bind)};
    if (!movable) {
        const bool captured{is_local && !hit->crossed.empty()};
        if (captured) {
            const auto& listed{hit->crossed.front()->listed};
            const auto  entry{listed.find(named->name)};
            using enum ast::closure_capture::mode;
            if (entry != listed.end() &&
                (entry->second.how == MOVE || entry->second.how == MOVE_OWNED)) {
                report(at,
                       sema::error::ILLEGAL_MOVE,
                       "'{0}' can't be moved out of the closure that captured it, which may be "
                       "called again; lend it as `&{0}` or `&mut {0}`, or capture an `Option` and "
                       "take the value with `std.mem.replace`",
                       named->name);
                DISCARD(expr(node.rhs));
                return add(tag::poison, {}, id);
            }
        }
        report(at,
               sema::error::ILLEGAL_MOVE,
               "`move` takes a local or a parameter of the function it is in, and '{}' {}",
               named->name,
               captured ? "belongs to an enclosing function; capture it with `move` instead"
                        : "isn't one");
        DISCARD(expr(node.rhs));
        return add(tag::poison, {}, id);
    }

    if (!whole) { return add_un(tag::move, place(node.rhs, use::PLACE).value, 0, id); }
    note_name(source{ast::node_id{node.rhs}}, hit->found);
    note_closure_use(hit->found, at);
    if (out_.tag_of(*binding) == tag::param) { ++param_reads_; }
    return add_un(tag::move, hit->found.value, 0, id);
}

auto generator::expr(ast::expr_handle h) -> ref { return with_regions(unregioned_expr(h), h); }

auto generator::unregioned_expr(ast::expr_handle h) -> ref {
    const ast::node_id id{h};
    using ast::node_kind;
    switch (id.get_kind()) {
    case node_kind::IDENTIFIER_EXPRESSION: return identifier_node(id, use::VALUE).value;
    case node_kind::STRING_EXPRESSION:
        return add_str(tag::str, ast_.get_as<ast::string_expr>(id).value, id);
    case node_kind::INT_LITERAL_EXPRESSION:   return int_literal(id);
    case node_kind::FLOAT_LITERAL_EXPRESSION: {
        // A suffixed literal rounds once into its own format, straight from its digits
        const auto& lit{ast_.get_as<ast::float_literal_expr>(id)};
        const auto  format{lit.suffix.value_or(float_format::QUAD)};
        const auto  suffix{
            lit.suffix.transform([](float_format f) -> u32 { return std::to_underlying(f); })};
        return add_pl(
            tag::float_lit,
            writer().words_field(limbs_of(lit.value_in(format).bits())).index_field(suffix),
            id);
    }
    case node_kind::BOOL_EXPRESSION:
        return to_ref(id.get_token_type() == token_type_t::BOOLEAN_TRUE ? well_known::bool_true
                                                                        : well_known::bool_false);
    case node_kind::VOID_EXPRESSION:        return to_ref(well_known::void_value);
    case node_kind::UNDEFINED_EXPRESSION:   return to_ref(well_known::undefined);
    case node_kind::NULLPTR_EXPRESSION:     return to_ref(well_known::nullptr_value);
    case node_kind::UNREACHABLE_EXPRESSION: return add(tag::unreachable, {}, id);
    case node_kind::ERROR_EXPRESSION:
        // What did read is still checked, so the editor has its types
        if (const auto partial{ast_.get_as<ast::error_expr>(id).partial}) {
            DISCARD(expr(*partial));
        }
        return add(tag::poison, {}, id);
    case node_kind::AWAIT_EXPRESSION: return await_expr(id, ast_.get_as<ast::await_expr>(id));
    case node_kind::MOVE_EXPRESSION:  return move_expr(id, ast_.get_as<ast::move_expr>(id));
    case node_kind::IMPLICIT_ACCESS_EXPRESSION:
        return add_str(
            tag::implicit_access, name_of(ast_.get_as<ast::implicit_access_expr>(id).member), id);
    case node_kind::COMPTIME_EXPRESSION: {
        if (ast_.get_as<ast::comptime_expr>(id).rhs.is<ast::function_expr>()) {
            report(location_of(id),
                   sema::error::COMPTIME_EVALUATION_FAILED,
                   "Redundant 'comptime': a function literal is already known at compile time");
            return to_ref(well_known::undefined);
        }

        std::vector<inst_id> body;
        {
            const body_guard guard{*this, body};
            yields(expr(ast_.get_as<ast::comptime_expr>(id).rhs), id);
        }
        return add_pl(tag::block_comptime, writer().str_field({}).body_field(body), id);
    }
    case node_kind::REFERENCE_EXPRESSION:
    case node_kind::ADDRESS_OF_EXPRESSION: {
        const auto rhs{id.is<ast::reference_expr>() ? ast_.get_as<ast::reference_expr>(id).rhs
                                                    : ast_.get_as<ast::address_of_expr>(id).rhs};
        const auto bits{reference_flags(id.get_token_type())};
        const auto operand{place(rhs, (bits & flags::MUT) != 0 ? use::MUTATE : use::PLACE)};
        return add_pl(id.is<ast::reference_expr>() ? tag::ref_of : tag::address_of,
                      writer()
                          .ref_field(operand.value)
                          .u32_field(bits | (operand.is_place ? flags::PLACE : 0U)),
                      id);
    }
    case node_kind::DEREFERENCE_EXPRESSION:
        return add_un(tag::deref, expr(ast_.get_as<ast::dereference_expr>(id).rhs), 0, id);
    case node_kind::UNARY_EXPRESSION:
        return add_un(
            unary_tag(id.get_token_type()), expr(ast_.get_as<ast::unary_expr>(id).rhs), 0, id);
    case node_kind::STRUCT_EXPRESSION: return struct_decl(id, ast_.get_as<ast::struct_expr>(id));
    case node_kind::UNION_EXPRESSION:  return union_decl(id, ast_.get_as<ast::union_expr>(id));
    case node_kind::ENUM_EXPRESSION:   return enum_decl(id, ast_.get_as<ast::enum_expr>(id));
    case node_kind::INTERFACE_EXPRESSION:
        return interface_decl(id, ast_.get_as<ast::interface_expr>(id));
    case node_kind::TYPE_EXPRESSION:            return type(ast_.get_as<ast::type_expr>(id).type);
    // A capture only belongs in a pattern, which a destructuring this lowering missed may hold
    case node_kind::CAPTURE_PATTERN_EXPRESSION:
    case node_kind::BOUND_PATTERN_EXPRESSION:
        report(location_of(id),
               sema::error::ILLEGAL_MATCH_PATTERN,
               "A capture like `|x|` belongs in a `match` arm or a destructuring pattern, where it "
               "names a part of the value");
        return to_ref(well_known::undefined);
    default: break;
    }
    return ast_[id].visit([&](const auto& node) -> ref {
        if constexpr (requires { lower_node(id, node); }) {
            return lower_node(id, node);
        } else {
            UNREACHABLE("every expression kind has a lowering");
        }
    });
}

auto generator::int_literal(ast::node_id id) -> ref {
    const auto& lit{ast_.get_as<ast::int_literal_expr>(id)};
    const bool  plain{!lit.is_big && !lit.width && !lit.is_signed && !lit.is_size && !lit.is_char &&
                      lit.value <= u128{~u64{0}}};
    if (plain) {
        data d{};
        d.int_value = static_cast<u64>(lit.value);
        return add(tag::int_value, d, id);
    }
    u32 bits{0};
    if (lit.is_signed) { bits |= flags::INT_SIGNED; }
    if (lit.is_size) { bits |= flags::INT_SIZE; }
    if (lit.is_char) { bits |= flags::INT_CHAR; }
    if (lit.is_big) { bits |= flags::INT_BIG; }
    const auto limbs{lit.is_big ? limbs_of(lit.exact_value()) : limbs_of(lit.value)};
    const auto width{lit.width.transform([](u16 w) -> u32 { return w; })};
    return add_pl(tag::int_lit, writer().words_field(limbs).index_field(width).u32_field(bits), id);
}

auto generator::optional_expr(stdx::option<ast::expr_handle> h) -> stdx::option<ref> {
    if (!h) { return stdx::none; }
    return expr(*h);
}

auto generator::field_builtin_name(ast::node_id id) const -> stdx::option<std::string_view> {
    const auto call{ast_.get_as_opt<ast::call_expr>(id)};
    if (!call || call->arguments.size() != 2) { return stdx::none; }
    const ast::node_id callee{call->function};
    if (callee.get_builtin() != syntax::builtin_t::FIELD || !callee.is<ast::identifier_expr>()) {
        return stdx::none;
    }

    const auto object{call->arguments[0].as_opt<ast::expr_handle>()};
    const auto name{call->arguments[1].as_opt<ast::expr_handle>()};
    const auto text{name ? ast_.get_as_opt<ast::string_expr>(*name) : stdx::none};
    if (!object || !text) { return stdx::none; }
    return text->value;
}

auto generator::place_of_part(ast::expr_handle h, use u) -> place_result {
    const auto outer{std::exchange(writing_part_, u == use::MUTATE)};
    const auto restore{gsl::finally([&] { writing_part_ = outer; })};
    return place(h, u);
}

auto generator::place(ast::expr_handle h, use u, bool assigned) -> place_result {
    const ast::node_id id{h};
    const auto         inner{u == use::MUTATE ? use::MUTATE : use::PLACE};
    const u32          mutated{u == use::MUTATE ? flags::MUTATED : 0U};
    if (id.is<ast::identifier_expr>()) { return identifier_node(id, u); }
    if (const auto dot{ast_.get_as_opt<ast::dot_expr>(id)}) {
        const auto object{place_of_part(dot->object, inner)};
        return {add_pl(tag::field_ptr,
                       writer()
                           .ref_field(object.value)
                           .str_field(name_of(dot->member))
                           .u32_field((object.is_place ? flags::PLACE : 0U) |
                                      (assigned ? flags::ASSIGNED : 0U) | mutated |
                                      (dot->is_proven ? flags::PROVEN : 0U)),
                       id),
                true};
    }
    if (const auto index{ast_.get_as_opt<ast::index_expr>(id)};
        index && !index->index.is<ast::range_expr>()) {
        const auto object{place_of_part(index->array, inner)};
        const auto at{expr(index->index)};
        return {add_pl(tag::elem_ptr,
                       writer()
                           .ref_field(object.value)
                           .ref_field(at)
                           .u32_field((object.is_place ? flags::PLACE : 0U) | mutated),
                       id),
                true};
    }
    // `@field(x, "name")` names the field as `x.name` does
    if (const auto name{field_builtin_name(id)}) {
        const auto& call{ast_.get_as<ast::call_expr>(id)};
        const auto  object{place_of_part(call.arguments[0].as<ast::expr_handle>(), inner)};
        return {add_pl(tag::field_ptr,
                       writer()
                           .ref_field(object.value)
                           .str_field(*name)
                           .u32_field((object.is_place ? flags::PLACE : 0U) |
                                      (assigned ? flags::ASSIGNED : 0U) | mutated),
                       id),
                true};
    }
    // `*p` names what `p` points at, checked before anything stored there is computed
    if (const auto deref{ast_.get_as_opt<ast::dereference_expr>(id)}) {
        return {add_un(tag::deref, expr(deref->rhs), flags::DEREF_PLACE, id), true};
    }
    return {expr(h), false};
}

auto generator::lower_node(ast::node_id id, const ast::binary_expr& node) -> ref {
    const auto op{id.get_token_type()};
    if (op == token_type_t::BOOLEAN_AND || op == token_type_t::BOOLEAN_OR) {
        // The first instruction the left side adds to this body
        const auto before{body_->size()};
        const auto lhs{expr(node.lhs)};
        const auto lhs_start{body_->size() > before ? stdx::option<inst_id>{(*body_)[before]}
                                                    : stdx::none};
        return add_pl(
            op == token_type_t::BOOLEAN_AND ? tag::bool_and : tag::bool_or,
            writer().ref_field(lhs).body_field(runtime_body(node.rhs)).inst_field(lhs_start),
            id);
    }
    const auto lhs{expr(node.lhs)};
    const auto rhs{expr(node.rhs)};
    const auto t{binary_tag(op)};
    ASSERT(t, "every binary operator the parser accepts has a UIR tag");
    return add_bin(*t, lhs, rhs, id);
}

auto generator::lower_node(ast::node_id id, const ast::assignment_expr& node) -> ref {
    const auto op{id.get_token_type()};

    // `a[i..j] = v` and `*a[i..j] = v` take the range apart before the source is computed
    const auto deref{ast_.get_as_opt<ast::dereference_expr>(node.lhs)};
    const auto range_lhs{deref ? deref->rhs : node.lhs};
    if (const auto index{ast_.get_as_opt<ast::index_expr>(range_lhs)};
        index && index->index.is<ast::range_expr>()) {
        if (syntax::token_type::get_compound_base_op(op)) {
            report(location_of(id),
                   sema::error::TYPE_MISMATCH,
                   "A slice range can only be the target of a plain `=` copy");
            return to_ref(well_known::void_value);
        }
        const auto view{add_un(tag::mem_view, expr(range_lhs), MEM_VIEW_RANGE, id)};
        DISCARD(add_bin(tag::store, view, expr(node.rhs), id));
        return to_ref(well_known::void_value);
    }

    const auto target{place(node.lhs, use::MUTATE, true)};
    ref        value{};
    if (const auto base{syntax::token_type::get_compound_base_op(op)}) {
        const auto current{target.is_place ? add_un(tag::load, target.value, 0, id) : target.value};
        const auto rhs{expr(node.rhs)};
        const auto t{binary_tag(*base)};
        ASSERT(t, "every compound assignment's operator has a UIR tag");
        value = add_bin(*t, current, rhs, id);
    } else {
        value = expr(node.rhs);
    }
    DISCARD(add_bin(tag::store, target.value, value, id));
    return to_ref(well_known::void_value);
}

auto generator::call_args(const ast::call_expr& call)
    -> std::pair<std::vector<ref>, std::vector<u32>> {
    std::vector<ref> args;
    std::vector<u32> pack_mask((call.arguments.size() + 31) / 32, 0);
    for (usize i{0}; i < call.arguments.size(); ++i) {
        args.emplace_back(
            call.arguments[i].visit([this](ast::expr_handle e) { return expr(e); },
                                    [this](ast::explicit_type_id t) { return type(t); }));
        if (i < call.pack_expansions.size() && call.pack_expansions[i]) {
            pack_mask[i / 32] |= 1U << (i % 32);
        }
    }
    return {std::move(args), std::move(pack_mask)};
}

auto generator::call(const source& src, source_location, const ast::call_expr& node) -> ref {
    // `Tokens<'a>(u8)` gives its regions to the type it makes
    const auto args{ast_.region_args_of(node.function)};
    const auto called{unregioned_call(src, node)};
    return given_regions(called, args, src);
}

auto generator::unregioned_call(const source& src, const ast::call_expr& node) -> ref {
    const ast::node_id callee{node.function};
    if (const auto builtin{callee.get_builtin()}; builtin && callee.is<ast::identifier_expr>()) {
        if (node.modifier) {
            report(location_of(callee),
                   sema::error::TYPE_MISMATCH,
                   "'@call' calls a function; a builtin isn't one");
            return to_ref(well_known::undefined);
        }
        return builtin_call(src, callee, *builtin, node);
    }

    const auto modifier{optional_expr(node.modifier)};
    if (const auto dot{ast_.get_as_opt<ast::dot_expr>(callee)}) {
        const auto object{place(dot->object, use::PLACE)};
        // The first instruction the arguments lower to
        const auto before{out_.instruction_count()};
        auto [args, mask]{call_args(node)};
        const auto args_start{out_.instruction_count() > before
                                  ? stdx::option<inst_id>{inst_id{before}}
                                  : stdx::none};
        const auto called{add_pl(tag::field_call,
                                 writer()
                                     .ref_field(object.value)
                                     .str_field(name_of(dot->member))
                                     .u32_field(object.is_place ? flags::PLACE : 0U)
                                     .ref_field(modifier)
                                     .refs_field(args)
                                     .words_field(mask)
                                     .inst_field(args_start),
                                 src)};

        // A method taking `&mut self` writes the variable it's called on, after the arguments
        if (!object.is_place) { return called; }
        auto root{dot->object};
        while (true) {
            if (const auto part{ast_.get_as_opt<ast::dot_expr>(root)}) {
                root = part->object;
            } else if (const auto element{ast_.get_as_opt<ast::index_expr>(root)}) {
                root = element->array;
            } else {
                break;
            }
        }
        if (const auto ident{ast_.get_as_opt<ast::identifier_expr>(root)}) {
            const auto found{lookup(ident->name)};
            const auto hit{found.as_opt<lookup_hit>()};
            if (hit && (hit->found.kind == binding_kind::PLACE ||
                        hit->found.kind == binding_kind::VALUE)) {
                note_write(hit->found, location_of(callee), as_inst(called));
            }
        }
        return called;
    }
    // A call leaving a local function's defaults off goes to the wrapper declared beside it
    const auto wrapper{local_default_wrapper(node)};
    const auto function{wrapper
                            ? identifier(callee, location_of(callee), *wrapper, use::VALUE).value
                            : unregioned_expr(node.function)};
    auto [args, mask]{call_args(node)};
    return add_pl(
        tag::call,
        writer().ref_field(function).ref_field(modifier).refs_field(args).words_field(mask),
        src);
}

auto generator::lower_node(ast::node_id id, const ast::call_expr& node) -> ref {
    return call(id, location_of(id), node);
}

auto generator::local_default_wrapper(const ast::call_expr& node)
    -> stdx::option<std::string_view> {
    const auto ident{ast_.get_as_opt<ast::identifier_expr>(node.function)};
    if (!ident || std::ranges::contains(node.pack_expansions, true)) { return stdx::none; }

    // A module-level function's wrapper is Sema's to find, through its declaration
    const auto local{lookup(ident->name)};
    const auto fn{local.as_opt<lookup_hit>()};
    if (!fn || fn->found.kind == binding_kind::DECL) { return stdx::none; }

    const auto name{ast::default_wrapper_name(ident->name, node.arguments.size())};
    const auto found{lookup(name)};
    const auto wrapper{found.as_opt<lookup_hit>()};
    if (!wrapper || wrapper->found.kind == binding_kind::DECL ||
        wrapper->crossed.size() != fn->crossed.size()) {
        return stdx::none;
    }

    return wrapper->found.name;
}

auto generator::builtin_call(const source&         src,
                             ast::node_id          callee,
                             syntax::builtin_t     builtin,
                             const ast::call_expr& node) -> ref {
    // `@expect`, `@require`, `@fail` and `@skip` only make sense in a test or a `@[testing]`
    using syntax::builtin_t;
    const bool test_only{builtin == builtin_t::EXPECT || builtin == builtin_t::REQUIRE ||
                         builtin == builtin_t::FAIL || builtin == builtin_t::SKIP};
    const bool testing{!functions_.empty() && functions_.back().testing};
    if (test_only && !testing && !in_test()) {
        report(location_of(callee),
               sema::error::TEST_BUILTIN_OUTSIDE_TEST,
               "'{}' may only be used inside a 'test' block or a `@[testing]` function",
               syntax::builtin_name(builtin));
    }
    if (builtin == builtin_t::TYPE_OF) { return type_of(src, node); }
    if (builtin == builtin_t::REF_FROM_PTR && node.arguments.size() == 1) {
        if (const auto pointer{node.arguments[0].as_opt<ast::expr_handle>()}) {
            constexpr auto how{flags::MUT | flags::LENIENT | flags::PLACE | flags::FROM_PTR};
            const auto     at{add_un(tag::deref, expr(*pointer), flags::DEREF_PLACE, src)};
            return add_pl(tag::ref_of, writer().ref_field(at).u32_field(how), src);
        }
    }
    if (builtin == builtin_t::COMPILES || builtin == builtin_t::COMPILE_ERRORS) {
        return probe(src, builtin, node);
    }

    // A memory builtin takes each buffer apart right after evaluating it
    const bool copies{builtin == builtin_t::MEMCPY || builtin == builtin_t::MEMMOVE};
    if (copies || builtin == builtin_t::MEMSET) {
        std::vector<ref> viewed;
        for (usize i{0}; i < node.arguments.size(); ++i) {
            const auto arg{
                node.arguments[i].visit([this](ast::expr_handle e) { return expr(e); },
                                        [this](ast::explicit_type_id t) { return type(t); })};
            const bool   buffer{i == 0 || (i == 1 && copies)};
            const source at{
                node.arguments[i].visit([](ast::expr_handle e) { return source{e}; },
                                        [](ast::explicit_type_id t) { return source{t}; })};
            // A destination records which builtin writes it, for what a failure names
            const u32 role{i == 0 ? MEM_VIEW_BUILTIN + static_cast<u32>(builtin) : MEM_VIEW_SOURCE};
            viewed.emplace_back(buffer ? add_un(tag::mem_view, arg, role, at) : arg);
        }

        return add_pl(
            tag::builtin, writer().u32_field(static_cast<u32>(builtin)).refs_field(viewed), src);
    }

    // A check's message is computed only when the check fails
    const bool asserts{builtin == builtin_t::ASSERT || builtin == builtin_t::VERIFY ||
                       builtin == builtin_t::EXPECT || builtin == builtin_t::REQUIRE};
    if (asserts && node.arguments.size() == 2) {
        const auto message{node.arguments[1].as_opt<ast::expr_handle>()};
        if (message && !ast_.get_as_opt<ast::string_expr>(*message)) {
            const auto cond{
                node.arguments[0].visit([this](ast::expr_handle e) { return expr(e); },
                                        [this](ast::explicit_type_id t) { return type(t); })};
            const auto deferred{
                add_pl(tag::deferred, writer().body_field(value_body(*message)), source{*message})};
            return add_pl(tag::builtin,
                          writer()
                              .u32_field(static_cast<u32>(builtin))
                              .refs_field(std::array{cond, deferred}),
                          src);
        }
    }

    // `@implements(T, !I)` asks about a negative impl, so its `!I` is a bound and not a `bool`
    if (builtin == builtin_t::IMPLEMENTS && node.arguments.size() == 2) {
        const auto second{node.arguments[1].as_opt<ast::expr_handle>()};
        const auto negation{second ? ast_.get_as_opt<ast::unary_expr>(ast::node_id{*second})
                                   : stdx::none};
        if (negation && ast::node_id{*second}.get_token_type() == token_type_t::BANG) {
            const auto subject{
                node.arguments[0].visit([this](ast::expr_handle e) { return expr(e); },
                                        [this](ast::explicit_type_id t) { return type(t); })};
            const auto never{add_un(tag::negated_type, expr(negation->rhs), 0, source{*second})};
            return add_pl(tag::builtin,
                          writer()
                              .u32_field(static_cast<u32>(builtin))
                              .refs_field(std::array{subject, never}),
                          src);
        }
    }

    auto [args, mask]{call_args(node)};

    return add_pl(
        tag::builtin, writer().u32_field(static_cast<u32>(builtin)).refs_field(args), src);
}

auto generator::type_of(source src, const ast::call_expr& node) -> ref {
    // Each operand is only ever typed, so it lowers into a body of its own
    const auto outer_depth{typing_depth_};
    if (!typing_depth_) { typing_depth_.emplace(scopes_.size()); }
    const auto                        restore{gsl::finally([&] { typing_depth_ = outer_depth; })};
    std::vector<std::vector<inst_id>> operands;
    for (const auto& argument : node.arguments) {
        auto&            body{operands.emplace_back()};
        const body_guard guard{*this, body};
        argument.visit([this](ast::expr_handle e) { yields(expr(e), e); },
                       [this](ast::explicit_type_id t) { yields(type(t), t); });
    }

    auto record{writer()};
    record.count(operands.size());
    for (const auto& body : operands) { record.body_field(body); }
    return add_pl(tag::type_of, record, std::move(src));
}

auto generator::probe(source src, syntax::builtin_t builtin, const ast::call_expr& node) -> ref {
    // The parser gives a probe its block and nothing else
    const auto  code{node.arguments.front().as<ast::expr_handle>()};
    const auto& block{ast_.get_as<ast::label_expr>(code)};

    // What lowering finds wrong with the block is the probe's answer, not the file's error
    const auto       reported{diags_.size()};
    const auto       body{scoped_block(ast::block_handle{ast::node_id{block.body}})};
    std::vector<u32> errors;
    for (const auto& found : diags_.split_off(reported)) {
        errors.emplace_back(std::to_underlying(found.get_error()));
    }
    return add_pl(
        tag::probe,
        writer().u32_field(static_cast<u32>(builtin)).words_field(errors).body_field(body),
        std::move(src));
}

auto generator::lower_node(ast::node_id id, const ast::dot_expr& node) -> ref {
    // A capture read only for its `.len` needs no copy of a pack's values
    const bool len{name_of(node.member) == "len" &&
                   ast_.get_as_opt<ast::identifier_expr>(node.object).has_value()};
    const auto outer_len{std::exchange(reading_len_, len)};
    const auto object{place(node.object, use::PLACE)};
    reading_len_ = outer_len;
    const u32 proven{node.is_proven ? flags::PROVEN : 0U};
    if (object.is_place) {
        const auto ptr{add_pl(tag::field_ptr,
                              writer()
                                  .ref_field(object.value)
                                  .str_field(name_of(node.member))
                                  .u32_field(flags::PLACE | proven),
                              id)};
        return add_un(tag::load, ptr, 0, id);
    }
    return add_pl(
        tag::field_val,
        writer().ref_field(object.value).str_field(name_of(node.member)).u32_field(proven),
        id);
}

auto generator::lower_node(ast::node_id id, const ast::index_expr& node) -> ref {
    if (const auto range{ast_.get_as_opt<ast::range_expr>(node.index)}) {
        const auto object{place(node.array, use::PLACE)};
        const auto lo{optional_expr(range->lhs)};
        const auto hi{optional_expr(range->rhs)};
        u32        bits{object.is_place ? flags::PLACE : 0U};
        if (node.index.get_token_type() == token_type_t::DOT_DOT_EQ) { bits |= flags::INCLUSIVE; }
        return add_pl(tag::slice,
                      writer().ref_field(object.value).ref_field(lo).ref_field(hi).u32_field(bits),
                      id);
    }
    const auto object{place(node.array, use::PLACE)};
    const auto at{expr(node.index)};
    if (object.is_place) {
        const auto ptr{
            add_pl(tag::elem_ptr,
                   writer().ref_field(object.value).ref_field(at).u32_field(flags::PLACE),
                   id)};
        return add_un(tag::load, ptr, 0, id);
    }
    return add_bin(tag::elem_val, object.value, at, id);
}

auto generator::lower_node(ast::node_id id, const ast::range_expr& node) -> ref {
    return range(id, node, 0);
}

auto generator::range(ast::node_id id, const ast::range_expr& node, u32 bits) -> ref {
    const auto lo{optional_expr(node.lhs)};
    const auto hi{optional_expr(node.rhs)};
    if (id.get_token_type() == token_type_t::DOT_DOT_EQ) { bits |= flags::INCLUSIVE; }
    return add_pl(tag::range, writer().ref_field(lo).ref_field(hi).u32_field(bits), id);
}

auto generator::lower_node(ast::node_id id, const ast::initializer_expr& node) -> ref {
    const auto type_ref{optional_expr(node.object_type)};
    const bool positional{!node.initializers.empty() &&
                          std::ranges::none_of(node.initializers, [](const auto& init) {
                              return init.member.has_value();
                          })};
    if (positional) {
        std::vector<ref> values;
        std::vector<u32> pack_mask((node.initializers.size() + 31) / 32, 0);
        for (usize i{0}; i < node.initializers.size(); ++i) {
            values.emplace_back(expr(node.initializers[i].value));
            if (node.initializers[i].spread) { pack_mask[i / 32] |= 1U << (i % 32); }
        }
        return add_pl(tag::init_array,
                      writer().ref_field(type_ref).refs_field(values).words_field(pack_mask),
                      id);
    }
    std::vector<std::pair<std::string_view, ref>> fields;
    for (const auto& init : node.initializers) {
        const auto name{init.member
                            ? name_of(ast_.get_as<ast::implicit_access_expr>(*init.member).member)
                            : std::string_view{}};
        fields.emplace_back(name, expr(init.value));
    }
    auto record{writer()};
    record.ref_field(type_ref).count(fields.size());
    for (const auto& [name, value] : fields) { record.str_field(name).ref_field(value); }
    return add_pl(tag::init_struct, record, id);
}

auto generator::lower_node(ast::node_id id, const ast::with_expr& node) -> ref {
    // The base runs once, before the overrides, which run in the order written
    const auto  base{expr(node.base)};
    const auto& overrides{ast_.get_as<ast::initializer_expr>(ast::node_id{node.overrides})};
    if (overrides.initializers.empty()) {
        report(location_of(ast::node_id{node.overrides}),
               sema::error::ARITY_MISMATCH,
               "`with .{{}}` replaces no field; write the value itself to copy it");
        return to_ref(well_known::undefined);
    }
    std::vector<std::pair<std::string_view, ref>> fields;
    for (const auto& init : overrides.initializers) {
        if (!init.member) {
            report(location_of(ast::node_id{init.value}),
                   sema::error::TYPE_MISMATCH,
                   "`with` replaces fields by name: `.{{ .x = ... }}`");
            return to_ref(well_known::undefined);
        }
        fields.emplace_back(name_of(ast_.get_as<ast::implicit_access_expr>(*init.member).member),
                            expr(init.value));
    }
    auto record{writer()};
    record.ref_field(base).count(fields.size());
    for (const auto& [name, value] : fields) { record.str_field(name).ref_field(value); }
    return add_pl(tag::with_init, record, id);
}

auto generator::lower_node(ast::node_id id, const ast::array_expr& node) -> ref {
    u32 bits{0};
    if (node.mut_elements) { bits |= flags::MUT; }
    if (node.null_terminated) { bits |= flags::SENTINEL; }
    if (node.poly_elements) { bits |= flags::POLY; }
    if (node.is_type_expr) {
        const auto elem{type(node.item_explicit_type)};
        if (!node.size) {
            return add_pl(tag::slice_type, writer().ref_field(elem).u32_field(bits), id);
        }
        const auto len{expr(*node.size)};
        return add_pl(tag::array_type, writer().ref_field(len).ref_field(elem).u32_field(bits), id);
    }
    const auto len{optional_expr(node.size)};
    if (!node.size) { bits |= flags::LEN_ABSENT; }
    const auto       elem{type(node.item_explicit_type)};
    std::vector<ref> items;
    items.reserve(node.items.size());
    for (const auto item : node.items) { items.emplace_back(expr(item)); }
    return add_pl(tag::array_lit,
                  writer().ref_field(len).ref_field(elem).u32_field(bits).refs_field(items),
                  id);
}

auto generator::value_body(ast::expr_handle h) -> std::vector<inst_id> {
    std::vector<inst_id> body;
    const body_guard     guard{*this, body};
    yields(expr(h), h);
    return body;
}

auto generator::runtime_body(ast::expr_handle h) -> std::vector<inst_id> {
    std::vector<inst_id> body;
    const body_guard     guard{*this, body};
    yields(condition(h), h);
    return body;
}

auto generator::arm_value(ast::stmt_handle arm, bool discarded) -> std::vector<inst_id> {
    std::vector<inst_id> body;
    const body_guard     guard{*this, body};
    const ast::node_id   id{arm};
    if (const auto expr_stmt{ast_.get_as_opt<ast::expr_stmt>(id)}) {
        if (discarded) {
            const auto temps{open_temps(id)};
            statement_expr(expr_stmt->expression, id);
            close_temps(temps);
            yields(to_ref(well_known::void_value), id);
            return body;
        }

        yields(condition(expr_stmt->expression), id);
        return body;
    }
    if (id.is<ast::block_stmt>()) {
        const auto inner{scoped_block(ast::block_handle{id})};
        const auto block{add_pl(tag::block, writer().str_field({}).body_field(inner), id)};
        DISCARD(block);
        yields(to_ref(well_known::void_value), id);
        return body;
    }
    if (!stmt(arm)) { yields(to_ref(well_known::void_value), id); }
    return body;
}

auto generator::mutable_copy(std::string_view name, ref bound, ast::node_id at, bool shadows)
    -> void {
    const auto slot{add_pl(
        tag::alloc_mut,
        writer().str_field(name).ref_field(stdx::option<ref>{}).body_field(std::vector<inst_id>{}),
        at)};
    DISCARD(add_bin(tag::store, slot, bound, at));
    // The copy is all the program can name, so it alone is dropped
    if (!functions_.empty()) {
        std::erase_if(functions_.back().defers, [&](const defer_entry& entry) {
            return entry.kind == pending_kind::LOCAL && entry.made == bound;
        });
    }
    note_declared(at);
    DISCARD(declare(name,
                    location_of(at),
                    {.kind = binding_kind::PLACE, .value = slot, .name_node = at},
                    shadows));
}

auto generator::bind_capture(const ast::capture_t& capture, u32 slot, source src, bool copies)
    -> void {
    const auto name{ast_.get_as_opt<ast::identifier_expr>(capture.payload)};
    // A named capture is found at its name, which is where its type is hovered
    const auto at{name ? source{ast::node_id{capture.payload}} : std::move(src)};
    const auto bound{add_pl(tag::bind,
                            writer()
                                .str_field(name ? name->name : std::string_view{})
                                .u32_field(slot)
                                .u32_field(static_cast<u32>(capture.modifier.get_raw())),
                            at)};
    if (!name) { return; }
    if (capture.is_mut && copies) {
        mutable_copy(name->name, bound, ast::node_id{capture.payload}, false);
        return;
    }
    note_declared(ast::node_id{capture.payload});
    DISCARD(declare(name->name,
                    location_of(*capture.payload),
                    {.kind = binding_kind::VALUE, .value = bound, .name_node = *capture.payload}));
}

auto generator::lower_node(ast::node_id id, const ast::if_expr& node) -> ref {
    const bool statement{std::exchange(statement_arms_, false)};
    if (node.is_evaluation_context_branch()) {
        auto                 comptime_arm{arm_value(node.consequence, statement)};
        std::vector<inst_id> runtime_arm;
        if (node.alternate) {
            runtime_arm = arm_value(*node.alternate, statement);
        } else {
            const body_guard guard{*this, runtime_arm};
            yields(to_ref(well_known::void_value), id);
        }
        if (node.runs_at_runtime) { std::swap(comptime_arm, runtime_arm); }
        return add_pl(
            tag::eval_branch, writer().body_field(comptime_arm).body_field(runtime_arm), id);
    }

    const auto tested{condition(*node.condition)};
    const auto inst{node.payload_capture ? stdx::option<inst_id>{reserve(id)} : stdx::none};
    const auto captured_arm{
        [&](const stdx::option<ast::capture_t>& capture, ast::stmt_handle arm, u32 slot) {
            std::vector<inst_id> body;
            const body_guard     guard{*this, body};
            const scope_guard    scoped{*this, scope_kind::BLOCK};
            const auto           height{defer_height()};
            push_subject(*inst, slot, id);
            if (capture) { bind_capture(*capture, slot, id); }
            auto inner{arm_value(arm, statement)};
            body.insert(body.end(), inner.begin(), inner.end());
            end_arm(body, height);
            return body;
        }};
    const auto void_arm{[&] {
        std::vector<inst_id> body;
        const body_guard     guard{*this, body};
        const auto           height{defer_height()};
        if (inst) { push_subject(*inst, 1, id); }
        emit_defers(height, stdx::none);
        forget_defers(height);
        yields(to_ref(well_known::void_value), id);
        return body;
    }};

    if (node.payload_capture) {
        // What a compile-time condition unwraps is a value, with no place to alias
        for (const auto& capture : {node.payload_capture, node.else_capture}) {
            if (node.comptime_condition && capture &&
                (capture->modifier.is_ref() || capture->modifier.is_ptr())) {
                report(location_of(capture->payload),
                       sema::error::ILLEGAL_UNWRAP_CAPTURE,
                       "A capture on `if comptime` is a compile-time value, so it takes no `&` or "
                       "`^` modifier");
            }
        }

        const auto then_arm{captured_arm(node.payload_capture, node.consequence, 0)};
        const auto else_arm{node.alternate ? captured_arm(node.else_capture, *node.alternate, 1)
                                           : void_arm()};
        fill_pl(*inst,
                tag::unwrap_branch,
                writer().ref_field(tested).body_field(then_arm).body_field(else_arm));
        return inst_ref(*inst);
    }
    const prunable_guard prunable{*this, node.comptime_condition};
    const auto           then_arm{arm_value(node.consequence, statement)};
    const auto else_arm{node.alternate ? arm_value(*node.alternate, statement) : void_arm()};
    return add_pl(node.comptime_condition ? tag::condbr_comptime : tag::condbr,
                  writer().ref_field(tested).body_field(then_arm).body_field(else_arm),
                  id);
}

auto generator::pattern(ast::node_id id, pattern_slots& slots) -> ref {
    const auto capture_of{[&](const ast::capture_t& capture, ast::node_id at) -> stdx::option<ref> {
        const auto              ident{ast_.get_as_opt<ast::identifier_expr>(capture.payload)};
        const stdx::option<ref> sub{
            capture.pattern ? stdx::option<ref>{pattern(ast::node_id{*capture.pattern}, slots)}
                            : stdx::none};
        if (!ident) {
            if (!capture.pattern) { return stdx::none; }
            return sub;
        }
        if (!slots.alternative.insert(ident->name).second) {
            report(location_of(*capture.payload),
                   sema::error::ILLEGAL_MATCH_PATTERN,
                   "Name '{}' is bound twice in this pattern",
                   ident->name);
        }
        const auto [slot, added]{
            slots.by_name.try_emplace(ident->name, static_cast<u32>(slots.by_name.size()))};
        if (added) {
            slots.order.emplace_back<named_capture>(
                {ident->name, capture, location_of(*capture.payload)});
        } else if (slots.order[slot->second].capture.is_mut != capture.is_mut) {
            report(location_of(*capture.payload),
                   sema::error::ILLEGAL_MATCH_PATTERN,
                   "Name '{}' is a `mut` capture in one alternative and not in another",
                   ident->name);
        }
        return add_pl(tag::pat_capture,
                      writer()
                          .str_field(ident->name)
                          .u32_field(slot->second)
                          .u32_field(static_cast<u32>(capture.modifier.get_raw()))
                          .ref_field(sub),
                      at);
    }};

    if (id.get_kind() == ast::node_kind::DISCARDED) { return add(tag::pat_wildcard, {}, id); }
    // A value to compare against, which an operator's expression never is, as an arm's own isn't
    const auto value_pattern{[&](ast::node_id at) -> ref {
        if (at.is<ast::binary_expr>() || at.is<ast::assignment_expr>()) {
            report(location_of(at),
                   sema::error::ILLEGAL_MATCH_PATTERN,
                   "Unmatchable expression '{}' used as a pattern",
                   at.display_name());
            return add(tag::pat_wildcard, {}, at);
        }
        return add_pl(tag::pat_value, writer().body_field(value_body(ast::expr_handle{at})), at);
    }};
    if (const auto capture{ast_.get_as_opt<ast::capture_pattern_expr>(id)}) {
        if (capture->is_bare_discard) { return add(tag::pat_wildcard, {}, id); }
        if (const auto bound{capture_of(capture->capture, id)}) { return *bound; }
        return add(tag::pat_wildcard, {}, id);
    }
    if (const auto bound{ast_.get_as_opt<ast::bound_pattern_expr>(id)}) {
        const auto inner{pattern(ast::node_id{bound->pattern}, slots)};
        const auto cap{capture_of(bound->capture, id)};
        return add_bin(tag::pat_bound, inner, cap, id);
    }
    if (const auto range{ast_.get_as_opt<ast::range_expr>(id)}) {
        const auto lo{range->lhs ? value_body(*range->lhs) : std::vector<inst_id>{}};
        const auto hi{range->rhs ? value_body(*range->rhs) : std::vector<inst_id>{}};
        const u32  bits{id.get_token_type() == token_type_t::DOT_DOT_EQ ? flags::INCLUSIVE : 0U};
        return add_pl(tag::pat_range, writer().body_field(lo).body_field(hi).u32_field(bits), id);
    }
    if (const auto init{ast_.get_as_opt<ast::initializer_expr>(id)}) {
        const auto type_body_insts{init->object_type ? value_body(*init->object_type)
                                                     : std::vector<inst_id>{}};
        std::vector<std::pair<std::string_view, ref>> entries;
        for (const auto& entry : init->initializers) {
            const auto name{
                entry.member ? name_of(ast_.get_as<ast::implicit_access_expr>(*entry.member).member)
                             : std::string_view{}};
            entries.emplace_back(name, pattern(entry.value, slots));
        }
        auto record{writer()};
        record.body_field(type_body_insts).count(entries.size());
        for (const auto& [name, sub] : entries) { record.str_field(name).ref_field(sub); }
        return add_pl(tag::pat_init, record, id);
    }
    // `&pat` matches through a reference and `^pat` through a pointer, while `^CONST` compares an
    // address, so only a pattern naming no storage goes through: a shape, a variant, or a literal
    const auto ref_pattern{ast_.get_as_opt<ast::reference_expr>(id)};
    const auto ptr_pattern{ast_.get_as_opt<ast::address_of_expr>(id)};
    if (ref_pattern || ptr_pattern) {
        const ast::node_id inner{ref_pattern ? ref_pattern->rhs : ptr_pattern->rhs};
        const auto         variant{ast_.get_as_opt<ast::call_expr>(inner)};
        const bool         literal{inner.get_kind() == ast::node_kind::IMPLICIT_ACCESS_EXPRESSION ||
                                   inner.get_kind() == ast::node_kind::INT_LITERAL_EXPRESSION ||
                                   inner.get_kind() == ast::node_kind::FLOAT_LITERAL_EXPRESSION ||
                                   inner.get_kind() == ast::node_kind::BOOL_EXPRESSION};
        if (is_structural_pattern(inner) || literal || inner.is<ast::reference_expr>() ||
            inner.is<ast::address_of_expr>() ||
            (variant && variant->function.any<ast::implicit_access_expr, ast::dot_expr>())) {
            const auto through{ptr_pattern ? flags::PAT_THROUGH_POINTER : 0U};
            return add_un(tag::pat_deref,
                          pattern(inner, slots),
                          reference_flags(id.get_token_type()) | through,
                          id);
        }
    }
    if (const auto call_pattern{ast_.get_as_opt<ast::call_expr>(id)};
        call_pattern && call_pattern->function.any<ast::implicit_access_expr, ast::dot_expr>()) {
        const auto       callee{value_body(call_pattern->function)};
        std::vector<ref> args;
        for (const auto& arg : call_pattern->arguments) {
            const auto value{arg.as_opt<ast::expr_handle>()};
            if (!value) { continue; }
            const ast::node_id arg_id{*value};
            if (is_structural_pattern(arg_id) || arg_id.is<ast::call_expr>()) {
                args.emplace_back(pattern(arg_id, slots));
            } else {
                args.emplace_back(value_pattern(arg_id));
            }
        }
        return add_pl(tag::pat_call, writer().body_field(callee).refs_field(args), id);
    }
    return value_pattern(id);
}

auto generator::lower_node(ast::node_id id, const ast::match_expr& node) -> ref {
    const bool statement{std::exchange(statement_arms_, false)};
    // A capture by reference aliases a field, element or pointee where it lives
    const bool aliases{std::ranges::any_of(node.arms, [&](const auto& arm) {
        return std::ranges::any_of(arm.patterns,
                                   [&](ast::node_id p) { return pattern_aliases(ast_, p); });
    })};
    // A field, element or pointee is matched where it lives, so it isn't copied first
    const auto subject{[&](ast::expr_handle e) {
        const ast::node_id at{e};
        if (!at.any<ast::dot_expr, ast::index_expr, ast::dereference_expr>()) { return expr(e); }
        const auto outer_alias{std::exchange(in_match_alias_, true)};
        const auto restore{gsl::finally([&] { in_match_alias_ = outer_alias; })};
        const auto target{place(e, aliases ? use::MUTATE : use::PLACE)};
        return target.is_place ? add_un(tag::load, target.value, 0, id) : target.value;
    }};

    const auto temps{open_temps(id)};
    // `match (.{ a, b })` matches each value where it is, with no aggregate built from them
    const auto listed{ast_.get_as_opt<ast::initializer_expr>(ast::node_id{node.matcher})};
    const bool multi{listed && !listed->object_type && !listed->initializers.empty()};
    std::vector<std::pair<ref, std::string_view>> subjects;
    if (multi) {
        const auto named{std::ranges::count_if(
            listed->initializers, [](const auto& entry) { return entry.member.has_value(); })};
        if (named != 0 && std::cmp_not_equal(named, listed->initializers.size())) {
            report(location_of(node.matcher),
                   sema::error::ILLEGAL_MATCH_PATTERN,
                   "A match on several values lists them all by position or all by name");
        } else if (std::ranges::any_of(listed->initializers,
                                       [](const auto& entry) { return entry.spread; })) {
            report(location_of(node.matcher),
                   sema::error::ILLEGAL_MATCH_PATTERN,
                   "A match on several values lists each one, so it can't spread a pack; bind "
                   "them first");
        } else if (listed->initializers.size() == 1) {
            report(location_of(node.matcher),
                   sema::error::ILLEGAL_MATCH_PATTERN,
                   "A match on one value takes it alone");
        }
        for (const auto& entry : listed->initializers) {
            const auto name{
                entry.member ? name_of(ast_.get_as<ast::implicit_access_expr>(*entry.member).member)
                             : std::string_view{}};
            subjects.emplace_back(subject(entry.value), name);
        }
    }
    const auto operand{multi ? stdx::option<ref>{} : stdx::option<ref>{subject(node.matcher)}};
    {
        std::vector<ref> tested;
        for (const auto& [value, _] : subjects) { tested.emplace_back(value); }
        if (operand) { tested.emplace_back(*operand); }
        close_temps(temps, std::move(tested));
    }
    const auto inst{reserve(id)};
    u32        bits{0};
    if (node.is_comptime) { bits |= flags::MATCH_COMPTIME; }
    if (node.is_binding) { bits |= flags::MATCH_BINDING; }
    if (node.is_capture) { bits |= flags::MATCH_CAPTURE; }
    if (node.catch_all_idx && node.arms[*node.catch_all_idx].is_unrolled) {
        bits |= flags::MATCH_UNROLL;
    }
    if (multi) { bits |= flags::MATCH_SUBJECTS; }

    struct arm_record {
        std::vector<ref>     roots;
        std::vector<inst_id> pattern_body;
        std::vector<inst_id> guard;
        std::vector<inst_id> body;
    };
    // A match on a type value prunes like `match comptime`, and only Sema knows the operand's type
    std::vector<arm_record> arms;
    const prunable_guard    prunable{*this, true};
    for (const auto& arm : node.arms) {
        const auto        empty_body{ast_.get_as_opt<ast::block_stmt>(arm.dispatch)};
        const bool        checks_destructuring{node.is_binding && empty_body &&
                                               empty_body->statements.empty()};
        const scope_guard scoped{*this, scope_kind::BLOCK};
        const auto        height{defer_height()};
        push_subject(inst, static_cast<u32>(arms.size()), id);
        arm_record    record;
        pattern_slots slots;
        // What the pattern's `|mut x|` captures bind, each copied where its body starts
        std::vector<std::pair<ast::capture_t, ref>> copied;
        {
            const body_guard guard{*this, record.pattern_body};
            for (const auto alternative : arm.patterns) {
                slots.alternative.clear();
                record.roots.emplace_back(pattern(alternative, slots));
            }
            // One binding per name, shared by every alternative that binds it
            for (u32 slot{0}; slot < slots.order.size(); ++slot) {
                const auto& named{slots.order[slot]};
                const auto  bound{
                    add_pl(tag::bind,
                           writer()
                               .str_field(named.name)
                               .u32_field(slot)
                               .u32_field(static_cast<u32>(named.capture.modifier.get_raw())),
                           ast::node_id{named.capture.payload})};
                if (named.capture.is_mut) { copied.emplace_back(named.capture, bound); }
                if (!checks_destructuring) {
                    note_declared(ast::node_id{named.capture.payload});
                    DISCARD(declare(named.name,
                                    named.at,
                                    {.kind      = binding_kind::VALUE,
                                     .value     = bound,
                                     .name_node = ast::node_id{named.capture.payload}}));
                }
            }
        }
        if (arm.guard) { record.guard = runtime_body(*arm.guard); }
        if (copied.empty() || checks_destructuring) {
            record.body = arm_value(arm.dispatch, statement);
        } else {
            // A guard reads the value matched, the body its own copy under the same name
            const body_guard  guard{*this, record.body};
            const scope_guard body_scope{*this, scope_kind::BLOCK};
            for (const auto& [capture, bound] : copied) {
                const ast::node_id at{capture.payload};
                mutable_copy(name_of(ast::identifier_handle{at}), bound, at, true);
            }
            auto inner{arm_value(arm.dispatch, statement)};
            record.body.insert(record.body.end(), inner.begin(), inner.end());
        }
        end_arm(record.body, height);
        arms.emplace_back(std::move(record));
    }

    auto record{writer()};
    record.ref_field(operand).u32_field(bits).count(subjects.size());
    for (const auto& [value, name] : subjects) { record.ref_field(value).str_field(name); }
    record
        .index_field(node.catch_all_idx.transform([](usize idx) { return static_cast<u32>(idx); }))
        .count(arms.size());
    for (const auto& arm : arms) {
        record.refs_field(arm.roots)
            .body_field(arm.pattern_body)
            .body_field(arm.guard)
            .body_field(arm.body);
    }
    fill_pl(inst, tag::match, record);
    return inst_ref(inst);
}

auto generator::lower_node(ast::node_id id, const ast::label_expr& node) -> ref {
    const scope_guard              scoped{*this, scope_kind::BLOCK};
    stdx::option<std::string_view> label;
    if (node.name) {
        label.emplace(name_of(*node.name));

        // A label shares its names with the local its value initializes
        const auto pending{std::ranges::find(
            initializing_, *label, [](const auto& entry) { return entry.first; })};
        if (pending != initializing_.end()) {
            report_redeclared(location_of(id),
                              sema::error::SHADOWING_DECLARATION,
                              fmt::format("Attempt to shadow identifier '{}'", *label),
                              *label,
                              pending->second);
        }
        DISCARD(declare(*label,
                        location_of(id),
                        {.kind = binding_kind::LABEL, .name_node = ast::node_id{*node.name}}));
        note_declared(ast::node_id{*node.name});
    }
    const ast::node_id body{node.body};
    if (body.any<ast::while_loop_expr,
                 ast::do_while_loop_expr,
                 ast::infinite_loop_expr,
                 ast::for_loop_expr>()) {
        pending_label_ = label;
        return expr(ast::expr_handle{body});
    }

    const auto inst{reserve(id)};
    functions_.back().targets.emplace_back<jump_target>({
        .inst         = inst,
        .label        = label,
        .is_loop      = false,
        .defer_height = functions_.back().defers.size(),
    });
    std::vector<inst_id> instructions;
    if (body.is<ast::block_stmt>()) {
        instructions = scoped_block(ast::block_handle{body});
    } else {
        const body_guard guard{*this, instructions};
        DISCARD(add_bin(tag::break_to, inst_ref(inst), expr(ast::expr_handle{body}), id));
    }
    functions_.back().targets.pop_back();
    const bool comptime_label{node.is_comptime(ast_)};
    fill_pl(inst,
            comptime_label ? tag::block_comptime : tag::block,
            writer().str_field(label.value_or(std::string_view{})).body_field(instructions));
    return inst_ref(inst);
}

auto generator::begin_loop(ast::node_id id, bool is_loop) -> inst_id {
    const auto inst{reserve(id)};
    functions_.back().targets.emplace_back<jump_target>({
        .inst         = inst,
        .label        = std::exchange(pending_label_, stdx::none),
        .is_loop      = is_loop,
        .defer_height = functions_.back().defers.size(),
    });
    return inst;
}

auto generator::loop_label() const -> std::string_view {
    return functions_.back().targets.back().label.value_or(std::string_view{});
}

auto generator::lower_node(ast::node_id id, const ast::while_loop_expr& node) -> ref {
    std::vector<inst_id> cond;
    {
        const body_guard guard{*this, cond};
        const step_scope clause{*this};
        yields(condition(node.condition), id);
    }
    const auto inst{begin_loop(id, true)};
    const auto label{loop_label()};

    // The payload capture is the body's own name, so it shares the body's scope
    std::vector<inst_id> body;
    std::vector<inst_id> cont;
    {
        const scope_guard scoped{*this, scope_kind::BLOCK};
        const auto        height{defer_height()};
        {
            const body_guard guard{*this, body};
            if (node.payload_capture) {
                push_subject(inst, 0, id);
                bind_capture(*node.payload_capture, 0, id);
            }
        }
        // The step reads the capture too, so a `continue` leaves dropping it to the step's end
        functions_.back().targets.back().repeat_height.emplace(defer_height());
        if (node.continuation) {
            const body_guard guard{*this, cont};
            const step_scope clause{*this};
            const auto       temps{open_temps(id)};
            DISCARD(expr(*node.continuation));
            close_temps(temps);
        }
        auto statements{block_in_current_scope(node.block)};
        body.insert(body.end(), statements.begin(), statements.end());
        end_arm(cont, height);
    }
    // No capture is left to drop by the time the `else` runs
    functions_.back().targets.back().repeat_height.reset();
    functions_.back().targets.back().unwrapped_none = node.payload_capture.has_value();

    // The `else` belongs to the loop, so a labeled break in it still lands on the loop
    std::vector<inst_id> otherwise;
    if (node.non_break) {
        const scope_guard scoped{*this, scope_kind::BLOCK};
        const body_guard  guard{*this, otherwise};
        const auto        height{defer_height()};
        if (node.payload_capture) { push_subject(inst, 1, id); }
        if (node.else_capture) { bind_capture(*node.else_capture, 1, id); }
        auto value{arm_value(*node.non_break)};
        otherwise.insert(otherwise.end(), value.begin(), value.end());
        end_arm(otherwise, height);
    } else if (node.payload_capture) {
        const body_guard guard{*this, otherwise};
        const auto       height{defer_height()};
        push_subject(inst, 1, id);
        emit_defers(height, stdx::none);
        forget_defers(height);
        yields(to_ref(well_known::void_value), id);
    }
    functions_.back().targets.pop_back();

    u32 bits{flags::HAS_COND};
    if (node.is_unrolled) { bits |= flags::UNROLL; }
    if (node.payload_capture) { bits |= flags::UNWRAPS; }
    fill_pl(inst,
            tag::loop,
            writer()
                .str_field(label)
                .u32_field(bits)
                .body_field(cond)
                .body_field(body)
                .body_field(cont)
                .body_field(otherwise));
    return inst_ref(inst);
}

auto generator::lower_node(ast::node_id id, const ast::do_while_loop_expr& node) -> ref {
    const auto inst{begin_loop(id, true)};
    const auto label{loop_label()};
    const auto body{scoped_block(node.block)};
    functions_.back().targets.pop_back();
    std::vector<inst_id> cond;
    {
        const body_guard guard{*this, cond};
        yields(condition(node.condition), id);
    }
    u32 bits{flags::HAS_COND | flags::DO_WHILE};
    if (node.is_unrolled) { bits |= flags::UNROLL; }
    fill_pl(inst,
            tag::loop,
            writer()
                .str_field(label)
                .u32_field(bits)
                .body_field(cond)
                .body_field(body)
                .body_field({})
                .body_field({}));
    return inst_ref(inst);
}

auto generator::lower_node(ast::node_id id, const ast::infinite_loop_expr& node) -> ref {
    const auto inst{begin_loop(id, true)};
    const auto label{loop_label()};
    const auto body{scoped_block(node.block)};
    functions_.back().targets.pop_back();
    const u32 bits{node.is_unrolled ? flags::UNROLL : 0U};
    fill_pl(inst,
            tag::loop,
            writer()
                .str_field(label)
                .u32_field(bits)
                .body_field({})
                .body_field(body)
                .body_field({})
                .body_field({}));
    return inst_ref(inst);
}

auto generator::lower_node(ast::node_id id, const ast::for_loop_expr& node) -> ref {
    if (node.is_await) { return for_await(id, node); }
    // Only what the loop walks lives as long as it does
    const auto       temps{open_temps(id)};
    std::vector<ref> iterables;
    for (const auto iterable : node.iterables) {
        const auto bounds{ast_.get_as_opt<ast::range_expr>(iterable)};
        iterables.emplace_back(bounds ? range(ast::node_id{iterable}, *bounds, flags::FOR_RANGE)
                                      : expr(iterable));
    }
    close_temps(temps, iterables, true);
    const auto inst{begin_loop(id, true)};
    const auto label{loop_label()};

    std::vector<inst_id> body;
    {
        const scope_guard scoped{*this, scope_kind::BLOCK};
        const auto        height{defer_height()};
        {
            const body_guard guard{*this, body};
            // An iterator's item is dropped with the turn, but for what a capture takes of it
            if (std::ranges::any_of(node.iterables, [](ast::expr_handle h) {
                    return !ast::node_id{h}.is<ast::range_expr>();
                })) {
                push_subject(inst, 0, id);
            }
            for (u32 slot{0}; slot < node.captures.size(); ++slot) {
                bind_capture(node.captures[slot], slot, id);
            }
        }
        auto statements{block_in_current_scope(node.block)};
        body.insert(body.end(), statements.begin(), statements.end());
        end_arm(body, height);
    }
    const auto otherwise{node.non_break ? arm_value(*node.non_break) : std::vector<inst_id>{}};
    functions_.back().targets.pop_back();

    // Only Sema knows which iterables are iterators, so each that may be has names for its values
    std::vector<inst_id> cursors;
    {
        const body_guard guard{*this, cursors};
        for (usize i{0}; i < iterables.size(); ++i) {
            const ast::node_id at{node.iterables[i]};
            if (at.is<ast::range_expr>()) { continue; }
            DISCARD(add_un(tag::for_item, add_un(tag::for_cursor, iterables[i], 0, at), 0, at));
        }
    }
    const u32 bits{node.is_unrolled ? flags::UNROLL : 0U};
    fill_pl(inst,
            tag::for_iter,
            writer()
                .str_field(label)
                .u32_field(bits)
                .refs_field(iterables)
                .body_field(body)
                .body_field(otherwise)
                .body_field(cursors));
    return inst_ref(inst);
}

// Each pass awaits every iterable's next item through its cursor, which ends on every way out
auto generator::for_await(ast::node_id id, const ast::for_loop_expr& node) -> ref {
    std::vector<ref> cursors;
    std::vector<ref> walked;
    std::vector<u32> walked_at;
    for (const auto iterable : node.iterables) {
        if (const auto bounds{ast_.get_as_opt<ast::range_expr>(iterable)}) {
            data zero{};
            zero.int_value = 0;
            const auto start{bounds->lhs ? expr(*bounds->lhs) : add(tag::int_value, zero, id)};
            cursors.emplace_back(bounds->rhs
                                     ? prelude_call(id, "range_cursor", {start, expr(*bounds->rhs)})
                                     : prelude_call(id, "open_range_cursor", {start}));
            continue;
        }
        // A place is walked where it is, and any other value is moved into the loop's cursor
        const auto given{place(iterable, use::MUTATE)};
        const auto argument{given.is_place
                                ? add_pl(tag::ref_of,
                                         writer()
                                             .ref_field(given.value)
                                             .u32_field(flags::MUT | flags::PLACE |
                                                        flags::REBORROW | flags::LENIENT),
                                         ast::node_id{iterable})
                                : given.value};
        walked_at.emplace_back(static_cast<u32>(cursors.size()));
        walked.emplace_back(argument);
        cursors.emplace_back(to_ref(well_known::undefined));
    }
    if (!awaits_in_async(id)) { return add(tag::poison, {}, id); }

    // What isn't a range is checked before its cursor is made, so a mistake is reported there
    DISCARD(add_pl(tag::await_iterables, writer().refs_field(walked), id));
    for (usize i{0}; i < walked.size(); ++i) {
        cursors[walked_at[i]] = prelude_call(id, "for_cursor", {walked[i]});
    }

    const auto           outer{reserve(id)};
    std::vector<inst_id> instructions;
    {
        const body_guard guard{*this, instructions};
        const auto       height{functions_.back().defers.size()};
        const auto       slot{add_pl(tag::alloc_mut,
                                     writer()
                                         .str_field({})
                                         .ref_field(stdx::option<ref>{})
                                         .body_field(std::vector<inst_id>{}),
                                     id)};
        DISCARD(add_bin(tag::store, slot, prelude_call(id, "for_cursors", cursors), id));
        // What the cursors still hold is dropped once they have ended
        push_drop(slot);
        functions_.back().defers.emplace_back<defer_entry>(
            {.stmt = id, .visible_seq = seq_, .cursors = slot});

        const auto           inst{begin_loop(id, true)};
        const auto           label{loop_label()};
        std::vector<inst_id> cond;
        {
            const body_guard in_cond{*this, cond};
            yields(await_value(id, {prelude_call(id, "for_next", {borrow_slot(slot, id)}), false}),
                   id);
        }
        std::vector<inst_id> body;
        {
            const scope_guard scoped{*this, scope_kind::BLOCK};
            const auto        bound_at{defer_height()};
            {
                const body_guard in_body{*this, body};
                bind_items(node, id);
            }
            auto statements{block_in_current_scope(node.block)};
            body.insert(body.end(), statements.begin(), statements.end());
            end_arm(body, bound_at);
        }
        const auto otherwise{node.non_break ? arm_value(*node.non_break) : std::vector<inst_id>{}};
        functions_.back().targets.pop_back();
        fill_pl(inst,
                tag::loop,
                writer()
                    .str_field(label)
                    .u32_field(flags::HAS_COND | flags::UNWRAPS)
                    .body_field(cond)
                    .body_field(body)
                    .body_field(std::vector<inst_id>{})
                    .body_field(otherwise));

        emit_defers(height, stdx::none);
        forget_defers(height);
        DISCARD(add_bin(tag::break_to, inst_ref(outer), inst_ref(inst), id));
    }
    fill_pl(outer, tag::block, writer().str_field({}).body_field(instructions));
    return inst_ref(outer);
}

// Each capture of a `for (...) |x| .await` is a copy of its iterable's item in the pass's tuple
auto generator::bind_items(const ast::for_loop_expr& node, ast::node_id id) -> void {
    const auto pass{
        add_pl(tag::bind, writer().str_field(std::string_view{}).u32_field(0).u32_field(0), id)};
    const auto local{[&](std::string_view name, ref value, ast::node_id at) -> ref {
        return add_pl(tag::let_value,
                      writer()
                          .str_field(name)
                          .ref_field(stdx::option<ref>{})
                          .ref_field(value)
                          .body_field(std::vector<inst_id>{}),
                      at);
    }};
    // Taken apart like a destructured tuple, so an item no capture names is dropped with it
    const auto items{local("__ghoti_destructure@for", pass, id)};
    push_drop(items);
    for (u32 slot{0}; slot < node.captures.size(); ++slot) {
        const auto& capture{node.captures[slot]};
        const auto  name{ast_.get_as_opt<ast::identifier_expr>(capture.payload)};
        if (!name) { continue; }
        if (capture.modifier.get_raw() != ast::type_modifier::modifier::VALUE) {
            report(location_of(ast::node_id{capture.payload}),
                   sema::error::ILLEGAL_UNWRAP_CAPTURE,
                   "A `for` with `.await` captures a copy of each item; write `|x|` or `|mut x|`");
            continue;
        }
        data index{};
        index.int_value = slot;
        const auto at{add(tag::int_value, index, ast::node_id{capture.payload})};
        const auto item{add_bin(tag::elem_val, items, at, ast::node_id{capture.payload})};
        if (capture.is_mut) {
            mutable_copy(name->name, item, ast::node_id{capture.payload}, false);
            continue;
        }
        note_declared(ast::node_id{capture.payload});
        DISCARD(declare(name->name,
                        location_of(*capture.payload),
                        {.kind      = binding_kind::VALUE,
                         .value     = local(name->name, item, ast::node_id{capture.payload}),
                         .name_node = *capture.payload}));
    }
}

// `&mut` of a slot the loop keeps, as a call's argument
auto generator::borrow_slot(ref slot, ast::node_id id) -> ref {
    return add_pl(tag::ref_of, writer().ref_field(slot).u32_field(flags::MUT | flags::PLACE), id);
}

// A call of `builtin.<helper>(args...)`
auto generator::prelude_call(ast::node_id id, std::string_view helper, std::vector<ref> args)
    -> ref {
    const auto             function{add_pl(tag::field_val,
                                           writer()
                                               .ref_field(to_ref(well_known::builtin_module))
                                               .str_field(helper)
                                               .u32_field(flags::PRELUDE),
                                           id)};
    const std::vector<u32> spreads((args.size() + 31) / 32, 0);
    return add_pl(tag::call,
                  writer()
                      .ref_field(function)
                      .ref_field(stdx::option<ref>{})
                      .refs_field(args)
                      .words_field(spreads),
                  id);
}

auto generator::lower_node(ast::node_id id, const ast::step_expr& node) -> ref {
    const bool increment{node.is_increment(id.get_token_type())};
    if (const auto ident{ast_.get_as_opt<ast::identifier_expr>(ast::node_id{node.operand})};
        ident && !step_frames_.empty()) {
        step_frames_.back().stepped.emplace_back(ident->name, location_of(id));
    }
    const auto target{place(node.operand, use::MUTATE, true)};
    const auto current{target.is_place ? add_un(tag::load, target.value, 0, id) : target.value};
    const auto old{add_un(tag::int_only, current, 0, id)};
    data       d{};
    d.int_value = 1;
    const auto one{add(tag::int_value, d, id)};
    const auto next{add_bin(increment ? tag::add : tag::sub, old, one, id)};
    DISCARD(add_bin(tag::store, target.value, next, id));
    return node.is_prefix ? next : old;
}

auto generator::lower_node(ast::node_id id, const ast::unwrap_expr& node) -> ref {
    const auto operand{expr(node.operand)};
    if (id.get_token_type() == token_type_t::BANG) {
        return add_pl(tag::unwrap,
                      writer()
                          .ref_field(operand)
                          .u32_field(static_cast<u32>(unwrap_kind::ASSERT))
                          .body_field({}),
                      id);
    }
    if (in_function() && functions_.back().in_defer) {
        report(location_of(id),
               sema::error::DEFER_BODY_JUMP,
               "cannot use '?' operator inside a 'defer' body");
        // Its failure path would copy the defer it sits in again, without end
        return operand;
    }

    std::vector<inst_id> failure;
    {
        const body_guard guard{*this, failure};
        const auto       residual{add(tag::residual, {}, id)};
        if (functions_.back().generator) {
            // A generator yields the residual as its last item, then ends as a failure
            std::vector<inst_id> cancel;
            {
                const body_guard in_cancel{*this, cancel};
                emit_defers(0, residual, residual);
            }
            const auto item{add_un(tag::residual_item, residual, 0, id)};
            DISCARD(add_pl(tag::gen_yield, writer().ref_field(item).body_field(cancel), id));
            emit_defers(0, residual, residual);
            DISCARD(add_un(tag::ret, to_ref(well_known::void_value), 0, id));
        } else {
            emit_defers(0, residual, residual);
            DISCARD(add_un(tag::ret_residual, residual, 0, id));
        }
    }
    return add_pl(tag::unwrap,
                  writer()
                      .ref_field(operand)
                      .u32_field(static_cast<u32>(unwrap_kind::PROPAGATE))
                      .body_field(failure),
                  id);
}

auto generator::lower_node(ast::node_id id, const ast::asm_expr& node) -> ref {
    const auto result_type{optional_type(node.result_type)};
    const auto constraint{
        [this](ast::string_handle s) { return ast_.get_as<ast::string_expr>(s).value; }};
    // Inputs are computed before the outputs' places
    std::vector<std::pair<std::string_view, stdx::option<ref>>> inputs;
    inputs.reserve(node.inputs.size());
    for (const auto& op : node.inputs) {
        inputs.emplace_back(constraint(op.constraint), optional_expr(op.value));
    }
    std::vector<std::pair<std::string_view, stdx::option<ref>>> outputs;
    outputs.reserve(node.outputs.size());
    for (const auto& op : node.outputs) {
        outputs.emplace_back(constraint(op.constraint),
                             op.value ? stdx::option<ref>{place(*op.value, use::MUTATE).value}
                                      : stdx::none);
    }
    u32 options{0};
    for (const auto opt : node.options) { options |= 1U << static_cast<u32>(opt); }

    auto record{writer()};
    record.str_field(constraint(node.tmpl)).ref_field(result_type).count(outputs.size());
    for (const auto& [text, value] : outputs) { record.str_field(text).ref_field(value); }
    record.count(inputs.size());
    for (const auto& [text, value] : inputs) { record.str_field(text).ref_field(value); }
    record.count(node.clobbers.size());
    for (const auto clobber : node.clobbers) { record.str_field(constraint(clobber)); }
    record.u32_field(options);
    return add_pl(tag::asm_expr, record, id);
}

auto generator::lower_node(ast::node_id id, const ast::cfg_value_expr& node) -> ref {
    if (node.predicate) {
        const auto value{cfg_.resolve_cfg_value(id)};
        const auto boolean{value ? value->as_opt<bool>() : stdx::none};
        if (!boolean) { return to_ref(well_known::undefined); }
        return to_ref(*boolean ? well_known::bool_true : well_known::bool_false);
    }
    const auto chosen{cfg_.chosen_expression(id)};
    if (!chosen) { return to_ref(well_known::undefined); }
    // A selected `@compileError` already fired when the guard was evaluated
    if (const auto call{ast_.get_as_opt<ast::call_expr>(*chosen)};
        call && call->function.get_builtin() == syntax::builtin_t::COMPILE_ERROR) {
        return add(tag::unreachable, {}, id);
    }
    return expr(*chosen);
}

auto generator::lower_node(ast::node_id id, const ast::function_expr& node) -> ref {
    return lower_function(id, node);
}

} // namespace ghoti::sema::astgen
