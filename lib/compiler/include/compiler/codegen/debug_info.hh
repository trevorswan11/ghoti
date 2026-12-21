#pragma once

#include <string>
#include <string_view>
#include <utility>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Type.h>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/ast/ast.hh"
#include "compiler/codegen/type_translator.hh"
#include "compiler/gir/function.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/type/names.hh"
#include "support/diagnostic.hh"

namespace ghoti::mod { struct module_t; } // namespace ghoti::mod

namespace ghoti::codegen {

// One module's debug info, DWARF or CodeView by its target: its unit, files, subprograms and types
class debug_info {
  public:
    debug_info(llvm::Module&                            mod,
               std::string_view                         root_file,
               bool                                     optimized,
               type_translator&                         types,
               stdx::option<const sema::type_name_map&> names);
    ~debug_info() = default;
    MAKE_PINNED(debug_info);

    // A subprogram for `fn`, lowered from the GIR function `from`, attached to it
    auto define_function(llvm::Function& fn, const gir::function& from) -> llvm::DISubprogram&;

    // `at`, a 0-based source location, in `scope`. Line 0 when the compiler made the code itself
    [[nodiscard]] auto location(llvm::DILocalScope& scope, stdx::option<source_location> at)
        -> llvm::DILocation*;

    // A block inside `parent` that starts at `line` and `column`
    [[nodiscard]] auto lexical_block(llvm::DILocalScope& parent, u32 line, u32 column)
        -> llvm::DILexicalBlock&;

    // Where `scope`'s function is declared
    [[nodiscard]] auto declaration(llvm::DISubprogram& scope) -> llvm::DILocation*;

    // The debug type of `type`, null for `void` and `noreturn`, which LLVM spells that way
    [[nodiscard]] auto type_of(const sema::type& type) -> llvm::DIType*;

    // Describes `var` at `place` from the end of `block`, as parameter `arg` from 1, else a local
    auto describe_variable(llvm::DILocalScope&            scope,
                           const gir::function::variable& var,
                           llvm::Value&                   place,
                           u32                            arg,
                           llvm::BasicBlock&              block) -> void;

    // Resolves what the subprograms left open, which the module needs before it is verified
    auto finalize() -> void;

  private:
    // Where a type is declared, the root file's line 0 for one no declaration made
    struct declared_at {
        gsl::not_null<llvm::DIFile*> file;
        u32                          line;
    };

  private:
    [[nodiscard]] auto file_of(std::string_view path) -> llvm::DIFile&;
    [[nodiscard]] auto declaration_of(const mod::module_t& owner, stdx::option<ast::node_id> node)
        -> declared_at;
    [[nodiscard]] auto name_of(const sema::type& type) const -> std::string;
    [[nodiscard]] auto size_bits(llvm::Type* type) const -> u64;
    [[nodiscard]] auto align_bits(llvm::Type* type) const -> u32;

    [[nodiscard]] auto make_type(const sema::type& type) -> llvm::DIType*;
    [[nodiscard]] auto subroutine_type_of(const sema::types::function& fn)
        -> llvm::DISubroutineType*;
    [[nodiscard]] auto pointer_to(llvm::DIType* pointee, std::string_view name) -> llvm::DIType*;
    // `{ first, second }` of two pointers, as a slice, `dyn` or erased function is
    [[nodiscard]] auto pair_of(std::string_view                           name,
                               std::pair<std::string_view, llvm::DIType*> first,
                               std::pair<std::string_view, llvm::DIType*> second,
                               llvm::Type* translated) -> llvm::DIType*;
    [[nodiscard]] auto member(llvm::DIScope&   scope,
                              std::string_view name,
                              llvm::DIType*    type,
                              u64              offset_bits,
                              u64              size_bits,
                              u32              align_bits) -> llvm::DIDerivedType*;
    [[nodiscard]] auto struct_type_of(const sema::type& type, const sema::types::struct_t& s)
        -> llvm::DIType*;
    [[nodiscard]] auto union_type_of(const sema::type& type, const sema::types::union_t& u)
        -> llvm::DIType*;
    // Every field of `u` laid over the others, as a C union is
    [[nodiscard]] auto overlay_of(const sema::type&           type,
                                  const sema::types::union_t& u,
                                  std::string_view            name,
                                  u64                         size_bits,
                                  u32                         align_bits) -> llvm::DICompositeType*;
    [[nodiscard]] auto enum_type_of(const sema::type& type, const sema::types::enum_t& e)
        -> llvm::DIType*;
    [[nodiscard]] auto closure_type_of(const sema::type& type, const sema::types::closure_t& c)
        -> llvm::DIType*;

  private:
    llvm::Module&                                                  module_;
    llvm::DIBuilder                                                builder_;
    type_translator&                                               types_;
    stdx::option<const sema::type_name_map&>                       names_;
    ankerl::unordered_dense::map<std::string, llvm::DIFile*>       files_;
    ankerl::unordered_dense::map<const sema::type*, llvm::DIType*> made_;
    llvm::DICompileUnit*                                           unit_{nullptr};
    // A function's type when its signature isn't known, as for code the compiler made
    llvm::DISubroutineType* unknown_type_{nullptr};
    bool                    optimized_{false};
};

} // namespace ghoti::codegen
