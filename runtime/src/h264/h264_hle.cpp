// HLE implementation of the Wii U "h264" library (H264DEC* imports used by BotW).
// Ported from Cemu's h264_avc module (MPL-2.0); decoding is done synchronously through
// Ittiam's ih264d (see h264_decoder.cpp).
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <atomic>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "../hle.h"
#include "../log.h"
#include "../mem.h"
#include "h264_decoder.h"
#include "h264_parser.h"

// Defined in thread.cpp: invokes guest code on the current guest thread (Cemu's PPCCoreCallback).
uint32_t cemu_core_callback(uint32_t fn, std::initializer_list<uint32_t> args);

namespace {

// Work memory handed to H264DEC* by the game (H264DECMemoryRequirement returns 256 for BotW,
// so everything we keep here must fit in 256 bytes). Values are host-native; only this runtime
// reads/writes them.
struct H264Context {
    uint32_t bitstreamPtr = 0;
    uint32_t bitstreamLength = 0;
    double bitstreamTimestamp = 0.0;
    uint32_t outputFunc = 0;
    uint32_t outputPerFrame = 0;  // 0 = decoder buffers frames, 1 = one frame out per input
    uint32_t userMemory = 0;
    uint32_t sessionHandle = 0;
    uint32_t numFramesInFlight = 0;
    uint8_t isFirstBegin = 0;
    uint8_t isTryingToRecover = 0;
};
static_assert(sizeof(H264Context) <= 256, "H264Context must fit the 256-byte work memory");

H264Context loadContext(uint32_t workMemory) {
    H264Context ctx{};
    if (workMemory) memcpy(&ctx, mem::host(workMemory), sizeof ctx);
    return ctx;
}
void storeContext(uint32_t workMemory, const H264Context& ctx) {
    if (workMemory) memcpy(mem::host(workMemory), &ctx, sizeof ctx);
}

struct H264Session {
    std::recursive_mutex mutex;
    H264Decoder decoder;
    uint32_t begins = 0;
    uint32_t executes = 0;
    uint32_t callbacks = 0;
};

std::mutex g_sessionsMutex;
std::unordered_map<uint32_t, std::shared_ptr<H264Session>> g_sessions;
std::atomic<uint32_t> g_nextSessionHandle{1};

std::shared_ptr<H264Session> acquireSession(uint32_t handle) {
    std::lock_guard<std::mutex> l(g_sessionsMutex);
    auto it = g_sessions.find(handle);
    return it == g_sessions.end() ? nullptr : it->second;
}

void destroySession(uint32_t handle) {
    std::shared_ptr<H264Session> session;
    {
        std::lock_guard<std::mutex> l(g_sessionsMutex);
        auto it = g_sessions.find(handle);
        if (it == g_sessions.end()) return;
        session = it->second;
        g_sessions.erase(it);
    }
    std::lock_guard<std::recursive_mutex> l(session->mutex);
    session->decoder.Destroy();
}

// Builds the guest H264DecodeOutput/H264DecodeResult structures and calls the game's output callback.
void invokeOutputCallback(const H264Context& ctx, const H264FrameResult& frame) {
    if (!ctx.outputFunc) return;

    // H264DecodeResult (0x78 bytes) @ +0x00, pointer array @ +0x80, H264DecodeOutput @ +0x88.
    uint32_t block = mem::sys_alloc(0x98, 16);
    if (!block) return;
    memset(mem::host(block), 0, 0x98);

    uint32_t frameOut = block + 0x00;
    uint32_t resultArray = block + 0x80;
    uint32_t output = block + 0x88;

    mem::w32(frameOut + 0x00, 100);  // status / result: frame available
    uint64_t tsBits = 0;
    memcpy(&tsBits, &frame.timestamp, sizeof tsBits);
    tsBits = __builtin_bswap64(tsBits);
    memcpy(mem::host(frameOut + 0x08), &tsBits, sizeof tsBits);
    mem::w32(frameOut + 0x10, (uint32_t)frame.frameWidth);
    mem::w32(frameOut + 0x14, (uint32_t)frame.frameHeight);
    mem::w32(frameOut + 0x18, frame.bytesPerRow);
    mem::w8(frameOut + 0x1C, frame.cropEnable ? 1 : 0);
    mem::w32(frameOut + 0x20, (uint32_t)frame.cropTop);
    mem::w32(frameOut + 0x24, (uint32_t)frame.cropBottom);
    mem::w32(frameOut + 0x28, (uint32_t)frame.cropLeft);
    mem::w32(frameOut + 0x2C, (uint32_t)frame.cropRight);
    // pan-scan fields (+0x30..+0x40) stay zero
    mem::w32(frameOut + 0x44, frame.imageOutput);
    mem::w8(frameOut + 0x48, 0);   // vui_parameters_present_flag
    mem::w32(frameOut + 0x4C, 0);  // vui_parameters

    mem::w32(resultArray + 0x00, frameOut);
    mem::w32(output + 0x00, 1);                 // frameCount
    mem::w32(output + 0x04, resultArray);       // decodeResults**
    mem::w32(output + 0x08, ctx.userMemory);    // userMemory

    cemu_core_callback(ctx.outputFunc, {output});
    mem::sys_free(block);
}

}  // namespace

