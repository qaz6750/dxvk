#pragma once
#include <d3dumddi.h>
#include <dxgi.h>
#include "qcdx_video.h"

namespace dxvk::umd {
inline HRESULT queryAdapterLuid(HANDLE handle, const D3DDDI_ADAPTERCALLBACKS& callbacks, LUID& luid,
                                UINT* features = nullptr, UINT* videoProfiles = nullptr) {
  qcdx_video_info video{};
  auto& info = video.adapter;
  static_assert(sizeof(info) == 24);
  D3DDDICB_QUERYADAPTERINFO query = {};
  query.pPrivateDriverData = &video;
  query.PrivateDriverDataSize = videoProfiles ? sizeof(video) : sizeof(info);
  HRESULT hr = callbacks.pfnQueryAdapterInfoCb(handle, &query);
  if (videoProfiles && hr != S_OK) {
    // Older miniports can require the original 24-byte LUID reply.
    video = {};
    query.PrivateDriverDataSize = sizeof(info);
    hr = callbacks.pfnQueryAdapterInfoCb(handle, &query);
  }
  if (FAILED(hr)) return hr;
  if (hr != S_OK || info.base.magic != QCDX_ESC_MAGIC ||
      !(info.base.features & QCDX_CAP_VIDMM_GPUVA) || !(info.luid_low || info.luid_high))
    return DXGI_ERROR_UNSUPPORTED;
  luid = {info.luid_low, info.luid_high};
  if (features) *features = info.base.features;
  if (videoProfiles) *videoProfiles = video.signature == QCDX_VIDEO_INFO_MAGIC
      && video.version == QCDX_VIDEO_INFO_VERSION ? video.playback_profiles : 0;
  return S_OK;
}
}
