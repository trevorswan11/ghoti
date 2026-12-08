#include "compiler/module/text_shift.hh"

#include <algorithm>
#include <iterator>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "support/diagnostic.hh"

namespace ghoti::mod {

auto text_shift::shifted(usize offset, bool is_end) const noexcept -> stdx::option<usize> {
    // The changed body the offset lies past, which no token before it can carry it over
    stdx::option<const moved_body&> passed;
    for (const auto& body : bodies_) {
        // A span may end where a body starts, and may start or end where one ends
        const bool before{is_end ? offset <= body.old_start : offset < body.old_start};
        if (before) { break; }
        if (offset < body.old_end) { return stdx::none; }
        if (is_end && offset == body.old_end) { return body.new_end; }
        passed.emplace(body);
    }

    // The last token starting at or before the offset carries it, as does the space after it
    const auto next{std::ranges::upper_bound(kept_, offset, {}, &kept_token::old_start)};
    const bool none{next == kept_.begin()};
    if (passed && (none || std::prev(next)->old_start < passed->old_end)) {
        return std::min(passed->new_end + (offset - passed->old_end), after_->size());
    }
    if (none) { return std::min(offset, after_->size()); }
    const auto& token{*std::prev(next)};
    return token.new_start + std::min(offset - token.old_start, token.size);
}

auto text_shift::to_after(source_location at) const -> stdx::option<source_location> {
    return shifted(before_->offset_of(at), false).transform([&](usize offset) {
        return after_->location_of(offset);
    });
}

auto text_shift::to_after(source_span span) const -> stdx::option<source_span> {
    const auto start{shifted(before_->offset_of(span.start), false)};
    const auto end{shifted(before_->offset_of(span.end), true)};
    if (!start || !end) { return stdx::none; }
    return source_span{after_->location_of(*start), after_->location_of(*end)};
}

auto text_shift::in_old_body(usize offset) const noexcept -> bool {
    return std::ranges::any_of(bodies_, [&](const moved_body& body) {
        return body.old_start <= offset && offset < body.old_end;
    });
}

auto text_shift::in_new_body(usize offset) const noexcept -> bool {
    return std::ranges::any_of(bodies_, [&](const moved_body& body) {
        return body.new_start <= offset && offset < body.new_end;
    });
}

} // namespace ghoti::mod
