// Synchronous H.264 decoder backend for the Wii U "h264" (H264DEC*) library.
// Ported from Cemu's h264_avc backend (MPL-2.0); uses Ittiam's ih264d software decoder.
#pragma once
#include <stdint.h>

#include <deque>
#include <vector>

struct H264FrameResult {
    double timestamp = 0.0;
    uint32_t imageOutput = 0;  // guest address passed to H264DECExecute
    bool hasFrame = false;
    int32_t frameWidth = 0;
    int32_t frameHeight = 0;
    uint32_t bytesPerRow = 0;
    bool cropEnable = false;
    int32_t cropTop = 0;
    int32_t cropBottom = 0;
    int32_t cropLeft = 0;
    int32_t cropRight = 0;
};

class H264Decoder {
   public:
    H264Decoder();
    ~H264Decoder();

    void Init(bool isBufferedMode);
    void Destroy();
    bool IsInitialized() const { return m_codecCtx != nullptr; }

    // Reserve a slot for one H264DECExecute call. Returns -1 if all 32 slots are busy.
    int AllocSlice(uint32_t imageOutput, double timestamp);
    // Decode one access unit for a slice. May enqueue one or more display frames.
    void Decode(uint32_t sliceIdx, const uint8_t* data, uint32_t length);
    // Drain delayed frames (H264DECEnd).
    void Flush();
    // Take the next decoded frame in display order. Frees its slice slot.
    bool PopFrame(H264FrameResult& out);

    // Statistics for logging.
    uint32_t decodedFrames() const { return m_numDecodedFrames; }
    uint32_t decodeErrors() const { return m_decodeErrors; }
    uint32_t outputFrames() const { return m_outputFrames; }

   private:
    struct DecodedSlice {
        bool isUsed = false;
        H264FrameResult result;
    };

    void DecodeSlice(uint32_t sliceIdx, const uint8_t* data, uint32_t length);
    void PushDecodedFrame(void* decOpVoid);
    void EnqueueEmptyResult(uint32_t sliceIdx);
    void ReleaseDisplayBuffer(uint32_t dispBufId);
    void SetDecoderCoreCount(uint32_t coreCount);
    bool DetermineBufferSizes(const void* data, uint32_t length, uint32_t& numBytesConsumed);
    void ReinitBuffers();
    void ResetDecoder();
    void UpdateParameters(bool headerDecodeOnly);

    void* m_codecCtx = nullptr;  // iv_obj_t*
    bool m_hasBufferSizeInfo = false;
    bool m_isBufferedMode = false;
    uint32_t m_numDecodedFrames = 0;
    uint32_t m_decodeErrors = 0;
    uint32_t m_outputFrames = 0;
    std::vector<std::vector<uint8_t>> m_displayBuf;
    DecodedSlice m_slices[32];
    std::deque<uint32_t> m_displayQueue;
};
