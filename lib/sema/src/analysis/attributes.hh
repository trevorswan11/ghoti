#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "ast/attributes.hh"
#include "module/module.hh"
#include "module/sema/side_tables.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "types/alignment.hh"
#include "types/ip/index.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

class attributes {
  public:
    explicit attributes(analyzer& a) noexcept : a_{a} {}

    // Reports a function-only attribute on an interface member that has no body
    auto check_bodyless_attributes(gsl::span<const inst_id> attrs) -> void;
    // Folds an attribute list into what codegen reads, checking each against `site`
    [[nodiscard]] auto fold_attributes(gsl::span<const inst_id> body, const attribute_site& site)
        -> result<sema::resolved_attributes>;
    [[nodiscard]] auto attribute_arg_src(ref arg, const source& fallback) const -> const source&;
    [[nodiscard]] auto attribute_value(ref                        arg,
                                       stdx::option<types::type&> expect,
                                       const source&              src) -> stdx::option<ip::index>;
    auto warn_deprecated_decl(const unit& owner, decl_id decl, const source& src) -> void;
    auto warn_deprecated_field(types::type& type, usize index, const source& src) -> void;
    // A reference to a `@[testing]` function, which only a test or another one may call directly
    [[nodiscard]] static auto testing_name(const unit& owner, decl_id decl)
        -> stdx::option<std::string>;
    // What `decl` restricts its uses under, when it's a `@[testing]` function or an alias of one
    [[nodiscard]] static auto testing_use_name(const unit&    owner,
                                               decl_id        decl,
                                               const operand& value) -> stdx::option<std::string>;
    [[nodiscard]] auto check_testing_use(std::string_view name, bool called, const source& src)
        -> result<void>;
    // Checks a use of the reference `inst` made, when it names a `@[testing]` function
    [[nodiscard]] auto check_testing_ref(inst_id inst, bool called) -> result<void>;
    // Folds a module-level declaration's own attributes once its value is known
    [[nodiscard]] auto decl_attributes(const decl& d, const operand& value)
        -> result<sema::resolved_attributes>;
    // Whether this body is a test's, a `@[testing]` function's, or a closure's written in one
    [[nodiscard]] auto in_testing_context() const -> bool;

  private:
    using use_site = analyzer::use_site;

  private:
    [[nodiscard]] auto attribute_items(gsl::span<const inst_id> body)
        -> result<std::vector<attribute_item>>;
    [[nodiscard]] auto attribute_bool(const attribute_item& item) -> bool;
    [[nodiscard]] auto attribute_variant(const attribute_item& item,
                                         ref                   arg,
                                         std::string_view enum_name) -> stdx::option<std::string>;
    [[nodiscard]] auto attribute_alignment(const attribute_item& item)
        -> stdx::option<types::alignment>;
    [[nodiscard]] auto attribute_visibility(const attribute_item& item)
        -> stdx::option<ast::symbol_visibility>;
    [[nodiscard]] auto attribute_features(const attribute_item& item) -> std::vector<std::string>;
    [[nodiscard]] auto attribute_excludes(const attribute_item& item)
        -> stdx::option<sema::excluded_values>;
    auto check_deprecation_message(const attribute_item& item) -> void;
    // Reports an `@[escaping(...)]` argument that isn't one of the function's parameters
    auto check_escaping_params(const attribute_item& item) -> void;
    // Warns that `name`, declared with `attributes` in `owner`, is deprecated, unless nested
    auto               warn_deprecated(const mod::module_t&                     owner,
                                       const stdx::option<ast::attribute_list>& attributes,
                                       std::string_view                         name,
                                       const source&                            src) -> void;
    [[nodiscard]] auto quiet_deprecation() const -> bool;
    // Whether `src` is written inside something only test builds compile
    [[nodiscard]] auto written_in_test_only(const source& src) const -> bool;
    auto check_visibility_linkage(gsl::span<const attribute_item> items, const attribute_site& site)
        -> void;
    auto report_misplaced(const attribute_item& item, const attribute_site& site) -> void;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
