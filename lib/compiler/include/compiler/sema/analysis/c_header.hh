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

#include "compiler/codegen/target.hh"
#include "compiler/gir/function.hh"
#include "compiler/gir/module.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/uir/uir.hh"

namespace ghoti::sema::analysis {

class compilation;

// Writes the C header declaring a program's exported functions and globals, with the types they
// name. An export C has no spelling for is reported at its declaration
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

    // Why a type has no C spelling, as the rest of a sentence about the type
    using spelled = stdx::result<std::string, std::string>;

  private:
    [[nodiscard]] auto collect() const -> std::vector<exported>;
    [[nodiscard]] auto declare_function(const exported& e) -> spelled;
    [[nodiscard]] auto declare_global(const exported& e) -> spelled;

    // `type` declaring `inner`, a name or a declarator built around one, with `quals` on what
    // `inner` names
    [[nodiscard]] auto declarator(const sema::type& type, std::string inner, std::string quals)
        -> spelled;
    // A scalar's or a named type's C name, declaring the named type first
    [[nodiscard]] auto base_name(const sema::type& type) -> spelled;
    [[nodiscard]] auto function_pointer(const sema::types::function& fn, std::string inner)
        -> spelled;
    // The pointer a tagged union is laid out as, when one variant is a pointer and the rest fit
    // its null
    [[nodiscard]] auto nullable_pointer(const sema::type& type) const
        -> stdx::option<const sema::type&>;

    // A named type's C name, with its full declaration written before whatever asked
    [[nodiscard]] auto complete(const sema::type& type) -> spelled;
    // A named type's C name, declared but left opaque unless something else completes it
    [[nodiscard]] auto forward(const sema::type& type) -> spelled;
    [[nodiscard]] auto name_of(const sema::type& type) -> spelled;
    // `packed` is an `extern packed` aggregate, whose fields sit with no padding between them
    [[nodiscard]] auto define_record(const sema::type& type, std::string_view name, bool packed)
        -> spelled;
    [[nodiscard]] auto define_enum(const sema::type&          type,
                                   const sema::types::enum_t& en,
                                   std::string_view           name) -> spelled;

    [[nodiscard]] auto doc_of(const unit& u, uir::decl_id decl) const -> std::string;
    [[nodiscard]] auto doc_of(const sema::type& type) -> std::string;
    [[nodiscard]] auto shown(const sema::type& type) const -> std::string;

  private:
    compilation&         comp_;
    codegen::type_layout layout_;
    u32                  c_longdouble_bits_;

    ankerl::unordered_dense::map<gsl::not_null<const sema::type*>, std::string> names_;
    ankerl::unordered_dense::set<std::string>                                   taken_;
    ankerl::unordered_dense::set<gsl::not_null<const sema::type*>>              forwarded_;
    ankerl::unordered_dense::set<gsl::not_null<const sema::type*>>              completed_;
    ankerl::unordered_dense::set<gsl::not_null<const sema::type*>>              completing_;
    // `typedef struct X X;` lines, then every other type declaration in the order C needs
    std::string forwards_;
    std::string definitions_;
};

} // namespace ghoti::sema::analysis
