// Decoder backend adapted from Cemu's H264DecBackendAVC.cpp (MPL-2.0).
// The original runs ih264d on a worker thread with Cemu's OSEvent/IPC; this port is
// synchronous (one Decode() call per H264DECExecute) and keeps Cemu's display queue,
// buffered output gating and buffer handling.
#include "h264_decoder.h"

#include <stdlib.h>
#include <string.h>

#include "../log.h"
#include "../mem.h"

extern "C" {
#include "../../ih264d/common/ih264_typedefs.h"
#include "../../ih264d/decoder/ih264d.h"
}

namespace {
void* ivd_aligned_malloc(void* ctxt, WORD32 alignment, WORD32 size) {
    (void)ctxt;
    if (alignment < (WORD32)sizeof(void*)) alignment = (WORD32)sizeof(void*);
    void* p = nullptr;
    if (posix_memalign(&p, (size_t)alignment, (size_t)size) != 0) return nullptr;
    return p;
}
void ivd_aligned_free(void* ctxt, void* buf) {
    (void)ctxt;
    free(buf);
}
}  // namespace

H264Decoder::H264Decoder() = default;

H264Decoder::~H264Decoder() { Destroy(); }

void H264Decoder::Destroy() {
    if (m_codecCtx) {
        ih264d_delete_ip_t s_delete_ip{};
        ih264d_delete_op_t s_delete_op{};
        s_delete_ip.s_ivd_delete_ip_t.u4_size = sizeof(ih264d_delete_ip_t);
        s_delete_ip.s_ivd_delete_ip_t.e_cmd = IVD_CMD_DELETE;
        s_delete_op.s_ivd_delete_op_t.u4_size = sizeof(ih264d_delete_op_t);
        ih264d_api_function((iv_obj_t*)m_codecCtx, &s_delete_ip, &s_delete_op);
        m_codecCtx = nullptr;
    }
    m_hasBufferSizeInfo = false;
    m_displayBuf.clear();
    m_displayQueue.clear();
    for (auto& s : m_slices) s = {};
}

void H264Decoder::Init(bool isBufferedMode) {
    Destroy();

    ih264d_create_ip_t s_create_ip{};
    ih264d_create_op_t s_create_op{};
    s_create_ip.s_ivd_create_ip_t.u4_size = sizeof(ih264d_create_ip_t);
    s_create_ip.s_ivd_create_ip_t.e_cmd = IVD_CMD_CREATE;
    s_create_ip.s_ivd_create_ip_t.u4_share_disp_buf = 1;
    s_create_op.s_ivd_create_op_t.u4_size = sizeof(ih264d_create_op_t);
    s_create_ip.s_ivd_create_ip_t.e_output_format = IV_YUV_420SP_UV;
    s_create_ip.s_ivd_create_ip_t.pf_aligned_alloc = ivd_aligned_malloc;
    s_create_ip.s_ivd_create_ip_t.pf_aligned_free = ivd_aligned_free;
    s_create_ip.s_ivd_create_ip_t.pv_mem_ctxt = NULL;

    WORD32 status = ih264d_api_function((iv_obj_t*)m_codecCtx, &s_create_ip, &s_create_op);
    if (status != 0) {
        LOG("h264: ih264d create failed (%d)", status);
        return;
    }
    m_codecCtx = (iv_obj_t*)s_create_op.s_ivd_create_op_t.pv_handle;
    ((iv_obj_t*)m_codecCtx)->pv_fxns = (void*)&ih264d_api_function;
    ((iv_obj_t*)m_codecCtx)->u4_size = sizeof(iv_obj_t);

    SetDecoderCoreCount(1);
    m_isBufferedMode = isBufferedMode;
    UpdateParameters(false);
    m_numDecodedFrames = 0;
    m_decodeErrors = 0;
    m_outputFrames = 0;
    m_hasBufferSizeInfo = false;
    m_displayBuf.clear();
    m_displayQueue.clear();
    for (auto& s : m_slices) s = {};
}

