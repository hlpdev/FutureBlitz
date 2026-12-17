#pragma once

#include "fb/runtime.hpp"

#include <cstdint>

// std.data's functions in the runtime, for its formats' readers and writers, which work on a
// text's UTF-8 bytes, and JSON's tokens, read one at a time from text, as RFC 8259 has them, with
// the text JSON writes for a String and a Double. Arrays and Strings are only borrowed. std.data
// checks that `start` and `finish` are in the array, with `start` not past `finish`.
//
// A token is 0 at the end, 1 an object's start and 2 its end, 3 an array's start and 4 its end, 5
// a key, 6 a string, 7 an integer that fits an Int64, 8 one past an Int64 that fits a UInt64, 9
// any other number, as a Double, 10 true, 11 false, and 12 null; or, when the text isn't JSON,
// -1 for what can't be there, -2 for text that ends too soon, and -3 for a number past a
// Double's range, or arrays and objects nested past `depth`.

extern "C" {

/// A new String of the bytes from `start` up to `finish` of `bytes`, a UInt8[], with U+FFFD for
/// each byte that doesn't start well-formed UTF-8, as the runtime reads text from outside the
/// program.
fb_string_t* fb_data_text(const fb_array_t* bytes, std::int64_t start, std::int64_t finish);
/// The Double that the bytes from `start` up to `finish` of `bytes` write, the nearest one, in
/// `value`, and 1; or 0 when they aren't all a decimal number: an optional '-', digits with an
/// optional '.' and digits after, and an optional exponent, or "inf" or "nan". A number past
/// the largest Double is infinite, and one below the smallest is 0.
std::int32_t fb_data_float(const fb_array_t* bytes, std::int64_t start, std::int64_t finish,
                           double* value);

/// A reader of `text`'s JSON, or of `bytes`', which must be UTF-8, after a byte order mark if
/// there's one, that fb_json_reader_free lets go of. It reads arrays and objects nested at most
/// `depth` deep.
void* fb_json_reader_new(const fb_string_t* text, std::int64_t depth);
void* fb_json_reader_bytes(const fb_array_t* bytes, std::int64_t depth);
void fb_json_reader_free(void* reader);
/// The next token, and the same one again at the end, or after the text turned out not to be
/// JSON.
std::int32_t fb_json_next(void* reader);
/// The token's text, a key's or a string's, its integer or Double, and how many arrays and
/// objects hold it.
fb_string_t* fb_json_text(void* reader);
std::int64_t fb_json_int(void* reader);
std::uint64_t fb_json_uint(void* reader);
double fb_json_double(void* reader);
std::int64_t fb_json_depth(void* reader);
/// Where the token starts, or what isn't JSON is, from 1, its column in code points, and what's
/// wrong there.
std::int64_t fb_json_line(void* reader);
std::int64_t fb_json_column(void* reader);
fb_string_t* fb_json_error(void* reader);

/// Adds `text` as a JSON string to `into`, a UInt8[]: in quotes, with `"`, `\`, and each control
/// character escaped.
void fb_json_append_quoted(fb_array_t* into, const fb_string_t* text);
/// Adds an integer's digits to `into`, a UInt8[].
void fb_json_append_int(fb_array_t* into, std::int64_t value);
void fb_json_append_uint(fb_array_t* into, std::uint64_t value);
/// Adds `value` as JSON's shortest text that reads back as it to `into`, a UInt8[], with ".0"
/// after one that would read as an integer, and gives 1; or gives 0 and adds nothing for NaN or
/// an infinity, which JSON doesn't have.
std::int32_t fb_json_append_double(fb_array_t* into, double value);
}