// ---- H264DEC exports ---------------------------------------------------------------------------

// H264DECMemoryRequirement(profile, level, maxWidth, maxHeight, uint32* sizeOut)
HLE_EXPORT(h264, H264DECMemoryRequirement) {
    if (ARG(4)) mem::w32(ARG(4), 256);
    RET(0);
}

// H264DECInitParam(int32 memorySize, void* memory)
HLE_EXPORT(h264, H264DECInitParam) {
    uint32_t memorySize = ARG(0);
    uint32_t memory = ARG(1);
    if (memory && memorySize) {
        uint32_t n = memorySize < 256 ? memorySize : 256;
        memset(mem::host(memory), 0, n);
    }
    RET(0);
}

// H264DECOpen(void* memory)
HLE_EXPORT(h264, H264DECOpen) {
    uint32_t memory = ARG(0);
    auto session = std::make_shared<H264Session>();
    uint32_t handle = g_nextSessionHandle.fetch_add(1);
    if (handle == 0) handle = g_nextSessionHandle.fetch_add(1);
    {
        std::lock_guard<std::mutex> l(g_sessionsMutex);
        g_sessions.emplace(handle, session);
    }
    H264Context ctx = loadContext(memory);
    ctx.sessionHandle = handle;
    ctx.numFramesInFlight = 0;
    ctx.isFirstBegin = 0;
    ctx.isTryingToRecover = 0;
    storeContext(memory, ctx);
    LOG("h264: H264DECOpen work=%08x session=%u", memory, handle);
    RET(0);
}

// H264DECClose(void* memory)
HLE_EXPORT(h264, H264DECClose) {
    uint32_t memory = ARG(0);
    H264Context ctx = loadContext(memory);
    if (ctx.sessionHandle) {
        auto session = acquireSession(ctx.sessionHandle);
        if (session) {
            LOG("h264: H264DECClose session=%u begins=%u executes=%u decoded=%u outputs=%u callbacks=%u errors=%u",
                ctx.sessionHandle, session->begins, session->executes, session->decoder.decodedFrames(),
                session->decoder.outputFrames(), session->callbacks, session->decoder.decodeErrors());
        }
        destroySession(ctx.sessionHandle);
        ctx.sessionHandle = 0;
        storeContext(memory, ctx);
    }
    RET(0);
}

// H264DECBegin(void* memory)
HLE_EXPORT(h264, H264DECBegin) {
    uint32_t memory = ARG(0);
    H264Context ctx = loadContext(memory);
    auto session = acquireSession(ctx.sessionHandle);
    if (!session) {
        LOG("h264: H264DECBegin: invalid session %u", ctx.sessionHandle);
        RET(0);
    }
    std::lock_guard<std::recursive_mutex> l(session->mutex);
    session->begins++;
    if (!ctx.isFirstBegin) {
        session->decoder.Init(ctx.outputPerFrame == 0);
        ctx.isFirstBegin = 1;
        LOG("h264: H264DECBegin session=%u init (buffered=%d, outputFunc=%08x, outputPerFrame=%u, userMem=%08x)",
            ctx.sessionHandle, ctx.outputPerFrame == 0, ctx.outputFunc, ctx.outputPerFrame, ctx.userMemory);
    } else {
        // Restart after H264DECEnd: skip non-IDR slices until the next IDR.
        ctx.isTryingToRecover = 1;
        LOG("h264: H264DECBegin session=%u resume (recover until IDR)", ctx.sessionHandle);
    }
    storeContext(memory, ctx);
    RET(0);
}

