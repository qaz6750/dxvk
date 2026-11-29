#include "umd_d3d9_video.h"
#include <array>

namespace dxvk::umd {

template<typename T>
static HRESULT capsData(const D3DDDIARG_GETCAPS& args, const T* data, UINT count) {
  if (args.DataSize != count * sizeof(T) || (count && !args.pData)) return E_INVALIDARG;
  if (count) std::memcpy(args.pData, data, args.DataSize);
  return S_OK;
}

HRESULT dxva9Caps(UINT profiles, const D3DDDIARG_GETCAPS& args) {
  UINT count = 0;
  if (args.Type == D3DDDICAPS_GETDECODEGUIDCOUNT || args.Type == D3DDDICAPS_GETDECODEGUIDS) {
    if (args.pInfo) return E_INVALIDARG;
    std::array<GUID, std::size(dxvkVideoProfiles)> guids;
    for (const auto& p : dxvkVideoProfiles)
      if (profiles & p.mask) guids[count++] = *p.guid;
    return args.Type == D3DDDICAPS_GETDECODEGUIDCOUNT ? capsData(args, &count, 1) : capsData(args, guids.data(), count);
  }
  const auto input = static_cast<const DXVADDI_DECODEINPUT*>(args.pInfo);
  if (!input || !input->pGuid) return E_INVALIDARG;
  const auto p = dxva9Profile(profiles, input->pGuid);
  if (args.Type == D3DDDICAPS_GETDECODERTFORMATCOUNT || args.Type == D3DDDICAPS_GETDECODERTFORMATS) {
    count = p ? 1 : 0;
    const D3DDDIFORMAT format = p ? dxva9OutputFormat(*p) : D3DDDIFMT_UNKNOWN;
    return args.Type == D3DDDICAPS_GETDECODERTFORMATCOUNT ? capsData(args, &count, 1) : capsData(args, &format, count);
  }
  if (p && dxva9SupportsDesc(*p, input->VideoDesc)) count = 1;
  if (args.Type == D3DDDICAPS_GETDECODECONFIGURATIONCOUNT) return capsData(args, &count, 1);
  if (args.Type == D3DDDICAPS_GETDECODECONFIGURATIONS) {
    const auto config = count ? dxva9Config(*p) : DXVADDI_CONFIGPICTUREDECODE{};
    return capsData(args, &config, count);
  }
  std::array<DXVADDI_DECODEBUFFERINFO, std::size(dxva9BufferTypes)> buffers{};
  if (count) {
    count = 0;
    for (size_t slot = 0; slot < buffers.size(); ++slot) {
      const UINT bytes = videoBufferAllocationSize(*p, slot, input->VideoDesc.SampleWidth, input->VideoDesc.SampleHeight);
      if (!bytes) continue;
      const UINT width = std::min<UINT>((bytes + 1) & ~1u, 4096);
      buffers[count++] = {dxva9BufferTypes[slot], width, (bytes + width - 1) / width, D3DDDIPOOL_VIDEOMEMORY};
    }
  }
  return args.Type == D3DDDICAPS_GETDECODECOMPRESSEDBUFFERINFOCOUNT ? capsData(args, &count, 1) : capsData(args, buffers.data(), count);
}
}
