#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "gir/instruction.hh"
#include "module/module.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

class dyn_objects {
  public:
    explicit dyn_objects(analyzer& a) noexcept : a_{a} {}

    // A compile-time `dyn`'s object and vtable as the runtime fat pointer
    [[nodiscard]] auto runtime_dyn(const ip::dyn_value& dyn, types::type& type, const source& src)
        -> result<gir::value>;
    // Upcasts `object` along `path`, reading each next vtable from the slot past its methods
    [[nodiscard]] auto upcast_dyn(const operand&         object,
                                  gsl::span<const usize> path,
                                  const source&          src) -> result<operand>;
    // The interface a `dyn` object, or a pointer or reference to one, is erased to
    [[nodiscard]] static auto dyn_interface(types::type& t) -> stdx::option<types::type&>;
    [[nodiscard]] auto        analyze_dyn_type(inst_id inst) -> result<operand>;
    // `I(Name = T)` in a bound
    [[nodiscard]] auto analyze_bound_type(inst_id inst) -> result<operand>;
    // `!I` as a bound, which only an interface can follow
    [[nodiscard]] auto analyze_negated_type(inst_id inst) -> result<operand>;
    // A pointer or reference to a type that implements the interface as a `&dyn I` or `^dyn I`
    [[nodiscard]] auto coerce_to_dyn(const operand& op, types::type& target, const source& src)
        -> result<stdx::option<operand>>;
    // A method call through a `dyn` object's vtable, none when the object isn't one
    [[nodiscard]] auto call_dyn(inst_id              call,
                                const operand&       object,
                                std::string_view     name,
                                gsl::span<const ref> args,
                                const source&        src) -> result<stdx::option<operand>>;
    // Loads a `dyn` receiver's data and vtable entry before the call's arguments are computed
    void prepare_dyn_call(inst_id call);
    // `@dynCast(T, w)` is `w`'s object as an `Option(&T)` holding it when it is a `T`
    [[nodiscard]] auto builtin_dyn_cast(inst_id inst, gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // `@valueTable(d)` is the `ValueTable` of `d`'s object
    [[nodiscard]] auto builtin_value_table(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // `op`, which owns a value, as the `target` that owns it erased, by its `ErasedFrom` impl
    [[nodiscard]] auto erase_owner(const operand& op, types::type& target, const source& src)
        -> result<stdx::option<operand>>;
    // `target` is `T`, or when `inferred` the type the context wants
    [[nodiscard]] auto dyn_cast_to(types::type&  target,
                                   bool          inferred,
                                   const source& target_at,
                                   ref           object_ref,
                                   const source& object_at,
                                   const source& src) -> result<operand>;

  private:
    using use_site = analyzer::use_site;

  private:
    // The object a `dyn` built at compile time keeps, none for any other value
    [[nodiscard]] auto comptime_dyn_object(const operand& op) -> stdx::option<ip::index>;
    // The vtable in `slot` of a compile-time `dyn` over a global, which names its own table
    [[nodiscard]] auto comptime_dyn_table(const operand& op, u64 slot) -> stdx::option<std::string>;
    // `{ data, vtable }` as a value of the `dyn` reference or pointer `target`
    [[nodiscard]] auto fat_dyn(const gir::value& data, std::string_view vtable, types::type& target)
        -> gir::value;
    // `{ data, table }` with a vtable address already loaded
    [[nodiscard]] auto fat_dyn_with(const gir::value& data,
                                    const gir::value& table,
                                    types::type&      target) -> gir::value;
    // The `dyn` ref or ptr of what `from` `required` that one like `object_type` upcasts to
    [[nodiscard]] auto super_dyn_type(types::type&  object_type,
                                      types::type&  from,
                                      types::type&  required,
                                      const source& src) -> result<gsl::not_null<types::type*>>;
    // Reports an impl of what `dyn` requires that gives an associated type other than `dyn` has it
    [[nodiscard]] auto check_inherited(types::type&  object_type,
                                       types::type&  dyn,
                                       types::type&  concrete,
                                       const source& src) -> result<void>;
    // The interface and bindings of a `dyn_type` or `bound_type`, `what` naming it in errors
    [[nodiscard]] auto assoc_bindings(inst_id inst, std::string_view what)
        -> result<bound_interface>;
    [[nodiscard]] auto
    load_dyn_entry(const operand& object, types::type& dyn, u64 index, const source& src)
        -> result<dyn_entry>;
    // A `dyn` object's `{ data, vtable }` stored in a slot typed by the bare `dyn`
    [[nodiscard]] auto spill_dyn(const operand& object, types::type& dyn, const source& src)
        -> result<gir::value>;

  private:
    analyzer& a_;
};

namespace comp {

class dyn {
  public:
    explicit dyn(compilation& c) noexcept : c_{c} {}

    [[nodiscard]] static auto interface_methods(const nominal& iface)
        -> std::vector<interface_method>;
    // The interface's wrapper a call of `name` with `written` arguments goes to, else `name`
    [[nodiscard]] static auto
    defaulted_method(const nominal& iface, std::string_view name, usize written) -> std::string;
    // The vtable of an impl's interface for its target, made and its methods requested on first use
    [[nodiscard]] auto vtable_for(impl_instance& applied) -> result<std::string_view>;
    // The symbol of the function that drops an `of` by its address, empty when nothing does
    [[nodiscard]] auto release_symbol(types::type& of, const unit& user, const source& use)
        -> result<std::string>;
    // Whether `u` is the `builtin` module, whose interfaces the language may compute
    [[nodiscard]] auto is_builtin_unit(const unit& u) const -> bool;
    // The requirement indices from `iface` to the nearest interface declaring the method `name`
    [[nodiscard]] auto method_requirement_path(nominal& iface, std::string_view name)
        -> stdx::option<std::vector<usize>>;
    // The requirement indices from `iface` to the interface `wanted`
    [[nodiscard]] auto interface_requirement_path(nominal& iface, const types::type& wanted)
        -> stdx::option<std::vector<usize>>;
    // Whether an interface declares associated types or constants
    [[nodiscard]] static auto declares_associated_items(const nominal& iface) -> bool;
    // Whether every associated item of an interface has a default
    [[nodiscard]] static auto defaults_every_associated_item(const nominal& iface) -> bool;
    // An associated item's value: the impl's own, else the interface's default
    [[nodiscard]] auto associated_value(nominal&                     iface,
                                        stdx::option<impl_instance&> applied,
                                        std::string_view             name,
                                        const source&                use) -> result<ip::index>;
    // An associated item's default, where `@This()` is `self`
    [[nodiscard]] auto associated_default(nominal&                   iface,
                                          stdx::option<types::type&> self,
                                          std::string_view           name) -> result<ip::index>;
    // What a method's closure reads: the interface's own captures and its associated items
    [[nodiscard]] auto method_captures(nominal&                          iface,
                                       inst_id                           closure,
                                       stdx::option<impl_instance&>      applied,
                                       stdx::option<const types::dyn_t&> bound,
                                       const source& use) -> result<member_context>;
    // The program's root module, whose list of vtables codegen lowers
    [[nodiscard]] auto root_source() -> mod::module_t&;

  private:
    // Whether the interface's method `name` gives any parameter a default argument
    [[nodiscard]] static auto method_has_defaults(const nominal& iface, std::string_view name)
        -> bool;

  private:
    compilation& c_;
};

} // namespace comp

} // namespace ghoti::sema::analysis
