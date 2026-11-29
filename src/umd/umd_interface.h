#pragma once

#include "umd_ddi.h"

namespace dxvk::umd {

inline constexpr UINT64 nativeVersions[] = {
  D3DWDDM2_7_DDI_SUPPORTED, D3DWDDM2_6_DDI_SUPPORTED, D3DWDDM2_5_DDI_SUPPORTED,
  D3DWDDM2_4_DDI_SUPPORTED, D3DWDDM2_3_DDI_SUPPORTED, D3DWDDM2_2_DDI_SUPPORTED,
  D3DWDDM2_1_DDI_SUPPORTED, D3DWDDM2_0_DDI_SUPPORTED, D3D11_1_DDI_SUPPORTED,
  D3D11_0_DDI_SUPPORTED, D3D11_0_7_DDI_SUPPORTED, D3D10_0_DDI_SUPPORTED, D3D10_0_7_DDI_SUPPORTED,
};

inline bool isD3D10Interface(UINT version) noexcept {
  return version == D3D10_0_DDI_INTERFACE_VERSION || version == D3D10_0_7_DDI_INTERFACE_VERSION;
}

inline bool supportedNativeInterface(UINT interfaceVersion, UINT version, UINT flags) noexcept {
  bool supported = false;
  for (const UINT64 entry : nativeVersions)
    if (UINT(entry >> 32) == interfaceVersion && (version >> 16) >= (UINT(entry) >> 16)) {
      supported = true;
      break;
    }
  if (!supported) return false;
  if (isD3D10Interface(interfaceVersion))
    return !(flags & ~D3D10DDI_CREATEDEVICE_FLAG_DISABLE_EXTRA_THREAD_CREATION);
  constexpr UINT allowed = D3D10DDI_CREATEDEVICE_FLAG_DISABLE_EXTRA_THREAD_CREATION
    | D3D11DDI_CREATEDEVICE_FLAG_SINGLETHREADED
    | D3D11DDI_CREATEDEVICE_FLAG_ENABLE_INCREASED_PRIORITY
    | D3D11DDI_CREATEDEVICE_FLAG_3DPIPELINESUPPORT_MASK;
  return !(flags & ~allowed)
      && D3D11DDI_EXTRACT_3DPIPELINELEVEL_FROM_FLAGS(flags) == D3D11DDI_3DPIPELINELEVEL_10_0;
}

inline bool nativeDxgiUses1_1(UINT interfaceVersion, UINT version) noexcept {
  // DXGI's table revision is carried in the lower runtime-version bits, even
  // within one exact D3D device interface. The WDK macro defines its bounds.
  return IS_DXGI1_1_BASE_FUNCTIONS(interfaceVersion, version) != FALSE;
}

}
