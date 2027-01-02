#pragma once

#include <algorithm>
#include <array>
#include <concepts>
#include <filesystem>
#include <functional>
#include <iostream>
#include <mutex>
#include <ostream>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/hash.hh>
#include <stdx/iterator.hh>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>
#include <stdx/variant.hh>

#include "ast/access_level.hh"
#include "ast/ast.hh"
#include "ast/expression.hh"
#include "ast/id.hh"
#include "ast/statement.hh"
#include "ast/traits.hh"
#include "module/c_header_source.hh"
#include "module/error.hh"
#include "module/parse_cache.hh"
#include "module/sema/error.hh"
#include "module/sema/index.hh"
#include "module/sema/side_tables.hh"
#include "module/source_loader.hh"
#include "module/text_shift.hh"
#include "support/arena.hh"
#include "support/diagnostic.hh"
#include "support/source_file.hh"
#include "syntax/error.hh"
#include "syntax/token.hh"

namespace ghoti::mod {

enum class module_state : u8 {
    PARSED,
    POISONED,
    ERRORED,
};

using diagnotic_list_variant =
    stdx::variant<stdx::monostate, syntax::diagnostics, sema::diagnostics>;

struct module_t;

// A view of a diagnostic ready to print, with the module its location points into
struct printable_diagnostic {
    gsl::not_null<const module_t*> owner;
    detail::formattable_diagnostic view;
    stdx::option<bool>             in_terminal;
};

// Orders by (module path, primary start, error code, message) so analysis order never shows
auto sort_diagnostics(std::vector<printable_diagnostic>& diagnostics) -> void;

struct dyn_vtable {
    // The slots before the methods: what drops its object, its size and its alignment
    static constexpr usize HEADER{3};

    std::string              symbol;
    std::vector<std::string> slots;
    // The object's type, which is measured once its layout is known, none for one with no size
    stdx::option<const types::type&> object{};
};

struct module_t {
    std::filesystem::path path;
    std::filesystem::path parent_path;
    source_file           source;
    ast::AST              ast;
    sema::side_tables     sema_side_tables;
    module_state          state{module_state::PARSED};

    // One per `(I, T)` whose `&dyn I` fat pointer is built in this module
    std::vector<dyn_vtable> dyn_vtables;

    // The names analysis resolved and the symbols they stand for, for the LSP
    sema::index::module_index index;

    // `std/start.gh`, the program's entry code
    bool is_start{false};

    diagnotic_list_variant diagnostics{stdx::monostate{}};

    // A permanent copy of the syntax diagnostics found at parse time, if any
    std::vector<diagnostic_snapshot> parse_diagnostics;

    // Reported alongside `diagnostics` but never errors the module out
    sema::diagnostics warnings;

    // The cached parse `ast` borrows its payloads from, if any
    stdx::rc<const parse_cache::entry> parsed_from;

    module_t(std::filesystem::path path, std::filesystem::path parent_path, source_file source)
        : path{std::move(path)}, parent_path{std::move(parent_path)}, source{std::move(source)} {}

    ~module_t() = default;
    MAKE_MOVE_ONLY(module_t);

    // Errors out the module regardless of previous state and emplaces the diagnostics
    template <typename DiagList>
        requires(!std::same_as<std::remove_cvref_t<DiagList>, stdx::monostate>)
    auto error_out(DiagList&& list, module_state error_state) noexcept -> mod::module_state {
        state = error_state;
        list.remove_duplicates();
        diagnostics.emplace<DiagList>(std::forward<DiagList>(list));
        return state;
    }

    // Poisons the module with `list`, keeping any sema diagnostics it already reported
    auto absorb_sema_diagnostics(sema::diagnostics&& list) -> void {
        if (list.empty()) { return; }
        if (const auto existing{diagnostics.as_opt<sema::diagnostics>()}) {
            for (const auto& d : list) { existing->emplace_back(d); }
            existing->remove_duplicates();
            if (is_ok()) { state = module_state::POISONED; }
            return;
        }
        error_out(std::move(list), module_state::POISONED);
    }

