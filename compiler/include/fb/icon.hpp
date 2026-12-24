#pragma once

#include <expected>
#include <string>
#include <string_view>

namespace fb {

/// The .ico file `ico` as a Windows resource file, a .res, which the linker puts in an executable:
/// each of its pictures, and the group that names them, the executable's first, which Explorer,
/// the taskbar, and a window without an icon of its own show. Fails when it isn't an .ico, saying
/// how after the file's name, like "isn't an .ico file".
[[nodiscard]] std::expected<std::string, std::string> icon_resources(std::string_view ico);

} // namespace fb
