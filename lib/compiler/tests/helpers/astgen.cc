#include "helpers/astgen.hh"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/base.h>
#include <fmt/ranges.h>
#include <gsl/span>
#include <stdx/memory.hh>
#include <stdx/option.hh>

#include "compiler/codegen/backend_hooks.hh"
#include "compiler/codegen/target.hh"
#include "compiler/module/memory_loader.hh"
#include "compiler/module/module.hh"
#include "compiler/module/sema/error.hh"
#include "compiler/sema/astgen/astgen.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/uir/dumper.hh"
#include "compiler/syntax/error.hh"
#include "compiler/target/triple.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "support/test.hh"

namespace ghoti::tests::helpers {

astgen_test_context::astgen_test_context(const std::vector<mock_file>& imports,
                                         const std::filesystem::path&  root_path,
                                         std::string_view              input,
                                         bool                          testing)
    : loader{stdx::make_box<mod::memory_loader>()}, manager{*loader},
      cfg{.target_opts    = {},
          .facts          = target::target_facts::resolve(stdx::none),
          .build_mode     = sema::optimize_mode::DEBUG,
          .runtime_safety = true,
          .testing        = testing,
          .modules        = manager,
          .backend        = &codegen::llvm_backend_hooks()},
      root{[&] -> auto& {
          loader->add(root_path, std::string{input});
          for (const auto& mock : imports) {
              loader->add(mock.path, std::string{mock.source});
              if (mock.name) { REQUIRE(manager.add_library_module(*mock.name, mock.path)); }
          }
          return *UNWRAP(manager.try_get_file_module(root_path));
      }()} {}

auto astgen_test_context::lower(const mod::module_t& mod) -> sema::astgen::lowered {
    return sema::astgen::lower_module(mod, {.cfg = cfg, .modules = manager});
}

auto lower_uir(std::string_view input, const std::vector<mock_file>& imports, bool testing)
    -> sema::astgen::lowered {
    astgen_test_context ctx{imports, TEST_FILENAME, input, testing};
    check_errors<syntax::diagnostics>(ctx.root);
    return ctx.lower(ctx.root);
}

auto expect_lowers(std::string_view input, const std::vector<mock_file>& imports, bool testing)
    -> void {
    const auto lowered{lower_uir(input, imports, testing)};
    if (!lowered.diagnostics.empty()) {
        fmt::println("lowered source {}\nreported {}", input, lowered.diagnostics);
    }
    CHECK(lowered.diagnostics.empty());
}

auto dump_uir(std::string_view input, const std::vector<mock_file>& imports) -> std::string {
    auto lowered{lower_uir(input, imports)};
    if (!lowered.diagnostics.empty()) { fmt::println("{}", lowered.diagnostics); }
    CHECK(lowered.diagnostics.empty());
    return sema::uir::dump(lowered.uir);
}

auto check_astgen_against(std::string_view                  input,
                          const std::vector<mock_file>&     imports,
                          gsl::span<const sema::diagnostic> expected) -> void {
    // The collector always walked test bodies, which AstGen lowers only for a test build
    const auto                              lowered{lower_uir(input, imports, true)};
    const gsl::span<const sema::diagnostic> found{lowered.diagnostics};
    const bool                              same{matches_all(found, expected)};
    if (!same) {
        fmt::println("AstGen reported:\n{}", lowered.diagnostics);
        fmt::println("expected:\n{}", expected);
    }
    CHECK(same);
}

} // namespace ghoti::tests::helpers
