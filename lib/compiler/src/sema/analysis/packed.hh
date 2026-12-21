#pragma once

#include <string_view>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/gir/instruction.hh"
#include "compiler/ip/pool.hh"
#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/uir/uir.hh"

namespace ghoti::sema::analysis {

class packed {
  public:
    explicit packed(analyzer& a) noexcept : a_{a} {}

    // Rejects a field a bit-packed `kind` can't hold
    [[nodiscard]] auto check_packed_field(sema::type&      field,
                                          std::string_view name,
                                          std::string_view kind,
                                          const source&    src) -> result<void>;
    [[nodiscard]] auto reject_packed_alignment(std::string_view name,
                                               std::string_view kind,
                                               const source&    src) -> result<void>;
    [[nodiscard]] auto check_packed_width(u64 bits, std::string_view kind, const source& src)
        -> result<void>;
    // The integer a `packed T(iN)` declares, checked to be as wide as the `bits` its fields fill
    [[nodiscard]] auto declared_backing(gsl::span<const inst_id> body,
                                        u64                      bits,
                                        std::string_view         kind,
                                        const source& src) -> result<stdx::option<sema::type&>>;
    [[nodiscard]] static auto field_type_at(sema::type& type, usize index) -> sema::type&;
    // Field `index` of a bit-packed aggregate's place, which has no address of its own
    [[nodiscard]] auto packed_place(const place& base, usize index, sema::type& field) -> place;
    // Field `index` read out of a bit-packed aggregate value
    [[nodiscard]] auto
    packed_extract(const gir::value& object, sema::type& type, usize index, sema::type& field)
        -> gir::value;
    [[nodiscard]] auto packed_read(const place& p) -> gir::value;
    void               packed_store(const place& p, const gir::value& value);
    // Stores a zero `bits`-wide backing integer to start a bit-packed initializer
    void zero_backing(const place& whole, u32 bits);
    // A known bit-packed value built field by field, each field's bits already known
    [[nodiscard]] auto materialize_packed(const ip::value& value,
                                          sema::type&      type,
                                          const source&    src) -> result<gir::value>;

  private:
    // The layout of field `index` of the bit-packed `type`
    [[nodiscard]] auto packed_layout(sema::type& type, usize index, sema::type& field)
        -> packed_bits;
    // The `fbits` bits at `offset` of `backing` as `field`
    [[nodiscard]] auto
    bits_extract(const gir::value& backing, const packed_bits& at, sema::type& field) -> gir::value;
    // `old` with the bits at `at` replaced by `value`, a `field`
    [[nodiscard]] auto bits_merge(const gir::value&  old,
                                  const packed_bits& at,
                                  sema::type&        field,
                                  const gir::value&  value) -> gir::value;
    [[nodiscard]] auto backing_int(u32 bits) -> sema::type&;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
