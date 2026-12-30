#include "driver/package/script.hh"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <iterator>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "ast/ast.hh"
#include "ast/id.hh"
#include "ast/primitive.hh"
#include "ast/statement.hh"
#include "codegen/target.hh"
#include "data_file.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/build/executable.hh"
#include "driver/cmd/build/options.hh"
#include "driver/package/graph.hh"
#include "driver/package/manifest.hh"
#include "module/file_loader.hh"
#include "module/module.hh"
#include "module/sema/error.hh"
#include "module/stdlib.hh"
#include "support/env.hh"
#include "support/file_cache.hh"
#include "support/string_utils.hh"
#include "support/subprocess.hh"
#include "target/triple.hh"

namespace ghoti::package {

namespace {

constexpr data_kind        OUTPUT{.name    = "output",
                                  .type    = "build.ScriptOutput",
                                  .file    = "A script's output",
                                  .subject = "The output",
                                  .failure = clap::error::SCRIPT_FAILED};
constexpr std::string_view GHOTI_EXTENSION{".gh"};

// Every ghoti file the script at `root` is made of, found by following its file imports
[[nodiscard]] auto sources_of(const std::filesystem::path& root)
    -> std::vector<std::filesystem::path> {
    mod::file_loader                   loader;
    mod::module_manager                manager{loader};
    std::vector<std::filesystem::path> found;
    std::vector<std::filesystem::path> pending{root};
    while (!pending.empty()) {
        const auto next{std::move(pending.back())};
        pending.pop_back();
        const auto loaded{manager.try_get_file_module(next)};
        if (!loaded || std::ranges::contains(found, (*loaded)->path)) { continue; }
        const auto& module{**loaded};
        found.emplace_back(module.path);
        for (const auto id : module.ast.nodes_of<ast::import_stmt>()) {
            const auto& import{module.ast.get_as<ast::import_stmt>(id)};
            const auto  file{module.ast.get_as_opt<ast::string_expr>(ast::node_id{import.payload})};
            if (file && !import.is_c_header) {
                pending.emplace_back(module.parent_path / file->value);
            }
        }
    }
    return found;
}

// Whether `name` can be imported as a module, as a generated file's name has to be
[[nodiscard]] auto is_module_name(std::string_view name) -> bool {
    const auto letter{[](char c) { return std::isalpha(static_cast<u8>(c)) != 0 || c == '_'; }};
    return !name.empty() && letter(name.front()) && std::ranges::all_of(name, [&](char c) {
        return letter(c) || std::isdigit(static_cast<u8>(c)) != 0;
    });
}

// The last line of `text` that isn't blank, and everything before it
[[nodiscard]] auto last_line(std::string_view text)
    -> std::pair<std::string_view, std::string_view> {
    const auto end{text.find_last_not_of(" \t\r\n")};
    if (end == std::string_view::npos) { return {}; }
    const auto kept{text.substr(0, end + 1)};
    const auto start{kept.find_last_of('\n')};
    if (start == std::string_view::npos) { return {kept, {}}; }
    return {kept.substr(start + 1), kept.substr(0, start + 1)};
}

// Runs one package's script, or reads what it answered the last time nothing it reads changed
class runner {
  public:
    runner(const node& package, const script_options& options, std::ostream& error_stream)
        : package_{package}, script_{*package.declared.build_script}, options_{options},
          error_stream_{error_stream},
          triple_{options.triple.empty() ? target::host_triple() : options.triple} {
        // One folder per way of running it, so two targets or profiles never share an answer
        string_utils::digest key;
        key.add(package.declared.path.generic_string()).add(triple_).add(options.profile);
        for (const auto& feature : package.features) { key.add(feature); }
        for (const auto& name : script_.env) {
            key.add(name).add(get_env(name).value_or(std::string_view{}));
        }
        key.add(file_cache::stamp_line(self_exe_path()));
        folder_ = options.cache_dir / "script" /
                  fmt::format("{}-{:016x}", package.declared.name, key.value());
    }

