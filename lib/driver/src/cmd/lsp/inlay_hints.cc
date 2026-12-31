#include "driver/cmd/lsp/inlay_hints.hh"

#include <algorithm>
#include <array>
#include <cctype>
#include <concepts>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "ast/expression.hh"
#include "ast/id.hh"
#include "ast/statement.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/position_index.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "module/module.hh"
#include "module/sema/index.hh"
#include "module/sema/side_tables.hh"
#include "sema/declaration.hh"
#include "support/diagnostic.hh"
#include "syntax/lexer.hh"
#include "syntax/token_type.hh"
#include "types/names.hh"
#include "types/type.hh"

namespace ghoti::lsp {

namespace {

// LSP's `InlayHintKind`
constexpr i32 KIND_TYPE{1};
constexpr i32 KIND_PARAMETER{2};

// A type's text past this length is cut, with the whole of it as the tooltip
constexpr usize MAX_LABEL{40};

struct hint {
    source_location   at;
    std::string       label;
    stdx::option<i32> kind;
    bool              pad_left{false};
    bool              pad_right{false};
    std::string       tooltip{};
};

// The identifier a written expression ends with: `x`, `self.len` and `.len` all name theirs
[[nodiscard]] auto trailing_name(std::string_view text) -> std::string_view {
    while (text.starts_with('&') || text.starts_with('*')) { text.remove_prefix(1); }
    if (text.starts_with("mut ")) { text.remove_prefix(4); }
    const auto word{[](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }};
    if (text.empty() || !std::ranges::all_of(text, [&](char c) { return word(c) || c == '.'; })) {
        return {};
    }
    const auto dot{text.rfind('.')};
    return dot == std::string_view::npos ? text : text.substr(dot + 1);
}

// The name an initializer starts with, `Point` in `Point{` or `Point.new(`
[[nodiscard]] auto leading_name(std::string_view text) -> std::string_view {
    const auto end{std::ranges::find_if(
        text, [](char c) { return !std::isalnum(static_cast<unsigned char>(c)) && c != '_'; })};
    return text.substr(0, static_cast<usize>(end - text.begin()));
}

// Gathers the hints over one range of one module
class hint_writer {
  public:
    hint_writer(const mod::module_t&        module,
                const types::type_name_map& type_names,
                source_span                 range,
                inlay_hint_kinds            kinds)
        : module_{module}, tree_{module.ast}, type_names_{type_names}, range_{range}, kinds_{kinds},
          generic_{generic_spans()} {}

    auto run() -> json {
        if (kinds_.variable_types || kinds_.capture_types) { declared_types(); }
        if (kinds_.parameter_names || kinds_.self_reference || kinds_.defaulted_types) { calls(); }
        if (kinds_.implicit_types) { implicit_types(); }
        if (kinds_.drops) { drops(); }

        std::ranges::stable_sort(hints_, {}, &hint::at);
        auto out = json::array();
        for (auto& found : hints_) {
            json entry{{"position", client_position(module_.source, found.at)},
                       {"label", std::move(found.label)},
                       {"paddingLeft", found.pad_left},
                       {"paddingRight", found.pad_right}};
            if (found.kind) { entry.set("kind", *found.kind); }
            if (!found.tooltip.empty()) { entry.set("tooltip", std::move(found.tooltip)); }
            out.push_back(std::move(entry));
        }
        return out;
    }

  private:
    [[nodiscard]] auto in_range(source_location at) const -> bool {
        return range_.start <= at && at <= range_.end;
    }

    [[nodiscard]] auto span_of(ast::node_id id) const -> source_span {
        return {tree_.location_of(id), tree_.end_location_of(id)};
    }

    // Generic functions and impls, whose analyzed types are one instance's rather than the code's
    [[nodiscard]] auto generic_spans() const -> std::vector<source_span> {
        std::vector<source_span> spans;
        for (const auto id : tree_.nodes_of<ast::function_expr>()) {
            const auto& fn{tree_.get_as<ast::function_expr>(id)};
            const bool  generic{!fn.impl_bounds.empty() ||
                                std::ranges::any_of(fn.parameters, [&](const auto& param) {
                                   return param.is_comptime || param.spells_type() ||
                                          (param.explicit_type &&
                                           module_.source_of(*param.explicit_type) == "auto");
                                })};
            if (generic) { spans.emplace_back(span_of(id)); }
        }
        for (const auto id : tree_.nodes_of<ast::impl_stmt>()) {
            if (!tree_.get_as<ast::impl_stmt>(id).impl_params.empty()) {
                spans.emplace_back(span_of(id));
            }
        }
        return spans;
    }

