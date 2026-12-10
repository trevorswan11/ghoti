#pragma once

#include <concepts>
#include <filesystem>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/base.h>
#include <fmt/format.h>
#include <gsl/span>
#include <magic_enum/magic_enum.hpp>
#include <stdx/hash.hh>
#include <stdx/iterator.hh>
#include <stdx/option.hh>
#include <stdx/type_traits.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "support/style.hh"

namespace ghoti {

// Should be zero indexed and only 1-indexed at print time
struct source_location {
    usize line{0};
    usize column{0};

    source_location() noexcept = default;
    source_location(usize line, usize column) noexcept : line{line}, column{column} {}

    // The 1-indexed form users see, e.g. baked into a runtime `builtin.SourceLocation`
    [[nodiscard]] auto one_based() const noexcept -> source_location {
        return {line + 1, column + 1};
    }

    auto operator==(const source_location&) const noexcept -> bool = default;
    auto operator<=>(const source_location&) const noexcept        = default;
};

// A half-open [start, end) range; `end` is the position just past the last character
struct source_span {
    source_location start;
    source_location end;

    // The one-column span a bare location stands for
    [[nodiscard]] static auto point(source_location at) noexcept -> source_span {
        return {at, {at.line, at.column + 1}};
    }

    auto operator==(const source_span&) const noexcept -> bool = default;
};

struct located_span {
    std::filesystem::path path;
    source_span           span;

    auto operator==(const located_span&) const noexcept -> bool = default;
};

struct located_span_hash {
    [[nodiscard]] static auto operator()(const located_span& located) noexcept -> u64 {
        return stdx::hasher{std::filesystem::hash_value(located.path)}
            .combine(located.span.start.line)
            .combine(located.span.start.column)
            .combine(located.span.end.line)
            .combine(located.span.end.column)
            .finalize();
    }
};

template <typename T> struct source_info;

template <typename T>
concept Locateable = requires(T t) {
    { source_info<T>::get(t) } -> std::same_as<source_location>;
};

template <> struct source_info<std::pair<usize, usize>> {
    static auto get(const std::pair<usize, usize>& p) noexcept -> source_location {
        return {p.first, p.second};
    }
};

template <> struct source_info<source_location> {
    static auto get(const source_location& loc) -> source_location { return loc; }
};

// Types that know their full extent, not only where they start
template <typename T> struct span_info;

template <typename T>
concept Spannable = requires(T t) {
    { span_info<T>::get(t) } -> std::same_as<source_span>;
};

template <> struct span_info<source_span> {
    static auto get(const source_span& span) noexcept -> source_span { return span; }
};

template <typename T>
concept SourceAnchor = Locateable<T> || Spannable<T>;

template <SourceAnchor T> [[nodiscard]] auto span_of(const T& t) -> source_span {
    if constexpr (Spannable<T>) {
        return span_info<T>::get(t);
    } else {
        return source_span::point(source_info<T>::get(t));
    }
}

// A secondary span with a short label, drawn with `-`
struct diagnostic_label {
    located_span at;
    std::string  text;

    auto operator==(const diagnostic_label&) const noexcept -> bool = default;
};

// Extra context: unlocated notes print as `= note:` lines, located ones get their own snippet
struct diagnostic_note {
    std::string                text;
    stdx::option<located_span> at;

    auto operator==(const diagnostic_note&) const noexcept -> bool = default;
};

// How safely a tool may apply a fix without asking
enum class fix_applicability : u8 {
    MACHINE, // The one obvious fix, safe to apply on save
    MAYBE,   // One of several, or one that needs a look
};

// One replacement a fix makes, in the file its diagnostic is in unless it names another
struct fix_edit {
    source_span                         span;
    std::string                         replacement;
    stdx::option<std::filesystem::path> file{};

    auto operator==(const fix_edit&) const noexcept -> bool = default;
};

// A change a diagnostic suggests: printed as `= help:`, offered as a quick fix
struct diagnostic_fix {
    std::string           title;
    std::vector<fix_edit> edits;
    fix_applicability     applicability{fix_applicability::MAYBE};

