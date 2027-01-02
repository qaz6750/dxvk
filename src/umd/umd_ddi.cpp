#include "umd_ddi.h"
#include "umd_api.h"
#include "umd_adapter.h"
#include "umd_shader.h"
#include "umd_shader11.h"
#include "umd_shader10_policy.h"
#include "umd_query.h"
#include "umd_predicate_wait.h"
#include "umd_allocation.h"
#include "umd_runtime_service.h"
#include "umd_primary.h"
#include "umd_residency_transaction.h"

#include "umd_map.h"
#include "umd_view.h"
#include "umd_cube_target.h"
#include "umd_texture1d.h"
#include "umd_texture3d.h"
#include "umd_transfer_policy.h"
#include "umd_transfer_format.h"
#include "umd_resource_copy.h"
#include "umd_depth_stencil_copy.h"
#include "umd_block_transfer.h"
#include "umd_sample_copy.h"
#include "umd_generate_mips.h"
#include "umd_blt.h"
#include "umd_state.h"
#include "umd_stream_output.h"
#include "umd_output_merger.h"
#include "umd_shared_surface.h"
#include "umd_private_transfer.h"
#include "umd_interface.h"
#include "umd_d3d11_desc.h"
#include "umd_input_format.h"
#include "umd_private_children.h"
#include "umd_process_storage.h"
#include "umd_video_frame.h"

#include <wrl/client.h>
#include <d3d11_1.h>
#include <d3d9.h> // Official S_NOT_RESIDENT / S_RESIDENT_IN_SHARED_MEMORY HRESULTs.
#include <cstring>
#include <memory>
#include <new>
#include <vector>
#include <array>
#include <mutex>
#include <unordered_map>
#include <type_traits>
#include <atomic>
#include <optional>
#include <cmath>

