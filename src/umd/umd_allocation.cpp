#include "umd_allocation.h"
#include "umd_api.h"
#include "umd_residency_transaction.h"
#include "umd_process_storage.h"
#include <evntrace.h>
#include <TraceLoggingProvider.h>
#include <cstring>
#include <utility>

namespace dxvk::umd {
namespace {
TRACELOGGING_DEFINE_PROVIDER(presentProvider, "Qcdx-Dxvk-Present",
    (0x21f2ca10, 0xc82d, 0x4da9, 0x9b, 0x89, 0x76, 0x2c, 0xb5, 0x64, 0xb5, 0xac));
SRWLOCK providerLock = SRWLOCK_INIT;
unsigned providerUsers = 0;

void retainProvider() {
  AcquireSRWLockExclusive(&providerLock);
  if (!providerUsers++) TraceLoggingRegister(presentProvider);
  ReleaseSRWLockExclusive(&providerLock);
}

void releaseProvider() {
  AcquireSRWLockExclusive(&providerLock);
  if (!--providerUsers) TraceLoggingUnregister(presentProvider);
  ReleaseSRWLockExclusive(&providerLock);
}

#if defined(__clang__) && (defined(_M_IX86) || defined(_M_X64) || defined(_M_ARM64) || defined(_M_ARM64EC))
using CopyBlock = unsigned char __attribute__((vector_size(32), aligned(16), may_alias));
#if (defined(_M_IX86) || defined(_M_X64)) && !defined(_M_ARM64EC)
__attribute__((target("sse4.1")))
#endif
void copyWriteCombined(void* destination, const void* source, size_t bytes) {
  auto dst = static_cast<unsigned char*>(destination);
  auto src = static_cast<const unsigned char*>(source);
  const size_t prefix = std::min(bytes, (16 - (reinterpret_cast<uintptr_t>(src) & 15)) & 15);
  std::memcpy(dst, src, prefix);
  dst += prefix;
  src += prefix;
  bytes -= prefix;
  while (bytes >= 64) {
    const auto first = __builtin_nontemporal_load(reinterpret_cast<const CopyBlock*>(src));
    const auto second = __builtin_nontemporal_load(reinterpret_cast<const CopyBlock*>(src + 32));
    std::memcpy(dst, &first, sizeof(first));
    std::memcpy(dst + 32, &second, sizeof(second));
    dst += 64;
    src += 64;
    bytes -= 64;
  }
  std::memcpy(dst, src, bytes);
}

bool isWriteCombined(const void* source, size_t bytes) {
#if (defined(_M_IX86) || defined(_M_X64)) && !defined(_M_ARM64EC)
  static const bool supported = IsProcessorFeaturePresent(PF_SSE4_1_INSTRUCTIONS_AVAILABLE);
  if (!supported) return false;
#endif
  auto address = reinterpret_cast<uintptr_t>(source);
  if (bytes > UINTPTR_MAX - address) return false;
  const auto end = address + bytes;
  while (address < end) {
    MEMORY_BASIC_INFORMATION mapping = {};
    if (!VirtualQuery(reinterpret_cast<const void*>(address), &mapping, sizeof(mapping))
        || mapping.State != MEM_COMMIT || !(mapping.Protect & PAGE_WRITECOMBINE)) return false;
    const auto base = reinterpret_cast<uintptr_t>(mapping.BaseAddress);
    if (mapping.RegionSize > UINTPTR_MAX - base) return false;
    const auto next = base + mapping.RegionSize;
    if (next <= address) return false;
    address = next;
  }
  return true;
}
#else
void copyWriteCombined(void* destination, const void* source, size_t bytes) {
  std::memcpy(destination, source, bytes);
}
bool isWriteCombined(const void*, size_t) { return false; }
#endif

void copyMappedRect(void* destination, size_t dstPitch, const void* source, size_t srcPitch,
                    uint32_t pixelSize, SurfaceRect area, bool streaming) {
  if (!streaming) {
    copySurfaceRect(destination, dstPitch, source, srcPitch, pixelSize, area);
    return;
  }
  auto dst = static_cast<unsigned char*>(destination) + size_t(area.top) * dstPitch + size_t(area.left) * pixelSize;
  auto src = static_cast<const unsigned char*>(source) + size_t(area.top) * srcPitch + size_t(area.left) * pixelSize;
  const size_t bytes = size_t(area.right - area.left) * pixelSize;
  if (srcPitch == bytes && dstPitch == bytes) {
    copyWriteCombined(dst, src, bytes * (area.bottom - area.top));
  } else {
    for (uint32_t y = 0; y < area.bottom - area.top; ++y)
      copyWriteCombined(dst + size_t(y) * dstPitch, src + size_t(y) * srcPitch, bytes);
  }
}

struct TransferTrace {
  bool enabled = TraceLoggingProviderEnabled(presentProvider, TRACE_LEVEL_INFORMATION, 1);
  uint64_t stamp() const {
    if (!enabled) return 0;
    LARGE_INTEGER value;
    QueryPerformanceCounter(&value);
    return value.QuadPart;
  }