    [[nodiscard]] auto in_generic(source_location at) const -> bool {
        return std::ranges::any_of(
            generic_, [&](const source_span& span) { return span.start <= at && at < span.end; });
    }

    // A type as a hint names it, or none for one a hint can't say anything useful about
    [[nodiscard]] auto shown(const types::type& type) const -> stdx::option<std::string> {
        using enum types::type_kind;
        switch (type.get_kind()) {
        case POISON:
        case TYPE:
        case FUNCTION:
        case CLOSURE:
        case MODULE:
        case LABEL:
        case VOID_:
        case NORETURN:
        case UNDEFINED:
        case AUTO:      return stdx::none;
        default:        return type.to_string(type_names_);
        }
    }

    auto add_type(source_location at, std::string text, std::string_view prefix) -> void {
        hint found{.at = at, .label = {}, .kind = KIND_TYPE};
        if (text.size() > MAX_LABEL) {
            found.tooltip = text;
            text          = text.substr(0, MAX_LABEL - 3) + "...";
        }
        found.label = std::string{prefix} + text;
        hints_.emplace_back(std::move(found));
    }

    // Declarations of members, which aren't locals however deep they're written
    [[nodiscard]] auto member_decls() const -> ankerl::unordered_dense::set<usize> {
        ankerl::unordered_dense::set<usize> members;
        const auto                          add{[&](const auto& list) {
            for (const auto member : list) { members.insert(ast::node_id{member}.get_index()); }
        }};
        for (const auto id : tree_.nodes_of<ast::struct_expr>()) {
            add(tree_.get_as<ast::struct_expr>(id).members);
        }
        for (const auto id : tree_.nodes_of<ast::union_expr>()) {
            add(tree_.get_as<ast::union_expr>(id).members);
        }
        for (const auto id : tree_.nodes_of<ast::enum_expr>()) {
            add(tree_.get_as<ast::enum_expr>(id).members);
        }
        for (const auto id : tree_.nodes_of<ast::impl_stmt>()) {
            add(tree_.get_as<ast::impl_stmt>(id).members);
        }
        return members;
    }

    // `let x = 1` gets `: comptime_int`, `|v|` its element type
    auto declared_types() -> void {
        using sema::index::symbol_kind;
        const auto members{member_decls()};
        for (const auto& declared : module_.index.symbols().all()) {
            if (declared.annotation) { continue; }
            const bool binding{declared.kind == symbol_kind::BINDING ||
                               declared.kind == symbol_kind::CAPTURE};
            const bool local{
                (declared.kind == symbol_kind::VARIABLE || declared.kind == symbol_kind::CONSTANT ||
                 declared.kind == symbol_kind::PARAMETER) &&
                declared.scope && !(declared.decl && members.contains(declared.decl->get_index()))};
            if (!(binding ? kinds_.capture_types : local && kinds_.variable_types)) { continue; }

            const auto at{tree_.end_location_of(declared.name)};
            const auto name{tree_.get_as_opt<ast::identifier_expr>(declared.name)};
            if (!in_range(at) || !name || name->name == "self" || in_generic(at)) { continue; }
            const auto type{module_.get_sema_type_opt(declared.name)};
            auto       text{type ? shown(*type) : stdx::none};
            if (!text) { continue; }

            // `const p = Point{ ... }` already says what it is
            const auto decl{declared.decl ? tree_.get_as_opt<ast::decl_stmt>(*declared.decl)
                                          : stdx::none};
            if (decl && decl->value && initializer_names(declared.name, *decl->value, *text)) {
                continue;
            }
            add_type(at, std::move(*text), ": ");
        }
    }

    // Whether the value after a declared name starts with the type it has
    [[nodiscard]] auto initializer_names(ast::node_id     name,
                                         ast::expr_handle value,
                                         std::string_view type) const -> bool {
        const auto text{
            module_.source_between(tree_.end_location_of(name), tree_.end_location_of(value))};
        const auto start{text.find_first_not_of(" \t\r\n=")};
        if (start == std::string_view::npos) { return false; }
        return leading_name(text.substr(start)) == type;
    }

