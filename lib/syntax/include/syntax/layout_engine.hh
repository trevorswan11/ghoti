#pragma once

#include <initializer_list>
#include <ostream>
#include <vector>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "syntax/doc.hh"

namespace ghoti::syntax {

enum class layout_mode : u8 {
    FLAT,
    BREAK,
};

struct layout_command {
    doc_id      doc;
    u16         indent_cols;
    layout_mode mode;
    // The part a broken fill continues from, and whether one of its separators broke before it
    u32  fill_from{0};
    bool fill_broken{false};
    bool after_content{false}; // Whether the content at `fill_from` is printed already
};

// The commands still to render, innermost last, and where the line stands
struct layout_state {
    std::vector<layout_command> stack;
    u32                         current_width{0};
    u16                         pending_cols{0};
    // How many line breaks were printed
    u32 lines{0};
};

class layout_engine {
  public:
    explicit layout_engine(doc_manager& doc_manager,
                           u16          max_width     = 100,
                           u16          indent_spaces = 4) noexcept
        : doc_manager_{doc_manager}, max_width_{max_width}, indent_spaces_{indent_spaces} {}
    ~layout_engine() = default;
    MAKE_PINNED(layout_engine);

    auto render(std::ostream& os) -> void;
    auto render(doc_id root, std::ostream& os) -> void;

    // The source's lists whose groups were rendered broken though nothing forced them
    [[nodiscard]] auto newly_broken() const noexcept -> gsl::span<const written_list> {
        return newly_broken_;
    }

  private:
    // What measuring the rest of a line breaks besides the commands' own modes
    enum class line_rule : u8 {
        FLAT,    // Nothing, every group as its command lays it out
        PRINTED, // A group that's never flat, and an assigned value that can't follow its `=`
        SHIFTED, // Each group, or assigned value, whose rest of the line overflows with it flat
    };

  private:
    // Renders until `until` commands are left. A simulation renders without `lookahead`
    auto lay_out(layout_state& state, usize until, std::ostream& os, bool lookahead) const -> void;
    // The column a group's last line ends at when it's laid out broken
    auto broken_end(const layout_state& state, doc_id child, u16 indent_cols) const -> u32;
    // Whether a flat group's own groups all stay flat as well, so it's printed on one line
    auto stays_flat(const layout_state& state, doc_id child, u16 indent_cols) const -> bool;

    // Whether `chain` with each call on a line of its own has no line too long
    auto fits_broken(const docs::chain&              chain,
                     u32                             current_width,
                     u16                             inner,
                     gsl::span<const layout_command> rest) const noexcept -> bool;
    // True if `doc` and trailing same-line commands in `rest` (innermost last) fit flat
    auto fits(u32 current_width, doc_id doc, gsl::span<const layout_command> rest) const noexcept
        -> bool;
    // Like `fits`, across consecutive docs, measuring the following line indented by `shift`
    auto fits_all(u32                             current_width,
                  std::initializer_list<doc_id>   docs,
                  gsl::span<const layout_command> rest,
                  stdx::option<i64>               shift = stdx::none) const noexcept -> bool;
    auto measure(doc_id doc, i64& width_left) const noexcept -> bool;
    // Measures `doc` in `mode` to first break: true on break, false on overflow, none on end
    auto measure_until_break(doc_id doc, layout_mode mode, i64& width_left) const noexcept
        -> stdx::option<bool>;
    // The part a fill partway through goes on from, when `command` is one
    auto resumed_part(const layout_command& command) const -> stdx::option<usize>;
    // Measures `pending`, then `base` (innermost last), until the line's first break, with what
    // `rule` breaks on the way. A shifted line continues `shift` columns further in
    auto measure_line(gsl::span<const layout_command> base,
                      std::vector<layout_command>     pending,
                      i64                             width_left,
                      line_rule                       rule,
                      i64                             shift) const -> bool;

  private:
    doc_manager& doc_manager_;
    u16          max_width_;
    u16          indent_spaces_;
    // Off while a layout is only being tried out
    mutable bool                      recording_{true};
    mutable std::vector<written_list> newly_broken_;
};

} // namespace ghoti::syntax
