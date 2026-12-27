// SPDX-License-Identifier: GPL-3.0-or-later
#include "headers.h"

// Do not include the reference implementation's global macros in the Win32 worker.
int DecodeVc5(void* input, size_t length, void* output, size_t size, int rggb, int divisor) {
    const int preview = divisor != 1;
    vc5_decoder_parameters params = {0};
    vc5_decoder_parameters_set_default(&params);
    params.mem_alloc = malloc;
    params.mem_free = free;
    params.pixel_format = rggb ? VC5_DECODER_PIXEL_FORMAT_RGGB_14 : VC5_DECODER_PIXEL_FORMAT_GBRG_12;
    params.rgb_resolution = divisor == 16 ? GPR_RGB_RESOLUTION_SIXTEENTH :
                            divisor == 8 ? GPR_RGB_RESOLUTION_EIGHTH :
                            preview ? GPR_RGB_RESOLUTION_QUARTER : GPR_RGB_RESOLUTION_NONE;
    gpr_buffer encoded = {input, length};
    gpr_buffer raw = {0};
    gpr_rgb_buffer rgb = {0};
    if (vc5_decoder_process(&params, &encoded, preview ? NULL : &raw, preview ? &rgb : NULL)
        != CODEC_ERROR_OKAY) return 0;
    void* pixels = preview ? rgb.buffer : raw.buffer;
    if (!pixels || (preview ? rgb.size : raw.size) != size) return 0;
    memcpy(output, pixels, size);
    free(pixels);
    return 1;
}
