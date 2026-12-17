#include "h264_parser.h"

#include <vector>

namespace {

class BitReader {
   public:
    BitReader(const uint8_t* data, size_t size) : data_(data), size_(size) {}

    uint32_t bit() {
        if (bytePos_ >= size_) return 0;
        uint32_t v = (data_[bytePos_] >> (7 - bitPos_)) & 1;
        if (++bitPos_ == 8) {
            bitPos_ = 0;
            bytePos_++;
        }
        return v;
    }

    uint32_t bits(int n) {
        uint32_t v = 0;
        for (int i = 0; i < n; i++) v = (v << 1) | bit();
        return v;
    }

    uint32_t ue() {
        int zeros = 0;
        while (zeros < 32 && !bit()) zeros++;
        if (zeros >= 32) return 0;
        uint32_t suffix = bits(zeros);
        return ((1u << zeros) - 1u) + suffix;
    }

    int32_t se() {
        uint32_t t = ue();
        if (t == 0) return 0;
        if (t & 1) return (int32_t)((t + 1) / 2);
        return -(int32_t)((t + 1) / 2);
    }

   private:
    const uint8_t* data_;
    size_t size_;
    size_t bytePos_ = 0;
    int bitPos_ = 0;
};

// Remove emulation-prevention bytes (00 00 03 -> 00 00) from one NAL unit.
void unescapeRbsp(const uint8_t* src, size_t n, std::vector<uint8_t>& out) {
    out.clear();
    out.reserve(n);
    int zeros = 0;
    for (size_t i = 0; i < n; i++) {
        uint8_t b = src[i];
        if (b == 0x03 && zeros >= 2) {
            zeros = 0;
            continue;
        }
        out.push_back(b);
        zeros = (b == 0) ? zeros + 1 : 0;
    }
}

// Scan Annex B start codes starting at `pos`; returns index of the 00 00 01 pattern or -1.
int64_t findStartCode(const uint8_t* data, size_t size, size_t pos) {
    for (size_t i = pos; i + 3 <= size; i++) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) return (int64_t)i;
    }
    return -1;
}

void parseScalingList(BitReader& br, int size) {
    int32_t lastScale = 8;
    int32_t nextScale = 8;
    for (int i = 0; i < size; i++) {
        if (nextScale != 0) {
            int32_t deltaScale = br.se();
            nextScale = (lastScale + deltaScale + 256) % 256;
        }
        if (nextScale != 0) lastScale = nextScale;
    }
}

