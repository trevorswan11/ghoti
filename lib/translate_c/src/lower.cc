#include "lower.hh"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <clang/AST/ASTContext.h>
#include <clang/AST/Attr.h>
#include <clang/AST/Decl.h>
#include <clang/AST/RecordLayout.h>
#include <clang/AST/Type.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Basic/TargetInfo.h>
#include <fmt/format.h>
#include <llvm/ADT/SmallString.h>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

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

class lowerer {
  public:
    explicit lowerer(clang::ASTContext& context) noexcept : context_{context} {}

    [[nodiscard]] auto lower() -> module_t {
        const auto* unit{context_.getTranslationUnitDecl()};
        note_ordinary_names(*unit);
        for (const auto* decl : unit->decls()) { top_level(*decl); }
        out_.triple = context_.getTargetInfo().getTriple().str();
        return std::move(out_);
    }

  private:
    // The names C's ordinary namespace holds, which a tag of the same name must stand apart from
    auto note_ordinary_names(const clang::TranslationUnitDecl& unit) -> void {
        for (const auto* decl : unit.decls()) {
            if (decl->isImplicit()) { continue; }
            if (const auto* fn{llvm::dyn_cast<clang::FunctionDecl>(decl)}) {
                ordinary_.emplace(fn->getNameAsString());
            } else if (const auto* var{llvm::dyn_cast<clang::VarDecl>(decl)}) {
                ordinary_.emplace(var->getNameAsString());
            } else if (const auto* alias{llvm::dyn_cast<clang::TypedefNameDecl>(decl)}) {
                // A typedef of a tag by the tag's own name is that tag, not another name
                const auto* tag{alias->getUnderlyingType()->getAsTagDecl()};
                if (!tag || tag->getNameAsString() != alias->getNameAsString()) {
                    ordinary_.emplace(alias->getNameAsString());
                }
            } else if (const auto* en{llvm::dyn_cast<clang::EnumDecl>(decl)}) {
                for (const auto* item : en->enumerators()) {
                    ordinary_.emplace(item->getNameAsString());
                }
            }
        }
    }

    [[nodiscard]] auto origin_of(const clang::Decl& decl) const -> origin {
        const auto at{context_.getSourceManager().getPresumedLoc(decl.getLocation())};
        if (at.isInvalid()) { return {}; }
        return {.path = at.getFilename(), .line = at.getLine()};
    }

    auto skip(const clang::NamedDecl& decl, std::string reason) -> void {
        out_.skipped.emplace_back(decl.getNameAsString(), std::move(reason), origin_of(decl));
    }

    auto top_level(const clang::Decl& decl) -> void {
        if (decl.isImplicit() || decl.isInvalidDecl()) { return; }
        if (const auto* fn{llvm::dyn_cast<clang::FunctionDecl>(&decl)}) { return function(*fn); }
        if (const auto* var{llvm::dyn_cast<clang::VarDecl>(&decl)}) { return global(*var); }
        if (const auto* alias{llvm::dyn_cast<clang::TypedefNameDecl>(&decl)}) {
            return void(typedef_name(*alias));
        }
        if (const auto* tag{llvm::dyn_cast<clang::TagDecl>(&decl)}) {
            // An unnamed enum declares only its enumerators
            const auto* en{llvm::dyn_cast<clang::EnumDecl>(tag)};
            if (en && !tag->hasNameForLinkage()) { return loose_enumerators(*en); }
            if (tag->hasNameForLinkage()) { DISCARD(tag_name(*tag)); }
        }
    }

    auto function(const clang::FunctionDecl& fn) -> void {
        if (!declared_.emplace(fn.getCanonicalDecl()).second) { return; }
        // Only a function another object file holds can be declared `extern`
        if (!fn.isExternallyVisible()) {
            return skip(fn, "it is a 'static' function, whose body isn't translated");
        }

        const auto* type{fn.getType()->getAs<clang::FunctionType>()};
        auto        signature{function_parts(*type, fn.parameters(), fn.isNoReturn())};
        if (!signature) { return skip(fn, signature.error()); }
        out_.declarations.emplace_back(
            fn.getNameAsString(), fn.getNameAsString(), origin_of(fn), std::move(*signature));
    }

