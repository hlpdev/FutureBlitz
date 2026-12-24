#include "fb/icon.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <string>
#include <string_view>

namespace fb {

namespace {

/// An .ico's header, and its entry for each picture: the picture's sizes and colors in 8 bytes,
/// which a group's entry has too, then its bytes' count and place, 4 each.
constexpr std::size_t header_size = 6;
constexpr std::size_t entry_size = 16;
constexpr std::size_t entry_look = 8;

/// Windows' RT_ICON and RT_GROUP_ICON.
constexpr std::uint16_t icon_type = 3;
constexpr std::uint16_t group_type = 14;

/// The number at `at`, little-endian, in `size` bytes, which `bytes` has.
std::uint32_t number_at(const std::string_view bytes, const std::size_t at,
                        const std::size_t size) {
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < size; ++i) {
        value |= static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[at + i])) << (8 * i);
    }

    return value;
}

void put(std::string& out, const std::uint32_t value, const std::size_t size) {
    for (std::size_t i = 0; i < size; ++i) {
        out += static_cast<char>((value >> (8 * i)) & 0xFFU);
    }
}

/// Adds a resource to a .res file, by its type's number and its own, at a multiple of 4 bytes.
void put_resource(std::string& out, const std::uint16_t type, const std::uint16_t name,
                  const std::string_view data) {
    constexpr std::uint32_t resource_header = 32;
    constexpr std::uint32_t by_number = 0xFFFF;
    constexpr std::uint32_t movable_and_discardable = 0x1010;
    constexpr std::uint32_t us_english = 0x0409;
    put(out, static_cast<std::uint32_t>(data.size()), 4);
    put(out, resource_header, 4);
    put(out, by_number, 2);
    put(out, type, 2);
    put(out, by_number, 2);
    put(out, name, 2);
    put(out, 0, 4);
    put(out, type == 0 ? 0 : movable_and_discardable, 2);
    put(out, type == 0 ? 0 : us_english, 2);
    put(out, 0, 4);
    put(out, 0, 4);
    out += data;
    out.append((4 - (data.size() % 4)) % 4, '\0');
}

} // namespace

std::expected<std::string, std::string> icon_resources(const std::string_view ico) {
    // Two zeros, 1 for an icon rather than a cursor, and how many pictures it has.
    if (ico.size() < header_size || number_at(ico, 0, 2) != 0 || number_at(ico, 2, 2) != 1) {
        return std::unexpected("isn't an .ico file");
    }

    const std::size_t count = number_at(ico, 4, 2);
    if (count == 0) {
        return std::unexpected("has no pictures in it");
    }

    const std::size_t pictures = header_size + (count * entry_size);
    if (ico.size() < pictures) {
        return std::unexpected("is cut short");
    }

    // A .res starts with an empty resource, which tells it from a 16-bit one.
    std::string out;
    put_resource(out, 0, 0, {});
    std::string group(ico.substr(0, header_size));
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t entry = header_size + (i * entry_size);
        const std::size_t size = number_at(ico, entry + entry_look, 4);
        const std::size_t at = number_at(ico, entry + entry_look + 4, 4);
        if (size == 0 || at < pictures || at > ico.size() || size > ico.size() - at) {
            return std::unexpected(
                std::format("is cut short, or damaged: its picture {} isn't in it", i + 1));
        }

        // The group names each picture by its number, where the .ico has its place.
        const auto number = static_cast<std::uint16_t>(i + 1);
        put_resource(out, icon_type, number, ico.substr(at, size));
        group += ico.substr(entry, entry_look + 4);
        put(group, number, 2);
    }

    put_resource(out, group_type, 1, group);
    return out;
}

} // namespace fb
