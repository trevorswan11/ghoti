#include "types/ownership.hh"

#include <algorithm>
#include <string>
#include <utility>

#include <fmt/format.h>
#include <gsl/pointers>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "types/type.hh"

namespace ghoti::types {

auto is_pinned(const type& t) noexcept -> bool {
    if (t.get_kind() == type_kind::FRAME) { return true; }
    if (const auto st{t.get_data().as_opt<types::struct_t>()}) {
        if (st->is_pinned) { return true; }
        for (usize i{0}; i < st->fields.size(); ++i) {
            if (st->fields[i] && is_pinned(*st->fields[i])) { return true; }
        }
        return false;
    }
    if (const auto un{t.get_data().as_opt<types::union_t>()}) {
        return std::ranges::any_of(un->fields, [](const auto f) { return f && is_pinned(*f); });
    }
    if (const auto arr{t.get_data().as_opt<types::array>()}) { return is_pinned(arr->underlying); }
    return false;
}

auto holds_mutable_field(const type& t) noexcept -> bool {
    if (const auto st{t.get_data().as_opt<types::struct_t>()}) {
        if (st->has_mutable_field()) { return true; }
        return std::ranges::any_of(st->fields,
                                   [](const auto f) { return f && holds_mutable_field(*f); });
    }
    if (const auto un{t.get_data().as_opt<types::union_t>()}) {
        return std::ranges::any_of(un->fields,
                                   [](const auto f) { return f && holds_mutable_field(*f); });
    }
    if (const auto arr{t.get_data().as_opt<types::array>()}) {
        return holds_mutable_field(arr->underlying);
    }
    return false;
}

namespace {

// One step toward the move-only value `t` holds
struct held_part {
    std::string step; // its name in `t`
    const type& part; // the part's type
};

// Whether a closure keeps the captured value itself, not a reference to it
[[nodiscard]] auto holds_capture(const closure_capture& capture) noexcept -> bool {
    return capture.mode == capture_mode::VALUE || capture.mode == capture_mode::OWNED;
}

// Whether `t` itself is barred from a copy, whatever it holds
[[nodiscard]] auto never_copied(const move_only_set& marked, const type& t) noexcept -> bool {
    return copy_bar_of(marked, t).has_value();
}

[[nodiscard]] auto move_only_part(const move_only_set& marked, const type& t)
    -> stdx::option<held_part> {
    if (const auto st{t.get_data().as_opt<types::struct_t>()}) {
        for (usize i{0}; i < st->fields.size(); ++i) {
            if (!st->fields[i] || !is_move_only(marked, *st->fields[i])) { continue; }
            const auto name{i < st->field_names.size() ? std::string{st->field_names[i]}
                                                       : fmt::format("{}", i)};
            return held_part{fmt::format(".{}", name), *st->fields[i]};
        }
        return stdx::none;
    }
    if (const auto un{t.get_data().as_opt<types::union_t>()}) {
        for (usize i{0}; i < un->fields.size(); ++i) {
            if (!un->fields[i] || !is_move_only(marked, *un->fields[i])) { continue; }
            const auto name{i < un->field_names.size() ? std::string{un->field_names[i]}
                                                       : fmt::format("{}", i)};
            return held_part{fmt::format(".{}", name), *un->fields[i]};
        }
        return stdx::none;
    }
    if (const auto arr{t.get_data().as_opt<types::array>()};
        arr && is_move_only(marked, arr->underlying)) {
        return held_part{"[..]", arr->underlying};
    }
    if (const auto fn{t.get_data().as_opt<types::closure_t>()}) {
        for (const auto& capture : fn->captures) {
            if (!holds_capture(capture) || !is_move_only(marked, *capture.captured_type)) {
                continue;
            }
            return held_part{fmt::format(".{}", capture.name), *capture.captured_type};
        }
    }
    return stdx::none;
}

} // namespace

auto copy_bar_of(const move_only_set& marked, const type& t) noexcept -> stdx::option<copy_bar> {
    if (marked.contains(&t)) { return copy_bar::MARKED; }
    if (t.get_kind() == type_kind::FRAME) { return copy_bar::FRAME; }
    const auto st{t.get_data().as_opt<types::struct_t>()};
    if (st && st->is_pinned) { return copy_bar::PINNED; }
    // A copy of a struct with a `mut` field would change apart from the one it was copied from
    if (st && st->has_mutable_field()) { return copy_bar::MUTABLE_FIELD; }
    return stdx::none;
}

auto is_move_only(const move_only_set& marked, const type& t) noexcept -> bool {
    if (never_copied(marked, t)) { return true; }
    if (const auto st{t.get_data().as_opt<types::struct_t>()}) {
        return std::ranges::any_of(st->fields,
                                   [&](const auto f) { return f && is_move_only(marked, *f); });
    }
    if (const auto un{t.get_data().as_opt<types::union_t>()}) {
        return std::ranges::any_of(un->fields,
                                   [&](const auto f) { return f && is_move_only(marked, *f); });
    }
    if (const auto arr{t.get_data().as_opt<types::array>()}) {
        return is_move_only(marked, arr->underlying);
    }
    if (const auto fn{t.get_data().as_opt<types::closure_t>()}) {
        return std::ranges::any_of(fn->captures, [&](const auto& capture) {
            return holds_capture(capture) && is_move_only(marked, *capture.captured_type);
        });
    }
    return false;
}

auto move_only_path(const move_only_set& marked, const type& t) -> std::string {
    std::string                path;
    gsl::not_null<const type*> at{&t};
    while (!never_copied(marked, *at)) {
        const auto next{move_only_part(marked, *at)};
        if (!next) { break; }
        path += next->step;
        at = &next->part;
    }
    return path;
}

auto move_only_root(const move_only_set& marked, const type& t) noexcept
    -> stdx::option<const type&> {
    gsl::not_null<const type*> at{&t};
    while (!never_copied(marked, *at)) {
        const auto next{move_only_part(marked, *at)};
        if (!next) { return stdx::none; }
        at = &next->part;
    }
    return *at;
}

auto settle_frame(type& frame, type& layout) -> void {
    auto& storage{*frame.get_data().as<types::frame_t>().storage};
    ASSERT(!storage.layout, "a frame is laid out once");
    storage.layout = layout;
}

auto frame_layout(const type& frame) -> stdx::option<type&> {
    auto& storage{*frame.get_data().as<types::frame_t>().storage};
    if (!storage.layout && storage.on_demand) { std::exchange(storage.on_demand, {})(); }
    return storage.layout;
}

} // namespace ghoti::types
