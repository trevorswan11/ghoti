#pragma once

#include <filesystem>
#include <functional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/variant.hh>

#include "compiler/ast/id.hh"
#include "compiler/module/file_loader.hh"
#include "compiler/module/module.hh"
#include "compiler/module/sema/error.hh"
#include "compiler/sema/context.hh"
#include "compiler/types/ip/index.hh"
#include "compiler/types/ip/pool.hh"
#include "compiler/types/type.hh"
#include "driver/clap/error.hh"

namespace ghoti::package {

// A field's name or an element's index, on the way from a file's constant to a value inside it
using step  = stdx::variant<std::string_view, usize>;
using steps = std::vector<step>;

[[nodiscard]] inline auto step_of(std::string_view name) -> step { return step{name}; }
[[nodiscard]] inline auto step_of(usize index) -> step { return step{index}; }

// The way to a value, as `where("artifacts", 2, "root")`
template <typename... Parts> [[nodiscard]] auto where(Parts&&... parts) -> steps {
    steps out;
    (out.emplace_back(step_of(std::forward<Parts>(parts))), ...);
    return out;
}

// Something wrong with the data, at the value `at` leads to
struct problem {
    sema::error code;
    std::string message;
    steps       at{};
};

// A value of the evaluated constant with the type it was declared as
struct value {
    gsl::not_null<const ip::pool*>  pool;
    ip::index                       at;
    stdx::option<const types::type&> type;

    [[nodiscard]] auto data() const -> const ip::value_data& { return pool->value_at(at).data; }

    // A struct's field by name, none when nothing set it
    [[nodiscard]] auto field(std::string_view name) const -> stdx::option<value>;
    // A slice's or an array's elements
    [[nodiscard]] auto items() const -> std::vector<value>;
    [[nodiscard]] auto text() const -> std::string;
    [[nodiscard]] auto flag() const -> bool;
    // An unsigned integer that fits 64 bits, none for anything else
    [[nodiscard]] auto number() const -> stdx::option<u64>;
    // The name of the enumerator an enum's value is
    [[nodiscard]] auto enumerator() const -> std::string_view;
    // A union's active variant, with what it holds unless that is nothing
    [[nodiscard]] auto variant() const -> std::pair<std::string_view, stdx::option<value>>;
    // What an `Option` holds, none for `.none`
    [[nodiscard]] auto some() const -> stdx::option<value>;

    // The text of the field `name`, empty when nothing set it
    [[nodiscard]] auto text_of(std::string_view name) const -> std::string;
    // The text the `Option` field `name` holds, empty for `.none`
    [[nodiscard]] auto optional_text(std::string_view name) const -> std::string;
    // Each text of the list field `name`
    [[nodiscard]] auto texts_of(std::string_view name) const -> std::vector<std::string>;
};

// What a file of data declares, and how an error about it names it
struct data_kind {
    // The constant and its type as they are written: `package` and `build.Package`
    std::string_view name;
    std::string_view type;
    // What the file is and what its constant is, as "A manifest" and "The package"
    std::string_view file;
    std::string_view subject;
    clap::error      failure;
};

// A file of `import build;` and one constant of nothing but data, checked and evaluated
class data_file {
  public:
    data_file(data_kind kind, std::ostream& error_stream);

    // Parses `path` and checks that it holds the constant's data and nothing else
    [[nodiscard]] auto read(const std::filesystem::path& path) -> stdx::result<void, clap::error>;
    // Evaluates the constant and hands its value to `use`, which reads it while it lasts
    [[nodiscard]] auto evaluate(const std::function<void(const value&)>& use)
        -> stdx::result<void, clap::error>;

    [[nodiscard]] auto module() const -> const mod::module_t& { return *module_; }
    // The expression the value `at` leads to was written as
    [[nodiscard]] auto written(gsl::span<const step> at) const -> ast::node_id;

    // Reports `message` where `at` is written
    auto refuse(ast::node_id at, sema::error code, std::string message) -> void;
    // Prints everything reported and answers with the kind's failure
    [[nodiscard]] auto failed() -> stdx::err<clap::error>;
    // Reports each of `problems` where it was written, which fails when there are any
    [[nodiscard]] auto settle(std::vector<problem> problems) -> stdx::result<void, clap::error>;

  private:
    // The file's two statements, once it is known to hold nothing else
    struct shape {
        ast::node_id declaration;
        ast::node_id value;
    };

  private:
    [[nodiscard]] auto check_shape(sema::diagnostics& found) const -> stdx::option<shape>;

  private:
    data_kind                    kind_;
    std::ostream&                error_stream_;
    mod::file_loader             loader_;
    mod::module_manager          manager_;
    sema::context                ctx_;
    stdx::option<mod::module_t&> module_;
    stdx::option<shape>          found_;
};

} // namespace ghoti::package
