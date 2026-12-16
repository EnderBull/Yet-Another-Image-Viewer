// SPDX-License-Identifier: GPL-3.0-or-later
#include "gzip_reader.h"

#include <algorithm>
#include <fstream>
#include "yaiv/core/utf8.h"
#if defined(YAIV_HAVE_GZIP)
#include <zlib.h>
#endif

namespace yaiv::native::codecs {

FileBytes ReadGzip(std::string_view path, std::size_t limit, const core::CancellationToken& cancel,
                   bool headerOnly) {
#if defined(YAIV_HAVE_GZIP)
    using core::DecodeStatus;
    std::ifstream input(core::PathFromUtf8(path), std::ios::binary);
    if (!input) return {DecodeStatus::NotFound, {}};
    z_stream stream{};
    if (inflateInit2(&stream, MAX_WBITS + 16) != Z_OK) return {DecodeStatus::OutOfMemory, {}};
    struct End {
        z_stream* s;
        ~End() { inflateEnd(s); }
    } end{&stream};

    // Ignore untrusted ISIZE. Bound both the compressed input and the inflated
    // output, and check the gzip trailer before handing pixels to the decoder.
    std::vector<std::uint8_t> chunk(65536), out;
    std::size_t consumed = 0;
    for (;;) {
        if (cancel.IsCancelled()) return {DecodeStatus::Cancelled, {}};
        if (!stream.avail_in) {
            input.read(reinterpret_cast<char*>(chunk.data()), chunk.size());
            if (!input.gcount()) return {DecodeStatus::Corrupt, {}};
            stream.next_in = chunk.data();
            stream.avail_in = static_cast<uInt>(input.gcount());
            consumed += stream.avail_in;
            if (consumed > limit + (1u << 20)) return {DecodeStatus::OutOfMemory, {}};
        }
        const auto start = out.size();
        out.resize(std::min(limit + 1, start + (256u << 10)));
        stream.next_out = out.data() + start;
        stream.avail_out = static_cast<uInt>(out.size() - start);
        const int status = inflate(&stream, Z_NO_FLUSH);
        out.resize(out.size() - stream.avail_out);
        if (status != Z_OK && status != Z_STREAM_END) return {DecodeStatus::Corrupt, {}};
        if (headerOnly && out.size() >= limit) {
            out.resize(limit);
            break;
        }
        if (out.size() > limit) return {DecodeStatus::OutOfMemory, {}};
        if (status == Z_STREAM_END) {
            if (stream.avail_in || input.peek() != std::char_traits<char>::eof())
                return {DecodeStatus::Corrupt, {}};
            break;
        }
    }
    return {DecodeStatus::Ok, std::move(out)};
#else
    return {core::DecodeStatus::Unsupported, {}};
#endif
}

}  // namespace yaiv::native::codecs
