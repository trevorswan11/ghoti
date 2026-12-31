#include "sema/context.hh"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <ios>
#include <ostream>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <gsl/span>
#include <incbin.h>
#include <magic_enum/magic_enum.hpp>
#include <stdx/assert.hh>
#include <stdx/hash.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "ast/id.hh"
#include "gir/const_value.hh"
#include "module/module.hh"
#include "module/sema/error.hh"
#include "support/arena.hh"
#include "support/string_utils.hh"
#include "syntax/keywords.hh"
#include "syntax/token_type.hh"
#include "target/cpu.hh"
#include "target/info.hh"
#include "target/options.hh"
#include "target/triple.hh"
#include "types/aggregates.hh"
#include "types/alignment.hh"
#include "types/conversions.hh"
#include "types/names.hh"
#include "types/numbers.hh"
#include "types/type.hh"
#include "types/type_pool.hh"
#include "types/vectors.hh"

namespace ghoti::sema {

auto context::get_poison() -> types::type& {
    auto& poison{*pool[{types::type_kind::POISON, types::mut::CONSTANT}]};
    poison.resolve_if<types::poison>();
    return poison;
}

auto context::get_int(u16 bits, bool is_signed, types::mut::mutability_modifiers mutability)
    -> types::type& {
    auto& type{*pool[{types::type_kind::INT, mutability, bits, is_signed}]};
    type.resolve_if<types::integer>(bits, is_signed);
    return type;
}

// Marks an explicit alignment in a pointer's or slice's key, which its own alignment leaves out
constexpr u64 ALIGNMENT_MARKER{0x414c49474e00000};
constexpr u64 FN_SLOT_MARKER{0x464e534c4f54}; // the address of a `fn`, apart from a `^fn`

auto context::get_pointer(types::mut::mutability_modifiers mutability,
                          types::type&                     underlying,
                          stdx::option<types::alignment>   align) -> types::type& {
    // Code can't be written, so a mutable pointer is to the memory holding the callable
    if (mutability == types::mut::MUTABLE && underlying.get_kind() == types::type_kind::FUNCTION) {
        return get_slot_pointer(mutability, underlying, align);
    }
    auto& type{align ? *pool[{types::type_kind::POINTER,
                              mutability,
                              underlying,
                              ALIGNMENT_MARKER + to_bytes(*align)}]
                     : *pool[{types::type_kind::POINTER, mutability, underlying}]};
    type.resolve_if<types::pointer>(underlying, align);
    return type;
}

auto context::get_slot_pointer(types::mut::mutability_modifiers mutability,
                               types::type&                     underlying,
                               stdx::option<types::alignment>   align) -> types::type& {
    if (underlying.get_kind() != types::type_kind::FUNCTION) {
        return get_pointer(mutability, underlying, align);
    }
    types::key_t key{types::type_kind::POINTER, mutability, underlying, FN_SLOT_MARKER};
    if (align) { key.imprint(ALIGNMENT_MARKER + to_bytes(*align)); }
    auto& type{*pool[key]};
    type.resolve_if<types::pointer>(underlying, align, true);
    return type;
}

auto context::get_pointer_like(const types::pointer&            like,
                               types::mut::mutability_modifiers mutability,
                               types::type&                     underlying,
                               stdx::option<types::alignment>   align) -> types::type& {
    return like.to_fn_slot ? get_slot_pointer(mutability, underlying, align)
                           : get_pointer(mutability, underlying, align);
}

auto context::get_reference(types::mut::mutability_modifiers mutability, types::type& underlying)
    -> types::type& {
    auto& type{*pool[{types::type_kind::REFERENCE, mutability, underlying}]};
    type.resolve_if<types::reference>(underlying);
    return type;
}

constexpr u64 ERASED_FN_MARKER{0x455241534544}; // distinguishes `fn` from `extern fn` keys

auto context::get_function(types::type_span        params,
                           types::type&            return_type,
                           bool                    is_variadic,
                           ast::calling_convention conv,
                           bool                    erased) -> types::type& {
    types::key_t key{types::type_kind::FUNCTION, types::mut::CONSTANT};
    for (const auto p : params) { key.imprint(*p); }
    key.imprint(return_type);
    if (is_variadic) { key.imprint(is_variadic); }
    key.imprint(conv);
    if (erased) { key.imprint(ERASED_FN_MARKER); }

    auto& fn{*pool[key]};
    fn.resolve_if<types::function>(params, return_type, false, is_variadic, conv, erased);
    return fn;
}

auto context::get_function_like(types::type_span        params,
                                types::type&            return_type,
                                bool                    has_self,
                                bool                    is_variadic,
                                ast::calling_convention conv,
                                bool                    erased) -> types::type& {
    if (!has_self) { return get_function(params, return_type, is_variadic, conv, erased); }

    types::key_t key{types::type_kind::FUNCTION, types::mut::CONSTANT};
    for (const auto p : params) { key.imprint(*p); }
    key.imprint(return_type);
    key.imprint(conv);
    auto& fn{*pool[key]};
    fn.resolve_if<types::function>(params, return_type, true, is_variadic, conv);
    return fn;
}

auto context::with_erasure(types::type& fn, bool erased) -> types::type& {
    const auto data{fn.get_data().as_opt<types::function>()};
    if (!data || data->erased == erased || data->has_self) { return fn; }
    // An erased callable's code is always ghoti's own, a trampoline when the function isn't
    const auto conv{erased ? ast::calling_convention::AUTO : data->conv};
    return get_function(data->params, data->return_type, data->is_variadic, conv, erased);
}

namespace {

// Keeps an unknown length's id apart from every element count
constexpr u64 UNKNOWN_LENGTH_MARKER{0x756e6b5f6c656e5f};

} // namespace

auto context::get_array(types::mut::mutability_modifiers mutability,
                        bool                             null_terminated,
                        types::element_count             size,
                        types::type&                     underlying) -> types::type& {
    const auto key{size.known() ? types::key_t{types::type_kind::ARRAY,
                                               mutability,
                                               null_terminated,
                                               *size.known(),
                                               underlying}
                                : types::key_t{types::type_kind::ARRAY,
                                               mutability,
                                               null_terminated,
                                               UNKNOWN_LENGTH_MARKER,
                                               size.id(),
                                               underlying}};
    auto&      type{*pool[key]};
    type.resolve_if<types::array>(underlying, size, null_terminated);
    return type;
}

auto context::get_vector(types::mut::mutability_modifiers mutability,
                         types::element_count             len,
                         types::type&                     lane) -> types::type& {
    const auto known{len.known()};
    auto&      type{*pool[known ? types::key_t{types::type_kind::VECTOR, mutability, *known, lane}
                                : types::key_t{types::type_kind::VECTOR,
                                               mutability,
                                               UNKNOWN_LENGTH_MARKER,
                                               len.id(),
                                               lane}]};
    type.resolve_if<types::vector>(lane, len);
    return type;
}

auto context::as_lane(types::type& t) -> types::type& {
    if (t.get_kind() == types::type_kind::POINTER) { return t; }
    return *pool.with_const(t, true);
}

auto context::with_lane(const types::type& t, types::type& lane) -> types::type& {
    const auto vec{vector_of(t)};
    if (!vec) { return lane; }
    return get_vector(t.get_key().get_mut(), vec->len, lane);
}

auto context::get_slice(types::mut::mutability_modifiers mutability,
                        bool                             null_terminated,
                        types::type&                     underlying,
                        stdx::option<types::alignment>   align) -> types::type& {
    auto& type{align ? *pool[{types::type_kind::SLICE,
                              mutability,
                              null_terminated,
                              underlying,
                              ALIGNMENT_MARKER + to_bytes(*align)}]
                     : *pool[{types::type_kind::SLICE, mutability, null_terminated, underlying}]};
    type.resolve_if<types::slice>(underlying, null_terminated, align);
    return type;
}

namespace {

constexpr u64 TUPLE_MARKER{0x5455504c45};     // tells a tuple's key from a declared struct's
constexpr u64 ANONYMOUS_MARKER{0x414e4f4e53}; // and an anonymous struct's from both

// A copy of `text` that lives as long as the context
[[nodiscard]] auto lasting(ghoti::arena& arena, std::string_view text) -> std::string_view {
    const auto chars{make_uninit_span<char>(arena, text.size())};
    std::ranges::copy(text, chars.begin());
    return {chars.data(), chars.size()};
}

// The structural struct of `elements`, a tuple when `names` is absent, resolved on first use
[[nodiscard]] auto
structural_struct(context&                                        ctx,
                  types::key_t                                    key,
                  gsl::span<const gsl::not_null<types::type*>>    elements,
                  stdx::option<gsl::span<const std::string_view>> names,
                  bool                                            is_extern,
                  gsl::span<const stdx::option<types::alignment>> alignments = {}) -> types::type& {
    auto& made{*ctx.pool[key]};
    if (made.is_resolved()) { return made; }

    const auto count{elements.size()};
    const auto fields{ctx.pool.get_many_pending(count)};
    const auto field_names{make_uninit_span<std::string_view>(ctx.arena, count)};
    const auto publics{make_uninit_span<bool>(ctx.arena, count)};
    const auto aligned{ctx.arena.make_span<stdx::option<types::alignment>>(count)};
    std::ranges::copy(alignments, aligned.begin());
    for (usize i{0}; i < count; ++i) {
        fields[i] = *elements[i];
        // A tuple's element is the field `0`, `1`, ...
        field_names[i] = lasting(ctx.arena, names ? std::string{(*names)[i]} : fmt::to_string(i));
        publics[i]     = true;
    }

    made.resolve<types::struct_t>(
        fields,
        gsl::span<const ast::struct_expr::field>{},
        ctx.pool.get_many_pending(0),
        ctx.modules.builtin_module(),
        is_extern,
        false,
        aligned,
        gsl::span<const std::string_view>{field_names},
        gsl::span<const bool>{publics},
        gsl::span<const gsl::span<const gsl::not_null<types::type*>>>{
            ctx.arena.make_span<gsl::span<const gsl::not_null<types::type*>>>(count)},
        stdx::option<types::type&>{},
        stdx::option<ast::node_id>{},
        !names.has_value(),
        true);
    return made;
}

} // namespace

auto context::get_tuple(gsl::span<const gsl::not_null<types::type*>>    elements,
                        bool                                            is_extern,
                        gsl::span<const stdx::option<types::alignment>> alignments)
    -> types::type& {
    ASSERT(alignments.empty() || alignments.size() == elements.size(),
           "a tuple's alignments name each element or none");
    types::key_t key{types::type_kind::STRUCT, types::mut::CONSTANT, TUPLE_MARKER, is_extern};
    for (usize i{0}; i < elements.size(); ++i) {
        key.imprint(*elements[i]);
        if (!alignments.empty() && alignments[i]) {
            key.imprint(static_cast<u64>(i + 1));
            key.imprint(static_cast<u64>(*alignments[i]));
        }
    }
    return structural_struct(*this, key, elements, stdx::none, is_extern, alignments);
}

auto context::get_anonymous_struct(gsl::span<const std::string_view>            names,
                                   gsl::span<const gsl::not_null<types::type*>> fields)
    -> types::type& {
    types::key_t key{types::type_kind::STRUCT, types::mut::CONSTANT, ANONYMOUS_MARKER};
    for (usize i{0}; i < fields.size(); ++i) {
        key.imprint(stdx::hasher{names[i]}.finalize());
        key.imprint(*fields[i]);
    }
    return structural_struct(*this, key, fields, names, false);
}

auto context::get_module(mod::module_t& imported) -> types::type& {
    auto& type{*pool[{types::type_kind::MODULE,
                      types::mut::CONSTANT,
                      std::filesystem::hash_value(imported.path)}]};
    type.resolve_if<types::module_t>(imported, imported.path);
    return type;
}

auto context::get_meta(types::type& instance) -> types::type& {
    auto& type{*pool[{types::type_kind::TYPE, types::mut::CONSTANT, &instance}]};
    type.resolve_if<types::meta_type>(instance);
    return type;
}

auto context::get_dyn(types::type& interface, types::type_span assoc_bindings) -> types::type& {
    types::key_t key{types::type_kind::DYN, types::mut::CONSTANT, &interface};
    for (usize i{0}; i < assoc_bindings.size(); ++i) {
        key.imprint(static_cast<u64>(i + 1));
        key.imprint(*assoc_bindings[i]);
    }
    auto& type{*pool[key]};
    type.resolve_if<types::dyn_t>(interface, assoc_bindings);
    return type;
}

auto context::get_bound(types::type&                                 interface,
                        gsl::span<const std::string_view>            names,
                        gsl::span<const gsl::not_null<types::type*>> types) -> types::type& {
    types::key_t key{types::type_kind::BOUND, types::mut::CONSTANT, &interface};
    for (usize i{0}; i < names.size(); ++i) {
        key.imprint(stdx::hasher{names[i]}.finalize());
        key.imprint(*types[i]);
    }
    auto& type{*pool[key]};
    if (!type.is_resolved()) {
        const auto kept_names{arena.make_span<std::string_view>(names.size())};
        const auto kept_types{pool.get_many_unsafe(types.size())};
        std::ranges::copy(names, kept_names.begin());
        std::ranges::copy(types, kept_types.begin());
        type.resolve<types::bound_t>(interface, kept_names, kept_types);
    }
    return type;
}

auto context::get_negated(types::type& interface) -> types::type& {
    types::key_t key{types::type_kind::BOUND, types::mut::CONSTANT, &interface};
    // No bound's names hash to this, which keeps `!I` apart from `I` with nothing pinned
    key.imprint(~u64{0});
    auto& type{*pool[key]};
    type.resolve_if<types::negated_t>(interface);
    return type;
}

auto context::make_frame(std::string_view name) -> types::type& {
    const auto id{frames_made++};
    auto&      type{*pool[{types::type_kind::FRAME, types::mut::CONSTANT, u64{id}}]};
    const auto kept_name{arena.make_span<char>(name.size())};
    std::ranges::copy(name, kept_name.begin());
    type.resolve<types::frame_t>(id,
                                 std::string_view{kept_name.data(), kept_name.size()},
                                 arena.make<types::frame_storage>());
    return type;
}

namespace {

auto inject_types(types::type_pool& pool) -> void {
    PROFILE_FUNCTION();
    const auto inject_type = [&](types::type_kind kind) -> void {
        auto& type{*pool[{kind, types::mut::CONSTANT}]};
        ASSERT(!type.is_resolved(), "Builtin types should only be resolved once");
        type.resolve<types::builtin_type>();
    };

    for (const auto kind : {types::type_kind::ISIZE,
                            types::type_kind::USIZE,
                            types::type_kind::F16,
                            types::type_kind::F32,
                            types::type_kind::F64,
                            types::type_kind::F80,
                            types::type_kind::F128,
                            types::type_kind::COMPTIME_INT,
                            types::type_kind::COMPTIME_FLOAT,
                            types::type_kind::ENUM_LITERAL,
                            types::type_kind::BOOL,
                            types::type_kind::VOID_,
                            types::type_kind::TYPE,
                            types::type_kind::AUTO,
                            types::type_kind::OPAQUE,
                            types::type_kind::UNDEFINED,
                            types::type_kind::NULLPTR,
                            types::type_kind::NORETURN}) {
        inject_type(kind);
    }
}

struct c_type_layout {
    types::c_int_type kind;
    u16               bits;
    bool              is_signed;
};

// `c_int` & co. are their own integer types, sized and signed as the target's C ABI says
auto inject_c_types(context& ctx, const target::target_facts& facts) -> void {
    auto&            pool{ctx.pool};
    const auto       long_bits{static_cast<u16>(facts.c_long_bits)};
    const std::array layouts{
        c_type_layout{types::c_int_type::CHAR, 8, facts.c_char_signed},
        c_type_layout{types::c_int_type::SHORT, 16, true},
        c_type_layout{types::c_int_type::USHORT, 16, false},
        c_type_layout{types::c_int_type::INT, 32, true},
        c_type_layout{types::c_int_type::UINT, 32, false},
        c_type_layout{types::c_int_type::LONG, long_bits, true},
        c_type_layout{types::c_int_type::ULONG, long_bits, false},
        c_type_layout{types::c_int_type::LONGLONG, 64, true},
        c_type_layout{types::c_int_type::ULONGLONG, 64, false},
    };
    for (const auto& layout : layouts) {
        const auto name{syntax::token_type::C_TYPE_NAMES[std::to_underlying(layout.kind) - 1]};
        auto&      type{*pool[{types::type_kind::INT,
                               types::mut::CONSTANT,
                               layout.bits,
                               layout.is_signed,
                               std::to_underlying(layout.kind)}]};
        type.resolve_if<types::integer>(layout.bits, layout.is_signed, layout.kind);
        ctx.c_types.insert_or_assign(name, &type);
    }
}

// `c_longdouble` is the target's `long double`: a float of that width, but its own type
auto inject_c_longdouble(context& ctx, const target::target_facts& facts) -> void {
    auto&      pool{ctx.pool};
    const auto kind{facts.c_longdouble_bits == 80    ? types::type_kind::F80
                    : facts.c_longdouble_bits == 128 ? types::type_kind::F128
                                                     : types::type_kind::F64};
    auto&      type{*pool[{kind, types::mut::CONSTANT, types::C_LONGDOUBLE_INSTANCE}]};
    type.resolve_if<types::builtin_type>();
    type.set_instance_id(types::C_LONGDOUBLE_INSTANCE);
    ctx.c_types.insert_or_assign(syntax::token_type::C_LONGDOUBLE_NAME, &type);
}

INCBIN(builtin_mod, "builtin.gh");
const std::string_view BUILTIN_MODULE_SOURCE{reinterpret_cast<const char*>(g_builtin_mod_data),
                                             g_builtin_mod_size};

// A generated name that can't be a bare identifier is written as a raw one: `@"64bit"`
[[nodiscard]] auto generated_identifier(std::string_view name) -> std::string {
    const bool int_like{name.size() > 1 && (name.front() == 'i' || name.front() == 'u') &&
                        std::ranges::all_of(stdx::string::substr(name, 1),
                                            [](char c) { return c >= '0' && c <= '9'; })};
    const bool plain{!name.empty() && (name.front() < '0' || name.front() > '9') && !int_like &&
                     !syntax::get_keyword_opt(name) && std::ranges::all_of(name, [](char c) {
                         return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                (c >= '0' && c <= '9') || c == '_';
                     })};
    return plain ? std::string{name} : fmt::format("@\"{}\"", name);
}

// `builtin.CompileError`, which has a variant for each code the analysis reports, in their order
[[nodiscard]] auto compile_error_source() -> std::string {
    std::string out{R"(
/// The code of an error the compiler's analysis reports, as `@compileErrors` gives them.
///
/// A variant is the printed code in lower case: `error[MOVE_ONLY_COPY]` is `.move_only_copy`.
/// The codes are less stable than the rest of the language, and one may be renamed, split or
/// merged between releases.
pub const CompileError = enum : u8 {
)"};
    for (const auto code : magic_enum::enum_values<error>()) {
        out += fmt::format("    {},\n", generated_identifier(compile_error_variant(code)));
    }
    out += "};\n";
    return out;
}

// The `builtin` declarations that depend on the target CPU: the target architecture family's
// feature enum, also named `CpuFeature`, and `cpu`, the CPU code is generated for
[[nodiscard]] auto cpu_builtin_source(const target::target_options& target_opts) -> std::string {
    // Only the target's own family: code naming another architecture's features sits behind an
    // `@cfg` that removes it, and resolving every family's enum would slow every compilation
    const auto  cpu{target::resolve_target_cpu(target_opts)};
    const auto  target_family{target::target_info::resolve(target_opts.triple_str).cpu_family};
    std::string out;
    if (target_family) {
        const auto& f{*target_family};
        out += fmt::format("\npub const {} = struct {{\n"
                           "    /// {} CPU features, named as LLVM names them with `-` and `.` as "
                           "`_`\n"
                           "    pub const Feature = enum : u16 {{\n",
                           f.name,
                           f.name);
        for (usize i{0}; i < f.ghoti_names.size(); ++i) {
            out += fmt::format("        /// {} (LLVM: `{}`)\n        {},\n",
                               f.descriptions[i],
                               f.llvm_names[i],
                               generated_identifier(f.ghoti_names[i]));
        }
        out += "    };\n};\n";
    }

    const usize      feature_count{target_family ? target_family->ghoti_names.size() : 0};
    const usize      word_count{std::max<usize>(1, (feature_count + 63) / 64)};
    std::vector<u64> words(word_count, 0);
    if (target_family && cpu) {
        for (const auto& name : cpu->enabled) {
            const auto at{std::ranges::find(target_family->ghoti_names, name)};
            if (at == target_family->ghoti_names.end()) { continue; }
            const auto index{static_cast<usize>(at - target_family->ghoti_names.begin())};
            words[index / 64] |= u64{1} << (index % 64);
        }
    }

    out += fmt::format(
        R"(
/// The target architecture's CPU features
pub const CpuFeature = {0};

/// A set of the target architecture's `CpuFeature`s
pub const CpuFeatureSet = struct {{
    pub words: [{1}]u64 = .{{ {2} }},

    pub const has = fn(&self, feature: CpuFeature): bool {{
        let index = @as(usize, @backingInt(feature));
        return (self.words[index / 64] >> @intCast(u64, index % 64)) & 1 == 1;
    }};

    pub const set = fn(&mut self, feature: CpuFeature, enabled: bool): void {{
        let index = @as(usize, @backingInt(feature));
        let bit = @as(u64, 1) << @intCast(u64, index % 64);
        if (enabled) {{
            self.words[index / 64] |= bit;
        }} else {{
            self.words[index / 64] &= ~bit;
        }}
    }};
}};

/// A CPU model and the features code for it may use
pub const Cpu = struct {{
    pub model: []'static u8,
    pub features: CpuFeatureSet,

    pub const has = fn(&self, feature: CpuFeature): bool {{
        return self.features.has(feature);
    }};
}};

/// The CPU code is generated for: `--cpu` (`generic` unless given) and `--features`
pub const cpu: Cpu = .{{
    .model = "{3}",
    .features = .{{ .words = .{{ {4} }} }},
}};
)",
        target_family ? fmt::format("{}.Feature", target_family->name)
                      : std::string{"enum : u16 { _ }"},
        word_count,
        fmt::join(std::vector<std::string>(word_count, "0"), ", "),
        cpu ? cpu->model : target_opts.cpu,
        fmt::join(words | std::views::transform([](u64 w) { return fmt::format("0x{:x}", w); }),
                  ", "));
    return out;
}

} // namespace

auto compile_error_variant(error code) -> std::string {
    return std::string{string_utils::lowercase_str<64>(magic_enum::enum_name(code)).view()};
}

auto builtin_module_source(const target::target_options& target_opts) -> std::string {
    static const std::string compile_errors{compile_error_source()};
    return fmt::format(
        "{}{}{}", BUILTIN_MODULE_SOURCE, compile_errors, cpu_builtin_source(target_opts));
}

context::context(mod::module_manager& modules,
                 std::ostream&        error_stream,
                 stdx::option<bool>   in_terminal,
                 const context&       parent) noexcept
    : modules{modules}, arena{modules.arena()}, pool{arena, parent.pool},
      declared_types{parent.declared_types}, nominals_declared{parent.nominals_declared},
      frames_made{parent.frames_made}, diags{in_terminal}, error_stream{error_stream},
      target_opts{parent.target_opts}, target_info{parent.target_info},
      user_main_name{parent.user_main_name}, runtime_safety{parent.runtime_safety},
      move_only_types{parent.move_only_types}, drop_types{parent.drop_types},
      drop_impl_types{parent.drop_impl_types}, must_release_types{parent.must_release_types},
      entry_point{parent.entry_point}, testing{parent.testing}, link_libc{parent.link_libc},
      test_filters{parent.test_filters}, features{parent.features},
      declared_features{parent.declared_features}, build_mode{parent.build_mode},
      warnings{parent.warnings},
      user_type_names{*arena.make<types::type_name_map>(parent.user_type_names)},
      applied_impls{parent.applied_impls}, shown_borrows{parent.shown_borrows},
      eval_unroll_limit{parent.eval_unroll_limit}, eval_step_limit{parent.eval_step_limit},
      eval_heap_limit{parent.eval_heap_limit}, comptime_seed{parent.comptime_seed},
      c_types{parent.c_types}, prelude_injected{parent.prelude_injected} {}

auto context::freeze() -> void { pool.intern().freeze(); }

auto context::inject_prelude() -> void {
    PROFILE_FUNCTION();
    if (prelude_injected) { return; }
    prelude_injected = true;

    inject_types(pool);
    const auto& facts{target_info.facts};
    inject_c_types(*this, facts);
    inject_c_longdouble(*this, facts);
    DISCARD(modules.get_or_create_builtin_module(builtin_module_source(target_opts)));
}

auto context::get_char_constant() -> types::type& {
    auto& type{*pool[{
        types::type_kind::COMPTIME_INT, types::mut::CONSTANT, types::CHAR_CONSTANT_BITS, false}]};
    if (!type.is_resolved()) { type.resolve<types::builtin_type>(); }
    return type;
}

auto context::default_concrete(types::type& t) -> types::type& {
    switch (t.get_kind()) {
    case types::type_kind::COMPTIME_INT:
        if (t.get_key().get_int_bits() == types::CHAR_CONSTANT_BITS) {
            return get_int(types::CHAR_CONSTANT_BITS, false);
        }
        return get_int(32, true);
    case types::type_kind::COMPTIME_FLOAT: return get_builtin_resolved_type(types::type_kind::F64);
    default:                               return t;
    }
}

auto context::get_builtin_resolved_type(types::type_kind kind) -> types::type& {
    auto& type{*pool[{kind, types::mut::CONSTANT}]};
    ASSERT(type.is_resolved(), "Builtin type was not already resolved");
    return type;
}

auto context::backing_int_type(const types::type& t, u32 ptr_bits) -> stdx::option<types::type&> {
    const auto& data{t.get_data()};
    if (const auto en{data.as_opt<types::enum_t>()}) { return en->underlying; }
    if (const auto st{data.as_opt<types::struct_t>()}; st && st->is_bit_packed()) {
        if (st->backing) { return st->backing; }
        if (const auto bits{packed_backing_bits(*st, ptr_bits)}) {
            return get_int(static_cast<u16>(*bits), false);
        }
    }
    if (const auto un{data.as_opt<types::union_t>()}) {
        if (un->is_bit_packed()) {
            if (un->backing) { return un->backing; }
            if (const auto bits{packed_union_backing_bits(*un, ptr_bits)}) {
                return get_int(static_cast<u16>(*bits), false);
            }
        } else if (!un->is_untagged && !un->is_c_abi) {
            return get_int(32, true);
        }
    }
    return stdx::none;
}

auto context::store_mismatch_message(const types::type& from,
                                     const types::type& to,
                                     u32                ptr_bits) const -> std::string {
    const auto from_name{type_display_name(from)};
    const auto to_name{type_display_name(to)};
    auto       message{fmt::format("Cannot assign '{}' to '{}'", from_name, to_name)};
    if (const auto reason{cast_rejection_reason(from, to, ptr_bits, user_type_names)}) {
        message += fmt::format(" ({})", *reason);
    } else if (from_name == to_name) {
        message += " (they are distinct types that share a name)";
    }
    return message;
}

auto context::type_display_name(const types::type& t) const -> std::string {
    gsl::not_null<const types::type*> denoted{&t};
    if (denoted->get_kind() == types::type_kind::TYPE) {
        if (const auto meta{denoted->get_data().as_opt<types::meta_type>()}) {
            denoted = &meta->instance;
        }
    }

    return denoted->to_string(&user_type_names);
}

auto context::read_embed_file(const std::filesystem::path& path)
    -> stdx::option<const std::string&> {
    const auto key{path.string()};
    if (const auto it{embed_cache.find(key)}; it != embed_cache.end()) {
        if (it->second) { return *it->second; }
        return stdx::none;
    }

    std::ifstream file{path, std::ios::binary};
    if (!file.is_open()) {
        embed_cache[key] = stdx::none;
        return stdx::none;
    }
    return embed_cache[key].emplace(string_utils::read_stream(file));
}

} // namespace ghoti::sema
