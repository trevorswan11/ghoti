#include "driver/launch.hh"

#include <cstdlib>
#include <exception>
#include <iostream>

#include <fmt/format.h>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "driver/clap/error.hh"
#include "driver/clap/parser.hh"
#include "driver/cmd/command.hh"
#include "support/env.hh"

namespace ghoti::driver {

namespace {

// The commands that run once and hold no thread or session open when they return
[[nodiscard]] auto is_one_shot(cmd::command_kind kind) noexcept -> bool {
    using enum cmd::command_kind;
    switch (kind) {
    case BUILD_EXE:
    case BUILD_LIB:
    case BUILD_OBJ:
    case RUN:
    case TEST:
    case FORMAT:
    case ANALYZE:
    case TARGETS:
    case ENV:
    case TRANSLATE_C:
    case PACKAGE:
    case NEW:
    case ADD:         return true;
    case SHELL:
    case LSP_SERVER:  return false;
    }
    return false;
}

} // namespace

auto launch(i32 argc, char** argv, teardown mode) -> i32 {
    clap::parser parser{argc, argv};

    const auto command{parser.parse().transform_error([](auto e) { return static_cast<i32>(e); })};
    if (command) {
        const bool skips{mode == teardown::SKIP && is_one_shot((*command)->get_kind())};
        if (skips) { skip_teardown(); }
        // Last line of defense against an unguarded throw surfacing as an abrupt process abort.
        try {
            const auto exec_res{(*command)->execute()};
            const auto code{exec_res ? 0 : static_cast<i32>(exec_res.error())};
            if (skips) {
                // Statics still run their destructors, which is where temporary files are removed
                std::cout.flush();
                std::cerr.flush();
                std::exit(code);
            }
            return code;
        } catch (const std::exception& ex) {
            return static_cast<i32>(clap::fatal(std::cerr,
                                                fmt::format("unexpected error: {}", ex.what()),
                                                clap::error::UNEXPECTED_ERROR)
                                        .error());
        }
    }
    return command.error();
}

} // namespace ghoti::driver
