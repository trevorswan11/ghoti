#include "compiler/sema/analysis/c_header.hh"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/ast/ast.hh"
#include "compiler/ast/attributes.hh"
#include "compiler/ast/statement.hh"
#include "compiler/codegen/target.hh"
#include "compiler/gir/function.hh"
#include "compiler/gir/layout.hh"
#include "compiler/gir/module.hh"
#include "compiler/sema/analysis/compilation.hh"
#include "compiler/sema/analysis/nominal.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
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

// `Outer.Inner` -> `Outer_Inner`, `Box(u8)` -> `Box_u8`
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

// The qualifiers a pointer's or array's own flags give what it holds
[[nodiscard]] auto held_qualifiers(const sema::type& container) -> std::string {
    std::string quals;
    if (container.is_constant()) { quals += "const "; }
    if (container.is_volatile()) { quals += "volatile "; }
    return quals;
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

} // namespace

c_header_writer::c_header_writer(compilation& comp)
    : comp_{comp}, layout_{codegen::type_layout::resolve(comp.ctx().target_opts.triple_str)},
      c_longdouble_bits_{
          codegen::target_facts::resolve(comp.ctx().target_opts.triple_str).c_longdouble_bits} {}

auto c_header_writer::shown(const sema::type& type) const -> std::string {
    return comp_.ctx().type_display_name(type);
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

auto c_header_writer::name_of(const sema::type& type) -> spelled {
    if (const auto known{names_.find(&type)}; known != names_.end()) { return known->second; }
    const auto written{comp_.ctx().user_type_names.find(type)};
    const auto st{type.get_data().as_opt<sema::types::struct_t>()};
    if (!written || (st && st->is_anonymous)) {
        return stdx::err{fmt::format("'{}' has no name to declare it under in C", shown(type))};
    }

    // Two types of one name in different modules, or a type named as an export is, are told apart
    const auto  base{as_identifier(*written)};
    std::string name{is_reserved(base) ? base + "_" : base};
    for (u32 n{2}; taken_.contains(name); ++n) { name = fmt::format("{}_{}", base, n); }
    taken_.emplace(name);
    names_.emplace(&type, name);
    return name;
}

auto c_header_writer::forward(const sema::type& type) -> spelled {
    const auto is_union{type.get_kind() == sema::type_kind::UNION};
    const auto bit_packed{
        type.get_data().visit([](const sema::types::struct_t& s) { return s.is_bit_packed(); },
                              [](const sema::types::union_t& u) { return u.is_bit_packed(); },
                              [](const auto&) { return true; })};
    // An integer under another name has nothing to leave opaque
    if (bit_packed) { return complete(type); }

    auto name{TRY(name_of(type))};
    if (forwarded_.emplace(&type).second) {
        const auto keyword{is_union ? "union" : "struct"};
        forwards_ += fmt::format("typedef {0} {1} {1};\n", keyword, name);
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
    struct record_view {
        gsl::span<const stdx::option<sema::type&>> fields;
        gsl::span<const std::string_view>          names;
        const mod::module_t&                       enclosing;
        std::vector<ast::node_id>                  name_nodes;
        std::vector<bool>                          aligned;
    };
    auto view{type.get_data().visit(
        [](const sema::types::struct_t& s) {
            record_view v{s.fields, s.field_names, s.enclosing, {}, {}};
            for (const auto& field : s.ast_fields) {
                v.name_nodes.emplace_back(ast::node_id{field.name});
            }
            for (usize i{0}; i < s.fields.size(); ++i) {
                v.aligned.emplace_back(s.explicit_field_alignment(i).has_value());
            }
            return v;
        },
        [](const sema::types::union_t& u) {
            record_view v{u.fields, u.field_names, u.enclosing, {}, {}};
            for (const auto& field : u.ast_fields) {
                v.name_nodes.emplace_back(ast::node_id{field.name});
            }
            v.aligned.assign(u.fields.size(), false);
            return v;
        },
        [](const auto&) -> record_view { UNREACHABLE("only a struct or union has fields"); })};

    if (view.fields.empty()) {
        return stdx::err{
            fmt::format("'{}' has no fields, and C has no empty {}",
                        shown(type),
                        type.get_kind() == sema::type_kind::UNION ? "union" : "struct")};
    }

    std::string body;
    const auto& tree{view.enclosing.ast};
    for (usize i{0}; i < view.fields.size(); ++i) {
        const auto field_name{i < view.names.size() ? view.names[i] : std::string_view{}};
        const auto in_field{[&](const std::string& reason) {
            return stdx::err{fmt::format("field '{}.{}': {}", shown(type), field_name, reason)};
        }};
        if (!view.fields[i]) {
            return stdx::err{
                fmt::format("the type of '{}.{}' isn't resolved", shown(type), field_name)};
        }
        if (view.aligned[i]) {
            return stdx::err{fmt::format("'{}.{}' has an alignment of its own, which a C header "
                                         "can't say the same way for every compiler",
                                         shown(type),
                                         field_name)};
        }
        auto declared{declarator(*view.fields[i], member_name(field_name), "")};
        if (!declared) { return in_field(declared.error()); }

        // A field's `///` is found only where the fields are the ones the source wrote
        if (view.name_nodes.size() == view.fields.size()) {
            const auto at{view.name_nodes[i]};
            if (const auto doc{tree.doc_for({tree.location_of(at), tree.end_location_of(at)})}) {
                body += as_doc(*doc, "    ");
            }
        }
        body += fmt::format("    {};\n", *declared);
    }

    const auto keyword{type.get_kind() == sema::type_kind::UNION ? "union" : "struct"};
    // An `extern packed` aggregate has no padding and an alignment of one, as this pragma gives
    // one under GCC, Clang and MSVC alike
    const auto record{fmt::format("{}{} {} {{\n{}}};\n", doc_of(type), keyword, name, body)};
    definitions_ += packed ? fmt::format("#pragma pack(push, 1)\n{}#pragma pack(pop)\n\n", record)
                           : record + "\n";
    return std::string{name};
}

auto c_header_writer::define_enum(const sema::type&          type,
                                  const sema::types::enum_t& en,
                                  std::string_view           name) -> spelled {
    auto integer{base_name(en.underlying)};
    if (!integer) {
        return stdx::err{fmt::format("the integer behind '{}': {}; give the enum a C integer "
                                     "to sit in, as 'enum : c_int' does",
                                     shown(type),
                                     integer.error())};
    }

    // C leaves an `enum`'s size to the compiler, so the type is its integer and the variants are
    // constants of it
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

    // Only a payload that is itself the pointer reads as one from C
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
    case NORETURN:
    case OPAQUE:   return std::string{"void"};
    case ENUM:     return complete(type);
    case STRUCT:
    case UNION:    return complete(type);
    case SLICE:    return none("is a slice, a pointer and a length together; pass the two apart");
    case VECTOR:   return none("is a vector, which C has no standard type for");
    case CLOSURE:  return none("is a closure, which C can't call");
    case DYN:      return none("is an interface value, which C can't call through");
    default:       return none("has no C type");
    }
}

auto c_header_writer::function_pointer(const sema::types::function& fn, std::string inner)
    -> spelled {
    if (fn.conv != ast::calling_convention::C) {
        return stdx::err{std::string{"a function pointer that isn't 'callconv(.c)' can't be "
                                     "declared for every C compiler"}};
    }
    std::string params;
    for (const auto param : fn.params) {
        if (param->get_kind() == sema::type_kind::ARRAY) {
            return stdx::err{
                fmt::format("'{}' is an array, which C never passes by value", shown(*param))};
        }
        if (!params.empty()) { params += ", "; }
        params += TRY(declarator(*param, "", ""));
    }
    if (fn.is_variadic) { params += params.empty() ? "..." : ", ..."; }
    if (params.empty()) { params = "void"; }
    if (fn.return_type.get_kind() == sema::type_kind::ARRAY) {
        return stdx::err{
            fmt::format("'{}' is an array, which C never returns by value", shown(fn.return_type))};
    }
    return declarator(fn.return_type, fmt::format("(*{})({})", inner, params), "");
}

auto c_header_writer::declarator(const sema::type& type, std::string inner, std::string quals)
    -> spelled {
    const auto joined{[](std::string base, const std::string& rest) {
        return rest.empty() ? base : fmt::format("{} {}", base, rest);
    }};

    if (const auto pointer{nullable_pointer(type)}) {
        return declarator(*pointer, std::move(inner), std::move(quals));
    }

    using enum sema::type_kind;
    switch (type.get_kind()) {
    case POINTER:
    case REFERENCE: {
        const auto& pointee{*sema::pointee_of(type)};
        auto        pointed{fmt::format("*{}{}", quals, inner)};
        while (!pointed.empty() && pointed.back() == ' ') { pointed.pop_back(); }
        const auto held{held_qualifiers(type)};

        // What sits behind a pointer needs only a name, so a type C can't lay out, or one
        // still being written, stays opaque
        if (const auto kind{pointee.get_kind()};
            (kind == STRUCT || kind == UNION) && !nullable_pointer(pointee)) {
            if (!completing_.contains(&pointee)) {
                if (auto whole{complete(pointee)}) { return joined(held + *whole, pointed); }
            }
            return joined(held + TRY(forward(pointee)), pointed);
        }
        if (pointee.get_kind() == ARRAY) { pointed = fmt::format("({})", pointed); }
        return declarator(pointee, std::move(pointed), held);
    }
    case ARRAY: {
        const auto& array{*type.get_data().as_opt<sema::types::array>()};
        if (array.null_terminated) {
            return stdx::err{fmt::format(
                "'{}' keeps a terminator past its length, which a C array has no room for",
                shown(type))};
        }
        if (array.len == 0) {
            return stdx::err{
                fmt::format("'{}' has no elements, and C has no empty array", shown(type))};
        }
        return declarator(
            array.underlying, fmt::format("{}[{}]", inner, array.len), std::move(quals));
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
    default: return joined(quals + TRY(base_name(type)), inner);
    }
}

auto c_header_writer::declare_function(const exported& e) -> spelled {
    const auto& fn{*e.fn};
    const auto& signature{*fn.get_type().get_data().as_opt<sema::types::function>()};
    if (signature.conv != ast::calling_convention::C) {
        return stdx::err{std::string{"it isn't 'callconv(.c)', and a C header can't name another "
                                     "calling convention for every compiler"}};
    }

    // The GIR's parameters carry the names, where they are the signature's own
    const auto  written{fn.get_params()};
    const bool  named{written.size() == signature.params.size()};
    std::string params;
    for (usize i{0}; i < signature.params.size(); ++i) {
        const auto& param{*signature.params[i]};
        const auto  name{named ? member_name(written[i]->name) : std::string{}};
        const auto  shown_name{name.empty() || name == "_" ? fmt::format("parameter {}", i + 1)
                                                           : fmt::format("parameter '{}'", name)};
        if (param.get_kind() == sema::type_kind::ARRAY) {
            return stdx::err{fmt::format(
                "{}: '{}' is an array, which C never passes by value", shown_name, shown(param))};
        }
        auto declared{declarator(param, name == "_" ? std::string{} : name, "")};
        if (!declared) { return stdx::err{fmt::format("{}: {}", shown_name, declared.error())}; }
        if (!params.empty()) { params += ", "; }
        params += *declared;
    }
    if (signature.is_variadic) { params += params.empty() ? "..." : ", ..."; }
    if (params.empty()) { params = "void"; }

    if (signature.return_type.get_kind() == sema::type_kind::ARRAY) {
        return stdx::err{fmt::format("the return type: '{}' is an array, which C never returns "
                                     "by value",
                                     shown(signature.return_type))};
    }
    auto declared{declarator(signature.return_type, fmt::format("{}({})", e.symbol, params), "")};
    if (!declared) { return stdx::err{fmt::format("the return type: {}", declared.error())}; }
    return fmt::format("{}{};\n", doc_of(*e.owner, e.decl), *declared);
}

auto c_header_writer::declare_global(const exported& e) -> spelled {
    const auto& global{*e.global};
    if (global.is_thread_local) {
        return stdx::err{
            std::string{"it is thread-local, which C and C++ headers spell differently"}};
    }
    auto declared{declarator(global.type, e.symbol, global.is_constant ? "const " : "")};
    if (!declared) { return stdx::err{declared.error()}; }
    return fmt::format("{}extern {};\n", doc_of(*e.owner, e.decl), *declared);
}

auto c_header_writer::write(std::string_view guard_name) -> stdx::option<std::string> {
    const auto found{collect()};
    for (const auto& e : found) { taken_.emplace(e.symbol); }

    std::string declarations;
    bool        failed{false};
    for (const auto& e : found) {
        auto declared{!is_c_identifier(e.symbol)
                          ? spelled{stdx::err{std::string{"its symbol is not a name C can write"}}}
                      : e.fn ? declare_function(e)
                             : declare_global(e)};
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

    auto guard{as_identifier(guard_name)};
    stdx::string::inplace_upper(guard);
    std::string out{"// Generated by ghoti from the program's exports. Do not edit.\n"};
    out += fmt::format("#ifndef {0}\n#define {0}\n\n", guard);
    out += "#include <stdbool.h>\n#include <stddef.h>\n#include <stdint.h>\n\n";
    out += "#ifdef __cplusplus\nextern \"C\" {\n#endif\n\n";
    if (!forwards_.empty()) { out += forwards_ + "\n"; }
    out += definitions_;
    out += declarations;
    out += "#ifdef __cplusplus\n}\n#endif\n\n";
    out += fmt::format("#endif // {}\n", guard);
    return out;
}

} // namespace ghoti::sema::analysis
