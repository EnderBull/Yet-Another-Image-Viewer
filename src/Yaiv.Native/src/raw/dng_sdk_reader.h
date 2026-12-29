// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>

// Only fixed-width fields, pointers and a C callback cross the compiler/CRT boundary.
// The reader owns 'owner' and the RGB16 samples until yaiv_dng_free is called.
struct YaivDngFrame {
    void* owner;
    const std::uint16_t* pixels;
    std::uint32_t width, height, fullWidth, fullHeight;
};
using YaivDngCancel = int (*)(void*);
using YaivDngRead = int (*)(void*, std::size_t, int, int, YaivDngCancel, void*, YaivDngFrame*);
using YaivDngFree = void (*)(void*);
