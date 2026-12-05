#include <catch2/catch_test_macros.hpp>
#include <stdx/option.hh>

#include "driver/cmd/lsp/line_mapping.hh"

namespace ghoti::tests {

TEST_CASE("line_mapping maps the lines an edit kept, and none it changed") {
    // A line inserted in the middle moves everything after it down by one
    const auto inserted{lsp::line_mapping::between("a\nb\nc\n", "a\nb\nnew\nc\n")};
    CHECK_FALSE(inserted.is_identity());
    CHECK(inserted.to_before(0) == usize{0});
    CHECK(inserted.to_before(1) == usize{1});
    CHECK_FALSE(inserted.to_before(2));
    CHECK(inserted.to_before(3) == usize{2});
    CHECK(inserted.to_after(2) == usize{3});

    // An edit within a line changes only that line
    const auto edited{lsp::line_mapping::between("a\nb\nc\n", "a\nbb\nc\n")};
    CHECK(edited.to_before(0) == usize{0});
    CHECK_FALSE(edited.to_before(1));
    CHECK(edited.to_before(2) == usize{2});
    CHECK_FALSE(edited.to_after(1));

    // Removed lines move what follows up
    const auto removed{lsp::line_mapping::between("a\nx\ny\nb\n", "a\nb\n")};
    CHECK(removed.to_before(1) == usize{3});
    CHECK_FALSE(removed.to_after(1));
    CHECK_FALSE(removed.to_after(2));
    CHECK(removed.to_after(3) == usize{1});
}

TEST_CASE("line_mapping maps the end of a text only while nothing changed") {
    const auto same{lsp::line_mapping::between("a\nb\n", "a\nb\n")};
    CHECK(same.is_identity());
    CHECK(same.to_before(2) == usize{2});

    // Appending changes the end, so the position past it no longer means the same place
    const auto appended{lsp::line_mapping::between("a\nb\n", "a\nb\nc\n")};
    CHECK(appended.to_before(1) == usize{1});
    CHECK_FALSE(appended.to_before(2));
    CHECK_FALSE(appended.to_before(3));

    // A final line break added changes the last line
    const auto broken{lsp::line_mapping::between("a\nb", "a\nb\n")};
    CHECK(broken.to_before(0) == usize{0});
    CHECK_FALSE(broken.to_before(1));
}

} // namespace ghoti::tests
