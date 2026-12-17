#pragma once

#include <cstdint>

// The heap as every test of fb_runtime_tests sees it, through the operator new and delete that
// heap.cpp replaces: the bytes they hold, the most they've held, and how many blocks they've
// given.

namespace fb::test {

/// Starts measuring the most held, from what's held now, which it gives.
std::int64_t start();

/// The most bytes held since the last start().
std::int64_t most_held();

/// How many blocks operator new has given since the tests started.
std::int64_t allocations();

} // namespace fb::test
