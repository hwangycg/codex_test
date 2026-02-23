#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lpcodec.hpp"

static constexpr int kMbBitstreamBufSize = 2048;

typedef struct PFrameContext {
    uint8_t* src_y;
    uint8_t* src_u;
    uint8_t* src_v;
    uint8_t* bitstream;
    FrameBuffer* nzc;
    SBitStringAux bs;
    uint8_t last_mb_qp;
    uint16_t frame_num;
    bool active;
} PFrameContext;

void InitframeSet(frameSetting *frameSet, uint32_t frame_width, uint32_t frame_height,
                  uint8_t global_qp, uint8_t chroma_format_idc){
    frameSet->global_qp = global_qp;
    frameSet->mb_width = (frame_width + 15) / 16;
    frameSet->mb_height = (frame_height + 15)/16;
    frameSet->mb_down_crop_pixel = frameSet->mb_height * 16 - frame_height;
    frameSet->mb_right_crop_pixel = frameSet->mb_width * 16 - frame_width;
    frameSet->mby_size = frameSet->mb_width * frameSet->mb_height * 16 * 16;
    frameSet->chroma_format_idc = (chroma_format_idc == CHROMA_FORMAT_422)
                                  ? CHROMA_FORMAT_422
                                  : CHROMA_FORMAT_420;
    frameSet->chroma_subsample_h = (frameSet->chroma_format_idc == CHROMA_FORMAT_422) ? 1 : 2;
    frameSet->chroma_mb_height = 16 / frameSet->chroma_subsample_h;
    frameSet->chroma_block_rows = frameSet->chroma_mb_height / 4;
    frameSet->chroma_block_count = frameSet->chroma_block_rows * 2;
    frameSet->chroma_mb_size = CHROMA_MB_WIDTH * frameSet->chroma_mb_height;
    frameSet->mbuv_size = frameSet->mb_width * frameSet->mb_height * frameSet->chroma_mb_size;
    frameSet->encode_y = (uint8_t*) malloc(frameSet->mby_size);
    frameSet->encode_u = (uint8_t*) malloc(frameSet->mbuv_size);
    frameSet->encode_v = (uint8_t*) malloc(frameSet->mbuv_size);
    frameSet->bitstream_size = 400 * frameSet->mb_width * frameSet->mb_height *
                               (frameSet->chroma_format_idc == CHROMA_FORMAT_422 ? 2 : 1);
    frameSet->bitstream = (uint8_t*) malloc(frameSet->bitstream_size);
    frameSet->init_qp = global_qp;
    frameSet->init_qs = global_qp;
    frameSet->ChromaQpIndexOffset = 0;
    frameSet->SliceType = I_SLICE;
    frameSet->iLevelIdc = 40; //LevelIdc : Currnet level 4.0. TODO Need improve, Changed by setting
    frameSet->log2_max_frame_num = 15; //15 bit frame num
    frameSet->frame_id = 0;
    frameSet->IdrPicId = 1;
}

void InitBits (SBitStringAux* pBs, const uint8_t* kpBuf) {
  uint8_t* ptr = (uint8_t*)kpBuf;
  pBs->pStartBuf = ptr;
  pBs->pCurBuf   = ptr;
  pBs->iLeftBits = 32;
  pBs->uiCurBits = 0;
}
#define WRITE_BE_32(ptr, val) do { \
        (ptr)[0] = (val) >> 24; \
        (ptr)[1] = (val) >> 16; \
        (ptr)[2] = (val) >>  8; \
        (ptr)[3] = (val) >>  0; \
    } while (0)
