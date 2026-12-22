// D3D11 callbacks added after the 11.1 device table.
template<typename Table>
constexpr bool wddmDeviceTable = std::is_same_v<Table, D3DWDDM2_0DDI_DEVICEFUNCS>
  || std::is_same_v<Table, D3DWDDM2_1DDI_DEVICEFUNCS>
  || std::is_same_v<Table, D3DWDDM2_2DDI_DEVICEFUNCS> || std::is_same_v<Table, D3DWDDM2_6DDI_DEVICEFUNCS>;

template<typename Storage, typename Desc>
SIZE_T APIENTRY viewStorageSize(D3D10DDI_HDEVICE, const Desc*) { return sizeof(Storage); }

// The older backend view descriptor selects a YUV plane by its typed format.
// Require the WDDM plane index and that inferred plane to agree.
bool validViewPlane(DXGI_FORMAT resource, DXGI_FORMAT view, UINT plane) {
  switch (resource) {
    case DXGI_FORMAT_NV12:
      return (plane == 0 && (view == DXGI_FORMAT_R8_UNORM || view == DXGI_FORMAT_R8_UINT))
          || (plane == 1 && (view == DXGI_FORMAT_R8G8_UNORM || view == DXGI_FORMAT_R8G8_UINT));
    case DXGI_FORMAT_P010:
      return (plane == 0 && (view == DXGI_FORMAT_R16_UNORM || view == DXGI_FORMAT_R16_UINT))
          || (plane == 1 && (view == DXGI_FORMAT_R16G16_UNORM || view == DXGI_FORMAT_R16G16_UINT));
    default: return plane == 0;
  }
}

// These revisions extend only the 2D view member with PlaneSlice. All
// pre-existing view/union members keep their layout in the Windows ABI.
template<typename Legacy, typename Modern, typename View, typename Runtime,
         void (APIENTRY *Create)(D3D10DDI_HDEVICE, const Legacy*, View, Runtime)>
void APIENTRY createPlaneView(D3D10DDI_HDEVICE h, const Modern* args, View out, Runtime runtime) {
  static_assert(offsetof(Modern, Tex2D) == offsetof(Legacy, Tex2D));
  static_assert(offsetof(Modern, Tex2D.PlaneSlice) == offsetof(Legacy, Tex2D) + sizeof(Legacy::Tex2D));
  static_assert(sizeof(Legacy) <= sizeof(Modern));
  auto device = get(h);
  if (!args) { device->error(E_INVALIDARG); return; }
  if (args->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D) {
    auto resource = get(args->hDrvResource);
    if (!owned(device, resource)) return;
    if (!validViewPlane(resource->nativeFormat, args->Format, args->Tex2D.PlaneSlice)) {
      device->error(E_INVALIDARG); return;
    }
  }
  Legacy view;
  std::memcpy(&view, args, sizeof(view));
  Create(h, &view, out, runtime);
}

void APIENTRY createContextQuery(D3D10DDI_HDEVICE h, const D3DWDDM2_0DDIARG_CREATEQUERY* args,
    D3D10DDI_HQUERY out, D3D10DDI_HRTQUERY runtime) {
  if (!args || (args->ContextType & ~(D3DWDDM2_0DDI_CONTEXTTYPE_3D | D3DWDDM2_0DDI_CONTEXTTYPE_COMPUTE
      | D3DWDDM2_0DDI_CONTEXTTYPE_COPY))) { get(h)->error(E_INVALIDARG); return; }
  D3D10DDIARG_CREATEQUERY desc = {args->Query, args->MiscFlags};
  createQuery(h, &desc, out, runtime);
}

void APIENTRY checkSampleQuality(D3D10DDI_HDEVICE h, DXGI_FORMAT format, UINT count, UINT flags, UINT* levels) {
  if (!levels) { get(h)->error(E_INVALIDARG); return; }
  if (flags) { *levels = 0; return; } // No tiled resource tier.
  checkMultisample(h, format, count, levels);
}

