// SPDX-License-Identifier: GPL-3.0-or-later
// yaiv_anim_* (ABI v3): animated GIF, WebP, APNG and AVIF playback. The
// frames come from the registered decoders (WIC on Windows, fakes in tests),
// compositing and timing are Yaiv.Core (GifCompositor / AnimationPlayer).
#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <vector>

#include "abi_types.h"
#include "animation_stream.h"
#include "platform_decoders.h"
#include "yaiv/core/animation.h"
#include "yaiv/core/extension_filter.h"
#include "yaiv_native.h"

static_assert(sizeof(yaiv_anim_info) == 40, "yaiv_anim_info layout is mirrored in C#");
static_assert(sizeof(yaiv_anim_state) == 32, "yaiv_anim_state layout is mirrored in C#");

struct yaiv_anim {
    mutable std::mutex mutex;
    std::unique_ptr<yaiv::core::AnimationData> data;  // stable address for the compositor
    std::unique_ptr<yaiv::core::GifCompositor> compositor;
    yaiv::core::AnimationPlayer player;
    std::unique_ptr<yaiv::native::AnimationStream> stream;
};

namespace {

using yaiv::core::AnimationPlayer;
using yaiv::core::DecodeStatus;

constexpr std::uint64_t kDefaultMaxRawBytes = 1ull << 30;

void FillState(const AnimationPlayer& p, yaiv_anim_state& s) noexcept {
    s.frame_index = static_cast<int32_t>(p.CurrentFrame());
    s.playing = p.Playing() ? 1 : 0;
    s.finished = p.Finished() ? 1 : 0;
    s.completed_plays = p.CompletedPlays();
    s.frame_delay_ms = p.FrameDelay(p.CurrentFrame());
    s.elapsed_in_frame_ms = p.ElapsedInFrameMs();
}

}  // namespace