void BsWriteBits (PBitStringAux pBitString, int32_t iLen, const uint32_t kuiValue) {
  if (iLen < pBitString->iLeftBits) {
    pBitString->uiCurBits = (pBitString->uiCurBits << iLen) | kuiValue;
    pBitString->iLeftBits -= iLen;
  } else {
    iLen -= pBitString->iLeftBits;
    pBitString->uiCurBits = (pBitString->uiCurBits << pBitString->iLeftBits) | (kuiValue >> iLen);
    WRITE_BE_32 (pBitString->pCurBuf, pBitString->uiCurBits);
    pBitString->pCurBuf += 4;
    pBitString->uiCurBits = kuiValue & ((1 << iLen) - 1);
    pBitString->iLeftBits = 32 - iLen;
  }
}
void BsWriteOneBit (PBitStringAux pBitString, const uint32_t kuiValue) { BsWriteBits (pBitString, 1, kuiValue);}
void BsFlush (PBitStringAux pBitString) {
  WRITE_BE_32 (pBitString->pCurBuf, pBitString->uiCurBits << pBitString->iLeftBits);
  pBitString->pCurBuf += 4 - pBitString->iLeftBits / 8;
  pBitString->iLeftBits = 32;
  pBitString->uiCurBits = 0;
}
void BsWriteUE (PBitStringAux pBitString, const uint32_t kuiValue) {
  uint32_t iTmpValue = kuiValue + 1;
  if (256 > kuiValue) {
    BsWriteBits (pBitString, g_kuiGolombUELength[kuiValue], kuiValue + 1);
  } else {
    uint32_t n = 0;
    if (iTmpValue & 0xffff0000) {
      iTmpValue >>= 16;
      n += 16;
    }
    if (iTmpValue & 0xff00) {
      iTmpValue >>= 8;
      n += 8;
    }
    n += (g_kuiGolombUELength[iTmpValue - 1] >> 1);
    BsWriteBits (pBitString, (n << 1) + 1, kuiValue + 1);
  }
}
void BsWriteSE (PBitStringAux pBitString, const int32_t kiValue) {
  uint32_t iTmpValue;
  if (0 == kiValue) {
    BsWriteOneBit (pBitString, 1);
  } else if (0 < kiValue) {
    iTmpValue = (kiValue << 1) - 1;
    BsWriteUE (pBitString, iTmpValue);
  } else {
    iTmpValue = ((-kiValue) << 1);
    BsWriteUE (pBitString, iTmpValue);
  }
}
void NAL_SPS(SBitStringAux* pBs, FILE *bsptr, frameSetting *frameSet, bool is_IDR){
    uint8_t nal_head[5] = {0, 0, 0, 1, 0x67};
    uint8_t profile_idc = (frameSet->chroma_format_idc == CHROMA_FORMAT_422) ? 122 : 0x42;
    uint8_t constraint = (frameSet->chroma_format_idc == CHROMA_FORMAT_422) ? 0x00 : 0xC0;
    fwrite(nal_head, 1, 5, bsptr);            //SPS Head
    BsWriteBits(pBs, 8, profile_idc);         // profile_idc
    BsWriteBits(pBs, 8, constraint);          // constraint flags
    BsWriteBits (pBs, 8, frameSet->iLevelIdc);          //LevelIdc : Currnet level 4.0. TODO Need improve, Changed by setting
    BsWriteUE(pBs, 0);                        // seq_parameter_set_id
    if (profile_idc >= 100) {
        BsWriteUE(pBs, frameSet->chroma_format_idc); // chroma_format_idc
        if (frameSet->chroma_format_idc == 3)
            BsWriteOneBit(pBs, 0); // separate_colour_plane_flag
        BsWriteUE(pBs, 0);         // bit_depth_luma_minus8
        BsWriteUE(pBs, 0);         // bit_depth_chroma_minus8
        BsWriteOneBit(pBs, 0);     // qpprime_y_zero_transform_bypass_flag
        BsWriteOneBit(pBs, 0);     // seq_scaling_matrix_present_flag
    }
    BsWriteUE (pBs, frameSet->log2_max_frame_num - 4);  // log2_max_frame_num_minus4
    BsWriteUE (pBs, 2);                       // pic_order_cnt_type
    BsWriteUE (pBs, 1);                       // max_num_ref_frames
    BsWriteOneBit (pBs, 0);                   //gaps_in_frame_numvalue_allowed_flag
    BsWriteUE (pBs, frameSet->mb_width - 1);           // pic_width_in_mbs_minus1
    BsWriteUE (pBs, frameSet->mb_height - 1);          // pic_height_in_map_units_minus1
    BsWriteOneBit (pBs, true/*pSps->bFrameMbsOnlyFlag*/);  // bFrameMbsOnlyFlag
    BsWriteOneBit (pBs, (frameSet->iLevelIdc >= 30)/*pSps->bDirect8x8InferenceFlag*/);       // direct_8x8_inference_flag
    const bool has_crop = (frameSet->mb_down_crop_pixel != 0) || (frameSet->mb_right_crop_pixel != 0);
    BsWriteOneBit (pBs, has_crop); // bFrameCroppingFlag
    if (has_crop) {
        int crop_unit_x = 1;
        int crop_unit_y = 1;
        if (frameSet->chroma_format_idc == CHROMA_FORMAT_420) {
            crop_unit_x = 2;
            crop_unit_y = 2;
        } else if (frameSet->chroma_format_idc == CHROMA_FORMAT_422) {
            crop_unit_x = 2;
            crop_unit_y = 1;
        }
        BsWriteUE (pBs, 0);         // frame_crop_left_offset
        BsWriteUE (pBs, frameSet->mb_right_crop_pixel / crop_unit_x); // frame_crop_right_offset
        BsWriteUE (pBs, 0);          // frame_crop_top_offset
        BsWriteUE (pBs, frameSet->mb_down_crop_pixel / crop_unit_y);       // frame_crop_bottom_offset
    }
    if (is_IDR) {
        BsWriteOneBit (pBs, true);   // vui_parameters_present_flag
        BsWriteOneBit (pBs, false); //aspect_ratio_info_present_flag
        BsWriteOneBit (pBs, false); //overscan_info_present_flag
        BsWriteOneBit (pBs, false); //Disable video_signal_type_present_flag
        BsWriteOneBit (pBs, false); //chroma_loc_info_present_flag
        BsWriteOneBit (pBs, false); //timing_info_present_flag
        BsWriteOneBit (pBs, false); //nal_hrd_parameters_present_flag
        BsWriteOneBit (pBs, false); //vcl_hrd_parameters_present_flag
        BsWriteOneBit (pBs, false); //pic_struct_present_flag
        BsWriteOneBit (pBs, true); //bitstream_restriction_flag
        BsWriteOneBit (pBs, true); //motion_vectors_over_pic_boundaries_flag
        BsWriteUE (pBs, 0); //max_bytes_per_pic_denom
        BsWriteUE (pBs, 0); //max_bits_per_mb_denom
        BsWriteUE (pBs, 16); //log2_max_mv_length_horizontal
        BsWriteUE (pBs, 16); //log2_max_mv_length_vertical
        BsWriteUE (pBs, 0); //max_num_reorder_frames
        BsWriteUE (pBs, 1); //max_dec_frame_buffering
    } else {
        BsWriteOneBit (pBs, false);
    }

    BsWriteOneBit (pBs, 1);
    BsFlush (pBs);
    uint8_t *pSrcPointer = pBs->pStartBuf;
    int32_t iZeroCount   = 0;
    while (pSrcPointer < pBs->pCurBuf) {
        if (iZeroCount == 2 && *pSrcPointer <= 3) {
        //add the code 03
        uint8_t three = 0x3;
        fwrite(&three, 1, 1, bsptr);
        iZeroCount = 0;
        }
        if (*pSrcPointer == 0) {
        ++ iZeroCount;
        } else {
        iZeroCount = 0;
        }
        fwrite(pSrcPointer++, 1, 1, bsptr);
    }
}
void AddPadding(frameSetting *frameSet){
    if((frameSet->mb_down_crop_pixel) != 0){
        uint32_t pady_size = frameSet->mb_down_crop_pixel * (frameSet->mb_width * 16);
        uint32_t paduv_height = frameSet->mb_down_crop_pixel / frameSet->chroma_subsample_h;
        uint32_t paduv_size = paduv_height * (frameSet->mb_width * CHROMA_MB_WIDTH);
        memset(&frameSet->encode_y[frameSet->mby_size - pady_size], 0, pady_size);
        memset(&frameSet->encode_u[frameSet->mbuv_size - paduv_size], 128, paduv_size);
        memset(&frameSet->encode_v[frameSet->mbuv_size - paduv_size], 128, paduv_size);
    }
}
static void LoadLumaMb(const frameSetting* frameSet, int mb_x, int mb_y, uint8_t* dst) {
    const uint32_t src_width = frameSet->mb_width * 16 - frameSet->mb_right_crop_pixel;
    const uint32_t src_height = frameSet->mb_height * 16 - frameSet->mb_down_crop_pixel;
    const uint32_t mb_x_pix = (uint32_t)mb_x * 16;
    const uint32_t mb_y_pix = (uint32_t)mb_y * 16;
    for (uint32_t row = 0; row < 16; row++) {
        uint8_t *dst_row = dst + row * 16;
        uint32_t src_y = mb_y_pix + row;
        if (src_y >= src_height || mb_x_pix >= src_width) {
            memset(dst_row, 0, 16);
            continue;
        }
        uint32_t remaining = src_width - mb_x_pix;
        uint32_t copy = (remaining >= 16) ? 16 : remaining;
        memcpy(dst_row, frameSet->encode_y + src_y * src_width + mb_x_pix, copy);
        if (copy < 16)
            memset(dst_row + copy, 0, 16 - copy);
    }
}
static void LoadChromaMb(const frameSetting* frameSet, int mb_x, int mb_y, uint8_t* dst,
                         const uint8_t* src_plane) {
    const uint32_t src_width = (frameSet->mb_width * 16 - frameSet->mb_right_crop_pixel) / 2;
    const uint32_t src_height =
        (frameSet->mb_height * 16 - frameSet->mb_down_crop_pixel) / frameSet->chroma_subsample_h;
    const uint32_t mb_x_pix = (uint32_t)mb_x * CHROMA_MB_WIDTH;
    const uint32_t mb_y_pix = (uint32_t)mb_y * frameSet->chroma_mb_height;
    for (uint32_t row = 0; row < frameSet->chroma_mb_height; row++) {
        uint8_t *dst_row = dst + row * CHROMA_MB_WIDTH;
        uint32_t src_y = mb_y_pix + row;
        if (src_y >= src_height || mb_x_pix >= src_width) {
            memset(dst_row, 128, CHROMA_MB_WIDTH);
            continue;
        }
        uint32_t remaining = src_width - mb_x_pix;
        uint32_t copy = (remaining >= CHROMA_MB_WIDTH) ? CHROMA_MB_WIDTH : remaining;
        memcpy(dst_row, src_plane + src_y * src_width + mb_x_pix, copy);
        if (copy < CHROMA_MB_WIDTH)
            memset(dst_row + copy, 128, CHROMA_MB_WIDTH - copy);
    }
}
static void LoadLumaMbFromSrc(const frameSetting* frameSet, const uint8_t* src,
                              int mb_x, int mb_y, uint8_t* dst) {
    const uint32_t src_width = frameSet->mb_width * 16 - frameSet->mb_right_crop_pixel;
    const uint32_t src_height = frameSet->mb_height * 16 - frameSet->mb_down_crop_pixel;
    const uint32_t mb_x_pix = (uint32_t)mb_x * 16;
    const uint32_t mb_y_pix = (uint32_t)mb_y * 16;
    for (uint32_t row = 0; row < 16; row++) {
        uint8_t *dst_row = dst + row * 16;
        uint32_t src_y = mb_y_pix + row;
        if (src_y >= src_height || mb_x_pix >= src_width) {
            memset(dst_row, 0, 16);
            continue;
        }
        uint32_t remaining = src_width - mb_x_pix;
        uint32_t copy = (remaining >= 16) ? 16 : remaining;
        memcpy(dst_row, src + src_y * src_width + mb_x_pix, copy);
        if (copy < 16)
            memset(dst_row + copy, 0, 16 - copy);
    }
}
static void LoadChromaMbFromSrc(const frameSetting* frameSet, const uint8_t* src,
                                int mb_x, int mb_y, uint8_t* dst) {
    const uint32_t src_width = (frameSet->mb_width * 16 - frameSet->mb_right_crop_pixel) / 2;
    const uint32_t src_height =
        (frameSet->mb_height * 16 - frameSet->mb_down_crop_pixel) / frameSet->chroma_subsample_h;
    const uint32_t mb_x_pix = (uint32_t)mb_x * CHROMA_MB_WIDTH;
    const uint32_t mb_y_pix = (uint32_t)mb_y * frameSet->chroma_mb_height;
    for (uint32_t row = 0; row < frameSet->chroma_mb_height; row++) {
        uint8_t *dst_row = dst + row * CHROMA_MB_WIDTH;
        uint32_t src_y = mb_y_pix + row;
        if (src_y >= src_height || mb_x_pix >= src_width) {
            memset(dst_row, 128, CHROMA_MB_WIDTH);
            continue;
        }
        uint32_t remaining = src_width - mb_x_pix;
        uint32_t copy = (remaining >= CHROMA_MB_WIDTH) ? CHROMA_MB_WIDTH : remaining;
        memcpy(dst_row, src + src_y * src_width + mb_x_pix, copy);
        if (copy < CHROMA_MB_WIDTH)
            memset(dst_row + copy, 128, CHROMA_MB_WIDTH - copy);
    }
}
void NAL_PPS(SBitStringAux* pBs, FILE *bsptr, frameSetting *frameSet){
    uint8_t nal_head[5] = {0, 0, 0, 1, 0x68};
    fwrite(nal_head, 1, 5, bsptr);            //SPS Head
    BsWriteUE(pBs, 0);                        //iPpsId
    BsWriteUE(pBs, 0);                        //iSpsId
    BsWriteOneBit(pBs, 0);                    //EntropyCodingMode 0 : CAVLC, 1 : CABAC
    BsWriteOneBit(pBs, 0);                    //bPicOrderPresentFlag
    BsWriteUE (pBs, 0);                       //DISABLE_FMO_FEATURE
    BsWriteUE (pBs, 0/*pPps->uiNumRefIdxL0Active - 1*/);
    BsWriteUE (pBs, 0/*pPps->uiNumRefIdxL1Active - 1*/);
    BsWriteOneBit (pBs, false/*pPps->bWeightedPredFlag*/);
    BsWriteBits (pBs, 2, 0/*pPps->uiWeightedBiPredIdc*/);

    BsWriteSE (pBs, frameSet->init_qp - 26);
    BsWriteSE (pBs, frameSet->init_qs - 26);
    BsWriteSE (pBs, frameSet->ChromaQpIndexOffset);
    BsWriteOneBit (pBs, 1); //Deblocking filter disable
    BsWriteOneBit (pBs, false/*pPps->bConstainedIntraPredFlag*/);
    BsWriteOneBit (pBs, false/*pPps->bRedundantPicCntPresentFlag*/);
    if (frameSet->chroma_format_idc == CHROMA_FORMAT_422) {
        BsWriteOneBit(pBs, 0); //transform_8x8_mode_flag
        BsWriteOneBit(pBs, 0); //pic_scaling_matrix_present_flag
        BsWriteSE(pBs, 0);     //second_chroma_qp_index_offset
    }

    BsWriteOneBit (pBs, 1);
    BsFlush (pBs);
    uint8_t *pSrcPointer = pBs->pStartBuf;
    int32_t iZeroCount   = 0;
    while (pSrcPointer < pBs->pCurBuf) {
        if (iZeroCount == 2 && *pSrcPointer <= 3) {
        //add the code 03
        uint8_t three = 0x3;
        fwrite(&three, 1, 1, bsptr);
        iZeroCount = 0;
        }
        if (*pSrcPointer == 0) {
        ++ iZeroCount;
        } else {
        iZeroCount = 0;
        }
        fwrite(pSrcPointer++, 1, 1, bsptr);
    }
}
int kvsad (uint8_t *vs1, uint8_t *vs2, int num) { 
    uint32_t sum = 0; 
    for(int i = 0; i < num;i++)
        sum += WELS_ABS(vs1[i] - vs2[i]); 
    return sum; 
} 
void LumaI16x16PredDcLeft (uint8_t* pPred, uint8_t* pRef) {
    int32_t iSum = 0;
    for(int i = 0;i < 16;i++)
        iSum += pRef[i];
    uint8_t iMean = (8 + iSum) >> 4;
    memset (pPred, iMean, 256);
}
void LumaI16x16PredH (uint8_t* pPred, uint8_t* pRef) {
    for(int i = 0; i < 16;i++)
        for(int v = 0;v < 16;v++)
            pPred[v+i*16] = pRef[i];
}
void LumaI16x16PredDcTop (uint8_t* pPred, uint8_t* pRef) {
    int32_t iSum = 0;
    for(int i = 0;i < 16;i++)
        iSum += pRef[i];
    uint8_t iMean = (8 + iSum) >> 4;
    memset (pPred, iMean, 256);
}
void LumaI16x16PredV (uint8_t* pPred, uint8_t* pRef) {
    for(int i = 0;i < 16;i++)
        memcpy(pPred + i * 16, pRef, 16);
}
void LumaI16x16PredDc (uint8_t* pPred, uint8_t* pRefT, uint8_t* pRefL) {
    int32_t iSum = 0;
    for(int i = 0;i < 16;i++)
        iSum += pRefT[i] + pRefL[i];
    uint8_t iMean = (16 + iSum) >> 5;
    memset (pPred, iMean, 256);
}
static void I4x4PredV (uint8_t* pPred, const uint8_t* top) {
    for (int y = 0; y < 4; y++) {
        for (int x = 0; x < 4; x++)
            pPred[y * 4 + x] = top[x];
    }
}
static void I4x4PredH (uint8_t* pPred, const uint8_t* left) {
    for (int y = 0; y < 4; y++) {
        for (int x = 0; x < 4; x++)
            pPred[y * 4 + x] = left[y];
    }
}
static void I4x4PredDc (uint8_t* pPred, const uint8_t* top, const uint8_t* left,
                        bool have_top, bool have_left) {
    uint8_t dc = 0x80;
    if (have_top && have_left) {
        int sum = 0;
        for (int i = 0; i < 4; i++)
            sum += top[i] + left[i];
        dc = (sum + 4) >> 3;
    } else if (have_top) {
        int sum = 0;
        for (int i = 0; i < 4; i++)
            sum += top[i];
        dc = (sum + 2) >> 2;
    } else if (have_left) {
        int sum = 0;
        for (int i = 0; i < 4; i++)
            sum += left[i];
        dc = (sum + 2) >> 2;
    }
    for (int i = 0; i < 16; i++)
        pPred[i] = dc;
}
static void I4x4PredDDL (uint8_t* pPred, const uint8_t* top) {
    uint8_t ddl0 = (2 + top[0] + (top[1] << 1) + top[2]) >> 2;
    uint8_t ddl1 = (2 + top[1] + (top[2] << 1) + top[3]) >> 2;
    uint8_t ddl2 = (2 + top[2] + (top[3] << 1) + top[4]) >> 2;
    uint8_t ddl3 = (2 + top[3] + (top[4] << 1) + top[5]) >> 2;
    uint8_t ddl4 = (2 + top[4] + (top[5] << 1) + top[6]) >> 2;
    uint8_t ddl5 = (2 + top[5] + (top[6] << 1) + top[7]) >> 2;
    uint8_t ddl6 = (2 + top[6] + (top[7] << 1) + top[7]) >> 2;
    pPred[0] = ddl0;
    pPred[1] = pPred[4] = ddl1;
    pPred[2] = pPred[5] = pPred[8] = ddl2;
    pPred[3] = pPred[6] = pPred[9] = pPred[12] = ddl3;
    pPred[7] = pPred[10] = pPred[13] = ddl4;
    pPred[11] = pPred[14] = ddl5;
    pPred[15] = ddl6;
}
static void I4x4PredDDR (uint8_t* pPred, const uint8_t* top, const uint8_t* left, uint8_t top_left) {
    uint8_t ddr0 = (1 + top_left + left[0] + 1 + top_left + top[0]) >> 2;
    uint8_t ddr1 = (1 + top_left + top[0] + 1 + top[0] + top[1]) >> 2;
    uint8_t ddr2 = (1 + top[0] + top[1] + 1 + top[1] + top[2]) >> 2;
    uint8_t ddr3 = (1 + top[1] + top[2] + 1 + top[2] + top[3]) >> 2;
    uint8_t ddr4 = (1 + top_left + left[0] + 1 + left[0] + left[1]) >> 2;
    uint8_t ddr5 = (1 + left[0] + left[1] + 1 + left[1] + left[2]) >> 2;
    uint8_t ddr6 = (1 + left[1] + left[2] + 1 + left[2] + left[3]) >> 2;
    pPred[0] = pPred[5] = pPred[10] = pPred[15] = ddr0;
    pPred[1] = pPred[6] = pPred[11] = ddr1;
    pPred[2] = pPred[7] = ddr2;
    pPred[3] = ddr3;
    pPred[4] = pPred[9] = pPred[14] = ddr4;
    pPred[8] = pPred[13] = ddr5;
    pPred[12] = ddr6;
}
static void I4x4PredVR (uint8_t* pPred, const uint8_t* top, const uint8_t* left, uint8_t top_left) {
    uint8_t vr0 = (1 + top_left + top[0]) >> 1;
    uint8_t vr1 = (1 + top[0] + top[1]) >> 1;
    uint8_t vr2 = (1 + top[1] + top[2]) >> 1;
    uint8_t vr3 = (1 + top[2] + top[3]) >> 1;
    uint8_t vr4 = (2 + left[0] + (top_left << 1) + top[0]) >> 2;
    uint8_t vr5 = (2 + top_left + (top[0] << 1) + top[1]) >> 2;
    uint8_t vr6 = (2 + top[0] + (top[1] << 1) + top[2]) >> 2;
    uint8_t vr7 = (2 + top[1] + (top[2] << 1) + top[3]) >> 2;
    uint8_t vr8 = (2 + top_left + (left[0] << 1) + left[1]) >> 2;
    uint8_t vr9 = (2 + left[0] + (left[1] << 1) + left[2]) >> 2;
    pPred[0] = pPred[9] = vr0;
    pPred[1] = pPred[10] = vr1;
    pPred[2] = pPred[11] = vr2;
    pPred[3] = vr3;
    pPred[4] = pPred[13] = vr4;
    pPred[5] = pPred[14] = vr5;
    pPred[6] = pPred[15] = vr6;
    pPred[7] = vr7;
    pPred[8] = vr8;
    pPred[12] = vr9;
}
static void I4x4PredHD (uint8_t* pPred, const uint8_t* top, const uint8_t* left, uint8_t top_left) {
    uint8_t hd0 = (1 + top_left + left[0]) >> 1;
    uint8_t hd1 = (2 + left[0] + (top_left << 1) + top[0]) >> 2;
    uint8_t hd2 = (2 + top_left + (top[0] << 1) + top[1]) >> 2;
    uint8_t hd3 = (2 + top[0] + (top[1] << 1) + top[2]) >> 2;
    uint8_t hd4 = (1 + left[0] + left[1]) >> 1;
    uint8_t hd5 = (2 + top_left + (left[0] << 1) + left[1]) >> 2;
    uint8_t hd6 = (1 + left[1] + left[2]) >> 1;
    uint8_t hd7 = (2 + left[0] + (left[1] << 1) + left[2]) >> 2;
    uint8_t hd8 = (1 + left[2] + left[3]) >> 1;
    uint8_t hd9 = (2 + left[1] + (left[2] << 1) + left[3]) >> 2;
    pPred[0] = pPred[6] = hd0;
    pPred[1] = pPred[7] = hd1;
    pPred[2] = hd2;
    pPred[3] = hd3;
    pPred[4] = pPred[10] = hd4;
    pPred[5] = pPred[11] = hd5;
    pPred[8] = pPred[14] = hd6;
    pPred[9] = pPred[15] = hd7;
    pPred[12] = hd8;
    pPred[13] = hd9;
}
static void I4x4PredVL (uint8_t* pPred, const uint8_t* top) {
    uint8_t vl0 = (1 + top[0] + top[1]) >> 1;
    uint8_t vl1 = (1 + top[1] + top[2]) >> 1;
    uint8_t vl2 = (1 + top[2] + top[3]) >> 1;
    uint8_t vl3 = (1 + top[3] + top[4]) >> 1;
    uint8_t vl4 = (1 + top[4] + top[5]) >> 1;
    uint8_t vl5 = (2 + top[0] + (top[1] << 1) + top[2]) >> 2;
    uint8_t vl6 = (2 + top[1] + (top[2] << 1) + top[3]) >> 2;
    uint8_t vl7 = (2 + top[2] + (top[3] << 1) + top[4]) >> 2;
    uint8_t vl8 = (2 + top[3] + (top[4] << 1) + top[5]) >> 2;
    uint8_t vl9 = (2 + top[4] + (top[5] << 1) + top[6]) >> 2;
    pPred[0] = vl0;
    pPred[1] = pPred[8] = vl1;
    pPred[2] = pPred[9] = vl2;
    pPred[3] = pPred[10] = vl3;
    pPred[4] = vl5;
    pPred[5] = pPred[12] = vl6;
    pPred[6] = pPred[13] = vl7;
    pPred[7] = pPred[14] = vl8;
    pPred[11] = vl4;
    pPred[15] = vl9;
}
static void I4x4PredHU (uint8_t* pPred, const uint8_t* left) {
    uint16_t l01 = 1 + left[0] + left[1];
    uint16_t l12 = 1 + left[1] + left[2];
    uint16_t l23 = 1 + left[2] + left[3];
    uint8_t hu0 = (uint8_t)(l01 >> 1);
    uint8_t hu1 = (uint8_t)((l01 + l12) >> 2);
    uint8_t hu2 = (uint8_t)(l12 >> 1);
    uint8_t hu3 = (uint8_t)((l12 + l23) >> 2);
    uint8_t hu4 = (uint8_t)(l23 >> 1);
    uint8_t hu5 = (uint8_t)((1 + l23 + (left[3] << 1)) >> 2);
    pPred[0] = hu0;
    pPred[1] = hu1;
    pPred[2] = pPred[4] = hu2;
    pPred[3] = pPred[5] = hu3;
    pPred[6] = pPred[8] = hu4;
    pPred[7] = pPred[9] = hu5;
    for (int i = 10; i < 16; i++)
        pPred[i] = left[3];
}
uint8_t WelsClip1 (int32_t iX) {
  return (uint8_t) (((iX) & ~255) ? (- (iX) >> 31) : (iX));
}
void LumaI16x16PredPlane (uint8_t* pPred, uint8_t* pRefT, uint8_t* pRefL) {
    uint8_t vs1[33];
    for(int i = 0; i< 17;i++)
        vs1[i] = pRefT[-1+i];
    for(int i = 0; i< 16;i++)
        vs1[i+17] = pRefL[i];
    int32_t iLTshift = 0, iTopshift = 0, iLeftshift = 0, iTopSum = 0, iLeftSum = 0;
    int32_t i, j;
    uint8_t* pTop = &vs1[1];
    uint8_t* pLeft = &vs1[17];
    for (i = 0 ; i < 7 ; i ++) {
        iTopSum += (i + 1) * (pTop[8 + i] - pTop[6 - i]);
        iLeftSum += (i + 1) * (pLeft[ (8 + i)] - pLeft[ (6 - i)]);
    }
    iTopSum += (8) * (pTop[15] - pTop[-1]);
    iLeftSum += (8) * (pLeft[ 15] - vs1[0]);
    iLTshift = (pLeft[15] + pTop[15]) << 4;
    iTopshift = (5 * iTopSum + 32) >> 6;
    iLeftshift = (5 * iLeftSum + 32) >> 6;
    for (i = 0 ; i < 16 ; i ++) {
        for (j = 0 ; j < 16 ; j ++) {
        pPred[i*16+j] = WelsClip1 ((iLTshift + iTopshift * (j - 7) + iLeftshift * (i - 7) + 16) >> 5);
        }
    }
}
void DctT4_c (int16_t* pDct, uint8_t* pPixel1, int32_t iStride1, uint8_t* pPixel2, int32_t iStride2) {
  int16_t i, pData[16], s[4];
  for (i = 0 ; i < 16 ; i += 4) {
    const int32_t kiI1 = 1 + i;
    const int32_t kiI2 = 2 + i;
    const int32_t kiI3 = 3 + i;
    pData[i ] = pPixel1[0] - pPixel2[0];
    pData[kiI1] = pPixel1[1] - pPixel2[1];
    pData[kiI2] = pPixel1[2] - pPixel2[2];
    pData[kiI3] = pPixel1[3] - pPixel2[3];
    pPixel1 += iStride1;
    pPixel2 += iStride2;
    /*horizontal transform */
    s[0] = pData[i] + pData[kiI3];
    s[3] = pData[i] - pData[kiI3];
    s[1] = pData[kiI1] + pData[kiI2];
    s[2] = pData[kiI1] - pData[kiI2];
    pDct[i ]   = s[0] + s[1];
    pDct[kiI2] = s[0] - s[1];
    pDct[kiI1] = (s[3] * (1 << 1)) + s[2];
    pDct[kiI3] = s[3] - (s[2] * (1 << 1));
  }
  /* vertical transform */
  for (i = 0 ; i < 4 ; i ++) {
    const int32_t kiI4  = 4 + i;
    const int32_t kiI8  = 8 + i;
    const int32_t kiI12 = 12 + i;
    s[0] = pDct[i ] + pDct[kiI12];
    s[3] = pDct[i ] - pDct[kiI12];
    s[1] = pDct[kiI4] + pDct[kiI8 ];
    s[2] = pDct[kiI4] - pDct[kiI8 ];
    pDct[i  ]   = s[0] + s[1];
    pDct[kiI8 ] = s[0] - s[1];
    pDct[kiI4 ] = (s[3] * (1 << 1)) + s[2];
    pDct[kiI12] = s[3] - (s[2] * (1 << 1));
  }
}
void DctFourT4_c (int16_t* pDct, uint8_t* pPixel1, int32_t iStride1, uint8_t* pPixel2, int32_t iStride2) {
  int32_t stride_1 = iStride1 << 2;
  int32_t stride_2 = iStride2 << 2;
  DctT4_c (pDct,      &pPixel1[0],            iStride1, &pPixel2[0],            iStride2);
  DctT4_c (pDct + 16, &pPixel1[4],            iStride1, &pPixel2[4],            iStride2);
  DctT4_c (pDct + 32, &pPixel1[stride_1    ], iStride1, &pPixel2[stride_2    ], iStride2);
  DctT4_c (pDct + 48, &pPixel1[stride_1 + 4], iStride1, &pPixel2[stride_2 + 4], iStride2);
}
void DctMb (int16_t* pRes, uint8_t* pEncMb, int32_t iEncStride, uint8_t* pBestPred) {
  DctFourT4_c (pRes,       pEncMb,                      iEncStride, pBestPred,       16);
  DctFourT4_c (pRes + 64,  pEncMb + 8,                  iEncStride, pBestPred + 8,   16);
  DctFourT4_c (pRes + 128, pEncMb + 8 * iEncStride,     iEncStride, pBestPred + 128, 16);
  DctFourT4_c (pRes + 192, pEncMb + 8 * iEncStride + 8, iEncStride, pBestPred + 136, 16);
}
void WelsHadamardT4Dc_c (int16_t* pLumaDc, int16_t* pDct) {
  int32_t p[16], s[4];
  int32_t i, iIdx;
  for (i = 0 ; i < 16 ; i += 4) {
    iIdx = ((i & 0x08) << 4) + ((i & 0x04) << 3);
    s[0] = pDct[iIdx ]     + pDct[iIdx + 80];
    s[3] = pDct[iIdx ]     - pDct[iIdx + 80];
    s[1] = pDct[iIdx + 16] + pDct[iIdx + 64];
    s[2] = pDct[iIdx + 16] - pDct[iIdx + 64];
    p[i  ]   = s[0] + s[1];
    p[i + 2] = s[0] - s[1];
    p[i + 1] = s[3] + s[2];
    p[i + 3] = s[3] - s[2];
  }
  for (i = 0 ; i < 4 ; i ++) {
    s[0] = p[i ]    + p[i + 12];
    s[3] = p[i ]    - p[i + 12];
    s[1] = p[i + 4] + p[i + 8];
    s[2] = p[i + 4] - p[i + 8];
    pLumaDc[i  ]    = WELS_CLIP3 ((s[0] + s[1] + 1) >> 1, -32768, 32767);
    pLumaDc[i + 8 ] = WELS_CLIP3 ((s[0] - s[1] + 1) >> 1, -32768, 32767);
    pLumaDc[i + 4 ] = WELS_CLIP3 ((s[3] + s[2] + 1) >> 1, -32768, 32767);
    pLumaDc[i + 12] = WELS_CLIP3 ((s[3] - s[2] + 1) >> 1, -32768, 32767);
  }
}
void WelsQuant4x4Dc_c (int16_t* pDct, int16_t iFF,  int16_t iMF) {
  int32_t i, iSign;
  for (i = 0; i < 16; i += 4) {
    iSign = WELS_SIGN (pDct[i]);
    pDct[i] = WELS_NEW_QUANT (pDct[i], iFF, iMF);
    iSign = WELS_SIGN (pDct[i + 1]);
    pDct[i + 1] = WELS_NEW_QUANT (pDct[i + 1], iFF, iMF);
    iSign = WELS_SIGN (pDct[i + 2]);
    pDct[i + 2] = WELS_NEW_QUANT (pDct[i + 2], iFF, iMF);
    iSign = WELS_SIGN (pDct[i + 3]);
    pDct[i + 3] = WELS_NEW_QUANT (pDct[i + 3], iFF, iMF);
  }
}
void WelsScan4x4DcAc_c (int16_t* pLevel, int16_t* pDct) {
  pLevel[0] = pDct[0];
  pLevel[1] = pDct[1];
  pLevel[2] = pDct[4];
  pLevel[3] = pDct[8];
  pLevel[4] = pDct[5];
  pLevel[5] = pDct[2];
  pLevel[6] = pDct[3];
  pLevel[7] = pDct[6];
  pLevel[8] = pDct[9];
  pLevel[9] = pDct[12];
  pLevel[10] = pDct[13];
  pLevel[11] = pDct[10];
  pLevel[12] = pDct[7];
  pLevel[13] = pDct[11];
  pLevel[14] = pDct[14];
  pLevel[15] = pDct[15];
}
int32_t WelsGetNoneZeroCount_c (int16_t* pLevel) {
  int32_t iCnt = 0;
  int32_t iIdx = 0;
  while (iIdx < 16) {
    iCnt += (pLevel[  iIdx] == 0);
    iCnt += (pLevel[1 + iIdx] == 0);
    iCnt += (pLevel[2 + iIdx] == 0);
    iCnt += (pLevel[3 + iIdx] == 0);
    iIdx += 4;
  }
  return (16 - iCnt);
}
void WelsQuantFour4x4_c (int16_t* pDct, const int16_t* pFF, const int16_t* pMF) {
  int32_t i, j, iSign;
  for (i = 0; i < 64; i += 4) {
    j = i & 0x07;
    iSign = WELS_SIGN (pDct[i]);
    pDct[i] = WELS_NEW_QUANT (pDct[i], pFF[j], pMF[j]);
    iSign = WELS_SIGN (pDct[i + 1]);
    pDct[i + 1] = WELS_NEW_QUANT (pDct[i + 1], pFF[j + 1], pMF[j + 1]);
    iSign = WELS_SIGN (pDct[i + 2]);
    pDct[i + 2] = WELS_NEW_QUANT (pDct[i + 2], pFF[j + 2], pMF[j + 2]);
    iSign = WELS_SIGN (pDct[i + 3]);
    pDct[i + 3] = WELS_NEW_QUANT (pDct[i + 3], pFF[j + 3], pMF[j + 3]);
  }
}
void WelsQuant4x4_c (int16_t* pDct, const int16_t* pFF,  const int16_t* pMF) {
  int32_t i, j, iSign;
  for (i = 0; i < 16; i += 4) {
    j = i & 0x07;
    iSign = WELS_SIGN (pDct[i]);
    pDct[i] = WELS_NEW_QUANT (pDct[i], pFF[j], pMF[j]);
    iSign = WELS_SIGN (pDct[i + 1]);
    pDct[i + 1] = WELS_NEW_QUANT (pDct[i + 1], pFF[j + 1], pMF[j + 1]);
    iSign = WELS_SIGN (pDct[i + 2]);
    pDct[i + 2] = WELS_NEW_QUANT (pDct[i + 2], pFF[j + 2], pMF[j + 2]);
    iSign = WELS_SIGN (pDct[i + 3]);
    pDct[i + 3] = WELS_NEW_QUANT (pDct[i + 3], pFF[j + 3], pMF[j + 3]);
  }
}
void WelsScan4x4Ac_c (int16_t* pLevel, int16_t* pDct) {
  pLevel[0]  = pDct[1];
  pLevel[1]  = pDct[4];
  pLevel[2]  = pDct[8];
  pLevel[3]  = pDct[5];
  pLevel[4]  = pDct[2];
  pLevel[5]  = pDct[3];
  pLevel[6]  = pDct[6];
  pLevel[7]  = pDct[9];
  pLevel[8]  = pDct[12];
  pLevel[9]  = pDct[13];
  pLevel[10] = pDct[10];
  pLevel[11] = pDct[7];
  pLevel[12] = pDct[11];
  pLevel[13] = pDct[14];
  pLevel[14] = pDct[15];
  pLevel[15] = 0;
}
void WelsIHadamard4x4Dc (int16_t* pRes) { //pBuffer size : 4x4
  int16_t iTemp[4];
  int32_t i = 4;

  while (--i >= 0) {
    const int32_t kiIdx  = i << 2;
    const int32_t kiIdx1 = 1 + kiIdx;
    const int32_t kiIdx2 = 1 + kiIdx1;
    const int32_t kiIdx3 = 1 + kiIdx2;
    iTemp[0] = pRes[kiIdx ] + pRes[kiIdx2];
    iTemp[1] = pRes[kiIdx ] - pRes[kiIdx2];
    iTemp[2] = pRes[kiIdx1] - pRes[kiIdx3];
    iTemp[3] = pRes[kiIdx1] + pRes[kiIdx3];
    pRes[kiIdx ] = iTemp[0] + iTemp[3];
    pRes[kiIdx1] = iTemp[1] + iTemp[2];
    pRes[kiIdx2] = iTemp[1] - iTemp[2];
    pRes[kiIdx3] = iTemp[0] - iTemp[3];
  }
  i = 4;
  while (--i >= 0) {
    const int32_t kiI4  = 4 + i;
    const int32_t kiI8  = 4 + kiI4;
    const int32_t kiI12 = 4 + kiI8;
    iTemp[0] = pRes[i  ] + pRes[kiI8 ];
    iTemp[1] = pRes[i  ] - pRes[kiI8 ];
    iTemp[2] = pRes[kiI4 ] - pRes[kiI12];
    iTemp[3] = pRes[kiI4 ] + pRes[kiI12];
    pRes[i  ] = iTemp[0] + iTemp[3];
    pRes[kiI4 ] = iTemp[1] + iTemp[2];
    pRes[kiI8 ] = iTemp[1] - iTemp[2];
    pRes[kiI12] = iTemp[0] - iTemp[3];
  }
}
void WelsDequantLumaDc4x4 (int16_t* pRes, const int32_t kiQp) {
  int32_t i = 15;
  const uint16_t kuiDequantValue = g_kuiDequantCoeff[kiQp % 6][0];
  const int16_t kiQF0   = kiQp / 6;
  const int16_t kiQF1   = 2 - kiQF0;
  const int16_t kiQF0S  = 1 << (1 - kiQF0);
  while (i >= 0) {
    pRes[i  ]   = (pRes[i  ]   * kuiDequantValue + kiQF0S) >> kiQF1;
    pRes[i - 1] = (pRes[i - 1] * kuiDequantValue + kiQF0S) >> kiQF1;
    pRes[i - 2] = (pRes[i - 2] * kuiDequantValue + kiQF0S) >> kiQF1;
    pRes[i - 3] = (pRes[i - 3] * kuiDequantValue + kiQF0S) >> kiQF1;

    i -= 4;
  }
}
void WelsDequantIHadamard4x4_c (int16_t* pRes, const uint16_t kuiMF) {
  int16_t iTemp[4];
  int32_t i;
  for (i = 0; i < 16; i += 4) {
    iTemp[0] = pRes[i  ]   + pRes[i + 2];
    iTemp[1] = pRes[i  ]   - pRes[i + 2];
    iTemp[2] = pRes[i + 1] - pRes[i + 3];
    iTemp[3] = pRes[i + 1] + pRes[i + 3];
    pRes[i  ]   = iTemp[0] + iTemp[3];
    pRes[i + 1] = iTemp[1] + iTemp[2];
    pRes[i + 2] = iTemp[1] - iTemp[2];
    pRes[i + 3] = iTemp[0] - iTemp[3];
  }
  for (i = 0; i < 4; i++) {
    iTemp[0] = pRes[i   ]   + pRes[i + 8 ];
    iTemp[1] = pRes[i   ]   - pRes[i + 8 ];
    iTemp[2] = pRes[i + 4 ] - pRes[i + 12];
    iTemp[3] = pRes[i + 4 ] + pRes[i + 12];
    pRes[i  ]    = (iTemp[0] + iTemp[3]) * kuiMF;
    pRes[i + 4 ] = (iTemp[1] + iTemp[2]) * kuiMF;
    pRes[i + 8 ] = (iTemp[1] - iTemp[2]) * kuiMF;
    pRes[i + 12] = (iTemp[0] - iTemp[3]) * kuiMF;
  }
}
void WelsDequantFour4x4_c (int16_t* pRes, const uint16_t* kpMF) {
  for (int i = 0; i < 8; i++) {
    pRes[i]      *= kpMF[i];
    pRes[i + 8]  *= kpMF[i];
    pRes[i + 16] *= kpMF[i];
    pRes[i + 24] *= kpMF[i];
    pRes[i + 32] *= kpMF[i];
    pRes[i + 40] *= kpMF[i];
    pRes[i + 48] *= kpMF[i];
    pRes[i + 56] *= kpMF[i];
  }
}
void WelsDequant4x4_c (int16_t* pRes, const uint16_t* kpMF) {
  for (int i = 0; i < 8; i++) {
    pRes[i]     *= kpMF[i];
    pRes[i + 8] *= kpMF[i];
  }
}
void WelsIDctT4Rec_c (uint8_t* pRec, int32_t iStride, uint8_t* pPred, int32_t iPredStride, int16_t* pDct) {
  int32_t i;
  int16_t iTemp[16];
  int32_t iDstStridex2 = iStride << 1;
  int32_t iDstStridex3 = iStride + iDstStridex2;
  int32_t iPredStridex2 = iPredStride << 1;
  int32_t iPredStridex3 = iPredStride + iPredStridex2;
  for (i = 0; i < 4; i ++) { //horizon
    int32_t iIdx = i << 2;
    const int32_t kiHorSumU = pDct[iIdx] + pDct[iIdx + 2];      // add 0-2
    const int32_t kiHorDelU = pDct[iIdx] - pDct[iIdx + 2];      // sub 0-2
    const int32_t kiHorSumD = pDct[iIdx + 1] + (pDct[iIdx + 3] >> 1);
    const int32_t kiHorDelD = (pDct[iIdx + 1] >> 1) - pDct[iIdx + 3];
    iTemp[iIdx  ]   = kiHorSumU  + kiHorSumD;
    iTemp[iIdx + 1] = kiHorDelU   + kiHorDelD;
    iTemp[iIdx + 2] = kiHorDelU   -  kiHorDelD;
    iTemp[iIdx + 3] = kiHorSumU  -  kiHorSumD;
  }
  for (i = 0; i < 4; i ++) { //vertical
    const int32_t kiVerSumL = iTemp[i]                 + iTemp[8 + i];
    const int32_t kiVerDelL   = iTemp[i]                 - iTemp[8 + i];
    const int32_t kiVerDelR   = (iTemp[4 + i] >> 1) - iTemp[12 + i];
    const int32_t kiVerSumR = iTemp[4 + i]             + (iTemp[12 + i] >> 1);
    pRec[i               ] = WelsClip1 (pPred[i                ] + ((kiVerSumL + kiVerSumR + 32) >> 6));
    pRec[iStride + i     ] = WelsClip1 (pPred[iPredStride + i  ] + ((kiVerDelL + kiVerDelR + 32) >> 6));
    pRec[iDstStridex2 + i] = WelsClip1 (pPred[iPredStridex2 + i] + ((kiVerDelL - kiVerDelR + 32) >> 6));
    pRec[iDstStridex3 + i] = WelsClip1 (pPred[iPredStridex3 + i] + ((kiVerSumL - kiVerSumR + 32) >> 6));
  }
}
void WelsIDctFourT4Rec_c (uint8_t* pRec, int32_t iStride, uint8_t* pPred, int32_t iPredStride, int16_t* pDct) {
  int32_t iDstStridex4  = iStride << 2;
  int32_t iPredStridex4 = iPredStride << 2;
  WelsIDctT4Rec_c (pRec,                    iStride, pPred,                     iPredStride, pDct);
  WelsIDctT4Rec_c (&pRec[4],                iStride, &pPred[4],                 iPredStride, pDct + 16);
  WelsIDctT4Rec_c (&pRec[iDstStridex4    ], iStride, &pPred[iPredStridex4  ],   iPredStride, pDct + 32);
  WelsIDctT4Rec_c (&pRec[iDstStridex4 + 4], iStride, &pPred[iPredStridex4 + 4], iPredStride, pDct + 48);
}
void WelsIDctRecI16x16Dc_c (uint8_t* pRec, int32_t iStride, uint8_t* pPred, int32_t iPredStride, int16_t* pDctDc) {
  for (int i = 0; i < 16; i ++) {
    for (int j = 0; j < 16; j++) {
      pRec[j] = WelsClip1 (pPred[j] + ((pDctDc[ (i & 0x0C) + (j >> 2)] + 32) >> 6));
    }
    pRec += iStride;
    pPred += iPredStride;
  }
}
void WelsCopy16x16_c (uint8_t* pDst, int32_t iStrideD, uint8_t* pSrc, int32_t iStrideS) {
  for (int i = 0; i < 16; i++) {
    memcpy(pDst, pSrc, 16);
    pDst += iStrideD ;
    pSrc += iStrideS;
  }
}
static void WelsCopy4x4_c (uint8_t* pDst, int32_t iStrideD, const uint8_t* pSrc, int32_t iStrideS) {
  for (int i = 0; i < 4; i++) {
    memcpy(pDst, pSrc, 4);
    pDst += iStrideD;
    pSrc += iStrideS;
  }
}
static void GetI4x4Ref(const frameSetting* frameSet, FrameBuffer* frmbuffer, int mb_x, int mb_y,
                       int blk,
                       uint8_t* top, uint8_t* left, uint8_t* top_left,
                       bool* have_top, bool* have_left, bool* have_top_right) {
    const int blk_x = blk & 3;
    const int blk_y = blk >> 2;
    const int base_x = blk_x * 4;
    const int base_y = blk_y * 4;
    const int mb_width = (int)frameSet->mb_width;
    *have_top = (mb_y > 0) || (blk_y > 0);
    *have_left = (mb_x > 0) || (blk_x > 0);
    *have_top_right = false;

    if (*have_top) {
        if (blk_y > 0) {
            memcpy(top, &frmbuffer->csy_i4[(base_y - 1) * 16 + base_x], 4);
            if (base_x <= 8) {
                memcpy(top + 4, &frmbuffer->csy_i4[(base_y - 1) * 16 + base_x + 4], 4);
                *have_top_right = true;
            } else {
                *have_top_right = false;
                memset(top + 4, top[3], 4);
            }
        } else if (base_x <= 8) {
            memcpy(top, &frmbuffer->csytop[mb_x][base_x], 4);
            memcpy(top + 4, &frmbuffer->csytop[mb_x][base_x + 4], 4);
            *have_top_right = true;
        } else if (mb_x + 1 < mb_width) {
            memcpy(top, &frmbuffer->csytop[mb_x][base_x], 4);
            memcpy(top + 4, &frmbuffer->csytop[mb_x + 1][0], 4);
            *have_top_right = true;
        } else {
            memcpy(top, &frmbuffer->csytop[mb_x][base_x], 4);
            *have_top_right = false;
            memset(top + 4, top[3], 4);
        }
    }

    if (*have_left) {
        if (blk_x > 0) {
            const uint8_t* left_src = &frmbuffer->csy_i4[base_y * 16 + base_x - 1];
            left[0] = left_src[0];
            left[1] = left_src[16];
            left[2] = left_src[32];
            left[3] = left_src[48];
        } else {
            memcpy(left, &frmbuffer->csyleft[base_y], 4);
        }
    }

    uint8_t tl = 0x80;
    if (*have_top && *have_left) {
        if (blk_x > 0 && blk_y > 0)
            tl = frmbuffer->csy_i4[(base_y - 1) * 16 + base_x - 1];
        else if (blk_x > 0)
            tl = frmbuffer->csytop[mb_x][base_x - 1];
        else if (blk_y > 0)
            tl = frmbuffer->csyleft[base_y - 1];
        else if (mb_x > 0 && mb_y > 0)
            tl = frmbuffer->csytop[mb_x - 1][15];
    }
    *top_left = tl;
}
static bool I4x4ModeAvailable(int mode, bool have_top, bool have_left) {
    if ((mode == I4_PRED_V || mode == I4_PRED_DDL || mode == I4_PRED_VL) && !have_top)
        return false;
    if ((mode == I4_PRED_H || mode == I4_PRED_HU) && !have_left)
        return false;
    if ((mode == I4_PRED_DDR || mode == I4_PRED_VR || mode == I4_PRED_HD) &&
        (!have_top || !have_left))
        return false;
    return true;
}
static int PredIntra4x4Mode(FrameBuffer* frmbuffer, int mb_x, int mb_y,
                            const int8_t* cur_modes, int blk) {
    int blk_x = blk & 3;
    int blk_y = blk >> 2;
    int8_t left_mode = -1;
    int8_t top_mode = -1;

    if (blk_x > 0)
        left_mode = cur_modes[blk - 1];
    else if (mb_x > 0)
        left_mode = frmbuffer->I4x4left[blk_y];
        // left_mode = frmbuffer->I4x4left[blk_y * 4 + 3];

    if (blk_y > 0)
        top_mode = cur_modes[blk - 4];
    else if (mb_y > 0)
        top_mode = frmbuffer->I4x4top[mb_x][blk_x];
        // top_mode = frmbuffer->I4x4top[mb_x][12 + blk_x];

    if (left_mode < 0 || top_mode < 0)
        return I4_PRED_DC;
    return (left_mode < top_mode) ? left_mode : top_mode;
}
static void I4x4Predict(uint8_t* pred, const uint8_t* top, const uint8_t* left, uint8_t top_left,
                        bool have_top, bool have_left, bool have_top_right, int mode) {
    uint8_t top_ext[8];
    if (have_top) {
        for (int i = 0; i < 4; i++)
            top_ext[i] = top[i];
        if (have_top_right) {
            for (int i = 0; i < 4; i++)
                top_ext[4 + i] = top[4 + i];
        } else {
            for (int i = 4; i < 8; i++)
                top_ext[i] = top[3];
        }
    }
    switch (mode) {
    case I4_PRED_V:
        I4x4PredV(pred, top_ext);
        break;
    case I4_PRED_H:
        I4x4PredH(pred, left);
        break;
    case I4_PRED_DC:
        I4x4PredDc(pred, top_ext, left, have_top, have_left);
        break;
    case I4_PRED_DDL:
        I4x4PredDDL(pred, top_ext);
        break;
    case I4_PRED_DDR:
        I4x4PredDDR(pred, top_ext, left, top_left);
        break;
    case I4_PRED_VR:
        I4x4PredVR(pred, top_ext, left, top_left);
        break;
    case I4_PRED_HD:
        I4x4PredHD(pred, top_ext, left, top_left);
        break;
    case I4_PRED_VL:
        I4x4PredVL(pred, top_ext);
        break;
    case I4_PRED_HU:
        I4x4PredHU(pred, left);
        break;
    default:
        I4x4PredDc(pred, top_ext, left, have_top, have_left);
        break;
    }
}
static int Sad4x4(const uint8_t* src, int src_stride, const uint8_t* pred) {
    int sum = 0;
    for (int y = 0; y < 4; y++) {
        for (int x = 0; x < 4; x++)
            sum += WELS_ABS(src[y * src_stride + x] - pred[y * 4 + x]);
    }
    return sum;
}
void encode_y(frameSetting *frameSet, int x, int y, FrameBuffer *frmbuffer, CavlcBufferI16x16 *cavlcbuffer){
    //Prepare Encode frame
    LoadLumaMb(frameSet, x, y, frmbuffer->ency);
    uint8_t predy[256];
    // LEFT_MB_POS:0x01, TOP_MB_POS:0x02, TOPLEFT_MB_POS = 0x04;
    uint8_t neighbor = ((x == 0) && (y == 0))? 0 :
                       ((x != 0) && (y == 0))? 0x1 :
                       (x == 0)? 0x2 : 0x7;
    uint8_t iCurCost_map[7] = {1,3,3,5,3,3,3};
    int iLambda = g_kiQpCostTable[frameSet->global_qp];
    uint8_t tmppred[256];
    if(neighbor == 0){
        //{ I16_PRED_DC_128, I16_PRED_INVALID, I16_PRED_INVALID, I16_PRED_INVALID, 1 }
        memset(predy, 0x80, 256);
        cavlcbuffer->LumaI16x16Mode = I16_PRED_DC_128;
    } else if(neighbor == 1){
        //{ I16_PRED_DC_L,   I16_PRED_H,       I16_PRED_INVALID, I16_PRED_INVALID, 2 },
        LumaI16x16PredDcLeft(predy, frmbuffer->csyleft);
        cavlcbuffer->LumaI16x16Mode = I16_PRED_DC_L;
        int BestCost = kvsad(frmbuffer->ency, predy, 256) +  iLambda * iCurCost_map[I16_PRED_DC_L];
        LumaI16x16PredH(tmppred, frmbuffer->csyleft);
        int CurCost = kvsad(frmbuffer->ency, tmppred, 256) +  iLambda * iCurCost_map[I16_PRED_H];
        if(CurCost < BestCost){
            BestCost = CurCost;
            memcpy(predy, tmppred, 256);
            cavlcbuffer->LumaI16x16Mode = I16_PRED_H;
        }
    } else if(neighbor == 2){
        //{ I16_PRED_DC_T,   I16_PRED_V,       I16_PRED_INVALID, I16_PRED_INVALID, 2 }
        LumaI16x16PredDcTop(predy, frmbuffer->csytop[x]);
        cavlcbuffer->LumaI16x16Mode = I16_PRED_DC_T;
        int BestCost = kvsad(frmbuffer->ency, predy, 256) +  iLambda * iCurCost_map[I16_PRED_DC_T];
        LumaI16x16PredV(tmppred, frmbuffer->csytop[x]);
        int CurCost = kvsad(frmbuffer->ency, tmppred, 256) +  iLambda * iCurCost_map[I16_PRED_V];
        if(CurCost < BestCost){
            BestCost = CurCost;
            memcpy(predy, tmppred, 256);
            cavlcbuffer->LumaI16x16Mode = I16_PRED_V;
        }
    } else {//neighbor == 7
        //{ I16_PRED_V,      I16_PRED_H,       I16_PRED_DC,      I16_PRED_P,       4 }
        LumaI16x16PredV(predy, frmbuffer->csytop[x]);
        cavlcbuffer->LumaI16x16Mode = I16_PRED_V;
        int BestCost = kvsad(frmbuffer->ency, predy, 256) +  iLambda * iCurCost_map[I16_PRED_V];
        LumaI16x16PredH(tmppred, frmbuffer->csyleft);
        int CurCost = kvsad(frmbuffer->ency, tmppred, 256) +  iLambda * iCurCost_map[I16_PRED_H];
        if(CurCost < BestCost){
            BestCost = CurCost;
            memcpy(predy, tmppred, 256);
            cavlcbuffer->LumaI16x16Mode = I16_PRED_H;
        }
        LumaI16x16PredDc(tmppred, frmbuffer->csytop[x], frmbuffer->csyleft);
        CurCost = kvsad(frmbuffer->ency, tmppred, 256) +  iLambda * iCurCost_map[I16_PRED_DC];
        if(CurCost < BestCost){
            BestCost = CurCost;
            memcpy(predy, tmppred, 256);
            cavlcbuffer->LumaI16x16Mode = I16_PRED_DC;
        }
        LumaI16x16PredPlane(tmppred, frmbuffer->csytop[x], frmbuffer->csyleft);
        CurCost = kvsad(frmbuffer->ency, tmppred, 256) +  iLambda * iCurCost_map[I16_PRED_P];
        if(CurCost < BestCost){
            BestCost = CurCost;
            memcpy(predy, tmppred, 256);
            cavlcbuffer->LumaI16x16Mode = I16_PRED_P;
        }
    }
    //Y Encode
    int16_t pRes[256];
    int16_t aDctT4Dc[16];
    const int16_t* pMF = g_kiQuantMF[frameSet->global_qp];
    const int16_t* pFF = g_iQuantIntraFF[frameSet->global_qp];
    DctMb (pRes,  frmbuffer->ency, 16, predy);
    WelsHadamardT4Dc_c (aDctT4Dc, pRes);
    WelsQuant4x4Dc_c(aDctT4Dc, pFF[0] << 1, pMF[0]>>1);
    WelsScan4x4DcAc_c(cavlcbuffer->LumaI16x16Dc, aDctT4Dc);
    uint32_t uiCountI16x16Dc = WelsGetNoneZeroCount_c (cavlcbuffer->LumaI16x16Dc);
    for (int i = 0; i < 4; i++) {
        WelsQuantFour4x4_c (&pRes[i*64], pFF,  pMF);
        WelsScan4x4Ac_c(cavlcbuffer->LumaBlock[i*4],   &pRes[i*64]);
        WelsScan4x4Ac_c(cavlcbuffer->LumaBlock[i*4+1], &pRes[i*64+16]);
        WelsScan4x4Ac_c(cavlcbuffer->LumaBlock[i*4+2], &pRes[i*64+32]);
        WelsScan4x4Ac_c(cavlcbuffer->LumaBlock[i*4+3], &pRes[i*64+48]);
    }
    const uint8_t* kpNoneZeroCountIdx = &g_kuiMbCountScan4Idx[0];
    uint32_t uiNoneZeroCountMbAc = 0;
    for (int i = 0; i < 16; i++) {
        uint32_t uiNoneZeroCount = WelsGetNoneZeroCount_c (cavlcbuffer->LumaBlock[i]);
        frmbuffer->NZC_i16[*kpNoneZeroCountIdx++] = uiNoneZeroCount;
        uiNoneZeroCountMbAc += uiNoneZeroCount;
    }

  if (uiCountI16x16Dc > 0) {
    if (frameSet->global_qp < 12) {
      WelsIHadamard4x4Dc (aDctT4Dc);
      WelsDequantLumaDc4x4 (aDctT4Dc, frameSet->global_qp);
    } else
      WelsDequantIHadamard4x4_c(aDctT4Dc, g_kuiDequantCoeff[frameSet->global_qp][0] >> 2);
  }

  if (uiNoneZeroCountMbAc > 0) {
    cavlcbuffer->Cbp = 15;
    WelsDequantFour4x4_c (pRes, g_kuiDequantCoeff[frameSet->global_qp]);
    WelsDequantFour4x4_c (pRes + 64, g_kuiDequantCoeff[frameSet->global_qp]);
    WelsDequantFour4x4_c (pRes + 128, g_kuiDequantCoeff[frameSet->global_qp]);
    WelsDequantFour4x4_c (pRes + 192, g_kuiDequantCoeff[frameSet->global_qp]);
    pRes[0]  = aDctT4Dc[0];
    pRes[16] = aDctT4Dc[1];
    pRes[32] = aDctT4Dc[4];
    pRes[48] = aDctT4Dc[5];
    pRes[64] = aDctT4Dc[2];
    pRes[80] = aDctT4Dc[3];
    pRes[96] = aDctT4Dc[6];
    pRes[112] = aDctT4Dc[7];
    pRes[128] = aDctT4Dc[8];
    pRes[144] = aDctT4Dc[9];
    pRes[160] = aDctT4Dc[12];
    pRes[176] = aDctT4Dc[13];
    pRes[192] = aDctT4Dc[10];
    pRes[208] = aDctT4Dc[11];
    pRes[224] = aDctT4Dc[14];
    pRes[240] = aDctT4Dc[15];    
    WelsIDctFourT4Rec_c (frmbuffer->csy_i16,              16, predy,        16, pRes);
    WelsIDctFourT4Rec_c (frmbuffer->csy_i16 + 8,          16, predy + 8,    16, pRes + 64);
    WelsIDctFourT4Rec_c (frmbuffer->csy_i16 + 16 * 8,     16, predy + 128,  16, pRes + 128);
    WelsIDctFourT4Rec_c (frmbuffer->csy_i16 + 16 * 8 + 8, 16, predy + 136,  16, pRes + 192);
  } else if (uiCountI16x16Dc > 0) {
    cavlcbuffer->Cbp = 0;
    WelsIDctRecI16x16Dc_c(frmbuffer->csy_i16, 16, predy, 16, aDctT4Dc);
  } else {
    cavlcbuffer->Cbp = 0;
    WelsCopy16x16_c (frmbuffer->csy_i16, 16, predy, 16);
  }
}
void encode_y_i4x4(frameSetting *frameSet, int x, int y, FrameBuffer *frmbuffer, CavlcBufferI4x4 *cavlcbuffer){
    LoadLumaMb(frameSet, x, y, frmbuffer->ency);
    uint8_t predy[256];
    // cavlcbuffer->MbType = MB_TYPE_INTRA4x4;
    cavlcbuffer->Cbp = 0;
    for (int i = 0; i < 16; i++) {
        cavlcbuffer->LumaI4x4Mode[i] = -1;
        cavlcbuffer->LumaI4x4PredMode[i] = -1;
    }
    int iLambda = g_kiQpCostTable[frameSet->global_qp];
    const int16_t* pMF = g_kiQuantMF[frameSet->global_qp];
    const int16_t* pFF = g_iQuantIntraFF[frameSet->global_qp];

    for (int si = 0; si < 16; si++) {
        int blk = g_kuiScan4[si];
        int blk_x = blk & 3;
        int blk_y = blk >> 2;
        int base_x = blk_x * 4;
        int base_y = blk_y * 4;
        uint8_t top[8];
        uint8_t left[4];
        uint8_t top_left;
        bool have_top = false;
        bool have_left = false;
        bool have_top_right = false;
        GetI4x4Ref(frameSet, frmbuffer, x, y, blk, top, left, &top_left,
                   &have_top, &have_left, &have_top_right);
        if (have_top && blk_y > 0 && blk_x < 3) {
            static int8_t scan_idx[16];
            static bool inited = false;
            if (!inited) {
                for (int i = 0; i < 16; i++)
                    scan_idx[g_kuiScan4[i]] = i;
                inited = true;
            }
            int blk_tr = (blk_y - 1) * 4 + (blk_x + 1);
            if (scan_idx[blk_tr] > si) {
                have_top_right = false;
                for (int i = 4; i < 8; i++)
                    top[i] = top[3];
            }
        }

        int pred_mode = PredIntra4x4Mode(frmbuffer, x, y, cavlcbuffer->LumaI4x4Mode, blk);
        cavlcbuffer->LumaI4x4PredMode[blk] = pred_mode;

        uint8_t best_pred[16];
        int best_mode = I4_PRED_DC;
        int best_cost = 1 << 30;
        for (int mode = I4_PRED_V; mode <= I4_PRED_HU; mode++) {
            if (!I4x4ModeAvailable(mode, have_top, have_left))
                continue;
            uint8_t pred[16];
            I4x4Predict(pred, top, left, top_left, have_top, have_left, have_top_right, mode);
            int sad = Sad4x4(frmbuffer->ency + base_y * 16 + base_x, 16, pred);
            int mode_bits = (mode == pred_mode) ? 1 : 4;
            int cost = sad + iLambda * mode_bits;
            if (cost < best_cost) {
                best_cost = cost;
                best_mode = mode;
                memcpy(best_pred, pred, 16);
            }
        }

        cavlcbuffer->LumaI4x4Mode[blk] = best_mode;
        for (int row = 0; row < 4; row++)
            memcpy(predy + (base_y + row) * 16 + base_x, best_pred + row * 4, 4);

        int16_t res[16];
        DctT4_c(res, frmbuffer->ency + base_y * 16 + base_x, 16,
                predy + base_y * 16 + base_x, 16);
        WelsQuant4x4_c(res, pFF, pMF);
        WelsScan4x4DcAc_c(cavlcbuffer->LumaBlock[si], res);
        int nz = WelsGetNoneZeroCount_c(cavlcbuffer->LumaBlock[si]);
        frmbuffer->NZC_i4[g_kuiMbCountScan4Idx[si]] = nz;
        int group = (blk_y >> 1) * 2 + (blk_x >> 1);
        if (nz > 0)
            cavlcbuffer->Cbp |= 1 << group;
        if (nz > 0) {
            WelsDequant4x4_c(res, g_kuiDequantCoeff[frameSet->global_qp]);
            WelsIDctT4Rec_c(frmbuffer->csy_i4 + base_y * 16 + base_x, 16,
                            predy + base_y * 16 + base_x, 16, res);
        } else {
            WelsCopy4x4_c(frmbuffer->csy_i4 + base_y * 16 + base_x, 16,
                          predy + base_y * 16 + base_x, 16);
        }
    }
}
static void ChromaPredDcLeft(uint8_t* pPred, const uint8_t* pRef, int height) {
  const int blocks = height >> 2; // 4 rows per block
  for (int block = 0; block < blocks; block++) {
    int sum = 0;
    const int base = block * 4;
    for (int i = 0; i < 4; i++)
      sum += pRef[base + i];
    uint8_t mean = (sum + 2) >> 2;
    for (int y = 0; y < 4; y++)
      memset(pPred + (base + y) * CHROMA_MB_WIDTH, mean, CHROMA_MB_WIDTH);
  }
}
static void ChromaPredH(uint8_t* pPred, const uint8_t* pRef, int height) {
  for (int y = 0; y < height; y++)
    memset(pPred + y * CHROMA_MB_WIDTH, pRef[y], CHROMA_MB_WIDTH);
}
static void ChromaPredDcTop(uint8_t* pPred, const uint8_t* pRef, int height) {
  const uint8_t mean1 = (pRef[0] + pRef[1] + pRef[2] + pRef[3] + 2) >> 2;
  const uint8_t mean2 = (pRef[4] + pRef[5] + pRef[6] + pRef[7] + 2) >> 2;
  for (int y = 0; y < height; y++) {
    for (int x = 0; x < 4; x++) {
      pPred[y * CHROMA_MB_WIDTH + x] = mean1;
      pPred[y * CHROMA_MB_WIDTH + 4 + x] = mean2;
    }
  }
}
static void ChromaPredV(uint8_t* pPred, const uint8_t* pRef, int height) {
  for (int y = 0; y < height; y++) {
    for (int x = 0; x < CHROMA_MB_WIDTH; x++)
      pPred[y * CHROMA_MB_WIDTH + x] = pRef[x];
  }
}
static void ChromaPredDc(uint8_t* pPred, const uint8_t* pRefT, const uint8_t* pRefL, int height) {
  if (height == 16) {
    int dc0 = 0, dc1 = 0, dc2 = 0, dc3 = 0, dc4 = 0;
    for (int i = 0; i < 4; i++) {
      dc0 += pRefL[i] + pRefT[i];
      dc1 += pRefT[4 + i];
      dc2 += pRefL[4 + i];
      dc3 += pRefL[8 + i];
      dc4 += pRefL[12 + i];
    }
    uint8_t mean0 = (uint8_t)((dc0 + 4) >> 3);
    uint8_t mean1 = (uint8_t)((dc1 + 2) >> 2);
    uint8_t mean2 = (uint8_t)((dc2 + 2) >> 2);
    uint8_t mean3 = (uint8_t)((dc1 + dc2 + 4) >> 3);
    uint8_t mean4 = (uint8_t)((dc3 + 2) >> 2);
    uint8_t mean5 = (uint8_t)((dc1 + dc3 + 4) >> 3);
    uint8_t mean6 = (uint8_t)((dc4 + 2) >> 2);
    uint8_t mean7 = (uint8_t)((dc1 + dc4 + 4) >> 3);
    for (int y = 0; y < 4; y++) {
      uint8_t* row = pPred + y * CHROMA_MB_WIDTH;
      memset(row, mean0, 4);
      memset(row + 4, mean1, 4);
    }
    for (int y = 4; y < 8; y++) {
      uint8_t* row = pPred + y * CHROMA_MB_WIDTH;
      memset(row, mean2, 4);
      memset(row + 4, mean3, 4);
    }
    for (int y = 8; y < 12; y++) {
      uint8_t* row = pPred + y * CHROMA_MB_WIDTH;
      memset(row, mean4, 4);
      memset(row + 4, mean5, 4);
    }
    for (int y = 12; y < 16; y++) {
      uint8_t* row = pPred + y * CHROMA_MB_WIDTH;
      memset(row, mean6, 4);
      memset(row + 4, mean7, 4);
    }
    return;
  }
  int half = height >> 1;
  int sum_top_left = pRefT[0] + pRefT[1] + pRefT[2] + pRefT[3];
  int sum_top_right = pRefT[4] + pRefT[5] + pRefT[6] + pRefT[7];
  int sum_left_top = 0;
  int sum_left_bottom = 0;
  for (int i = 0; i < half; i++)
    sum_left_top += pRefL[i];
  for (int i = 0; i < half; i++)
    sum_left_bottom += pRefL[half + i];
  int denom = 4 + half;
  uint8_t mean_tl = (sum_top_left + sum_left_top + (denom >> 1)) / denom;
  uint8_t mean_tr = (sum_top_right + 2) >> 2;
  uint8_t mean_bl = (sum_left_bottom + (half >> 1)) / half;
  uint8_t mean_br = (sum_top_right + sum_left_bottom + (denom >> 1)) / denom;
  for (int y = 0; y < height; y++) {
    for (int x = 0; x < CHROMA_MB_WIDTH; x++) {
      if (y < half)
        pPred[y * CHROMA_MB_WIDTH + x] = (x < 4) ? mean_tl : mean_tr;
      else
        pPred[y * CHROMA_MB_WIDTH + x] = (x < 4) ? mean_bl : mean_br;
    }
  }
}
static void ChromaPredPlane(uint8_t* pPred, const uint8_t* pRefT, const uint8_t* pRefL, int height) {
  if (height == 16) {
    const uint8_t top_left = pRefT[-1];
    int H = (int)pRefT[4] - (int)pRefT[2];
    int V = (int)pRefL[8] - (int)pRefL[6];
    for (int k = 2; k <= 8; k++) {
      int top_pos = 3 + k;
      int top_neg = 3 - k;
      int left_pos = 7 + k;
      int left_neg = 7 - k;
      if (k <= 4) {
        int top_p = (top_pos >= 0) ? pRefT[top_pos] : top_left;
        int top_n = (top_neg >= 0) ? pRefT[top_neg] : top_left;
        H += k * (top_p - top_n);
      }
      int left_p = (left_pos < 16) ? pRefL[left_pos] : 0;
      int left_n = (left_neg >= 0) ? pRefL[left_neg] : top_left;
      V += k * (left_p - left_n);
    }
    H = (17 * H + 16) >> 5;
    V = (5 * V + 32) >> 6;
    int a = 16 * ((int)pRefL[15] + (int)pRefT[7] + 1) - 7 * V - 3 * H;
    for (int y = 0; y < 16; y++) {
      int b = a;
      a += V;
      for (int x = 0; x < 8; x++)
        pPred[x] = WelsClip1((b + x * H) >> 5);
      pPred += CHROMA_MB_WIDTH;
    }
    return;
  }
  uint8_t vs1[CHROMA_MB_MAX_HEIGHT + CHROMA_MB_WIDTH + 1];
  for (int i = 0; i < CHROMA_MB_WIDTH + 1; i++)
    vs1[i] = pRefT[-1 + i];
  for (int i = 0; i < height; i++)
    vs1[i + CHROMA_MB_WIDTH + 1] = pRefL[i];
  int32_t iLTshift = 0, iTopshift = 0, iLeftshift = 0, iTopSum = 0, iLeftSum = 0;
  uint8_t* pTop = &vs1[1];
  uint8_t* pLeft = &vs1[CHROMA_MB_WIDTH + 1];
  for (int i = 0 ; i < 3 ; i++) {
    iTopSum += (i + 1) * (pTop[4 + i] - pTop[2 - i]);
  }
  iTopSum += 4 * (pTop[7] - vs1[0]);
  int h_mid = height >> 1;
  for (int i = 0 ; i < h_mid - 1 ; i++) {
    iLeftSum += (i + 1) * (pLeft[h_mid + i] - pLeft[h_mid - 2 - i]);
  }
  iLeftSum += h_mid * (pLeft[height - 1] - vs1[0]);
  iLTshift = (pLeft[height - 1] + pTop[7]) << 4;
  iTopshift = (17 * iTopSum + 16) >> 5;
  iLeftshift = (17 * iLeftSum + 16) >> 5;
  int center_y = h_mid - 1;
  for (int i = 0 ; i < height ; i++) {
    for (int j = 0 ; j < CHROMA_MB_WIDTH ; j++) {
      pPred[j] = WelsClip1((iLTshift + iTopshift * (j - 3) +
                            iLeftshift * (i - center_y) + 16) >> 5);
    }
    pPred += CHROMA_MB_WIDTH;
  }
}
inline int32_t WelsHadamardQuant2x2_c (int16_t* pRs, const int16_t iFF, int16_t iMF, int16_t* pDct, int16_t* pBlock) {
  int16_t s[4];
  int32_t iSign, i, iDcNzc = 0;
  s[0] = pRs[0]  + pRs[32];
  s[1] = pRs[0]  - pRs[32];
  s[2] = pRs[16] + pRs[48];
  s[3] = pRs[16] - pRs[48];
  pRs[0] = 0;
  pRs[16] = 0;
  pRs[32] = 0;
  pRs[48] = 0;
  pDct[0] = s[0] + s[2];
  pDct[1] = s[0] - s[2];
  pDct[2] = s[1] + s[3];
  pDct[3] = s[1] - s[3];
  iSign = WELS_SIGN (pDct[0]);
  pDct[0] = WELS_NEW_QUANT (pDct[0], iFF, iMF);
  iSign = WELS_SIGN (pDct[1]);
  pDct[1] = WELS_NEW_QUANT (pDct[1], iFF, iMF);
  iSign = WELS_SIGN (pDct[2]);
  pDct[2] = WELS_NEW_QUANT (pDct[2], iFF, iMF);
  iSign = WELS_SIGN (pDct[3]);
  pDct[3] = WELS_NEW_QUANT (pDct[3], iFF, iMF);
  for(i = 0; i < 4;i++)
    pBlock[i] = pDct[i];
  for (i = 0; i < 4; i++)
    iDcNzc += (pBlock[i] != 0);
  return iDcNzc;
}
static uint32_t WelsHadamardQuant2x4_c(int16_t* pRs, const int16_t iFF, int16_t iMF,
                                       int16_t* pDct, int16_t* pBlock) {
  static const uint8_t kChroma422DcScan[8] = {0, 2, 1, 4, 6, 3, 5, 7};
  int32_t iSign;
  int16_t dc[8];
  const int dc_pos[8] = {0, 16, 32, 48, 64, 80, 96, 112};
  for (int i = 0; i < 8; i++) {
    dc[i] = pRs[dc_pos[i]];
    pRs[dc_pos[i]] = 0;
  }
  int a0 = dc[0] + dc[1];
  int a1 = dc[2] + dc[3];
  int a2 = dc[4] + dc[5];
  int a3 = dc[6] + dc[7];
  int a4 = dc[0] - dc[1];
  int a5 = dc[2] - dc[3];
  int a6 = dc[4] - dc[5];
  int a7 = dc[6] - dc[7];
  int b0 = a0 + a1;
  int b1 = a2 + a3;
  int b2 = a4 + a5;
  int b3 = a6 + a7;
  int b4 = a0 - a1;
  int b5 = a2 - a3;
  int b6 = a4 - a5;
  int b7 = a6 - a7;
  pDct[0] = b0 + b1;
  pDct[1] = b2 + b3;
  pDct[2] = b0 - b1;
  pDct[3] = b2 - b3;
  pDct[4] = b4 - b5;
  pDct[5] = b6 - b7;
  pDct[6] = b4 + b5;
  pDct[7] = b6 + b7;
  uint32_t iDcNzc = 0;
  for (int i = 0; i < 8; i++) {
    iSign = WELS_SIGN(pDct[i]);
    pDct[i] = WELS_NEW_QUANT(pDct[i], iFF, iMF);
    iDcNzc += (pDct[i] != 0);
  }
  for (int i = 0; i < 8; i++)
    pBlock[i] = pDct[kChroma422DcScan[i]];
  return iDcNzc;
}
void WelsQuantFour4x4Max_c (int16_t* pDct, const int16_t* pFF, const int16_t* pMF, int16_t* pMax) {
  int32_t i, j, k, iSign;
  int16_t iMaxAbs;
  for (k = 0; k < 4; k++) {
    iMaxAbs = 0;
    for (i = 0; i < 16; i++) {
      j = i & 0x07;
      iSign = WELS_SIGN (pDct[i]);
      pDct[i] = NEW_QUANT (pDct[i], pFF[j], pMF[j]);
      if (iMaxAbs < pDct[i]) iMaxAbs = pDct[i];
      pDct[i] = WELS_ABS_LC (pDct[i]);
    }
    pDct += 16;
    pMax[k] = iMaxAbs;
  }
}

