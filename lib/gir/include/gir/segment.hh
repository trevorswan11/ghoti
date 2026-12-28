#pragma once

#include <algorithm>
#include <iterator>
#include <memory>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/type_traits.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "gir/instruction.hh"
#include "support/arena.hh"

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

    // A copy of `inst` reading `operands`, kept in this segment's arena wherever `inst` was made
    auto append_copy(const instruction& inst, gsl::span<const value> operands) -> instruction& {
        auto       copy{inst};
        const auto kept{make_uninit_span<value>(arena_, operands.size())};
        std::ranges::uninitialized_copy(operands, kept);
        copy.operands = kept;
        if (inst.callee_name) {
            const auto text{arena_.make_span<char>(inst.callee_name->size())};
            std::ranges::copy(*inst.callee_name, text.begin());
            copy.callee_name = std::string_view{text.data(), text.size()};
        }
        if (inst.asm_info) { copy.asm_info = *arena_.make<inline_asm>(*inst.asm_info); }
        return *instructions_.emplace_back(arena_.make<instruction>(copy));
    }

    // Splices `draft` in just before this segment's terminator (or at the end if it has none).
    auto insert_before_terminator(const instruction_draft& draft) -> instruction& {
        const auto node{arena_.make<instruction>(draft.settle(arena_))};
        const auto pos{has_terminator() ? std::prev(instructions_.end()) : instructions_.end()};
        return **instructions_.insert(pos, node);
    }

    // Puts `draft` in right after `at`, or first when there is none
    auto insert_after(stdx::option<const instruction&> at, const instruction_draft& draft)
        -> instruction& {
        const auto node{arena_.make<instruction>(draft.settle(arena_))};
        const auto pos{at ? std::next(position_of(*at)) : instructions_.begin()};
        return **instructions_.insert(pos, node);
    }

    auto insert_before(const instruction& at, const instruction_draft& draft) -> instruction& {
        const auto node{arena_.make<instruction>(draft.settle(arena_))};
        return **instructions_.insert(position_of(at), node);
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
    [[nodiscard]] auto position_of(const instruction& at)
        -> std::vector<gsl::not_null<instruction*>>::iterator {
        return std::ranges::find_if(instructions_,
                                    [&](const auto& inst) { return inst.get() == &at; });
    }

  private:
    ghoti::arena&                            arena_;
    segment_id                               id_{0};
    std::vector<gsl::not_null<instruction*>> instructions_;
};

} // namespace ghoti::gir