    auto global(const clang::VarDecl& var) -> void {
        if (!var.isFileVarDecl() || !declared_.emplace(var.getCanonicalDecl()).second) { return; }
        if (!var.isExternallyVisible()) {
            return skip(var, "it is a 'static' variable, which no other object file holds");
        }

        auto type{spell(var.getType())};
        if (!type) { return skip(var, type.error()); }
        out_.declarations.emplace_back(
            var.getNameAsString(),
            var.getNameAsString(),
            origin_of(var),
            global_decl{.type = std::move(*type), .is_const = var.getType().isConstQualified()});
    }

    // The ghoti type a typedef is written as where it is used, declaring it on first use
    [[nodiscard]] auto typedef_name(const clang::TypedefNameDecl& alias) -> spelled {
        const auto* canonical{alias.getCanonicalDecl()};
        if (const auto found{typedef_names_.find(canonical)}; found != typedef_names_.end()) {
            return found->second;
        }
        auto named{declare_typedef(alias)};
        typedef_names_.insert_or_assign(canonical, named);
        return named;
    }

    [[nodiscard]] auto declare_typedef(const clang::TypedefNameDecl& alias) -> spelled {
        const auto name{alias.getNameAsString()};
        const auto underlying{alias.getUnderlyingType()};
        if (const auto known{known_typedef_of(name, underlying)}) { return std::string{*known}; }
        if (name == "va_list" || name == "__builtin_va_list" || name == "__gnuc_va_list") {
            return "c_va_list";
        }

        // A tag the typedef names for the first time, or by its own name, is declared as the tag
        if (const auto* tag{underlying->getAsTagDecl()}) {
            if (tag->getTypedefNameForAnonDecl() == &alias) { return tag_name(*tag); }
            if (tag->hasNameForLinkage()) {
                const auto tag_named{tag_name(*tag)};
                if (tag_named && *tag_named == name) { return name; }
            }
        }
        // One the compiler declares for itself has no declaration to name
        if (alias.isImplicit()) { return spell(underlying); }

        // The name stands for the typedef while its own type is read, which may use it again
        typedef_names_.insert_or_assign(alias.getCanonicalDecl(), name);
        auto type{spell(underlying)};
        if (!type) {
            skip(alias, type.error());
            return stdx::err{fmt::format("its type '{}' is not translated", name)};
        }
        // `typedef void nothing;` names no value's type, which only a pointer to it is
        if (*type == "void") { *type = "opaque"; }
        out_.declarations.emplace_back(
            name, name, origin_of(alias), alias_decl{.type = std::move(*type)});
        return name;
    }

