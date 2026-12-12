#include "helpers/fuzz_lsp.hh"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "helpers/fuzz.hh"
#include "helpers/fuzz_syntax.hh"
#include "support/string_utils.hh"
#include "support/test.hh"

namespace ghoti::tests::fuzz {

namespace {

constexpr usize MIN_STEPS{5};
constexpr usize MAX_EXTRA_STEPS{40};
// How far past the text a deliberately bad position reaches
constexpr usize STRAY_LINES{3};
constexpr usize STRAY_COLUMNS{200};

constexpr std::array REQUESTS{
    "textDocument/hover",
    "textDocument/definition",
    "textDocument/references",
    "textDocument/completion",
    "textDocument/rename",
    "textDocument/codeAction",
    "textDocument/formatting",
    "textDocument/documentSymbol",
    "workspace/symbol",
    "textDocument/signatureHelp",
};

// Small insertions that break or close syntax mid-edit, like typing does
constexpr std::array TYPED{
    "",
    "\n",
    "{",
    "}",
    "(",
    ")",
    "fn",
    ";",
    ".",
    "\"",
    "//",
    "const x = ",
    "@",
    "&mut ",
};

constexpr std::array NEW_NAMES{"y", "", "1x", "fn", "@\"a b\"", "été", "self"};

constexpr std::array DEBOUNCES{"0", "1", "5"};

[[nodiscard]] auto pick(std::mt19937_64& rng, usize count) -> usize {
    return std::uniform_int_distribution<usize>{0, count - 1}(rng);
}

// Edits that split a character leave invalid UTF-8, which JSON can't carry, so it's replaced
[[nodiscard]] auto frame(const lsp::json& message) -> std::string {
    const auto body{message.dump()};
    return fmt::format("Content-Length: {}\r\n\r\n{}", body.size(), body);
}

class session {
  public:
    session(std::string text, std::string uri, const fragment_pool& pool, std::mt19937_64& rng)
        : text_{std::move(text)}, uri_{std::move(uri)}, pool_{pool}, rng_{rng} {}

    [[nodiscard]] auto script() -> std::string {
        request(
            "initialize",
            {{"processId", nullptr}, {"rootUri", nullptr}, {"capabilities", lsp::json::object()}});
        notify("initialized", lsp::json::object());
        open();

        const auto steps{MIN_STEPS + pick(rng_, MAX_EXTRA_STEPS)};
        for (usize s{0}; s < steps; ++s) { step(); }

        request("shutdown", nullptr);
        notify("exit", nullptr);
        return out_;
    }

  private:
    auto step() -> void {
        switch (pick(rng_, 14)) {
        case 0:
        case 1:
        case 2:
        case 3:  edit(); break;
        case 4:  replace_all(); break;
        case 5:
        case 6:
        case 7:
        case 8:
        case 9:  ask(uri_); break;
        case 10: cancel(); break;
        case 11:
            notify("textDocument/didClose", {{"textDocument", {{"uri", uri_}}}});
            open();
            break;
        case 12: ask("file:///nowhere/missing.gh"); break;
        default: request("ghoti/unknownMethod", lsp::json::object()); break;
        }
    }

    auto open() -> void {
        notify(
            "textDocument/didOpen",
            {{"textDocument",
              {{"uri", uri_}, {"languageId", "ghoti"}, {"version", ++version_}, {"text", text_}}}});
    }

    // A position in the text, or now and then one past its end
    [[nodiscard]] auto position() -> std::pair<usize, usize> {
        if (pick(rng_, 5) == 0) {
            return {pick(rng_, line_count() + STRAY_LINES), pick(rng_, STRAY_COLUMNS)};
        }
        return position_of(text_.empty() ? 0 : pick(rng_, text_.size() + 1));
    }

    [[nodiscard]] auto line_count() const -> usize {
        return static_cast<usize>(std::ranges::count(text_, '\n')) + 1;
    }

    [[nodiscard]] auto position_of(usize offset) const -> std::pair<usize, usize> {
        usize line{0};
        usize start{0};
        for (usize i{0}; i < offset && i < text_.size(); ++i) {
            if (text_[i] == '\n') {
                ++line;
                start = i + 1;
            }
        }
        return {line, offset - start};
    }

    [[nodiscard]] auto offset_of(std::pair<usize, usize> at) const -> usize {
        usize line{0};
        usize offset{0};
        while (line < at.first && offset < text_.size()) {
            if (text_[offset++] == '\n') { ++line; }
        }
        const auto end{text_.find('\n', offset)};
        const auto line_end{end == std::string::npos ? text_.size() : end};
        return std::min(offset + at.second, line_end);
    }

