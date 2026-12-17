#include "fb/runtime.hpp"
#include "internal.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

// What std.text's String Methods, StringBuilder, and encodings need from a String's bytes. Each
// takes byte positions that std has checked: inside the String, and between its characters.

using fb::runtime::decode_utf8;
using fb::runtime::decoded_t;
using fb::runtime::new_string;
using fb::runtime::text_of;

namespace {

/// The elements of a UInt8[], from `start`, `count` of them.
std::string_view bytes_in(const fb_array_t* bytes, const std::int64_t start,
                          const std::int64_t count) {
    return { static_cast<const char*>(bytes->data) + start, static_cast<std::size_t>(count) };
}

/// Base64's 64 characters, in its URL-safe form when `url_safe` says.
std::string_view base64_alphabet(const bool url_safe) {
    return url_safe ? "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"
                    : "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
}

/// A hex digit's value, in either case, or -1 for a byte that isn't one.
int hex_value(const char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }

    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }

    return c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

/// Whether `point` is whitespace, as Unicode's White_Space has it, as std.text's Char.IsWhitespace
/// says.
bool is_whitespace(const std::uint32_t point) {
    if (point <= 0xFF) {
        return (point >= 9 && point <= 13) || point == 32 || point == 0x85 || point == 0xA0;
    }

    return point == 0x1680 || (point >= 0x2000 && point <= 0x200A) || point == 0x2028 ||
           point == 0x2029 || point == 0x202F || point == 0x205F || point == 0x3000;
}

/// A new String of `text`, which is ASCII, or null past the most a String holds.
fb_string_t* ascii_or_null(const std::string_view text) {
    return text.size() > INT32_MAX ? nullptr : new_string(text);
}

} // namespace

