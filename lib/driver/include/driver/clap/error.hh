#pragma once

#include <ostream>
#include <string>

#include <stdx/result.hh>
#include <stdx/types.hh>

namespace ghoti::clap {

enum class error : u64 {
    INVALID_OPTIMIZATION = 10,
    MISSING_SUBCOMMAND,
    MISSING_INPUT_FILE,
    FILE_NOT_FOUND,
    COMPILATION_FAILED,
    STDIN_LOAD_FAILED,
    INVALID_MODULE_SPEC,
    CONFLICTING_OPTIONS,
    UNEXPECTED_ERROR,
    FORMATTING_FAILED,
    IO_ERROR,
    INVALID_WARNING,
    INVALID_TARGET,
    UNKNOWN_ENV_NAME,
    UNSUPPORTED_INPUT,
    TRANSLATION_FAILED,
    INVALID_MANIFEST,
    SCRIPT_FAILED,
    C_SOURCE_FAILED,
    INVALID_COMPTIME_SEED,
    INVALID_LAYOUT_SEED,
};

[[nodiscard]] auto fatal(std::ostream& os, std::string message, error code) -> stdx::err<error>;

auto warning(std::ostream& os, std::string message) -> void;

auto information(std::ostream& os, std::string message) -> void;

} // namespace ghoti::clap
