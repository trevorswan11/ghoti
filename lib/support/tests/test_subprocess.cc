#include <fstream>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "ghoti/config.h"
#include "support/string_utils.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("piped_process round-trips stdin to stdout through a real child process") {
    // `sort` reads every line from stdin and writes them back sorted once stdin closes
    piped_process proc{mock_argv{"sort"}};
    REQUIRE(proc.is_running());

    proc.stdin_stream() << "banana\napple\ncherry\n";
    CHECK(UNWRAP(proc.close_stdin_and_wait()) == 0);

    std::string line;
    std::getline(proc.stdout_stream(), line);
    string_utils::strip_trailing_cr(line);
    CHECK(line == "apple");
    std::getline(proc.stdout_stream(), line);
    string_utils::strip_trailing_cr(line);
    CHECK(line == "banana");
    std::getline(proc.stdout_stream(), line);
    string_utils::strip_trailing_cr(line);
    CHECK(line == "cherry");
}

TEST_CASE("Windows argument quoting") {
    CHECK(quote_arg_windows("plain") == "plain");
    CHECK(quote_arg_windows("has space") == R"("has space")");
    CHECK(quote_arg_windows(R"(say "hi")") == R"("say \"hi\"")");
    CHECK(quote_arg_windows(R"(C:\Users\Jane Doe\out.exe)") == R"("C:\Users\Jane Doe\out.exe")");
    CHECK(quote_arg_windows(R"(trailing\)") == R"(trailing\)");
    CHECK(quote_arg_windows(R"(trailing\ with space)") == R"("trailing\ with space")");
    CHECK(quote_arg_windows("") == R"("")");
}

TEST_CASE("spawn_child kills a child that keeps running past its timeout") {
    using namespace std::chrono_literals;
#if GHOTI_WINDOWS
    const mock_argv busy{"powershell", "-NoProfile", "-Command", "while ($true) {}"};
#else
    const mock_argv busy{"sh", "-c", "while :; do :; done"};
#endif
    CHECK(spawn_child(busy, 500ms) == spawn_child_timeout_exit_code);
}

TEST_CASE("spawn_child_logged writes the child's stdout and stderr to its log") {
#if GHOTI_WINDOWS
    const mock_argv noisy{"cmd", "/c", "echo out& echo err 1>&2& exit 3"};
#else
    const mock_argv noisy{"sh", "-c", "echo out; echo err >&2; exit 3"};
#endif
    const tempfile log{"spawn_child_logged"};
    CHECK(spawn_child_logged(noisy, log) == 3U);

    std::ifstream     in{log.path};
    const std::string text{string_utils::read_stream(in)};
    CHECK(text.contains("out"));
    CHECK(text.contains("err"));
}

TEST_CASE("spawn_child_logged gives the child its own stdin file and variables") {
#if GHOTI_WINDOWS
    const mock_argv echo{"cmd", "/c", "more & echo var=%GHOTI_CHILD_VAR%"};
#else
    const mock_argv echo{"sh", "-c", "cat; echo var=$GHOTI_CHILD_VAR"};
#endif
    const tempfile input{"spawn_child_stdin"};
    {
        std::ofstream out{input.path};
        out << "from stdin\n";
    }
    const tempfile    log{"spawn_child_setup"};
    const child_setup setup{.stdin_file = input.path, .env = {{"GHOTI_CHILD_VAR", "set"}}};
    CHECK(spawn_child_logged(echo, log, std::chrono::seconds{30}, setup) == 0U);

    std::ifstream     in{log.path};
    const std::string text{string_utils::read_stream(in)};
    CHECK(text.contains("from stdin"));
    CHECK(text.contains("var=set"));
}

#if GHOTI_WINDOWS
TEST_CASE("spawn_child gives an idle child more than its timeout on Windows") {
    using namespace std::chrono_literals;
    // `ping` waits about a second between its two echoes, using almost no CPU
    const mock_argv idle{"ping", "-n", "2", "127.0.0.1"};
    CHECK(spawn_child(idle, 300ms) == 0);
}
#endif

} // namespace ghoti::tests
