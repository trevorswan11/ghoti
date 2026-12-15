#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "translate_c/model.hh"

namespace ghoti::translate_c {

// How a C header is read: as clang would compile it for `triple`
struct read_options {
    std::filesystem::path header;
    // The target the header is read for, the host's when empty
    std::string triple{};
    // `-I` directories, searched before the system's
    std::vector<std::string> include_dirs{};
    // `-isystem` directories, searched after `include_dirs` and before the ones found for the host
    std::vector<std::string> system_include_dirs{};
    // `-D name` or `-D name=value`, and `-U name`
    std::vector<std::string> defines{};
    std::vector<std::string> undefines{};
    // `-include` files, read before the header
    std::vector<std::string> forced_includes{};
    // The C standard, as `-std=` takes it
    std::string standard{"gnu17"};
    // Clang's own headers, `stddef.h` and the rest, none to read without them
    stdx::option<std::filesystem::path> builtin_include_dir{};
    // Whether the host's C library and SDK headers are looked for
    bool host_system_includes{true};
    // Arguments handed to clang as they are, after every other
    std::vector<std::string> extra_args{};
    lower_options            lowering{};
};

enum class severity : u8 {
    NOTE,
    WARNING,
    ERROR,
};

// Something clang said about the header, at a 0-based line and column when it names a place
struct read_diagnostic {
    severity    level;
    std::string message;
    std::string path{};
    usize       line{0};
    usize       column{0};
};

struct read_result {
    // What the header declares, empty when it could not be read
    module_t                     translated{};
    std::vector<read_diagnostic> diagnostics{};
    // Whether clang could not read the header, so nothing can be translated from it
    bool failed{false};
    // The system include directories that were given or found, in the order they are searched
    std::vector<std::string> searched{};
    // Every file that was read: the header and whatever it includes, a system's too
    std::vector<std::string> included{};
};

// The file `#include "written"` names from a file in `from`, ignoring `options.header`
[[nodiscard]] auto find_header(const std::filesystem::path& written,
                               const std::filesystem::path& from,
                               const read_options& options) -> stdx::option<std::filesystem::path>;

// Reads `options.header` as C
[[nodiscard]] auto read(const read_options& options) -> read_result;

// How a C source is compiled into what links with the program
struct compile_options {
    // Clang's `-O` level: `0`, `1`, `2`, `3`, `s` or `z`
    std::string level{"0"};
    // Bitcode for link-time optimization, in place of an object
    bool bitcode{false};
    // Debug info in the target's format, DWARF or CodeView
    bool debug_info{false};
};

// Compiles the C source `options.header` names into the object at `object`. Nothing is
// translated. LLVM's targets are registered by whoever calls this
[[nodiscard]] auto compile(const read_options&          options,
                           const std::filesystem::path& object,
                           const compile_options&       how) -> read_result;

} // namespace ghoti::translate_c
