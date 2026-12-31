#include "index.hh"

#include <algorithm>
#include <concepts>
#include <string_view>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/expression.hh"
#include "ast/id.hh"
#include "ast/kind.hh"
#include "ast/primitive.hh"
#include "ast/statement.hh"
#include "module/module.hh"
#include "module/sema/index.hh"
#include "module/sema/side_tables.hh"
#include "modules.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/operand.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"
#include "support/source_file.hh"
#include "syntax/builtins.hh"
#include "syntax/lexer.hh"
#include "syntax/operators.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

namespace {

// Where an expression's operator is written, none for one that has no operator
[[nodiscard]] auto operator_span(const mod::module_t& m, ast::node_id node)
    -> stdx::option<source_span> {
    const auto op{node.get_token_type()};
    const auto covering{[&](source_location start) {
        const auto width{static_cast<u32>(syntax::get_operator_opt(op).value_or("").size())};
        return source_span{start, {start.line, start.column + width}};
    }};
    if (m.ast.get_as_opt<ast::unary_expr>(node)) { return covering(m.ast.location_of(node)); }

    // Only its sides are placed, so it is looked for between them
    const auto binary{m.ast.get_as_opt<ast::binary_expr>(node)};
    const auto assigns{m.ast.get_as_opt<ast::assignment_expr>(node)};
    if (!binary && !assigns) { return stdx::none; }
    const auto    lhs{binary ? binary->lhs : assigns->lhs};
    const auto    from{m.source.offset_of(m.ast.end_location_of(ast::node_id{lhs}))};
    syntax::lexer lexer{std::string_view{m.source}.substr(from)};
    for (const auto& token : lexer) {
        if (token.type != op) { continue; }
        const auto within{
            static_cast<usize>(token.slice.data() - std::string_view{m.source}.data())};
        return covering(m.source.location_of(within));
    }
    return stdx::none;
}

// The identifier a source names: itself, a declaration's name, or a member access's member.
// `through_call` also takes a method call's member, which names what the call reaches
[[nodiscard]] auto named_identifier(const mod::module_t& m, const source& src, bool through_call)
    -> stdx::option<ast::node_id> {
    // A source from another module's AST is a compiler bug, and names nothing here
    const auto sizes{m.ast.get_pool_sizes()};
    const bool in_module{src.visit([&](auto id) {
        if constexpr (std::same_as<decltype(id), ast::node_id>) {
            return id.get_index() < sizes.nodes_size;
        } else {
            return id.get_index() < sizes.types_size;
        }
    })};
    ASSERT(in_module, "an indexed source belongs to the module being indexed");
    if (!in_module) { return stdx::none; }

    // A type written `m.T` names its member, and `m.T(args)` the member it calls
    if (const auto type{src.as_opt<ast::explicit_type_id>()}) {
        auto dot{m.ast.get_as_opt<ast::dot_expr>(*type)};
        if (const auto call{m.ast.get_as_opt<ast::call_expr>(*type)}) {
            dot = m.ast.get_as_opt<ast::dot_expr>(call->function);
        }
        return dot ? stdx::option<ast::node_id>{ast::node_id{dot->member}} : stdx::none;
    }

    const auto written{src.as_opt<ast::node_id>()};
    if (!written) { return stdx::none; }
    stdx::option<ast::node_id> node{*written};
    if (const auto call{m.ast.get_as_opt<ast::call_expr>(*node)}; call && through_call) {
        node = ast::node_id{call->function};
    }
    if (const auto stmt{m.ast.get_as_opt<ast::decl_stmt>(*node)}) {
        return ast::node_id{stmt->name};
    }
    if (const auto dot{m.ast.get_as_opt<ast::dot_expr>(*node)}) {
        // A destructuring's own step is written nowhere, and sits where its binding is declared
        if (dot->is_destructured) { return stdx::none; }
        return ast::node_id{dot->member};
    }
    if (const auto implicit{m.ast.get_as_opt<ast::implicit_access_expr>(*node)}) {
        return ast::node_id{implicit->member};
    }
    if (const auto import{m.ast.get_as_opt<ast::import_stmt>(*node)}) {
        return import->get_name(m.ast).transform(
            [](const auto& named) { return ast::node_id{named.first}; });
    }
    if (m.ast.get_as_opt<ast::identifier_expr>(*node)) { return *node; }
    return stdx::none;
}

// Where a variant is declared, and the enum that declares it
struct declared_variant {
    gsl::not_null<const mod::module_t*> owner;
    ast::node_id                        name;
    gsl::not_null<types::type*>         type;
};

[[nodiscard]] auto variant_named(types::type& enum_type, std::string_view name)
    -> stdx::option<declared_variant> {
    const auto en{enum_type.get_data().as_opt<types::enum_t>()};
    if (!en) { return stdx::none; }
    const auto at{std::ranges::find(en->variant_names, name)};
    const auto index{static_cast<usize>(at - en->variant_names.begin())};
    if (index < en->ast_enumerations.size()) {
        return declared_variant{.owner = &en->enclosing,
                                .name  = ast::node_id{en->ast_enumerations[index].name},
                                .type  = &enum_type};
    }
    // An enum `||` makes declares nothing, so the variant is the one it was merged from
    for (const auto source_enum : en->merged_from) {
        if (auto found{variant_named(*source_enum, name)}) { return found; }
    }
    return stdx::none;
}

// The `@field(x, name)` call written at `src`
[[nodiscard]] auto field_call_of(const mod::module_t& m, const source& src)
    -> stdx::option<const ast::call_expr&> {
    const auto node{src.as_opt<ast::node_id>()};
    const auto call{node ? m.ast.get_as_opt<ast::call_expr>(*node) : stdx::none};
    if (!call || call->arguments.size() != 2 ||
        ast::node_id{call->function}.get_builtin() != syntax::builtin_t::FIELD) {
        return stdx::none;
    }
    return call;
}

} // namespace