  uint64_t start = stamp(), locked = 0, ready = 0, copied = 0, bytes = 0;
  bool streaming = false;
  HRESULT finish(D3DKMT_HANDLE allocation, bool publish, HRESULT hr) const {
    if (enabled) {
      const uint64_t end = stamp();
      TraceLoggingWrite(presentProvider, "SurfaceTransfer",
          TraceLoggingLevel(TRACE_LEVEL_INFORMATION), TraceLoggingKeyword(1),
          TraceLoggingUInt32(allocation, "Allocation"), TraceLoggingBoolean(publish, "Publish"),
          TraceLoggingUInt64(start, "StartQpc"), TraceLoggingUInt64(locked - start, "LockTicks"),
          TraceLoggingUInt64(ready ? ready - locked : 0, "ReadyTicks"),
          TraceLoggingUInt64(copied ? copied - ready : 0, "CopyTicks"),
          TraceLoggingUInt64(copied ? end - copied : 0, "UnlockTicks"),
          TraceLoggingUInt64(bytes, "Bytes"), TraceLoggingBoolean(streaming, "StreamingRead"),
          TraceLoggingHResult(hr, "Status"));
    }
    return hr;
  }
};
}

static_assert(sizeof(qcdx_alloc) == 64);
constexpr uint64_t maxSurfaceSize = 2048ull << 20;

DXGI_FORMAT allocationFormat(const qcdx_alloc& a) {
  bool srgb = a.flags & QCDX_ALLOC_F_SRGB;
  switch (a.format) {
    case QCDX_FORMAT_NV12: return srgb ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_NV12;
    case 21: return srgb ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8A8_UNORM;
    case 22: return srgb ? DXGI_FORMAT_B8G8R8X8_UNORM_SRGB : DXGI_FORMAT_B8G8R8X8_UNORM;
    case 28: return srgb ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_A8_UNORM;
    case 31: return srgb ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R10G10B10A2_UNORM;
    case 113: return srgb ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R16G16B16A16_FLOAT;
    case 32: return srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
    default: return DXGI_FORMAT_UNKNOWN;
  }
}
static UINT pixelBytes(const qcdx_alloc& a) {
  if (a.format == 28 || a.format == QCDX_FORMAT_NV12) return 1;
  return a.format == 113 ? 8u : 4u;
}
static UINT rowBytes(const qcdx_alloc& a) { return a.width * pixelBytes(a); }
static uint64_t surfaceBytes(const qcdx_alloc& a) {
  const uint64_t rows = uint64_t(a.height) + (a.format == QCDX_FORMAT_NV12 ? a.height / 2 : 0);
  return rows * a.pitch;
}
static bool unsupportedCopy(HRESULT hr) {
  return hr == E_NOTIMPL || hr == E_INVALIDARG || hr == DXGI_ERROR_UNSUPPORTED;
}
static bool validSurface(const qcdx_alloc& a) {
  const unsigned knownFlags = a.format == QCDX_FORMAT_NV12 ? QCDX_ALLOC_F_CAPTURE
    : QCDX_ALLOC_F_DIRECT | QCDX_ALLOC_F_PRIMARY | QCDX_ALLOC_F_SRGB;
  return a.magic == QCDX_ALLOC_MAGIC && !a.bo && !a.bo_offset && !(a.flags & ~knownFlags)
      && a.kind <= QCDX_ALLOC_GDI && a.width && a.height && a.width <= 16384 && a.height <= 16384
      && (!primaryAllocation(a) || !a.vidpn) && allocationFormat(a) != DXGI_FORMAT_UNKNOWN
      && (!primaryAllocation(a) || a.format != 28)
      && (a.format != QCDX_FORMAT_NV12 || (a.kind == QCDX_ALLOC_UMD && !((a.width | a.height) & 1)))
      && a.pitch >= rowBytes(a) && !(a.pitch % 4) && surfaceBytes(a) <= a.size
      && a.size <= maxSurfaceSize;
}

RuntimeAllocation::~RuntimeAllocation() { release(); }
HRESULT RuntimeAllocation::release() {
  auto binding = std::move(surface);
  return binding && binding->owner ? binding->owner->release(binding) : S_OK;
}
bool RuntimeAllocation::canRotateWith(const RuntimeAllocation& other) const {
  if (!surface || !other.surface) return !surface && !other.surface;
  const auto& a = surface->layout;
  const auto& b = other.surface->layout;
  return surface->owner && surface->owner == other.surface->owner && surface->handle &&
      other.surface->handle && !surface->locked && !other.surface->locked &&
      !surface->pendingLock && !other.surface->pendingLock && !surface->publishing && !other.surface->publishing &&
      a.width == b.width && a.height == b.height && a.format == b.format &&
      !((a.flags ^ b.flags) & QCDX_ALLOC_F_CAPTURE);
}
void RuntimeAllocation::swapIdentity(RuntimeAllocation& other) {
  if (!surface) return;
  std::swap(surface->handle, other.surface->handle);
  std::swap(surface->layout, other.surface->layout);
  std::swap(surface->resident, other.surface->resident);
  // The runtime rotates its resource-to-allocation associations at return.
}
void RuntimeMemory::initialize(HANDLE rtDevice, const D3DDDI_DEVICECALLBACKS& cb,
                               const DXGI_DDI_BASE_CALLBACKS* dxgiCallbacks, bool allowPublish, bool syncTokens,
                               UINT copyNodeOrdinal, bool allowPublishOrdered) {
  if (!tracing) {
    retainProvider();
    tracing = true;
  }
  device = rtDevice;
  dxgi = dxgiCallbacks;
  copyNode = copyNodeOrdinal;
  const bool residencyReady = cb.pfnMakeResidentCb && cb.pfnEvictCb
      && cb.pfnCreatePagingQueueCb && cb.pfnDestroyPagingQueueCb
      && cb.pfnWaitForSynchronizationObjectFromCpuCb;
  if (residencyReady) {
    callbacks.pfnCreatePagingQueueCb = cb.pfnCreatePagingQueueCb;
    callbacks.pfnDestroyPagingQueueCb = cb.pfnDestroyPagingQueueCb;
    callbacks.pfnWaitForSynchronizationObjectFromCpuCb = cb.pfnWaitForSynchronizationObjectFromCpuCb;
    callbacks.pfnMakeResidentCb = cb.pfnMakeResidentCb;
    callbacks.pfnEvictCb = cb.pfnEvictCb;
  }
  if (allowPublish) {
    callbacks.pfnRenderCb = cb.pfnRenderCb;
    callbacks.pfnSignalSynchronizationObject2Cb = cb.pfnSignalSynchronizationObject2Cb;
    gpuPublish = cb.pfnRenderCb && cb.pfnSignalSynchronizationObject2Cb && residencyReady;
    publishOrdered = gpuPublish && copyNode != 0 && allowPublishOrdered;
  }
  if (!dxgi) callbacks.pfnPresentCb = cb.pfnPresentCb;
  callbacks.pfnAllocateCb = cb.pfnAllocateCb;
  callbacks.pfnDeallocate2Cb = cb.pfnDeallocate2Cb;
  callbacks.pfnLock2Cb = cb.pfnLock2Cb;
  callbacks.pfnUnlock2Cb = cb.pfnUnlock2Cb;
  callbacks.pfnSetDisplayModeCb = cb.pfnSetDisplayModeCb;
  callbacks.pfnQueryResidencyCb = cb.pfnQueryResidencyCb;
  callbacks.pfnSetPriorityCb = cb.pfnSetPriorityCb;
  callbacks.pfnOfferAllocationsCb = cb.pfnOfferAllocationsCb;
  callbacks.pfnReclaimAllocationsCb = cb.pfnReclaimAllocationsCb;
  if (syncTokens) {
    if (HANDLE cancel = CreateEventW(nullptr, TRUE, FALSE, nullptr))
      cancelEvent.reset(cancel, CloseHandle);
    callbacks.pfnOfferAllocations2Cb = cb.pfnOfferAllocations2Cb;
    callbacks.pfnReclaimAllocations3Cb = cb.pfnReclaimAllocations3Cb;
    callbacks.pfnCreatePagingQueueCb = cb.pfnCreatePagingQueueCb;
    callbacks.pfnDestroyPagingQueueCb = cb.pfnDestroyPagingQueueCb;
    callbacks.pfnWaitForSynchronizationObjectFromCpuCb = cb.pfnWaitForSynchronizationObjectFromCpuCb;
    callbacks.pfnAcquireResourceCb = cb.pfnAcquireResourceCb;
    callbacks.pfnReleaseResourceCb = cb.pfnReleaseResourceCb;
    callbacks.pfnSignalSynchronizationObject2Cb = cb.pfnSignalSynchronizationObject2Cb;
  }
  callbacks.pfnCreateContextCb = cb.pfnCreateContextCb;
  callbacks.pfnDestroyContextCb = cb.pfnDestroyContextCb;
}
// A reentrant DestroyDevice may close the memory while a transfer is still
// collecting its timestamps. Its caller pins the device until the DDI exits.
RuntimeMemory::~RuntimeMemory() {
  if (tracing && !processTerminating) releaseProvider();
}

HRESULT RuntimeMemory::allocate(RuntimeAllocation& out, HANDLE resource, UINT width, UINT height,
                                DXGI_FORMAT format, bool primary, bool capture) {
  if (!available() || out.surface || !resource || !width || !height ||
      width > 16384 || height > 16384) return E_INVALIDARG;
  qcdx_alloc layout = {};
  layout.magic = QCDX_ALLOC_MAGIC;
  layout.kind = QCDX_ALLOC_UMD;
  layout.width = width;
  layout.height = height;
  if (capture && format != DXGI_FORMAT_NV12) return E_INVALIDARG;
  layout.flags = capture ? QCDX_ALLOC_F_CAPTURE : (primary ? QCDX_ALLOC_F_PRIMARY : 0);
  switch (format) {
    case DXGI_FORMAT_NV12:
      if (primary || ((width | height) & 1)) return E_INVALIDARG;
      layout.format = QCDX_FORMAT_NV12;
      break;
    case DXGI_FORMAT_A8_UNORM:
      if (primary) return DXGI_ERROR_UNSUPPORTED;
      layout.format = 28;
      break;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: layout.format = 113; break;
    case DXGI_FORMAT_R10G10B10A2_UNORM: layout.format = 31; break;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: layout.flags |= QCDX_ALLOC_F_SRGB; [[fallthrough]];
    case DXGI_FORMAT_B8G8R8A8_UNORM: layout.format = 21; break;
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: layout.flags |= QCDX_ALLOC_F_SRGB; [[fallthrough]];
    case DXGI_FORMAT_B8G8R8X8_UNORM: layout.format = 22; break;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: layout.flags |= QCDX_ALLOC_F_SRGB; [[fallthrough]];
    case DXGI_FORMAT_R8G8B8A8_UNORM: layout.format = 32; break;
    default: return DXGI_ERROR_UNSUPPORTED;
  }
  // Align packed color surface rows to 32 bytes so A660 2D GPU publish works
  // for arbitrary window widths (matching KMD standard allocations).
  const UINT pitchAlign = layout.format == QCDX_FORMAT_NV12 ? 3u : 31u;
  layout.pitch = (rowBytes(layout) + pitchAlign) & ~pitchAlign;
  const auto bytes = surfaceBytes(layout);
  if (bytes > maxSurfaceSize) return E_OUTOFMEMORY;
  layout.size = UINT(bytes);
  auto binding = std::make_shared<VidmmSurface>();
  surfaces.push_front(binding);
  binding->owner = this;
  binding->layout = layout;
  out.surface = binding;
  D3DDDI_ALLOCATIONINFO2 info = {};
  info.pPrivateDriverData = &layout;
  info.PrivateDriverDataSize = sizeof(layout);
  info.Flags.Primary = primary;
  D3DDDICB_ALLOCATE request = {};
  request.NumAllocations = 1;
  request.hResource = resource;
  request.pAllocationInfo2 = &info;
  binding->pendingAllocate = &request;
  HRESULT hr = callbacks.pfnAllocateCb(device, &request);
  binding->pendingAllocate = nullptr;
  if (binding->owner != this) return DXGI_ERROR_DEVICE_REMOVED;
  if (info.hAllocation) {
    binding->resource = resource;
    binding->handle = info.hAllocation;
  }
  if (hr == S_OK && binding->handle) return S_OK;
  out.release();
  return FAILED(hr) ? hr : E_FAIL;
}
HRESULT RuntimeMemory::adopt(RuntimeAllocation& out, D3DKMT_HANDLE allocation, const qcdx_alloc& layout) {
  if (!available() || out.surface || !allocation || !validSurface(layout)) return E_INVALIDARG;
  auto binding = std::make_shared<VidmmSurface>();
  surfaces.push_front(binding);
  binding->owner = this;
  binding->layout = layout;
  binding->handle = allocation;
  out.surface = std::move(binding);
  return S_OK;
}
HRESULT RuntimeMemory::release(const std::shared_ptr<VidmmSurface>& binding) {
  if (binding->owner != this) return S_OK;
  if (auto request = std::exchange(binding->pendingAllocate, nullptr)) {
    if (request->pAllocationInfo2->hAllocation) {
      binding->handle = request->pAllocationInfo2->hAllocation;
      binding->resource = request->hResource;
    }
  }
  if (auto request = std::exchange(binding->pendingLock, nullptr))
    binding->locked = request->pData != nullptr;
  HRESULT hr = S_OK;
  if (std::exchange(binding->locked, false)) {
    D3DDDICB_UNLOCK2 unlock = {};
    unlock.hAllocation = binding->handle;
    hr = callbacks.pfnUnlock2Cb(device, &unlock);
    if (binding->owner != this) return hr;
  }
  const HRESULT sourceResult = dropPublishSource(*binding);
  if (binding->owner != this) return sourceResult;
  if (FAILED(sourceResult)) hr = sourceResult;
  const bool wasResident = std::exchange(binding->resident, false);
  if (wasResident && binding->handle && device && callbacks.pfnEvictCb) {
    D3DDDICB_EVICT evict = {};
    evict.NumAllocations = 1;
    evict.AllocationList = &binding->handle;
    const HRESULT evictHr = callbacks.pfnEvictCb(device, &evict);
    if (binding->owner != this) return evictHr;
    if (FAILED(evictHr)) hr = evictHr;
  }
  binding->owner = nullptr;
  binding->handle = 0;
  auto resource = std::exchange(binding->resource, nullptr);
  surfaces.remove(binding);
  if (resource && device) {
    D3DDDICB_DEALLOCATE2 destroy = {};
    destroy.hResource = resource;
    // VidMM owns the backing pages and tracks outstanding presents. Ordinary
    // surface release can return while VidMM retires its last reference.
    destroy.Flags.SynchronousDestroy = closing || FAILED(hr);
    HRESULT result = callbacks.pfnDeallocate2Cb(device, &destroy);
    if (FAILED(result)) return result;
  }
  return hr;
}
template<typename GetPixels>
HRESULT RuntimeMemory::transfer(RuntimeAllocation& out, bool publish, SurfaceTransfer region,
                                SharedReadGuard guard, GetPixels getPixels, SharedReadGuard* published) {
  auto binding = out.surface;
  if (!available() || !binding || binding->owner != this || !binding->handle) return E_INVALIDARG;
  if (binding->locked || binding->pendingLock) return DXGI_ERROR_WAS_STILL_DRAWING;
  region.bounds = out.clip(region.bounds);
  if (region.keep.contains(region.bounds)) return S_OK;
  const HRESULT ready = waitForAcquire();
  if (ready != S_OK) return ready;
  D3DDDICB_LOCK2 map = {};
  map.hAllocation = binding->handle;
  binding->pendingLock = &map;
  TransferTrace trace;
  HRESULT hr = callbacks.pfnLock2Cb(device, &map);
  trace.locked = trace.stamp();
  binding->pendingLock = nullptr;
  if (binding->owner != this) return trace.finish(map.hAllocation, publish, DXGI_ERROR_DEVICE_REMOVED);
  if (FAILED(hr)) return trace.finish(map.hAllocation, publish, hr);
  binding->locked = true;
  // Lock2 may reenter the DDI. Synchronize the renderable image only once
  // the runtime has returned and consume its pixels before calling Unlock2.
  D3D11_MAPPED_SUBRESOURCE pixels = {};
  if (published) {
    // The mapped image includes writes queued by Lock2. Snapshot their full
    // extent before synchronizing, and retry only writes made after this point.
    published->serial = published->state->writeSerial;
    region.bounds = out.clip(published->state->damage);
  }
  hr = (map.pData && hr == S_OK) ? getPixels(pixels) : E_FAIL;
  trace.ready = trace.stamp();
  // Lock2 and the mapping callback can acquire another token. Release
  // the VidMm lock before retrying a transfer that would have to wait.
  if (hr == S_OK) hr = waitForAcquire(0);
  if (binding->owner != this) return trace.finish(map.hAllocation, publish, DXGI_ERROR_DEVICE_REMOVED);
  if (hr == S_OK && (!guard.current() || (published && !published->current())))
    hr = DXGI_ERROR_WAS_STILL_DRAWING;
  if (hr == S_OK && (!pixels.pData || pixels.RowPitch < rowBytes(binding->layout)))
    hr = E_INVALIDARG;
  if (hr == S_OK) {
    const auto& layout = binding->layout;
    const size_t rows = layout.height + (layout.format == QCDX_FORMAT_NV12 ? layout.height / 2 : 0);
    const void* source = publish ? pixels.pData : map.pData;
    const uint64_t sourceBytes = uint64_t(rows) * (publish ? pixels.RowPitch : layout.pitch);
    const uint64_t copyBytes = uint64_t(region.bounds.right - region.bounds.left)
                            * (region.bounds.bottom - region.bounds.top) * pixelBytes(layout);
    trace.streaming = !region.bounds.empty() && copyBytes >= 65536 && sourceBytes <= SIZE_MAX
                   && isWriteCombined(source, size_t(sourceBytes));
    if (trace.streaming) MemoryBarrier();
    region.forEach([&](SurfaceRect area) {
      if (trace.enabled)
        trace.bytes += uint64_t(area.right - area.left) * (area.bottom - area.top) * pixelBytes(layout);
      if (publish)
        copyMappedRect(map.pData, layout.pitch, pixels.pData, pixels.RowPitch, pixelBytes(layout), area, trace.streaming);
      else
        copyMappedRect(pixels.pData, pixels.RowPitch, map.pData, layout.pitch, pixelBytes(layout), area, trace.streaming);
      if (layout.format == QCDX_FORMAT_NV12) {
        const SurfaceRect chroma{area.left, area.top / 2, area.right, area.bottom / 2};
        auto sharedUv = static_cast<uint8_t*>(map.pData) + size_t(layout.pitch) * layout.height;
        auto imageUv = static_cast<uint8_t*>(pixels.pData) + size_t(pixels.RowPitch) * layout.height;
        if (publish) copyMappedRect(sharedUv, layout.pitch, imageUv, pixels.RowPitch, 1, chroma, trace.streaming);
        else copyMappedRect(imageUv, pixels.RowPitch, sharedUv, layout.pitch, 1, chroma, trace.streaming);
        if (trace.enabled) trace.bytes += uint64_t(chroma.right - chroma.left) * (chroma.bottom - chroma.top);
      }
    });
    if (trace.streaming) MemoryBarrier();
  }
  trace.copied = trace.stamp();
  D3DDDICB_UNLOCK2 unlock = {};
  unlock.hAllocation = binding->handle;
  binding->locked = false;
  auto result = callbacks.pfnUnlock2Cb(device, &unlock);
  if (binding->owner != this) hr = DXGI_ERROR_DEVICE_REMOVED;
  else if (FAILED(result)) hr = result;
  return trace.finish(map.hAllocation, publish, hr);
}
HRESULT RuntimeMemory::upload(RuntimeAllocation& out, const void* data, UINT pitch, SurfaceRect area) {
  if (!data || !out.surface || pitch < rowBytes(out.surface->layout)) return E_INVALIDARG;
  return transfer(out, true, {area, {}}, {}, [&](D3D11_MAPPED_SUBRESOURCE& pixels) {
    pixels = {const_cast<void*>(data), pitch, 0};
    return S_OK;
  });
}
HRESULT RuntimeMemory::download(RuntimeAllocation& out, void* data, UINT pitch, SurfaceTransfer region, SharedReadGuard guard) {
  if (!data || !out.surface || pitch < rowBytes(out.surface->layout)) return E_INVALIDARG;
  return transfer(out, false, region, guard, [&](D3D11_MAPPED_SUBRESOURCE& pixels) {
    pixels = {data, pitch, 0};
    return S_OK;
  });
}
HRESULT RuntimeMemory::ensurePagingQueue() {
  if (!available() || !callbacks.pfnCreatePagingQueueCb || !callbacks.pfnDestroyPagingQueueCb
      || !callbacks.pfnWaitForSynchronizationObjectFromCpuCb)
    return DXGI_ERROR_UNSUPPORTED;
  if (creatingPagingQueue) return DXGI_ERROR_WAS_STILL_DRAWING;
  if (!paging.hPagingQueue) {
    creatingPagingQueue = true;
    auto hr = callbacks.pfnCreatePagingQueueCb(device, &paging);
    creatingPagingQueue = false;
    if (closing) return DXGI_ERROR_DEVICE_REMOVED;
    if (hr != S_OK || !paging.hPagingQueue || !paging.hSyncObject) {
      if (paging.hPagingQueue) {
        D3DDDI_DESTROYPAGINGQUEUE destroy = {paging.hPagingQueue};
        paging = {};
        callbacks.pfnDestroyPagingQueueCb(device, &destroy);
      }
      return FAILED(hr) ? hr : E_FAIL;
    }
  }
  return S_OK;
}

HRESULT RuntimeMemory::waitPagingFence(UINT64 fenceValue) {
  if (!fenceValue) return S_OK;
  D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU wait = {};
  const auto sync = paging.hSyncObject;
  wait.ObjectCount = 1;
  wait.ObjectHandleArray = &sync;
  wait.FenceValueArray = &fenceValue;
  return callbacks.pfnWaitForSynchronizationObjectFromCpuCb(device, &wait);
}

HRESULT RuntimeMemory::dropPublishSource(VidmmSurface& binding) {
  if (auto pending = std::exchange(binding.pendingSource, nullptr))
    binding.publishSource = pending->hAllocation;
  auto handle = std::exchange(binding.publishSource, 0);
  const bool resident = std::exchange(binding.publishResident, false);
  binding.publishAddress = nullptr;
  binding.publishPitch = 0;
  if (!handle) return S_OK;
  HRESULT evictHr = S_OK;
  if (resident && callbacks.pfnEvictCb) {
    D3DDDICB_EVICT evict = {};
    evict.NumAllocations = 1;
    evict.AllocationList = &handle;
    evictHr = callbacks.pfnEvictCb(device, &evict);
    if (binding.owner != this) return evictHr;
  }
  D3DDDICB_DEALLOCATE2 drop = {};
  drop.NumAllocations = 1;
  drop.HandleList = &handle;
  drop.Flags.SynchronousDestroy = TRUE;
  const HRESULT hr = callbacks.pfnDeallocate2Cb(device, &drop);
  return FAILED(hr) ? hr : evictHr;
}

HRESULT RuntimeMemory::createPublishSource(VidmmSurface& binding, const D3D11_MAPPED_SUBRESOURCE& pixels) {
  auto hr = dropPublishSource(binding);
  if (binding.owner != this) return DXGI_ERROR_DEVICE_REMOVED;
  if (FAILED(hr)) return hr;
  qcdx_alloc src = {};
  src.magic = QCDX_ALLOC_MAGIC;
  src.kind = QCDX_ALLOC_UMD;
  src.flags = QCDX_ALLOC_F_PUBLISH_SOURCE;
  src.width = binding.layout.width;
  src.height = binding.layout.height;
  src.format = binding.layout.format;
  src.pitch = pixels.RowPitch;
  src.size = pixels.RowPitch * src.height;
  const auto address = uint64_t(reinterpret_cast<uintptr_t>(pixels.pData));
  src.reserved[0] = static_cast<UINT>(address);
  src.reserved[1] = static_cast<UINT>(address >> 32);
  D3DDDI_ALLOCATIONINFO2 info = {};
  info.pSystemMem = pixels.pData;
  info.pPrivateDriverData = &src;
  info.PrivateDriverDataSize = sizeof(src);
  D3DDDICB_ALLOCATE create = {};
  create.NumAllocations = 1;
  create.pAllocationInfo2 = &info;
  binding.pendingSource = &info;
  hr = callbacks.pfnAllocateCb(device, &create);
  binding.pendingSource = nullptr;
  if (binding.owner != this) return DXGI_ERROR_DEVICE_REMOVED;
  binding.publishSource = info.hAllocation;
  if (hr == S_OK && info.hAllocation && callbacks.pfnMakeResidentCb) {
    hr = ensurePagingQueue();
    if (binding.owner != this) return DXGI_ERROR_DEVICE_REMOVED;
    if (hr == S_OK) {
      D3DDDI_MAKERESIDENT resident = {};
      resident.hPagingQueue = paging.hPagingQueue;
      resident.NumAllocations = 1;
      resident.AllocationList = &binding.publishSource;
      resident.Flags.CantTrimFurther = TRUE;
      hr = callbacks.pfnMakeResidentCb(device, &resident);
      if (binding.owner != this) return DXGI_ERROR_DEVICE_REMOVED;
      if (hr == S_OK || hr == E_PENDING) {
        binding.publishResident = true;
        hr = waitPagingFence(resident.PagingFenceValue);
        if (binding.owner != this) return DXGI_ERROR_DEVICE_REMOVED;
      }
    }
  }
  if (hr != S_OK || !info.hAllocation) {
    const HRESULT dropped = dropPublishSource(binding);
    if (binding.owner != this) return DXGI_ERROR_DEVICE_REMOVED;
    if (FAILED(dropped)) return dropped;
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG)
      return hr;
    return S_FALSE;
  }
  binding.publishAddress = pixels.pData;
  binding.publishPitch = pixels.RowPitch;
  return S_OK;
}