namespace {
using Microsoft::WRL::ComPtr;
using dxvk::umd::SurfaceRect;
struct Shader;
struct InputLayout;
struct Device;
void clearRegisteredChildren(Device*) noexcept;
struct NativeClassBindings11 {
  std::vector<ComPtr<ID3D11ClassInstance>> owners;
  std::vector<ID3D11ClassInstance*> pointers;
};
struct Device {
  std::shared_ptr<dxvk::umd::RuntimeService> service = std::make_shared<dxvk::umd::RuntimeService>();
  ComPtr<ID3D11Device> backend;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<ID3D11DeviceContext1> context1;
  ComPtr<ID3D11VideoDevice> videoDevice;
  ComPtr<ID3D11VideoContext> videoContext;
  ComPtr<ID3D11Query> predicate;
  ComPtr<ID3D11Texture2D> rotationScratch;
  bool rotationUsedSinceTrim = false;
  std::atomic<bool> rotationActive{false};
  std::atomic<bool> presentActive{false};
  std::atomic<dxvk::umd::SharedSurface*> resolvingShared{nullptr};
  BOOL predicateValue = FALSE;
  bool suppressCommands = false;
  D3D10DDI_HRTCORELAYER runtime;
  // Both runtimes can update callback slots between calls. Keep the original
  // runtime-owned table and look up its error callback on the DDI caller.
  const D3D10DDI_CORELAYER_DEVICECALLBACKS* callbacks10 = nullptr;
  const D3D11DDI_CORELAYER_DEVICECALLBACKS* callbacks11 = nullptr;
  D3D_FEATURE_LEVEL featureLevel = D3D_FEATURE_LEVEL_10_0;
  bool nativeTable11 = false;
  bool scanoutGamma = false;
  D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
  dxvk::umd::RuntimeMemory memory;
  dxvk::umd::VideoRuntime video;
  bool graphicsShadersReady = false;
  bool vertexBound = false;
  bool pixelBound = false;
  bool targetBound = false;
  bool viewportBound = false;
  bool scissorEnabled = false;
  SurfaceRect scissorBounds;
  bool topologyBound = false;
  bool indexBound = false;
  Shader* vertexShader = nullptr;
  Shader* geometryShader = nullptr;
  Shader* pixelShader = nullptr;
  Shader* computeShader = nullptr;
  Shader* hullShader = nullptr;
  Shader* domainShader = nullptr;
  std::array<NativeClassBindings11, 6> classBindings;
  std::array<dxvk::umd::ShaderScalar, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targetTypes{};
  std::shared_ptr<InputLayout> inputLayout;
  // Shared surfaces bound to the pipeline right now, by stage and slot. A draw
  // reads only these, so it refreshes only what it samples and dirties only
  // what it renders to -- never a sweep of every shared surface the device
  // owns. Held by shared_ptr because a view outlives its resource DDI.
  std::array<std::array<std::shared_ptr<dxvk::umd::SharedSurface>,
    D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT>, 6> boundShared;
  std::array<UINT, 6> boundSharedHigh{};
  struct BoundVideoRef {
    ID3D11Resource* resource = nullptr;
    UINT firstSlice = 0;
    UINT sliceCount = 0;
  };
  std::array<std::array<BoundVideoRef,
    D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT>, 6> boundVideo{};
  std::array<UINT, 6> boundVideoHigh{};
  std::vector<struct VideoDecoder*> activeVideoDecoders;
  UINT pendingVideoCount = 0;
  std::array<std::shared_ptr<dxvk::umd::SharedSurface>,
    D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targetShared;
  // Every shared surface this device created or opened, for the publish sweep
  // that Flush and Present owe the other process. Weak, so a destroyed
  // resource leaves nothing behind to publish into a freed allocation.
  std::vector<std::weak_ptr<dxvk::umd::SharedSurface>> sharedSurfaces;
  // Ownership epoch. Bumped wherever this device's work becomes visible to
  // another process and vice versa, which is the boundary a refresh is
  // memoized against. Never zero: SharedSurface::refreshed starts at zero to
  // mean "never read".
  uint64_t sharedEpoch = 1;
  bool anySharedSurface = false;
  bool closing = false;
  std::atomic<bool> retired{false};
  HRESULT close() noexcept {
    if (closing) return S_OK;
    closing = true;
    memory.cancelFenceWaits();
    dxvk::umd::RuntimeService::Scope scope(service.get());
    HRESULT result = S_OK;
    try {
      // Serialize child teardown with any active DDI using these contexts.
      service->drain([&] {
        clearRegisteredChildren(this);
        for (auto& bindings : classBindings) { bindings.pointers.clear(); bindings.owners.clear(); }
        inputLayout.reset();
        rotationScratch.Reset(); predicate.Reset(); videoContext.Reset(); videoDevice.Reset();
        context1.Reset(); context.Reset(); backend.Reset();
      });
    } catch (...) { result = E_FAIL; }
    try {
      // A suspended DDI can still pin a retired shared/present surface. Free
      // its owned KMD allocation now on DestroyDevice's original caller;
      // final surface release must not call a retired runtime after close.
      const HRESULT presentResult = memory.closeDeviceAllocations();
      if (FAILED(presentResult)) result = presentResult;
    } catch (...) { result = E_FAIL; }
    video.device = nullptr;
    service->close();
    return result;
  }
  ~Device() { close(); }
  void error(HRESULT hr) {
    if (!FAILED(hr)) return;
    auto report = [&] {
      const auto callback = callbacks11 ? callbacks11->pfnSetErrorCb
        : (callbacks10 ? callbacks10->pfnSetErrorCb : nullptr);
      if (callback) callback(runtime, dxvk::umd::ddiResult(hr));
      return S_OK;
    };
    // DestroyDevice may report removal after GPU service closes, while still
    // inside its original runtime DDI. No destructor reports late errors.
    if (service->isCaller()) report();
    else service->invoke(report);
  }
};
// Runtime private bytes are only a registration key. Callable state is
// independently owned; DestroyDevice finishes runtime cleanup before return
// and no later registry lookup dereferences the retired private bytes.
struct DevicePrivate { uintptr_t reserved; };
enum class DevicePhase { Creating, Live };
struct DeviceRecord {
  DevicePhase phase;
  std::shared_ptr<Device> owner;
};
dxvk::umd::ProcessStorage<std::mutex> deviceStorageMutexLifetime;
auto& deviceStorageMutex = deviceStorageMutexLifetime.get();
dxvk::umd::ProcessStorage<std::unordered_map<void*, DeviceRecord>> deviceStorageLifetime;
auto& deviceStorage = deviceStorageLifetime.get();

void releaseDeviceStorage(void* storage, const std::shared_ptr<Device>& owner) {
  std::lock_guard<std::mutex> lock(deviceStorageMutex);
  const auto entry = deviceStorage.find(storage);
  if (entry != deviceStorage.end() && entry->second.owner == owner)
    deviceStorage.erase(entry);
}

struct DeviceOperation {
  void* storage;
  std::shared_ptr<Device> owner;
  DeviceOperation* previous = nullptr;
  static thread_local DeviceOperation* current;
  explicit DeviceOperation(void* value, std::shared_ptr<Device> pinned = {})
  : storage(value), owner(std::move(pinned)) {
    if (!owner) {
      std::lock_guard<std::mutex> lock(deviceStorageMutex);
      const auto entry = deviceStorage.find(storage);
      if (entry != deviceStorage.end() && entry->second.phase == DevicePhase::Live)
        owner = entry->second.owner;
    }
    previous = current;
    current = this;
  }
  ~DeviceOperation() {
    current = previous;
    // Drop the final callable owner only after every local DDI object/guard
    // and callback lock was destroyed. No runtime private pointer is read.
    owner.reset();
  }
};
thread_local DeviceOperation* DeviceOperation::current = nullptr;
void APIENTRY flush(D3D10DDI_HDEVICE h);
BOOL APIENTRY flush1(D3D10DDI_HDEVICE h, UINT flags);
BOOL APIENTRY flushContexts(D3D10DDI_HDEVICE h, UINT type, UINT flags);
template<auto function> constexpr bool isFlushEntry = false;
template<> constexpr bool isFlushEntry<&flush> = true;
template<> constexpr bool isFlushEntry<&flush1> = true;
template<> constexpr bool isFlushEntry<&flushContexts> = true;

// All published D3D device entries pass through this typed WDK-ABI wrapper.
// Thread-local operation lookup preserves the old owner when a callback
// reuses the same runtime storage for a new device before the outer DDI ends.
template<typename Function, Function function, bool predicated> struct DeviceEntry;
template<typename Result, typename... Args,
    Result (APIENTRY *function)(D3D10DDI_HDEVICE, Args...), bool predicated>
struct DeviceEntry<Result (APIENTRY *)(D3D10DDI_HDEVICE, Args...), function, predicated> {
  static Result APIENTRY call(D3D10DDI_HDEVICE h, Args... args) {
    DeviceOperation operation(h.pDrvPrivate);
    if (!operation.owner) {
      if constexpr (std::is_void_v<Result>) return;
      // A retired owner cannot flush and its staging resources are busy.
      else if constexpr (isFlushEntry<function>) return FALSE;
      else if constexpr (std::is_same_v<Result, HRESULT>) return DXGI_ERROR_DEVICE_REMOVED;
      else if constexpr (std::is_same_v<Result, BOOL>) return TRUE;
      else return Result{};
    }
    // CalcPrivate functions remain genuinely concurrent, as required even
    // for D3D10 drivers without D3D11 FREETHREADED admission. They only return
    // object sizes and never run backend work or runtime callbacks.
    if constexpr (std::is_same_v<Result, SIZE_T>) return function(h, args...);
    else {
      dxvk::umd::RuntimeService::Scope scope(operation.owner->service.get());
      try {
        auto backend = [&]() -> Result {
          DeviceOperation worker(h.pDrvPrivate, operation.owner);
          if constexpr (predicated) {
            if (operation.owner->suppressCommands) return;
          }
          return function(h, args...);
        };
        if constexpr (isFlushEntry<function>) {
          // Runtime RenderCb can retire children during this Flush. The
          // caller pump releases their COM owners only after that callback
          // returns; release can itself defer backend cleanup. Flush again
          // after those releases so no follow-up application DDI is required.
          auto service = operation.owner->service;
          uint64_t epoch;
          do {
            epoch = service->retirementEpoch();
            if constexpr (std::is_void_v<Result>) service->run(backend);
            else if (!service->run(backend)) return FALSE;
          } while (!operation.owner->retired && epoch != service->retirementEpoch());
          if constexpr (!std::is_void_v<Result>) return !operation.owner->retired;
        } else return operation.owner->service->run(backend);
      } catch (...) {
        // Amortized processing can destroy the device and invalidate its
        // runtime callback table before an exception reaches this wrapper.
        if (!operation.owner->retired) operation.owner->error(DXGI_ERROR_DEVICE_REMOVED);
        if constexpr (std::is_void_v<Result>) return;
        else if constexpr (isFlushEntry<function>) return FALSE;
        else if constexpr (std::is_same_v<Result, HRESULT>) return DXGI_ERROR_DEVICE_REMOVED;
        else if constexpr (std::is_same_v<Result, BOOL>) return TRUE;
        else return Result{};
      }
    }
  }
};
template<auto function, bool predicated = false>
constexpr auto deviceEntry = &DeviceEntry<decltype(function), function, predicated>::call;
struct ResourceRetirement;
struct PresentSurface {
  dxvk::umd::RuntimeAllocation allocation;
  // A shared present resource has exactly one allocation owner. Views and
  // suspended presentation both pin that owner; neither can release it early.
  std::shared_ptr<dxvk::umd::SharedSurface> shared;
  dxvk::umd::RuntimeAllocation& backing() {
    return shared ? shared->allocation : allocation;
  }
  ComPtr<ID3D11Texture2D> readback;
  std::atomic<bool> active{false};
};
struct Resource {
  Device* owner = nullptr;
  UINT nativeBindFlags = 0;
  D3D11_1DDI_VIDEO_DECODER_BUFFER_TYPE decoderBuffer = D3D11_1DDI_VIDEO_DECODER_BUFFER_UNKNOWN;
  DXGI_FORMAT nativeFormat = DXGI_FORMAT_UNKNOWN;
  ComPtr<ID3D11Resource> backend;
  // Non-owning cached view of backend when created as a buffer, avoiding
  // per-bind QueryInterface/GetDesc on hot constant/vertex/index paths.
  ID3D11Buffer* buffer = nullptr;
  UINT bufferByteWidth = 0;
  UINT bufferBindFlags = 0;
  UINT bufferMiscFlags = 0;
  // Present callbacks can destroy and reclaim the runtime's Resource bytes.
  // A local Present owner keeps this allocation and readback alive separately.
  std::shared_ptr<PresentSurface> present;
  // Set only for a resource created MISC_SHARED or opened from another
  // process. Its allocation lives on the surface so
  // that a view holding the last reference keeps the backing alive.
  std::shared_ptr<dxvk::umd::SharedSurface> shared;
  std::unique_ptr<ResourceRetirement> retirement;
  // Creation transaction only. Clear the borrowed address before publication.
  DXGI_DDI_PRIMARY_DESC* primaryOutput = nullptr;
  UINT primaryDriverFlags = 0;
  std::shared_ptr<dxvk::umd::RuntimeAllocation> allocationOwner() const {
    if (shared) return {shared, &shared->allocation};
    if (present) return {present, &present->backing()};
    return {};
  }
};
struct ResourceRetirement final : dxvk::umd::RuntimeService::Retirement {
  std::optional<Resource> resource;
  void release() noexcept override {
    auto device = resource->owner;
    const HRESULT hr = resource->present && !resource->present->shared
      ? resource->present->allocation.release() : S_OK;
    resource->present.reset();
    // A view may still hold the surface; its allocation retires with the last
    // reference, not with this resource. An opened allocation is never
    // deallocated here in any case -- it belongs to the process that made it.
    resource->shared.reset();
    resource->buffer = nullptr;
    resource->backend.Reset();
    if (FAILED(hr) && !device->retired) device->error(hr);
  }
};
enum class ResourcePhase { Creating, Live };
struct ResourceRecord {
  Device* owner;
  ResourcePhase phase;
  std::shared_ptr<const char> reservation;
};
dxvk::umd::ProcessStorage<std::mutex> resourceStorageMutexLifetime;
auto& resourceStorageMutex = resourceStorageMutexLifetime.get();
dxvk::umd::ProcessStorage<std::unordered_map<void*, ResourceRecord>> resourceStorageLifetime;
auto& resourceStorage = resourceStorageLifetime.get();
struct ComRetirement final : dxvk::umd::RuntimeService::Retirement {
  std::array<ComPtr<IUnknown>, 7> references;
  void release() noexcept override {
    for (auto& reference : references) reference.Reset();
  }
};
struct Child {
  std::unique_ptr<ComRetirement> retirement;
};
// A view can hold the final reference to a resource even after its resource
// DDI was destroyed. Apply the same no-final-release rule to every COM child.
template<typename Object, typename Function>
void createChildBackend(Device* device, Object* object, Function&& function) {
  try {
    auto retirement = std::make_unique<ComRetirement>();
    const HRESULT hr = function();
    if (hr == S_OK) object->retirement = std::move(retirement);
    device->error(hr);
  } catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
    catch (...) { device->error(E_FAIL); }
}
template<typename Object, typename... Interfaces>
void retireChild(Device* device, Object* object, ComPtr<Interfaces>&... references) {
  auto retired = std::move(object->retirement);
  if (retired) {
    unsigned index = 0;
    (retired->references[index++].Attach(references.Detach()), ...);
  }
  object->~Object();
  if (retired) device->service->retire(retired.release());
}
struct RenderTarget : Child {
  Device* owner = nullptr;
  ComPtr<ID3D11RenderTargetView> backend;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  std::shared_ptr<dxvk::umd::SharedSurface> shared;
};
struct ShaderView : Child {
  Device* owner = nullptr;
  ComPtr<ID3D11ShaderResourceView> backend;
  std::shared_ptr<dxvk::umd::SharedSurface> shared;
  ID3D11Resource* videoResource = nullptr;
  UINT videoFirstSlice = 0;
  UINT videoSliceCount = 0;
};
void pollPendingVideoDecodes(Device* device);
bool flushPendingVideoDecodes(Device* device, ID3D11Resource* resource, UINT firstSlice, UINT sliceCount);
bool flushSharedPendingVideoDecodes(Device* device);
struct Sampler : Child {
  Device* owner = nullptr;
  ComPtr<ID3D11SamplerState> backend;
};
struct Shader : Child {
  Device* owner = nullptr;
  dxvk::umd::ShaderStage stage = dxvk::umd::ShaderStage::Vertex;
  ComPtr<ID3D11VertexShader> vertex;
  ComPtr<ID3D11GeometryShader> geometry;
  ComPtr<ID3D11PixelShader> pixel;
  ComPtr<ID3D11ComputeShader> compute;
  ComPtr<ID3D11HullShader> hull;
  ComPtr<ID3D11DomainShader> domain;
  ComPtr<ID3D11ClassLinkage> linkage;
  std::optional<dxvk::umd::ShaderCode11> native11;
  dxvk::umd::ShaderStreamOutput11 nativeStream;
  std::vector<dxvk::umd::ShaderIo11> compiledInputs;
  std::vector<dxvk::umd::ShaderIo11> compiledOutputs;
  std::vector<dxvk::umd::ShaderIo11> compiledPatch;
  std::vector<unsigned char> compiledNative11;
  std::vector<unsigned char> passthroughSource;
  bool withStreamOutput = false;
  bool streamOutputPassthrough = false;
};
struct InputLayout : Child {
  Device* owner = nullptr;
  ComPtr<ID3D11InputLayout> backend;
  std::array<dxvk::umd::ShaderScalar,32> inputTypes = {};
  bool retired = false;
};
struct Rasterizer : Child {
  Device* owner = nullptr;
  ComPtr<ID3D11RasterizerState> backend;
};
struct BlendState : Child {
  Device* owner = nullptr;
  ComPtr<ID3D11BlendState> backend;
};
struct DepthView : Child {
  Device* owner = nullptr;
  ComPtr<ID3D11DepthStencilView> backend;
};
struct DepthState : Child {
  Device* owner = nullptr;
  ComPtr<ID3D11DepthStencilState> backend;
};
// Build resource views locally; a failed CreateView receives no DestroyView.
// All staged backend references are released before the error callback can reenter.
template<typename Object, typename Create>
HRESULT createViewStorage(Device* device, void* storage, Create&& create) {
  if (!storage || uintptr_t(storage) % alignof(Object)) return E_INVALIDARG;
  HRESULT hr = E_FAIL;
  {
    Object staged;
    staged.owner = device;
    try {
      staged.retirement = std::make_unique<ComRetirement>();
      hr = create(staged);
      if (hr == S_OK && !staged.backend) hr = E_FAIL;
      if (hr == S_OK && device->retired) hr = DXGI_ERROR_DEVICE_REMOVED;
      if (hr == S_OK) new (storage) Object(std::move(staged));
      else if (!FAILED(hr)) hr = E_FAIL;
    } catch (const std::bad_alloc&) { hr = E_OUTOFMEMORY; }
      catch (...) { hr = E_FAIL; }
  }
  return hr;
}
struct Query : Child {
  Device* owner = nullptr;
  ComPtr<ID3D11Query> backend;
  std::array<ComPtr<ID3D11Query>, 3> additionalStreams;
  dxvk::umd::QueryInfo info;
  bool begun = false;
  bool issued = false;
  bool retired = false;
};
struct RegisteredChildPrivate { uintptr_t reserved; };
dxvk::umd::ProcessStorage<dxvk::umd::PrivateChildren<Query, dxvk::umd::RuntimeService>> queryStorageLifetime;
auto& queryStorage = queryStorageLifetime.get();
dxvk::umd::ProcessStorage<dxvk::umd::PrivateChildren<InputLayout, dxvk::umd::RuntimeService>> layoutStorageLifetime;
auto& layoutStorage = layoutStorageLifetime.get();

template<typename Object, typename Registry, typename Create>
HRESULT createRegisteredChild(Device* device, Registry& registry, void* storage, Create&& create) {
  if (!storage || uintptr_t(storage) % alignof(RegisteredChildPrivate)) return E_INVALIDARG;
  HRESULT hr = E_FAIL;
  // Rollback and backend release finish before SetErrorCb can reuse the key.
  {
    try {
      if (device->retired) return DXGI_ERROR_DEVICE_REMOVED;
      auto reservation = registry.begin(storage, device->service);
      if (!reservation) return E_INVALIDARG;
      auto staged = std::make_shared<Object>();
      staged->owner = device;
      staged->retirement = std::make_unique<ComRetirement>();
      hr = create(*staged);
      if (hr == S_OK && !staged->backend) hr = E_FAIL;
      if (hr == S_OK && device->retired) hr = DXGI_ERROR_DEVICE_REMOVED;
      if (hr == S_OK && !reservation.publish(staged)) hr = DXGI_ERROR_DEVICE_REMOVED;
      if (hr != S_OK && !FAILED(hr)) hr = E_FAIL;
    } catch (const std::bad_alloc&) { hr = E_OUTOFMEMORY; }
      catch (...) { hr = E_FAIL; }
  }
  return hr;
}
template<typename Registry>
auto registeredChild(Device* device, Registry& registry, void* storage) {
  auto object = registry.lookup(storage, device->service);
  if (!object || object->retired || !object->backend) {
    device->error(E_INVALIDARG);
    return decltype(object){};
  }
  return object;
}
template<typename Object, typename... Interfaces>
void retireRegisteredChild(Device* device, Object& object, ComPtr<Interfaces>&... references) noexcept {
  object.retired = true;
  auto retired = std::move(object.retirement);
  if (retired) {
    unsigned index = 0;
    (retired->references[index++].Attach(references.Detach()), ...);
    device->service->retire(retired.release());
  }
}
void retireRegisteredQuery(Device* device, Query& query) noexcept {
  retireRegisteredChild(device, query, query.backend,
    query.additionalStreams[0], query.additionalStreams[1], query.additionalStreams[2]);
}
void clearVideoChildren(Device* device) noexcept;
void clearRegisteredChildren(Device* device) noexcept {
  clearVideoChildren(device);
  queryStorage.clear(device->service, [&](auto query) { retireRegisteredQuery(device, *query); });
  layoutStorage.clear(device->service, [&](auto layout) { retireRegisteredChild(device, *layout, layout->backend); });
}
struct QueryBackend {
  std::array<ComPtr<ID3D11Query>, 4> streams;
  explicit QueryBackend(const Query& query) : streams{query.backend,
    query.additionalStreams[0], query.additionalStreams[1], query.additionalStreams[2]} { }
  HRESULT getData(ID3D11DeviceContext* context, void* output, UINT size, UINT flags) const {
    if (!streams[1]) return context->GetData(streams[0].Get(), output, size, flags);
    BOOL overflow = FALSE;
    for (const auto& stream : streams) {
      BOOL value = FALSE;
      const HRESULT hr = context->GetData(stream.Get(), output ? &value : nullptr, output ? sizeof(value) : 0, flags);
      if (hr != S_OK) return hr;
      overflow |= value;
    }
    if (output) std::memcpy(output, &overflow, sizeof(overflow));
    return S_OK;
  }
};
Device* get(D3D10DDI_HDEVICE h) {
  for (auto operation = DeviceOperation::current; operation; operation = operation->previous)
    if (operation->storage == h.pDrvPrivate) return operation->owner.get();
  return nullptr;
}
Resource* get(D3D10DDI_HRESOURCE h) { return static_cast<Resource*>(h.pDrvPrivate); }
RenderTarget* get(D3D10DDI_HRENDERTARGETVIEW h) { return static_cast<RenderTarget*>(h.pDrvPrivate); }
ShaderView* get(D3D10DDI_HSHADERRESOURCEVIEW h) { return static_cast<ShaderView*>(h.pDrvPrivate); }
Sampler* get(D3D10DDI_HSAMPLER h) { return static_cast<Sampler*>(h.pDrvPrivate); }
Shader* get(D3D10DDI_HSHADER h) { return static_cast<Shader*>(h.pDrvPrivate); }
Rasterizer* get(D3D10DDI_HRASTERIZERSTATE h) { return static_cast<Rasterizer*>(h.pDrvPrivate); }
BlendState* get(D3D10DDI_HBLENDSTATE h) { return static_cast<BlendState*>(h.pDrvPrivate); }
DepthView* get(D3D10DDI_HDEPTHSTENCILVIEW h) { return static_cast<DepthView*>(h.pDrvPrivate); }
DepthState* get(D3D10DDI_HDEPTHSTENCILSTATE h) { return static_cast<DepthState*>(h.pDrvPrivate); }
SIZE_T APIENTRY querySize(D3D10DDI_HDEVICE, const D3D10DDIARG_CREATEQUERY*) { return sizeof(RegisteredChildPrivate); }
void APIENTRY createQuery(D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATEQUERY* args,
    D3D10DDI_HQUERY out, D3D10DDI_HRTQUERY) {
  auto device = get(h);
  const HRESULT result = createRegisteredChild<Query>(device, queryStorage, out.pDrvPrivate, [&](Query& query) {
    if (!args || !(device->nativeTable11
        ? dxvk::umd::queryInfo11(args->Query, args->MiscFlags, query.info)
        : dxvk::umd::queryInfo(args->Query, args->MiscFlags, query.info))) return E_INVALIDARG;
    D3D11_QUERY_DESC desc = {query.info.type,
      query.info.hint ? D3D11_QUERY_MISC_PREDICATEHINT : 0u};
    if (device->nativeTable11 && device->featureLevel >= D3D_FEATURE_LEVEL_11_0
        && args->Query == D3D10DDI_QUERY_STREAMOVERFLOWPREDICATE) {
      // DXVK's legacy overflow predicate observes only stream zero. Native
      // D3D11 defines it over every stream; aggregate four real BOOL queries.
      constexpr D3D11_QUERY types[] = {D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM0,
        D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM1, D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM2,
        D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM3};
      for (UINT i = 0; i < 4; ++i) {
        desc.Query = types[i];
        ComPtr<ID3D11Query> stream;
        const HRESULT hr = device->backend->CreateQuery(&desc, &stream);
        if (hr != S_OK || !stream) return hr == S_OK ? E_FAIL : hr;
        (i ? query.additionalStreams[i-1] : query.backend) = stream;
      }
      return S_OK;
    }
    if (dxvk::umd::queryUsesPublicPredicate(query.info)) {
      ComPtr<ID3D11Predicate> predicate;
      const HRESULT hr = device->backend->CreatePredicate(&desc, &predicate);
      if (hr == S_OK) query.backend = predicate;
      return hr;
    }
    return device->backend->CreateQuery(&desc, &query.backend);
  });
  device->error(result);
}
void APIENTRY destroyQuery(D3D10DDI_HDEVICE h, D3D10DDI_HQUERY object) {
  auto device = get(h); auto query = registeredChild(device, queryStorage, object.pDrvPrivate);
  if (!query) return;
  if (device->predicate.Get() == query->backend.Get()) { device->error(E_INVALIDARG); return; }
  if (!queryStorage.remove(object.pDrvPrivate, device->service, query)) { device->error(E_INVALIDARG); return; }
  retireRegisteredQuery(device, *query);
}
void APIENTRY beginQuery(D3D10DDI_HDEVICE h, D3D10DDI_HQUERY object) {
  auto device = get(h); auto query = registeredChild(device, queryStorage, object.pDrvPrivate);
  if (!query) return;
  if (!query->info.beginRequired || query->begun || device->predicate.Get() == query->backend.Get()) {
    device->error(E_INVALIDARG); return;
  }
  try {
    const QueryBackend backend(*query);
    const auto context = device->context;
    for (const auto& stream : backend.streams) if (stream && !query->retired && !device->retired) context->Begin(stream.Get());
    if (!query->retired && !device->retired) { query->begun = true; query->issued = false; }
  } catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
    catch (...) { device->error(E_FAIL); }
}
void APIENTRY endQuery(D3D10DDI_HDEVICE h, D3D10DDI_HQUERY object) {
  auto device = get(h); auto query = registeredChild(device, queryStorage, object.pDrvPrivate);
  if (!query) return;
  if (device->predicate.Get() == query->backend.Get()) { device->error(E_INVALIDARG); return; }
  if (device->pendingVideoCount && !flushSharedPendingVideoDecodes(device)) return;
  try {
    // D3D10 QueryEnd without Begin is an empty query interval, including
    // reuse of an already issued query. This is explicitly legal in the DDI.
    const QueryBackend backend(*query);
    const auto context = device->context;
    for (const auto& stream : backend.streams) if (stream && !query->retired && !device->retired) {
      if (query->info.beginRequired && !query->begun) context->Begin(stream.Get());
      context->End(stream.Get());
    }
    if (!query->retired && !device->retired) { query->begun = false; query->issued = true; }
  } catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
    catch (...) { device->error(E_FAIL); }
}

void APIENTRY setPredication(D3D10DDI_HDEVICE h, D3D10DDI_HQUERY object, BOOL value) {
  auto device = get(h);
  if (!object.pDrvPrivate) {
    device->predicate.Reset();
    device->predicateValue = value;
    device->suppressCommands = false;
    return;
  }
  auto query = registeredChild(device, queryStorage, object.pDrvPrivate);
  if (!query) return;
  if (!query->info.predicate || !query->issued) { device->error(E_INVALIDARG); return; }
  // DXVK's public SetPredication is still a stub. Until GPU conditional
  // rendering is implemented, resolve a guaranteed predicate once here and
  // suppress the native operations explicitly. This correctness fallback
  // synchronizes CPU/GPU; it is not the efficient final implementation.
  // Hold independent owners across Flush/runtime callbacks: private query
  // bytes may be reclaimed from a nested runtime callback.
  const QueryBackend backend(*query);
  const auto context = device->context;
  const auto renderer = device->backend;
  const auto info = query->info;
  if (!info.hint) {
    const HRESULT submitted = dxvk::umd::flushRuntimeSubmission(context.Get());
    if (device->retired || query->retired) return;
    if (FAILED(submitted)) { device->error(submitted); return; }
  }
  const auto resolved = dxvk::umd::resolveNativePredicate(info.hint, value != FALSE,
    dxvk::umd::PredicateWaitCodes{S_OK, S_FALSE, E_FAIL},
    [&] { return !device->retired && !query->retired; },
    [&] { return renderer->GetDeviceRemovedReason(); },
    [&](bool& result) {
      BOOL raw = FALSE;
      const HRESULT hr = backend.getData(context.Get(), &raw, sizeof(raw),
        D3D11_ASYNC_GETDATA_DONOTFLUSH);
      if (hr == S_OK) result = raw != FALSE;
      return hr;
    }, [] { Sleep(1); });
  if (resolved.state == dxvk::umd::PredicateResolutionState::Retired) return;
  if (resolved.state == dxvk::umd::PredicateResolutionState::Failed) {
    device->error(resolved.error); return;
  }
  if (device->retired || query->retired) return;
  device->predicate = backend.streams[0];
  device->predicateValue = value;
  device->suppressCommands = resolved.suppress;
}
void APIENTRY getQueryData(D3D10DDI_HDEVICE h, D3D10DDI_HQUERY object, void* data, UINT size, UINT flags) {
  auto device = get(h); auto query = registeredChild(device, queryStorage, object.pDrvPrivate);
  if (!query) return;
  if (!query->issued) { device->error(E_INVALIDARG); return; }
  try {
    const QueryBackend backend(*query);
    const auto info = query->info;
    const auto context = device->context;
    device->error(dxvk::umd::readQueryData(info, data, size, flags,
      [&](void* output, UINT outputSize, UINT apiFlags) {
        const HRESULT hr = backend.getData(context.Get(), output, outputSize, apiFlags);
        return device->retired ? DXGI_ERROR_DEVICE_REMOVED : query->retired ? E_INVALIDARG : hr;
      }));
  } catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
    catch (...) { device->error(E_FAIL); }
}

bool owned(Device* device, Resource* resource) {
  if (!resource || resource->owner != device || !resource->backend) {
    device->error(E_INVALIDARG);
    return false;
  }
  return true;
}
bool owned(Device* device, RenderTarget* target) {
  if (!target || target->owner != device || !target->backend) {
    device->error(E_INVALIDARG);
    return false;
  }
  return true;
}

// Record a surface for the publish sweep Flush and Present owe the other
// process, dropping entries whose resource and views are both gone.
void trackSharedSurface(Device* device,
    const std::shared_ptr<dxvk::umd::SharedSurface>& surface) {
  auto& list = device->sharedSurfaces;
  size_t kept = 0;
  for (size_t i = 0; i < list.size(); i++)
    if (!list[i].expired()) list[kept++] = std::move(list[i]);
  list.resize(kept);
  list.push_back(surface);
  device->anySharedSurface = true;
}

// Hand this device's writes to whoever else can see them. Every dirty surface
// gets its attempt and the first failure is what is reported: stopping at that
// failure would leave every surface after it stale as well, which is strictly
// more corruption than the one that already went wrong.
HRESULT publishSharedSurfaces(Device* device, const dxvk::umd::SharedSurface* excluded = nullptr) {
  if (!device->anySharedSurface) return S_OK;
  // Clean flip buffers need no handoff. Once a dirty surface is found,
  // pin all remaining entries: a runtime callback can dirty a later entry
  // or retire its resource while the first transfer is suspended.
  std::vector<std::shared_ptr<dxvk::umd::SharedSurface>> surfaces;
  const auto& entries = device->sharedSurfaces;
  for (size_t i = 0; i < entries.size(); ++i) {
    auto surface = entries[i].lock();
    if (!surface || surface.get() == excluded) continue;
    if (surfaces.empty()) {
      if (surface->state.damage.empty()) continue;
      surfaces.reserve(entries.size() - i);
    }
    surfaces.push_back(std::move(surface));
  }
  if (surfaces.empty()) return S_OK;
  auto backend = device->backend;
  auto context = device->context;
  const auto epoch = device->sharedEpoch;
  HRESULT result = S_OK;
  for (auto& surface : surfaces) {
    const HRESULT hr = dxvk::umd::publishSharedSurface(backend.Get(),
      context.Get(), device->memory, *surface, epoch);
    if (FAILED(hr) && SUCCEEDED(result)) result = hr;
    if (device->retired) return DXGI_ERROR_DEVICE_REMOVED;
  }
  return result;
}

// Open the next ownership epoch, retiring every memoized refresh. Anything
// another process wrote before this point must be read again before it is
// sampled; see umd_shared_surface.h for why that boundary is the right one.
void openSharedEpoch(Device* device) {
  if (device->anySharedSurface)
    device->sharedEpoch = dxvk::umd::nextSharedEpoch(device->sharedEpoch);
}

// Make a bound surface's cache current for this epoch before the pipeline
// reads it. Reports through SetError and answers whether the draw may run.
bool readSharedSurface(Device* device, const std::shared_ptr<dxvk::umd::SharedSurface>& surface,
    SurfaceRect area = SurfaceRect::full()) {
  if (!surface) return true;
  const HRESULT hr = dxvk::umd::refreshSharedSurface(device->backend.Get(),
    device->context.Get(), device->memory, *surface, device->sharedEpoch, area);
  if (FAILED(hr)) { device->error(hr); return false; }
  return true;
}

// A write that defines every pixel of the surface. The cache becomes
// authoritative with no read at all, which is the one case where this bridge
// beats a refresh-before-every-use policy outright instead of deferring it.
void wroteSharedSurface(Device* device, const std::shared_ptr<dxvk::umd::SharedSurface>& surface) {
  if (!surface) return;
  dxvk::umd::sharedWroteWhole(surface->state, device->sharedEpoch);
}

// A write that leaves some pixels as the owning process last left them, so the
// cache has to hold those before it can be published back.
bool wroteSharedRegion(Device* device, const std::shared_ptr<dxvk::umd::SharedSurface>& surface,
    SurfaceRect area) {
  if (!surface) return true;
  if (surface->allocation.layout() && surface->allocation.layout()->format == QCDX_FORMAT_NV12)
    area = SurfaceRect::full(); // An RTV can address the subsampled chroma plane.
  area = surface->allocation.clip(area);
  if (!readSharedSurface(device, surface, area)) return false;
  dxvk::umd::sharedWroteRegion(surface->state, area);
  return true;
}

// The qcdx wire format describes one linear subresource.
bool sharedSurfaceShape(const D3D10DDIARG_CREATERESOURCE& args) {
  return args.ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D
      && args.MipLevels == 1 && args.ArraySize == 1
      && args.SampleDesc.Count == 1 && !args.SampleDesc.Quality
      && args.Usage == D3D10_DDI_USAGE_DEFAULT && !args.MapFlags
      && (args.Format == DXGI_FORMAT_NV12
        || dxvk::umd::presentStorageFormat(args.Format, args.SampleDesc.Count) != DXGI_FORMAT_UNKNOWN);
}

// Give a freshly created resource its kernel allocation and shared surface.
// Runs after the cache exists, so a failure here leaves the caller to destroy
// exactly what it staged.
HRESULT createSharedResource(Device* device, Resource* resource,
    const D3D10DDIARG_CREATERESOURCE& args, HANDLE runtime, bool primary, bool capture, bool ownerCached = false) {
  if (!device->memory.available() || !runtime) return DXGI_ERROR_UNSUPPORTED;
  auto surface = std::make_shared<dxvk::umd::SharedSurface>();
  HRESULT hr = resource->backend.As(&surface->cache);
  if (FAILED(hr)) return hr;
  hr = device->memory.allocate(surface->allocation, runtime,
    args.pMipInfoList[0].TexelWidth, args.pMipInfoList[0].TexelHeight, args.Format, primary, capture);
  if (FAILED(hr)) return hr;
  surface->state.ownerCached = ownerCached;
  if (args.pInitialDataUP) {
    // The cache already holds the caller's pixels while the allocation is
    // still the kernel's zeros. The cache is authoritative and owes a publish;
    // treating it as clean here would show another process an empty surface.
    dxvk::umd::sharedWroteWhole(surface->state, device->sharedEpoch);
  } else {
    // Both sides are zero-initialised, so they already agree and the first
    // read would copy nothing.
    dxvk::umd::sharedRefreshed(surface->state, device->sharedEpoch);
  }
  trackSharedSurface(device, surface);
  resource->shared = std::move(surface);
  return S_OK;
}

SIZE_T APIENTRY resourceSize(D3D10DDI_HDEVICE, const D3D10DDIARG_CREATERESOURCE*) {
  return sizeof(Resource);
}
SIZE_T APIENTRY openedResourceSize(D3D10DDI_HDEVICE, const D3D10DDIARG_OPENRESOURCE*) {
  return sizeof(Resource);
}
// Open a surface another process created: build a cache the pipeline can draw
// with, and take a view of the kernel allocation that carries its pixels.
// Nothing is copied here. The first use refreshes, because the owner's writes
// are what the allocation holds and this cache has never read it.
HRESULT openResourceData(Device* device, const D3D10DDIARG_OPENRESOURCE* args,
    Resource* resource) {
  resource->owner = device;
  if (!args || !args->pOpenAllocationInfo2) return E_INVALIDARG;
  if (args->NumAllocations != 1 || !device->memory.available())
    return DXGI_ERROR_UNSUPPORTED;
  const auto& opened = args->pOpenAllocationInfo2[0];
  if (!opened.hAllocation || !opened.pPrivateDriverData
      || opened.PrivateDriverDataSize != sizeof(qcdx_alloc))
    return E_INVALIDARG;
  qcdx_alloc info;
  std::memcpy(&info, opened.pPrivateDriverData, sizeof info);
  const DXGI_FORMAT format = dxvk::umd::allocationFormat(info);
  if (format == DXGI_FORMAT_UNKNOWN) return DXGI_ERROR_UNSUPPORTED;
  resource->nativeFormat = format;
  try {
    // Reserve the retirement node before any owner exists, for the same reason
    // creation does: destruction must not have to allocate.
    resource->retirement = std::make_unique<ResourceRetirement>();
    auto surface = std::make_shared<dxvk::umd::SharedSurface>();
    // adopt validates the rest of the wire metadata. Do that before anything
    // sizes a copy from it: a private-data blob from another process is the
    // only thing between this path and an out-of-bounds transfer.
    HRESULT hr = device->memory.adopt(surface->allocation, opened.hAllocation, info);
    if (FAILED(hr)) return hr;
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = info.width;
    desc.Height = info.height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = dxvk::umd::primaryAllocation(info) ? dxvk::umd::presentCacheFormat(format) : format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    if (format == DXGI_FORMAT_NV12) {
      // Capture consumers sample the producer's planes. The surface is
      // neither a primary nor a render target merely because it was opened.
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    }
    hr = dxvk::umd::createSharedTexture(device->backend.Get(), desc, nullptr, &surface->cache);
    if (FAILED(hr)) return hr;
    resource->backend = surface->cache;
    resource->nativeBindFlags = desc.BindFlags;
    if (dxvk::umd::presentStorageFormat(format, 1) != DXGI_FORMAT_UNKNOWN) {
      resource->present = std::make_shared<PresentSurface>();
      resource->present->shared = surface;
    }
    if (dxvk::umd::primaryAllocation(info)) resource->nativeBindFlags |= D3D10_DDI_BIND_PRESENT;
    trackSharedSurface(device, surface);
    resource->shared = std::move(surface);
    return S_OK;
  } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    catch (...) { return E_FAIL; }
}
HRESULT createResourceData(Device* device,
    const D3D10DDIARG_CREATERESOURCE* args, Resource* resource,
    D3D10DDI_HRTRESOURCE runtime, bool cubeArrays10_1 = false, bool capture = false, bool allowUav = false) {
  resource->owner = device;
  resource->nativeFormat = args ? args->Format : DXGI_FORMAT_UNKNOWN;
  UINT miscFlags = 0;
  bool shared = false;
  if (!args || !args->pMipInfoList || !args->MipLevels || !args->ArraySize ||
      args->MipLevels > D3D11_REQ_MIP_LEVELS || args->ArraySize > D3D11_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION ||
      !dxvk::umd::textureMiscFlags(*args, miscFlags, &shared) || (args->MapFlags & ~D3D10_DDI_CPU_ACCESS_MASK) ||
      (args->BindFlags & ~(D3D10_DDI_BIND_PIPELINE_MASK | D3D10_DDI_BIND_PRESENT))) {
    return E_INVALIDARG;
  }
  dxvk::umd::PrimaryPlan primary;
  DXGI_DDI_PRIMARY_DESC primaryDesc = {};
  if (args->pPrimaryDesc) {
    if (!dxvk::umd::readPrimary(args->pPrimaryDesc, primaryDesc)) return DXGI_DDI_ERR_UNSUPPORTED;
    const HRESULT hr = dxvk::umd::primaryResourcePlan(*args, primaryDesc, primary);
    if (hr != S_OK) return hr;
    if (!runtime.handle || !device->memory.available()
        || (primary.scanout && !device->memory.primaryAvailable())) return DXGI_DDI_ERR_UNSUPPORTED;
    resource->primaryOutput = args->pPrimaryDesc;
    resource->primaryDriverFlags = primary.driverFlags;
  }
  resource->nativeBindFlags = args->BindFlags | (allowUav ? D3D11_DDI_BIND_UNORDERED_ACCESS : 0);
  D3D11_TEXTURE1D_DESC oneDimensional = {};
  if (args->ResourceDimension == D3D10DDIRESOURCE_TEXTURE1D &&
      !dxvk::umd::texture1DDesc(*args, miscFlags, oneDimensional)) return E_INVALIDARG;
  D3D11_TEXTURE3D_DESC volume = {};
  if (args->ResourceDimension == D3D10DDIRESOURCE_TEXTURE3D
      && (!dxvk::umd::texture3DDesc(*args, miscFlags, volume)
          || !dxvk::umd::texture3DInitialData(*args))) return E_INVALIDARG;
  D3D11_TEXTURE2D_DESC cube = {};
  if (args->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE
      && !(cubeArrays10_1
        ? dxvk::umd::textureCubeArrayDesc10_1(*args, miscFlags, cube)
        : dxvk::umd::textureCubeDesc(*args, miscFlags, cube))) return E_INVALIDARG;
  const bool presentable = args->pPrimaryDesc || (args->BindFlags & D3D10_DDI_BIND_PRESENT) != 0;
  if (presentable && (!device->memory.available() || !runtime.handle
      || args->ResourceDimension != D3D10DDIRESOURCE_TEXTURE2D
      || args->MipLevels != 1 || args->ArraySize != 1
      || !args->SampleDesc.Count
      || args->Usage != D3D10_DDI_USAGE_DEFAULT || args->MapFlags
      || !(args->BindFlags & D3D10_DDI_BIND_RENDER_TARGET)
      || dxvk::umd::presentStorageFormat(args->Format, args->SampleDesc.Count) == DXGI_FORMAT_UNKNOWN
      || (args->SampleDesc.Count > 1 && args->pInitialDataUP))) {
    return DXGI_ERROR_UNSUPPORTED;
  }
  // A shared present surface has a single VidMM identity across both DDIs.
  if (shared && (!sharedSurfaceShape(*args) || !runtime.handle
      || !device->memory.available())) {
    return DXGI_ERROR_UNSUPPORTED;
  }
  try {
    // Reserve the intrusive retirement node before entering any backend or
    // runtime operation. DestroyResource cannot allocate under memory pressure.
    resource->retirement = std::make_unique<ResourceRetirement>();
    std::vector<D3D11_SUBRESOURCE_DATA> initial;
    if (args->pInitialDataUP) {
      initial.resize(size_t(args->MipLevels) * args->ArraySize);
      for (size_t i = 0; i < initial.size(); i++) {
        if (!args->pInitialDataUP[i].pSysMem) return E_INVALIDARG;
        initial[i].pSysMem = args->pInitialDataUP[i].pSysMem;
        initial[i].SysMemPitch = args->pInitialDataUP[i].SysMemPitch;
        initial[i].SysMemSlicePitch = args->pInitialDataUP[i].SysMemSlicePitch;
      }
    }
    auto data = initial.empty() ? nullptr : initial.data();
    HRESULT hr = E_INVALIDARG;
    if (args->ResourceDimension == D3D10DDIRESOURCE_BUFFER && args->MipLevels == 1 && args->ArraySize == 1) {
      D3D11_BUFFER_DESC desc = {};
      desc.ByteWidth = args->pMipInfoList[0].TexelWidth;
      desc.Usage = static_cast<D3D11_USAGE>(args->Usage);
      desc.BindFlags = (args->BindFlags & D3D10_DDI_BIND_PIPELINE_MASK)
        | (allowUav ? D3D11_BIND_UNORDERED_ACCESS : 0);
      desc.CPUAccessFlags = ((args->MapFlags & D3D10_DDI_CPU_ACCESS_READ) ? D3D11_CPU_ACCESS_READ : 0)
                         | ((args->MapFlags & D3D10_DDI_CPU_ACCESS_WRITE) ? D3D11_CPU_ACCESS_WRITE : 0);
      ComPtr<ID3D11Buffer> buffer;
      hr = device->backend->CreateBuffer(&desc, data, &buffer);
      if (hr == S_OK && buffer) {
        resource->buffer = buffer.Get();
        resource->bufferByteWidth = desc.ByteWidth;
        resource->bufferBindFlags = desc.BindFlags;
        resource->bufferMiscFlags = desc.MiscFlags;
      }
      resource->backend = buffer;
    } else if (args->ResourceDimension == D3D10DDIRESOURCE_TEXTURE1D) {
      ComPtr<ID3D11Texture1D> texture;
      hr = device->backend->CreateTexture1D(&oneDimensional, data, &texture);
      resource->backend = texture;
    } else if (args->ResourceDimension == D3D10DDIRESOURCE_TEXTURE3D) {
      ComPtr<ID3D11Texture3D> texture;
      hr = device->backend->CreateTexture3D(&volume, data, &texture);
      resource->backend = texture;
    } else if (args->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE) {
      ComPtr<ID3D11Texture2D> texture;
      hr = device->backend->CreateTexture2D(&cube, data, &texture);
      resource->backend = texture;
    } else if (args->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) {
      D3D11_TEXTURE2D_DESC desc = {};
      desc.Width = args->pMipInfoList[0].TexelWidth;
      desc.Height = args->pMipInfoList[0].TexelHeight;
      desc.MipLevels = args->MipLevels;
      desc.ArraySize = args->ArraySize;
      desc.Format = presentable ? dxvk::umd::presentCacheFormat(args->Format) : args->Format;
      desc.SampleDesc = args->SampleDesc;
      desc.Usage = static_cast<D3D11_USAGE>(args->Usage);
      desc.MiscFlags = miscFlags;
      desc.BindFlags = (args->BindFlags & D3D10_DDI_BIND_PIPELINE_MASK)
        | (allowUav ? D3D11_BIND_UNORDERED_ACCESS : 0);
      desc.CPUAccessFlags = ((args->MapFlags & D3D10_DDI_CPU_ACCESS_READ) ? D3D11_CPU_ACCESS_READ : 0)
                         | ((args->MapFlags & D3D10_DDI_CPU_ACCESS_WRITE) ? D3D11_CPU_ACCESS_WRITE : 0);
      ComPtr<ID3D11Texture2D> texture;
      if (shared || (presentable && desc.SampleDesc.Count == 1))
        hr = dxvk::umd::createSharedTexture(device->backend.Get(), desc, data, &texture);
      else
        hr = device->backend->CreateTexture2D(&desc, data, &texture);
      resource->backend = texture;
    }
    if (hr == S_OK && !resource->backend) hr = E_FAIL;
    // Single-sample flip chains rotate the VidMM backing. Keep the cache
    // beside its views and invalidate it when the runtime changes identity.
    const bool linearBacking = shared || (presentable && args->SampleDesc.Count == 1);
    if (hr == S_OK && presentable && !linearBacking) {
      resource->present = std::make_shared<PresentSurface>();
      hr = device->memory.allocate(resource->present->allocation, runtime.handle,
        args->pMipInfoList[0].TexelWidth, args->pMipInfoList[0].TexelHeight, args->Format, primary.scanout);
      if (FAILED(hr)) resource->backend.Reset();
    }
    if (hr == S_OK && linearBacking) {
      const bool ownerCached = (!shared || primary.scanout) && !capture;
      hr = createSharedResource(device, resource, *args, runtime.handle, primary.scanout, capture, ownerCached);
      if (FAILED(hr)) { resource->shared.reset(); resource->backend.Reset(); }
      else if (presentable) {
        resource->present = std::make_shared<PresentSurface>();
        resource->present->shared = resource->shared;
      }
    }
    return hr == S_OK || FAILED(hr) ? hr : E_FAIL;
  } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    catch (...) { return E_FAIL; }
}
// Creating and opening share one lifetime contract, so they share one body.
// Both receive no DestroyResource when they fail, both publish into runtime
// private storage that a nested callback may reclaim, and both must leave no
// half-built owner behind. Keeping the two paths on the same code is what
// stops them drifting apart on exactly those rules.
template<typename Build>
void publishNewResource(Device* device, D3D10DDI_HRESOURCE out, Build&& build, HANDLE openedResource = nullptr) {
  HRESULT hr = S_OK;
  std::shared_ptr<const char> reservation;
  if (!out.pDrvPrivate || uintptr_t(out.pDrvPrivate) % alignof(Resource)) {
    device->error(E_INVALIDARG); return;
  }
  try {
    reservation = std::make_shared<const char>(0);
    std::lock_guard<std::mutex> lock(resourceStorageMutex);
    if (!resourceStorage.emplace(out.pDrvPrivate,
        ResourceRecord{device, ResourcePhase::Creating, reservation}).second) hr = E_INVALIDARG;
  } catch (const std::bad_alloc&) { hr = E_OUTOFMEMORY; }
    catch (...) { hr = E_FAIL; }
  if (FAILED(hr)) { device->error(hr); return; }
  {
    // Stage every backend/allocation owner locally and publish private storage
    // only when all steps succeeded. No runtime callback runs under the lock.
    Resource staged;
    try { hr = build(&staged); }
    catch (const std::bad_alloc&) { hr = E_OUTOFMEMORY; }
    catch (...) { hr = E_FAIL; }
    if (hr != S_OK && !FAILED(hr)) hr = E_FAIL;
    if (hr == S_OK) {
      std::lock_guard<std::mutex> lock(resourceStorageMutex);
      const auto entry = resourceStorage.find(out.pDrvPrivate);
      if (device->retired || entry == resourceStorage.end() || entry->second.reservation != reservation)
        hr = DXGI_ERROR_DEVICE_REMOVED;
      else {
        if (staged.primaryOutput && !dxvk::umd::writePrimaryFlags(staged.primaryOutput, staged.primaryDriverFlags))
          hr = DXGI_DDI_ERR_UNSUPPORTED;
        else {
          if (openedResource) staged.shared->allocation.completeOpen(openedResource);
          staged.primaryOutput = nullptr;
          new (out.pDrvPrivate) Resource(std::move(staged));
          entry->second.phase = ResourcePhase::Live;
        }
      }
    }
  } // Failed staged owners are fully destroyed before SetError can reenter.
  if (FAILED(hr)) {
    {
      std::lock_guard<std::mutex> lock(resourceStorageMutex);
      const auto entry = resourceStorage.find(out.pDrvPrivate);
      if (entry != resourceStorage.end() && entry->second.reservation == reservation)
        resourceStorage.erase(entry);
    }
    if (!device->retired) device->error(hr);
  }
}
void APIENTRY createResource(D3D10DDI_HDEVICE h,
    const D3D10DDIARG_CREATERESOURCE* args, D3D10DDI_HRESOURCE out,
    D3D10DDI_HRTRESOURCE runtime) {
  auto device = get(h);
  publishNewResource(device, out, [&](Resource* staged) {
    return createResourceData(device, args, staged, runtime);
  });
}
void APIENTRY openResource(D3D10DDI_HDEVICE h, const D3D10DDIARG_OPENRESOURCE* args,
    D3D10DDI_HRESOURCE out, D3D10DDI_HRTRESOURCE runtime) {
  auto device = get(h);
  publishNewResource(device, out, [&](Resource* staged) {
    return openResourceData(device, args, staged);
  }, runtime.handle);
}
void APIENTRY destroyResource(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE resource) {
  {
    std::lock_guard<std::mutex> lock(resourceStorageMutex);
    const auto entry = resourceStorage.find(resource.pDrvPrivate);
    if (entry == resourceStorage.end() || entry->second.owner != get(h)) return;
    const bool live = entry->second.phase == ResourcePhase::Live;
    resourceStorage.erase(entry);
    // Cancel unpublished creation without accessing runtime private storage.
    if (!live) return;
  }
  auto device = get(h);
  auto object = get(resource);
  if (device->pendingVideoCount && object->backend)
    flushPendingVideoDecodes(device, object->backend.Get(), 0, UINT_MAX);
  // Last chance to hand over writes this device made. Destroying the resource
  // does not destroy the surface for whoever else has it open, and after the
  // retirement below there is no live context to publish through. A failure
  // here is the caller's to hear about; the destruction still proceeds.
  // A nested destroy may run inside Resolve's synchronized Lock callback.
  // That handoff already pins this surface and has its staging texture
  // mapped; let it finish rather than remapping the same texture recursively.
  if (object->shared && !object->shared->state.damage.empty()
      && object->shared.get() != device->resolvingShared.load()) {
    const HRESULT hr = dxvk::umd::publishSharedSurface(device->backend.Get(),
      device->context.Get(), device->memory, *object->shared, device->sharedEpoch);
    if (FAILED(hr)) device->error(hr);
  }
  auto retired = std::move(object->retirement);
  retired->resource.emplace(std::move(*object));
  object->~Resource();
  // A runtime callback can destroy a resource inside an outer DDI. Defer
  // COM and allocation release until the outer callback has returned.
  device->service->retire(retired.release());
}

SIZE_T APIENTRY shaderViewSize(D3D10DDI_HDEVICE, const D3D10DDIARG_CREATESHADERRESOURCEVIEW*) {
  return sizeof(ShaderView);
}
// Translate the actual resource dimension, never reinterpret a DDI union.
void APIENTRY createShaderView(D3D10DDI_HDEVICE h,
    const D3D10DDIARG_CREATESHADERRESOURCEVIEW* args,
    D3D10DDI_HSHADERRESOURCEVIEW out, D3D10DDI_HRTSHADERRESOURCEVIEW) {
  auto device = get(h);
  if (!args) { device->error(E_INVALIDARG); return; }
  if (!owned(device, get(args->hDrvResource))) return;
  const auto owner = get(args->hDrvResource);
  auto normalized = *args;
  normalized.Format = dxvk::umd::presentViewFormat(owner->nativeFormat, args->Format);
  args = &normalized;
  if (!dxvk::umd::presentViewAllowed(owner->nativeFormat, args->Format,
      (owner->nativeBindFlags & D3D10_DDI_BIND_PRESENT) != 0)) {
    device->error(E_INVALIDARG); return;
  }
  HRESULT hr;
  {
    auto resource = get(args->hDrvResource)->backend;
    // The view carries the surface, not a pointer back to the resource: a view
    // can outlive its resource DDI, and binding needs the surface after that.
    auto source = get(args->hDrvResource)->shared;
    hr = createViewStorage<ShaderView>(device, out.pDrvPrivate, [&](ShaderView& view) {
      view.shared = source;
      D3D11_SHADER_RESOURCE_VIEW_DESC desc = {};
      if (args->ResourceDimension == D3D10DDIRESOURCE_TEXTURE1D) {
        ComPtr<ID3D11Texture1D> texture;
        if (FAILED(resource.As(&texture))) return E_INVALIDARG;
        D3D11_TEXTURE1D_DESC info = {}; texture->GetDesc(&info);
        if (!dxvk::umd::textureShaderView(*args, info, desc)) return E_INVALIDARG;
      } else if (args->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D
          || args->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE) {
        ComPtr<ID3D11Texture2D> texture;
        if (FAILED(resource.As(&texture))) return E_INVALIDARG;
        D3D11_TEXTURE2D_DESC info = {}; texture->GetDesc(&info);
        if (!dxvk::umd::textureShaderView(*args, info, desc)) return E_INVALIDARG;
        if ((owner->nativeBindFlags & D3D11_DDI_BIND_DECODER)
            && args->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) {
          view.videoResource = resource.Get();
          if (desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY) {
            view.videoFirstSlice = desc.Texture2DArray.FirstArraySlice;
            view.videoSliceCount = desc.Texture2DArray.ArraySize;
          } else {
            view.videoFirstSlice = 0;
            view.videoSliceCount = 1;
          }
        }
      } else if (args->ResourceDimension == D3D10DDIRESOURCE_TEXTURE3D) {
        ComPtr<ID3D11Texture3D> texture;
        if (FAILED(resource.As(&texture))) return E_INVALIDARG;
        D3D11_TEXTURE3D_DESC info = {}; texture->GetDesc(&info);
        if (!dxvk::umd::textureShaderView(*args, info, desc)) return E_INVALIDARG;
      } else return E_INVALIDARG;
      return device->backend->CreateShaderResourceView(resource.Get(), &desc, &view.backend);
    });
  }
  device->error(hr);
}
void APIENTRY destroyShaderView(D3D10DDI_HDEVICE h, D3D10DDI_HSHADERRESOURCEVIEW object) {
  auto view = get(object);
  if (!view || view->owner != get(h)) { get(h)->error(E_INVALIDARG); return; }
  retireChild(get(h), view, view->backend);
}
void APIENTRY generateMips(D3D10DDI_HDEVICE h, D3D10DDI_HSHADERRESOURCEVIEW object) {
  auto device = get(h); auto view = get(object);
  if (!view || view->owner != device || !view->backend) {
    device->error(E_INVALIDARG); return;
  }
  ComPtr<ID3D11Resource> resource;
  view->backend->GetResource(&resource);
  D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
  if (resource) resource->GetType(&dimension);
  D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc = {}; view->backend->GetDesc(&viewDesc);
  HRESULT hr = E_INVALIDARG;
  if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D) {
    ComPtr<ID3D11Texture1D> texture;
    if (FAILED(resource.As(&texture))) { device->error(E_INVALIDARG); return; }
    D3D11_TEXTURE1D_DESC desc = {}; texture->GetDesc(&desc);
    hr = dxvk::umd::mipGenerationStatus(desc, viewDesc);
  } else if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(resource.As(&texture))) { device->error(E_INVALIDARG); return; }
    D3D11_TEXTURE2D_DESC desc = {}; texture->GetDesc(&desc);
    hr = dxvk::umd::mipGenerationStatus(desc, viewDesc);
  } else if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
    ComPtr<ID3D11Texture3D> texture;
    if (FAILED(resource.As(&texture))) { device->error(E_INVALIDARG); return; }
    D3D11_TEXTURE3D_DESC desc = {}; texture->GetDesc(&desc);
    hr = dxvk::umd::mipGenerationStatus(desc, viewDesc);
  }
  if (FAILED(hr)) { device->error(hr); return; }
  try {
    UINT support = 0;
    hr = device->backend->CheckFormatSupport(viewDesc.Format, &support);
    if (FAILED(hr)) { device->error(hr); return; }
    if (!(support & D3D11_FORMAT_SUPPORT_MIP_AUTOGEN)) {
      device->error(E_INVALIDARG); return;
    }
    // Keep view-local mip semantics even on backends which mishandle 1D
    // array offsets. The helper uses ordered GPU copies, never CPU texels.
    device->error(dxvk::umd::generateViewMips(
      device->backend.Get(), device->context.Get(), view->backend.Get()));
  } catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
    catch (...) { device->error(E_FAIL); }
}
template<dxvk::umd::ShaderStage Stage>
void APIENTRY setShaderResources(D3D10DDI_HDEVICE h, UINT start, UINT count,
    const D3D10DDI_HSHADERRESOURCEVIEW* objects) {
  auto device = get(h);
  constexpr UINT slots = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
  if (start > slots || count > slots - start || (count && !objects)) { device->error(E_INVALIDARG); return; }
  ID3D11ShaderResourceView* views[slots] = {};
  for (UINT i = 0; i < count; i++) {
    auto view = get(objects[i]);
    if (view && (view->owner != device || !view->backend)) { device->error(E_INVALIDARG); return; }
    views[i] = view ? view->backend.Get() : nullptr;
  }
  // Record which slots a shared surface now occupies, so a draw refreshes what
  // it samples instead of sweeping every surface the device holds. The high
  // watermark keeps that per-draw scan proportional to what was ever bound.
  auto& bound = device->boundShared[unsigned(Stage)];
  auto& high = device->boundSharedHigh[unsigned(Stage)];
  auto& vbound = device->boundVideo[unsigned(Stage)];
  auto& vhigh = device->boundVideoHigh[unsigned(Stage)];
  for (UINT i = 0; i < count; i++) {
    auto view = get(objects[i]);
    bound[start + i] = view ? view->shared : nullptr;
    if (bound[start + i] && start + i >= high) high = start + i + 1;
    if (view && view->videoResource) {
      vbound[start + i] = {view->videoResource, view->videoFirstSlice, view->videoSliceCount};
      if (start + i >= vhigh) vhigh = start + i + 1;
    } else {
      vbound[start + i] = {};
    }
  }
  try {
    if constexpr (Stage == dxvk::umd::ShaderStage::Vertex) device->context->VSSetShaderResources(start, count, views);
    else if constexpr (Stage == dxvk::umd::ShaderStage::Geometry) device->context->GSSetShaderResources(start, count, views);
    else if constexpr (Stage == dxvk::umd::ShaderStage::Hull) device->context->HSSetShaderResources(start, count, views);
    else if constexpr (Stage == dxvk::umd::ShaderStage::Domain) device->context->DSSetShaderResources(start, count, views);
    else if constexpr (Stage == dxvk::umd::ShaderStage::Compute) device->context->CSSetShaderResources(start, count, views);
    else device->context->PSSetShaderResources(start, count, views);
  } catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
    catch (...) { device->error(E_FAIL); }
}
SIZE_T APIENTRY samplerSize(D3D10DDI_HDEVICE, const D3D10_DDI_SAMPLER_DESC*) { return sizeof(Sampler); }
void APIENTRY createSampler(D3D10DDI_HDEVICE h, const D3D10_DDI_SAMPLER_DESC* args,
    D3D10DDI_HSAMPLER out, D3D10DDI_HRTSAMPLER) {
  auto device = get(h);
  if (!out.pDrvPrivate) { device->error(E_INVALIDARG); return; }
  auto sampler = new (out.pDrvPrivate) Sampler(); sampler->owner = device;
  if (!args) { device->error(E_INVALIDARG); return; }
  D3D11_SAMPLER_DESC desc = {};
  desc.Filter = static_cast<D3D11_FILTER>(args->Filter);
  desc.AddressU = static_cast<D3D11_TEXTURE_ADDRESS_MODE>(args->AddressU);
  desc.AddressV = static_cast<D3D11_TEXTURE_ADDRESS_MODE>(args->AddressV);
  desc.AddressW = static_cast<D3D11_TEXTURE_ADDRESS_MODE>(args->AddressW);
  desc.MipLODBias = args->MipLODBias; desc.MaxAnisotropy = args->MaxAnisotropy;
  desc.ComparisonFunc = static_cast<D3D11_COMPARISON_FUNC>(args->ComparisonFunc);
  for (unsigned i = 0; i < 4; i++) desc.BorderColor[i] = args->BorderColor[i];
  desc.MinLOD = args->MinLOD; desc.MaxLOD = args->MaxLOD;
  createChildBackend(device, sampler, [&] { return device->backend->CreateSamplerState(&desc, &sampler->backend); });
}
void APIENTRY destroySampler(D3D10DDI_HDEVICE h, D3D10DDI_HSAMPLER object) {
  auto sampler = get(object);
  if (!sampler || sampler->owner != get(h)) { get(h)->error(E_INVALIDARG); return; }
  retireChild(get(h), sampler, sampler->backend);
}
template<dxvk::umd::ShaderStage Stage>
void APIENTRY setSamplers(D3D10DDI_HDEVICE h, UINT start, UINT count, const D3D10DDI_HSAMPLER* objects) {
  auto device = get(h);
  constexpr UINT slots = D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT;
  if (start > slots || count > slots - start || (count && !objects)) { device->error(E_INVALIDARG); return; }
  ID3D11SamplerState* samplers[slots] = {};
  for (UINT i = 0; i < count; i++) {
    auto sampler = get(objects[i]);
    if (sampler && (sampler->owner != device || !sampler->backend)) { device->error(E_INVALIDARG); return; }
    samplers[i] = sampler ? sampler->backend.Get() : nullptr;
  }
  try {
    if constexpr (Stage == dxvk::umd::ShaderStage::Vertex) device->context->VSSetSamplers(start, count, samplers);
    else if constexpr (Stage == dxvk::umd::ShaderStage::Geometry) device->context->GSSetSamplers(start, count, samplers);
    else if constexpr (Stage == dxvk::umd::ShaderStage::Hull) device->context->HSSetSamplers(start, count, samplers);
    else if constexpr (Stage == dxvk::umd::ShaderStage::Domain) device->context->DSSetSamplers(start, count, samplers);
    else if constexpr (Stage == dxvk::umd::ShaderStage::Compute) device->context->CSSetSamplers(start, count, samplers);
    else device->context->PSSetSamplers(start, count, samplers);
  } catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
    catch (...) { device->error(E_FAIL); }
}
SIZE_T APIENTRY targetSize(D3D10DDI_HDEVICE, const D3D10DDIARG_CREATERENDERTARGETVIEW*) {
  return sizeof(RenderTarget);
}
// Stage the actual texture target and its retirement owner together.
template<bool CubeArrays>
void APIENTRY createTargetForInterface(D3D10DDI_HDEVICE h,
    const D3D10DDIARG_CREATERENDERTARGETVIEW* args,
    D3D10DDI_HRENDERTARGETVIEW out, D3D10DDI_HRTRENDERTARGETVIEW) {
  auto device = get(h);
  if (!args) { device->error(E_INVALIDARG); return; }
  if (!owned(device, get(args->hDrvResource))) return;
  const auto owner = get(args->hDrvResource);
  auto normalized = *args;
  normalized.Format = dxvk::umd::presentViewFormat(owner->nativeFormat, args->Format);
  args = &normalized;
  if (!dxvk::umd::presentViewAllowed(owner->nativeFormat, args->Format,
      (owner->nativeBindFlags & D3D10_DDI_BIND_PRESENT) != 0)) {
    device->error(E_INVALIDARG); return;
  }
  HRESULT hr;
  {
    auto resource = get(args->hDrvResource)->backend;
    auto source = get(args->hDrvResource)->shared;
    hr = createViewStorage<RenderTarget>(device, out.pDrvPrivate, [&](RenderTarget& target) {
      target.shared = source;
      D3D11_RENDER_TARGET_VIEW_DESC desc = {};
      if (args->ResourceDimension == D3D10DDIRESOURCE_TEXTURE1D) {
        ComPtr<ID3D11Texture1D> texture;
        if (FAILED(resource.As(&texture))) return E_INVALIDARG;
        D3D11_TEXTURE1D_DESC info = {}; texture->GetDesc(&info);
        if (!dxvk::umd::textureTargetView(*args, info, desc)) return E_INVALIDARG;
      } else if (args->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D
          || args->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE) {
        ComPtr<ID3D11Texture2D> texture;
        if (FAILED(resource.As(&texture))) return E_INVALIDARG;
        D3D11_TEXTURE2D_DESC info = {}; texture->GetDesc(&info);
        if constexpr (CubeArrays) {
          if (args->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE) {
            if (!dxvk::umd::cubeArrayTargetViewDesc(args->TexCube, args->Format, info, desc)) return E_INVALIDARG;
          } else if (!dxvk::umd::textureTargetView(*args, info, desc)) return E_INVALIDARG;
        } else if (!dxvk::umd::textureTargetView(*args, info, desc)) return E_INVALIDARG;
      } else if (args->ResourceDimension == D3D10DDIRESOURCE_TEXTURE3D) {
        ComPtr<ID3D11Texture3D> texture;
        if (FAILED(resource.As(&texture))) return E_INVALIDARG;
        D3D11_TEXTURE3D_DESC info = {}; texture->GetDesc(&info);
        if (!dxvk::umd::textureTargetView(*args, info, desc)) return E_INVALIDARG;
      } else return E_INVALIDARG;
      target.format = desc.Format;
      return device->backend->CreateRenderTargetView(resource.Get(), &desc, &target.backend);
    });
  }
  device->error(hr);
}
void APIENTRY createTarget(D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATERENDERTARGETVIEW* args,
    D3D10DDI_HRENDERTARGETVIEW out, D3D10DDI_HRTRENDERTARGETVIEW runtime) {
  createTargetForInterface<false>(h, args, out, runtime);
}
void APIENTRY createTargetCubeArrays(D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATERENDERTARGETVIEW* args,
    D3D10DDI_HRENDERTARGETVIEW out, D3D10DDI_HRTRENDERTARGETVIEW runtime) {
  createTargetForInterface<true>(h, args, out, runtime);
}
void APIENTRY destroyTarget(D3D10DDI_HDEVICE h, D3D10DDI_HRENDERTARGETVIEW target) {
  auto object = get(target);
  if (!object || object->owner != get(h)) { get(h)->error(E_INVALIDARG); return; }
  retireChild(get(h), object, object->backend);
}
void APIENTRY clearTarget(D3D10DDI_HDEVICE h, D3D10DDI_HRENDERTARGETVIEW target, FLOAT color[4]) {
  auto device = get(h);
  if (!owned(device, get(target))) return;
  auto surface = get(target)->shared;
  if (surface && surface->allocation.layout() && surface->allocation.layout()->format == QCDX_FORMAT_NV12
      && !readSharedSurface(device, surface)) return; // A planar RTV clears only one plane.
  device->context->ClearRenderTargetView(get(target)->backend.Get(), color);
  wroteSharedSurface(device, surface);
}
SIZE_T APIENTRY depthViewSize(D3D10DDI_HDEVICE, const D3D10DDIARG_CREATEDEPTHSTENCILVIEW*) {
  return sizeof(DepthView);
}
// Keep depth view creation atomic for each supported texture dimension.
template<bool CubeArrays>
void APIENTRY createDepthViewForInterface(D3D10DDI_HDEVICE h,
    const D3D10DDIARG_CREATEDEPTHSTENCILVIEW* args,
    D3D10DDI_HDEPTHSTENCILVIEW out, D3D10DDI_HRTDEPTHSTENCILVIEW) {
  auto device = get(h);
  if (!args) { device->error(E_INVALIDARG); return; }
  if (!owned(device, get(args->hDrvResource))) return;
  HRESULT hr;
  {
    auto resource = get(args->hDrvResource)->backend;
    hr = createViewStorage<DepthView>(device, out.pDrvPrivate, [&](DepthView& view) {
      D3D11_DEPTH_STENCIL_VIEW_DESC desc = {}; desc.Format = args->Format;
      if (args->ResourceDimension == D3D10DDIRESOURCE_TEXTURE1D) {
        ComPtr<ID3D11Texture1D> texture;
        if (FAILED(resource.As(&texture))) return E_INVALIDARG;
        D3D11_TEXTURE1D_DESC info = {}; texture->GetDesc(&info);
        if (!dxvk::umd::textureDepthView(*args, info, desc)) return E_INVALIDARG;
      } else if (args->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE) {
        ComPtr<ID3D11Texture2D> texture;
        if (FAILED(resource.As(&texture))) return E_INVALIDARG;
        D3D11_TEXTURE2D_DESC info = {}; texture->GetDesc(&info);
        if constexpr (CubeArrays) {
          if (!dxvk::umd::cubeArrayDepthViewDesc(args->TexCube, args->Format, 0, info, desc)) return E_INVALIDARG;
        } else if (!dxvk::umd::textureCubeDepthView(*args, info, desc)) return E_INVALIDARG;
      } else if (args->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) {
        ComPtr<ID3D11Texture2D> texture;
        if (FAILED(resource.As(&texture))) return E_INVALIDARG;
        D3D11_TEXTURE2D_DESC info = {}; texture->GetDesc(&info);
        if (!(info.BindFlags & D3D11_BIND_DEPTH_STENCIL) ||
            !info.SampleDesc.Count || args->Tex2D.MipSlice >= info.MipLevels ||
            !dxvk::umd::viewRange(args->Tex2D.FirstArraySlice, args->Tex2D.ArraySize, info.ArraySize))
          return E_INVALIDARG;
        if (info.SampleDesc.Count > 1) {
          if (args->Tex2D.MipSlice) return E_INVALIDARG;
          desc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY;
          desc.Texture2DMSArray.FirstArraySlice = args->Tex2D.FirstArraySlice;
          desc.Texture2DMSArray.ArraySize = args->Tex2D.ArraySize;
        } else {
          desc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
          desc.Texture2DArray.MipSlice = args->Tex2D.MipSlice;
          desc.Texture2DArray.FirstArraySlice = args->Tex2D.FirstArraySlice;
          desc.Texture2DArray.ArraySize = args->Tex2D.ArraySize;
        }
      } else return E_INVALIDARG;
      return device->backend->CreateDepthStencilView(resource.Get(), &desc, &view.backend);
    });
  }
  device->error(hr);
}
void APIENTRY createDepthView(D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATEDEPTHSTENCILVIEW* args,
    D3D10DDI_HDEPTHSTENCILVIEW out, D3D10DDI_HRTDEPTHSTENCILVIEW runtime) {
  createDepthViewForInterface<false>(h, args, out, runtime);
}
void APIENTRY destroyDepthView(D3D10DDI_HDEVICE h, D3D10DDI_HDEPTHSTENCILVIEW object) {
  auto view = get(object);
  if (!view || view->owner != get(h)) { get(h)->error(E_INVALIDARG); return; }
  retireChild(get(h), view, view->backend);
}
void APIENTRY clearDepthView(D3D10DDI_HDEVICE h, D3D10DDI_HDEPTHSTENCILVIEW object,
    UINT flags, FLOAT depth, UINT8 stencil) {
  auto device = get(h); auto view = get(object);
  if (!view || view->owner != device || !view->backend
      || (flags & ~(D3D10_DDI_CLEAR_DEPTH | D3D10_DDI_CLEAR_STENCIL))) {
    device->error(E_INVALIDARG); return;
  }
  const UINT apiFlags = ((flags & D3D10_DDI_CLEAR_DEPTH) ? D3D11_CLEAR_DEPTH : 0)
                      | ((flags & D3D10_DDI_CLEAR_STENCIL) ? D3D11_CLEAR_STENCIL : 0);
  try { if (apiFlags) device->context->ClearDepthStencilView(view->backend.Get(), apiFlags, depth, stencil); }
  catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
  catch (...) { device->error(E_FAIL); }
}
void APIENTRY copyResource(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE dst, D3D10DDI_HRESOURCE src) {
  auto device = get(h);
  if (!owned(device, get(dst)) || !owned(device, get(src))) return;
  if (!dxvk::umd::resourceCopyCompatible(get(dst)->backend.Get(), get(src)->backend.Get())) {
    device->error(E_INVALIDARG); return;
  }
  if (device->pendingVideoCount) {
    if (!flushPendingVideoDecodes(device, get(src)->backend.Get(), 0, UINT_MAX)
        || !flushPendingVideoDecodes(device, get(dst)->backend.Get(), 0, UINT_MAX))
      return;
  }
  if (!readSharedSurface(device, get(src)->shared)) return;
  device->context->CopyResource(get(dst)->backend.Get(), get(src)->backend.Get());
  // CopyResource replaces the destination entirely.
  wroteSharedSurface(device, get(dst)->shared);
}