void WelsDequantIHadamard2x2Dc (int16_t* pDct, const uint16_t kuiMF) {
  const int16_t kiSumU = pDct[0] + pDct[2];
  const int16_t kiDelU = pDct[0] - pDct[2];
  const int16_t kiSumD = pDct[1] + pDct[3];
  const int16_t kiDelD = pDct[1] - pDct[3];

  pDct[0] = ((kiSumU + kiSumD) * kuiMF) >> 1;
  pDct[1] = ((kiSumU - kiSumD) * kuiMF) >> 1;
  pDct[2] = ((kiDelU + kiDelD) * kuiMF) >> 1;
  pDct[3] = ((kiDelU - kiDelD) * kuiMF) >> 1;
}
void WelsDequantIHadamard2x4Dc (int16_t* pDct, const uint16_t kuiMF) {
  int32_t a0 = pDct[0] + pDct[1];
  int32_t a1 = pDct[2] + pDct[3];
  int32_t a2 = pDct[4] + pDct[5];
  int32_t a3 = pDct[6] + pDct[7];
  int32_t a4 = pDct[0] - pDct[1];
  int32_t a5 = pDct[2] - pDct[3];
  int32_t a6 = pDct[4] - pDct[5];
  int32_t a7 = pDct[6] - pDct[7];
  int32_t b0 = a0 + a1;
  int32_t b1 = a2 + a3;
  int32_t b2 = a4 + a5;
  int32_t b3 = a6 + a7;
  int32_t b4 = a0 - a1;
  int32_t b5 = a2 - a3;
  int32_t b6 = a4 - a5;
  int32_t b7 = a6 - a7;
  pDct[0] = (int16_t)(((b0 + b1) * kuiMF) >> 2);
  pDct[1] = (int16_t)(((b2 + b3) * kuiMF) >> 2);
  pDct[2] = (int16_t)(((b0 - b1) * kuiMF) >> 2);
  pDct[3] = (int16_t)(((b2 - b3) * kuiMF) >> 2);
  pDct[4] = (int16_t)(((b4 - b5) * kuiMF) >> 2);
  pDct[5] = (int16_t)(((b6 - b7) * kuiMF) >> 2);
  pDct[6] = (int16_t)(((b4 + b5) * kuiMF) >> 2);
  pDct[7] = (int16_t)(((b6 + b7) * kuiMF) >> 2);
}