HRESULT RuntimeMemory::publishGpu(RuntimeAllocation& out, ID3D11DeviceContext* ctx,
                                  ID3D11Texture2D* image, SurfaceRect area) {
  auto binding = out.surface;
  const auto layout = binding->layout;
  if (area.empty()) return S_OK;
  const HRESULT ready = waitForAcquire();
  if (ready != S_OK) return ready;
  if ((layout.pitch & 31) || binding->locked || binding->pendingLock) return S_FALSE;
  struct CopyScope {
    bool& deviceBusy;
    VidmmSurface& surface;
    ~CopyScope() { deviceBusy = false; surface.publishing = false; }
  } scope{copying, *binding};
  copying = binding->publishing = true;
  const auto destination = binding->handle;
  const auto live = [&] { return available() && binding->owner == this && binding->handle == destination; };
  HRESULT hr = copyNode ? createContext(live, copyContext, pendingCopy, copyNode, &copyBuffers) : ensureContext(live);
  if (!live()) return DXGI_ERROR_DEVICE_REMOVED;
  if (hr != S_OK) return unsupportedCopy(hr) ? S_FALSE : hr;
  if (!copyBuffers.pNewCommandBuffer || copyBuffers.NewCommandBufferSize < sizeof(qcdx_region_command) ||
      !copyBuffers.pNewAllocationList || copyBuffers.NewAllocationListSize < 2)
    return S_FALSE;
  if (!copyEvent) copyEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!copyEvent) return S_FALSE;

  D3D11_MAPPED_SUBRESOURCE pixels = {};
  const bool fastOrdered = publishOrdered && binding->publishSource != 0;
  hr = getSharedImageMapping(ctx, image, true, &pixels, !fastOrdered);
  if (!live()) return DXGI_ERROR_DEVICE_REMOVED;
  if (hr != S_OK) return hr;
  if (fastOrdered && (binding->publishAddress != pixels.pData || binding->publishPitch != pixels.RowPitch)) {
    hr = getSharedImageMapping(ctx, image, true, &pixels, true);
    if (!live()) return DXGI_ERROR_DEVICE_REMOVED;
    if (hr != S_OK) return hr;
  }
  const auto address = uint64_t(reinterpret_cast<uintptr_t>(pixels.pData));
  const auto bytes = uint64_t(pixels.RowPitch) * layout.height;
  const bool alternateRows = ((pixels.RowPitch | layout.pitch) & 63) != 0;
  const UINT maxPitch = 0x7fff * (alternateRows ? 32u : 64u);
  if (!address || (address & 4095) || (pixels.RowPitch & 31) || (alternateRows && layout.width + 8 > 0x4000) ||
      std::max(pixels.RowPitch, layout.pitch) > maxPitch || pixels.RowPitch < rowBytes(layout) ||
      bytes > maxSurfaceSize) return S_FALSE;

  if (!binding->publishSource || binding->publishAddress != pixels.pData || binding->publishPitch != pixels.RowPitch) {
    hr = createPublishSource(*binding, pixels);
    if (!live()) return DXGI_ERROR_DEVICE_REMOVED;
    if (hr != S_OK) return hr;
    // AllocateCb may have run new draws. Drain them before the first copy
    // from this alias and leave a changed mapping for the CPU path.
    hr = getSharedImageMapping(ctx, image, true, &pixels);
    if (!live()) return DXGI_ERROR_DEVICE_REMOVED;
    if (hr != S_OK) return hr;
    if (binding->publishAddress != pixels.pData || binding->publishPitch != pixels.RowPitch) return S_FALSE;
  }
  hr = waitForAcquire();
  if (hr != S_OK) return hr;
  struct DestinationResidency {
    RuntimeMemory* memory = nullptr;
    D3DKMT_HANDLE allocation = 0;
    DestinationResidency() = default;
    DestinationResidency(const DestinationResidency&) = delete;
    DestinationResidency& operator=(const DestinationResidency&) = delete;
    ~DestinationResidency() {
      if (memory && allocation && memory->available() && memory->callbacks.pfnEvictCb) {
        D3DDDICB_EVICT evict = {};
        evict.NumAllocations = 1;
        evict.AllocationList = &allocation;
        memory->callbacks.pfnEvictCb(memory->device, &evict);
      }
    }
  } destinationResidency;
  if (callbacks.pfnMakeResidentCb) {
    hr = ensurePagingQueue();
    if (!live()) return DXGI_ERROR_DEVICE_REMOVED;
    if (hr != S_OK) return S_FALSE;
    D3DDDI_MAKERESIDENT resident = {};
    resident.hPagingQueue = paging.hPagingQueue;
    resident.NumAllocations = 1;
    resident.AllocationList = &destination;
    resident.Flags.CantTrimFurther = TRUE;
    hr = callbacks.pfnMakeResidentCb(device, &resident);
    if (hr == S_OK || hr == E_PENDING) {
      destinationResidency.memory = this;
      destinationResidency.allocation = destination;
    }
    if (!live()) return DXGI_ERROR_DEVICE_REMOVED;
    if (hr == S_OK || hr == E_PENDING) {
      hr = waitPagingFence(resident.PagingFenceValue);
      if (!live()) return DXGI_ERROR_DEVICE_REMOVED;
    }
    if (hr != S_OK) {
      if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG)
        return hr;
      return S_FALSE;
    }
  }
  qcdx_region_command command = {};
  command.header.magic = QCDX_ESC_MAGIC;
  command.header.operation = QCDX_RENDER_COPY_REGION;
  command.region = {area.left, area.top, area.left, area.top, area.right - area.left, area.bottom - area.top};
  std::memcpy(copyBuffers.pNewCommandBuffer, &command, sizeof(command));
  auto list = copyBuffers.pNewAllocationList;
  list[0] = {};
  list[0].hAllocation = binding->publishSource;
  list[1] = {};
  list[1].hAllocation = destination;
  list[1].WriteOperation = TRUE;
  D3DDDICB_RENDER render = {};
  render.hContext = copyNode ? copyContext : context;
  render.NumAllocations = 2;
  render.CommandLength = sizeof(command);
  hr = callbacks.pfnRenderCb(device, &render);
  if (!available()) return DXGI_ERROR_DEVICE_REMOVED;
  copyBuffers = render;
  if (!live()) return DXGI_ERROR_DEVICE_REMOVED;
  if (unsupportedCopy(hr)) {
    gpuPublish = publishOrdered = false;
    const HRESULT retired = dropPublishSource(*binding);
    if (!live() || FAILED(retired)) return DXGI_ERROR_DEVICE_REMOVED;
    return S_FALSE;
  }
  if (hr != S_OK) return FAILED(hr) ? hr : E_FAIL;

  D3DDDICB_SIGNALSYNCHRONIZATIONOBJECT2 signal = {};
  signal.hContext = render.hContext;
  signal.Flags.EnqueueCpuEvent = TRUE;
  signal.CpuEventHandle = copyEvent;
  hr = callbacks.pfnSignalSynchronizationObject2Cb(device, &signal);
  if (!live()) return DXGI_ERROR_DEVICE_REMOVED;
  if (hr == S_OK && WaitForSingleObject(copyEvent, 5000) == WAIT_OBJECT_0) return S_OK;
  // The copy was accepted. Retire its source synchronously before the
  // producer can reuse it, including when the runtime rejects the signal.
  gpuPublish = publishOrdered = false;
  const HRESULT retired = dropPublishSource(*binding);
  if (!live() || FAILED(retired)) return DXGI_ERROR_DEVICE_REMOVED;
  if (unsupportedCopy(hr)) return S_OK;
  return FAILED(hr) ? hr : DXGI_ERROR_DEVICE_HUNG;
}

