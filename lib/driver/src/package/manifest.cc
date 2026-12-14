#include "driver/package/manifest.hh"

#include <algorithm>
#include <filesystem>
#include <ostream>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>
#include <stdx/variant.hh>

#include "compiler/ast/ast.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/statement.hh"
#include "compiler/ip/index.hh"
#include "compiler/ip/pool.hh"
#include "compiler/module/file_loader.hh"
#include "compiler/module/module.hh"
#include "compiler/module/stdlib.hh"
#include "compiler/sema/astgen/astgen.hh"
#include "compiler/sema/cfg_evaluator.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/sema.hh"
#include "compiler/sema/type.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/build/options.hh"
#include "driver/package/semver.hh"
#include "ghoti/config.h"
#include "support/diagnostic.hh"
#include "support/file_cache.hh"
#include "support/path_utils.hh"

namespace ghoti::package {

namespace {

constexpr std::string_view PACKAGE_NAME{"package"};
constexpr std::string_view PACKAGE_TYPE{"build.Package"};
constexpr std::string_view SCHEMA_MODULE{"build"};

// A field's name or an element's index, on the way from `package` to a value inside it
using step  = stdx::variant<std::string_view, usize>;
using steps = std::vector<step>;

[[nodiscard]] auto step_of(std::string_view name) -> step { return step{name}; }
[[nodiscard]] auto step_of(usize index) -> step { return step{index}; }

// The way to a value, as `where("artifacts", 2, "root")`
template <typename... Parts> [[nodiscard]] auto where(Parts&&... parts) -> steps {
    steps out;
    (out.emplace_back(step_of(std::forward<Parts>(parts))), ...);
    return out;
}

// Something wrong with the manifest, at the value `at` leads to
struct problem {
    sema::error code;
    std::string message;
    steps       at{};
};

// The expression a value was written as, with the `&` or `.some(...)` around it taken off
[[nodiscard]] auto unwrapped(const ast::AST& ast, ast::node_id node) -> ast::node_id {
    while (true) {
        if (const auto reference{ast.get_as_opt<ast::reference_expr>(node)}) {
            node = ast::node_id{reference->rhs};
        } else if (const auto call{ast.get_as_opt<ast::call_expr>(node)};
                   call && call->arguments.size() == 1 &&
                   ast::node_id{call->function}.is<ast::implicit_access_expr>()) {
            const auto argument{call->arguments.front().as_opt<ast::expr_handle>()};
            if (!argument) { return node; }
            node = ast::node_id{*argument};
        } else {
            return node;
        }
    }
}

// Where the value `at` leads to is written, or the nearest value around it when a default filled
// it in
[[nodiscard]] auto written_at(const ast::AST& ast, ast::node_id root, gsl::span<const step> at)
    -> ast::node_id {
    auto node{root};
    for (const auto& next : at) {
        const auto inner{unwrapped(ast, node)};
        const auto list{ast.get_as_opt<ast::initializer_expr>(inner)};
        if (!list) { return node; }

        stdx::option<ast::node_id> found;
        usize                      position{0};
        for (const auto& entry : list->initializers) {
            const bool matches{next.visit(
                [&](std::string_view name) {
                    return entry.member &&
                           ast.get_as<ast::identifier_expr>(
                                  ast.get_as<ast::implicit_access_expr>(*entry.member).member)
                                   .name == name;
                },
                [&](usize index) { return !entry.member && position == index; })};
            if (matches) { found.emplace(ast::node_id{entry.value}); }
            if (!entry.member) { ++position; }
        }
        if (!found) { return node; }
        node = *found;
    }
    return node;
}

// The name of a kind of expression a manifest may not hold, for the error that refuses it
[[nodiscard]] auto described(ast::node_kind kind) -> std::string_view {
    using enum ast::node_kind;
    switch (kind) {
    case CALL_EXPRESSION:       return "a call";
    case FUNCTION_EXPRESSION:   return "a function";
    case IDENTIFIER_EXPRESSION: return "a name";
    case DOT_EXPRESSION:        return "a name";
    case BINARY_EXPRESSION:
    case UNARY_EXPRESSION:      return "an operator";
    case IF_EXPRESSION:
    case MATCH_EXPRESSION:      return "a branch";
    case STRUCT_EXPRESSION:
    case UNION_EXPRESSION:
    case ENUM_EXPRESSION:
    case INTERFACE_EXPRESSION:  return "a type declaration";
    default:                    return "this expression";
    }
}

// Checks that `node` is a literal: text, a number, a flag, `.name`, `.name(literal)`, `.{ ... }`
// or `&.{ ... }` of literals. Anything else is reported, since a manifest is data
auto check_literal(const ast::AST& ast, ast::node_id node, std::vector<ast::node_id>& refused)
    -> void {
    using enum ast::node_kind;
    switch (node.get_kind()) {
    case STRING_EXPRESSION:
    case INT_LITERAL_EXPRESSION:
    case BOOL_EXPRESSION:
    case IMPLICIT_ACCESS_EXPRESSION: return;
    case REFERENCE_EXPRESSION:       {
        const ast::node_id inner{ast.get_as<ast::reference_expr>(node).rhs};
        if (!inner.is<ast::initializer_expr>()) { return refused.push_back(node); }
        return check_literal(ast, inner, refused);
    }
    case INITIALIZER_EXPRESSION: {
        const auto& list{ast.get_as<ast::initializer_expr>(node)};
        if (list.object_type) { return refused.push_back(node); }
        for (const auto& entry : list.initializers) {
            if (entry.spread || entry.shorthand) { return refused.push_back(node); }
            check_literal(ast, ast::node_id{entry.value}, refused);
        }
        return;
    }
    case CALL_EXPRESSION: {
        // `.some("text")`: a variant with what it holds
        const auto& call{ast.get_as<ast::call_expr>(node)};
        if (!ast::node_id{call.function}.is<ast::implicit_access_expr>() || call.modifier) {
            return refused.push_back(node);
        }
        for (const auto& argument : call.arguments) {
            const auto value{argument.as_opt<ast::expr_handle>()};
            if (!value) { return refused.push_back(node); }
            check_literal(ast, ast::node_id{*value}, refused);
        }
        return;
    }
    default: refused.push_back(node);
    }
}

// The manifest's two statements, once it is known to hold nothing else
struct shape {
    ast::node_id declaration;
    ast::node_id value;
};

// Checks that `module` is `import build;` and one `pub const package: build.Package = <data>;`
[[nodiscard]] auto check_shape(const mod::module_t& module, sema::diagnostics& found)
    -> stdx::option<shape> {
    const auto& ast{module.ast};
    const auto  refuse{[&](ast::node_id at, std::string message) {
        found.emplace_back(std::move(message), sema::error::MANIFEST_NOT_DATA, ast.location_of(at));
    }};

    stdx::option<shape> declared;
    bool                imported{false};
    for (const auto root : ast.get_roots()) {
        if (const auto import{ast.get_as_opt<ast::import_stmt>(root)}) {
            const auto library{ast.get_as_opt<ast::identifier_expr>(ast::node_id{import->payload})};
            if (!library || library->name != SCHEMA_MODULE || import->alias ||
                import->is_c_header || ast::import_stmt::is_public(root)) {
                refuse(root, "A manifest imports only 'build', as 'import build;'");
            }
            imported = true;
            continue;
        }

        const auto decl{ast.get_as_opt<ast::decl_stmt>(root)};
        const bool is_package{decl &&
                              ast.get_as<ast::identifier_expr>(decl->name).name == PACKAGE_NAME};
        if (!is_package || declared) {
            refuse(root,
                   fmt::format("A manifest declares 'pub const {}: {}' and nothing else",
                               PACKAGE_NAME,
                               PACKAGE_TYPE));
            continue;
        }
        const bool constant{decl->has_modifier(ast::decl_modifiers::COMPTIME) &&
                            !decl->has_modifier(ast::decl_modifiers::LET) &&
                            decl->has_modifier(ast::decl_modifiers::PUBLIC)};
        const bool typed{decl->explicit_type &&
                         module.source_of(*decl->explicit_type) == PACKAGE_TYPE};
        if (!constant || !typed || !decl->value || decl->extern_target || decl->attributes) {
            refuse(root,
                   fmt::format("The package is declared 'pub const {}: {} = .{{ ... }};'",
                               PACKAGE_NAME,
                               PACKAGE_TYPE));
            continue;
        }
        declared.emplace(shape{.declaration = root, .value = ast::node_id{*decl->value}});
    }

    if (declared) {
        std::vector<ast::node_id> refused;
        check_literal(ast, declared->value, refused);
        for (const auto node : refused) {
            refuse(node,
                   fmt::format("A manifest is data, which {} is not: write the value itself",
                               described(node.get_kind())));
        }
    } else if (found.empty()) {
        found.emplace_back(
            fmt::format("A manifest declares 'pub const {}: {}'", PACKAGE_NAME, PACKAGE_TYPE),
            sema::error::INVALID_MANIFEST,
            source_location{});
    }
    if (!imported && found.empty()) {
        found.emplace_back("A manifest starts with 'import build;'",
                           sema::error::INVALID_MANIFEST,
                           source_location{});
    }
    return found.empty() ? declared : stdx::none;
}

// A value of the evaluated manifest with the type it was declared as
struct value {
    gsl::not_null<const ip::pool*>  pool;
    ip::index                       at;
    stdx::option<const sema::type&> type;

