// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5: platform text rasteriser for Text annotations.
//   Windows : DirectWrite layout + Direct2D grayscale anti-aliased rendering
//             into a WIC bitmap at the real output resolution ("Microsoft
//             YaHei UI" with DirectWrite's system font fallback, so Chinese,
//             Latin and symbols all render; multi-line text with '\n').
//   Others  : no rasteriser (text annotations are skipped), which keeps the
//             platform-neutral ABI unit tests independent of fonts.
#pragma once

#include "yaiv/core/edit_pipeline.h"

namespace yaiv::native::edit {

// Thread-safe; returns an empty function when text cannot be rendered.
core::TextRasterizer PlatformTextRasterizer();

}  // namespace yaiv::native::edit
