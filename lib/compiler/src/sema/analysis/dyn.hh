#pragma once

#include "compiler/sema/analysis/analyzer.hh"

namespace ghoti::sema::analysis {

class dyn_objects {
  public:
    explicit dyn_objects(analyzer& a) noexcept : a_{a} {}

    // A compile-time `dyn`'s object and vtable as the runtime fat pointer
    [[nodiscard]] auto runtime_dyn(const ip::dyn_value& dyn, sema::type& type, const source& src)
        -> result<gir::value>;
    // Upcasts `object` along `path`, reading each next vtable from the slot past its methods
    [[nodiscard]] auto upcast_dyn(const operand&         object,
                                  gsl::span<const usize> path,
                                  const source&          src) -> result<operand>;
    // The interface a `dyn` object, or a pointer or reference to one, is erased to
    [[nodiscard]] auto dyn_interface(sema::type& t) -> stdx::option<sema::type&>;
    [[nodiscard]] auto analyze_dyn_type(inst_id inst) -> result<operand>;
    // `I(Name = T)` in a bound
    [[nodiscard]] auto analyze_bound_type(inst_id inst) -> result<operand>;
    // A pointer or reference to a type that implements the interface as a `&dyn I` or `^dyn I`
    [[nodiscard]] auto coerce_to_dyn(const operand& op, sema::type& target, const source& src)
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
    // `target` is `T`, or when `inferred` the type the context wants
    [[nodiscard]] auto dyn_cast_to(sema::type&   target,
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
    [[nodiscard]] auto fat_dyn(const gir::value& data, std::string_view vtable, sema::type& target)
        -> gir::value;
    // `{ data, table }` with a vtable address already loaded
    [[nodiscard]] auto
    fat_dyn_with(const gir::value& data, const gir::value& table, sema::type& target) -> gir::value;
    // The `dyn` ref or ptr of `iface` that a `dyn` of `from` like `object_type` upcasts to
    [[nodiscard]] auto
    super_dyn_type(sema::type& object_type, sema::type& from, sema::type& iface, const source& src)
        -> result<gsl::not_null<sema::type*>>;
    // The interface and bindings of a `dyn_type` or `bound_type`, `what` naming it in errors
    [[nodiscard]] auto assoc_bindings(inst_id inst, std::string_view what)
        -> result<bound_interface>;
    [[nodiscard]] auto
    load_dyn_entry(const operand& object, sema::type& dyn, u64 index, const source& src)
        -> result<dyn_entry>;
    // A `dyn` object's `{ data, vtable }` stored in a slot typed by the bare `dyn`
    [[nodiscard]] auto spill_dyn(const operand& object, sema::type& dyn, const source& src)
        -> result<gir::value>;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
