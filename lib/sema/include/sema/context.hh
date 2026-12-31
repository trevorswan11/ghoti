#pragma once

#include <filesystem>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/attributes.hh"
#include "ast/id.hh"
#include "module/module.hh"
#include "module/sema/error.hh"
#include "sema/warnings.hh"
#include "support/arena.hh"
#include "support/diagnostic.hh"
#include "target/info.hh"
#include "target/options.hh"
#include "types/alignment.hh"
#include "types/names.hh"
#include "types/ownership.hh"
#include "types/type.hh"
#include "types/type_pool.hh"

namespace ghoti::sema {

// The compile-time seed a build uses unless set explicitly by the programmer
constexpr u64 DEFAULT_COMPTIME_SEED{0x9e3779b97f4a7c15};

// Mirrors `builtin.OptimizeMode`
enum class optimize_mode : u8 {
    DEBUG,
    RELEASE_SAFE,
    RELEASE_FAST,
    RELEASE_SMALL,
};

[[nodiscard]] constexpr auto optimize_mode_name(optimize_mode mode) noexcept -> std::string_view {
    switch (mode) {
    case optimize_mode::DEBUG:         return "debug";
    case optimize_mode::RELEASE_SAFE:  return "release_safe";
    case optimize_mode::RELEASE_FAST:  return "release_fast";
    case optimize_mode::RELEASE_SMALL: return "release_small";
    }
    return "debug";
}

// What every analysis of a program shares: the modules, the type pool and the build settings
//
// An `impl` block an analysis applied to a type, where the members it gives are written
struct applied_impl {
    gsl::not_null<const mod::module_t*> owner;
    ast::node_id                        block;

    [[nodiscard]] auto operator==(const applied_impl& other) const noexcept -> bool {
        return owner == other.owner && block.get_index() == other.block.get_index();
    }
};

// Per type, the `impl` blocks an indexing analysis applied to it
using applied_impl_map =
    ankerl::unordered_dense::map<const types::type*, std::vector<applied_impl>>;

// Can be constructed with as a layer over `parent`, which must be frozen (`freeze`) and outlive it.
// What the parent holds is found there and never loaded again. The layer finds the parent's types
// and interned values instead of creating them, takes its build settings, and continues its
// numbering, so what the parent declared means the same here. Warnings already reported and
// embedded files read start empty
struct context {
    mod::module_manager& modules;
    ghoti::arena&        arena;
    types::type_pool     pool;
    // Keys the types an analysis declares, so analyses sharing the pool never get another's
    u64 declared_types{0};
    // Shared context nominal types; per-analysis types number after them to avoid clashes
    u64 nominals_declared{0};
    // Frames made so far, which number each one
    u32 frames_made{0};

    diagnostics            diags;
    std::ostream&          error_stream;
    target::target_options target_opts;
    // The target `target_opts` names, resolved once
    target::target_info target_info;
    std::string         user_main_name{"main"};
    bool                runtime_safety{true};
    // The types declared `@[move_only]`, whose values are never copied implicitly
    types::move_only_set move_only_types{};
    // The types with something of their own to let go of, which are move-only too
    types::drop_set drop_types{};
    // Those that implement `Drop`, whose `drop` needs the value whole
    types::drop_set drop_impl_types{};
    // The types whose values must be released by hand, which are in both sets above too
    types::must_release_set must_release_types{};
    // Building an executable, which `std/start.gh`'s entry code joins
    bool entry_point{false};
    // Building a test executable, which `@cfg(testing)` reports
    bool testing{false};
    // Whether the program's link brings the target's C library, which `@cfg(link_libc)` reports
    bool link_libc{false};
    // A test build keeps only the tests whose name contains one of these, when there are any
    std::vector<std::string> test_filters;
    // The features that are on, which `@cfg(feature.name)` reports
    std::vector<std::string> features{};
    // Every feature the package declares, when one does: any other name is then a mistake
    stdx::option<std::vector<std::string>> declared_features{};
    optimize_mode                          build_mode{optimize_mode::DEBUG};
    // How each warning is reported, as `-W family=level` sets it
    warning_levels warnings{};
    // A library analyzed alone leaves its unused names to whoever analyzes a user's files over it
    bool defers_library_unused{false};

    // `path:line:column` of every deprecated use already reported, so re-analysis stays quiet
    ankerl::unordered_dense::set<std::string> reported_deprecations;
    // `path:line:column:code` of every other warning already reported
    ankerl::unordered_dense::set<std::string> reported_warnings;

    // Declared names for user struct/enum/union types, for `@typeName`
    types::type_name_map& user_type_names;

