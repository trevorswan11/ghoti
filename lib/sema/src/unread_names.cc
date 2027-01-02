#include "sema/unread_names.hh"

#include <algorithm>
#include <iterator>
#include <ranges>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <stdx/hash.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "ast/expression.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/statement.hh"
#include "ast/type.hh"
#include "module/module.hh"
#include "module/sema/index.hh"
#include "support/diagnostic.hh"
#include "syntax/token_type.hh"

namespace ghoti::sema {

namespace {

using index::symbol;
using index::symbol_kind;
using index::symbol_ref;

// What a `.` reads from: a module's top level, or the declaration of a type in it
struct name_space {
    gsl::not_null<const mod::module_t*> owner;
    stdx::option<const symbol&>         type{};
};

class unread_names {
  public:
    unread_names(mod::module_t& m, const mod::module_manager& manager) : m_{m}, manager_{manager} {}

    auto run() -> void {
        const auto read{[&](const ast::dot_expr& dot) {
            if (dot.is_destructured || is_named(dot.member)) { return; }
            if (const auto named{named_by(m_, dot)}) { note(dot.member, *named); }
        }};
        for (const auto id : m_.ast.nodes_of<ast::dot_expr>()) {
            read(m_.ast.get_as<ast::dot_expr>(id));
        }
        m_.ast.each_type<ast::dot_expr>(read);
        read_implicit();
        if (found_.empty()) { return; }

        for (const auto& [member, named] : found_) { m_.index_name(member, named); }
        m_.index.finish(m_);
    }

  private:
    struct place {
        gsl::not_null<const mod::module_t*> owner;
        usize                               name;

        auto operator==(const place&) const noexcept -> bool = default;
    };

    struct place_hash {
        [[nodiscard]] static auto operator()(const place& p) noexcept -> u64 {
            return stdx::hasher{reinterpret_cast<u64>(p.owner.get())}.combine(p.name).finalize();
        }
    };

  private:
    // Whether analysis found what `name` stands for. One it only typed is named without a symbol
    [[nodiscard]] auto is_named(ast::node_id name) const -> bool {
        const auto use{m_.index.of(name, m_)};
        return use && use->symbol;
    }

    auto note(ast::node_id name, const symbol_ref& named) -> void {
        found_.emplace_back(name, named);
    }

    // `.name` and `.name(...)` are of the type written for the result or the binding they give
    auto read_implicit() -> void {
        const auto read{[&](ast::expr_handle value, ast::explicit_type_id type) {
            ast::node_id at{value};
            if (const auto call{m_.ast.get_as_opt<ast::call_expr>(at)}) { at = call->function; }
            const auto implicit{m_.ast.get_as_opt<ast::implicit_access_expr>(at)};
            if (!implicit || is_named(implicit->member)) { return; }
            const auto from{space_named(m_, type)};
            const auto named{from ? member_of(*from, name_at(m_, implicit->member)) : stdx::none};
            if (named) { note(implicit->member, *named); }
        }};
        for (const auto id : m_.ast.nodes_of<ast::decl_stmt>()) {
            const auto& decl{m_.ast.get_as<ast::decl_stmt>(id)};
            if (decl.value && decl.explicit_type) { read(*decl.value, *decl.explicit_type); }
        }

        // Each function's body after those of the functions around it, as they're in source order
        struct body_of {
            source_span           span;
            ast::explicit_type_id returned;
        };
        std::vector<body_of> bodies;
        for (const auto id : m_.ast.nodes_of<ast::function_expr>()) {
            const auto& fn{m_.ast.get_as<ast::function_expr>(id)};
            if (!fn.body) { continue; }
            const ast::node_id body{*fn.body};
            bodies.emplace_back<body_of>(
                {.span     = {m_.ast.location_of(body), m_.ast.end_location_of(body)},
                 .returned = fn.explicit_return_type});
        }
        std::ranges::sort(bodies, {}, [](const body_of& body) { return body.span.start; });
        for (const auto id : m_.ast.nodes_of<ast::return_stmt>()) {
            const auto& returned{m_.ast.get_as<ast::return_stmt>(id)};
            if (!returned.expression) { continue; }
            const auto at{m_.ast.location_of(id)};
            const auto after{std::ranges::upper_bound(
                bodies, at, {}, [](const body_of& body) { return body.span.start; })};
            const auto around{std::ranges::find_if(
                std::ranges::subrange{std::make_reverse_iterator(after),
                                      std::make_reverse_iterator(bodies.begin())},
                [&](const body_of& body) { return at < body.span.end; })};
            if (around.base() != bodies.begin()) { read(*returned.expression, around->returned); }
        }
    }

