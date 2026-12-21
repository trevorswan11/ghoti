#pragma once

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "gir/split.hh"
#include "sema/context.hh"
#include "types/alignment.hh"
#include "types/ip/pool.hh"
#include "types/type.hh"

namespace ghoti::sema {

// Makes a split frame's types in `ctx`
class context_frame_types final : public gir::frame_types {
  public:
    explicit context_frame_types(context& ctx) noexcept : ctx_{ctx} {}

    [[nodiscard]] auto int_type(u16 bits, bool is_signed) const -> types::type& override {
        return ctx_.get_int(bits, is_signed);
    }
    [[nodiscard]] auto builtin(types::type_kind kind) const -> types::type& override {
        return ctx_.get_builtin_resolved_type(kind);
    }
    [[nodiscard]] auto mut_pointer(types::type& pointee) const -> types::type& override {
        return ctx_.get_pointer(types::mut::MUTABLE, pointee);
    }
    [[nodiscard]] auto byte_array(usize size) const -> types::type& override {
        return ctx_.get_array(types::mut::MUTABLE, false, size, ctx_.get_int(8, false));
    }
    [[nodiscard]] auto tuple(gsl::span<const gsl::not_null<types::type*>>    elements,
                             bool                                            is_extern,
                             gsl::span<const stdx::option<types::alignment>> alignments) const
        -> types::type& override {
        return ctx_.get_tuple(elements, is_extern, alignments);
    }
    [[nodiscard]] auto pool() const -> ip::pool& override { return ctx_.pool.intern(); }

  private:
    context& ctx_;
};

} // namespace ghoti::sema
