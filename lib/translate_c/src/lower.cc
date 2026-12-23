#include "lower.hh"

#include <algorithm>
#include <cstdint>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <clang/AST/APValue.h>
#include <clang/AST/ASTContext.h>
#include <clang/AST/Attr.h>
#include <clang/AST/Decl.h>
#include <clang/AST/Expr.h>
#include <clang/AST/RawCommentList.h>
#include <clang/AST/RecordLayout.h>
#include <clang/AST/Type.h>
#include <clang/Basic/AddressSpaces.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Basic/Specifiers.h>
#include <clang/Basic/TargetInfo.h>
#include <fmt/format.h>
#include <gsl/util>
#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/Support/Casting.h>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "nodes.hh"
#include "translate_c/model.hh"

namespace ghoti::translate_c {

namespace {

// A ghoti type as it is written, or why C's type has none
using spelled = stdx::result<std::string, std::string>;

// The typedefs C's headers give fixed meanings, and the ghoti type each is when its width agrees
struct known_typedef {
    std::string_view c_name;
    std::string_view ghoti;
    u64              bits; // 0 for the target's pointer width
    bool             is_signed;
};
constexpr known_typedef KNOWN_TYPEDEFS[]{
    {"int8_t", "i8", 8, true},
    {"uint8_t", "u8", 8, false},
    {"int16_t", "i16", 16, true},
    {"uint16_t", "u16", 16, false},
    {"int32_t", "i32", 32, true},
    {"uint32_t", "u32", 32, false},
    {"int64_t", "i64", 64, true},
    {"uint64_t", "u64", 64, false},
    {"size_t", "usize", 0, false},
    {"uintptr_t", "usize", 0, false},
    {"ssize_t", "isize", 0, true},
    {"ptrdiff_t", "isize", 0, true},
    {"intptr_t", "isize", 0, true},
};

constexpr std::string_view VALUE_PROBE_PREFIX{"__ghoti_macro_value_"};
constexpr std::string_view TYPE_PROBE_PREFIX{"__ghoti_macro_type_"};

// What a typedef is written as where it is used, and the declaration that is when it is one
struct named_type {
    spelled                   text;
    stdx::option<std::string> declared{};
};

class lowerer {
  public:
    lowerer(clang::ASTContext&        context,
            const lower_options&      options,
            const std::vector<macro>& macros) noexcept
        : context_{context}, options_{options}, macros_{macros} {}

    [[nodiscard]] auto lower() -> module_t {
        const node<clang::TranslationUnitDecl> unit{context_.getTranslationUnitDecl()};
        note_ordinary_names(*unit);
        for (const node<clang::Decl> decl : unit->decls()) { top_level(*decl); }
        for (usize i{0}; i < macros_.size(); ++i) { macro_constant(i); }
        for (const auto& [name, alias] : field_aliases_) {
            out_.declarations.emplace_back(alias,
                                           alias,
                                           origin{},
                                           alias_decl{.type = quoted(name)},
                                           std::vector<std::string>{name});
        }
        out_.triple = context_.getTargetInfo().getTriple().str();
        return std::move(out_);
    }

  private:
    // The names C's ordinary namespace holds, which a tag of the same name must stand apart from
    auto note_ordinary_names(const clang::TranslationUnitDecl& unit) -> void {
        for (const node<clang::Decl> decl : unit.decls()) {
            if (decl->isImplicit()) { continue; }
            if (const auto fn{as<clang::FunctionDecl>(*decl)}) {
                ordinary_.emplace(fn->getNameAsString());
            } else if (const auto var{as<clang::VarDecl>(*decl)}) {
                ordinary_.emplace(var->getNameAsString());
            } else if (const auto alias{as<clang::TypedefNameDecl>(*decl)}) {
                // A typedef of a tag by the tag's own name is that tag, not another name
                const auto tag{maybe(alias->getUnderlyingType()->getAsTagDecl())};
                if (!tag || tag->getNameAsString() != alias->getNameAsString()) {
                    ordinary_.emplace(alias->getNameAsString());
                }
            } else if (const auto en{as<clang::EnumDecl>(*decl)}) {
                for (const node<clang::EnumConstantDecl> item : en->enumerators()) {
                    ordinary_.emplace(item->getNameAsString());
                }
            }
        }
    }

    // `name` as ghoti writes it where a type is spelled
    [[nodiscard]] auto quoted(std::string_view name) const -> std::string {
        if (options_.is_reserved && options_.is_reserved(name)) {
            return fmt::format("@\"{}\"", name);
        }
        return std::string{name};
    }

    // Notes that the declaration being read names `name`, and gives it as it is written
    [[nodiscard]] auto use(const std::string& name) -> std::string {
        // Inside a record a field's name hides a declaration's, which then goes by another
        const bool  hidden{std::ranges::any_of(
            shadowing_, [&](const auto& fields) { return fields.contains(name); })};
        const auto& written{hidden ? alias_past_field(name) : name};
        if (!using_.empty()) { using_.back().emplace_back(written); }
        return quoted(written);
    }

    // The name a declaration goes by where a field of the record around it has its own
    [[nodiscard]] auto alias_past_field(const std::string& name) -> const std::string& {
        if (const auto found{field_aliases_.find(name)}; found != field_aliases_.end()) {
            return found->second;
        }
        auto alias{name + "_type"};
        while (ordinary_.contains(alias)) { alias += '_'; }
        ordinary_.emplace(alias);
        return field_aliases_.emplace(name, std::move(alias)).first->second;
    }

    // Adds a declaration read by `read`, with the declarations its types named
    template <typename F>
    auto declare(std::string name, const clang::NamedDecl& decl, F&& read) -> bool {
        return declare(std::move(name), decl.getNameAsString(), decl, std::forward<F>(read));
    }

