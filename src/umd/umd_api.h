#pragma once

#include <d3d11.h>
#include <functional>
#include <memory>


// This header intentionally does not include DXVK's private KMT definitions:
// Windows DDI translation units use the WDK's canonical definitions instead.
namespace dxvk::umd {
struct VideoOutputBuffer;
// Stream-output translation uses the D3D11 no-rasterized-stream contract.
// This is the PRIVATE renderer minimum, not a published native DDI feature level.
inline constexpr D3D_FEATURE_LEVEL implementationFeatureLevel(D3D_FEATURE_LEVEL requested) {
  return requested < D3D_FEATURE_LEVEL_11_0 ? D3D_FEATURE_LEVEL_11_0 : requested;
}
HRESULT createDevice(const LUID& luid, D3D_FEATURE_LEVEL level, bool disableExtraThreads,
                     ID3D11Device** device, ID3D11DeviceContext** context) noexcept;
HRESULT createSharedTexture(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& desc,
                            const D3D11_SUBRESOURCE_DATA* data, ID3D11Texture2D** texture);
bool hasSharedImageMapping(ID3D11Texture2D* texture);
HRESULT getSharedImageMapping(ID3D11DeviceContext* context, ID3D11Texture2D* texture,
                              bool read, D3D11_MAPPED_SUBRESOURCE* mapping, bool wait = true) noexcept;
// Query the same Vulkan attachment limits used to build the format support flags.
HRESULT getAttachmentFormatSupport(ID3D11Device* device, DXGI_FORMAT format,
                                   UINT* support, UINT* sampleCounts);
// The context and resource must belong to the embedded backend above.
HRESULT isStagingResourceBusy(ID3D11DeviceContext* context,
                             ID3D11Resource* resource, BOOL* busy) noexcept;
HRESULT createVideoOutputBuffer(ID3D11Device* device, UINT bytes,
                                std::shared_ptr<VideoOutputBuffer>& buffer,
                                void** mappedPtr) noexcept;
bool isVideoOutputBufferBusy(ID3D11DeviceContext* context,
                             const VideoOutputBuffer& buffer) noexcept;
HRESULT waitVideoOutputBuffer(ID3D11DeviceContext* context,
                              const VideoOutputBuffer& buffer) noexcept;
HRESULT copyVideoOutputToTexture(ID3D11DeviceContext* context,
                                 ID3D11Texture2D* dstTexture, UINT dstSlice,
                                 UINT width, UINT height,
                                 VideoOutputBuffer& srcBuffer,
                                 UINT pitch, UINT chromaOffset) noexcept;
HRESULT queueRuntimeWait(ID3D11DeviceContext* context, std::function<bool()> wait) noexcept;
// A private producer must also retire on the GPU before releasing a sync token.
HRESULT flushRuntimeSubmission(ID3D11DeviceContext* context, bool waitForCompletion = false) noexcept;
}
