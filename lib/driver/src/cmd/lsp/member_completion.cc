#include "driver/cmd/lsp/member_completion.hh"

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/expression.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/statement.hh"
#include "driver/cmd/lsp/completion.hh"
#include "driver/cmd/lsp/completion_context.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/position_index.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/relations.hh"
#include "driver/cmd/lsp/resolve.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "module/module.hh"
#include "module/sema/index.hh"
#include "sema/context.hh"
#include "sema/declaration.hh"
#include "support/diagnostic.hh"
#include "types/aggregates.hh"
#include "types/kinds.hh"
#include "types/names.hh"
#include "types/type.hh"

namespace ghoti::lsp {

namespace {

// The identifier before the `.` the cursor follows, skipping the word being typed after it
[[nodiscard]] auto receiver_at(std::string_view source, source_location target)
    -> stdx::option<std::string_view> {
    auto at{offset_of(source, target)};
    while (at > 0 && is_word_char(source[at - 1])) { --at; }
    if (at == 0 || source[at - 1] != '.') { return stdx::none; }
    const auto end{--at};
    while (at > 0 && is_word_char(source[at - 1])) { --at; }
    if (at == end) { return stdx::none; }
    return stdx::string::substr(source, at, end - at);
}

[[nodiscard]] auto contains(const ast::AST& tree, ast::node_id id, source_location point) -> bool {
    const auto start{tree.location_of(id)};
    const auto end{tree.end_location_of(id)};
    const auto before{[](source_location a, source_location b) {
        return a.line < b.line || (a.line == b.line && a.column <= b.column);
    }};
    return before(start, point) && before(point, end);
}

// The top-level function whose declaration holds `target`
[[nodiscard]] auto enclosing_function(const mod::module_t& module, source_location target)
    -> stdx::option<const ast::function_expr&> {
    for (const auto root : module.ast.get_roots()) {
        const auto decl{module.ast.get_as_opt<ast::decl_stmt>(root)};
        if (!decl || !decl->value || !contains(module.ast, root, target)) { continue; }
        return module.ast.get_as_opt<ast::function_expr>(*decl->value);
    }
    return stdx::none;
}

// The interface a declaration holds, or the one a constructor like returns
[[nodiscard]] auto interface_declared_by(const mod::module_t& owner, ast::node_id decl_node)
    -> stdx::option<const ast::interface_expr&> {
    const auto decl{owner.ast.get_as_opt<ast::decl_stmt>(decl_node)};
    if (!decl || !decl->value) { return stdx::none; }
    if (const auto iface{owner.ast.get_as_opt<ast::interface_expr>(*decl->value)}) { return iface; }
    if (!owner.ast.get_as_opt<ast::function_expr>(*decl->value)) { return stdx::none; }
    const source_span span{owner.ast.location_of(*decl->value),
                           owner.ast.end_location_of(*decl->value)};
    for (const auto id : owner.ast.nodes_of<ast::interface_expr>()) {
        const auto at{owner.ast.location_of(id)};
        if (span.start <= at && at < span.end) { return owner.ast.get_as<ast::interface_expr>(id); }
    }
    return stdx::none;
}

// An interface declaration with the module that holds it
struct found_interface {
    gsl::not_null<const mod::module_t*>       owner;
    gsl::not_null<const ast::interface_expr*> iface;
};

[[nodiscard]] auto resolve_interface(const mod::module_manager&        manager,
                                     const mod::module_t&              from,
                                     gsl::span<const std::string_view> path)
    -> stdx::option<found_interface> {
    const auto found{resolve_declaration(manager, from, path)};
    if (!found) { return stdx::none; }
    const auto iface{found->owner->ast.get_as_opt<ast::interface_expr>(*found->decl->value)};
    if (!iface) { return stdx::none; }
    return found_interface{.owner = found->owner, .iface = iface.get()};
}

// What the receiver's bounds name: its `impl I` interfaces, or the `where` items on its type
[[nodiscard]] auto bounds_of(const ast::AST&           tree,
                             const ast::function_expr& fn,
                             std::string_view receiver) -> std::vector<ast::explicit_type_id> {
    for (usize i{0}; i < fn.parameters.size(); ++i) {
        const auto& param{fn.parameters[i]};
        const auto  name{tree.get_as_opt<ast::identifier_expr>(param.name)};
        if (!name || name->name != receiver || !param.explicit_type) { continue; }

        for (const auto& bound : fn.impl_bounds) {
            if (bound.param_index == i) { return bound.interfaces; }
        }

        const auto type_path{type_path_of(tree, *param.explicit_type)};
        if (!type_path || type_path->size() != 1) { return {}; }
        std::vector<ast::explicit_type_id> bounds;
        for (const auto& item : fn.where_clause) {
            if (!item.subject) { continue; }
            const auto subject{type_path_of(tree, *item.subject)};
            if (subject && *subject == *type_path) {
                bounds.insert(bounds.end(), item.interfaces.begin(), item.interfaces.end());
            }
        }
        return bounds;
    }
    return {};
}

// The members of `first` and of every interface it requires, once each by name
auto collect_members(const mod::module_manager& manager,
                     const found_interface&     first,
                     std::vector<std::string>&  seen,
                     json&                      out) -> void {
    std::vector<found_interface>                                            pending{first};
    ankerl::unordered_dense::set<gsl::not_null<const ast::interface_expr*>> read;
    for (usize at{0}; at < pending.size(); ++at) {
        const auto found{pending[at]};
        if (!read.insert(found.iface).second) { continue; }
        const auto& owner{*found.owner};
        const auto  add{
            [&](ast::identifier_handle name_at, completion_kind kind, std::string detail) {
                const auto name{owner.ast.get_as<ast::identifier_expr>(name_at).name};
                if (std::ranges::contains(seen, name)) { return; }
                seen.emplace_back(name);
                json item = {
                    {"label", std::string{name}},
                    {"kind", std::to_underlying(kind)},
                    {"detail", std::move(detail)},
                };
                attach_symbol(item, {.owner = &owner, .name = ast::node_id{name_at}});
                out.push_back(ranked(std::move(item), completion_rank::INHERITED));
            }};

        for (const auto& method : found.iface->methods) {
            const auto name{owner.ast.get_as_opt<ast::identifier_expr>(method.name)};
            const auto fn{owner.ast.get_as_opt<ast::function_expr>(method.signature)};
            if (!name || !fn) { continue; }
            add(method.name,
                completion_kind::METHOD,
                std::string{
                    owner.source_between(owner.ast.location_of(method.signature),
                                         owner.ast.end_location_of(fn->explicit_return_type))});
        }
        for (const auto& constant : found.iface->assoc_consts) {
            const auto name{owner.ast.get_as_opt<ast::identifier_expr>(constant.name)};
            if (!name) { continue; }
            add(constant.name,
                completion_kind::CONSTANT,
                std::string{owner.source_of(constant.explicit_type)});
        }

        for (const auto required : found.iface->requirements) {
            const auto path{type_path_of(owner.ast, required)};
            const auto next{path ? resolve_interface(manager, owner, *path) : stdx::none};
            if (next) { pending.emplace_back(*next); }
        }
    }
}

// The completions `receiver`'s bounds in `fn` offer, null when it has none
auto members_from(const mod::module_manager& manager,
                  const mod::module_t&       module,
                  const ast::function_expr&  fn,
                  std::string_view           receiver) -> json {
    const auto bounds{bounds_of(module.ast, fn, receiver)};
    if (bounds.empty()) { return nullptr; }

    auto                     out = json::array();
    std::vector<std::string> seen;
    for (const auto bound : bounds) {
        const auto path{type_path_of(module.ast, bound)};
        if (!path) { continue; }
        if (const auto found{resolve_interface(manager, module, *path)}) {
            collect_members(manager, *found, seen, out);
        }
    }
    return out;
}

// How a type's members are being reached, which decides the ones that can be named
enum class member_reach : u8 {
    VALUE,    // `value.`: fields and methods taking `self`
    TYPE,     // `Type.`: variants and everything declared
    IMPLICIT, // `.`: variants and what's declared without `self`
};

// The members reached one way through one type, once each by name
class member_list {
  public:
    member_list(const mod::module_manager&  manager,
                const types::type_name_map& type_names,
                const mod::module_t&        from,
                member_reach                reach)
        : manager_{manager}, type_names_{type_names}, from_{from}, reach_{reach} {}