    [[nodiscard]] static auto json_position(std::pair<usize, usize> at) -> lsp::json {
        return {{"line", at.first}, {"character", at.second}};
    }

    [[nodiscard]] auto insertion() -> std::string {
        if (pick(rng_, 2) == 0) { return TYPED[pick(rng_, TYPED.size())]; }
        const auto kind{static_cast<fragment_kind>(pick(rng_, 3))};
        const auto fragment{pool_.pick(kind, stdx::none, rng_)};
        return fragment ? std::string{*fragment} : std::string{};
    }

    // One to three incremental changes, applied to the local copy of the text in order
    auto edit() -> void {
        auto       changes = lsp::json::array();
        const auto count{1 + pick(rng_, 3)};
        for (usize c{0}; c < count; ++c) {
            auto start{position()};
            auto end{pick(rng_, 3) == 0 ? position() : start};
            if (end < start && pick(rng_, 4) != 0) { std::swap(start, end); }
            const auto with{insertion()};
            changes.push_back(
                {{"range", {{"start", json_position(start)}, {"end", json_position(end)}}},
                 {"text", with}});

            const auto from{offset_of(start)};
            const auto to{std::max(from, offset_of(end))};
            text_.replace(from, to - from, with);
        }
        notify("textDocument/didChange",
               {{"textDocument", {{"uri", uri_}, {"version", ++version_}}},
                {"contentChanges", changes}});
    }

    auto replace_all() -> void {
        text_ = mutate(text_, rng_);
        notify("textDocument/didChange",
               {{"textDocument", {{"uri", uri_}, {"version", ++version_}}},
                {"contentChanges", lsp::json::array({{{"text", text_}}})}});
    }

    auto ask(const std::string& uri) -> void {
        const std::string_view method{REQUESTS[pick(rng_, REQUESTS.size())]};
        lsp::json params{{"textDocument", {{"uri", uri}}}, {"position", json_position(position())}};
        if (method == "workspace/symbol") {
            params = {{"query",
                       stdx::string::substr(text_, pick(rng_, text_.size() + 1), pick(rng_, 4))}};
        } else if (method == "textDocument/references") {
            params.set("context", {{"includeDeclaration", pick(rng_, 2) == 0}});
        } else if (method == "textDocument/rename") {
            params.set("newName", NEW_NAMES[pick(rng_, NEW_NAMES.size())]);
        } else if (method == "textDocument/codeAction") {
            params.set("range",
                       {{"start", json_position(position())}, {"end", json_position(position())}});
            params.set("context", {{"diagnostics", lsp::json::array()}});
        } else if (method == "textDocument/formatting") {
            params.set("options", {{"tabSize", 4}, {"insertSpaces", true}});
        }
        request(method, std::move(params));
    }