// H264DECEnd(void* memory)
HLE_EXPORT(h264, H264DECEnd) {
    uint32_t memory = ARG(0);
    H264Context ctx = loadContext(memory);
    auto session = acquireSession(ctx.sessionHandle);
    if (!session) {
        LOG("h264: H264DECEnd: invalid session %u", ctx.sessionHandle);
        RET(0);
    }
    std::lock_guard<std::recursive_mutex> l(session->mutex);
    session->decoder.Flush();
    H264FrameResult frame;
    while (session->decoder.PopFrame(frame)) {
        if (frame.hasFrame) {
            invokeOutputCallback(ctx, frame);
            session->callbacks++;
        }
        if (ctx.numFramesInFlight) ctx.numFramesInFlight--;
    }
    LOG("h264: H264DECEnd session=%u inFlightLeft=%u decoded=%u outputs=%u callbacks=%u errors=%u", ctx.sessionHandle,
        ctx.numFramesInFlight, session->decoder.decodedFrames(), session->decoder.outputFrames(), session->callbacks,
        session->decoder.decodeErrors());
    storeContext(memory, ctx);
    RET(0);
}

// H264DECSetParam_FPTR_OUTPUT(void* memory, H264DECFptrOutputFn value)
HLE_EXPORT(h264, H264DECSetParam_FPTR_OUTPUT) {
    uint32_t memory = ARG(0);
    H264Context ctx = loadContext(memory);
    ctx.outputFunc = ARG(1);
    storeContext(memory, ctx);
    RET(0);
}

// H264DECSetParam_OUTPUT_PER_FRAME(void* memory, uint32 value)
HLE_EXPORT(h264, H264DECSetParam_OUTPUT_PER_FRAME) {
    uint32_t memory = ARG(0);
    H264Context ctx = loadContext(memory);
    ctx.outputPerFrame = ARG(1) != 0 ? 1 : 0;
    storeContext(memory, ctx);
    RET(0);
}

// H264DECSetParam_USER_MEMORY(void* memory, void** value)
HLE_EXPORT(h264, H264DECSetParam_USER_MEMORY) {
    uint32_t memory = ARG(0);
    H264Context ctx = loadContext(memory);
    uint32_t valuePtr = ARG(1);
    ctx.userMemory = valuePtr ? mem::r32(valuePtr) : 0;
    storeContext(memory, ctx);
    RET(0);
}

// H264DECSetBitstream(void* memory, void* buffer, uint32 bufferLength, double timestamp)
// (double arguments are passed in f1..f8 on the PowerPC ABI)
HLE_EXPORT(h264, H264DECSetBitstream) {
    uint32_t memory = ARG(0);
    H264Context ctx = loadContext(memory);
    ctx.bitstreamPtr = ARG(1);
    ctx.bitstreamLength = ARG(2);
    ctx.bitstreamTimestamp = c->f[1];
    storeContext(memory, ctx);
    RET(0);
}