BOOL APIENTRY flushContexts(D3D10DDI_HDEVICE h, UINT, UINT flags) {
  return flush1(h, flags); // All supported workloads share one command queue.
}

// The rendering device owns a separate Turnip context. Publishing a VidMM
// surface orders its pixels; an exclusively private object needs a GPU fence.
HRESULT finishTokenProducer(Device* device, Resource* resource, DXGI_DDI_HRESOURCE storage) {
  if (!resource) {
    const HRESULT hr = publishSharedSurfaces(device);
    if (hr != S_OK) return hr;
  } else if (auto shared = resource->shared) {
    return dxvk::umd::publishSharedSurface(device->backend.Get(), device->context.Get(),
      device->memory, *shared, device->sharedEpoch);
  } else if (resource->present) {
    return publishPresentData(device, storage, false, [](auto&, const auto&) { return S_OK; });
  }
  return dxvk::umd::flushRuntimeSubmission(device->context.Get(), true);
}

template<bool Acquire>
void APIENTRY resourceToken(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE handle, HANDLE token) {
  DeviceOperation operation(h.pDrvPrivate);
  if (!operation.owner) return;
  auto device = operation.owner.get();
  dxvk::umd::RuntimeService::Scope scope(device->service.get());
  try {
    std::shared_ptr<void> event;
    if constexpr (Acquire) {
      const HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      if (!ready) { device->error(HRESULT_FROM_WIN32(GetLastError())); return; }
      event.reset(ready, CloseHandle);
    }
    const auto storage = reinterpret_cast<DXGI_DDI_HRESOURCE>(handle.pDrvPrivate);
    std::vector<AllocationParticipant> participants;
    auto live = [&] {
      std::lock_guard lock(resourceStorageMutex);
      return allocationsLiveLocked(device, participants);
    };
    HRESULT hr = device->service->run([&]() -> HRESULT {
      if (!token) return E_INVALIDARG;
      // D3D11 fence waits and signals pass a token without a resource.
      HRESULT result = captureAllocations(device, &storage, storage ? 1 : 0, participants, true);
      if (result != S_OK) return result;
      if constexpr (!Acquire) {
        result = device->memory.waitForAcquire();
        if (result != S_OK) return result;
        result = finishTokenProducer(device, get(handle), storage);
        if (result != S_OK) return result;
        if (!live()) return DXGI_ERROR_DEVICE_REMOVED;
      }
      result = device->memory.syncToken(token, event.get(), live);
      if constexpr (Acquire) {
        if (result == S_OK && !live()) return DXGI_ERROR_DEVICE_REMOVED;
        if (result == S_OK && !storage) {
          result = device->memory.queueAcquire(device->context.Get(), event);
          if (result == S_OK) openSharedEpoch(device);
        }
      }
      return result;
    });
    if constexpr (Acquire) {
      // Another DDI thread may be the producer. Keep the device's service
      // available while the acquire context waits for its release.
      if (!storage && hr == S_OK) return;
      if (hr == S_OK) {
        const auto wait = WaitForSingleObject(event.get(), 5000);
        hr = wait == WAIT_OBJECT_0 ? S_OK : wait == WAIT_TIMEOUT
          ? DXGI_ERROR_DEVICE_HUNG : HRESULT_FROM_WIN32(GetLastError());
      }
    }
    device->service->run([&] {
      if (device->retired) return;
      if (hr == S_OK && !live()) hr = DXGI_ERROR_DEVICE_REMOVED;
      if (hr != S_OK) { device->error(FAILED(hr) ? hr : E_FAIL); return; }
      if constexpr (Acquire) {
        if (auto shared = get(handle)->shared) {
          // Preserve damage from any reentrant local write.
          shared->state.refreshed = 0;
          shared->state.valid = {};
          ++shared->state.writeSerial;
        }
      }
    });
  } catch (const std::bad_alloc&) { if (!device->retired) device->error(E_OUTOFMEMORY); }
    catch (...) { if (!device->retired) device->error(E_FAIL); }
}