    // The function literal a declaration holds, for its `self`
    [[nodiscard]] static auto function_of(const sema::declaration_ref& declaration)
        -> stdx::option<const ast::function_expr&> {
        if (!declaration.owner || !declaration.decl) { return stdx::none; }
        const auto& owner{*declaration.owner};
        const auto  decl{owner.ast.get_as_opt<ast::decl_stmt>(*declaration.decl)};
        if (!decl || !decl->value) { return stdx::none; }
        return owner.ast.get_as_opt<ast::function_expr>(*decl->value);
    }

    // Whether the `.` before a method passes the value written before it as `self`
    [[nodiscard]] auto passes_receiver(const ast::dot_expr& dot) const -> bool {
        const auto type{module_.get_sema_type_opt(dot.object)};
        return type && type->get_kind() != types::type_kind::TYPE &&
               type->get_kind() != types::type_kind::MODULE;
    }

    auto calls() -> void {
        for (const auto id : tree_.nodes_of<ast::call_expr>()) {
            const auto span{span_of(id)};
            if (span.end < range_.start || range_.end < span.start) { continue; }
            const auto& call{tree_.get_as<ast::call_expr>(id)};

            const auto         dot{tree_.get_as_opt<ast::dot_expr>(call.function)};
            const ast::node_id callee{dot ? ast::node_id{dot->member}
                                          : ast::node_id{call.function}};
            const auto         callee_name{tree_.get_as_opt<ast::identifier_expr>(callee)};
            if (!callee_name) { continue; }
            const auto declaration{sema::declaration_at(module_, callee)};
            if (!declaration) { continue; }
            const bool receiver{dot && passes_receiver(*dot)};

            if (kinds_.defaulted_types) {
                defaulted_types(id, call, callee, *declaration, receiver);
            }
            if (receiver && kinds_.self_reference) { self_reference(*dot, *declaration); }
            if (kinds_.parameter_names) {
                parameter_names(call,
                                callee_name->name,
                                *declaration,
                                receiver,
                                module_.index.left_out(id.get_index()));
            }
        }
    }

    // `}` reads `} drops b, a`, with a `?` after one that is dropped only where nothing moved it
    auto drops() -> void {
        struct scope {
            source_span                                          span;
            std::vector<std::pair<source_location, std::string>> names{};
        };
        std::vector<scope> scopes;
        for (const auto id : tree_.nodes_of<ast::block_stmt>()) {
            // The block a destructuring is parsed as isn't written, and its names outlive it
            const auto            span{span_of(id)};
            const source_location next{span.start.line, span.start.column + 1};
            if (module_.source_between(span.start, next) != "{") { continue; }
            scopes.emplace_back<scope>({.span = span});
        }
        // The block a parameter or a capture is for, which starts after it with no statement
        // between
        const auto               opened_after{[&](source_location at) {
            auto body{scopes.end()};
            for (auto s{scopes.begin()}; s != scopes.end(); ++s) {
                const bool sooner{body == scopes.end() || s->span.start < body->span.start};
                if (at < s->span.start && sooner) { body = s; }
            }
            if (body == scopes.end()) { return body; }
            const auto between{module_.source_between(at, body->span.start)};
            const bool apart{std::ranges::any_of(
                std::array<std::string_view, 5>{";", "}", " = ", "else", "let "},
                [&](std::string_view mark) { return between.contains(mark); })};
            return apart ? scopes.end() : body;
        }};
        std::vector<source_span> taken_apart;
        for (const auto id : tree_.nodes_of<ast::block_stmt>()) {
            const auto            span{span_of(id)};
            const source_location next{span.start.line, span.start.column + 1};
            if (module_.source_between(span.start, next) != "{") { taken_apart.emplace_back(span); }
        }
        // Whether `at` names a parameter or a capture, which goes with the block after it
        const auto opens{[&](source_location at) {
            return std::ranges::none_of(taken_apart, [&](const source_span& span) {
                return span.start <= at && at < span.end;
            });
        }};
        const auto note{[&](ast::node_id declared, std::string_view name, bool is_statement) {
            const auto sometimes{module_.index.dropped(declared.get_index())};
            if (!sometimes) { return; }
            const auto at{tree_.location_of(declared)};
            // The innermost block is the one that starts last
            auto inner{!is_statement && opens(at) ? opened_after(at) : scopes.end()};
            for (auto s{scopes.begin()}; s != scopes.end(); ++s) {
                const bool holds{s->span.start <= at && at < s->span.end};
                if (holds && (inner == scopes.end() || inner->span.start < s->span.start)) {
                    inner = s;
                }
            }
            if (inner == scopes.end()) { return; }
            inner->names.emplace_back(at, fmt::format("{}{}", name, *sometimes ? "?" : ""));
        }};
        for (const auto id : tree_.nodes_of<ast::decl_stmt>()) {
            const ast::node_id name{tree_.get_as<ast::decl_stmt>(id).name};
            if (const auto ident{tree_.get_as_opt<ast::identifier_expr>(name)}) {
                note(id, ident->name, true);
            }
        }
        // A pattern's names are each declared where they are written
        for (const auto id : tree_.nodes_of<ast::identifier_expr>()) {
            note(id, tree_.get_as<ast::identifier_expr>(id).name, false);
        }
        for (auto& [span, names] : scopes) {
            if (names.empty() || !in_range(span.end)) { continue; }
            // Last declared goes first
            std::ranges::sort(names, std::ranges::greater{}, &decltype(names)::value_type::first);
            hints_.emplace_back<hint>(
                {.at       = span.end,
                 .label    = fmt::format("drops {}", fmt::join(names | std::views::values, ", ")),
                 .kind     = stdx::none,
                 .pad_left = true,
                 .tooltip =
                     "What goes as this scope ends, in order. One with a `?` goes only where "
                     "nothing moved it first"});
        }
    }

