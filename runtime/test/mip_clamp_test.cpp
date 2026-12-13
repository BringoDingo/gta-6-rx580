// View clamping for a texture filled from a mip on (leonida::gfx10::clamp_view_to_filled, view_starts_above).
#include "../src/gfx10_descriptors.h"

#include <cstdio>

namespace g = leonida::gfx10;

static int failures = 0;
#define CHECK(c)                                                     \
    do {                                                             \
        if (!(c)) {                                                  \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #c);      \
            ++failures;                                              \
        }                                                            \
    } while (0)

static g::Image view(std::uint32_t first, std::uint32_t count, std::uint32_t resource_mips, std::uint32_t drop = 0) {
    g::Image image;
    image.first_mip = first;
    image.mip_count = count;
    image.resource_mips = resource_mips;
    image.mip_drop = drop;
    return image;
}

int main() {
    // Filled from mip 3 of 10: a view of mips 0..9 samples 3..9; one of 1..2 keeps mip 3; one of 5..6 is untouched.
    {
        g::Image v = view(0, 10, 10);
        CHECK(g::view_starts_above(v, 3));
        CHECK(g::clamp_view_to_filled(v, 3));
        CHECK(v.first_mip == 3 && v.mip_count == 7);
        CHECK(!g::view_starts_above(v, 3));  // the clamped view no longer waits: the rebind cannot loop
    }
    {
        g::Image v = view(1, 2, 10);
        CHECK(g::clamp_view_to_filled(v, 3));
        CHECK(v.first_mip == 3 && v.mip_count == 1);
    }
    {
        g::Image v = view(5, 2, 10);
        CHECK(!g::view_starts_above(v, 3));
    }
    // Nothing filled yet: no clamp.
    {
        g::Image v = view(0, 10, 10);
        CHECK(!g::clamp_view_to_filled(v, UINT32_MAX));
        CHECK(v.first_mip == 0 && v.mip_count == 10);
    }
    // The image left its top level out (mip_drop 1): the image's level 0 is the title's level 1. Filled from the
    // title's level 3, a view of image levels 0..8 starts at image level 2.
    {
        g::Image v = view(0, 9, 9, 1);
        CHECK(g::view_starts_above(v, 3));
        CHECK(g::clamp_view_to_filled(v, 3));
        CHECK(v.first_mip == 2 && v.mip_count == 7);
        CHECK(!g::view_starts_above(v, 3));
        // Filled from the title's level 1 is the image's level 0: nothing waits.
        g::Image w = view(0, 9, 9, 1);
        CHECK(!g::view_starts_above(w, 1));
    }
    // A filled mip the image does not have: no clamp (the view stays on the fallback).
    {
        g::Image v = view(0, 4, 4);
        CHECK(!g::clamp_view_to_filled(v, 6));
        CHECK(v.first_mip == 0);
    }
    // Upgrade: filled from 3 first, then from 1: the view clamps again, closer to the real thing, and at 0 it is whole.
    {
        const g::Image original = view(0, 10, 10);
        g::Image a = original;
        CHECK(g::clamp_view_to_filled(a, 3) && a.first_mip == 3);
        g::Image b = original;
        CHECK(g::clamp_view_to_filled(b, 1) && b.first_mip == 1 && b.mip_count == 9);
        CHECK(!g::view_starts_above(original, 0));
    }
    if (failures) return 1;
    std::puts("mip_clamp: ok");
    return 0;
}
