#pragma once

#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "sema/analysis/analyzer.hh"
#include "sema/uir/uir.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

// Finds where a body runs the generators and futures it holds, which may not be moved after that
class started_frames {
  public:
    // A local, and the fields and items from it to the value named
    struct held_at {
        inst_id             root;
        analyzer::part_path path{};

        [[nodiscard]] auto operator==(const held_at&) const noexcept -> bool = default;
        // Whether one of the two may be the other or hold it
        [[nodiscard]] auto meets(const held_at& other) const -> bool;
        // Whether this is sure to be `other` or to hold it
        [[nodiscard]] auto covers(const held_at& other) const -> bool;
    };

    // What each place that is a mutable borrow may lead to
    using aims = std::vector<std::pair<held_at, held_at>>;

    // What an instruction starts, and what it may start once the frame it makes runs
    struct starting {
        std::vector<held_at> now{};
        std::vector<held_at> later{};
    };

  public:
    started_frames(analyzer& a, gsl::span<const inst_id> body);

    [[nodiscard]] auto started_by(inst_id inst, const aims& known) -> starting;
    // The place `named` is written as
    [[nodiscard]] auto place_of(ref named) const -> stdx::option<held_at>;
    // The places `at` may be, through the locals that borrow them
    [[nodiscard]] static auto resolve(const held_at& at, const aims& known) -> std::vector<held_at>;
    // The borrows in what `given` holds, by their place in it, and what each leads to
    [[nodiscard]] auto led_by(ref given, const aims& known) const
        -> std::vector<std::pair<analyzer::part_path, held_at>>;
    // The places `arg` lets what it is given to change, when they hold or lead to a frame
    [[nodiscard]] auto lent(ref arg, const aims& known) const -> std::vector<held_at>;
    // Whether the `move` at `inst` gives a frame only to what lets go of it, without running it
    [[nodiscard]] auto lets_go(inst_id inst) -> bool;
    // Whether the `move` at `inst` gives a frame to `drop`, which drops it somewhere else
    [[nodiscard]] auto is_dropped(inst_id inst) const -> bool;
    // Whether `made` goes straight into a local, by its declaration or a store
    [[nodiscard]] auto is_bound(inst_id made) const -> bool { return bound_.contains(made); }
    // Whether the call `inst` makes a frame, whose body runs later
    [[nodiscard]] auto makes_frame(inst_id inst) const -> bool;
    // The parameters whose frames the body may start, by a bit for each
    [[nodiscard]] auto started_params(gsl::span<const inst_id> body) -> u64;
    // The parameters holding frames that the body only gives to what lets go of them, by a bit each
    [[nodiscard]] auto ended_params(gsl::span<const inst_id> body) -> u64;
    // What the frame a `type` holds by value belongs to, empty when it holds none
    [[nodiscard]] auto held_in(const types::type& type) const -> std::string_view;

  private:
    // Whether a `type` holds a mutable borrow that leads to a frame
    [[nodiscard]] auto leads_on(const types::type& type) const -> bool;
    // The place `at` of a `type`, and what the borrows it holds lead to
    [[nodiscard]] auto reached(const types::type& type, const held_at& at, const aims& known) const
        -> std::vector<held_at>;
    // Notes each local that borrows, and what is given to a call or a local
    auto note_uses(gsl::span<const inst_id> body) -> void;
    // How far the parameters are from what the call `inst` writes, past an implicit receiver
    [[nodiscard]] auto receivers_of(inst_id inst) const -> usize;
    // The name of the `builtin` function `call` calls, empty for any other
    [[nodiscard]] auto prelude_callee(inst_id call) const -> std::string_view;
    // Whether the function `call` calls lets go of its parameter `index`, running nothing of it
    [[nodiscard]] auto ends(inst_id call, usize index) -> bool;
    // Whether the function `call` calls may start the frame its parameter `index` leads to
    [[nodiscard]] auto starts(inst_id call, usize index) -> bool;
    [[nodiscard]] auto params() const -> std::vector<inst_id>;

  private:
    analyzer&       a_;
    const module_t& mod_;
    // Every borrow each local is ever given
    aims all_;
    // Whether each type asked about holds a borrow that leads to a frame
    mutable ankerl::unordered_dense::map<const types::type*, bool> leading_;
    // Each `move` that is an argument, by the call and the place among its parameters
    ankerl::unordered_dense::map<inst_id, std::pair<inst_id, usize>> given_;
    ankerl::unordered_dense::set<inst_id>                            bound_;
};

} // namespace ghoti::sema::analysis