void APIENTRY resolveResource(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE dst, UINT dstIndex,
    D3D10DDI_HRESOURCE src, UINT srcIndex, DXGI_FORMAT format) {
  auto device = get(h);
  if (!owned(device, get(dst)) || !owned(device, get(src))) return;
  ComPtr<ID3D11Texture2D> destination, source;
  if (FAILED(get(dst)->backend.As(&destination)) || FAILED(get(src)->backend.As(&source))) {
    device->error(E_INVALIDARG); return;
  }
  D3D11_TEXTURE2D_DESC dstDesc = {}, srcDesc = {};
  destination->GetDesc(&dstDesc); source->GetDesc(&srcDesc);
  if (!dxvk::umd::resolveSubresources(dstDesc, dstIndex, srcDesc, srcIndex, format)) {
    device->error(E_INVALIDARG); return;
  }
  try {
    UINT support = 0;
    const HRESULT hr = device->backend->CheckFormatSupport(format, &support);
    if (FAILED(hr)) { device->error(hr); return; }
    if (!(support & D3D11_FORMAT_SUPPORT_MULTISAMPLE_RESOLVE)) {
      device->error(DXGI_ERROR_UNSUPPORTED); return;
    }
    device->context->ResolveSubresource(destination.Get(), dstIndex, source.Get(), srcIndex, format);
    wroteSharedSurface(device, get(dst)->shared);
  } catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
    catch (...) { device->error(E_FAIL); }
}

