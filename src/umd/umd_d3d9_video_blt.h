#pragma once

#include "umd_d3d9_adapter.h"
#include "umd_d3d9_backend.h"

namespace dxvk::umd {

HRESULT blitDxva9ToRgb(D3D9Backend& backend, D3D9SurfaceResource& destination,
    const D3D9SurfaceDesc& dstDesc, const RECT& dstRect, const BYTE* source,
    UINT srcBytes, UINT srcWidth, UINT srcHeight, UINT srcPitch, D3DDDIFORMAT srcFormat,
    const DXVADDI_EXTENDEDFORMAT& color, const RECT& srcRect, bool linear = false);

}