    // A recent request, or an id no request had
    auto cancel() -> void {
        const auto id{next_id_ > 1 && pick(rng_, 4) != 0 ? 1 + pick(rng_, next_id_ - 1) : 100'000};
        notify("$/cancelRequest", {{"id", id}});
    }

    auto request(std::string_view method, lsp::json params) -> void {
        out_ += frame({{"jsonrpc", "2.0"},
                       {"id", next_id_++},
                       {"method", method},
                       {"params", std::move(params)}});
    }

    auto notify(std::string_view method, lsp::json params) -> void {
        out_ += frame({{"jsonrpc", "2.0"}, {"method", method}, {"params", std::move(params)}});
    }

  private:
    std::string          text_;
    std::string          uri_;
    const fragment_pool& pool_;
    std::mt19937_64&     rng_;
    std::string          out_;
    usize                version_{0};
    usize                next_id_{1};
};

auto try_remove(const std::filesystem::path& path) -> void {
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

// A framed message's JSON body, which isn't an object when the message isn't whole
[[nodiscard]] auto body_of(std::string_view message) -> lsp::json {
    const auto start{message.find("\r\n\r\n")};
    if (start == std::string_view::npos) { return nullptr; }
    return lsp::json::parse(stdx::string::substr(message, start + 4)).value_or(nullptr);
}

// The JSON pointer to where the whole document text sits in a didOpen/didChange message
[[nodiscard]] auto text_slot(lsp::json_view json) -> stdx::option<std::string_view> {
    const auto method{json.member("method")};
    const auto params{json.member("params")};
    if (method == "textDocument/didOpen" && params["textDocument"]["text"].is_string()) {
        return "/params/textDocument/text";
    }
    const auto changes{params["contentChanges"]};
    if (method == "textDocument/didChange" && changes.is_array() && changes.size() == 1 &&
        !changes[0].contains("range") && changes[0]["text"].is_string()) {
        return "/params/contentChanges/0/text";
    }
    return stdx::none;
}

} // namespace

auto lsp_script(std::string_view     program,
                std::string_view     uri,
                const fragment_pool& pool,
                std::mt19937_64&     rng) -> std::string {
    return session{std::string{program}, std::string{uri}, pool, rng}.script();
}

auto split_session(std::string_view script) -> std::vector<std::string> {
    constexpr std::string_view HEADER{"Content-Length: "};
    std::vector<std::string>   messages;
    usize                      at{0};
    while (at < script.size()) {
        const auto header{script.find(HEADER, at)};
        const auto body{script.find("\r\n\r\n", at)};
        if (header != at || body == std::string_view::npos) { break; }
        const auto digits{
            stdx::string::substr(script, at + HEADER.size(), body - at - HEADER.size())};
        const auto length{UNWRAP(string_utils::parse_int<usize>(digits))};
        const auto end{std::min(script.size(), body + 4 + length)};
        messages.emplace_back(stdx::string::substr(script, at, end - at));
        at = end;
    }

    // Whatever doesn't parse as frames stays as one last unit, so nothing is lost
    if (at < script.size()) { messages.emplace_back(stdx::string::substr(script, at)); }
    return messages;
}

auto without_one_change(std::string_view message) -> std::vector<std::string> {
    const auto json = body_of(message);
    if (json.member("method") != "textDocument/didChange") { return {}; }
    const auto changes{json["params"]["contentChanges"]};
    if (!changes.is_array() || changes.size() < 2) { return {}; }

    std::vector<std::string> candidates;
    for (usize drop{0}; drop < changes.size(); ++drop) {
        auto fewer = json;
        fewer.erase_at(fmt::format("/params/contentChanges/{}", drop));
        candidates.emplace_back(frame(fewer));
    }
    return candidates;
}

auto document_text(std::string_view message) -> stdx::option<std::string> {
    const auto json = body_of(message);
    const auto slot{text_slot(json)};
    if (!slot) { return stdx::none; }
    return json.at_pointer_opt(*slot).value_or(lsp::json_view{}).get_as_opt<std::string>();
}

auto with_document_text(std::string_view message, std::string_view text) -> std::string {
    auto       json = body_of(message);
    const auto slot{text_slot(json)};
    if (!slot) { return std::string{message}; }
    if (!json.set_at(*slot, std::string{text})) { return std::string{message}; }
    return frame(json);
}

auto session_uri(const harness& h, std::string_view name) -> std::string {
    const auto path{(h.work_dir / fmt::format("{}.gh", name)).generic_string()};
    return path.starts_with('/') ? fmt::format("file://{}", path) : fmt::format("file:///{}", path);
}

auto run_lsp(const harness& h, std::string_view name, std::string_view script) -> outcome {
    // What the server logs when an incremental analysis answers differently from a fresh one
    constexpr std::string_view INCREMENTAL_DIFFERS{"incremental analysis differs from a fresh one"};
    const auto                 script_path{h.work_dir / fmt::format("{}.lsp", name)};
    {
        std::ofstream out{script_path, std::ios::binary};
        out << script;
    }

    const auto debounce{DEBOUNCES[std::hash<std::string_view>{}(name) % DEBOUNCES.size()]};
    // Each analysis is checked against one from nothing, which says where its answers differ
    auto run{h.run_command(name,
                           {"lsp", "--debounce-ms", debounce},
                           script_path,
                           stdx::none,
                           {{"GHOTI_LSP_VERIFY_INCREMENTAL", "1"}})};
    run.check   = oracle::LSP;
    run.flagged = run.flagged || run.output.contains(INCREMENTAL_DIFFERS);
    if (is_compiler_bug(run)) {
        std::error_code ec;
        std::filesystem::rename(script_path, h.cases_dir / fmt::format("{}.lsp", name), ec);
        std::ofstream log{h.cases_dir / fmt::format("{}.log", name), std::ios::binary};
        log << run.output;
    } else {
        try_remove(script_path);
    }
    return run;
}

} // namespace ghoti::tests::fuzz
