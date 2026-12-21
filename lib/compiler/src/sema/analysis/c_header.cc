#include "compiler/sema/analysis/c_header.hh"

#include <algorithm>
#include <array>
#include <filesystem>
#include <ranges>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <gsl/util>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/ast/ast.hh"
#include "compiler/ast/attributes.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/handle.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/statement.hh"
#include "compiler/codegen/target.hh"
#include "compiler/gir/function.hh"
#include "compiler/gir/instruction.hh"
#include "compiler/gir/layout.hh"
#include "compiler/gir/module.hh"
#include "compiler/module/sema/error.hh"
#include "compiler/sema/alignment.hh"
#include "compiler/sema/analysis/compilation.hh"
#include "compiler/sema/analysis/nominal.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/type/aggregates.hh"
#include "compiler/sema/type/callables.hh"
#include "compiler/sema/type/kinds.hh"
#include "compiler/sema/type/numbers.hh"
#include "compiler/sema/type/vectors.hh"
#include "compiler/sema/uir/uir.hh"

namespace ghoti::sema::analysis {

namespace {

using namespace std::string_view_literals;

// Words a C or C++ compiler reads as its own, which no declared name may be
constexpr std::array RESERVED_WORDS{
    "alignas"sv,  "alignof"sv,   "auto"sv,     "bool"sv,     "break"sv,     "case"sv,
    "catch"sv,    "char"sv,      "class"sv,    "const"sv,    "constexpr"sv, "continue"sv,
    "default"sv,  "delete"sv,    "do"sv,       "double"sv,   "else"sv,      "enum"sv,
    "explicit"sv, "export"sv,    "extern"sv,   "false"sv,    "float"sv,     "for"sv,
    "friend"sv,   "goto"sv,      "if"sv,       "inline"sv,   "int"sv,       "long"sv,
    "mutable"sv,  "namespace"sv, "new"sv,      "noexcept"sv, "nullptr"sv,   "operator"sv,
    "private"sv,  "protected"sv, "public"sv,   "register"sv, "restrict"sv,  "return"sv,
    "short"sv,    "signed"sv,    "sizeof"sv,   "static"sv,   "struct"sv,    "switch"sv,
    "template"sv, "this"sv,      "throw"sv,    "true"sv,     "try"sv,       "typedef"sv,
    "typeid"sv,   "typename"sv,  "typeof"sv,   "union"sv,    "unsigned"sv,  "using"sv,
    "virtual"sv,  "void"sv,      "volatile"sv, "wchar_t"sv,  "while"sv,
};

[[nodiscard]] auto is_reserved(std::string_view name) -> bool {
    return std::ranges::contains(RESERVED_WORDS, name);
}

[[nodiscard]] constexpr auto is_identifier_char(char c) noexcept -> bool {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

[[nodiscard]] auto is_c_identifier(std::string_view name) -> bool {
    if (name.empty() || (name.front() >= '0' && name.front() <= '9')) { return false; }
    return std::ranges::all_of(name, is_identifier_char) && !is_reserved(name);
}

// `Outer.Inner` -> `Outer_Inner`, `Box(u8)` -> `Box_u8`, `const uint8_t *` -> `const_uint8_t`
[[nodiscard]] auto as_identifier(std::string_view written) -> std::string {
    std::string name;
    for (const auto c : written) {
        if (is_identifier_char(c)) {
            name += c;
        } else if (!name.empty() && name.back() != '_') {
            name += '_';
        }
    }
    while (!name.empty() && name.back() == '_') { name.pop_back(); }
    if (name.empty() || (name.front() >= '0' && name.front() <= '9')) { name.insert(0, "_"); }
    return name;
}

// A parameter's or field's name, moved off a word C reserves
[[nodiscard]] auto member_name(std::string_view written) -> std::string {
    auto name{as_identifier(written)};
    if (is_reserved(name)) { name += '_'; }
    return name;
}

// The qualifiers a pointer's or slice's own flags give what it holds
[[nodiscard]] auto held_qualifiers(const sema::type& container) -> std::string {
    std::string quals;
    if (container.is_constant()) { quals += "const "; }
    if (container.is_volatile()) { quals += "volatile "; }
    return quals;
}

[[nodiscard]] auto joined(std::string base, const std::string& rest) -> std::string {
    return rest.empty() ? base : fmt::format("{} {}", base, rest);
}

[[nodiscard]] auto as_doc(std::string_view text, std::string_view indent) -> std::string {
    std::string out;
    while (!text.empty()) {
        const auto end{text.find('\n')};
        const auto line{text.substr(0, end)};
        out +=
            line.empty() ? fmt::format("{}///\n", indent) : fmt::format("{}/// {}\n", indent, line);
        if (end == std::string_view::npos) { break; }
        text.remove_prefix(end + 1);
    }
    return out;
}

[[nodiscard]] auto c_integer_name(sema::types::c_int_type type) -> std::string_view {
    using enum sema::types::c_int_type;
    switch (type) {
    case CHAR:      return "char";
    case SHORT:     return "short";
    case USHORT:    return "unsigned short";
    case INT:       return "int";
    case UINT:      return "unsigned int";
    case LONG:      return "long";
    case ULONG:     return "unsigned long";
    case LONGLONG:  return "long long";
    case ULONGLONG: return "unsigned long long";
    case NONE:      break;
    }
    UNREACHABLE("a sized integer has no C type of its own");
}

// What a calling convention's macro is called after the header's prefix
[[nodiscard]] auto convention_suffix(ast::calling_convention conv) -> std::string_view {
    using enum ast::calling_convention;
    switch (conv) {
    case SYSV:         return "_SYSV_ABI";
    case WIN64:        return "_MS_ABI";
    case X86_STDCALL:
    case X86_WINAPI:   return "_STDCALL";
    case X86_FASTCALL: return "_FASTCALL";
    case AAPCS:        return "_AAPCS";
    case AUTO:
    case C:            break;
    }
    UNREACHABLE("C's own convention needs no macro, and ghoti's own has no C spelling");
}

// The identifiers that name a record's fields in its source, the `@cfg`-guarded ones included
template <typename Expr, typename Fields>
[[nodiscard]] auto
field_name_nodes(const ast::AST& tree, const Fields& written, stdx::option<ast::node_id> node)
    -> std::vector<ast::identifier_handle> {
    std::vector<ast::identifier_handle> names;
    for (const auto& field : written) { names.emplace_back(field.name); }
    if (!node) { return names; }
    const auto expr{tree.get_as_opt<Expr>(*node)};
    if (!expr) { return names; }
    for (const auto& group : expr->cfg_groups) {
        for (const auto& arm : group.arms) {
            for (const auto& field : arm.items) { names.emplace_back(field.name); }
        }
    }
    return names;
}

} // namespace

c_header_writer::c_header_writer(compilation& comp)
    : comp_{comp}, layout_{codegen::type_layout::resolve(comp.ctx().target_opts.triple_str)},
      c_longdouble_bits_{
          codegen::target_facts::resolve(comp.ctx().target_opts.triple_str).c_longdouble_bits} {
    const auto facts{codegen::target_facts::resolve(comp.ctx().target_opts.triple_str)};
    va_list_decays_ = facts.arch == "x86_64" && facts.os != "windows" && facts.os != "uefi";
}

auto c_header_writer::is_va_list(const sema::type& type) const -> bool {
    const auto declared{comp_.nominal_of(type)};
    return declared && comp_.is_prelude(*declared->owner) && declared->name == "VaList";
}

auto c_header_writer::shown(const sema::type& type) const -> std::string {
    return comp_.ctx().type_display_name(type);
}

auto c_header_writer::unique_name(std::string wanted) -> std::string {
    auto name{wanted};
    for (u32 n{2}; taken_.contains(name); ++n) { name = fmt::format("{}_{}", wanted, n); }
    taken_.emplace(name);
    return name;
}

auto c_header_writer::collect() const -> std::vector<exported> {
    const auto& gir{comp_.gir()};
    const auto  hidden{[](const stdx::option<ast::symbol_visibility>& visibility) {
        return visibility == ast::symbol_visibility::HIDDEN;
    }};
    const auto  linked{[](std::string_view name, std::string_view link_name) {
        return link_name.empty() ? name : link_name;
    }};

    std::vector<exported> found;
    const auto            add{[&](exported e) {
        const bool known{std::ranges::contains(found, e.symbol, &exported::symbol)};
        // The entry code's exports are how the program starts, not something C calls
        if (!known && !e.owner->source->is_start) { found.emplace_back(std::move(e)); }
    }};

    for (const auto& [symbol, at] : comp_.exported_names()) {
        const auto& owner{comp_.unit_at(at.first)};
        for (const auto fn : gir.get_functions()) {
            if (fn->get_linkage() != gir::linkage::EXPORT ||
                linked(fn->get_name(), fn->get_link_name()) != symbol ||
                hidden(fn->get_attributes().visibility)) {
                continue;
            }
            add({.owner = &owner, .decl = at.second, .symbol = symbol, .fn = *fn});
        }
        for (const auto global : gir.get_globals()) {
            if (global->linkage != gir::linkage::EXPORT ||
                linked(global->name, global->link_name) != symbol || hidden(global->visibility)) {
                continue;
            }
            add({.owner = &owner, .decl = at.second, .symbol = symbol, .global = *global});
        }
    }

    for (const auto& written : comp_.exports()) {
        if (written.from_start || written.visibility == ast::symbol_visibility::HIDDEN) {
            continue;
        }
        for (const auto fn : gir.get_functions()) {
            if (fn->get_name() != written.fn->symbol) { continue; }
            add({.owner  = written.fn->owner,
                 .decl   = written.fn->decl,
                 .symbol = written.name,
                 .fn     = *fn});
        }
    }

    std::ranges::sort(found, {}, [](const exported& e) {
        return std::tuple{e.owner->index, static_cast<u32>(e.decl), std::string_view{e.symbol}};
    });
    return found;
}

auto c_header_writer::doc_of(const unit& u, uir::decl_id decl) const -> std::string {
    const auto node{u.uir->decl_at(decl).node};
    if (!node) { return {}; }
    const auto& tree{u.source->ast};
    const auto  stmt{tree.get_as_opt<ast::decl_stmt>(*node)};
    if (!stmt) { return {}; }
    const auto doc{tree.doc_for({tree.location_of(stmt->name), tree.end_location_of(stmt->name)})};
    return doc ? as_doc(*doc, "") : std::string{};
}

auto c_header_writer::doc_of(const sema::type& type) -> std::string {
    const auto declared{comp_.nominal_of(type)};
    if (!declared || declared->synthesized) { return {}; }
    const auto decl{declared->owner->uir->declaring_decl(declared->inst)};
    return decl ? doc_of(*declared->owner, *decl) : std::string{};
}

auto c_header_writer::field_doc(const sema::type& type, std::string_view field) const
    -> std::string {
    const auto found{[&](const ast::AST& tree, const std::vector<ast::identifier_handle>& names) {
        for (const auto name : names) {
            if (tree.get_as<ast::identifier_expr>(name).name != field) { continue; }
            const auto doc{tree.doc_for({tree.location_of(name), tree.end_location_of(name)})};
            if (doc) { return as_doc(*doc, "    "); }
        }
        return std::string{};
    }};
    return type.get_data().visit(
        [&](const sema::types::struct_t& s) {
            const auto& tree{s.enclosing.ast};
            return found(tree, field_name_nodes<ast::struct_expr>(tree, s.ast_fields, s.node));
        },
        [&](const sema::types::union_t& u) {
            const auto& tree{u.enclosing.ast};
            return found(tree, field_name_nodes<ast::union_expr>(tree, u.ast_fields, u.node));
        },
        [](const auto&) { return std::string{}; });
}

auto c_header_writer::name_of(const sema::type& type) -> spelled {
    if (const auto known{names_.find(&type)}; known != names_.end()) { return known->second; }
    const auto written{comp_.ctx().user_type_names.find(type)};
    const auto st{type.get_data().as_opt<sema::types::struct_t>()};
    if (!written || (st && st->is_anonymous)) {
        return stdx::err{fmt::format("'{}' has no name to declare it under in C", shown(type))};
    }
    const auto ident{as_identifier(*written)};
    const auto base{is_reserved(ident) ? ident + "_" : ident};
    if (!planning_) {
        auto name{unique_name(base)};
        names_.emplace(&type, name);
        return name;
    }

    // Only gathered for now: its name waits until every type the exports reach is known
    const auto declared{comp_.nominal_of(type)};
    const auto path{declared ? declared->owner->source->path : std::filesystem::path{}};
    reached_.emplace_back<reached_type>({
        .type        = &type,
        .base        = base,
        .module_stem = as_identifier(path.stem().string()),
        .module_path = path.generic_string(),
        .in_root     = !declared || declared->owner->source.get() == comp_.root_unit().source.get(),
    });
    names_.emplace(&type, base);
    return base;
}

auto c_header_writer::plan_names(const std::vector<exported>& found) -> void {
    planning_ = true;
    reached_.clear();
    for (const auto& e : found) { DISCARD(declare(e)); }
    planning_ = false;

    // The root module's types are named first, then the rest in an order the source fixes
    std::ranges::sort(reached_, {}, [](const reached_type& r) {
        return std::tuple{!r.in_root, std::string_view{r.module_path}, std::string_view{r.base}};
    });
    ankerl::unordered_dense::map<std::string, usize> sharing;
    ankerl::unordered_dense::map<std::string, usize> sharing_in_root;
    for (const auto& r : reached_) {
        ++sharing[r.base];
        if (r.in_root) { ++sharing_in_root[r.base]; }
    }

    const auto reached{std::move(reached_)};
    reset();
    for (const auto& e : found) { taken_.emplace(e.symbol); }
    for (const auto& r : reached) {
        // A name two modules share stays bare for the root's type and takes its module's elsewhere
        const bool alone{sharing[r.base] == 1 || (r.in_root && sharing_in_root[r.base] == 1)};
        names_.emplace(r.type,
                       unique_name(alone || r.module_stem.empty()
                                       ? r.base
                                       : fmt::format("{}_{}", r.module_stem, r.base)));
    }
}

auto c_header_writer::reset() -> void {
    reached_.clear();
    names_.clear();
    taken_.clear();
    forwarded_.clear();
    completed_.clear();
    completing_.clear();
    forwards_.clear();
    definitions_.clear();
    uses_noreturn_     = false;
    uses_thread_local_ = false;
    uses_alignas_      = false;
    uses_vectors_      = false;
    conventions_.clear();
}

auto c_header_writer::forward(const sema::type& type) -> spelled {
    const auto is_union{type.get_kind() == sema::type_kind::UNION};
    const auto bit_packed{type.get_data().visit(
        [](const sema::types::struct_t& s) { return s.is_bit_packed(); },
        [](const sema::types::union_t& u) { return u.is_bit_packed(); },
        [&](const auto&) { return type.get_kind() != sema::type_kind::OPAQUE; })};
    // An integer under another name has nothing to leave opaque
    if (bit_packed) { return complete(type); }

    auto name{TRY(name_of(type))};
    if (forwarded_.emplace(&type).second) {
        const auto keyword{is_union ? "union" : "struct"};
        // Only an opaque is declared nowhere else, so its comment goes here
        const auto doc{type.get_kind() == sema::type_kind::OPAQUE ? doc_of(type) : std::string{}};
        forwards_ += fmt::format("{0}typedef {1} {2} {2};\n", doc, keyword, name);
    }
    return name;
}

auto c_header_writer::complete(const sema::type& type) -> spelled {
    auto name{TRY(name_of(type))};
    if (completed_.contains(&type)) { return name; }
    ASSERT(!completing_.contains(&type), "a type can't hold itself by value");
    completing_.emplace(&type);
    const auto done{gsl::finally([&] { completing_.erase(&type); })};

    if (const auto en{type.get_data().as_opt<sema::types::enum_t>()}) {
        TRY(define_enum(type, *en, name));
        completed_.emplace(&type);
        return name;
    }

    const auto backing{
        type.get_data().visit([](const sema::types::struct_t& s) { return s.backing; },
                              [](const sema::types::union_t& u) { return u.backing; },
                              [](const auto&) -> stdx::option<sema::type&> { return stdx::none; })};
    const auto [c_abi, packed]{type.get_data().visit(
        [](const sema::types::struct_t& s) { return std::pair{s.is_c_abi, s.is_packed}; },
        [](const sema::types::union_t& u) { return std::pair{u.is_c_abi, u.is_packed}; },
        [](const auto&) { return std::pair{false, false}; })};

    // A bit-packed aggregate is its backing integer to C
    if (packed && !c_abi) {
        if (!backing) { return stdx::err{fmt::format("'{}' has no backing integer", shown(type))}; }
        const auto integer{TRY(base_name(*backing))};
        definitions_ += fmt::format("{}typedef {} {};\n\n", doc_of(type), integer, name);
        completed_.emplace(&type);
        return name;
    }

    const auto keyword{type.get_kind() == sema::type_kind::UNION ? "union" : "struct"};
    if (!c_abi) {
        return stdx::err{fmt::format("'{0}' is laid out ghoti's way, not C's; declare it 'extern "
                                     "{1}', or pass a pointer to it",
                                     shown(type),
                                     keyword)};
    }
    TRY(forward(type));
    TRY(define_record(type, name, packed));
    completed_.emplace(&type);
    return name;
}

auto c_header_writer::define_record(const sema::type& type, std::string_view name, bool packed)
    -> spelled {
    const auto keyword{type.get_kind() == sema::type_kind::UNION ? "union" : "struct"};
    const auto body{TRY(record_body(type, packed))};
    // This pragma gives no padding and an alignment of one under GCC, Clang and MSVC alike
    const auto record{fmt::format("{}{} {} {{\n{}}};\n", doc_of(type), keyword, name, body)};
    definitions_ += packed ? fmt::format("#pragma pack(push, 1)\n{}#pragma pack(pop)\n\n", record)
                           : record + "\n";
    return std::string{name};
}

auto c_header_writer::record_body(const sema::type& type, bool packed) -> spelled {
    struct record_view {
        gsl::span<const stdx::option<sema::type&>> fields;
        gsl::span<const std::string_view>          names;
        std::vector<u64>                           alignments;
    };
    auto view{type.get_data().visit(
        [](const sema::types::struct_t& s) {
            record_view v{s.fields, s.field_names, {}};
            for (usize i{0}; i < s.fields.size(); ++i) {
                v.alignments.emplace_back(sema::to_bytes_or_zero(s.explicit_field_alignment(i)));
            }
            return v;
        },
        [](const sema::types::union_t& u) {
            record_view v{u.fields, u.field_names, {}};
            v.alignments.assign(u.fields.size(), 0);
            return v;
        },
        [](const auto&) -> record_view { UNREACHABLE("only a struct or union has fields"); })};

    const auto keyword{type.get_kind() == sema::type_kind::UNION ? "union" : "struct"};
    if (view.fields.empty()) {
        return stdx::err{
            fmt::format("'{}' has no fields, and C has no empty {}", shown(type), keyword)};
    }

    std::string body;
    for (usize i{0}; i < view.fields.size(); ++i) {
        const auto field_name{i < view.names.size() ? view.names[i] : std::string_view{}};
        if (!view.fields[i]) {
            return stdx::err{
                fmt::format("the type of '{}.{}' isn't resolved", shown(type), field_name)};
        }
        // Compilers disagree on which wins where a field asks for more than the packing allows
        if (view.alignments[i] != 0 && packed) {
            return stdx::err{fmt::format("'{}.{}' is aligned inside a packed {}, which C "
                                         "compilers don't lay out alike",
                                         shown(type),
                                         field_name,
                                         keyword)};
        }
        // A flattened field is the C11 anonymous member it mirrors, where the two pack alike
        const auto [inner_c_abi, inner_packed]{view.fields[i]->get_data().visit(
            [](const sema::types::struct_t& s) { return std::pair{s.is_c_abi, s.is_packed}; },
            [](const sema::types::union_t& u) { return std::pair{u.is_c_abi, u.is_packed}; },
            [](const auto&) { return std::pair{false, false}; })};
        if (sema::is_flattened_field(type, i) && view.alignments[i] == 0 && inner_c_abi &&
            inner_packed == packed) {
            auto inner{record_body(*view.fields[i], packed)};
            if (!inner) {
                return stdx::err{
                    fmt::format("field '{}.{}': {}", shown(type), field_name, inner.error())};
            }

            std::string indented;
            for (const auto part : std::views::split(*inner, '\n')) {
                const std::string_view line{part.begin(), part.end()};
                if (!line.empty()) { indented += fmt::format("    {}\n", line); }
            }
            const bool is_union{view.fields[i]->get_kind() == sema::type_kind::UNION};
            body += field_doc(type, field_name);
            body += fmt::format("    {} {{\n{}    }};\n", is_union ? "union" : "struct", indented);
            continue;
        }

        auto declared{declarator(*view.fields[i], member_name(field_name), "")};
        if (!declared) {
            return stdx::err{
                fmt::format("field '{}.{}': {}", shown(type), field_name, declared.error())};
        }

        body += field_doc(type, field_name);
        if (view.alignments[i] != 0) {
            uses_alignas_ = true;
            body += fmt::format("    {}_ALIGNAS({}) {};\n", prefix_, view.alignments[i], *declared);
        } else {
            body += fmt::format("    {};\n", *declared);
        }
    }

    return body;
}

auto c_header_writer::define_enum(const sema::type&          type,
                                  const sema::types::enum_t& en,
                                  std::string_view           name) -> spelled {
    auto integer{base_name(en.underlying)};
    if (!integer) {
        return stdx::err{fmt::format("the integer behind '{}': {}; give the enum a C integer "
                                     "to back it",
                                     shown(type),
                                     integer.error())};
    }

    // C leaves an `enum`'s size to the compiler, so the type is its integer with constants of it
    auto       text{fmt::format("{}typedef {} {};\n", doc_of(type), *integer, name)};
    const auto declared{comp_.nominal_of(type)};
    if (declared && declared->enum_values.size() == en.variant_names.size()) {
        for (usize i{0}; i < en.variant_names.size(); ++i) {
            const auto variant{fmt::format("{}_{}", name, as_identifier(en.variant_names[i]))};
            taken_.emplace(variant);
            text += fmt::format(
                "#define {} (({}){})\n", variant, name, declared->enum_values[i].to_string());
        }
    }
    definitions_ += text + "\n";
    return std::string{name};
}

auto c_header_writer::slice_struct(const sema::type& type) -> spelled {
    if (const auto known{names_.find(&type)}; known != names_.end()) { return known->second; }
    const auto& slice{*type.get_data().as_opt<sema::types::slice>()};
    const auto  held{held_qualifiers(type)};
    const auto  element{TRY(behind_pointer(slice.underlying, "*", held))};
    const auto  field{TRY(behind_pointer(slice.underlying, "*ptr", held))};

    auto name{unique_name(
        fmt::format("{}_{}", slice.null_terminated ? "SliceZ" : "Slice", as_identifier(element)))};
    names_.emplace(&type, name);
    definitions_ +=
        fmt::format("/// `{0}`: `len` elements at `ptr`{1}.\n"
                    "typedef struct {2} {{\n    {3};\n    size_t len;\n}} {2};\n\n",
                    shown(type),
                    slice.null_terminated ? ", then a terminator `len` doesn't count" : "",
                    name,
                    field);
    return name;
}

auto c_header_writer::array_struct(const sema::type& type) -> spelled {
    if (const auto known{names_.find(&type)}; known != names_.end()) { return known->second; }
    const auto items{TRY(declarator(type, "items", ""))};
    auto name{unique_name(fmt::format("Array_{}", as_identifier(TRY(declarator(type, "", "")))))};
    names_.emplace(&type, name);
    definitions_ += fmt::format("/// `{0}` by value, which C passes only inside a struct.\n"
                                "typedef struct {1} {{\n    {2};\n}} {1};\n\n",
                                shown(type),
                                name,
                                items);
    return name;
}

auto c_header_writer::vector_type(const sema::type& type) -> spelled {
    if (const auto known{names_.find(&type)}; known != names_.end()) { return known->second; }
    const auto& vector{*type.get_data().as_opt<sema::types::vector>()};
    const auto  lane_kind{vector.underlying.get_kind()};
    if (lane_kind != sema::type_kind::INT && lane_kind != sema::type_kind::F32 &&
        lane_kind != sema::type_kind::F64) {
        return stdx::err{fmt::format("'{}' has lanes of '{}', which no C vector holds",
                                     shown(type),
                                     shown(vector.underlying))};
    }
    const auto lane{TRY(base_name(vector.underlying))};
    const auto bits{sema::vector_bits(vector, static_cast<u32>(layout_.ptr_bytes) * 8)};
    if (bits != 128 && bits != 256 && bits != 512) {
        return stdx::err{fmt::format(
            "'{}' is {} bits wide, and C compilers agree only on how 128, 256 and 512-bit vectors "
            "are passed",
            shown(type),
            bits)};
    }

    uses_vectors_ = true;
    auto name{unique_name(fmt::format("Vector_{}_{}", vector.len, as_identifier(lane)))};
    names_.emplace(&type, name);
    definitions_ += fmt::format("/// `{}`.\ntypedef {} {} __attribute__((vector_size({})));\n\n",
                                shown(type),
                                lane,
                                name,
                                bits / 8);
    return name;
}

auto c_header_writer::nullable_pointer(const sema::type& type) const
    -> stdx::option<const sema::type&> {
    const auto un{type.get_data().as_opt<sema::types::union_t>()};
    if (!un || un->is_untagged || un->is_c_abi || un->is_bit_packed()) { return stdx::none; }
    if (std::ranges::any_of(un->fields, [](const auto& field) { return !field.has_value(); })) {
        return stdx::none;
    }
    const auto layout{gir::union_layout_of(*un, layout_)};
    const auto filled{layout.tag.as_opt<gir::niche_filled>()};
    if (!filled || !filled->at.is_pointer || filled->at.offset != 0) { return stdx::none; }

    // Only a payload that is itself the pointer reads as one from C, null for the other variants
    const auto& payload{*un->fields[filled->data_variant]};
    switch (payload.get_kind()) {
    case sema::type_kind::POINTER:
    case sema::type_kind::REFERENCE: return payload;
    case sema::type_kind::FUNCTION:
        if (sema::is_erased_fn(payload)) { return stdx::none; }
        return payload;
    default: return stdx::none;
    }
}

auto c_header_writer::base_name(const sema::type& type) -> spelled {
    const auto none{
        [&](std::string_view why) { return stdx::err{fmt::format("'{}' {}", shown(type), why)}; }};

    using enum sema::type_kind;
    switch (type.get_kind()) {
    case INT: {
        const auto integer{*sema::as_integer(type)};
        if (integer.c_type != sema::types::c_int_type::NONE) {
            return std::string{c_integer_name(integer.c_type)};
        }
        if (integer.bits != 8 && integer.bits != 16 && integer.bits != 32 && integer.bits != 64) {
            return none("is not an integer width C has");
        }
        return fmt::format("{}int{}_t", integer.is_signed ? "" : "u", integer.bits);
    }
    case ISIZE: return std::string{"ptrdiff_t"};
    case USIZE: return std::string{"size_t"};
    case BOOL:  return std::string{"bool"};
    case F32:   return std::string{"float"};
    case F64:   return std::string{sema::is_c_longdouble(type) ? "long double" : "double"};
    case F80:
        if (c_longdouble_bits_ == 80) { return std::string{"long double"}; }
        return none("is a float C has no type for on this target");
    case F128:
        if (sema::is_c_longdouble(type)) { return std::string{"long double"}; }
        return none("is a float C has no standard type for");
    case F16:      return none("is a float C has no standard type for");
    case VOID_:
    case NORETURN: return std::string{"void"};
    // A declared `opaque { ... }` is a struct C never sees the inside of
    case OPAQUE:
        if (!comp_.nominal_of(type)) { return std::string{"void"}; }
        return forward(type);
    case ENUM:
    case STRUCT:
    case UNION:   return complete(type);
    case SLICE:   return slice_struct(type);
    case VECTOR:  return vector_type(type);
    case ARRAY:   return array_struct(type);
    case CLOSURE: return none("is a closure, which C can't call");
    case DYN:     return none("is an interface value, which C can't call through");
    default:      return none("has no C type");
    }
}

auto c_header_writer::convention_macro(ast::calling_convention conv) -> spelled {
    using enum ast::calling_convention;
    if (conv == C) { return std::string{}; }
    if (conv == AUTO) {
        return stdx::err{std::string{"it uses ghoti's own calling convention, which C can't "
                                     "call; give it 'callconv(.c)'"}};
    }
    // The Win32 API's convention is C's own everywhere but on 32-bit x86
    const auto arch{codegen::target_facts::resolve(comp_.ctx().target_opts.triple_str).arch};
    if (conv == X86_WINAPI && arch != "x86") { return std::string{}; }
    const auto recorded{conv == X86_WINAPI ? X86_STDCALL : conv};
    if (!std::ranges::contains(conventions_, recorded)) { conventions_.emplace_back(recorded); }
    return fmt::format("{}{} ", prefix_, convention_suffix(conv));
}

auto c_header_writer::by_value(const sema::type& type, std::string inner) -> spelled {
    if (type.get_kind() != sema::type_kind::ARRAY) {
        return declarator(type, std::move(inner), "");
    }
    return joined(TRY(array_struct(type)), inner);
}

auto c_header_writer::function_pointer(const sema::types::function& fn, std::string inner)
    -> spelled {
    const auto  convention{TRY(convention_macro(fn.conv))};
    std::string params;
    for (const auto param : fn.params) {
        if (!params.empty()) { params += ", "; }
        params += TRY(by_value(*param, ""));
    }
    if (fn.is_variadic) { params += params.empty() ? "..." : ", ..."; }
    if (params.empty()) { params = "void"; }
    return by_value(fn.return_type, fmt::format("({}*{})({})", convention, inner, params));
}

auto c_header_writer::behind_pointer(const sema::type& pointee,
                                     std::string       pointed,
                                     std::string       held) -> spelled {
    using enum sema::type_kind;
    const auto kind{pointee.get_kind()};
    if ((kind == STRUCT || kind == UNION) && !nullable_pointer(pointee)) {
        const auto [c_abi, empty]{pointee.get_data().visit(
            [](const sema::types::struct_t& s) { return std::pair{s.is_c_abi, s.fields.empty()}; },
            [](const sema::types::union_t& u) { return std::pair{u.is_c_abi, u.fields.empty()}; },
            [](const auto&) { return std::pair{false, true}; })};

        // Only a type C can lay out is declared in full, any other needs just its name here
        if (c_abi && !empty && !completing_.contains(&pointee)) {
            return joined(held + TRY(complete(pointee)), pointed);
        }
        return joined(held + TRY(forward(pointee)), pointed);
    }
    if (kind == ARRAY) { pointed = fmt::format("({})", pointed); }
    return declarator(pointee, std::move(pointed), std::move(held));
}

auto c_header_writer::declarator(const sema::type& type, std::string inner, std::string quals)
    -> spelled {
    if (const auto pointer{nullable_pointer(type)}) {
        return declarator(*pointer, std::move(inner), std::move(quals));
    }

    using enum sema::type_kind;
    switch (type.get_kind()) {
    case POINTER:
    case REFERENCE: {
        // Where C's `va_list` is an array of one, a pointer to the storage is the `va_list` passed
        if (va_list_decays_ && is_va_list(*sema::pointee_of(type))) {
            uses_va_list_ = true;
            return joined(quals + "va_list", inner);
        }
        auto pointed{fmt::format("*{}{}", quals, inner)};
        while (!pointed.empty() && pointed.back() == ' ') { pointed.pop_back(); }
        return behind_pointer(*sema::pointee_of(type), std::move(pointed), held_qualifiers(type));
    }
    case ARRAY: {
        const auto& array{*type.get_data().as_opt<sema::types::array>()};
        // A terminated array holds its terminator as one element more
        const auto count{array.len + (array.null_terminated ? 1 : 0)};
        if (count == 0) {
            return stdx::err{
                fmt::format("'{}' has no elements, and C has no empty array", shown(type))};
        }
        return declarator(array.underlying, fmt::format("{}[{}]", inner, count), std::move(quals));
    }
    case FUNCTION: {
        const auto& fn{*type.get_data().as_opt<sema::types::function>()};
        if (fn.erased) {
            return stdx::err{fmt::format("'{}' carries a context pointer beside its code; C "
                                         "calls an 'extern fn'",
                                         shown(type))};
        }
        return function_pointer(fn, quals + inner);
    }
    default:
        if (is_va_list(type)) {
            if (va_list_decays_) {
                return stdx::err{fmt::format("'{}' by value is C's 'va_list' storage, which C "
                                             "only passes by pointer on this target; use "
                                             "'c_va_list'",
                                             shown(type))};
            }
            uses_va_list_ = true;
            return joined(quals + "va_list", inner);
        }
        return joined(quals + TRY(base_name(type)), inner);
    }
}

auto c_header_writer::declare_function(const exported& e) -> spelled {
    const auto& fn{*e.fn};
    const auto& signature{*fn.get_type().get_data().as_opt<sema::types::function>()};
    const auto  convention{TRY(convention_macro(signature.conv))};

    // The GIR's parameters carry the names, where they are the signature's own
    const auto  written{fn.get_params()};
    const bool  named{written.size() == signature.params.size()};
    std::string params;
    for (usize i{0}; i < signature.params.size(); ++i) {
        const auto& param{*signature.params[i]};
        const auto  name{named ? member_name(written[i]->name) : std::string{}};
        const bool  nameless{name.empty() || name == "_"};
        auto        declared{by_value(param, nameless ? std::string{} : name)};
        if (!declared) {
            return stdx::err{fmt::format("{}: {}",
                                         nameless ? fmt::format("parameter {}", i + 1)
                                                  : fmt::format("parameter '{}'", name),
                                         declared.error())};
        }
        if (!params.empty()) { params += ", "; }
        params += *declared;
    }
    if (signature.is_variadic) { params += params.empty() ? "..." : ", ..."; }
    if (params.empty()) { params = "void"; }

    auto declared{
        by_value(signature.return_type, fmt::format("{}{}({})", convention, e.symbol, params))};
    if (!declared) { return stdx::err{fmt::format("the return type: {}", declared.error())}; }

    // An attribute that C++ spells in brackets has to come before anything else
    std::string leading;
    if (signature.return_type.get_kind() == sema::type_kind::NORETURN) {
        uses_noreturn_ = true;
        leading += fmt::format("{}_NORETURN ", prefix_);
    }
    if (comp_.ctx().c_header_shared) { leading += fmt::format("{}_API ", prefix_); }
    return fmt::format("{}{}{};\n", doc_of(*e.owner, e.decl), leading, *declared);
}

auto c_header_writer::declare_global(const exported& e) -> spelled {
    const auto& global{*e.global};
    auto        declared{declarator(global.type, e.symbol, global.is_constant ? "const " : "")};
    if (!declared) { return stdx::err{declared.error()}; }

    std::string leading;
    if (comp_.ctx().c_header_shared) { leading += fmt::format("{}_API ", prefix_); }
    leading += "extern ";
    if (global.is_thread_local) {
        uses_thread_local_ = true;
        leading += fmt::format("{}_THREAD_LOCAL ", prefix_);
    }
    return fmt::format("{}{}{};\n", doc_of(*e.owner, e.decl), leading, *declared);
}

auto c_header_writer::declare(const exported& e) -> spelled {
    if (!is_c_identifier(e.symbol)) {
        return stdx::err{std::string{"its symbol is not a name C can write"}};
    }
    return e.fn ? declare_function(e) : declare_global(e);
}

auto c_header_writer::prelude() const -> std::string {
    std::string out;
    const auto  define{[&](std::string_view text) { out += fmt::format("{}\n", text); }};

    if (comp_.ctx().c_header_shared) {
        // Declared for a program that links the shared library, which a DLL's caller imports from
        define(fmt::format("#ifndef {0}_API\n#if defined(_WIN32)\n"
                           "#define {0}_API __declspec(dllimport)\n#else\n#define {0}_API\n"
                           "#endif\n#endif\n",
                           prefix_));
    }
    if (uses_noreturn_) {
        define(fmt::format("#if defined(__cplusplus)\n#define {0}_NORETURN [[noreturn]]\n"
                           "#elif defined(_MSC_VER)\n#define {0}_NORETURN __declspec(noreturn)\n"
                           "#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L\n"
                           "#define {0}_NORETURN _Noreturn\n"
                           "#else\n#define {0}_NORETURN __attribute__((noreturn))\n#endif\n",
                           prefix_));
    }
    if (uses_thread_local_) {
        define(fmt::format("#if defined(__cplusplus)\n#define {0}_THREAD_LOCAL thread_local\n"
                           "#elif defined(_MSC_VER)\n#define {0}_THREAD_LOCAL __declspec(thread)\n"
                           "#else\n#define {0}_THREAD_LOCAL _Thread_local\n#endif\n",
                           prefix_));
    }
    if (uses_alignas_) {
        define(fmt::format("#if defined(__cplusplus)\n#define {0}_ALIGNAS(n) alignas(n)\n"
                           "#else\n#define {0}_ALIGNAS(n) _Alignas(n)\n#endif\n",
                           prefix_));
    }
    if (uses_vectors_) {
        define("#if !defined(__GNUC__)\n"
               "#error \"this header declares vector types, which need GCC or Clang\"\n"
               "#endif\n");
    }
    using enum ast::calling_convention;
    if (std::ranges::any_of(
            conventions_, [](auto conv) { return conv != X86_STDCALL && conv != X86_FASTCALL; })) {
        define("#if !defined(__GNUC__)\n"
               "#error \"this header declares functions of a calling convention only GCC and "
               "Clang can name\"\n"
               "#endif\n");
    }
    for (const auto conv : conventions_) {
        const auto macro{fmt::format("{}{}", prefix_, convention_suffix(conv))};
        // Microsoft's compiler has keywords for the two it knows and no word for the others
        if (conv == X86_STDCALL || conv == X86_FASTCALL) {
            const auto word{conv == X86_STDCALL ? "stdcall" : "fastcall"};
            define(fmt::format("#if defined(_MSC_VER)\n#define {0} __{1}\n"
                               "#else\n#define {0} __attribute__(({1}))\n#endif\n",
                               macro,
                               word));
            continue;
        }
        const auto attribute{conv == SYSV    ? "sysv_abi"
                             : conv == WIN64 ? "ms_abi"
                                             : "pcs(\"aapcs\")"};
        define(fmt::format("#define {} __attribute__(({}))\n", macro, attribute));
    }
    return out;
}

auto c_header_writer::write(std::string_view guard_name) -> stdx::option<std::string> {
    auto guard{as_identifier(guard_name)};
    stdx::string::inplace_upper(guard);
    // `my-lib.h` guards with `MY_LIB_H` and names its macros `MY_LIB_...`
    prefix_ = guard.ends_with("_H") && guard.size() > 2 ? guard.substr(0, guard.size() - 2) : guard;

    const auto found{collect()};
    plan_names(found);

    std::string declarations;
    bool        failed{false};
    for (const auto& e : found) {
        auto declared{declare(e)};
        if (declared) {
            declarations += *declared + "\n";
            continue;
        }
        failed = true;
        const auto node{e.owner->uir->decl_at(e.decl).node};
        ASSERT(node, "an export is declared in source");
        DISCARD(comp_.report(*e.owner,
                             uir::source{*node},
                             sema::error::NO_C_REPRESENTATION,
                             fmt::format("'{}' can't be declared in the C header '--emit-h' "
                                         "writes: {}",
                                         e.symbol,
                                         declared.error())));
    }
    if (failed) { return stdx::none; }

    std::string out{"// Generated by ghoti from the program's exports. Do not edit.\n"};
    out += fmt::format("#ifndef {0}\n#define {0}\n\n", guard);
    out += fmt::format("{}#include <stdbool.h>\n#include <stddef.h>\n#include <stdint.h>\n\n",
                       uses_va_list_ ? "#include <stdarg.h>\n" : "");
    out += prelude();
    out += "#ifdef __cplusplus\nextern \"C\" {\n#endif\n\n";
    if (!forwards_.empty()) { out += forwards_ + "\n"; }
    out += definitions_;
    out += declarations;
    out += "#ifdef __cplusplus\n}\n#endif\n\n";
    out += fmt::format("#endif // {}\n", guard);
    return out;
}

} // namespace ghoti::sema::analysis
