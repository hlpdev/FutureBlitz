#pragma once

#include <cstdint>
#include <optional>

namespace fb::lsp {

/// The memory this process uses that's its own, in bytes: what Windows commits for it alone, its
/// private bytes, Linux's resident set, or macOS's footprint, as each system's task manager shows
/// it. nullopt where the system won't say.
[[nodiscard]] std::optional<std::uint64_t> own_memory();

/// The machine's physical memory, in bytes, or nullopt where the system won't say.
[[nodiscard]] std::optional<std::uint64_t> physical_memory();

/// The most of its own memory fb-lsp keeps before it ends, so one case that grows without end
/// can't take the whole machine: a quarter of its physical memory, 8 GiB at least, or with
/// `given`, FB_LSP_MEMORY_LIMIT's mebibytes, for the tests.
[[nodiscard]] std::uint64_t memory_limit(const char* given);

} // namespace fb::lsp
