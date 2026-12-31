#pragma once

#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "sema/analysis/analyzer.hh"
#include "sema/analysis/instance.hh"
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
        // Whether one of the two is the other or holds it
        [[nodiscard]] auto meets(const held_at& other) const -> bool;
    };

    started_frames(analyzer& a, gsl::span<const inst_id> body);

    // The places whose frame `inst` may start
    [[nodiscard]] auto started_by(inst_id inst) -> std::vector<held_at>;
    // The place `named` is, through a local that borrows it
    [[nodiscard]] auto place_of(ref named) const -> stdx::option<held_at>;
    // Whether the `move` at `inst` gives a frame only to what lets go of it, without running it
    [[nodiscard]] auto lets_go(inst_id inst) -> bool;
    // The parameters holding frames that the body only gives to what lets go of them, by a bit each
    [[nodiscard]] auto ended_params(gsl::span<const inst_id> body) -> u64;
    // The parameters whose frames the body may start, by a bit for each
    [[nodiscard]] auto started_params(gsl::span<const inst_id> body) -> u64;
    // What the frame a `type` holds by value belongs to, empty when it holds none
    [[nodiscard]] auto held_in(const types::type& type) const -> std::string_view;

  private:
    // Follows each local that is a mutable borrow of another place
    auto note_borrows(gsl::span<const inst_id> body) -> void;
    // The place `arg` lets what it is given to change, when that holds a frame
    [[nodiscard]] auto lent(ref arg) const -> stdx::option<held_at>;
    // Whether the function `call` calls lets go of its parameter `index`, running nothing of it
    [[nodiscard]] auto ends(inst_id call, usize index) -> bool;
    [[nodiscard]] auto params() const -> std::vector<inst_id>;
    // Whether `callee` may start the frame its parameter `index` leads to
    [[nodiscard]] auto starts(inst_id call, usize index) -> bool;

  private:
    analyzer&                                      a_;
    const module_t&                                mod_;
    ankerl::unordered_dense::map<inst_id, held_at> borrows_;
    // Each `move` that is an argument, by the call and the place among its parameters
    ankerl::unordered_dense::map<inst_id, std::pair<inst_id, usize>> given_;
};

} // namespace ghoti::sema::analysis