void APIENTRY checkFormat(D3D10DDI_HDEVICE h, DXGI_FORMAT format, UINT* output) {
  auto device = get(h);
  try {
    const HRESULT hr = dxvk::umd::queryNativeFormatCaps(format, output,
      [&](DXGI_FORMAT queried, UINT* support) { return device->backend->CheckFormatSupport(queried, support); });
    device->error(hr);
  } catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
    catch (...) { device->error(E_FAIL); }
}

void APIENTRY checkMultisample(D3D10DDI_HDEVICE h, DXGI_FORMAT format, UINT count, UINT* output) {
  auto device = get(h);
  try {
    const HRESULT hr = dxvk::umd::queryNativeMultisampleLevels(device->backend.Get(), format, count, output);
    device->error(hr);
  }
  catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
  catch (...) { device->error(E_FAIL); }
}

struct SubresourceInfo {
  UINT width = 0, height = 1, depth = 1, texelBytes = 1;
  UINT blockBytes = 0;
  UINT samples = 1, quality = 0;
  bool cube = false;
  D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  D3D11_USAGE usage = D3D11_USAGE_DEFAULT;
  UINT bindings = 0;
};
bool subresourceInfo(Resource* resource, UINT index, SubresourceInfo& info,
    bool allowBlockCompressed = false, bool allowMultisampledColorCopy = false,
    bool allowDepthStencilCopy = false) {
  resource->backend->GetType(&info.dimension);
  if (info.dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
    if (index) return false;
    ComPtr<ID3D11Buffer> buffer;
    if (FAILED(resource->backend.As(&buffer))) return false;
    D3D11_BUFFER_DESC desc = {}; buffer->GetDesc(&desc);
    info.width = desc.ByteWidth; info.usage = desc.Usage; info.bindings = desc.BindFlags;
    return true;
  }
  if (info.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D) {
    ComPtr<ID3D11Texture1D> texture;
    if (FAILED(resource->backend.As(&texture))) return false;
    D3D11_TEXTURE1D_DESC desc = {}; texture->GetDesc(&desc);
    if (!desc.MipLevels || index / desc.MipLevels >= desc.ArraySize ||
        index % desc.MipLevels >= D3D11_REQ_MIP_LEVELS) return false;
    info.width = std::max(1u, desc.Width >> (index % desc.MipLevels));
    info.height = 1;
    info.format = desc.Format; info.usage = desc.Usage; info.bindings = desc.BindFlags;
    info.texelBytes = dxvk::umd::transferTexelBytes(info.format);
    if (!info.texelBytes && allowDepthStencilCopy)
      info.texelBytes = dxvk::umd::depthStencilCopyBytes(info.format);
    return info.texelBytes != 0;
  }
  if (info.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(resource->backend.As(&texture))) return false;
    D3D11_TEXTURE2D_DESC desc = {}; texture->GetDesc(&desc);
    if (!desc.MipLevels || index / desc.MipLevels >= desc.ArraySize || !desc.SampleDesc.Count
        || (desc.SampleDesc.Count != 1 && (!allowMultisampledColorCopy || desc.MipLevels != 1)))
      return false;
    const UINT mip = index % desc.MipLevels;
    if (mip >= D3D11_REQ_MIP_LEVELS) return false;
    info.width = desc.Width >> mip; if (!info.width) info.width = 1;
    info.height = desc.Height >> mip; if (!info.height) info.height = 1;
    info.format = desc.Format; info.usage = desc.Usage; info.bindings = desc.BindFlags;
    info.samples = desc.SampleDesc.Count; info.quality = desc.SampleDesc.Quality;
    info.cube = (desc.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) != 0;
    info.texelBytes = dxvk::umd::transferTexelBytes(info.format);
    if (!info.texelBytes && allowDepthStencilCopy)
      info.texelBytes = dxvk::umd::depthStencilCopyBytes(info.format);
    // BC metadata is opt-in. Uploads and regional copies each validate their
    // own byte span or source/destination block geometry.
    if (allowBlockCompressed) info.blockBytes = dxvk::umd::transferBlockBytes(info.format);
    return info.texelBytes != 0 || info.blockBytes != 0 || dxvk::umd::planar420SampleBytes(info.format);
  }
  if (info.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
    ComPtr<ID3D11Texture3D> texture;
    if (FAILED(resource->backend.As(&texture))) return false;
    D3D11_TEXTURE3D_DESC desc = {}; texture->GetDesc(&desc);
    dxvk::umd::VolumeExtent extent;
    if (index >= desc.MipLevels || index >= D3D11_REQ_MIP_LEVELS
        || !dxvk::umd::volumeMipExtent({desc.Width, desc.Height, desc.Depth}, index, extent)) return false;
    info.width = extent.width; info.height = extent.height; info.depth = extent.depth;
    info.format = desc.Format; info.usage = desc.Usage; info.bindings = desc.BindFlags;
    info.texelBytes = dxvk::umd::transferTexelBytes(info.format);
    return info.texelBytes != 0;
  }
  return false;
}
bool subresourceBox(const SubresourceInfo& info, const D3D10_DDI_BOX* input, D3D11_BOX& box) {
  if (input && (input->left < 0 || input->top < 0 || input->front < 0 ||
      input->right < 0 || input->bottom < 0 || input->back < 0)) return false;
  const uint64_t width = info.blockBytes ? dxvk::umd::physicalBlockExtent(info.width) : info.width;
  const uint64_t height = info.blockBytes ? dxvk::umd::physicalBlockExtent(info.height) : info.height;
  if (!input && (width > UINT32_MAX || height > UINT32_MAX)) return false;
  box = input ? D3D11_BOX{UINT(input->left), UINT(input->top), UINT(input->front),
                         UINT(input->right), UINT(input->bottom), UINT(input->back)}
              : D3D11_BOX{0, 0, 0, UINT(width), UINT(height), info.depth};
  return box.left <= box.right && box.top <= box.bottom && box.front <= box.back
      && box.right <= width && box.bottom <= height && box.back <= info.depth;
}
void APIENTRY copyRegion1(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE dst, UINT dstIndex,
    UINT x, UINT y, UINT z, D3D10DDI_HRESOURCE src, UINT srcIndex, const D3D10_DDI_BOX* input, UINT flags) {
  auto device = get(h);
  if (!owned(device, get(dst)) || !owned(device, get(src))) return;
  // The DDI defines reversed as well as equal bounds as an empty no-op.
  // Preserve the destination and shared ownership state before any geometry
  // checks; the runtime still supplies valid owned resource handles.
  if (input && (input->left >= input->right || input->top >= input->bottom || input->front >= input->back)) return;
  SubresourceInfo source, destination; D3D11_BOX box;
  if (!subresourceInfo(get(src), srcIndex, source, true, true, true)
      || !subresourceInfo(get(dst), dstIndex, destination, true, true, true)
      || source.dimension != destination.dimension || !dxvk::umd::copyFormatsCompatible(destination.format, source.format)
      || !dxvk::umd::depthStencilRegionCopyContract(
          (source.bindings & D3D11_BIND_DEPTH_STENCIL) != 0,
          (destination.bindings & D3D11_BIND_DEPTH_STENCIL) != 0,
          device->nativeTable11 || device->featureLevel >= D3D_FEATURE_LEVEL_10_1,
          source.samples, destination.samples,
          input != nullptr, x, y, z, source.cube, destination.cube)
      || !dxvk::umd::sampleRegionCopyContract({source.width, source.height, source.samples, source.quality},
          {destination.width, destination.height, destination.samples, destination.quality}, input != nullptr, x, y, z)
      || destination.usage == D3D11_USAGE_IMMUTABLE || !subresourceBox(source, input, box)) {
    device->error(E_INVALIDARG); return;
  }
  if (box.left == box.right || box.top == box.bottom || box.front == box.back) return;
  const bool blockCopy = source.blockBytes || destination.blockBytes;
  const UINT srcElemBytes = source.blockBytes ? source.blockBytes : source.texelBytes;
  const UINT dstElemBytes = destination.blockBytes ? destination.blockBytes : destination.texelBytes;
  if ((dxvk::umd::planar420SampleBytes(source.format) && ((x | y | box.left | box.right | box.top | box.bottom) & 1))
      || (!device->context1 && get(src)->backend.Get() == get(dst)->backend.Get() && srcIndex == dstIndex)
      || (blockCopy
        && (source.dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D
          || srcElemBytes != dstElemBytes || source.samples != 1 || destination.samples != 1
          || !dxvk::umd::copyBlockRegion2D(source.width, source.height, destination.width, destination.height,
              {box.left, box.top, box.right, box.bottom}, x, y, source.blockBytes, destination.blockBytes)))
      || (blockCopy ? z != 0
        : !dxvk::umd::volumeCopyFits({destination.width, destination.height, destination.depth}, x, y, z,
            {box.right - box.left, box.bottom - box.top, box.back - box.front}))) {
    device->error(E_INVALIDARG); return;
  }
  if (device->pendingVideoCount) {
    if (!flushPendingVideoDecodes(device, get(src)->backend.Get(), srcIndex, 1)
        || !flushPendingVideoDecodes(device, get(dst)->backend.Get(), dstIndex, 1))
      return;
  }
  if (!readSharedSurface(device, get(src)->shared, {box.left, box.top, box.right, box.bottom})) return;
  const bool replacesDestination = !x && !y && !z
    && box.right - box.left == destination.width && box.bottom - box.top == destination.height
    && box.back - box.front == destination.depth;
  if (replacesDestination) wroteSharedSurface(device, get(dst)->shared);
  else if (!wroteSharedRegion(device, get(dst)->shared,
      {x, y, x + (box.right - box.left), y + (box.bottom - box.top)})) return;
  try {
    if (source.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D
        && source.format != destination.format
        && (source.format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP
          || destination.format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP)) {
      // WARP removes its device on a legal direct 3D R9/UINT-or-SINT region
      // copy. Reinterpret the complete source into the destination format
      // first, then copy the unchanged box between identical formats.
      ComPtr<ID3D11Texture3D> texture, bridge;
      HRESULT hr = get(src)->backend.As(&texture);
      if (FAILED(hr)) { device->error(hr); return; }
      D3D11_TEXTURE3D_DESC desc = {}; texture->GetDesc(&desc);
      desc.Format = destination.format;
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.BindFlags = 0; desc.CPUAccessFlags = 0; desc.MiscFlags = 0;
      hr = device->backend->CreateTexture3D(&desc, nullptr, &bridge);
      if (FAILED(hr)) { device->error(hr); return; }
      device->context->CopyResource(bridge.Get(), texture.Get());
      device->context->CopySubresourceRegion(get(dst)->backend.Get(), dstIndex, x, y, z,
        bridge.Get(), srcIndex, input ? &box : nullptr);
      return;
    }
    if (device->context1)
      device->context1->CopySubresourceRegion1(get(dst)->backend.Get(), dstIndex, x, y, z,
        get(src)->backend.Get(), srcIndex, input ? &box : nullptr, flags);
    else
      device->context->CopySubresourceRegion(get(dst)->backend.Get(), dstIndex, x, y, z,
        get(src)->backend.Get(), srcIndex, input ? &box : nullptr);
  } catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
    catch (...) { device->error(E_FAIL); }
}
void APIENTRY copyRegion(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE dst, UINT dstIndex,
    UINT x, UINT y, UINT z, D3D10DDI_HRESOURCE src, UINT srcIndex, const D3D10_DDI_BOX* box) {
  copyRegion1(h, dst, dstIndex, x, y, z, src, srcIndex, box, 0);
}
void APIENTRY updateResource1(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE dst, UINT index,
    const D3D10_DDI_BOX* input, const void* source, UINT rowPitch, UINT depthPitch, UINT flags) {
  auto device = get(h);
  if (!owned(device, get(dst))) return;
  if (input && (input->left >= input->right || input->top >= input->bottom
      || input->front >= input->back)) return;
  SubresourceInfo destination; D3D11_BOX box;
  if (!subresourceInfo(get(dst), index, destination, true) || destination.usage != D3D11_USAGE_DEFAULT
      || (destination.bindings & D3D11_BIND_DEPTH_STENCIL)
      || !subresourceBox(destination, input, box)
      || (input && (destination.bindings & D3D11_BIND_CONSTANT_BUFFER) && (!device->context1 || ((box.left | box.right) & 15)))) {
    device->error(E_INVALIDARG); return;
  }
  if (box.left == box.right || box.top == box.bottom || box.front == box.back) return;
  uint64_t requiredBytes = 0;
  // Do not assume RGBA8. Validate the last byte on both 32-bit and 64-bit
  // callers before the backend can read rows from runtime-owned source data.
  const uint64_t addressable = source
    ? uint64_t(UINTPTR_MAX) - reinterpret_cast<uintptr_t>(source) + 1 : 0;
  const UINT height = box.bottom - box.top;
  const UINT planarSampleBytes = dxvk::umd::planar420SampleBytes(destination.format);
  if (planarSampleBytes && ((box.left | box.top | box.right | box.bottom) & 1)) { device->error(E_INVALIDARG); return; }
  const bool validSpan = planarSampleBytes
    ? dxvk::umd::uploadSpan(box.right - box.left, height + height / 2, planarSampleBytes, rowPitch, true, addressable, requiredBytes)
    : destination.blockBytes
    ? dxvk::umd::uploadBlockSpan(destination.width, destination.height,
        {box.left, box.top, box.right, box.bottom}, destination.blockBytes,
        rowPitch, addressable, requiredBytes)
    : destination.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D
    ? dxvk::umd::uploadVolumeSpan({box.right - box.left, box.bottom - box.top, box.back - box.front},
        destination.texelBytes, rowPitch, depthPitch, addressable, requiredBytes)
    : dxvk::umd::uploadSpan(box.right - box.left, box.bottom - box.top, destination.texelBytes,
        rowPitch, destination.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D, addressable, requiredBytes);
  if (!source || !validSpan) {
    device->error(E_INVALIDARG); return;
  }
  const bool replacesDestination = !box.left && !box.top && !box.front
    && box.right == destination.width && box.bottom == destination.height && box.back == destination.depth;
  if (replacesDestination) wroteSharedSurface(device, get(dst)->shared);
  else if (!wroteSharedRegion(device, get(dst)->shared, {box.left, box.top, box.right, box.bottom})) return;
  try {
    if (device->context1) device->context1->UpdateSubresource1(get(dst)->backend.Get(), index, input ? &box : nullptr,
      source, rowPitch, depthPitch, flags);
    else device->context->UpdateSubresource(get(dst)->backend.Get(), index, input ? &box : nullptr,
      source, rowPitch, depthPitch);
  } catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
    catch (...) { device->error(E_FAIL); }
}
void APIENTRY updateResource(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE dst, UINT index,
    const D3D10_DDI_BOX* input, const void* source, UINT rowPitch, UINT depthPitch) {
  updateResource1(h, dst, index, input, source, rowPitch, depthPitch, 0);
}
void APIENTRY mapResource(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE resource,
    UINT subresource, D3D10_DDI_MAP type, UINT flags, D3D10DDI_MAPPED_SUBRESOURCE* out) {
  auto device = get(h);
  if (!out) { device->error(E_INVALIDARG); return; }
  *out = {};
  if (!owned(device, get(resource))) return;
  if (device->pendingVideoCount
      && !flushPendingVideoDecodes(device, get(resource)->backend.Get(), subresource, 1))
    return;
  D3D11_RESOURCE_DIMENSION dimension;
  get(resource)->backend->GetType(&dimension);
  SubresourceInfo volume;
  if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D
      && !subresourceInfo(get(resource), subresource, volume)) { device->error(E_INVALIDARG); return; }
  try {
    device->error(dxvk::umd::mapSubresource(type, flags, out,
      [&](D3D11_MAP apiType, UINT apiFlags, D3D11_MAPPED_SUBRESOURCE* mapped) {
        auto src = get(resource);
        if (src->decoderBuffer != D3D11_1DDI_VIDEO_DECODER_BUFFER_UNKNOWN
            && (apiType == D3D11_MAP_WRITE_DISCARD || apiType == D3D11_MAP_WRITE_NO_OVERWRITE))
          apiType = D3D11_MAP_WRITE;
        return device->context->Map(src->backend.Get(), subresource, apiType, apiFlags, mapped);
      }));
  } catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
    catch (...) { device->error(E_FAIL); }
}
BOOL APIENTRY isStagingBusy(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE resource) {
  auto device = get(h);
  if (!owned(device, get(resource))) return TRUE;
  BOOL busy = TRUE;
  const HRESULT removed = device->backend->GetDeviceRemovedReason();
  if (FAILED(removed)) { device->error(removed); return TRUE; }
  device->error(dxvk::umd::isStagingResourceBusy(device->context.Get(),
    get(resource)->backend.Get(), &busy));
  return busy;
}
void APIENTRY resourceHazard(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE resource) {
  auto device = get(h);
  if (!owned(device, get(resource))) return;
  D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
  get(resource)->backend->GetType(&dimension);
  if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER) {
    device->error(E_INVALIDARG); return;
  }
  // DXVK tracks Vulkan access transitions at the ensuing buffer bind/use.
  // This notification does not require a CPU/GPU synchronization operation.
}
void APIENTRY shaderViewHazard(D3D10DDI_HDEVICE h, D3D10DDI_HSHADERRESOURCEVIEW object,
    D3D10DDI_HRESOURCE resource) {
  auto device = get(h);
  if (!owned(device, get(resource))) return;
  auto view = get(object);
  if (!view || view->owner != device || !view->backend) {
    device->error(E_INVALIDARG); return;
  }
  ComPtr<ID3D11Resource> viewed;
  view->backend->GetResource(&viewed);
  if (viewed.Get() != get(resource)->backend.Get()) {
    device->error(E_INVALIDARG); return;
  }
  // The embedded view retains its exact subresource range. DXVK's resource
  // tracking inserts the necessary Vulkan barriers when that view is used.
}
void APIENTRY unmapResource(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE resource, UINT subresource) {
  auto device = get(h);
  if (!owned(device, get(resource))) return;
  D3D11_RESOURCE_DIMENSION dimension;
  get(resource)->backend->GetType(&dimension);
  SubresourceInfo volume;
  if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D
      && !subresourceInfo(get(resource), subresource, volume)) { device->error(E_INVALIDARG); return; }
  try { device->context->Unmap(get(resource)->backend.Get(), subresource); }
  catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
  catch (...) { device->error(E_FAIL); }
}
template<typename Signature>
SIZE_T APIENTRY shaderSize(D3D10DDI_HDEVICE, const UINT*, const Signature*) {
  return sizeof(Shader);
}
HRESULT createNativeShader10(Device* device, const UINT* code, D3D10DDI_HSHADER output,
    dxvk::umd::ShaderStage stage, const D3D10DDIARG_STAGE_IO_SIGNATURES* signature);
template<typename Entry>
void signatureOrdinals11(std::vector<dxvk::umd::ShaderIo11>& decoded,
    const Entry* entries, UINT count);
