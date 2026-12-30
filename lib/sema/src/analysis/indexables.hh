#pragma once

#include <string>

#include <gsl/util>
#include <stdx/option.hh>

#include "sema/analysis/analyzer.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

// Values indexed, sliced and walked as the slice their `Indexable` impl's `view` gives
class indexables {
  public:
    explicit indexables(analyzer& a) noexcept : a_{a} {}

    // The type whose `view` a `type` is indexed by, through a reference to it, if it has one
    [[nodiscard]] auto owner_of(types::type& type, const source& src)
        -> result<stdx::option<types::type&>>;
    // The slice `view` gives `user` for `object`, which is `value`, none for one with no `view`
    [[nodiscard]] auto view_of(ref object, inst_id user, const operand& value, const source& src)
        -> result<stdx::option<operand>>;
    // What an error about indexing a `type` adds, where the program could say how
    [[nodiscard]] auto hint_for(const types::type& type) const -> std::string;
    // That slice where a `for` or a subscript can reach its elements
    [[nodiscard]] auto place_of(const operand& view, const source& src) -> result<place>;

    // Runs `work` with `object` standing for the slice `view`, as `x[i]` is `x.view()[i]`
    template <typename Work>
    [[nodiscard]] auto as_view(ref object, const operand& view, const Work& work) {
        const auto inst{*as_inst(object)};
        const auto held{a_.values_.find(inst)};
        const auto outer{held == a_.values_.end() ? stdx::option<operand>{}
                                                  : stdx::option<operand>{held->second}};
        const auto restore{gsl::finally([&] {
            if (outer) {
                a_.values_.insert_or_assign(inst, *outer);
            } else {
                a_.values_.erase(inst);
            }
        })};
        a_.values_.insert_or_assign(inst, view);
        return work();
    }

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
