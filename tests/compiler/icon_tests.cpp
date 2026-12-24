#include "fb/icon.hpp"

#include <catch2/catch_test_macros.hpp>
#include <expected>
#include <string>
#include <string_view>

using namespace std::string_view_literals;

namespace {

/// An .ico of two pictures, "abcde" and "xyz", the second before the first.
constexpr std::string_view two = "\0\0\1\0\2\0"
                                 "\x10\x10\0\0\1\0\x20\0\5\0\0\0\x29\0\0\0"
                                 "\x20\x20\0\0\1\0\x20\0\3\0\0\0\x26\0\0\0"
                                 "xyzabcde"sv;

std::string error_of(const std::string_view ico) {
    const std::expected<std::string, std::string> made = fb::icon_resources(ico);
    return made ? "" : made.error();
}

} // namespace

TEST_CASE("an .ico's pictures and the group that names them are resources", "[icon]") {
    const std::string made = fb::icon_resources(two).value_or("");

    // An empty resource first, then each at a multiple of 4 bytes: its size, its header's, its
    // type, and its number.
    constexpr std::size_t header = 32;
    REQUIRE(made.size() == header + (header + 8) + (header + 4) + (header + 36));
    CHECK(made.starts_with("\0\0\0\0\x20\0\0\0\xFF\xFF\0\0\xFF\xFF\0\0"sv));
    const std::string_view first = std::string_view(made).substr(header);
    CHECK(first.starts_with("\5\0\0\0\x20\0\0\0\xFF\xFF\3\0\xFF\xFF\1\0"sv));
    CHECK(first.substr(header).starts_with("abcde\0\0\0"sv));
    const std::string_view second = first.substr(header + 8);
    CHECK(second.starts_with("\3\0\0\0\x20\0\0\0\xFF\xFF\3\0\xFF\xFF\2\0"sv));
    CHECK(second.substr(header).starts_with("xyz\0"sv));

    // The group's entries end with each picture's number, in place of where the .ico has it.
    const std::string_view group = second.substr(header + 4);
    CHECK(group.starts_with("\x22\0\0\0\x20\0\0\0\xFF\xFF\x0E\0\xFF\xFF\1\0"sv));
    CHECK(group.substr(header) == "\0\0\1\0\2\0"
                                  "\x10\x10\0\0\1\0\x20\0\5\0\0\0\1\0"
                                  "\x20\x20\0\0\1\0\x20\0\3\0\0\0\2\0"
                                  "\0\0"sv);
}

TEST_CASE("what isn't a whole .ico is refused", "[icon]") {
    CHECK(error_of("") == "isn't an .ico file");
    CHECK(error_of("\x89PNG\r\n\x1A\n") == "isn't an .ico file");
    // A cursor.
    CHECK(error_of("\0\0\2\0\1\0"sv) == "isn't an .ico file");
    CHECK(error_of("\0\0\1\0\0\0"sv) == "has no pictures in it");
    CHECK(error_of(two.substr(0, 20)) == "is cut short");
    CHECK(error_of(two.substr(0, two.size() - 1)) ==
          "is cut short, or damaged: its picture 1 isn't in it");

    // A picture whose place is past the end, or in the entries, or whose place and size are past
    // what 32 bits count to.
    std::string damaged(two);
    damaged[6 + 12 + 3] = '\x7F';
    CHECK(error_of(damaged).ends_with("its picture 1 isn't in it"));
    damaged = two;
    damaged[6 + 12] = '\x05';
    CHECK(error_of(damaged).ends_with("its picture 1 isn't in it"));
    damaged = two;
    damaged.replace(6 + 16 + 8, 4, "\xFF\xFF\xFF\xFF");
    CHECK(error_of(damaged).ends_with("its picture 2 isn't in it"));
}
