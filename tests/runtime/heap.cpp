#include "heap.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>

#ifdef __APPLE__
#include <malloc/malloc.h>
#else
#include <malloc.h>
#endif

// Every test's operator new and delete count what they hold and how many blocks they give.

namespace {

/// The bytes operator new holds, and the most it's held since the last start().
std::atomic<std::int64_t> held{ 0 };
std::atomic<std::int64_t> most{ 0 };
/// How many blocks it's given.
std::atomic<std::int64_t> given{ 0 };

/// A block's size, as malloc has it. A block of the C++ library's, which on some targets has
/// an operator new of its own, is counted by the same, so either frees what the other gave.
std::size_t size_of(void* block) {
#ifdef _WIN32
    return _msize(block);
#elifdef __APPLE__
    return malloc_size(block);
#else
    return malloc_usable_size(block);
#endif
}

} // namespace

std::int64_t fb::test::start() {
    const std::int64_t now = held.load();
    most.store(now);
    return now;
}

std::int64_t fb::test::most_held() {
    return most.load();
}

std::int64_t fb::test::allocations() {
    return given.load();
}

void* operator new(const std::size_t size) {
    void* block = std::malloc(size == 0 ? 1 : size);
    if (block == nullptr) {
        throw std::bad_alloc();
    }

    ++given;
    const std::int64_t now = held += static_cast<std::int64_t>(size_of(block));
    std::int64_t before = most.load();
    while (now > before && !most.compare_exchange_weak(before, now)) {}
    return block;
}

// NOLINTNEXTLINE(readability-inconsistent-declaration-parameter-name)
void operator delete(void* pointer) noexcept {
    if (pointer == nullptr) {
        return;
    }

    held -= static_cast<std::int64_t>(size_of(pointer));
    std::free(pointer);
}

// NOLINTNEXTLINE(readability-inconsistent-declaration-parameter-name)
void operator delete(void* pointer, std::size_t /*size*/) noexcept {
    operator delete(pointer);
}
