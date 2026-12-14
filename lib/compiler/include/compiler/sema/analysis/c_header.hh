#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/ast/attributes.hh"
#include "compiler/codegen/target.hh"
#include "compiler/gir/function.hh"
#include "compiler/gir/module.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/uir/uir.hh"

namespace ghoti::sema::analysis {

class compilation;

// Writes the C header for a program's exports, reporting each one C has no spelling for
class c_header_writer {
  public:
    explicit c_header_writer(compilation& comp);
    MAKE_PINNED(c_header_writer);

    // The header guarded by `guard_name`'s macro, none when an export was reported
    [[nodiscard]] auto write(std::string_view guard_name) -> stdx::option<std::string>;

  private:
    // An exported symbol and the declaration that defines it
    struct exported {
        gsl::not_null<const unit*>            owner;
        uir::decl_id                          decl;
        std::string                           symbol;
        stdx::option<const gir::function&>    fn{};
        stdx::option<const gir::global_decl&> global{};
    };

    // A named type the exports reach, and what its C name is built from
    struct reached_type {
        gsl::not_null<const sema::type*> type;
        std::string                      base;
        std::string                      module_stem;
        std::string                      module_path;
        bool                             in_root;
    };

    // Why a type has no C spelling, as the rest of a sentence about the type
    using spelled = stdx::result<std::string, std::string>;

  private:
    [[nodiscard]] auto collect() const -> std::vector<exported>;
    [[nodiscard]] auto declare(const exported& e) -> spelled;
    [[nodiscard]] auto declare_function(const exported& e) -> spelled;
    [[nodiscard]] auto declare_global(const exported& e) -> spelled;

    // Names every type the exports reach, from the types alone and not the order they were met in
    auto plan_names(const std::vector<exported>& found) -> void;
    auto reset() -> void;

    // `type` declaring `inner`, a name or a declarator around one, with `quals` on what it names
    [[nodiscard]] auto declarator(const sema::type& type, std::string inner, std::string quals)
        -> spelled;
    // `pointee` behind the `*` declarator `pointed`, opaque when C can't lay it out
    [[nodiscard]] auto
    behind_pointer(const sema::type& pointee, std::string pointed, std::string held) -> spelled;
    // A parameter or return value, where an array goes inside a struct for C to pass by value
    [[nodiscard]] auto by_value(const sema::type& type, std::string inner) -> spelled;
    // A scalar's or a named type's C name, declaring the named type first
    [[nodiscard]] auto base_name(const sema::type& type) -> spelled;
    [[nodiscard]] auto function_pointer(const sema::types::function& fn, std::string inner)
        -> spelled;
    // The pointer a tagged union is laid out as, when its other variants are that pointer's null
    [[nodiscard]] auto nullable_pointer(const sema::type& type) const
        -> stdx::option<const sema::type&>;

    // A named type's C name, with its full declaration written before whatever asked
    [[nodiscard]] auto complete(const sema::type& type) -> spelled;
    // A named type's C name, declared but left opaque unless something else completes it
    [[nodiscard]] auto forward(const sema::type& type) -> spelled;
    [[nodiscard]] auto name_of(const sema::type& type) -> spelled;
    // The member lines of a struct or union, a flattened field written as an anonymous member
    [[nodiscard]] auto record_body(const sema::type& type, bool packed) -> spelled;
    // `packed` is an `extern packed` aggregate, whose fields sit with no padding between them
    [[nodiscard]] auto define_record(const sema::type& type, std::string_view name, bool packed)
        -> spelled;
    [[nodiscard]] auto define_enum(const sema::type&          type,
                                   const sema::types::enum_t& en,
                                   std::string_view           name) -> spelled;

    // The struct a slice, a by-value array or a vector is to C, declared on first use
    [[nodiscard]] auto slice_struct(const sema::type& type) -> spelled;
    [[nodiscard]] auto array_struct(const sema::type& type) -> spelled;
    [[nodiscard]] auto vector_type(const sema::type& type) -> spelled;
    // `wanted`, or the first of `wanted_2`, `wanted_3`... nothing else is called
    [[nodiscard]] auto unique_name(std::string wanted) -> std::string;

    // The macro a calling convention other than C's is spelled with, empty for C's own
    [[nodiscard]] auto convention_macro(ast::calling_convention conv) -> spelled;
    [[nodiscard]] auto prelude() const -> std::string;

    [[nodiscard]] auto doc_of(const unit& u, uir::decl_id decl) const -> std::string;
    [[nodiscard]] auto doc_of(const sema::type& type) -> std::string;
    [[nodiscard]] auto field_doc(const sema::type& type, std::string_view field) const
        -> std::string;
    [[nodiscard]] auto shown(const sema::type& type) const -> std::string;
    // Whether `type` is `builtin.VaList`, the storage behind C's `va_list`
    [[nodiscard]] auto is_va_list(const sema::type& type) const -> bool;

  private:
    compilation&         comp_;
    codegen::type_layout layout_;
    u32                  c_longdouble_bits_;
    // Whether C's `va_list` is an array of one, so a parameter of it is a pointer to the storage
    bool va_list_decays_{false};
    bool uses_va_list_{false};
    // Every macro the header defines starts with this, taken from its file name
    std::string prefix_;

    // The first pass over the exports, which only gathers `reached_`
    bool                      planning_{false};
    std::vector<reached_type> reached_;

    ankerl::unordered_dense::map<gsl::not_null<const sema::type*>, std::string> names_;
    ankerl::unordered_dense::set<std::string>                                   taken_;
    ankerl::unordered_dense::set<gsl::not_null<const sema::type*>>              forwarded_;
    ankerl::unordered_dense::set<gsl::not_null<const sema::type*>>              completed_;
    ankerl::unordered_dense::set<gsl::not_null<const sema::type*>>              completing_;
    // `typedef struct X X;` lines, then every other type declaration in the order C needs
    std::string forwards_;
    std::string definitions_;

    // What the declarations use that the header has to define first
    bool                                 uses_noreturn_{false};
    bool                                 uses_thread_local_{false};
    bool                                 uses_alignas_{false};
    bool                                 uses_vectors_{false};
    std::vector<ast::calling_convention> conventions_;
};

} // namespace ghoti::sema::analysis