    auto operator==(const diagnostic_fix&) const noexcept -> bool = default;
};

namespace mod { struct module_t; } // namespace mod

// Mappings not to be changed, tied to LSP diagnostic emission
enum class diagnostic_level : u8 {
    ERROR   = 1,
    WARNING = 2,
    INFO    = 3,
};

namespace detail {

// Returns the level fit for diagnostic printing
[[nodiscard]] constexpr auto level_name(diagnostic_level level) noexcept -> std::string_view {
    switch (level) {
    case diagnostic_level::ERROR:   return "error";
    case diagnostic_level::WARNING: return "warning";
    case diagnostic_level::INFO:    return "info";
    default:                        return "";
    }
}

// Returns the level's style for diagnostic printing
[[nodiscard]] constexpr auto level_style(diagnostic_level level) noexcept {
    switch (level) {
    case diagnostic_level::ERROR:   return style::RED_BOLD;
    case diagnostic_level::WARNING: return style::LIGHT_YELLOW_BOLD;
    case diagnostic_level::INFO:    return style::LIGHT_GREEN_BOLD;
    default:                        return style::BASE;
    }
}

// A borrowed view of a diagnostic with everything the renderers need
struct formattable_diagnostic {
    std::string_view                  message;
    stdx::option<source_span>         span;
    std::string_view                  error_name;
    stdx::option<diagnostic_level>    level;
    std::string_view                  primary_label;
    gsl::span<const diagnostic_label> labels;
    gsl::span<const diagnostic_note>  notes;
    gsl::span<const diagnostic_fix>   fixes{};

    [[nodiscard]] auto location() const noexcept -> stdx::option<source_location> {
        return span.transform([](const source_span& s) { return s.start; });
    }
};

// The header and location lines alone, for callers without the source text
auto format_diagnostic(std::ostream&                    os,
                       const formattable_diagnostic&    diag,
                       const stdx::option<std::string>& source_path,
                       stdx::option<bool>               in_terminal) -> std::ostream&;

} // namespace detail

struct diagnostic_snapshot {
    std::string                   message;
    stdx::option<source_span>     span;
    std::string                   error_name;
    diagnostic_level              level;
    std::string                   primary_label;
    std::vector<diagnostic_label> labels;
    std::vector<diagnostic_note>  notes;
    std::vector<diagnostic_fix>   fixes{};

    [[nodiscard]] auto location() const noexcept -> stdx::option<source_location> {
        return span.transform([](const source_span& s) { return s.start; });
    }