    // Prints the modules diagnostics to the stream, doing nothing if an error state is not present
    auto print_diagnostics(std::ostream& os) const -> void;

    // The errors this module prints, skipping those another module already reports itself
    [[nodiscard]] auto printable_diagnostics() const -> std::vector<printable_diagnostic>;
    [[nodiscard]] auto printable_warnings() const -> std::vector<printable_diagnostic>;

    // Every token of `source`, comments included, lexed once however many passes read them
    [[nodiscard]] auto tokens() const -> gsl::span<const syntax::token_t>;

    // The source text a node or written type was parsed from
    [[nodiscard]] auto source_of(ast::node_id id) const -> std::string_view;
    [[nodiscard]] auto source_of(ast::explicit_type_id id) const -> std::string_view;
    // The source text between two locations
    [[nodiscard]] auto source_between(source_location start, source_location end) const
        -> std::string_view;

    // Whether this module's own error list holds a diagnostic equal to `diag`
    template <Diagnostic D> [[nodiscard]] auto reports(const D& diag) const -> bool {
        if (is_ok()) { return false; }
        const auto own{diagnostics.as_opt<diagnostic_list<D>>()};
        return own && std::ranges::any_of(
                          *own, [&](const D& d) { return d.identity() == diag.identity(); });
    }

    // Errored modules cannot be used in any future compilation step
    [[nodiscard]] auto is_errored() const noexcept -> bool {
        return state == module_state::ERRORED;
    }

    // Poisoned modules are able to be used in sematic steps but are not correct themselves
    [[nodiscard]] auto is_poisoned() const noexcept -> bool {
        return state == module_state::POISONED;
    }

    // Indicates if the module is neither errored nor poisoned
    [[nodiscard]] auto is_ok() const noexcept -> bool { return state == module_state::PARSED; }

    template <ast::IndexableID ID>
    [[nodiscard]] constexpr auto has_sema_type(ID id) const noexcept -> bool {
        return get_sema_type_opt(id).has_value();
    }

    template <ast::IndexableID ID>
    [[nodiscard]] constexpr auto get_sema_type_opt(this auto&& self, ID id) noexcept {
        if constexpr (ast::IndexableNodeID<ID>) {
            return self.sema_side_tables.node_types[id];
        } else {
            return self.sema_side_tables.explicit_types[id];
        }
    }

    template <ast::IndexableID ID>
    [[nodiscard]] constexpr auto get_sema_type(this auto&& self, ID id) noexcept -> auto& {
        ASSERT(self.has_sema_type(id), "Attempted to access sema type for node without sema type");
        return *self.get_sema_type_opt(id);
    }

    template <ast::IndexableID ID>
    constexpr auto set_sema_type(ID id, types::type& type) noexcept -> void {
        if constexpr (ast::IndexableNodeID<ID>) {
            sema_side_tables.node_types[id].emplace(type);
        } else {
            sema_side_tables.explicit_types[id].emplace(type);
        }
    }

    // Sets the sema type only if there wasn't one already, returns true if modified
    template <ast::IndexableID ID>
    constexpr auto set_sema_type_if(ID id, types::type& type) noexcept -> bool {
        if (has_sema_type(id)) { return false; }
        set_sema_type(id, type);
        return true;
    }

    // Records the name written at `id` and the symbol it stands for, for the LSP
    template <ast::IndexableID ID>
    auto index_name(ID id, stdx::option<sema::index::symbol_ref> symbol = stdx::none) -> void {
        const sema::index::written_name written{id};
        // A generated name covers no source, and would hide the written one it sits on
        const auto span{sema::index::name_span(*this, written)};
        if (span && span->start != span->end) {
            index.add({.written = written, .span = *span, .symbol = symbol});
        }
    }

    // Records the name `id` as declaring a symbol of its own
    auto index_declared(ast::node_id id) -> void {
        index_name(id, sema::index::symbol_ref{.owner = this, .name = id});
    }

