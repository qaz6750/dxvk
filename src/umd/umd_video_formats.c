#include "umd_video_formats.h"
#include <d3d9.h>
#include <initguid.h>
#include <d3d11.h>
#include <dxva.h>
#include <string.h>

const DxvkVideoProfile dxvkVideoProfiles[] = {
  {&DXVA_ModeH264_E, QCDX_VIDEO_AVC, DXGI_FORMAT_NV12, 2, 17,
    sizeof(DXVA_PicParams_H264), sizeof(DXVA_Qmatrix_H264), sizeof(DXVA_Slice_H264_Short), sizeof(DXVA_Status_H264)},
  {&DXVA_ModeHEVC_VLD_Main, QCDX_VIDEO_HEVC_MAIN, DXGI_FORMAT_NV12, 1, 16,
    sizeof(DXVA_PicParams_HEVC), sizeof(DXVA_Qmatrix_HEVC), sizeof(DXVA_Slice_HEVC_Short), sizeof(DXVA_Status_HEVC)},
  {&DXVA_ModeHEVC_VLD_Main10, QCDX_VIDEO_HEVC_MAIN10, DXGI_FORMAT_P010, 1, 16,
    sizeof(DXVA_PicParams_HEVC), sizeof(DXVA_Qmatrix_HEVC), sizeof(DXVA_Slice_HEVC_Short), sizeof(DXVA_Status_HEVC)},
  {&DXVA_ModeVP9_VLD_Profile0, QCDX_VIDEO_VP9_P0, DXGI_FORMAT_NV12, 1, 9,
    sizeof(DXVA_PicParams_VP9), 0, sizeof(DXVA_Slice_VPx_Short), sizeof(DXVA_Status_VPx)},
  {&DXVA_ModeVP9_VLD_10bit_Profile2, QCDX_VIDEO_VP9_P2, DXGI_FORMAT_P010, 1, 9,
    sizeof(DXVA_PicParams_VP9), 0, sizeof(DXVA_Slice_VPx_Short), sizeof(DXVA_Status_VPx)},
  {&D3D11_DECODER_PROFILE_MPEG2_VLD, QCDX_VIDEO_MPEG2, DXGI_FORMAT_NV12, 1, 3,
    sizeof(DXVA_PictureParameters), sizeof(DXVA_QmatrixData), sizeof(DXVA_SliceInfo), 0},
};

HRESULT dxvkVideoPicture(const DxvkVideoProfile* profile, const void* data, UINT bytes, DxvkVideoReport* report) {
  if (bytes != profile->pictureBytes) return E_INVALIDARG;
  memset(report, 0, sizeof(*report));
  switch (profile->mask) {
    case QCDX_VIDEO_AVC: {
      const DXVA_PicParams_H264* p = data;
      if (p->chroma_format_idc != 1 || (p->field_pic_flag && p->MbaffFrameFlag)
          || (p->frame_mbs_only_flag && (p->field_pic_flag || p->MbaffFrameFlag))
          || p->bit_depth_luma_minus8 || p->bit_depth_chroma_minus8 || p->num_slice_groups_minus1
          || p->residual_colour_transform_flag)
        return DXGI_ERROR_UNSUPPORTED;
      report->index = p->CurrPic.Index7Bits;
      report->feedback = p->StatusReportFeedbackNumber;
      report->field = p->field_pic_flag;
      report->bottom = p->CurrPic.AssociatedFlag;
      break;
    }
    case QCDX_VIDEO_HEVC_MAIN:
    case QCDX_VIDEO_HEVC_MAIN10: {
      const DXVA_PicParams_HEVC* p = data;
      if (p->chroma_format_idc != 1 || p->separate_colour_plane_flag
          || p->bit_depth_luma_minus8 != p->bit_depth_chroma_minus8
          || p->bit_depth_luma_minus8 != (profile->mask == QCDX_VIDEO_HEVC_MAIN10 ? 2 : 0))
        return DXGI_ERROR_UNSUPPORTED;
      report->index = p->CurrPic.Index7Bits;
      report->feedback = p->StatusReportFeedbackNumber;
      break;
    }
    case QCDX_VIDEO_VP9_P0:
    case QCDX_VIDEO_VP9_P2: {
      const DXVA_PicParams_VP9* p = data;
      UINT depth = profile->mask == QCDX_VIDEO_VP9_P2 ? 2 : 0;
      if (p->profile != depth || p->BitDepthMinus8Luma != depth || p->BitDepthMinus8Chroma != depth
          || !p->subsampling_x || !p->subsampling_y || p->extra_plane) return DXGI_ERROR_UNSUPPORTED;
      report->index = p->CurrPic.Index7Bits;
      report->feedback = p->StatusReportFeedbackNumber;
      break;
    }
    case QCDX_VIDEO_MPEG2: {
      const DXVA_PictureParameters* p = data;
      if (p->bChromaFormat != 1) return DXGI_ERROR_UNSUPPORTED;
      report->index = p->wDecodedPictureIndex;
      break;
    }
    default: return DXGI_ERROR_UNSUPPORTED;
  }
  return report->index < 127 && (!report->bottom || report->field) ? S_OK : E_INVALIDARG;
}