    [[nodiscard]] auto data() const -> const ip::value_data& { return pool->value_at(at).data; }

    // A struct's field by name, none when nothing set it
    [[nodiscard]] auto field(std::string_view name) const -> stdx::option<value> {
        const auto fields{data().as_opt<ip::aggregate_value>()};
        const auto shape{type ? type->get_data().as_opt<sema::types::struct_t>() : stdx::none};
        if (!fields || !shape) { return stdx::none; }
        const auto found{std::ranges::find(shape->field_names, name)};
        if (found == shape->field_names.end()) { return stdx::none; }
        const auto index{static_cast<usize>(found - shape->field_names.begin())};
        if (index >= fields->elements.size() || !fields->elements[index]) { return stdx::none; }
        return value{pool, *fields->elements[index], shape->fields[index]};
    }

    // A slice's or an array's elements
    [[nodiscard]] auto items() const -> std::vector<value> {
        std::vector<value> out;
        const auto         elements{data().as_opt<ip::aggregate_value>()};
        if (!elements || !type) { return out; }
        stdx::option<const sema::type&> element;
        if (const auto slice{type->get_data().as_opt<sema::types::slice>()}) {
            element.emplace(slice->underlying);
        } else if (const auto array{type->get_data().as_opt<sema::types::array>()}) {
            element.emplace(array->underlying);
        }
        for (const auto& each : elements->elements) {
            if (each) { out.emplace_back(value{pool, *each, element}); }
        }
        return out;
    }