bool parseSps(const uint8_t* nal, size_t nalSize, uint32_t& widthOut, uint32_t& heightOut) {
    std::vector<uint8_t> rbsp;
    unescapeRbsp(nal, nalSize, rbsp);
    BitReader br(rbsp.data(), rbsp.size());

    uint32_t profileIdc = br.bits(8);
    if (profileIdc != 66 && profileIdc != 77 && profileIdc != 100) return false;
    br.bits(8);  // constraint_set flags
    br.bits(8);  // level_idc
    uint32_t spsId = br.ue();
    if (spsId >= 32) return false;

    if (profileIdc == 100) {
        uint32_t chromaFormatIdc = br.ue();
        if (chromaFormatIdc > 1) return false;
        br.ue();   // bit_depth_luma_minus8
        br.ue();   // bit_depth_chroma_minus8
        br.bit();  // qpprime_y_zero_transform_bypass_flag
        if (br.bit()) {  // seq_scaling_matrix_present_flag
            int count = (chromaFormatIdc != 3) ? 8 : 12;
            for (int i = 0; i < count; i++) {
                if (br.bit()) parseScalingList(br, i < 6 ? 16 : 64);
            }
        }
    }

    uint32_t log2MaxFrameNumMinus4 = br.ue();
    if (log2MaxFrameNumMinus4 > 12) return false;
    uint32_t picOrderCntType = br.ue();
    if (picOrderCntType > 2) return false;
    if (picOrderCntType == 0) {
        uint32_t log2MaxPicOrderCntLsbMinus4 = br.ue();
        if (log2MaxPicOrderCntLsbMinus4 > 12) return false;
    } else if (picOrderCntType == 1) {
        br.bit();  // delta_pic_order_always_zero_flag
        br.se();   // offset_for_non_ref_pic
        br.se();   // offset_for_top_to_bottom_field
        uint32_t numRef = br.ue();
        if (numRef > 0xFF) return false;
        for (uint32_t i = 0; i < numRef; i++) br.se();
    }

    uint32_t maxNumRefFrames = br.ue();
    if (maxNumRefFrames > 16) return false;
    br.bit();  // gaps_in_frame_num_value_allowed_flag

    uint32_t picWidthInMbsMinus1 = br.ue();
    uint32_t width = 16 * (picWidthInMbsMinus1 + 1);
    if (width == 0 || width > 4096) return false;
    uint32_t picHeightInMapUnitsMinus1 = br.ue();
    uint32_t heightInMapUnitsX16 = 16 * (picHeightInMapUnitsMinus1 + 1);
    if (heightInMapUnitsX16 == 0 || heightInMapUnitsX16 > 4096) return false;

    uint32_t frameMbsOnlyFlag = br.bit();
    if (!frameMbsOnlyFlag) br.bit();  // mb_adaptive_frame_field_flag
    br.bit();                         // direct_8x8_inference_flag
    if (br.bit()) {                   // frame_cropping_flag
        br.ue();
        br.ue();
        br.ue();
        br.ue();
    }
    br.bit();  // vui_parameters_present_flag

    uint32_t height = heightInMapUnitsX16;
    if (!frameMbsOnlyFlag) height *= 2;

    // Cemu/cemuhook BotW hack: hand the game pre-cropped 1080p dimensions.
    if (width == 1920 && height == 1088) height = 1080;

    widthOut = width;
    heightOut = height;
    return true;
}

}  // namespace

uint32_t h264_get_image_size(const uint8_t* stream, int32_t streamSize, int32_t offset, int32_t* outWidth,
                             int32_t* outHeight) {
    if (!stream || streamSize < 4 || offset < 0 || !outWidth || !outHeight || offset >= streamSize)
        return H264_ERROR_INVALID_PARAM;
    if ((int64_t)offset + 4 >= streamSize) return H264_ERROR_INVALID_PARAM;

    size_t pos = (size_t)offset;
    for (;;) {
        int64_t sc = findStartCode(stream, (size_t)streamSize, pos);
        if (sc < 0) break;
        size_t nalHeaderPos = (size_t)sc + 3;
        if (nalHeaderPos >= (size_t)streamSize) break;
        uint8_t nalHeader = stream[nalHeaderPos];
        if ((nalHeader & 0x1F) == 7) {
            size_t spsStart = nalHeaderPos + 1;
            int64_t next = findStartCode(stream, (size_t)streamSize, spsStart);
            size_t spsEnd = next >= 0 ? (size_t)next : (size_t)streamSize;
            uint32_t width = 0, height = 0;
            if (!parseSps(stream + spsStart, spsEnd - spsStart, width, height)) return H264_ERROR_BAD_STREAM;
            *outWidth = (int32_t)width;
            *outHeight = (int32_t)height;
            return H264_ERROR_OK;
        }
        pos = nalHeaderPos + 1;
    }
    return H264_ERROR_BAD_STREAM;
}

bool h264_is_idr_slice(const uint8_t* data, uint32_t length) {
    if (!data || length < 4) return false;
    size_t pos = 0;
    for (;;) {
        int64_t sc = findStartCode(data, length, pos);
        if (sc < 0) break;
        size_t nalHeaderPos = (size_t)sc + 3;
        if (nalHeaderPos >= length) break;
        uint8_t type = data[nalHeaderPos] & 0x1F;
        if (type == 1) return false;
        if (type == 5) return true;
        pos = nalHeaderPos + 1;
    }
    return false;
}
