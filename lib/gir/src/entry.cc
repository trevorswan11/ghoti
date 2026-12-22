#include "gir/entry.hh"

#include <algorithm>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "ast/expression.hh"
#include "gir/builder.hh"
#include "gir/function.hh"
#include "gir/instruction.hh"
#include "gir/module.hh"
#include "gir/segment.hh"
#include "types/callables.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/type.hh"

namespace ghoti::gir {

namespace {

[[nodiscard]] auto load_flag(builder& b, types::type& type, std::string_view flag) -> value {
    const auto at{b.emit_global_addr(std::string{flag}, type)};
    return value{b.emit_load(value{at, type}, type), type};
}

class test_support {
  public:
    test_support(module_t& mod, const test_types& types) noexcept : mod_{mod}, types_{types} {}

    auto run() -> void {
        for (const auto fn : mod_.get_functions()) {
            if (fn->get_attributes().testing) { testing_.insert(fn->get_name()); }
        }
        const bool takes_skipped{define_take_skipped()};
        if (types_.table) { build_table(*types_.table); }
        if (!takes_skipped && testing_.empty() && mod_.get_tests().empty()) { return; }

        for (const auto flag : {TEST_FAILED, TEST_SKIPPED, TEST_ABORTED}) {
            mod_.add_global(std::string{flag}, types_.bool_type, false, bool_value(false));
        }
        for (const auto fn : mod_.get_functions()) {
            const bool is_test{fn->get_is_test()};
            if (!is_test && !fn->get_attributes().testing) { continue; }
            add_abort_checks(
                *fn,
                types_.bool_type,
                [&](std::string_view callee) { return testing_.contains(callee); },
                [&](builder& b) { is_test ? b.emit_return(bool_value(true)) : b.emit_return(); });
            is_test ? fold_failed(*fn) : fill_returns(*fn);
        }
    }

  private:
    [[nodiscard]] auto bool_value(bool held) -> value {
        return value{mod_.constants().intern(held, types_.bool_type), types_.bool_type};
    }

    // The runner's `extern` gets a body here, since the flag it takes is only made here
    auto define_take_skipped() -> bool {
        bool found{false};
        for (const auto fn : mod_.get_functions()) {
            if (fn->get_linkage() != linkage::EXTERN ||
                (fn->get_link_name() != TEST_TAKE_SKIPPED && fn->get_name() != TEST_TAKE_SKIPPED)) {
                continue;
            }
            found = true;
            fn->set_linkage(linkage::INTERNAL);
            fn->set_link_name({});
            builder    b{*fn, fn->add_segment()};
            const auto skipped{load_flag(b, types_.bool_type, TEST_SKIPPED)};
            store_flag(b, TEST_SKIPPED, bool_value(false));
            b.emit_return(skipped);
        }
        return found;
    }

    auto build_table(types::type& table) -> void {
        const auto&       slice{table.get_data().as<types::slice>()};
        ip::address_value tests{.symbol = {}, .pointee = {}};
        for (const auto fn : mod_.get_test_functions()) {
            tests.pointee.emplace_back(describe(*fn, slice.underlying));
        }
        auto& global{mod_.add_global(std::string{TEST_TABLE}, table, true)};
        global.const_init.emplace(mod_.constants().intern(std::move(tests), table));
    }

    // A struct constant whose fields `field` gives by name, whatever order they are declared in
    template <typename Field>
    [[nodiscard]] auto struct_value(types::type& type, Field&& field) -> ip::index {
        const auto&         st{type.get_data().as<types::struct_t>()};
        ip::aggregate_value out;
        for (usize i{0}; i < st.fields.size(); ++i) {
            out.elements.emplace_back(field(st.field_names[i], st.type_at(i)));
        }
        return mod_.constants().intern(std::move(out), type);
    }

    // The `builtin.Test` for `fn`
    [[nodiscard]] auto describe(const function& fn, types::type& test_type) -> ip::index {
        auto& pool{mod_.constants()};
        return struct_value(test_type, [&](std::string_view field, types::type& type) {
            if (field == "name") {
                const auto name{fn.get_test_desc().empty() ? fn.get_name() : fn.get_test_desc()};
                return pool.intern(std::string{name}, type);
            }
            if (field == "loc") { return location_of(fn, type); }
            ASSERT(field == "func", "`builtin.Test` has only a name, a location and a function");
            return pool.intern(std::string{fn.get_name()}, type);
        });
    }