    [[nodiscard]] auto text() const -> std::string {
        const auto held{data().as_opt<std::string>()};
        return held ? *held : std::string{};
    }

    [[nodiscard]] auto flag() const -> bool {
        const auto held{data().as_opt<bool>()};
        return held && *held;
    }

    // The name of the enumerator an enum's value is
    [[nodiscard]] auto enumerator() const -> std::string_view {
        if (const auto named{data().as_opt<ip::enum_value>()}) { return named->name; }
        const auto shape{type ? type->get_data().as_opt<sema::types::enum_t>() : stdx::none};
        const auto ordinal{
            data().visit([](i64 v) -> stdx::option<usize> { return static_cast<usize>(v); },
                         [](u64 v) -> stdx::option<usize> { return static_cast<usize>(v); },
                         [](const auto&) -> stdx::option<usize> { return stdx::none; })};
        if (!shape || !ordinal || *ordinal >= shape->variant_names.size()) { return {}; }
        return shape->variant_names[*ordinal];
    }

    // A union's active variant, with what it holds unless that is nothing
    [[nodiscard]] auto variant() const -> std::pair<std::string_view, stdx::option<value>> {
        const auto held{data().as_opt<ip::union_value>()};
        const auto shape{type ? type->get_data().as_opt<sema::types::union_t>() : stdx::none};
        if (!held || !shape) { return {}; }
        const auto found{std::ranges::find(shape->field_names, held->active_field)};
        if (found == shape->field_names.end() || held->payload.empty()) {
            return {held->active_field, stdx::none};
        }
        return {held->active_field,
                value{pool,
                      held->payload.front(),
                      shape->fields[static_cast<usize>(found - shape->field_names.begin())]}};
    }