void encode_uv(frameSetting *frameSet, int x, int y, FrameBuffer *frmbuffer, CavlcBuffer *cavlcbuffer){
    //Prepare Encode frame
    LoadChromaMb(frameSet, x, y, frmbuffer->encu, frameSet->encode_u);
    LoadChromaMb(frameSet, x, y, frmbuffer->encv, frameSet->encode_v);
    const int chroma_h = frameSet->chroma_mb_height;
    const int chroma_size = frameSet->chroma_mb_size;
    const int chroma_blocks = frameSet->chroma_block_count;
    uint8_t predu[CHROMA_MB_MAX_SAMPLES];
    uint8_t predv[CHROMA_MB_MAX_SAMPLES];
    // LEFT_MB_POS:0x01, TOP_MB_POS:0x02, TOPLEFT_MB_POS = 0x04;
    uint8_t neighbor = ((x == 0) && (y == 0))? 0 :
                       ((x != 0) && (y == 0))? 0x1 :
                       (x == 0)? 0x2 : 0x7;
    uint8_t iCurCost_map[7] = {1,3,3,5,1,1,1};
    int iLambda = g_kiQpCostTable[frameSet->global_qp];
    uint8_t tmppred[CHROMA_MB_MAX_SAMPLES * 2];
    if(neighbor == 0){
        //{ C_PRED_DC_128, C_PRED_INVALID, C_PRED_INVALID, C_PRED_INVALID, 1 }
        memset(predu, 0x80, chroma_size);
        memset(predv, 0x80, chroma_size);
        cavlcbuffer->ChromaMode = C_PRED_DC_128;
    } else if(neighbor == 1){
        //{ C_PRED_DC_L,   C_PRED_H,       C_PRED_INVALID, C_PRED_INVALID, 2 }
        ChromaPredDcLeft(predu, frmbuffer->csuleft, chroma_h);
        ChromaPredDcLeft(predv, frmbuffer->csvleft, chroma_h);
        cavlcbuffer->ChromaMode = C_PRED_DC_L;
        int BestCost = kvsad(frmbuffer->encu, predu, chroma_size) +
                       kvsad(frmbuffer->encv, predv, chroma_size) +
                       iLambda * iCurCost_map[C_PRED_DC_L];
        ChromaPredH(tmppred, frmbuffer->csuleft, chroma_h);
        ChromaPredH(tmppred + chroma_size, frmbuffer->csvleft, chroma_h);
        int CurCost = kvsad(frmbuffer->encu, tmppred, chroma_size) +
                      kvsad(frmbuffer->encv, tmppred + chroma_size, chroma_size) +
                      iLambda * iCurCost_map[C_PRED_H];
        if(CurCost < BestCost){
            BestCost = CurCost;
            memcpy(predu, tmppred, chroma_size);
            memcpy(predv, tmppred + chroma_size, chroma_size);
            cavlcbuffer->ChromaMode = C_PRED_H;
        }
    } else if(neighbor == 2){
        //{ C_PRED_DC_T,   C_PRED_V,       C_PRED_INVALID, C_PRED_INVALID, 2 }
        ChromaPredDcTop(predu, frmbuffer->csutop[x], chroma_h);
        ChromaPredDcTop(predv, frmbuffer->csvtop[x], chroma_h);
        cavlcbuffer->ChromaMode = C_PRED_DC_T;
        int BestCost = kvsad(frmbuffer->encu, predu, chroma_size) +
                       kvsad(frmbuffer->encv, predv, chroma_size) +
                       iLambda * iCurCost_map[C_PRED_DC_T];
        ChromaPredV(tmppred, frmbuffer->csutop[x], chroma_h);
        ChromaPredV(tmppred + chroma_size, frmbuffer->csvtop[x], chroma_h);
        int CurCost = kvsad(frmbuffer->encu, tmppred, chroma_size) +
                      kvsad(frmbuffer->encv, tmppred + chroma_size, chroma_size) +
                      iLambda * iCurCost_map[C_PRED_V];
        if(CurCost < BestCost){
            BestCost = CurCost;
            memcpy(predu, tmppred, chroma_size);
            memcpy(predv, tmppred + chroma_size, chroma_size);
            cavlcbuffer->ChromaMode = C_PRED_V;
        }
    } else {//neighbor == 7
        //{ C_PRED_V,      C_PRED_H,       C_PRED_DC,      C_PRED_P,       4 }
        ChromaPredV(predu, frmbuffer->csutop[x], chroma_h);
        ChromaPredV(predv, frmbuffer->csvtop[x], chroma_h);
        cavlcbuffer->ChromaMode = C_PRED_V;
        int BestCost = kvsad(frmbuffer->encu, predu, chroma_size) +
                       kvsad(frmbuffer->encv, predv, chroma_size) +
                       iLambda * iCurCost_map[C_PRED_V];
        ChromaPredH(tmppred, frmbuffer->csuleft, chroma_h);
        ChromaPredH(tmppred + chroma_size, frmbuffer->csvleft, chroma_h);
        int CurCost = kvsad(frmbuffer->encu, tmppred, chroma_size) +
                      kvsad(frmbuffer->encv, tmppred + chroma_size, chroma_size) +
                      iLambda * iCurCost_map[C_PRED_H];
        if(CurCost < BestCost){
            BestCost = CurCost;
            memcpy(predu, tmppred, chroma_size);
            memcpy(predv, tmppred + chroma_size, chroma_size);
            cavlcbuffer->ChromaMode = C_PRED_H;
        }
        ChromaPredDc(tmppred, frmbuffer->csutop[x], frmbuffer->csuleft, chroma_h);
        ChromaPredDc(tmppred + chroma_size, frmbuffer->csvtop[x], frmbuffer->csvleft, chroma_h);
        CurCost = kvsad(frmbuffer->encu, tmppred, chroma_size) +
                  kvsad(frmbuffer->encv, tmppred + chroma_size, chroma_size) +
                  iLambda * iCurCost_map[C_PRED_DC];
        if(CurCost < BestCost){
            BestCost = CurCost;
            memcpy(predu, tmppred, chroma_size);
            memcpy(predv, tmppred + chroma_size, chroma_size);
            cavlcbuffer->ChromaMode = C_PRED_DC;
        }
        ChromaPredPlane(tmppred, frmbuffer->csutop[x], frmbuffer->csuleft, chroma_h);
        ChromaPredPlane(tmppred + chroma_size, frmbuffer->csvtop[x], frmbuffer->csvleft, chroma_h);
        CurCost = kvsad(frmbuffer->encu, tmppred, chroma_size) +
                  kvsad(frmbuffer->encv, tmppred + chroma_size, chroma_size) +
                  iLambda * iCurCost_map[C_PRED_P];
        if(CurCost < BestCost){
            BestCost = CurCost;
            memcpy(predu, tmppred, chroma_size);
            memcpy(predv, tmppred + chroma_size, chroma_size);
            cavlcbuffer->ChromaMode = C_PRED_P;
        }
    }
    //Encode UV
    int16_t pResu[CHROMA_MB_MAX_SAMPLES];
    int16_t pResv[CHROMA_MB_MAX_SAMPLES];
    int16_t aDct2x2u[CHROMA_DC_MAX_COEFFS];
    int16_t aDct2x2v[CHROMA_DC_MAX_COEFFS];
    int16_t aMaxu[CHROMA_BLOCK_MAX_COUNT];
    int16_t aMaxv[CHROMA_BLOCK_MAX_COUNT];
    uint8_t ChromaQp = g_kuiChromaQpTable[CLIP3_QP_0_51(frameSet->global_qp + frameSet->ChromaQpIndexOffset)];
    uint8_t ChromaQpDc = ChromaQp;
    if (frameSet->chroma_format_idc == CHROMA_FORMAT_422)
        ChromaQpDc = (uint8_t)CLIP3_QP_0_51(ChromaQp + 3);
    const int16_t* pMF = g_kiQuantMF[ChromaQp];
    const int16_t* pFF = g_iQuantIntraFF[ChromaQp];
    const int16_t* pMFdc = g_kiQuantMF[ChromaQpDc];
    const int16_t* pFFdc = g_iQuantIntraFF[ChromaQpDc];
    DctFourT4_c(pResu, frmbuffer->encu, 8, predu, 8);
    DctFourT4_c(pResv, frmbuffer->encv, 8, predv, 8);
    if (chroma_h == 16) {
        DctFourT4_c(pResu + 64, frmbuffer->encu + 64, 8, predu + 64, 8);
        DctFourT4_c(pResv + 64, frmbuffer->encv + 64, 8, predv + 64, 8);
    }
    uint32_t uiNoneZeroCountMbDcU = 0;
    uint32_t uiNoneZeroCountMbDcV = 0;
    if (frameSet->chroma_format_idc == CHROMA_FORMAT_422) {
        uiNoneZeroCountMbDcU = WelsHadamardQuant2x4_c(pResu, pFFdc[0] << 1, pMFdc[0] >> 1,
                                                     aDct2x2u, cavlcbuffer->ChromaDc[0]);
        uiNoneZeroCountMbDcV = WelsHadamardQuant2x4_c(pResv, pFFdc[0] << 1, pMFdc[0] >> 1,
                                                     aDct2x2v, cavlcbuffer->ChromaDc[1]);
    } else {
        uiNoneZeroCountMbDcU = WelsHadamardQuant2x2_c(pResu, pFF[0] << 1, pMF[0] >> 1,
                                                     aDct2x2u, cavlcbuffer->ChromaDc[0]);
        uiNoneZeroCountMbDcV = WelsHadamardQuant2x2_c(pResv, pFF[0] << 1, pMF[0] >> 1,
                                                     aDct2x2v, cavlcbuffer->ChromaDc[1]);
    }
    WelsQuantFour4x4Max_c(pResu, pFF, pMF, aMaxu);
    WelsQuantFour4x4Max_c(pResv, pFF, pMF, aMaxv);
    if (chroma_h == 16) {
        WelsQuantFour4x4Max_c(pResu + 64, pFF, pMF, aMaxu + 4);
        WelsQuantFour4x4Max_c(pResv + 64, pFF, pMF, aMaxv + 4);
    }
    for (int j = 0; j < chroma_blocks; j++) {
        WelsScan4x4Ac_c(cavlcbuffer->ChromaBlock[j], &pResu[j * 16]);
        WelsScan4x4Ac_c(cavlcbuffer->ChromaBlock[chroma_blocks + j], &pResv[j * 16]);
        frmbuffer->NZC_uv[j] = WelsGetNoneZeroCount_c(cavlcbuffer->ChromaBlock[j]);
        frmbuffer->NZC_uv[chroma_blocks + j] =
            WelsGetNoneZeroCount_c(cavlcbuffer->ChromaBlock[chroma_blocks + j]);
    }
    uint8_t max_flag = 0;
    for (int j = 0; j < chroma_blocks; j++)
        max_flag |= (aMaxu[j] != 0) | (aMaxv[j] != 0);
    WelsDequantFour4x4_c(pResu, g_kuiDequantCoeff[ChromaQp]);
    WelsDequantFour4x4_c(pResv, g_kuiDequantCoeff[ChromaQp]);
    if (chroma_h == 16) {
        WelsDequantFour4x4_c(pResu + 64, g_kuiDequantCoeff[ChromaQp]);
        WelsDequantFour4x4_c(pResv + 64, g_kuiDequantCoeff[ChromaQp]);
    }
    if (frameSet->chroma_format_idc == CHROMA_FORMAT_422) {
        const int dc_pos[8] = {0, 16, 32, 48, 64, 80, 96, 112};
        WelsDequantIHadamard2x4Dc(aDct2x2u, g_kuiDequantCoeff[ChromaQpDc][0]);
        WelsDequantIHadamard2x4Dc(aDct2x2v, g_kuiDequantCoeff[ChromaQpDc][0]);
        for (int i = 0; i < 8; i++) {
            pResu[dc_pos[i]] = aDct2x2u[i];
            pResv[dc_pos[i]] = aDct2x2v[i];
        }
    } else {
        WelsDequantIHadamard2x2Dc(aDct2x2u, g_kuiDequantCoeff[ChromaQp][0]);
        WelsDequantIHadamard2x2Dc(aDct2x2v, g_kuiDequantCoeff[ChromaQp][0]);
        pResu[0]  = aDct2x2u[0];
        pResu[16] = aDct2x2u[1];
        pResu[32] = aDct2x2u[2];
        pResu[48] = aDct2x2u[3];
        pResv[0]  = aDct2x2v[0];
        pResv[16] = aDct2x2v[1];
        pResv[32] = aDct2x2v[2];
        pResv[48] = aDct2x2v[3];
    }
    if(max_flag)
        cavlcbuffer->Cbpuv = 0x2;
    else if((uiNoneZeroCountMbDcU > 0) | (uiNoneZeroCountMbDcV > 0))
        cavlcbuffer->Cbpuv = 0x1;
    else
        cavlcbuffer->Cbpuv = 0x0;
    WelsIDctFourT4Rec_c(frmbuffer->csu, 8, predu, 8, pResu);
    WelsIDctFourT4Rec_c(frmbuffer->csv, 8, predv, 8, pResv);
    if (chroma_h == 16) {
        WelsIDctFourT4Rec_c(frmbuffer->csu + 64, 8, predu + 64, 8, pResu + 64);
        WelsIDctFourT4Rec_c(frmbuffer->csv + 64, 8, predv + 64, 8, pResv + 64);
    }
}
static int Luma4x4Offset(int blk) {
    int blk_x = blk & 3;
    int blk_y = blk >> 2;
    int group = (blk_y >> 1) * 2 + (blk_x >> 1);
    int local = (blk_y & 1) * 2 + (blk_x & 1);
    return group * 64 + local * 16;
}
static void EncodeInterLumaMb(const frameSetting* frameSet, const uint8_t* src_y,
                              int mb_x, int mb_y, const uint8_t* ref_y,
                              FrameBuffer* frmbuffer, CavlcBufferI4x4* cavlcbuffer) {
    LoadLumaMbFromSrc(frameSet, src_y, mb_x, mb_y, frmbuffer->ency);
    cavlcbuffer->Cbp = 0;
    int16_t pRes[256];
    DctMb(pRes, frmbuffer->ency, 16, (uint8_t*)ref_y);
    const int16_t* pMF = g_kiQuantMF[frameSet->global_qp];
    const int16_t* pFF = g_kiQuantInterFF[frameSet->global_qp];
    for (int si = 0; si < 16; si++) {
        int blk = g_kuiScan4[si];
        int blk_x = blk & 3;
        int blk_y = blk >> 2;
        int group = (blk_y >> 1) * 2 + (blk_x >> 1);
        int offset = Luma4x4Offset(blk);
        WelsQuant4x4_c(pRes + offset, pFF, pMF);
        WelsScan4x4DcAc_c(cavlcbuffer->LumaBlock[si], pRes + offset);
        int nz = WelsGetNoneZeroCount_c(cavlcbuffer->LumaBlock[si]);
        frmbuffer->NZC_i4[g_kuiMbCountScan4Idx[si]] = nz;
        if (nz > 0)
            cavlcbuffer->Cbp |= 1 << group;
    }
}
static void EncodeInterChromaMb(const frameSetting* frameSet, const uint8_t* src_u,
                                const uint8_t* src_v, int mb_x, int mb_y,
                                const uint8_t* ref_u, const uint8_t* ref_v,
                                FrameBuffer* frmbuffer, CavlcBuffer* cavlcbuffer) {
    LoadChromaMbFromSrc(frameSet, src_u, mb_x, mb_y, frmbuffer->encu);
    LoadChromaMbFromSrc(frameSet, src_v, mb_x, mb_y, frmbuffer->encv);
    const int chroma_h = frameSet->chroma_mb_height;
    const int chroma_blocks = frameSet->chroma_block_count;
    int16_t pResu[CHROMA_MB_MAX_SAMPLES];
    int16_t pResv[CHROMA_MB_MAX_SAMPLES];
    int16_t aDct2x2u[CHROMA_DC_MAX_COEFFS];
    int16_t aDct2x2v[CHROMA_DC_MAX_COEFFS];
    int16_t aMaxu[CHROMA_BLOCK_MAX_COUNT];
    int16_t aMaxv[CHROMA_BLOCK_MAX_COUNT];
    uint8_t ChromaQp = g_kuiChromaQpTable[CLIP3_QP_0_51(frameSet->global_qp +
                                                       frameSet->ChromaQpIndexOffset)];
    uint8_t ChromaQpDc = ChromaQp;
    if (frameSet->chroma_format_idc == CHROMA_FORMAT_422)
        ChromaQpDc = (uint8_t)CLIP3_QP_0_51(ChromaQp + 3);
    const int16_t* pMF = g_kiQuantMF[ChromaQp];
    const int16_t* pFF = g_kiQuantInterFF[ChromaQp];
    const int16_t* pMFdc = g_kiQuantMF[ChromaQpDc];
    const int16_t* pFFdc = g_kiQuantInterFF[ChromaQpDc];
    DctFourT4_c(pResu, frmbuffer->encu, 8, (uint8_t*)ref_u, 8);
    DctFourT4_c(pResv, frmbuffer->encv, 8, (uint8_t*)ref_v, 8);
    if (chroma_h == 16) {
        DctFourT4_c(pResu + 64, frmbuffer->encu + 64, 8, (uint8_t*)ref_u + 64, 8);
        DctFourT4_c(pResv + 64, frmbuffer->encv + 64, 8, (uint8_t*)ref_v + 64, 8);
    }
    uint32_t uiNoneZeroCountMbDcU = 0;
    uint32_t uiNoneZeroCountMbDcV = 0;
    if (frameSet->chroma_format_idc == CHROMA_FORMAT_422) {
        uiNoneZeroCountMbDcU = WelsHadamardQuant2x4_c(pResu, pFFdc[0] << 1, pMFdc[0] >> 1,
                                                     aDct2x2u, cavlcbuffer->ChromaDc[0]);
        uiNoneZeroCountMbDcV = WelsHadamardQuant2x4_c(pResv, pFFdc[0] << 1, pMFdc[0] >> 1,
                                                     aDct2x2v, cavlcbuffer->ChromaDc[1]);
    } else {
        uiNoneZeroCountMbDcU = WelsHadamardQuant2x2_c(pResu, pFF[0] << 1, pMF[0] >> 1,
                                                     aDct2x2u, cavlcbuffer->ChromaDc[0]);
        uiNoneZeroCountMbDcV = WelsHadamardQuant2x2_c(pResv, pFF[0] << 1, pMF[0] >> 1,
                                                     aDct2x2v, cavlcbuffer->ChromaDc[1]);
    }
    WelsQuantFour4x4Max_c(pResu, pFF, pMF, aMaxu);
    WelsQuantFour4x4Max_c(pResv, pFF, pMF, aMaxv);
    if (chroma_h == 16) {
        WelsQuantFour4x4Max_c(pResu + 64, pFF, pMF, aMaxu + 4);
        WelsQuantFour4x4Max_c(pResv + 64, pFF, pMF, aMaxv + 4);
    }
    for (int j = 0; j < chroma_blocks; j++) {
        WelsScan4x4Ac_c(cavlcbuffer->ChromaBlock[j], &pResu[j * 16]);
        WelsScan4x4Ac_c(cavlcbuffer->ChromaBlock[chroma_blocks + j], &pResv[j * 16]);
        frmbuffer->NZC_uv[j] = WelsGetNoneZeroCount_c(cavlcbuffer->ChromaBlock[j]);
        frmbuffer->NZC_uv[chroma_blocks + j] =
            WelsGetNoneZeroCount_c(cavlcbuffer->ChromaBlock[chroma_blocks + j]);
    }
    uint8_t max_flag = 0;
    for (int j = 0; j < chroma_blocks; j++)
        max_flag |= (aMaxu[j] != 0) | (aMaxv[j] != 0);
    if (max_flag)
        cavlcbuffer->Cbpuv = 0x2;
    else if ((uiNoneZeroCountMbDcU > 0) | (uiNoneZeroCountMbDcV > 0))
        cavlcbuffer->Cbpuv = 0x1;
    else
        cavlcbuffer->Cbpuv = 0x0;
}
int32_t CavlcParamCal_c (int16_t* pCoffLevel, uint8_t* pRun, int16_t* pLevel, int32_t* pTotalCoeff ,
                         int32_t iLastIndex) {
  int32_t iTotalZeros = 0;
  int32_t iTotalCoeffs = 0;
  while (iLastIndex >= 0 && pCoffLevel[iLastIndex] == 0) {
    -- iLastIndex;
  }
  while (iLastIndex >= 0) {
    int32_t iCountZero = 0;
    pLevel[iTotalCoeffs] = pCoffLevel[iLastIndex--];
    while (iLastIndex >= 0 && pCoffLevel[iLastIndex] == 0) {
      ++ iCountZero;
      -- iLastIndex;
    }
    iTotalZeros += iCountZero;
    pRun[iTotalCoeffs++] = iCountZero;
  }
  *pTotalCoeff = iTotalCoeffs;
  return iTotalZeros;
}