HRESULT dxvkVideoSlices(const DxvkVideoProfile* profile, void* data, UINT bytes, UINT base, UINT streamBytes) {
  if (!bytes || bytes % profile->sliceBytes || base > streamBytes) return E_INVALIDARG;
  for (UINT offset = 0; offset < bytes; offset += profile->sliceBytes) {
    BYTE* entry = (BYTE*)data + offset;
    UINT location, span;
    if (profile->mask == QCDX_VIDEO_MPEG2) {
      DXVA_SliceInfo* slice = (DXVA_SliceInfo*)entry;
      if (slice->wBadSliceChopping) return DXGI_ERROR_UNSUPPORTED;
      location = slice->dwSliceDataLocation;
      span = slice->dwSliceBitsInBuffer / 8 + !!(slice->dwSliceBitsInBuffer % 8);
      if (location > streamBytes - base || !span || span > streamBytes - base - location) return E_INVALIDARG;
      slice->dwSliceDataLocation = base + location;
    } else {
      /* The three DXVA short-slice records have the same ten-byte wire layout. */
      DXVA_Slice_H264_Short slice;
      _Static_assert(sizeof(slice) == sizeof(DXVA_Slice_HEVC_Short), "DXVA HEVC short slice layout");
      _Static_assert(sizeof(slice) == sizeof(DXVA_Slice_VPx_Short), "DXVA VP9 short slice layout");
      memcpy(&slice, entry, sizeof(slice));
      if (slice.wBadSliceChopping) return DXGI_ERROR_UNSUPPORTED;
      location = slice.BSNALunitDataLocation;
      span = slice.SliceBytesInBuffer;
      if (location > streamBytes - base || !span || span > streamBytes - base - location) return E_INVALIDARG;
      if (base) {
        slice.BSNALunitDataLocation += base;
        memcpy(entry, &slice, sizeof(slice));
      }
    }
  }
  return S_OK;
}

void dxvkVideoStatus(const DxvkVideoProfile* profile, void* data, const DxvkVideoReport* report) {
  if (profile->mask == QCDX_VIDEO_AVC) {
    DXVA_Status_H264 s = {0};
    s.StatusReportFeedbackNumber = report->feedback;
    s.CurrPic.Index7Bits = (UCHAR)report->index;
    s.CurrPic.AssociatedFlag = report->bottom;
    s.field_pic_flag = report->field;
    s.bDXVA_Func = DXVA_PICTURE_DECODING_FUNCTION;
    memcpy(data, &s, sizeof(s));
  } else if (profile->mask == QCDX_VIDEO_HEVC_MAIN || profile->mask == QCDX_VIDEO_HEVC_MAIN10) {
    DXVA_Status_HEVC s = {0};
    s.StatusReportFeedbackNumber = (USHORT)report->feedback;
    s.CurrPic.Index7Bits = (UCHAR)report->index;
    memcpy(data, &s, sizeof(s));
  } else if (profile->mask == QCDX_VIDEO_VP9_P0 || profile->mask == QCDX_VIDEO_VP9_P2) {
    DXVA_Status_VPx s = {0};
    s.StatusReportFeedbackNumber = report->feedback;
    s.CurrPic.Index7Bits = (UCHAR)report->index;
    memcpy(data, &s, sizeof(s));
  }
}