    // `p.grow()` with `fn(&mut self)` reads `&mut p.grow()`
    auto self_reference(const ast::dot_expr& dot, const sema::declaration_ref& declaration)
        -> void {
        const auto fn{function_of(declaration)};
        if (!fn || !fn->self || !fn->self->modifier.is_ref()) { return; }
        const auto object{module_.get_sema_type_opt(dot.object)};
        if (!object || object->get_kind() == types::type_kind::POINTER ||
            object->get_kind() == types::type_kind::REFERENCE) {
            return;
        }
        const auto at{expression_span(tree_, ast::node_id{dot.object}).start};
        if (!in_range(at)) { return; }
        hints_.emplace_back<hint>({.at    = at,
                                   .label = fn->self->modifier.is_mutable_ref() ? "&mut " : "&",
                                   .kind  = stdx::none});
    }

    auto parameter_names(const ast::call_expr&                         call,
                         std::string_view                              callee,
                         const sema::declaration_ref&                  declaration,
                         bool                                          receiver,
                         sema::index::module_index::left_out_arguments left_out) -> void {
        const auto names{sema::callable_params(declaration)};
        if (!names) { return; }
        const usize self{receiver && !names->empty() && names->front().name == "self" ? usize{1}
                                                                                      : usize{0}};
        // A call that lists `self` itself leaves out what comes after it
        const usize listed{
            self == 0 && !names->empty() && names->front().name == "self" ? usize{1} : usize{0}};
        const usize skip{std::min(self + left_out.count, names->size())};
        const usize given{names->size() - skip};
        for (usize i{0}; i < call.arguments.size() && i < given; ++i) {
            if (i < call.pack_expansions.size() && call.pack_expansions[i]) { return; }
            const auto param{(*names)[i < listed                    ? i
                                      : i < listed + left_out.first ? i + self
                                                                    : i + skip]
                                 .name};
            if (param.size() <= 1 || param.starts_with('_') || param == "self") { continue; }
            if (given == 1 && call.arguments.size() == 1 && callee.ends_with(param)) { continue; }

            const auto [start, text]{call.arguments[i].visit([&](auto arg) {
                if constexpr (std::same_as<decltype(arg), ast::explicit_type_id>) {
                    return std::pair{tree_.location_of(arg), module_.source_of(arg)};
                } else {
                    const auto span{expression_span(tree_, ast::node_id{arg})};
                    return std::pair{span.start, module_.source_between(span.start, span.end)};
                }
            })};
            if (!in_range(start) || trailing_name(text) == param) { continue; }
            hints_.emplace_back<hint>({.at        = start,
                                       .label     = std::string{param} + ":",
                                       .kind      = KIND_PARAMETER,
                                       .pad_right = true});
        }
    }

    // Whether the last thing before the `)` of the call at `span` is a comma
    [[nodiscard]] auto ends_in_comma(const source_span& span) const -> bool {
        using kind = syntax::token_type_t;
        const auto    text{module_.source_between(span.start, span.end)};
        syntax::lexer lexer{text};
        auto          before{kind::END};
        auto          last{kind::END};
        for (auto token{lexer.advance()}; token.type != kind::END; token = lexer.advance()) {
            const bool comment{token.type == kind::COMMENT || token.type == kind::DOC_COMMENT ||
                               token.type == kind::MODULE_DOC_COMMENT};
            if (!comment) { before = std::exchange(last, token.type); }
        }
        return before == kind::COMMA;
    }