    // What the script answered, none when it has no current answer and isn't to be run
    [[nodiscard]] auto answer() -> stdx::result<stdx::option<script_output>, clap::error> {
        const auto answered{folder_ / "output.gh"};
        // An answer whose generated files are gone is no answer, so nothing is said about it
        const auto reuse{[&] -> stdx::option<script_output> {
            if (!file_cache::is_current(answered)) { return stdx::none; }
            std::ostringstream unsaid;
            auto               read{decoded(answered, unsaid)};
            if (!read) { return stdx::none; }
            file_cache::mark_used(answered);
            return std::move(*read);
        }};
        if (auto kept{reuse()}) { return kept; }
        if (!options_.run) { return stdx::none; }

        std::error_code ec;
        std::filesystem::create_directories(out_dir(), ec);
        if (!file_cache::prepare_local_dir(options_.cache_dir) || ec) {
            return refuse(fmt::format("the cache folder '{}' can't be written",
                                      options_.cache_dir.generic_string()));
        }
        // Another build of the package may be running the same script
        const file_cache::build_lock running{answered};
        if (auto kept{reuse()}) { return kept; }

        const auto printed{TRY(run())};
        const auto [literal, said]{last_line(printed)};
        // Whatever it printed ahead of its answer is the script talking to whoever builds
        if (!said.empty()) { error_stream_ << said; }
        if (literal.empty()) {
            return refuse("it printed nothing, where it ends by calling 'script.emit'");
        }

        auto sources{sources_of(script_.root)};
        sources.insert(sources.end(), script_.inputs.begin(), script_.inputs.end());
        sources.emplace_back(package_.declared.path);
        const auto text{fmt::format(
            "import build;\n\npub const {}: {} = {};\n", OUTPUT.name, OUTPUT.type, literal)};
        if (!file_cache::store_text(text, answered, sources)) {
            return refuse(
                fmt::format("its output can't be written to '{}'", answered.generic_string()));
        }
        auto read{decoded(answered, error_stream_)};
        if (!read) {
            return refuse(fmt::format("what it printed is not a '{}', and is kept in '{}'",
                                      OUTPUT.type,
                                      answered.generic_string()));
        }
        return stdx::option<script_output>{std::move(*read)};
    }

  private:
    [[nodiscard]] auto refuse(std::string_view why) const -> stdx::err<clap::error> {
        return clap::fatal(
            error_stream_,
            fmt::format("The build script of package '{}' failed: {}", package_.declared.name, why),
            clap::error::SCRIPT_FAILED);
    }

    // The folder the script writes what it generates into
    [[nodiscard]] auto out_dir() const -> std::filesystem::path { return folder_ / "out"; }

    // Builds the script for this machine and runs it, answering with what it printed
    [[nodiscard]] auto run() const -> stdx::result<std::string, clap::error> {
        const auto helper{mod::find_lib_path("build/script.gh")};
        if (!helper) { return refuse("the 'script' module that ships with ghoti can't be found"); }
        const auto exe{folder_ / fmt::format("script{}",
                                             codegen::get_default_output_extension(
                                                 codegen::output_type::EXECUTABLE))};

        cmd::build::raw_options raw{};
        raw.input     = script_.root.string();
        raw.output    = exe.string();
        raw.cache_dir = options_.cache_dir.string();
        raw.module_raw_args.emplace_back(fmt::format("{},{}", SCRIPT_MODULE, helper->string()));
        // Its files are the package's and read its features, though nothing of it is built yet
        mod::package_scope scope{
            package_.declared.name, package_.declared.root, {}, package_.features, {}};
        for (const auto& each : package_.declared.features) {
            scope.declared_features.emplace_back(each.name);
        }
        scope.no_root_file = "A build script runs before its package is built, so it can't import "
                             "the package";
        // One script may serve several packages from outside of them
        scope.folders.emplace_back(script_.root.parent_path());
        raw.packages.emplace_back(std::move(scope));
        auto           built{TRY(cmd::build::options::process_raw(
            raw, codegen::output_type::EXECUTABLE, error_stream_))};
        cmd::build_exe compile{std::move(built), error_stream_};
        TRY(compile.execute());

        std::vector<std::string> args{exe.string(),
                                      triple_,
                                      out_dir().string(),
                                      package_.declared.root.string(),
                                      options_.profile};
        args.insert(args.end(), package_.features.begin(), package_.features.end());
        piped_process child{mock_argv{std::move(args)}};
        // Both pipes are read at once, or a script filling one blocks while this waits on the other
        std::string warned;
        std::string printed;
        {
            const std::jthread drain{
                [&] { warned.assign(string_utils::read_stream(child.stderr_stream())); }};
            printed.assign(string_utils::read_stream(child.stdout_stream()));
        }
        const auto code{child.close_stdin_and_wait()};
        // Its stderr is the script talking to whoever builds, whether or not it failed
        error_stream_ << warned;
        if (!code) { return refuse("it could not be run"); }
        if (*code != 0) { return refuse(fmt::format("it exited with {}", *code)); }
        return printed;
    }