    // Given a relative path, returns its absolute rep from the module's perspective
    [[nodiscard]] auto make_path_absolute(const std::filesystem::path& p) const
        -> std::filesystem::path {
        if (p.is_relative()) { return parent_path / p; }
        return p;
    }

  private:
    struct lexed {
        std::once_flag               once;
        std::vector<syntax::token_t> tokens;
    };

  private:
    // Boxed so the module can move around its flag
    stdx::box<lexed> lexed_{stdx::make_box<lexed>()};
};

// What a file imports the root of its own package as, which nothing else can be named
constexpr std::string_view PACKAGE_IMPORT{"package"};

// One package of a build: the folder its modules are in and what is its alone
struct package_scope {
    std::string           name;
    std::filesystem::path root;
    // The root file of each package it depends on, by the name it imports that package as
    std::vector<std::pair<std::string, std::filesystem::path>> imports{};
    // The features that are on in it, and every feature it declares
    std::vector<std::string> features{};
    std::vector<std::string> declared_features{};
    // The root file of everything it builds, whose folder is a module without a `mod.gh`
    std::vector<std::filesystem::path> root_files{};
    // The file `import package;` gives, or why there is no one file for it to give
    stdx::option<std::filesystem::path> root_file{};
    std::string                         no_root_file{};
    // Folders outside of `root` with files of its own, as what its script generates may be in
    std::vector<std::filesystem::path> folders{};
    // Its manifest and build script, which are read before any of it is built
    std::vector<std::filesystem::path> read_before{};

    [[nodiscard]] auto operator==(const package_scope&) const -> bool = default;
};

// Can be constructed with as a layer over `parent`, which must outlive it and no longer load or
// change modules. What the parent holds is found there and never loaded again.
class module_manager {
  public:
    using module_name_map = ankerl::unordered_dense::map<std::string,
                                                         std::filesystem::path,
                                                         stdx::string_transparent_hash,
                                                         stdx::string_transparent_eq>;
    using module_table = ankerl::unordered_dense::map<std::filesystem::path, stdx::box<module_t>>;
    MAKE_ITERATOR(modules, module_table, modules_)

  public:
    explicit module_manager(source_loader& loader) noexcept : loader_{loader} {}
    module_manager(source_loader& loader, module_manager& parent) noexcept
        : loader_{loader}, parent_{parent} {}
    ~module_manager() = default;

    MAKE_MOVE_CONSTRUCTABLE_ONLY(module_manager)

    // Borrows file modules from `cache` instead of parsing them, adding what it lacks
    auto set_parse_cache(parse_cache& cache) noexcept -> void {
        parse_cache_     = &cache;
        syntax_recovery_ = true;
    }

    // Parses files as an editor does, keeping what stands around a syntax error
    auto enable_syntax_recovery() noexcept -> void { syntax_recovery_ = true; }

    // Parses every file `roots` and their imports name on other threads, unless cached or layered
    auto parse_ahead(gsl::span<const std::filesystem::path> roots) -> void;

    // Attempts to load the path from the loader and parse its contents.
    //
    // A relative `path` resolves against `parent_path`, which must be absolute or empty
    [[nodiscard]] auto try_get_file_module(const std::filesystem::path& path,
                                           const std::filesystem::path& parent_path = {})
        -> stdx::result<gsl::not_null<module_t*>, diagnostic>;

    // Loads `path` as this manager's own though a parent holds it, for a layer that revises it.
    [[nodiscard]] auto try_revise_file_module(const std::filesystem::path& path)
        -> stdx::result<gsl::not_null<module_t*>, diagnostic>;

    // Loads the dependency or library a file in `importer_dir` calls `name`, or its folder `name`
    [[nodiscard]] auto try_get_library_module(std::string_view             name,
                                              const std::filesystem::path& importer_dir = {})
        -> stdx::result<gsl::not_null<module_t*>, diagnostic>;

    // The `name/mod.gh` in `importer_dir` that importing the library `name` leaves out
    [[nodiscard]] auto hidden_module(std::string_view             name,
                                     const std::filesystem::path& importer_dir) const
        -> stdx::option<std::filesystem::path>;