    // The symbol the member of `dot` stands for
    [[nodiscard]] auto named_by(const mod::module_t& in, const ast::dot_expr& dot)
        -> stdx::option<symbol_ref> {
        const auto from{space_named(in, dot.object)};
        if (!from) { return stdx::none; }
        return member_of(*from, name_at(in, dot.member));
    }

    [[nodiscard]] static auto name_at(const mod::module_t& in, ast::node_id name)
        -> std::string_view {
        return in.ast.get_as<ast::identifier_expr>(name).name;
    }

    // The module or the type whose members `expr` gives, as itself or as a value of the type
    [[nodiscard]] auto space_named(const mod::module_t& in, ast::node_id expr)
        -> stdx::option<name_space> {
        if (const auto name{in.ast.get_as_opt<ast::identifier_expr>(expr)}) {
            const auto use{in.index.of(expr, in)};
            if (use && use->symbol) { return space_of(*use->symbol); }
            if (name->name != "builtin" || !manager_.has_builtin_module()) { return stdx::none; }
            return name_space{.owner = &manager_.builtin_module()};
        }
        if (const auto call{in.ast.get_as_opt<ast::call_expr>(expr)}) {
            return space_called(in, *call);
        }
        const auto dot{in.ast.get_as_opt<ast::dot_expr>(expr)};
        return dot ? space_read(in, *dot) : stdx::none;
    }

    [[nodiscard]] auto space_named(const mod::module_t& in, ast::explicit_type_id type)
        -> stdx::option<name_space> {
        if (in.ast.get_as_opt<ast::identifier_expr>(type)) {
            const auto use{in.index.of(type, in)};
            return use && use->symbol ? space_of(*use->symbol) : stdx::none;
        }
        if (const auto dot{in.ast.get_as_opt<ast::dot_expr>(type)}) { return space_read(in, *dot); }
        if (const auto call{in.ast.get_as_opt<ast::call_expr>(type)}) {
            return space_called(in, *call);
        }
        if (const auto inner{in.ast.get_as_opt<ast::explicit_type_id>(type)}) {
            return space_named(in, *inner);
        }
        const auto expr{in.ast.get_as_opt<ast::explicit_expr_type>(type)};
        return expr ? space_named(in, ast::node_id{expr->expr}) : stdx::none;
    }

    [[nodiscard]] auto space_read(const mod::module_t& in, const ast::dot_expr& dot)
        -> stdx::option<name_space> {
        const auto use{in.index.of(ast::node_id{dot.member}, in)};
        if (use && use->symbol) { return space_of(*use->symbol); }
        const auto named{named_by(in, dot)};
        return named ? space_of(*named) : stdx::none;
    }

    // What a call gives: the type a constructor makes, or a value of the type that is returned
    [[nodiscard]] auto space_called(const mod::module_t& in, const ast::call_expr& call)
        -> stdx::option<name_space> {
        const auto callee{symbol_named(in, call.function)};
        if (!callee) { return stdx::none; }
        const auto& owner{*callee->owner};
        const auto  declared{owner.index.symbols().find(callee->name)};
        const auto  decl{declared && declared->decl
                             ? owner.ast.get_as_opt<ast::decl_stmt>(*declared->decl)
                             : stdx::none};
        const auto  fn{decl && decl->value ? owner.ast.get_as_opt<ast::function_expr>(*decl->value)
                                           : stdx::none};
        if (!fn) { return stdx::none; }
        if (fn->explicit_return_type.get_token_type() == syntax::token_type_t::TYPE_TYPE) {
            return name_space{.owner = &owner, .type = declared};
        }

        // The type may call the function itself, which says nothing of what it gives
        const place at{.owner = &owner, .name = callee->name.get_index()};
        if (!visiting_.insert(at).second) { return stdx::none; }
        const auto space{space_named(owner, fn->explicit_return_type)};
        visiting_.erase(at);
        return space;
    }

    // The declaration `expr` names, through any aliases of it
    [[nodiscard]] auto symbol_named(const mod::module_t& in, ast::node_id expr)
        -> stdx::option<symbol_ref> {
        ankerl::unordered_dense::set<place, place_hash> followed;
        gsl::not_null<const mod::module_t*>             from{&in};
        while (true) {
            stdx::option<symbol_ref> named;
            const auto               dot{from->ast.get_as_opt<ast::dot_expr>(expr)};
            const auto use{from->index.of(dot ? ast::node_id{dot->member} : expr, *from)};
            if (use && use->symbol) {
                named = use->symbol;
            } else if (dot) {
                named = named_by(*from, *dot);
            }
            if (!named || !followed.insert({named->owner, named->name.get_index()}).second) {
                return stdx::none;
            }

            const auto declared{named->owner->index.symbols().find(named->name)};
            const auto decl{declared && declared->decl
                                ? named->owner->ast.get_as_opt<ast::decl_stmt>(*declared->decl)
                                : stdx::none};
            if (!decl || !decl->value || !decl->value->any<ast::identifier_expr, ast::dot_expr>()) {
                return named;
            }
            from = named->owner;
            expr = *decl->value;
        }
    }

