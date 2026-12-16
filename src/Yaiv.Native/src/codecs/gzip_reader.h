// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "codec_common.h"

namespace yaiv::native::codecs {
FileBytes ReadGzip(std::string_view path, std::size_t limit, const core::CancellationToken& cancel,
                   bool headerOnly = false);
}
