#include "fb/runtime.hpp"

#include <catch2/catch_test_macros.hpp>
#include <cstdint>

// MinGW's thread_local reads go through __emutls_get_address, and from it winpthreads'
// pthread_getspecific, which takes a spin lock: the test binary is linked with
// --wrap=__emutls_get_address there, so the reads can be counted.

#ifdef __MINGW32__
namespace {

std::int64_t emutls_reads = 0;

/// An object with an object field, laid out the way compiled code lays it out, so letting go of
/// one lets go of the other while its fields are being released.
struct link_t {
    fb_object_t header;
    fb_object_t* next;
};

void release_link(fb_object_t* object) {
    fb_object_release(reinterpret_cast<link_t*>(object)->next);
}

void visit_link(const fb_object_t* object, const fb_visitor_t visitor, void* context) {
    visitor(context, reinterpret_cast<const link_t*>(object)->next, "next");
}

} // namespace

extern "C" void* __real___emutls_get_address(void* control);

extern "C" void* __wrap___emutls_get_address(void* control) {
    ++emutls_reads;
    return __real___emutls_get_address(control);
}
#endif

TEST_CASE("making and letting go of objects reads no thread_local through emutls", "[runtime]") {
#ifndef __MINGW32__
    SKIP("only MinGW's thread_local is emutls");
#else
    fb_class_t type{
        .name = "Link",
        .size = sizeof(link_t),
        .destroy = nullptr,
        .release = release_link,
        .visit = visit_link,
        .live = 0,
        .base = nullptr,
    };
    // A first object sets up what the thread needs once.
    fb_object_release(fb_object_new(&type));

    const std::int64_t before = emutls_reads;
    for (int i = 0; i < 1000; ++i) {
        auto* first = reinterpret_cast<link_t*>(fb_object_new(&type));
        auto* second = reinterpret_cast<link_t*>(fb_object_new(&type));
        first->next = &second->header;
        fb_object_retain(&first->header);
        fb_object_release(&first->header);
        fb_object_release(&first->header);
    }

    CHECK(type.live == 0);
    CHECK(emutls_reads - before == 0);
#endif
}