extern "C" {

yaiv_status YAIV_CALL yaiv_anim_open(const char* utf8Path, uint64_t maxRawBytes, int32_t* cancelFlag,
                                     yaiv_anim** outAnim) {
    if (outAnim == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    *outAnim = nullptr;
    if (utf8Path == nullptr || *utf8Path == '\0') {
        return YAIV_E_INVALID_ARG;
    }
    try {
        yaiv::core::AnimationRequest request;
        request.maxRawBytes = maxRawBytes != 0 ? maxRawBytes : kDefaultMaxRawBytes;
        request.cancel = yaiv::core::CancellationToken(cancelFlag);
        yaiv::core::AnimationDecodeResult result = yaiv::native::Registry().DecodeAnimation(utf8Path, request);
        if (result.status != DecodeStatus::Ok) {
            return yaiv::native::abi::FromDecodeStatus(result.status);
        }
        if (result.animation.frames.size() < 2 || result.animation.canvasWidth == 0 ||
            result.animation.canvasHeight == 0) {
            return YAIV_E_UNSUPPORTED;  // a single frame is a still image
        }
        auto anim = std::make_unique<yaiv_anim>();
        anim->data = std::make_unique<yaiv::core::AnimationData>(std::move(result.animation));
        anim->compositor = std::make_unique<yaiv::core::GifCompositor>(*anim->data);
        if (!anim->compositor->Valid()) {
            return YAIV_E_OUT_OF_MEMORY;
        }
        std::vector<std::uint32_t> delays;
        delays.reserve(anim->data->frames.size());
        for (const auto& f : anim->data->frames) {
            delays.push_back(f.delayMs);
        }
        anim->player = AnimationPlayer(std::move(delays), anim->data->totalPlays);
        *outAnim = anim.release();
        return YAIV_OK;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

void YAIV_CALL yaiv_anim_destroy(yaiv_anim* anim) {
    delete anim;
}

yaiv_status YAIV_CALL yaiv_anim_open_buffered(const char* utf8Path, int32_t* cancelFlag, yaiv_anim** outAnim) {
    if (outAnim == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    *outAnim = nullptr;
    if (utf8Path == nullptr || *utf8Path == '\0') {
        return YAIV_E_INVALID_ARG;
    }
    try {
        const auto ext = yaiv::core::ExtractExtension(utf8Path);
        const yaiv::core::CancellationToken cancel(cancelFlag);
        yaiv::native::AnimationSourceResult result{DecodeStatus::Unsupported, nullptr};
#if defined(YAIV_HAVE_LIBPNG)
        if (ext == "png" || ext == "apng") {
            result = yaiv::native::OpenPngAnimation(utf8Path, cancel);
        }
#endif
#if defined(YAIV_HAVE_LIBAVIF)
        if (ext == "avif") {
            result = yaiv::native::OpenAvifAnimation(utf8Path, cancel);
        }
#endif
        if (result.status == DecodeStatus::Unsupported) {
            return yaiv_anim_open(utf8Path, 0, cancelFlag, outAnim);
        }
        if (result.status != DecodeStatus::Ok) {
            return yaiv::native::abi::FromDecodeStatus(result.status);
        }
        auto anim = std::make_unique<yaiv_anim>();
        anim->stream = std::make_unique<yaiv::native::AnimationStream>(std::move(result.source));
        const auto status = anim->stream->Start(cancel);
        if (status != DecodeStatus::Ok) {
            return yaiv::native::abi::FromDecodeStatus(status);
        }
        *outAnim = anim.release();
        return YAIV_OK;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

int32_t YAIV_CALL yaiv_anim_cancel_background(yaiv_anim* anim) {
    if (anim == nullptr || !anim->stream) {
        return 0;
    }
    anim->stream->Cancel();
    return 1;
}

int32_t YAIV_CALL yaiv_anim_has_pending_frame(const yaiv_anim* anim) {
    return anim != nullptr && anim->stream && anim->stream->Pending() ? 1 : 0;
}

yaiv_status YAIV_CALL yaiv_anim_get_info(const yaiv_anim* anim, yaiv_anim_info* outInfo) {
    if (anim == nullptr || outInfo == nullptr || outInfo->struct_size < sizeof(yaiv_anim_info)) {
        return YAIV_E_INVALID_ARG;
    }
    if (anim->stream) {
        yaiv_anim_info info{};
        info.struct_size = sizeof(info);
        anim->stream->GetInfo(info);
        *outInfo = info;
        return YAIV_OK;
    }
    std::lock_guard lock(anim->mutex);
    const auto& d = *anim->data;
    yaiv_anim_info info{};
    info.struct_size = sizeof(yaiv_anim_info);
    info.canvas_width = d.canvasWidth;
    info.canvas_height = d.canvasHeight;
    info.frame_count = static_cast<uint32_t>(d.frames.size());
    info.total_plays = d.totalPlays;
    info.flags = static_cast<uint32_t>(YAIV_IMAGE_ANIMATED) | (d.hasAlpha ? static_cast<uint32_t>(YAIV_IMAGE_HAS_ALPHA) : 0u);
    for (std::size_t i = 0; i < d.frames.size(); ++i) {
        info.total_duration_ms += anim->player.FrameDelay(i);
    }
    info.raw_bytes = d.RawBytes();
    *outInfo = info;
    return YAIV_OK;
}

yaiv_status YAIV_CALL yaiv_anim_get_state(const yaiv_anim* anim, yaiv_anim_state* outState) {
    if (anim == nullptr || outState == nullptr || outState->struct_size < sizeof(yaiv_anim_state)) {
        return YAIV_E_INVALID_ARG;
    }
    if (anim->stream) {
        yaiv_anim_state state{};
        state.struct_size = sizeof(state);
        anim->stream->GetState(state);
        *outState = state;
        return YAIV_OK;
    }
    std::lock_guard lock(anim->mutex);
    yaiv_anim_state s{};
    s.struct_size = sizeof(yaiv_anim_state);
    FillState(anim->player, s);
    *outState = s;
    return YAIV_OK;
}

yaiv_status YAIV_CALL yaiv_anim_tick(yaiv_anim* anim, double elapsedMs, int32_t* outChanged) {
    if (outChanged != nullptr) {
        *outChanged = 0;
    }
    if (anim == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    if (anim->stream) {
        bool changed = false;
        const auto status = anim->stream->Tick(elapsedMs, changed);
        if (outChanged != nullptr) {
            *outChanged = changed ? 1 : 0;
        }
        return yaiv::native::abi::FromDecodeStatus(status);
    }
    std::lock_guard lock(anim->mutex);
    const bool changed = anim->player.Advance(elapsedMs);
    if (outChanged != nullptr) {
        *outChanged = changed ? 1 : 0;
    }
    return YAIV_OK;
}

yaiv_status YAIV_CALL yaiv_anim_set_playing(yaiv_anim* anim, int32_t playing) {
    if (anim == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    if (anim->stream) {
        anim->stream->SetPlaying(playing != 0);
        return YAIV_OK;
    }
    std::lock_guard lock(anim->mutex);
    if (playing != 0) {
        anim->player.Play();
    } else {
        anim->player.Pause();
    }
    return YAIV_OK;
}

yaiv_status YAIV_CALL yaiv_anim_toggle_playing(yaiv_anim* anim) {
    if (anim == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    if (anim->stream) {
        anim->stream->TogglePlaying();
        return YAIV_OK;
    }
    std::lock_guard lock(anim->mutex);
    anim->player.TogglePlay();
    return YAIV_OK;
}

yaiv_status YAIV_CALL yaiv_anim_step(yaiv_anim* anim, int32_t delta) {
    if (anim == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    if (anim->stream) {
        anim->stream->Step(delta);
        return YAIV_OK;
    }
    std::lock_guard lock(anim->mutex);
    const std::size_t n = anim->player.FrameCount();
    if (n == 0) {
        return YAIV_E_INVALID_ARG;
    }
    anim->player.Pause();
    if (delta == 1) {
        anim->player.StepForward();
    } else if (delta == -1) {
        anim->player.StepBackward();
    } else if (delta != 0) {
        const auto count = static_cast<long long>(n);
        long long target = (static_cast<long long>(anim->player.CurrentFrame()) + delta) % count;
        if (target < 0) {
            target += count;
        }
        anim->player.Seek(static_cast<std::size_t>(target));
    }
    return YAIV_OK;
}

yaiv_status YAIV_CALL yaiv_anim_seek(yaiv_anim* anim, int32_t frameIndex) {
    if (anim == nullptr || frameIndex < 0) {
        return YAIV_E_INVALID_ARG;
    }
    if (anim->stream) {
        return anim->stream->Seek(static_cast<std::size_t>(frameIndex)) ? YAIV_OK : YAIV_E_INVALID_ARG;
    }
    std::lock_guard lock(anim->mutex);
    if (static_cast<std::size_t>(frameIndex) >= anim->player.FrameCount()) {
        return YAIV_E_INVALID_ARG;
    }
    anim->player.Seek(static_cast<std::size_t>(frameIndex));
    return YAIV_OK;
}

yaiv_status YAIV_CALL yaiv_anim_capture_copy(yaiv_anim* anim, yaiv_image** outImage) {
    const auto status = yaiv_anim_render_frame(anim, outImage);
    if (status == YAIV_OK && anim->stream) {
        try {
            (*outImage)->exportCache = anim->stream->CaptureForCopy();
        } catch (...) {
            // Optional optimization. Still have the correct static frame.
        }
    }
    return status;
}

yaiv_status YAIV_CALL yaiv_anim_render_frame(yaiv_anim* anim, yaiv_image** outImage) {
    if (outImage == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    *outImage = nullptr;
    if (anim == nullptr) {
        return YAIV_E_INVALID_ARG;
    }
    try {
        if (anim->stream) {
            std::shared_ptr<const yaiv::core::DecodedImage> nextFrame;
            auto image = anim->stream->Current(nextFrame);
            if (!image) {
                return YAIV_E_CANCELLED;
            }
            *outImage = new yaiv_image{std::move(image), std::move(nextFrame)};
            return YAIV_OK;
        }
        std::lock_guard lock(anim->mutex);
        const yaiv::core::FrameBuffer* canvas = anim->compositor->Compose(anim->player.CurrentFrame());
        if (canvas == nullptr) {
            return YAIV_E_OUT_OF_MEMORY;
        }
        yaiv::core::DecodedImage image;
        image.frame = yaiv::core::FrameBuffer::Allocate(canvas->Width(), canvas->Height(), canvas->Format());
        if (!image.frame.Valid()) {
            return YAIV_E_OUT_OF_MEMORY;
        }
        std::memcpy(image.frame.Data(), canvas->Data(), canvas->SizeBytes());
        image.sourceWidth = canvas->Width();
        image.sourceHeight = canvas->Height();
        image.frameCount = static_cast<std::uint32_t>(anim->data->frames.size());
        image.flags = yaiv::core::kImageFlagAnimated | (anim->data->hasAlpha ? yaiv::core::kImageFlagHasAlpha : 0u);
        if (anim->data->hdr) {
            image.flags |= yaiv::core::kImageFlagHdr | yaiv::core::kImageFlagHighBitDepth;
            image.contentPeakNits = anim->data->contentPeakNits;
        }
        image.formatName = anim->data->formatName;
        *outImage = new yaiv_image{std::make_shared<const yaiv::core::DecodedImage>(std::move(image))};
        return YAIV_OK;
    } catch (const std::bad_alloc&) {
        return YAIV_E_OUT_OF_MEMORY;
    } catch (...) {
        return YAIV_E_FAILED;
    }
}

}  // extern "C"
