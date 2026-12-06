// SPDX-License-Identifier: GPL-3.0-or-later
#include "yaiv/core/decoder_registry.h"

#include <algorithm>
#include <utility>

namespace yaiv::core {

void DecoderRegistry::Register(std::shared_ptr<IImageDecoder> decoder) {
    if (!decoder) {
        return;
    }
    for (const std::string& ext : decoder->Extensions()) {
        extensions_.Add(ext);
    }
    decoders_.push_back(std::move(decoder));
}

std::vector<IImageDecoder*> DecoderRegistry::CandidatesFor(std::string_view utf8Path) const {
    const std::string ext = ExtractExtension(utf8Path);
    std::vector<IImageDecoder*> result;
    if (ext.empty()) {
        return result;
    }
    for (const auto& d : decoders_) {
        const std::vector<std::string> exts = d->Extensions();
        if (std::find(exts.begin(), exts.end(), ext) != exts.end()) {
            result.push_back(d.get());
        }
    }
    std::stable_sort(result.begin(), result.end(),
                     [](const IImageDecoder* a, const IImageDecoder* b) { return a->Priority() > b->Priority(); });
    return result;
}

DecodeResult DecoderRegistry::Decode(std::string_view utf8Path, const DecodeRequest& request) const {
    DecodeResult last;
    last.status = DecodeStatus::Unsupported;
    last.message = "no decoder registered for this file type";
    for (IImageDecoder* decoder : CandidatesFor(utf8Path)) {
        if (request.cancel.IsCancelled()) {
            DecodeResult cancelled;
            cancelled.status = DecodeStatus::Cancelled;
            return cancelled;
        }
        DecodeResult r = decoder->Decode(utf8Path, request);
        if (r.status != DecodeStatus::Unsupported) {
            return r;
        }
        last = std::move(r);
    }
    return last;
}

std::vector<SubImageInfo> DecoderRegistry::ListSubImages(std::string_view utf8Path) const {
    for (IImageDecoder* decoder : CandidatesFor(utf8Path)) {
        std::vector<SubImageInfo> list = decoder->ListSubImages(utf8Path);
        if (!list.empty()) {
            return list;
        }
    }
    return {};
}

AnimationDecodeResult DecoderRegistry::DecodeAnimation(std::string_view utf8Path, const AnimationRequest& request) const {
    AnimationDecodeResult last;
    last.status = DecodeStatus::Unsupported;
    last.message = "no decoder can animate this file type";
    for (IImageDecoder* decoder : CandidatesFor(utf8Path)) {
        if (request.cancel.IsCancelled()) {
            AnimationDecodeResult cancelled;
            cancelled.status = DecodeStatus::Cancelled;
            return cancelled;
        }
        AnimationDecodeResult r = decoder->DecodeAnimation(utf8Path, request);
        if (r.status != DecodeStatus::Unsupported) {
            return r;
        }
        last = std::move(r);
    }
    return last;
}

}  // namespace yaiv::core