    // The file `import package;` gives in `importer_dir`: its package's root, else its library's
    [[nodiscard]] auto package_root(const std::filesystem::path& importer_dir) const
        -> stdx::result<std::filesystem::path, diagnostic>;

    // The nearest folder at or above `path` with a `mod.gh`, or a library's or package's root file
    [[nodiscard]] auto module_folder(const std::filesystem::path& path) const
        -> stdx::option<std::filesystem::path>;
    // Whether `a` and `b` are of one package, or of one library when no manifest names either
    [[nodiscard]] auto is_same_package(const module_t& a, const module_t& b) const -> bool;
    // Whether `from` can use a name `owner` declares at `level`
    [[nodiscard]] auto
    reaches(ast::access_level level, const module_t& owner, const module_t& from) const -> bool;

    // The packages of the build, each of whose modules resolves imports and features through it
    auto set_packages(std::vector<package_scope> packages) -> void;

    // The package whose folder holds `path`, the innermost when one is inside another
    [[nodiscard]] auto package_of(const std::filesystem::path& path) const
        -> stdx::option<const package_scope&>;

    // Translates the C headers `import c` names, here and in every layer over this manager
    auto set_c_headers(c_header_source& source) noexcept -> void { c_headers_.emplace(source); }

    // The translation of the C header a file in `parent_path` includes, linked from `library`
    [[nodiscard]] auto try_get_c_header_module(const std::filesystem::path& header,
                                               const std::filesystem::path& parent_path,
                                               std::string_view             library = {})
        -> stdx::result<gsl::not_null<module_t*>, diagnostic>;

    // The translation already loaded for the C header a file in `parent_path` imports as `header`
    [[nodiscard]] auto find_loaded_c_header(const std::filesystem::path& header,
                                            const std::filesystem::path& parent_path) const
        -> stdx::option<const module_t&>;

    // The module `import` names from the file `from`, whichever kind it is
    [[nodiscard]] auto try_get_import(const module_t& from, const ast::import_stmt& import)
        -> stdx::result<gsl::not_null<module_t*>, diagnostic>;

    // The same, only when it's loaded already
    [[nodiscard]] auto find_import(const module_t& from, const ast::import_stmt& import) const
        -> stdx::option<const module_t&>;

    // The module already loaded for `path`, `builtin` and the start module included
    [[nodiscard]] auto find_file_module(const std::filesystem::path& path)
        -> stdx::option<module_t&>;

    // The library module registered as `name`, if something has already loaded it
    [[nodiscard]] auto find_loaded_library_module(std::string_view name) -> stdx::option<module_t&>;
    [[nodiscard]] auto find_loaded_library_module(std::string_view name) const
        -> stdx::option<const module_t&>;

    // The loaded module a file in `importer_dir` imports as `name`, its package's names first
    [[nodiscard]] auto find_loaded_library_module(std::string_view             name,
                                                  const std::filesystem::path& importer_dir) const
        -> stdx::option<const module_t&>;

    // Whether `path` is in the folder of the library `name`, loaded or not
    [[nodiscard]] auto in_library(std::string_view name, const std::filesystem::path& path) const
        -> bool;

    // Adds a library module and its underlying path to the lookup table
    [[nodiscard]] auto add_library_module(std::string_view name, const std::filesystem::path& path)
        -> stdx::result<void, diagnostic>;

    // Prints every poisoned/errored module's diagnostics not already printed by an earlier call,
    // sorted and capped by the error limit
    auto print_all_diagnostics(std::ostream& os = std::cerr) const -> void;
    auto print_all_warnings(std::ostream& os = std::cerr) const -> void;

    // Stops printing errors after `limit`, then says how many were left out
    auto set_error_limit(stdx::option<usize> limit) noexcept -> void { error_limit_ = limit; }

    // The loaded module at `path`, including the `builtin` and start modules
    [[nodiscard]] auto find_loaded(const std::filesystem::path& path) const
        -> stdx::option<const module_t&>;