    // What completion lists on a type beyond its own members, like a blanket impl's methods
    applied_impl_map applied_impls;
    // What functions of modules a parent indexed borrow from, by module and name node
    ankerl::unordered_dense::map<gsl::not_null<const mod::module_t*>,
                                 ankerl::unordered_dense::map<usize, std::string>>
        shown_borrows;

    // Cache of read embedded files (path string -> optional file contents)
    ankerl::unordered_dense::map<std::string, stdx::option<std::string>> embed_cache;

    // The file name of the C header to write for the program's exports, which names its guard
    stdx::option<std::string> c_header_name{};
    // The header is for a shared library, whose symbols a Windows program imports
    bool c_header_shared{false};

    // How many iterations a compile-time loop may run
    usize eval_unroll_limit{256};
    // How many compile-time instructions one analysis may run, as the editor bounds it
    stdx::option<u64> eval_step_limit{};
    // How many bytes compile-time allocations not yet freed may hold, as the editor bounds it
    stdx::option<u64> eval_heap_limit{};
    // What `@comptimeSeed()` gives: the build's one source of compile-time entropy
    u64 comptime_seed{DEFAULT_COMPTIME_SEED};

    // The prelude's C types (`c_int`, `c_long`, ...), sized for the target
    ankerl::unordered_dense::map<std::string_view, gsl::not_null<types::type*>> c_types;
    bool prelude_injected{false};

    context(mod::module_manager&   modules,
            std::ostream&          error_stream,
            stdx::option<bool>     in_terminal,
            target::target_options target_opts = {}) noexcept
        : modules{modules}, arena{modules.arena()}, pool{arena}, diags{in_terminal},
          error_stream{error_stream}, target_opts{std::move(target_opts)},
          target_info{target::target_info::resolve(this->target_opts.triple_str)},
          user_type_names{*arena.make<types::type_name_map>()} {}
    context(mod::module_manager& modules,
            std::ostream&        error_stream,
            stdx::option<bool>   in_terminal,
            const context&       parent) noexcept;
    ~context() = default;

    // Ends every change to the pool, so layers and other threads may read this context
    auto freeze() -> void;

    // Retargets the context, resolving the target `options` names again
    auto set_target_options(target::target_options options) -> void {
        const auto seed{target_info.layout.layout_seed};
        target_opts                    = std::move(options);
        target_info                    = target::target_info::resolve(target_opts.triple_str);
        target_info.layout.layout_seed = seed;
    }

    context(const context&)                          = delete;
    auto operator=(const context& other) -> context& = delete;
    context(context&&) noexcept                      = default;
    auto operator=(context&&) -> context&            = delete;

    // Gets the already-resolved poison type from the pool
    [[nodiscard]] auto get_poison() -> types::type&;

    // A character literal's untyped constant: `comptime_int`, but `u21` once it needs a type
    [[nodiscard]] auto get_char_constant() -> types::type&;
    // The concrete type an untyped `t` takes when nothing asks for one: `i32`, `u21` for a
    // character constant, or `f64`; any other type is itself
    [[nodiscard]] auto default_concrete(types::type& t) -> types::type&;

    // Pools and resolves the arbitrary-width integer type `iN` / `uN`
    [[nodiscard]] auto get_int(u16                              bits,
                               bool                             is_signed,
                               types::mut::mutability_modifiers mutability = types::mut::CONSTANT)
        -> types::type&;

    // The integer `@backingInt`/`@fromBackingInt` convert through: an enum's underlying type, a
    // bit-packed struct/union's `uN`, or a tagged union's `i32` tag. None for any other type.
    [[nodiscard]] auto backing_int_type(const types::type& t, u32 ptr_bits)
        -> stdx::option<types::type&>;

    // Calls resolve_if on the resulting type
    [[nodiscard]] auto get_pointer(types::mut::mutability_modifiers mutability,
                                   types::type&                     underlying,
                                   stdx::option<types::alignment>   align = stdx::none)
        -> types::type&;

    // The address of memory holding an `underlying`, apart from the callable a `^fn(...)` is
    [[nodiscard]] auto get_slot_pointer(types::mut::mutability_modifiers mutability,
                                        types::type&                     underlying,
                                        stdx::option<types::alignment>   align = stdx::none)
        -> types::type&;

    // `like` with another pointee, mutability or alignment, still a slot's address if it was one
    [[nodiscard]] auto get_pointer_like(const types::pointer&            like,
                                        types::mut::mutability_modifiers mutability,
                                        types::type&                     underlying,
                                        stdx::option<types::alignment>   align) -> types::type&;

    // Calls resolve_if on the resulting type
    [[nodiscard]] auto get_reference(types::mut::mutability_modifiers mutability,
                                     types::type&                     underlying) -> types::type&;