    // A path the script writes from its output folder
    [[nodiscard]] auto rooted(const std::string& written) const -> std::filesystem::path {
        const std::filesystem::path path{written};
        return (path.is_absolute() ? path : out_dir() / path).lexically_normal();
    }

    // Reads the answer kept at `answered`, saying what is wrong with it to `said`
    [[nodiscard]] auto decoded(const std::filesystem::path& answered, std::ostream& said) const
        -> stdx::result<script_output, clap::error> {
        data_file file{OUTPUT, said};
        TRY(file.read(answered));

        script_output        out;
        std::vector<problem> problems;
        TRY(file.evaluate([&](const value& output) {
            usize index{0};
            out.out_dir = out_dir();
            for (const auto& written : output.texts_of("generated")) {
                const auto      path{rooted(written)};
                const auto      at{where("generated", index++)};
                std::error_code ec;
                if (path.extension() != GHOTI_EXTENSION || !is_module_name(path.stem().string())) {
                    problems.emplace_back(sema::error::INVALID_MANIFEST,
                                          "A generated file is ghoti source the package imports "
                                          "by its name",
                                          at);
                } else if (path.stem().string() == mod::PACKAGE_IMPORT) {
                    problems.emplace_back(
                        sema::error::INVALID_MANIFEST,
                        fmt::format("'import {0};' is the package itself, so a generated file "
                                    "can't be named '{0}'",
                                    mod::PACKAGE_IMPORT),
                        at);
                } else if (!std::filesystem::is_regular_file(path, ec)) {
                    problems.emplace_back(
                        sema::error::INVALID_MANIFEST,
                        fmt::format("The script didn't write '{}'", path.generic_string()),
                        at);
                } else {
                    out.generated.emplace_back(path);
                }
            }
            out.features = output.texts_of("features");
            if (const auto c{output.field("c")}) {
                for (const auto& dir : c->texts_of("include_dirs")) {
                    out.include_dirs.emplace_back(rooted(dir).string());
                }
                out.defines = c->texts_of("defines");
                for (const auto& source : c->texts_of("sources")) {
                    out.c_sources.emplace_back(rooted(source));
                }
                out.c_flags = c->texts_of("flags");
            }
            if (const auto link{output.field("link")}) {
                out.libraries = link->texts_of("libraries");
                for (const auto& dir : link->texts_of("search_dirs")) {
                    out.search_dirs.emplace_back(rooted(dir));
                }
                for (const auto& input : link->texts_of("inputs")) {
                    out.inputs.emplace_back(rooted(input));
                }
                if (const auto runtime{link->field("c_runtime")}) {
                    out.c_runtime = std::string{runtime->enumerator()};
                }
                if (const auto mingw{link->field("mingw_dir")}) {
                    if (const auto held{mingw->some()}) { out.mingw_dir = rooted(held->text()); }
                }
                if (const auto libc{link->field("libc_dir")}) {
                    if (const auto held{libc->some()}) { out.libc_dir = rooted(held->text()); }
                }
            }
        }));
        TRY(file.settle(std::move(problems)));
        return out;
    }

  private:
    const node&           package_;
    const script&         script_;
    const script_options& options_;
    std::ostream&         error_stream_;
    std::string           triple_;
    std::filesystem::path folder_;
};

} // namespace

auto resolve_with_scripts(const manifest&       root,
                          resolve_options       options,
                          const script_options& scripts,
                          std::ostream&         error_stream) -> stdx::result<graph, clap::error> {
    // Each package's answer by its manifest, none for a script that was left out
    std::vector<std::pair<std::filesystem::path, stdx::option<script_output>>> answers;
    std::vector<script_feature>                                                turned_on;
    while (true) {
        options.script_features = turned_on;
        auto packages{TRY(resolve(root, options, error_stream))};

        // A feature a script turns on can bring in a package with a script of its own
        bool again{false};
        for (auto& each : packages.packages) {
            if (!each.declared.build_script) { continue; }
            auto known{std::ranges::find(
                answers, each.declared.path, &decltype(answers)::value_type::first)};
            if (known == answers.end()) {
                runner script{each, scripts, error_stream};
                auto   answered{TRY(script.answer())};
                for (const auto& name :
                     answered ? answered->features : std::vector<std::string>{}) {
                    turned_on.emplace_back(each.declared.path, name);
                    again = true;
                }
                answers.emplace_back(each.declared.path, std::move(answered));
                known = std::prev(answers.end());
            }
            if (known->second) { each.scripted = *known->second; }
            each.is_unanswered = !known->second;
        }
        if (!again) { return packages; }
    }
}

} // namespace ghoti::package