    [[nodiscard]] auto take() -> json { return std::move(out_); }
    [[nodiscard]] auto has(std::string_view name) const -> bool {
        return std::ranges::contains(seen_, name);
    }

    // Offers none of `names`, which are written already
    auto leave_out(gsl::span<const std::string_view> names) -> void {
        seen_.insert(seen_.end(), names.begin(), names.end());
    }

    auto add(std::string_view                      name,
             completion_kind                       kind,
             std::string                           detail,
             stdx::option<sema::index::symbol_ref> symbol = stdx::none,
             completion_rank                       rank   = completion_rank::MEMBER) -> void {
        if (std::ranges::contains(seen_, name)) { return; }
        seen_.emplace_back(name);
        json item = {
            {"label", std::string{name}},
            {"kind", std::to_underlying(kind)},
            {"detail", std::move(detail)},
        };
        if (symbol) { attach_symbol(item, *symbol); }
        out_.push_back(ranked(std::move(item), rank));
    }

    auto add_field(std::string_view name, stdx::option<types::type&> type) -> void {
        add(name, completion_kind::FIELD, type ? type->to_string(type_names_) : std::string{});
    }

    // The ones of `members` that `reach_` can name
    auto add_declared(const mod::module_t&    owner,
                      const ast::member_list& members,
                      completion_rank         rank = completion_rank::MEMBER) -> void {
        for (const auto member : members) {
            const auto decl{owner.ast.get_as_opt<ast::decl_stmt>(member)};
            if (!decl || !decl->value) { continue; }
            const auto name{owner.ast.get_as_opt<ast::identifier_expr>(decl->name)};
            const auto fn{owner.ast.get_as_opt<ast::function_expr>(*decl->value)};
            const bool takes_self{fn && fn->self};
            if (!name || (reach_ == member_reach::VALUE && !takes_self) ||
                (reach_ == member_reach::IMPLICIT && takes_self)) {
                continue;
            }
            if (!manager_.reaches(decl->access(), owner, from_)) { continue; }
            const sema::index::symbol_ref declared{.owner = &owner,
                                                   .name  = ast::node_id{decl->name}};
            if (!fn) {
                add(name->name, completion_kind_of(owner, *decl), {}, declared, rank);
                continue;
            }
            add(name->name,
                fn->self ? completion_kind::METHOD : completion_kind::FUNCTION,
                std::string{
                    owner.source_between(owner.ast.location_of(*decl->value),
                                         owner.ast.end_location_of(fn->explicit_return_type))},
                declared,
                rank);
        }
    }

