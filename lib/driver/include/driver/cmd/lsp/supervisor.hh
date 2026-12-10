#pragma once

#include <chrono>
#include <deque>
#include <filesystem>
#include <string>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "driver/clap/error.hh"
#include "driver/cmd/command.hh"
#include "driver/cmd/lsp/json.hh"

namespace ghoti::lsp {

// What the client told the server, kept to bring a restarted server back to where it was
class client_record {
  public:
    // A message from the client, before it's passed on
    auto client_sent(const json& message) -> void;
    // A message from the server, before it's passed on: a response settles its request
    auto server_sent(json_view message) -> void;

    // `initialize`, `initialized`, the settings and folder changes, and every open document
    [[nodiscard]] auto replay() const -> std::vector<json>;
    // The client's requests the server hasn't answered
    [[nodiscard]] auto pending() const -> std::vector<json>;
    // What a crash report holds: the last messages and every open document
    [[nodiscard]] auto report(stdx::option<u32> exit_code) const -> json;
    // Forgets the requests in flight, which the restarted server never saw
    auto forget_pending() -> void { pending_.clear(); }

    // The id the replayed `initialize` goes under, whose response the client never asked for
    static constexpr std::string_view REPLAYED_INITIALIZE{"ghoti/supervisor/initialize"};

  private:
    struct document {
        i64         version;
        std::string text;
    };

  private:
    stdx::option<json>                                  initialize_;
    bool                                                initialized_{false};
    std::vector<json>                                   notifications_;
    ankerl::unordered_dense::map<std::string, document> documents_;
    std::vector<std::string>                            document_order_;
    std::vector<json>                                   pending_;
    std::deque<json>                                    recent_;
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
