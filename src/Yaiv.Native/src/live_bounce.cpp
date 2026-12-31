// SPDX-License-Identifier: GPL-3.0-or-later
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <wrl/client.h>
#include <algorithm>
#include <vector>

namespace {
using Microsoft::WRL::ComPtr;
using Progress = int(__cdecl*)(int);
constexpr DWORD video = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
constexpr LONGLONG limit = 15 * 10000000LL;

void check(HRESULT hr) {
    if (FAILED(hr)) throw hr;
}

struct Frame {
    LONGLONG time;
    std::vector<BYTE> pixels;
};

// Keep packed NV12, never decoder-owned samples (the decoder has a limited pool).
void encode(const wchar_t* path, const wchar_t* result, Progress progress) {
    ComPtr<IMFSourceReader> reader;
    auto open = [&](bool resize) {
        ComPtr<IMFAttributes> options;
        check(MFCreateAttributes(&options, 1));
        check(options->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, resize));
        check(MFCreateSourceReaderFromURL(path, options.Get(), reader.ReleaseAndGetAddressOf()));
        check(reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE));
        check(reader->SetStreamSelection(video, TRUE));
    };
    open(false);
    ComPtr<IMFMediaType> input;
    check(reader->GetNativeMediaType(video, 0, &input));
    UINT32 w, h, num, den;
    check(MFGetAttributeSize(input.Get(), MF_MT_FRAME_SIZE, &w, &h));
    if (!w || !h || w > 8192 || h > 8192) throw E_INVALIDARG;
    if (FAILED(MFGetAttributeRatio(input.Get(), MF_MT_FRAME_RATE, &num, &den)) ||
        !den || num < den || num > 240ull * den) { num = 30; den = 1; }
    const UINT32 rotation = MFGetAttributeUINT32(input.Get(), MF_MT_VIDEO_ROTATION, 0);
    const auto bitrate = std::clamp(MFGetAttributeUINT32(input.Get(), MF_MT_AVG_BITRATE, 0),
                                    12000000u, 48000000u);
    const double scale = (std::min)(1., 1920. / (std::max)(w, h));
    w = static_cast<UINT32>(w * scale + 0.5) & ~1u;
    h = static_cast<UINT32>(h * scale + 0.5) & ~1u;
    if (!w || !h) throw E_INVALIDARG;
    auto type = [&](const GUID& subtype) {
        ComPtr<IMFMediaType> t;
        check(MFCreateMediaType(&t));
        check(t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
        check(t->SetGUID(MF_MT_SUBTYPE, subtype));
        check(MFSetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, w, h));
        check(MFSetAttributeRatio(t.Get(), MF_MT_FRAME_RATE, num, den));
        check(MFSetAttributeRatio(t.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
        check(t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
        return t;
    };
    auto raw = type(MFVideoFormat_NV12);
    ComPtr<IMFMediaType> decoded;
    check(MFCreateMediaType(&decoded));
    check(decoded->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
    check(decoded->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12));
    // Avoid frame-rate conversion on variable-rate phone recordings.
    // Only engage Windows scaling when the source exceeds the preview limit.
    if (scale < 1.) open(true);
    check(reader->SetCurrentMediaType(video, nullptr, scale < 1. ? raw.Get() : decoded.Get()));
    UINT32 width = w, height = h;
    std::vector<BYTE> padded;
    DWORD bytes = w * h * 3 / 2;
    UINT32 left = 0, top = 0;
    ULONGLONG budget = 512ull * 1024 * 1024;
    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    if (GlobalMemoryStatusEx(&mem)) budget = (std::min)(budget, mem.ullAvailPhys / 3);
    std::vector<Frame> frames;
    for (size_t reads = 0; ; ++reads) {
        if (reads >= 2048) throw MF_E_INVALID_FILE_FORMAT;
        if (!progress(static_cast<int>((std::min)(frames.size(), size_t{40})))) throw E_ABORT;
        DWORD flags = 0;
        LONGLONG time = 0;
        ComPtr<IMFSample> sample;
        check(reader->ReadSample(video, 0, nullptr, &flags, &time, &sample));
        if (flags & MF_SOURCE_READERF_ERROR) throw E_FAIL;
        if (frames.empty() || (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED)) {
            ComPtr<IMFMediaType> current;
            check(reader->GetCurrentMediaType(video, &current));
            GUID format;
            check(current->GetGUID(MF_MT_SUBTYPE, &format));
            check(MFGetAttributeSize(current.Get(), MF_MT_FRAME_SIZE, &width, &height));
            // HEVC can expose the aligned coded size in the track header and
            // a smaller visible aperture only after decoding the first sample.
            if (frames.empty() && sample) {
                for (const GUID& key : {MF_MT_VIDEO_NOMINAL_RANGE, MF_MT_YUV_MATRIX,
                                        MF_MT_VIDEO_PRIMARIES, MF_MT_TRANSFER_FUNCTION}) {
                    UINT32 value;
                    if (SUCCEEDED(current->GetUINT32(key, &value)) || SUCCEEDED(input->GetUINT32(key, &value)))
                        check(raw->SetUINT32(key, value));
                }
                MFVideoArea area{};
                for (const GUID& key : {MF_MT_MINIMUM_DISPLAY_APERTURE, MF_MT_GEOMETRIC_APERTURE}) {
                    if (FAILED(current->GetBlob(key, reinterpret_cast<BYTE*>(&area), sizeof(area), nullptr)))
                        continue;
                    if (area.OffsetX.value < 0 || area.OffsetY.value < 0 ||
                        area.Area.cx < 2 || area.Area.cy < 2 ||
                        area.Area.cx > static_cast<LONG>(w) || area.Area.cy > static_cast<LONG>(h)) continue;
                    w = static_cast<UINT32>(area.Area.cx) & ~1u;
                    h = static_cast<UINT32>(area.Area.cy) & ~1u;
                    left = static_cast<UINT32>(area.OffsetX.value) & ~1u;
                    top = static_cast<UINT32>(area.OffsetY.value) & ~1u;
                    bytes = w * h * 3 / 2;
                    check(MFSetAttributeSize(raw.Get(), MF_MT_FRAME_SIZE, w, h));
                    break;
                }
            }
            if (format != MFVideoFormat_NV12 || width < w + left || height < h + top ||
                width > w + 128 || height > h + 128 || (width | height) % 2)
                throw MF_E_INVALIDMEDIATYPE;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        if (!sample) continue;
        if (time < -limit || time > limit || frames.size() >= 600 ||
            (frames.size() + 1) * bytes > budget) throw E_INVALIDARG;
        if (!frames.empty() && time <= frames.back().time) throw MF_E_INVALID_TIMESTAMP;
        ComPtr<IMFMediaBuffer> buffer;
        check(sample->ConvertToContiguousBuffer(&buffer));
        Frame f{time, std::vector<BYTE>(bytes)};
        const DWORD packed = width * height * 3 / 2;
        if (packed != bytes) padded.resize(packed);
        BYTE* dest = packed == bytes ? f.pixels.data() : padded.data();
        ComPtr<IMF2DBuffer> plane;
        DWORD length;
        if (SUCCEEDED(buffer.As(&plane))) {
            check(plane->GetContiguousLength(&length));
            if (length != packed) throw MF_E_INVALIDMEDIATYPE;
            check(plane->ContiguousCopyTo(dest, packed));
        } else {
            BYTE* data;
            check(buffer->Lock(&data, nullptr, &length));
            if (length == packed) memcpy(dest, data, packed);
            check(buffer->Unlock());
            if (length != packed) throw MF_E_INVALIDMEDIATYPE;
        }
        if (packed != bytes) {
            // Decoder alignment can add rows before the interleaved chroma plane.
            for (UINT32 row = 0; row < h + h / 2; ++row) {
                const auto src = row < h ? row + top : height + top / 2 + row - h;
                memcpy(f.pixels.data() + row * w, dest + src * width + left, w);
            }
        }
        frames.push_back(std::move(f));
    }
    reader.Reset();
    if (frames.size() < 2 || frames.back().time - frames.front().time > limit) throw E_INVALIDARG;
    ComPtr<IMFSinkWriter> writer;
    check(MFCreateSinkWriterFromURL(result, nullptr, nullptr, &writer));
    auto output = type(MFVideoFormat_H264);
    for (const GUID& key : {MF_MT_VIDEO_NOMINAL_RANGE, MF_MT_YUV_MATRIX,
                            MF_MT_VIDEO_PRIMARIES, MF_MT_TRANSFER_FUNCTION}) {
        UINT32 value;
        if (SUCCEEDED(raw->GetUINT32(key, &value))) check(output->SetUINT32(key, value));
    }
    check(output->SetUINT32(MF_MT_AVG_BITRATE, bitrate));
    check(output->SetUINT32(MF_MT_VIDEO_ROTATION, rotation));
    DWORD stream;
    check(writer->AddStream(output.Get(), &stream));
    check(writer->SetInputMediaType(stream, raw.Get(), nullptr));
    check(writer->BeginWriting());
    // Walk each source interval twice, in opposite directions. Neither endpoint
    // is duplicated when the player wraps. Preserve variable-rate timestamps.
    const size_t count = 2 * (frames.size() - 1);
    auto index = [count](size_t i) { return (std::min)(i, count - i); };
    LONGLONG pts = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!progress(40 + static_cast<int>(59 * i / count))) throw E_ABORT;
        const auto& frame = frames[index(i)];
        const auto duration = std::abs(frames[index(i + 1)].time - frame.time);
        ComPtr<IMFMediaBuffer> buffer;
        check(MFCreateMemoryBuffer(bytes, &buffer));
        BYTE* data;
        check(buffer->Lock(&data, nullptr, nullptr));
        memcpy(data, frame.pixels.data(), bytes);
        check(buffer->Unlock());
        check(buffer->SetCurrentLength(bytes));
        ComPtr<IMFSample> sample;
        check(MFCreateSample(&sample));
        check(sample->AddBuffer(buffer.Get()));
        check(sample->SetSampleTime(pts));
        check(sample->SetSampleDuration(duration));
        check(writer->WriteSample(stream, sample.Get()));
        pts += duration;
    }
    check(writer->Finalize());
}
} // namespace

