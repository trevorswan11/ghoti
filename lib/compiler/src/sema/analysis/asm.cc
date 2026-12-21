#include "asm.hh"

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/enum.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "compiler/ast/expression.hh"
#include "compiler/ast/handle.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/kind.hh"
#include "compiler/ast/primitive.hh"
#include "compiler/codegen/target.hh"
#include "compiler/gir/instruction.hh"
#include "compiler/gir/layout.hh"
#include "compiler/ip/pool.hh"
#include "compiler/module/sema/error.hh"
#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/uir/uir.hh"

namespace ghoti::sema::analysis {

namespace {

[[nodiscard]] auto has_option(u32 bits, ast::asm_expr::option opt) noexcept -> bool {
    return (bits & (1U << static_cast<u32>(opt))) != 0;
}

// The written node a source names, its own location when it isn't a node
[[nodiscard]] auto node_source(ast::node_id id) -> source { return source{id}; }

// Whether `operand` is a numeric address, not a local label like `1b` or `2f`
[[nodiscard]] auto is_numeric_address(std::string_view operand) -> bool {
    const auto digit{[](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; }};
    if (operand.empty() || !digit(operand.front())) { return false; }
    if (operand.starts_with("0x") || operand.starts_with("0X")) { return true; }
    const auto end{std::ranges::find_if_not(operand, digit)};
    return end == operand.end() || std::string_view{" \t#"}.contains(*end);
}

// The first x86 statement that branches straight to a numeric address, as `jmp 0x10` does
[[nodiscard]] auto absolute_branch(std::string_view tmpl) -> stdx::option<std::string_view> {
    while (!tmpl.empty()) {
        const auto cut{tmpl.find_first_of("\n;")};
        auto       stmt{stdx::string::substr(tmpl, 0, cut)};
        tmpl.remove_prefix(cut == std::string_view::npos ? tmpl.size() : cut + 1);

        const auto blank{std::string_view{" \t\r"}};
        stmt.remove_prefix(std::min(stmt.find_first_not_of(blank), stmt.size()));
        const auto mnemonic{stdx::string::substr(stmt, 0, stmt.find_first_of(blank))};
        auto       operand{stdx::string::substr(stmt, mnemonic.size())};
        operand.remove_prefix(std::min(operand.find_first_not_of(blank), operand.size()));

        const bool branch{mnemonic.starts_with('j') || mnemonic.starts_with("call") ||
                          mnemonic.starts_with("loop")};
        if (branch && is_numeric_address(operand)) { return stmt; }
    }
    return stdx::none;
}

} // namespace

auto inline_asm::check_asm_form(const source& src) -> result<void> {
    const auto id{src.as_opt<ast::node_id>()};
    if (!id) { return {}; }
    const auto& node{a_.u_.source->ast.get_as<ast::asm_expr>(*id)};
    const auto& ast{a_.u_.source->ast};
    const auto  fail{[&](const source& at, std::string message) -> result<void> {
        return a_.comp_.report(a_.u_, at, sema::error::ILLEGAL_INLINE_ASM, std::move(message));
    }};

    // Only an output may be discarded, since an input has to pass something in
    for (const auto& op : node.inputs) {
        if (!op.value) {
            return fail(node_source(op.constraint),
                        "An asm input operand needs a value; only outputs may be `_`");
        }
    }

    // Each operand constraint is exactly one well-formed LLVM constraint of its direction
    const auto check_constraint{[&](ast::string_handle constraint, bool is_output) -> result<void> {
        const auto text{ast.get_as<ast::string_expr>(constraint).value};
        const auto parsed{llvm::InlineAsm::ParseConstraints(text)};
        const bool well_formed{parsed.size() == 1 &&
                               (parsed.front().Type == llvm::InlineAsm::isOutput) == is_output &&
                               parsed.front().Type != llvm::InlineAsm::isClobber};
        if (well_formed) { return {}; }
        return fail(
            node_source(constraint),
            fmt::format("Invalid asm {} constraint \"{}\"", is_output ? "output" : "input", text));
    }};
    for (const auto& op : node.outputs) { TRY(check_constraint(op.constraint, true)); }
    for (const auto& op : node.inputs) { TRY(check_constraint(op.constraint, false)); }

    usize bound_outputs{0};
    usize result_slots{0};
    for (const auto& op : node.outputs) {
        if (!op.value) {
            ++result_slots;
            continue;
        }

        // An output names something it can store to
        ++bound_outputs;
        const auto kind{(*op.value)->get_kind()};
        const bool assignable{kind == ast::node_kind::IDENTIFIER_EXPRESSION ||
                              kind == ast::node_kind::DOT_EXPRESSION ||
                              kind == ast::node_kind::INDEX_EXPRESSION ||
                              kind == ast::node_kind::DEREFERENCE_EXPRESSION ||
                              kind == ast::node_kind::IMPLICIT_ACCESS_EXPRESSION};
        if (!assignable) {
            return fail(node_source(*op.value),
                        "An asm output operand must be an assignable lvalue");
        }
    }

    const bool has_volatile{node.has_option(ast::asm_expr::option::VOLATILE)};
    const bool has_noreturn{node.has_option(ast::asm_expr::option::NORETURN)};
    for (const auto opt : stdx::enum_range<ast::asm_expr::option>()) {
        if (std::ranges::count(node.options, opt) > 1) { return fail(src, "Duplicate asm option"); }
    }
    if (node.has_option(ast::asm_expr::option::INTEL) &&
        node.has_option(ast::asm_expr::option::ATT)) {
        return fail(src, "The asm options 'intel' and 'att' are mutually exclusive");
    }

    // `volatile` is never implied, so an asm with no outputs states it or has no effect
    if (node.outputs.empty() && !has_volatile) {
        return fail(src, "An asm block with no output operands must be marked `volatile`");
    }
    if (result_slots > 1) {
        return fail(src, "An asm block may have at most one `_` result operand");
    }
    if (result_slots == 1 && !node.result_type) {
        return fail(src,
                    "An asm block with a `_` result operand needs an explicit result type, e.g. "
                    "`asm u32 { ... }`");
    }
    if (result_slots == 1 && node.outputs.size() != 1) {
        return fail(src, "An asm block with a `_` result operand may not bind any other outputs");
    }
    if (result_slots == 0 && node.result_type) {
        return fail(src, "An asm result type is only meaningful alongside a `_` result operand");
    }
    if (has_noreturn && (bound_outputs > 0 || result_slots > 0)) {
        return fail(src, "A `noreturn` asm block cannot bind any output operands");
    }

    // A `%N` placeholder indexes an operand, the outputs numbered before the inputs
    const auto& tmpl{ast.get_as<ast::string_expr>(node.tmpl).value};
    const usize operands{node.outputs.size() + node.inputs.size()};
    for (usize i{0}; i + 1 < tmpl.size(); ++i) {
        if (tmpl[i] != '%') { continue; }
        if (tmpl[i + 1] == '%') {
            ++i;
            continue;
        }
        if (std::isdigit(static_cast<unsigned char>(tmpl[i + 1])) == 0) { continue; }
        usize index{0};
        usize j{i + 1};
        for (; j < tmpl.size() && std::isdigit(static_cast<unsigned char>(tmpl[j])) != 0; ++j) {
            index = (index * 10) + static_cast<usize>(tmpl[j] - '0');
        }
        i = j - 1;
        if (index >= operands) {
            return fail(src,
                        fmt::format("asm template references operand %{} but {} operand(s) are "
                                    "given (outputs are numbered first, then inputs)",
                                    index,
                                    operands));
        }
    }

    // A COFF object can't relocate a branch against a bare address, which LLVM asserts on
    const auto triple{codegen::resolve_target_triple(a_.comp_.ctx().target_opts.triple_str)};
    if (triple.isOSBinFormatCOFF() && triple.isX86()) {
        if (const auto stmt{absolute_branch(tmpl)}) {
            return fail(src,
                        fmt::format("asm branch '{}' targets a numeric address, which a COFF "
                                    "object can't relocate; branch to a label or through a "
                                    "register",
                                    *stmt));
        }
    }

    return {};
}

auto inline_asm::require_register_type(sema::type&      type,
                                       std::string_view role,
                                       std::string_view text,
                                       const source&    src) -> result<void> {
    // A register holds a value of some size, which `void`, `u0` and other empty types don't have
    const auto kind{type.get_kind()};
    if (kind != sema::type_kind::VOID_ && kind != sema::type_kind::NORETURN) {
        TRY(a_.layout_ready(type, src));
        const auto layout{codegen::type_layout::resolve(a_.comp_.ctx().target_opts.triple_str)};
        if (gir::size_of(type, layout) != 0) { return {}; }
    }

    return a_.comp_.report(
        a_.u_,
        src,
        sema::error::ILLEGAL_INLINE_ASM,
        fmt::format("asm {} '{}' is a '{}', which has no size to pass in a register",
                    role,
                    text,
                    a_.comp_.ctx().type_display_name(type)));
}

auto inline_asm::analyze_asm(inst_id inst) -> result<operand> {
    auto        rec{a_.record(inst)};
    const auto& src{a_.src_of(inst)};
    TRY(a_.require_runtime(src));
    TRY(check_asm_form(src));
    const auto tmpl{rec.str_field()};
    const auto result_type_ref{rec.ref_field()};

    std::vector<std::pair<std::string_view, stdx::option<ref>>> outputs;
    for (u32 i{0}, count{rec.count()}; i < count; ++i) {
        const auto text{rec.str_field()};
        outputs.emplace_back(text, rec.ref_field());
    }

    std::vector<std::pair<std::string_view, stdx::option<ref>>> inputs;
    for (u32 i{0}, count{rec.count()}; i < count; ++i) {
        const auto text{rec.str_field()};
        inputs.emplace_back(text, rec.ref_field());
    }

    std::vector<std::string_view> clobbers;
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { clobbers.emplace_back(rec.str_field()); }
    const auto bits{rec.u32_field()};

    gir::inline_asm info;
    info.is_volatile   = has_option(bits, ast::asm_expr::option::VOLATILE);
    info.is_noreturn   = has_option(bits, ast::asm_expr::option::NORETURN);
    info.align_stack   = has_option(bits, ast::asm_expr::option::ALIGN_STACK);
    info.intel_dialect = has_option(bits, ast::asm_expr::option::INTEL);
    info.tmpl          = gir::asm_template(tmpl);

    // The constraint list names the outputs, then the inputs, then the clobbers
    std::vector<std::string> pieces;
    for (const auto& [text, value] : outputs) { pieces.emplace_back(text); }
    for (const auto& [text, value] : inputs) { pieces.emplace_back(text); }
    for (const auto clobber : clobbers) { pieces.emplace_back(fmt::format("~{{{}}}", clobber)); }
    info.constraints = fmt::format("{}", fmt::join(pieces, ","));

    std::vector<gir::value> values;
    values.reserve(inputs.size());
    for (const auto& [text, value] : inputs) {
        if (!value) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::ILLEGAL_INLINE_ASM,
                fmt::format("asm input '{}' needs a value; only an output can be "
                            "'_'",
                            text));
        }
        const auto given{TRY(a_.resolve_value(*value, src))};
        // A value that only exists at compile time reports itself on the way to runtime first
        auto passed{TRY(a_.as_runtime(given, src))};
        TRY(require_register_type(a_.type_of(given), "input", text, src));
        values.emplace_back(std::move(passed));
    }

    // An output written to a place gets its address, and `_` is the asm's own result
    stdx::option<sema::type&> result_type;
    for (const auto& [text, value] : outputs) {
        if (!value) {
            info.has_result_slot = true;
            if (!result_type_ref) {
                return a_.comp_.report(a_.u_,
                                       src,
                                       sema::error::ILLEGAL_INLINE_ASM,
                                       "An output to `_` is the `asm`'s result, which needs the "
                                       "result's type written");
            }

            result_type.emplace(*TRY(a_.resolve_type(*result_type_ref, src)));
            TRY(require_register_type(*result_type, "result", text, src));
            continue;
        }

        const auto out{TRY(a_.address_of(*value, src))};
        TRY(require_register_type(*out.pointee, "output", text, src));
        info.output_addrs.emplace_back(out.address);
    }

    auto&      void_type{a_.builtin(sema::type_kind::VOID_)};
    auto&      asm_type{result_type.value_or(void_type)};
    const bool noreturn{info.is_noreturn};
    const auto dest{a_.builder_.emit_inline_asm(std::move(info), std::move(values), asm_type)};
    if (noreturn) {
        a_.builder_.emit_unreachable();
        return a_.comp_.constants().intern(ip::undefined_value{},
                                           a_.builtin(sema::type_kind::NORETURN));
    }

    if (dest) { return gir::value{*dest, asm_type}; }
    return a_.void_value();
}

} // namespace ghoti::sema::analysis