void H264Decoder::SetDecoderCoreCount(uint32_t coreCount) {
    ih264d_ctl_set_num_cores_ip_t s_set_cores_ip{};
    ih264d_ctl_set_num_cores_op_t s_set_cores_op{};
    s_set_cores_ip.e_cmd = IVD_CMD_VIDEO_CTL;
    s_set_cores_ip.e_sub_cmd = (IVD_CONTROL_API_COMMAND_TYPE_T)IH264D_CMD_CTL_SET_NUM_CORES;
    s_set_cores_ip.u4_num_cores = coreCount;
    s_set_cores_ip.u4_size = sizeof(ih264d_ctl_set_num_cores_ip_t);
    s_set_cores_op.u4_size = sizeof(ih264d_ctl_set_num_cores_op_t);
    IV_API_CALL_STATUS_T status =
        ih264d_api_function((iv_obj_t*)m_codecCtx, (void*)&s_set_cores_ip, (void*)&s_set_cores_op);
    if (status != IV_SUCCESS) LOG("h264: SetNumCores failed (%d)", (int)status);
}

int H264Decoder::AllocSlice(uint32_t imageOutput, double timestamp) {
    for (int i = 0; i < 32; i++) {
        if (!m_slices[i].isUsed) {
            m_slices[i].isUsed = true;
            m_slices[i].result = H264FrameResult{};
            m_slices[i].result.imageOutput = imageOutput;
            m_slices[i].result.timestamp = timestamp;
            return i;
        }
    }
    LOG("h264: ERROR: all 32 decoder slices are busy");
    return -1;
}

void H264Decoder::EnqueueEmptyResult(uint32_t sliceIdx) {
    if (sliceIdx >= 32 || !m_slices[sliceIdx].isUsed) return;
    m_slices[sliceIdx].result.hasFrame = false;
    m_displayQueue.push_back(sliceIdx);
}

void H264Decoder::UpdateParameters(bool headerDecodeOnly) {
    ih264d_ctl_set_config_ip_t s_h264d_ctl_ip{};
    ih264d_ctl_set_config_op_t s_h264d_ctl_op{};
    ivd_ctl_set_config_ip_t* ps_ctl_ip = &s_h264d_ctl_ip.s_ivd_ctl_set_config_ip_t;
    ivd_ctl_set_config_op_t* ps_ctl_op = &s_h264d_ctl_op.s_ivd_ctl_set_config_op_t;

    ps_ctl_ip->u4_disp_wd = 0;
    ps_ctl_ip->e_frm_skip_mode = IVD_SKIP_NONE;
    ps_ctl_ip->e_frm_out_mode = m_isBufferedMode ? IVD_DISPLAY_FRAME_OUT : IVD_DECODE_FRAME_OUT;
    ps_ctl_ip->e_vid_dec_mode = headerDecodeOnly ? IVD_DECODE_HEADER : IVD_DECODE_FRAME;
    ps_ctl_ip->e_cmd = IVD_CMD_VIDEO_CTL;
    ps_ctl_ip->e_sub_cmd = IVD_CMD_CTL_SETPARAMS;
    ps_ctl_ip->u4_size = sizeof(ih264d_ctl_set_config_ip_t);
    ps_ctl_op->u4_size = sizeof(ih264d_ctl_set_config_op_t);

    WORD32 status = ih264d_api_function((iv_obj_t*)m_codecCtx, &s_h264d_ctl_ip, &s_h264d_ctl_op);
    if (status != 0) LOG("h264: SetConfig failed (%d)", status);
}

bool H264Decoder::DetermineBufferSizes(const void* data, uint32_t length, uint32_t& numByteConsumed) {
    numByteConsumed = 0;
    UpdateParameters(true);

    ivd_video_decode_ip_t s_dec_ip{};
    ivd_video_decode_op_t s_dec_op{};
    s_dec_ip.u4_size = sizeof(ivd_video_decode_ip_t);
    s_dec_op.u4_size = sizeof(ivd_video_decode_op_t);
    s_dec_ip.e_cmd = IVD_CMD_VIDEO_DECODE;
    s_dec_ip.pv_stream_buffer = (void*)data;
    s_dec_ip.u4_num_Bytes = length;
    s_dec_ip.s_out_buffer.u4_num_bufs = 0;

    WORD32 status = ih264d_api_function((iv_obj_t*)m_codecCtx, &s_dec_ip, &s_dec_op);
    if (status != 0) {
        LOG("h264: header decode failed (status %d, err 0x%08x)", status, s_dec_op.u4_error_code);
        return false;
    }
    numByteConsumed = s_dec_op.u4_num_bytes_consumed;
    if (s_dec_op.u4_pic_wd == 0 || s_dec_op.u4_pic_ht == 0) {
        LOG("h264: header decode returned no picture size");
        return false;
    }
    UpdateParameters(false);
    ReinitBuffers();
    LOG("h264: stream %ux%u, header consumed %u bytes, display buffers %zu", s_dec_op.u4_pic_wd, s_dec_op.u4_pic_ht,
        numByteConsumed, m_displayBuf.size());
    return true;
}

