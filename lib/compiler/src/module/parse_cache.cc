#include "compiler/module/parse_cache.hh"

#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>

#include "compiler/arena.hh"
#include "compiler/module/fingerprint.hh"
#include "compiler/module/source_loader.hh"
#include "compiler/syntax/error.hh"
#include "compiler/syntax/parser.hh"
#include "support/source_file.hh"

namespace ghoti::mod {

auto parse_source(const source_file& source, ast::AST& ast, ghoti::arena& arena, bool recover)
    -> syntax::diagnostics {
    PROFILE_FUNCTION();
    syntax::parser p{source};
    p.enable_default_wrappers();
    if (recover) { p.enable_recovery(); }
    return p.consume(ast, arena);
}

auto parse_cache::get(const std::filesystem::path& path,
                      std::string                  text,
                      stdx::option<file_stamp>     stamp) -> stdx::rc<const entry> {
    PROFILE_FUNCTION();
    if (const auto it{entries_.find(path)};
        it != entries_.end() && std::string_view{it->second.parsed->source} == text) {
        it->second.stamp = stamp;
        return it->second.parsed;
    }

    auto parsed{stdx::make_rc<entry>(std::move(text))};
    parsed->diagnostics = parse_source(parsed->source, parsed->ast, parsed->arena, true);
    parsed->prints      = fingerprint(parsed->source, parsed->ast);
    entries_.insert_or_assign(path, slot{.parsed = parsed, .stamp = stamp});
    return parsed;
}

auto parse_cache::find(const std::filesystem::path& path, const file_stamp& stamp) const
    -> stdx::option<stdx::rc<const entry>> {
    const auto it{entries_.find(path)};
    if (it == entries_.end() || it->second.stamp != stamp) { return stdx::none; }
    return it->second.parsed;
}

} // namespace ghoti::mod
