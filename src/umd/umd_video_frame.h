#pragma once
#include "umd_video_context.h"
#include "umd_video_formats.h"
#include "umd_transfer_format.h"
#include <algorithm>
#include <cstring>

namespace dxvk::umd {

inline UINT videoBufferLimit(const DxvkVideoProfile& p, size_t slot) {
  switch (slot) {
    case 0: return p.pictureBytes;
    case 1: return p.matrixBytes;
    case 2: return QCDX_VIDEO_MAX_SLICES;
    case 3: return QCDX_VIDEO_MAX_BITSTREAM;
    default: return 0;
  }
}

inline UINT videoBufferAllocationSize(const DxvkVideoProfile& p, size_t slot, UINT width, UINT height) {
  const UINT macroblocks = ((width + 15) / 16) * ((height + 15) / 16);
  UINT bytes = videoBufferLimit(p, slot);
  if (slot == 2) bytes = std::min<UINT>(bytes / p.sliceBytes, macroblocks) * p.sliceBytes;
  if (slot == 3) bytes = std::min<UINT>(bytes, std::max<UINT>(65536, macroblocks * (p.format == DXGI_FORMAT_P010 ? 768 : 384) + 4096));
  return bytes;
}

// Both runtime DDIs deliver compressed buffers in one or more submissions.
struct VideoFrame {
  VideoFrameBuffers buffers;
  std::vector<BYTE> pixels;
  UINT sliceBase = 0;
  void clear() {
    for (auto& part : buffers) part.clear();
    sliceBase = 0;
  }
  bool accepts(const DxvkVideoProfile& profile, size_t slot, UINT bytes) const {
    const UINT limit = videoBufferLimit(profile, slot);
    return bytes && buffers[slot].size() <= limit && bytes <= limit - buffers[slot].size()
        && (slot > 1 || (bytes == limit && buffers[slot].empty()))
        && (slot != 2 || !(bytes % profile.sliceBytes));
  }
  HRESULT append(const DxvkVideoProfile& profile, VideoFrameBuffers& parts) {
    // A short-slice location is relative to the corresponding bitstream
    // buffer, including when a frame is delivered in multiple batches.
    const UINT base = parts[3].empty() ? sliceBase : UINT(buffers[3].size());
    if (!parts[2].empty()) {
      const UINT end = parts[3].empty() ? UINT(QCDX_VIDEO_MAX_BITSTREAM) : base + UINT(parts[3].size());
      HRESULT hr = dxvkVideoSlices(&profile, parts[2].data(), UINT(parts[2].size()), base, end);
      if (hr != S_OK) return hr;
    }
    // Reserve everything first, so an allocation failure can't append half a batch.
    for (size_t i = 0; i < parts.size(); ++i) buffers[i].reserve(buffers[i].size() + parts[i].size());
    for (size_t i = 0; i < parts.size(); ++i)
      buffers[i].insert(buffers[i].end(), parts[i].begin(), parts[i].end());
    sliceBase = base;
    return S_OK;
  }
  HRESULT decode(VideoContext& context, const DxvkVideoProfile& profile, const qcdx_video_desc& desc,
      DxvkVideoReport& report) {
    if (buffers[0].size() != profile.pictureBytes || buffers[2].empty() || buffers[3].empty())
      return E_INVALIDARG;
    HRESULT hr = dxvkVideoPicture(&profile, buffers[0].data(), UINT(buffers[0].size()), &report);
    if (hr == S_OK)
      hr = dxvkVideoSlices(&profile, buffers[2].data(), UINT(buffers[2].size()), 0, UINT(buffers[3].size()));
    if (hr != S_OK) return hr;
    pixels.resize(size_t(desc.width) * desc.height * planar420SampleBytes(profile.format) * 3 / 2);
    return context.decode(report.index, buffers, pixels);
  }
};

struct VideoReports {
  void push(const DxvkVideoReport& report) {
    if (!report.feedback) return;
    const UINT count = UINT(reports.size());
    if (reportCount == count) {
      reportHead = (reportHead + 1) % count;
      --reportCount;
    }
    reports[(reportHead + reportCount++) % count] = report;
  }
  HRESULT read(const DxvkVideoProfile& profile, void* data, UINT bytes) {
    if (!profile.statusBytes) return DXGI_ERROR_UNSUPPORTED;
    if (!data || bytes < profile.statusBytes) return E_INVALIDARG;
    auto output = static_cast<BYTE*>(data);
    std::memset(output, 0, bytes);
    const UINT entries = std::min(reportCount, bytes / profile.statusBytes);
    for (UINT i = 0; i < entries; ++i) {
      const auto& report = reports[reportHead];
      dxvkVideoStatus(&profile, output + i * profile.statusBytes, &report);
      reportHead = (reportHead + 1) % UINT(reports.size());
    }
    reportCount -= entries;
    return S_OK;
  }
private:
  std::array<DxvkVideoReport, 128> reports{};
  UINT reportHead = 0, reportCount = 0;
};

}