auto lsp_index::note_type(inst_id inst, const operand& value) -> void {
    note_type_at(a_.src_of(inst), value);
}

// Whether `value` has a type yet: a generic has none, nor does a value waiting for a store
auto lsp_index::is_typed(const operand& value) -> bool {
    if (const auto slot{value.as_opt<place>()}; slot && !slot->address.type) { return false; }
    if (const auto slot{value.as_opt<comptime_place>()};
        slot && slot->path.empty() && !a_.comp_.alloc_at(*slot).type) {
        return false;
    }
    if (const auto made{value.as_opt<gir::value>()}; made && !made->type) { return false; }
    return !(value.is<generic_ref>() || value.is<anon_init>() || value.is<cast_ref>() ||
             value.is<implicit_call>() || value.is<implicit_unwrap>() ||
             value.is<slice_literal>() || value.is<pack_ref>());
}

auto lsp_index::in_instance() const noexcept -> bool {
    return !a_.captures_.empty() || (a_.fn_ && (a_.fn_->from_generic || !a_.fn_->bindings.empty()));
}

auto lsp_index::index_type(ast::node_id name, types::type& type) -> void {
    auto& m{*a_.u_.source};
    // A name another body typed differently reads as whichever came first
    const auto typed{m.get_sema_type_opt(name)};
    if (in_instance() || (typed && &*typed != &type)) {
        m.index.note_per_instance(name.get_index());
    }
    // The first instance of a generic body stands for the others until its bounds are read
    if (a_.comp_.checking_bounds()) {
        m.set_sema_type(name, type);
    } else {
        DISCARD(m.set_sema_type_if(name, type));
    }
}

auto lsp_index::note_expected(const source& at, types::type& expected) -> void {
    const auto node{at.as_opt<ast::node_id>()};
    const auto kind{expected.get_kind()};
    const bool named{kind == types::type_kind::STRUCT || kind == types::type_kind::UNION ||
                     kind == types::type_kind::ENUM};
    if (!node || !named || !a_.comp_.indexing(a_.u_)) { return; }
    a_.u_.source->set_sema_type(*node, expected);
}

auto lsp_index::note_expected_arguments(gsl::span<const gsl::not_null<types::type*>> params,
                                        gsl::span<const ref>                         args) -> void {
    for (usize i{0}; i < args.size() && i < params.size(); ++i) {
        const auto inst{as_inst(args[i])};
        if (inst && a_.mod().tag_of(*inst) == tag::implicit_access) {
            note_expected(a_.src_of(*inst), *params[i]);
        }
    }
}