    // Calls `visit(path, module)` for every loaded file module, a parent's before this one's.
    template <typename Visit> auto each_module(Visit&& visit) const -> void {
        each_unrevised(visit, [](const std::filesystem::path&) { return false; });
    }

    // The parent's module this manager revised at `path`, if it revised one
    [[nodiscard]] auto revised_from(const std::filesystem::path& path) const
        -> stdx::option<const module_t&> {
        if (!parent_ || !revised_.contains(path)) { return stdx::none; }
        return std::as_const(*parent_).find_loaded(path);
    }

    // Whether `a` and `b` are one file's module, as a revised one and the parent's it revises are
    [[nodiscard]] auto is_same_module(const module_t& a, const module_t& b) const -> bool {
        return &a == &b || (a.path == b.path && revised_.contains(a.path));
    }

    // Records how the text of the parent's module at `path` lines up with its revision here
    auto note_shift(const std::filesystem::path& path, text_shift shift) -> void {
        revised_.insert_or_assign(path, std::move(shift));
    }

    // How the parent's text at `path` lines up with its revision here, once noted
    [[nodiscard]] auto shift_of(const std::filesystem::path& path) const
        -> stdx::option<const text_shift&> {
        const auto found{revised_.find(path)};
        if (found == revised_.end() || !found->second) { return stdx::none; }
        return *found->second;
    }

    // Maps `reader`'s location to this manager's text; only parent modules may use stale text
    [[nodiscard]] auto current(const module_t& reader, located_span at) const -> located_span {
        if (owns(reader)) { return at; }
        const auto found{revised_.find(at.path)};
        if (found == revised_.end() || !found->second) { return at; }
        at.span = found->second->to_after(at.span).value_or(at.span);
        return at;
    }

    // True if any module ever loaded through this manager is poisoned or errored
    [[nodiscard]] auto any_errored() const noexcept -> bool;

    // Puts every module read past its syntax errors back in error, answering whether any was
    auto               fail_recovered() noexcept -> bool;
    [[nodiscard]] auto get_or_create_builtin_module(std::string_view source) -> module_t&;

    [[nodiscard]] auto builtin_module() -> module_t& {
        if (!builtin_module_ && parent_) { return parent_->builtin_module(); }
        ASSERT(builtin_module_, "the `builtin` module has not been created yet");
        return *builtin_module_;
    }

    [[nodiscard]] auto builtin_module() const -> const module_t& {
        if (!builtin_module_ && parent_) { return std::as_const(*parent_).builtin_module(); }
        ASSERT(builtin_module_, "the `builtin` module has not been created yet");
        return *builtin_module_;
    }

    [[nodiscard]] auto has_builtin_module() const noexcept -> bool {
        return static_cast<bool>(builtin_module_) || (parent_ && parent_->has_builtin_module());
    }

    // Whether `mod` is this manager's own rather than a parent's, which a layer must not write
    [[nodiscard]] auto owns(const module_t& mod) const noexcept -> bool;

    // Parses `std/start.gh` from `source` the first time; `path` names it in diagnostics
    [[nodiscard]] auto get_or_create_start_module(const std::filesystem::path& path,
                                                  std::string_view             source) -> module_t&;

    // The returned reference is guaranteed to be stable even across moves of the manager
    [[nodiscard]] auto arena() noexcept -> ghoti::arena& { return *arena_; }

  private:
    using path_test = std::function<bool(const std::filesystem::path&)>;

  private:
    [[nodiscard]] auto try_get(const std::filesystem::path& path)
        -> stdx::result<gsl::not_null<module_t*>, diagnostic>;

    template <typename Visit>
    auto each_unrevised(Visit& visit, const path_test& hidden) const -> void {
        if (parent_) {
            std::as_const(*parent_).each_unrevised(visit, [&](const std::filesystem::path& path) {
                return hidden(path) || revised_.contains(path);
            });
        }
        for (const auto& [path, mod] : modules_) {
            if (!hidden(path)) { visit(path, std::as_const(*mod)); }
        }
    }