extern "C" {

std::int64_t fb_text_length(const fb_string_t* text) {
    return text->length;
}

std::uint8_t fb_text_byte(const fb_string_t* text, const std::int64_t at) {
    return static_cast<std::uint8_t>(text_of(text)[static_cast<std::size_t>(at)]);
}

std::uint32_t fb_text_char_at(const fb_string_t* text, const std::int64_t at) {
    return decode_utf8(text_of(text), static_cast<std::size_t>(at)).point;
}

std::int64_t fb_text_skip_whitespace(const fb_string_t* text, const std::int64_t at,
                                     const std::int32_t whitespace) {
    const std::string_view bytes = text_of(text);
    const bool skipped = whitespace != 0;
    auto position = static_cast<std::size_t>(at);
    while (position < bytes.size()) {
        const auto byte = static_cast<unsigned char>(bytes[position]);
        if (byte < 0x80) {
            if (is_whitespace(byte) != skipped) {
                break;
            }

            ++position;
            continue;
        }

        const decoded_t decoded = decode_utf8(bytes, position);
        if (is_whitespace(decoded.point) != skipped) {
            break;
        }

        position += decoded.length;
    }

    return static_cast<std::int64_t>(position);
}

fb_string_t* fb_text_slice(const fb_string_t* text, const std::int64_t start,
                           const std::int64_t finish) {
    return new_string(text_of(text).substr(static_cast<std::size_t>(start),
                                           static_cast<std::size_t>(finish - start)));
}

std::int64_t fb_text_find(const fb_string_t* text, const fb_string_t* part,
                          const std::int64_t from) {
    const std::size_t found = text_of(text).find(text_of(part), static_cast<std::size_t>(from));
    return found == std::string_view::npos ? -1 : static_cast<std::int64_t>(found);
}

std::int64_t fb_text_find_last(const fb_string_t* text, const fb_string_t* part,
                               const std::int64_t before) {
    // The last one that ends at `before` or sooner starts no later than `before` less its length.
    const std::string_view whole = text_of(text);
    const std::string_view wanted = text_of(part);
    if (static_cast<std::size_t>(before) < wanted.size()) {
        return -1;
    }

    const std::size_t found = whole.substr(0, static_cast<std::size_t>(before)).rfind(wanted);
    return found == std::string_view::npos ? -1 : static_cast<std::int64_t>(found);
}

std::int32_t fb_text_matches_at(const fb_string_t* text, const fb_string_t* part,
                                const std::int64_t at) {
    const std::string_view whole = text_of(text);
    const std::string_view wanted = text_of(part);
    const auto start = static_cast<std::size_t>(at);
    return start <= whole.size() && wanted.size() <= whole.size() - start &&
                   whole.substr(start, wanted.size()) == wanted
               ? 1
               : 0;
}

std::int64_t fb_text_char_count(const fb_string_t* text, const std::int64_t start,
                                const std::int64_t finish) {
    // A character's bytes after its first are 10xxxxxx, so the rest start one each.
    const std::string_view bytes = text_of(text).substr(static_cast<std::size_t>(start),
                                                        static_cast<std::size_t>(finish - start));
    return std::ranges::count_if(
        bytes, [](const char byte) { return (static_cast<unsigned char>(byte) & 0xC0U) != 0x80U; });
}

fb_string_t* fb_text_from_utf8(const fb_array_t* bytes, const std::int64_t start,
                               const std::int64_t count) {
    // Null unless every byte is part of a well-formed character. A U+FFFD that's written there
    // decodes to 3 bytes, unlike a byte that isn't UTF-8.
    const std::string_view text = bytes_in(bytes, start, count);
    for (std::size_t i = 0; i < text.size();) {
        const decoded_t decoded = decode_utf8(text, i);
        if (decoded.point == 0xFFFD && decoded.length == 1) {
            return nullptr;
        }

        i += decoded.length;
    }

    return new_string(text);
}

fb_string_t* fb_text_from_utf8_lossy(const fb_array_t* bytes, const std::int64_t limit) {
    return fb::runtime::lossy_string(bytes_in(bytes, 0, bytes->count),
                                     static_cast<std::size_t>(limit));
}

void fb_text_append(fb_array_t* into, const fb_string_t* text) {
    const std::string_view bytes = text_of(text);
    std::memcpy(fb::runtime::append(into, 1, static_cast<std::int64_t>(bytes.size())), bytes.data(),
                bytes.size());
}

fb_string_t* fb_text_join(const fb_array_t* parts, const fb_string_t* separator) {
    const auto* const* texts = static_cast<const fb_string_t* const*>(parts->data);
    const std::string_view between = text_of(separator);
    // Past the most a String holds, it's null before its bytes are asked for.
    std::size_t length = 0;
    for (std::int64_t i = 0; i < parts->count; ++i) {
        length += (i > 0 ? between.size() : 0) + text_of(texts[i]).size();
    }

    if (length > INT32_MAX) {
        return nullptr;
    }

    std::string joined;
    joined.reserve(length);
    for (std::int64_t i = 0; i < parts->count; ++i) {
        if (i > 0) {
            joined += between;
        }

        joined += text_of(texts[i]);
    }

    return new_string(joined);
}

fb_string_t* fb_text_base64_encode(const fb_array_t* bytes, const std::int32_t url_safe,
                                   const std::int32_t padding) {
    const std::string_view alphabet = base64_alphabet(url_safe != 0);
    const std::string_view from = bytes_in(bytes, 0, bytes->count);
    std::string text;
    text.reserve((from.size() + 2) / 3 * 4);
    for (std::size_t at = 0; at < from.size(); at += 3) {
        // Each 3 bytes are 4 characters, of 6 bits each; 1 or 2 left at the end are 2 or 3, then
        // the "=" that fill out the 4, when there's padding.
        const std::size_t left = from.size() - at;
        std::uint32_t group = static_cast<std::uint32_t>(static_cast<unsigned char>(from[at]))
                              << 16U;
        if (left > 1) {
            group |= static_cast<std::uint32_t>(static_cast<unsigned char>(from[at + 1])) << 8U;
        }

        if (left > 2) {
            group |= static_cast<unsigned char>(from[at + 2]);
        }

        const std::size_t characters = left > 2 ? 4 : left + 1;
        for (std::size_t i = 0; i < 4; ++i) {
            if (i < characters) {
                text += alphabet[(group >> (18 - (6 * i))) & 0x3FU];
            } else if (padding != 0) {
                text += '=';
            }
        }
    }

    return ascii_or_null(text);
}

std::int32_t fb_text_base64_decode(const fb_string_t* text, const std::int32_t url_safe,
                                   fb_array_t* into) {
    std::array<int, 256> values{};
    values.fill(-1);
    const std::string_view alphabet = base64_alphabet(url_safe != 0);
    for (std::size_t i = 0; i < alphabet.size(); ++i) {
        values.at(static_cast<unsigned char>(alphabet[i])) = static_cast<int>(i);
    }

    // The "=" at the end fill out its last group of 4, which can't have just 1 character.
    const std::string_view source = text_of(text);
    std::size_t count = source.size();
    while (count > 0 && source[count - 1] == '=') {
        --count;
    }

    const std::size_t padding = source.size() - count;
    if ((padding > 0 && (count % 4 == 0 || padding != 4 - (count % 4))) || count % 4 == 1) {
        return 0;
    }

    // Each character is 6 bits, the first's highest first, and the bits left at the end, fewer
    // than 8, aren't a byte.
    const std::int64_t had = into->count;
    auto* out =
        static_cast<char*>(fb::runtime::append(into, 1, static_cast<std::int64_t>(count * 6 / 8)));
    std::uint32_t buffer = 0;
    int held = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const int value = values.at(static_cast<unsigned char>(source[i]));
        if (value < 0) {
            into->count = had;
            return 0;
        }

        buffer = ((buffer << 6U) | static_cast<std::uint32_t>(value)) & 0xFFFFU;
        held += 6;
        if (held >= 8) {
            held -= 8;
            *out++ = static_cast<char>((buffer >> static_cast<unsigned>(held)) & 0xFFU);
        }
    }

    return 1;
}