int32_t  WriteBlockResidualCavlc (int16_t* pCoffLevel, int32_t iEndIdx,
                                  int32_t iCalRunLevelFlag,
                                  int32_t iResidualProperty, int8_t iNC, SBitStringAux* pBs,
                                  uint8_t chroma_format_idc) {
  int16_t iLevel[16];
  uint8_t uiRun[16];
  int32_t iTotalCoeffs = 0;
  int32_t iTrailingOnes = 0;
  int32_t iTotalZeros = 0, iZerosLeft = 0;
  uint32_t uiSign = 0;
  int32_t iLevelCode = 0, iLevelPrefix = 0, iLevelSuffix = 0, uiSuffixLength = 0, iLevelSuffixSize = 0;
  int32_t iValue = 0, iThreshold, iZeroLeft;
  int32_t n = 0;
  int32_t i = 0;
  if (iCalRunLevelFlag) {
    int32_t iCount = 0;
    iTotalZeros = CavlcParamCal_c (pCoffLevel, uiRun, iLevel, &iTotalCoeffs, iEndIdx);
    iCount = (iTotalCoeffs > 3) ? 3 : iTotalCoeffs;
    for (i = 0; i < iCount ; i++) {
      if (WELS_ABS (iLevel[i]) == 1) {
        iTrailingOnes ++;
        uiSign <<= 1;
        if (iLevel[i] < 0)
          uiSign |= 1;
      } else {
        break;
      }
    }
  }
  /*Step 3: coeff token */
  const uint8_t* upCoeffToken;
  if (CHROMA_DC == iResidualProperty) {
    if (chroma_format_idc == CHROMA_FORMAT_422)
      upCoeffToken = &g_kuiVlcCoeffTokenChromaDc422[iTotalCoeffs][iTrailingOnes][0];
    else
      upCoeffToken = &g_kuiVlcCoeffToken[4][iTotalCoeffs][iTrailingOnes][0]; //nc == -1
  } else {
    upCoeffToken = &g_kuiVlcCoeffToken[g_kuiEncNcMapTable[iNC]][iTotalCoeffs][iTrailingOnes][0];
  }
  iValue = upCoeffToken[0];
  n = upCoeffToken[1];
  if (iTotalCoeffs == 0) {
    BsWriteBits(pBs, n, iValue);
    return 0;
  }

  /* Step 4: */
  /*  trailing */
  n += iTrailingOnes;
  iValue = (iValue << iTrailingOnes) + uiSign;
  BsWriteBits(pBs, n, iValue);
  /*  levels */
  uiSuffixLength = (iTotalCoeffs > 10 && iTrailingOnes < 3) ? 1 : 0;
  for (i = iTrailingOnes; i < iTotalCoeffs; i++) {
    int32_t iVal = iLevel[i];
    iLevelCode = (iVal - 1) * (1 << 1);
    uiSign = (iLevelCode >> 31);
    iLevelCode = (iLevelCode ^ uiSign) + (uiSign << 1);
    iLevelCode -= ((i == iTrailingOnes) && (iTrailingOnes < 3)) << 1;
    iLevelPrefix = iLevelCode >> uiSuffixLength;
    iLevelSuffixSize = uiSuffixLength;
    iLevelSuffix = iLevelCode - (iLevelPrefix << uiSuffixLength);
    if (iLevelPrefix >= 14 && iLevelPrefix < 30 && uiSuffixLength == 0) {
      iLevelPrefix = 14;
      iLevelSuffix = iLevelCode - iLevelPrefix;
      iLevelSuffixSize = 4;
    } else if (iLevelPrefix >= 15) {
      iLevelPrefix = 15;
      iLevelSuffix = iLevelCode - (iLevelPrefix << uiSuffixLength);
      //for baseline profile,overflow when the length of iLevelSuffix is larger than 11.
      if (iLevelSuffix >> 11)
        return 1; //Overflow
      if (uiSuffixLength == 0) {
        iLevelSuffix -= 15;
      }
      iLevelSuffixSize = 12;
    }
    n = iLevelPrefix + 1 + iLevelSuffixSize;
    iValue = ((1 << iLevelSuffixSize) | iLevelSuffix);
    BsWriteBits(pBs, n, iValue);
    uiSuffixLength += !uiSuffixLength;
    iThreshold = 3 << (uiSuffixLength - 1);
    uiSuffixLength += ((iVal > iThreshold) || (iVal < -iThreshold)) && (uiSuffixLength < 6);
  }
  /* Step 5: total zeros */
  if (iTotalCoeffs < iEndIdx + 1) {
    if (CHROMA_DC != iResidualProperty) {
      const uint8_t* upTotalZeros = &g_kuiVlcTotalZeros[iTotalCoeffs][iTotalZeros][0];
      n = upTotalZeros[1];
      iValue = upTotalZeros[0];
      BsWriteBits(pBs, n, iValue);
    } else if (chroma_format_idc == CHROMA_FORMAT_422) {
      const uint8_t* upTotalZeros = &g_kuiVlcTotalZerosChromaDc422[iTotalCoeffs][iTotalZeros][0];
      n = upTotalZeros[1];
      iValue = upTotalZeros[0];
      BsWriteBits(pBs, n, iValue);
    } else {
      const uint8_t* upTotalZeros = &g_kuiVlcTotalZerosChromaDc[iTotalCoeffs][iTotalZeros][0];
      n = upTotalZeros[1];
      iValue = upTotalZeros[0];
      BsWriteBits(pBs, n, iValue);
    }
  }
  /* Step 6: pRun before */
  iZerosLeft = iTotalZeros;
  for (i = 0; i + 1 < iTotalCoeffs && iZerosLeft > 0; ++ i) {
    const uint8_t uirun = uiRun[i];
    iZeroLeft = g_kuiZeroLeftMap[iZerosLeft];
    n = g_kuiVlcRunBefore[iZeroLeft][uirun][1];
    iValue = g_kuiVlcRunBefore[iZeroLeft][uirun][0];
    BsWriteBits(pBs, n, iValue);
    iZerosLeft -= uirun;
  }
  return 0;
}
void UpdateNoneZeroCoeffCount(CavlcBufferI16x16 *cavlcbuffer, FrameBuffer *frmbuffer, int x, int y){
    cavlcbuffer->NonZeroCoeffCount[0] = 0; //None use
    cavlcbuffer->NonZeroCoeffCount[1] = (y > 0)? frmbuffer->NZCytop[x][0] : -1;
    cavlcbuffer->NonZeroCoeffCount[2] = (y > 0)? frmbuffer->NZCytop[x][1] : -1;
    cavlcbuffer->NonZeroCoeffCount[3] = (y > 0)? frmbuffer->NZCytop[x][2] : -1;
    cavlcbuffer->NonZeroCoeffCount[4] = (y > 0)? frmbuffer->NZCytop[x][3] : -1;
    cavlcbuffer->NonZeroCoeffCount[5] = 0; //None use
    cavlcbuffer->NonZeroCoeffCount[6] = (y > 0)? frmbuffer->NZCutop[x][0] : -1;
    cavlcbuffer->NonZeroCoeffCount[7] = (y > 0)? frmbuffer->NZCutop[x][1] : -1;
    cavlcbuffer->NonZeroCoeffCount[8] = (x > 0)? frmbuffer->NZCyleft[0] : -1;
    cavlcbuffer->NonZeroCoeffCount[9] = frmbuffer->NZC_i16[0];
    cavlcbuffer->NonZeroCoeffCount[10] = frmbuffer->NZC_i16[1];
    cavlcbuffer->NonZeroCoeffCount[11] = frmbuffer->NZC_i16[2];
    cavlcbuffer->NonZeroCoeffCount[12] = frmbuffer->NZC_i16[3];
    cavlcbuffer->NonZeroCoeffCount[13] = (x > 0)? frmbuffer->NZCuleft[0] : -1;
    cavlcbuffer->NonZeroCoeffCount[14] = frmbuffer->NZC_uv[0];
    cavlcbuffer->NonZeroCoeffCount[15] = frmbuffer->NZC_uv[1];
    cavlcbuffer->NonZeroCoeffCount[16] = (x > 0)? frmbuffer->NZCyleft[1] : -1;
    cavlcbuffer->NonZeroCoeffCount[17] = frmbuffer->NZC_i16[4];
    cavlcbuffer->NonZeroCoeffCount[18] = frmbuffer->NZC_i16[5];
    cavlcbuffer->NonZeroCoeffCount[19] = frmbuffer->NZC_i16[6];
    cavlcbuffer->NonZeroCoeffCount[20] = frmbuffer->NZC_i16[7];
    cavlcbuffer->NonZeroCoeffCount[21] = (x > 0)? frmbuffer->NZCuleft[1] : -1;
    cavlcbuffer->NonZeroCoeffCount[22] = frmbuffer->NZC_uv[4];
    cavlcbuffer->NonZeroCoeffCount[23] = frmbuffer->NZC_uv[5];
    cavlcbuffer->NonZeroCoeffCount[24] = (x > 0)? frmbuffer->NZCyleft[2] : -1;
    cavlcbuffer->NonZeroCoeffCount[25] = frmbuffer->NZC_i16[8];
    cavlcbuffer->NonZeroCoeffCount[26] = frmbuffer->NZC_i16[9];
    cavlcbuffer->NonZeroCoeffCount[27] = frmbuffer->NZC_i16[10];
    cavlcbuffer->NonZeroCoeffCount[28] = frmbuffer->NZC_i16[11];
    cavlcbuffer->NonZeroCoeffCount[29] = 0; //None use
    cavlcbuffer->NonZeroCoeffCount[30] = (y > 0)? frmbuffer->NZCvtop[x][0] : -1;
    cavlcbuffer->NonZeroCoeffCount[31] = (y > 0)? frmbuffer->NZCvtop[x][1] : -1;
    cavlcbuffer->NonZeroCoeffCount[32] = (x > 0)? frmbuffer->NZCyleft[3] : -1;
    cavlcbuffer->NonZeroCoeffCount[33] = frmbuffer->NZC_i16[12];
    cavlcbuffer->NonZeroCoeffCount[34] = frmbuffer->NZC_i16[13];
    cavlcbuffer->NonZeroCoeffCount[35] = frmbuffer->NZC_i16[14];
    cavlcbuffer->NonZeroCoeffCount[36] = frmbuffer->NZC_i16[15];
    cavlcbuffer->NonZeroCoeffCount[37] = (x > 0)? frmbuffer->NZCvleft[0] : -1;
    cavlcbuffer->NonZeroCoeffCount[38] = frmbuffer->NZC_uv[2];
    cavlcbuffer->NonZeroCoeffCount[39] = frmbuffer->NZC_uv[3];
    cavlcbuffer->NonZeroCoeffCount[40] = 0; //None use
    cavlcbuffer->NonZeroCoeffCount[41] = 0; //None use
    cavlcbuffer->NonZeroCoeffCount[42] = 0; //None use
    cavlcbuffer->NonZeroCoeffCount[43] = 0; //None use
    cavlcbuffer->NonZeroCoeffCount[44] = 0; //None use
    cavlcbuffer->NonZeroCoeffCount[45] = (x > 0)? frmbuffer->NZCvleft[1] : -1;
    cavlcbuffer->NonZeroCoeffCount[46] = frmbuffer->NZC_uv[6];
    cavlcbuffer->NonZeroCoeffCount[47] = frmbuffer->NZC_uv[7];
}
void UpdateNoneZeroCoeffCount_i4x4(CavlcBufferI4x4 *cavlcbuffer, FrameBuffer *frmbuffer, int x, int y){
    cavlcbuffer->NonZeroCoeffCount[0] = 0; //None use
    cavlcbuffer->NonZeroCoeffCount[1] = (y > 0)? frmbuffer->NZCytop[x][0] : -1;
    cavlcbuffer->NonZeroCoeffCount[2] = (y > 0)? frmbuffer->NZCytop[x][1] : -1;
    cavlcbuffer->NonZeroCoeffCount[3] = (y > 0)? frmbuffer->NZCytop[x][2] : -1;
    cavlcbuffer->NonZeroCoeffCount[4] = (y > 0)? frmbuffer->NZCytop[x][3] : -1;
    cavlcbuffer->NonZeroCoeffCount[5] = 0; //None use
    cavlcbuffer->NonZeroCoeffCount[6] = (y > 0)? frmbuffer->NZCutop[x][0] : -1;
    cavlcbuffer->NonZeroCoeffCount[7] = (y > 0)? frmbuffer->NZCutop[x][1] : -1;
    cavlcbuffer->NonZeroCoeffCount[8] = (x > 0)? frmbuffer->NZCyleft[0] : -1;
    cavlcbuffer->NonZeroCoeffCount[9] = frmbuffer->NZC_i4[0];
    cavlcbuffer->NonZeroCoeffCount[10] = frmbuffer->NZC_i4[1];
    cavlcbuffer->NonZeroCoeffCount[11] = frmbuffer->NZC_i4[2];
    cavlcbuffer->NonZeroCoeffCount[12] = frmbuffer->NZC_i4[3];
    cavlcbuffer->NonZeroCoeffCount[13] = (x > 0)? frmbuffer->NZCuleft[0] : -1;
    cavlcbuffer->NonZeroCoeffCount[14] = frmbuffer->NZC_uv[0];
    cavlcbuffer->NonZeroCoeffCount[15] = frmbuffer->NZC_uv[1];
    cavlcbuffer->NonZeroCoeffCount[16] = (x > 0)? frmbuffer->NZCyleft[1] : -1;
    cavlcbuffer->NonZeroCoeffCount[17] = frmbuffer->NZC_i4[4];
    cavlcbuffer->NonZeroCoeffCount[18] = frmbuffer->NZC_i4[5];
    cavlcbuffer->NonZeroCoeffCount[19] = frmbuffer->NZC_i4[6];
    cavlcbuffer->NonZeroCoeffCount[20] = frmbuffer->NZC_i4[7];
    cavlcbuffer->NonZeroCoeffCount[21] = (x > 0)? frmbuffer->NZCuleft[1] : -1;
    cavlcbuffer->NonZeroCoeffCount[22] = frmbuffer->NZC_uv[4];
    cavlcbuffer->NonZeroCoeffCount[23] = frmbuffer->NZC_uv[5];
    cavlcbuffer->NonZeroCoeffCount[24] = (x > 0)? frmbuffer->NZCyleft[2] : -1;
    cavlcbuffer->NonZeroCoeffCount[25] = frmbuffer->NZC_i4[8];
    cavlcbuffer->NonZeroCoeffCount[26] = frmbuffer->NZC_i4[9];
    cavlcbuffer->NonZeroCoeffCount[27] = frmbuffer->NZC_i4[10];
    cavlcbuffer->NonZeroCoeffCount[28] = frmbuffer->NZC_i4[11];
    cavlcbuffer->NonZeroCoeffCount[29] = 0; //None use
    cavlcbuffer->NonZeroCoeffCount[30] = (y > 0)? frmbuffer->NZCvtop[x][0] : -1;
    cavlcbuffer->NonZeroCoeffCount[31] = (y > 0)? frmbuffer->NZCvtop[x][1] : -1;
    cavlcbuffer->NonZeroCoeffCount[32] = (x > 0)? frmbuffer->NZCyleft[3] : -1;
    cavlcbuffer->NonZeroCoeffCount[33] = frmbuffer->NZC_i4[12];
    cavlcbuffer->NonZeroCoeffCount[34] = frmbuffer->NZC_i4[13];
    cavlcbuffer->NonZeroCoeffCount[35] = frmbuffer->NZC_i4[14];
    cavlcbuffer->NonZeroCoeffCount[36] = frmbuffer->NZC_i4[15];
    cavlcbuffer->NonZeroCoeffCount[37] = (x > 0)? frmbuffer->NZCvleft[0] : -1;
    cavlcbuffer->NonZeroCoeffCount[38] = frmbuffer->NZC_uv[2];
    cavlcbuffer->NonZeroCoeffCount[39] = frmbuffer->NZC_uv[3];
    cavlcbuffer->NonZeroCoeffCount[40] = 0; //None use
    cavlcbuffer->NonZeroCoeffCount[41] = 0; //None use
    cavlcbuffer->NonZeroCoeffCount[42] = 0; //None use
    cavlcbuffer->NonZeroCoeffCount[43] = 0; //None use
    cavlcbuffer->NonZeroCoeffCount[44] = 0; //None use
    cavlcbuffer->NonZeroCoeffCount[45] = (x > 0)? frmbuffer->NZCvleft[1] : -1;
    cavlcbuffer->NonZeroCoeffCount[46] = frmbuffer->NZC_uv[6];
    cavlcbuffer->NonZeroCoeffCount[47] = frmbuffer->NZC_uv[7];
}
static int8_t GetChromaNc(const FrameBuffer* frmbuffer, const frameSetting* frameSet,
                          int mb_x, int mb_y, int block_idx, bool is_v) {
    int chroma_blocks = frameSet->chroma_block_count;
    int row = block_idx >> 1;
    int col = block_idx & 1;
    int offset = is_v ? chroma_blocks : 0;
    int8_t left = -1;
    int8_t top = -1;
    if (col > 0) {
        left = (int8_t)frmbuffer->NZC_uv[offset + block_idx - 1];
    } else if (mb_x > 0) {
        left = is_v ? frmbuffer->NZCvleft[row] : frmbuffer->NZCuleft[row];
    }
    if (row > 0) {
        top = (int8_t)frmbuffer->NZC_uv[offset + block_idx - 2];
    } else if (mb_y > 0) {
        top = is_v ? frmbuffer->NZCvtop[mb_x][col] : frmbuffer->NZCutop[mb_x][col];
    }
    int8_t nC;
    WELS_NON_ZERO_COUNT_AVERAGE(nC, left, top);
    return nC;
}
bool cavlc_iframe_bitstream(SBitStringAux* pBs, CavlcBufferI16x16 *cav_i16,
                            CavlcBuffer *cavlcbuffer, frameSetting *frameSet,
                            FrameBuffer *frmbuffer, int mb_x, int mb_y){
    /* Step 1: write mb type and pred */
    //MB_TYPE_INTRA16x16
    uint8_t iCbpChroma = cavlcbuffer->Cbpuv;
    uint8_t iCbpLuma   = cav_i16->Cbp;
    BsWriteUE (pBs, 1 + g_kiMapModeI16x16[cav_i16->LumaI16x16Mode] + (iCbpChroma << 2) +
               (iCbpLuma == 0 ? 0 : 12));
    /* prediction: chroma */
    BsWriteUE (pBs, g_kiMapModeIntraChroma[cavlcbuffer->ChromaMode]);
    /* Step 2: write QP and residual */
    int32_t kiDeltaQp = frameSet->global_qp - frameSet->LastMb_qp;
    BsWriteSE (pBs, kiDeltaQp);
    frameSet->LastMb_qp = frameSet->global_qp;
    int8_t iA, iB, iC;
    /* DC luma */
    iA = cav_i16->NonZeroCoeffCount[8];
    iB = cav_i16->NonZeroCoeffCount[1];
    WELS_NON_ZERO_COUNT_AVERAGE (iC, iA, iB);
    if (WriteBlockResidualCavlc(cav_i16->LumaI16x16Dc, 15, 1, LUMA_4x4, iC, pBs,
                                frameSet->chroma_format_idc))
      return 1;//Overflow
    /* AC Luma */
    if (iCbpLuma) {
      for (int i = 0; i < 16; i++) {
        int32_t iIdx = g_kuiCache48CountScan4Idx[i];
        iA = cav_i16->NonZeroCoeffCount[iIdx - 1];
        iB = cav_i16->NonZeroCoeffCount[iIdx - 8];
        WELS_NON_ZERO_COUNT_AVERAGE (iC, iA, iB);
        if (WriteBlockResidualCavlc (cav_i16->LumaBlock[i], 14,
                                     cav_i16->NonZeroCoeffCount[iIdx] > 0, LUMA_AC, iC, pBs,
                                     frameSet->chroma_format_idc))
          return 1; //Overflow
      }
    }
    if (iCbpChroma) {
        int chroma_dc_end = (frameSet->chroma_format_idc == CHROMA_FORMAT_422) ? 7 : 3;
        /* Chroma DC residual present */
        if (WriteBlockResidualCavlc (cavlcbuffer->ChromaDc[0], chroma_dc_end, 1,
                                     CHROMA_DC, CHROMA_DC_NC_OFFSET, pBs,
                                     frameSet->chroma_format_idc))
        return 1;
        if (WriteBlockResidualCavlc (cavlcbuffer->ChromaDc[1], chroma_dc_end, 1,
                                     CHROMA_DC, CHROMA_DC_NC_OFFSET, pBs,
                                     frameSet->chroma_format_idc))
        return 1;

        /* Chroma AC residual present */
        if (iCbpChroma & 0x02) {
        int chroma_blocks = frameSet->chroma_block_count;
        for (int i = 0; i < chroma_blocks; i++) {
            iC = GetChromaNc(frmbuffer, frameSet, mb_x, mb_y, i, false);
            if (WriteBlockResidualCavlc (cavlcbuffer->ChromaBlock[i], 14,
                                         frmbuffer->NZC_uv[i] > 0, CHROMA_AC, iC, pBs,
                                         frameSet->chroma_format_idc))
                return 1; //Overflow
        }
        for (int i = 0; i < chroma_blocks; i++) {
            iC = GetChromaNc(frmbuffer, frameSet, mb_x, mb_y, i, true);
            if (WriteBlockResidualCavlc (cavlcbuffer->ChromaBlock[chroma_blocks + i], 14,
                                         frmbuffer->NZC_uv[chroma_blocks + i] > 0,
                                         CHROMA_AC, iC, pBs, frameSet->chroma_format_idc))
                return 1; //Overflow
        }
        }
    }
    //Check buffer
    if ((pBs->pCurBuf - pBs->pStartBuf) >= kMbBitstreamBufSize - 4)
        return 1; //Overflow
  return 0;
}
static uint8_t MapIntra4x4Cbp(uint8_t cbp) {
    for (int i = 0; i < 48; i++) {
        if (g_kuiIntra4x4CbpTable[i] == cbp)
            return (uint8_t)i;
    }
    return 0;
}
static uint8_t MapInterCbp(uint8_t cbp) {
    for (int i = 0; i < 48; i++) {
        if (g_kuiInterCbpTable[i] == cbp)
            return (uint8_t)i;
    }
    return 0;
}
bool cavlc_iframe_bitstream_i4x4(SBitStringAux* pBs, CavlcBufferI4x4 *cav_i4,
                                 CavlcBuffer *cavlcbuffer, frameSetting *frameSet,
                                 FrameBuffer *frmbuffer, int mb_x, int mb_y){
    BsWriteUE (pBs, 0); //MB_TYPE_INTRA4x4
    for (int si = 0; si < 16; si++) {
        int blk = g_kuiScan4[si];
        int pred_mode = cav_i4->LumaI4x4PredMode[blk];
        int mode = cav_i4->LumaI4x4Mode[blk];
        if (mode == pred_mode) {
            BsWriteOneBit(pBs, 1);
        } else {
            int rem = (mode < pred_mode) ? mode : (mode - 1);
            BsWriteOneBit(pBs, 0);
            BsWriteBits(pBs, 3, rem);
        }
    }
    BsWriteUE (pBs, g_kiMapModeIntraChroma[cavlcbuffer->ChromaMode]);

    uint8_t iCbpChroma = cavlcbuffer->Cbpuv;
    uint8_t iCbpLuma   = cav_i4->Cbp;
    uint8_t cbp = (uint8_t)((iCbpChroma << 4) | iCbpLuma);
    uint8_t coded_cpb = MapIntra4x4Cbp(cbp);
    BsWriteUE (pBs, coded_cpb);

    if (cbp > 0) {
        int32_t kiDeltaQp = frameSet->global_qp - frameSet->LastMb_qp;
        BsWriteSE (pBs, kiDeltaQp);
        frameSet->LastMb_qp = frameSet->global_qp;
    }

    int8_t iA, iB, iC;
    if (cbp > 0) {
        for (int si = 0; si < 16; si++) {
            int blk = g_kuiScan4[si];
            int blk_x = blk & 3;
            int blk_y = blk >> 2;
            int group = (blk_y >> 1) * 2 + (blk_x >> 1);
            if ((iCbpLuma & (1 << group)) == 0)
                continue;
            int32_t iIdx = g_kuiCache48CountScan4Idx[si];
            iA = cav_i4->NonZeroCoeffCount[iIdx - 1];
            iB = cav_i4->NonZeroCoeffCount[iIdx - 8];
            WELS_NON_ZERO_COUNT_AVERAGE (iC, iA, iB);
            if (WriteBlockResidualCavlc (cav_i4->LumaBlock[si], 15, 1, LUMA_4x4, iC, pBs,
                                         frameSet->chroma_format_idc))
                return 1; //Overflow
        }

        if (iCbpChroma) {
            int chroma_dc_end = (frameSet->chroma_format_idc == CHROMA_FORMAT_422) ? 7 : 3;
            if (WriteBlockResidualCavlc (cavlcbuffer->ChromaDc[0], chroma_dc_end, 1,
                                         CHROMA_DC, CHROMA_DC_NC_OFFSET, pBs,
                                         frameSet->chroma_format_idc))
                return 1;
            if (WriteBlockResidualCavlc (cavlcbuffer->ChromaDc[1], chroma_dc_end, 1,
                                         CHROMA_DC, CHROMA_DC_NC_OFFSET, pBs,
                                         frameSet->chroma_format_idc))
                return 1;

            if (iCbpChroma & 0x02) {
                int chroma_blocks = frameSet->chroma_block_count;
                for (int i = 0; i < chroma_blocks; i++) {
                    iC = GetChromaNc(frmbuffer, frameSet, mb_x, mb_y, i, false);
                    if (WriteBlockResidualCavlc (cavlcbuffer->ChromaBlock[i], 14,
                                                 frmbuffer->NZC_uv[i] > 0, CHROMA_AC, iC, pBs,
                                                 frameSet->chroma_format_idc))
                        return 1; //Overflow
                }
                for (int i = 0; i < chroma_blocks; i++) {
                    iC = GetChromaNc(frmbuffer, frameSet, mb_x, mb_y, i, true);
                    if (WriteBlockResidualCavlc (cavlcbuffer->ChromaBlock[chroma_blocks + i], 14,
                                                 frmbuffer->NZC_uv[chroma_blocks + i] > 0,
                                                 CHROMA_AC, iC, pBs,
                                                 frameSet->chroma_format_idc))
                        return 1; //Overflow
                }
            }
        }
    }
    if ((pBs->pCurBuf - pBs->pStartBuf) >= kMbBitstreamBufSize - 4)
        return 1;
    return 0;
}
static void UpdateNzcInter(FrameBuffer* frmbuffer, const frameSetting* frameSet, int mb_x) {
    frmbuffer->NZCyleft[0] = frmbuffer->NZC_i4[3];
    frmbuffer->NZCyleft[1] = frmbuffer->NZC_i4[7];
    frmbuffer->NZCyleft[2] = frmbuffer->NZC_i4[11];
    frmbuffer->NZCyleft[3] = frmbuffer->NZC_i4[15];
    int chroma_blocks = frameSet->chroma_block_count;
    for (int row = 0; row < frameSet->chroma_block_rows; row++) {
        frmbuffer->NZCuleft[row] = frmbuffer->NZC_uv[row * 2 + 1];
        frmbuffer->NZCvleft[row] = frmbuffer->NZC_uv[chroma_blocks + row * 2 + 1];
    }
    frmbuffer->NZCytop[mb_x][0] = frmbuffer->NZC_i4[12];
    frmbuffer->NZCytop[mb_x][1] = frmbuffer->NZC_i4[13];
    frmbuffer->NZCytop[mb_x][2] = frmbuffer->NZC_i4[14];
    frmbuffer->NZCytop[mb_x][3] = frmbuffer->NZC_i4[15];
    int bottom_row = frameSet->chroma_block_rows - 1;
    frmbuffer->NZCutop[mb_x][0] = frmbuffer->NZC_uv[bottom_row * 2 + 0];
    frmbuffer->NZCutop[mb_x][1] = frmbuffer->NZC_uv[bottom_row * 2 + 1];
    frmbuffer->NZCvtop[mb_x][0] = frmbuffer->NZC_uv[chroma_blocks + bottom_row * 2 + 0];
    frmbuffer->NZCvtop[mb_x][1] = frmbuffer->NZC_uv[chroma_blocks + bottom_row * 2 + 1];
}
static bool cavlc_pframe_mb_bitstream(SBitStringAux* pBs, CavlcBufferI4x4* cav_i4,
                                      CavlcBuffer* cavlcbuffer, const frameSetting* frameSet,
                                      FrameBuffer* frmbuffer, int mb_x, int mb_y,
                                      uint8_t* last_mb_qp) {
    BsWriteUE(pBs, 0); // P_L0_16x16
    BsWriteSE(pBs, 0); // mvd_x
    BsWriteSE(pBs, 0); // mvd_y
    uint8_t iCbpChroma = cavlcbuffer->Cbpuv;
    uint8_t iCbpLuma = cav_i4->Cbp;
    uint8_t cbp = (uint8_t)((iCbpChroma << 4) | iCbpLuma);
    uint8_t coded_cpb = MapInterCbp(cbp);
    BsWriteUE(pBs, coded_cpb);

    if (cbp > 0) {
        int32_t kiDeltaQp = frameSet->global_qp - *last_mb_qp;
        BsWriteSE(pBs, kiDeltaQp);
        *last_mb_qp = frameSet->global_qp;
    }

    if (cbp > 0) {
        int8_t iA, iB, iC;
        for (int si = 0; si < 16; si++) {
            int blk = g_kuiScan4[si];
            int blk_x = blk & 3;
            int blk_y = blk >> 2;
            int group = (blk_y >> 1) * 2 + (blk_x >> 1);
            if ((iCbpLuma & (1 << group)) == 0)
                continue;
            int32_t iIdx = g_kuiCache48CountScan4Idx[si];
            iA = cav_i4->NonZeroCoeffCount[iIdx - 1];
            iB = cav_i4->NonZeroCoeffCount[iIdx - 8];
            WELS_NON_ZERO_COUNT_AVERAGE(iC, iA, iB);
            if (WriteBlockResidualCavlc(cav_i4->LumaBlock[si], 15, 1, LUMA_4x4, iC, pBs,
                                        frameSet->chroma_format_idc))
                return true;
        }

        if (iCbpChroma) {
            int chroma_dc_end = (frameSet->chroma_format_idc == CHROMA_FORMAT_422) ? 7 : 3;
            if (WriteBlockResidualCavlc(cavlcbuffer->ChromaDc[0], chroma_dc_end, 1,
                                        CHROMA_DC, CHROMA_DC_NC_OFFSET, pBs,
                                        frameSet->chroma_format_idc))
                return true;
            if (WriteBlockResidualCavlc(cavlcbuffer->ChromaDc[1], chroma_dc_end, 1,
                                        CHROMA_DC, CHROMA_DC_NC_OFFSET, pBs,
                                        frameSet->chroma_format_idc))
                return true;

            if (iCbpChroma & 0x02) {
                int chroma_blocks = frameSet->chroma_block_count;
                for (int i = 0; i < chroma_blocks; i++) {
                    iC = GetChromaNc(frmbuffer, frameSet, mb_x, mb_y, i, false);
                    if (WriteBlockResidualCavlc(cavlcbuffer->ChromaBlock[i], 14,
                                                frmbuffer->NZC_uv[i] > 0, CHROMA_AC, iC, pBs,
                                                frameSet->chroma_format_idc))
                        return true;
                }
                for (int i = 0; i < chroma_blocks; i++) {
                    iC = GetChromaNc(frmbuffer, frameSet, mb_x, mb_y, i, true);
                    if (WriteBlockResidualCavlc(cavlcbuffer->ChromaBlock[chroma_blocks + i], 14,
                                                frmbuffer->NZC_uv[chroma_blocks + i] > 0,
                                                CHROMA_AC, iC, pBs,
                                                frameSet->chroma_format_idc))
                        return true;
                }
            }
        }
    }
    if ((pBs->pCurBuf - pBs->pStartBuf) >= frameSet->bitstream_size - 4)
        return true;
    return false;
}
static void WritePSliceHeader(SBitStringAux* pBs, const frameSetting* frameSet, uint16_t frame_num,
                              bool is_ref) {
    BsWriteUE(pBs, 0); //iFirstMbInSlice
    BsWriteUE(pBs, P_SLICE); //eSliceType
    BsWriteUE(pBs, 0); //iPpsId
    BsWriteBits(pBs, frameSet->log2_max_frame_num, frame_num);
    BsWriteOneBit(pBs, 0); //num_ref_idx_active_override_flag
    BsWriteOneBit(pBs, 1); //ref_pic_list_reordering_flag_l0
    BsWriteUE(pBs, 2); //reordering_of_pic_nums_idc (long_term_pic_num)
    BsWriteUE(pBs, 0); //long_term_pic_num
    BsWriteUE(pBs, 3); //reordering_of_pic_nums_idc (end)
    if (is_ref)
        BsWriteOneBit(pBs, 0); //adaptive_ref_pic_marking_mode_flag
    BsWriteSE(pBs, frameSet->global_qp - frameSet->init_qp); //iSliceQpDelta
    BsWriteUE(pBs, 1); //DisableDeblockingFilter
}
static bool EncodePFrameMb(PFrameContext* ctx, const frameSetting* frameSet, int mb_x, int mb_y,
                           const uint8_t* ref_y, const uint8_t* ref_u, const uint8_t* ref_v) {
    CavlcBufferI4x4 cav_i4;
    CavlcBuffer cav_uv;
    EncodeInterLumaMb(frameSet, ctx->src_y, mb_x, mb_y, ref_y, ctx->nzc, &cav_i4);
    EncodeInterChromaMb(frameSet, ctx->src_u, ctx->src_v, mb_x, mb_y, ref_u, ref_v,
                        ctx->nzc, &cav_uv);
    BsWriteUE(&ctx->bs, 0);
    UpdateNoneZeroCoeffCount_i4x4(&cav_i4, ctx->nzc, mb_x, mb_y);
    if (cavlc_pframe_mb_bitstream(&ctx->bs, &cav_i4, &cav_uv, frameSet, ctx->nzc,
                                  mb_x, mb_y, &ctx->last_mb_qp)) {
        return false;
    }
    UpdateNzcInter(ctx->nzc, frameSet, mb_x);
    return true;
}
static void FlushPSlice(PFrameContext* ctx, FILE* bsptr) {
    if (!ctx->active)
        return;
    BsWriteOneBit(&ctx->bs, 1);
    BsFlush(&ctx->bs);
    uint8_t nal_head[5] = {0, 0, 0, 1, 0x01};
    fwrite(nal_head, 1, 5, bsptr);
    uint8_t *pSrcPointer = ctx->bs.pStartBuf;
    int32_t iZeroCount   = 0;
    while (pSrcPointer < ctx->bs.pCurBuf) {
        if (iZeroCount == 2 && *pSrcPointer <= 3) {
            uint8_t three = 0x3;
            fwrite(&three, 1, 1, bsptr);
            iZeroCount = 0;
        }
        if (*pSrcPointer == 0) {
            ++iZeroCount;
        } else {
            iZeroCount = 0;
        }
        fwrite(pSrcPointer++, 1, 1, bsptr);
    }
}
// void backup_bitstream(SBitStringAux* pBsbackup, SBitStringAux* pBs){
//     pBsbackup->pStartBuf = pBs->pStartBuf;
//     pBsbackup->pCurBuf   = pBs->pCurBuf;
//     pBsbackup->uiCurBits = pBs->uiCurBits;
//     pBsbackup->iLeftBits = pBs->iLeftBits;
// }
// void recover_bitstream(SBitStringAux* pBsbackup, SBitStringAux* pBs){
//     pBs->pStartBuf = pBsbackup->pStartBuf;
//     pBs->pCurBuf   = pBsbackup->pCurBuf;
//     pBs->uiCurBits = pBsbackup->uiCurBits;
//     pBs->iLeftBits = pBsbackup->iLeftBits;
// }
static int BitsUsed(const SBitStringAux* pBs) {
    return (int)((pBs->pCurBuf - pBs->pStartBuf) * 8 + (32 - pBs->iLeftBits));
}
static uint32_t GetBitsFromBuffer(const uint8_t* buf, int bit_offset, int len) {
    uint32_t val = 0;
    for (int i = 0; i < len; i++) {
        int bit = bit_offset + i;
        int byte_idx = bit >> 3;
        int bit_in_byte = 7 - (bit & 7);
        val = (val << 1) | ((buf[byte_idx] >> bit_in_byte) & 1);
    }
    return val;
}
typedef struct BitReader {
    const uint8_t* buf;
    int bit_size;
    int bit_pos;
} BitReader;

