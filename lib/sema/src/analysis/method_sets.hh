#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "sema/analysis/analyzer.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "types/callables.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

// Picks among the methods several impls of one interface constructor give a type by one name
class method_sets {
  public:
    using iface_list = std::vector<gsl::not_null<types::type*>>;

    explicit method_sets(analyzer& a) noexcept : a_{a} {}

    // The set `owner.name` is, none when at most one impl gives it or two unrelated ones do
    [[nodiscard]] auto of(types::type& owner, std::string_view name, const source& src) const
        -> result<stdx::option<method_set>>;
    // `owner.name` as given by each of `interfaces`, which `related` holds for
    [[nodiscard]] auto
    among(types::type& owner, std::string_view name, const iface_list& interfaces, bool open) const
        -> method_set;
    // Whether one constructor made every interface, each of which has a method `name`
    [[nodiscard]] auto related(const iface_list& interfaces, std::string_view name) const -> bool;

    // The interface whose method takes `args` after any receiver, none when only a result can tell
    [[nodiscard]] auto pick(const method_set&        set,
                            gsl::span<const operand> args,
                            bool                     on_value,
                            const source& src) const -> result<stdx::option<types::type&>>;
    // The same for a call's arguments as written
    [[nodiscard]] auto pick(const method_set&    set,
                            gsl::span<const ref> args,
                            gsl::span<const u32> pack_mask,
                            bool                 on_value,
                            const source&        src) const -> result<stdx::option<types::type&>>;
    // The interfaces whose method takes `args` and returns what `gives` says yes to
    [[nodiscard]] auto returning(const method_set&                                set,
                                 gsl::span<const ref>                             args,
                                 gsl::span<const u32>                             pack_mask,
                                 bool                                             on_value,
                                 const std::function<result<bool>(types::type&)>& gives,
                                 const source& src) const -> result<iface_list>;
    // The method that is exactly a `signature`
    [[nodiscard]] auto pick_as(const method_set&      set,
                               const types::function& signature,
                               const source&          src) const -> result<operand>;
    // The method `iface` gives, noted at `src` for an editor
    [[nodiscard]] auto method(const method_set& set, types::type& iface, const source& src) const
        -> result<operand>;
    // Whether any of the methods writes through its receiver
    [[nodiscard]] auto writes_receiver(const method_set& set, const source& src) const
        -> result<bool>;
    // The ones of the interfaces in `set` whose method takes `args` best
    [[nodiscard]] auto taking(const method_set&    set,
                              gsl::span<const ref> args,
                              gsl::span<const u32> pack_mask,
                              bool                 on_value,
                              const source&        src) const -> result<iface_list>;
    // Reports a use that gives nothing to pick by, a call through another name when `called`
    [[nodiscard]] auto report_unpicked(const method_set& set,
                                       const source&     src,
                                       bool              called = false) const -> stdx::err<stop>;

    // The types of `among` whose `&T` parameter `arg` fits best, any that take it as well as others
    [[nodiscard]] auto best_lent(const operand&    arg,
                                 const iface_list& among,
                                 const source&     src) const -> result<iface_list>;

  private:
    // How well an argument fits a parameter, from not at all to being of its very type
    enum class fit : u8 {
        NONE,
        CONVERTS,
        SAME,
        EXACT,
    };

    // The interfaces left once the arguments have picked, and whether only a result can go on
    struct picked {
        iface_list interfaces;
        bool       needs_result{false};
    };

    [[nodiscard]] auto by_arguments(const method_set&        set,
                                    gsl::span<const operand> args,
                                    bool                     on_value,
                                    const source&            src) const -> result<picked>;
    // The ones of `interfaces` whose method every argument fits best
    [[nodiscard]] auto best_of(const method_set&        set,
                               const iface_list&        interfaces,
                               gsl::span<const operand> args,
                               bool                     on_value,
                               const source&            src) const -> result<iface_list>;
    [[nodiscard]] auto fit_of(const operand& arg, types::type& param, const source& src) const
        -> result<fit>;
    // How well `iface`'s method takes `args`
    [[nodiscard]] auto fit_of_method(const method_set&        set,
                                     types::type&             iface,
                                     gsl::span<const operand> args,
                                     bool                     on_value,
                                     const source&            src) const -> result<fit>;
    // The type each parameter of a generic has whatever it is called with, none for the rest
    [[nodiscard]] auto fixed_params_of(const generic_fn& g) const
        -> std::vector<stdx::option<types::type&>>;
    // Whether an untyped literal can be a `target`, by the fields and values it gives
    [[nodiscard]] auto
    literal_fits(const operand& arg, types::type& target, const source& src) const -> result<bool>;
    [[nodiscard]] auto operands_of(gsl::span<const ref> args,
                                   gsl::span<const u32> pack_mask,
                                   const source&        src) const -> result<std::vector<operand>>;
    // The interfaces of `list` as a message names them
    [[nodiscard]] auto named(const iface_list& list) const -> std::string;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