    // A structural (selfless) function type as spelled by `fn(...): R` / `extern fn(...): R`
    [[nodiscard]] auto get_function(types::type_span        params,
                                    types::type&            return_type,
                                    bool                    is_variadic,
                                    ast::calling_convention conv,
                                    bool                    erased) -> types::type&;

    // The same signature as `fn`, toggled between erased and thin
    [[nodiscard]] auto with_erasure(types::type& fn, bool erased) -> types::type&;

    // `@Fn`'s result: `get_function` for a plain signature, else a thin method-shaped type
    [[nodiscard]] auto get_function_like(types::type_span        params,
                                         types::type&            return_type,
                                         bool                    has_self,
                                         bool                    is_variadic,
                                         ast::calling_convention conv,
                                         bool                    erased) -> types::type&;

    // Calls resolve_if on the resulting type
    [[nodiscard]] auto get_array(types::mut::mutability_modifiers mutability,
                                 bool                             null_terminated,
                                 types::element_count             size,
                                 types::type&                     underlying) -> types::type&;

    // `@Vector(len, lane)`; calls resolve_if on the resulting type
    [[nodiscard]] auto get_vector(types::mut::mutability_modifiers mutability,
                                  types::element_count             len,
                                  types::type&                     lane) -> types::type&;
    // `t` as a vector lane: a value lane drops its `mut`, a pointer lane keeps its pointee's
    [[nodiscard]] auto as_lane(types::type& t) -> types::type&;
    // `t`'s lanes as a vector of `lane`, e.g. the `@Vector(N, bool)` a comparison yields
    [[nodiscard]] auto with_lane(const types::type& t, types::type& lane) -> types::type&;

    // Calls resolve_if on the resulting type
    [[nodiscard]] auto get_slice(types::mut::mutability_modifiers mutability,
                                 bool                             null_terminated,
                                 types::type&                     underlying,
                                 stdx::option<types::alignment> align = stdx::none) -> types::type&;

    // The tuple of `elements` aligned at least to `alignments`, one type for each pair of lists
    [[nodiscard]] auto get_tuple(gsl::span<const gsl::not_null<types::type*>>    elements,
                                 bool                                            is_extern,
                                 gsl::span<const stdx::option<types::alignment>> alignments = {})
        -> types::type&;
    // The anonymous struct of `fields` named `names` in order, one type for each such list
    [[nodiscard]] auto get_anonymous_struct(gsl::span<const std::string_view>            names,
                                            gsl::span<const gsl::not_null<types::type*>> fields)
        -> types::type&;

    // The unsized `dyn I` view with `assoc_bindings` in interface order; calls resolve_if
    [[nodiscard]] auto get_dyn(types::type& interface, types::type_span assoc_bindings)
        -> types::type&;
    // The bound `I(Name = T, ...)`, its names the interface's own in interface order
    [[nodiscard]] auto get_bound(types::type&                                 interface,
                                 gsl::span<const std::string_view>            names,
                                 gsl::span<const gsl::not_null<types::type*>> types)
        -> types::type&;
    // The bound `!I`, which a type meets when a negative impl says it never implements `I`
    [[nodiscard]] auto get_negated(types::type& interface) -> types::type&;
    // A new frame for the function `name`, its layout unknown until `settle_frame`
    [[nodiscard]] auto make_frame(std::string_view name) -> types::type&;
    // The type an import's name has, which names the module it imports
    [[nodiscard]] auto get_module(mod::module_t& imported) -> types::type&;
    // The type of the type `instance`, for the editor to tell which type a pattern takes apart
    [[nodiscard]] auto get_meta(types::type& instance) -> types::type&;

    // Resolves the builtin types and the target's C types, and creates the `builtin` module
    auto inject_prelude() -> void;

    // Convenience function for retrieving constant builtin types
    [[nodiscard]] auto get_builtin_resolved_type(types::type_kind kind) -> types::type&;

    [[nodiscard]] auto type_display_name(const types::type& t) const -> std::string;
    // "Cannot assign 'from' to 'to'", with the rejection reason if any
    [[nodiscard]] auto store_mismatch_message(const types::type& from,
                                              const types::type& to,
                                              u32                ptr_bits) const -> std::string;

    // Reads embedded file into embed_cache and returns reference to contents if successful
    [[nodiscard]] auto read_embed_file(const std::filesystem::path& path)
        -> stdx::option<const std::string&>;
};

// The `builtin` module's source for a target including the target CPU's
[[nodiscard]] auto builtin_module_source(const target::target_options& target_opts) -> std::string;
// The variant of `builtin.CompileError` that names `code`, which is the code's name in lower case
[[nodiscard]] auto compile_error_variant(error code) -> std::string;

} // namespace ghoti::sema
