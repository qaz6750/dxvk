// Based on the embedded backend by sunflower2333 (Kancy Joe).
#include "umd_api.h"
#include "umd_renderer.h"
#include "../d3d11/d3d11_context_imm.h"
#include "../d3d11/d3d11_device.h"

namespace dxvk {
Logger Logger::s_instance("");
}

namespace dxvk::umd {
HRESULT createSharedTexture(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& desc,
                            const D3D11_SUBRESOURCE_DATA* data, ID3D11Texture2D** texture) {
  D3D11_TEXTURE2D_DESC1 extended = {desc.Width, desc.Height, desc.MipLevels, desc.ArraySize,
    desc.Format, desc.SampleDesc, desc.Usage, desc.BindFlags, desc.CPUAccessFlags, desc.MiscFlags,
    D3D11_TEXTURE_LAYOUT_UNDEFINED};
  ID3D11Texture2D1* result = nullptr;
  HRESULT hr = static_cast<D3D11Device*>(device)->CreateTexture2DBase(&extended, data, &result, true);
  if (hr != S_OK)
    return device->CreateTexture2D(&desc, data, texture);
  *texture = result;
  return S_OK;
}

bool hasSharedImageMapping(ID3D11Texture2D* texture) {
  auto common = GetCommonTexture(texture);
  return common->Desc()->PreferMappedTransfer && common->GetMapMode() == D3D11_COMMON_TEXTURE_MAP_MODE_DIRECT;
}

HRESULT getSharedImageMapping(ID3D11DeviceContext* context, ID3D11Texture2D* texture,
                              bool read, D3D11_MAPPED_SUBRESOURCE* mapping, bool wait) noexcept {
  try { return static_cast<D3D11ImmediateContext*>(context)->GetSharedImageMapping(texture, read, mapping, wait); }
  catch (...) { return DXGI_ERROR_DEVICE_REMOVED; }
}

HRESULT getAttachmentFormatSupport(ID3D11Device* device, DXGI_FORMAT format,
                                   UINT* support, UINT* sampleCounts) {
  return static_cast<D3D11Device*>(device)->GetFormatSupportFlags(format, support, nullptr, sampleCounts);
}

HRESULT queueRuntimeWait(ID3D11DeviceContext* context, std::function<bool()> wait) noexcept {
  try {
    static_cast<D3D11ImmediateContext*>(context)->QueueRuntimeWait(std::move(wait));
    return S_OK;
  } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    catch (...) { return DXGI_ERROR_DEVICE_REMOVED; }
}

HRESULT flushRuntimeSubmission(ID3D11DeviceContext* context, bool waitForCompletion) noexcept {
  try { return static_cast<D3D11ImmediateContext*>(context)->FlushRuntimeSubmission(waitForCompletion); }
  catch (...) { return DXGI_ERROR_DEVICE_REMOVED; }
}
HRESULT isStagingResourceBusy(ID3D11DeviceContext* context, ID3D11Resource* resource, BOOL* busy) noexcept {
  try { return static_cast<D3D11ImmediateContext*>(context)->IsStagingResourceBusy(resource, busy); }
  catch (...) { return DXGI_ERROR_DEVICE_REMOVED; }
}

struct VideoOutputBuffer {
  Rc<DxvkBuffer> buffer;
  uint64_t sequenceNumber = 0;
};

HRESULT createVideoOutputBuffer(ID3D11Device* device, UINT bytes,
                                std::shared_ptr<VideoOutputBuffer>& out,
                                void** mappedPtr) noexcept {
  out.reset();
  if (mappedPtr)
    *mappedPtr = nullptr;
  if (!device || !bytes || (bytes & 0xfffu) || !mappedPtr)
    return E_INVALIDARG;
  try {
    auto dxvkDevice = static_cast<D3D11Device*>(device)->GetDXVKDevice();
    if (!dxvkDevice)
      return E_FAIL;
    DxvkBufferCreateInfo info{};
    info.size = bytes;
    info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    info.stages = VK_PIPELINE_STAGE_TRANSFER_BIT;
    info.access = VK_ACCESS_TRANSFER_READ_BIT;
    info.dedicated = true;
    VkMemoryPropertyFlags memFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                   | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    Rc<DxvkBuffer> buf = dxvkDevice->createBuffer(info, memFlags);
    if (!buf)
      return E_OUTOFMEMORY;
    void* ptr = buf->mapPtr(0);
    if (!ptr || (uintptr_t(ptr) & 0xfffu) || (buf->memFlags() & VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
      return DXGI_ERROR_UNSUPPORTED;
    auto entry = std::make_shared<VideoOutputBuffer>();
    entry->buffer = std::move(buf);
    out = std::move(entry);
    *mappedPtr = ptr;
    return S_OK;
  } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    catch (...) { return DXGI_ERROR_DEVICE_REMOVED; }
}

bool isVideoOutputBufferBusy(ID3D11DeviceContext* context,
                             const VideoOutputBuffer& buffer) noexcept {
  if (!context || !buffer.buffer)
    return false;
  try {
    return static_cast<D3D11ImmediateContext*>(context)->IsVideoBufferBusy(
      buffer.buffer, buffer.sequenceNumber) != FALSE;
  } catch (...) { return true; }
}

HRESULT waitVideoOutputBuffer(ID3D11DeviceContext* context,
                              const VideoOutputBuffer& buffer) noexcept {
  if (!context || !buffer.buffer)
    return E_INVALIDARG;
  try {
    return static_cast<D3D11ImmediateContext*>(context)->WaitVideoBuffer(
      buffer.buffer, buffer.sequenceNumber);
  } catch (...) { return DXGI_ERROR_DEVICE_REMOVED; }
}

HRESULT copyVideoOutputToTexture(ID3D11DeviceContext* context,
                                 ID3D11Texture2D* dstTexture, UINT dstSlice,
                                 UINT width, UINT height,
                                 VideoOutputBuffer& srcBuffer,
                                 UINT pitch, UINT chromaOffset) noexcept {
  if (!context || !dstTexture || !srcBuffer.buffer)
    return E_INVALIDARG;
  try {
    uint64_t seq = 0;
    HRESULT hr = static_cast<D3D11ImmediateContext*>(context)->CopyVideoBufferToTexture(
      dstTexture, dstSlice, width, height, srcBuffer.buffer, pitch, chromaOffset, &seq);
    if (hr == S_OK)
      srcBuffer.sequenceNumber = seq;
    return hr;
  } catch (...) { return DXGI_ERROR_DEVICE_REMOVED; }
}

HRESULT createDevice(const LUID& luid, D3D_FEATURE_LEVEL level, bool disableExtraThreads,
                     ID3D11Device** device, ID3D11DeviceContext** context) noexcept {
  if (!device || !context) return E_POINTER;
  *device = nullptr;
  *context = nullptr;
  try {
    Rc<DxvkInstance> instance;
    Rc<DxvkAdapter> adapter;
    HRESULT loaded = openRenderer(luid, 0, instance, adapter);
    if (FAILED(loaded)) return loaded;
    auto renderer = adapter->createDevice(disableExtraThreads);
    level = implementationFeatureLevel(level);
    if (level > D3D11Device::GetMaxFeatureLevel(*renderer)) return DXGI_ERROR_UNSUPPORTED;
    Com<D3D11DXGIDevice> container = new D3D11DXGIDevice(nullptr, nullptr, nullptr,
      instance, adapter, renderer, level, 0);
    auto hr = container->QueryInterface(__uuidof(ID3D11Device), reinterpret_cast<void**>(device));
    if (SUCCEEDED(hr)) (*device)->GetImmediateContext(context);
    return hr;
  } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    catch (const DxvkError& e) {
      Logger::err(str::format("qcdx: ", e.message()));
      return DXGI_ERROR_UNSUPPORTED;
    } catch (...) { return E_FAIL; }
}
}