    [[nodiscard]] auto to_formattable() const noexcept -> detail::formattable_diagnostic {
        return {message, span, error_name, level, primary_label, labels, notes, fixes};
    }
};

template <stdx::ScopedEnum E> class diagnostic {
  public:
    explicit diagnostic(E err) noexcept : error_{err} {}
    diagnostic(E err, usize line, usize column) noexcept
        : span_{source_span::point({line, column})}, error_{err} {}
    diagnostic(stdx::option<std::string> msg, E err, usize line, usize column) noexcept
        : message_{std::move(msg)}, span_{source_span::point({line, column})}, error_{err} {}
    diagnostic(stdx::option<std::string> msg, E err, stdx::option<source_location> loc) noexcept
        : message_{std::move(msg)}, span_{loc.transform(source_span::point)}, error_{err} {}
    diagnostic(stdx::option<std::string> msg, E err) noexcept
        : message_{std::move(msg)}, error_{err} {}

    template <SourceAnchor T>
    diagnostic(stdx::option<std::string> msg, E err, const T& t) noexcept
        : message_{std::move(msg)}, span_{span_of(t)}, error_{err} {}

    template <SourceAnchor T> diagnostic(E err, const T& t) : span_{span_of(t)}, error_{err} {}

    // Moves the passed diagnostic into a new one with an error code
    diagnostic(diagnostic&& other, E err) noexcept
        : message_{std::move(other.message_)}, span_{other.span_},
          primary_label_{std::move(other.primary_label_)}, labels_{std::move(other.labels_)},
          notes_{std::move(other.notes_)}, fixes_{std::move(other.fixes_)}, error_{err},
          origin_{other.origin_} {}

    // Moves the passed diagnostic to another place, dropping the labels that described the old one
    template <SourceAnchor T>
    diagnostic(diagnostic&& other, const T& t) noexcept
        : message_{std::move(other.message_)}, span_{span_of(t)}, notes_{std::move(other.notes_)},
          fixes_{std::move(other.fixes_)}, error_{other.error_}, origin_{other.origin_} {}

    [[nodiscard]] auto to_string(const stdx::option<std::string>& source_path = stdx::none,
                                 stdx::option<bool> in_terminal = stdx::none) const -> std::string {
        std::ostringstream ss;
        detail::format_diagnostic(ss, to_formattable(), source_path, in_terminal);
        return ss.str();
    }

    // Spans, labels, and notes are presentation, so equality only looks at the primary start
    auto operator==(const diagnostic& other) const noexcept -> bool {
        return message_ == other.message_ && location() == other.location() &&
               error_ == other.error_ && level_ == other.level_;
    }

    // A key equal for exactly the diagnostics `operator==` considers equal
    [[nodiscard]] auto identity() const -> std::string {
        const auto at{location()};
        return fmt::format("{}|{}|{}|{}|{}",
                           message_.value_or(""),
                           at ? fmt::format("{}:{}", at->line, at->column) : "",
                           magic_enum::enum_integer(error_),
                           level_ ? static_cast<i32>(*level_) : -1,
                           message_.has_value());
    }

    MAKE_GETTER(message, const stdx::option<std::string>&)
    MAKE_GETTER(error, E)
    MAKE_GETTER(span, const stdx::option<source_span>&)
    MAKE_GETTER(primary_label, const std::string&)
    MAKE_GETTER(labels, const std::vector<diagnostic_label>&)
    MAKE_GETTER(notes, const std::vector<diagnostic_note>&)
    MAKE_GETTER(fixes, const std::vector<diagnostic_fix>&)

    [[nodiscard]] auto location() const noexcept -> stdx::option<source_location> {
        return span_.transform([](const source_span& s) { return s.start; });
    }

    [[nodiscard]] auto to_formattable() const noexcept -> detail::formattable_diagnostic {
        const auto name{magic_enum::enum_name(error_)};
        return {message_ ? std::string_view{*message_} : name,
                span_,
                name,
                level_,
                primary_label_,
                labels_,
                notes_,
                fixes_};
    }

    // An owning copy, for callers that need this diagnostic's content to outlive its list
    [[nodiscard]] auto snapshot() const -> diagnostic_snapshot {
        const std::string name{magic_enum::enum_name(error_)};
        return {message_.value_or(name),
                span_,
                name,
                level_.value_or(diagnostic_level::ERROR),
                primary_label_,
                labels_,
                notes_,
                fixes_};
    }

    auto with_primary_label(std::string text) -> diagnostic& {
        primary_label_ = std::move(text);
        return *this;
    }

    auto with_label(located_span at, std::string text) -> diagnostic& {
        labels_.emplace_back<diagnostic_label>({std::move(at), std::move(text)});
        return *this;
    }

    auto with_note(std::string text, stdx::option<located_span> at = stdx::none) -> diagnostic& {
        notes_.emplace_back<diagnostic_note>({std::move(text), std::move(at)});
        return *this;
    }

    auto with_fix(std::string           title,
                  std::vector<fix_edit> edits,
                  fix_applicability     applicability = fix_applicability::MAYBE) -> diagnostic& {
        fixes_.emplace_back<diagnostic_fix>({std::move(title), std::move(edits), applicability});
        return *this;
    }

    // The module whose source `location` points into when it isn't the one who holds this diag
    [[nodiscard]] auto origin() const noexcept -> stdx::option<const mod::module_t&> {
        return origin_;
    }
    auto set_origin(const mod::module_t& owner) noexcept -> void { origin_ = owner; }
    // Moves the diagnostic to where its text now is
    auto set_span(source_span span) noexcept -> void { span_.emplace(span); }

    // Diagnostics are always ERROR by default
    auto set_level(diagnostic_level level) noexcept -> void { level_.emplace(level); }

  private:
    stdx::option<std::string>          message_;
    stdx::option<source_span>          span_;
    std::string                        primary_label_;
    std::vector<diagnostic_label>      labels_;
    std::vector<diagnostic_note>       notes_;
    std::vector<diagnostic_fix>        fixes_;
    E                                  error_;
    stdx::option<diagnostic_level>     level_{diagnostic_level::ERROR};
    stdx::option<const mod::module_t&> origin_;
};

template <typename T> struct is_diagnostic : std::false_type {};
template <typename T> struct is_diagnostic<diagnostic<T>> : std::true_type {};

template <typename T>
concept Diagnostic = is_diagnostic<T>::value;

template <Diagnostic D> class diagnostic_list {
  public:
    using value_type = D;
    MAKE_ITERATOR(diagnostics, std::vector<D>, diagnostics_) // cppcheck-suppress syntaxError

  public:
    explicit diagnostic_list(stdx::option<bool> in_terminal = stdx::none) noexcept
        : in_terminal_{in_terminal} {}
    ~diagnostic_list() = default;

    MAKE_MOVE_ONLY(diagnostic_list)

    [[nodiscard]] auto operator[](usize idx) const noexcept -> const D& {
        return diagnostics_[idx];
    }

    auto push_back(const D& d) -> void { diagnostics_.push_back(d); }

    template <typename... Args> auto emplace_back(Args&&... args) -> void {
        diagnostics_.emplace_back(std::forward<Args>(args)...);
    }

    // Moves every diagnostic at or after `from` into a new list, keeping the terminal behavior.
    [[nodiscard]] auto split_off(usize from) -> diagnostic_list {
        diagnostic_list rest{in_terminal_};
        if (from >= diagnostics_.size()) { return rest; }
        for (usize i{from}; i < diagnostics_.size(); ++i) {
            rest.diagnostics_.emplace_back(diagnostics_[i]);
        }
        diagnostics_.erase(diagnostics_.begin() + static_cast<idiff>(from), diagnostics_.end());
        return rest;
    }

    // Drops later exact repeats
    auto remove_duplicates() -> void {
        ankerl::unordered_dense::set<std::string> seen;
        std::erase_if(diagnostics_,
                      [&seen](const D& d) { return !seen.insert(d.identity()).second; });
    }

    operator gsl::span<const D>() const { return diagnostics_; }

    // Creates a new list with the same terminal behavior
    [[nodiscard]] auto create_new() const -> diagnostic_list {
        return diagnostic_list{in_terminal_};
    }
    [[nodiscard]] auto get_terminal_status() const noexcept -> stdx::option<bool> {
        return in_terminal_;
    }

  private:
    diagnostics        diagnostics_;
    stdx::option<bool> in_terminal_;
};

} // namespace ghoti

template <> struct fmt::formatter<ghoti::source_location> {
    static constexpr auto parse(format_parse_context& ctx) noexcept { return ctx.begin(); }

    static auto format(const ghoti::source_location& loc, format_context& ctx) {
        return fmt::format_to(ctx.out(), "{}:{}", loc.line + 1, loc.column + 1);
    }
};

template <typename E> struct fmt::formatter<ghoti::diagnostic<E>> {
    static constexpr auto parse(format_parse_context& ctx) noexcept { return ctx.begin(); }

    static auto format(const ghoti::diagnostic<E>& d, format_context& ctx) {
        return fmt::format_to(ctx.out(), "{}", d.to_string());
    }
};