    // A module's top-level declarations, the ones another module can't name left out
    auto add_module(const mod::module_t& imported) -> void {
        for (const auto root : imported.ast.get_roots()) {
            // A module it imports under a name is reached through it when the import is `pub`
            if (const auto import_node{imported.ast.get_as_opt<ast::import_stmt>(root)}) {
                const auto named{import_node->get_name(imported.ast)};
                if (named && manager_.reaches(ast::import_stmt::access(root), imported, from_)) {
                    add(named->second, completion_kind::MODULE, {});
                }
                continue;
            }
            const auto decl{imported.ast.get_as_opt<ast::decl_stmt>(root)};
            if (!decl || decl->is_synthesized) { continue; }
            const auto name{imported.ast.get_as_opt<ast::identifier_expr>(decl->name)};
            if (!name) { continue; }
            if (!manager_.reaches(decl->access(), imported, from_)) { continue; }
            const auto fn{decl->value ? imported.ast.get_as_opt<ast::function_expr>(*decl->value)
                                      : stdx::none};
            add(name->name,
                completion_kind_of(imported, *decl),
                fn ? std::string{imported.source_between(
                         imported.ast.location_of(*decl->value),
                         imported.ast.end_location_of(fn->explicit_return_type))}
                   : std::string{},
                sema::index::symbol_ref{.owner = &imported, .name = ast::node_id{decl->name}});
        }
    }

