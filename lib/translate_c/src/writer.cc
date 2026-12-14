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

    // The `extern` and the name a symbol is declared with, where only a library lets one differ
    struct linked {
        std::string external;
        std::string name;
        // Whether the declaration carries the linker's name in place of C's
        bool renamed{false};
    };
    [[nodiscard]] auto link(const declaration& decl) const -> linked {
        if (options_.library.empty()) {
            return {"extern", named(decl.c_name), decl.c_name != decl.name};
        }
        if (decl.c_name == decl.name) {
            return {fmt::format("extern(\"{}\")", options_.library), named(decl.name)};
        }
        return {fmt::format("extern(\"{}\", \"{}\")", options_.library, decl.c_name),
                named(decl.name)};
    }

    auto declare(const declaration& decl, const function_decl& fn) -> void {
        std::string parameters;
        for (const auto& parameter : fn.parameters) {
            parameters += fmt::format("{}: {}, ", named(parameter.name), parameter.type);
        }
        if (fn.variadic) { parameters += "..."; }
        if (parameters.ends_with(", ")) { parameters.resize(parameters.size() - 2); }
        const auto as{link(decl)};
        out_ += fmt::format("pub {} const {}: extern fn({}){}: {};\n",
                            as.external,
                            as.name,
                            parameters,
                            fn.convention.empty() ? std::string{}
                                                  : fmt::format(" callconv(.{})", fn.convention),
                            fn.result);
        // C's own name for it is the same function
        if (as.renamed) { out_ += fmt::format("pub const {} = {};\n", named(decl.name), as.name); }
    }

    auto declare(const declaration& decl, const global_decl& global) -> void {
        const auto as{link(decl)};
        // A variable has the one name, so without a library it is the linker's
        if (as.renamed) {
            out_ += fmt::format("// C's '{}', under the name the linker knows it by\n", decl.name);
        }
        out_ += fmt::format("pub {} let {}{}: {};\n",
                            as.external,
                            global.is_const ? "" : "mut ",
                            as.name,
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
