#pragma once
#include "umd_ddi.h"
#include "umd_shared_policy.h"
#include <d3d11.h>
#include "qcdx_escape.h"
#include <functional>
#include <memory>
#include <list>
#include <vector>

namespace dxvk::umd {
class RuntimeMemory;
struct VidmmSurface {
  RuntimeMemory* owner = nullptr;
  HANDLE resource = nullptr;
  D3DKMT_HANDLE handle = 0;
  qcdx_alloc layout = {};
  D3DKMT_HANDLE publishSource = 0;
  void* publishAddress = nullptr;
  UINT publishPitch = 0;
  D3DDDI_ALLOCATIONINFO2* pendingSource = nullptr;
  bool locked = false, publishing = false, resident = false, publishResident = false;
  // Runtime callbacks can reenter teardown after assigning an output handle.
  D3DDDICB_ALLOCATE* pendingAllocate = nullptr;
  D3DDDICB_LOCK2* pendingLock = nullptr;
};
inline bool primaryAllocation(const qcdx_alloc& a) {
  return a.kind == QCDX_ALLOC_SHAREDPRIMARY || (a.flags & QCDX_ALLOC_F_PRIMARY);
}
DXGI_FORMAT allocationFormat(const qcdx_alloc& a);

class RuntimeAllocation {
public:
  RuntimeAllocation() = default;
  RuntimeAllocation(const RuntimeAllocation&) = delete;
  RuntimeAllocation& operator=(const RuntimeAllocation&) = delete;
  ~RuntimeAllocation();
  HRESULT release();
  void completeOpen(HANDLE resource) { surface->resource = resource; }
  D3DKMT_HANDLE handle() const { return surface ? surface->handle : 0; }
  bool primary() const { return surface && primaryAllocation(surface->layout); }
  const qcdx_alloc* layout() const { return surface ? &surface->layout : nullptr; }
  SurfaceRect clip(SurfaceRect area) const {
    if (!surface) return {};
    const auto& layout = surface->layout;
    area = area.clipped(layout.width, layout.height);
    // Each NV12 chroma sample owns a 2x2 luma block. Keep ownership and
    // staging copy boundaries on that grid, including partial refreshes.
    if (layout.format == QCDX_FORMAT_NV12 && !area.empty()) {
      area.left &= ~1u;
      area.top &= ~1u;
      area.right = (area.right + 1) & ~1u;
      area.bottom = (area.bottom + 1) & ~1u;
    }
    return area;
  }
  bool canRotateWith(const RuntimeAllocation& other) const;
  void swapIdentity(RuntimeAllocation& other);
private:
  friend class RuntimeMemory;
  std::shared_ptr<VidmmSurface> surface;
};

class RuntimeMemory {
public:
  RuntimeMemory() = default;
  RuntimeMemory(const RuntimeMemory&) = delete;
  RuntimeMemory& operator=(const RuntimeMemory&) = delete;
  ~RuntimeMemory();
  using Live = std::function<bool()>;
  void initialize(HANDLE device, const D3DDDI_DEVICECALLBACKS& callbacks,
                  const DXGI_DDI_BASE_CALLBACKS* dxgi, bool gpuPublish = false, bool syncTokens = false,
                  UINT copyNodeOrdinal = 0, bool allowPublishOrdered = false);
  bool available() const { return device && !closing && (dxgi ? dxgi->pfnPresentCb != nullptr : callbacks.pfnPresentCb != nullptr); }
  bool primaryAvailable() const { return available() && callbacks.pfnSetDisplayModeCb; }
  HRESULT allocate(RuntimeAllocation& out, HANDLE resource, UINT width, UINT height,
                   DXGI_FORMAT format, bool primary = false, bool capture = false);
  HRESULT adopt(RuntimeAllocation& out, D3DKMT_HANDLE allocation, const qcdx_alloc& layout);
  HRESULT upload(RuntimeAllocation& out, const void* data, UINT pitch, SurfaceRect area = SurfaceRect::full());
  HRESULT download(RuntimeAllocation& out, void* data, UINT pitch, SurfaceTransfer region, SharedReadGuard guard);
  HRESULT transferImage(RuntimeAllocation& out, ID3D11DeviceContext* context,
                        ID3D11Texture2D* image, bool publish, SurfaceTransfer region, SharedReadGuard guard,
                        SharedReadGuard* published = nullptr);
  HRESULT setDisplayMode(RuntimeAllocation& primary, const Live& live);
  HRESULT present(RuntimeAllocation& source, const DXGI_DDI_ARG_PRESENT& args,
                  const Live& live, D3DKMT_HANDLE destination);
  HRESULT present9(RuntimeAllocation& source, const Live& live);
  HRESULT queryResidency(const D3DKMT_HANDLE* handles, UINT count,
                         D3DDDI_RESIDENCYSTATUS* status, const Live& live);
  HRESULT offer(const D3DDDICB_OFFERALLOCATIONS& request);
  HRESULT reclaim(const D3DDDICB_RECLAIMALLOCATIONS& request);
  HRESULT offer(const D3DDDICB_OFFERALLOCATIONS2& request);
  HRESULT reclaim(D3DDDICB_RECLAIMALLOCATIONS3& request);
  void cancelFenceWaits();
  HRESULT waitForAcquire(DWORD timeout = INFINITE);
  HRESULT queueAcquire(ID3D11DeviceContext* context, std::shared_ptr<void> event);
  HRESULT syncToken(HANDLE token, HANDLE acquiredEvent, const Live& live);
  HRESULT setPriority(D3DKMT_HANDLE allocation, UINT priority, const Live& live);
  HRESULT closeDeviceAllocations();
private:
  friend class RuntimeAllocation;
  HRESULT createContext(const Live& live, HANDLE& selected, D3DDDICB_CREATECONTEXT*& pending,
                        UINT node, D3DDDICB_RENDER* buffers);
  HRESULT ensureContext(const Live& live, bool acquiring = false);
  template<typename GetPixels>
  HRESULT transfer(RuntimeAllocation& out, bool publish, SurfaceTransfer region, SharedReadGuard guard, GetPixels getPixels,
                   SharedReadGuard* published = nullptr);
  HRESULT ensurePagingQueue();
  HRESULT waitPagingFence(UINT64 fenceValue);
  HRESULT ensureResident(VidmmSurface& binding, const Live& live);
  HRESULT publishGpu(RuntimeAllocation& out, ID3D11DeviceContext* context, ID3D11Texture2D* image, SurfaceRect area);
  HRESULT createPublishSource(VidmmSurface& binding, const D3D11_MAPPED_SUBRESOURCE& pixels);
  HRESULT dropPublishSource(VidmmSurface& binding);
  HRESULT release(const std::shared_ptr<VidmmSurface>& surface);
  HANDLE device = nullptr, context = nullptr, acquireContext = nullptr, copyEvent = nullptr;
  std::shared_ptr<void> cancelEvent;
  std::vector<std::shared_ptr<void>> pendingFences;
  UINT copyNode = 0;
  HANDLE copyContext = nullptr;
  D3DDDICB_CREATECONTEXT* pendingCopy = nullptr;
  D3DDDICB_RENDER copyBuffers = {};
  bool gpuPublish = false, publishOrdered = false, copying = false;
  D3DDDI_DEVICECALLBACKS callbacks = {};
  const DXGI_DDI_BASE_CALLBACKS* dxgi = nullptr;
  std::list<std::shared_ptr<VidmmSurface>> surfaces;
  D3DDDICB_CREATECONTEXT* pendingContext = nullptr;
  D3DDDICB_CREATECONTEXT* pendingAcquire = nullptr;
  D3DDDICB_CREATEPAGINGQUEUE paging = {};
  bool creatingPagingQueue = false;
  bool closing = false, tracing = false;
};
}
