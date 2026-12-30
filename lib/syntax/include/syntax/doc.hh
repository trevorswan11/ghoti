#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <gsl/pointers>

#include <stdx/arena.hh>
#include <stdx/assert.hh>
#include <stdx/iterator.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>
#include <stdx/variant.hh>

namespace ghoti::syntax {

enum class doc_id : u32 {};

// A list the source wrote, told from every other by where its trailing-comma flag is kept
class written_list {
  public:
    struct hasher {
        [[nodiscard]] auto operator()(const written_list& list) const noexcept -> usize {
            return std::hash<const bool*>{}(list.trailing_comma_.get());
        }
    };

    explicit written_list(const bool& trailing_comma) noexcept : trailing_comma_{&trailing_comma} {}

    [[nodiscard]] auto operator==(const written_list&) const noexcept -> bool = default;

  private:
    gsl::not_null<const bool*> trailing_comma_;
};

// Wadler Doc IR
// https://homepages.inf.ed.ac.uk/wadler/papers/prettier/prettier.pdf
// https://lindig.github.io/papers/strictly-pretty-2000.pdf
namespace docs {

struct text {
    std::string_view text;
};

struct concat {
    std::vector<doc_id> children;
};

struct indent {
    doc_id child;
};

struct group {
    doc_id child;
    bool   force_break{false};
    bool   hinted{false}; // Broken only because the source left a trailing comma
    // Fits only if the rest of its line does with nothing after it breaking, which keeps a prefix
    // on its own line rather than breaking what follows it
    bool flat_rest{false};
    // The source's list this group lays out, whose trailing comma it writes if it breaks
    stdx::option<written_list> written{};
};

struct line_or_space {
    std::string_view space_text;
};

struct hard_line {};
struct soft_line {};

struct if_break {
    doc_id when_broken;
    doc_id when_flat;
};

struct align {
    doc_id child;
    u16    columns;
};

// Printed as `child`, but takes no room when deciding whether what precedes it fits on the line
struct line_suffix {
    doc_id child;
};

// Source lines printed exactly as written, ignoring the current indent
struct verbatim {
    std::string_view text;
};

// Alternating contents and separators
struct fill {
    std::vector<doc_id>               parts;
    std::vector<stdx::option<doc_id>> heads;
};

// The value after an `=`
struct assigned {
    doc_id value;
    // Whether it goes to the next line before a chain in it breaks, as the body of an `if` does
    bool moves_first{false};
};

// `a.b(x).c(y)`, on one line, or with each call on a line of its own when every one fits there
struct chain {
    doc_id              plain;
    doc_id              broken; // `head`, then each of `links` on a new line
    doc_id              head;
    std::vector<doc_id> links;
};

// `f(g(` on one line with `g`'s arguments below, or `f(` with `g(...)` on a new line
struct hug {
    doc_id hugged;   // Active when the first line fits
    doc_id expanded; // Active when the the first line doesn't fit
    // Printed ahead of `hugged`, and it must fit flat on that first line too: `f(a, b, .{`
    stdx::option<doc_id> head{};
};

} // namespace docs

using doc_t = stdx::variant<docs::text,
                            docs::concat,
                            docs::indent,
                            docs::group,
                            docs::line_or_space,
                            docs::hard_line,
                            docs::soft_line,
                            docs::if_break,
                            docs::align,
                            docs::line_suffix,
                            docs::verbatim,
                            docs::fill,
                            docs::assigned,
                            docs::chain,
                            docs::hug>;

class doc_manager {
  public:
    MAKE_ITERATOR(roots_t, std::vector<doc_id>, roots_);

  public:
    doc_manager() : nil_{text("")} {}
    ~doc_manager() = default;
    MAKE_MOVE_ONLY(doc_manager);

    constexpr auto add_root(doc_id id) -> void { roots_.emplace_back(id); }

    // Size only returns the number of roots
    [[nodiscard]] constexpr auto total_doc_count() const noexcept -> usize { return docs_.size(); }

    // Constructs a new doc in-place and returns its ID
    template <typename Data, typename... Args>
    [[nodiscard]] constexpr auto add(Args&&... args) -> doc_id {
        docs_.emplace_back(doc_t{Data{std::forward<Args>(args)...}});
        return doc_id{static_cast<u32>(docs_.size() - 1)};
    }

    [[nodiscard]] constexpr auto operator[](doc_id id) const noexcept -> const doc_t& {
        const auto id_idx{static_cast<u32>(id)};
        ASSERT(id_idx < docs_.size(), "Attempt to access invalid id");
        return docs_[id_idx];
    }