    // What an `Option` holds, none for `.none`
    [[nodiscard]] auto some() const -> stdx::option<value> {
        const auto held{data().as_opt<ip::union_value>()};
        const auto shape{type ? type->get_data().as_opt<sema::types::union_t>() : stdx::none};
        if (!held || !shape || held->active_field != "some" || held->payload.empty()) {
            return stdx::none;
        }
        const auto found{std::ranges::find(shape->field_names, held->active_field)};
        if (found == shape->field_names.end()) { return stdx::none; }
        return value{pool,
                     held->payload.front(),
                     shape->fields[static_cast<usize>(found - shape->field_names.begin())]};
    }
};

// Turns the evaluated `package` into a manifest, noting what the schema's types can't rule out
class decoder {
  public:
    decoder(manifest& out, std::vector<problem>& problems) : out_{out}, problems_{problems} {}

    auto decode(const value& package) -> void {
        out_.name = text_of(package, "name");
        if (!is_name(out_.name)) {
            report(where("name"), "A package's name is letters, digits, '_' and '-'");
        }
        if (const auto parsed{version::parse(text_of(package, "version"))}) {
            out_.version = *parsed;
        } else {
            report(where("version"),
                   fmt::format("'{}' is not a version, which is written as '1.4.0'",
                               text_of(package, "version")));
        }
        out_.description = optional_text(package, "description");
        out_.license     = optional_text(package, "license");

        decode_dependencies(package);
        decode_features(package);
        const auto artifacts{package.field("artifacts")};
        usize      index{0};
        for (const auto& each : artifacts ? artifacts->items() : std::vector<value>{}) {
            decode_artifact(each, index++);
        }
        decode_profiles(package.field("profiles"));
    }

  private:
    // What one declared profile sets, before anything is inherited
    struct declared_profile {
        std::string                       name;
        std::string                       inherits;
        stdx::option<sema::optimize_mode> mode;
        stdx::option<bool>                strip;
        usize                             index{0};
    };

  private:
    auto report(steps at, std::string message) -> void {
        problems_.emplace_back(sema::error::INVALID_MANIFEST, std::move(message), std::move(at));
    }

    [[nodiscard]] static auto text_of(const value& in, std::string_view name) -> std::string {
        const auto field{in.field(name)};
        return field ? field->text() : std::string{};
    }

    [[nodiscard]] static auto optional_text(const value& in, std::string_view name) -> std::string {
        const auto field{in.field(name)};
        const auto held{field ? field->some() : stdx::none};
        return held ? held->text() : std::string{};
    }

    [[nodiscard]] static auto texts_of(const stdx::option<value>& in, std::string_view name)
        -> std::vector<std::string> {
        std::vector<std::string> out;
        const auto               field{in ? in->field(name) : stdx::none};
        for (const auto& each : field ? field->items() : std::vector<value>{}) {
            out.emplace_back(each.text());
        }
        return out;
    }

    // A path the manifest writes from the package's folder
    [[nodiscard]] auto rooted(const std::string& written) const -> std::filesystem::path {
        const std::filesystem::path path{written};
        return (path.is_absolute() ? path : out_.root / path).lexically_normal();
    }