typedef struct DecodeContext {
    BitReader br;
    FrameBuffer frmbuffer;
    uint8_t last_mb_qp;
    uint8_t slice_qp;
} DecodeContext;

static void BrInit(BitReader* br, const uint8_t* buf, int bit_size) {
    br->buf = buf;
    br->bit_size = bit_size;
    br->bit_pos = 0;
}

static uint32_t BrShowBits(const BitReader* br, int len) {
    if (len <= 0)
        return 0;
    return GetBitsFromBuffer(br->buf, br->bit_pos, len);
}

static void BrSkipBits(BitReader* br, int len) {
    br->bit_pos += len;
}

static uint32_t BrReadBits(BitReader* br, int len) {
    uint32_t val = BrShowBits(br, len);
    br->bit_pos += len;
    return val;
}

static uint32_t BrReadBit(BitReader* br) {
    return BrReadBits(br, 1);
}

static uint32_t BrReadUE(BitReader* br) {
    int leading_zero = 0;
    while (br->bit_pos < br->bit_size && BrReadBit(br) == 0) {
        leading_zero++;
    }
    if (leading_zero == 0)
        return 0;
    uint32_t suffix = BrReadBits(br, leading_zero);
    return ((1u << leading_zero) - 1u) + suffix;
}

static int32_t BrReadSE(BitReader* br) {
    uint32_t code_num = BrReadUE(br);
    int32_t val = (int32_t)((code_num + 1) >> 1);
    if ((code_num & 1) == 0)
        val = -val;
    return val;
}

static const uint8_t kZigZag4x4[16] = {
    0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15
};
static const uint8_t kZigZag4x4Ac[15] = {
    1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15
};
static const uint8_t kChroma422DcScan[8] = {0, 2, 1, 4, 6, 3, 5, 7};

static void InverseScan4x4DcAc(int16_t* pDct, const int16_t* pLevel) {
    memset(pDct, 0, sizeof(int16_t) * 16);
    for (int i = 0; i < 16; i++)
        pDct[kZigZag4x4[i]] = pLevel[i];
}

static void InverseScan4x4Ac(int16_t* pDct, const int16_t* pLevel) {
    memset(pDct, 0, sizeof(int16_t) * 16);
    for (int i = 0; i < 15; i++)
        pDct[kZigZag4x4Ac[i]] = pLevel[i];
}

static void InverseScanChromaDc422(int16_t* pDct, const int16_t* pLevel) {
    for (int i = 0; i < 8; i++)
        pDct[kChroma422DcScan[i]] = pLevel[i];
}

static bool DecodeCoeffTokenTable(const uint8_t table[][4][2], int max_total,
                                  BitReader* br, int* total_coeff, int* trailing_ones) {
    int max_len = 0;
    for (int tc = 0; tc <= max_total; tc++) {
        for (int t1 = 0; t1 < 4; t1++) {
            if (table[tc][t1][1] > max_len)
                max_len = table[tc][t1][1];
        }
    }
    for (int len = 1; len <= max_len; len++) {
        uint32_t bits = BrShowBits(br, len);
        for (int tc = 0; tc <= max_total; tc++) {
            for (int t1 = 0; t1 < 4; t1++) {
                if (table[tc][t1][1] == len && table[tc][t1][0] == bits) {
                    BrSkipBits(br, len);
                    *total_coeff = tc;
                    *trailing_ones = t1;
                    return true;
                }
            }
        }
    }
    return false;
}

static bool DecodeCoeffTokenChroma422(const uint8_t table[][4][2], BitReader* br,
                                      int* total_coeff, int* trailing_ones) {
    int max_len = 0;
    for (int tc = 0; tc <= 8; tc++) {
        for (int t1 = 0; t1 < 4; t1++) {
            if (table[tc][t1][1] > max_len)
                max_len = table[tc][t1][1];
        }
    }
    for (int len = 1; len <= max_len; len++) {
        uint32_t bits = BrShowBits(br, len);
        for (int tc = 0; tc <= 8; tc++) {
            for (int t1 = 0; t1 < 4; t1++) {
                if (table[tc][t1][1] == len && table[tc][t1][0] == bits) {
                    BrSkipBits(br, len);
                    *total_coeff = tc;
                    *trailing_ones = t1;
                    return true;
                }
            }
        }
    }
    return false;
}

static bool DecodeVlcValue(const uint8_t (*table)[2], int value_count, BitReader* br, int* value) {
    int max_len = 0;
    for (int i = 0; i < value_count; i++) {
        if (table[i][1] > max_len)
            max_len = table[i][1];
    }
    for (int len = 1; len <= max_len; len++) {
        uint32_t bits = BrShowBits(br, len);
        for (int i = 0; i < value_count; i++) {
            if (table[i][1] == len && table[i][0] == bits) {
                BrSkipBits(br, len);
                *value = i;
                return true;
            }
        }
    }
    return false;
}

static int DecodeRunBefore(BitReader* br, int zeros_left) {
    int zero_idx = g_kuiZeroLeftMap[zeros_left];
    const uint8_t (*table)[2] = g_kuiVlcRunBefore[zero_idx];
    int run = 0;
    if (!DecodeVlcValue(table, 15, br, &run))
        return 0;
    return run;
}

