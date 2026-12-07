// SPDX-License-Identifier: GPL-3.0-or-later
// Phase 5 (decision Q6): crash-safe file replacement for editor exports.
//
// The bytes go to a uniquely named temporary file in the destination folder,
// are flushed to disk (FlushFileBuffers / fsync) and the temporary file is
// then moved over the destination in one step:
//   Windows : MoveFileExW(MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)
//   POSIX   : rename(2) (atomic on the same file system)
// A failure at any point deletes the temporary file and leaves the
// destination untouched. Paths are UTF-8 (wide APIs on Windows).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace yaiv::native::edit {

enum class WriteStatus : std::int32_t {
    Ok = 0,
    InvalidArgument = 1,
    NotFound = 2,      // destination folder missing
    Exists = 3,        // destination exists and replaceExisting is false
    IoError = 4,
};

struct WriteResult {
    WriteStatus status = WriteStatus::IoError;
    std::string message;  // diagnostic (UTF-8)
};

WriteResult WriteFileAtomic(std::string_view utf8Path, const std::uint8_t* data, std::size_t size,
                            bool replaceExisting);

}  // namespace yaiv::native::edit
