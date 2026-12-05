// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "yaiv/core/decoder_registry.h"

namespace yaiv::native {

// Registers the decoders available on this platform.
//   Windows DLL : WIC decoder (platform_decoders_win.cpp)
//   Unit tests  : fake decoders supplied by the test executable
void RegisterPlatformDecoders(core::DecoderRegistry& registry);

// Process-wide registry, lazily built on first use (thread-safe, read-only after).
const core::DecoderRegistry& Registry();

}  // namespace yaiv::native