    auto decode_artifact(const value& in, usize index) -> void {
        artifact built{.name = text_of(in, "name"), .root = {}};
        if (!is_name(built.name)) {
            report(where("artifacts", index, "name"),
                   "An artifact's name is letters, digits, '_' and '-'");
        } else if (out_.find_artifact(built.name)) {
            report(where("artifacts", index, "name"),
                   fmt::format("The package already has an artifact named '{}'", built.name));
        }

        const auto kind{in.field("kind")};
        const auto kind_name{kind ? kind->enumerator() : std::string_view{}};
        built.kind = kind_name == "static_lib"    ? artifact_kind::STATIC_LIB
                     : kind_name == "dynamic_lib" ? artifact_kind::DYNAMIC_LIB
                     : kind_name == "object"      ? artifact_kind::OBJECT
                     : kind_name == "tests"       ? artifact_kind::TESTS
                                                  : artifact_kind::EXE;

        const auto root{text_of(in, "root")};
        built.root = rooted(root);
        if (root.empty() || !path_utils::is_file(built.root)) {
            report(where("artifacts", index, "root"),
                   fmt::format("No source file '{}' in the package's folder", root));
        }

        const auto c{in.field("c")};
        for (const auto& dir : texts_of(c, "include_dirs")) {
            built.include_dirs.emplace_back(rooted(dir).string());
        }
        built.defines = texts_of(c, "defines");

        const auto link{in.field("link")};
        built.libraries = texts_of(link, "libraries");
        for (const auto& dir : texts_of(link, "search_dirs")) {
            built.search_dirs.emplace_back(rooted(dir));
        }
        usize input_index{0};
        for (const auto& input : texts_of(link, "inputs")) {
            built.inputs.emplace_back(rooted(input));
            if (!path_utils::is_file(built.inputs.back())) {
                report(where("artifacts", index, "link", "inputs", input_index),
                       fmt::format("No file '{}' in the package's folder", input));
            }
            ++input_index;
        }

        const auto emit_h{in.field("emit_h")};
        built.emit_h            = emit_h && emit_h->flag();
        built.when              = condition_of(in.field("when"));
        built.required_features = texts_of(in, "required_features");
        check_declared(built.required_features, where("artifacts", index, "required_features"));
        out_.artifacts.emplace_back(std::move(built));
    }

    // Reports each of `names` that isn't a feature the package declares, at its place under `at`
    auto check_declared(const std::vector<std::string>& names, const steps& at) -> void {
        for (usize i{0}; i < names.size(); ++i) {
            if (out_.find_feature(names[i])) { continue; }
            report_under(
                at, i, fmt::format("The package declares no feature named '{}'", names[i]));
        }
    }

    auto report_under(const steps& at, usize index, std::string message) -> void {
        auto here{at};
        here.emplace_back(step_of(index));
        problems_.emplace_back(sema::error::INVALID_MANIFEST, std::move(message), std::move(here));
    }

    // What a feature enables: a feature, `dep:<name>` or `<dependency>/<feature>`
    auto check_enables(const std::vector<std::string>& names, const steps& at) -> void {
        for (usize i{0}; i < names.size(); ++i) {
            const std::string_view written{names[i]};
            const auto             slash{written.find('/')};
            const auto named{written.starts_with("dep:")       ? written.substr(4)
                             : slash != std::string_view::npos ? written.substr(0, slash)
                                                               : std::string_view{}};
            if (named.empty()) {
                if (!out_.find_feature(written)) {
                    report_under(
                        at, i, fmt::format("The package declares no feature named '{}'", written));
                }
                continue;
            }
            const auto found{out_.find_dependency(named)};
            if (!found) {
                report_under(at, i, fmt::format("The package has no dependency named '{}'", named));
            } else if (written.starts_with("dep:") && !found->optional) {
                report_under(at,
                             i,
                             fmt::format("'{}' is always part of the package, so no feature "
                                         "turns it on; make it '.optional = true'",
                                         named));
            }
        }
    }

    // A `Condition` as the schema writes it, one that always holds when nothing was written
    [[nodiscard]] static auto condition_of(const stdx::option<value>& in) -> condition {
        using kind = condition::kind;
        if (!in) { return {}; }
        const auto [name, held]{in->variant()};
        if (name == "all" || name == "any" || name == "none_of") {
            condition out{.what = name == "all"   ? kind::ALL
                                  : name == "any" ? kind::ANY
                                                  : kind::NONE_OF};
            for (const auto& each : held ? held->items() : std::vector<value>{}) {
                out.parts.emplace_back(condition_of(each));
            }
            return out;
        }
        const auto what{name == "os"       ? kind::OS
                        : name == "arch"   ? kind::ARCH
                        : name == "abi"    ? kind::ABI
                        : name == "family" ? kind::FAMILY
                                           : kind::ALWAYS};
        return {.what = what, .value = held ? std::string{held->enumerator()} : std::string{}};
    }