    // The methods of each `impl` block written for the type `symbol` declares
    auto add_impls(const relation_index& relations, const sema::index::symbol_ref& symbol) -> void {
        // Blocks are found by the symbol as it is now, and a type may name it as it was
        const auto now{current_symbol(manager_, symbol)};
        if (!now) { return; }
        // An inherent impl's methods are the type's own, which a call takes ahead of an interface's
        const auto impls{relations.impls_for(*now)};
        for (const bool inherent : {true, false}) {
            for (const auto& impl : impls) {
                if (!impl.interface == inherent) { add_block(*impl.owner, impl.block); }
            }
        }
    }

    // Whether what `owner` declares without `pub` can be named here
    [[nodiscard]] auto is_own(const mod::module_t& owner) const -> bool {
        return manager_.is_same_module(owner, from_);
    }

    // Whether what `owner` declares at `level` can be named here
    [[nodiscard]] auto reaches(ast::access_level level, const mod::module_t& owner) const -> bool {
        return manager_.reaches(level, owner, from_);
    }

    // The methods of `block`, then what it leaves to its interface's defaults
    auto add_block(const mod::module_t& owner,
                   ast::node_id         block,
                   completion_rank      rank = completion_rank::MEMBER) -> void {
        const auto& written{owner.ast.get_as<ast::impl_stmt>(block)};
        add_declared(owner, written.members, rank);
        if (reach_ == member_reach::IMPLICIT || !written.interface_type) { return; }

        // The interface is the head of what the block names, `I` of `I(T)`
        auto use{owner.index.of(*written.interface_type, owner)};
        if (const auto call{owner.ast.get_as_opt<ast::call_expr>(*written.interface_type)}) {
            ast::node_id callee{call->function};
            if (const auto dot{owner.ast.get_as_opt<ast::dot_expr>(callee)}) {
                callee = dot->member;
            }
            use = owner.index.of(callee, owner);
        }
        const auto declared{use && use->symbol ? sema::declaration_of(*use->symbol) : stdx::none};
        if (!declared || !declared->owner || !declared->decl) { return; }
        const auto& home{*declared->owner};
        if (const auto iface{interface_declared_by(home, *declared->decl)}) {
            collect_members(manager_, {.owner = &home, .iface = &*iface}, seen_, out_);
        }
    }

