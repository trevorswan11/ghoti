#pragma once

#include <iterator>
#include <vector>

#include <gsl/pointers>
#include <stdx/arena.hh>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/type_traits.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/arena.hh"
#include "compiler/gir/instruction.hh"

namespace ghoti::gir {

class segment {
  public:
    constexpr explicit segment(ghoti::arena& arena, segment_id id) noexcept
        : arena_{arena}, id_{id} {}
    ~segment() = default;
    MAKE_PINNED(segment);

    MAKE_GETTER(id, segment_id);
    [[nodiscard]] constexpr auto arena() const noexcept -> ghoti::arena& { return arena_; }
    MAKE_DEDUCING_GETTER(instructions);

    auto append(const instruction_draft& draft) -> instruction& {
        return *instructions_.emplace_back(arena_.make<instruction>(draft.settle(arena_)));
    }

    // Splices `draft` in just before this segment's terminator (or at the end if it has none).
    auto insert_before_terminator(const instruction_draft& draft) -> instruction& {
        const auto node{arena_.make<instruction>(draft.settle(arena_))};
        const auto pos{has_terminator() ? std::prev(instructions_.end()) : instructions_.end()};
        return **instructions_.insert(pos, node);
    }

    [[nodiscard]] auto has_terminator() const noexcept -> bool {
        return instructions_.empty() ? false : instructions_.back()->is_terminator();
    }

    template <typename Self>
    [[nodiscard]] auto get_terminator_opt(this Self&& self) noexcept
        -> stdx::option<stdx::const_dispatch_t<Self, instruction&>> {
        if (!self.has_terminator()) { return stdx::none; }
        return *self.instructions_.back();
    }

    [[nodiscard]] auto empty() const noexcept -> bool { return instructions_.empty(); }
    [[nodiscard]] auto size() const noexcept -> usize { return instructions_.size(); }

  private:
    ghoti::arena&                            arena_;
    segment_id                               id_{0};
    std::vector<gsl::not_null<instruction*>> instructions_;
};

} // namespace ghoti::gir
