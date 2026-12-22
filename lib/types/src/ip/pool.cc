#include "types/ip/pool.hh"

#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <gsl/pointers>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "support/arena.hh"
#include "support/big_int.hh"
#include "support/float128.hh"
#include "support/int128.hh"
#include "types/ip/index.hh"
#include "types/type.hh"

namespace ghoti::ip {

namespace {

// A value's identity as bytes no two values share: full-width numbers, counted runs
class key_writer {
  public:
    // Writes over `key`, which a caller reuses so a lookup that hits allocates nothing
    key_writer(std::string& key, const value_data& data, stdx::option<types::type&> type)
        : key_{key} {
        key_.clear();
        raw(static_cast<u32>(data.index()));
        element(type.transform([](const types::type& t) { return t.get_ip_index(); }));
        data.visit([this](const auto& payload) { write(payload); });
    }

  private:
    template <typename T>
        requires std::is_trivially_copyable_v<T>
    auto raw(const T& v) -> void {
        key_.append(reinterpret_cast<const char*>(&v), sizeof(T));
    }
    auto text(std::string_view s) -> void {
        raw(static_cast<u64>(s.size()));
        key_ += s;
    }
    auto element(stdx::option<index> i) -> void {
        raw(i.has_value());
        if (i) { raw(std::to_underlying(*i)); }
    }
    template <typename T> auto items(const std::vector<T>& list) -> void {
        raw(static_cast<u64>(list.size()));
        for (const auto& item : list) { raw(item); }
    }

    auto write(i64 v) -> void { raw(v); }
    auto write(u64 v) -> void { raw(v); }
    auto write(const i128& v) -> void { raw(v); }
    auto write(const u128& v) -> void { raw(v); }
    auto write(const big_int& v) -> void {
        raw(v.is_negative());
        const auto limbs{v.magnitude().limbs()};
        raw(static_cast<u64>(limbs.size()));
        for (const auto limb : limbs) { raw(limb); }
    }
    // By bit pattern, so `-0.0` and `0.0` stay apart and a NaN matches itself
    auto write(const f128& v) -> void { raw(v.bits()); }
    auto write(bool v) -> void { raw(v); }
    auto write(const std::string& v) -> void { text(v); }
    auto write(const aggregate_value& v) -> void {
        raw(static_cast<u64>(v.elements.size()));
        for (const auto e : v.elements) { element(e); }
    }
    auto write(const enum_value& v) -> void {
        text(v.name);
        write(v.value);
    }
    auto write(const union_value& v) -> void {
        text(v.active_field);
        items(v.payload);
    }
    auto write(const address_value& v) -> void {
        text(v.symbol);
        items(v.pointee);
        items(v.path);
        raw(v.len.has_value());
        if (v.len) { raw(*v.len); }
    }
    auto write(const memory_value& v) -> void {
        raw(v.alloc);
        items(v.path);
        raw(v.offset);
        raw(v.len);
        raw(v.serial);
        raw(v.is_recast);
    }
    auto write(const frame_value& v) -> void { raw(v.continuation); }
    auto write(const dyn_value& v) -> void {
        text(v.data_symbol);
        text(v.vtable_symbol);
        element(v.object);
    }
    auto                            write(const undefined_value& v) -> void { raw(v.id); }
    template <typename Marker> auto write(const Marker&) -> void {}

  private:
    std::string& key_;
};

} // namespace

pool::pool(ghoti::arena& arena, const pool& parent) noexcept
    : arena_{arena}, parent_{parent}, base_size_{parent.size()} {
    ASSERT(parent.is_frozen(), "A pool is layered only over a frozen one");
}

auto pool::freeze() -> void {
    if (frozen_) { return; }
    frozen_ = true;
    for (const auto& e : entries_) {
        if (!e.type_entry) { continue; }
        auto& type{*e.type_entry};
        if (type.is_resolved()) {
            type.sealed_ = true;
        } else {
            type_keys_.erase(type.get_key());
        }
    }
}

auto pool::find_type(const types::key_t& key) const -> stdx::option<types::type&> {
    if (const auto it{type_keys_.find(key)}; it != type_keys_.end()) { return type_at(it->second); }
    if (parent_) { return parent_->find_type(key); }
    return stdx::none;
}

auto pool::find_value(std::string_view key) const -> stdx::option<index> {
    if (const auto it{value_keys_.find(key)}; it != value_keys_.end()) { return it->second; }
    if (parent_) { return parent_->find_value(key); }
    return stdx::none;
}

auto pool::type_for(const types::key_t& key) -> gsl::not_null<types::type*> {
    if (const auto found{find_type(key)}) { return found.get(); }
    ASSERT(!frozen_, "A frozen intern pool creates no type");
    const gsl::not_null<types::type*> created{arena_.make<types::type>(key).get()};
    const auto                        at{next_index()};
    created->ip_index_ = at;
    entries_.emplace_back(*created, 0);
    type_keys_.emplace(key, at);
    return created;
}

auto pool::type_at(index i) const noexcept -> types::type& {
    if (in_parent(i)) { return parent_->type_at(i); }
    const auto& e{own(i)};
    ASSERT(e.type_entry, "The intern pool entry is a value, not a type");
    return *e.type_entry;
}

auto pool::is_type(index i) const noexcept -> bool {
    if (in_parent(i)) { return parent_->is_type(i); }
    return own(i).type_entry.has_value();
}

auto pool::intern(value_data data, stdx::option<types::type&> type) -> index {
    thread_local std::string key;
    const key_writer         written{key, data, type};
    if (const auto found{find_value(key)}) { return *found; }
    ASSERT(!frozen_, "A frozen intern pool interns no value");

    const auto at{next_index()};
    entries_.emplace_back(stdx::none, static_cast<u32>(values_.size()));
    values_.emplace_back(arena_.make<value>(std::move(data), type));
    value_keys_.emplace(key, at);
    return at;
}

auto pool::value_at(index i) const noexcept -> const value& {
    if (in_parent(i)) { return parent_->value_at(i); }
    const auto& e{own(i)};
    ASSERT(!e.type_entry, "The intern pool entry is a type, not a value");
    return *values_[e.value_slot];
}

} // namespace ghoti::ip
