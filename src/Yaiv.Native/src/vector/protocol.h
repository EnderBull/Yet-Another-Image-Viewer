// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

namespace yaiv::native::document {
enum class Kind : unsigned { Ai, Pdf, Eps, Emf, Wmf, Preview };
constexpr unsigned MaxInput = 256u << 20, MaxPixels = 24u << 20, MaxEdge = 16384;
constexpr wchar_t Prefix[] = L"Local\\YaivVector-";
// Shared memory contains this header, file bytes padded to 4 bytes, then BGRA.
struct Job {
    Kind kind;
    unsigned length, capacity, page, maxWidth, maxHeight;
    double scale;
    float x, y, rw, rh;
    unsigned width, height, sourceWidth, sourceHeight, count;
    unsigned Offset() const { return sizeof(Job) + ((length + 3u) & ~3u); }
    unsigned Size() const { return Offset() + 4u * capacity; }
};
} // namespace yaiv::native::document