void H264Decoder::ReinitBuffers() {
    ivd_ctl_getbufinfo_ip_t s_ctl_ip{};
    ivd_ctl_getbufinfo_op_t s_ctl_op{};
    s_ctl_ip.e_cmd = IVD_CMD_VIDEO_CTL;
    s_ctl_ip.e_sub_cmd = IVD_CMD_CTL_GETBUFINFO;
    s_ctl_ip.u4_size = sizeof(ivd_ctl_getbufinfo_ip_t);
    s_ctl_op.u4_size = sizeof(ivd_ctl_getbufinfo_op_t);

    WORD32 status = ih264d_api_function((iv_obj_t*)m_codecCtx, &s_ctl_ip, &s_ctl_op);
    if (status != 0) {
        LOG("h264: GETBUFINFO failed (%d)", status);
        return;
    }

    m_displayBuf.clear();
    for (uint32_t i = 0; i < s_ctl_op.u4_num_disp_bufs; i++) {
        m_displayBuf.emplace_back().resize(s_ctl_op.u4_min_out_buf_size[0] + s_ctl_op.u4_min_out_buf_size[1]);
    }

    ivd_set_display_frame_ip_t s_set_display_frame_ip{};
    ivd_set_display_frame_op_t s_set_display_frame_op{};
    s_set_display_frame_ip.e_cmd = IVD_CMD_SET_DISPLAY_FRAME;
    s_set_display_frame_ip.u4_size = sizeof(ivd_set_display_frame_ip_t);
    s_set_display_frame_op.u4_size = sizeof(ivd_set_display_frame_op_t);
    s_set_display_frame_ip.num_disp_bufs = s_ctl_op.u4_num_disp_bufs;

    for (uint32_t i = 0; i < s_ctl_op.u4_num_disp_bufs && i < IVD_VIDDEC_MAX_IO_BUFFERS; i++) {
        s_set_display_frame_ip.s_disp_buffer[i].u4_num_bufs = 2;
        s_set_display_frame_ip.s_disp_buffer[i].u4_min_out_buf_size[0] = s_ctl_op.u4_min_out_buf_size[0];
        s_set_display_frame_ip.s_disp_buffer[i].u4_min_out_buf_size[1] = s_ctl_op.u4_min_out_buf_size[1];
        s_set_display_frame_ip.s_disp_buffer[i].pu1_bufs[0] = m_displayBuf[i].data() + 0;
        s_set_display_frame_ip.s_disp_buffer[i].pu1_bufs[1] =
            m_displayBuf[i].data() + s_ctl_op.u4_min_out_buf_size[0];
    }

    status = ih264d_api_function((iv_obj_t*)m_codecCtx, &s_set_display_frame_ip, &s_set_display_frame_op);
    if (status != 0) LOG("h264: SET_DISPLAY_FRAME failed (%d)", status);

    for (uint32_t i = 0; i < s_ctl_op.u4_num_disp_bufs; i++) ReleaseDisplayBuffer(i);
}

void H264Decoder::ReleaseDisplayBuffer(uint32_t dispBufId) {
    ivd_rel_display_frame_ip_t s_video_rel_disp_ip{};
    ivd_rel_display_frame_op_t s_video_rel_disp_op{};
    s_video_rel_disp_ip.e_cmd = IVD_CMD_REL_DISPLAY_FRAME;
    s_video_rel_disp_ip.u4_size = sizeof(ivd_rel_display_frame_ip_t);
    s_video_rel_disp_op.u4_size = sizeof(ivd_rel_display_frame_op_t);
    s_video_rel_disp_ip.u4_disp_buf_id = dispBufId;
    WORD32 status = ih264d_api_function((iv_obj_t*)m_codecCtx, &s_video_rel_disp_ip, &s_video_rel_disp_op);
    if (status != 0) LOG("h264: REL_DISPLAY_FRAME(%u) failed (%d)", dispBufId, status);
}

void H264Decoder::ResetDecoder() {
    ivd_ctl_reset_ip_t s_ctl_ip{};
    ivd_ctl_reset_op_t s_ctl_op{};
    s_ctl_ip.e_cmd = IVD_CMD_VIDEO_CTL;
    s_ctl_ip.e_sub_cmd = IVD_CMD_CTL_RESET;
    s_ctl_ip.u4_size = sizeof(ivd_ctl_reset_ip_t);
    s_ctl_op.u4_size = sizeof(ivd_ctl_reset_op_t);
    WORD32 status = ih264d_api_function((iv_obj_t*)m_codecCtx, (void*)&s_ctl_ip, (void*)&s_ctl_op);
    if (status != 0) LOG("h264: RESET failed (%d)", status);
}