void createShader(D3D10DDI_HDEVICE h, const UINT* code, D3D10DDI_HSHADER out,
    const D3D10DDIARG_STAGE_IO_SIGNATURES* signature, dxvk::umd::ShaderStage stage,
    const D3D10DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT* streamOutput = nullptr) {
  auto device = get(h);
  if (!out.pDrvPrivate || uintptr_t(out.pDrvPrivate) % alignof(Shader)) {
    device->error(E_INVALIDARG); return;
  }
  auto shader = new (out.pDrvPrivate) Shader();
  shader->owner = device; shader->stage = stage;
  if (!streamOutput) {
    device->error(createNativeShader10(device, code, out, stage, signature));
    return;
  }
  if (!code || !dxvk::umd::validLegacyShaderVersion(stage, code[0],
        device->featureLevel >= D3D_FEATURE_LEVEL_10_1)
      || !signature || signature->NumInputSignatureEntries > 32
      || !signature->NumOutputSignatureEntries || signature->NumOutputSignatureEntries > 32
      || !signature->pOutputSignature
      || (signature->NumInputSignatureEntries && !signature->pInputSignature)) {
    device->error(E_INVALIDARG); return;
  }
  try {
    Shader candidate; candidate.owner = device; candidate.stage = stage;
    candidate.retirement = std::make_unique<ComRetirement>();
    dxvk::umd::StreamOutput declaration;
    if (!dxvk::umd::streamOutputDeclaration(*streamOutput, *signature, declaration)) {
      device->error(E_INVALIDARG); return;
    }
    dxvk::umd::ShaderCode11 decoded;
    if (!dxvk::umd::decodeShader11(stage, code, code[1], decoded)
        || !dxvk::umd::shader10Profile(decoded, device->featureLevel >= D3D_FEATURE_LEVEL_10_1)) {
      device->error(E_INVALIDARG); return;
    }
    std::vector<dxvk::umd::ShaderInputSignature10> inputs;
    for (UINT i = 0; i < signature->NumInputSignatureEntries; ++i) {
      const auto& entry = signature->pInputSignature[i];
      inputs.push_back({UINT(entry.SystemValue), entry.Register, entry.Mask});
    }
    if (!dxvk::umd::shader10GeometryInputs(decoded, inputs.data(), inputs.size())
        || !dxvk::umd::shader10Profile(decoded, device->featureLevel >= D3D_FEATURE_LEVEL_10_1)) {
      device->error(E_INVALIDARG); return;
    }
    signatureOrdinals11(decoded.inputs, signature->pInputSignature, signature->NumInputSignatureEntries);
    signatureOrdinals11(decoded.outputs, signature->pOutputSignature, signature->NumOutputSignatureEntries);
    candidate.withStreamOutput = true;
    candidate.nativeStream.strides = declaration.strides;
    candidate.nativeStream.strideCount = declaration.strideCount;
    for (const auto& entry : declaration.entries)
      candidate.nativeStream.entries.push_back({0, entry.SemanticIndex,
        entry.SemanticName ? entry.SemanticName : "", entry.StartComponent, entry.ComponentCount, entry.OutputSlot});
    candidate.native11 = std::move(decoded);
    // Keep the original D3D10 SO object callable until its first draw. The
    // shared preparation compiles its real declarations against the active
    // producer, including data-only output with no rasterized position.
    *shader = std::move(candidate);
  } catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
    catch (...) { device->error(E_FAIL); }
}
void APIENTRY createVertexShader(D3D10DDI_HDEVICE h, const UINT* code,
    D3D10DDI_HSHADER out, D3D10DDI_HRTSHADER, const D3D10DDIARG_STAGE_IO_SIGNATURES* sig) {
  createShader(h, code, out, sig, dxvk::umd::ShaderStage::Vertex);
}
void APIENTRY createPixelShader(D3D10DDI_HDEVICE h, const UINT* code,
    D3D10DDI_HSHADER out, D3D10DDI_HRTSHADER, const D3D10DDIARG_STAGE_IO_SIGNATURES* sig) {
  createShader(h, code, out, sig, dxvk::umd::ShaderStage::Pixel);
}
void APIENTRY createGeometryShader(D3D10DDI_HDEVICE h, const UINT* code,
    D3D10DDI_HSHADER out, D3D10DDI_HRTSHADER, const D3D10DDIARG_STAGE_IO_SIGNATURES* sig) {
  createShader(h, code, out, sig, dxvk::umd::ShaderStage::Geometry);
}
SIZE_T APIENTRY geometryStreamSize(D3D10DDI_HDEVICE,
    const D3D10DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT*, const D3D10DDIARG_STAGE_IO_SIGNATURES*) {
  return sizeof(Shader);
}
void APIENTRY createGeometryStream(D3D10DDI_HDEVICE h,
    const D3D10DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT* args,
    D3D10DDI_HSHADER out, D3D10DDI_HRTSHADER,
    const D3D10DDIARG_STAGE_IO_SIGNATURES* signature) {
  if (!args) { get(h)->error(E_INVALIDARG); return; }
  if (!args->pShaderCode) {
    auto device = get(h);
    if (!out.pDrvPrivate) { device->error(E_INVALIDARG); return; }
    auto shader = new (out.pDrvPrivate) Shader();
    shader->owner = device; shader->stage = dxvk::umd::ShaderStage::Geometry;
    try {
      Shader candidate;
      candidate.owner = device; candidate.stage = dxvk::umd::ShaderStage::Geometry;
      dxvk::umd::StreamOutput declaration;
      std::vector<dxvk::umd::ShaderSignatureEntry> outputs;
      if (!signature || !dxvk::umd::streamOutputPassthroughSignature(*signature, outputs)
          || !dxvk::umd::streamOutputDeclaration(*args, *signature, declaration)) {
        device->error(E_INVALIDARG); return;
      }
      // No GS code exists. The prior VS supplies the genuine compiled output
      // signature when drawn; generic varyings retain their exact raw32 bits.
      candidate.retirement = std::make_unique<ComRetirement>();
      candidate.withStreamOutput = candidate.streamOutputPassthrough = true;
      dxvk::umd::ShaderCode11 decoded;
      for (const auto& entry : outputs)
        decoded.outputs.push_back({entry.systemValue, entry.registerIndex, entry.mask, entry.scalar});
      signatureOrdinals11(decoded.outputs, signature->pOutputSignature, signature->NumOutputSignatureEntries);
      candidate.native11 = std::move(decoded);
      candidate.nativeStream.strides = declaration.strides;
      candidate.nativeStream.strideCount = declaration.strideCount;
      for (const auto& entry : declaration.entries)
        candidate.nativeStream.entries.push_back({0, entry.SemanticIndex,
          entry.SemanticName ? entry.SemanticName : "", entry.StartComponent, entry.ComponentCount, entry.OutputSlot});
      *shader = std::move(candidate);
    } catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
      catch (...) { device->error(E_FAIL); }
    return;
  }
  createShader(h, args->pShaderCode, out, signature, dxvk::umd::ShaderStage::Geometry, args);
}
void APIENTRY destroyShader(D3D10DDI_HDEVICE h, D3D10DDI_HSHADER shader) {
  auto object = get(shader);
  if (!object || object->owner != get(h)) { get(h)->error(E_INVALIDARG); return; }
  bool bound = false;
  if (get(h)->vertexShader == object) {
    bound = true;
    get(h)->context->VSSetShader(nullptr, nullptr, 0);
    get(h)->vertexShader = nullptr; get(h)->vertexBound = false;
  }
  if (get(h)->pixelShader == object) {
    bound = true;
    get(h)->context->PSSetShader(nullptr, nullptr, 0);
    get(h)->pixelShader = nullptr; get(h)->pixelBound = false;
  }
  if (get(h)->geometryShader == object) {
    bound = true;
    get(h)->context->GSSetShader(nullptr, nullptr, 0);
    get(h)->geometryShader = nullptr;
  }
  if (get(h)->computeShader == object) {
    bound = true;
    get(h)->context->CSSetShader(nullptr, nullptr, 0);
    get(h)->computeShader = nullptr;
  }
  if (get(h)->hullShader == object) {
    bound = true;
    get(h)->context->HSSetShader(nullptr, nullptr, 0); get(h)->hullShader = nullptr;
  }
  if (get(h)->domainShader == object) {
    bound = true;
    get(h)->context->DSSetShader(nullptr, nullptr, 0); get(h)->domainShader = nullptr;
  }
  if (bound) get(h)->graphicsShadersReady = false;
  if (bound && object->native11) get(h)->classBindings[uint32_t(object->stage)] = {};
  retireChild(get(h), object, object->vertex, object->geometry, object->pixel, object->compute,
    object->hull, object->domain, object->linkage);
}
template<dxvk::umd::ShaderStage Stage>
void APIENTRY setConstantBuffers1(D3D10DDI_HDEVICE h, UINT start, UINT count,
    const D3D10DDI_HRESOURCE* resources, const UINT* first, const UINT* lengths) {
  auto device = get(h);
  constexpr UINT slots = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;
  if (start > slots || count > slots - start || (count && !resources)) {
    device->error(E_INVALIDARG); return;
  }
  ID3D11Buffer* buffers[slots] = {};
  for (UINT i = 0; i < count; i++) {
    if (!resources[i].pDrvPrivate) continue;
    auto resource = get(resources[i]);
    if (!owned(device, resource)) return;
    if (!resource->buffer || !(resource->bufferBindFlags & D3D11_BIND_CONSTANT_BUFFER)) {
      device->error(E_INVALIDARG); return;
    }
    buffers[i] = resource->buffer;
  }
  // Validate every resource before changing state, so an invalid tail cannot
  // leave a partially updated binding range. Null entries explicitly unbind.
  try {
    if (first || lengths) {
      if constexpr (Stage == dxvk::umd::ShaderStage::Vertex) device->context1->VSSetConstantBuffers1(start, count, buffers, first, lengths);
      else if constexpr (Stage == dxvk::umd::ShaderStage::Geometry) device->context1->GSSetConstantBuffers1(start, count, buffers, first, lengths);
      else if constexpr (Stage == dxvk::umd::ShaderStage::Hull) device->context1->HSSetConstantBuffers1(start, count, buffers, first, lengths);
      else if constexpr (Stage == dxvk::umd::ShaderStage::Domain) device->context1->DSSetConstantBuffers1(start, count, buffers, first, lengths);
      else if constexpr (Stage == dxvk::umd::ShaderStage::Compute) device->context1->CSSetConstantBuffers1(start, count, buffers, first, lengths);
      else device->context1->PSSetConstantBuffers1(start, count, buffers, first, lengths);
      return;
    }
    if constexpr (Stage == dxvk::umd::ShaderStage::Vertex) device->context->VSSetConstantBuffers(start, count, buffers);
    else if constexpr (Stage == dxvk::umd::ShaderStage::Geometry) device->context->GSSetConstantBuffers(start, count, buffers);
    else if constexpr (Stage == dxvk::umd::ShaderStage::Hull) device->context->HSSetConstantBuffers(start, count, buffers);
    else if constexpr (Stage == dxvk::umd::ShaderStage::Domain) device->context->DSSetConstantBuffers(start, count, buffers);
    else if constexpr (Stage == dxvk::umd::ShaderStage::Compute) device->context->CSSetConstantBuffers(start, count, buffers);
    else device->context->PSSetConstantBuffers(start, count, buffers);
  } catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
    catch (...) { device->error(E_FAIL); }
}
template<dxvk::umd::ShaderStage Stage>
void APIENTRY setConstantBuffers(D3D10DDI_HDEVICE h, UINT start, UINT count, const D3D10DDI_HRESOURCE* resources) {
  setConstantBuffers1<Stage>(h, start, count, resources, nullptr, nullptr);
}
// Validate before committing either the legacy or D3D11 output-merger state.
struct RenderTargetBindings {
  std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets{};
  std::array<std::shared_ptr<dxvk::umd::SharedSurface>, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> shared;
  ID3D11DepthStencilView* depth = nullptr;
  bool anyColor = false;
  std::array<dxvk::umd::ShaderScalar, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> types{};
};
dxvk::umd::ShaderScalar colorScalar11(DXGI_FORMAT format) {
  using Scalar = dxvk::umd::ShaderScalar;
  switch (format) {
    case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R8_UINT:
    case DXGI_FORMAT_R10G10B10A2_UINT: return Scalar::Uint32;
    case DXGI_FORMAT_R32G32B32A32_SINT: case DXGI_FORMAT_R32G32B32_SINT:
    case DXGI_FORMAT_R32G32_SINT: case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R16G16B16A16_SINT: case DXGI_FORMAT_R16G16_SINT: case DXGI_FORMAT_R16_SINT:
    case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R8G8_SINT: case DXGI_FORMAT_R8_SINT: return Scalar::Sint32;
    default: return Scalar::Float32;
  }
}
HRESULT renderTargetBindings(Device* device, const D3D10DDI_HRENDERTARGETVIEW* targets,
    UINT count, UINT clear, D3D10DDI_HDEPTHSTENCILVIEW depth, RenderTargetBindings& output) {
  constexpr UINT slots = D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT;
  if (!dxvk::umd::validRenderTargetRange(count, clear) || (count && !targets)) {
    return E_INVALIDARG;
  }
  auto depthView = get(depth);
  if (depthView && (depthView->owner != device || !depthView->backend)) {
    return E_INVALIDARG;
  }
  std::array<ID3D11RenderTargetView*, slots> translated = {};
  std::array<dxvk::umd::OutputView, slots> views;
  // Staged beside the translated bindings and committed with them: an early
  // return here leaves the pipeline binding unchanged, so the record of which
  // shared surfaces are bound must not change either.
  std::array<std::shared_ptr<dxvk::umd::SharedSurface>, slots> staged;
  dxvk::umd::OutputShape shape = {};
  bool anyColor = false;
  for (UINT i = 0; i < count; i++) {
    if (!targets[i].pDrvPrivate) continue;
    auto object = get(targets[i]);
    if (!object || object->owner != device || !object->backend) return E_INVALIDARG;
    if (!dxvk::umd::outputView(object->backend.Get(), views[i]) ||
        !dxvk::umd::mergeOutputShape(shape, views[i].shape)) {
      return E_INVALIDARG;
    }
    for (UINT j = 0; j < i; j++) {
      if (translated[j] && dxvk::umd::overlappingOutputs(views[j], views[i])) {
        return E_INVALIDARG;
      }
    }
    translated[i] = object->backend.Get();
    D3D11_RENDER_TARGET_VIEW_DESC realized{};
    object->backend->GetDesc(&realized);
    output.types[i] = colorScalar11(realized.Format);
    staged[i] = object->shared;
    anyColor = true;
  }
  if (depthView) {
    dxvk::umd::OutputShape depthShape;
    if (!dxvk::umd::depthOutputShape(depthView->backend.Get(), depthShape) ||
        !dxvk::umd::mergeOutputShape(shape, depthShape)) {
      return E_INVALIDARG;
    }
  }
  output.targets = translated; output.shared = std::move(staged);
  output.depth = depthView ? depthView->backend.Get() : nullptr; output.anyColor = anyColor;
  return S_OK;
}
void APIENTRY setRenderTargets(D3D10DDI_HDEVICE h,
    const D3D10DDI_HRENDERTARGETVIEW* targets, UINT count, UINT clear,
    D3D10DDI_HDEPTHSTENCILVIEW depth) {
  auto device = get(h);
  RenderTargetBindings bindings;
  const HRESULT hr = renderTargetBindings(device, targets, count, clear, depth, bindings);
  if (FAILED(hr)) { device->error(hr); return; }
  try {
    device->context->OMSetRenderTargets(count, count ? bindings.targets.data() : nullptr, bindings.depth);
    device->targetShared = std::move(bindings.shared); device->targetBound = bindings.anyColor;
    if (device->targetTypes != bindings.types) device->graphicsShadersReady = false;
    device->targetTypes = bindings.types;
  } catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
    catch (...) { device->error(E_FAIL); }
}
void APIENTRY setViewports(D3D10DDI_HDEVICE h, UINT count, UINT clear, const D3D10_DDI_VIEWPORT* views) {
  auto device = get(h);
  try {
    if (!dxvk::umd::replaceViewports(count, clear, views,
        [&](UINT size, const D3D11_VIEWPORT* translated) {
          device->context->RSSetViewports(size, translated);
        })) { device->error(E_INVALIDARG); return; }
    device->viewportBound = count != 0;
  } catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
    catch (...) { device->error(E_FAIL); }
}
void APIENTRY setScissors(D3D10DDI_HDEVICE h, UINT count, UINT clear, const D3D10_DDI_RECT* input) {
  auto device = get(h);
  constexpr UINT slots = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
  if (count > slots || clear > slots - count || (count && !input)) { device->error(E_INVALIDARG); return; }
  D3D11_RECT rects[slots] = {};
  for (UINT i = 0; i < count; i++)
    rects[i] = {input[i].left, input[i].top, input[i].right, input[i].bottom};
  try {
    device->context->RSSetScissorRects(count, count ? rects : nullptr);
    SurfaceRect bounds;
    for (UINT i = 0; i < count; ++i) {
      const auto& r = rects[i];
      // DXVK retains the previous slot for a reversed rectangle.
      if (r.left > r.right || r.top > r.bottom) { bounds = SurfaceRect::full(); break; }
      bounds.include({UINT(std::max(0L, r.left)), UINT(std::max(0L, r.top)),
                      UINT(std::max(0L, r.right)), UINT(std::max(0L, r.bottom))});
    }
    device->scissorBounds = bounds;
  }
  catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
  catch (...) { device->error(E_FAIL); }
}
template<typename Desc>
SIZE_T APIENTRY rasterizerSize(D3D10DDI_HDEVICE, const Desc*) { return sizeof(Rasterizer); }
template<typename Desc>
void APIENTRY createRasterizer(D3D10DDI_HDEVICE h, const Desc* args,
    D3D10DDI_HRASTERIZERSTATE out, D3D10DDI_HRTRASTERIZERSTATE) {
  auto device = get(h);
  if (!out.pDrvPrivate) { device->error(E_INVALIDARG); return; }
  auto object = new (out.pDrvPrivate) Rasterizer();
  object->owner = device;
  if (!args) { device->error(E_INVALIDARG); return; }
  if constexpr (std::is_same_v<Desc, D3DWDDM2_0DDI_RASTERIZER_DESC>) {
    if (args->ConservativeRasterizationMode) { device->error(E_INVALIDARG); return; }
  }
  if constexpr (!std::is_same_v<Desc, D3D10_DDI_RASTERIZER_DESC>) {
    if (args->ForcedSampleCount) {
      ComPtr<ID3D11Device1> backend;
      ComPtr<ID3D11RasterizerState1> rasterizer;
      D3D11_RASTERIZER_DESC1 desc = {D3D11_FILL_MODE(args->FillMode), D3D11_CULL_MODE(args->CullMode),
        args->FrontCounterClockwise, args->DepthBias, args->DepthBiasClamp, args->SlopeScaledDepthBias,
        args->DepthClipEnable, args->ScissorEnable, args->MultisampleEnable, args->AntialiasedLineEnable, args->ForcedSampleCount};
      createChildBackend(device, object, [&]() -> HRESULT {
        HRESULT hr = device->backend.As(&backend);
        if (SUCCEEDED(hr)) hr = backend->CreateRasterizerState1(&desc, &rasterizer);
        if (SUCCEEDED(hr)) object->backend = rasterizer;
        return hr;
      });
      return;
    }
  }
  D3D11_RASTERIZER_DESC desc = {};
  desc.FillMode = static_cast<D3D11_FILL_MODE>(args->FillMode);
  desc.CullMode = static_cast<D3D11_CULL_MODE>(args->CullMode);
  desc.FrontCounterClockwise = args->FrontCounterClockwise;
  desc.DepthBias = args->DepthBias; desc.DepthBiasClamp = args->DepthBiasClamp;
  desc.SlopeScaledDepthBias = args->SlopeScaledDepthBias;
  desc.DepthClipEnable = args->DepthClipEnable; desc.ScissorEnable = args->ScissorEnable;
  desc.MultisampleEnable = args->MultisampleEnable; desc.AntialiasedLineEnable = args->AntialiasedLineEnable;
  createChildBackend(device, object, [&] { return device->backend->CreateRasterizerState(&desc, &object->backend); });
}
void APIENTRY destroyRasterizer(D3D10DDI_HDEVICE h, D3D10DDI_HRASTERIZERSTATE state) {
  auto object = get(state);
  if (!object || object->owner != get(h)) { get(h)->error(E_INVALIDARG); return; }
  retireChild(get(h), object, object->backend);
}
void APIENTRY setRasterizer(D3D10DDI_HDEVICE h, D3D10DDI_HRASTERIZERSTATE state) {
  auto device = get(h);
  auto object = get(state);
  if (object && (object->owner != device || !object->backend)) { device->error(E_INVALIDARG); return; }
  D3D11_RASTERIZER_DESC desc{};
  if (object) object->backend->GetDesc(&desc);
  device->context->RSSetState(object ? object->backend.Get() : nullptr);
  device->scissorEnabled = desc.ScissorEnable != FALSE;
}
SIZE_T APIENTRY blendSize(D3D10DDI_HDEVICE, const D3D10_DDI_BLEND_DESC*) { return sizeof(BlendState); }
void APIENTRY createBlend(D3D10DDI_HDEVICE h, const D3D10_DDI_BLEND_DESC* args,
    D3D10DDI_HBLENDSTATE out, D3D10DDI_HRTBLENDSTATE) {
  auto device = get(h);
  if (!out.pDrvPrivate) { device->error(E_INVALIDARG); return; }
  auto state = new (out.pDrvPrivate) BlendState(); state->owner = device;
  if (!args) { device->error(E_INVALIDARG); return; }
  D3D11_BLEND_DESC desc = {};
  desc.AlphaToCoverageEnable = args->AlphaToCoverageEnable;
  // Match DXVK's D3D10Device translation: enables and masks are per target,
  // while factors/equations are shared by the D3D10.0 descriptor.
  desc.IndependentBlendEnable = TRUE;
  for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) {
    auto& target = desc.RenderTarget[i];
    target.BlendEnable = args->BlendEnable[i];
    target.RenderTargetWriteMask = args->RenderTargetWriteMask[i];
    target.SrcBlend = static_cast<D3D11_BLEND>(args->SrcBlend);
    target.DestBlend = static_cast<D3D11_BLEND>(args->DestBlend);
    target.BlendOp = static_cast<D3D11_BLEND_OP>(args->BlendOp);
    target.SrcBlendAlpha = static_cast<D3D11_BLEND>(args->SrcBlendAlpha);
    target.DestBlendAlpha = static_cast<D3D11_BLEND>(args->DestBlendAlpha);
    target.BlendOpAlpha = static_cast<D3D11_BLEND_OP>(args->BlendOpAlpha);
  }
  createChildBackend(device, state, [&] { return device->backend->CreateBlendState(&desc, &state->backend); });
}
void APIENTRY destroyBlend(D3D10DDI_HDEVICE h, D3D10DDI_HBLENDSTATE object) {
  auto state = get(object);
  if (!state || state->owner != get(h)) { get(h)->error(E_INVALIDARG); return; }
  retireChild(get(h), state, state->backend);
}
void APIENTRY setBlend(D3D10DDI_HDEVICE h, D3D10DDI_HBLENDSTATE object, const FLOAT factor[4], UINT sampleMask) {
  auto device = get(h); auto state = get(object);
  if (state && (state->owner != device || !state->backend)) { device->error(E_INVALIDARG); return; }
  try { device->context->OMSetBlendState(state ? state->backend.Get() : nullptr, factor, sampleMask); }
  catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
  catch (...) { device->error(E_FAIL); }
}
SIZE_T APIENTRY depthStateSize(D3D10DDI_HDEVICE, const D3D10_DDI_DEPTH_STENCIL_DESC*) { return sizeof(DepthState); }
void APIENTRY createDepthState(D3D10DDI_HDEVICE h, const D3D10_DDI_DEPTH_STENCIL_DESC* args,
    D3D10DDI_HDEPTHSTENCILSTATE out, D3D10DDI_HRTDEPTHSTENCILSTATE) {
  auto device = get(h);
  if (!out.pDrvPrivate) { device->error(E_INVALIDARG); return; }
  auto state = new (out.pDrvPrivate) DepthState(); state->owner = device;
  if (!args || (args->StencilEnable && !args->FrontEnable && !args->BackEnable)) {
    device->error(E_INVALIDARG); return;
  }
  D3D11_DEPTH_STENCIL_DESC desc = {};
  desc.DepthEnable = args->DepthEnable;
  desc.DepthWriteMask = static_cast<D3D11_DEPTH_WRITE_MASK>(args->DepthWriteMask);
  desc.DepthFunc = static_cast<D3D11_COMPARISON_FUNC>(args->DepthFunc);
  desc.StencilEnable = args->StencilEnable;
  desc.StencilReadMask = args->StencilReadMask; desc.StencilWriteMask = args->StencilWriteMask;
  auto face = [](const D3D10_DDI_DEPTH_STENCILOP_DESC& input, bool enabled) {
    // The native DDI has per-face enables, unlike the public D3D11 API.
    // A disabled face must not compare or modify stencil contents.
    if (!enabled) return D3D11_DEPTH_STENCILOP_DESC {
      D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_ALWAYS};
    return D3D11_DEPTH_STENCILOP_DESC {
      static_cast<D3D11_STENCIL_OP>(input.StencilFailOp),
      static_cast<D3D11_STENCIL_OP>(input.StencilDepthFailOp),
      static_cast<D3D11_STENCIL_OP>(input.StencilPassOp),
      static_cast<D3D11_COMPARISON_FUNC>(input.StencilFunc)};
  };
  desc.FrontFace = face(args->FrontFace, args->StencilEnable && args->FrontEnable);
  desc.BackFace = face(args->BackFace, args->StencilEnable && args->BackEnable);
  createChildBackend(device, state, [&] { return device->backend->CreateDepthStencilState(&desc, &state->backend); });
}
void APIENTRY destroyDepthState(D3D10DDI_HDEVICE h, D3D10DDI_HDEPTHSTENCILSTATE object) {
  auto state = get(object);
  if (!state || state->owner != get(h)) { get(h)->error(E_INVALIDARG); return; }
  retireChild(get(h), state, state->backend);
}
void APIENTRY setDepthState(D3D10DDI_HDEVICE h, D3D10DDI_HDEPTHSTENCILSTATE object, UINT stencil) {
  auto device = get(h); auto state = get(object);
  if (state && (state->owner != device || !state->backend)) { device->error(E_INVALIDARG); return; }
  try { device->context->OMSetDepthStencilState(state ? state->backend.Get() : nullptr, stencil); }
  catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
  catch (...) { device->error(E_FAIL); }
}
UINT inputCapacity(const Device* device) {
  static_assert(D3D10_VS_INPUT_REGISTER_COUNT == D3D10_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT
    && D3D10_VS_INPUT_REGISTER_COUNT == D3D10_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT);
  static_assert(D3D10_1_VS_INPUT_REGISTER_COUNT == D3D10_1_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT
    && D3D10_1_VS_INPUT_REGISTER_COUNT == D3D10_1_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT
    && D3D10_1_VS_INPUT_REGISTER_COUNT == D3D11_VS_INPUT_REGISTER_COUNT);
  return device->featureLevel >= D3D_FEATURE_LEVEL_10_1
    ? D3D10_1_VS_INPUT_REGISTER_COUNT : D3D10_VS_INPUT_REGISTER_COUNT;
}
SIZE_T APIENTRY layoutSize(D3D10DDI_HDEVICE, const D3D10DDIARG_CREATEELEMENTLAYOUT*) { return sizeof(RegisteredChildPrivate); }
void APIENTRY createLayout(D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATEELEMENTLAYOUT* args,
    D3D10DDI_HELEMENTLAYOUT out, D3D10DDI_HRTELEMENTLAYOUT) {
  auto device = get(h);
  const HRESULT result = createRegisteredChild<InputLayout>(device, layoutStorage, out.pDrvPrivate, [&](InputLayout& candidate) {
    const UINT capacity = inputCapacity(device);
    if (!args || args->NumElements > capacity || (args->NumElements && !args->pVertexElements)) return E_INVALIDARG;
    D3D11_INPUT_ELEMENT_DESC elements[32] = {};
    // CreateInputLayout only consumes this signature. Its minimal code is
    // never executed, and uses the logical feature level's shader model.
    const uint32_t version = device->featureLevel >= D3D_FEATURE_LEVEL_11_0 ? 0x50
      : device->featureLevel >= D3D_FEATURE_LEVEL_10_1 ? 0x41 : 0x40;
    const uint32_t code[] = {0x10000 | version, 3, 0x0100003e};
    dxvk::umd::ShaderCode11 signature;
    if (!dxvk::umd::decodeShader11(dxvk::umd::ShaderStage::Vertex, code, 3, signature)) return E_INVALIDARG;
    signature.inputs.reserve(args->NumElements);
    std::array<UINT, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> previousEnds{};
    for (UINT i = 0; i < args->NumElements; i++) {
      const auto& input = args->pVertexElements[i];
      const auto format = dxvk::umd::inputFormat(input.Format);
      UINT offset = 0;
      if (input.InputRegister >= capacity || input.InputSlot >= capacity
          || (input.InputSlotClass != D3D10_DDI_INPUT_PER_VERTEX_DATA && input.InputSlotClass != D3D10_DDI_INPUT_PER_INSTANCE_DATA)
          || (input.InputSlotClass == D3D10_DDI_INPUT_PER_VERTEX_DATA && input.InstanceDataStepRate)
          || candidate.inputTypes[input.InputRegister] != dxvk::umd::ShaderScalar::Unknown
          || !dxvk::umd::inputElementOffset(format, input.AlignedByteOffset, previousEnds[input.InputSlot], offset))
        return E_INVALIDARG;
      for (UINT j = 0; j < i; j++)
        if (elements[j].InputSlot == input.InputSlot
            && (elements[j].InputSlotClass != static_cast<D3D11_INPUT_CLASSIFICATION>(input.InputSlotClass)
                || elements[j].InstanceDataStepRate != input.InstanceDataStepRate)) return E_INVALIDARG;
      UINT support = 0;
      const HRESULT supported = device->backend->CheckFormatSupport(input.Format, &support);
      if (supported != S_OK) return supported;
      if (!(support & D3D11_FORMAT_SUPPORT_IA_VERTEX_BUFFER)) return E_INVALIDARG;
      signature.inputs.push_back({0, input.InputRegister, format.mask, format.scalar});
      candidate.inputTypes[input.InputRegister] = format.scalar;
      elements[i] = {dxvk::umd::inputRegisterSemantic, input.InputRegister, input.Format,
        input.InputSlot, offset, static_cast<D3D11_INPUT_CLASSIFICATION>(input.InputSlotClass),
        input.InstanceDataStepRate};
      previousEnds[input.InputSlot] = offset + format.bytes;
    }
    signature.outputs.push_back({1, 0, 15, dxvk::umd::ShaderScalar::Float32});
    std::vector<unsigned char> binary;
    if (!dxvk::umd::buildShader11Container(signature, binary)) return E_INVALIDARG;
    return device->backend->CreateInputLayout(elements, args->NumElements,
      binary.data(), binary.size(), &candidate.backend);
  });
  device->error(result);
}
void APIENTRY destroyLayout(D3D10DDI_HDEVICE h, D3D10DDI_HELEMENTLAYOUT object) {
  auto device = get(h); auto layout = registeredChild(device, layoutStorage, object.pDrvPrivate);
  if (!layout) return;
  if (!layoutStorage.remove(object.pDrvPrivate, device->service, layout)) { device->error(E_INVALIDARG); return; }
  const bool bound = device->inputLayout == layout;
  if (bound) { device->graphicsShadersReady = false; device->inputLayout.reset(); }
  retireRegisteredChild(device, *layout, layout->backend);
  if (bound) device->context->IASetInputLayout(nullptr);
}
void APIENTRY setLayout(D3D10DDI_HDEVICE h, D3D10DDI_HELEMENTLAYOUT object) {
  auto device = get(h);
  auto layout = object.pDrvPrivate ? registeredChild(device, layoutStorage, object.pDrvPrivate) : nullptr;
  if (object.pDrvPrivate && !layout) return;
  try {
    device->context->IASetInputLayout(layout ? layout->backend.Get() : nullptr);
    if (device->inputLayout != layout) device->graphicsShadersReady = false;
    device->inputLayout = layout;
  } catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
    catch (...) { device->error(E_FAIL); }
}
void APIENTRY setVertexBuffers(D3D10DDI_HDEVICE h, UINT start, UINT count,
    const D3D10DDI_HRESOURCE* objects, const UINT* strides, const UINT* offsets) {
  auto device = get(h);
  constexpr UINT slots = D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
  const UINT capacity = inputCapacity(device);
  if (start > capacity || count > capacity - start || (count && (!objects || !strides || !offsets))) {
    device->error(E_INVALIDARG); return;
  }
  ID3D11Buffer* buffers[slots] = {};
  for (UINT i = 0; i < count; i++) {
    if (!objects[i].pDrvPrivate) continue;
    auto resource = get(objects[i]);
    if (!owned(device, resource)) return;
    if (!resource->buffer || !(resource->bufferBindFlags & D3D11_BIND_VERTEX_BUFFER)
        || offsets[i] > resource->bufferByteWidth
        || strides[i] > D3D11_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES) {
      device->error(E_INVALIDARG); return;
    }
    buffers[i] = resource->buffer;
  }
  try { if (count) device->context->IASetVertexBuffers(start, count, buffers, strides, offsets); }
  catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
  catch (...) { device->error(E_FAIL); }
}
void APIENTRY setStreamTargets(D3D10DDI_HDEVICE h, UINT count, UINT clear,
    const D3D10DDI_HRESOURCE* resources, const UINT* offsets) {
  auto device = get(h);
  constexpr UINT slots = D3D11_SO_BUFFER_SLOT_COUNT;
  if (count > slots || clear > slots-count || (count && (!resources || !offsets))) {
    device->error(E_INVALIDARG); return;
  }
  std::array<ComPtr<ID3D11Buffer>,slots> owners;
  std::array<ID3D11Buffer*,slots> buffers{};
  std::array<UINT,slots> positions{};
  for (UINT i = 0; i < count; ++i) {
    if (!resources[i].pDrvPrivate) continue;
    auto resource = get(resources[i]);
    if (!owned(device, resource)) return;
    if (FAILED(resource->backend.As(&owners[i]))) { device->error(E_INVALIDARG); return; }
    D3D11_BUFFER_DESC desc{}; owners[i]->GetDesc(&desc);
    if (!(desc.BindFlags & D3D11_BIND_STREAM_OUTPUT)
        || (offsets[i] != UINT(-1) && (offsets[i] > desc.ByteWidth || offsets[i]%4))) {
      device->error(E_INVALIDARG); return;
    }
    buffers[i] = owners[i].Get(); positions[i] = offsets[i];
    for (UINT j = 0; j < i; ++j) if (buffers[j] == buffers[i]) { device->error(E_INVALIDARG); return; }
  }
  // D3D11 clears every higher slot; ClearTargets is only an optimization hint.
  device->context->SOSetTargets(count, buffers.data(), positions.data());
}
bool preparePassthroughGeometryShader(Device* device, const std::vector<unsigned char>& bytecode) {
  auto shader = device->geometryShader;
  if (!shader || !shader->streamOutputPassthrough || bytecode.empty()) {
    device->error(E_INVALIDARG); return false;
  }
  if (!shader->geometry || shader->passthroughSource != bytecode) {
    ComPtr<ID3D11GeometryShader> compiled;
    const auto& stream = shader->nativeStream;
    std::vector<D3D11_SO_DECLARATION_ENTRY> entries;
    for (const auto& entry : stream.entries)
      entries.push_back({entry.stream, entry.semantic.empty() ? nullptr : entry.semantic.c_str(),
        entry.semanticIndex, entry.start, entry.count, entry.slot});
    HRESULT hr = device->backend->CreateGeometryShaderWithStreamOutput(bytecode.data(), bytecode.size(),
      entries.empty() ? nullptr : entries.data(), UINT(entries.size()), stream.strides.data(), stream.strideCount,
      stream.rasterizedStream, nullptr, &compiled);
    if (hr != S_OK || !compiled) { device->error(FAILED(hr) ? hr : E_FAIL); return false; }
    shader->passthroughSource = bytecode;
    shader->geometry = std::move(compiled);
  }
  return true;
}
void APIENTRY setIndexBuffer(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE object, DXGI_FORMAT format, UINT offset) {
  auto device = get(h);
  ID3D11Buffer* buffer = nullptr;
  if (object.pDrvPrivate) {
    auto resource = get(object);
    if (!owned(device, resource)) return;
    if ((format != DXGI_FORMAT_R16_UINT && format != DXGI_FORMAT_R32_UINT)
        || !resource->buffer || !(resource->bufferBindFlags & D3D11_BIND_INDEX_BUFFER)
        || offset > resource->bufferByteWidth
        || offset % (format == DXGI_FORMAT_R16_UINT ? 2 : 4)) { device->error(E_INVALIDARG); return; }
    buffer = resource->buffer;
  }
  try {
    device->context->IASetIndexBuffer(buffer, format, offset);
    device->indexBound = buffer != nullptr;
  } catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
    catch (...) { device->error(E_FAIL); }
}
// Make every shared surface this draw touches current, and note the ones it
// will write. Only bound slots are considered: a device may hold many shared
// surfaces while a given draw reads one of them.
bool prepareSharedDraw(Device* device) {
  if (device->pendingVideoCount) {
    pollPendingVideoDecodes(device);
    for (size_t stage = 0; stage < device->boundVideo.size(); stage++) {
      const auto& bound = device->boundVideo[stage];
      for (UINT slot = 0; slot < device->boundVideoHigh[stage]; slot++) {
        if (bound[slot].resource
            && !flushPendingVideoDecodes(device, bound[slot].resource,
                 bound[slot].firstSlice, bound[slot].sliceCount))
          return false;
      }
    }
  }
  if (!device->anySharedSurface) return true;
  for (size_t stage = 0; stage < device->boundShared.size(); stage++) {
    auto& bound = device->boundShared[stage];
    for (UINT slot = 0; slot < device->boundSharedHigh[stage]; slot++)
      if (!readSharedSurface(device, bound[slot])) return false;
  }
  for (auto& surface : device->targetShared) {
    if (!surface) continue;
    // A render target is read-modify-write as far as this bridge can tell:
    // blending, a partial viewport and a scissor all leave pixels the owning
    // process wrote, so the cache has to start from the allocation. A full
    // clear is the one case that does not, and clearTarget says so directly.
    const auto area = surface->allocation.clip(device->scissorEnabled
      ? device->scissorBounds : SurfaceRect::full());
    if (!area.empty() && !wroteSharedRegion(device, surface, area)) return false;
  }
  return true;
}