static bool DecodeResidualCavlc(BitReader* br, int16_t* coeff, int max_coeff,
                                int residual_property, int8_t nC,
                                uint8_t chroma_format_idc) {
    int total_coeff = 0;
    int trailing_ones = 0;
    if (residual_property == CHROMA_DC) {
        if (chroma_format_idc == CHROMA_FORMAT_422) {
            if (!DecodeCoeffTokenChroma422(g_kuiVlcCoeffTokenChromaDc422, br,
                                           &total_coeff, &trailing_ones))
                return false;
        } else {
            if (!DecodeCoeffTokenTable(g_kuiVlcCoeffToken[4], 4, br, &total_coeff, &trailing_ones))
                return false;
        }
    } else {
        int nc_idx = g_kuiEncNcMapTable[nC];
        if (!DecodeCoeffTokenTable(g_kuiVlcCoeffToken[nc_idx], 16, br, &total_coeff, &trailing_ones))
            return false;
    }
    memset(coeff, 0, sizeof(int16_t) * max_coeff);
    if (total_coeff == 0)
        return true;

    int16_t level[16] = {0};
    for (int i = 0; i < trailing_ones; i++) {
        uint32_t sign = BrReadBit(br);
        level[i] = sign ? -1 : 1;
    }

    int suffix_length = (total_coeff > 10 && trailing_ones < 3) ? 1 : 0;
    for (int i = trailing_ones; i < total_coeff; i++) {
        int level_prefix = 0;
        while (BrReadBit(br) == 0)
            level_prefix++;
        int level_code = 0;
        if (level_prefix == 14 && suffix_length == 0) {
            int level_suffix = (int)BrReadBits(br, 4);
            level_code = 14 + level_suffix;
        } else if (level_prefix == 15) {
            int level_suffix = (int)BrReadBits(br, 12);
            level_code = (15 << suffix_length) + level_suffix;
            if (suffix_length == 0)
                level_code += 15;
        } else {
            int level_suffix = (suffix_length > 0) ? (int)BrReadBits(br, suffix_length) : 0;
            level_code = (level_prefix << suffix_length) + level_suffix;
        }
        if (i == trailing_ones && trailing_ones < 3)
            level_code += 2;
        int lev = (level_code + 2) >> 1;
        if (level_code & 1)
            lev = -lev;
        level[i] = (int16_t)lev;
        if (suffix_length == 0)
            suffix_length = 1;
        int thresh = 3 << (suffix_length - 1);
        if (WELS_ABS(lev) > thresh && suffix_length < 6)
            suffix_length++;
    }

    int total_zeros = 0;
    if (total_coeff < max_coeff) {
        if (residual_property == CHROMA_DC) {
            if (chroma_format_idc == CHROMA_FORMAT_422) {
                if (!DecodeVlcValue(g_kuiVlcTotalZerosChromaDc422[total_coeff], 8, br, &total_zeros))
                    return false;
            } else {
                if (!DecodeVlcValue(g_kuiVlcTotalZerosChromaDc[total_coeff], 4, br, &total_zeros))
                    return false;
            }
        } else {
            if (!DecodeVlcValue(g_kuiVlcTotalZeros[total_coeff], 16, br, &total_zeros))
                return false;
        }
    }
    int zeros_left = total_zeros;
    int run_before[16] = {0};
    for (int i = 0; i < total_coeff - 1 && zeros_left > 0; i++) {
        run_before[i] = DecodeRunBefore(br, zeros_left);
        zeros_left -= run_before[i];
    }
    if (total_coeff > 0)
        run_before[total_coeff - 1] = zeros_left;

    int coeff_idx = total_coeff + total_zeros - 1;
    for (int i = 0; i < total_coeff; i++) {
        if (coeff_idx < 0)
            return false;
        coeff[coeff_idx] = level[i];
        coeff_idx -= run_before[i] + 1;
    }
    return true;
}
static void BsAppendBits(SBitStringAux* dst, const uint8_t* buf, int bits) {
    int bit_offset = 0;
    while (bits > 0) {
        int chunk = (bits > 24) ? 24 : bits;
        uint32_t val = GetBitsFromBuffer(buf, bit_offset, chunk);
        BsWriteBits(dst, chunk, val);
        bit_offset += chunk;
        bits -= chunk;
    }
}
static void BsAppendBitstream(SBitStringAux* dst, const SBitStringAux* src, int bits) {
    if (bits <= 0)
        return;
    SBitStringAux tmp = *src;
    if (tmp.iLeftBits != 32)
        BsFlush(&tmp);
    BsAppendBits(dst, src->pStartBuf, bits);
}
void update_buffer(FrameBuffer *frmbuffer, frameSetting *frameSet, int x){
    //Fill CS top and left
    memcpy(frmbuffer->csytop_nxt[x],  &frmbuffer->csy_i16[15*16], 16);
    memcpy(frmbuffer->csutop_nxt[x],
           &frmbuffer->csu[(frameSet->chroma_mb_height - 1) * CHROMA_MB_WIDTH], CHROMA_MB_WIDTH);
    memcpy(frmbuffer->csvtop_nxt[x],
           &frmbuffer->csv[(frameSet->chroma_mb_height - 1) * CHROMA_MB_WIDTH], CHROMA_MB_WIDTH);
    for(int i=0;i<16;i++) {
    frmbuffer->csyleft[i] = frmbuffer->csy_i16[i * 16 + 15];
    }            
    for(int i=0;i<frameSet->chroma_mb_height;i++) {
        frmbuffer->csuleft[i] = frmbuffer->csu[i * CHROMA_MB_WIDTH + 7];
        frmbuffer->csvleft[i] = frmbuffer->csv[i * CHROMA_MB_WIDTH + 7];
    }
    //Update NZC
    frmbuffer->NZCyleft[0] = frmbuffer->NZC_i16[3];
    frmbuffer->NZCyleft[1] = frmbuffer->NZC_i16[7];
    frmbuffer->NZCyleft[2] = frmbuffer->NZC_i16[11];
    frmbuffer->NZCyleft[3] = frmbuffer->NZC_i16[15];
    int chroma_blocks = frameSet->chroma_block_count;
    for (int row = 0; row < frameSet->chroma_block_rows; row++) {
        frmbuffer->NZCuleft[row] = frmbuffer->NZC_uv[row * 2 + 1];
        frmbuffer->NZCvleft[row] = frmbuffer->NZC_uv[chroma_blocks + row * 2 + 1];
    }
    frmbuffer->NZCytop[x][0]= frmbuffer->NZC_i16[12];
    frmbuffer->NZCytop[x][1]= frmbuffer->NZC_i16[13];
    frmbuffer->NZCytop[x][2]= frmbuffer->NZC_i16[14];
    frmbuffer->NZCytop[x][3]= frmbuffer->NZC_i16[15];
    int bottom_row = frameSet->chroma_block_rows - 1;
    frmbuffer->NZCutop[x][0]= frmbuffer->NZC_uv[bottom_row * 2 + 0];
    frmbuffer->NZCutop[x][1]= frmbuffer->NZC_uv[bottom_row * 2 + 1];
    frmbuffer->NZCvtop[x][0]= frmbuffer->NZC_uv[chroma_blocks + bottom_row * 2 + 0];
    frmbuffer->NZCvtop[x][1]= frmbuffer->NZC_uv[chroma_blocks + bottom_row * 2 + 1];
}
void update_buffer_i4x4(FrameBuffer *frmbuffer, frameSetting *frameSet, int x){
    //Fill CS top and left
    memcpy(frmbuffer->csytop_nxt[x],  &frmbuffer->csy_i4[15*16], 16);
    memcpy(frmbuffer->csutop_nxt[x],
           &frmbuffer->csu[(frameSet->chroma_mb_height - 1) * CHROMA_MB_WIDTH], CHROMA_MB_WIDTH);
    memcpy(frmbuffer->csvtop_nxt[x],
           &frmbuffer->csv[(frameSet->chroma_mb_height - 1) * CHROMA_MB_WIDTH], CHROMA_MB_WIDTH);
    for(int i=0;i<16;i++) {
    frmbuffer->csyleft[i] = frmbuffer->csy_i4[i * 16 + 15];
    }            
    for(int i=0;i<frameSet->chroma_mb_height;i++) {
        frmbuffer->csuleft[i] = frmbuffer->csu[i * CHROMA_MB_WIDTH + 7];
        frmbuffer->csvleft[i] = frmbuffer->csv[i * CHROMA_MB_WIDTH + 7];
    }
    //Update NZC
    frmbuffer->NZCyleft[0] = frmbuffer->NZC_i4[3];
    frmbuffer->NZCyleft[1] = frmbuffer->NZC_i4[7];
    frmbuffer->NZCyleft[2] = frmbuffer->NZC_i4[11];
    frmbuffer->NZCyleft[3] = frmbuffer->NZC_i4[15];
    int chroma_blocks = frameSet->chroma_block_count;
    for (int row = 0; row < frameSet->chroma_block_rows; row++) {
        frmbuffer->NZCuleft[row] = frmbuffer->NZC_uv[row * 2 + 1];
        frmbuffer->NZCvleft[row] = frmbuffer->NZC_uv[chroma_blocks + row * 2 + 1];
    }
    frmbuffer->NZCytop[x][0]= frmbuffer->NZC_i4[12];
    frmbuffer->NZCytop[x][1]= frmbuffer->NZC_i4[13];
    frmbuffer->NZCytop[x][2]= frmbuffer->NZC_i4[14];
    frmbuffer->NZCytop[x][3]= frmbuffer->NZC_i4[15];
    int bottom_row = frameSet->chroma_block_rows - 1;
    frmbuffer->NZCutop[x][0]= frmbuffer->NZC_uv[bottom_row * 2 + 0];
    frmbuffer->NZCutop[x][1]= frmbuffer->NZC_uv[bottom_row * 2 + 1];
    frmbuffer->NZCvtop[x][0]= frmbuffer->NZC_uv[chroma_blocks + bottom_row * 2 + 0];
    frmbuffer->NZCvtop[x][1]= frmbuffer->NZC_uv[chroma_blocks + bottom_row * 2 + 1];
}
void update_i4x4_mode_cache(FrameBuffer *frmbuffer, int x, bool is_i4x4, CavlcBufferI4x4 *cav_i4){
    if (is_i4x4) {
        frmbuffer->I4x4top[x][0] = cav_i4->LumaI4x4Mode[12];
        frmbuffer->I4x4top[x][1] = cav_i4->LumaI4x4Mode[13];
        frmbuffer->I4x4top[x][2] = cav_i4->LumaI4x4Mode[14];
        frmbuffer->I4x4top[x][3] = cav_i4->LumaI4x4Mode[15];
        frmbuffer->I4x4left[0] = cav_i4->LumaI4x4Mode[3];
        frmbuffer->I4x4left[1] = cav_i4->LumaI4x4Mode[7];
        frmbuffer->I4x4left[2] = cav_i4->LumaI4x4Mode[11];
        frmbuffer->I4x4left[3] = cav_i4->LumaI4x4Mode[15];
    } else {
        for (int i = 0; i < 4; i++) {
            frmbuffer->I4x4top[x][i] = I4_PRED_DC;
            frmbuffer->I4x4left[i] = I4_PRED_DC;
        }
    }
}
static void DecodeRowStart(DecodeContext* dec, const frameSetting* frameSet, int mb_y) {
    FrameBuffer* frmbuffer = &dec->frmbuffer;
    if (mb_y != 0) {
        memcpy(frmbuffer->csytop[0], frmbuffer->csytop_nxt[0], 16 * frameSet->mb_width);
        memcpy(frmbuffer->csutop[0], frmbuffer->csutop_nxt[0], 8 * frameSet->mb_width);
        memcpy(frmbuffer->csvtop[0], frmbuffer->csvtop_nxt[0], 8 * frameSet->mb_width);
    }
    for (int i = 0; i < 4; i++)
        frmbuffer->I4x4left[i] = -1;
}

static void DecodeI16x16Pred(const frameSetting* frameSet, FrameBuffer* frmbuffer,
                             int mb_x, int mb_y, int pred_mode, uint8_t* predy) {
    (void)frameSet;
    const bool have_left = (mb_x > 0);
    const bool have_top = (mb_y > 0);
    switch (pred_mode) {
    case I16_PRED_V:
        if (have_top)
            LumaI16x16PredV(predy, frmbuffer->csytop[mb_x]);
        else
            memset(predy, 0x80, 256);
        break;
    case I16_PRED_H:
        if (have_left)
            LumaI16x16PredH(predy, frmbuffer->csyleft);
        else
            memset(predy, 0x80, 256);
        break;
    case I16_PRED_P:
        if (have_left && have_top) {
            LumaI16x16PredPlane(predy, frmbuffer->csytop[mb_x], frmbuffer->csyleft);
        } else if (have_left) {
            LumaI16x16PredDcLeft(predy, frmbuffer->csyleft);
        } else if (have_top) {
            LumaI16x16PredDcTop(predy, frmbuffer->csytop[mb_x]);
        } else {
            memset(predy, 0x80, 256);
        }
        break;
    case I16_PRED_DC:
    default:
        if (have_left && have_top)
            LumaI16x16PredDc(predy, frmbuffer->csytop[mb_x], frmbuffer->csyleft);
        else if (have_left)
            LumaI16x16PredDcLeft(predy, frmbuffer->csyleft);
        else if (have_top)
            LumaI16x16PredDcTop(predy, frmbuffer->csytop[mb_x]);
        else
            memset(predy, 0x80, 256);
        break;
    }
}

static void DecodeChromaPred(const frameSetting* frameSet, FrameBuffer* frmbuffer,
                             int mb_x, int mb_y, int pred_mode,
                             uint8_t* predu, uint8_t* predv) {
    const bool have_left = (mb_x > 0);
    const bool have_top = (mb_y > 0);
    const int chroma_h = frameSet->chroma_mb_height;
    if (pred_mode == C_PRED_DC) {
        if (have_left && have_top) {
            ChromaPredDc(predu, frmbuffer->csutop[mb_x], frmbuffer->csuleft, chroma_h);
            ChromaPredDc(predv, frmbuffer->csvtop[mb_x], frmbuffer->csvleft, chroma_h);
        } else if (have_left) {
            ChromaPredDcLeft(predu, frmbuffer->csuleft, chroma_h);
            ChromaPredDcLeft(predv, frmbuffer->csvleft, chroma_h);
        } else if (have_top) {
            ChromaPredDcTop(predu, frmbuffer->csutop[mb_x], chroma_h);
            ChromaPredDcTop(predv, frmbuffer->csvtop[mb_x], chroma_h);
        } else {
            memset(predu, 0x80, frameSet->chroma_mb_size);
            memset(predv, 0x80, frameSet->chroma_mb_size);
        }
        return;
    }
    if (pred_mode == C_PRED_H) {
        if (have_left) {
            ChromaPredH(predu, frmbuffer->csuleft, chroma_h);
            ChromaPredH(predv, frmbuffer->csvleft, chroma_h);
        } else {
            memset(predu, 0x80, frameSet->chroma_mb_size);
            memset(predv, 0x80, frameSet->chroma_mb_size);
        }
        return;
    }
    if (pred_mode == C_PRED_V) {
        if (have_top) {
            ChromaPredV(predu, frmbuffer->csutop[mb_x], chroma_h);
            ChromaPredV(predv, frmbuffer->csvtop[mb_x], chroma_h);
        } else {
            memset(predu, 0x80, frameSet->chroma_mb_size);
            memset(predv, 0x80, frameSet->chroma_mb_size);
        }
        return;
    }
    if (pred_mode == C_PRED_P) {
        if (have_left && have_top) {
            ChromaPredPlane(predu, frmbuffer->csutop[mb_x], frmbuffer->csuleft, chroma_h);
            ChromaPredPlane(predv, frmbuffer->csvtop[mb_x], frmbuffer->csvleft, chroma_h);
        } else {
            if (have_left) {
                ChromaPredDcLeft(predu, frmbuffer->csuleft, chroma_h);
                ChromaPredDcLeft(predv, frmbuffer->csvleft, chroma_h);
            } else if (have_top) {
                ChromaPredDcTop(predu, frmbuffer->csutop[mb_x], chroma_h);
                ChromaPredDcTop(predv, frmbuffer->csvtop[mb_x], chroma_h);
            } else {
                memset(predu, 0x80, frameSet->chroma_mb_size);
                memset(predv, 0x80, frameSet->chroma_mb_size);
            }
        }
        return;
    }
    memset(predu, 0x80, frameSet->chroma_mb_size);
    memset(predv, 0x80, frameSet->chroma_mb_size);
}

static int8_t GetLumaNc(const FrameBuffer* frmbuffer, int mb_x, int mb_y, int blk,
                        bool is_i4x4) {
    int blk_x = blk & 3;
    int blk_y = blk >> 2;
    int8_t left = -1;
    int8_t top = -1;
    const uint8_t* nzc = is_i4x4 ? frmbuffer->NZC_i4 : frmbuffer->NZC_i16;
    if (blk_x > 0) {
        left = (int8_t)nzc[blk - 1];
    } else if (mb_x > 0) {
        left = frmbuffer->NZCyleft[blk_y];
    }
    if (blk_y > 0) {
        top = (int8_t)nzc[blk - 4];
    } else if (mb_y > 0) {
        top = frmbuffer->NZCytop[mb_x][blk_x];
    }
    int8_t nC;
    WELS_NON_ZERO_COUNT_AVERAGE(nC, left, top);
    return nC;
}

static bool DecodeIntraChromaMb(DecodeContext* dec, const frameSetting* frameSet,
                                int mb_x, int mb_y, int cbp_chroma,
                                int chroma_mode, uint8_t mb_qp) {
    FrameBuffer* frmbuffer = &dec->frmbuffer;
    const int chroma_h = frameSet->chroma_mb_height;
    const int chroma_blocks = frameSet->chroma_block_count;
    uint8_t predu[CHROMA_MB_MAX_SAMPLES];
    uint8_t predv[CHROMA_MB_MAX_SAMPLES];
    int16_t pResu[CHROMA_MB_MAX_SAMPLES];
    int16_t pResv[CHROMA_MB_MAX_SAMPLES];
    int16_t chroma_dc_u[CHROMA_DC_MAX_COEFFS] = {0};
    int16_t chroma_dc_v[CHROMA_DC_MAX_COEFFS] = {0};

    DecodeChromaPred(frameSet, frmbuffer, mb_x, mb_y, chroma_mode, predu, predv);
    memset(pResu, 0, sizeof(pResu));
    memset(pResv, 0, sizeof(pResv));
    memset(frmbuffer->NZC_uv, 0, chroma_blocks * 2);

    if (cbp_chroma) {
        int chroma_dc_coeffs = (frameSet->chroma_format_idc == CHROMA_FORMAT_422) ? 8 : 4;
        if (!DecodeResidualCavlc(&dec->br, chroma_dc_u, chroma_dc_coeffs, CHROMA_DC,
                                 0, frameSet->chroma_format_idc))
            return false;
        if (!DecodeResidualCavlc(&dec->br, chroma_dc_v, chroma_dc_coeffs, CHROMA_DC,
                                 0, frameSet->chroma_format_idc))
            return false;
    }

    bool has_ac = false;
    if (cbp_chroma & 0x02) {
        for (int i = 0; i < chroma_blocks; i++) {
            int8_t nC = GetChromaNc(frmbuffer, frameSet, mb_x, mb_y, i, false);
            int16_t ac_scan[16] = {0};
            if (!DecodeResidualCavlc(&dec->br, ac_scan, 15, CHROMA_AC, nC,
                                     frameSet->chroma_format_idc))
                return false;
            frmbuffer->NZC_uv[i] = WelsGetNoneZeroCount_c(ac_scan);
            has_ac = has_ac || (frmbuffer->NZC_uv[i] > 0);
            InverseScan4x4Ac(&pResu[i * 16], ac_scan);
        }
        for (int i = 0; i < chroma_blocks; i++) {
            int8_t nC = GetChromaNc(frmbuffer, frameSet, mb_x, mb_y, i, true);
            int16_t ac_scan[16] = {0};
            if (!DecodeResidualCavlc(&dec->br, ac_scan, 15, CHROMA_AC, nC,
                                     frameSet->chroma_format_idc))
                return false;
            frmbuffer->NZC_uv[chroma_blocks + i] = WelsGetNoneZeroCount_c(ac_scan);
            has_ac = has_ac || (frmbuffer->NZC_uv[chroma_blocks + i] > 0);
            InverseScan4x4Ac(&pResv[i * 16], ac_scan);
        }
    }

    uint8_t ChromaQp = g_kuiChromaQpTable[CLIP3_QP_0_51(mb_qp + frameSet->ChromaQpIndexOffset)];
    uint8_t ChromaQpDc = ChromaQp;
    if (frameSet->chroma_format_idc == CHROMA_FORMAT_422)
        ChromaQpDc = (uint8_t)CLIP3_QP_0_51(ChromaQp + 3);

    if (has_ac) {
        WelsDequantFour4x4_c(pResu, g_kuiDequantCoeff[ChromaQp]);
        WelsDequantFour4x4_c(pResv, g_kuiDequantCoeff[ChromaQp]);
        if (chroma_h == 16) {
            WelsDequantFour4x4_c(pResu + 64, g_kuiDequantCoeff[ChromaQp]);
            WelsDequantFour4x4_c(pResv + 64, g_kuiDequantCoeff[ChromaQp]);
        }
    }

    if (cbp_chroma) {
        if (frameSet->chroma_format_idc == CHROMA_FORMAT_422) {
            const int dc_pos[8] = {0, 16, 32, 48, 64, 80, 96, 112};
            int16_t dc_u[CHROMA_DC_MAX_COEFFS] = {0};
            int16_t dc_v[CHROMA_DC_MAX_COEFFS] = {0};
            InverseScanChromaDc422(dc_u, chroma_dc_u);
            InverseScanChromaDc422(dc_v, chroma_dc_v);
            WelsDequantIHadamard2x4Dc(dc_u, g_kuiDequantCoeff[ChromaQpDc][0]);
            WelsDequantIHadamard2x4Dc(dc_v, g_kuiDequantCoeff[ChromaQpDc][0]);
            for (int i = 0; i < 8; i++) {
                pResu[dc_pos[i]] = dc_u[i];
                pResv[dc_pos[i]] = dc_v[i];
            }
        } else {
            int16_t dc_u[CHROMA_DC_MAX_COEFFS] = {0};
            int16_t dc_v[CHROMA_DC_MAX_COEFFS] = {0};
            for (int i = 0; i < 4; i++) {
                dc_u[i] = chroma_dc_u[i];
                dc_v[i] = chroma_dc_v[i];
            }
            WelsDequantIHadamard2x2Dc(dc_u, g_kuiDequantCoeff[ChromaQp][0]);
            WelsDequantIHadamard2x2Dc(dc_v, g_kuiDequantCoeff[ChromaQp][0]);
            pResu[0]  = dc_u[0];
            pResu[16] = dc_u[1];
            pResu[32] = dc_u[2];
            pResu[48] = dc_u[3];
            pResv[0]  = dc_v[0];
            pResv[16] = dc_v[1];
            pResv[32] = dc_v[2];
            pResv[48] = dc_v[3];
        }
    }

    WelsIDctFourT4Rec_c(frmbuffer->csu, 8, predu, 8, pResu);
    WelsIDctFourT4Rec_c(frmbuffer->csv, 8, predv, 8, pResv);
    if (chroma_h == 16) {
        WelsIDctFourT4Rec_c(frmbuffer->csu + 64, 8, predu + 64, 8, pResu + 64);
        WelsIDctFourT4Rec_c(frmbuffer->csv + 64, 8, predv + 64, 8, pResv + 64);
    }
    return true;
}

static bool DecodeIntra16x16Mb(DecodeContext* dec, const frameSetting* frameSet,
                               int mb_x, int mb_y, int luma_mode,
                               int cbp_luma, int cbp_chroma, int chroma_mode) {
    FrameBuffer* frmbuffer = &dec->frmbuffer;
    uint8_t predy[256];
    DecodeI16x16Pred(frameSet, frmbuffer, mb_x, mb_y, luma_mode, predy);

    int32_t delta_qp = BrReadSE(&dec->br);
    dec->last_mb_qp = (uint8_t)CLIP3_QP_0_51(dec->last_mb_qp + delta_qp);
    uint8_t mb_qp = dec->last_mb_qp;

    int16_t luma_dc_scan[16] = {0};
    int8_t nC = GetLumaNc(frmbuffer, mb_x, mb_y, 0, false);
    if (!DecodeResidualCavlc(&dec->br, luma_dc_scan, 16, LUMA_4x4, nC,
                             frameSet->chroma_format_idc))
        return false;
    uint32_t uiCountI16x16Dc = WelsGetNoneZeroCount_c(luma_dc_scan);
    int16_t aDctT4Dc[16];
    InverseScan4x4DcAc(aDctT4Dc, luma_dc_scan);

    memset(frmbuffer->NZC_i16, 0, sizeof(frmbuffer->NZC_i16));
    int16_t pRes[256];
    memset(pRes, 0, sizeof(pRes));
    uint32_t uiNoneZeroCountMbAc = 0;

    if (cbp_luma) {
        for (int si = 0; si < 16; si++) {
            int blk = g_kuiScan4[si];
            int blk_x = blk & 3;
            int blk_y = blk >> 2;
            int group = (blk_y >> 1) * 2 + (blk_x >> 1);
            if ((cbp_luma & (1 << group)) == 0) {
                frmbuffer->NZC_i16[g_kuiMbCountScan4Idx[si]] = 0;
                continue;
            }
            int16_t ac_scan[16] = {0};
            nC = GetLumaNc(frmbuffer, mb_x, mb_y, blk, false);
            if (!DecodeResidualCavlc(&dec->br, ac_scan, 15, LUMA_AC, nC,
                                     frameSet->chroma_format_idc))
                return false;
            int nz = WelsGetNoneZeroCount_c(ac_scan);
            frmbuffer->NZC_i16[g_kuiMbCountScan4Idx[si]] = nz;
            uiNoneZeroCountMbAc += nz;
            int offset = Luma4x4Offset(blk);
            InverseScan4x4Ac(pRes + offset, ac_scan);
        }
    }

    if (uiCountI16x16Dc > 0) {
        if (mb_qp < 12) {
            WelsIHadamard4x4Dc(aDctT4Dc);
            WelsDequantLumaDc4x4(aDctT4Dc, mb_qp);
        } else {
            WelsDequantIHadamard4x4_c(aDctT4Dc, g_kuiDequantCoeff[mb_qp][0] >> 2);
        }
    }

    if (uiNoneZeroCountMbAc > 0) {
        WelsDequantFour4x4_c(pRes, g_kuiDequantCoeff[mb_qp]);
        WelsDequantFour4x4_c(pRes + 64, g_kuiDequantCoeff[mb_qp]);
        WelsDequantFour4x4_c(pRes + 128, g_kuiDequantCoeff[mb_qp]);
        WelsDequantFour4x4_c(pRes + 192, g_kuiDequantCoeff[mb_qp]);
    }
    pRes[0]   = aDctT4Dc[0];
    pRes[16]  = aDctT4Dc[1];
    pRes[32]  = aDctT4Dc[4];
    pRes[48]  = aDctT4Dc[5];
    pRes[64]  = aDctT4Dc[2];
    pRes[80]  = aDctT4Dc[3];
    pRes[96]  = aDctT4Dc[6];
    pRes[112] = aDctT4Dc[7];
    pRes[128] = aDctT4Dc[8];
    pRes[144] = aDctT4Dc[9];
    pRes[160] = aDctT4Dc[12];
    pRes[176] = aDctT4Dc[13];
    pRes[192] = aDctT4Dc[10];
    pRes[208] = aDctT4Dc[11];
    pRes[224] = aDctT4Dc[14];
    pRes[240] = aDctT4Dc[15];

    if (uiNoneZeroCountMbAc > 0) {
        WelsIDctFourT4Rec_c(frmbuffer->csy_i16, 16, predy, 16, pRes);
        WelsIDctFourT4Rec_c(frmbuffer->csy_i16 + 8, 16, predy + 8, 16, pRes + 64);
        WelsIDctFourT4Rec_c(frmbuffer->csy_i16 + 16 * 8, 16, predy + 128, 16, pRes + 128);
        WelsIDctFourT4Rec_c(frmbuffer->csy_i16 + 16 * 8 + 8, 16, predy + 136, 16, pRes + 192);
    } else if (uiCountI16x16Dc > 0) {
        WelsIDctRecI16x16Dc_c(frmbuffer->csy_i16, 16, predy, 16, aDctT4Dc);
    } else {
        WelsCopy16x16_c(frmbuffer->csy_i16, 16, predy, 16);
    }

    if (!DecodeIntraChromaMb(dec, frameSet, mb_x, mb_y, cbp_chroma, chroma_mode, mb_qp))
        return false;
    return true;
}

