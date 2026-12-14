#include "translate_c/writer.hh"

#include <string>
#include <string_view>

#include <fmt/format.h>

#include "translate_c/model.hh"

namespace ghoti::translate_c {

namespace {

class writer {
  public:
    writer(const module_t& translated, const write_options& options) noexcept
        : translated_{translated}, options_{options} {}

    [[nodiscard]] auto write() -> std::string {
        if (!options_.banner.empty()) { out_ += fmt::format("// {}\n\n", options_.banner); }
        for (const auto& decl : translated_.declarations) {
            decl.body.visit([&](const auto& body) { declare(decl, body); });
        }
        report();
        return std::move(out_);
    }

  private:
    // `name` as ghoti writes it, quoted when it is a keyword or a type's name
    [[nodiscard]] auto named(std::string_view name) const -> std::string {
        if (options_.is_reserved && options_.is_reserved(name)) {
            return fmt::format("@\"{}\"", name);
        }
        return std::string{name};
    }

    // The `extern` a symbol is declared with, naming it only where ghoti's name differs
    [[nodiscard]] auto external(const declaration& decl) const -> std::string {
        return decl.name == decl.c_name ? std::string{"extern"}
                                        : fmt::format("extern(\"{}\")", decl.c_name);
    }

    auto declare(const declaration& decl, const function_decl& fn) -> void {
        std::string parameters;
        for (const auto& parameter : fn.parameters) {
            parameters += fmt::format("{}: {}, ", named(parameter.name), parameter.type);
        }
        if (fn.variadic) { parameters += "..."; }
        if (parameters.ends_with(", ")) { parameters.resize(parameters.size() - 2); }
        out_ += fmt::format("pub {} const {}: extern fn({}): {};\n",
                            external(decl),
                            named(decl.name),
                            parameters,
                            fn.result);
    }

    auto declare(const declaration& decl, const global_decl& global) -> void {
        out_ += fmt::format("pub {} let {}{}: {};\n",
                            external(decl),
                            global.is_const ? "" : "mut ",
                            named(decl.name),
                            global.type);
    }

    auto declare(const declaration& decl, const alias_decl& alias) -> void {
        out_ += fmt::format("pub const {} = {};\n", named(decl.name), alias.type);
    }

    auto declare(const declaration& decl, const record_decl& record) -> void {
        if (record.is_opaque) {
            out_ += fmt::format("pub const {} = opaque {{}};\n", named(decl.name));
            return;
        }

        out_ += fmt::format("pub const {} = extern {} {{\n",
                            named(decl.name),
                            record.is_union ? "union" : "struct");
        for (const auto& member : record.fields) {
            out_ += fmt::format("    {}{}: {},\n",
                                member.flattened ? "@[flatten] " : "",
                                named(member.name),
                                member.type);
        }
        out_ += "};\n";
    }

    auto declare(const declaration& decl, const enum_decl& en) -> void {
        const auto name{named(decl.name)};
        out_ += fmt::format("pub const {} = enum : {} {{\n", name, en.backing);
        for (const auto& item : en.enumerators) {
            if (!item.alias_of) {
                out_ += fmt::format("    {} = {},\n", named(item.name), item.value);
            }
        }
        out_ += "    _,\n};\n";
        // C puts an enumerator in the scope around its enum
        for (const auto& item : en.enumerators) {
            out_ += fmt::format("pub const {} = {}.{};\n",
                                named(item.name),
                                name,
                                named(item.alias_of.value_or(item.name)));
        }
    }

    auto declare(const declaration& decl, const constant_decl& constant) -> void {
        out_ += fmt::format("pub const {}{} = {};\n",
                            named(decl.name),
                            constant.type.empty() ? std::string{} : ": " + constant.type,
                            constant.value);
    }

    // What the header declares that the output leaves out, as comments after the declarations
    auto report() -> void {
        if (translated_.skipped.empty()) { return; }
        out_ += "\n// Not translated:\n";
        for (const auto& item : translated_.skipped) {
            out_ += fmt::format("// - {}: {}", item.c_name, item.reason);
            if (!item.from.path.empty()) {
                out_ += fmt::format(" ({}:{})", item.from.path, item.from.line);
            }
            out_ += '\n';
        }
    }

  private:
    const module_t&      translated_;
    const write_options& options_;
    std::string          out_;
};

} // namespace

auto write(const module_t& translated, const write_options& options) -> std::string {
    return writer{translated, options}.write();
}

} // namespace ghoti::translate_c