HRESULT RuntimeMemory::transferImage(RuntimeAllocation& out, ID3D11DeviceContext* context,
                                    ID3D11Texture2D* image, bool publish, SurfaceTransfer region,
                                    SharedReadGuard guard, SharedReadGuard* published) {
  if (publish) {
    const auto allocation = out.handle();
    if (!available() || !allocation) return DXGI_ERROR_DEVICE_REMOVED;
    // Submit the producer's draws before taking the compositor's allocation
    // lock. Lock2 can call back into the DDI, so map the image after it returns.
    const HRESULT hr = flushRuntimeSubmission(context);
    if (!available() || !out.handle()) return DXGI_ERROR_DEVICE_REMOVED;
    if (hr != S_OK) return hr;
    if (out.handle() != allocation) return DXGI_ERROR_WAS_STILL_DRAWING;
    if (gpuPublish && !copying
        && (out.surface->layout.format == 21 || out.surface->layout.format == 22
            || out.surface->layout.format == 32)
        && region.keep.empty()) {
      const HRESULT copied = publishGpu(out, context, image, out.clip(region.bounds));
      if (copied != S_FALSE) return copied;
    }
  }
  return transfer(out, publish, region, guard, [&](D3D11_MAPPED_SUBRESOURCE& pixels) {
    return getSharedImageMapping(context, image, publish, &pixels);
  }, published);
}
HRESULT RuntimeMemory::setDisplayMode(RuntimeAllocation& out, const Live& live) {
  if (!available() || !live()) return DXGI_ERROR_DEVICE_REMOVED;
  if (!out.primary() || !out.handle()) return E_INVALIDARG;
  D3DDDICB_SETDISPLAYMODE mode = {};
  mode.hPrimaryAllocation = out.handle();
  return callbacks.pfnSetDisplayModeCb(device, &mode);
}
HRESULT RuntimeMemory::ensureContext(const Live& live, bool acquiring) {
  return acquiring ? createContext(live, acquireContext, pendingAcquire, 0, nullptr)
                   : createContext(live, context, pendingContext, 0, copyNode ? nullptr : &copyBuffers);
}
HRESULT RuntimeMemory::createContext(const Live& live, HANDLE& selected, D3DDDICB_CREATECONTEXT*& pending,
                                     UINT node, D3DDDICB_RENDER* buffers) {
  if (!available() || !live()) return DXGI_ERROR_DEVICE_REMOVED;
  if (!selected) {
    if (!callbacks.pfnCreateContextCb || !callbacks.pfnDestroyContextCb) return DXGI_ERROR_UNSUPPORTED;
    if (pending) return DXGI_ERROR_WAS_STILL_DRAWING;
    D3DDDICB_CREATECONTEXT create = {};
    create.NodeOrdinal = node;
    create.EngineAffinity = 1;
    pending = &create;
    auto hr = callbacks.pfnCreateContextCb(device, &create);
    pending = nullptr;
    if (!available()) return DXGI_ERROR_DEVICE_REMOVED;
    if (hr != S_OK || !create.hContext) return FAILED(hr) ? hr : E_FAIL;
    selected = create.hContext;
    if (buffers) {
      buffers->pNewCommandBuffer = create.pCommandBuffer;
      buffers->NewCommandBufferSize = create.CommandBufferSize;
      buffers->pNewAllocationList = create.pAllocationList;
      buffers->NewAllocationListSize = create.AllocationListSize;
    }
    if (!live()) return DXGI_ERROR_DEVICE_REMOVED;
  }
  return S_OK;
}
HRESULT RuntimeMemory::ensureResident(VidmmSurface& binding, const Live& live) {
  if (!available() || !live()) return DXGI_ERROR_DEVICE_REMOVED;
  if (binding.resident || !binding.handle || !callbacks.pfnMakeResidentCb) return S_OK;
  HRESULT hr = ensurePagingQueue();
  if (binding.owner != this || !live()) return DXGI_ERROR_DEVICE_REMOVED;
  if (hr != S_OK) return hr;
  D3DDDI_MAKERESIDENT resident = {};
  resident.hPagingQueue = paging.hPagingQueue;
  resident.NumAllocations = 1;
  resident.AllocationList = &binding.handle;
  resident.Flags.CantTrimFurther = TRUE;
  hr = callbacks.pfnMakeResidentCb(device, &resident);
  if (binding.owner != this || !live()) return DXGI_ERROR_DEVICE_REMOVED;
  if (hr == S_OK || hr == E_PENDING) {
    binding.resident = true;
    hr = waitPagingFence(resident.PagingFenceValue);
    if (binding.owner != this || !live()) return DXGI_ERROR_DEVICE_REMOVED;
  }
  return hr;
}
HRESULT RuntimeMemory::present9(RuntimeAllocation& source, const Live& live) {
  HRESULT hr = ensureContext(live);
  if (FAILED(hr)) return hr;
  if (!source.surface) return E_INVALIDARG;
  hr = ensureResident(*source.surface, live);
  if (FAILED(hr)) return hr;
  D3DDDICB_PRESENT request = {};
  request.hSrcAllocation = source.handle();
  request.hContext = context;
  return callbacks.pfnPresentCb(device, &request);
}
HRESULT RuntimeMemory::present(RuntimeAllocation& source, const DXGI_DDI_ARG_PRESENT& args,
                              const Live& live, D3DKMT_HANDLE destination) {
  HRESULT hr = ensureContext(live);
  if (FAILED(hr)) return hr;
  hr = waitForAcquire();
  if (hr != S_OK) return hr;
  if (!source.surface) return E_INVALIDARG;
  hr = ensureResident(*source.surface, live);
  if (FAILED(hr)) return hr;
  DXGIDDICB_PRESENT present = {};
  present.hSrcAllocation = source.handle();
  present.hDstAllocation = destination;
  present.hContext = context;
  present.pDXGIContext = args.pDXGIContext;
  return dxgi->pfnPresentCb(device, &present);
}
HRESULT RuntimeMemory::queryResidency(const D3DKMT_HANDLE* handles, UINT count,
                                      D3DDDI_RESIDENCYSTATUS* output, const Live& live) {
  if (!available() || !callbacks.pfnQueryResidencyCb) return DXGI_ERROR_UNSUPPORTED;
  return residencyTransaction(handles, count, output, [&](auto ids, auto status, UINT size) {
    D3DDDICB_QUERYRESIDENCY request = {};
    request.HandleList = ids;
    request.NumAllocations = size;
    request.pResidencyStatus = status;
    return callbacks.pfnQueryResidencyCb(device, &request);
  }, live, [](auto value) {
    return value == D3DDDI_RESIDENCYSTATUS_RESIDENTINGPUMEMORY ||
           value == D3DDDI_RESIDENCYSTATUS_RESIDENTINSHAREDMEMORY ||
           value == D3DDDI_RESIDENCYSTATUS_NOTRESIDENT;
  }, HRESULT(E_INVALIDARG), HRESULT(DXGI_ERROR_UNSUPPORTED), HRESULT(E_FAIL), HRESULT(DXGI_ERROR_DEVICE_REMOVED));
}
HRESULT RuntimeMemory::offer(const D3DDDICB_OFFERALLOCATIONS& request) {
  if (!available() || !callbacks.pfnOfferAllocationsCb) return DXGI_ERROR_UNSUPPORTED;
  return callbacks.pfnOfferAllocationsCb(device, &request);
}
HRESULT RuntimeMemory::reclaim(const D3DDDICB_RECLAIMALLOCATIONS& request) {
  if (!available() || !callbacks.pfnReclaimAllocationsCb) return DXGI_ERROR_UNSUPPORTED;
  return callbacks.pfnReclaimAllocationsCb(device, &request);
}
HRESULT RuntimeMemory::offer(const D3DDDICB_OFFERALLOCATIONS2& request) {
  if (!available() || !callbacks.pfnOfferAllocations2Cb) return DXGI_ERROR_UNSUPPORTED;
  return callbacks.pfnOfferAllocations2Cb(device, &request);
}
HRESULT RuntimeMemory::reclaim(D3DDDICB_RECLAIMALLOCATIONS3& request) {
  if (!available() || !callbacks.pfnReclaimAllocations3Cb)
    return DXGI_ERROR_UNSUPPORTED;
  HRESULT hr = ensurePagingQueue();
  if (hr != S_OK) return hr;
  request.PagingQueue = paging.hPagingQueue;
  hr = callbacks.pfnReclaimAllocations3Cb(device, &request);
  if (closing) return DXGI_ERROR_DEVICE_REMOVED;
  if (hr != S_OK && hr != E_PENDING) return hr;
  if (!request.PagingFenceValue) return hr == S_OK ? S_OK : E_FAIL;
  return waitPagingFence(request.PagingFenceValue);
}