    auto decode_dependencies(const value& package) -> void {
        const auto dependencies{package.field("dependencies")};
        usize      index{0};
        for (const auto& each : dependencies ? dependencies->items() : std::vector<value>{}) {
            dependency read{.name = text_of(each, "name"), .folder = {}};
            const auto path{optional_text(each, "path")};
            if (!is_name(read.name)) {
                report(where("dependencies", index, "name"),
                       "A dependency's name is letters, digits, '_' and '-'");
            } else if (out_.find_dependency(read.name)) {
                report(where("dependencies", index, "name"),
                       fmt::format("The package already has a dependency named '{}'", read.name));
            } else if (path.empty()) {
                report(where("dependencies", index),
                       fmt::format("Dependency '{}' doesn't say where it is; give it a '.path'",
                                   read.name));
            } else if (read.folder = rooted(path);
                       !path_utils::is_file(read.folder / file_cache::MANIFEST_NAME)) {
                report(where("dependencies", index, "path"),
                       fmt::format("No package at '{}': there is no '{}' in it",
                                   path,
                                   file_cache::MANIFEST_NAME));
            } else {
                read.features = texts_of(each, "features");
                const auto defaults{each.field("default_features")};
                const auto optional{each.field("optional")};
                read.default_features = !defaults || defaults->flag();
                read.optional         = optional && optional->flag();
                read.when             = condition_of(each.field("when"));
                out_.dependencies.emplace_back(std::move(read));
            }
            ++index;
        }
    }

    auto decode_features(const value& package) -> void {
        const auto features{package.field("features")};
        usize      index{0};
        for (const auto& each : features ? features->items() : std::vector<value>{}) {
            feature read{.name = text_of(each, "name"), .enables = texts_of(each, "enables")};
            if (!is_name(read.name)) {
                report(where("features", index, "name"),
                       "A feature's name is letters, digits, '_' and '-'");
            } else if (out_.find_feature(read.name)) {
                report(where("features", index, "name"),
                       fmt::format("The package already has a feature named '{}'", read.name));
            } else {
                out_.features.emplace_back(std::move(read));
            }
            ++index;
        }
        // A feature may enable one declared after it, so every name is known first
        for (usize i{0}; i < out_.features.size(); ++i) {
            check_enables(out_.features[i].enables, where("features", i, "enables"));
        }
        out_.default_features = texts_of(package, "default_features");
        check_declared(out_.default_features, where("default_features"));
    }

    auto decode_profiles(const stdx::option<value>& in) -> void {
        std::vector<declared_profile> declared;
        usize                         index{0};
        for (const auto& each : in ? in->items() : std::vector<value>{}) {
            declared_profile read{.name     = text_of(each, "name"),
                                  .inherits = optional_text(each, "inherits"),
                                  .mode     = stdx::none,
                                  .strip    = stdx::none,
                                  .index    = index};
            if (const auto mode{each.field("mode")}) {
                if (const auto held{mode->some()}) {
                    read.mode = cmd::build::parse_optimize_mode(held->enumerator());
                }
            }
            if (const auto strip{each.field("strip")}) {
                if (const auto held{strip->some()}) { read.strip = held->flag(); }
            }

            const bool repeated{
                std::ranges::contains(declared, read.name, &declared_profile::name)};
            if (!is_name(read.name)) {
                report(where("profiles", index, "name"),
                       "A profile's name is letters, digits, '_' and '-'");
            } else if (repeated) {
                report(where("profiles", index, "name"),
                       fmt::format("The package already has a profile named '{}'", read.name));
            } else {
                declared.emplace_back(std::move(read));
            }
            ++index;
        }

        // `debug` and `release` are there whether or not the manifest declares them
        const auto builtin_profile{[](std::string_view name) -> stdx::option<profile> {
            if (name == "debug") { return profile{.name = "debug"}; }
            if (name == "release") {
                return profile{.name = "release", .mode = sema::optimize_mode::RELEASE_FAST};
            }
            return stdx::none;
        }};
        const auto find{[&](std::string_view name) -> stdx::option<const declared_profile&> {
            const auto found{std::ranges::find(declared, name, &declared_profile::name)};
            if (found == declared.end()) { return stdx::none; }
            return *found;
        }};

        // A profile's settings: its own over what it inherits, a cycle failing where it closes
        const auto resolve{[&](const declared_profile& from) -> stdx::option<profile> {
            std::vector<gsl::not_null<const declared_profile*>> chain{&from};
            stdx::option<profile>                               base{builtin_profile(from.name)};
            ankerl::unordered_dense::set<std::string_view>      seen{from.name};
            for (auto at{&from}; !at->inherits.empty();) {
                if (!seen.insert(at->inherits).second) {
                    report(where("profiles", at->index, "inherits"),
                           fmt::format("Profile '{}' inherits from itself", at->inherits));
                    return stdx::none;
                }
                if (const auto parent{find(at->inherits)}) {
                    chain.emplace_back(parent.get());
                    at = parent.get();
                    if (at->inherits.empty()) { base = builtin_profile(at->name); }
                    continue;
                }
                base = builtin_profile(at->inherits);
                if (!base) {
                    report(where("profiles", at->index, "inherits"),
                           fmt::format("The package has no profile named '{}'", at->inherits));
                    return stdx::none;
                }
                break;
            }

            auto settled{base.value_or(profile{})};
            for (const auto& each : chain | std::views::reverse) {
                if (each->mode) { settled.mode = *each->mode; }
                if (each->strip) { settled.strip = *each->strip; }
            }
            settled.name = from.name;
            return settled;
        }};

        for (const std::string_view name : {"debug", "release"}) {
            const auto own{find(name)};
            if (auto settled{own ? resolve(*own) : builtin_profile(name)}) {
                out_.profiles.emplace_back(std::move(*settled));
            }
        }
        for (const auto& each : declared) {
            if (each.name == "debug" || each.name == "release") { continue; }
            if (auto settled{resolve(each)}) { out_.profiles.emplace_back(std::move(*settled)); }
        }
    }