// H264DECExecute(void* memory, void* frameBuffer)
HLE_EXPORT(h264, H264DECExecute) {
    uint32_t memory = ARG(0);
    uint32_t frameBuffer = ARG(1);
    H264Context ctx = loadContext(memory);
    auto session = acquireSession(ctx.sessionHandle);
    if (!session) {
        LOG("h264: H264DECExecute: invalid session %u", ctx.sessionHandle);
        RET(0);
    }
    std::lock_guard<std::recursive_mutex> l(session->mutex);
    session->executes++;

    if (ctx.isTryingToRecover) {
        const uint8_t* data = ctx.bitstreamPtr ? mem::host(ctx.bitstreamPtr) : nullptr;
        if (data && h264_is_idr_slice(data, ctx.bitstreamLength)) {
            ctx.isTryingToRecover = 0;
            LOG("h264: recovery found IDR at execute %u", session->executes);
        } else {
            storeContext(memory, ctx);
            RET(0x400);
        }
    }

    if (session->executes <= 3) {
        const uint8_t* data = ctx.bitstreamPtr ? mem::host(ctx.bitstreamPtr) : nullptr;
        char hex[3 * 16 + 1] = {0};
        if (data) {
            uint32_t n = ctx.bitstreamLength < 16 ? ctx.bitstreamLength : 16;
            for (uint32_t i = 0; i < n; i++) snprintf(hex + i * 3, 4, "%02x ", data[i]);
        }
        LOG("h264: execute #%u stream=%08x len=%u ts=%.4f out=%08x prefix=[%s]", session->executes,
            ctx.bitstreamPtr, ctx.bitstreamLength, ctx.bitstreamTimestamp, frameBuffer, hex);
    }

    if (!ctx.bitstreamPtr) {
        LOG("h264: execute #%u: null bitstream pointer (len=%u)", session->executes, ctx.bitstreamLength);
        RET(0x80 | 100);
    }
    int sliceIdx = session->decoder.AllocSlice(frameBuffer, ctx.bitstreamTimestamp);
    if (sliceIdx < 0) {
        LOG("h264: execute #%u: could not allocate a decoder slice", session->executes);
        RET(0x80 | 100);
    }
    session->decoder.Decode((uint32_t)sliceIdx, mem::host(ctx.bitstreamPtr), ctx.bitstreamLength);
    ctx.numFramesInFlight++;
    storeContext(memory, ctx);

    uint32_t numFramesToBuffer = ctx.outputPerFrame == 0 ? 5 : 0;
    if (ctx.numFramesInFlight > numFramesToBuffer) {
        H264FrameResult frame;
        if (session->decoder.PopFrame(frame)) {
            if (ctx.numFramesInFlight) ctx.numFramesInFlight--;
            if (frame.hasFrame && ctx.outputFunc) {
                invokeOutputCallback(ctx, frame);
                session->callbacks++;
            }
            storeContext(memory, ctx);
        } else {
            LOG("h264: execute #%u: no decoded frame ready (inFlight=%u, decoded=%u, outputs=%u, errors=%u)",
                session->executes, ctx.numFramesInFlight, session->decoder.decodedFrames(),
                session->decoder.outputFrames(), session->decoder.decodeErrors());
        }
    }
    RET(0x80 | 100);
}

// H264DECCheckMemSegmentation(void* memory, uint32 size) -> 0 = valid
HLE_EXPORT(h264, H264DECCheckMemSegmentation) { RET(0); }

// H264DECGetImageSize(const uint8* buffer, int32 bufferLength, int32 offset, int32* outWidth, int32* outHeight)
HLE_EXPORT(h264, H264DECGetImageSize) {
    static std::atomic<uint32_t> calls{0};
    uint32_t buffer = ARG(0);
    int32_t bufferLength = (int32_t)ARG(1);
    int32_t offset = (int32_t)ARG(2);
    uint32_t outWidth = ARG(3);
    uint32_t outHeight = ARG(4);

    uint32_t rc;
    if (buffer && bufferLength >= 4 && offset >= 0 && outWidth && outHeight && offset < bufferLength &&
        (int64_t)offset + 4 < bufferLength) {
        int32_t width = 0, height = 0;
        rc = h264_get_image_size(mem::host(buffer), bufferLength, offset, &width, &height);
        if (rc == H264_ERROR_OK) {
            mem::w32(outWidth, (uint32_t)width);
            mem::w32(outHeight, (uint32_t)height);
            if (calls.fetch_add(1) < 3) {
                const uint8_t* b = mem::host(buffer) + offset;
                int avail = bufferLength - offset;
                LOG("h264: GetImageSize(len=%d, off=%d) -> %dx%d (prefix %02x %02x %02x %02x %02x %02x)", bufferLength,
                    offset, width, height, avail > 0 ? b[0] : 0, avail > 1 ? b[1] : 0, avail > 2 ? b[2] : 0,
                    avail > 3 ? b[3] : 0, avail > 4 ? b[4] : 0, avail > 5 ? b[5] : 0);
            }
        } else {
            if (calls.fetch_add(1) < 3)
                LOG("h264: GetImageSize(len=%d, off=%d) failed: 0x%x", bufferLength, offset, rc);
        }
    } else {
        rc = H264_ERROR_INVALID_PARAM;
    }
    RET(rc);
}
