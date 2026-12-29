#include "sema/uir/uir.hh"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gsl/span>
#include <magic_enum/magic_enum.hpp>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "ast/attributes.hh"
#include "ast/id.hh"
#include "module/sema/error.hh"
#include "syntax/builtins.hh"

namespace ghoti::sema::uir {

namespace {

using enum field_kind;

[[nodiscard]] auto describe_conv(u32 value) -> std::string_view {
    return magic_enum::enum_name(static_cast<ast::calling_convention>(value));
}

[[nodiscard]] auto describe_modifier(u32 value) -> std::string_view {
    return magic_enum::enum_name(static_cast<ast::type_modifier::modifier>(value));
}

[[nodiscard]] auto describe_builtin(u32 value) -> std::string_view {
    return syntax::builtin_name(static_cast<syntax::builtin_t>(value));
}

[[nodiscard]] auto describe_union_tag(u32 value) -> std::string_view {
    return magic_enum::enum_name(static_cast<union_tag>(value));
}

[[nodiscard]] auto describe_attribute(u32 value) -> std::string_view {
    return ast::attribute_spec_of(static_cast<ast::attribute_kind>(value)).name;
}

[[nodiscard]] auto describe_unwrap(u32 value) -> std::string_view {
    return magic_enum::enum_name(static_cast<unwrap_kind>(value));
}

// Bit names, indexed by bit position
constexpr auto INT_FLAGS{std::to_array<std::string_view>({"signed", "size", "char", "big"})};
constexpr auto PTR_FLAGS{std::to_array<std::string_view>({"mut",
                                                          "volatile",
                                                          "poly",
                                                          "sentinel",
                                                          "place",
                                                          "len_absent",
                                                          "",
                                                          "",
                                                          "proven",
                                                          "reborrow",
                                                          "lenient",
                                                          "prelude",
                                                          "from_ptr"})};
constexpr auto FN_FLAGS{std::to_array<std::string_view>({"variadic",
                                                         "extern",
                                                         "dyn_fn",
                                                         "impl_fn",
                                                         "explicit_conv",
                                                         "type_expr",
                                                         "testing",
                                                         "bodyless",
                                                         "has_errdefer",
                                                         "generator",
                                                         "async"})};
constexpr auto ATTR_FLAGS{std::to_array<std::string_view>({"reads_params"})};
constexpr auto IMPL_FLAGS{std::to_array<std::string_view>({"derived", "negative"})};
constexpr auto AGG_FLAGS{std::to_array<std::string_view>(
    {"extern", "packed", "opaque", "pinned", "move_only", "declared", "must_release"})};
constexpr auto TUPLE_FLAGS{std::to_array<std::string_view>({"extern", "spread"})};
constexpr auto AWAIT_FLAGS{std::to_array<std::string_view>({"", "", "", "", "place", "cleanup"})};
constexpr auto ENUM_FLAGS{
    std::to_array<std::string_view>({"non_exhaustive", "move_only", "must_release"})};
constexpr auto PARAM_FLAGS{std::to_array<std::string_view>({"comptime",
                                                            "comptime_written",
                                                            "pack",
                                                            "self",
                                                            "discarded",
                                                            "written",
                                                            "releases",
                                                            "invalidates",
                                                            "ends_contents",
                                                            "on_success"})};
constexpr auto RANGE_FLAGS{std::to_array<std::string_view>({"inclusive", "", "", "", "place"})};
constexpr auto LOOP_FLAGS{
    std::to_array<std::string_view>({"unroll", "do_while", "unwraps", "has_cond"})};
constexpr auto TEMPS_FLAGS{std::to_array<std::string_view>({"ends", "keeps"})};
constexpr auto MATCH_FLAGS{
    std::to_array<std::string_view>({"comptime", "binding", "subjects", "capture", "unroll"})};
constexpr auto PUBLIC_FLAGS{
    std::to_array<std::string_view>({"pub", "mut", "pub_mod", "pub_package"})};
constexpr auto FIELD_FLAGS{
    std::to_array<std::string_view>({"pub", "mut", "pub_mod", "pub_package"})};
constexpr auto SIGNED_FLAGS{std::to_array<std::string_view>({"signed"})};
constexpr auto ASM_OPTIONS{
    std::to_array<std::string_view>({"volatile", "noreturn", "intel", "att", "align_stack"})};

constexpr std::array CAPTURE_ITEMS{field{REF, "value"}, field{U32, "by_ref"}, field{STR, "name"}};
constexpr std::array SUBJECT_ITEMS{field{REF, "value"}, field{STR, "name"}};
constexpr std::array DECL_ITEMS{field{DECL, "decl"}};
constexpr std::array NAME_ITEMS{field{STR, "name"}};
constexpr std::array OPERAND_BODY_ITEMS{field{BODY, "operand"}};
constexpr std::array BINDING_ITEMS{field{STR, "name"}, field{REF, "type"}};
constexpr std::array STRUCT_FIELD_ITEMS{field{STR, "name"},
                                        field{U32, "flags", {}, FIELD_FLAGS},
                                        field{BODY, "type"},
                                        field{BODY, "default"},
                                        field{BODY, "attrs"}};
constexpr std::array UNION_FIELD_ITEMS{
    field{STR, "name"}, field{BODY, "type"}, field{BODY, "attrs"}};
constexpr std::array ENUM_VALUE_ITEMS{field{STR, "name"}, field{BODY, "value"}};
constexpr std::array ASSOC_ITEMS{field{STR, "name"}, field{BODY, "type"}, field{BODY, "default"}};
constexpr std::array METHOD_ITEMS{field{STR, "name"},
                                  field{U32, "flags", {}, PUBLIC_FLAGS},
                                  field{BODY, "signature"},
                                  field{BODY, "attrs"}};
constexpr std::array INIT_ITEMS{field{STR, "name"}, field{REF, "value"}};
constexpr std::array ASM_OPERAND_ITEMS{field{STR, "constraint"}, field{REF, "value"}};
constexpr std::array ARM_ITEMS{field{REFS, "patterns"},
                               field{BODY, "pattern_body"},
                               field{BODY, "guard"},
                               field{BODY, "body"}};
constexpr std::array PAT_INIT_ITEMS{field{STR, "name"}, field{REF, "pattern"}};
constexpr std::array IMPL_BOUND_ITEMS{field{U32, "param"}, field{REFS, "interfaces"}};
constexpr std::array REQUIREMENT_ITEMS{field{BODY, "interface"}};
constexpr std::array WHERE_ITEMS{field{BODY, "subject"}, field{BODY, "bound"}};
constexpr std::array RETURN_BOUND_ITEMS{field{BODY, "bound"}};
constexpr std::array GEN_YIELD{field{REF, "operand"}, field{BODY, "cancel"}};
constexpr std::array AWAIT_FUTURE{
    field{REF, "operand"}, field{U32, "flags", {}, AWAIT_FLAGS}, field{BODY, "cancel"}};
constexpr std::array AWAIT_ITERABLES{field{REFS, "iterables"}};

constexpr std::array INT_LIT{
    field{WORDS, "limbs"}, field{U32, "width"}, field{U32, "flags", {}, INT_FLAGS}};
constexpr std::array FLOAT_LIT{field{WORDS, "bits"}, field{U32, "width"}};
constexpr std::array BOOL_OP{field{REF, "lhs"}, field{BODY, "rhs"}, field{INST, "lhs_start"}};
constexpr std::array INT_TYPE{field{U32, "bits"}, field{U32, "flags", {}, SIGNED_FLAGS}};
constexpr std::array ELEM_TYPE{field{REF, "elem"}, field{U32, "flags", {}, PTR_FLAGS}};
constexpr std::array ALIGNED_ELEM_TYPE{
    field{REF, "elem"}, field{U32, "flags", {}, PTR_FLAGS}, field{REF, "alignment"}};
constexpr std::array ARRAY_TYPE{
    field{REF, "len"}, field{REF, "elem"}, field{U32, "flags", {}, PTR_FLAGS}};
constexpr std::array FN_TYPE{field{REFS, "params"},
                             field{LIST, "names", NAME_ITEMS},
                             field{REF, "ret"},
                             field{U32, "conv", {}, {}, describe_conv},
                             field{U32, "flags", {}, FN_FLAGS}};
constexpr std::array TUPLE_TYPE{field{REFS, "elements"}, field{U32, "flags", {}, TUPLE_FLAGS}};
constexpr std::array DYN_TYPE{field{REF, "interface"}, field{LIST, "bindings", BINDING_ITEMS}};
constexpr std::array DERIVE_ITEMS{field{BODY, "impl"}};
constexpr std::array STRUCT_DECL{field{U32, "flags", {}, AGG_FLAGS},
                                 field{BODY, "backing"},
                                 field{LIST, "captures", CAPTURE_ITEMS},
                                 field{LIST, "fields", STRUCT_FIELD_ITEMS},
                                 field{LIST, "decls", DECL_ITEMS},
                                 field{LIST, "derives", DERIVE_ITEMS},
                                 field{BODY, "released_when"}};
constexpr std::array UNION_DECL{field{U32, "flags", {}, AGG_FLAGS},
                                field{U32, "tag", {}, {}, describe_union_tag},
                                field{BODY, "tag_type"},
                                field{BODY, "backing"},
                                field{LIST, "captures", CAPTURE_ITEMS},
                                field{LIST, "fields", UNION_FIELD_ITEMS},
                                field{LIST, "decls", DECL_ITEMS},
                                field{LIST, "derives", DERIVE_ITEMS},
                                field{BODY, "released_when"}};
constexpr std::array ENUM_DECL{field{U32, "flags", {}, ENUM_FLAGS},
                               field{BODY, "underlying"},
                               field{LIST, "captures", CAPTURE_ITEMS},
                               field{LIST, "values", ENUM_VALUE_ITEMS},
                               field{LIST, "decls", DECL_ITEMS},
                               field{LIST, "derives", DERIVE_ITEMS},
                               field{BODY, "released_when"}};
constexpr std::array INTERFACE_DECL{field{LIST, "captures", CAPTURE_ITEMS},
                                    field{BODY, "header"},
                                    field{LIST, "assoc_types", ASSOC_ITEMS},
                                    field{LIST, "assoc_consts", ASSOC_ITEMS},
                                    field{LIST, "methods", METHOD_ITEMS},
                                    field{LIST, "requirements", REQUIREMENT_ITEMS}};
constexpr std::array FIELD_ACCESS{
    field{REF, "object"}, field{STR, "name"}, field{U32, "flags", {}, PTR_FLAGS}};
constexpr std::array FIELD_PTR{
    field{REF, "object"}, field{STR, "name"}, field{U32, "flags", {}, PTR_FLAGS}};
constexpr std::array ELEM_PTR{
    field{REF, "object"}, field{REF, "index"}, field{U32, "flags", {}, PTR_FLAGS}};
constexpr std::array SLICE{
    field{REF, "object"}, field{REF, "lo"}, field{REF, "hi"}, field{U32, "flags", {}, RANGE_FLAGS}};
constexpr std::array PARAM{field{STR, "name"},
                           field{BODY, "type"},
                           field{BODY, "default"},
                           field{U32, "flags", {}, PARAM_FLAGS},
                           field{U32, "modifier", {}, {}, describe_modifier}};
constexpr std::array BIND{
    field{STR, "name"}, field{U32, "slot"}, field{U32, "modifier", {}, {}, describe_modifier}};
constexpr std::array ALLOC{field{STR, "name"}, field{REF, "type"}, field{BODY, "attrs"}};
constexpr std::array LET_VALUE{
    field{STR, "name"}, field{REF, "type"}, field{REF, "init"}, field{BODY, "attrs"}};
constexpr std::array CONST_LOCAL{
    field{STR, "name"}, field{REF, "type"}, field{BODY, "value"}, field{BODY, "attrs"}};
constexpr std::array REF_OF{field{REF, "operand"}, field{U32, "flags", {}, PTR_FLAGS}};
constexpr std::array INIT_STRUCT{field{REF, "type"}, field{LIST, "fields", INIT_ITEMS}};
constexpr std::array WITH_INIT{field{REF, "base"}, field{LIST, "fields", INIT_ITEMS}};
constexpr std::array INIT_ARRAY{
    field{REF, "type"}, field{REFS, "values"}, field{WORDS, "pack_mask"}};
constexpr std::array ARRAY_LIT{field{REF, "len"},
                               field{REF, "elem"},
                               field{U32, "flags", {}, PTR_FLAGS},
                               field{REFS, "items"}};
constexpr std::array RANGE{
    field{REF, "lo"}, field{REF, "hi"}, field{U32, "flags", {}, RANGE_FLAGS}};
constexpr std::array CALL{
    field{REF, "callee"}, field{REF, "modifier"}, field{REFS, "args"}, field{WORDS, "pack_mask"}};
constexpr std::array FIELD_CALL{field{REF, "object"},
                                field{STR, "name"},
                                field{U32, "flags", {}, RANGE_FLAGS},
                                field{REF, "modifier"},
                                field{REFS, "args"},
                                field{WORDS, "pack_mask"},
                                field{INST, "args_start"}};
constexpr std::array BUILTIN{field{U32, "builtin", {}, {}, describe_builtin}, field{REFS, "args"}};
constexpr std::array TYPE_OF{field{LIST, "operands", OPERAND_BODY_ITEMS}};
constexpr std::array DEFERRED{field{BODY, "body"}};
constexpr std::array RELEASE{field{BODY, "body"}};
constexpr std::array GEN_START{field{BODY, "cancel"}};
constexpr std::array DROPS{field{REF, "carried"}, field{REFS, "locals"}};
constexpr std::array DROP_TEMPS{
    field{REF, "temps"}, field{REFS, "carried"}, field{U32, "flags", {}, TEMPS_FLAGS}};
constexpr std::array DROP_SUBJECT{field{REF, "of"}, field{U32, "arm"}};
constexpr std::array PROBE{field{U32, "builtin", {}, {}, describe_builtin},
                           field{WORDS, "lowering_errors"},
                           field{BODY, "body"}};
constexpr std::array ASM{field{STR, "template"},
                         field{REF, "result_type"},
                         field{LIST, "outputs", ASM_OPERAND_ITEMS},
                         field{LIST, "inputs", ASM_OPERAND_ITEMS},
                         field{LIST, "clobbers", NAME_ITEMS},
                         field{U32, "options", {}, ASM_OPTIONS}};
constexpr std::array BLOCK{field{STR, "label"}, field{BODY, "body"}};
constexpr std::array BLOCK_COMPTIME{field{STR, "label"}, field{BODY, "body"}};
constexpr std::array LOOP{field{STR, "label"},
                          field{U32, "flags", {}, LOOP_FLAGS},
                          field{BODY, "cond"},
                          field{BODY, "body"},
                          field{BODY, "cont"},
                          field{BODY, "else"}};
constexpr std::array FOR_ITER{field{STR, "label"},
                              field{U32, "flags", {}, LOOP_FLAGS},
                              field{REFS, "iterables"},
                              field{BODY, "body"},
                              field{BODY, "else"},
                              field{BODY, "cursors"}};
constexpr std::array CONDBR{field{REF, "cond"}, field{BODY, "then"}, field{BODY, "else"}};
constexpr std::array EVAL_BRANCH{field{BODY, "comptime"}, field{BODY, "runtime"}};
constexpr std::array UNWRAP_BRANCH{field{REF, "operand"}, field{BODY, "then"}, field{BODY, "else"}};
constexpr std::array MATCH{field{REF, "operand"},
                           field{U32, "flags", {}, MATCH_FLAGS},
                           field{LIST, "subjects", SUBJECT_ITEMS},
                           field{INDEX, "catch_all"},
                           field{LIST, "arms", ARM_ITEMS}};
constexpr std::array PAT_CAPTURE{field{STR, "name"},
                                 field{U32, "slot"},
                                 field{U32, "modifier", {}, {}, describe_modifier},
                                 field{REF, "pattern"}};
constexpr std::array PAT_VALUE{field{BODY, "value"}};
constexpr std::array PAT_RANGE{
    field{BODY, "lo"}, field{BODY, "hi"}, field{U32, "flags", {}, RANGE_FLAGS}};
constexpr std::array PAT_INIT{field{BODY, "type"}, field{LIST, "entries", PAT_INIT_ITEMS}};
constexpr std::array PAT_CALL{field{BODY, "callee"}, field{REFS, "args"}};
constexpr std::array UNWRAP{
    field{REF, "operand"}, field{U32, "kind", {}, {}, describe_unwrap}, field{BODY, "failure"}};
constexpr std::array FUNC{field{BODY, "params"},
                          field{BODY, "ret"},
                          field{BODY, "body"},
                          field{U32, "conv", {}, {}, describe_conv},
                          field{U32, "flags", {}, FN_FLAGS},
                          field{BODY, "attrs"},
                          field{LIST, "impl_bounds", IMPL_BOUND_ITEMS},
                          field{LIST, "where", WHERE_ITEMS},
                          field{LIST, "return_bound", RETURN_BOUND_ITEMS}};
constexpr std::array RECEIVER_ITEMS{field{U32, "capture"}, field{STR, "method"}};
constexpr std::array CLOSURE{field{REF, "func"},
                             field{LIST, "captures", CAPTURE_ITEMS},
                             field{LIST, "receivers", RECEIVER_ITEMS}};
constexpr std::array ATTRIBUTE{field{U32, "kind", {}, {}, describe_attribute},
                               field{REFS, "args"},
                               field{U32, "flags", {}, ATTR_FLAGS}};
constexpr std::array IMPL_DECL{field{BODY, "params"},
                               field{BODY, "interface"},
                               field{BODY, "target"},
                               field{LIST, "decls", DECL_ITEMS},
                               field{LIST, "where", WHERE_ITEMS},
                               field{U32, "flags", {}, IMPL_FLAGS}};

// How an INDEX field stores none
constexpr u32 ABSENT_INDEX{~u32{0}};

[[nodiscard]] auto skip_record(const module_t& mod, gsl::span<const field> schema, u32 at) -> u32 {
    const auto extra{mod.extra()};
    for (const auto& f : schema) {
        switch (f.kind) {
        case REF:
        case U32:
        case DECL:
        case INDEX:
        case INST:  at += 1; break;
        case STR:   at += 2; break;
        case BODY:
        case REFS:
        case WORDS: at += 1 + extra[at]; break;
        case LIST:  {
            const auto n{extra[at++]};
            for (u32 i{0}; i < n; ++i) { at = skip_record(mod, f.items, at); }
            break;
        }
        }
    }
    return at;
}

} // namespace

auto payload_of(tag t) noexcept -> payload_kind {
    switch (t) {
#define UIR_TAG(name, payload) \
    case tag::name: return payload_kind::payload;
#include "sema/uir/tags.def"
#undef UIR_TAG
    }
    return payload_kind::NONE;
}

auto tag_name(tag t) noexcept -> std::string_view {
    switch (t) {
#define UIR_TAG(name, payload) \
    case tag::name: return #name;
#include "sema/uir/tags.def"
#undef UIR_TAG
    }
    return "?";
}

auto well_known_name(well_known w) noexcept -> std::string_view {
    switch (w) {
#define UIR_WELL_KNOWN_NAME(name) \
    case well_known::name: return #name;
        FOREACH_UIR_WELL_KNOWN(UIR_WELL_KNOWN_NAME)
#undef UIR_WELL_KNOWN_NAME
    }
    return "?";
}

auto schema_of(tag t) noexcept -> gsl::span<const field> {
    switch (t) {
    case tag::int_lit:            return INT_LIT;
    case tag::float_lit:          return FLOAT_LIT;
    case tag::bool_and:
    case tag::bool_or:            return BOOL_OP;
    case tag::int_type:           return INT_TYPE;
    case tag::ptr_type:
    case tag::ref_type:
    case tag::slice_type:         return ELEM_TYPE;
    case tag::ptr_type_aligned:
    case tag::slice_type_aligned: return ALIGNED_ELEM_TYPE;
    case tag::array_type:         return ARRAY_TYPE;
    case tag::fn_type:            return FN_TYPE;
    case tag::tuple_type:         return TUPLE_TYPE;
    case tag::dyn_type:
    case tag::bound_type:         return DYN_TYPE;
    case tag::gen_yield:          return GEN_YIELD;
    case tag::await_future:       return AWAIT_FUTURE;
    case tag::await_iterables:    return AWAIT_ITERABLES;
    case tag::struct_decl:        return STRUCT_DECL;
    case tag::union_decl:         return UNION_DECL;
    case tag::enum_decl:          return ENUM_DECL;
    case tag::interface_decl:     return INTERFACE_DECL;
    case tag::field_val:          return FIELD_ACCESS;
    case tag::field_ptr:          return FIELD_PTR;
    case tag::elem_ptr:           return ELEM_PTR;
    case tag::slice:              return SLICE;
    case tag::param:              return PARAM;
    case tag::bind:               return BIND;
    case tag::alloc_mut:
    case tag::alloc_comptime:     return ALLOC;
    case tag::let_value:          return LET_VALUE;
    case tag::const_local:        return CONST_LOCAL;
    case tag::ref_of:
    case tag::address_of:         return REF_OF;
    case tag::init_struct:        return INIT_STRUCT;
    case tag::with_init:          return WITH_INIT;
    case tag::init_array:         return INIT_ARRAY;
    case tag::array_lit:          return ARRAY_LIT;
    case tag::range:              return RANGE;
    case tag::call:               return CALL;
    case tag::field_call:         return FIELD_CALL;
    case tag::builtin:            return BUILTIN;
    case tag::type_of:            return TYPE_OF;
    case tag::deferred:           return DEFERRED;
    case tag::release:            return RELEASE;
    case tag::gen_start:          return GEN_START;
    case tag::drops:              return DROPS;
    case tag::drop_temps:         return DROP_TEMPS;
    case tag::drop_subject:       return DROP_SUBJECT;
    case tag::probe:              return PROBE;
    case tag::asm_expr:           return ASM;
    case tag::block:              return BLOCK;
    case tag::block_comptime:     return BLOCK_COMPTIME;
    case tag::loop:               return LOOP;
    case tag::for_iter:           return FOR_ITER;
    case tag::condbr:
    case tag::condbr_comptime:    return CONDBR;
    case tag::eval_branch:        return EVAL_BRANCH;
    case tag::unwrap_branch:      return UNWRAP_BRANCH;
    case tag::match:              return MATCH;
    case tag::pat_capture:        return PAT_CAPTURE;
    case tag::pat_value:          return PAT_VALUE;
    case tag::pat_range:          return PAT_RANGE;
    case tag::pat_init:           return PAT_INIT;
    case tag::pat_call:           return PAT_CALL;
    case tag::unwrap:             return UNWRAP;
    case tag::func:               return FUNC;
    case tag::closure:            return CLOSURE;
    case tag::impl_decl:          return IMPL_DECL;
    case tag::attribute:          return ATTRIBUTE;
    default:                      return {};
    }
}

// A shared empty body, so a decl or record with no body points at a zero length
module_t::module_t() { extra_.emplace_back(0); }

auto module_t::body(stdx::option<body_ref> at) const noexcept -> gsl::span<const inst_id> {
    const auto start{std::to_underlying(*at.raw())};
    const auto words{gsl::span<const u32>{extra_}.subspan(start + 1, extra_[start])};
    return {reinterpret_cast<const inst_id*>(words.data()), words.size()};
}

auto module_t::namespace_of(stdx::option<inst_id> owner) const
    -> stdx::option<const namespace_info&> {
    if (!owner) { return root_; }
    if (const auto it{namespaces_.find(*owner)}; it != namespaces_.end()) { return it->second; }
    return stdx::none;
}

auto module_t::declaring_decl(inst_id aggregate) const -> stdx::option<decl_id> {
    for (u32 i{0}; i < decls_.size(); ++i) {
        const auto& d{decls_[i]};
        if (d.kind != decl_kind::VALUE) { continue; }
        const auto value{body(d.value_body)};
        if (value.empty() || tag_of(value.back()) != tag::yield) { continue; }
        if (as_inst(data_of(value.back()).un.operand) == aggregate) { return decl_id{i}; }
    }
    return stdx::none;
}

auto module_t::add(tag t, data d, source src) -> inst_id {
    const inst_id inst{instruction_count()};
    tags_.emplace_back(t);
    datas_.emplace_back(d);
    srcs_.emplace_back(src);
    return inst;
}

auto module_t::reserve(source src) -> inst_id {
    return add(tag::unreachable, data{.int_value = 0}, std::move(src));
}

auto module_t::set(inst_id inst, tag t, data d) noexcept -> void {
    tags_[std::to_underlying(inst)]  = t;
    datas_[std::to_underlying(inst)] = d;
}

auto module_t::intern(std::string_view text) -> string_ref {
    if (const auto it{string_lut_.find(text)}; it != string_lut_.end()) { return it->second; }
    const string_ref added{static_cast<u32>(strings_.size()), static_cast<u32>(text.size())};
    strings_.append(text);
    string_lut_.emplace(std::string{text}, added);
    return added;
}

auto module_t::append_extra(gsl::span<const u32> words) -> u32 {
    const auto at{static_cast<u32>(extra_.size())};
    extra_.insert(extra_.end(), words.begin(), words.end());
    return at;
}

auto module_t::add_body(gsl::span<const inst_id> instructions) -> stdx::option<body_ref> {
    if (instructions.empty()) { return stdx::none; }
    const body_ref at{static_cast<u32>(extra_.size())};
    extra_.emplace_back(static_cast<u32>(instructions.size()));
    for (const auto inst : instructions) { extra_.emplace_back(std::to_underlying(inst)); }
    return at;
}

auto module_t::add_decl(decl d) -> decl_id {
    decls_.emplace_back(d);
    return decl_id{static_cast<u32>(decls_.size() - 1)};
}

auto module_t::add_import(import_info info) -> import_id {
    imports_.emplace_back(std::move(info));
    return import_id{static_cast<u32>(imports_.size() - 1)};
}

auto module_t::add_namespace(namespace_info info) -> void {
    ASSERT(info.owner, "The module's own namespace is root_namespace_mut's");
    const auto owner{*info.owner};
    namespaces_.insert_or_assign(owner, std::move(info));
}

auto module_t::field_arms_of(inst_id owner) const -> gsl::span<const stdx::option<u32>> {
    if (const auto it{field_arms_.find(owner)}; it != field_arms_.end()) { return it->second; }
    return {};
}

auto module_t::set_field_arms(inst_id owner, std::vector<stdx::option<u32>> arms) -> void {
    field_arms_.insert_or_assign(owner, std::move(arms));
}

auto module_t::receiver_writes_of(inst_id call) const -> gsl::span<const sema::diagnostic> {
    if (const auto it{receiver_writes_.find(call)}; it != receiver_writes_.end()) {
        return it->second;
    }
    return {};
}

auto module_t::defer_holding(inst_id inst) const -> stdx::option<ast::node_id> {
    // An inner copy is recorded before the copy around it ends
    const auto holds{[&](const defer_copy& copy) { return copy.first <= inst && inst < copy.end; }};
    const auto found{std::ranges::find_if(defer_copies_, holds)};
    if (found == defer_copies_.end()) { return stdx::none; }
    return found->stmt;
}

auto module_t::add_defer_copy(inst_id first, ast::node_id stmt) -> void {
    const inst_id end{instruction_count()};
    if (first != end) { defer_copies_.emplace_back<defer_copy>({first, end, stmt}); }
}

auto module_t::add_region_scope(region_scope scope) -> region_scope_id {
    region_scopes_.emplace_back(std::move(scope));
    return region_scope_id{static_cast<u32>(region_scopes_.size() - 1)};
}

auto module_t::regions_declared_by(inst_id inst) const -> stdx::option<region_scope_id> {
    const auto found{declared_regions_.find(inst)};
    if (found == declared_regions_.end()) { return stdx::none; }
    return found->second;
}

auto module_t::set_declared_regions(inst_id inst, region_scope_id scope) -> void {
    declared_regions_.insert_or_assign(inst, scope);
}

auto module_t::region_requirements_of(inst_id inst) const
    -> stdx::option<const region_requirements&> {
    const auto found{region_requirements_.find(inst)};
    if (found == region_requirements_.end()) { return stdx::none; }
    return found->second;
}

auto module_t::set_region_requirements(inst_id inst, region_requirements needs) -> void {
    if (!needs.empty()) { region_requirements_.insert_or_assign(inst, std::move(needs)); }
}

auto module_t::regions_named_by(inst_id inst) const -> gsl::span<const region_ref> {
    const auto found{named_regions_.find(inst)};
    if (found == named_regions_.end()) { return {}; }
    return found->second;
}

auto module_t::set_named_regions(inst_id inst, std::vector<region_ref> regions) -> void {
    named_regions_.insert_or_assign(inst, std::move(regions));
}

auto module_t::region_name(const region_ref& region) const -> std::string {
    switch (region.kind) {
    case region_kind::STATIC: return "'static";
    case region_kind::SELF:   return "'self";
    case region_kind::DECLARED:
        return fmt::format("'{}", region_scope_at(region.scope).declared[region.index].name);
    }
    UNREACHABLE("every region kind has a name");
}

auto module_t::add_receiver_write(inst_id call, sema::diagnostic d) -> void {
    receiver_writes_[call].emplace_back(std::move(d));
}

auto record_reader::str_field() noexcept -> std::string_view {
    const string_ref s{word(), word()};
    return mod_.string(s);
}

auto record_reader::index_field() noexcept -> stdx::option<u32> {
    const auto value{word()};
    if (value == ABSENT_INDEX) { return stdx::none; }
    return value;
}

auto record_reader::body_field() noexcept -> gsl::span<const inst_id> {
    const auto words{words_field()};
    return {reinterpret_cast<const inst_id*>(words.data()), words.size()};
}

auto record_reader::refs_field() noexcept -> gsl::span<const ref> {
    const auto words{words_field()};
    return {reinterpret_cast<const ref*>(words.data()), words.size()};
}

auto record_reader::words_field() noexcept -> gsl::span<const u32> {
    const auto len{word()};
    const auto out{mod_.extra().subspan(at_, len)};
    at_ += len;
    return out;
}

auto record_writer::str_field(std::string_view text) -> record_writer& {
    const auto s{mod_.intern(text)};
    word(s.start);
    return word(s.len);
}

auto record_writer::index_field(stdx::option<u32> index) -> record_writer& {
    return word(index.value_or(ABSENT_INDEX));
}

auto record_writer::body_field(gsl::span<const inst_id> instructions) -> record_writer& {
    word(static_cast<u32>(instructions.size()));
    for (const auto inst : instructions) { word(std::to_underlying(inst)); }
    return *this;
}

auto record_writer::refs_field(gsl::span<const ref> refs) -> record_writer& {
    word(static_cast<u32>(refs.size()));
    for (const auto r : refs) { word(static_cast<u32>(r)); }
    return *this;
}

auto record_writer::words_field(gsl::span<const u32> words) -> record_writer& {
    word(static_cast<u32>(words.size()));
    words_.insert(words_.end(), words.begin(), words.end());
    return *this;
}

auto record_writer::finish() -> u32 { return mod_.append_extra(words_); }

auto record_end(const module_t& mod, tag t, u32 at) -> u32 {
    return skip_record(mod, schema_of(t), at);
}

} // namespace ghoti::sema::uir