    [[nodiscard]] auto space_of(const symbol_ref& named) -> stdx::option<name_space> {
        const auto& owner{*named.owner};
        const auto  declared{owner.index.symbols().find(named.name)};
        if (!declared) { return stdx::none; }
        // A name that leads back to itself stands for nothing
        if (!visiting_.insert({&owner, named.name.get_index()}).second) { return stdx::none; }
        const auto space{declared_space(owner, *declared)};
        visiting_.erase({&owner, named.name.get_index()});
        return space;
    }

    [[nodiscard]] auto declared_space(const mod::module_t& owner, const symbol& declared)
        -> stdx::option<name_space> {
        if (declared.kind == symbol_kind::IMPORT) { return imported(owner, declared.name); }
        if (declared.annotation) { return space_named(owner, *declared.annotation); }
        if (declared.kind == symbol_kind::PARAMETER) { return receiver_space(owner, declared); }

        const auto decl{declared.decl ? owner.ast.get_as_opt<ast::decl_stmt>(*declared.decl)
                                      : stdx::none};
        if (!decl) { return stdx::none; }
        if (decl->explicit_type) { return space_named(owner, *decl->explicit_type); }
        if (!decl->value) { return stdx::none; }
        if (decl->value
                ->any<ast::struct_expr, ast::union_expr, ast::enum_expr, ast::interface_expr>()) {
            return name_space{.owner = &owner, .type = declared};
        }
        return space_named(owner, ast::node_id{*decl->value});
    }

    // The type a method is written in, when `param` has no type because it's the receiver
    [[nodiscard]] static auto receiver_space(const mod::module_t& owner, const symbol& param)
        -> stdx::option<name_space> {
        const auto& symbols{owner.index.symbols()};
        const auto  method{symbols.container(param)};
        const auto  type{method ? symbols.container(*method) : stdx::none};
        return type ? stdx::option<name_space>{name_space{.owner = &owner, .type = type}}
                    : stdx::none;
    }

    [[nodiscard]] auto imported(const mod::module_t& owner, ast::node_id name)
        -> stdx::option<name_space> {
        for (const auto id : owner.ast.nodes_of<ast::import_stmt>()) {
            const auto& import{owner.ast.get_as<ast::import_stmt>(id)};
            const auto  named{import.get_name(owner.ast)};
            if (!named || ast::node_id{named->first}.get_index() != name.get_index()) { continue; }
            const auto target{manager_.find_import(owner, import)};
            return target ? stdx::option<name_space>{name_space{.owner = target.get()}}
                          : stdx::none;
        }
        return stdx::none;
    }

    // The one member of `from` named `name`, none when several have the name
    [[nodiscard]] auto member_of(const name_space& from, std::string_view name) const
        -> stdx::option<symbol_ref> {
        const auto&                 owner{*from.owner};
        const auto&                 symbols{owner.index.symbols()};
        stdx::option<const symbol&> found;
        for (const auto& s : symbols.all()) {
            const auto container{symbols.container(s)};
            const bool held{from.type ? container.raw() == from.type.raw()
                                      : !container && !s.scope};
            if (!held || s.kind == symbol_kind::PARAMETER || s.kind == symbol_kind::BINDING ||
                s.kind == symbol_kind::CAPTURE || s.kind == symbol_kind::LABEL ||
                owner.ast.get_as<ast::identifier_expr>(s.name).name != name) {
                continue;
            }
            if (found) { return stdx::none; }
            found = s;
        }
        if (!found) { return stdx::none; }
        return symbol_ref{.owner = &owner, .name = found->name};
    }

  private:
    mod::module_t&                                   m_;
    const mod::module_manager&                       manager_;
    ankerl::unordered_dense::set<place, place_hash>  visiting_;
    std::vector<std::pair<ast::node_id, symbol_ref>> found_;
};

} // namespace

auto index_unread_names(mod::module_t& m, const mod::module_manager& manager) -> void {
    PROFILE_FUNCTION();
    unread_names{m, manager}.run();
}

} // namespace ghoti::sema