    // Guaranteed to be a stable document id
    [[nodiscard]] auto nil() const noexcept -> syntax::doc_id { return nil_; }
    [[nodiscard]] auto text(std::string_view s) -> syntax::doc_id;
    [[nodiscard]] auto owned(const std::string& s) -> syntax::doc_id;
    [[nodiscard]] auto concat(std::vector<syntax::doc_id> parts) -> syntax::doc_id;
    [[nodiscard]] auto group(syntax::doc_id                     child,
                             bool                               force_break = false,
                             bool                               hinted      = false,
                             stdx::option<syntax::written_list> written     = {}) -> syntax::doc_id;
    // A group for a prefix, as an attribute list, that breaks before anything after it does
    [[nodiscard]] auto prefix_group(syntax::doc_id child, bool force_break) -> syntax::doc_id;
    [[nodiscard]] auto nest(syntax::doc_id child) -> syntax::doc_id;
    [[nodiscard]] auto hug(syntax::doc_id hugged, syntax::doc_id expanded) -> syntax::doc_id;
    // `head` then `hugged` when `head` fits flat and `hugged`'s first line fits after it
    [[nodiscard]] auto hug(syntax::doc_id head, syntax::doc_id hugged, syntax::doc_id expanded)
        -> syntax::doc_id;

    // space when flat, newline when broken
    [[nodiscard]] auto line() -> syntax::doc_id;

    // nothing when flat, newline when broken
    [[nodiscard]] auto soft_line() -> syntax::doc_id;
    [[nodiscard]] auto hard_line() -> syntax::doc_id;
    [[nodiscard]] auto line_suffix(syntax::doc_id child) -> syntax::doc_id;
    [[nodiscard]] auto verbatim(std::string_view source_lines) -> syntax::doc_id;
    [[nodiscard]] auto if_break(syntax::doc_id when_broken, syntax::doc_id when_flat)
        -> syntax::doc_id;
    // // `parts` alternates content and content-bounded separators, `heads` one per sep
    [[nodiscard]] auto fill(std::vector<syntax::doc_id>               parts,
                            std::vector<stdx::option<syntax::doc_id>> heads) -> syntax::doc_id;
    // A value placed after an `=`, with the space or line break before it
    [[nodiscard]] auto assigned(syntax::doc_id value, bool moves_first = false) -> syntax::doc_id;

    // `plain`, or `head` with each of `links` on a line under it
    [[nodiscard]] auto chain(syntax::doc_id              plain,
                             syntax::doc_id              head,
                             std::vector<syntax::doc_id> links) -> syntax::doc_id;

    // Whether `id` always ends in a hard line break, like a `\` multiline string does
    [[nodiscard]] auto ends_with_hard_line(syntax::doc_id id) const noexcept -> bool;
    // `id` without that final hard line break, so a caller can end the line at its own indent
    [[nodiscard]] auto without_trailing_hard_line(syntax::doc_id id) -> syntax::doc_id;
    // True if `id` renders across multiple lines regardless of the width it's placed at
    [[nodiscard]] auto contains_hard_break(syntax::doc_id id, bool nested = false) const noexcept
        -> bool;

    // Interleaves `sep` between `items`.
    [[nodiscard]] auto join(std::vector<syntax::doc_id> items, syntax::doc_id sep)
        -> syntax::doc_id;

    // `open pad items pad close` as a group: one line if it fits, unless `force_break`.
    [[nodiscard]] auto delimited(std::string_view            open,
                                 std::string_view            close,
                                 std::vector<syntax::doc_id> items,
                                 bool                        pad,
                                 bool                        trailing_comma,
                                 bool                        force_break = false) -> syntax::doc_id;

    // As above, but `item_trailers[i]` (a trailing line comment, or `nil()`) is placed right after
    // item `i`'s separator comma. Any non-nil trailer forces the list to break. `hinted` says the
    // only thing forcing it is the source's trailing comma
    [[nodiscard]] auto delimited(std::string_view                   open,
                                 std::string_view                   close,
                                 std::vector<syntax::doc_id>        items,
                                 std::vector<syntax::doc_id>        item_trailers,
                                 bool                               pad,
                                 bool                               trailing_comma,
                                 bool                               force_break = false,
                                 bool                               hinted      = false,
                                 stdx::option<syntax::written_list> written = {}) -> syntax::doc_id;

  private:
    roots_t            roots_;
    std::vector<doc_t> docs_;
    stdx::arena<>      owned_;
    doc_id             nil_;
};

} // namespace ghoti::syntax
