#include "helpers/fuzz.hh"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <iterator>
#include <random>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/base.h>
#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/fixed/vector.hh>
#include <stdx/option.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "driver/clap/error.hh"
#include "helpers/fuzz_syntax.hh"
#include "support/env.hh"
#include "support/path_utils.hh"
#include "support/string_utils.hh"
#include "support/subprocess.hh"
#include "support/test.hh"
#include "syntax/builtins.hh"
#include "syntax/keywords.hh"

namespace ghoti::tests::fuzz {

namespace {

constexpr usize MIN_SEED_LENGTH{40};
constexpr usize MAX_SPAN{11};
constexpr usize SIGNATURE_LENGTH{160};
constexpr usize EXIT_LINE_LENGTH{100};
constexpr usize REPORTED_PER_GROUP{4};
constexpr usize BATCH_SIZE{64};
constexpr usize SLOWEST_KEPT{5};
constexpr usize MAX_STACKED_EDITS_LOG2{3};
constexpr usize MAX_MUTANT_LENGTH{static_cast<const usize>(64 * 1'024)};
// The most compile-time work a case may ask for, past the 5000 the feature programs need
constexpr u64                       MAX_EVAL_LIMIT{10'000};
constexpr std::chrono::milliseconds CASE_TIMEOUT{std::chrono::seconds{10}};
constexpr auto COMPILATION_FAILED{static_cast<u32>(clap::error::COMPILATION_FAILED)};
constexpr auto FORMATTING_FAILED{static_cast<u32>(clap::error::FORMATTING_FAILED)};

// Tokens a replacement mutation picks from
constexpr std::array REPLACEMENTS{
    "(",
    ")",
    "{",
    "}",
    "[",
    "]",
    ";",
    ",",
    ".",
    ":",
    "=",
    "..",
    "^",
    "&",
    "?",
    "!",
    "fn",
    "struct",
    "union",
    "enum",
    "match",
    "if",
    "else",
    "return",
    "break",
    "continue",
    "loop",
    "for",
    "while",
    "unroll",
    "defer",
    "errdefer",
    "const",
    "let",
    "let mut",
    "comptime",
    "pub",
    "type",
    "void",
    "noreturn",
    "i32",
    "u8",
    "bool",
    "true",
    "undefined",
    "0",
    "1",
    "-1",
    R"("s")",
    "@as",
    "@sizeOf",
    "@typeInfo",
    "@This",
    "@compileError",
    "@compileLog",
    "mut",
    "dyn",
    "impl",
    "interface",
    "self",
    "...",
    "_",
    "=>",
    "|x|",
    "null",
    "test",
    "import",
    "extern",
    "export",
    "@\"\U0001F600\"",
    R"(@"caf\u{E9}")",
    "\"\u4F60\u597D\\u{1F600}\"",
    R"("\xFF")",
    "'\u00E9'",
    "'\U0001F600'",
    R"('\u{10FFFF}')",
    "'ab'",
    R"("\u{D800}")",
};

// Non-ASCII raw identifiers a rename mutation picks from
constexpr std::array RAW_IDENTIFIERS{
    "@\"\U0001F600\"",
    "@\"\u5185\u90E8\"",
    R"(@"e\u{301}")",
    "@\"\U0001F468\u200D\U0001F469\u200D\U0001F467\"",
};

// Types a type swap puts in place of a type name, weighted toward the unusual widths
constexpr std::array TYPES{
    "u0",
    "i1",
    "u1",
    "u7",
    "i8",
    "u8",
    "i16",
    "u24",
    "i32",
    "u32",
    "i63",
    "u64",
    "i128",
    "u129",
    "i256",
    "u65535",
    "usize",
    "isize",
    "f16",
    "f32",
    "f64",
    "f80",
    "f128",
    "bool",
    "void",
    "noreturn",
    "type",
    "comptime_int",
    "comptime_float",
    "^i32",
    "^mut i32",
    "&mut i32",
    "&mut? i32",
    "[0]i32",
    "[3]u8",
    "[]u8",
    "@Vector(4, i32)",
    "@Vector(3, f32)",
    "@Vector(1, bool)",
    "fn(): i32",
    "struct { x: i32 }",
    "enum { a, b }",
    "union(enum) { a: i32, b: void }",
    "@TypeOf(undefined)",
};

// Type names a type swap replaces
constexpr std::array SWAPPABLE_TYPES{
    "i8",
    "u8",
    "i16",
    "u16",
    "i32",
    "u32",
    "i64",
    "u64",
    "f32",
    "f64",
    "usize",
    "isize",
    "bool",
    "void",
    "type",
    "u1",
};

// Literals a literal swap puts in place of a number, around every width's edges
constexpr std::array LITERALS{
    "0",
    "1",
    "2",
    "7",
    "8",
    "15",
    "16",
    "31",
    "32",
    "63",
    "64",
    "127",
    "128",
    "255",
    "256",
    "65535",
    "65536",
    "2147483647",
    "2147483648",
    "4294967295",
    "4294967296",
    "9223372036854775807",
    "9223372036854775808",
    "18446744073709551615",
    "18446744073709551616",
    "170141183460469231731687303715884105727",
    "340282366920938463463374607431768211456",
    "1000000000000000000000000000000000000000000000000000000000000000000000000000000000",
    "0x7fffffff",
    "0xffffffffffffffff",
    "0b1",
    "0o777",
    "1.0",
    "0.1",
    "1e308",
    "1e309",
    "4.9e-324",
    "1.0e-400",
    "0x1.8p3",
    "65504.0",
    "1e4932",
};

// Qualifiers an insertion puts before a token
constexpr std::array QUALIFIERS{
    "comptime ",
    "pub ",
    "mut ",
    "export ",
    "extern ",
    "inline ",
    "@[inline] ",
    "@[noinline] ",
    "@[deprecated] ",
    "@[cold] ",
};

// The markers a compiler crash leaves in its output
constexpr std::array<std::string_view, 13> CRASH_LITERALS{
    "Assertion failed",
    "unreachable reached",
    "LLVM ERROR",
    "Broken module",
    "Stack dump",
    "libc++abi",
    "Instruction does not dominate",
    "Referring to an instruction in another function",
    "GIR verifier:",
    "module verification failed",
    "Something went wrong internally",
    "Attempt to access empty optional",
    // `ghoti fmt` refusing output that would mean something else, which is a formatter bug
    "would change its meaning",
};

[[nodiscard]] auto pick(std::mt19937_64& rng, usize count) -> usize {
    return std::uniform_int_distribution<usize>{0, count - 1}(rng);
}

[[nodiscard]] auto run_end(std::string_view text, usize from, auto&& keep) -> usize {
    while (from < text.size() && keep(text[from])) { ++from; }
    return from;
}

// The end of a string literal closed on its own line
[[nodiscard]] auto string_literal_end(std::string_view source, usize quote) -> stdx::option<usize> {
    for (auto at{quote + 1}; at < source.size(); ++at) {
        if (source[at] == '"') { return at + 1; }
        if (source[at] == '\n') { return stdx::none; }
        if (source[at] == '\\') { ++at; }
    }
    return stdx::none;
}

// The end of the token starting at `at`; an unterminated quote is a token of its own
[[nodiscard]] auto token_end(std::string_view source, usize at) -> usize {
    const char c{source[at]};
    if (string_utils::is_space(c)) { return run_end(source, at, string_utils::is_space); }
    if (string_utils::is_identifier_start(c)) {
        return run_end(source, at + 1, string_utils::is_word);
    }
    if (string_utils::is_digit(c)) { return run_end(source, at, string_utils::is_digit); }
    if (c == '"') {
        if (const auto end{string_literal_end(source, at)}) { return *end; }
    }
    return std::min(source.size(), at + string_utils::utf8_width(c));
}

[[nodiscard]] auto join(auto&& tokens) -> std::string {
    std::string out;
    for (const auto& token : tokens) { out += token; }
    return out;
}

[[nodiscard]] auto line_end(std::string_view text, usize from) -> usize {
    const auto end{text.find_first_of("\r\n", from)};
    return end == std::string_view::npos ? text.size() : end;
}

[[nodiscard]] auto earliest(stdx::option<usize> a, usize b) -> stdx::option<usize> {
    return a && *a < b ? a : stdx::option<usize>{b};
}

// `panic:` starting a line, or after `thread <n> `, so neither a program's own `@panic:` text nor a
// diagnostic quoting a `panic: T` declaration counts
[[nodiscard]] auto find_panic(std::string_view output) -> stdx::option<usize> {
    for (auto at{output.find("panic:")}; at != std::string_view::npos;
         at = output.find("panic:", at + 1)) {
        const auto start{output.rfind('\n', at == 0 ? 0 : at - 1)};
        const auto line{start == std::string_view::npos || at == 0 ? 0 : start + 1};
        const auto lead{stdx::string::substr(output, line, at - line)};
        if (lead.empty()) { return at; }
        if (lead.starts_with("thread ") && lead.ends_with(' ') &&
            std::ranges::all_of(stdx::string::substr(lead, 7, lead.size() - 8),
                                string_utils::is_digit)) {
            return at;
        }
    }
    return stdx::none;
}

// `<digits>:<digits>` at `at`
[[nodiscard]] auto is_line_column(std::string_view text, usize at) -> bool {
    const auto colon{run_end(text, at, string_utils::is_digit)};
    if (colon == at || colon >= text.size() || text[colon] != ':') { return false; }
    return run_end(text, colon + 1, string_utils::is_digit) > colon + 1;
}

// An assertion's Windows source location: `): C:\...\file.cc:12:5`
[[nodiscard]] auto find_source_location(std::string_view output) -> stdx::option<usize> {
    for (auto at{output.find("): ")}; at != std::string_view::npos;
         at = output.find("): ", at + 1)) {
        // A file is named by its whole path, or from the folder ghoti was built in
        const auto drive{at + 3};
        if (drive + 1 >= output.size()) { continue; }
        const bool whole{std::isalpha(static_cast<u8>(output[drive])) != 0 &&
                         output[drive + 1] == ':'};
        const bool from_build{output[drive] == '.' &&
                              (output[drive + 1] == '\\' || output[drive + 1] == '/')};
        if (!whole && !from_build) { continue; }
        const auto line{
            stdx::string::substr(output, drive + 2, line_end(output, drive + 2) - (drive + 2))};
        for (const std::string_view ext : {".cc:", ".hh:"}) {
            for (auto e{line.find(ext)}; e != std::string_view::npos; e = line.find(ext, e + 1)) {
                if (!is_line_column(line, e + ext.size())) { continue; }
                // An assertion's own message comes first on its line, and tells it from others
                const auto before{output.rfind('\n', at)};
                return whole ? at : before == std::string_view::npos ? 0 : before + 1;
            }
        }
    }
    return stdx::none;
}

// An LLVM verifier type mismatch: `must have ... type (`
[[nodiscard]] auto find_type_mismatch(std::string_view output) -> stdx::option<usize> {
    constexpr std::string_view lead{"must have "};
    for (auto at{output.find(lead)}; at != std::string_view::npos; at = output.find(lead, at + 1)) {
        const auto from{at + lead.size()};
        if (stdx::string::substr(output, from, line_end(output, from) - from).contains(" type (")) {
            return at;
        }
    }
    return stdx::none;
}

[[nodiscard]] auto strip_ansi(std::string_view text) -> std::string {
    std::string out;
    out.reserve(text.size());
    for (usize i{0}; i < text.size(); ++i) {
        if (text[i] == '\x1b' && i + 1 < text.size() && text[i + 1] == '[') {
            auto end{i + 2};
            while (end < text.size() && (string_utils::is_digit(text[end]) || text[end] == ';')) {
                ++end;
            }
            if (end < text.size() && text[end] == 'm') {
                i = end;
                continue;
            }
        }
        out += text[i];
    }
    return out;
}

[[nodiscard]] auto describe_exit(const stdx::option<u32>& exit_code) -> std::string {
    if (!exit_code) { return "unspawned"; }
    if (*exit_code == spawn_child_timeout_exit_code) { return "TIMEOUT"; }
    return fmt::format("{}", *exit_code);
}

[[nodiscard]] auto oracle_prefix(oracle check) -> std::string_view {
    switch (check) {
    case oracle::BUILD:   return "";
    case oracle::FORMAT:  return "fmt: ";
    case oracle::LSP:     return "lsp: ";
    case oracle::ANALYZE: return "analyze: ";
    }
    return "";
}

auto try_remove(const std::filesystem::path& path) -> void {
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

auto write_file(const std::filesystem::path& path, std::string_view text) -> void {
    std::ofstream out{path, std::ios::binary};
    out << text;
}

[[nodiscard]] auto collect_files(const std::filesystem::path& dir,
                                 std::string_view             ext,
                                 bool recursive) -> std::vector<std::filesystem::path> {
    std::vector<std::filesystem::path> files;
    std::error_code                    ec;
    const auto                         keep{[&](const std::filesystem::directory_entry& e) {
        if (e.is_regular_file() && e.path().extension() == ext) { files.emplace_back(e.path()); }
    }};
    if (recursive) {
        for (const auto& e : std::filesystem::recursive_directory_iterator{dir, ec}) { keep(e); }
    } else {
        for (const auto& e : std::filesystem::directory_iterator{dir, ec}) { keep(e); }
    }
    std::ranges::sort(files);
    return files;
}

// What takes several tokens to write, for an edit of one to put in
constexpr std::array PHRASES{
    "'a",
    "<'a>",
    "&'a ",
    "&mut? ",
    "[]'a u8",
    "move ",
    ".await",
    ".clone()",
    ".into()",
    ".iter()",
    ".unwrap()",
    "[..]",
    ".*",
    "||",
    "..=",
    "+%",
    "+|",
    "<<|",
    "if comptime (true)",
    "if !comptime",
    "unroll for",
    "async fn",
    "gen fn",
    "impl(T: type)",
    "where (true)",
    "where T: std.Copy",
    "comptime T: type",
    "comptime T: type = i32",
    "comptime n: auto = 4uz",
    "xs: auto...",
    "|&mut x|",
    "|move x|",
    ".{ .x = |x| }",
    "const .{ .|Option| } = std;",
    "builtin.Drop",
    "std.Iterator",
    "std.ops.Add(i32)",
    "@[derive(std.cmp.Equatable)]",
};

constexpr std::array ATTRIBUTES{
#define GHOTI_ATTRIBUTE(id, spelling, ...) spelling,
#include "ghoti/attribute_names.inc"
#undef GHOTI_ATTRIBUTE
};

// What one token may become, read from the language's own tables so that nothing new is missed
[[nodiscard]] auto vocabulary() -> gsl::span<const std::string> {
    static const auto words{[] {
        constexpr auto total_words{REPLACEMENTS.size() + PHRASES.size() +
                                   syntax::ALL_KEYWORDS.size() + syntax::ALL_BUILTINS.size() +
                                   ATTRIBUTES.size()};
        stdx::fixed::vector<std::string, total_words> out;
        for (const auto* const word : REPLACEMENTS) { out.emplace_back(word); }
        for (const auto* const phrase : PHRASES) { out.emplace_back(phrase); }
        for (const auto& [spelling, _] : syntax::ALL_KEYWORDS) { out.emplace_back(spelling); }
        for (const auto& def : syntax::ALL_BUILTINS) { out.emplace_back(def.name); }
        for (const std::string_view name : ATTRIBUTES) {
            out.emplace_back(fmt::format("@[{}]", name));
        }
        return out;
    }()};
    return words;
}

// Raw strings that look like programs, from every test file under `tests_dir`
auto add_raw_string_seeds(std::vector<fuzz_case>&      programs,
                          const std::filesystem::path& tests_dir,
                          std::string_view             prefix) -> void {
    for (const auto& file : collect_files(tests_dir, ".cc", true)) {
        auto stem{std::filesystem::relative(file, tests_dir).replace_extension().generic_string()};
        std::ranges::replace(stem, '/', '.');

        const auto               text{path_utils::read_file(file)};
        std::vector<std::string> bodies;
        for (const auto raw : raw_strings(text)) { bodies.emplace_back(raw); }
        // Most ordinary strings are prose, which a crash marker is among
        for (auto& literal : string_literals(text)) {
            if (literal.contains(';')) { bodies.emplace_back(std::move(literal)); }
        }
        for (usize i{0}; i < bodies.size(); ++i) {
            const auto& body{bodies[i]};
            if (body.size() < MIN_SEED_LENGTH ||
                (!body.contains("fn") && !body.contains("struct"))) {
                continue;
            }

            // Formatter-style tests double their braces for fmt
            std::string source{body};
            if (source.contains("{{") && source.contains("}}")) {
                std::string undoubled;
                for (usize c{0}; c < source.size(); ++c) {
                    undoubled += source[c];
                    if ((source[c] == '{' || source[c] == '}') && c + 1 < source.size() &&
                        source[c + 1] == source[c]) {
                        ++c;
                    }
                }
                source = std::move(undoubled);
            }
            // One that is meant to run until it is cancelled only times out
            if (source.contains("while (i < 4000000000)")) { continue; }
            programs.emplace_back<fuzz_case>({
                .name   = fmt::format("{}{}_{}", prefix, stem, i),
                .source = std::move(source),
            });
        }
    }
}

// `source` with each `import "x.gh"` naming the file in `dir`
[[nodiscard]] auto with_whole_imports(std::string source, const std::filesystem::path& dir)
    -> std::string {
    constexpr std::string_view IMPORT{"import \""};
    const auto                 prefix{std::filesystem::absolute(dir).generic_string() + '/'};
    for (usize at{source.find(IMPORT)}; at != std::string::npos; at = source.find(IMPORT, at)) {
        at += IMPORT.size();
        source.insert(at, prefix);
    }
    return source;
}

// Every token of a kind `matches` accepts, as indices
[[nodiscard]] auto token_indices(const std::vector<std::string>& tokens, auto&& matches)
    -> std::vector<usize> {
    std::vector<usize> found;
    for (usize i{0}; i < tokens.size(); ++i) {
        if (matches(tokens[i])) { found.emplace_back(i); }
    }
    return found;
}

[[nodiscard]] auto is_number(std::string_view token) -> bool {
    return !token.empty() && string_utils::is_digit(token.front());
}

[[nodiscard]] auto content_name(std::string_view source) -> std::string {
    return fmt::format("c{:016x}", std::hash<std::string_view>{}(source));
}

// Where two texts first differ, as a line number and both lines
[[nodiscard]] auto first_difference(std::string_view a, std::string_view b) -> std::string {
    usize line{1};
    usize at{0};
    while (at < a.size() && at < b.size() && a[at] == b[at]) {
        if (a[at] == '\n') { ++line; }
        ++at;
    }
    const auto line_of{[](std::string_view text, usize from) {
        const auto begin{text.rfind('\n', from == 0 ? 0 : from - 1)};
        const auto start{begin == std::string_view::npos || from == 0 ? 0 : begin + 1};
        return stdx::string::substr(text, start, line_end(text, start) - start);
    }};
    return fmt::format("formatting again changes line {}\n    first: {}\n    again: {}",
                       line,
                       line_of(a, at),
                       line_of(b, at));
}

} // namespace

auto raw_strings(std::string_view cc_source) -> std::vector<std::string_view> {
    std::vector<std::string_view> bodies;
    usize                         at{0};
    while ((at = cc_source.find("R\"", at)) != std::string_view::npos) {
        auto open{at + 2};
        while (open < cc_source.size() && string_utils::is_word(cc_source[open])) { ++open; }
        if (open >= cc_source.size() || cc_source[open] != '(') {
            ++at;
            continue;
        }
        const auto tag{stdx::string::substr(cc_source, at + 2, open - (at + 2))};
        const auto close{cc_source.find(fmt::format("){}\"", tag), open + 1)};
        if (close == std::string_view::npos) { break; }
        bodies.emplace_back(stdx::string::substr(cc_source, open + 1, close - (open + 1)));
        at = close + tag.size() + 2;
    }
    return bodies;
}

namespace {

// Adds to `out` what the escape after a backslash at `at` stands for, giving where it ends
[[nodiscard]] auto unescape(std::string_view text, usize at, std::string& out) -> usize {
    constexpr std::string_view SIMPLE{"abfnrtv"};
    constexpr std::string_view MEANT{"\a\b\f\n\r\t\v"};
    if (const auto known{SIMPLE.find(text[at])}; known != std::string_view::npos) {
        out += MEANT[known];
        return at + 1;
    }
    const auto digits{[&](usize from, usize most, int base) {
        u32         value{0};
        const auto* first{text.data() + from};
        const auto* last{first + std::min(most, text.size() - from)};
        const auto  end{std::from_chars(first, last, value, base).ptr};
        return std::pair{value, from + static_cast<usize>(end - first)};
    }};
    if (text[at] == 'x' || (text[at] >= '0' && text[at] <= '7')) {
        const bool hex{text[at] == 'x'};
        // An octal escape takes three digits at most, a hex one all that follow
        const auto [value, end]{digits(at + (hex ? 1 : 0), hex ? text.size() : 3, hex ? 16 : 8)};
        out += static_cast<char>(value);
        return end;
    }
    if (text[at] == 'u' || text[at] == 'U') {
        const auto [value, end]{digits(at + 1, text[at] == 'u' ? 4 : 8, 16)};
        // Two bytes of UTF-8 or more, six bits of `value` in each but the first
        const usize extra{value < 0x80 ? 0UZ : value < 0x800 ? 1UZ : value < 0x10000 ? 2UZ : 3UZ};
        const u32   lead{extra == 0 ? 0U : (0xFF00U >> (extra + 1)) & 0xFFU};
        out += static_cast<char>(lead | (value >> (6 * extra)));
        for (usize i{extra}; i > 0; --i) {
            out += static_cast<char>(0x80U | ((value >> (6 * (i - 1))) & 0x3FU));
        }
        return end;
    }
    out += text[at];
    return at + 1;
}

} // namespace

auto string_literals(std::string_view cc_source) -> std::vector<std::string> {
    std::vector<std::string>  literals;
    stdx::option<std::string> open;
    usize                     at{0};
    const auto                finish{[&] {
        if (open) { literals.emplace_back(std::move(*open)); }
        open.reset();
    }};
    while (at < cc_source.size()) {
        const auto rest{stdx::string::substr(cc_source, at)};
        if (string_utils::is_space(rest.front())) {
            ++at;
        } else if (rest.starts_with("//")) {
            at = line_end(cc_source, at);
        } else if (rest.starts_with("R\"")) {
            finish();
            const auto paren{cc_source.find('(', at)};
            if (paren == std::string_view::npos) { break; }
            const auto tag{stdx::string::substr(cc_source, at + 2, paren - (at + 2))};
            const auto close{cc_source.find(fmt::format("){}\"", tag), paren)};
            if (close == std::string_view::npos) { break; }
            at = close + tag.size() + 2;
        } else if (rest.starts_with('\'') && rest.size() > 3) {
            finish();
            at += rest[1] == '\\' ? 4 : 3;
        } else if (rest.starts_with('"')) {
            // Literals beside one another are one string
            if (!open) { open.emplace(); }
            for (++at; at < cc_source.size() && cc_source[at] != '"'; ++at) {
                if (cc_source[at] != '\\' || at + 1 == cc_source.size()) {
                    *open += cc_source[at];
                    continue;
                }
                at = unescape(cc_source, at + 1, *open) - 1;
            }
            ++at;
        } else {
            finish();
            ++at;
        }
    }
    finish();
    return literals;
}

auto code_samples(std::string_view page) -> std::vector<std::string_view> {
    std::vector<std::string_view> samples;
    for (usize open{page.find('`')}; open != std::string_view::npos;) {
        const auto close{page.find('`', open + 1)};
        if (close == std::string_view::npos) { break; }
        samples.emplace_back(stdx::string::substr(page, open + 1, close - (open + 1)));
        open = page.find('`', close + 1);
    }
    return samples;
}

auto seed_programs(const std::filesystem::path& repo_root) -> std::vector<fuzz_case> {
    std::vector<fuzz_case> programs;
    // The pipeline's tests, then each compiler library's own
    add_raw_string_seeds(programs, repo_root / "lib" / "tests", "");
    for (const std::string_view lib :
         {"syntax", "ast", "types", "module", "gir", "sema", "codegen"}) {
        add_raw_string_seeds(programs, repo_root / "lib" / lib / "tests", fmt::format("{}.", lib));
    }
    add_raw_string_seeds(programs, repo_root / "lib" / "driver" / "tests", "drv.");
    for (const auto& file : collect_files(repo_root / "examples", ".gh", false)) {
        programs.emplace_back<fuzz_case>({
            .name   = "ex_" + file.stem().string(),
            .source = path_utils::read_file(file),
        });
    }

    for (const auto& file : collect_files(
             repo_root / "lib" / "driver" / "tests" / "fuzz" / "features", ".gh", false)) {
        programs.emplace_back<fuzz_case>({
            .name   = "feature_" + file.stem().string(),
            .source = path_utils::read_file(file),
        });
    }

    // The docs show each feature on its own, as whole programs or as a few statements
    for (const auto& file :
         collect_files(repo_root / "site" / "views" / "pages", ".templ", false)) {
        const auto page{path_utils::read_file(file)};
        const auto samples{code_samples(page)};
        for (usize i{0}; i < samples.size(); ++i) {
            if (samples[i].size() < MIN_SEED_LENGTH || !samples[i].contains(';')) { continue; }
            programs.emplace_back<fuzz_case>({
                .name   = fmt::format("site_{}_{}", file.stem().string(), i),
                .source = std::string{samples[i]},
            });
        }
    }

    // A library file imports its siblings, which their whole paths find from anywhere
    const auto lib_dir{repo_root / "lib"};
    for (const auto& file : collect_files(lib_dir, ".gh", true)) {
        const auto relative{std::filesystem::relative(file, lib_dir)};
        if (*relative.begin() == "driver") { continue; }
        auto stem{std::filesystem::path{relative}.replace_extension().generic_string()};
        std::ranges::replace(stem, '/', '.');
        programs.emplace_back<fuzz_case>({
            .name   = "lib." + stem,
            .source = with_whole_imports(path_utils::read_file(file), file.parent_path()),
        });
    }
    return programs;
}

auto read_cases(const std::filesystem::path& dir) -> std::vector<fuzz_case> {
    std::vector<fuzz_case> cases;
    for (const auto& file : collect_files(dir, ".gh", false)) {
        cases.emplace_back<fuzz_case>({file.stem().string(), path_utils::read_file(file)});
    }
    return cases;
}

auto tokenize(std::string_view source) -> std::vector<std::string_view> {
    std::vector<std::string_view> tokens;
    usize                         at{0};
    while (at < source.size()) {
        const auto end{token_end(source, at)};
        tokens.emplace_back(stdx::string::substr(source, at, end - at));
        at = end;
    }
    return tokens;
}

auto mutate(std::string_view source, std::mt19937_64& rng) -> std::string {
    std::vector<std::string> tokens;
    for (const auto token : tokenize(source)) { tokens.emplace_back(token); }
    if (tokens.size() < 4) { return std::string{source}; }

    enum mutation_kind : usize {
        TRUNCATE,
        DELETE_A_TOKEN,
        DUPLICATE_A_TOKEN,
        SWAP_WITH_TOKEN,
        REPLACE_WITH_TOKEN,
        DELETE_A_SPAN,
        RENAME_AN_IDENT,
        SWAP_A_TYPE,
        SWAP_A_LITERAL,
        INSERT_A_QUALIFIER,
        SPLICE_A_SPAN,
        MUTATION_COUNT,
    };

    const auto kind{pick(rng, MUTATION_COUNT)};
    const auto i{pick(rng, tokens.size())};
    const auto begin{tokens.begin()};
    switch (kind) {
    case TRUNCATE:       tokens.resize(i); return join(tokens);
    case DELETE_A_TOKEN: tokens.erase(begin + static_cast<isize>(i)); return join(tokens);
    case DUPLICATE_A_TOKEN:
        tokens.insert(begin + static_cast<isize>(i), tokens[i]);
        return join(tokens);
    case SWAP_WITH_TOKEN:
        std::swap(tokens[i], tokens[pick(rng, tokens.size())]);
        return join(tokens);
    case REPLACE_WITH_TOKEN:
        tokens[i] = fmt::format(" {} ", vocabulary()[pick(rng, vocabulary().size())]);
        return join(tokens);
    case DELETE_A_SPAN: {
        const auto end{std::min(tokens.size(), i + 1 + pick(rng, MAX_SPAN))};
        tokens.erase(begin + static_cast<isize>(i), begin + static_cast<isize>(end));
        return join(tokens);
    }
    case RENAME_AN_IDENT: {
        ankerl::unordered_dense::set<std::string_view> names;
        for (const auto& token : tokens) {
            if (string_utils::is_ascii_identifier(token)) { names.insert(token); }
        }
        if (names.empty()) { break; }
        const std::string name{
            *std::next(names.begin(), static_cast<isize>(pick(rng, names.size())))};
        const std::string raw{RAW_IDENTIFIERS[pick(rng, RAW_IDENTIFIERS.size())]};
        for (auto& token : tokens) {
            if (token == name) { token = raw; }
        }
        return join(tokens);
    }
    case SWAP_A_TYPE: {
        const auto found{token_indices(
            tokens, [](std::string_view t) { return std::ranges::contains(SWAPPABLE_TYPES, t); })};
        if (found.empty()) { break; }
        tokens[found[pick(rng, found.size())]] = TYPES[pick(rng, TYPES.size())];
        return join(tokens);
    }
    case SWAP_A_LITERAL: {
        const auto found{token_indices(tokens, is_number)};
        if (found.empty()) { break; }
        tokens[found[pick(rng, found.size())]] = LITERALS[pick(rng, LITERALS.size())];
        return join(tokens);
    }
    case INSERT_A_QUALIFIER: {
        const auto found{token_indices(tokens, string_utils::is_ascii_identifier)};
        if (found.empty()) { break; }
        const auto at{found[pick(rng, found.size())]};
        tokens.insert(begin + static_cast<isize>(at), QUALIFIERS[pick(rng, QUALIFIERS.size())]);
        return join(tokens);
    }
    default: break;
    }

    // Splice a span from elsewhere, which is also where a mutation with nothing to change lands
    const auto                     from{pick(rng, tokens.size())};
    const auto                     to{std::min(tokens.size(), from + 1 + pick(rng, MAX_SPAN))};
    const std::vector<std::string> span{begin + static_cast<isize>(from),
                                        begin + static_cast<isize>(to)};
    tokens.insert(begin + static_cast<isize>(i), span.begin(), span.end());
    return join(tokens);
}

auto with_affordable_limits(std::string_view source) -> std::string {
    const auto  tokens{tokenize(source)};
    std::string out;
    const auto  is_blank{[](std::string_view token) {
        return token.find_first_not_of(" \t\r\n") == std::string_view::npos;
    }};
    for (usize i{0}; i < tokens.size(); ++i) {
        out += tokens[i];
        if (!tokens[i].starts_with("@setEval")) { continue; }
        while (i + 1 < tokens.size() && is_blank(tokens[i + 1])) { out += tokens[++i]; }
        if (i + 1 == tokens.size() || tokens[i + 1] != "(") { continue; }

        // A literal like `0x7f` is several tokens, and only a plain small number is known to do
        out += tokens[++i];
        std::string written;
        std::string limit;
        bool        comment{false};
        for (usize depth{0}; i + 1 < tokens.size(); ++i) {
            const auto next{tokens[i + 1]};
            // A bracket in a comment closes nothing
            comment = (comment && !next.contains('\n')) || next.starts_with("//") ||
                      (next == "/" && i + 2 < tokens.size() && tokens[i + 2].starts_with('/'));
            if (!comment) {
                if (next == ";" || (next == ")" && depth == 0)) { break; }
                if (next == "(") { ++depth; }
                if (next == ")") { --depth; }
                if (!is_blank(next)) { limit += next; }
            }
            written += next;
        }
        const auto given{string_utils::parse_int<u64>(limit)};
        out += limit.empty() || (given && *given <= MAX_EVAL_LIMIT)
                   ? written
                   : fmt::format("{}", MAX_EVAL_LIMIT);
    }
    return out;
}

auto mutated_cases(const std::vector<fuzz_case>& programs, u64 seed, usize per_program)
    -> std::vector<fuzz_case> {
    std::mt19937_64        rng{seed};
    std::vector<fuzz_case> cases;
    cases.reserve(programs.size() * per_program);
    for (const auto& program : programs) {
        for (usize k{0}; k < per_program; ++k) {
            cases.emplace_back<fuzz_case>({
                .name   = fmt::format("s{}_{}_{}", seed, program.name, k),
                .source = with_affordable_limits(mutate(program.source, rng)),
            });
        }
    }
    return cases;
}

// ` (before -> after)` from first differing syntax tree dump lines minus the tree drawing
[[nodiscard]] static auto changed_nodes(std::string_view output) -> stdx::option<std::string> {
    const auto node_after{[&](std::string_view label) -> stdx::option<std::string_view> {
        const auto at{output.find(label)};
        if (at == std::string_view::npos) { return stdx::none; }
        auto from{at + label.size()};
        while (from < output.size() && !string_utils::is_word(output[from])) { ++from; }
        return stdx::string::substr(output, from, line_end(output, from) - from);
    }};
    const auto before{node_after("before:")};
    const auto after{node_after("after:")};
    if (!before || !after) { return stdx::none; }
    return fmt::format(" ({} -> {})", *before, *after);
}

auto find_crash_marker(std::string_view output) -> stdx::option<usize> {
    stdx::option<usize> first;
    for (const auto literal : CRASH_LITERALS) {
        if (const auto at{output.find(literal)}; at != std::string_view::npos) {
            first = earliest(first, at);
        }
    }
    for (const auto found :
         {find_panic(output), find_source_location(output), find_type_mismatch(output)}) {
        if (found) { first = earliest(first, *found); }
    }
    return first;
}

auto is_compiler_bug(const outcome& run) -> bool {
    if (run.flagged || !run.exit_code || find_crash_marker(run.output)) { return true; }
    switch (run.check) {
    case oracle::FORMAT:  return *run.exit_code != 0 && *run.exit_code != FORMATTING_FAILED;
    case oracle::LSP:     return *run.exit_code != 0;
    case oracle::ANALYZE:
    case oracle::BUILD:   break;
    }
    if (*run.exit_code != 0 && *run.exit_code != COMPILATION_FAILED) { return true; }

    // A compile error exit must come with a reported error
    std::string lowered{run.output};
    std::ranges::transform(lowered, lowered.begin(), [](char c) {
        return static_cast<char>(std::tolower(static_cast<u8>(c)));
    });
    return *run.exit_code == COMPILATION_FAILED && !lowered.contains("error");
}

auto signature(const outcome& run) -> std::string {
    const auto             prefix{oracle_prefix(run.check)};
    const std::string_view output{run.output};
    const auto             marker{run.flagged ? stdx::option<usize>{0} : find_crash_marker(output)};
    if (marker) {
        const auto line{stdx::string::substr(output, *marker, line_end(output, *marker) - *marker)};
        std::string blanked;
        for (usize i{0}; i < line.size(); ++i) {
            if (!string_utils::is_digit(line[i])) {
                blanked += line[i];
                continue;
            }
            blanked += 'N';
            while (i + 1 < line.size() && string_utils::is_digit(line[i + 1])) { ++i; }
        }

        // A changed meaning is told apart by the syntax tree nodes it changed
        if (const auto nodes{changed_nodes(stdx::string::substr(output, *marker))}) {
            blanked += *nodes;
        }
        return fmt::format("{}{}", prefix, stdx::string::substr(blanked, 0, SIGNATURE_LENGTH));
    }

    // The last line of output, if any
    auto trimmed{output};
    while (!trimmed.empty() && string_utils::is_space(trimmed.back())) { trimmed.remove_suffix(1); }
    const auto last_line_start{trimmed.find_last_of("\r\n")};
    const auto last_line{last_line_start == std::string_view::npos
                             ? trimmed
                             : stdx::string::substr(trimmed, last_line_start + 1)};
    return fmt::format("{}exit={} {}",
                       prefix,
                       describe_exit(run.exit_code),
                       stdx::string::substr(last_line, 0, EXIT_LINE_LENGTH));
}

auto read_coverage(const std::filesystem::path& file) -> stdx::option<coverage> {
    std::ifstream in{file, std::ios::binary};
    if (!in) { return stdx::none; }
    coverage cov;
    if (!in.read(reinterpret_cast<char*>(&cov.edges), sizeof(cov.edges))) { return stdx::none; }
    std::array<char, sizeof(u32) + 1> record{};
    while (in.read(record.data(), record.size())) {
        coverage::edge_hit hit{};
        std::memcpy(&hit.edge, record.data(), sizeof(u32));
        hit.hits = static_cast<u8>(record[sizeof(u32)]);
        if (hit.edge <= cov.edges) { cov.hits.emplace_back(hit); }
    }
    return cov;
}

namespace {

// AFL's hit count buckets: 1, 2, 3, 4-7, 8-15, 16-31, 32-127 and 128+ each get a bit
[[nodiscard]] auto bucket(u8 hits) -> u8 {
    if (hits <= 3) { return static_cast<u8>(1U << (hits - 1U)); }
    if (hits <= 7) { return 1U << 3; }
    if (hits <= 15) { return 1U << 4; }
    if (hits <= 31) { return 1U << 5; }
    if (hits <= 127) { return 1U << 6; }
    return 1U << 7;
}

} // namespace

auto coverage_map::merge(const coverage& run) -> usize {
    if (seen_.size() <= run.edges) { seen_.resize(usize{run.edges} + 1); }
    usize added{0};
    for (const auto [edge, hits] : run.hits) {
        if (hits == 0) { continue; }
        auto&      seen{seen_[edge]};
        const auto bit{bucket(hits)};
        if ((seen & bit) != 0) { continue; }
        if (seen == 0) { ++edges_reached_; }
        seen = static_cast<u8>(seen | bit);
        ++added;
    }
    return added;
}

auto coverage_map::novelty(const coverage& run) const -> usize {
    usize added{0};
    for (const auto [edge, hits] : run.hits) {
        if (hits == 0) { continue; }
        if (edge >= seen_.size() || (seen_[edge] & bucket(hits)) == 0) { ++added; }
    }
    return added;
}

auto harness::from_env() -> harness {
    harness    h;
    const auto ghoti{get_env("GHOTI")};
    h.ghoti = ghoti ? std::filesystem::path{*ghoti} : ghoti_binary_path();
    const auto dir{get_env("GHOTI_FUZZ_DIR")};
    const auto root{dir ? std::filesystem::path{*dir}
                        : std::filesystem::temp_directory_path() / "ghoti-fuzz"};
    h.work_dir  = root / "work";
    h.cases_dir = root / "crashes";
    std::filesystem::create_directories(h.work_dir);
    std::filesystem::create_directories(h.cases_dir);
    if (const auto jobs{get_env("GHOTI_FUZZ_JOBS")}) {
        h.jobs = std::max<usize>(1, UNWRAP(string_utils::parse_int<usize>(*jobs)));
    } else {
        h.jobs = std::max<usize>(1, std::thread::hardware_concurrency());
    }
    return h;
}

auto harness::case_path(std::string_view name) const -> std::filesystem::path {
    return cases_dir / fmt::format("{}.gh", name);
}

auto harness::run_command(std::string_view                                        name,
                          const std::vector<std::string>&                         args,
                          stdx::option<std::filesystem::path>                     stdin_file,
                          stdx::option<std::filesystem::path>                     coverage_file,
                          const std::vector<std::pair<std::string, std::string>>& env) const
    -> outcome {
    const auto               log_path{work_dir / fmt::format("{}.log", name)};
    std::vector<std::string> argv{ghoti.string()};
    std::ranges::copy(args, std::back_inserter(argv));

    child_setup setup{.stdin_file = std::move(stdin_file)};
    if (coverage_file) { setup.env.emplace_back("GHOTI_FUZZ_COVERAGE", coverage_file->string()); }
    setup.env.insert(setup.env.end(), env.begin(), env.end());
    outcome run{
        .name      = std::string{name},
        .exit_code = spawn_child_logged(mock_argv{std::move(argv)}, log_path, CASE_TIMEOUT, setup),
        .output    = strip_ansi(path_utils::read_file(log_path)),
    };
    try_remove(log_path);
    return run;
}

auto harness::keep(std::string_view name) const -> void {
    std::error_code ec;
    std::filesystem::rename(work_dir / fmt::format("{}.gh", name), case_path(name), ec);
}

auto harness::run_one(const fuzz_case& c) const -> case_run {
    const auto source_path{work_dir / fmt::format("{}.gh", c.name)};
    const auto object_path{work_dir / fmt::format("{}.o", c.name)};
    const auto copy_path{work_dir / fmt::format("{}.fmt.gh", c.name)};
    write_file(source_path, c.source);

    case_run   run;
    const auto coverage_of{
        [&](std::string_view step) { return work_dir / fmt::format("{}.{}.cov", c.name, step); }};
    const auto collect{[&](std::string_view step) {
        const auto file{coverage_of(step)};
        if (auto cov{read_coverage(file)}) { run.coverage.emplace_back(std::move(*cov)); }
        try_remove(file);
    }};

    std::vector<std::string> build_args{
        "build-obj", "--check-all", source_path.string(), "-o", object_path.string()};
    if (is_release_case(c.name)) {
        build_args.emplace_back("-M");
        build_args.emplace_back("release_fast");
    }
    const auto start{std::chrono::steady_clock::now()};
    run.result  = run_command(c.name, build_args, stdx::none, coverage_of("build"));
    run.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    collect("build");
    try_remove(object_path);

    // A rejected program is the one a recovered tree comes from, which Sema must survive
    if (!run.is_bug() && run.result.exit_code && *run.result.exit_code == COMPILATION_FAILED) {
        auto analyzed{run_command(
            c.name, {"analyze", source_path.string()}, stdx::none, coverage_of("analyze"))};
        analyzed.check = oracle::ANALYZE;
        collect("analyze");
        if (is_compiler_bug(analyzed)) { run.result = std::move(analyzed); }
    }

    // The formatter's own check catches a changed meaning, and a second pass catches instability
    if (check_format && !run.is_bug()) {
        write_file(copy_path, c.source);
        const std::vector<std::string> fmt_args{"fmt", "-w", "--verbose", copy_path.string()};
        auto first{run_command(c.name, fmt_args, stdx::none, coverage_of("fmt"))};
        first.check = oracle::FORMAT;
        collect("fmt");
        if (is_compiler_bug(first)) {
            run.result = std::move(first);
        } else if (first.exit_code && *first.exit_code == 0) {
            const auto once{path_utils::read_file(copy_path)};
            auto       again{run_command(c.name, fmt_args)};
            again.check = oracle::FORMAT;
            const auto twice{path_utils::read_file(copy_path)};
            if (is_compiler_bug(again)) {
                run.result = std::move(again);
            } else if (once != twice) {
                run.result = {.name      = c.name,
                              .exit_code = 0U,
                              .output    = first_difference(once, twice),
                              .check     = oracle::FORMAT,
                              .flagged   = true};
            }
        }
        try_remove(copy_path);
    }

    if (run.is_bug()) {
        keep(c.name);
        write_file(cases_dir / fmt::format("{}.log", c.name), run.result.output);
    } else {
        try_remove(source_path);
    }
    return run;
}

auto for_each_parallel(usize count, usize jobs, const std::function<void(usize)>& fn) -> void {
    std::atomic<usize>        next{0};
    std::vector<std::jthread> workers;
    for (usize w{0}; w < std::min(std::max(jobs, 1UZ), count); ++w) {
        workers.emplace_back([&] {
            for (auto i{next++}; i < count; i = next++) { fn(i); }
        });
    }
}

auto harness::run_all(const std::vector<fuzz_case>& cases) const -> std::vector<case_run> {
    std::vector<case_run> runs(cases.size());
    for_each_parallel(cases.size(), jobs, [&](usize i) { runs[i] = run_one(cases[i]); });
    return runs;
}

auto failures_of(const std::vector<case_run>& runs) -> std::vector<outcome> {
    std::vector<outcome> failures;
    for (const auto& run : runs) {
        if (run.is_bug()) { failures.emplace_back(run.result); }
    }
    std::ranges::sort(failures, {}, &outcome::name);
    return failures;
}

auto group_into(failure_groups& groups, std::vector<outcome> failures) -> void {
    for (auto& failure : failures) {
        auto key{signature(failure)};
        groups[std::move(key)].emplace_back(std::move(failure));
    }
}

auto report(const harness&                                   h,
            const failure_groups&                            groups,
            const ankerl::unordered_dense::set<std::string>& known) -> std::string {
    std::vector<gsl::not_null<const failure_groups::value_type*>> ordered;
    for (const auto& group : groups) { ordered.emplace_back(&group); }
    std::ranges::stable_sort(
        ordered, std::greater{}, [](const auto g) { return g->second.size(); });

    std::string out;
    for (const auto group : ordered) {
        const auto& [sig, items]{*group};
        fmt::format_to(std::back_inserter(out),
                       "#### {} x {}{}\n",
                       items.size(),
                       sig,
                       known.contains(sig) ? " (seen before)" : "");
        for (const auto& item : items | std::views::take(REPORTED_PER_GROUP)) {
            const auto path{item.check == oracle::LSP
                                ? h.cases_dir / fmt::format("{}.lsp", item.name)
                                : h.case_path(item.name)};
            fmt::format_to(std::back_inserter(out),
                           "    {} {}\n",
                           path.string(),
                           describe_exit(item.exit_code));
        }
    }
    return out;
}

auto read_known(const std::filesystem::path& file) -> ankerl::unordered_dense::set<std::string> {
    ankerl::unordered_dense::set<std::string> known;
    std::ifstream                             in{file, std::ios::binary};
    for (std::string line; std::getline(in, line);) {
        if (!line.empty()) { known.emplace(std::move(line)); }
    }
    return known;
}

auto add_known(const std::filesystem::path& file, const failure_groups& groups) -> void {
    auto          known{read_known(file)};
    std::ofstream out{file, std::ios::binary | std::ios::app};
    for (const auto& [sig, items] : groups) {
        // One that only says how it ended may be any crash at all, so it is never an old one
        if (!sig.ends_with(' ') && known.emplace(sig).second) { out << sig << '\n'; }
    }
}

auto corpus::add(fuzz_case program, usize novelty, bool save) -> void {
    auto spans{node_spans(program.source)};
    pool_.add(program.source, spans);
    if (save) {
        std::filesystem::create_directories(dir_);
        write_file(dir_ / fmt::format("{}.gh", content_name(program.source)), program.source);
    }
    entries_.emplace_back<corpus_entry>({std::move(program), std::move(spans), 0, novelty});
}

auto corpus::pick(std::mt19937_64& rng) -> corpus_entry& {
    std::vector<f64> weights;
    weights.reserve(entries_.size());
    for (const auto& entry : entries_) {
        const auto productive{1.0 + static_cast<f64>(std::min<usize>(entry.novelty, 64))};
        const auto small{1000.0 / (1000.0 + static_cast<f64>(entry.program.source.size()))};
        weights.emplace_back(productive * small / (1.0 + static_cast<f64>(entry.picked)));
    }
    auto& entry{entries_[std::discrete_distribution<usize>{weights.begin(), weights.end()}(rng)]};
    ++entry.picked;
    return entry;
}

auto corpus::mutant(std::mt19937_64& rng, std::string name) -> fuzz_case {
    const auto& parent{pick(rng)};
    std::string source{parent.program.source};
    const auto  edits{1UZ << fuzz::pick(rng, MAX_STACKED_EDITS_LOG2 + 1)};
    for (usize e{0}; e < edits; ++e) {
        if (fuzz::pick(rng, 2) == 0) {
            const auto spans{e == 0 ? parent.spans : node_spans(source)};
            source = mutate_syntax(source, spans, pool_, rng);
        } else {
            source = mutate(source, rng);
        }
        if (source.size() > MAX_MUTANT_LENGTH) { source.resize(MAX_MUTANT_LENGTH); }
    }
    if (fuzz::pick(rng, 4) == 0) { name += RELEASE_SUFFIX; }
    return {std::move(name), with_affordable_limits(source)};
}

auto run_campaign(const harness&                        h,
                  const std::vector<fuzz_case>&         programs,
                  corpus&                               evolving,
                  u64                                   seed,
                  std::chrono::steady_clock::time_point deadline) -> campaign_result {
    campaign_result result;
    coverage_map    map;
    bool            guided{false};

    const auto out_of_time{[&] { return std::chrono::steady_clock::now() >= deadline; }};
    const auto absorb{[&](const std::vector<fuzz_case>& batch, bool seeds) {
        auto runs{h.run_all(batch)};
        result.cases += batch.size();
        group_into(result.groups, failures_of(runs));
        for (usize i{0}; i < runs.size(); ++i) {
            auto& run{runs[i]};
            if (run.is_bug()) { continue; }
            usize novelty{0};
            for (const auto& cov : run.coverage) { novelty += map.merge(cov); }
            guided = guided || !run.coverage.empty();
            if (novelty > 0 || (seeds && !guided)) { evolving.add(batch[i], novelty, !seeds); }
            result.slowest.emplace_back(run.elapsed, batch[i].name);
        }
        std::ranges::sort(result.slowest, std::greater{});
        if (result.slowest.size() > SLOWEST_KEPT) { result.slowest.resize(SLOWEST_KEPT); }
    }};

    // Every seed once, so the corpus starts from what they reach
    for (usize i{0}; i < programs.size() && !out_of_time(); i += BATCH_SIZE) {
        const auto        end{std::min(programs.size(), i + BATCH_SIZE)};
        const std::vector batch(programs.begin() + static_cast<isize>(i),
                                programs.begin() + static_cast<isize>(end));
        absorb(batch, true);
    }
    if (evolving.size() == 0) {
        for (const auto& program : programs) { evolving.add(program, 0, false); }
    }

    std::mt19937_64 rng{seed};
    for (usize round{0}; !out_of_time() && evolving.size() > 0; ++round) {
        std::vector<fuzz_case> batch;
        for (usize i{0}; i < BATCH_SIZE; ++i) {
            batch.emplace_back(evolving.mutant(rng, fmt::format("s{}_r{}_{}", seed, round, i)));
        }
        absorb(batch, false);
    }

    result.corpus_size = evolving.size();
    result.edges       = map.edges_reached();
    return result;
}

} // namespace ghoti::tests::fuzz
