#pragma once

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/type_traits.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/attributes.hh"
#include "gir/instruction.hh"
#include "gir/segment.hh"
#include "module/sema/side_tables.hh"
#include "support/arena.hh"
#include "types/ip/index.hh"
#include "types/type.hh"

namespace ghoti::mod { struct module_t; } // namespace ghoti::mod

namespace ghoti::gir {

class function {
  public:
    struct parameter {
        std::string  name;
        types::type& type;
        local_id     id;
        // Which argument this is as the call was written, when erased `comptime` parameters or a
        // hidden environment move it from its slot here
        stdx::opt_size source_position{};
    };

    // The source variable a local holds, for a debugger: its slot's address, else its value
    struct variable {
        std::string  name;
        types::type& type;
        // Where it is declared, 1-based
        u32  line;
        u32  column;
        bool is_address;
        // The lexical block it is declared in, none for the function's own scope
        stdx::option<u32> scope{};
    };

    // A variable whose value is known, described from where its binding is in `segment`
    struct constant_variable {
        variable   var;
        ip::index  value;
        segment_id segment;
        // How many of the segment's instructions come before the binding
        usize after;
    };

    // A braced body, whose variables a debugger shows only while inside it
    struct lexical_block {
        stdx::option<u32> parent;
        u32               line;
        u32               column;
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
             types::type&    type,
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
    [[nodiscard]] auto get_type() const noexcept -> types::type& { return *type_; }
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
    MAKE_GETTER(source_file, std::string_view);
    // Where the function is declared, 1-based, which a test's location and debug info report
    MAKE_GETTER(line, u32);
    MAKE_GETTER(column, u32);
    MAKE_DEDUCING_GETTER(params);
    MAKE_DEDUCING_GETTER(segments);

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
    auto set_type(types::type& type) -> void { type_ = &type; }
    auto set_weak(bool weak) -> void { is_weak_ = weak; }
    auto set_linkage(gir::linkage linkage) -> void { linkage_ = linkage; }
    auto set_attributes(const sema::resolved_attributes& attributes) -> void {
        attributes_ = attributes;
    }
    auto set_calling_conv(ast::calling_convention conv) -> void { calling_conv_ = conv; }
    auto set_test_desc(std::string desc) -> void { test_desc_ = std::move(desc); }
    // The file the function is written in, empty for code the compiler makes itself
    auto set_source_file(std::string file) -> void { source_file_ = std::move(file); }
    auto set_location(u32 line, u32 col) -> void {
        line_   = line;
        column_ = col;
    }

    auto add_param(std::string name, types::type& param_type) -> parameter&;

    // The slot the caller gives for the result, which a `ret` with nothing to return gives back
    [[nodiscard]] auto get_result_slot() const noexcept -> stdx::option<local_id> {
        return result_slot_;
    }
    auto make_result_slot() -> local_id {
        if (!result_slot_) { result_slot_ = local_id::make_result(next_local_index_++); }
        return *result_slot_;
    }

    // Names `id` as the source variable `var`, keeping the first name a local is given
    auto name_variable(local_id id, const variable& var) -> void {
        variables_.try_emplace(id, var);
    }
    // `to` holds the variable `from` held, as its address; `from`'s entry then describes nothing
    auto move_variable(local_id from, local_id to) -> void {
        const auto found{variables_.find(from)};
        if (found == variables_.end()) { return; }
        auto var{found->second};
        var.is_address = true;
        variables_.try_emplace(to, std::move(var));
    }
    auto name_constant(constant_variable var) -> void {
        constant_variables_.emplace_back(std::move(var));
    }
    [[nodiscard]] auto get_variables() const noexcept
        -> const ankerl::unordered_dense::map<local_id, variable>& {
        return variables_;
    }
    [[nodiscard]] auto get_constant_variables() const noexcept
        -> gsl::span<const constant_variable> {
        return constant_variables_;
    }
    // A lexical block inside `block.parent`, by the index instructions name it with
    auto add_block(lexical_block block) -> u32 {
        blocks_.emplace_back(block);
        return static_cast<u32>(blocks_.size() - 1);
    }
    [[nodiscard]] auto get_blocks() const noexcept -> gsl::span<const lexical_block> {
        return blocks_;
    }
    [[nodiscard]] auto variable_of(local_id id) const -> stdx::option<const variable&> {
        if (const auto found{variables_.find(id)}; found != variables_.end()) {
            return found->second;
        }
        return stdx::none;
    }
    auto add_segment() -> segment&;
    // Moves the instructions of `id` from `at` on into a new segment, which nothing yet branches to
    auto split_segment(segment_id id, usize at) -> segment_id;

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

    [[nodiscard]] auto segment_count() const noexcept -> usize { return segments_.size(); }

    auto next_local_id(local_kind kind = local_kind::TEMPORARY) noexcept -> local_id {
        return local_id{next_local_index_++, kind};
    }

    [[nodiscard]] auto local_count() const noexcept -> usize { return next_local_index_; }
    // Leaves the first `count` local indices to locals copied from another function
    auto reserve_locals(usize count) noexcept -> void {
        next_local_index_ = std::max(next_local_index_, count);
    }

    // Which segments control can reach from the entry, indexed by segment id.
    //
    // Code after a diverging expression is still emitted into a segment nothing branches to.
    [[nodiscard]] auto reachable_segments() const -> std::vector<bool>;
    // Empties the segments nothing reaches, so what only they used can go
    auto clear_unreachable() -> void;
    // The reachable segments in reverse postorder, so what a local is read by follows what sets it
    [[nodiscard]] auto ordered_segments() const -> std::vector<segment_id>;

  private:
    ghoti::arena&                                    arena_;
    const ip::pool&                                  constants_;
    std::string                                      name_;
    std::string                                      qualified_name_;
    std::string                                      source_name_;
    gsl::not_null<types::type*>                      type_;
    std::vector<gsl::not_null<parameter*>>           params_;
    std::vector<gsl::not_null<segment*>>             segments_;
    usize                                            next_local_index_{0};
    stdx::option<local_id>                           result_slot_{};
    bool                                             is_test_{false};
    bool                                             is_comptime_{false};
    bool                                             is_variadic_{false};
    bool                                             is_weak_{false};
    sema::resolved_attributes                        attributes_{};
    ast::calling_convention                          calling_conv_{ast::calling_convention::C};
    gir::linkage                                     linkage_{linkage::INTERNAL};
    std::string                                      abi_name_{"c"};
    std::string                                      link_name_;
    std::vector<alias>                               aliases_;
    ankerl::unordered_dense::map<local_id, variable> variables_;
    std::vector<constant_variable>                   constant_variables_;
    std::vector<lexical_block>                       blocks_;
    std::string                                      test_desc_;
    std::string                                      source_file_;
    u32                                              line_{1};
    u32                                              column_{1};
};

} // namespace ghoti::gir