    // The same, for a declaration the linker knows as `symbol`
    template <typename F>
    auto declare(std::string name, std::string symbol, const clang::NamedDecl& decl, F&& read)
        -> bool {
        using_.emplace_back();
        auto body{read()};
        auto uses{std::move(using_.back())};
        using_.pop_back();
        if (!body) {
            skip(decl, body.error());
            return false;
        }
        out_.declarations.emplace_back(std::move(name),
                                       std::move(symbol),
                                       origin_of(decl),
                                       std::move(*body),
                                       std::move(uses),
                                       doc_of(decl));
        return true;
    }

    // The linker's name for a function or variable, which an `asm` label sets apart from C's
    [[nodiscard]] static auto symbol_of(const clang::NamedDecl& decl) -> std::string {
        if (const auto label{maybe(decl.getAttr<clang::AsmLabelAttr>())}) {
            return label->getLabel().str();
        }
        return decl.getNameAsString();
    }

    // The lines of the comment C documents `decl` with, none when there is none
    [[nodiscard]] auto doc_of(const clang::Decl& decl) const -> std::vector<std::string> {
        if (!options_.documentation) { return {}; }
        const auto comment{maybe(context_.getRawCommentForAnyRedecl(&decl))};
        if (!comment) { return {}; }
        const auto text{
            comment->getFormattedText(context_.getSourceManager(), context_.getDiagnostics())};

        std::vector<std::string> lines;
        for (const auto part : std::views::split(text, '\n')) {
            std::string line{part.begin(), part.end()};
            while (!line.empty() && (line.back() == ' ' || line.back() == '\r')) {
                line.pop_back();
            }
            // Blank lines only matter between the ones that say something
            if (!line.empty() || !lines.empty()) { lines.emplace_back(std::move(line)); }
        }
        while (!lines.empty() && lines.back().empty()) { lines.pop_back(); }
        return lines;
    }

    [[nodiscard]] auto origin_of(const clang::Decl& decl) const -> origin {
        const auto at{context_.getSourceManager().getPresumedLoc(decl.getLocation())};
        if (at.isInvalid()) { return {}; }
        return {.path   = at.getFilename(),
                .line   = at.getLine(),
                .system = context_.getSourceManager().isInSystemHeader(decl.getLocation())};
    }

    auto skip(const clang::NamedDecl& decl, std::string reason) -> void {
        skip(decl, decl.getNameAsString(), std::move(reason));
    }

    // Lists `name` as not translated, or only counts it when a system header declares it
    auto skip(const clang::Decl& decl, std::string name, std::string reason) -> void {
        if (context_.getSourceManager().isInSystemHeader(decl.getLocation())) {
            ++out_.unlisted;
            return;
        }
        out_.skipped.emplace_back(std::move(name), std::move(reason), origin_of(decl));
    }

    // The macro a probing declaration asks about, when `decl` is one
    [[nodiscard]] static auto probed(const clang::NamedDecl& decl, std::string_view prefix)
        -> stdx::option<usize> {
        const auto name{decl.getNameAsString()};
        if (!name.starts_with(prefix)) { return stdx::none; }
        return static_cast<usize>(std::stoull(name.substr(prefix.size())));
    }

    auto top_level(const clang::Decl& decl) -> void {
        // What clang made of a macro is kept for when the macros are declared, after the rest
        if (const auto var{as<clang::VarDecl>(decl)}) {
            if (const auto index{probed(*var, VALUE_PROBE_PREFIX)}) {
                if (!var->isInvalidDecl()) { macro_values_.emplace(*index, var.get()); }
                return;
            }
        }
        if (const auto alias{as<clang::TypedefNameDecl>(decl)}) {
            if (const auto index{probed(*alias, TYPE_PROBE_PREFIX)}) {
                if (!alias->isInvalidDecl()) { macro_types_.emplace(*index, alias.get()); }
                return;
            }
        }
        if (decl.isImplicit() || decl.isInvalidDecl()) { return; }
        if (const auto fn{as<clang::FunctionDecl>(decl)}) { return function(*fn); }
        if (const auto var{as<clang::VarDecl>(decl)}) { return global(*var); }
        if (const auto alias{as<clang::TypedefNameDecl>(decl)}) {
            return void(typedef_name(*alias));
        }
        if (const auto tag{as<clang::TagDecl>(decl)}) {
            // An unnamed enum declares only its enumerators
            const auto en{as<clang::EnumDecl>(*tag)};
            if (en && !tag->hasNameForLinkage()) {
                // The one that marks where the header ends isn't the header's
                const auto items{en->enumerators()};
                const bool sentinel{items.begin() != items.end() &&
                                    items.begin()->getName() == "__ghoti_end_of_header"};
                return sentinel ? void() : loose_enumerators(*en);
            }
            if (tag->hasNameForLinkage()) { DISCARD(tag_name(*tag)); }
        }
    }

    auto function(const clang::FunctionDecl& fn) -> void {
        if (!declared_.emplace(fn.getCanonicalDecl()).second) { return; }
        // Only a function another object file holds can be declared `extern`
        if (!fn.isExternallyVisible()) {
            return skip(fn, "it is a 'static' function, whose body isn't translated");
        }

        const auto type{maybe(fn.getType()->getAs<clang::FunctionType>())};
        declare(fn.getNameAsString(),
                symbol_of(fn),
                fn,
                [&] -> stdx::result<declaration::body_t, std::string> {
                    return TRY(function_parts(*type, fn.parameters(), fn.isNoReturn()));
                });
    }

