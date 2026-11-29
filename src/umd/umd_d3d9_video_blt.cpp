#include "umd_d3d9_video_blt.h"
#include "umd_d3d9_video.h"
#include "../d3d9/d3d9_video_color.h"

namespace dxvk::umd {

static bool inside(const RECT& rect, UINT width, UINT height) {
  return rect.left >= 0 && rect.top >= 0 && rect.right > rect.left && rect.bottom > rect.top
      && UINT(rect.right) <= width && UINT(rect.bottom) <= height;
}

static bool videoColor(const DXVADDI_EXTENDEDFORMAT& format, bool tenBit, D3D9VideoColor& color) {
  float kr, kb;
  switch (format.VideoTransferMatrix) {
    // Ordinary D3D9 YUV-to-RGB StretchRect uses studio BT.601 when untagged.
    case DXVADDI_VideoTransferMatrix_Unknown:
    case DXVADDI_VideoTransferMatrix_BT601: kr = 0.299f; kb = 0.114f; break;
    case DXVADDI_VideoTransferMatrix_BT709: kr = 0.2126f; kb = 0.0722f; break;
    case DXVADDI_VideoTransferMatrix_SMPTE240M: kr = 0.2122f; kb = 0.0865f; break;
    default: return false;
  }

  const float maxCode = tenBit ? 1023.0f : 255.0f;
  const float unit = tenBit ? 4.0f : 1.0f;
  float black, lumaSpan, chromaSpan;
  switch (format.NominalRange) {
    case DXVADDI_NominalRange_Unknown:
    case DXVADDI_NominalRange_16_235:
      black = 16.0f * unit; lumaSpan = 219.0f * unit; chromaSpan = 224.0f * unit; break;
    case DXVADDI_NominalRange_0_255:
      black = 0.0f; lumaSpan = chromaSpan = maxCode; break;
    case DXVADDI_NominalRange_48_208:
      black = 48.0f * unit; lumaSpan = chromaSpan = 160.0f * unit; break;
    default: return false;
  }

  const float kg = 1.0f - kr - kb;
  const float chromaScale = maxCode / chromaSpan;
  color.lumaOffset = black / maxCode;
  color.chromaOffset = 128.0f * unit / maxCode;
  color.lumaScale = maxCode / lumaSpan;
  color.redCr = 2.0f * (1.0f - kr) * chromaScale;
  color.blueCb = 2.0f * (1.0f - kb) * chromaScale;
  color.greenCb = -color.blueCb * kb / kg;
  color.greenCr = -color.redCr * kr / kg;
  const bool fields = format.SampleFormat == DXVADDI_SampleFieldInterleavedEvenFirst
                   || format.SampleFormat == DXVADDI_SampleFieldInterleavedOddFirst;
  const bool progressiveChroma = format.VideoChromaSubsampling & DXVADDI_VideoChromaSubsampling_ProgressiveChroma;
  color.interleavedChroma = fields && !progressiveChroma;
  return true;
}

HRESULT blitDxva9ToRgb(D3D9Backend& backend, D3D9SurfaceResource& destination,
    const D3D9SurfaceDesc& dstDesc, const RECT& dstRect, const BYTE* source,
    UINT srcBytes, UINT srcWidth, UINT srcHeight, UINT srcPitch, D3DDDIFORMAT srcFormat,
    const DXVADDI_EXTENDEDFORMAT& format, const RECT& srcRect, bool linear) {
  const bool tenBit = srcFormat == dxva9Formats[1];
  if ((!tenBit && srcFormat != dxva9Formats[0]) || !source || ((srcWidth | srcHeight) & 1)
      || !inside(srcRect, srcWidth, srcHeight) || !inside(dstRect, dstDesc.width, dstDesc.height)
      || dstDesc.systemMemory || dstDesc.depthStencil
      || (dstDesc.format != D3DFMT_A8R8G8B8 && dstDesc.format != D3DFMT_X8R8G8B8))
    return E_INVALIDARG;

  const uint64_t rowBytes = uint64_t(srcWidth) * (tenBit ? 2 : 1);
  const uint64_t rows = uint64_t(srcHeight) + srcHeight / 2;
  if (rowBytes > srcPitch || rowBytes > srcBytes || rows - 1 > (srcBytes - rowBytes) / srcPitch
      || srcBytes > UINTPTR_MAX - reinterpret_cast<uintptr_t>(source))
    return E_INVALIDARG;

  D3D9VideoColor color;
  if (!videoColor(format, tenBit, color)) return D3DERR_NOTAVAILABLE;
  return backend.blitVideo(destination, dstRect, source, srcWidth, srcHeight, srcPitch,
                           tenBit, color, srcRect, linear);
}

}