void H264Decoder::PushDecodedFrame(void* decOpVoid) {
    ivd_video_decode_op_t& s_dec_op = *(ivd_video_decode_op_t*)decOpVoid;
    uint32_t ts = s_dec_op.u4_ts;
    if (ts >= 32) {
        LOG("h264: ERROR: output frame has invalid ts %u", ts);
        return;
    }
    DecodedSlice& slice = m_slices[ts];
    if (!slice.isUsed) {
        LOG("h264: ERROR: output frame ts %u refers to a free slice", ts);
        return;
    }

    uint32_t imageWidth = s_dec_op.s_disp_frm_buf.u4_y_wd;
    uint32_t imageHeight = s_dec_op.s_disp_frm_buf.u4_y_ht;
    uint8_t* yIn = (uint8_t*)s_dec_op.s_disp_frm_buf.pv_y_buf;
    uint8_t* uvIn = (uint8_t*)s_dec_op.s_disp_frm_buf.pv_u_buf;
    size_t inputStride = s_dec_op.s_disp_frm_buf.u4_y_strd;
    size_t outputStride = (imageWidth + 0xFF) & ~0xFFu;

    // Copy Y then interleaved UV into the guest framebuffer (NV12 with 256-aligned stride).
    uint8_t* bufOut = mem::host(slice.result.imageOutput);
    if (bufOut) {
        uint8_t* yOut = bufOut;
        for (uint32_t row = 0; row < imageHeight; row++) {
            memcpy(yOut, yIn, imageWidth);
            yIn += inputStride;
            yOut += outputStride;
        }
        uint8_t* uvOut = bufOut + outputStride * imageHeight;
        for (uint32_t row = 0; row < imageHeight / 2; row++) {
            memcpy(uvOut, uvIn, imageWidth);
            uvIn += inputStride;
            uvOut += outputStride;
        }
    }

    slice.result.hasFrame = true;
    slice.result.frameWidth = (int32_t)s_dec_op.u4_pic_wd;
    slice.result.frameHeight = (int32_t)s_dec_op.u4_pic_ht;
    slice.result.bytesPerRow = (s_dec_op.u4_pic_wd + 0xFF) & ~0xFFu;
    slice.result.cropEnable = s_dec_op.u1_frame_cropping_flag != 0;
    slice.result.cropTop = s_dec_op.u1_frame_cropping_rect_top_ofst;
    slice.result.cropBottom = s_dec_op.u1_frame_cropping_rect_bottom_ofst;
    slice.result.cropLeft = s_dec_op.u1_frame_cropping_rect_left_ofst;
    slice.result.cropRight = s_dec_op.u1_frame_cropping_rect_right_ofst;

    m_displayQueue.push_back(ts);
    m_outputFrames++;
}

void H264Decoder::DecodeSlice(uint32_t sliceIdx, const uint8_t* data, uint32_t length) {
    if (!m_codecCtx) return;

    if (!m_hasBufferSizeInfo) {
        uint32_t consumed = 0;
        if (!DetermineBufferSizes(data, length, consumed)) {
            LOG("h264: unable to determine picture size; dropping input (%u bytes)", length);
            m_decodeErrors++;
            EnqueueEmptyResult(sliceIdx);
            return;
        }
        if (consumed > length) consumed = length;
        data += consumed;
        length -= consumed;
        m_hasBufferSizeInfo = true;
    }

    ivd_video_decode_ip_t s_dec_ip{};
    ivd_video_decode_op_t s_dec_op{};
    s_dec_ip.u4_size = sizeof(ivd_video_decode_ip_t);
    s_dec_op.u4_size = sizeof(ivd_video_decode_op_t);
    s_dec_ip.e_cmd = IVD_CMD_VIDEO_DECODE;
    s_dec_ip.u4_ts = sliceIdx;
    s_dec_ip.pv_stream_buffer = (void*)data;
    s_dec_ip.u4_num_Bytes = length;
    s_dec_ip.s_out_buffer.u4_min_out_buf_size[0] = 0;
    s_dec_ip.s_out_buffer.u4_min_out_buf_size[1] = 0;
    s_dec_ip.s_out_buffer.u4_num_bufs = 0;

    WORD32 status = ih264d_api_function((iv_obj_t*)m_codecCtx, &s_dec_ip, &s_dec_op);
    if (status != 0 && (s_dec_op.u4_error_code & 0xFF) == IVD_RES_CHANGED) {
        ResetDecoder();
        m_hasBufferSizeInfo = false;
        LOG("h264: resolution change detected");
        DecodeSlice(sliceIdx, data, length);
        return;
    }
    if (status != 0) {
        m_decodeErrors++;
        LOG("h264: decode failed (status %d, err 0x%08x, %u bytes, slice %u)", status, s_dec_op.u4_error_code, length,
            sliceIdx);
        EnqueueEmptyResult(sliceIdx);
        return;
    }

    if (s_dec_op.u4_output_present) {
        if (s_dec_op.s_disp_frm_buf.u4_y_wd == 1920 && s_dec_op.s_disp_frm_buf.u4_y_ht == 1088)
            s_dec_op.s_disp_frm_buf.u4_y_ht = 1080;
        PushDecodedFrame(&s_dec_op);
        uint32_t bufferId = s_dec_op.u4_disp_buf_id;
        ReleaseDisplayBuffer(bufferId);
    }

    if (s_dec_op.u4_frame_decoded_flag) m_numDecodedFrames++;
}