    auto global(const clang::VarDecl& var) -> void {
        if (!var.isFileVarDecl() || !declared_.emplace(var.getCanonicalDecl()).second) { return; }
        if (!var.isExternallyVisible()) {
            return skip(var, "it is a 'static' variable, which no other object file holds");
        }

        declare(var.getNameAsString(),
                symbol_of(var),
                var,
                [&] -> stdx::result<declaration::body_t, std::string> {
                    return global_decl{.type     = TRY(value(var.getType())),
                                       .is_const = var.getType().isConstQualified()};
                });
    }

    // The ghoti type a typedef is written as where it is used, declaring it on first use
    [[nodiscard]] auto typedef_name(const clang::TypedefNameDecl& alias) -> spelled {
        const node<clang::TypedefNameDecl> canonical{alias.getCanonicalDecl()};
        auto                               found{typedef_names_.find(canonical)};
        if (found == typedef_names_.end()) {
            auto named{declare_typedef(alias)};
            found = typedef_names_.insert_or_assign(canonical, std::move(named)).first;
        }
        if (found->second.declared) { return use(*found->second.declared); }
        return found->second.text;
    }

    [[nodiscard]] auto declare_typedef(const clang::TypedefNameDecl& alias) -> named_type {
        const auto name{alias.getNameAsString()};
        const auto underlying{alias.getUnderlyingType()};
        if (const auto known{known_typedef_of(name, underlying)}) {
            return {.text = std::string{*known}};
        }
        if (is_va_list_name(name)) { return {.text = std::string{"c_va_list"}}; }

        // A tag the typedef names for the first time, or by its own name, is declared as the tag
        if (const auto tag{maybe(underlying->getAsTagDecl())}) {
            const auto tag_named{tag->hasNameForLinkage() ? tag_name(*tag) : std::string{}};
            if (tag->getTypedefNameForAnonDecl() == &alias || tag_named == name) {
                return {.text = quoted(tag_named), .declared = tag_named};
            }
        }
        // One the compiler declares for itself has no declaration to name
        if (alias.isImplicit()) { return {.text = spell(underlying)}; }

        // The name stands for the typedef while its own type is read, which may use it again
        typedef_names_.insert_or_assign(alias.getCanonicalDecl(),
                                        named_type{.text = quoted(name), .declared = name});
        const bool declared{
            declare(name, alias, [&] -> stdx::result<declaration::body_t, std::string> {
                auto type{TRY(spell(underlying))};
                // `typedef void nothing;` names no value's type, which only a pointer to it is
                if (type == "void") { type = "opaque"; }
                return alias_decl{.type = std::move(type)};
            })};
        if (!declared) {
            return {.text = stdx::err{fmt::format("its type '{}' is not translated", name)}};
        }
        return {.text = quoted(name), .declared = name};
    }