    // `gather(n)` reads `gather(C: List(u8), n)`, where nothing but a default says what `C` is
    auto defaulted_types(ast::node_id                 id,
                         const ast::call_expr&        call,
                         ast::node_id                 callee,
                         const sema::declaration_ref& declaration,
                         bool                         receiver) -> void {
        // A call that lists `self` itself leaves out what comes after it
        const auto names{sema::callable_params(declaration)};
        const bool listed{!receiver && names && !names->empty() && names->front().name == "self"};
        const auto first{module_.index.left_out(id.get_index()).first + (listed ? 1 : 0)};
        auto       at{span_of(id).end};
        if (first < call.arguments.size()) {
            at = call.arguments[first].visit([&](auto arg) {
                if constexpr (std::same_as<decltype(arg), ast::explicit_type_id>) {
                    return tree_.location_of(arg);
                } else {
                    return expression_span(tree_, ast::node_id{arg}).start;
                }
            });
        } else if (at.column > 0) {
            --at.column;
        }
        if (!in_range(at)) { return; }
        // After the last argument the comma comes first, unless the call has one there
        const bool last{first >= call.arguments.size()};
        bool       follows{!call.arguments.empty() && !(last && ends_in_comma(span_of(id)))};
        for (const auto& [param, value, by_default] : module_.index.settled(callee.get_index())) {
            if (!by_default) { continue; }
            hints_.emplace_back<hint>(
                {.at        = at,
                 .label     = last ? fmt::format("{}{}: {}", follows ? ", " : "", param, value)
                                   : fmt::format("{}: {},", param, value),
                 .kind      = KIND_PARAMETER,
                 .pad_right = !last});
            follows = true;
        }
    }

    // `.red` reads `Color.red`, `.{ ... }` reads `Point.{ ... }`
    auto implicit_types() -> void {
        ankerl::unordered_dense::set<usize> field_names;
        for (const auto id : tree_.nodes_of<ast::initializer_expr>()) {
            const auto& init{tree_.get_as<ast::initializer_expr>(id)};
            for (const auto& entry : init.initializers) {
                if (entry.member) { field_names.insert(ast::node_id{*entry.member}.get_index()); }
            }
            if (!init.object_type) { implicit_type(id); }
        }
        for (const auto id : tree_.nodes_of<ast::implicit_access_expr>()) {
            if (!field_names.contains(id.get_index())) { implicit_type(id); }
        }
    }

    auto implicit_type(ast::node_id id) -> void {
        // An untyped initializer's node starts at its `{`, after the `.` the hint goes before
        auto at{tree_.location_of(id)};
        if (id.is<ast::initializer_expr>() && at.column > 0 &&
            module_.source_between({at.line, at.column - 1}, at) == ".") {
            at.column -= 1;
        }
        if (!in_range(at) || in_generic(at)) { return; }
        const auto type{module_.get_sema_type_opt(id)};
        if (!type || type->get_kind() == types::type_kind::ENUM_LITERAL) { return; }
        if (auto text{shown(*type)}) { add_type(at, std::move(*text), ""); }
    }

  private:
    const mod::module_t&        module_;
    const ast::AST&             tree_;
    const types::type_name_map& type_names_;
    source_span                 range_;
    inlay_hint_kinds            kinds_;
    std::vector<source_span>    generic_;
    std::vector<hint>           hints_;
};

} // namespace

auto inlay_hint_kinds::from(json_view options, inlay_hint_kinds base) -> inlay_hint_kinds {
    auto kinds{base};
    kinds.variable_types  = options.value("variableTypes", kinds.variable_types);
    kinds.parameter_names = options.value("parameterNames", kinds.parameter_names);
    kinds.capture_types   = options.value("captureTypes", kinds.capture_types);
    kinds.self_reference  = options.value("selfReference", kinds.self_reference);
    kinds.implicit_types  = options.value("implicitTypes", kinds.implicit_types);
    kinds.defaulted_types = options.value("defaultedTypes", kinds.defaulted_types);
    kinds.drops           = options.value("drops", kinds.drops);
    return kinds;
}

auto inlay_hints(const mod::module_t&        module,
                 const types::type_name_map& type_names,
                 source_span                 range,
                 inlay_hint_kinds            kinds) -> json {
    PROFILE_FUNCTION();
    return hint_writer{module, type_names, range, kinds}.run();
}

} // namespace ghoti::lsp