static HRESULT waitForFenceEvents(HANDLE ready, HANDLE cancel, DWORD timeout) {
  const HANDLE handles[] = {ready, cancel};
  const DWORD result = WaitForMultipleObjects(2, handles, FALSE, timeout);
  if (result == WAIT_OBJECT_0) return S_OK;
  if (result == WAIT_TIMEOUT) return DXGI_ERROR_WAS_STILL_DRAWING;
  return result == WAIT_FAILED ? HRESULT_FROM_WIN32(GetLastError()) : DXGI_ERROR_DEVICE_REMOVED;
}

void RuntimeMemory::cancelFenceWaits() {
  if (cancelEvent) SetEvent(cancelEvent.get());
}

HRESULT RuntimeMemory::waitForAcquire(DWORD timeout) {
  HRESULT hr = S_OK;
  auto first = pendingFences.begin();
  while (first != pendingFences.end()) {
    hr = waitForFenceEvents(first->get(), cancelEvent.get(), timeout);
    if (hr != S_OK) break;
    ++first;
  }
  pendingFences.erase(pendingFences.begin(), first);
  return hr;
}

HRESULT RuntimeMemory::queueAcquire(ID3D11DeviceContext* ctx, std::shared_ptr<void> event) {
  if (!cancelEvent) return E_OUTOFMEMORY;
  // Runtime callbacks may reenter before the outer acquire returns.
  const HRESULT previous = waitForAcquire(0);
  if (previous != S_OK && previous != DXGI_ERROR_WAS_STILL_DRAWING) return previous;
  const HRESULT ready = waitForFenceEvents(event.get(), cancelEvent.get(), 0);
  if (ready != DXGI_ERROR_WAS_STILL_DRAWING) return ready;
  pendingFences.push_back(event);
  return queueRuntimeWait(ctx, [event = std::move(event), cancel = cancelEvent] {
    return waitForFenceEvents(event.get(), cancel.get(), INFINITE) == S_OK;
  });
}

