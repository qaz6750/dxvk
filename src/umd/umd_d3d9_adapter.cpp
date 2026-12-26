// Adapted from sunflower2333's native DXVK D3D9 driver (Kancy Joe).
#include "umd_d3d9_adapter.h"
#include "umd_luid.h"
#include "umd_process_storage.h"
#include "umd_d3d9_video.h"
#include "../d3d9/d3d9_caps.h"
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace {
dxvk::umd::ProcessStorage<std::mutex> adaptersMutexLifetime;
auto& adaptersMutex = adaptersMutexLifetime.get();
dxvk::umd::ProcessStorage<std::unordered_map<HANDLE, dxvk::umd::Adapter9>> adaptersLifetime;
auto& adapters = adaptersLifetime.get();
uintptr_t nextAdapter = 1;

// Native D3D9 DDI capability profile backed by DXVK: SM 3.0, 4-MRT, 32-bit
// indices, instancing, 2D/cube/volume mip chains (including DXT and FP RT/tex),
// and 2x/4x MSAA. Shared resources and gamma remain off.
constexpr DWORD srgbColorRtOps = FORMATOP_TEXTURE | FORMATOP_CUBETEXTURE | FORMATOP_VOLUMETEXTURE
  | FORMATOP_OFFSCREEN_RENDERTARGET | FORMATOP_OFFSCREENPLAIN
  | FORMATOP_SRGBREAD | FORMATOP_SRGBWRITE | FORMATOP_AUTOGENMIPMAP;
constexpr DWORD plainRtOps = FORMATOP_TEXTURE | FORMATOP_CUBETEXTURE | FORMATOP_VOLUMETEXTURE
  | FORMATOP_OFFSCREEN_RENDERTARGET | FORMATOP_OFFSCREENPLAIN | FORMATOP_AUTOGENMIPMAP;
constexpr DWORD floatRtOps = FORMATOP_TEXTURE | FORMATOP_CUBETEXTURE | FORMATOP_VOLUMETEXTURE
  | FORMATOP_OFFSCREEN_RENDERTARGET | FORMATOP_OFFSCREENPLAIN | FORMATOP_VERTEXTEXTURE
  | FORMATOP_AUTOGENMIPMAP;
constexpr DWORD texOnlyOps = FORMATOP_TEXTURE | FORMATOP_CUBETEXTURE | FORMATOP_VOLUMETEXTURE
  | FORMATOP_OFFSCREENPLAIN;
constexpr DWORD dxtOps = FORMATOP_TEXTURE | FORMATOP_CUBETEXTURE | FORMATOP_VOLUMETEXTURE
  | FORMATOP_OFFSCREENPLAIN | FORMATOP_SRGBREAD;
constexpr DWORD depthOps = FORMATOP_ZSTENCIL_WITH_ARBITRARY_COLOR_DEPTH | FORMATOP_TEXTURE;
// Bit 0 = NONMASKABLE (required when any MSAA bit is set), bit 1 = 2x, bit 3 = 4x.
constexpr UINT msaaTypes = 0x000Bu;

constexpr FORMATOP formats[] = {
  {D3DDDIFMT_X8R8G8B8, srgbColorRtOps | FORMATOP_DISPLAYMODE | FORMATOP_3DACCELERATION
    | FORMATOP_MEMBEROFGROUP_ARGB, msaaTypes, msaaTypes, 0},
  {D3DDDIFMT_A8R8G8B8, srgbColorRtOps | FORMATOP_MEMBEROFGROUP_ARGB, msaaTypes, msaaTypes, 0},
  {D3DDDIFMT_A8B8G8R8, srgbColorRtOps | FORMATOP_MEMBEROFGROUP_ARGB, 0, msaaTypes, 0},
  {D3DDDIFMT_X8B8G8R8, srgbColorRtOps | FORMATOP_MEMBEROFGROUP_ARGB, 0, msaaTypes, 0},
  {D3DDDIFMT_A2R10G10B10, plainRtOps | FORMATOP_MEMBEROFGROUP_ARGB, 0, msaaTypes, 0},
  {D3DDDIFMT_A2B10G10R10, plainRtOps | FORMATOP_MEMBEROFGROUP_ARGB, 0, msaaTypes, 0},
  {D3DDDIFMT_R5G6B5, plainRtOps, 0, msaaTypes, 0},
  {D3DDDIFMT_A1R5G5B5, plainRtOps, 0, msaaTypes, 0},
  {D3DDDIFMT_X1R5G5B5, texOnlyOps, 0, 0, 0},
  {D3DDDIFMT_A4R4G4B4, plainRtOps, 0, msaaTypes, 0},
  {D3DDDIFMT_A8, texOnlyOps, 0, 0, 0},
  {D3DDDIFMT_L8, texOnlyOps, 0, 0, 0},
  {D3DDDIFMT_A8L8, texOnlyOps, 0, 0, 0},
  {D3DDDIFMT_G16R16, plainRtOps, 0, msaaTypes, 0},
  {D3DDDIFMT_A16B16G16R16, plainRtOps, 0, msaaTypes, 0},
  {D3DDDIFMT_R16F, floatRtOps, 0, msaaTypes, 0},
  {D3DDDIFMT_G16R16F, floatRtOps, 0, msaaTypes, 0},
  {D3DDDIFMT_A16B16G16R16F, floatRtOps, 0, msaaTypes, 0},
  {D3DDDIFMT_R32F, floatRtOps, 0, msaaTypes, 0},
  {D3DDDIFMT_G32R32F, floatRtOps, 0, msaaTypes, 0},
  {D3DDDIFMT_A32B32G32R32F, floatRtOps, 0, msaaTypes, 0},
  {D3DDDIFMT_DXT1, dxtOps, 0, 0, 0},
  {D3DDDIFMT_DXT3, dxtOps, 0, 0, 0},
  {D3DDDIFMT_DXT5, dxtOps, 0, 0, 0},
  {D3DDDIFMT_D16, depthOps, 0, msaaTypes, 0},
  {D3DDDIFMT_D24S8, depthOps, 0, msaaTypes, 0},
  {D3DDDIFMT_D24X8, depthOps, 0, msaaTypes, 0},
};
constexpr D3DDDIQUERYTYPE queries[] = {
  D3DDDIQUERYTYPE_VCACHE, D3DDDIQUERYTYPE_EVENT, D3DDDIQUERYTYPE_OCCLUSION,
  D3DDDIQUERYTYPE_TIMESTAMP, D3DDDIQUERYTYPE_TIMESTAMPDISJOINT, D3DDDIQUERYTYPE_TIMESTAMPFREQ,
};

D3DCAPS9 nativeCaps() {
  // Native D3D9 profile: SM 3.0, 4-MRT, 32-bit indices, 16x anisotropy, 2D/cube/volume textures, MSAA.
  D3DCAPS9 caps = {};
  caps.DeviceType = D3DDEVTYPE_HAL;
  caps.Caps2 = D3DCAPS2_DYNAMICTEXTURES | D3DCAPS2_CANAUTOGENMIPMAP;
  caps.Caps3 = D3DCAPS3_COPY_TO_VIDMEM | D3DCAPS3_COPY_TO_SYSTEMMEM;
  caps.StretchRectFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR
    | D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MAGFLINEAR;
  caps.PresentationIntervals = D3DPRESENT_INTERVAL_IMMEDIATE | D3DPRESENT_INTERVAL_ONE;
  caps.DevCaps = D3DDEVCAPS_TLVERTEXSYSTEMMEMORY | D3DDEVCAPS_TLVERTEXVIDEOMEMORY
    | D3DDEVCAPS_TEXTUREVIDEOMEMORY | D3DDEVCAPS_DRAWPRIMTLVERTEX
    | D3DDEVCAPS_DRAWPRIMITIVES2 | D3DDEVCAPS_DRAWPRIMITIVES2EX
    | D3DDEVCAPS_HWTRANSFORMANDLIGHT | D3DDEVCAPS_HWRASTERIZATION;
  caps.PrimitiveMiscCaps = D3DPMISCCAPS_CULLNONE | D3DPMISCCAPS_CULLCW | D3DPMISCCAPS_CULLCCW
    | D3DPMISCCAPS_COLORWRITEENABLE | D3DPMISCCAPS_CLIPTLVERTS | D3DPMISCCAPS_TSSARGTEMP
    | D3DPMISCCAPS_BLENDOP | D3DPMISCCAPS_PERSTAGECONSTANT | D3DPMISCCAPS_SEPARATEALPHABLEND
    | D3DPMISCCAPS_MASKZ | D3DPMISCCAPS_FOGANDSPECULARALPHA
    | D3DPMISCCAPS_INDEPENDENTWRITEMASKS | D3DPMISCCAPS_MRTINDEPENDENTBITDEPTHS
    | D3DPMISCCAPS_MRTPOSTPIXELSHADERBLENDING
    | dxvk::umd::d3d9DdiFogInFvf;
  caps.RasterCaps = D3DPRASTERCAPS_ZTEST | D3DPRASTERCAPS_FOGVERTEX | D3DPRASTERCAPS_FOGTABLE
    | D3DPRASTERCAPS_MIPMAPLODBIAS | D3DPRASTERCAPS_FOGRANGE | D3DPRASTERCAPS_WFOG
    | D3DPRASTERCAPS_ZFOG | D3DPRASTERCAPS_COLORPERSPECTIVE | D3DPRASTERCAPS_SCISSORTEST
    | D3DPRASTERCAPS_SLOPESCALEDEPTHBIAS | D3DPRASTERCAPS_DEPTHBIAS
    | D3DPRASTERCAPS_ANISOTROPY;
  caps.ZCmpCaps = D3DPCMPCAPS_NEVER | D3DPCMPCAPS_LESS | D3DPCMPCAPS_EQUAL | D3DPCMPCAPS_LESSEQUAL
    | D3DPCMPCAPS_GREATER | D3DPCMPCAPS_NOTEQUAL | D3DPCMPCAPS_GREATEREQUAL | D3DPCMPCAPS_ALWAYS;
  caps.AlphaCmpCaps = caps.ZCmpCaps;
  caps.SrcBlendCaps = D3DPBLENDCAPS_ZERO | D3DPBLENDCAPS_ONE | D3DPBLENDCAPS_SRCCOLOR
    | D3DPBLENDCAPS_INVSRCCOLOR | D3DPBLENDCAPS_SRCALPHA | D3DPBLENDCAPS_INVSRCALPHA
    | D3DPBLENDCAPS_DESTALPHA | D3DPBLENDCAPS_INVDESTALPHA | D3DPBLENDCAPS_DESTCOLOR
    | D3DPBLENDCAPS_INVDESTCOLOR | D3DPBLENDCAPS_SRCALPHASAT
    | D3DPBLENDCAPS_BOTHSRCALPHA | D3DPBLENDCAPS_BOTHINVSRCALPHA | D3DPBLENDCAPS_BLENDFACTOR;
  caps.DestBlendCaps = caps.SrcBlendCaps;
  caps.ShadeCaps = D3DPSHADECAPS_COLORGOURAUDRGB | D3DPSHADECAPS_SPECULARGOURAUDRGB
    | D3DPSHADECAPS_ALPHAGOURAUDBLEND | D3DPSHADECAPS_FOGGOURAUD;
  caps.TextureCaps = D3DPTEXTURECAPS_PERSPECTIVE | D3DPTEXTURECAPS_ALPHA | D3DPTEXTURECAPS_MIPMAP
    | D3DPTEXTURECAPS_CUBEMAP | D3DPTEXTURECAPS_MIPCUBEMAP
    | D3DPTEXTURECAPS_VOLUMEMAP | D3DPTEXTURECAPS_MIPVOLUMEMAP
    | D3DPTEXTURECAPS_TEXREPEATNOTSCALEDBYSIZE | D3DPTEXTURECAPS_PROJECTED;
  constexpr DWORD standardFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR
    | D3DPTFILTERCAPS_MIPFPOINT | D3DPTFILTERCAPS_MIPFLINEAR
    | D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MAGFLINEAR;
  caps.TextureFilterCaps = standardFilterCaps | D3DPTFILTERCAPS_MINFANISOTROPIC;
  caps.CubeTextureFilterCaps = standardFilterCaps;
  caps.VolumeTextureFilterCaps = standardFilterCaps;
  caps.TextureAddressCaps = D3DPTADDRESSCAPS_WRAP | D3DPTADDRESSCAPS_MIRROR | D3DPTADDRESSCAPS_CLAMP
    | D3DPTADDRESSCAPS_BORDER | D3DPTADDRESSCAPS_INDEPENDENTUV | D3DPTADDRESSCAPS_MIRRORONCE;
  caps.VolumeTextureAddressCaps = caps.TextureAddressCaps;
  caps.LineCaps = D3DLINECAPS_TEXTURE | D3DLINECAPS_ZTEST | D3DLINECAPS_BLEND | D3DLINECAPS_ALPHACMP | D3DLINECAPS_FOG;
  caps.MaxTextureWidth = caps.MaxTextureHeight = caps.MaxTextureAspectRatio = 16384;
  caps.MaxVolumeExtent = 2048;
  caps.MaxTextureRepeat = 8192; caps.MaxAnisotropy = 16; caps.MaxVertexW = 1e10f;
  caps.GuardBandLeft = caps.GuardBandTop = -32768.f;
  caps.GuardBandRight = caps.GuardBandBottom = 32768.f;
  caps.StencilCaps = D3DSTENCILCAPS_KEEP | D3DSTENCILCAPS_ZERO | D3DSTENCILCAPS_REPLACE
    | D3DSTENCILCAPS_INCRSAT | D3DSTENCILCAPS_DECRSAT | D3DSTENCILCAPS_INVERT
    | D3DSTENCILCAPS_INCR | D3DSTENCILCAPS_DECR | D3DSTENCILCAPS_TWOSIDED;
  caps.FVFCaps = dxvk::caps::MaxSimultaneousTextures | D3DFVFCAPS_PSIZE;
  caps.TextureOpCaps = D3DTEXOPCAPS_DISABLE | D3DTEXOPCAPS_SELECTARG1 | D3DTEXOPCAPS_SELECTARG2
    | D3DTEXOPCAPS_MODULATE | D3DTEXOPCAPS_MODULATE2X | D3DTEXOPCAPS_MODULATE4X
    | D3DTEXOPCAPS_ADD | D3DTEXOPCAPS_SUBTRACT | D3DTEXOPCAPS_DOTPRODUCT3 | D3DTEXOPCAPS_LERP;
  caps.MaxTextureBlendStages = dxvk::caps::MaxTextureBlendStages;
  caps.MaxSimultaneousTextures = dxvk::caps::MaxSimultaneousTextures;
  caps.VertexProcessingCaps = D3DVTXPCAPS_TEXGEN | D3DVTXPCAPS_MATERIALSOURCE7
    | D3DVTXPCAPS_DIRECTIONALLIGHTS | D3DVTXPCAPS_POSITIONALLIGHTS | D3DVTXPCAPS_LOCALVIEWER
    | D3DVTXPCAPS_TEXGEN_SPHEREMAP;
  caps.MaxActiveLights = dxvk::caps::MaxEnabledLights; caps.MaxUserClipPlanes = dxvk::caps::MaxClipPlanes;
  caps.MaxVertexBlendMatrices = 4; caps.MaxPointSize = 64.f;
  caps.MaxPrimitiveCount = dxvk::caps::MaxPrimitiveCount;
  caps.MaxVertexIndex = dxvk::caps::MaxVertexIndex;
  caps.MaxStreams = dxvk::caps::MaxStreams;
  caps.MaxStreamStride = dxvk::caps::MaxStreamStride;
  caps.VertexShaderVersion = D3DVS_VERSION(3, 0);
  caps.PixelShaderVersion = D3DPS_VERSION(3, 0);
  caps.MaxVertexShaderConst = dxvk::caps::MaxFloatConstantsVS;
  caps.PixelShader1xMaxValue = 65504.f;
  caps.DevCaps2 = D3DDEVCAPS2_STREAMOFFSET | D3DDEVCAPS2_CAN_STRETCHRECT_FROM_TEXTURES
    | D3DDEVCAPS2_VERTEXELEMENTSCANSHARESTREAMOFFSET;
  caps.NumberOfAdaptersInGroup = 1;
  caps.DeclTypes = D3DDTCAPS_UBYTE4 | D3DDTCAPS_UBYTE4N | D3DDTCAPS_SHORT2N | D3DDTCAPS_SHORT4N
    | D3DDTCAPS_USHORT2N | D3DDTCAPS_USHORT4N | D3DDTCAPS_UDEC3 | D3DDTCAPS_DEC3N
    | D3DDTCAPS_FLOAT16_2 | D3DDTCAPS_FLOAT16_4;
  caps.NumSimultaneousRTs = dxvk::caps::MaxSimultaneousRenderTargets;
  caps.VS20Caps.Caps = D3DVS20CAPS_PREDICATION;
  caps.VS20Caps.DynamicFlowControlDepth = D3DVS20_MAX_DYNAMICFLOWCONTROLDEPTH;
  caps.VS20Caps.NumTemps = D3DVS20_MAX_NUMTEMPS;
  caps.VS20Caps.StaticFlowControlDepth = D3DVS20_MAX_STATICFLOWCONTROLDEPTH;
  caps.PS20Caps.Caps = D3DPS20CAPS_ARBITRARYSWIZZLE | D3DPS20CAPS_GRADIENTINSTRUCTIONS
    | D3DPS20CAPS_PREDICATION | D3DPS20CAPS_NODEPENDENTREADLIMIT | D3DPS20CAPS_NOTEXINSTRUCTIONLIMIT;
  caps.PS20Caps.DynamicFlowControlDepth = D3DPS20_MAX_DYNAMICFLOWCONTROLDEPTH;
  caps.PS20Caps.NumTemps = D3DPS20_MAX_NUMTEMPS;
  caps.PS20Caps.StaticFlowControlDepth = D3DPS20_MAX_STATICFLOWCONTROLDEPTH;
  caps.PS20Caps.NumInstructionSlots = D3DPS20_MAX_NUMINSTRUCTIONSLOTS;
  caps.VertexTextureFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR
    | D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MAGFLINEAR;
  caps.MaxVShaderInstructionsExecuted = caps.MaxPShaderInstructionsExecuted = 0xFFFFFFFFu;
  caps.MaxVertexShader30InstructionSlots = caps.MaxPixelShader30InstructionSlots = 32768;
  return caps;
}

HRESULT APIENTRY getCaps(HANDLE handle, const D3DDDIARG_GETCAPS* args) {
  std::lock_guard lock(adaptersMutex);
  const auto adapter = adapters.find(handle);
  if (adapter == adapters.end() || !args) return E_INVALIDARG;
  const auto input = *args;
  const UINT profiles = adapter->second.videoProfiles;
  if (input.Type >= D3DDDICAPS_GETDECODEGUIDCOUNT && input.Type <= D3DDDICAPS_GETDECODECONFIGURATIONS)
    return dxvk::umd::dxva9Caps(profiles, input);
  if (input.pInfo) return E_INVALIDARG;
  if (input.Type == D3DDDICAPS_GETFORMATCOUNT || input.Type == D3DDDICAPS_GETFORMATDATA) {
    std::array<FORMATOP, std::size(formats) + std::size(dxvk::umd::dxva9Formats)> available;
    UINT count = UINT(std::size(formats));
    std::copy(std::begin(formats), std::end(formats), available.begin());
    for (const auto format : dxvk::umd::dxva9Formats) {
      if (dxvk::umd::dxva9SupportsFormat(profiles, format))
        available[count++] = {format, FORMATOP_OFFSCREENPLAIN | FORMATOP_CONVERT_TO_ARGB, 0, 0, 0};
    }
    const bool queryCount = input.Type == D3DDDICAPS_GETFORMATCOUNT;
    if (!input.pData || input.DataSize != (queryCount ? sizeof(count) : count * sizeof(FORMATOP))) return E_INVALIDARG;
    if (queryCount) std::memcpy(input.pData, &count, sizeof(count));
    else std::memcpy(input.pData, available.data(), input.DataSize);
    return S_OK;
  }
  if (input.Type == D3DDDICAPS_GETMULTISAMPLEQUALITYLEVELS) {
    if (!input.pData || input.DataSize != sizeof(DDIMULTISAMPLEQUALITYLEVELSDATA)) return E_INVALIDARG;
    auto& data = *static_cast<DDIMULTISAMPLEQUALITYLEVELSDATA*>(input.pData);
    data.QualityLevels = 0;
    for (const auto& entry : formats) {
      if (entry.Format != data.Format) continue;
      const UINT mask = data.Flip ? entry.FlipMsTypes : entry.BltMsTypes;
      if (data.MsType == D3DDDIMULTISAMPLE_NONMASKABLE && (mask & 1u))
        data.QualityLevels = 3; // 0 -> 1x, 1 -> 2x, 2 -> 4x (matches DXVK DecodeMultiSampleType)
      else if (data.MsType >= D3DDDIMULTISAMPLE_2_SAMPLES && data.MsType <= D3DDDIMULTISAMPLE_16_SAMPLES
          && (mask & (1u << (UINT(data.MsType) - 1))))
        data.QualityLevels = 1;
      break;
    }
    return S_OK;
  }
  UINT size = 0;
  switch (input.Type) {
    case D3DDDICAPS_GETD3DQUERYCOUNT: size = sizeof(UINT); break;
    case D3DDDICAPS_GETD3D9CAPS:
      size = sizeof(D3DCAPS9); break;
    case D3DDDICAPS_GETD3DQUERYDATA: size = sizeof(queries); break;
    case D3DDDICAPS_GETGAMMARAMPCAPS: size = sizeof(DDIGAMMACAPS); break;
    default: return D3DERR_NOTAVAILABLE;
  }
  if (input.DataSize != size || !input.pData) return E_INVALIDARG;
  switch (input.Type) {
    case D3DDDICAPS_GETD3DQUERYCOUNT: {
      const UINT count = _countof(queries); std::memcpy(input.pData, &count, size); break;
    }
    case D3DDDICAPS_GETD3D9CAPS: {
      const auto caps = nativeCaps(); std::memcpy(input.pData, &caps, size); break;
    }
    case D3DDDICAPS_GETD3DQUERYDATA: std::memcpy(input.pData, queries, size); break;
    case D3DDDICAPS_GETGAMMARAMPCAPS: std::memset(input.pData, 0, size); break;
    default: return E_FAIL;
  }
  return S_OK;
}

HRESULT APIENTRY createDevice(HANDLE handle, D3DDDIARG_CREATEDEVICE* args) {
  dxvk::umd::Adapter9 adapter;
  {
    std::lock_guard lock(adaptersMutex);
    auto entry = adapters.find(handle);
    if (entry == adapters.end()) return E_INVALIDARG;
    adapter = entry->second;
  }
  if (!args || !args->pDeviceFuncs) return E_INVALIDARG;
  try {
    auto local = *args;
    auto output = local.pDeviceFuncs;
    D3DDDI_DEVICEFUNCS table = {};
    local.pDeviceFuncs = &table;
    HRESULT hr = dxvk::umd::createAdapterDevice9(adapter, &local);
    if (FAILED(hr)) return hr;
    {
      std::lock_guard lock(adaptersMutex);
      if (adapters.count(handle)) {
        std::memcpy(output, &table, dxvk::umd::d3d9DeviceFunctionBytes);
        args->hDevice = local.hDevice;
        return S_OK;
      }
    }
    table.pfnDestroyDevice(local.hDevice);
    return D3DERR_DEVICELOST;
  }
  catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
  catch (...) { return E_FAIL; }
}

HRESULT APIENTRY closeAdapter(HANDLE handle) {
  std::lock_guard lock(adaptersMutex);
  return adapters.erase(handle) ? S_OK : E_INVALIDARG;
}
}

