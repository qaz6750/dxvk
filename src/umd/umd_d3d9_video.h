#pragma once
#include "umd_d3d9_adapter.h"
#include "umd_video_frame.h"

namespace dxvk::umd {

inline constexpr D3DDDIFORMAT dxva9Formats[] = {
  D3DDDIFORMAT(MAKEFOURCC('N', 'V', '1', '2')), D3DDDIFORMAT(MAKEFOURCC('P', '0', '1', '0'))
};
inline constexpr D3DDDIFORMAT dxva9BufferTypes[] = {
  D3DDDIFMT_PICTUREPARAMSDATA, D3DDDIFMT_INVERSEQUANTIZATIONDATA, D3DDDIFMT_SLICECONTROLDATA, D3DDDIFMT_BITSTREAMDATA,
};

inline D3DDDIFORMAT dxva9OutputFormat(const DxvkVideoProfile& p) {
  return dxva9Formats[p.format == DXGI_FORMAT_P010];
}
inline bool dxva9SupportsFormat(UINT profiles, D3DDDIFORMAT format) {
  for (const auto& p : dxvkVideoProfiles)
    if ((profiles & p.mask) && dxva9OutputFormat(p) == format) return true;
  return false;
}
inline const DxvkVideoProfile* dxva9Profile(UINT profiles, const GUID* guid) {
  if (guid) for (const auto& p : dxvkVideoProfiles)
    if ((profiles & p.mask) && *guid == *p.guid) return &p;
  return nullptr;
}
inline bool dxva9SupportsDesc(const DxvkVideoProfile& p, const DXVADDI_VIDEODESC& desc) {
  const qcdx_video_desc format{p.mask, desc.SampleWidth, desc.SampleHeight, UINT(p.format)};
  return !desc.UABProtectionLevel && desc.Format == dxva9OutputFormat(p) && qcdx_video_valid_desc(&format);
}
inline DXVADDI_CONFIGPICTUREDECODE dxva9Config(const DxvkVideoProfile& p) {
  DXVADDI_CONFIGPICTUREDECODE c{};
  c.guidConfigBitstreamEncryption = c.guidConfigMBcontrolEncryption = c.guidConfigResidDiffEncryption = DXVA_NoEncrypt;
  c.ConfigBitstreamRaw = p.raw;
  c.ConfigMinRenderTargetBuffCount = USHORT(p.targets);
  return c;
}
HRESULT dxva9Caps(UINT profiles, const D3DDDIARG_GETCAPS& args);

}
