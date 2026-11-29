#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/arena.hh>
#include <stdx/assert.hh>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/type_traits.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/arena.hh"
#include "compiler/ast/attributes.hh"
#include "compiler/gir/instruction.hh"
#include "compiler/gir/segment.hh"
#include "compiler/sema/side_tables.hh"
#include "compiler/sema/type.hh"

namespace ghoti::mod { struct module_t; } // namespace ghoti::mod

namespace ghoti::gir {

class function {
  public:
    struct parameter {
        std::string name;
        sema::type& type;
        local_id    id;
        // Which argument this is as the call was written, when erased `comptime` parameters or a
        // hidden environment move it from its slot here
        stdx::opt_size source_position{};
    };

    // Another symbol for this function, from a second `@export`
    struct alias {
        std::string            name;
        bool                   weak{false};
        ast::symbol_visibility visibility{ast::symbol_visibility::DEFAULT};
    };

  public:
    // `constants` is the intern pool the function's constant operands index
    function(ghoti::arena&   arena,
             const ip::pool& constants,
             std::string     name,
             sema::type&     type,
             bool            is_test     = false,
             bool            is_comptime = false,
             bool            is_variadic = false,
             gir::linkage    linkage     = linkage::INTERNAL,
             std::string     abi_name    = "c") noexcept
        : arena_{arena}, constants_{constants}, name_{std::move(name)}, type_{&type},
          is_test_{is_test}, is_comptime_{is_comptime}, is_variadic_{is_variadic},
          linkage_{linkage}, abi_name_{std::move(abi_name)} {}
    ~function() = default;
    MAKE_PINNED(function);

    [[nodiscard]] auto constants() const noexcept -> const ip::pool& { return constants_; }

    MAKE_GETTER(name, std::string_view);
    [[nodiscard]] auto get_type() const noexcept -> sema::type& { return *type_; }
    MAKE_GETTER(is_test, bool);
    MAKE_GETTER(is_comptime, bool);
    MAKE_GETTER(is_variadic, bool);
    MAKE_GETTER(linkage, gir::linkage);
    MAKE_GETTER(abi_name, std::string_view);
    MAKE_GETTER(link_name, std::string_view);
    MAKE_GETTER(is_weak, bool);
    MAKE_GETTER(attributes, const sema::resolved_attributes&);
    MAKE_GETTER(calling_conv, ast::calling_convention);
    MAKE_GETTER(test_desc, std::string_view);
    MAKE_GETTER(test_file, std::string_view);
    MAKE_GETTER(test_line, u32);
    MAKE_GETTER(test_column, u32);
    MAKE_DEDUCING_GETTER(params);
    MAKE_DEDUCING_GETTER(segments);

    // The AST module this function's body was emitted from, which owns its diagnostics' locations
    [[nodiscard]] auto get_source_module() const noexcept -> stdx::option<mod::module_t&> {
        return source_module_;
    }
    auto set_source_module(mod::module_t& m) -> void { source_module_.emplace(m); }

    // The name the function is written under, for a monomorph whose symbol is mangled
    [[nodiscard]] auto get_source_name() const noexcept -> std::string_view {
        return source_name_.empty() ? std::string_view{name_} : std::string_view{source_name_};
    }
    auto set_source_name(std::string name) -> void { source_name_ = std::move(name); }

    // `module.Type.name`, which a check's or panic's `SourceLocation` reports
    [[nodiscard]] auto get_qualified_name() const noexcept -> std::string_view {
        return qualified_name_.empty() ? get_source_name() : std::string_view{qualified_name_};
    }
    auto set_qualified_name(std::string name) -> void { qualified_name_ = std::move(name); }

    [[nodiscard]] auto get_aliases() const noexcept -> gsl::span<const alias> { return aliases_; }
    auto               add_alias(alias entry) -> void { aliases_.emplace_back(std::move(entry)); }

    auto set_link_name(std::string name) -> void { link_name_ = std::move(name); }
    // A signature whose return type its body infers is only complete once the body is analyzed
    auto set_type(sema::type& type) -> void { type_ = &type; }
    auto set_weak(bool weak) -> void { is_weak_ = weak; }
    auto set_linkage(gir::linkage linkage) -> void { linkage_ = linkage; }
    auto set_attributes(const sema::resolved_attributes& attributes) -> void {
        attributes_ = attributes;
    }
    auto set_calling_conv(ast::calling_convention conv) -> void { calling_conv_ = conv; }
    auto set_test_desc(std::string desc) -> void { test_desc_ = std::move(desc); }
    auto set_test_location(std::string file, u32 line, u32 col) -> void {
        test_file_   = std::move(file);
        test_line_   = line;
        test_column_ = col;
    }

    auto add_param(std::string name, sema::type& param_type) -> parameter&;
    auto add_segment() -> segment&;

    [[nodiscard]] auto get_segment(this auto&& self, segment_id id) -> auto& {
        const auto idx{std::to_underlying(id)};
        ASSERT(idx < self.segments_.size(), "Segment index out of bounds");
        return self.segments_[idx];
    }

    template <typename Self>
    [[nodiscard]] auto get_segment_opt(this Self&& self, segment_id id) noexcept
        -> stdx::option<stdx::const_dispatch_t<Self, segment>&> {
        const auto idx{std::to_underlying(id)};
        if (idx >= self.segments_.size()) { return stdx::none; }
        return *self.segments_[idx];
    }

    auto next_local_id(local_kind kind = local_kind::TEMPORARY) noexcept -> local_id {
        return local_id{next_local_index_++, kind};
    }

    [[nodiscard]] auto local_count() const noexcept -> usize { return next_local_index_; }

    // Which segments control can reach from the entry, indexed by segment id.
    //
    // Code after a diverging expression is still emitted into a segment nothing branches to.
    [[nodiscard]] auto reachable_segments() const -> std::vector<bool>;

  private:
    ghoti::arena&                          arena_;
    const ip::pool&                        constants_;
    std::string                            name_;
    std::string                            qualified_name_;
    std::string                            source_name_;
    gsl::not_null<sema::type*>             type_;
    std::vector<gsl::not_null<parameter*>> params_;
    std::vector<gsl::not_null<segment*>>   segments_;
    usize                                  next_local_index_{0};
    bool                                   is_test_{false};
    bool                                   is_comptime_{false};
    bool                                   is_variadic_{false};
    bool                                   is_weak_{false};
    sema::resolved_attributes              attributes_{};
    ast::calling_convention                calling_conv_{ast::calling_convention::C};
    gir::linkage                           linkage_{linkage::INTERNAL};
    std::string                            abi_name_{"c"};
    std::string                            link_name_;
    std::vector<alias>                     aliases_;
    std::string                            test_desc_;
    std::string                            test_file_;
    u32                                    test_line_{1};
    u32                                    test_column_{1};
    stdx::option<mod::module_t&>           source_module_;
};

} // namespace ghoti::gir