auto lsp_index::note_value(ast::node_id decl, const operand& value) -> void {
    auto&      m{*a_.u_.source};
    const auto stmt{m.ast.get_as_opt<ast::decl_stmt>(decl)};
    const auto known{stmt ? a_.comptime_value(value) : stdx::none};
    if (!known) { return; }
    if (a_.comp_.constants().is_type(*known)) {
        a_.comp_.note_layout(m, ast::node_id{stmt->name}, a_.comp_.constants().type_at(*known));
        return;
    }
    if (auto shown{a_.comp_.shown_value(*known)}) {
        m.index.set_value(ast::node_id{stmt->name}, std::move(*shown));
    }
}

auto lsp_index::note_method(const source& src, const instance& fn) -> void {
    note_method(src, *fn.owner, fn.func, fn.decl);
}

auto lsp_index::note_method(const source& src, const unit& owner, inst_id func, decl_id decl)
    -> void {
    if (!a_.comp_.indexing(a_.u_)) { return; }
    // An interface's default carries the interface's declaration, so its signature names it
    const auto signature{owner.uir->src_of(func).as_opt<ast::node_id>()};
    if (signature && a_.comp_.interface_method_name(*owner.source, *signature)) {
        note_interface_method(src, owner, func);
        return;
    }
    note_member_decl(src, owner, decl);
}

auto lsp_index::note_interface_method(const source& src, const unit& owner, inst_id func) -> void {
    if (!a_.comp_.indexing(a_.u_)) { return; }
    const auto signature{owner.uir->src_of(func).as_opt<ast::node_id>()};
    const auto name{signature ? a_.comp_.interface_method_name(*owner.source, *signature)
                              : stdx::none};
    if (name) { note_member(src, *owner.source, *name, stdx::none); }
}

auto lsp_index::note_type_at(const source& src, const operand& value) -> void {
    if (!a_.comp_.owns(a_.u_)) { return; }
    auto&      m{*a_.u_.source};
    const auto node{src.as_opt<ast::node_id>()};
    const auto name{named_identifier(m, src, false)};
    // An expression that names something is typed too, beside its name
    if (node && (!name || name->get_index() != node->get_index())) {
        note_expression(*node, value);
    }
    if (!name) { return; }

    // A module hovers as the module it names
    if (const auto imported{value.as_opt<module_ref>()}) {
        DISCARD(m.set_sema_type_if(*name, a_.comp_.ctx().get_module(*imported->target->source)));
        // A module named without an import of its own, like `builtin`, is still found
        if (a_.comp_.indexing(a_.u_)) { m.index_name(*name); }
        return;
    }

    // Nothing hovers over a generic, or a value still waiting for its type, like an untyped
    // `let mut` before the store that types it
    if (!is_typed(value)) { return; }

    // A member access is found under the cursor, `.len` too though it declares nothing
    if (a_.comp_.indexing(a_.u_) && node && m.ast.get_as_opt<ast::dot_expr>(*node)) {
        m.index_name(*name);
    }

    index_type(*name, a_.type_of(value));
}

auto lsp_index::note_expression(ast::node_id node, const operand& value) -> void {
    auto& m{*a_.u_.source};
    // A statement has no type, and a node of another module's tree isn't this module's to type
    if (!a_.comp_.indexing(a_.u_) || node.get_kind() >= ast::node_kind::BLOCK_STATEMENT ||
        node.get_index() >= m.ast.get_pool_sizes().nodes_size || !is_typed(value) ||
        value.is<module_ref>()) {
        return;
    }
    auto&      type{a_.type_of(value)};
    const auto kind{type.get_kind()};
    if (kind == types::type_kind::UNDEFINED || kind == types::type_kind::AUTO) { return; }

    if (!a_.index_pass_) { a_.index_pass_ = a_.comp_.next_index_pass(); }
    if (!m.index.claim(node.get_index(), *a_.index_pass_, a_.comp_.checking_bounds())) { return; }
    // An expression's last instruction is its result, unless that one yields nothing
    if (kind == types::type_kind::VOID_ && m.has_sema_type(node)) { return; }
    m.set_sema_type(node, type);
}

auto lsp_index::note_resolved_member(const source& src, const operand& member) -> void {
    if (!a_.comp_.indexing(a_.u_)) { return; }
    auto&      m{*a_.u_.source};
    const auto name{named_identifier(m, src, true)};
    // `.name` hovered first as the literal it's written as, so its member's type replaces that
    if (!name) { return; }
    // As in `index_type`, a member another body resolved to a different type is per instance
    auto&      type{a_.type_of(member)};
    const auto typed{m.get_sema_type_opt(*name)};
    if (in_instance() || (typed && &*typed != &type)) {
        m.index.note_per_instance(name->get_index());
    }
    m.set_sema_type(*name, type);
}