static bool DecodeIntra4x4Mb(DecodeContext* dec, const frameSetting* frameSet,
                             int mb_x, int mb_y, uint8_t* out_luma_mode,
                             int* out_chroma_mode, int* out_cbp_luma, int* out_cbp_chroma) {
    FrameBuffer* frmbuffer = &dec->frmbuffer;
    CavlcBufferI4x4 cav_i4;
    for (int i = 0; i < 16; i++)
        cav_i4.LumaI4x4Mode[i] = -1;

    for (int si = 0; si < 16; si++) {
        int blk = g_kuiScan4[si];
        int pred_mode = PredIntra4x4Mode(frmbuffer, mb_x, mb_y, cav_i4.LumaI4x4Mode, blk);
        int mode = 0;
        if (BrReadBit(&dec->br)) {
            mode = pred_mode;
        } else {
            int rem = (int)BrReadBits(&dec->br, 3);
            mode = (rem < pred_mode) ? rem : (rem + 1);
        }
        cav_i4.LumaI4x4Mode[blk] = mode;
    }

    int chroma_mode = (int)BrReadUE(&dec->br);
    int coded_cpb = (int)BrReadUE(&dec->br);
    int cbp = g_kuiIntra4x4CbpTable[coded_cpb];
    int cbp_luma = cbp & 0x0F;
    int cbp_chroma = cbp >> 4;

    if (cbp > 0) {
        int32_t delta_qp = BrReadSE(&dec->br);
        dec->last_mb_qp = (uint8_t)CLIP3_QP_0_51(dec->last_mb_qp + delta_qp);
    }
    uint8_t mb_qp = dec->last_mb_qp;

    memset(frmbuffer->NZC_i4, 0, sizeof(frmbuffer->NZC_i4));
    for (int si = 0; si < 16; si++) {
        int blk = g_kuiScan4[si];
        int blk_x = blk & 3;
        int blk_y = blk >> 2;
        int group = (blk_y >> 1) * 2 + (blk_x >> 1);
        uint8_t top[8];
        uint8_t left[4];
        uint8_t top_left = 0x80;
        bool have_top = false;
        bool have_left = false;
        bool have_top_right = false;
        GetI4x4Ref(frameSet, frmbuffer, mb_x, mb_y, blk, top, left, &top_left,
                   &have_top, &have_left, &have_top_right);
        if (have_top && blk_y > 0 && blk_x < 3) {
            static int8_t scan_idx[16];
            static bool inited = false;
            if (!inited) {
                for (int i = 0; i < 16; i++)
                    scan_idx[g_kuiScan4[i]] = i;
                inited = true;
            }
            int blk_tr = (blk_y - 1) * 4 + (blk_x + 1);
            if (scan_idx[blk_tr] > si) {
                have_top_right = false;
                for (int i = 4; i < 8; i++)
                    top[i] = top[3];
            }
        }
        uint8_t pred[16];
        I4x4Predict(pred, top, left, top_left, have_top, have_left, have_top_right,
                    cav_i4.LumaI4x4Mode[blk]);
        if ((cbp_luma & (1 << group)) == 0) {
            WelsCopy4x4_c(frmbuffer->csy_i4 + blk_y * 64 + blk_x * 4, 16, pred, 4);
            frmbuffer->NZC_i4[g_kuiMbCountScan4Idx[si]] = 0;
            continue;
        }
        int16_t scan[16] = {0};
        int8_t nC = GetLumaNc(frmbuffer, mb_x, mb_y, blk, true);
        if (!DecodeResidualCavlc(&dec->br, scan, 16, LUMA_4x4, nC,
                                 frameSet->chroma_format_idc))
            return false;
        int nz = WelsGetNoneZeroCount_c(scan);
        frmbuffer->NZC_i4[g_kuiMbCountScan4Idx[si]] = nz;
        if (nz > 0) {
            int16_t pRes[16];
            InverseScan4x4DcAc(pRes, scan);
            WelsDequant4x4_c(pRes, g_kuiDequantCoeff[mb_qp]);
            WelsIDctT4Rec_c(frmbuffer->csy_i4 + blk_y * 64 + blk_x * 4, 16, pred, 4, pRes);
        } else {
            WelsCopy4x4_c(frmbuffer->csy_i4 + blk_y * 64 + blk_x * 4, 16, pred, 4);
        }
    }

    if (!DecodeIntraChromaMb(dec, frameSet, mb_x, mb_y, cbp_chroma, chroma_mode, mb_qp))
        return false;

    update_buffer_i4x4(frmbuffer, (frameSetting*)frameSet, mb_x);
    update_i4x4_mode_cache(frmbuffer, mb_x, true, &cav_i4);

    if (out_luma_mode)
        *out_luma_mode = 0;
    if (out_chroma_mode)
        *out_chroma_mode = chroma_mode;
    if (out_cbp_luma)
        *out_cbp_luma = cbp_luma;
    if (out_cbp_chroma)
        *out_cbp_chroma = cbp_chroma;
    return true;
}

static bool DecodeISliceHeader(DecodeContext* dec, const frameSetting* frameSet, bool is_IDR) {
    (void)BrReadUE(&dec->br); // first_mb_in_slice
    (void)BrReadUE(&dec->br); // slice_type
    (void)BrReadUE(&dec->br); // pps_id
    (void)BrReadBits(&dec->br, frameSet->log2_max_frame_num);
    if (is_IDR) {
        (void)BrReadUE(&dec->br); // idr_pic_id
        (void)BrReadBit(&dec->br); // no_output_of_prior_pics_flag
        (void)BrReadBit(&dec->br); // long_term_reference_flag
    }
    int32_t slice_qp_delta = BrReadSE(&dec->br);
    dec->slice_qp = (uint8_t)CLIP3_QP_0_51(frameSet->init_qp + slice_qp_delta);
    dec->last_mb_qp = dec->slice_qp;
    (void)BrReadUE(&dec->br); // disable_deblocking_filter_idc
    return true;
}

static bool DecodeIMb(DecodeContext* dec, const frameSetting* frameSet, int mb_x, int mb_y,
                      const uint8_t** out_ref_y, const uint8_t** out_ref_u,
                      const uint8_t** out_ref_v, bool* out_is_i4x4) {
    FrameBuffer* frmbuffer = &dec->frmbuffer;
    int mb_type = (int)BrReadUE(&dec->br);
    if (mb_type == 0) {
        if (!DecodeIntra4x4Mb(dec, frameSet, mb_x, mb_y, NULL, NULL, NULL, NULL))
            return false;
        if (out_ref_y)
            *out_ref_y = frmbuffer->csy_i4;
        if (out_ref_u)
            *out_ref_u = frmbuffer->csu;
        if (out_ref_v)
            *out_ref_v = frmbuffer->csv;
        if (out_is_i4x4)
            *out_is_i4x4 = true;
        return true;
    }
    int tmp = mb_type - 1;
    int cbp_luma = (tmp >= 12) ? 15 : 0;
    if (cbp_luma)
        tmp -= 12;
    int luma_mode = tmp & 0x03;
    int cbp_chroma = (tmp >> 2) & 0x03;
    int chroma_mode = (int)BrReadUE(&dec->br);

    if (!DecodeIntra16x16Mb(dec, frameSet, mb_x, mb_y, luma_mode, cbp_luma, cbp_chroma,
                            chroma_mode))
        return false;

    update_buffer(frmbuffer, (frameSetting*)frameSet, mb_x);
    CavlcBufferI4x4 dummy_i4;
    update_i4x4_mode_cache(frmbuffer, mb_x, false, &dummy_i4);

    if (out_ref_y)
        *out_ref_y = frmbuffer->csy_i16;
    if (out_ref_u)
        *out_ref_u = frmbuffer->csu;
    if (out_ref_v)
        *out_ref_v = frmbuffer->csv;
    if (out_is_i4x4)
        *out_is_i4x4 = false;
    return true;
}

static bool EncodePFrameFromI(PFrameContext* ctx, const frameSetting* frameSet,
                              const SBitStringAux* i_bs, bool is_IDR) {
    DecodeContext dec;
    memset(&dec, 0, sizeof(dec));
    BrInit(&dec.br, i_bs->pStartBuf, BitsUsed(i_bs));
    if (!DecodeISliceHeader(&dec, frameSet, is_IDR))
        return false;
    FrameBuffer* decbuf = &dec.frmbuffer;
    for (uint32_t x = 0; x < frameSet->mb_width; x++) {
        for (int i = 0; i < 4; i++)
            decbuf->I4x4top[x][i] = -1;
    }
    for (int i = 0; i < 4; i++)
        decbuf->I4x4left[i] = -1;

    for (uint32_t y = 0; y < frameSet->mb_height; y++) {
        DecodeRowStart(&dec, frameSet, y);
        for (uint32_t x = 0; x < frameSet->mb_width; x++) {
            const uint8_t* ref_y = NULL;
            const uint8_t* ref_u = NULL;
            const uint8_t* ref_v = NULL;
            if (!DecodeIMb(&dec, frameSet, x, y, &ref_y, &ref_u, &ref_v, NULL))
                return false;
            if (!EncodePFrameMb(ctx, frameSet, x, y, ref_y, ref_u, ref_v))
                return false;
        }
    }
    return true;
}
void encode_ISlice(SBitStringAux* pBs, FILE *bsptr, frameSetting *frameSet, bool is_IDR){
    uint8_t nal_head[5] = {0, 0, 0, 1, 0x65};
    fwrite(nal_head, 1, 5, bsptr);            //SPS Head
    BsWriteUE (pBs, 0); //iFirstMbInSlice
    BsWriteUE (pBs, frameSet->SliceType); //eSliceType
    BsWriteUE (pBs, 0); //iPpsId
    BsWriteBits (pBs, frameSet->log2_max_frame_num, frameSet->frame_id);
    if (is_IDR) { /* NAL IDR */
        BsWriteUE (pBs, frameSet->IdrPicId);
        frameSet->IdrPicId++;
    }
    //no-op for uiPocType == 2.
    if (is_IDR) {
        BsWriteOneBit (pBs, false);//bNoOutputOfPriorPicsFlag
        BsWriteOneBit (pBs, true);//bLongTermRefFlag
    } else {
        printf("None implement\n");
    }
    BsWriteSE (pBs, frameSet->global_qp - frameSet->init_qp); //iSliceQpDelta
    frameSet->LastMb_qp = frameSet->global_qp;
    BsWriteUE (pBs, 1); //DisableDeblockingFilter

    //Start encode
    FrameBuffer frmb;
    FrameBuffer *frmbuffer = &frmb;
    for (uint32_t x = 0; x < frameSet->mb_width; x++) {
        for (int i = 0; i < 4; i++)
            frmbuffer->I4x4top[x][i] = -1;
    }
    for (int i = 0; i < 4; i++)
        frmbuffer->I4x4left[i] = -1;
    printf("I16x16 I4x4 Evaluate\n");
    for(uint32_t y = 0; y < frameSet->mb_height; y++) {
        //Prepare CS top data for encode
        if(y != 0) {
            memcpy(frmbuffer->csytop[0],  frmbuffer->csytop_nxt[0], 16 * frameSet->mb_width);
            memcpy(frmbuffer->csutop[0],  frmbuffer->csutop_nxt[0], 8 * frameSet->mb_width);
            memcpy(frmbuffer->csvtop[0],  frmbuffer->csvtop_nxt[0], 8 * frameSet->mb_width);
        }
        for (int i = 0; i < 4; i++)
            frmbuffer->I4x4left[i] = -1;
        for(uint32_t x = 0; x < frameSet->mb_width; x++) {
            CavlcBufferI16x16 cav_i16;
            CavlcBufferI4x4 cav_i4;
            CavlcBuffer cavlcbuffer;
            uint8_t bs_i16_buf[kMbBitstreamBufSize];
            uint8_t bs_i4_buf[kMbBitstreamBufSize];
            SBitStringAux bs_i16;
            SBitStringAux bs_i4;
            int bits_i16 = 1 << 30;
            int bits_i4 = 1 << 30;
            uint8_t last_qp_start = frameSet->LastMb_qp;
            uint8_t last_qp_i16 = last_qp_start;
            uint8_t last_qp_i4 = last_qp_start;
            uint8_t keep_qp = frameSet->global_qp;
            bool overflow = false;

            do {
                overflow = false;
                frameSet->LastMb_qp = last_qp_start;
                encode_y(frameSet, x, y, frmbuffer, &cav_i16);
                encode_y_i4x4(frameSet, x, y, frmbuffer, &cav_i4);
                encode_uv(frameSet, x, y, frmbuffer, &cavlcbuffer);
                InitBits(&bs_i16, bs_i16_buf);
                frameSet->LastMb_qp = last_qp_start;
                UpdateNoneZeroCoeffCount(&cav_i16, frmbuffer, x, y);
                // backup_bitstream(&bs_backup, &bs_i16);
                if (cavlc_iframe_bitstream(&bs_i16, &cav_i16, &cavlcbuffer, frameSet,
                                           frmbuffer, x, y)) {
                    overflow = true;
                } else {
                    bits_i16 = BitsUsed(&bs_i16);
                    last_qp_i16 = frameSet->LastMb_qp;
                }

                InitBits(&bs_i4, bs_i4_buf);
                frameSet->LastMb_qp = last_qp_start;
                UpdateNoneZeroCoeffCount_i4x4(&cav_i4, frmbuffer, x, y);
                // backup_bitstream(&bs_backup, &bs_i4);
                if (cavlc_iframe_bitstream_i4x4(&bs_i4, &cav_i4, &cavlcbuffer, frameSet,
                                                frmbuffer, x, y)) {
                    overflow = true;
                } else {
                    bits_i4 = BitsUsed(&bs_i4);
                    last_qp_i4 = frameSet->LastMb_qp;
                }

                if (overflow) {
                    if (frameSet->global_qp == 51) {
                        printf("Error : Bitstream should not too large.\n");
                        return;
                    }
                    frameSet->global_qp = 51;
                }
            } while (overflow);
            frameSet->global_qp = keep_qp;

            bool use_i4 = (bits_i4 < bits_i16);
            if (use_i4) {
                frameSet->LastMb_qp = last_qp_i4;
                BsAppendBitstream(pBs, &bs_i4, bits_i4);
                update_buffer_i4x4(frmbuffer, frameSet, x);
                update_i4x4_mode_cache(frmbuffer, x, true, &cav_i4);
                printf("0");
            } else {
                frameSet->LastMb_qp = last_qp_i16;
                BsAppendBitstream(pBs, &bs_i16, bits_i16);
                update_buffer(frmbuffer, frameSet, x);
                update_i4x4_mode_cache(frmbuffer, x, false, &cav_i4);
                printf("1");
            }
        }
        printf("\n");
    }
    //End encode
    BsWriteOneBit (pBs, 1);
    BsFlush (pBs);
    uint8_t *pSrcPointer = pBs->pStartBuf;
    int32_t iZeroCount   = 0;
    while (pSrcPointer < pBs->pCurBuf) {
        if (iZeroCount == 2 && *pSrcPointer <= 3) {
        //add the code 03
        uint8_t three = 0x3;
        fwrite(&three, 1, 1, bsptr);
        iZeroCount = 0;
        }
        if (*pSrcPointer == 0) {
        ++ iZeroCount;
        } else {
        iZeroCount = 0;
        }
        fwrite(pSrcPointer++, 1, 1, bsptr);
    }
}
static void PrintUsage(const char* prog) {
    printf("Usage: %s <input.yuv> <width> <height> <frames> <qp> [fmt] [out_prefix] [pframes]\n",
           prog);
    printf("  fmt: 420|422|yuv420p|yuv422p (default 420)\n");
    printf("  pframes: 1-4 P frames after each I (default 4)\n");
}
static uint8_t ParseChromaFormat(const char* str) {
    if (!str)
        return 0;
    char buf[16];
    size_t len = strlen(str);
    if (len >= sizeof(buf))
        return 0;
    for (size_t i = 0; i < len; i++) {
        char c = str[i];
        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
        buf[i] = c;
    }
    buf[len] = '\0';
    if (strcmp(buf, "420") == 0 || strcmp(buf, "420p") == 0 || strcmp(buf, "yuv420p") == 0)
        return CHROMA_FORMAT_420;
    if (strcmp(buf, "422") == 0 || strcmp(buf, "422p") == 0 || strcmp(buf, "yuv422p") == 0)
        return CHROMA_FORMAT_422;
    return 0;
}
static bool ParseIntArg(const char* str, int* out) {
    if (!str || !out)
        return false;
    char* end = NULL;
    long val = strtol(str, &end, 10);
    if (end == str || *end != '\0')
        return false;
    *out = (int)val;
    return true;
}

int main (int argc, char** argv) {
    if (argc < 6) {
        PrintUsage(argv[0]);
        return -1;
    }
    const char *filename = argv[1];
    uint32_t frame_width = (uint32_t)atoi(argv[2]);
    uint32_t frame_height = (uint32_t)atoi(argv[3]);
    uint32_t frame_num = (uint32_t)atoi(argv[4]);
    int qp = atoi(argv[5]);
    if (frame_width == 0 || frame_height == 0 || frame_num == 0) {
        printf("Error: width/height/frames must be > 0.\n");
        return -1;
    }
    if (qp < 0 || qp > 51) {
        printf("Error: qp must be in [0, 51].\n");
        return -1;
    }
    uint8_t chroma_format_idc = CHROMA_FORMAT_420;
    const char* out_prefix = "out";
    int pframes = 4;
    int arg = 6;
    if (argc > 6) {
        uint8_t parsed = ParseChromaFormat(argv[6]);
        if (parsed != 0) {
            chroma_format_idc = parsed;
            arg = 7;
        } else {
            out_prefix = argv[6];
            arg = 7;
        }
    }
    if (argc > arg) {
        int tmp = 0;
        if (ParseIntArg(argv[arg], &tmp)) {
            pframes = tmp;
        } else {
            out_prefix = argv[arg];
        }
        arg++;
    }
    if (argc > arg) {
        int tmp = 0;
        if (ParseIntArg(argv[arg], &tmp))
            pframes = tmp;
    }
    if (pframes < 1 || pframes > 4) {
        printf("Error: pframes must be in [1, 4].\n");
        return -1;
    }
    if ((frame_width & 1) || (chroma_format_idc == CHROMA_FORMAT_420 && (frame_height & 1))) {
        printf("Error: YUV420 requires even width/height; YUV422 requires even width.\n");
        return -1;
    }
    size_t y_size = frame_width * frame_height;
    size_t uv_size = y_size / ((chroma_format_idc == CHROMA_FORMAT_422) ? 2 : 4);
    char bsfilename[256];
    snprintf(bsfilename, sizeof(bsfilename), "%s_%d.h264", out_prefix, qp);

    frameSetting frameSet_base;
    frameSetting *frameSet = &frameSet_base;
    InitframeSet(frameSet, frame_width, frame_height, (uint8_t)qp, chroma_format_idc);
    PFrameContext pctx;
    memset(&pctx, 0, sizeof(pctx));
    pctx.src_y = (uint8_t*)malloc(y_size);
    pctx.src_u = (uint8_t*)malloc(uv_size);
    pctx.src_v = (uint8_t*)malloc(uv_size);
    pctx.bitstream = (uint8_t*)malloc(frameSet->bitstream_size);
    pctx.nzc = (FrameBuffer*)malloc(sizeof(FrameBuffer));
    FILE *fp = fopen(filename, "r");
    FILE *fpbs= fopen(bsfilename, "w+");
    FILE *bsptr = fpbs;
    SBitStringAux localpbss;
    SBitStringAux *localpbs = &localpbss;
    uint32_t frame_idx = 0;
    while (frame_idx < frame_num) {
        //Read I frame to buffer
        if (fread(frameSet->encode_y, 1, y_size, fp) != y_size){
            printf("Error : File size is not enough.\n");
            return -1;
        }
        if (fread(frameSet->encode_u, 1, uv_size, fp) != uv_size){
            printf("Error : File size is not enough.\n");
            return -1;
        }
        if (fread(frameSet->encode_v, 1, uv_size, fp) != uv_size){
            printf("Error : File size is not enough.\n");
            return -1;
        }

        int p_this = (int)frame_num - (int)frame_idx - 1;
        if (p_this > pframes)
            p_this = pframes;
        uint8_t header_buf[512];
        SBitStringAux header_bs;
        InitBits(&header_bs, header_buf);
        NAL_SPS(&header_bs, bsptr, frameSet, true);
        InitBits(&header_bs, header_buf);
        NAL_PPS(&header_bs, bsptr, frameSet);
        //Encoder I
        InitBits(localpbs, frameSet->bitstream);
        frameSet->SliceType = I_SLICE;
        frameSet->frame_id = 0;
        encode_ISlice(localpbs, bsptr, frameSet, 1);

        for (int i = 0; i < p_this; i++) {
            if (fread(pctx.src_y, 1, y_size, fp) != y_size){
                printf("Error : File size is not enough.\n");
                return -1;
            }
            if (fread(pctx.src_u, 1, uv_size, fp) != uv_size){
                printf("Error : File size is not enough.\n");
                return -1;
            }
            if (fread(pctx.src_v, 1, uv_size, fp) != uv_size){
                printf("Error : File size is not enough.\n");
                return -1;
            }
            pctx.active = true;
            pctx.frame_num = (uint16_t)(i + 1);
            pctx.last_mb_qp = frameSet->global_qp;
            if (pctx.nzc)
                memset(pctx.nzc, 0, sizeof(FrameBuffer));
            InitBits(&pctx.bs, pctx.bitstream);
            WritePSliceHeader(&pctx.bs, frameSet, pctx.frame_num, false);
            if (!EncodePFrameFromI(&pctx, frameSet, localpbs, true)) {
                printf("Error : P frame encode failed.\n");
                return -1;
            }
            InitBits(&header_bs, header_buf);
            NAL_SPS(&header_bs, bsptr, frameSet, true);
            InitBits(&header_bs, header_buf);
            NAL_PPS(&header_bs, bsptr, frameSet);
            FlushPSlice(&pctx, bsptr);
        }
        frame_idx += 1 + p_this;
    }
    free(pctx.src_y);
    free(pctx.src_u);
    free(pctx.src_v);
    free(pctx.bitstream);
    free(pctx.nzc);
    free(frameSet->encode_y);
    free(frameSet->encode_u);
    free(frameSet->encode_v);
    free(frameSet->bitstream);
    fclose(fp);
    fclose(fpbs);
}