void H264Decoder::Decode(uint32_t sliceIdx, const uint8_t* data, uint32_t length) {
    if (sliceIdx >= 32) return;
    if (!m_codecCtx) {
        LOG("h264: Decode() with no decoder context");
        EnqueueEmptyResult(sliceIdx);
        return;
    }
    DecodeSlice(sliceIdx, data, length);
}

void H264Decoder::Flush() {
    if (!m_codecCtx) return;

    // set flush mode
    ivd_ctl_flush_ip_t s_video_flush_ip{};
    ivd_ctl_flush_op_t s_video_flush_op{};
    s_video_flush_ip.e_cmd = IVD_CMD_VIDEO_CTL;
    s_video_flush_ip.e_sub_cmd = IVD_CMD_CTL_FLUSH;
    s_video_flush_ip.u4_size = sizeof(ivd_ctl_flush_ip_t);
    s_video_flush_op.u4_size = sizeof(ivd_ctl_flush_op_t);
    WORD32 status = ih264d_api_function((iv_obj_t*)m_codecCtx, &s_video_flush_ip, &s_video_flush_op);
    if (status != 0) LOG("h264: flush failed (%d)", status);

    // drain delayed frames
    for (uint32_t guard = 0; guard < 64; guard++) {
        ivd_video_decode_ip_t s_dec_ip{};
        ivd_video_decode_op_t s_dec_op{};
        s_dec_ip.u4_size = sizeof(ivd_video_decode_ip_t);
        s_dec_op.u4_size = sizeof(ivd_video_decode_op_t);
        s_dec_ip.e_cmd = IVD_CMD_VIDEO_DECODE;
        s_dec_ip.pv_stream_buffer = NULL;
        s_dec_ip.u4_num_Bytes = 0;
        s_dec_ip.s_out_buffer.u4_min_out_buf_size[0] = 0;
        s_dec_ip.s_out_buffer.u4_min_out_buf_size[1] = 0;
        s_dec_ip.s_out_buffer.u4_num_bufs = 0;
        status = ih264d_api_function((iv_obj_t*)m_codecCtx, &s_dec_ip, &s_dec_op);
        if (status != 0) break;
        if (s_dec_op.u4_output_present == 0) continue;
        if (s_dec_op.s_disp_frm_buf.u4_y_wd == 1920 && s_dec_op.s_disp_frm_buf.u4_y_ht == 1088)
            s_dec_op.s_disp_frm_buf.u4_y_ht = 1080;
        PushDecodedFrame(&s_dec_op);
        ReleaseDisplayBuffer(s_dec_op.u4_disp_buf_id);
    }

    for (uint32_t i = 0; i < m_displayBuf.size(); i++) ReleaseDisplayBuffer(i);
}

bool H264Decoder::PopFrame(H264FrameResult& out) {
    if (m_displayQueue.empty()) return false;
    uint32_t idx = m_displayQueue.front();
    m_displayQueue.pop_front();
    if (idx >= 32 || !m_slices[idx].isUsed) {
        LOG("h264: ERROR: display queue references invalid slice %u", idx);
        return false;
    }
    out = m_slices[idx].result;
    m_slices[idx].isUsed = false;
    return true;
}
