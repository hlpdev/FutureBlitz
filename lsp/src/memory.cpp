#include "fb/lsp/memory.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <optional>
#include <system_error>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// After windows.h, which it needs.
#include <psapi.h>
#elifdef __APPLE__
#include <mach/mach.h>
#include <unistd.h>
#else
#include <cstdio>
#include <unistd.h>
#endif

namespace fb::lsp {

namespace {

constexpr std::uint64_t mebibyte = std::uint64_t{ 1024 } * 1024;
/// The least memory_limit() gives, so a machine of little memory can still check a big package.
constexpr std::uint64_t least_limit = std::uint64_t{ 8 } * 1024 * mebibyte;

} // namespace

std::optional<std::uint64_t> own_memory() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (GetProcessMemoryInfo(GetCurrentProcess(),
                             reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                             sizeof(counters)) == 0) {
        return std::nullopt;
    }

    return counters.PrivateUsage;
#elifdef __APPLE__
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) !=
        KERN_SUCCESS) {
        return std::nullopt;
    }

    return info.phys_footprint;
#else
    // Its second number is the pages resident.
    std::FILE* file = std::fopen("/proc/self/statm", "r");
    if (file == nullptr) {
        return std::nullopt;
    }

    unsigned long long size = 0;
    unsigned long long resident = 0;
    const int read = std::fscanf(file, "%llu %llu", &size, &resident);
    std::fclose(file);
    const long page = sysconf(_SC_PAGESIZE);
    if (read != 2 || page <= 0) {
        return std::nullopt;
    }

    return resident * static_cast<std::uint64_t>(page);
#endif
}

std::optional<std::uint64_t> physical_memory() {
#ifdef _WIN32
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status) == 0) {
        return std::nullopt;
    }

    return status.ullTotalPhys;
#else
    const long pages = sysconf(_SC_PHYS_PAGES);
    const long page = sysconf(_SC_PAGESIZE);
    if (pages <= 0 || page <= 0) {
        return std::nullopt;
    }

    return static_cast<std::uint64_t>(pages) * static_cast<std::uint64_t>(page);
#endif
}

std::uint64_t memory_limit(const char* const given) {
    if (given != nullptr) {
        std::uint64_t mebibytes = 0;
        const char* const end = given + std::strlen(given);
        if (const auto [at, error] = std::from_chars(given, end, mebibytes);
            error == std::errc{} && at == end && mebibytes > 0) {
            return mebibytes * mebibyte;
        }
    }

    return std::max(physical_memory().value_or(0) / 4, least_limit);
}

} // namespace fb::lsp