bool prepareNativeGraphics11(Device* device);
bool drawReady(Device* device, bool indexed = false) {
  // A null PS can write interpolated depth; draws without color outputs or
  // viewports can still count geometry/occlusion. The renderer owns those
  // states. Only these input prerequisites are necessary for either table.
  if (!device->vertexBound || !device->topologyBound || (indexed && !device->indexBound)) {
    device->error(E_INVALIDARG); return false;
  }
  return prepareNativeGraphics11(device) && prepareSharedDraw(device);
}
void APIENTRY draw(D3D10DDI_HDEVICE h, UINT count, UINT start) {
  auto device = get(h);
  if (!drawReady(device)) return;
  try { device->context->Draw(count, start); }
  catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
  catch (...) { device->error(E_FAIL); }
}
void APIENTRY drawAuto(D3D10DDI_HDEVICE h) {
  auto device = get(h);
  if (drawReady(device)) device->context->DrawAuto();
}
void APIENTRY drawIndexed(D3D10DDI_HDEVICE h, UINT count, UINT start, INT base) {
  auto device = get(h);
  if (!drawReady(device, true)) return;
  try { device->context->DrawIndexed(count, start, base); }
  catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
  catch (...) { device->error(E_FAIL); }
}
void APIENTRY drawInstanced(D3D10DDI_HDEVICE h, UINT count, UINT instances, UINT start, UINT firstInstance) {
  auto device = get(h);
  if (!drawReady(device)) return;
  try { device->context->DrawInstanced(count, instances, start, firstInstance); }
  catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
  catch (...) { device->error(E_FAIL); }
}
void APIENTRY drawIndexedInstanced(D3D10DDI_HDEVICE h, UINT count, UINT instances,
    UINT start, INT base, UINT firstInstance) {
  auto device = get(h);
  if (!drawReady(device, true)) return;
  try { device->context->DrawIndexedInstanced(count, instances, start, base, firstInstance); }
  catch (const std::bad_alloc&) { device->error(E_OUTOFMEMORY); }
  catch (...) { device->error(E_FAIL); }
}
BOOL flushDevice(D3D10DDI_HDEVICE h) {
  auto device = get(h);
  if (device->pendingVideoCount) {
    if (device->anySharedSurface) {
      if (!flushSharedPendingVideoDecodes(device)) return FALSE;
    } else {
      pollPendingVideoDecodes(device);
    }
  }
  // DDI11's runtime no longer performs this work inside RenderCb. An empty
  // explicit Flush must still offer deferred runtime destruction a chance.
  if (device->callbacks11) device->service->requestAmortizedProcessing();
  // Hand over this device's shared writes before the submission barrier. A
  // publish is itself a synchronized readback, so it must happen while the
  // caller can still service runtime callbacks, and the allocation has to
  // carry them before anyone else is told the work is done.
  const HRESULT published = publishSharedSurfaces(device);
  // D3D10 Flush permits only device-removed reporting. Backend command
  // recording AND Vulkan queue submission must finish while its caller can
  // service runtime callbacks; GPU completion is deliberately asynchronous.
  const bool flushed = SUCCEEDED(published) && !device->retired
    && SUCCEEDED(dxvk::umd::flushRuntimeSubmission(device->context.Get()));
  if (!flushed && !device->retired) device->error(DXGI_ERROR_DEVICE_REMOVED);
  // Anything another process wrote before this point must be read again.
  openSharedEpoch(device);
  return flushed;
}
void APIENTRY flush(D3D10DDI_HDEVICE h) { flushDevice(h); }
BOOL APIENTRY flush1(D3D10DDI_HDEVICE h, UINT) { return flushDevice(h); }
void APIENTRY relocateDeviceFunctions(D3D10DDI_HDEVICE h, D3D10DDI_DEVICEFUNCS* functions) {
  if (!functions) { get(h)->error(E_INVALIDARG); return; }
  // The runtime has already copied its table. No driver object caches a
  // pointer to that table, and none of our entrypoints require rebasing.
}
void APIENTRY counterInfo(D3D10DDI_HDEVICE h, D3D10DDI_COUNTER_INFO* info) {
  if (!info) { get(h)->error(E_INVALIDARG); return; }
  // The embedded DXVK device exposes no performance counters. This is the
  // cached creation-time capability, independent of later device removal.
  *info = {};
}
void APIENTRY checkCounter(D3D10DDI_HDEVICE h, D3D10DDI_QUERY query,
    D3D10DDI_COUNTER_TYPE*, UINT*, LPSTR, UINT*, LPSTR, UINT*, LPSTR, UINT*) {
  // Known optional counters are unsupported; no device-dependent range exists.
  get(h)->error(query >= D3D10DDI_COUNTER_GPU_IDLE && query <= D3D10DDI_COUNTER_TEXTURE_CACHE_HIT_RATE
    ? DXGI_DDI_ERR_UNSUPPORTED : E_INVALIDARG);
}
// D3D10 removed the D3D9 widening text filter, so the runtime only ever
// requests the identity size here. Accepting exactly that and rejecting any
// other request is the entire contract, not a placeholder.
void APIENTRY setTextFilterSize(D3D10DDI_HDEVICE h, UINT width, UINT height) {
  if (width != 1 || height != 1) get(h)->error(DXGI_DDI_ERR_UNSUPPORTED);
}
void APIENTRY destroyDevice(D3D10DDI_HDEVICE h) {
  std::shared_ptr<Device> owner;
  {
    std::lock_guard<std::mutex> lock(deviceStorageMutex);
    const auto entry = deviceStorage.find(h.pDrvPrivate);
    if (entry == deviceStorage.end() || entry->second.phase != DevicePhase::Live) return;
    owner = std::move(entry->second.owner);
    owner->retired = true;
    deviceStorage.erase(entry);
  }
  // The runtime destroys all children first. Deferred backend objects and
  // runtime allocations must be gone before this DDI returns. Its caller
  // services worker callbacks during the synchronous backend drain.
  dxvk::umd::RuntimeService::Scope scope(owner->service.get());
  const HRESULT hr = owner->close();
  // DestroyDevice permits only device-removed error reporting. A failed
  // terminal cleanup makes this device unusable; never report transient busy.
  if (FAILED(hr)) owner->error(DXGI_ERROR_DEVICE_REMOVED);
  owner.reset();
}

// Keep backend texture objects stable: existing views and pipeline bindings
// point at them. Private/presentable images rotate their pixels through one
// reusable GPU scratch image; shared caches instead reload their new backing.
HRESULT rotateResourceData(Device* device, DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES* args) {
  if (device->presentActive) return DXGI_ERROR_WAS_STILL_DRAWING;
  // A runtime callback can reenter DXGI while this worker is paused. Reusing
  // the same scratch image in a nested rotation would overwrite the first
  // buffer saved by its suspended parent.
  if (device->rotationActive.exchange(true)) return DXGI_ERROR_WAS_STILL_DRAWING;
  struct RotationScope {
    Device* device;
    ~RotationScope() { device->rotationActive = false; }
  } rotation{device};
  ComPtr<ID3D11Device> backend;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<ID3D11Texture2D> scratch;
  {
    std::lock_guard<std::mutex> lock(deviceStorageMutex);
    if (device->retired) return DXGI_ERROR_DEVICE_REMOVED;
    backend = device->backend; context = device->context; scratch = device->rotationScratch;
  }
  if (!backend || !context) return DXGI_ERROR_DEVICE_REMOVED;
  struct Participant {
    Resource* resource;
    std::shared_ptr<const char> reservation;
    ComPtr<ID3D11Texture2D> texture;
    std::shared_ptr<dxvk::umd::SharedSurface> shared;
    std::shared_ptr<dxvk::umd::RuntimeAllocation> allocation;
  };
  std::vector<Participant> chain;
  chain.reserve(args->Resources);
  D3D11_TEXTURE2D_DESC shape = {};
  for (UINT i = 0; i < args->Resources; ++i) {
    auto resource = reinterpret_cast<Resource*>(args->pResources[i]);
    std::shared_ptr<const char> reservation;
    // Registry membership and all private-byte reads are one critical section.
    // A pinned reservation identifies storage reuse but does not own the bytes.
    std::lock_guard<std::mutex> lock(resourceStorageMutex);
    const auto entry = resourceStorage.find(resource);
    if (entry == resourceStorage.end() || entry->second.owner != device
        || entry->second.phase != ResourcePhase::Live) return E_INVALIDARG;
    // Present may be suspended inside LockCb with this allocation mapped.
    // Its identity must not move until the upload/presentation has unwound.
    if (resource->present && resource->present->active) return DXGI_ERROR_WAS_STILL_DRAWING;
    reservation = entry->second.reservation;
    auto allocation = resource->allocationOwner();
    for (const auto& previous : chain) {
      if (previous.resource == resource) return E_INVALIDARG;
      if (allocation && allocation->handle() && previous.allocation
          && allocation->handle() == previous.allocation->handle())
        return E_INVALIDARG;
    }
    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(resource->backend.As(&texture))) return DXGI_DDI_ERR_UNSUPPORTED;
    D3D11_TEXTURE2D_DESC desc = {}; texture->GetDesc(&desc);
    if (desc.Usage != D3D11_USAGE_DEFAULT || desc.CPUAccessFlags)
      return DXGI_DDI_ERR_UNSUPPORTED;
    if (i == 0) shape = desc;
    else {
      const auto& first = chain.front();
      const auto firstEntry = resourceStorage.find(first.resource);
      if (firstEntry == resourceStorage.end() || firstEntry->second.reservation != first.reservation)
        return DXGI_ERROR_DEVICE_REMOVED;
      const auto& firstAllocation = first.allocation;
      if (desc.Width != shape.Width || desc.Height != shape.Height
          || desc.MipLevels != shape.MipLevels || desc.ArraySize != shape.ArraySize
          || resource->nativeFormat != first.resource->nativeFormat
          || desc.SampleDesc.Count != shape.SampleDesc.Count
          || desc.SampleDesc.Quality != shape.SampleDesc.Quality
          || desc.BindFlags != shape.BindFlags || desc.MiscFlags != shape.MiscFlags
          || bool(resource->shared) != bool(first.shared)
          || bool(allocation) != bool(firstAllocation)
          || (allocation && !allocation->canRotateWith(*firstAllocation))) return E_INVALIDARG;
      if (first.shared && first.shared == resource->shared) return E_INVALIDARG;
    }
    chain.push_back({resource, std::move(reservation), std::move(texture), resource->shared, std::move(allocation)});
  }
  if (chain.size() < 2) return S_OK;
  auto stillLiveLocked = [&] {
    if (device->retired) return false;
    for (const auto& participant : chain) {
      const auto entry = resourceStorage.find(participant.resource);
      if (entry == resourceStorage.end() || entry->second.owner != device
          || entry->second.phase != ResourcePhase::Live
          || entry->second.reservation != participant.reservation) return false;
    }
    return true;
  };
  auto stillLive = [&] {
    std::lock_guard<std::mutex> lock(resourceStorageMutex);
    return stillLiveLocked();
  };
  const bool sharedChain = chain.front().shared != nullptr;
  const bool rotateCaches = !sharedChain || std::all_of(chain.begin(), chain.end(), [](const Participant& p) {
    return p.shared->state.ownerCached;
  });
  std::vector<uint64_t> serials;
  if (sharedChain) {
    // Publish to each OLD allocation before rotating. Publishing dirty cache
    // pixels after the swap would overwrite another buffer's frame. Holding
    // the surface also keeps its backing alive across reentrant callbacks.
    for (const auto& participant : chain) {
      const HRESULT hr = dxvk::umd::publishSharedSurface(backend.Get(),
        context.Get(), device->memory, *participant.shared, device->sharedEpoch);
      if (FAILED(hr)) return hr;
      if (!stillLive()) return DXGI_ERROR_DEVICE_REMOVED;
    }
    if (rotateCaches) {
      serials.reserve(chain.size());
      for (const auto& participant : chain)
        serials.push_back(participant.shared->state.writeSerial);
    }
  }
  if (rotateCaches) {
    D3D11_TEXTURE2D_DESC scratchShape = shape;
    scratchShape.BindFlags = 0; scratchShape.MiscFlags = 0;
    D3D11_TEXTURE2D_DESC old = {};
    if (scratch) scratch->GetDesc(&old);
    if (!scratch || old.Width != scratchShape.Width
        || old.Height != scratchShape.Height || old.MipLevels != scratchShape.MipLevels
        || old.ArraySize != scratchShape.ArraySize || old.Format != scratchShape.Format
        || old.SampleDesc.Count != scratchShape.SampleDesc.Count
        || old.SampleDesc.Quality != scratchShape.SampleDesc.Quality) {
      // Keep the replaced image alive until after the registry lock is gone:
      // its final backend release may itself issue a runtime callback.
      auto previousScratch = std::move(scratch);
      const HRESULT hr = backend->CreateTexture2D(&scratchShape, nullptr, &scratch);
      if (FAILED(hr)) return hr;
      if (!stillLive()) return DXGI_ERROR_DEVICE_REMOVED;
      std::lock_guard<std::mutex> lock(deviceStorageMutex);
      if (device->retired) return DXGI_ERROR_DEVICE_REMOVED;
      device->rotationScratch = scratch;
    }
    device->rotationUsedSinceTrim = true;
    const HRESULT hr = dxvk::umd::submitPrivateTransfer(backend.Get(), context.Get(), stillLive,
      [&](ID3D11DeviceContext* commands) -> HRESULT {
        commands->CopyResource(scratch.Get(), chain.front().texture.Get());
        if (!stillLive()) return DXGI_ERROR_DEVICE_REMOVED;
        for (size_t i = 0; i + 1 < chain.size(); ++i) {
          commands->CopyResource(chain[i].texture.Get(), chain[i + 1].texture.Get());
          if (!stillLive()) return DXGI_ERROR_DEVICE_REMOVED;
        }
        commands->CopyResource(chain.back().texture.Get(), scratch.Get());
        return stillLive() ? S_OK : DXGI_ERROR_DEVICE_REMOVED;
      });
    if (hr != S_OK) return FAILED(hr) ? hr : E_FAIL;
  }
  // Adjacent swaps implement [A,B,C] -> [B,C,A] with no allocation, release or
  // runtime callback after preflight. Runtime resource handles stay in place.
  std::lock_guard<std::mutex> lock(resourceStorageMutex);
  if (!stillLiveLocked()) return DXGI_ERROR_DEVICE_REMOVED;
  bool keepSharedCaches = sharedChain && rotateCaches;
  if (keepSharedCaches) {
    for (size_t i = 0; i < chain.size(); ++i) {
      const auto& state = chain[i].shared->state;
      if (state.writeSerial != serials[i] || !state.damage.empty()) {
        keepSharedCaches = false;
        break;
      }
    }
  }
  for (size_t i = 0; i + 1 < chain.size(); ++i) {
    auto& left = chain[i]; auto& right = chain[i + 1];
    if (left.allocation) left.allocation->swapIdentity(*right.allocation);
    if (keepSharedCaches) std::swap(left.shared->state, right.shared->state);
  }
  for (const auto& participant : chain) {
    if (!participant.shared) continue;
    if (keepSharedCaches) ++participant.shared->state.writeSerial;
    else dxvk::umd::invalidateSharedSurface(*participant.shared);
  }
  return S_OK;
}

HRESULT APIENTRY rotateResourceIdentities(DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES* args) {
  if (!args || !args->hDevice || (args->Resources && !args->pResources)) return E_INVALIDARG;
  DeviceOperation operation(reinterpret_cast<void*>(args->hDevice));
  if (!operation.owner) return DXGI_ERROR_DEVICE_REMOVED;
  dxvk::umd::RuntimeService::Scope scope(operation.owner->service.get());
  try {
    return operation.owner->service->run([&] {
      DeviceOperation worker(operation.storage, operation.owner);
      return rotateResourceData(operation.owner.get(), args);
    });
  } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    catch (...) { return E_FAIL; }
}

// Residency and priority concern VidMm allocations, not the embedded
// renderer's cached image. Capture every owner before calling the runtime;
// private resource bytes can be reclaimed during a reentrant callback.
struct AllocationParticipant {
  void* storage;
  std::shared_ptr<const char> reservation;
  std::shared_ptr<dxvk::umd::RuntimeAllocation> allocation;
  D3DKMT_HANDLE handle;
};

HRESULT captureAllocations(Device* device, const DXGI_DDI_HRESOURCE* resources,
    UINT count, std::vector<AllocationParticipant>& participants, bool allowBackendOnly = false) {
  participants.reserve(count);
  std::lock_guard<std::mutex> lock(resourceStorageMutex);
  if (device->retired) return DXGI_ERROR_DEVICE_REMOVED;
  for (UINT i = 0; i < count; ++i) {
    auto resource = reinterpret_cast<Resource*>(resources[i]);
    const auto entry = resourceStorage.find(resource);
    if (entry == resourceStorage.end() || entry->second.owner != device
        || entry->second.phase != ResourcePhase::Live) return E_INVALIDARG;
    auto allocation = resource->allocationOwner();
    const D3DKMT_HANDLE handle = allocation ? allocation->handle() : 0;
    // Offer/Reclaim can retain a backend-only resource. Residency and
    // priority still require a real VidMm allocation.
    if (!handle && (!allowBackendOnly || allocation || !resource->backend)) return DXGI_DDI_ERR_UNSUPPORTED;
    participants.push_back({resource, entry->second.reservation, std::move(allocation), handle});
  }
  return S_OK;
}

bool allocationsLiveLocked(Device* device, const std::vector<AllocationParticipant>& participants) {
  if (device->retired) return false;
  for (const auto& participant : participants) {
    const auto entry = resourceStorage.find(participant.storage);
    if (entry == resourceStorage.end() || entry->second.owner != device
        || entry->second.phase != ResourcePhase::Live
        || entry->second.reservation != participant.reservation
        || (participant.allocation && participant.allocation->handle() != participant.handle)) return false;
  }
  return true;
}

HRESULT queryResourceResidencyData(Device* device, const DXGI_DDI_ARG_QUERYRESOURCERESIDENCY& args) {
  std::vector<AllocationParticipant> participants;
  HRESULT hr = captureAllocations(device, args.pResources, UINT(args.Resources), participants);
  if (hr != S_OK) return hr;
  std::vector<D3DKMT_HANDLE> handles;
  handles.reserve(participants.size());
  for (const auto& participant : participants) handles.push_back(participant.handle);
  std::vector<D3DDDI_RESIDENCYSTATUS> statuses(participants.size());
  auto live = [&] {
    std::lock_guard<std::mutex> lock(resourceStorageMutex);
    return allocationsLiveLocked(device, participants);
  };
  hr = device->memory.queryResidency(handles.data(), UINT(handles.size()), statuses.data(), live);
  if (hr != S_OK) return hr;
  std::vector<DXGI_DDI_RESIDENCY> staged;
  staged.reserve(statuses.size());
  HRESULT result = S_OK;
  // Map the two distinct official enum types explicitly. The DXGI table and
  // the kernel callback arrays are never reinterpreted as one another.
  for (const auto status : statuses) {
    switch (status) {
      case D3DDDI_RESIDENCYSTATUS_RESIDENTINGPUMEMORY:
        staged.push_back(DXGI_DDI_RESIDENCY_FULLY_RESIDENT); break;
      case D3DDDI_RESIDENCYSTATUS_RESIDENTINSHAREDMEMORY:
        staged.push_back(DXGI_DDI_RESIDENCY_RESIDENT_IN_SHARED_MEMORY);
        if (result == S_OK) result = S_RESIDENT_IN_SHARED_MEMORY;
        break;
      case D3DDDI_RESIDENCYSTATUS_NOTRESIDENT:
        staged.push_back(DXGI_DDI_RESIDENCY_EVICTED_TO_DISK); result = S_NOT_RESIDENT; break;
      default: return E_FAIL;
    }
  }
  std::lock_guard<std::mutex> lock(resourceStorageMutex);
  if (!allocationsLiveLocked(device, participants)) return DXGI_ERROR_DEVICE_REMOVED;
  std::copy(staged.begin(), staged.end(), args.pStatus);
  return result;
}

HRESULT APIENTRY queryResourceResidency(DXGI_DDI_ARG_QUERYRESOURCERESIDENCY* args) {
  if (!args || !args->hDevice || !args->Resources || !args->pResources || !args->pStatus)
    return E_INVALIDARG;
  // Resources is SIZE_T in the actual WDK. Bound it before narrowing or
  // reading either caller array, including values larger than UINT_MAX.
  if (args->Resources > dxvk::umd::residencyBatchLimit) return DXGI_DDI_ERR_UNSUPPORTED;
  const auto request = *args;
  DeviceOperation operation(reinterpret_cast<void*>(request.hDevice));
  if (!operation.owner) return DXGI_ERROR_DEVICE_REMOVED;
  dxvk::umd::RuntimeService::Scope scope(operation.owner->service.get());
  try {
    return operation.owner->service->run([&] {
      DeviceOperation worker(operation.storage, operation.owner);
      return queryResourceResidencyData(operation.owner.get(), request);
    });
  } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    catch (...) { return E_FAIL; }
}

