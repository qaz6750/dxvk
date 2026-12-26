#pragma once
// SPDX-License-Identifier: MIT
#include "umd_transfer_policy.h"

namespace dxvk::umd {

struct BlockBox2D { uint32_t left, top, right, bottom; };

inline uint64_t physicalBlockExtent(uint32_t logicalExtent) {
  return (uint64_t(logicalExtent) + 3) / 4 * 4;
}

// D3D resource manipulation uses complete 4x4 physical blocks, including a
// lower mip's padding. Shader dimensions remain logical. Use wide rounded
// bounds and subtraction in block units without overflowing UINT dimensions.
inline bool copyBlockRegion2D(uint32_t sourceWidth, uint32_t sourceHeight,
    uint32_t destinationWidth, uint32_t destinationHeight, BlockBox2D box,
    uint32_t x, uint32_t y, uint32_t sourceBlockBytes, uint32_t destinationBlockBytes) {
  const uint32_t blockBytes = sourceBlockBytes ? sourceBlockBytes : destinationBlockBytes;
  const uint32_t srcStep = sourceBlockBytes ? 4u : 1u;
  const uint32_t dstStep = destinationBlockBytes ? 4u : 1u;
  const auto phys = [](uint32_t extent, uint32_t step) -> uint64_t {
    return step == 4u ? physicalBlockExtent(extent) : uint64_t(extent);
  };
  const auto units = [](uint32_t extent, uint32_t step) -> uint32_t {
    return step == 4u ? (extent / 4u + (extent % 4u != 0u)) : extent;
  };
  if (!sourceWidth || !sourceHeight || !destinationWidth || !destinationHeight
      || (blockBytes != 8 && blockBytes != 16)
      || (sourceBlockBytes && destinationBlockBytes && sourceBlockBytes != destinationBlockBytes)
      || box.left >= box.right || box.top >= box.bottom
      || box.right > phys(sourceWidth, srcStep) || box.bottom > phys(sourceHeight, srcStep)
      || box.left % srcStep || box.top % srcStep || box.right % srcStep || box.bottom % srcStep
      || x % dstStep || y % dstStep) return false;
  if (x / dstStep >= units(destinationWidth, dstStep)
      || y / dstStep >= units(destinationHeight, dstStep)) return false;
  const uint32_t columns = (box.right - box.left) / srcStep;
  const uint32_t rows = (box.bottom - box.top) / srcStep;
  return columns <= units(sourceWidth, srcStep) - box.left / srcStep
      && rows <= units(sourceHeight, srcStep) - box.top / srcStep
      && columns <= units(destinationWidth, dstStep) - x / dstStep
      && rows <= units(destinationHeight, dstStep) - y / dstStep;
}

inline bool copyBlockRegion2D(uint32_t sourceWidth, uint32_t sourceHeight,
    uint32_t destinationWidth, uint32_t destinationHeight, BlockBox2D box,
    uint32_t x, uint32_t y, uint32_t blockBytes) {
  return copyBlockRegion2D(sourceWidth, sourceHeight, destinationWidth, destinationHeight,
    box, x, y, blockBytes, blockBytes);
}

// BC1–BC7 store complete 4x4 blocks, including the physical padding of a
// smaller logical mip. Explicit update boxes use aligned physical bounds.
// Reject before the backend can read source data; keep output atomic on error.
inline bool uploadBlockSpan(uint32_t width, uint32_t height, BlockBox2D box,
    uint32_t blockBytes, uint32_t rowPitch, uint64_t addressableBytes,
    uint64_t& requiredBytes) {
  if (!width || !height || (blockBytes != 8 && blockBytes != 16)
      || box.left >= box.right || box.top >= box.bottom
      || box.right > physicalBlockExtent(width) || box.bottom > physicalBlockExtent(height)
      || box.left % 4 || box.top % 4 || box.right % 4 || box.bottom % 4) return false;
  const uint32_t columns = (box.right - box.left) / 4;
  const uint32_t rows = (box.bottom - box.top) / 4;
  return uploadSpan(columns, rows, blockBytes, rowPitch, true, addressableBytes, requiredBytes);
}

}