  private:
    manifest&             out_;
    std::vector<problem>& problems_;
};

// The text the manifest writes for `.ghoti`, read from its syntax alone
[[nodiscard]] auto written_requirement(const mod::module_t& module, const shape& found)
    -> stdx::option<std::pair<std::string, ast::node_id>> {
    const auto at{where("ghoti")};
    const auto node{written_at(module.ast, found.value, at)};
    const auto text{module.ast.get_as_opt<ast::string_expr>(node)};
    if (!text) { return stdx::none; }
    return std::pair{std::string{text->value}, node};
}

} // namespace

auto is_name(std::string_view name) -> bool {
    return !name.empty() && std::ranges::all_of(name, [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '-';
    });
}

auto manifest::find_artifact(std::string_view named) const -> stdx::option<const artifact&> {
    const auto found{std::ranges::find(artifacts, named, &artifact::name)};
    if (found == artifacts.end()) { return stdx::none; }
    return *found;
}

auto manifest::find_profile(std::string_view named) const -> stdx::option<const profile&> {
    const auto found{std::ranges::find(profiles, named, &profile::name)};
    if (found == profiles.end()) { return stdx::none; }
    return *found;
}

auto manifest::find_feature(std::string_view named) const -> stdx::option<const feature&> {
    const auto found{std::ranges::find(features, named, &feature::name)};
    if (found == features.end()) { return stdx::none; }
    return *found;
}

auto manifest::find_dependency(std::string_view named) const -> stdx::option<const dependency&> {
    const auto found{std::ranges::find(dependencies, named, &dependency::name)};
    if (found == dependencies.end()) { return stdx::none; }
    return *found;
}

auto manifest::library() const -> stdx::option<const artifact&> {
    const auto found{std::ranges::find_if(artifacts, [](const artifact& each) {
        return each.kind == artifact_kind::STATIC_LIB || each.kind == artifact_kind::DYNAMIC_LIB;
    })};
    if (found == artifacts.end()) { return stdx::none; }
    return *found;
}

auto condition::holds(const codegen::target_facts& target) const -> bool {
    const auto part_holds{[&](const condition& part) { return part.holds(target); }};
    switch (what) {
    case kind::ALWAYS:  return true;
    case kind::OS:      return target.os == value;
    case kind::ARCH:    return target.arch == value;
    case kind::ABI:     return target.abi == value;
    case kind::FAMILY:  return target.family == value;
    case kind::ALL:     return std::ranges::all_of(parts, part_holds);
    case kind::ANY:     return std::ranges::any_of(parts, part_holds);
    case kind::NONE_OF: return std::ranges::none_of(parts, part_holds);
    }
    return true;
}

auto find_manifest(const std::filesystem::path& folder) -> stdx::option<std::filesystem::path> {
    const auto candidate{file_cache::project_root(folder) / file_cache::MANIFEST_NAME};
    if (!path_utils::is_file(candidate)) { return stdx::none; }
    return candidate;
}

auto load(const std::filesystem::path& path, std::ostream& error_stream)
    -> stdx::result<manifest, clap::error> {
    mod::file_loader    loader;
    mod::module_manager manager{loader};
    sema::context       ctx{manager, error_stream, true};
    const auto          failed{[&]() -> stdx::err<clap::error> {
        manager.print_all_diagnostics(error_stream);
        return stdx::err{clap::error::INVALID_MANIFEST};
    }};

    const auto loaded{manager.try_get_file_module(path)};
    if (!loaded) {
        return clap::fatal_error(error_stream,
                                 loaded.error().get_message().value_or(GHOTI_UNKNOWN_ERROR),
                                 clap::error::INVALID_MANIFEST);
    }
    auto& module{**loaded};
    if (module.is_errored()) { return failed(); }

    // Nothing but data may be written, which is checked before anything is evaluated
    sema::diagnostics not_data;
    const auto        found{check_shape(module, not_data)};
    if (!found) {
        module.absorb_sema_diagnostics(std::move(not_data));
        return failed();
    }
    const auto refuse{[&](ast::node_id at, sema::error code, std::string message) {
        sema::diagnostics list;
        list.emplace_back(std::move(message), code, module.ast.location_of(at));
        module.absorb_sema_diagnostics(std::move(list));
    }};

    // An older compiler says which one the package needs, not which field it doesn't know
    if (const auto needs{written_requirement(module, *found)}) {
        const auto wanted{requirement::parse(needs->first)};
        const auto running{version::parse(GHOTI_VERSION_STR)};
        if (!wanted) {
            refuse(needs->second,
                   sema::error::INVALID_MANIFEST,
                   fmt::format("'{}' is not a version requirement, which is written as '>=0.4.0'",
                               needs->first));
            return failed();
        }
        // A pre-release of the compiler counts as the release it leads to
        if (running && !wanted->matches(running->release())) {
            refuse(needs->second,
                   sema::error::INVALID_MANIFEST,
                   fmt::format("This package needs ghoti {}, and this is ghoti {}",
                               needs->first,
                               GHOTI_VERSION_STR));
            return failed();
        }
    }

    auto lowered{sema::astgen::lower_reachable(
        module, {.cfg = sema::cfg_context::from(ctx), .modules = manager})};
    bool lowering_failed{false};
    for (auto& item : lowered) {
        if (item.result.diagnostics.empty()) { continue; }
        lowering_failed = true;
        item.source->absorb_sema_diagnostics(std::move(item.result.diagnostics));
    }
    if (lowering_failed || manager.any_errored()) { return failed(); }

    auto out{sema::analyze(ctx, {.root = &module, .modules = lowered}, {.check_all = true})};
    if (!out.diagnostics.empty()) {
        module.absorb_sema_diagnostics(std::move(out.diagnostics));
        return failed();
    }
    const auto evaluated{out.root_values.find(PACKAGE_NAME)};
    if (evaluated == out.root_values.end()) {
        refuse(found->declaration,
               sema::error::INVALID_MANIFEST,
               "The package could not be evaluated at compile time");
        return failed();
    }

    const auto&          pool{ctx.pool.intern()};
    std::error_code      ec;
    manifest             read{.path    = std::filesystem::absolute(path, ec),
                              .root    = std::filesystem::absolute(path, ec).parent_path(),
                              .name    = {},
                              .version = {}};
    std::vector<problem> problems;
    decoder{read, problems}.decode(
        value{&pool, evaluated->second, pool.value_at(evaluated->second).type});
    if (!problems.empty()) {
        for (auto& each : problems) {
            refuse(
                written_at(module.ast, found->value, each.at), each.code, std::move(each.message));
        }
        return failed();
    }
    return read;
}

} // namespace ghoti::package