    // Whether a function, type or constant is declared under `name`, which a macro may alias
    [[nodiscard]] auto aliasable(std::string_view name) const -> bool {
        for (const auto& decl : out_.declarations) {
            if (decl.name == name) { return !decl.body.is<global_decl>(); }
            const auto en{decl.body.as_opt<enum_decl>()};
            if (en && std::ranges::any_of(en->enumerators, [&](const enumerator& item) {
                    return item.name == name;
                })) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] auto taken(std::string_view name) const -> bool {
        return std::ranges::any_of(out_.declarations, [&](const declaration& decl) {
            const auto en{decl.body.as_opt<enum_decl>()};
            return decl.name == name ||
                   (en && std::ranges::any_of(en->enumerators, [&](const enumerator& item) {
                        return item.name == name;
                    }));
        });
    }

    // A string's bytes as a ghoti literal writes them
    [[nodiscard]] static auto string_literal(llvm::StringRef bytes) -> std::string {
        std::string out{"\""};
        for (const char c : bytes) {
            const auto byte{static_cast<u8>(c)};
            switch (c) {
            case '\\': out += "\\\\"; break;
            case '"':  out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\t': out += "\\t"; break;
            case '\r': out += "\\r"; break;
            default:
                if (byte < 0x20 || byte >= 0x7f) {
                    out += fmt::format("\\x{:02x}", byte);
                } else {
                    out += c;
                }
            }
        }
        return out + "\"";
    }

    // The constant a macro's expansion folds to, typed where a literal of its own wouldn't be
    [[nodiscard]] auto macro_value(const clang::VarDecl& probe)
        -> stdx::result<constant_decl, std::string> {
        const auto value{maybe(probe.evaluateValue())};
        if (!value) { return stdx::err{std::string{"its expansion is not a constant"}}; }
        const auto type{probe.getType().getCanonicalType().getUnqualifiedType()};
        if (value->isInt()) {
            const auto basic{as<clang::BuiltinType>(*type.getTypePtr())};
            if (!basic) { return stdx::err{std::string{"its value is of a type no literal has"}}; }
            if (basic->getKind() == clang::BuiltinType::Bool) {
                return constant_decl{.value = value->getInt().isZero() ? "false" : "true"};
            }
            // An `int` reads as the literal it was, which takes its type from where it is used
            if (basic->getKind() == clang::BuiltinType::Int) {
                return constant_decl{.value = decimal(value->getInt())};
            }
            // The type it was cast to is kept by its own name, as `size_t` is `usize`
            return constant_decl{.type  = TRY(spell(probe.getType().getUnqualifiedType())),
                                 .value = decimal(value->getInt())};
        }
        if (value->isFloat()) {
            const auto& number{value->getFloat()};
            if (!number.isFinite()) {
                return stdx::err{std::string{"its value is not a finite number"}};
            }
            llvm::SmallString<40> text;
            number.toString(text);
            std::string written{text};
            if (written.find_first_of(".eE") == std::string::npos) { written += ".0"; }
            const auto basic{as<clang::BuiltinType>(*type.getTypePtr())};
            if (basic && basic->getKind() == clang::BuiltinType::Double) {
                return constant_decl{.value = std::move(written)};
            }
            if (!basic) { return stdx::err{std::string{"its value is of a type no literal has"}}; }
            return constant_decl{.type = TRY(builtin(*basic)), .value = std::move(written)};
        }
        if (value->isLValue()) {
            if (value->isNullPointer()) { return constant_decl{.value = "nullptr"}; }
            const auto base{maybe(value->getLValueBase().dyn_cast<const clang::Expr*>())};
            const auto text{base ? as<clang::StringLiteral>(*base)
                                 : stdx::option<const clang::StringLiteral&>{}};
            if (text && (text->isOrdinary() || text->isUTF8()) &&
                value->getLValueOffset().isZero()) {
                return constant_decl{.value = string_literal(text->getBytes())};
            }
        }
        return stdx::err{std::string{"its value is not a number or a string"}};
    }

    auto macro_constant(usize index) -> void {
        const auto& defined{macros_[index]};
        // A system header's macros that aren't constants are too many to say each of
        const auto refuse{[&](std::string reason) {
            if (defined.in_system_header) { return void(++out_.unlisted); }
            out_.skipped.emplace_back(defined.name, std::move(reason), defined.from);
        }};
        if (defined.unreadable) { return refuse(*defined.unreadable); }
        // `<stdbool.h>` spells as macros what ghoti has as its own words
        if (defined.name == "bool" || defined.name == "true" || defined.name == "false") { return; }
        // `#define name name` and a guard around a declaration leave the declaration as it is
        if (taken(defined.name)) {
            if (defined.names && *defined.names == defined.name) { return; }
            return refuse("a declaration already has its name");
        }

        // Another name for a function, a type or a constant is that declaration again
        if (defined.names && aliasable(*defined.names)) {
            out_.declarations.emplace_back(defined.name,
                                           defined.name,
                                           defined.from,
                                           alias_decl{.type = quoted(*defined.names)},
                                           std::vector<std::string>{*defined.names});
            return;
        }

        if (const auto found{macro_values_.find(index)};
            found != macro_values_.end() && !defined.value_failed) {
            auto constant{macro_value(*found->second)};
            if (!constant) { return refuse(constant.error()); }
            out_.declarations.emplace_back(
                defined.name, defined.name, defined.from, std::move(*constant));
            return;
        }
        if (const auto found{macro_types_.find(index)};
            found != macro_types_.end() && !defined.type_failed) {
            using_.emplace_back();
            auto type{spell(found->second->getUnderlyingType())};
            auto uses{std::move(using_.back())};
            using_.pop_back();
            if (!type) { return refuse(type.error()); }
            if (*type == "void") { *type = "opaque"; }
            out_.declarations.emplace_back(defined.name,
                                           defined.name,
                                           defined.from,
                                           alias_decl{.type = std::move(*type)},
                                           std::move(uses));
            return;
        }
        refuse("its expansion is not a constant or a type");
    }

    auto loose_enumerators(const clang::EnumDecl& en) -> void {
        const auto defined{maybe(en.getDefinition())};
        if (!defined || !declared_.emplace(en.getCanonicalDecl()).second) { return; }
        for (const node<clang::EnumConstantDecl> item : defined->enumerators()) {
            // An enumerator is an `int` wherever its value fits one
            const auto value{item->getInitVal()};
            const bool fits{value.isRepresentableByInt64() && value.getExtValue() >= INT32_MIN &&
                            value.getExtValue() <= INT32_MAX};
            auto       type{fits ? spelled{"c_int"} : spell(defined->getIntegerType())};
            if (!type) { return skip(*item, type.error()); }
            out_.declarations.emplace_back(
                item->getNameAsString(),
                item->getNameAsString(),
                origin_of(*item),
                constant_decl{.type = std::move(*type), .value = decimal(value)});
        }
    }

    [[nodiscard]] static auto decimal(const llvm::APSInt& value) -> std::string {
        llvm::SmallString<40> text;
        value.toString(text, 10);
        return std::string{text};
    }

    // The name a `struct`, `union` or `enum` is declared under, declaring it on first use
    [[nodiscard]] auto tag_name(const clang::TagDecl& tag) -> std::string {
        const node<clang::TagDecl> canonical{tag.getCanonicalDecl()};
        if (const auto found{tag_names_.find(canonical)}; found != tag_names_.end()) {
            return found->second;
        }

        const auto alias{maybe(tag.getTypedefNameForAnonDecl())};
        auto       name{alias ? alias->getNameAsString() : tag.getNameAsString()};
        // C keeps tags apart from other names, where ghoti has the one namespace
        if (!alias && ordinary_.contains(name)) {
            name = fmt::format("{}_{}", tag.getKindName().str(), name);
            // Until nothing else has the name it is given
            while (ordinary_.contains(name)) { name += '_'; }
        }
        tag_names_.emplace(canonical, name);

        // The slot is taken before the fields are read, which may name the type again
        const auto slot{out_.declarations.size()};
        out_.declarations.emplace_back(
            name, tag.getNameAsString(), origin_of(tag), record_decl{.is_opaque = true});
        using_.emplace_back();
        declaration::body_t body{record_decl{.is_union = tag.isUnion(), .is_opaque = true}};
        if (const auto en{as<clang::EnumDecl>(tag)}) {
            body = enumeration(*en);
        } else if (auto record{record_body(llvm::cast<clang::RecordDecl>(tag))}) {
            body = std::move(*record);
        } else {
            skip(tag, name, fmt::format("it is left opaque: {}", record.error()));
        }
        // Nothing can hold by value a type with no layout ghoti knows
        const auto laid{body.as_opt<record_decl>()};
        if (laid && laid->is_opaque) { opaque_.emplace(canonical); }
        out_.declarations[slot].body = std::move(body);
        out_.declarations[slot].uses = std::move(using_.back());
        // A tag first named by a typedef is documented where the typedef is
        out_.declarations[slot].doc = doc_of(tag);
        if (out_.declarations[slot].doc.empty() && alias) {
            out_.declarations[slot].doc = doc_of(*alias);
        }
        using_.pop_back();
        return name;
    }

    [[nodiscard]] auto enumeration(const clang::EnumDecl& en) -> declaration::body_t {
        const auto defined{maybe(en.getDefinition())};
        // An enum C never defines holds no value ghoti could name
        if (!defined) { return record_decl{.is_opaque = true}; }
        auto backing{spell(defined->getIntegerType())};
        if (!backing) {
            skip(en, fmt::format("it is left opaque: {}", backing.error()));
            return record_decl{.is_opaque = true};
        }

        enum_decl                                              out{.backing = std::move(*backing)};
        ankerl::unordered_dense::map<std::string, std::string> by_value;
        for (const node<clang::EnumConstantDecl> item : defined->enumerators()) {
            auto       value{decimal(item->getInitVal())};
            const auto first{by_value.try_emplace(value, item->getNameAsString())};
            out.enumerators.emplace_back(
                item->getNameAsString(),
                std::move(value),
                first.second ? stdx::none : stdx::option<std::string>{first.first->second},
                doc_of(*item));
        }
        return out;
    }

    // A run of bitfields, to be written as one bit-packed field
    struct bit_run {
        std::vector<node<clang::FieldDecl>> members{};
        u64                                 low{0};
        u64                                 high{0};
    };

    // A field as ghoti would lay it out: what it is aligned to and how many bytes it takes
    struct shape {
        u64 alignment;
        u64 size;
    };

    // The alignment C's ABI gives an unsigned integer of `bits` bits, in bytes
    [[nodiscard]] auto unit_alignment(u64 bits) const -> u64 {
        const auto type{context_.getIntTypeForBitwidth(static_cast<u32>(bits), 0)};
        return static_cast<u64>(context_.getTypeAlignInChars(type).getQuantity());
    }

    // The integer a run of bitfields sits in, written as the bit-packed struct of its members
    [[nodiscard]] auto bit_unit(const bit_run&                run,
                                const clang::ASTRecordLayout& layout,
                                bool                          packed,
                                u64                           after,
                                u64 before) -> stdx::result<std::pair<field, shape>, std::string> {
        // The width that starts where ghoti would, first one that ends where the next field starts
        struct fit {
            u64 bits;
            u64 start;
            u64 alignment;
        };
        stdx::option<fit> chosen;
        for (const u64 bits : {u64{8}, u64{16}, u64{32}, u64{64}}) {
            const auto align{packed ? u64{1} : unit_alignment(bits)};
            const auto start{(after + align - 1) / align * align};
            if (start * 8 > run.low || (start * 8) + bits < run.high ||
                start + (bits / 8) > before ||
                std::cmp_greater(align, layout.getAlignment().getQuantity())) {
                continue;
            }
            if (start + (bits / 8) == before) {
                chosen.emplace(bits, start, align);
                break;
            }
            if (!chosen) { chosen.emplace(bits, start, align); }
        }
        if (!chosen) {
            return stdx::err{std::string{"its bitfields don't sit in an integer ghoti has"}};
        }

        const auto [bits, start, align]{*chosen};
        std::string text{fmt::format("packed struct(u{}) {{ ", bits)};
        auto        at{start * 8};
        const auto  pad{[&](u64 to) {
            if (to > at) { text += fmt::format("_pad{}: u{}, ", padding_++, to - at); }
            at = to;
        }};
        for (const node<clang::FieldDecl> member : run.members) {
            const auto offset{layout.getFieldOffset(member->getFieldIndex())};
            const auto width{static_cast<u64>(member->getBitWidthValue())};
            pad(offset);
            // One C left unnamed only keeps its neighbors apart
            if (!member->getDeclName()) {
                pad(offset + width);
                continue;
            }
            const bool is_signed{member->getType()->isSignedIntegerOrEnumerationType()};
            text += fmt::format(
                "pub {}: {}{}, ", quoted(member->getNameAsString()), is_signed ? 'i' : 'u', width);
            at = offset + width;
        }
        pad((start * 8) + bits);
        return std::pair{field{.name      = fmt::format("bits{}", units_++),
                               .type      = text + "}",
                               .flattened = true,
                               .offset    = start},
                         shape{align, bits / 8}};
    }

    // What C aligns a field to: its type's alignment, as `packed`, `aligned` and a pack change it
    [[nodiscard]] static auto field_alignment(const clang::RecordDecl& record,
                                              const clang::FieldDecl&  member,
                                              u64                      natural) -> u64 {
        auto given{record.hasAttr<clang::PackedAttr>() || member.hasAttr<clang::PackedAttr>()
                       ? u64{1}
                       : natural};
        if (member.hasAttr<clang::AlignedAttr>()) {
            given = std::max(given, static_cast<u64>(member.getMaxAlignment()) / 8);
        }
        if (const auto pack{maybe(record.getAttr<clang::MaxFieldAlignmentAttr>())}) {
            given = std::min(given, static_cast<u64>(pack->getAlignment()) / 8);
        }
        return given;
    }

    // A record's fields, or why ghoti can't lay it out as C does
    [[nodiscard]] auto record_body(const clang::RecordDecl& record)
        -> stdx::result<record_decl, std::string> {
        const auto defined{maybe(record.getDefinition())};
        if (!defined) { return record_decl{.is_union = record.isUnion(), .is_opaque = true}; }
        if (defined->isInvalidDecl()) { return stdx::err{std::string{"C could not lay it out"}}; }

        const auto& layout{context_.getASTRecordLayout(defined.get())};
        const bool packed{defined->hasAttr<clang::PackedAttr>() ||
                          defined->hasAttr<clang::MaxFieldAlignmentAttr>() ||
                          std::ranges::any_of(defined->fields(), [](node<clang::FieldDecl> member) {
                              return member->hasAttr<clang::PackedAttr>();
                          })};
        record_decl out{
            .is_union  = defined->isUnion(),
            .is_packed = packed,
            .size      = static_cast<u64>(layout.getSize().getQuantity()),
            .alignment = static_cast<u64>(layout.getAlignment().getQuantity()),
        };
        // The names made up inside a record are numbered from its outermost, so none repeats
        if (shadowing_.empty()) { units_ = padding_ = anonymous_ = 0; }
        // A field's name is in scope where the fields' types are written
        auto& hiding{shadowing_.emplace_back()};
        for (const node<clang::FieldDecl> member : defined->fields()) {
            hiding.emplace(member->getNameAsString());
        }
        const auto shown{gsl::finally([&] { shadowing_.pop_back(); })};

        // Where the last field written ends, and how ghoti would lay each of them out
        u64                end{0};
        std::vector<shape> shapes;
        bit_run            run;
        const auto         flush{[&](u64 before) -> stdx::result<void, std::string> {
            if (run.members.empty()) { return {}; }
            auto [unit, laid]{TRY(bit_unit(run, layout, packed, out.is_union ? 0 : end, before))};
            end = unit.offset + laid.size;
            shapes.emplace_back(laid);
            out.fields.emplace_back(std::move(unit));
            run = {};
            return {};
        }};

        for (const node<clang::FieldDecl> member : defined->fields()) {
            const auto bit_offset{layout.getFieldOffset(member->getFieldIndex())};
            if (member->isBitField()) {
                if (context_.getTargetInfo().isBigEndian()) {
                    return stdx::err{std::string{"its bitfields are laid out from the high bit"}};
                }
                const auto width{static_cast<u64>(member->getBitWidthValue())};
                const auto unit{context_.getTypeSize(member->getType())};
                // A zero width, a union's next bitfield and another storage unit each start a run
                const bool joins{!run.members.empty() && width != 0 && !out.is_union &&
                                 bit_offset / unit == run.low / unit &&
                                 bit_offset + width - (run.low / 8 * 8) <= 64};
                if (!joins) { TRY(flush(out.is_union ? out.size : bit_offset / 8)); }
                if (width == 0) { continue; }
                if (run.members.empty()) { run.low = bit_offset; }
                run.high = std::max(run.high, bit_offset + width);
                run.members.emplace_back(member);
                continue;
            }
            TRY(flush(out.is_union ? out.size : bit_offset / 8));

            auto type{value(member->getType(), true)};
            if (!type) {
                return stdx::err{
                    fmt::format("field '{}': {}", member->getNameAsString(), type.error())};
            }
            // What C aligns the field to, where its type alone would align it otherwise
            const bool sized{!member->getType()->isIncompleteType()};
            const auto natural{
                sized ? static_cast<u64>(
                            context_.getTypeAlignInChars(member->getType()).getQuantity())
                      : u64{1}};
            const auto given{field_alignment(*defined, *member, natural)};
            const auto alignment{packed ? (given > 1 ? given : 0) : (given > natural ? given : 0)};
            if (alignment != 0 && out.is_union) {
                return stdx::err{fmt::format("field '{}' of a union is aligned by an attribute",
                                             member->getNameAsString())};
            }
            const auto size{
                sized
                    ? static_cast<u64>(context_.getTypeSizeInChars(member->getType()).getQuantity())
                    : u64{0}};
            end = (bit_offset / 8) + size;
            shapes.emplace_back(packed ? std::max<u64>(alignment, 1) : std::max(given, natural),
                                size);

            const bool anonymous{member->isAnonymousStructOrUnion()};
            out.fields.emplace_back(anonymous ? fmt::format("anon{}", anonymous_++)
                                              : member->getNameAsString(),
                                    std::move(*type),
                                    anonymous,
                                    bit_offset / 8,
                                    alignment,
                                    doc_of(*member));
        }
        TRY(flush(out.size));

        // An alignment the record is given past its fields' is its first field's
        u64 widest{1};
        for (const auto& laid : shapes) { widest = std::max(widest, laid.alignment); }
        if (out.alignment > widest) {
            if (out.is_union || out.fields.empty()) {
                return stdx::err{std::string{"it is aligned past what its fields need"}};
            }
            out.fields.front().alignment = out.alignment;
            shapes.front().alignment     = out.alignment;
            widest                       = out.alignment;
        }

        // Only a record ghoti lays out exactly as clang did is written with its fields
        u64 at{0};
        u64 extent{0};
        for (usize i{0}; i < shapes.size(); ++i) {
            const auto [align, size]{shapes[i]};
            at = out.is_union ? 0 : (at + align - 1) / align * align;
            if (at != out.fields[i].offset) {
                return stdx::err{fmt::format("ghoti would put its field '{}' at byte {}, where C "
                                             "has it at {}",
                                             out.fields[i].name,
                                             at,
                                             out.fields[i].offset)};
            }
            extent = std::max(extent, at + size);
            at += out.is_union ? 0 : size;
        }
        const auto total{(extent + widest - 1) / widest * widest};
        if (widest != out.alignment || total != out.size) {
            return stdx::err{fmt::format("ghoti would make it {} bytes aligned to {}, where C "
                                         "makes it {} aligned to {}",
                                         total,
                                         widest,
                                         out.size,
                                         out.alignment)};
        }
        return out;
    }

    // An unnamed record where a type is written, as an anonymous member's is
    [[nodiscard]] auto inline_record(const clang::RecordDecl& record) -> spelled {
        const auto body{TRY(record_body(record))};
        if (body.is_opaque) { return stdx::err{std::string{"an unnamed record C never defines"}}; }
        std::string text{fmt::format("extern {}{} {{ ",
                                     body.is_packed ? "packed " : "",
                                     body.is_union ? "union" : "struct")};
        for (const auto& member : body.fields) {
            text += fmt::format("{}{}{}: {}, ",
                                field_attributes(member),
                                body.is_union ? "" : "pub ",
                                quoted(member.name),
                                member.type);
        }
        return text + "}";
    }

    [[nodiscard]] auto known_typedef_of(std::string_view name, clang::QualType underlying) const
        -> stdx::option<std::string_view> {
        for (const auto& known : KNOWN_TYPEDEFS) {
            if (known.c_name != name) { continue; }
            const auto canonical{underlying.getCanonicalType()};
            const auto bits{known.bits == 0
                                ? context_.getTargetInfo().getPointerWidth(clang::LangAS::Default)
                                : known.bits};
            if (canonical->isIntegerType() && context_.getTypeSize(canonical) == bits &&
                canonical->isSignedIntegerType() == known.is_signed) {
                return known.ghoti;
            }
        }
        return stdx::none;
    }

    [[nodiscard]] static auto builtin(const clang::BuiltinType& type) -> spelled {
        using kind = clang::BuiltinType::Kind;
        switch (type.getKind()) {
        case kind::Void:       return "void";
        case kind::Bool:       return "bool";
        case kind::Char_S:
        case kind::Char_U:     return "c_char";
        case kind::SChar:      return "i8";
        case kind::UChar:      return "u8";
        case kind::Short:      return "c_short";
        case kind::UShort:     return "c_ushort";
        case kind::Int:        return "c_int";
        case kind::UInt:       return "c_uint";
        case kind::Long:       return "c_long";
        case kind::ULong:      return "c_ulong";
        case kind::LongLong:   return "c_longlong";
        case kind::ULongLong:  return "c_ulonglong";
        case kind::Int128:     return "i128";
        case kind::UInt128:    return "u128";
        case kind::Float16:    return "f16";
        case kind::Float:      return "f32";
        case kind::Double:     return "f64";
        case kind::LongDouble: return "c_longdouble";
        case kind::Float128:   return "f128";
        default:               break;
        }
        return stdx::err{std::string{"its type is one ghoti has no type for"}};
    }

    // `extern fn(...)`'s parts for a function type, named by `parameters` when a function has them
    [[nodiscard]] auto function_parts(const clang::FunctionType&                type,
                                      llvm::ArrayRef<const clang::ParmVarDecl*> parameters,
                                      bool no_return) -> stdx::result<function_decl, std::string> {
        function_decl out;
        switch (type.getCallConv()) {
        case clang::CC_C:           break;
        case clang::CC_X86StdCall:  out.convention = "stdcall"; break;
        case clang::CC_X86FastCall: out.convention = "fastcall"; break;
        case clang::CC_Win64:       out.convention = "win64"; break;
        case clang::CC_X86_64SysV:  out.convention = "sysv"; break;
        case clang::CC_AAPCS:       out.convention = "aapcs"; break;
        default:
            return stdx::err{
                fmt::format("its calling convention '{}' is one ghoti has none for",
                            clang::FunctionType::getNameForCallConv(type.getCallConv()).str())};
        }
        if (no_return || type.getNoReturnAttr()) {
            out.result = "noreturn";
        } else {
            out.result = TRY(value(type.getReturnType()));
        }

        const auto prototype{as<clang::FunctionProtoType>(type)};
        if (!prototype) { return out; }
        out.variadic = prototype->isVariadic();
        ankerl::unordered_dense::set<std::string> taken;
        for (u32 i{0}; i < prototype->getNumParams(); ++i) {
            auto parameter{value(prototype->getParamType(i))};
            if (!parameter) {
                return stdx::err{fmt::format("parameter {}: {}", i + 1, parameter.error())};
            }
            // ghoti names every parameter of a function type, each apart from the others
            auto name{i < parameters.size() ? parameters[i]->getNameAsString() : std::string{}};
            if (name.empty() || !taken.emplace(name).second) { name = fmt::format("arg{}", i); }
            taken.emplace(name);
            out.parameters.emplace_back(std::move(name), std::move(*parameter));
        }
        return out;
    }

    [[nodiscard]] auto function_type(const clang::FunctionType& type) -> spelled {
        const auto  parts{TRY(function_parts(type, {}, false))};
        std::string parameters;
        for (const auto& parameter : parts.parameters) {
            parameters += fmt::format("{}: {}, ", quoted(parameter.name), parameter.type);
        }
        if (parts.variadic) { parameters += "..."; }
        if (parameters.ends_with(", ")) { parameters.resize(parameters.size() - 2); }
        const auto convention{parts.convention.empty()
                                  ? std::string{}
                                  : fmt::format(" callconv(.{})", parts.convention)};
        return fmt::format("extern fn({}){}: {}", parameters, convention, parts.result);
    }

    // Whether what a pointer reaches is written `volatile`, which a pointer itself can't be
    [[nodiscard]] static auto volatile_pointee(clang::QualType pointee) -> bool {
        return pointee.isVolatileQualified() && !pointee->isPointerType();
    }

    // The ghoti type of a value of `type`, which a type with no size can't be
    [[nodiscard]] auto value(clang::QualType type, bool in_record = false) -> spelled {
        auto       text{TRY(spell(type, in_record))};
        const auto tag{maybe(context_.getBaseElementType(type)->getAsTagDecl())};
        if (tag && opaque_.contains(tag->getCanonicalDecl())) {
            return stdx::err{fmt::format("its type '{}' has no size ghoti knows, so only a "
                                         "pointer to one is written",
                                         text)};
        }
        return text;
    }

    [[nodiscard]] auto pointer(clang::QualType pointee) -> spelled {
        // A function is reached through a pointer C may leave null
        if (pointee->isFunctionType()) {
            return fmt::format("builtin.Option({})", TRY(spell(pointee)));
        }

        const auto qualifiers{fmt::format("{}{}",
                                          pointee.isConstQualified() ? "" : "mut ",
                                          volatile_pointee(pointee) ? "volatile " : "")};
        auto       target{TRY(spell(pointee.getUnqualifiedType()))};
        // `void` behind a pointer is the type nothing is known of
        if (target == "void") { target = "opaque"; }
        return fmt::format("^{}{}", qualifiers, target);
    }

    // The ghoti type for `type`, a trailing unsized array allowed where `in_record`
    [[nodiscard]] auto spell(clang::QualType type, bool in_record = false) -> spelled {
        // A pointer C promises is never null is a reference, and a function not an `Option`
        const auto promise{type->getNullability()};
        if (options_.nullability && promise && *promise == clang::NullabilityKind::NonNull &&
            type->getTypeClass() != clang::Type::Typedef) {
            auto                       text{TRY(spell_nullable(type, in_record))};
            constexpr std::string_view optional{"builtin.Option("};
            if (text.starts_with(optional)) {
                return text.substr(optional.size(), text.size() - optional.size() - 1);
            }
            // A reference can't be `volatile`, so such a pointer stays one
            if (text.starts_with('^') && !text.starts_with("^volatile") &&
                !text.starts_with("^mut volatile")) {
                text.front() = '&';
            }
            return text;
        }
        return spell_nullable(type, in_record);
    }

    [[nodiscard]] static auto is_va_list_name(std::string_view name) -> bool {
        return name == "va_list" || name == "__builtin_va_list" || name == "__gnuc_va_list";
    }

    [[nodiscard]] auto spell_nullable(clang::QualType type, bool in_record) -> spelled {
        for (;;) {
            // Where `va_list` is an array, a parameter decays it to a pointer, but it's still one
            if (const auto* decayed{llvm::dyn_cast<clang::DecayedType>(type.getTypePtr())}) {
                const auto* alias{decayed->getOriginalType()->getAs<clang::TypedefType>()};
                if (alias && is_va_list_name(alias->getDecl()->getName())) {
                    return std::string{"c_va_list"};
                }
            }
            if (const auto alias{maybe(type->getAs<clang::TypedefType>())};
                alias && type->getTypeClass() == clang::Type::Typedef) {
                return typedef_name(*alias->getDecl());
            }

            const auto next{type.getSingleStepDesugaredType(context_)};
            if (next == type) { break; }
            type = next;
        }

        const node<clang::Type> raw{type.getTypePtr()};
        if (const auto basic{as<clang::BuiltinType>(*raw)}) { return builtin(*basic); }
        if (const auto ptr{as<clang::PointerType>(*raw)}) { return pointer(ptr->getPointeeType()); }
        if (const auto array{as<clang::ConstantArrayType>(*raw)}) {
            return fmt::format("[{}]{}", array->getZExtSize(), TRY(spell(array->getElementType())));
        }
        if (const auto array{as<clang::IncompleteArrayType>(*raw)}) {
            if (!in_record) { return stdx::err{std::string{"it is an array of no known length"}}; }
            return fmt::format("[0]{}", TRY(spell(array->getElementType())));
        }
        if (const auto fn{as<clang::FunctionType>(*raw)}) { return function_type(*fn); }
        if (const auto tag{maybe(raw->getAsTagDecl())}) {
            if (tag->hasNameForLinkage()) { return use(tag_name(*tag)); }
            // An unnamed enum is the integer it sits in
            if (const auto en{as<clang::EnumDecl>(*tag)}) { return spell(en->getIntegerType()); }
            return inline_record(llvm::cast<clang::RecordDecl>(*tag));
        }
        return stdx::err{
            fmt::format("its type '{}' is one ghoti has no type for", type.getAsString())};
    }

  private:
    clang::ASTContext&        context_;
    const lower_options&      options_;
    const std::vector<macro>& macros_;
    module_t                  out_;
    // What clang made of each macro's expansion as a value and as a type, by the macro's index
    ankerl::unordered_dense::map<usize, node<clang::VarDecl>>         macro_values_{};
    ankerl::unordered_dense::map<usize, node<clang::TypedefNameDecl>> macro_types_{};
    // The declarations named while each declaration being read is, innermost last
    std::vector<std::vector<std::string>> using_{};
    // How many bitfield units and padding fields have been named, each apart from the last
    usize units_{0};
    usize padding_{0};
    usize anonymous_{0};
    // The records and enums written as `opaque`, which have no size to hold by value
    ankerl::unordered_dense::set<node<clang::TagDecl>> opaque_{};
    // The field names of each record being read, innermost last, and the aliases they forced
    std::vector<ankerl::unordered_dense::set<std::string>> shadowing_{};
    ankerl::unordered_dense::map<std::string, std::string> field_aliases_{};

    ankerl::unordered_dense::set<std::string>                       ordinary_;
    ankerl::unordered_dense::set<node<clang::Decl>>                 declared_;
    ankerl::unordered_dense::map<node<clang::TagDecl>, std::string> tag_names_;
    ankerl::unordered_dense::map<node<clang::Decl>, named_type>     typedef_names_;
};

} // namespace

auto value_probe_name(usize index) -> std::string {
    return fmt::format("{}{}", VALUE_PROBE_PREFIX, index);
}

auto type_probe_name(usize index) -> std::string {
    return fmt::format("{}{}", TYPE_PROBE_PREFIX, index);
}

auto lower(clang::ASTContext&        context,
           const lower_options&      options,
           const std::vector<macro>& macros) -> module_t {
    return lowerer{context, options, macros}.lower();
}

} // namespace ghoti::translate_c
