// Small H.264 helpers for the Wii U h264 HLE: SPS size parsing (H264DECGetImageSize)
// and IDR detection for decoder recovery. Portable, no guest/runtime dependencies.
#pragma once
#include <stdint.h>

constexpr uint32_t H264_ERROR_OK = 0;
constexpr uint32_t H264_ERROR_BAD_STREAM = 0x1000000;
constexpr uint32_t H264_ERROR_INVALID_PARAM = 0x1010000;

// Returns H264_ERROR_OK and writes the SPS picture size (coded width/height; 1920x1088 is
// reported as 1920x1080 like Cemu/cemuhook for BotW).
uint32_t h264_get_image_size(const uint8_t* stream, int32_t streamSize, int32_t offset, int32_t* outWidth,
                             int32_t* outHeight);

// True if the first VCL NAL unit in the Annex B access unit is an IDR slice.
bool h264_is_idr_slice(const uint8_t* data, uint32_t length);