auto lsp_index::note_member(const source&              src,
                            const mod::module_t&       owner,
                            ast::node_id               name,
                            stdx::option<types::type&> type) -> void {
    if (!a_.comp_.indexing(a_.u_)) { return; }
    auto& m{*a_.u_.source};

    // `@field(x, "name")` names the member by a written string's text
    if (const auto call{field_call_of(m, src)}) {
        const auto arg{call->arguments[1].as_opt<ast::expr_handle>()};
        const auto written{arg && m.ast.get_as_opt<ast::string_expr>(*arg)
                               ? stdx::option<ast::node_id>{ast::node_id{*arg}}
                               : stdx::none};

        // A computed name names nothing of use here
        if (!written) { return; }
        const auto start{m.ast.location_of(*written)};
        const auto end{m.ast.end_location_of(*written)};
        if (start.line == end.line && end.column >= start.column + 2) {
            m.index.add({.written = *written,
                         .span    = {{start.line, start.column + 1}, {end.line, end.column - 1}},
                         .symbol  = sema::index::symbol_ref{.owner = &owner, .name = name}});
        }
        return;
    }
    const auto written{src.as_opt<ast::node_id>()};
    if (const auto at{written ? operator_span(m, *written) : stdx::none}) {
        m.index.add({.written     = *written,
                     .span        = *at,
                     .symbol      = sema::index::symbol_ref{.owner = &owner, .name = name},
                     .is_operator = true});
        return;
    }
    if (const auto step{written ? m.ast.get_as_opt<ast::dot_expr>(*written) : stdx::none};
        step && step->is_destructured) {
        m.index.add_step(ast::node_id{step->member},
                         sema::index::symbol_ref{.owner = &owner, .name = name});
        return;
    }
    const auto member{named_identifier(m, src, true)};
    if (!member) { return; }
    // A parent's module may hold older text, which the symbol is found in again by its key
    m.index_name(*member, sema::index::symbol_ref{.owner = &owner, .name = name});
    if (type) { index_type(*member, *type); }
}

auto lsp_index::note_member_decl(const source& src, const unit& owner, decl_id decl) -> void {
    if (!a_.comp_.indexing(a_.u_)) { return; }
    const auto& d{owner.uir->decl_at(decl)};
    if (!d.node) { return; }
    const auto& tree{owner.source->ast};
    if (const auto stmt{tree.get_as_opt<ast::decl_stmt>(*d.node)}) {
        note_member(src, *owner.source, ast::node_id{stmt->name}, stdx::none);
        return;
    }
    // A module a module imports is a member under the name the import gives it
    const auto import{tree.get_as_opt<ast::import_stmt>(*d.node)};
    const auto named{import ? import->get_name(tree) : stdx::none};
    if (named) { note_member(src, *owner.source, ast::node_id{named->first}, stdx::none); }
}

auto lsp_index::note_init_field(inst_id init, std::string_view name, types::type& type, usize index)
    -> void {
    if (!a_.comp_.indexing(a_.u_)) { return; }
    const auto&                tree{a_.u_.source->ast};
    stdx::option<ast::node_id> node;
    if (const auto written_at{a_.src_of(init).as_opt<ast::node_id>()}) { node = *written_at; }
    // `base with .{ ... }` names the fields in its literal
    if (const auto with{node ? tree.get_as_opt<ast::with_expr>(*node) : stdx::none}) {
        node = ast::node_id{with->overrides};
        note_expected(source{*node}, type);
    }
    const auto written{node ? tree.get_as_opt<ast::initializer_expr>(*node) : stdx::none};
    if (!written) { return; }
    for (const auto& entry : written->initializers) {
        if (!entry.member) { continue; }
        const auto& access{tree.get_as<ast::implicit_access_expr>(*entry.member)};
        if (tree.get_as<ast::identifier_expr>(access.member).name != name) { continue; }
        // `.|name|` shares its name with the binding it declares, so the field is at its `.`
        if (entry.shorthand) {
            const auto st{type.get_data().as_opt<types::struct_t>()};
            if (!st || index >= st->ast_fields.size()) { return; }
            const auto dot{tree.location_of(ast::node_id{*entry.member})};
            a_.u_.source->index.add({
                .written = ast::node_id{*entry.member},
                .span    = {dot, {dot.line, dot.column + 1}},
                .symbol = sema::index::symbol_ref{.owner = &st->enclosing,
                                                  .name = ast::node_id{st->ast_fields[index].name}},
            });
            return;
        }
        note_field(source{ast::node_id{*entry.member}}, type, index);
        return;
    }
}