  private:
    const mod::module_manager&  manager_;
    const types::type_name_map& type_names_;
    const mod::module_t&        from_;
    member_reach                reach_;
    std::vector<std::string>    seen_{};
    json                        out_ = json::array();
};

// A value's type with the references and pointers a member access reads through taken off
[[nodiscard]] auto read_through(const types::type& type) -> const types::type& {
    gsl::not_null<const types::type*> at{&type};
    while (true) {
        if (const auto ref{at->get_data().as_opt<types::reference>()}) {
            at = &ref->underlying;
        } else if (const auto ptr{at->get_data().as_opt<types::pointer>()}) {
            at = &ptr->underlying;
        } else {
            return *at;
        }
    }
}

// The symbol of the declaration in `owner` whose value is the expression `node`
[[nodiscard]] auto declaring_symbol(const mod::module_t& owner, ast::node_id node)
    -> stdx::option<sema::index::symbol_ref> {
    const auto all{owner.index.symbols().all()};
    const auto found{std::ranges::find_if(all, [&](const sema::index::symbol& s) {
        const auto decl{s.decl ? owner.ast.get_as_opt<ast::decl_stmt>(*s.decl) : stdx::none};
        return decl && decl->value && decl->value->get_index() == node.get_index();
    })};
    if (found == all.end()) { return stdx::none; }
    return sema::index::symbol_ref{.owner = &owner, .name = found->name};
}

// What a value of `type` has, false when its type is one whose members aren't listed
[[nodiscard]] auto add_value_members(member_list&                members,
                                     const relation_index&       relations,
                                     const types::type_name_map& type_names,
                                     const types::type&          type) -> bool {
    const auto& data{type.get_data()};
    const auto  declared{
        [&](const mod::module_t& owner, stdx::option<ast::node_id> node, const auto& members_of) {
            if (!node) { return; }
            members.add_declared(owner, members_of(*node));
            if (const auto symbol{declaring_symbol(owner, *node)}) {
                members.add_impls(relations, *symbol);
            }
        }};

    // The fields a `@[flatten]` field of `holder` makes reachable from it
    const auto promoted{[&](this const auto& self, const types::type& holder) -> void {
        const auto fields_of{
            [](const types::type& t) -> std::pair<gsl::span<const std::string_view>,
                                                  gsl::span<const stdx::option<types::type&>>> {
                if (const auto s{t.get_data().as_opt<types::struct_t>()}) {
                    return {s->field_names, s->fields};
                }
                if (const auto u{t.get_data().as_opt<types::union_t>()}) {
                    return {u->field_names, u->fields};
                }
                return {};
            }};
        const auto [names, types]{fields_of(holder)};
        for (usize i{0}; i < names.size(); ++i) {
            if (!types::is_flattened_field(holder, i) || !types[i]) { continue; }
            const auto [inner_names, inner_types]{fields_of(*types[i])};
            for (usize j{0}; j < inner_names.size(); ++j) {
                members.add_field(inner_names[j], inner_types[j]);
            }
            self(*types[i]);
        }
    }};

    if (const auto st{data.as_opt<types::struct_t>()}) {
        for (usize i{0}; i < st->field_names.size(); ++i) {
            if (!members.reaches(st->field_access(i), st->enclosing)) { continue; }
            members.add_field(st->field_names[i], st->fields[i]);
        }
        promoted(type);
        // A tuple's arity reads like a field too
        if (st->is_tuple) { members.add("len", completion_kind::FIELD, "usize"); }
        declared(st->enclosing, st->node, [&](ast::node_id node) -> const ast::member_list& {
            return st->enclosing.ast.get_as<ast::struct_expr>(node).members;
        });
        return true;
    }
    if (const auto un{data.as_opt<types::union_t>()}) {
        for (usize i{0}; i < un->field_names.size(); ++i) {
            members.add_field(un->field_names[i], un->fields[i]);
        }
        promoted(type);
        declared(un->enclosing, un->node, [&](ast::node_id node) -> const ast::member_list& {
            return un->enclosing.ast.get_as<ast::union_expr>(node).members;
        });
        return true;
    }
    if (const auto op{data.as_opt<types::opaque_t>()}) {
        declared(op->enclosing, op->node, [&](ast::node_id node) -> const ast::member_list& {
            return op->enclosing.ast.get_as<ast::struct_expr>(node).members;
        });
        return true;
    }
    if (const auto en{data.as_opt<types::enum_t>()}) {
        declared(en->enclosing, en->node, [&](ast::node_id node) -> const ast::member_list& {
            return en->enclosing.ast.get_as<ast::enum_expr>(node).members;
        });
        return en->node.has_value();
    }

    const auto slice{data.as_opt<types::slice>()};
    const auto array{data.as_opt<types::array>()};
    if (!slice && !array) { return false; }
    const auto& element{slice ? slice->underlying : array->underlying};
    members.add("len", completion_kind::FIELD, "usize");
    members.add("ptr", completion_kind::FIELD, fmt::format("^{}", element.to_string(type_names)));
    return true;
}

// What the type that `written` declares has when named: its variants and all it declares
[[nodiscard]] auto
add_type_members(member_list& members, const mod::module_t& owner, ast::node_id written) -> bool {
    const auto& tree{owner.ast};
    const auto  variant{[&](ast::identifier_handle name) {
        if (const auto ident{tree.get_as_opt<ast::identifier_expr>(name)}) {
            members.add(ident->name,
                        completion_kind::MEMBER,
                        {},
                        sema::index::symbol_ref{.owner = &owner, .name = ast::node_id{name}});
        }
    }};

    stdx::option<const ast::member_list&> declared;
    if (const auto st{tree.get_as_opt<ast::struct_expr>(written)}) {
        declared = st->members;
    } else if (const auto un{tree.get_as_opt<ast::union_expr>(written)}) {
        // A union's type names its fields as the variants a value is built from
        for (const auto& field : un->fields) { variant(field.name); }
        declared = un->members;
    } else if (const auto en{tree.get_as_opt<ast::enum_expr>(written)}) {
        for (const auto& enumeration : en->enumerations) { variant(enumeration.name); }
        declared = en->members;
    } else {
        return false;
    }

    members.add_declared(owner, *declared);
    return true;
}

// What the type a declaration's value writes has when named, with what its impls give it
[[nodiscard]] auto add_type_members(member_list&          members,
                                    const relation_index& relations,
                                    const mod::module_t&  owner,
                                    const ast::decl_stmt& decl) -> bool {
    if (!decl.value || !add_type_members(members, owner, ast::node_id{*decl.value})) {
        return false;
    }
    members.add_impls(relations, {.owner = &owner, .name = ast::node_id{decl.name}});
    return true;
}

// The declaration whose value is `written`, or the function that makes the type it writes
[[nodiscard]] auto declaration_around(const mod::module_t& owner, ast::node_id written)
    -> stdx::option<const ast::decl_stmt&> {
    const auto&                         tree{owner.ast};
    const auto                          at{tree.location_of(written)};
    stdx::option<const ast::decl_stmt&> found;
    source_location                     found_start;
    for (const auto id : tree.nodes_of<ast::decl_stmt>()) {
        const auto start{tree.location_of(id)};
        if (at < start || tree.end_location_of(id) <= at) { continue; }
        if (found && start < found_start) { continue; }
        found.emplace(tree.get_as<ast::decl_stmt>(id));
        found_start = start;
    }
    return found;
}

} // namespace

auto receiver_member_completions(const mod::module_manager&                  manager,
                                 const relation_index&                       relations,
                                 const types::type_name_map&                 type_names,
                                 const mod::module_t&                        module,
                                 const completion_context&                   context,
                                 stdx::option<const sema::applied_impl_map&> applied) -> json {
    PROFILE_FUNCTION();
    if (!context.receiver_end) { return nullptr; }

    // A name that declares a type offers what the type has, through an alias too
    const auto name{name_at(module, *context.receiver_end)};
    const auto named{name ? name->symbol.and_then(sema::declaration_of) : stdx::none};
    if (named && named->owner && named->decl) {
        const auto& owner{*named->owner};
        if (const auto decl{owner.ast.get_as_opt<ast::decl_stmt>(*named->decl)}) {
            member_list members{manager, type_names, module, member_reach::TYPE};
            if (add_type_members(members, relations, owner, *decl)) { return members.take(); }
            const auto path{decl->value ? path_of(owner.ast, *decl->value) : stdx::none};
            const auto aliased{path ? resolve_declaration(manager, owner, *path) : stdx::none};
            if (aliased && add_type_members(members, relations, *aliased->owner, *aliased->decl)) {
                return members.take();
            }
        }
    }

    const auto receiver{expression_at(module, *context.receiver_end)};
    const auto typed{receiver ? module.get_sema_type_opt(*receiver) : stdx::none};
    if (!typed) { return nullptr; }
    if (const auto imported{typed->get_data().as_opt<types::module_t>()}) {
        member_list members{manager, type_names, module, member_reach::TYPE};
        members.add_module(imported->imported);
        return members.take();
    }

    member_list members{manager, type_names, module, member_reach::VALUE};
    const auto& value_type{read_through(*typed)};
    bool        listed{add_value_members(members, relations, type_names, value_type)};

    // What an impl gives without naming the type is listed after the type's own members
    if (applied) {
        if (const auto sites{applied->find(&value_type)}; sites != applied->end()) {
            for (const auto& site : sites->second) {
                members.add_block(*site.owner, site.block, completion_rank::INHERITED);
            }
            listed = listed || !sites->second.empty();
        }
    }
    if (!listed) { return nullptr; }

    // A future, which polls and cancels, is awaited
    if (members.has("poll") && members.has("poll_cancel")) {
        members.add("await", completion_kind::KEYWORD, "wait for its output");
    }
    return members.take();
}

auto implicit_member_completions(const mod::module_manager&  manager,
                                 const relation_index&       relations,
                                 const types::type_name_map& type_names,
                                 const mod::module_t&        module,
                                 const completion_context&   context) -> json {
    PROFILE_FUNCTION();
    if (!context.dot) { return nullptr; }
    const auto&                tree{module.ast};
    stdx::option<types::type&> expected;
    for (const auto id : tree.nodes_of<ast::implicit_access_expr>()) {
        if (tree.location_of(id) == *context.dot) { expected = module.get_sema_type_opt(id); }
    }
    if (!expected) { return nullptr; }

    // The type is found where it's declared, which lists its variants as written
    const auto& data{expected->get_data()};
    const auto  home{[&] -> stdx::option<std::pair<const mod::module_t&, ast::node_id>> {
        const auto found{[](const auto& aggregate) {
            return aggregate.node.transform([&](ast::node_id node) {
                return std::pair<const mod::module_t&, ast::node_id>{aggregate.enclosing, node};
            });
        }};
        if (const auto st{data.as_opt<types::struct_t>()}) { return found(*st); }
        if (const auto un{data.as_opt<types::union_t>()}) { return found(*un); }
        if (const auto en{data.as_opt<types::enum_t>()}) { return found(*en); }
        return stdx::none;
    }()};
    if (!home) { return nullptr; }
    const auto symbol{declaring_symbol(home->first, home->second)};
    const auto decl{symbol.and_then(sema::declaration_of)};
    if (!decl || !decl->decl) { return nullptr; }

    member_list members{manager, type_names, module, member_reach::IMPLICIT};
    const auto& stmt{home->first.ast.get_as<ast::decl_stmt>(*decl->decl)};
    if (!add_type_members(members, relations, home->first, stmt)) { return nullptr; }
    return members.take();
}

auto field_name_completions(const mod::module_manager& manager,
                            const mod::module_t&       module,
                            const completion_context&  context) -> json {
    PROFILE_FUNCTION();
    const auto found{resolve_declaration(manager, module, context.initialized)};
    if (!found || !found->decl->value) { return nullptr; }
    const auto& owner{*found->owner};
    const auto& tree{owner.ast};

    auto       out = json::array();
    const auto add{[&](const auto& field) {
        const auto name{tree.get_as_opt<ast::identifier_expr>(field.name)};
        if (!name || std::ranges::contains(context.written, name->name)) { return; }
        json item = {
            {"label", std::string{name->name}},
            {"kind", std::to_underlying(completion_kind::FIELD)},
            {"detail", std::string{owner.source_of(field.explicit_type)}},
        };
        attach_symbol(item, {.owner = &owner, .name = ast::node_id{field.name}});
        out.push_back(ranked(std::move(item), completion_rank::MEMBER));
    }};
    if (const auto st{tree.get_as_opt<ast::struct_expr>(*found->decl->value)}) {
        for (const auto& field : st->fields) {
            if (manager.reaches(field.access(), owner, module)) { add(field); }
        }
    } else if (const auto un{tree.get_as_opt<ast::union_expr>(*found->decl->value)}) {
        for (const auto& field : un->fields) { add(field); }
    } else {
        return nullptr;
    }

    return out;
}

// What a destructuring of `space`, a module or a type, can take by name
[[nodiscard]] static auto names_in(const mod::module_manager&        manager,
                                   const relation_index&             relations,
                                   const types::type_name_map&       type_names,
                                   const mod::module_t&              from,
                                   const types::type&                space,
                                   gsl::span<const std::string_view> taken) -> json {
    member_list members{manager, type_names, from, member_reach::TYPE};
    members.leave_out(taken);
    if (const auto imported{space.get_data().as_opt<types::module_t>()}) {
        members.add_module(imported->imported);
        return members.take();
    }
    const auto& type{types::denoted_type(space)};
    const auto  st{type.get_data().as_opt<types::struct_t>()};
    const auto  un{type.get_data().as_opt<types::union_t>()};
    const auto  en{type.get_data().as_opt<types::enum_t>()};
    const auto  written{st ? st->node : un ? un->node : en ? en->node : stdx::none};
    if (!written) { return nullptr; }
    const auto& owner{st ? st->enclosing : un ? un->enclosing : en->enclosing};
    if (!add_type_members(members, owner, *written)) { return nullptr; }
    if (const auto decl{declaration_around(owner, *written)}) {
        members.add_impls(relations, {.owner = &owner, .name = ast::node_id{decl->name}});
    }
    return members.take();
}

auto struct_field_completions(const mod::module_manager&  manager,
                              const relation_index&       relations,
                              const types::type_name_map& type_names,
                              const mod::module_t&        module,
                              const completion_context&   context) -> json {
    PROFILE_FUNCTION();
    if (!context.dot) { return nullptr; }
    const auto& tree{module.ast};

    // The innermost pattern around the `.` whose struct type analysis noted
    const auto                           before{[](source_location a, source_location b) {
        return a.line < b.line || (a.line == b.line && a.column <= b.column);
    }};
    stdx::option<const types::struct_t&> found;
    stdx::option<const types::type&>     space;
    stdx::option<source_location>        found_start;
    for (const auto id : tree.nodes_of<ast::initializer_expr>()) {
        const auto start{tree.location_of(id)};
        if (!before(start, *context.dot) || !before(*context.dot, tree.end_location_of(id))) {
            continue;
        }
        if (found_start && before(start, *found_start)) { continue; }
        const auto type{module.get_sema_type_opt(id)};
        const auto st{type ? type->get_data().as_opt<types::struct_t>() : stdx::none};
        // A destructuring of a module or a type takes any name it has
        const bool taken{type && (type->get_kind() == types::type_kind::MODULE ||
                                  type->get_kind() == types::type_kind::TYPE)};
        if (!st && !taken) { continue; }
        found.reset();
        space.reset();
        if (st) {
            found.emplace(*st);
        } else {
            space.emplace(*type);
        }
        found_start = start;
    }
    if (space) { return names_in(manager, relations, type_names, module, *space, context.written); }
    if (!found) { return nullptr; }

    auto out = json::array();
    for (usize i{0}; i < found->field_names.size(); ++i) {
        const auto name{found->field_names[i]};
        if (std::ranges::contains(context.written, name)) { continue; }
        if (!manager.reaches(found->field_access(i), found->enclosing, module)) { continue; }
        json item = {
            {"label", std::string{name}},
            {"kind", std::to_underlying(completion_kind::FIELD)},
        };
        if (i < found->fields.size() && found->fields[i]) {
            item.set("detail", found->fields[i]->to_string());
        }
        out.push_back(ranked(std::move(item), completion_rank::MEMBER));
    }
    return out;
}

auto match_arm_completions(const mod::module_t&      module,
                           source_location           target,
                           const completion_context& context) -> json {
    PROFILE_FUNCTION();
    if (context.match_subject.empty()) { return nullptr; }
    // The statement may not have parsed yet, so the name is found by scope and not in the tree
    stdx::option<types::type&> type;
    for (const auto s : module.index.symbols().visible_at(module, target)) {
        if (module.ast.get_as<ast::identifier_expr>(s->name).name == context.match_subject) {
            type = module.get_sema_type_opt(s->name);
            break;
        }
    }
    if (!type) { return nullptr; }

    const auto& data{read_through(*type).get_data()};
    const auto  un{data.as_opt<types::union_t>()};
    const auto  en{data.as_opt<types::enum_t>()};
    if (!un && !en) { return nullptr; }
    auto out = json::array();
    for (const auto name : un ? un->field_names : en->variant_names) {
        out.push_back(ranked(
            {{"label", std::string{name}}, {"kind", std::to_underlying(completion_kind::MEMBER)}},
            completion_rank::MEMBER));
    }
    return out;
}

auto bound_member_completions(const mod::module_manager& manager,
                              const mod::module_t&       module,
                              source_location            target) -> json {
    PROFILE_FUNCTION();
    const std::string_view source{module.source};
    const auto             receiver{receiver_at(source, target)};
    if (!receiver) { return nullptr; }
    // A half-typed `x.` keeps its function in a recovered tree
    if (const auto fn{enclosing_function(module, target)}) {
        return members_from(manager, module, *fn, *receiver);
    }
    return nullptr;
}

} // namespace ghoti::lsp