HRESULT APIENTRY setResourcePriority(DXGI_DDI_ARG_SETRESOURCEPRIORITY* args) {
  if (!args || !args->hDevice || !args->hResource) return E_INVALIDARG;
  const auto request = *args;
  DeviceOperation operation(reinterpret_cast<void*>(request.hDevice));
  if (!operation.owner) return DXGI_ERROR_DEVICE_REMOVED;
  dxvk::umd::RuntimeService::Scope scope(operation.owner->service.get());
  try {
    return operation.owner->service->run([&] {
      DeviceOperation worker(operation.storage, operation.owner);
      auto device = operation.owner.get();
      std::vector<AllocationParticipant> participants;
      HRESULT hr = captureAllocations(device, &request.hResource, 1, participants);
      if (hr != S_OK) return hr;
      auto live = [&] {
        std::lock_guard<std::mutex> lock(resourceStorageMutex);
        return allocationsLiveLocked(device, participants);
      };
      hr = device->memory.setPriority(participants.front().handle, request.Priority, live);
      return live() ? hr : DXGI_ERROR_DEVICE_REMOVED;
    });
  } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    catch (...) { return E_FAIL; }
}

HRESULT resolveSharedResourceData(Device* device, DXGI_DDI_HRESOURCE handle) {
  // Shared publication maps one staging buffer. Reentrant Present/Resolve
  // and allocation rotation must not use that same buffer or replace its
  // allocation while the runtime services Lock/Unlock/Render callbacks.
  if (device->presentActive.exchange(true)) return DXGI_ERROR_WAS_STILL_DRAWING;
  struct ResolveScope {
    Device* device;
    ~ResolveScope() { device->resolvingShared = nullptr; device->presentActive = false; }
  } resolveScope{device};
  if (device->rotationActive) return DXGI_ERROR_WAS_STILL_DRAWING;
  auto resource = reinterpret_cast<Resource*>(handle);
  std::shared_ptr<const char> reservation;
  std::shared_ptr<dxvk::umd::SharedSurface> surface;
  ComPtr<ID3D11Device> backend;
  ComPtr<ID3D11DeviceContext> context;
  {
    std::lock_guard<std::mutex> lock(deviceStorageMutex);
    if (device->retired) return DXGI_ERROR_DEVICE_REMOVED;
    backend = device->backend; context = device->context;
  }
  if (!backend || !context) return DXGI_ERROR_DEVICE_REMOVED;
  {
    std::lock_guard<std::mutex> lock(resourceStorageMutex);
    const auto entry = resourceStorage.find(resource);
    if (entry == resourceStorage.end() || entry->second.owner != device
        || entry->second.phase != ResourcePhase::Live) return E_INVALIDARG;
    if (!resource->shared || !resource->shared->allocation.handle()) return DXGI_DDI_ERR_UNSUPPORTED;
    reservation = entry->second.reservation; surface = resource->shared;
  }
  const auto allocation = surface->allocation.handle();
  device->resolvingShared = surface.get();
  auto live = [&] {
    std::lock_guard<std::mutex> lock(resourceStorageMutex);
    const auto entry = resourceStorage.find(resource);
    return !device->retired && entry != resourceStorage.end()
      && entry->second.owner == device && entry->second.phase == ResourcePhase::Live
      && entry->second.reservation == reservation && surface->allocation.handle() == allocation;
  };
  // Publishing a dirty cache performs a synchronized GPU readback and a
  // balanced KMD upload. It must finish before handing ownership to the next
  // user. Even a clean cache still owes submission of partially built commands.
  HRESULT hr = dxvk::umd::publishSharedSurface(backend.Get(), context.Get(),
    device->memory, *surface, device->sharedEpoch);
  if (!live()) return DXGI_ERROR_DEVICE_REMOVED;
  if (hr != S_OK) return FAILED(hr) ? hr : E_FAIL;
  hr = dxvk::umd::flushRuntimeSubmission(context.Get());
  if (!live()) return DXGI_ERROR_DEVICE_REMOVED;
  if (hr != S_OK) return FAILED(hr) ? hr : E_FAIL;
  // The next owner can change the linear allocation without touching this
  // cache. Invalidate only this successful handoff; failed publication leaves
  // local dirty pixels authoritative and available for a later retry.
  dxvk::umd::invalidateSharedSurface(*surface);
  return S_OK;
}

HRESULT APIENTRY resolveSharedResource(DXGI_DDI_ARG_RESOLVESHAREDRESOURCE* args) {
  if (!args || !args->hDevice || !args->hResource) return E_INVALIDARG;
  const auto request = *args;
  DeviceOperation operation(reinterpret_cast<void*>(request.hDevice));
  if (!operation.owner) return DXGI_ERROR_DEVICE_REMOVED;
  dxvk::umd::RuntimeService::Scope scope(operation.owner->service.get());
  try {
    return operation.owner->service->run([&] {
      DeviceOperation worker(operation.storage, operation.owner);
      return resolveSharedResourceData(operation.owner.get(), request.hResource);
    });
  } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    catch (...) { return E_FAIL; }
}

template<typename Request>
HRESULT bltData(Device* device, const Request& request) {
  if (device->presentActive.exchange(true)) return DXGI_ERROR_WAS_STILL_DRAWING;
  struct BltScope {
    Device* device;
    ~BltScope() { device->resolvingShared = nullptr; device->presentActive = false; }
  } scope{device};
  if (device->rotationActive) return DXGI_ERROR_WAS_STILL_DRAWING;
  ComPtr<ID3D11Device> backend;
  ComPtr<ID3D11DeviceContext> context;
  {
    std::lock_guard<std::mutex> lock(deviceStorageMutex);
    if (device->retired) return DXGI_ERROR_DEVICE_REMOVED;
    backend = device->backend; context = device->context;
  }
  if (!backend || !context) return DXGI_ERROR_DEVICE_REMOVED;
  struct Participant {
    void* storage = nullptr;
    std::shared_ptr<const char> reservation;
    ComPtr<ID3D11Texture2D> image;
    std::shared_ptr<dxvk::umd::SharedSurface> shared;
    UINT bindings = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  } source, destination;
  {
    std::lock_guard<std::mutex> lock(resourceStorageMutex);
    for (auto pair : {std::pair{request.hSrcResource, &source}, std::pair{request.hDstResource, &destination}}) {
      auto resource = reinterpret_cast<Resource*>(pair.first);
      const auto entry = resourceStorage.find(resource);
      if (entry == resourceStorage.end() || entry->second.owner != device
          || entry->second.phase != ResourcePhase::Live) return E_INVALIDARG;
      auto& participant = *pair.second;
      participant.storage = resource; participant.reservation = entry->second.reservation;
      participant.shared = resource->shared; participant.bindings = resource->nativeBindFlags;
      participant.format = resource->nativeFormat;
      if (!resource->backend || FAILED(resource->backend.As(&participant.image))) return DXGI_DDI_ERR_UNSUPPORTED;
    }
  }
  if (!(source.bindings & D3D10_DDI_BIND_PRESENT)
      || !(destination.bindings & D3D10_DDI_BIND_RENDER_TARGET)) return DXGI_DDI_ERR_UNSUPPORTED;
  // Present Blt publishes into DWM's real paired shared allocation. A private
  // cache alone cannot satisfy that handoff and must not return success.
  if (request.Flags.Present && !destination.shared) return DXGI_DDI_ERR_UNSUPPORTED;
  D3D11_TEXTURE2D_DESC srcDesc{}, dstDesc{};
  source.image->GetDesc(&srcDesc); destination.image->GetDesc(&dstDesc);
  if (source.format != DXGI_FORMAT_UNKNOWN) srcDesc.Format = source.format;
  if (destination.format != DXGI_FORMAT_UNKNOWN) dstDesc.Format = destination.format;
  SurfaceRect srcRect = SurfaceRect::full();
  if constexpr (std::is_same_v<Request, DXGI_DDI_ARG_BLT1>)
    srcRect = {request.SrcLeft, request.SrcTop, request.SrcRight, request.SrcBottom};
  dxvk::umd::BltPlan plan;
  HRESULT hr = dxvk::umd::bltPlan(srcDesc, dstDesc, request.SrcSubresource, request.DstSubresource,
    request.DstLeft, request.DstTop, request.DstRight, request.DstBottom,
    request.Flags.Value, UINT(request.Rotate), plan, srcRect);
  if (hr != S_OK) return hr == DXGI_ERROR_UNSUPPORTED ? DXGI_DDI_ERR_UNSUPPORTED : hr;
  auto live = [&] {
    std::lock_guard<std::mutex> lock(resourceStorageMutex);
    if (device->retired) return false;
    for (const auto* participant : {&source, &destination}) {
      const auto entry = resourceStorage.find(participant->storage);
      if (entry == resourceStorage.end() || entry->second.owner != device
          || entry->second.phase != ResourcePhase::Live
          || entry->second.reservation != participant->reservation) return false;
    }
    return true;
  };
  const auto epoch = device->sharedEpoch;
  if (source.shared) {
    hr = dxvk::umd::refreshSharedSurface(backend.Get(), context.Get(), device->memory, *source.shared, epoch, srcRect);
    if (!live()) return DXGI_ERROR_DEVICE_REMOVED;
    if (hr != S_OK) return FAILED(hr) ? hr : E_FAIL;
  }
  const bool wholeDestination = request.DstLeft == 0 && request.DstTop == 0
    && plan.width == std::max(1u, dstDesc.Width >> (request.DstSubresource % dstDesc.MipLevels))
    && plan.height == std::max(1u, dstDesc.Height >> (request.DstSubresource % dstDesc.MipLevels));
  const SurfaceRect dstRect{request.DstLeft, request.DstTop, request.DstRight, request.DstBottom};
  if (destination.shared && !wholeDestination) {
    hr = dxvk::umd::refreshSharedSurface(backend.Get(), context.Get(), device->memory, *destination.shared, epoch, dstRect);
    if (!live()) return DXGI_ERROR_DEVICE_REMOVED;
    if (hr != S_OK) return FAILED(hr) ? hr : E_FAIL;
  }
  hr = dxvk::umd::bltTexture2D(backend.Get(), context.Get(), source.image.Get(), destination.image.Get(),
    request.SrcSubresource, request.DstSubresource, request.DstLeft, request.DstTop, UINT(request.Rotate), plan, live);
  if (!live()) return DXGI_ERROR_DEVICE_REMOVED;
  if (hr != S_OK) return FAILED(hr) ? hr : E_FAIL;
  if (destination.shared) {
    if (wholeDestination) dxvk::umd::sharedWroteWhole(destination.shared->state, epoch);
    else dxvk::umd::sharedWroteRegion(destination.shared->state, dstRect);
  }
  if (request.Flags.Present) {
    device->resolvingShared = destination.shared.get();
    hr = dxvk::umd::publishSharedSurface(backend.Get(), context.Get(), device->memory, *destination.shared, epoch);
    if (!live()) return DXGI_ERROR_DEVICE_REMOVED;
    if (hr != S_OK) return FAILED(hr) ? hr : E_FAIL;
    hr = dxvk::umd::flushRuntimeSubmission(context.Get());
    if (!live()) return DXGI_ERROR_DEVICE_REMOVED;
    if (hr != S_OK) return FAILED(hr) ? hr : E_FAIL;
    dxvk::umd::invalidateSharedSurface(*destination.shared);
    openSharedEpoch(device);
  }
  return S_OK;
}

template<typename Request>
HRESULT APIENTRY blt(Request* args) {
  if (!args || !args->hDevice || !args->hSrcResource || !args->hDstResource) return E_INVALIDARG;
  const auto request = *args;
  DeviceOperation operation(reinterpret_cast<void*>(request.hDevice));
  if (!operation.owner) return DXGI_ERROR_DEVICE_REMOVED;
  dxvk::umd::RuntimeService::Scope scope(operation.owner->service.get());
  try {
    return operation.owner->service->run([&] {
      DeviceOperation worker(operation.storage, operation.owner);
      return bltData(operation.owner.get(), request);
    });
  } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    catch (...) { return E_FAIL; }
}

HRESULT publishPresentData(Device* device, DXGI_DDI_HRESOURCE storage, bool primaryOnly,
    const std::function<HRESULT(dxvk::umd::RuntimeAllocation&, const std::function<bool()>&)>& submit) {
  try {
    // A nested Present for another resource can also reenter the same shared
    // publication sweep while its staging texture is mapped.
    if (device->resolvingShared) return DXGI_ERROR_WAS_STILL_DRAWING;
    if (device->presentActive.exchange(true)) return DXGI_ERROR_WAS_STILL_DRAWING;
    struct DevicePresentScope {
      Device* device;
      ~DevicePresentScope() { device->presentActive = false; }
    } devicePresentScope{device};
    auto resource = reinterpret_cast<Resource*>(storage);
    std::shared_ptr<const char> reservation;
    std::shared_ptr<PresentSurface> surface;
    ComPtr<ID3D11Resource> image;
    ComPtr<ID3D11Device> backend;
    ComPtr<ID3D11DeviceContext> context;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    {
      std::lock_guard<std::mutex> lock(deviceStorageMutex);
      if (device->retired) return DXGI_ERROR_DEVICE_REMOVED;
      if (device->rotationActive) return DXGI_ERROR_WAS_STILL_DRAWING;
      backend = device->backend; context = device->context;
    }
    if (!backend || !context) return DXGI_ERROR_DEVICE_REMOVED;
    {
      std::lock_guard<std::mutex> lock(resourceStorageMutex);
      const auto entry = resourceStorage.find(resource);
      if (entry == resourceStorage.end() || entry->second.owner != device
          || entry->second.phase != ResourcePhase::Live) return E_INVALIDARG;
      if (!resource->backend || !resource->present || !resource->present->backing().handle())
        return E_INVALIDARG;
      if (primaryOnly && !resource->present->backing().primary()) return DXGI_DDI_ERR_UNSUPPORTED;
      reservation = entry->second.reservation;
      surface = resource->present; image = resource->backend;
      format = resource->nativeFormat;
    }
    // A callback may reenter Present while this surface's staging texture is
    // mapped. A second copy/map of that same readback is not legal.
    if (surface->active.exchange(true)) return DXGI_ERROR_WAS_STILL_DRAWING;
    struct PresentScope {
      PresentSurface* surface;
      Device* device;
      ~PresentScope() { device->resolvingShared = nullptr; surface->active = false; }
    } presentScope{surface.get(), device};
    if (surface->shared) device->resolvingShared = surface->shared.get();
    auto stillLive = [&] {
      std::lock_guard<std::mutex> lock(resourceStorageMutex);
      const auto entry = resourceStorage.find(resource);
      return !device->retired && entry != resourceStorage.end()
        && entry->second.owner == device && entry->second.phase == ResourcePhase::Live
        && entry->second.reservation == reservation;
    };
    // Pin the presentation owner before the shared-surface sweep: publishing
    // any other dirty surface can itself retire this Resource through LockCb.
    HRESULT hr = publishSharedSurfaces(device, surface->shared.get());
    if (!stillLive()) return DXGI_ERROR_DEVICE_REMOVED;
    if (FAILED(hr)) return hr;
    if (surface->shared) {
      // VidMM already owns a clean shared surface. Publish only local writes
      // before handing its allocation to the display scheduler.
      hr = dxvk::umd::publishSharedSurface(backend.Get(), context.Get(),
        device->memory, *surface->shared, device->sharedEpoch);
      if (!stillLive()) return DXGI_ERROR_DEVICE_REMOVED;
      if (hr != S_OK) return FAILED(hr) ? hr : E_FAIL;
      hr = submit(surface->backing(), stillLive);
      return stillLive() ? hr : DXGI_ERROR_DEVICE_REMOVED;
    }
    ComPtr<ID3D11Texture2D> source;
    hr = image.As(&source);
    if (FAILED(hr)) return hr;
    D3D11_TEXTURE2D_DESC sourceDesc{}; source->GetDesc(&sourceDesc);
    auto readback = surface->readback;
    if (!readback) {
      auto desc = sourceDesc;
      desc.Format = dxvk::umd::presentStorageFormat(format, sourceDesc.SampleDesc.Count);
      desc.SampleDesc = {1, 0};
      desc.Usage = D3D11_USAGE_STAGING; desc.BindFlags = 0;
      desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ; desc.MiscFlags = 0;
      hr = backend->CreateTexture2D(&desc, nullptr, &readback);
      if (!stillLive()) return DXGI_ERROR_DEVICE_REMOVED;
      if (FAILED(hr)) return hr;
      surface->readback = readback;
    }
    ComPtr<ID3D11Texture2D> resolved;
    if (sourceDesc.SampleDesc.Count > 1) {
      // The typeless PRESENT cache is resolved in encoded UNORM space into
      // a GPU image, before copying its exact bytes to CPU-readable staging.
      if (dxvk::umd::presentX8Format(format)) return DXGI_DDI_ERR_UNSUPPORTED;
      auto desc = sourceDesc; desc.SampleDesc = {1, 0};
      desc.Format = dxvk::umd::presentStorageFormat(format, sourceDesc.SampleDesc.Count);
      hr = backend->CreateTexture2D(&desc, nullptr, &resolved);
      if (!stillLive()) return DXGI_ERROR_DEVICE_REMOVED;
      if (hr != S_OK) return FAILED(hr) ? hr : E_FAIL;
      if (!resolved) return E_FAIL;
    }
    {
      dxvk::umd::UnpredicatedTransfer transfer(context.Get());
      if (resolved) {
        context->ResolveSubresource(resolved.Get(), 0, source.Get(), 0, dxvk::umd::bltLinearFormat(format));
        if (!stillLive()) return DXGI_ERROR_DEVICE_REMOVED;
      }
      context->CopyResource(readback.Get(), resolved ? resolved.Get() : source.Get());
    }
    if (!stillLive()) return DXGI_ERROR_DEVICE_REMOVED;
    hr = backend->GetDeviceRemovedReason();
    if (FAILED(hr)) return hr;
    D3D11_MAPPED_SUBRESOURCE map = {};
    // Synchronous Map is the GPU completion barrier before any guest CPU
    // publication. Correctness checkpoint; this is not a zero-copy path.
    hr = context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &map);
    if (FAILED(hr)) return hr;
    struct Unmap {
      ComPtr<ID3D11DeviceContext> context;
      ComPtr<ID3D11Texture2D> resource;
      ~Unmap() { context->Unmap(resource.Get(), 0); }
    } unmap = {context, readback};
    if (!stillLive()) return DXGI_ERROR_DEVICE_REMOVED;
    hr = device->memory.upload(surface->allocation, map.pData, map.RowPitch);
    if (!stillLive()) return DXGI_ERROR_DEVICE_REMOVED;
    if (FAILED(hr)) return hr;
    hr = submit(surface->allocation, stillLive);
    return stillLive() ? hr : DXGI_ERROR_DEVICE_REMOVED;
  } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    catch (...) { return E_FAIL; }
}

HRESULT presentData(Device* device, DXGI_DDI_ARG_PRESENT* args) {
  // DXGI can allow flexible refresh on a composed blit. PresentCb receives
  // the original DXGI context and schedules the presentation.
  if (args->SrcSubResourceIndex || args->DstSubResourceIndex || !args->pDXGIContext
      || args->Flags.Blt == args->Flags.Flip || args->Flags.PreferRight || args->Flags.TemporaryMono
      || args->Flags.AllowTearing || args->Flags.Reserved) return E_INVALIDARG;
  auto target = reinterpret_cast<Resource*>(args->hDstResource);
  std::shared_ptr<dxvk::umd::RuntimeAllocation> destination;
  std::shared_ptr<const char> reservation;
  if (target) {
    std::lock_guard lock(resourceStorageMutex);
    auto it = resourceStorage.find(target);
    if (it == resourceStorage.end() || it->second.owner != device ||
        it->second.phase != ResourcePhase::Live) return E_INVALIDARG;
    destination = target->allocationOwner();
    if (!destination || !destination->handle()) return E_INVALIDARG;
    reservation = it->second.reservation;
  }
  return publishPresentData(device, args->hSurfaceToPresent, false,
    [&](auto& allocation, const auto& sourceLive) {
      auto live = [&] {
        if (!sourceLive()) return false;
        if (!target) return true;
        std::lock_guard lock(resourceStorageMutex);
        auto it = resourceStorage.find(target);
        return it != resourceStorage.end() && it->second.reservation == reservation
            && it->second.phase == ResourcePhase::Live;
      };
      return device->memory.present(allocation, *args, live, destination ? destination->handle() : 0);
    });
}

HRESULT APIENTRY setDisplayMode(DXGI_DDI_ARG_SETDISPLAYMODE* args) {
  if (!args || !args->hDevice || !args->hResource || args->SubResourceIndex) return E_INVALIDARG;
  const auto request = *args;
  DeviceOperation operation(reinterpret_cast<void*>(request.hDevice));
  if (!operation.owner) return DXGI_ERROR_DEVICE_REMOVED;
  dxvk::umd::RuntimeService::Scope scope(operation.owner->service.get());
  try {
    return operation.owner->service->run([&] {
      DeviceOperation worker(operation.storage, operation.owner);
      auto device = operation.owner.get();
      return publishPresentData(device, request.hResource, true,
        [&](auto& allocation, const auto& live) { return device->memory.setDisplayMode(allocation, live); });
    });
  } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    catch (...) { return E_FAIL; }
}

HRESULT APIENTRY getGammaCaps(DXGI_DDI_ARG_GET_GAMMA_CONTROL_CAPS* args) {
  if (!args || !args->hDevice || !args->pGammaCapabilities) return E_INVALIDARG;
  DeviceOperation operation(reinterpret_cast<void*>(args->hDevice));
  if (!operation.owner || operation.owner->retired) return DXGI_ERROR_DEVICE_REMOVED;
  if (!operation.owner->scanoutGamma) return DXGI_DDI_ERR_UNSUPPORTED;
  auto& caps = *args->pGammaCapabilities;
  caps = {};
  caps.ScaleAndOffsetSupported = TRUE;
  caps.MaxConvertedValue = 1.0f;
  caps.NumGammaControlPoints = 256;
  for (UINT i = 0; i < caps.NumGammaControlPoints; ++i)
    caps.ControlPointPositions[i] = float(i) / 255.0f;
  return S_OK;
}

HRESULT APIENTRY present(DXGI_DDI_ARG_PRESENT* args) {
  if (!args || !args->hDevice || !args->hSurfaceToPresent) return E_INVALIDARG;
  DeviceOperation operation(reinterpret_cast<void*>(args->hDevice));
  if (!operation.owner) return DXGI_ERROR_DEVICE_REMOVED;
  try {
    return operation.owner->service->run([&] {
      DeviceOperation worker(operation.storage, operation.owner);
      auto device = operation.owner.get();
      const HRESULT hr = presentData(device, args);
      if (!device->retired && device->pendingVideoCount) pollPendingVideoDecodes(device);
      if (!device->retired) openSharedEpoch(device);
      return hr;
    });
  } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    catch (...) { return E_FAIL; }
}
}

SIZE_T dxvk::umd::privateDeviceSize() { return sizeof(DevicePrivate); }

