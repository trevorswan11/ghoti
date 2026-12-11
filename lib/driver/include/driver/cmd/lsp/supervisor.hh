#pragma once

#include <deque>
#include <mutex>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "driver/clap/error.hh"
#include "driver/cmd/command.hh"
#include "driver/cmd/lsp/json.hh"

namespace ghoti::lsp {

// Extracts a server message's `id` (if present) without full parsing, relying on sorted keys
[[nodiscard]] auto server_head(std::string_view body) -> stdx::option<json>;
// Scans client message text for method, `uri`, and `version` via `parse_client_head` unparsed
[[nodiscard]] auto client_head(std::string_view body) -> stdx::option<json>;

// What the client told the server, kept as the frames it came in to bring a restarted server back
// to where it was
class client_record {
  public:
    // A message from the client as it came, `head` its fields `json::parse_client_head` reads
    auto client_sent(std::string frame, json_view head) -> void;
    // A message from the server, read as far as its top-level fields
    auto server_sent(json_view head) -> void;

    // `initialize`, `initialized`, settings/folder changes, and open docs' opens and edits since
    [[nodiscard]] auto replay() const -> std::vector<std::string>;
    // The client's requests the server hasn't answered, as their heads
    [[nodiscard]] auto pending() const -> std::vector<json>;
    // What a crash report holds: the last messages and every open document's text
    [[nodiscard]] auto report(stdx::option<u32> exit_code) const -> json;
    // Forgets the requests in flight, which the restarted server never saw
    auto forget_pending() -> void;

    // The id the replayed `initialize` goes under, whose response the client never asked for
    static constexpr std::string_view REPLAYED_INITIALIZE{"ghoti/supervisor/initialize"};

  private:
    // A document's `didOpen` and every `didChange` after it
    struct document {
        std::vector<std::string> frames;
    };
    struct document_text {
        i64         version;
        std::string text;
    };

  private:
    // The text the frames of `doc` leave it with
    [[nodiscard]] static auto current(const document& doc) -> document_text;
    // Folds the changes of `doc` into one opening, once enough of them have piled up
    static auto compact(document& doc) -> void;

  private:
    stdx::option<std::string>                           initialize_;
    bool                                                initialized_{false};
    std::vector<std::string>                            notifications_;
    ankerl::unordered_dense::map<std::string, document> documents_;
    std::vector<std::string>                            document_order_;
    // Guarded on its own, so the server's responses settle requests while a large frame is sent
    mutable std::mutex      pending_mutex_;
    std::vector<json>       pending_;
    std::deque<std::string> recent_;
};

} // namespace ghoti::lsp

namespace ghoti::cmd {

// `ghoti lsp`: runs the server as a child, restarting it with the client's state when it crashes
class lsp_supervisor : public command {
  public:
    static constexpr auto KIND{command_kind::LSP_SERVER};

    // `server_args` are `ghoti lsp`'s own arguments, which the child gets too
    lsp_supervisor(std::ostream& error_stream, std::vector<std::string> server_args) noexcept
        : command{error_stream}, server_args_{std::move(server_args)} {}

    [[nodiscard]] auto execute() -> stdx::result<void, clap::error> override;
    [[nodiscard]] auto get_kind() const noexcept -> command_kind override { return KIND; }

  private:
    std::vector<std::string> server_args_;
};

} // namespace ghoti::cmd