void APIENTRY getResourceLayout(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE handle, UINT count,
    D3DKMT_HANDLE* backing, D3DWDDM2_0DDI_TEXTURE_LAYOUT* layout, UINT* transition,
    D3DWDDM2_0DDI_SUBRESOURCE_LAYOUT* planes) {
  auto device = get(h);
  if (!backing || !layout || !transition) { device->error(E_INVALIDARG); return; }
  *backing = 0;
  *layout = D3DWDDM2_0DDI_TL_UNDEFINED;
  *transition = 0;
  auto resource = get(handle);
  if (!owned(device, resource)) return;
  const auto allocation = resource->allocationOwner();
  const auto info = allocation ? allocation->layout() : nullptr;
  if (!info || !allocation->handle()) { device->error(DXGI_ERROR_UNSUPPORTED); return; }
  const bool planar = info->format == QCDX_FORMAT_NV12;
  if (planes && (!count || count > (planar ? 2u : 1u))) { device->error(E_INVALIDARG); return; }
  *backing = allocation->handle();
  *layout = D3DWDDM2_0DDI_TL_ROW_MAJOR;
  if (planes) {
    const UINT64 lumaBytes = UINT64(info->pitch) * info->height;
    planes[0] = {0, {}, info->pitch, count == 2 ? lumaBytes : info->size};
    if (count == 2) planes[1] = {lumaBytes, {}, info->pitch, lumaBytes / 2};
  }
}

void APIENTRY createLayoutResource(D3D10DDI_HDEVICE h, const D3D11DDIARG_CREATERESOURCE* args,
    D3D10DDI_HRESOURCE out, D3D10DDI_HRTRESOURCE runtime) {
  if (args && args->TextureLayout != D3DWDDM2_0DDI_TL_UNDEFINED) {
    const bool linear = args->ResourceDimension == D3D10DDIRESOURCE_BUFFER || args->pPrimaryDesc
      || (args->BindFlags & (D3D11_DDI_BIND_CAPTURE | D3D10_DDI_BIND_PRESENT))
      || (args->MiscFlags & D3D10_DDI_RESOURCE_MISC_SHARED);
    if (!linear || args->TextureLayout != D3DWDDM2_0DDI_TL_ROW_MAJOR || args->SampleDesc.Count != 1) {
      get(h)->error(DXGI_ERROR_UNSUPPORTED); return;
    }
  }
  if (args && (args->BindFlags & D3D11_DDI_BIND_CAPTURE)) {
    auto device = get(h);
    if (args->Format != DXGI_FORMAT_NV12 || args->ResourceDimension != D3D10DDIRESOURCE_TEXTURE2D
        || args->pPrimaryDesc || args->ByteStride || (args->BindFlags & ~(D3D11_DDI_BIND_CAPTURE |
          D3D10_DDI_BIND_SHADER_RESOURCE | D3D10_DDI_BIND_RENDER_TARGET))) {
      device->error(DXGI_ERROR_UNSUPPORTED); return;
    }
    // The capture device writes the linear VidMM allocation. DXVK receives
    // only graphics bindings for its local sampling/rendering image.
    auto image = dxvk::umd::resource10Fields(*args);
    image.BindFlags &= ~D3D11_DDI_BIND_CAPTURE;
    image.MiscFlags |= D3D10_DDI_RESOURCE_MISC_SHARED;
    publishNewResource(device, out, [&](Resource* staged) {
      return createResourceData(device, &image, staged, runtime, false, true);
    });
    return;
  }
  createResource11(h, args, out, runtime);
}

void APIENTRY checkCaptureFormat(D3D10DDI_HDEVICE h, DXGI_FORMAT format, UINT* out) {
  if (format != DXGI_FORMAT_NV12) { checkDecoderFormatSupport(h, format, out); return; }
  auto device = get(h);
  if (!out) { device->error(E_INVALIDARG); return; }
  UINT support = 0;
  const HRESULT hr = device->backend->CheckFormatSupport(format, &support);
  *out = dxvk::umd::nativeFormatCaps(format, support);
  if (hr == S_OK && (support & D3D11_FORMAT_SUPPORT_TEXTURE2D) && device->memory.available())
    *out |= D3D11_1DDI_FORMAT_SUPPORT_CAPTURE;
  if (hr == S_OK && (support & D3D11_FORMAT_SUPPORT_TEXTURE2D) && (device->video.profiles & formatProfiles(format)))
    *out |= D3D11_1DDI_FORMAT_SUPPORT_DECODER_OUTPUT;
  if (hr == S_OK)
    addVideoProcessorFormatSupport(device, format, out);
  if (FAILED(hr)) device->error(hr);
}