fb_string_t* fb_text_hex_encode(const fb_array_t* bytes, const std::int32_t upper) {
    const std::string_view digits = upper != 0 ? "0123456789ABCDEF" : "0123456789abcdef";
    const std::string_view from = bytes_in(bytes, 0, bytes->count);
    std::string text;
    text.reserve(from.size() * 2);
    for (const char c : from) {
        const auto byte = static_cast<unsigned char>(c);
        text += digits[byte >> 4U];
        text += digits[byte & 0xFU];
    }

    return ascii_or_null(text);
}

std::int32_t fb_text_hex_decode(const fb_string_t* text, fb_array_t* into) {
    const std::string_view source = text_of(text);
    if (source.size() % 2 != 0) {
        return 0;
    }

    const std::int64_t had = into->count;
    auto* out = static_cast<char*>(
        fb::runtime::append(into, 1, static_cast<std::int64_t>(source.size() / 2)));
    for (std::size_t at = 0; at < source.size(); at += 2) {
        const int high = hex_value(source[at]);
        const int low = hex_value(source[at + 1]);
        if (high < 0 || low < 0) {
            into->count = had;
            return 0;
        }

        *out++ =
            static_cast<char>((static_cast<unsigned>(high) << 4U) | static_cast<unsigned>(low));
    }

    return 1;
}

fb_string_t* fb_text_repeat(const fb_string_t* text, const std::int64_t count) {
    // Nothing repeated is "", however many times.
    const std::string_view once = text_of(text);
    if (once.empty() || count <= 0) {
        return new_string({});
    }

    // A String past the most one holds panics before its bytes are asked for.
    if (static_cast<std::uint64_t>(count) > INT32_MAX / once.size()) {
        fb_panic("a String holds at most 2147483647 bytes", nullptr);
    }

    std::string repeated;
    repeated.reserve(once.size() * static_cast<std::size_t>(count));
    for (std::int64_t i = 0; i < count; ++i) {
        repeated += once;
    }

    return new_string(repeated);
}
}
