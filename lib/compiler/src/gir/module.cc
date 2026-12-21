#include "compiler/gir/module.hh"

#include <algorithm>
#include <functional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "compiler/gir/const_value.hh"
#include "compiler/gir/dumper.hh"
#include "compiler/gir/function.hh"
#include "compiler/gir/instruction.hh"
#include "compiler/types/ip/index.hh"
#include "compiler/types/type.hh"

namespace ghoti::gir {

auto module_t::add_type(std::string name, types::type& type) -> type_decl& {
    return *types_.emplace_back(arena_.make<type_decl>(std::move(name), type));
}

auto module_t::add_global(std::string         name,
                          types::type&        type,
                          bool                is_const,
                          stdx::option<value> init,
                          gir::linkage        linkage,
                          std::string         abi_name) -> global_decl& {
    return *globals_.emplace_back(arena_.make<global_decl>(std::move(name),
                                                           type,
                                                           std::move(init),
                                                           stdx::none,
                                                           linkage,
                                                           std::move(abi_name),
                                                           std::string{},
                                                           is_const,
                                                           false,
                                                           false));
}

auto module_t::add_function(std::string  name,
                            types::type& type,
                            bool         is_test,
                            bool         is_comptime,
                            bool         is_variadic,
                            gir::linkage linkage,
                            std::string  abi_name) -> function& {
    const auto idx{functions_.size()};
    functions_.emplace_back(arena_.make<function>(arena_,
                                                  constants_,
                                                  std::move(name),
                                                  type,
                                                  is_test,
                                                  is_comptime,
                                                  is_variadic,
                                                  linkage,
                                                  std::move(abi_name)));
    if (is_test) { tests_.emplace_back(idx); }
    return *functions_.back();
}

auto module_t::get_required_libraries() const -> std::vector<std::string> {
    std::vector<std::string> libraries;
    const auto               add_if_required{[&](gir::linkage linkage, std::string_view abi_name) {
        if (linkage != gir::linkage::EXTERN || abi_name == "c") { return; }
        if (!std::ranges::contains(libraries, abi_name)) { libraries.emplace_back(abi_name); }
    }};

    for (const auto fn : functions_) { add_if_required(fn->get_linkage(), fn->get_abi_name()); }
    for (const auto global : globals_) { add_if_required(global->linkage, global->abi_name); }
    return libraries;
}

auto module_t::get_library_imports() const -> std::vector<extern_import> {
    std::vector<extern_import> imports;
    for (const auto fn : functions_) {
        if (fn->get_linkage() != gir::linkage::EXTERN || fn->get_abi_name() == "c") { continue; }
        const auto symbol{fn->get_link_name().empty() ? fn->get_name() : fn->get_link_name()};
        imports.emplace_back<extern_import>({std::string{fn->get_abi_name()}, std::string{symbol}});
    }
    for (const auto global : globals_) {
        if (global->linkage != gir::linkage::EXTERN || global->abi_name == "c") { continue; }
        const auto symbol{global->link_name.empty() ? global->name : global->link_name};
        imports.emplace_back<extern_import>(
            {std::string{global->abi_name}, std::string{symbol}, true});
    }
    return imports;
}

auto module_t::mark_import_boundary(const std::function<bool(const function&)>&    fn_is_root,
                                    const std::function<bool(const global_decl&)>& global_is_root)
    -> void {
    const auto fns{std::ranges::stable_partition(
        functions_, [&](gsl::not_null<function*> fn) { return fn_is_root(*fn); })};
    const auto globals{std::ranges::stable_partition(
        globals_, [&](gsl::not_null<global_decl*> g) { return global_is_root(*g); })};
    import_boundary_fn_     = static_cast<usize>(fns.begin() - functions_.begin());
    import_boundary_global_ = static_cast<usize>(globals.begin() - globals_.begin());
    import_boundary_marked_ = true;

    // `tests_` indexes into `functions_`, which moved
    tests_.clear();
    for (usize i{0}; i < functions_.size(); ++i) {
        if (functions_[i]->get_is_test()) { tests_.emplace_back(i); }
    }
}

auto module_t::prune_unreachable(gsl::span<const std::string_view> roots) -> void {
    PROFILE_FUNCTION();
    if (!import_boundary_marked_) { return; }

    const auto is_extern{[](gir::linkage l) { return l == gir::linkage::EXTERN; }};

    ankerl::unordered_dense::map<std::string_view, gsl::not_null<const function*>> fn_by_name;
    for (const auto fn : functions_) { fn_by_name.try_emplace(fn->get_name(), fn); }
    ankerl::unordered_dense::set<std::string_view> global_names;
    for (const auto g : globals_) { global_names.insert(g->name); }

    ankerl::unordered_dense::set<std::string_view> reachable_fns, referenced_globals;
    std::vector<gsl::not_null<const function*>>    worklist;

    const auto                        enqueue_fn{[&](std::string_view name) {
        if (const auto it{fn_by_name.find(name)}; it != fn_by_name.end()) {
            if (reachable_fns.insert(it->first).second) { worklist.emplace_back(it->second); }
        }
    }};
    const auto                        note_symbol{[&](std::string_view name) {
        if (global_names.contains(name)) { referenced_globals.insert(name); }
        enqueue_fn(name);
    }};
    ankerl::unordered_dense::set<u32> scanned;
    const auto                        scan_constant{[&](this auto&& self, ip::index at) -> void {
        if (constants_.is_type(at) || !scanned.insert(std::to_underlying(at)).second) { return; }
        const auto& data{constants_.value_at(at).data};
        if (const auto s{data.as_opt<std::string>()}) { note_symbol(*s); }
        if (const auto addr{data.as_opt<ip::address_value>()}) {
            note_symbol(addr->symbol);
            for (const auto p : addr->pointee) { self(p); }
        }
        if (const auto dyn{data.as_opt<ip::dyn_value>()}) {
            if (!dyn->data_symbol.empty()) { note_symbol(dyn->data_symbol); }
            if (!dyn->vtable_symbol.empty()) { note_symbol(dyn->vtable_symbol); }
        }
        if (const auto agg{data.as_opt<ip::aggregate_value>()}) {
            for (const auto e : agg->elements) {
                if (e) { self(*e); }
            }
        } else if (const auto un{data.as_opt<ip::union_value>()}) {
            for (const auto p : un->payload) { self(p); }
        }
    }};
    // A constant operand names the symbols its addresses and functions are at
    const auto scan_value{[&](const value& v) {
        if (const auto at{v.data.as_opt<ip::index>()}) { scan_constant(*at); }
    }};

    // Roots: caller entry points + every non-extern root-module function, and everything exported
    // from any module, since the linker reaches it by name
    for (const auto root : roots) { enqueue_fn(root); }
    for (const auto fn : functions_) {
        if (fn->get_linkage() == gir::linkage::EXPORT) { enqueue_fn(fn->get_name()); }
    }
    for (const auto g : globals_) {
        if (g->linkage == gir::linkage::EXPORT) { referenced_globals.insert(g->name); }
    }
    for (usize i{0}; i < import_boundary_fn_ && i < functions_.size(); ++i) {
        if (!is_extern(functions_[i]->get_linkage())) { enqueue_fn(functions_[i]->get_name()); }
    }
    // A `&dyn I` vtable references its impl methods only through a synthesized global; keep them.
    for (const auto& vt : ast_module_.dyn_vtables) {
        for (const auto& slot : vt.slots) { enqueue_fn(slot); }
    }

    // Over-approximate: keep anything any global initializer names.
    for (const auto g : globals_) {
        if (g->init_value) { scan_value(*g->init_value); }
        if (g->const_init) { scan_constant(*g->const_init); }
    }

    while (!worklist.empty()) {
        const auto fn{worklist.back()};
        worklist.pop_back();
        for (const auto seg : fn->get_segments()) {
            for (const auto inst : seg->get_instructions()) {
                if (inst->callee_name) { note_symbol(*inst->callee_name); }
                for (const auto& op : inst->operands) { scan_value(op); }
                if (inst->destination) { scan_value(*inst->destination); }
                if (inst->asm_info) {
                    for (const auto& op : inst->asm_info->output_addrs) { scan_value(op); }
                }
            }
        }
    }

    // Candidates for removal: any `extern` decl, plus any imported (non-root) decl
    std::vector<gsl::not_null<function*>> kept_fns;
    kept_fns.reserve(functions_.size());
    for (usize i{0}; i < functions_.size(); ++i) {
        const bool candidate{is_extern(functions_[i]->get_linkage()) || i >= import_boundary_fn_};
        if (!candidate || reachable_fns.contains(functions_[i]->get_name())) {
            kept_fns.emplace_back(functions_[i]);
        }
    }
    functions_ = std::move(kept_fns);

    std::vector<gsl::not_null<global_decl*>> kept_globals;
    kept_globals.reserve(globals_.size());
    for (usize i{0}; i < globals_.size(); ++i) {
        const bool candidate{is_extern(globals_[i]->linkage) || i >= import_boundary_global_};
        if (!candidate || referenced_globals.contains(globals_[i]->name)) {
            kept_globals.emplace_back(globals_[i]);
        }
    }
    globals_ = std::move(kept_globals);

    // `tests_` indexes into `functions_`; rebuild after the shrink.
    tests_.clear();
    for (usize i{0}; i < functions_.size(); ++i) {
        if (functions_[i]->get_is_test()) { tests_.emplace_back(i); }
    }
}

auto module_t::to_string() const -> std::string {
    std::ostringstream out;
    dumper             d{out};
    d.dump(*this);
    auto result{std::move(out).str()};
    if (result.ends_with('\n')) { result.pop_back(); }
    return result;
}

} // namespace ghoti::gir