HRESULT RuntimeMemory::syncToken(HANDLE token, HANDLE acquiredEvent, const Live& live) {
  auto callback = acquiredEvent ? callbacks.pfnAcquireResourceCb : callbacks.pfnReleaseResourceCb;
  if (!token || !callback || (acquiredEvent && !callbacks.pfnSignalSynchronizationObject2Cb)) return E_INVALIDARG;
  // Queuing an acquire on the producer context could block a later publish
  // and release behind its own wait. Use a separate context for acquires.
  HRESULT hr = ensureContext(live, acquiredEvent != nullptr);
  if (hr != S_OK) return hr;
  const HANDLE queue = acquiredEvent ? acquireContext : context;
  const D3DDDICB_SYNCTOKEN request = {token, 1, &queue};
  hr = callback(device, &request);
  if (!live()) return DXGI_ERROR_DEVICE_REMOVED;
  if (hr != S_OK || !acquiredEvent) return hr;
  /* Turnip renders into a private image. Its next import may read VidMM
     from the CPU, so it also needs to observe GPU completion. Signal after acquire on that same context. */
  D3DDDICB_SIGNALSYNCHRONIZATIONOBJECT2 signal = {};
  signal.hContext = queue;
  signal.Flags.EnqueueCpuEvent = TRUE;
  signal.CpuEventHandle = acquiredEvent;
  return callbacks.pfnSignalSynchronizationObject2Cb(device, &signal);
}
HRESULT RuntimeMemory::setPriority(D3DKMT_HANDLE handle, UINT priority, const Live& live) {
  if (!available() || !live()) return DXGI_ERROR_DEVICE_REMOVED;
  if (!callbacks.pfnSetPriorityCb) return DXGI_ERROR_UNSUPPORTED;
  D3DDDICB_SETPRIORITY request = {};
  request.HandleList = &handle;
  request.NumAllocations = 1;
  request.pPriorities = &priority;
  return callbacks.pfnSetPriorityCb(device, &request);
}
HRESULT RuntimeMemory::closeDeviceAllocations() {
  closing = true;
  HRESULT result = S_OK;
  while (!surfaces.empty()) {
    auto binding = surfaces.front();
    auto hr = release(binding);
    if (FAILED(hr)) result = hr;
  }
  if (auto request = std::exchange(pendingContext, nullptr))
    context = request->hContext;
  if (auto request = std::exchange(pendingAcquire, nullptr))
    acquireContext = request->hContext;
  if (auto request = std::exchange(pendingCopy, nullptr))
    copyContext = request->hContext;
  for (auto queue : {std::exchange(context, nullptr), std::exchange(acquireContext, nullptr), std::exchange(copyContext, nullptr)}) {
    if (queue) {
      D3DDDICB_DESTROYCONTEXT destroy = {};
      destroy.hContext = queue;
      auto hr = callbacks.pfnDestroyContextCb(device, &destroy);
      if (FAILED(hr)) result = hr;
    }
  }
  if (copyEvent) CloseHandle(std::exchange(copyEvent, nullptr));
  if (paging.hPagingQueue) {
    D3DDDI_DESTROYPAGINGQUEUE destroy = {paging.hPagingQueue};
    paging = {};
    auto hr = callbacks.pfnDestroyPagingQueueCb(device, &destroy);
    if (FAILED(hr)) result = hr;
  }
  device = nullptr;
  return result;
}
}
