#pragma once

#include <cstdint>

namespace dxvk {

  struct D3D9VideoColor {
    // The default is the BT.709 studio-range transform used by NV12 surfaces.
    float lumaOffset   = 16.0f / 255.0f;
    float chromaOffset = 128.0f / 255.0f;
    float lumaScale    = 1.164f;
    float redCr        = 1.793f;
    float greenCb      = -0.213f;
    float greenCr      = -0.533f;
    float blueCb       = 2.112f;
    uint32_t interleavedChroma = 0;
  };

}