template<typename Request>
HRESULT APIENTRY presentBatch(Request* args) {
  if (!args || !args->phSurfacesToPresent || !args->SurfacesToPresent ||
      (args->SurfacesToPresent > 1 && args->hDstResource)) return E_INVALIDARG;
  // DXGI owns the release list. Only the final source is translated for PresentCb.
  const auto& surface = args->phSurfacesToPresent[args->SurfacesToPresent - 1];
  DXGI_DDI_ARG_PRESENT single = {args->hDevice, surface.hSurface, surface.SubResourceIndex,
    args->hDstResource, args->DstSubResourceIndex, args->pDXGIContext, args->Flags, args->FlipInterval};
  return present(&single);
}

HRESULT APIENTRY trimResidencySet(DXGI_DDI_ARG_TRIMRESIDENCYSET* args) {
  if (!args || !args->hDevice || args->TrimFlags.Reserved) return E_INVALIDARG;
  DeviceOperation operation(reinterpret_cast<void*>(args->hDevice));
  if (!operation.owner) return DXGI_ERROR_DEVICE_REMOVED;
  auto device = operation.owner.get();
  try {
    return device->service->run([&]() -> HRESULT {
      if (device->retired) return DXGI_ERROR_DEVICE_REMOVED;
      const bool budget = args->TrimFlags.TrimToBudget && args->NumBytesToTrim;
      const bool periodic = args->TrimFlags.PeriodicTrim;
      const bool restart = args->TrimFlags.RestartPeriodicTrim;
      if (!budget && !periodic && !restart) return S_OK;
      // Keep active scratch across periodic trims. Release after traversal
      // because backend destruction can reenter the DDI.
      std::vector<ComPtr<ID3D11Texture2D>> discard;
      auto trim = [&](ComPtr<ID3D11Texture2D>& texture, bool& used) {
        if (texture && (budget || (periodic && !restart && !used)))
          discard.push_back(std::move(texture));
        if (periodic || restart) used = false;
      };
      if (!device->rotationActive)
        trim(device->rotationScratch, device->rotationUsedSinceTrim);
      for (const auto& weak : device->sharedSurfaces) {
        auto surface = weak.lock();
        if (surface && !surface->transferring)
          trim(surface->staging, surface->stagingUsedSinceTrim);
      }
      return S_OK;
    });
  } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    catch (...) { return E_FAIL; }
}

HRESULT APIENTRY checkPresentDuration(DXGI_DDI_ARG_CHECKPRESENTDURATIONSUPPORT* args) {
  if (!args) return E_INVALIDARG;
  args->ClosestSmallerDuration = args->ClosestLargerDuration = 0;
  return S_OK;
}

void APIENTRY queryScanout(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE handle, UINT subresource,
    D3DDDI_VIDEO_PRESENT_SOURCE_ID source, UINT plane, D3DWDDM2_6DDI_SCANOUT_FLAGS* flags) {
  if (!flags || source || plane || subresource) {
    if (flags) *flags = D3DWDDM2_6DDI_SCANOUT_FLAG_NONE;
    get(h)->error(E_INVALIDARG); return;
  }
  // The firmware framebuffer is updated by a copy paced by software VSync.
  // Its scanline position relative to a front-buffer write is unpredictable.
  *flags = owned(get(h), get(handle)) ? D3DWDDM2_6DDI_SCANOUT_FLAG_UNPREDICTABLE_TIMING
                                     : D3DWDDM2_6DDI_SCANOUT_FLAG_NONE;
}