auto lsp_index::note_space(const source& pattern, const operand& space) -> void {
    const auto node{pattern.as_opt<ast::node_id>()};
    if (!node || !a_.comp_.indexing(a_.u_)) { return; }
    const auto module{space.as_opt<module_ref>()};
    a_.u_.source->set_sema_type(
        *node,
        module ? a_.comp_.ctx().get_module(*module->target->source)
               : a_.comp_.ctx().get_meta(a_.comp_.constants().type_at(space.as<ip::index>())));
}

auto lsp_index::note_taken_name(const ast::initializer_expr::initializer& entry,
                                std::string_view                          name,
                                const operand&                            space) -> void {
    if (!a_.comp_.indexing(a_.u_) || !entry.member) { return; }
    const auto note{[&](const mod::module_t& owner, ast::node_id declared) {
        const ast::node_id written{*entry.member};
        // `.|name|` shares its name with the binding it declares, so the member is at its `.`
        if (!entry.shorthand) { return note_member(source{written}, owner, declared, stdx::none); }
        const auto dot{a_.u_.source->ast.location_of(written)};
        a_.u_.source->index.add({
            .written = written,
            .span    = {dot, {dot.line, dot.column + 1}},
            .symbol  = sema::index::symbol_ref{.owner = &owner, .name = declared},
        });
    }};
    const auto note_decl{[&](const unit& owner, decl_id decl) {
        const auto& d{owner.uir->decl_at(decl)};
        if (!d.node) { return; }
        const auto& tree{owner.source->ast};
        if (const auto stmt{tree.get_as_opt<ast::decl_stmt>(*d.node)}) {
            return note(*owner.source, ast::node_id{stmt->name});
        }
        const auto import{tree.get_as_opt<ast::import_stmt>(*d.node)};
        if (const auto named{import ? import->get_name(tree) : stdx::none}) {
            note(*owner.source, ast::node_id{named->first});
        }
    }};
    if (const auto module{space.as_opt<module_ref>()}) {
        if (const auto decl{modules::module_decl(*module, name)}) {
            note_decl(*module->target, *decl);
        }
        return;
    }

    auto& type{a_.comp_.constants().type_at(space.as<ip::index>())};
    if (const auto variant{variant_named(type, name)}) {
        return note(*variant->owner, variant->name);
    }
    const auto n{a_.comp_.nominal_of(type)};
    const auto ns{n ? n->owner->uir->namespace_of(n->inst) : stdx::none};
    if (!ns) { return; }
    for (const auto decl : ns->decls) {
        const auto& m{*n->owner->uir};
        if (m.string(m.decl_at(decl).name) == name) { return note_decl(*n->owner, decl); }
    }
}

auto lsp_index::note_variant(const source& src, types::type& enum_type, std::string_view name)
    -> void {
    if (!a_.comp_.indexing(a_.u_)) { return; }
    const auto variant{variant_named(enum_type, name)};
    if (variant) { note_member(src, *variant->owner, variant->name, *variant->type); }
}

auto lsp_index::note_declared_name(ast::node_id name, types::type& type) -> void {
    if (!a_.comp_.indexing(a_.u_)) { return; }
    auto& m{*a_.u_.source};
    m.index_declared(name);
    index_type(name, type);
}

auto lsp_index::note_field(const source& src, types::type& type, usize index) -> void {
    if (!a_.comp_.indexing(a_.u_)) { return; }
    if (const auto st{type.get_data().as_opt<types::struct_t>()};
        st && index < st->ast_fields.size()) {
        const auto& field{st->ast_fields[index]};
        note_member(src, st->enclosing, ast::node_id{field.name}, st->type_at(index));
    } else if (const auto ut{type.get_data().as_opt<types::union_t>()};
               ut && index < ut->ast_fields.size()) {
        const auto& field{ut->ast_fields[index]};
        note_member(src, ut->enclosing, ast::node_id{field.name}, ut->type_at(index));
    }
}

} // namespace ghoti::sema::analysis
