#include "sema/astgen/astgen.hh"

#include <algorithm>
#include <array>
#include <atomic>
#include <concepts>
#include <fstream>
#include <ios>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <gsl/span>
#include <gsl/util>
#include <stdx/assert.hh>
#include <stdx/fixed/vector.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/kind.hh"
#include "ast/primitive.hh"
#include "ast/statement.hh"
#include "module/error.hh"
#include "module/module.hh"
#include "module/sema/error.hh"
#include "module/sema/index.hh"
#include "module/sema/side_tables.hh"
#include "module/stdlib.hh"
#include "sema/astgen/internal.hh"
#include "sema/fixes.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"
#include "support/path_utils.hh"
#include "support/string_utils.hh"
#include "syntax/keywords.hh"
#include "syntax/token_type.hh"

namespace ghoti::sema::astgen {

namespace {

// Modifiers that only mean something on a module-scope or aggregate member declaration
auto function_local_illegal_modifiers(const ast::decl_stmt& decl) {
    using ast::decl_modifiers;
    static constexpr std::array<std::pair<decl_modifiers, std::string_view>, 5> disallowed{{
        {decl_modifiers::PUBLIC, syntax::keywords::PUBLIC.name},
        {decl_modifiers::EXTERN, syntax::keywords::EXTERN.name},
        {decl_modifiers::EXPORT, syntax::keywords::EXPORT.name},
        {decl_modifiers::THREADLOCAL, syntax::keywords::THREADLOCAL.name},
        {decl_modifiers::WEAK, syntax::keywords::WEAK.name},
    }};

    stdx::fixed::vector<std::string_view, disallowed.size()> found;
    for (const auto& [flag, spelling] : disallowed) {
        if (decl.has_modifier(flag)) { found.emplace_back(spelling); }
    }
    return found;
}

// The first linkage modifier on `decl`, which needs a symbol to attach to
auto linkage_modifier(const ast::decl_stmt& decl) -> stdx::option<std::string_view> {
    using ast::decl_modifiers;
    static constexpr std::array<std::pair<decl_modifiers, std::string_view>, 4> linkage{{
        {decl_modifiers::EXTERN, syntax::keywords::EXTERN.name},
        {decl_modifiers::EXPORT, syntax::keywords::EXPORT.name},
        {decl_modifiers::WEAK, syntax::keywords::WEAK.name},
        {decl_modifiers::THREADLOCAL, syntax::keywords::THREADLOCAL.name},
    }};
    for (const auto& [flag, spelling] : linkage) {
        if (decl.has_modifier(flag)) { return spelling; }
    }
    return stdx::none;
}

// A function literal, or an `extern` function signature
auto declares_function(const ast::decl_stmt& decl) -> bool {
    if (decl.value) { return decl.value->is<ast::function_expr>(); }
    return decl.explicit_type &&
           (decl.explicit_type->get_token_type() == syntax::token_type_t::FUNCTION ||
            decl.explicit_type->get_token_type() == syntax::token_type_t::EXTERN);
}

auto is_aggregate_value(ast::expr_handle value) -> bool {
    return value.any<ast::struct_expr, ast::union_expr, ast::enum_expr, ast::interface_expr>();
}

} // namespace

generator::generator(const mod::module_t& mod, const settings& cx)
    : mod_{mod}, ast_{mod.ast}, cx_{cx}, cfg_{mod, cx.cfg, diags_} {}

auto generator::run() -> lowered {
    PROFILE_FUNCTION();
    collect_mutation_sites();
    push_scope(scope_kind::MODULE);
    cfg_.select_arms_only();
    cfg_.gather_cfg_values(ast_.get_roots());
    cfg_.resolve_all_cfg_values();
    lower_roots();
    pop_scope();
    // A defer copied onto several exits reports its errors once
    diags_.remove_duplicates();
    return {std::move(out_), std::move(diags_), std::move(names_)};
}

auto generator::lower_roots() -> void {
    std::vector<ast::stmt_handle> roots;
    roots.reserve(ast_.get_roots().size());
    for (const auto id : ast_.get_roots()) { roots.emplace_back(id); }

    std::vector<pending_decl> pending;
    declare_module_items(roots, pending);
    for (const auto& item : pending) { lower_pending(item); }
}

auto generator::declare_module_items(const std::vector<ast::stmt_handle>& items,
                                     std::vector<pending_decl>&           pending) -> void {
    for (const auto item : spliced(items)) { declare_module_item(item, pending); }
}

auto generator::add_root_decl(decl d, ast::node_id node, std::vector<pending_decl>& pending)
    -> decl_id {
    const auto index{out_.add_decl(d)};
    out_.root_namespace_mut().decls.emplace_back(index);
    pending.emplace_back<pending_decl>({index, node});
    return index;
}

auto generator::declare_module_item(ast::stmt_handle item, std::vector<pending_decl>& pending)
    -> void {
    const ast::node_id id{item};
    switch (id.get_kind()) {
    case ast::node_kind::DECL_STATEMENT: {
        const auto& decl{ast_.get_as<ast::decl_stmt>(id)};
        check_decl_modifiers(id, decl, false);
        const auto index{add_value_decl(decl, id, stdx::none)};
        out_.root_namespace_mut().decls.emplace_back(index);
        pending.emplace_back<pending_decl>({index, id});
        declare_derives(id, decl, index, pending);
        declare_member(name_of(decl.name),
                       location_of(decl.name),
                       {
                           .kind         = binding_kind::DECL,
                           .decl         = index,
                           .mutable_decl = decl.has_modifier(ast::decl_modifiers::MUT),
                       });
        break;
    }
    case ast::node_kind::IMPORT_STATEMENT: {
        const auto& import{ast_.get_as<ast::import_stmt>(id)};
        const auto  index{add_import_decl(id, import, stdx::none)};
        out_.root_namespace_mut().decls.emplace_back(index);
        if (const auto named{import.get_binding(ast_)}) {
            note_declared(ast::node_id{named->first});
            declare_member(named->second,
                           import_location(id, import),
                           {.kind = binding_kind::DECL, .decl = index});
        }
        break;
    }
    case ast::node_kind::TEST_STATEMENT: {
        if (!cx_.cfg.testing) { break; }
        DISCARD(add_root_decl({.kind = decl_kind::TEST, .node = id}, id, pending));
        break;
    }
    case ast::node_kind::IMPL_STATEMENT:
        DISCARD(add_root_decl({.kind = decl_kind::IMPL, .node = id}, id, pending));
        break;
    case ast::node_kind::BLOCK_STATEMENT:
        if (!ast_.get_as<ast::block_stmt>(id).is_comptime) {
            report(location_of(id),
                   sema::error::ILLEGAL_TOP_LEVEL_STATEMENT,
                   "Cannot have block at the top level");
            break;
        }
        DISCARD(add_root_decl({.kind = decl_kind::COMPTIME, .node = id}, id, pending));
        break;
    case ast::node_kind::EXPRESSION_STATEMENT:
    case ast::node_kind::DISCARD_STATEMENT:
        if (check_top_level_statement(id)) {
            DISCARD(add_root_decl({.kind = decl_kind::COMPTIME, .node = id}, id, pending));
        }
        break;
    case ast::node_kind::DEFER_STATEMENT:
        report(location_of(id),
               sema::error::ILLEGAL_TOP_LEVEL_STATEMENT,
               "Cannot have defer outside of a function's scope");
        break;
    case ast::node_kind::ERRDEFER_STATEMENT:
        report(location_of(id),
               sema::error::ILLEGAL_TOP_LEVEL_STATEMENT,
               "Cannot have errdefer outside of a function's scope");
        break;
    case ast::node_kind::RETURN_STATEMENT:
        report(location_of(id),
               sema::error::ILLEGAL_CONTROL_FLOW,
               "Cannot return outside of a function");
        break;
    case ast::node_kind::BREAK_STATEMENT:
        report(
            location_of(id), sema::error::ILLEGAL_CONTROL_FLOW, "Cannot break outside of a loop");
        break;
    case ast::node_kind::CONTINUE_STATEMENT:
        report(location_of(id),
               sema::error::ILLEGAL_CONTROL_FLOW,
               "Cannot continue outside of a loop");
        break;
    case ast::node_kind::YIELD_STATEMENT:
        report(location_of(id),
               sema::error::ILLEGAL_CONTROL_FLOW,
               "Cannot yield outside of a `gen fn`");
        break;
    default: UNREACHABLE("a `@cfg` statement is spliced before its items are declared");
    }
}

auto generator::lower_pending(const pending_decl& item) -> void {
    const auto kind{out_.decl_at(item.decl).kind};
    switch (kind) {
    case decl_kind::VALUE:
        lower_decl_bodies(item.decl, ast_.get_as<ast::decl_stmt>(item.node));
        break;
    case decl_kind::TEST: lower_test(item.decl, ast_.get_as<ast::test_stmt>(item.node)); break;
    case decl_kind::IMPL:
        if (item.derives) {
            lower_derived_impl(item.decl, item.node, *item.derives, *item.derived_type);
        } else {
            lower_impl(item.decl, ast_.get_as<ast::impl_stmt>(item.node));
        }
        break;
    case decl_kind::COMPTIME: {
        functions_.emplace_back();
        std::vector<inst_id> instructions;
        {
            const body_guard guard{*this, instructions};
            if (const auto block{ast_.get_as_opt<ast::block_stmt>(item.node)}) {
                auto body{scoped_block(ast::block_handle{item.node})};
                yields(
                    add_pl(tag::block_comptime, writer().str_field({}).body_field(body), item.node),
                    item.node);
            } else {
                DISCARD(stmt(ast::stmt_handle{item.node}));
                yields(to_ref(well_known::void_value), item.node);
            }
        }
        functions_.pop_back();
        out_.decl_at_mut(item.decl).value_body = out_.add_body(instructions);
        break;
    }
    case decl_kind::IMPORT: break;
    }
}

auto generator::pins_struct(const ast::decl_stmt& decl) -> bool {
    const auto pinned{decl.attributes ? decl.attributes->find(ast::attribute_kind::PINNED)
                                      : stdx::none};
    if (!pinned) { return false; }
    if (decl.value && decl.value->is<ast::struct_expr>() &&
        !ast_.get_as<ast::struct_expr>(*decl.value).is_tuple()) {
        return true;
    }
    report(location_of(pinned->name),
           sema::error::ILLEGAL_ATTRIBUTE,
           "Attribute 'pinned' applies to a struct declaration, whose values then stay in place");
    return false;
}

auto generator::keeps_declared_layout(const ast::decl_stmt& decl) -> bool {
    const auto layout{decl.attributes ? decl.attributes->find(ast::attribute_kind::LAYOUT)
                                      : stdx::none};
    if (!layout) { return false; }
    if (!decl.value || !decl.value->is<ast::struct_expr>() ||
        ast_.get_as<ast::struct_expr>(*decl.value).is_tuple()) {
        report(location_of(layout->name),
               sema::error::ILLEGAL_ATTRIBUTE,
               "Attribute 'layout' applies to a struct declaration");
        return false;
    }
    // Analysis checks the argument names a layout this attribute can ask for
    if (layout->args.empty()) { return false; }
    const auto arg{layout->args.front()};
    return arg.is<ast::implicit_access_expr>() &&
           name_of(ast_.get_as<ast::implicit_access_expr>(arg).member) == "declared";
}

auto generator::marks_of(const ast::decl_stmt& decl) -> ownership_marks {
    using ast::attribute_kind;
    ownership_marks marks;
    if (!decl.attributes) { return marks; }
    const bool is_tuple{decl.value && decl.value->is<ast::struct_expr>() &&
                        ast_.get_as<ast::struct_expr>(*decl.value).is_tuple()};
    const bool applies{
        decl.value && !is_tuple &&
        decl.value->any<ast::struct_expr, ast::union_expr, ast::enum_expr, ast::function_expr>()};
    if (const auto marked{decl.attributes->find(attribute_kind::ALLOCATOR)}) {
        marks.allocator = decl.value && decl.value->is<ast::struct_expr>() && !is_tuple;
        if (!marks.allocator) {
            report(location_of(marked->name),
                   sema::error::ILLEGAL_ATTRIBUTE,
                   "Attribute 'allocator' applies to a struct declaration");
        }
    }
    for (const auto kind : {attribute_kind::MOVE_ONLY, attribute_kind::MUST_RELEASE}) {
        const auto marked{decl.attributes->find(kind)};
        if (!marked) { continue; }
        if (!applies) {
            report(location_of(marked->name),
                   sema::error::ILLEGAL_ATTRIBUTE,
                   "Attribute '{}' applies to a struct, union or enum declaration, or to a "
                   "function that returns one",
                   ast::attribute_spec_of(kind).name);
            continue;
        }
        if (!marks.at) { marks.at.emplace(location_of(marked->name)); }
        if (kind == attribute_kind::MOVE_ONLY) {
            marks.move_only = true;
        } else if (marked->args.empty()) {
            marks.must_release = true;
        } else {
            marks.released_when.emplace(marked->args.front());
        }
    }
    return marks;
}

auto generator::check_releases(const stdx::option<ast::attribute_list>& on,
                               stdx::option<ast::type_modifier>         given,
                               bool                                     is_param,
                               bool                                     is_slice) -> void {
    if (!on) { return; }
    // A parameter's is checked with its type
    if (const auto marked{on->find(ast::attribute_kind::RELEASES)}; marked && !is_param) {
        check_on_success(*marked, false);
    }
    if (given && given->is_mutable_ref()) { return; }
    for (const auto kind : {ast::attribute_kind::RELEASES, ast::attribute_kind::INVALIDATES}) {
        const auto marked{on->find(kind)};
        // Any method may change what it borrows, and one that takes `self` may let go of it
        const bool method{!is_param && (kind == ast::attribute_kind::INVALIDATES ||
                                        (given && given->is_value()))};
        if (!marked || is_slice || method) { continue; }
        report(location_of(marked->name),
               sema::error::ILLEGAL_ATTRIBUTE,
               "Attribute '{}' goes on a method, or on a parameter that is a `&mut` or a slice, "
               "whose argument stays the caller's",
               ast::attribute_spec_of(kind).name);
    }
}

auto generator::ending_flags(const stdx::option<ast::attribute_list>& on) -> u32 {
    if (!on) { return 0; }
    if (on->find(ast::attribute_kind::INVALIDATES)) {
        return flags::PARAM_INVALIDATES | flags::PARAM_ENDS_CONTENTS;
    }
    const auto releases{on->find(ast::attribute_kind::RELEASES)};
    if (!releases) { return 0U; }
    return flags::PARAM_ENDS_CONTENTS | (releases->args.empty() ? 0U : flags::PARAM_ON_SUCCESS);
}

auto generator::check_on_success(const ast::attribute& marked, bool may_be_slice) -> void {
    if (marked.args.empty()) { return; }
    const auto arg{marked.args.front()};
    const bool known{arg.is<ast::implicit_access_expr>() &&
                     name_of(ast_.get_as<ast::implicit_access_expr>(arg).member) == "on_success"};
    if (known && may_be_slice) { return; }
    report(location_of(known ? ast::node_id{marked.name} : ast::node_id{arg}),
           sema::error::ILLEGAL_ATTRIBUTE,
           "{}",
           known ? "`@[releases(.on_success)]` goes on a parameter that is a slice, whose memory "
                   "the caller keeps where the call fails"
                 : "Attribute 'releases' takes nothing, or `.on_success` where a call that fails "
                   "leaves the memory with its caller");
}

auto generator::release_condition(const ownership_marks& marks) -> std::vector<inst_id> {
    return marks.released_when ? value_body(*marks.released_when) : std::vector<inst_id>{};
}

auto generator::lower_decl_bodies(decl_id id, const ast::decl_stmt& decl) -> void {
    functions_.emplace_back();
    decl_path_.emplace_back(name_of(decl.name));
    const auto pop_path{gsl::finally([this] { decl_path_.pop_back(); })};
    const bool outer_deprecated{
        std::exchange(deprecated_scope_, out_.decl_at(id).has(decl_flags::QUIET_DEPRECATION))};
    const auto outer_synthesized{std::exchange(
        synthesized_at_, synthesized_location(decl).or_else([&] { return synthesized_at_; }))};
    const auto pop_state{gsl::finally([this, outer_deprecated, outer_synthesized] {
        functions_.pop_back();
        deprecated_scope_ = outer_deprecated;
        synthesized_at_   = outer_synthesized;
    })};
    const bool initializes_fn{decl.value && decl.value->is<ast::function_expr>()};

    std::vector<inst_id> type_instructions;
    if (decl.explicit_type) { type_instructions = type_body(*decl.explicit_type); }

    std::vector<inst_id> attr_instructions;
    lower_attributes(decl.attributes,
                     initializes_fn ? stdx::option<bool>{false} : stdx::none,
                     attr_instructions,
                     true);

    std::vector<inst_id> value_instructions;
    if (decl.value) {
        const body_guard guard{*this, value_instructions};
        const auto       value{*decl.value};
        ref              result{};
        if (initializes_fn) {
            pending_fn_marks_ = marks_of(decl);
            const auto& fn{ast_.get_as<ast::function_expr>(value)};
            // A module-level declaration's derives are impls of the module's own
            result = out_.decl_at(id).owner ? lower_deriving_function(value, fn, decl)
                                            : lower_function(value, fn, decl);
        } else {
            if (is_aggregate_value(value)) { pending_type_name_ = name_of(decl.name); }
            pending_pinned_   = pins_struct(decl);
            pending_marks_    = marks_of(decl);
            pending_declared_ = keeps_declared_layout(decl);
            if (out_.decl_at(id).owner) { pending_derives_ = nested_derives(decl); }
            result = expr(value);
            pending_derives_.clear();
            pending_type_name_ = {};
            pending_pinned_    = false;
            pending_marks_     = {};
            pending_declared_  = false;
        }
        yields(result, value);
    }

    auto& d{out_.decl_at_mut(id)};
    d.type_body  = out_.add_body(type_instructions);
    d.attrs_body = out_.add_body(attr_instructions);
    d.value_body = out_.add_body(value_instructions);
}

auto generator::decl_flags_of(const ast::decl_stmt& decl) -> decl_flags {
    using ast::decl_modifiers;
    decl_flags flags{decl_flags::NONE};
    const auto set{[&](decl_modifiers modifier, decl_flags flag) {
        if (decl.has_modifier(modifier)) { flags |= flag; }
    }};
    flags |= access_flag(decl.access());
    set(decl_modifiers::EXTERN, decl_flags::EXTERN);
    set(decl_modifiers::EXPORT, decl_flags::EXPORT);
    set(decl_modifiers::THREADLOCAL, decl_flags::THREADLOCAL);
    set(decl_modifiers::WEAK, decl_flags::WEAK);
    set(decl_modifiers::LET, decl_flags::LET);
    set(decl_modifiers::MUT, decl_flags::MUT);
    set(decl_modifiers::COMPTIME, decl_flags::COMPTIME);
    if (decl.has_modifier(decl_modifiers::COMPTIME) && !decl.has_modifier(decl_modifiers::MUT)) {
        flags |= decl_flags::CONSTANT;
    }
    if (decl.is_synthesized) { flags |= decl_flags::SYNTHESIZED; }
    return flags;
}

auto generator::check_access(ast::access_level level, ast::node_id at) -> void {
    if (level != ast::access_level::MODULE || cx_.modules.module_folder(mod_.path)) { return; }
    report(location_of(at),
           sema::error::NO_ENCLOSING_MODULE,
           "`pub(mod)` reaches the folder of the nearest '{0}', and no folder this file is in has "
           "one; add a '{0}', or write `pub(package)`",
           path_utils::DIRECTORY_MODULE);
}

auto generator::add_value_decl(const ast::decl_stmt& decl,
                               ast::node_id          node,
                               stdx::option<inst_id> owner) -> decl_id {
    decl_info d{
        .kind  = decl_kind::VALUE,
        .name  = out_.intern(name_of(decl.name)),
        .node  = node,
        .flags = decl_flags_of(decl),
        .owner = owner,
    };
    if (deprecated_scope_ ||
        (decl.attributes && decl.attributes->find(ast::attribute_kind::DEPRECATED))) {
        d.flags |= decl_flags::QUIET_DEPRECATION;
    }
    if (!synthesized_location(decl)) { note_declared(decl.name); }
    if (!decl.is_synthesized) { check_access(decl.access(), ast::node_id{decl.name}); }
    if (decl.extern_target) {
        d.extern_target = out_.intern(ast_.get_as<ast::string_expr>(*decl.extern_target).value);
    }
    if (decl.link_name) {
        d.link_name = out_.intern(ast_.get_as<ast::string_expr>(*decl.link_name).value);
    }
    return out_.add_decl(d);
}

auto generator::add_import_decl(ast::node_id            node,
                                const ast::import_stmt& import,
                                stdx::option<inst_id>   owner) -> decl_id {
    check_access(ast::import_stmt::access(node), node);
    const auto      named{import.get_binding(ast_)};
    const decl_info d{
        .kind   = decl_kind::IMPORT,
        .name   = out_.intern(named ? named->second : std::string_view{}),
        .node   = node,
        .flags  = access_flag(ast::import_stmt::access(node)),
        .import = add_import(node, import),
        .owner  = owner,
    };
    return out_.add_decl(d);
}

auto generator::add_import(ast::node_id node, const ast::import_stmt& import) -> import_id {
    import_info info{.node = node};
    const auto  payload{import.payload};
    if (const auto path{ast_.get_as_opt<ast::string_expr>(payload)}) {
        info.spec = std::string{path->value};
    } else {
        info.spec       = std::string{ast_.get_as<ast::identifier_expr>(payload).name};
        info.is_library = true;
    }
    const auto loaded{cx_.modules.try_get_import(ast_, import, mod_.parent_path)};
    if (loaded) {
        info.path.emplace((*loaded)->path);
    } else {
        const bool unread{loaded.error().get_error() == mod::error::C_HEADER_UNAVAILABLE};
        diags_.emplace_back(loaded.error().get_message(),
                            unread ? sema::error::C_HEADER_IMPORT_UNAVAILABLE
                                   : sema::error::MODULE_LOAD_ERROR,
                            location_of(payload));
    }
    return out_.add_import(std::move(info));
}

auto generator::test_name(const ast::test_stmt& test) -> stdx::option<std::string> {
    auto description{test.description.transform(
        [&](ast::string_handle d) { return std::string{ast_.get_as<ast::string_expr>(d).value}; })};
    if (!test.subject && decl_path_.empty()) { return description; }

    // Qualified as written, its names outermost first
    std::vector<std::string_view> path;
    if (test.subject) {
        ast::expr_handle at{*test.subject};
        while (const auto dot{ast_.get_as_opt<ast::dot_expr>(ast::node_id{at})}) {
            path.emplace_back(name_of(dot->member));
            at = dot->object;
        }
        path.emplace_back(ast_.get_as<ast::identifier_expr>(ast::node_id{at}).name);
        std::ranges::reverse(path);
    }

    // A subject reached through an import is already qualified by it
    const auto               found{path.empty() ? lookup_result{} : lookup(path.front())};
    const auto               hit{found.as_opt<lookup_hit>()};
    const bool               imported{hit && hit->found.decl &&
                                      out_.decl_at(*hit->found.decl).kind == decl_kind::IMPORT};
    std::vector<std::string> parts;
    if (!imported) {
        parts.emplace_back(path_utils::module_name(mod_.path));
        for (const auto name : decl_path_) { parts.emplace_back(name); }
    }
    for (const auto name : path) { parts.emplace_back(name); }

    auto qualified{fmt::format("{}", fmt::join(parts, "."))};
    if (description) { qualified = fmt::format("{}: {}", qualified, *description); }
    return qualified;
}

auto generator::lower_test(decl_id id, const ast::test_stmt& test) -> void {
    // Two tests may not report the same name
    if (auto name{test_name(test)}) {
        const ast::node_id node{*out_.decl_at(id).node};
        out_.decl_at_mut(id).name = out_.intern(*name);
        const auto at{test.description ? location_of(*test.description) : location_of(node)};
        const auto [seen, fresh]{test_names_.try_emplace(std::move(*name), location_of(node))};
        if (!fresh) {
            report_redeclared(at,
                              sema::error::DUPLICATE_TEST_NAME,
                              fmt::format("Duplicate test block named '{}'", seen->first),
                              "test",
                              seen->second);
        }
    }

    functions_.emplace_back<function_state>({.allows_defer = true, .testing = true});
    const auto           pop_state{gsl::finally([this] { functions_.pop_back(); })};
    std::vector<inst_id> instructions;
    {
        const body_guard guard{*this, instructions};
        // The subject is only named, so it lowers as `@TypeOf`'s operand does
        if (test.subject) {
            std::vector<inst_id> operand;
            {
                const body_guard subject_guard{*this, operand};
                yields(expr(*test.subject), *test.subject);
            }
            DISCARD(
                add_pl(tag::type_of, writer().count(1).body_field(operand), source{*test.subject}));
        }
        auto body{scoped_block(test.block, scope_kind::TEST)};
        yields(add_pl(tag::block, writer().str_field({}).body_field(body), test.block), test.block);
    }
    out_.decl_at_mut(id).value_body = out_.add_body(instructions);
}

namespace {

// A function of `comptime` parameters returning `type`
[[nodiscard]] auto type_constructor(const ast::AST& ast, const ast::decl_stmt& decl)
    -> stdx::option<const ast::function_expr&> {
    if (!decl.value) { return stdx::none; }
    const auto fn{ast.get_as_opt<ast::function_expr>(*decl.value)};
    if (!fn || !fn->body || fn->self ||
        fn->explicit_return_type.get_token_type() != syntax::token_type_t::TYPE_TYPE) {
        return stdx::none;
    }
    const bool all_comptime{std::ranges::all_of(
        fn->parameters, [](const auto& param) { return param.is_comptime_written; })};
    return all_comptime ? stdx::option<const ast::function_expr&>{*fn} : stdx::none;
}

} // namespace

auto generator::derives_apply(const ast::decl_stmt& decl) -> bool {
    const auto derive{decl.attributes ? decl.attributes->find(ast::attribute_kind::DERIVE)
                                      : stdx::none};
    if (!derive) { return false; }

    // A struct, union or enum, or a type constructor whose instances take the impls
    const bool names_type{
        decl.value &&
        ast::node_id{*decl.value}.any<ast::struct_expr, ast::union_expr, ast::enum_expr>()};
    if (names_type || type_constructor(ast_, decl)) { return true; }
    report(location_of(derive->name),
           sema::error::ILLEGAL_ATTRIBUTE,
           "Attribute 'derive' applies to a struct, union or enum declaration, or to a "
           "type constructor: a function of `comptime` parameters returning `type`");
    return false;
}

auto generator::nested_derives(const ast::decl_stmt& decl) -> std::vector<ast::expr_handle> {
    std::vector<ast::expr_handle> interfaces;
    if (!derives_apply(decl)) { return interfaces; }
    if (const auto tuple{ast_.get_as_opt<ast::struct_expr>(*decl.value)};
        tuple && tuple->is_tuple()) {
        report(location_of(decl.attributes->find(ast::attribute_kind::DERIVE)->name),
               sema::error::ILLEGAL_ATTRIBUTE,
               "A tuple's type is shared by every tuple of its elements, so it derives nothing of "
               "its own; declare a struct with named fields");
        return interfaces;
    }
    for (const auto& item : decl.attributes->items) {
        if (item.kind != ast::attribute_kind::DERIVE) { continue; }
        interfaces.insert(interfaces.end(), item.args.begin(), item.args.end());
    }
    return interfaces;
}

auto generator::lower_deriving_function(ast::expr_handle          value,
                                        const ast::function_expr& fn,
                                        const ast::decl_stmt&     decl) -> ref {
    pending_fn_derives_ = nested_derives(decl);
    const bool derives{!pending_fn_derives_.empty()};
    const bool outer{std::exchange(derives_returned_, false)};
    const auto lowered{lower_function(value, fn, decl)};
    if (!std::exchange(derives_returned_, outer) && derives) {
        report(location_of(decl.attributes->find(ast::attribute_kind::DERIVE)->name),
               sema::error::ILLEGAL_ATTRIBUTE,
               "Attribute 'derive' on a nested type constructor applies to the struct, union or "
               "enum written in its `return`; derive on the declaration of the type it returns");
    }
    return lowered;
}

auto generator::lower_aggregate_derives(gsl::span<const ast::expr_handle> derives)
    -> std::vector<std::vector<inst_id>> {
    std::vector<std::vector<inst_id>> impls;
    impls.reserve(derives.size());
    functions_.emplace_back();
    const auto pop_state{gsl::finally([this] { functions_.pop_back(); })};
    for (const auto iface : derives) {
        const body_guard guard{*this, impls.emplace_back()};
        const auto       inst{reserve(iface)};

        std::vector<inst_id> interface;
        {
            const body_guard iface_guard{*this, interface};
            yields(expr(iface), iface);
        }

        // Its target is the aggregate that carries it
        auto record{writer()};
        record.body_field({}).body_field(interface).body_field({}).count(0);
        write_where(record, {});
        record.u32_field(flags::IMPL_DERIVED);
        fill_pl(inst, tag::impl_decl, record);
        yields(inst_ref(inst), iface);
    }
    return impls;
}

auto generator::write_derives(record_writer&                           record,
                              const std::vector<std::vector<inst_id>>& derives) -> void {
    record.count(derives.size());
    for (const auto& derive : derives) { record.body_field(derive); }
}

auto generator::declare_derives(ast::node_id               id,
                                const ast::decl_stmt&      decl,
                                decl_id                    declared,
                                std::vector<pending_decl>& pending) -> void {
    if (!derives_apply(decl)) { return; }
    for (const auto& item : decl.attributes->items) {
        if (item.kind != ast::attribute_kind::DERIVE) { continue; }
        for (const auto arg : item.args) {
            const auto index{out_.add_decl({.kind = decl_kind::IMPL, .node = id})};
            out_.root_namespace_mut().decls.emplace_back(index);
            pending.emplace_back<pending_decl>(
                {.decl = index, .node = id, .derives = arg, .derived_type = declared});
        }
    }
}

auto generator::lower_derived_impl(decl_id          id,
                                   ast::node_id     decl_node,
                                   ast::expr_handle iface,
                                   decl_id          type_decl) -> void {
    functions_.emplace_back();
    const auto  pop_state{gsl::finally([this] { functions_.pop_back(); })};
    const auto& decl{ast_.get_as<ast::decl_stmt>(decl_node)};
    const auto  ctor{type_constructor(ast_, decl)};

    std::vector<inst_id> instructions;
    const body_guard     guard{*this, instructions};
    const auto           inst{reserve(iface)};
    {
        const scope_guard scoped{*this, scope_kind::NAMESPACE};
        scoped.get().is_aggregate = true;
        scoped.get().is_boundary  = true;
        scoped.get().is_impl      = true;

        // A constructor's parameters are the impl's, which its instances bind
        std::vector<inst_id> params;
        std::vector<ref>     args;
        {
            const body_guard params_guard{*this, params};
            if (ctor) {
                for (const auto& param : ctor->parameters) {
                    args.emplace_back(lower_param(param, 0));
                }
            }
        }

        std::vector<inst_id> interface;
        {
            const body_guard iface_guard{*this, interface};
            yields(expr(iface), iface);
        }

        std::vector<inst_id> target;
        {
            const body_guard target_guard{*this, target};
            const auto       named{
                add_un(tag::decl_val, stdx::none, std::to_underlying(type_decl), decl.name)};
            const auto made{ctor ? add_pl(tag::call,
                                          writer()
                                              .ref_field(named)
                                              .ref_field(stdx::none)
                                              .refs_field(args)
                                              .words_field({}),
                                          decl.name)
                                 : named};
            yields(made, decl.name);
        }

        auto record{writer()};
        record.body_field(params).body_field(interface).body_field(target).count(0);
        write_where(record, {});
        record.u32_field(flags::IMPL_DERIVED);
        fill_pl(inst, tag::impl_decl, record);
    }
    yields(inst_ref(inst), iface);
    out_.decl_at_mut(id).value_body = out_.add_body(instructions);
}

auto generator::lower_impl(decl_id id, const ast::impl_stmt& impl) -> void {
    functions_.emplace_back();
    const auto pop_state{gsl::finally([this] { functions_.pop_back(); })};
    const auto node{*out_.decl_at(id).node};

    std::vector<inst_id> instructions;
    const body_guard     guard{*this, instructions};
    const auto           inst{reserve(node)};
    {
        const scope_guard scoped{*this, scope_kind::NAMESPACE};
        scoped.get().is_aggregate = true;
        scoped.get().is_boundary  = true;
        scoped.get().is_impl      = true;

        const auto regions{declare_regions(impl.region_params)};
        if (regions.scope) { out_.set_declared_regions(inst, *regions.scope); }
        std::vector<inst_id> params;
        {
            const body_guard params_guard{*this, params};
            for (const auto& param : impl.impl_params) { lower_param(param, 0); }
        }
        std::vector<inst_id> iface;
        if (impl.interface_type) { iface = type_body(*impl.interface_type); }
        const auto target{type_body(impl.target_type)};
        const auto where{where_bodies(impl.where_clause)};
        out_.set_region_requirements(
            inst, lower_region_bounds(impl.where_clause, impl.region_params, false));

        // A name the impl doesn't declare may be its target's member or its interface's item
        ++impl_depth_;
        const auto leave{gsl::finally([&] { --impl_depth_; })};
        const auto decls{
            namespace_members(inst, spliced_group(impl.members, impl.member_cfg_groups))};

        auto record{writer()};
        record.body_field(params).body_field(iface).body_field(target).count(decls.size());
        for (const auto d : decls) { record.decl_field(d); }
        report_unused_regions(regions.scope);
        write_where(record, where);
        record.u32_field(impl.negative ? flags::IMPL_NEGATIVE : 0U);
        fill_pl(inst, tag::impl_decl, record);
    }
    yields(inst_ref(inst), node);
    out_.decl_at_mut(id).value_body = out_.add_body(instructions);
}

auto generator::check_top_level_statement(ast::node_id id) -> bool {
    const auto expr_stmt{ast_.get_as_opt<ast::expr_stmt>(id)};
    if (!expr_stmt) { return true; }
    using ast::node_kind;
    const auto report_control_flow{[&] {
        report(location_of(id),
               sema::error::ILLEGAL_TOP_LEVEL_STATEMENT,
               "Control-flow constructs are not allowed as statements at the top level; "
               "use `@cfg` for conditional declarations, or bind the value with `const x = ...`");
        return false;
    }};
    switch (expr_stmt->expression->get_kind()) {
    case node_kind::IF_EXPRESSION:
    case node_kind::MATCH_EXPRESSION:
    case node_kind::WHILE_LOOP_EXPRESSION:
    case node_kind::DO_WHILE_LOOP_EXPRESSION:
    case node_kind::FOR_LOOP_EXPRESSION:
    case node_kind::INFINITE_LOOP_EXPRESSION: return report_control_flow();
    case node_kind::LABEL_EXPRESSION:
        if (!ast_.get_as<ast::label_expr>(expr_stmt->expression).is_comptime(ast_)) {
            return report_control_flow();
        }
        return true;
    default: return true;
    }
}

auto generator::check_decl_modifiers(ast::node_id          id,
                                     const ast::decl_stmt& decl,
                                     bool                  function_local) -> void {
    if (function_local) {
        if (const auto illegal{function_local_illegal_modifiers(decl)}; !illegal.empty()) {
            report(location_of(id),
                   sema::error::ILLEGAL_LOCAL_DECL_MODIFIER,
                   "Modifier{} '{}' cannot be used on a declaration local to a function",
                   string_utils::plural_suffix(illegal.size()),
                   fmt::join(illegal, "', '"));
        }
    }

    // Linkage attaches to a function itself, which `const` binds; data needs `let`'s storage
    if (const auto linkage{linkage_modifier(decl)}) {
        const bool is_fn{declares_function(decl)};
        const bool is_comptime{decl.has_modifier(ast::decl_modifiers::COMPTIME)};
        if (is_fn && (!is_comptime || decl.has_modifier(ast::decl_modifiers::MUT))) {
            report(location_of(id),
                   sema::error::ILLEGAL_BINDING_KIND,
                   "A '{}' function is declared with 'const'",
                   *linkage);
        } else if (!is_fn && is_comptime) {
            report(location_of(id),
                   sema::error::ILLEGAL_BINDING_KIND,
                   "'{}' needs storage, which a compile-time declaration lacks; use 'let' or "
                   "'let mut'",
                   *linkage);
        } else if (is_fn && *linkage == syntax::keywords::THREADLOCAL.name) {
            report(location_of(id),
                   sema::error::ILLEGAL_BINDING_KIND,
                   "A function cannot be 'threadlocal'");
        }
    }

    if (!decl.value) { return; }
    const auto value{*decl.value};
    if (is_aggregate_value(value)) {
        if (!decl.has_modifier(ast::decl_modifiers::COMPTIME) ||
            decl.has_modifier(ast::decl_modifiers::MUT)) {
            report(location_of(id),
                   sema::error::ILLEGAL_NON_CONST_STATEMENT,
                   "All {}s must be declared with 'const'",
                   value->display_name());
        }
    } else if (value.is<ast::function_expr>() && decl.has_modifier(ast::decl_modifiers::MUT)) {
        report(location_of(id),
               sema::error::ILLEGAL_NON_CONST_STATEMENT,
               "A function declaration is either 'const' or 'let'");
    }
}

auto generator::selected_items(ast::node_id id, const ast::cfg_stmt& cfg)
    -> const std::vector<ast::stmt_handle>& {
    static const std::vector<ast::stmt_handle> NONE;
    auto [it, inserted]{cfg_arms_.try_emplace(id.get_index())};
    if (inserted) {
        if (const auto arm{cfg_.select_arm_of(cfg.arms)}) {
            it->second.emplace(static_cast<usize>(arm.get() - cfg.arms.data()));
            cfg_.fire_eager_compile_errors(arm->items);
        }
    }
    if (!it->second) { return NONE; }
    return cfg.arms[*it->second].items;
}

auto generator::configured_in(ast::node_id id) -> bool {
    const auto& attributes{ast::gating_attributes(ast_, id)};
    const bool  test_only{ast::is_test_only(ast_, id)};
    const auto  predicate{ast::attribute_arg(attributes, ast::attribute_kind::CFG)};
    if (!test_only && !predicate) { return true; }
    auto [it, inserted]{cfg_decls_.try_emplace(id.get_index(), false)};
    if (!inserted) { return it->second; }

    if (predicate) { check_testing_predicate(*attributes, *predicate, test_only); }
    // A `@[testing]` item is left out of every other build without reading its predicate
    if (test_only && !cx_.cfg.testing) {
        note_test_only(id);
        return false;
    }
    // A predicate that can't be read is reported, and its declaration left out
    it->second = !predicate || cfg_.eval_predicate(*predicate).value_or(false);
    return it->second;
}

auto generator::check_testing_predicate(const ast::attribute_list& attributes,
                                        ast::expr_handle           predicate,
                                        bool                       test_only) -> void {
    // `testing` or `!testing`, alone, since anything more is a real condition
    const auto         names_testing{[&](ast::node_id at) {
        const auto ident{ast_.get_as_opt<ast::identifier_expr>(at)};
        return ident && ident->name == "testing";
    }};
    const ast::node_id written{predicate};
    const bool         is_testing{names_testing(written)};
    const auto         unary{ast_.get_as_opt<ast::unary_expr>(written)};
    const bool is_not_testing{unary && written.get_token_type() == syntax::token_type_t::BANG &&
                              names_testing(unary->rhs)};
    if (!is_testing && !is_not_testing) { return; }

    const auto& item{*attributes.find(ast::attribute_kind::CFG)};
    const auto  at{location_of(item.name)};
    if (is_not_testing && test_only) {
        report(at,
               sema::error::ILLEGAL_ATTRIBUTE,
               "Attribute 'testing' keeps this only in test builds and 'cfg(!testing)' only in "
               "the others, so no build would compile it");
        return;
    }
    if (!is_testing) { return; }

    // `cfg(testing)` is the spelling the fix removes or replaces, when that's how it's written
    constexpr std::string_view WRITTEN{"cfg(testing)"};
    const source_span          span{at, {at.line, at.column + WRITTEN.size()}};
    const bool                 canonical{mod_.source_between(span.start, span.end) == WRITTEN};
    if (test_only) {
        sema::diagnostic d{"Attribute 'testing' already keeps this only in test builds, so "
                           "'cfg(testing)' says it again; drop it",
                           sema::error::ILLEGAL_ATTRIBUTE,
                           at};
        // Its `, ` separator goes with it, on whichever side the list writes one
        const source_location after{span.end.line, span.end.column + 2};
        const source_location before{at.line, at.column >= 2 ? at.column - 2 : 0};
        const auto            removed{!canonical ? stdx::option<source_span>{}
                                      : mod_.source_between(span.end, after) == ", "
                                          ? stdx::option<source_span>{source_span{at, after}}
                                      : at.column >= 2 && mod_.source_between(before, at) == ", "
                                          ? stdx::option<source_span>{source_span{before, span.end}}
                                          : stdx::none};
        if (removed) {
            d.with_fix("Drop 'cfg(testing)'",
                       {{.span = *removed, .replacement = ""}},
                       fix_applicability::MACHINE);
        }
        diags_.emplace_back(std::move(d));
        return;
    }
    sema::diagnostic d{"What only test builds compile is marked `@[testing]`; write 'testing' "
                       "for 'cfg(testing)'",
                       sema::error::ILLEGAL_ATTRIBUTE,
                       at};
    if (canonical) {
        d.with_fix("Write 'testing'",
                   {{.span = span, .replacement = "testing"}},
                   fix_applicability::MACHINE);
    }
    diags_.emplace_back(std::move(d));
}

auto generator::note_test_only(ast::node_id id) -> void {
    if (const auto decl{ast_.get_as_opt<ast::decl_stmt>(id)}; decl && !decl->destructure) {
        test_only_names_.insert(name_of(decl->name));
    } else if (const auto import{ast_.get_as_opt<ast::import_stmt>(id)}) {
        if (const auto named{import->get_binding(ast_)}) { test_only_names_.insert(named->second); }
    }
}

auto generator::spliced(const std::vector<ast::stmt_handle>& items)
    -> std::vector<ast::stmt_handle> {
    std::vector<ast::stmt_handle> out;
    out.reserve(items.size());
    for (const auto item : items) {
        const ast::node_id id{item};
        if (const auto cfg{ast_.get_as_opt<ast::cfg_stmt>(id)}) {
            for (const auto inner : spliced(selected_items(id, *cfg))) { out.emplace_back(inner); }
            continue;
        }
        if (configured_in(id)) { out.emplace_back(item); }
    }
    return out;
}

template <typename Group, typename Item>
auto generator::spliced_group(const std::vector<Item>&  items,
                              const std::vector<Group>& groups,
                              stdx::option<inst_id>     fields_of) -> std::vector<Item> {
    std::vector<Item>              out{items};
    std::vector<stdx::option<u32>> arms;
    usize                          offset{0};
    for (const auto& group : groups) {
        const auto arm{cfg_.select_arm_of(group.arms)};
        arms.emplace_back(arm ? stdx::option<u32>{static_cast<u32>(arm.get() - group.arms.data())}
                              : stdx::none);
        if (!arm) { continue; }
        const auto at{static_cast<idiff>(group.position + offset)};
        out.insert(out.begin() + at, arm->items.begin(), arm->items.end());
        offset += arm->items.size();
    }

    if (fields_of && !groups.empty()) { out_.set_field_arms(*fields_of, std::move(arms)); }
    // A member is a declaration, which its own `@[cfg(...)]` can leave out
    if constexpr (std::same_as<Item, ast::member_handle>) {
        std::erase_if(out, [&](const Item& item) { return !configured_in(ast::node_id{item}); });
    }
    return out;
}

template auto generator::spliced_group(const std::vector<ast::struct_expr::field>&,
                                       const std::vector<ast::struct_expr::cfg_group>&,
                                       stdx::option<inst_id>)
    -> std::vector<ast::struct_expr::field>;
template auto generator::spliced_group(const std::vector<ast::union_expr::field>&,
                                       const std::vector<ast::union_expr::cfg_group>&,
                                       stdx::option<inst_id>)
    -> std::vector<ast::union_expr::field>;
template auto generator::spliced_group(const std::vector<ast::enum_expr::enumeration>&,
                                       const std::vector<ast::enum_expr::cfg_group>&,
                                       stdx::option<inst_id>)
    -> std::vector<ast::enum_expr::enumeration>;
template auto generator::spliced_group(const ast::member_list&,
                                       const std::vector<ast::struct_expr::member_cfg_group>&,
                                       stdx::option<inst_id>) -> ast::member_list;

auto generator::lower_attributes(const stdx::option<ast::attribute_list>& attributes,
                                 stdx::option<bool>                       routed,
                                 std::vector<inst_id>&                    into,
                                 bool                                     on_decl) -> void {
    if (!attributes) { return; }
    const body_guard guard{*this, into};
    for (const auto& item : attributes->items) {
        if (routed && ast::routes_to_fn_literal(item.kind) != *routed) { continue; }
        // A derive becomes an impl of the module, or of the nested type that carries it
        if (item.kind == ast::attribute_kind::DERIVE) { continue; }
        // A predicate is no expression to lower, and was read where declarations are gathered
        if (item.kind == ast::attribute_kind::CFG) {
            if (!on_decl) {
                report(location_of(item.name),
                       sema::error::ILLEGAL_ATTRIBUTE,
                       "Attribute 'cfg' keeps or drops a whole declaration, so it goes ahead of "
                       "'const', 'let' or 'pub'; '@cfg(...) {{ ... }}' gates anything else");
            }
            continue;
        }
        std::vector<ref> args;
        args.reserve(item.args.size());
        const auto reads_before{param_reads_};
        // A condition for `@[must_release]` is the marked type's, which lowers it with its fields
        if (item.kind != ast::attribute_kind::MUST_RELEASE) {
            for (const auto arg : item.args) { args.emplace_back(expr(arg)); }
        }
        const u32 bits{param_reads_ != reads_before ? flags::ATTR_READS_PARAMS : 0U};
        DISCARD(
            add_pl(tag::attribute,
                   writer().u32_field(static_cast<u32>(item.kind)).refs_field(args).u32_field(bits),
                   item.name));
    }
}

auto generator::import_location(ast::node_id id, const ast::import_stmt& import) const
    -> source_location {
    if (import.alias) { return location_of(*import.alias); }
    return location_of(id);
}

auto generator::name_of(ast::identifier_handle h) const -> std::string_view {
    return ast_.get_as<ast::identifier_expr>(h).name;
}

auto generator::collect_mutation_sites() -> void {
    const auto root_name{[this](ast::node_id at) -> stdx::option<std::string_view> {
        while (true) {
            if (const auto ident{ast_.get_as_opt<ast::identifier_expr>(at)}) { return ident->name; }
            if (const auto dot{ast_.get_as_opt<ast::dot_expr>(at)}) {
                at = dot->object;
                continue;
            }
            if (const auto index{ast_.get_as_opt<ast::index_expr>(at)}) {
                at = index->array;
                continue;
            }
            return stdx::none;
        }
    }};
    const auto is_mut_token{[](syntax::token_type_t t) {
        using syntax::token_type_t;
        return t == token_type_t::AND_MUT || t == token_type_t::CARET_MUT ||
               t == token_type_t::AND_MUT_POLY || t == token_type_t::CARET_MUT_POLY;
    }};
    for (const auto id : ast_.all_nodes()) {
        // `name.method(...)` may mutate via `&mut self` (Sema-checked); sub-part calls borrow
        if (const auto call{ast_.get_as_opt<ast::call_expr>(id)}) {
            const auto dot{ast_.get_as_opt<ast::dot_expr>(call->function)};
            const auto direct{dot ? ast_.get_as_opt<ast::identifier_expr>(dot->object)
                                  : stdx::none};
            const auto root{dot ? root_name(dot->object) : stdx::none};
            if (root) {
                receiver_sites_.emplace_back(
                    receiver_site{.at     = location_of(id),
                                  .name   = *root,
                                  .method = direct ? name_of(dot->member) : std::string_view{}});
            }
        }

        stdx::option<ast::node_id> written;
        if (const auto assign{ast_.get_as_opt<ast::assignment_expr>(id)}) {
            written.emplace(assign->lhs);
        } else if (const auto ref{ast_.get_as_opt<ast::reference_expr>(id)};
                   ref && is_mut_token(id.get_token_type())) {
            written.emplace(ref->rhs);
        } else if (const auto addr{ast_.get_as_opt<ast::address_of_expr>(id)};
                   addr && is_mut_token(id.get_token_type())) {
            written.emplace(addr->rhs);
        }
        if (!written) { continue; }
        if (const auto name{root_name(*written)}) {
            mutation_sites_.emplace_back(location_of(id), *name);
        }
    }
    for (const auto id : ast_.nodes_of<ast::function_expr>()) {
        for (const auto& entry : ast_.get_as<ast::function_expr>(id).captures) {
            if (entry.how == ast::closure_capture::mode::SHARED_MUT && !entry.init) {
                mutation_sites_.emplace_back(location_of(entry.name), name_of(entry.name));
            }
        }
    }
    std::ranges::sort(mutation_sites_, {}, &std::pair<source_location, std::string_view>::first);
    std::ranges::sort(receiver_sites_, {}, &receiver_site::at);
}

auto generator::receivers_within(ast::node_id fn) const
    -> ankerl::unordered_dense::map<std::string_view, std::vector<std::string_view>> {
    ankerl::unordered_dense::map<std::string_view, std::vector<std::string_view>> names;
    const auto start{location_of(fn)};
    const auto end{ast_.end_location_of(fn)};
    auto       it{std::ranges::lower_bound(receiver_sites_, start, {}, &receiver_site::at)};
    for (; it != receiver_sites_.end() && it->at < end; ++it) {
        auto& methods{names[it->name]};
        if (!std::ranges::contains(methods, it->method)) { methods.emplace_back(it->method); }
    }
    return names;
}

namespace {

// The loops being lowered around the current point of a function
[[nodiscard]] auto active_loops(const std::vector<jump_target>& targets) -> std::vector<u32> {
    std::vector<u32> loops;
    for (const auto& target : targets) {
        if (target.is_loop) { loops.emplace_back(std::to_underlying(target.inst)); }
    }
    return loops;
}

} // namespace

auto generator::note_copies(ast::node_id                        literal,
                            const std::vector<capture_slot>&    captures,
                            stdx::option<const ast::decl_stmt&> decl) -> void {
    // Only a closure bound to a name can run after a later write
    if (!decl || functions_.empty()) { return; }
    const auto closure_name{name_of(decl->name)};
    const auto closure_found{lookup(closure_name)};
    const auto closure{closure_found.as_opt<lookup_hit>()};
    if (!closure) { return; }
    for (const auto& slot : captures) {
        if (slot.by_ref || slot.shared || slot.owned || slot.explicit_copy || slot.init ||
            !slot.reads_value) {
            continue;
        }
        const auto copied_found{lookup(slot.name)};
        const auto copied{copied_found.as_opt<lookup_hit>()};
        if (!copied) { continue; }
        const auto inst{as_inst(copied->found.value)};
        const bool written{copied->found.kind == binding_kind::PLACE ||
                           (inst && out_.tag_of(*inst) == tag::param)};
        if (!written) { continue; }
        copies_[std::to_underlying(copied->found.value)].emplace_back(copied_capture{
            .closure        = std::to_underlying(closure->found.value),
            .literal        = literal,
            .closure_name   = closure_name,
            .name           = slot.name,
            .made_at        = location_of(literal),
            .closure_at     = closure->found.at,
            .function_depth = functions_.size(),
            .loops          = active_loops(functions_.back().targets),
        });
    }
}

auto generator::report_stale(const copied_capture& copy,
                             source_location       write,
                             stdx::option<inst_id> receiver_call) -> void {
    sema::diagnostic d{fmt::format("'{0}' was copied into '{1}' when '{1}' was made, so '{1}' "
                                   "won't see this write; list '&{0}' in its capture clause to "
                                   "share '{0}', or '{0}' to keep the copy",
                                   copy.name,
                                   copy.closure_name),
                       sema::error::STALE_CAPTURE,
                       write};
    d.with_note(fmt::format("'{}' copies '{}' here", copy.closure_name, copy.name),
                located_span{mod_.path, {copy.made_at, copy.made_at}});
    if (const auto fn{ast_.get_as_opt<ast::function_expr>(copy.literal)}; fn && fn->body) {
        d.with_fix(fmt::format("Share '{0}' with '&{0}'", copy.name),
                   {add_capture_edit(ast_, *fn, fmt::format("&{}", copy.name))});
        d.with_fix(fmt::format("Keep the copy of '{0}' with '{0}'", copy.name),
                   {add_capture_edit(ast_, *fn, copy.name)});
    }

    // Whether a method call writes is Sema's to say, once it knows the method
    if (receiver_call) {
        out_.add_receiver_write(*receiver_call, std::move(d));
        return;
    }
    diags_.emplace_back(std::move(d));
}

auto generator::note_write(const binding&        written,
                           source_location       at,
                           stdx::option<inst_id> receiver_call) -> void {
    const auto copies{copies_.find(std::to_underlying(written.value))};
    if (copies == copies_.end() || functions_.empty()) { return; }
    const auto loops{active_loops(functions_.back().targets)};
    for (const auto& copy : copies->second) {
        // A use earlier in a loop around this write runs again after it
        const auto uses{closure_uses_.find(copy.closure)};
        const bool looped{uses != closure_uses_.end() &&
                          std::ranges::any_of(uses->second, [&](const closure_use& use) {
                              return use.function_depth == functions_.size() &&
                                     copy.function_depth == functions_.size() &&
                                     std::ranges::any_of(use.loops, [&](u32 loop) {
                                         return std::ranges::contains(loops, loop) &&
                                                !std::ranges::contains(copy.loops, loop);
                                     });
                          })};
        if (looped) {
            report_stale(copy, at, receiver_call);
            continue;
        }

        // A deferred write runs as its scope exits, so only a loop around it sees it again
        if (functions_.back().in_defer) { continue; }
        stale_[copy.closure].emplace_back(stale_write{
            .copy           = copy,
            .at             = at,
            .function_depth = functions_.size(),
            .loops          = loops,
            .receiver_call  = receiver_call,
        });
    }
}

auto generator::note_closure_use(const binding& used, source_location at) -> void {
    if (functions_.empty()) { return; }
    const auto key{std::to_underlying(used.value)};
    const auto loops{active_loops(functions_.back().targets)};
    if (std::ranges::any_of(copies_, [&](const auto& entry) {
            return std::ranges::contains(entry.second, key, &copied_capture::closure);
        })) {
        closure_uses_[key].emplace_back(
            closure_use{.at = at, .function_depth = functions_.size(), .loops = loops});
    }
    const auto writes{stale_.find(key)};
    if (writes == stale_.end()) { return; }
    auto& pending{writes->second};
    for (auto it{pending.begin()}; it != pending.end();) {
        // A later use, or a use in a loop around the write that the closure was made outside of
        const bool later{it->at < at};
        const bool looped{it->function_depth == functions_.size() &&
                          it->copy.function_depth == functions_.size() &&
                          std::ranges::any_of(loops, [&](u32 loop) {
                              return std::ranges::contains(it->loops, loop) &&
                                     !std::ranges::contains(it->copy.loops, loop);
                          })};
        if (!later && !looped) {
            ++it;
            continue;
        }

        report_stale(it->copy, it->at, it->receiver_call);
        it = pending.erase(it);
    }
}

auto generator::mutated_within(ast::node_id fn) const
    -> ankerl::unordered_dense::set<std::string_view> {
    ankerl::unordered_dense::set<std::string_view> names;
    const auto                                     start{location_of(fn)};
    const auto                                     end{ast_.end_location_of(fn)};
    auto                                           it{std::ranges::lower_bound(
        mutation_sites_, start, {}, &std::pair<source_location, std::string_view>::first)};
    for (; it != mutation_sites_.end() && it->first < end; ++it) { names.insert(it->second); }
    return names;
}

auto generator::add(tag t, data d, source src) -> ref {
    const auto inst{out_.add(t, d, std::move(src))};
    body_->emplace_back(inst);
    return inst_ref(inst);
}

auto generator::add_un(tag t, stdx::option<ref> operand, u32 aux, source src) -> ref {
    data d{};
    d.un = {stored(operand), aux};
    return add(t, d, std::move(src));
}

auto generator::add_bin(tag t, stdx::option<ref> lhs, stdx::option<ref> rhs, source src) -> ref {
    data d{};
    d.bin = {stored(lhs), stored(rhs)};
    return add(t, d, std::move(src));
}

auto generator::add_str(tag t, std::string_view text, source src) -> ref {
    data d{};
    d.str = out_.intern(text);
    return add(t, d, std::move(src));
}

auto generator::add_pl(tag t, record_writer& record, source src) -> ref {
    data d{};
    d.pl = {record.finish(), 0};
    ASSERT(schema_of(t).empty() || record_end(out_, t, d.pl.extra) == out_.extra().size(),
           "a UIR record doesn't match its tag's schema");
    return add(t, d, std::move(src));
}

auto generator::reserve(source src) -> inst_id { return out_.reserve(std::move(src)); }

auto generator::fill_pl(inst_id inst, tag t, record_writer& record) -> void {
    data d{};
    d.pl = {record.finish(), 0};
    ASSERT(record_end(out_, t, d.pl.extra) == out_.extra().size(),
           "a UIR record doesn't match its tag's schema");
    out_.set(inst, t, d);
    body_->emplace_back(inst);
}

auto generator::yields(ref value, source src) -> void {
    DISCARD(add_un(tag::yield, value, 0, std::move(src)));
}

auto lower_module(const mod::module_t& mod, const settings& cx) -> lowered {
    generator gen{mod, cx};
    return gen.run();
}

auto index_names(lowered_module& item) -> void { index_names(*item.source, item.result.names); }

auto index_names(mod::module_t& m, gsl::span<const name_use> names) -> void {
    PROFILE_FUNCTION();
    for (const auto& name : names) {
        name.use.visit([&](auto id) {
            // A declared name is found under the cursor like a use, and stands for itself
            if (name.name) {
                m.index_name(id, sema::index::symbol_ref{.owner = &m, .name = *name.name});
            } else if (name.undeclared) {
                m.index_name(id);
            } else if constexpr (std::same_as<decltype(id), ast::node_id>) {
                m.index_declared(id);
            }

            // A use reads its declaration's type, which Sema gave the declared name
            if (name.name && !m.has_sema_type(id) && m.has_sema_type(*name.name)) {
                m.set_sema_type(id, m.get_sema_type(*name.name));
                // and is as instance-dependent as it
                if constexpr (std::same_as<decltype(id), ast::node_id>) {
                    if (m.index.per_instance(name.name->get_index())) {
                        m.index.note_per_instance(id.get_index());
                    }
                }
            }
        });
    }

    m.index.finish(m);
}

auto lower_reachable(mod::module_t& root, const settings& cx) -> std::vector<lowered_module> {
    const std::array roots{gsl::not_null{&root}};
    return lower_reachable(roots, cx);
}

auto lower_reachable(gsl::span<const gsl::not_null<mod::module_t*>> roots, const settings& cx)
    -> std::vector<lowered_module> {
    PROFILE_FUNCTION();
    std::vector<lowered_module>                                       out;
    ankerl::unordered_dense::set<gsl::not_null<const mod::module_t*>> seen;
    std::vector<gsl::not_null<mod::module_t*>>                        pending;
    // The first root is lowered first, as the stack pops from the back
    for (const auto root : roots | std::views::reverse) {
        if (seen.insert(root).second) { pending.emplace_back(root); }
    }
    while (!pending.empty()) {
        if (cx.cancel && cx.cancel->load(std::memory_order_relaxed)) { break; }
        const auto next{pending.back()};
        pending.pop_back();
        if (next->is_errored() && !cx.lenient) { continue; }
        auto lowered{lower_module(*next, cx)};
        for (const auto& import : lowered.uir.imports()) {
            if (!import.path) { continue; }
            const auto loaded{cx.modules.find_file_module(*import.path)};
            // A parent manager's module was lowered by the layer that owns it
            if (loaded && cx.modules.owns(*loaded) && seen.insert(loaded.get()).second) {
                pending.emplace_back(loaded.get());
            }
        }
        out.emplace_back<lowered_module>({next, std::move(lowered)});
    }
    return out;
}

auto lower_start(const settings& cx, std::vector<lowered_module>& lowered)
    -> stdx::result<void, std::string> {
    const auto path{mod::find_start()};
    if (!path) {
        return stdx::err{std::string{"cannot find the program entry code `lib/std/start.gh`; set "
                                     "GHOTI_START to its path"}};
    }

    std::ifstream file{*path, std::ios::binary};
    if (!file) {
        return stdx::err{fmt::format("cannot read the program entry code '{}'", path->string())};
    }

    const auto source{string_utils::read_stream(file)};
    auto&      start{cx.modules.get_or_create_start_module(*path, source)};
    if (start.is_errored()) {
        return stdx::err{
            std::string{"the program entry code `lib/std/start.gh` failed to compile"}};
    }

    for (auto& item : lower_reachable(start, cx)) {
        const bool known{std::ranges::any_of(
            lowered, [&](const lowered_module& l) { return l.source == item.source; })};
        if (!known) { lowered.emplace_back(std::move(item)); }
    }

    return {};
}

auto lower(const mod::module_t& mod, const settings& cx)
    -> stdx::result<module_t, sema::diagnostics> {
    auto result{lower_module(mod, cx)};
    if (!result.diagnostics.empty()) { return stdx::err{std::move(result.diagnostics)}; }
    return std::move(result.uir);
}

} // namespace ghoti::sema::astgen
