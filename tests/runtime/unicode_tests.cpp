// std.text's case changes over a whole String, ToUpper, ToLower, and CaseFold, which make a few of
// operator new's blocks for it, as heap.cpp counts them, not one or more for each character, on
// ASCII and on text with characters that change to more than one.

#include "fb/runtime.hpp"
#include "heap.hpp"

#include <array>
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace {

/// The text of a String the runtime made, which is released.
std::string take(fb_string_t* string) {
    // The bytes follow the header.
    std::string text(reinterpret_cast<const char*>(string + 1),
                     static_cast<std::size_t>(string->length));
    fb_string_release(string);
    return text;
}

/// `count` copies of `text`.
std::string repeated(const std::string_view text, const std::size_t count) {
    std::string all;
    for (std::size_t i = 0; i < count; ++i) {
        all += text;
    }

    return all;
}

} // namespace

TEST_CASE("a String's case changes make a few blocks, not some for each character", "[runtime]") {
    using change_t = fb_string_t* (*)(const fb_string_t*);
    // "ß" uppers to "SS" and folds to "ss", "ﬁ" to "FI" and "fi", and a final "Σ" lowers to "ς".
    const std::array<std::tuple<std::string_view, change_t, std::string_view>, 6> cases{
        {
            { "Ab 9,", fb_unicode_to_upper, "AB 9," },
            { "Ab 9,", fb_unicode_to_lower, "ab 9," },
            { "Ab 9,", fb_unicode_case_fold, "ab 9," },
            { "straße ﬁ ΣΣ ", fb_unicode_to_upper, "STRASSE FI ΣΣ " },
            { "straße ﬁ ΣΣ ", fb_unicode_to_lower, "straße ﬁ σς " },
            { "straße ﬁ ΣΣ ", fb_unicode_case_fold, "strasse fi σσ " },
        },
    };
    for (const auto& [once, change, changed] : cases) {
        CAPTURE(once);
        const std::string text = repeated(once, 1000);
        fb_string_t* string =
            fb_string_from_bytes(text.data(), static_cast<std::int64_t>(text.size()));
        const std::int64_t before = fb::test::allocations();
        fb_string_t* result = change(string);
        const std::int64_t made = fb::test::allocations() - before;
        fb_string_release(string);
        CHECK(take(result) == repeated(changed, 1000));
        CHECK(made <= 4);
    }
}

TEST_CASE("a String's case fold keeps each character's fold while it writes it", "[runtime]") {
    // Folds of one, two, and three code points, alone and among others, as CaseFold's example
    // has them. A fold read after its character's temporary went, as without C++23's P2718 on
    // GCC 14 and Apple Clang, wrote what the stack held instead.
    const std::array<std::pair<std::string_view, std::string_view>, 6> cases{
        {
            { "Straße", "strasse" },
            { "STRASSE", "strasse" },
            { "ß", "ss" },
            { "ﬃ", "ffi" },
            { "\u0390", "\u03B9\u0308\u0301" },
            { "A\u00DF\u0390\uFB03Z", "ass\u03B9\u0308\u0301ffiz" },
        },
    };
    for (const auto& [text, folded] : cases) {
        CAPTURE(text);
        fb_string_t* string =
            fb_string_from_bytes(text.data(), static_cast<std::int64_t>(text.size()));
        CHECK(take(fb_unicode_case_fold(string)) == folded);
        fb_string_release(string);
    }
}