    [[nodiscard]] auto location_of(const function& fn, types::type& location_type) -> ip::index {
        auto& pool{mod_.constants()};
        return struct_value(location_type, [&](std::string_view field, types::type& type) {
            if (field == "file") { return pool.intern(std::string{fn.get_source_file()}, type); }
            if (field == "line") { return pool.intern(u64{fn.get_line()}, type); }
            if (field == "column") { return pool.intern(u64{fn.get_column()}, type); }
            ASSERT(field == "function", "`builtin.SourceLocation` ends with its function");
            const auto& option{type.get_data().as<types::union_t>()};
            const auto  some{std::ranges::find(option.field_names, "some")};
            ASSERT(some != option.field_names.end(), "an `Option` has a `some`");
            auto& text{option.type_at(static_cast<usize>(some - option.field_names.begin()))};
            return pool.intern(ip::union_value{.active_field = "some",
                                               .payload      = {pool.intern(
                                                   std::string{fn.get_qualified_name()}, text)}},
                               type);
        });
    }

    // A `@[testing]` function that gave up returns a value nothing reads, as its caller returns too
    auto fill_returns(function& fn) -> void {
        const auto sig{types::signature_of(fn.get_type())};
        ASSERT(sig, "a function has a signature");
        auto& type{sig->return_type};
        if (type.get_kind() == types::type_kind::VOID_ ||
            type.get_kind() == types::type_kind::NORETURN) {
            return;
        }
        for (const auto seg : fn.get_segments()) {
            const auto end{seg->get_terminator_opt()};
            if (!end || end->kind != instruction_kind::RET || !end->operands.empty()) { continue; }
            const auto ret{*end};
            seg->get_instructions().pop_back();

            builder b{fn, *seg};
            b.set_location(ret.location);
            b.set_scope(ret.scope);
            b.emit_return(value{mod_.constants().intern(ip::undefined_value{}, type), type});
        }
    }

    // A test passes when it returns `true` with nothing having failed on the way
    auto fold_failed(function& fn) -> void {
        auto& type{types_.bool_type};
        for (const auto seg : fn.get_segments()) {
            const auto end{seg->get_terminator_opt()};
            if (!end || end->kind != instruction_kind::RET) { continue; }
            const auto& ret{*end};
            seg->get_instructions().pop_back();

            builder b{fn, *seg};
            b.set_location(ret.location);
            b.set_scope(ret.scope);
            const value held{
                b.emit_binary(
                    instruction_kind::EQ, load_flag(b, type, TEST_FAILED), bool_value(false), type),
                type};
            const auto known{
                ret.operands.empty()
                    ? stdx::option<bool>{true}
                    : ret.operands[0].literal_opt<bool>(mod_.constants()).materialize()};
            if (known && *known) {
                b.emit_return(held);
                continue;
            }
            b.emit_return(
                value{b.emit_binary(instruction_kind::AND, ret.operands[0], held, type), type});
        }
    }

  private:
    module_t&                                      mod_;
    test_types                                     types_;
    ankerl::unordered_dense::set<std::string_view> testing_;
};

} // namespace

auto store_flag(builder& b, std::string_view flag, value held) -> void {
    ASSERT(held.type, "a flag is a `bool`");
    auto&      type{*held.type};
    const auto at{b.emit_global_addr(std::string{flag}, type)};
    b.emit_store(value{at, type}, std::move(held));
}

auto add_abort_checks(function&                                    fn,
                      types::type&                                 bool_type,
                      const std::function<bool(std::string_view)>& is_testing,
                      const std::function<void(builder&)>&         leave) -> void {
    PROFILE_FUNCTION();
    // The function a call reaches, which one through a constant names as its first operand
    const auto callee_of{[&](const instruction& call) -> std::string_view {
        if (call.callee_name) { return *call.callee_name; }
        if (call.operands.empty()) { return {}; }
        const auto text{call.operands[0].literal_opt<std::string>(fn.constants())};
        return text ? std::string_view{*text} : std::string_view{};
    }};

    // The segments a split makes are visited in turn
    for (usize s{0}; s < fn.get_segments().size(); ++s) {
        auto&       before{*fn.get_segments()[s]};
        const auto& insts{before.get_instructions()};
        const auto  call{std::ranges::find_if(insts, [&](const auto inst) {
            // Nothing may come between a tail call and its return, and its caller checks
            return inst->kind == instruction_kind::CALL &&
                   inst->call_modifier != ast::call_modifier::ALWAYS_TAIL &&
                   is_testing(callee_of(*inst));
        })};
        if (call == insts.end()) { continue; }

        const auto& site{**call};
        const auto  rest{
            fn.split_segment(before.get_id(), static_cast<usize>(call - insts.begin()) + 1)};
        auto&   aborted{fn.add_segment()};
        builder b{fn, before};
        b.set_location(site.location);
        b.set_scope(site.scope);
        b.emit_cond_goto(load_flag(b, bool_type, TEST_ABORTED), aborted.get_id(), rest);
        b.set_segment(aborted);
        leave(b);
    }
}

auto add_test_support(module_t& mod, const test_types& types) -> void {
    PROFILE_FUNCTION();
    test_support{mod, types}.run();
}

} // namespace ghoti::gir