extern "C" __declspec(dllexport) HRESULT __cdecl yaiv_live_bounce(
    const wchar_t* path, const wchar_t* result, int(__cdecl* progress)(int)) noexcept {
    if (!path || !result || !progress) return E_INVALIDARG;
    const auto init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(init)) return init;
    HRESULT hr = MFStartup(MF_VERSION);
    if (SUCCEEDED(hr)) {
        try { encode(path, result, progress); }
        catch (HRESULT reason) { hr = reason; }
        catch (...) { hr = E_FAIL; }
        MFShutdown();
    }
    CoUninitialize();
    return hr;
}

// Read the existing silent bounce track without decoding or transcoding it.
// The MP4 source supplies H.264 access units in decoder order.
extern "C" __declspec(dllexport) HRESULT __cdecl yaiv_live_packets(const wchar_t* path,
    int(__cdecl* configure)(UINT32, UINT32, UINT32, UINT32),
    int(__cdecl* attribute)(const GUID*, UINT32),
    int(__cdecl* emit)(const BYTE*, DWORD, LONGLONG, LONGLONG, LONGLONG, DWORD)) noexcept {
    if (!path || !configure || !attribute || !emit) return E_INVALIDARG;
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) return hr;
    hr = MFStartup(MF_VERSION);
    if (SUCCEEDED(hr)) {
        try {
            ComPtr<IMFSourceReader> reader;
            check(MFCreateSourceReaderFromURL(path, nullptr, &reader));
            ComPtr<IMFMediaType> type;
            check(reader->GetNativeMediaType(video, 0, &type));
            GUID format;
            check(type->GetGUID(MF_MT_SUBTYPE, &format));
            if (format != MFVideoFormat_H264) throw MF_E_INVALIDMEDIATYPE;
            UINT32 w,h,n,d;
            check(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &w, &h));
            check(MFGetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, &n, &d));
            if (!w || !h || w > 1920 || h > 1920 || !n || !d) throw MF_E_INVALIDMEDIATYPE;
            if (!configure(w, h, n, d)) throw E_ABORT;
            for (const GUID& key : {MF_MT_VIDEO_ROTATION, MF_MT_VIDEO_NOMINAL_RANGE,
                                    MF_MT_YUV_MATRIX, MF_MT_VIDEO_PRIMARIES, MF_MT_TRANSFER_FUNCTION,
                                    MF_MT_AVG_BITRATE}) {
                UINT32 value;
                if (SUCCEEDED(type->GetUINT32(key, &value)) && !attribute(&key, value)) throw E_ABORT;
            }
            size_t total = 0;
            for (int i = 0; ; ++i) {
                if (i >= 1200) throw E_INVALIDARG;
                ComPtr<IMFSample> sample;
                DWORD flags;
                LONGLONG pts, duration;
                check(reader->ReadSample(video, 0, nullptr, &flags, &pts, &sample));
                if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
                if (!sample || (flags & ~static_cast<DWORD>(MF_SOURCE_READERF_NEWSTREAM)) || pts < 0 || pts > limit * 2) throw E_INVALIDARG;
                check(sample->GetSampleDuration(&duration));
                const auto dts = static_cast<LONGLONG>(MFGetAttributeUINT64(sample.Get(), MFSampleExtension_DecodeTimestamp, pts));
                ComPtr<IMFMediaBuffer> buffer;
                check(sample->ConvertToContiguousBuffer(&buffer));
                DWORD size;
                BYTE* data;
                check(buffer->Lock(&data, nullptr, &size));
                total += size;
                bool ok = size && total <= 128 * 1024 * 1024 && emit(data, size, pts, dts, duration,
                    MFGetAttributeUINT32(sample.Get(), MFSampleExtension_CleanPoint, 0));
                check(buffer->Unlock());
                if (!ok) throw E_ABORT;
            }
        } catch (HRESULT reason) { hr = reason; }
        catch (...) { hr = E_FAIL; }
        MFShutdown();
    }
    CoUninitialize();
    return hr;
}