namespace {
#include "umd_video_ddi.inl"
#include "umd_d3d11_ddi.inl"
#include "umd_d3d11_shader.inl"
#include "umd_d3d11_1_ddi.inl"
#include "umd_wddm_ddi.inl"

template<typename Table>
void populateDeviceFunctions(Table* table) {
  constexpr bool modern = wddmDeviceTable<Table>;
  constexpr bool extended = modern || std::is_same_v<Table, D3D11_1DDI_DEVICEFUNCS>;
  using Signature = std::conditional_t<extended, D3D11_1DDIARG_STAGE_IO_SIGNATURES, D3D10DDIARG_STAGE_IO_SIGNATURES>;
  using Raster = std::conditional_t<modern, D3DWDDM2_0DDI_RASTERIZER_DESC,
    std::conditional_t<extended, D3D11_1_DDI_RASTERIZER_DESC, D3D10_DDI_RASTERIZER_DESC>>;
  *table = {};
  if constexpr (modern) table->pfnGetResourceLayout = deviceEntry<getResourceLayout>;
  if constexpr (modern && !std::is_same_v<Table, D3DWDDM2_0DDI_DEVICEFUNCS>) {
    table->pfnAcquireResource = resourceToken<true>;
    table->pfnReleaseResource = resourceToken<false>;
  }
  if constexpr (std::is_same_v<Table, D3DWDDM2_6DDI_DEVICEFUNCS>)
    table->pfnQueryScanoutCaps = deviceEntry<queryScanout>;
  table->pfnDestroyResource = deviceEntry<destroyResource>;
  table->pfnCalcPrivateOpenedResourceSize = deviceEntry<openedResourceSize>;
  table->pfnOpenResource = deviceEntry<openResource>;
  table->pfnDestroyShaderResourceView = deviceEntry<destroyShaderView>;
  // Explicitly tag every predicated DDI at registration. State changes,
  // queries, Map/Unmap and Flush retain the ordinary non-predicated wrapper.
  table->pfnGenMips = deviceEntry<generateMips, true>;
  table->pfnVsSetShaderResources = deviceEntry<setShaderResources<dxvk::umd::ShaderStage::Vertex>>;
  table->pfnGsSetShaderResources = deviceEntry<setShaderResources<dxvk::umd::ShaderStage::Geometry>>;
  table->pfnPsSetShaderResources = deviceEntry<setShaderResources<dxvk::umd::ShaderStage::Pixel>>;
  table->pfnCalcPrivateSamplerSize = deviceEntry<samplerSize>;
  table->pfnCreateSampler = deviceEntry<createSampler>;
  table->pfnDestroySampler = deviceEntry<destroySampler>;
  table->pfnVsSetSamplers = deviceEntry<setSamplers<dxvk::umd::ShaderStage::Vertex>>;
  table->pfnGsSetSamplers = deviceEntry<setSamplers<dxvk::umd::ShaderStage::Geometry>>;
  table->pfnPsSetSamplers = deviceEntry<setSamplers<dxvk::umd::ShaderStage::Pixel>>;
  if constexpr (modern)
    table->pfnCalcPrivateRenderTargetViewSize = deviceEntry<viewStorageSize<RenderTarget, D3DWDDM2_0DDIARG_CREATERENDERTARGETVIEW>>;
  else table->pfnCalcPrivateRenderTargetViewSize = deviceEntry<targetSize>;
  table->pfnDestroyRenderTargetView = deviceEntry<destroyTarget>;
  table->pfnClearRenderTargetView = deviceEntry<clearTarget, true>;
  table->pfnDestroyDepthStencilView = deviceEntry<destroyDepthView>;
  table->pfnClearDepthStencilView = deviceEntry<clearDepthView, true>;
  table->pfnCalcPrivateDepthStencilStateSize = deviceEntry<depthStateSize>;
  table->pfnCreateDepthStencilState = deviceEntry<createDepthState>;
  table->pfnDestroyDepthStencilState = deviceEntry<destroyDepthState>;
  table->pfnSetDepthStencilState = deviceEntry<setDepthState>;
  table->pfnResourceCopy = deviceEntry<copyResource, true>;
  table->pfnResourceResolveSubresource = deviceEntry<resolveResource, true>;
  if constexpr (modern) table->pfnCheckFormatSupport = deviceEntry<checkCaptureFormat>;
  else if constexpr (extended) table->pfnCheckFormatSupport = deviceEntry<checkDecoderFormatSupport>;
  else table->pfnCheckFormatSupport = deviceEntry<checkFormat>;
  if constexpr (modern) table->pfnCheckMultisampleQualityLevels = deviceEntry<checkSampleQuality>;
  else table->pfnCheckMultisampleQualityLevels = deviceEntry<checkMultisample>;
  if constexpr (extended) {
    table->pfnResourceCopyRegion = deviceEntry<copyRegion1, true>;
    table->pfnResourceUpdateSubresourceUP = deviceEntry<updateResource1, true>;
    table->pfnDefaultConstantBufferUpdateSubresourceUP = deviceEntry<updateResource1, true>;
    if constexpr (modern) table->pfnFlush = deviceEntry<flushContexts>;
    else table->pfnFlush = deviceEntry<flush1>;
    table->pfnDiscard = deviceEntry<discardView>;
    table->pfnClearView = deviceEntry<clearView1, true>;
    table->pfnCheckDirectFlipSupport = deviceEntry<checkDirectFlip>;
    table->pfnDynamicConstantBufferMapNoOverwrite = deviceEntry<mapResource>;
  } else {
    table->pfnFlush = deviceEntry<flush>;
    table->pfnResourceCopyRegion = deviceEntry<copyRegion, true>;
    table->pfnResourceUpdateSubresourceUP = deviceEntry<updateResource, true>;
    table->pfnDefaultConstantBufferUpdateSubresourceUP = deviceEntry<updateResource, true>;
  }
  if constexpr (modern) {
    table->pfnCalcPrivateQuerySize = deviceEntry<viewStorageSize<RegisteredChildPrivate, D3DWDDM2_0DDIARG_CREATEQUERY>>;
    table->pfnCreateQuery = deviceEntry<createContextQuery>;
  } else {
    table->pfnCalcPrivateQuerySize = deviceEntry<querySize>;
    table->pfnCreateQuery = deviceEntry<createQuery>;
  }
  table->pfnDestroyQuery = deviceEntry<destroyQuery>;
  table->pfnQueryBegin = deviceEntry<beginQuery>;
  table->pfnQueryEnd = deviceEntry<endQuery>;
  table->pfnQueryGetData = deviceEntry<getQueryData>;
  table->pfnSetPredication = deviceEntry<setPredication>;
  table->pfnResourceMap = deviceEntry<mapResource>;
  table->pfnResourceUnmap = deviceEntry<unmapResource>;
  table->pfnStagingResourceMap = deviceEntry<mapResource>;
  table->pfnStagingResourceUnmap = deviceEntry<unmapResource>;
  table->pfnResourceIsStagingBusy = deviceEntry<isStagingBusy>;
  table->pfnResourceReadAfterWriteHazard = deviceEntry<resourceHazard>;
  table->pfnShaderResourceViewReadAfterWriteHazard = deviceEntry<shaderViewHazard>;
  table->pfnDynamicIABufferMapDiscard = deviceEntry<mapResource>;
  table->pfnDynamicIABufferMapNoOverwrite = deviceEntry<mapResource>;
  table->pfnDynamicIABufferUnmap = deviceEntry<unmapResource>;
  table->pfnDynamicConstantBufferMapDiscard = deviceEntry<mapResource>;
  table->pfnDynamicConstantBufferUnmap = deviceEntry<unmapResource>;
  table->pfnDynamicResourceMapDiscard = deviceEntry<mapResource>;
  table->pfnDynamicResourceUnmap = deviceEntry<unmapResource>;
  table->pfnCalcPrivateShaderSize = deviceEntry<shaderSize<Signature>>;
  table->pfnSoSetTargets = deviceEntry<setStreamTargets>;
  table->pfnDestroyShader = deviceEntry<destroyShader>;
  table->pfnVsSetConstantBuffers = constantBufferEntry<extended, dxvk::umd::ShaderStage::Vertex>();
  table->pfnGsSetConstantBuffers = constantBufferEntry<extended, dxvk::umd::ShaderStage::Geometry>();
  table->pfnPsSetConstantBuffers = constantBufferEntry<extended, dxvk::umd::ShaderStage::Pixel>();
  table->pfnSetViewports = deviceEntry<setViewports>;
  table->pfnSetScissorRects = deviceEntry<setScissors>;
  table->pfnCalcPrivateRasterizerStateSize = deviceEntry<rasterizerSize<Raster>>;
  table->pfnCreateRasterizerState = deviceEntry<createRasterizer<Raster>>;
  table->pfnDestroyRasterizerState = deviceEntry<destroyRasterizer>;
  table->pfnSetRasterizerState = deviceEntry<setRasterizer>;
  table->pfnIaSetIndexBuffer = deviceEntry<setIndexBuffer>;
  table->pfnIaSetVertexBuffers = deviceEntry<setVertexBuffers>;
  table->pfnCalcPrivateElementLayoutSize = deviceEntry<layoutSize>;
  table->pfnCreateElementLayout = deviceEntry<createLayout>;
  table->pfnDestroyElementLayout = deviceEntry<destroyLayout>;
  table->pfnIaSetInputLayout = deviceEntry<setLayout>;
  table->pfnDestroyBlendState = deviceEntry<destroyBlend>;
  table->pfnSetBlendState = deviceEntry<setBlend>;
  table->pfnDraw = deviceEntry<draw, true>;
  table->pfnDrawAuto = deviceEntry<drawAuto, true>;
  table->pfnDrawIndexed = deviceEntry<drawIndexed, true>;
  table->pfnDrawInstanced = deviceEntry<drawInstanced, true>;
  table->pfnDrawIndexedInstanced = deviceEntry<drawIndexedInstanced, true>;
  table->pfnCheckCounterInfo = deviceEntry<counterInfo>;
  table->pfnCheckCounter = deviceEntry<checkCounter>;
  table->pfnSetTextFilterSize = deviceEntry<setTextFilterSize>;
  table->pfnDestroyDevice = destroyDevice;
  if constexpr (std::is_same_v<Table, D3D10DDI_DEVICEFUNCS>) {
    table->pfnCreateVertexShader = deviceEntry<createVertexShader>;
    table->pfnCreatePixelShader = deviceEntry<createPixelShader>;
    table->pfnCreateGeometryShader = deviceEntry<createGeometryShader>;
    table->pfnVsSetShader = deviceEntry<setShader10<dxvk::umd::ShaderStage::Vertex>>;
    table->pfnPsSetShader = deviceEntry<setShader10<dxvk::umd::ShaderStage::Pixel>>;
    table->pfnGsSetShader = deviceEntry<setShader10<dxvk::umd::ShaderStage::Geometry>>;
    table->pfnIaSetTopology = deviceEntry<setTopology11>;
    table->pfnCreateRenderTargetView = deviceEntry<createTarget>;
    table->pfnCalcPrivateResourceSize = deviceEntry<resourceSize>;
    table->pfnCreateResource = deviceEntry<createResource>;
    table->pfnCalcPrivateShaderResourceViewSize = deviceEntry<shaderViewSize>;
    table->pfnCreateShaderResourceView = deviceEntry<createShaderView>;
    table->pfnCalcPrivateDepthStencilViewSize = deviceEntry<depthViewSize>;
    table->pfnCreateDepthStencilView = deviceEntry<createDepthView>;
    table->pfnCalcPrivateGeometryShaderWithStreamOutput = deviceEntry<geometryStreamSize>;
    table->pfnCreateGeometryShaderWithStreamOutput = deviceEntry<createGeometryStream>;
    table->pfnSetRenderTargets = deviceEntry<setRenderTargets>;
    table->pfnCalcPrivateBlendStateSize = deviceEntry<blendSize>;
    table->pfnCreateBlendState = deviceEntry<createBlend>;
    table->pfnRelocateDeviceFuncs = deviceEntry<relocateDeviceFunctions>;
  } else {
    if constexpr (modern)
      table->pfnCreateRenderTargetView = deviceEntry<createPlaneView<D3D10DDIARG_CREATERENDERTARGETVIEW,
        D3DWDDM2_0DDIARG_CREATERENDERTARGETVIEW, D3D10DDI_HRENDERTARGETVIEW, D3D10DDI_HRTRENDERTARGETVIEW, createTargetCubeArrays>>;
    else table->pfnCreateRenderTargetView = deviceEntry<createTargetCubeArrays>;
    using Blend = std::conditional_t<extended, D3D11_1_DDI_BLEND_DESC, D3D10_1_DDI_BLEND_DESC>;
    using Tessellation = std::conditional_t<extended, D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES, D3D11DDIARG_TESSELLATION_IO_SIGNATURES>;
    table->pfnCalcPrivateBlendStateSize = deviceEntry<blendSize10_1<Blend>>;
    table->pfnCreateBlendState = deviceEntry<createBlend10_1<Blend>>;
    table->pfnResourceConvert = deviceEntry<convertResource, true>;
    table->pfnResourceConvertRegion = table->pfnResourceCopyRegion;
    table->pfnCalcPrivateResourceSize = deviceEntry<resourceSize11>;
    table->pfnCreateVertexShader = deviceEntry<createVertexShader11<Signature>>;
    table->pfnCreatePixelShader = deviceEntry<createPixelShader11<Signature>>;
    table->pfnCreateGeometryShader = deviceEntry<createGeometryShader11<Signature>>;
    table->pfnVsSetShader = deviceEntry<setShader11<dxvk::umd::ShaderStage::Vertex>>;
    table->pfnPsSetShader = deviceEntry<setShader11<dxvk::umd::ShaderStage::Pixel>>;
    table->pfnGsSetShader = deviceEntry<setShader11<dxvk::umd::ShaderStage::Geometry>>;
    table->pfnIaSetTopology = deviceEntry<setTopology11>;
    if constexpr (modern) table->pfnCreateResource = deviceEntry<createLayoutResource>;
    else table->pfnCreateResource = deviceEntry<createResource11>;
    if constexpr (modern)
      table->pfnCalcPrivateShaderResourceViewSize = deviceEntry<viewStorageSize<ShaderView, D3DWDDM2_0DDIARG_CREATESHADERRESOURCEVIEW>>;
    else table->pfnCalcPrivateShaderResourceViewSize = deviceEntry<shaderViewSize11>;
    if constexpr (modern)
      table->pfnCreateShaderResourceView = deviceEntry<createPlaneView<D3D11DDIARG_CREATESHADERRESOURCEVIEW,
        D3DWDDM2_0DDIARG_CREATESHADERRESOURCEVIEW, D3D10DDI_HSHADERRESOURCEVIEW, D3D10DDI_HRTSHADERRESOURCEVIEW, createShaderView11>>;
    else table->pfnCreateShaderResourceView = deviceEntry<createShaderView11>;
    table->pfnCalcPrivateDepthStencilViewSize = deviceEntry<depthViewSize11>;
    table->pfnCreateDepthStencilView = deviceEntry<createDepthView11>;
    table->pfnCalcPrivateGeometryShaderWithStreamOutput = deviceEntry<geometryStreamSize11<Signature>>;
    table->pfnCreateGeometryShaderWithStreamOutput = deviceEntry<createGeometryStream11<Signature>>;
    table->pfnSetRenderTargets = deviceEntry<setRenderTargets11>;
    table->pfnRelocateDeviceFuncs = deviceEntry<relocateDeviceFunctions11<Table>>;
    table->pfnDrawInstancedIndirect = deviceEntry<drawInstancedIndirect, true>;
    table->pfnDrawIndexedInstancedIndirect = deviceEntry<drawIndexedInstancedIndirect, true>;
    table->pfnHsSetShaderResources = deviceEntry<setShaderResources<dxvk::umd::ShaderStage::Hull>>;
    table->pfnDsSetShaderResources = deviceEntry<setShaderResources<dxvk::umd::ShaderStage::Domain>>;
    table->pfnCsSetShaderResources = deviceEntry<setShaderResources<dxvk::umd::ShaderStage::Compute>>;
    table->pfnHsSetSamplers = deviceEntry<setSamplers<dxvk::umd::ShaderStage::Hull>>;
    table->pfnDsSetSamplers = deviceEntry<setSamplers<dxvk::umd::ShaderStage::Domain>>;
    table->pfnCsSetSamplers = deviceEntry<setSamplers<dxvk::umd::ShaderStage::Compute>>;
    table->pfnHsSetConstantBuffers = constantBufferEntry<extended, dxvk::umd::ShaderStage::Hull>();
    table->pfnDsSetConstantBuffers = constantBufferEntry<extended, dxvk::umd::ShaderStage::Domain>();
    table->pfnCsSetConstantBuffers = constantBufferEntry<extended, dxvk::umd::ShaderStage::Compute>();
    table->pfnHsSetShader = deviceEntry<setShader11<dxvk::umd::ShaderStage::Hull>>;
    table->pfnDsSetShader = deviceEntry<setShader11<dxvk::umd::ShaderStage::Domain>>;
    table->pfnCsSetShader = deviceEntry<setShader11<dxvk::umd::ShaderStage::Compute>>;
    table->pfnCreateHullShader = deviceEntry<createHullShader11<Tessellation>>;
    table->pfnCreateDomainShader = deviceEntry<createDomainShader11<Tessellation>>;
    table->pfnCalcPrivateTessellationShaderSize = deviceEntry<tessellationSize<Tessellation>>;
    table->pfnPsSetShaderWithIfaces = deviceEntry<setShaderWithInterfaces11<dxvk::umd::ShaderStage::Pixel>>;
    table->pfnVsSetShaderWithIfaces = deviceEntry<setShaderWithInterfaces11<dxvk::umd::ShaderStage::Vertex>>;
    table->pfnGsSetShaderWithIfaces = deviceEntry<setShaderWithInterfaces11<dxvk::umd::ShaderStage::Geometry>>;
    table->pfnHsSetShaderWithIfaces = deviceEntry<setShaderWithInterfaces11<dxvk::umd::ShaderStage::Hull>>;
    table->pfnDsSetShaderWithIfaces = deviceEntry<setShaderWithInterfaces11<dxvk::umd::ShaderStage::Domain>>;
    table->pfnCsSetShaderWithIfaces = deviceEntry<setShaderWithInterfaces11<dxvk::umd::ShaderStage::Compute>>;
    table->pfnCreateComputeShader = deviceEntry<createComputeShader11>;
    if constexpr (modern)
      table->pfnCalcPrivateUnorderedAccessViewSize = deviceEntry<viewStorageSize<UnorderedView, D3DWDDM2_0DDIARG_CREATEUNORDEREDACCESSVIEW>>;
    else table->pfnCalcPrivateUnorderedAccessViewSize = deviceEntry<unorderedViewSize>;
    if constexpr (modern)
      table->pfnCreateUnorderedAccessView = deviceEntry<createPlaneView<D3D11DDIARG_CREATEUNORDEREDACCESSVIEW,
        D3DWDDM2_0DDIARG_CREATEUNORDEREDACCESSVIEW, D3D11DDI_HUNORDEREDACCESSVIEW, D3D11DDI_HRTUNORDEREDACCESSVIEW, createUnorderedView>>;
    else table->pfnCreateUnorderedAccessView = deviceEntry<createUnorderedView>;
    table->pfnDestroyUnorderedAccessView = deviceEntry<destroyUnorderedView>;
    table->pfnClearUnorderedAccessViewUint = deviceEntry<clearUnorderedUint, true>;
    table->pfnClearUnorderedAccessViewFloat = deviceEntry<clearUnorderedFloat, true>;
    table->pfnCsSetUnorderedAccessViews = deviceEntry<setUnorderedViews>;
    table->pfnDispatch = deviceEntry<dispatch, true>;
    table->pfnDispatchIndirect = deviceEntry<dispatchIndirect, true>;
    table->pfnCopyStructureCount = deviceEntry<copyStructureCount, true>;
    table->pfnSetResourceMinLOD = deviceEntry<setResourceMinLod>;
    // Command lists remain NULL: the adapter advertises no command-list
    // capability. This is the SDK optional-slot contract, not a stub success.
  }
}

template<typename Table, typename Callbacks>
HRESULT createDdiDevice(const dxvk::umd::AdapterIdentity& adapter, D3D10DDIARG_CREATEDEVICE* native,
                        Table* table, Callbacks* callbacks) {
  const auto h = native->hDrvDevice;
  constexpr bool isD3D11 = !std::is_same_v<Table, D3D10DDI_DEVICEFUNCS>;
  if (!h.pDrvPrivate || uintptr_t(h.pDrvPrivate) % alignof(DevicePrivate)
      || !callbacks || !callbacks->pfnSetErrorCb || !table
      || !native->hRTCoreLayer.handle) return E_INVALIDARG;
  auto owner = std::make_shared<Device>();
  dxvk::umd::RuntimeService::Scope scope(owner->service.get());
  try {
    std::lock_guard<std::mutex> lock(deviceStorageMutex);
    if (!deviceStorage.emplace(h.pDrvPrivate, DeviceRecord{DevicePhase::Creating, owner}).second)
      return E_INVALIDARG;
  } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    catch (...) { return E_FAIL; }
  struct Creation {
    void* storage;
    const std::shared_ptr<Device>& owner;
    bool published = false;
    ~Creation() { if (!published) releaseDeviceStorage(storage, owner); }
  } guard{h.pDrvPrivate, owner};
  auto device = owner.get();
  device->runtime = native->hRTCoreLayer;
  device->nativeTable11 = isD3D11;
  device->featureLevel = isD3D11
    ? dxvk::umd::pipelineFeatureLevel(native->Flags)
    : D3D_FEATURE_LEVEL_10_0;
  device->scanoutGamma = adapter.scanoutGamma;
  if constexpr (isD3D11) device->callbacks11 = callbacks;
  else device->callbacks10 = callbacks;
  if constexpr (wddmDeviceTable<Table> || std::is_same_v<Table, D3D11_1DDI_DEVICEFUNCS>) {
    const auto cb = native->pKTCallbacks;
    if (cb->pfnEscapeCb && cb->pfnCreateContextCb && cb->pfnDestroyContextCb && cb->pfnRenderCb)
      device->video = {adapter.runtimeAdapter, native->hRTDevice.handle, cb->pfnEscapeCb,
        cb->pfnCreateContextCb, cb->pfnDestroyContextCb, cb->pfnRenderCb, adapter.videoProfiles};
  }
  device->memory.initialize(native->hRTDevice.handle, *native->pKTCallbacks,
    native->DXGIBaseDDI.pDXGIBaseCallbacks, adapter.gpuPublish, native->Interface >= D3DWDDM2_1_DDI_INTERFACE_VERSION,
    adapter.copyNode, adapter.publishOrdered);

  const HRESULT hr = device->service->run([&] {
    const bool disableExtraThreads = native->Flags & D3D10DDI_CREATEDEVICE_FLAG_DISABLE_EXTRA_THREAD_CREATION;
    return dxvk::umd::createDevice(adapter.luid, device->featureLevel, disableExtraThreads,
      &device->backend, &device->context);
  });
  if (hr != S_OK) return FAILED(hr) ? hr : E_FAIL;
  if (!device->backend || !device->context) return E_FAIL;
  for (auto format : {DXGI_FORMAT_NV12, DXGI_FORMAT_P010}) {
    const UINT profiles = formatProfiles(format);
    UINT support = 0;
    if ((device->video.profiles & profiles) && (device->backend->CheckFormatSupport(format, &support) != S_OK
        || !(support & D3D11_FORMAT_SUPPORT_TEXTURE2D))) device->video.profiles &= ~profiles;
  }
  if constexpr (wddmDeviceTable<Table> || std::is_same_v<Table, D3D11_1DDI_DEVICEFUNCS>) {
    const auto hr1 = device->context.As(&device->context1);
    if (FAILED(hr1)) return hr1;
    device->backend.As(&device->videoDevice);
    device->context.As(&device->videoContext);
  }
  if constexpr (isD3D11) {
    // Backend construction can submit its own initialization buffers before
    // any DDI device/immediate context exists. Install the runtime opportunity
    // only after construction succeeds, before publishing callable entries.
    const std::weak_ptr<Device> retained = owner;
    device->service->setAmortizedProcessing([retained] {
      const auto current = retained.lock();
      if (!current || current->retired || current->closing) return;
      // Both the table and its slots remain runtime-owned, just like SetError.
      // A callback may destroy the device and reclaim all private bytes.
      const auto callback = current->callbacks11->pfnPerformAmortizedProcessingCb;
      if (callback) callback(current->runtime);
    });
  }
  populateDeviceFunctions(table);
  auto populateDxgi = [&](auto* functions) {
    using Functions = std::remove_pointer_t<decltype(functions)>;
    *functions = {};
    functions->pfnGetGammaCaps = getGammaCaps;
    functions->pfnSetDisplayMode = setDisplayMode;
    functions->pfnBlt = blt<DXGI_DDI_ARG_BLT>;
    functions->pfnRotateResourceIdentities = rotateResourceIdentities;
    functions->pfnQueryResourceResidency = queryResourceResidency;
    functions->pfnSetResourcePriority = setResourcePriority;
    if (device->memory.available()) functions->pfnPresent = present;
    if constexpr (!std::is_same_v<Functions, DXGI_DDI_BASE_FUNCTIONS>)
      functions->pfnResolveSharedResource = resolveSharedResource;
    if constexpr (wddmDeviceTable<Table> || std::is_same_v<Functions, DXGI1_2_DDI_BASE_FUNCTIONS>) {
      functions->pfnBlt1 = blt<DXGI_DDI_ARG_BLT1>;
      functions->pfnReclaimResources = offerOrReclaim<DXGI_DDI_ARG_RECLAIMRESOURCES>;
      functions->pfnGetMultiplaneOverlayCaps = overlayCaps;
      if constexpr (wddmDeviceTable<Table>) {
        if constexpr (std::is_same_v<Functions, DXGI1_4_DDI_BASE_FUNCTIONS>) {
          functions->pfnOfferResources = offerOrReclaim<DXGI_DDI_ARG_OFFERRESOURCES>;
        } else {
          functions->pfnOfferResources1 = offerOrReclaim<DXGI_DDI_ARG_OFFERRESOURCES1>;
          functions->pfnReclaimResources1 = offerOrReclaim<DXGI_DDI_ARG_RECLAIMRESOURCES1>;
        }
        functions->pfnTrimResidencySet = trimResidencySet;
        functions->pfnCheckPresentDurationSupport = checkPresentDuration;
        if constexpr (std::is_same_v<Functions, DXGI1_6_1_DDI_BASE_FUNCTIONS>)
          functions->pfnPresent1 = presentBatch<DXGI1_6_1_DDI_ARG_PRESENT>;
        else functions->pfnPresent1 = presentBatch<DXGI_DDI_ARG_PRESENT1>;
      } else {
        functions->pfnOfferResources = offerOrReclaim<DXGI_DDI_ARG_OFFERRESOURCES>;
        functions->pfnCheckMultiplaneOverlaySupport = checkOverlay;
      }
    }
  };
  if constexpr (wddmDeviceTable<Table> || std::is_same_v<Table, D3D11_1DDI_DEVICEFUNCS>) {
    if constexpr (!wddmDeviceTable<Table>) populateDxgi(native->DXGIBaseDDI.pDXGIDDIBaseFunctions3);
    else if constexpr (std::is_same_v<Table, D3DWDDM2_0DDI_DEVICEFUNCS>)
      populateDxgi(native->DXGIBaseDDI.pDXGIDDIBaseFunctions5);
    else if constexpr (std::is_same_v<Table, D3DWDDM2_1DDI_DEVICEFUNCS>)
      populateDxgi(native->DXGIBaseDDI.pDXGIDDIBaseFunctions6);
    else populateDxgi(native->DXGIBaseDDI.pDXGIDDIBaseFunctions6_1);
    if (native->ppfnRetrieveSubObject)
      *native->ppfnRetrieveSubObject = deviceEntry<retrieveVideoFunctions>;
  } else if (dxvk::umd::nativeDxgiUses1_1(native->Interface, native->Version))
    populateDxgi(native->DXGIBaseDDI.pDXGIDDIBaseFunctions2);
  else populateDxgi(native->DXGIBaseDDI.pDXGIDDIBaseFunctions);
  {
    std::lock_guard<std::mutex> lock(deviceStorageMutex);
    deviceStorage.at(h.pDrvPrivate).phase = DevicePhase::Live;
  }
  guard.published = true;
  return S_OK;
}
}

HRESULT dxvk::umd::createAdapterDevice(
    const std::shared_ptr<const AdapterIdentity>& identity, D3D10DDIARG_CREATEDEVICE* args) {
  if (!identity || !args) return E_INVALIDARG;
  if (!supportedNativeInterface(args->Interface, args->Version, args->Flags)) return DXGI_ERROR_UNSUPPORTED;
  if (!args->pKTCallbacks || !args->hRTDevice.handle) return E_INVALIDARG;
  if (isD3D10Interface(args->Interface))
    return createDdiDevice(*identity, args, args->pDeviceFuncs, args->pUMCallbacks);
  if (args->Interface >= D3DWDDM2_6_DDI_INTERFACE_VERSION)
    return createDdiDevice(*identity, args, args->pWDDM2_6DeviceFuncs, args->p11UMCallbacks);
  if (args->Interface >= D3DWDDM2_2_DDI_INTERFACE_VERSION)
    return createDdiDevice(*identity, args, args->pWDDM2_2DeviceFuncs, args->p11UMCallbacks);
  if (args->Interface == D3DWDDM2_1_DDI_INTERFACE_VERSION)
    return createDdiDevice(*identity, args, args->pWDDM2_1DeviceFuncs, args->p11UMCallbacks);
  if (args->Interface == D3DWDDM2_0_DDI_INTERFACE_VERSION)
    return createDdiDevice(*identity, args, args->pWDDM2_0DeviceFuncs, args->p11UMCallbacks);
  if (args->Interface == D3D11_1_DDI_INTERFACE_VERSION)
    return createDdiDevice(*identity, args, args->p11_1DeviceFuncs, args->p11UMCallbacks);
  return createDdiDevice(*identity, args, args->p11DeviceFuncs, args->p11UMCallbacks);
}