    // The module held for `normalized`, or the `builtin` or start module at `path`, a parent's too
    [[nodiscard]] auto held(const std::filesystem::path& path,
                            const std::filesystem::path& normalized) -> stdx::option<module_t&>;
    // The `builtin` and start modules, each empty until it is created
    template <typename Self> [[nodiscard]] auto special_modules(this Self& self) noexcept {
        using module = std::conditional_t<std::is_const_v<Self>, const module_t, module_t>;
        const auto present{[](const stdx::nullable_box<module_t>& held) -> stdx::option<module&> {
            if (held) { return *held; }
            return stdx::none;
        }};
        return std::array{present(self.builtin_module_), present(self.start_module_)};
    }

    // The library a file in `importer_dir` names `name`, a dependency of its package coming first
    [[nodiscard]] auto named_library(std::string_view             name,
                                     const std::filesystem::path& importer_dir) const
        -> stdx::option<const std::filesystem::path&>;
    // The `name/mod.gh` in `importer_dir`, if there is one
    [[nodiscard]] auto directory_module(std::string_view             name,
                                        const std::filesystem::path& importer_dir) const
        -> stdx::option<std::filesystem::path>;
    // Whether a library's root file is in `folder`
    [[nodiscard]] auto holds_library(const std::filesystem::path& folder) const -> bool;
    // The innermost folder with a library's root file that `path` is under
    [[nodiscard]] auto library_folder(const std::filesystem::path& path) const
        -> stdx::option<std::filesystem::path>;
    // The root of the only library in `folder`, or of the one its `mod.gh` is the root of
    [[nodiscard]] auto library_root(const std::filesystem::path& folder) const
        -> stdx::option<std::filesystem::path>;
    // Whether std's own folders are looked in first, which a program's library can't replace
    [[nodiscard]] auto looks_beside_first(std::string_view             name,
                                          const std::filesystem::path& importer_dir) const -> bool;

    // Where the library module `name` is registered, here or in a parent
    [[nodiscard]] auto library_path(std::string_view name) const
        -> stdx::option<const std::filesystem::path&>;

    // Whether `path` is `lib/std/start.gh`, opened like any other file (by the LSP, say)
    [[nodiscard]] auto is_start_path(const std::filesystem::path& path) -> bool;

    // The module's printable diagnostics, marking it printed, or nothing when it was already
    [[nodiscard]] auto take_unprinted(const module_t& mod) const
        -> std::vector<printable_diagnostic>;
    auto print_limited(std::vector<printable_diagnostic>&& pending, std::ostream& os) const -> void;

  private:
    source_loader&                 loader_;
    stdx::option<module_manager&>  parent_;
    stdx::option<c_header_source&> c_headers_;
    std::vector<package_scope>     packages_;
    // The translation each C header import resolved to, by the header as its importer names it
    ankerl::unordered_dense::map<std::filesystem::path, std::filesystem::path> c_header_paths_;
    // Modules `parse_ahead` parsed that nothing has loaded yet, by normalized path
    module_table ahead_;
    // The paths loaded here though a parent holds them
    ankerl::unordered_dense::map<std::filesystem::path, stdx::option<text_shift>> revised_;
    module_table                                                                  modules_;
    stdx::nullable_box<module_t>                                                  builtin_module_;
    stdx::nullable_box<module_t>                                                  start_module_;
    stdx::option<stdx::option<std::filesystem::path>>                             start_path_;
    stdx::box<ghoti::arena> arena_{stdx::make_box<ghoti::arena>()};
    // What each `parse_ahead` thread parsed into, as no two threads may share an arena
    std::vector<stdx::box<ghoti::arena>>                                 ahead_arenas_;
    mutable ankerl::unordered_dense::set<gsl::not_null<const module_t*>> printed_diagnostics_;
    stdx::option<parse_cache&>                                           parse_cache_;
    bool                                                                 syntax_recovery_{false};
    stdx::option<usize>                                                  error_limit_;
    mutable usize                                                        errors_printed_{0};

    // Maps physical ghoti modules to their path on disk
    module_name_map module_lut_;
};

} // namespace ghoti::mod
