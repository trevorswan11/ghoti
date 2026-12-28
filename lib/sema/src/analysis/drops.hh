#pragma once

#include <string_view>

#include <gsl/pointers>
#include <stdx/option.hh>

#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

// Drops values where they go out of scope, each behind a branch the move check settles
class drops {
  public:
    explicit drops(analyzer& a) noexcept : a_{a} {}

    // Drops the locals an exit leaves, last declared first
    [[nodiscard]] auto analyze_drops(inst_id inst) -> result<operand>;
    // Calls the function that drops a value of `slot`'s type where it is
    [[nodiscard]] auto call_drop(const place& slot, const source& src) -> result<void>;
    // Reports a call of `iface`'s `name` when that is a `drop`, which only the compiler calls
    [[nodiscard]] auto check_direct_call(const types::type& iface,
                                         std::string_view   name,
                                         const source&      src) -> result<void>;
    // Whether a local of `type` is dropped by its scope
    [[nodiscard]] auto needed(types::type& type) -> result<bool>;
    // Whether something bound by the end of `inst` has something to drop
    [[nodiscard]] auto may_drop(inst_id inst) -> result<bool>;
    // Notes where the instructions of `inst` end, for a flag that changes there
    auto note_emitted(inst_id inst) -> void;

  private:
    using drop_site = analyzer::drop_site;

  private:
    // Drops `local` at `inst`, part by part when something moves a part of it out
    [[nodiscard]] auto drop_local(inst_id inst, ref local) -> result<void>;
    [[nodiscard]] auto drop_part(const place& slot, drop_site site, const source& src)
        -> result<void>;
    [[nodiscard]] auto drop_at_comptime(inst_id local) -> result<void>;
    // Reads what an exit takes with it out of the locals about to be dropped
    auto settle_carried(ref carried) -> result<void>;
    // Whether `type` drops its field `name` on its own, so another part may be moved out
    [[nodiscard]] auto drops_field(const types::type& type, std::string_view name) const -> bool;
    // The end of what is emitted so far
    [[nodiscard]] auto emission_point() -> analyzer::emission;
    // The parts something in the body moves out of each local
    [[nodiscard]] auto taken_parts() -> const analyzer::taken_parts_t&;
    // The storage `local` keeps its value in, none when it has none to drop
    [[nodiscard]] auto storage_of(inst_id local) -> stdx::option<place>;

  private:
    analyzer& a_;
};

namespace comp {

class drops {
  public:
    explicit drops(compilation& c) noexcept : c_{c} {}

    // Whether a value of `type` has something to drop, itself or in what it holds
    [[nodiscard]] auto needed(types::type& type) -> result<bool>;
    [[nodiscard]] auto is_drop(const types::type& iface) -> bool;
    // Remembers that `n` implements `Drop`, once its fields are known
    [[nodiscard]] auto mark(nominal& n) -> result<void>;
    // Reports an impl of `Drop` for something that can't have one
    auto check_impl(const impl_entry& entry) -> void;

  private:
    // Whether an impl names `builtin.Drop`, read from its source since nothing is resolved yet
    [[nodiscard]] static auto names_drop(const impl_entry& entry) -> bool;
    // Refuses a droppable field where nothing could tell when to drop it
    [[nodiscard]] auto check_fields(const nominal& n) -> result<void>;

  private:
    compilation& c_;
};

} // namespace comp

} // namespace ghoti::sema::analysis