    auto loose_enumerators(const clang::EnumDecl& en) -> void {
        const auto* defined{en.getDefinition()};
        if (!defined || !declared_.emplace(en.getCanonicalDecl()).second) { return; }
        for (const auto* item : defined->enumerators()) {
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
    [[nodiscard]] auto tag_name(const clang::TagDecl& tag) -> spelled {
        const auto* canonical{tag.getCanonicalDecl()};
        if (const auto found{tag_names_.find(canonical)}; found != tag_names_.end()) {
            return found->second;
        }

        const auto* alias{tag.getTypedefNameForAnonDecl()};
        auto        name{alias ? alias->getNameAsString() : tag.getNameAsString()};
        // C keeps tags apart from other names, where ghoti has the one namespace
        if (!alias && ordinary_.contains(name)) {
            name = fmt::format("{}_{}", tag.getKindName().str(), name);
        }
        tag_names_.emplace(canonical, name);

        // The slot is taken before the fields are read, which may name the type again
        const auto slot{out_.declarations.size()};
        out_.declarations.emplace_back(
            name, tag.getNameAsString(), origin_of(tag), record_decl{.is_opaque = true});
        if (const auto* en{llvm::dyn_cast<clang::EnumDecl>(&tag)}) {
            out_.declarations[slot].body = enumeration(*en);
        } else {
            auto record{record_body(*llvm::cast<clang::RecordDecl>(&tag))};
            if (!record) {
                out_.skipped.emplace_back(
                    name, fmt::format("it is left opaque: {}", record.error()), origin_of(tag));
                record = record_decl{.is_union = tag.isUnion(), .is_opaque = true};
            }
            out_.declarations[slot].body = std::move(*record);
        }
        return name;
    }

    [[nodiscard]] auto enumeration(const clang::EnumDecl& en) -> declaration::body_t {
        const auto* defined{en.getDefinition()};
        // An enum C never defines holds no value ghoti could name
        if (!defined) { return record_decl{.is_opaque = true}; }
        auto backing{spell(defined->getIntegerType())};
        if (!backing) {
            skip(en, fmt::format("it is left opaque: {}", backing.error()));
            return record_decl{.is_opaque = true};
        }

        enum_decl                                              out{.backing = std::move(*backing)};
        ankerl::unordered_dense::map<std::string, std::string> by_value;
        for (const auto* item : defined->enumerators()) {
            auto       value{decimal(item->getInitVal())};
            const auto first{by_value.try_emplace(value, item->getNameAsString())};
            out.enumerators.emplace_back(
                item->getNameAsString(),
                std::move(value),
                first.second ? stdx::none : stdx::option<std::string>{first.first->second});
        }
        return out;
    }

    // A record's fields, or why ghoti can't lay it out as C does
    [[nodiscard]] auto record_body(const clang::RecordDecl& record)
        -> stdx::result<record_decl, std::string> {
        const auto* defined{record.getDefinition()};
        if (!defined) { return record_decl{.is_union = record.isUnion(), .is_opaque = true}; }
        if (defined->isInvalidDecl()) { return stdx::err{std::string{"C could not lay it out"}}; }
        if (defined->hasAttr<clang::PackedAttr>() ||
            defined->hasAttr<clang::MaxFieldAlignmentAttr>() ||
            defined->hasAttr<clang::AlignedAttr>()) {
            return stdx::err{std::string{"it is packed or aligned by an attribute"}};
        }

        const auto& layout{context_.getASTRecordLayout(defined)};
        record_decl out{
            .is_union  = defined->isUnion(),
            .size      = static_cast<u64>(layout.getSize().getQuantity()),
            .alignment = static_cast<u64>(layout.getAlignment().getQuantity()),
        };
        usize unnamed{0};
        for (const auto* member : defined->fields()) {
            if (member->isBitField()) { return stdx::err{std::string{"it has bitfields"}}; }
            if (member->hasAttr<clang::AlignedAttr>() || member->hasAttr<clang::PackedAttr>()) {
                return stdx::err{fmt::format("field '{}' is packed or aligned by an attribute",
                                             member->getNameAsString())};
            }

            auto type{spell(member->getType(), true)};
            if (!type) {
                return stdx::err{
                    fmt::format("field '{}': {}", member->getNameAsString(), type.error())};
            }
            const bool anonymous{member->isAnonymousStructOrUnion()};
            out.fields.emplace_back(anonymous ? fmt::format("anon{}", unnamed++)
                                              : member->getNameAsString(),
                                    std::move(*type),
                                    anonymous);
        }
        return out;
    }

    // An unnamed record where a type is written, as an anonymous member's is
    [[nodiscard]] auto inline_record(const clang::RecordDecl& record) -> spelled {
        const auto body{TRY(record_body(record))};
        if (body.is_opaque) { return stdx::err{std::string{"an unnamed record C never defines"}}; }
        std::string text{body.is_union ? "extern union { " : "extern struct { "};
        for (const auto& member : body.fields) {
            text += fmt::format(
                "{}{}: {}, ", member.flattened ? "@[flatten] " : "", member.name, member.type);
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
        if (no_return || type.getNoReturnAttr()) {
            out.result = "noreturn";
        } else {
            out.result = TRY(spell(type.getReturnType()));
        }

        const auto* prototype{llvm::dyn_cast<clang::FunctionProtoType>(&type)};
        if (!prototype) { return out; }
        out.variadic = prototype->isVariadic();
        ankerl::unordered_dense::set<std::string> taken;
        for (unsigned i{0}; i < prototype->getNumParams(); ++i) {
            auto parameter{spell(prototype->getParamType(i))};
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
            parameters += fmt::format("{}: {}, ", parameter.name, parameter.type);
        }
        if (parts.variadic) { parameters += "..."; }
        if (parameters.ends_with(", ")) { parameters.resize(parameters.size() - 2); }
        return fmt::format("extern fn({}): {}", parameters, parts.result);
    }

    [[nodiscard]] auto pointer(clang::QualType pointee) -> spelled {
        // A function is reached through a pointer C may leave null
        if (pointee->isFunctionType()) {
            return fmt::format("builtin.Option({})", TRY(spell(pointee)));
        }

        const auto qualifiers{fmt::format("{}{}",
                                          pointee.isConstQualified() ? "" : "mut ",
                                          pointee.isVolatileQualified() ? "volatile " : "")};
        auto       target{TRY(spell(pointee.getUnqualifiedType()))};
        // `void` behind a pointer is the type nothing is known of
        if (target == "void") { target = "opaque"; }
        return fmt::format("^{}{}", qualifiers, target);
    }

    // The ghoti type for `type`, a trailing unsized array allowed where `in_record`
    [[nodiscard]] auto spell(clang::QualType type, bool in_record = false) -> spelled {
        for (;;) {
            if (const auto* alias{type->getAs<clang::TypedefType>()};
                alias && type->getTypeClass() == clang::Type::Typedef) {
                return typedef_name(*alias->getDecl());
            }

            const auto next{type.getSingleStepDesugaredType(context_)};
            if (next == type) { break; }
            type = next;
        }

        const auto* raw{type.getTypePtr()};
        if (const auto* basic{llvm::dyn_cast<clang::BuiltinType>(raw)}) { return builtin(*basic); }
        if (const auto* ptr{llvm::dyn_cast<clang::PointerType>(raw)}) {
            return pointer(ptr->getPointeeType());
        }
        if (const auto* array{llvm::dyn_cast<clang::ConstantArrayType>(raw)}) {
            return fmt::format("[{}]{}", array->getZExtSize(), TRY(spell(array->getElementType())));
        }
        if (const auto* array{llvm::dyn_cast<clang::IncompleteArrayType>(raw)}) {
            if (!in_record) { return stdx::err{std::string{"it is an array of no known length"}}; }
            return fmt::format("[0]{}", TRY(spell(array->getElementType())));
        }
        if (const auto* fn{llvm::dyn_cast<clang::FunctionType>(raw)}) { return function_type(*fn); }
        if (const auto* tag{raw->getAsTagDecl()}) {
            if (tag->hasNameForLinkage()) { return tag_name(*tag); }
            // An unnamed enum is the integer it sits in
            if (const auto* en{llvm::dyn_cast<clang::EnumDecl>(tag)}) {
                return spell(en->getIntegerType());
            }
            return inline_record(*llvm::cast<clang::RecordDecl>(tag));
        }
        return stdx::err{
            fmt::format("its type '{}' is one ghoti has no type for", type.getAsString())};
    }

  private:
    clang::ASTContext& context_;
    module_t           out_;

    ankerl::unordered_dense::set<std::string>                        ordinary_;
    ankerl::unordered_dense::set<const clang::Decl*>                 declared_;
    ankerl::unordered_dense::map<const clang::TagDecl*, std::string> tag_names_;
    ankerl::unordered_dense::map<const clang::Decl*, spelled>        typedef_names_;
};

} // namespace

auto lower(clang::ASTContext& context) -> module_t { return lowerer{context}.lower(); }

} // namespace ghoti::translate_c
