#include "compiler/codegen/debug_info.hh"

#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <llvm/ADT/APInt.h>
#include <llvm/ADT/APSInt.h>
#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Metadata.h>
#include <llvm/Support/Casting.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/ast/id.hh"
#include "compiler/codegen/type_translator.hh"
#include "compiler/gir/function.hh"
#include "compiler/gir/layout.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/type/aggregates.hh"
#include "compiler/sema/type/callables.hh"
#include "compiler/sema/type/kinds.hh"
#include "compiler/sema/type/names.hh"
#include "compiler/sema/type/numbers.hh"
#include "ghoti/config.h"
#include "support/int128.hh"

namespace ghoti::codegen {

namespace {

// The DWARF version a target's debuggers read: Apple's lldb and tools still default to 4
[[nodiscard]] auto dwarf_version_for(const llvm::Triple& triple) -> u32 {
    return triple.isOSDarwin() ? 4 : 5;
}

[[nodiscard]] auto as_ref(std::string_view text) -> llvm::StringRef {
    return llvm::StringRef{text.data(), text.size()};
}

} // namespace

debug_info::debug_info(llvm::Module&                            mod,
                       std::string_view                         root_file,
                       bool                                     optimized,
                       type_translator&                         types,
                       stdx::option<const sema::type_name_map&> names)
    : module_{mod}, builder_{mod}, types_{types}, names_{names}, optimized_{optimized} {
    const llvm::Triple triple{mod.getTargetTriple()};
    if (triple.isWindowsMSVCEnvironment()) {
        mod.addModuleFlag(llvm::Module::Warning, "CodeView", 1);
    } else {
        mod.addModuleFlag(llvm::Module::Warning, "Dwarf Version", dwarf_version_for(triple));
    }
    mod.addModuleFlag(llvm::Module::Warning, "Debug Info Version", llvm::DEBUG_METADATA_VERSION);

    // C, which debuggers print structs and pointers of best, until they know ghoti
    unit_         = builder_.createCompileUnit(llvm::DISourceLanguageName{llvm::dwarf::DW_LANG_C99},
                                               &file_of(root_file),
                                               fmt::format("ghoti {}", GHOTI_VERSION_STR),
                                               optimized,
                                               "",
                                               0);
    unknown_type_ = builder_.createSubroutineType(builder_.getOrCreateTypeArray({}));
}

auto debug_info::file_of(std::string_view path) -> llvm::DIFile& {
    if (const auto found{files_.find(std::string{path})}; found != files_.end()) {
        return *found->second;
    }
    const std::filesystem::path written{path};
    auto* file{builder_.createFile(written.filename().string(), written.parent_path().string())};
    files_.emplace(std::string{path}, file);
    return *file;
}

auto debug_info::declaration_of(const mod::module_t& owner, stdx::option<ast::node_id> node)
    -> declared_at {
    auto&     file{file_of(owner.path.string())};
    const u32 line{node ? static_cast<u32>(owner.ast.location_of(*node).line + 1) : 0U};
    return {.file = &file, .line = line};
}

auto debug_info::name_of(const sema::type& type) const -> std::string {
    return type.to_string(names_);
}

auto debug_info::size_bits(llvm::Type* type) const -> u64 {
    return type->isSized() ? module_.getDataLayout().getTypeAllocSizeInBits(type) : 0;
}

auto debug_info::align_bits(llvm::Type* type) const -> u32 {
    if (!type->isSized()) { return 0; }
    return static_cast<u32>(module_.getDataLayout().getABITypeAlign(type).value() * 8);
}

auto debug_info::define_function(llvm::Function& fn, const gir::function& from)
    -> llvm::DISubprogram& {
    auto& file{from.get_source_file().empty() ? *unit_->getFile()
                                              : file_of(from.get_source_file())};

    auto flags{llvm::DISubprogram::SPFlagDefinition};
    if (optimized_) { flags |= llvm::DISubprogram::SPFlagOptimized; }
    if (fn.hasLocalLinkage()) { flags |= llvm::DISubprogram::SPFlagLocalToUnit; }

    auto*      type{unknown_type_};
    auto       written{llvm::DINode::FlagPrototyped};
    const auto signature{sema::signature_of(from.get_type())};
    if (signature) {
        type = subroutine_type_of(*signature);
        if (signature->return_type.get_kind() == sema::type_kind::NORETURN) {
            written |= llvm::DINode::FlagNoReturn;
        }
    }

    // No linkage name, as a C unit has none: a debugger shows the one given over the name written
    auto* subprogram{builder_.createFunction(&file,
                                             as_ref(from.get_source_name()),
                                             {},
                                             &file,
                                             from.get_line(),
                                             type,
                                             from.get_line(),
                                             written,
                                             flags)};
    fn.setSubprogram(subprogram);
    return *subprogram;
}

auto debug_info::location(llvm::DILocalScope& scope, stdx::option<source_location> at)
    -> llvm::DILocation* {
    if (!at) { return llvm::DILocation::get(module_.getContext(), 0, 0, &scope); }
    const auto shown{at->one_based()};
    return llvm::DILocation::get(
        module_.getContext(), static_cast<u32>(shown.line), static_cast<u32>(shown.column), &scope);
}

auto debug_info::lexical_block(llvm::DILocalScope& parent, u32 line, u32 column)
    -> llvm::DILexicalBlock& {
    return *builder_.createLexicalBlock(&parent, parent.getFile(), line, column);
}

auto debug_info::declaration(llvm::DISubprogram& scope) -> llvm::DILocation* {
    return llvm::DILocation::get(module_.getContext(), scope.getLine(), 0, &scope);
}

auto debug_info::describe_variable(llvm::DILocalScope&            scope,
                                   const gir::function::variable& var,
                                   llvm::Value&                   place,
                                   u32                            arg,
                                   llvm::BasicBlock&              block) -> void {
    auto* type{type_of(var.type)};
    if (type == nullptr) { return; }

    // Unoptimized code keeps a variable even where nothing reads it, so a debugger can show it
    auto* file{scope.getFile()};
    auto* local{arg != 0 ? builder_.createParameterVariable(
                               &scope, as_ref(var.name), arg, file, var.line, type, !optimized_)
                         : builder_.createAutoVariable(
                               &scope, as_ref(var.name), file, var.line, type, !optimized_)};
    const auto* at{llvm::DILocation::get(module_.getContext(), var.line, var.column, &scope)};
    if (var.is_address) {
        builder_.insertDeclare(&place, local, builder_.createExpression(), at, &block);
    } else {
        builder_.insertDbgValueIntrinsic(&place, local, builder_.createExpression(), at, &block);
    }
}

auto debug_info::finalize() -> void { builder_.finalize(); }

auto debug_info::type_of(const sema::type& type) -> llvm::DIType* {
    if (const auto found{made_.find(&type)}; found != made_.end()) { return found->second; }
    auto* made{make_type(type)};
    made_.insert_or_assign(&type, made);
    return made;
}

auto debug_info::subroutine_type_of(const sema::types::function& fn) -> llvm::DISubroutineType* {
    std::vector<llvm::Metadata*> elements{type_of(fn.return_type)};
    for (const auto param : fn.params) {
        // A parameter with no runtime value isn't passed
        if (types_.translate(*param)->isVoidTy()) { continue; }
        elements.emplace_back(type_of(*param));
    }
    return builder_.createSubroutineType(builder_.getOrCreateTypeArray(elements));
}

auto debug_info::pointer_to(llvm::DIType* pointee, std::string_view name) -> llvm::DIType* {
    const auto bits{module_.getDataLayout().getPointerSizeInBits()};
    return builder_.createPointerType(pointee, bits, 0, stdx::none, as_ref(name));
}

auto debug_info::member(llvm::DIScope&   scope,
                        std::string_view name,
                        llvm::DIType*    type,
                        u64              offset_bits,
                        u64              size_bits,
                        u32              align_bits) -> llvm::DIDerivedType* {
    return builder_.createMemberType(&scope,
                                     as_ref(name),
                                     unit_->getFile(),
                                     0,
                                     size_bits,
                                     align_bits,
                                     offset_bits,
                                     llvm::DINode::FlagZero,
                                     type);
}

auto debug_info::pair_of(std::string_view                           name,
                         std::pair<std::string_view, llvm::DIType*> first,
                         std::pair<std::string_view, llvm::DIType*> second,
                         llvm::Type*                                translated) -> llvm::DIType* {
    auto*                        pair{llvm::cast<llvm::StructType>(translated)};
    const auto*                  layout{module_.getDataLayout().getStructLayout(pair)};
    auto*                        composite{builder_.createReplaceableCompositeType(
        llvm::dwarf::DW_TAG_structure_type, as_ref(name), unit_->getFile(), unit_->getFile(), 0)};
    std::vector<llvm::Metadata*> members;
    for (u32 i{0}; const auto& [part, type] : {first, second}) {
        auto* element{pair->getElementType(i)};
        members.emplace_back(member(*composite,
                                    part,
                                    type,
                                    layout->getElementOffsetInBits(i),
                                    size_bits(element),
                                    align_bits(element)));
        ++i;
    }
    auto* made{builder_.createStructType(unit_->getFile(),
                                         as_ref(name),
                                         unit_->getFile(),
                                         0,
                                         size_bits(translated),
                                         align_bits(translated),
                                         llvm::DINode::FlagZero,
                                         nullptr,
                                         builder_.getOrCreateArray(members))};
    return builder_.replaceTemporary(llvm::TempMDNode{composite}, made);
}

auto debug_info::make_type(const sema::type& type) -> llvm::DIType* {
    using enum sema::type_kind;
    const auto name{name_of(type)};
    switch (type.get_kind()) {
    case INT:
    case ISIZE:
    case USIZE: {
        const auto encoding{sema::is_signed_integer(type) ? llvm::dwarf::DW_ATE_signed
                                                          : llvm::dwarf::DW_ATE_unsigned};
        return builder_.createBasicType(as_ref(name), size_bits(types_.translate(type)), encoding);
    }
    case BOOL: return builder_.createBasicType("bool", 8, llvm::dwarf::DW_ATE_boolean);
    case F16:
    case F32:
    case F64:
    case F80:
    case F128:
        return builder_.createBasicType(
            as_ref(name), size_bits(types_.translate(type)), llvm::dwarf::DW_ATE_float);
    case POINTER:
    case REFERENCE: {
        auto* translated{types_.translate(type)};
        // `&dyn I` and the like carry their table beside the data
        if (translated->isStructTy()) {
            return pair_of(name,
                           {"data", pointer_to(nullptr, "")},
                           {"vtable", pointer_to(nullptr, "")},
                           translated);
        }
        const auto pointee{sema::pointee_of(type)};
        return pointer_to(pointee ? type_of(*pointee) : nullptr, name);
    }
    case FUNCTION: {
        auto* translated{types_.translate(type)};
        if (translated->isStructTy() && sema::is_erased_fn(type)) {
            return pair_of(name,
                           {"ctx", pointer_to(nullptr, "")},
                           {"code", pointer_to(nullptr, "")},
                           translated);
        }
        const auto signature{sema::signature_of(type)};
        if (!translated->isPointerTy() || !signature) {
            return builder_.createUnspecifiedType(as_ref(name));
        }
        return pointer_to(subroutine_type_of(*signature), name);
    }
    case NULLPTR: return pointer_to(nullptr, name);
    case SLICE:   {
        const auto& slice{type.get_data().as<sema::types::slice>()};
        return pair_of(name,
                       {"ptr", pointer_to(type_of(slice.underlying), "")},
                       {"len",
                        builder_.createBasicType("usize",
                                                 module_.getDataLayout().getPointerSizeInBits(),
                                                 llvm::dwarf::DW_ATE_unsigned)},
                       types_.translate(type));
    }
    case ARRAY: {
        const auto& array{type.get_data().as<sema::types::array>()};
        auto*       translated{types_.translate(type)};
        auto*       element{type_of(array.underlying)};
        if (element == nullptr) { element = builder_.createUnspecifiedType("void"); }
        const auto count{array.len + (array.null_terminated ? 1 : 0)};
        return builder_.createArrayType(
            size_bits(translated),
            align_bits(translated),
            element,
            builder_.getOrCreateArray({static_cast<llvm::Metadata*>(
                builder_.getOrCreateSubrange(0, static_cast<i64>(count)))}));
    }
    case VECTOR: {
        const auto& vector{type.get_data().as<sema::types::vector>()};
        auto*       translated{types_.translate(type)};
        // Lanes are packed at their own width, so a `bool` or `u3` lane is 1 or 3 bits here
        auto* lane{llvm::cast<llvm::FixedVectorType>(translated)->getElementType()};
        auto* element{type_of(vector.underlying)};
        if (lane->isIntegerTy() && element != nullptr &&
            element->getSizeInBits() != lane->getIntegerBitWidth()) {
            const auto encoding{
                vector.underlying.get_kind() == sema::type_kind::BOOL ? llvm::dwarf::DW_ATE_boolean
                : sema::is_signed_integer(vector.underlying) ? llvm::dwarf::DW_ATE_signed
                                                             : llvm::dwarf::DW_ATE_unsigned};
            element = builder_.createBasicType(
                as_ref(name_of(vector.underlying)), lane->getIntegerBitWidth(), encoding);
        }
        return builder_.createVectorType(size_bits(translated),
                                         align_bits(translated),
                                         element,
                                         builder_.getOrCreateArray({static_cast<llvm::Metadata*>(
                                             builder_.getOrCreateSubrange(0, vector.len))}));
    }
    case STRUCT:  return struct_type_of(type, type.get_data().as<sema::types::struct_t>());
    case UNION:   return union_type_of(type, type.get_data().as<sema::types::union_t>());
    case ENUM:    return enum_type_of(type, type.get_data().as<sema::types::enum_t>());
    case CLOSURE: return closure_type_of(type, type.get_data().as<sema::types::closure_t>());
    case DYN:
        return pair_of(name,
                       {"data", pointer_to(nullptr, "")},
                       {"vtable", pointer_to(nullptr, "")},
                       types_.translate(type));
    case VOID_:
    case NORETURN: return nullptr;
    // Types with no runtime value, which a debugger can only name
    default:       return builder_.createUnspecifiedType(as_ref(name));
    }
}

auto debug_info::struct_type_of(const sema::type& type, const sema::types::struct_t& s)
    -> llvm::DIType* {
    const auto name{name_of(type)};
    auto*      translated{types_.translate(type)};
    const auto at{declaration_of(s.enclosing, s.node)};
    const auto size{size_bits(translated)};
    const auto align{align_bits(translated)};

    // A struct may hold a pointer to itself, which reads this before its members are known
    auto* composite{builder_.createReplaceableCompositeType(llvm::dwarf::DW_TAG_structure_type,
                                                            as_ref(name),
                                                            at.file,
                                                            at.file,
                                                            at.line,
                                                            0,
                                                            size,
                                                            align)};
    made_.insert_or_assign(&type, composite);

    const auto                   field_name{[&](usize i) -> std::string {
        return i < s.field_names.size() ? std::string{s.field_names[i]} : fmt::format("{}", i);
    }};
    std::vector<llvm::Metadata*> members;
    if (s.is_bit_packed()) {
        // Each field is a run of bits of the backing integer, from its least significant bit
        const auto ptr_bits{module_.getDataLayout().getPointerSizeInBits()};
        for (usize i{0}; i < s.fields.size(); ++i) {
            const auto field{s.fields[i]};
            if (!field) { continue; }
            const auto bits{sema::packed_field_bits(*field, ptr_bits)};
            if (!bits || *bits == 0) { continue; }
            members.emplace_back(
                builder_.createBitFieldMemberType(composite,
                                                  field_name(i),
                                                  at.file,
                                                  at.line,
                                                  *bits,
                                                  sema::packed_field_offset(s, i, ptr_bits),
                                                  0,
                                                  llvm::DINode::FlagZero,
                                                  type_of(*field)));
        }
    } else if (auto* fields{llvm::dyn_cast<llvm::StructType>(translated)}) {
        const auto* layout{module_.getDataLayout().getStructLayout(fields)};
        for (usize i{0}; i < s.fields.size(); ++i) {
            const auto field{s.fields[i]};
            if (!field) { continue; }
            auto* field_type{type_of(*field)};
            if (field_type == nullptr) { continue; }
            const auto index{types_.struct_field_index(translated, static_cast<u32>(i))};
            auto*      element{fields->getElementType(index)};
            members.emplace_back(member(*composite,
                                        field_name(i),
                                        field_type,
                                        layout->getElementOffsetInBits(index),
                                        size_bits(element),
                                        align_bits(element)));
        }
    }

    auto* made{builder_.createStructType(at.file,
                                         as_ref(name),
                                         at.file,
                                         at.line,
                                         size,
                                         align,
                                         llvm::DINode::FlagZero,
                                         nullptr,
                                         builder_.getOrCreateArray(members))};
    return builder_.replaceTemporary(llvm::TempMDNode{composite}, made);
}

auto debug_info::overlay_of(const sema::type&           type,
                            const sema::types::union_t& u,
                            std::string_view            name,
                            u64                         size,
                            u32                         align) -> llvm::DICompositeType* {
    const auto at{declaration_of(u.enclosing, u.node)};
    auto*      composite{builder_.createReplaceableCompositeType(
        llvm::dwarf::DW_TAG_union_type, as_ref(name), at.file, at.file, at.line, 0, size, align)};
    // Only the union whose name this is can be reached from inside it
    if (name == name_of(type)) { made_.insert_or_assign(&type, composite); }

    const auto                   ptr_bits{module_.getDataLayout().getPointerSizeInBits()};
    std::vector<llvm::Metadata*> members;
    for (usize i{0}; i < u.fields.size(); ++i) {
        const auto field{u.fields[i]};
        if (!field) { continue; }
        auto* field_type{type_of(*field)};
        if (field_type == nullptr) { continue; }
        const std::string field_name{i < u.field_names.size() ? std::string{u.field_names[i]}
                                                              : fmt::format("{}", i)};
        if (u.is_bit_packed()) {
            const auto bits{sema::packed_field_bits(*field, ptr_bits)};
            if (!bits || *bits == 0) { continue; }
            members.emplace_back(builder_.createBitFieldMemberType(composite,
                                                                   field_name,
                                                                   at.file,
                                                                   at.line,
                                                                   *bits,
                                                                   0,
                                                                   0,
                                                                   llvm::DINode::FlagZero,
                                                                   field_type));
            continue;
        }
        auto* translated{types_.translate(*field)};
        members.emplace_back(member(
            *composite, field_name, field_type, 0, size_bits(translated), align_bits(translated)));
    }

    auto* made{builder_.createUnionType(at.file,
                                        as_ref(name),
                                        at.file,
                                        at.line,
                                        size,
                                        align,
                                        llvm::DINode::FlagZero,
                                        builder_.getOrCreateArray(members))};
    return builder_.replaceTemporary(llvm::TempMDNode{composite}, made);
}

auto debug_info::union_type_of(const sema::type& type, const sema::types::union_t& u)
    -> llvm::DIType* {
    const auto name{name_of(type)};
    auto*      translated{types_.translate(type)};
    const auto size{size_bits(translated)};
    const auto align{align_bits(translated)};
    if (u.is_untagged || u.is_c_abi || u.is_bit_packed()) {
        return overlay_of(type, u, name, size, align);
    }

    // A tag held in a payload's spare values has no member of its own to show
    const auto layout{types_.union_layout_of(type)};
    const auto separate{layout.tag.as_opt<gir::separate_tag>()};
    if (!separate) { return overlay_of(type, u, name, size, align); }

    const auto at{declaration_of(u.enclosing, u.node)};
    auto*      composite{builder_.createReplaceableCompositeType(llvm::dwarf::DW_TAG_structure_type,
                                                                 as_ref(name),
                                                                 at.file,
                                                                 at.file,
                                                                 at.line,
                                                                 0,
                                                                 size,
                                                                 align)};
    made_.insert_or_assign(&type, composite);

    // C-mode debuggers read no variant parts, so the tag sits beside the payloads, as in C
    llvm::DIType* tag_type{u.tag_enum ? type_of(*u.tag_enum) : nullptr};
    if (tag_type == nullptr) {
        std::vector<llvm::Metadata*> variants;
        for (usize i{0}; i < u.field_names.size(); ++i) {
            variants.emplace_back(builder_.createEnumerator(as_ref(u.field_names[i]), i, true));
        }
        tag_type = builder_.createEnumerationType(
            at.file,
            as_ref(fmt::format("{}.tag", name)),
            at.file,
            at.line,
            separate->bits,
            separate->bits,
            builder_.getOrCreateArray(variants),
            builder_.createBasicType("u", separate->bits, llvm::dwarf::DW_ATE_unsigned));
    }
    const auto payload_offset{static_cast<u64>(separate->payload_offset) * 8};
    auto*      payload{
        overlay_of(type, u, fmt::format("{}.payload", name), size - payload_offset, align)};

    std::vector<llvm::Metadata*> members{
        member(*composite, "tag", tag_type, 0, separate->bits, separate->bits),
        member(*composite, "payload", payload, payload_offset, size - payload_offset, align)};
    auto* made{builder_.createStructType(at.file,
                                         as_ref(name),
                                         at.file,
                                         at.line,
                                         size,
                                         align,
                                         llvm::DINode::FlagZero,
                                         nullptr,
                                         builder_.getOrCreateArray(members))};
    return builder_.replaceTemporary(llvm::TempMDNode{composite}, made);
}

auto debug_info::enum_type_of(const sema::type& type, const sema::types::enum_t& e)
    -> llvm::DIType* {
    const auto name{name_of(type)};
    auto*      translated{types_.translate(type)};
    const auto at{declaration_of(e.enclosing, e.node)};
    const auto bits{static_cast<u32>(size_bits(translated))};
    const bool is_signed{sema::is_signed_integer(e.underlying)};

    std::vector<llvm::Metadata*> variants;
    for (usize i{0}; i < e.variant_names.size(); ++i) {
        // An enum no declaration made numbers its variants from 0
        const u128        held{i < e.variant_values.size() ? e.variant_values[i] : u128{i}};
        const llvm::APInt wide{128, {static_cast<u64>(held), static_cast<u64>(held >> 64U)}};
        variants.emplace_back(builder_.createEnumerator(
            as_ref(e.variant_names[i]), llvm::APSInt{wide.trunc(bits), !is_signed}));
    }
    return builder_.createEnumerationType(at.file,
                                          as_ref(name),
                                          at.file,
                                          at.line,
                                          bits,
                                          align_bits(translated),
                                          builder_.getOrCreateArray(variants),
                                          type_of(e.underlying));
}

auto debug_info::closure_type_of(const sema::type& type, const sema::types::closure_t& c)
    -> llvm::DIType* {
    const auto name{name_of(type)};
    auto*      translated{llvm::cast<llvm::StructType>(types_.translate(type))};
    const auto size{size_bits(translated)};
    const auto align{align_bits(translated)};
    auto*      composite{builder_.createReplaceableCompositeType(llvm::dwarf::DW_TAG_structure_type,
                                                                 as_ref(name),
                                                                 unit_->getFile(),
                                                                 unit_->getFile(),
                                                                 0,
                                                                 0,
                                                                 size,
                                                                 align)};
    made_.insert_or_assign(&type, composite);

    // What the closure captured, as it keeps each: a copy or a reference
    const auto*                  layout{module_.getDataLayout().getStructLayout(translated)};
    std::vector<llvm::Metadata*> members;
    for (usize i{0}; i < c.captures.size(); ++i) {
        const auto& capture{c.captures[i]};
        auto*       capture_type{type_of(*capture.storage_type)};
        if (capture_type == nullptr) { continue; }
        const auto index{types_.struct_field_index(translated, static_cast<u32>(i))};
        auto*      element{translated->getElementType(index)};
        members.emplace_back(member(*composite,
                                    capture.name,
                                    capture_type,
                                    layout->getElementOffsetInBits(index),
                                    size_bits(element),
                                    align_bits(element)));
    }
    auto* made{builder_.createStructType(unit_->getFile(),
                                         as_ref(name),
                                         unit_->getFile(),
                                         0,
                                         size,
                                         align,
                                         llvm::DINode::FlagZero,
                                         nullptr,
                                         builder_.getOrCreateArray(members))};
    return builder_.replaceTemporary(llvm::TempMDNode{composite}, made);
}

} // namespace ghoti::codegen
