#pragma once

#include <string>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "region_slots.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/result.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis::comp {

// `builtin`'s interfaces the compiler answers from what a type is made of
enum class marker : u8 {
    SEND,         // may be moved to another thread
    SYNC,         // a `&T` may be used from two threads at once
    OWNED,        // holds no reference, so it can outlive what made it
    COPY,         // copied by a by-value use, which no impl can say
    DROPS,        // has something to release as it goes away, which no impl says of it by this name
    MUST_RELEASE, // is an error to let go of, which only `@[must_release]` says
};

class markers {
  public:
    explicit markers(compilation& c) noexcept : c_{c} {}

    // Which marker `iface` is, when it is one
    [[nodiscard]] auto marker_of(const types::type& iface) -> stdx::option<marker>;
    // Whether `iface` is `Copy`, which a type has or lacks with nothing left for an impl to say
    [[nodiscard]] auto is_copy(const types::type& iface) -> bool;
    // Whether only the compiler answers `iface`, so no impl can be written for it
    [[nodiscard]] auto is_answered(const types::type& iface) -> bool;
    // Whether `target` has the marker `iface`: by an impl written for it, else by its parts
    [[nodiscard]] auto holds(types::type& target, types::type& iface) -> result<bool>;
    // What keeps `target` from the marker `iface`, as the rest of a sentence about it
    [[nodiscard]] auto obstacle(types::type& target, types::type& iface)
        -> result<stdx::option<std::string>>;
    // The same as a clause of its own for a message, none when a negative impl is all there is
    [[nodiscard]] auto explained(types::type& target, types::type& iface)
        -> result<stdx::option<std::string>>;

  private:
    // A type and the marker asked of it, while its parts are still being asked
    struct asked {
        gsl::not_null<const types::type*> type;
        marker                            what;

        [[nodiscard]] auto operator==(const asked&) const noexcept -> bool = default;
    };

    // One question, with where `builtin` declares the markers and what is being asked above it
    struct inquiry {
        gsl::not_null<const unit*> prelude;
        source                     at;
        std::vector<asked>         open{};
    };

  private:
    // `builtin`'s interface for `what`, which a part is asked through
    [[nodiscard]] auto interface_of(marker what, const inquiry& q)
        -> result<gsl::not_null<types::type*>>;
    // What keeps `target` from `what`, none when nothing does or it is already being asked
    [[nodiscard]] auto why_not(types::type& target, marker what, inquiry& q)
        -> result<stdx::option<std::string>>;
    // The same from what `target` is made of, when no impl of its own answers
    [[nodiscard]] auto shape_obstacle(types::type& target, marker what, inquiry& q)
        -> result<stdx::option<std::string>>;
    // The same of a field whose type says `terms`, where memory the value owns is as its elements
    [[nodiscard]] auto owned_obstacle(std::string_view             part,
                                      types::type&                 type,
                                      gsl::span<const region_term> terms,
                                      inquiry& q) -> result<stdx::option<std::string>>;
    // A part's obstacle, told as the part: "`name` is a 'T', which ..."
    [[nodiscard]] auto
    part_obstacle(std::string_view part, types::type& type, marker what, inquiry& q)
        -> result<stdx::option<std::string>>;
    // What keeps `target` from being copied, by what it is or by what it holds
    [[nodiscard]] auto copy_obstacle(types::type& target, inquiry& q)
        -> result<stdx::option<std::string>>;
    // What keeps `target` from having something to drop, or from being released by hand
    [[nodiscard]] auto drop_obstacle(types::type& target, marker what, inquiry& q)
        -> result<stdx::option<std::string>>;
    // Resolves the fields of everything `target` holds by value, which a copy would copy too
    [[nodiscard]] auto resolve_held(types::type& target) -> result<void>;
    // What a borrow of `pointee` needs of it for `what`, and what stops it
    [[nodiscard]] auto borrow_obstacle(types::type& pointee, bool is_mut, marker what, inquiry& q)
        -> result<stdx::option<std::string>>;

  private:
    compilation& c_;
};

} // namespace ghoti::sema::analysis::comp