extern "C" HRESULT APIENTRY OpenAdapter(D3DDDIARG_OPENADAPTER* args) {
  if (!args || !args->hAdapter || !args->pAdapterFuncs || !args->pAdapterCallbacks ||
      !args->pAdapterCallbacks->pfnQueryAdapterInfoCb) return E_INVALIDARG;
  if (args->Interface != 9) return D3DERR_NOTAVAILABLE;
  auto output = args->pAdapterFuncs;
  dxvk::umd::Adapter9 adapter{};
  adapter.runtime = args->hAdapter;
  HRESULT hr = dxvk::umd::queryAdapterLuid(adapter.runtime, *args->pAdapterCallbacks, adapter.luid, nullptr, &adapter.videoProfiles);
  if (FAILED(hr)) return hr == DXGI_ERROR_UNSUPPORTED ? D3DERR_NOTAVAILABLE : hr;
  try {
    std::lock_guard lock(adaptersMutex);
    if (!nextAdapter) return E_OUTOFMEMORY;
    auto token = reinterpret_cast<HANDLE>(nextAdapter++);
    adapters.emplace(token, adapter);
    *output = {getCaps, createDevice, closeAdapter};
    args->hAdapter = token;
    args->DriverVersion = dxvk::umd::d3d9DriverVersion;
    return S_OK;
  } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
}
