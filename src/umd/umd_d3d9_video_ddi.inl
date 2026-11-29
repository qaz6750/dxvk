// Included with the native D3D9 device and resource registries.
HRESULT createVideoResource9(Device& device, const D3DDDIARG_CREATERESOURCE& input, D3DDDIARG_CREATERESOURCE* out) {
  if (!device.video.profiles) return D3DERR_NOTAVAILABLE;
  const bool compressed = input.Flags.DecodeCompressedBuffer;
  if (compressed && (input.Flags.DecodeRenderTarget || input.SurfCount != 1)) return E_INVALIDARG;
  D3DDDI_RESOURCEFLAGS allowed{};
  allowed.DecodeCompressedBuffer = allowed.DecodeRenderTarget = allowed.Video = allowed.CpuOptimized = 1;
  allowed.HintStatic = allowed.NotLockable = allowed.Dynamic = allowed.WriteOnly = 1;
  allowed.RenderTarget = allowed.DiscardRenderTarget = input.Flags.DecodeRenderTarget;
  if ((input.Flags.Value & ~allowed.Value) || input.SurfCount > 128 || input.MultisampleType || input.MultisampleQuality ||
      (input.Pool != D3DDDIPOOL_SYSTEMMEM && input.Pool != D3DDDIPOOL_VIDEOMEMORY &&
       input.Pool != D3DDDIPOOL_LOCALVIDMEM && input.Pool != D3DDDIPOOL_NONLOCALVIDMEM)) return E_INVALIDARG;
  if (size_t(input.SurfCount) * sizeof(*input.pSurfList) > UINTPTR_MAX - uintptr_t(input.pSurfList) ||
      device.runtimeResources.count(input.hResource)) return E_INVALIDARG;
  using namespace dxvk::umd;
  const auto type = std::find(std::begin(dxva9BufferTypes), std::end(dxva9BufferTypes), input.Format);
  if (compressed ? type == std::end(dxva9BufferTypes) : !dxva9SupportsFormat(device.video.profiles, input.Format))
    return D3DERR_NOTAVAILABLE;
  auto resource = std::make_unique<Resource>();
  resource->runtime = input.hResource;
  resource->videoFormat = input.Format;
  resource->decodeTarget = input.Flags.DecodeRenderTarget;
  resource->videoLockable = !input.Flags.NotLockable;
  resource->videoSurfaces.reserve(input.SurfCount);
  for (UINT i = 0; i < input.SurfCount; ++i) {
    const auto& info = input.pSurfList[i];
    if (!info.Width || !info.Height || info.Depth > 1 || (info.pSysMem && input.Pool != D3DDDIPOOL_SYSTEMMEM))
      return E_INVALIDARG;
    const UINT edge = compressed ? 65535 : 8192;
    if (info.Width > edge || info.Height > edge || (!compressed && ((info.Width | info.Height) & 1))) return E_INVALIDARG;
    const UINT rowBytes = info.Width * (input.Format == dxva9Formats[1] ? 2 : 1);
    const UINT pitch = info.pSysMem && info.SysMemPitch ? info.SysMemPitch : rowBytes;
    if (pitch < rowBytes || (compressed && pitch != rowBytes)) return E_INVALIDARG;
    const UINT rows = compressed ? info.Height : info.Height + info.Height / 2;
    const UINT64 bytes = UINT64(pitch) * rows;
    if (bytes > (compressed ? UINT(QCDX_VIDEO_MAX_BITSTREAM) : 256u << 20) ||
        (info.pSysMem && bytes > UINTPTR_MAX - uintptr_t(info.pSysMem))) return E_INVALIDARG;
    DxvaSurface plane{};
    plane.width = info.Width;
    plane.height = info.Height;
    plane.pitch = pitch;
    plane.bytes = UINT(bytes);
    if (info.pSysMem) plane.system = static_cast<BYTE*>(const_cast<void*>(info.pSysMem));
    else plane.storage.resize(plane.bytes);
    resource->videoSurfaces.push_back(std::move(plane));
  }
  HANDLE token;
  {
    std::lock_guard lock(devicesMutex);
    if (!nextHandle) return E_OUTOFMEMORY;
    token = reinterpret_cast<HANDLE>(nextHandle++);
  }
  device.runtimeResources.emplace(input.hResource);
  try { device.resources.emplace(token, std::move(resource)); }
  catch (...) { device.runtimeResources.erase(input.hResource); throw; }
  out->hResource = token;
  return S_OK;
}

HRESULT lockVideoResource9(Resource& resource, const D3DDDIARG_LOCK& lock, D3DDDIARG_LOCK* out) {
  if (lock.SubResourceIndex >= resource.videoSurfaces.size() || !resource.videoLockable ||
      lock.Flags.BoxValid || lock.Flags.MightDrawFromLocked || lock.Flags.Reserved ||
      (lock.Flags.Discard && (lock.Flags.ReadOnly || lock.Flags.NoOverwrite)) ||
      (lock.Flags.AreaValid && lock.Flags.RangeValid)) return E_INVALIDARG;
  auto& plane = resource.videoSurfaces[lock.SubResourceIndex];
  if (plane.locked || bool(lock.Flags.NotifyOnly) != bool(plane.system)) return E_INVALIDARG;
  UINT offset = 0;
  if (lock.Flags.AreaValid) {
    const auto& r = lock.Area;
    if (r.left < 0 || r.top < 0 || r.right <= r.left || r.bottom <= r.top ||
        r.right > LONG(plane.width) || r.bottom > LONG(plane.height)) return E_INVALIDARG;
    const bool compressed = resource.videoFormat >= D3DDDIFMT_DXVACOMPBUFFER_BASE && resource.videoFormat <= D3DDDIFMT_DXVACOMPBUFFER_MAX;
    if (!compressed && ((r.left | r.top | r.right | r.bottom) & 1)) return E_INVALIDARG;
    const UINT sample = resource.videoFormat == dxvk::umd::dxva9Formats[1] ? 2 : 1;
    offset = UINT(r.top) * plane.pitch + UINT(r.left) * sample;
  }
  if (lock.Flags.RangeValid) {
    if (resource.videoFormat < D3DDDIFMT_DXVACOMPBUFFER_BASE || resource.videoFormat > D3DDDIFMT_DXVACOMPBUFFER_MAX ||
        !lock.Range.Size || lock.Range.Offset > plane.bytes || lock.Range.Size > plane.bytes - lock.Range.Offset)
      return E_INVALIDARG;
    offset = lock.Range.Offset;
  }
  plane.locked = true;
  plane.notifyOnly = lock.Flags.NotifyOnly;
  out->pSurfData = plane.data() + offset;
  out->Pitch = plane.pitch;
  out->SlicePitch = plane.bytes;
  return S_OK;
}

HRESULT copyVideoRegion9(const D3DDDIARG_BLT& blt, Resource& source, Resource& target) {
  const auto format = source.videoFormat;
  if (format != target.videoFormat || (format != dxvk::umd::dxva9Formats[0] && format != dxvk::umd::dxva9Formats[1]) ||
      blt.SrcSubResourceIndex >= source.videoSurfaces.size() || blt.DstSubResourceIndex >= target.videoSurfaces.size()) return E_INVALIDARG;
  auto& src = source.videoSurfaces[blt.SrcSubResourceIndex];
  auto& dst = target.videoSurfaces[blt.DstSubResourceIndex];
  const auto valid = [](const RECT& r, const DxvaSurface& s) {
    return !s.locked && r.left >= 0 && r.top >= 0 && r.left < r.right && r.top < r.bottom &&
        r.right <= LONG(s.width) && r.bottom <= LONG(s.height) && !((r.left | r.top | r.right | r.bottom) & 1);
  };
  const RECT s = blt.SrcRect, d = blt.DstRect;
  if (!valid(s, src) || !valid(d, dst) || s.right - s.left != d.right - d.left || s.bottom - s.top != d.bottom - d.top)
    return E_INVALIDARG;
  const UINT sample = format == dxvk::umd::dxva9Formats[1] ? 2 : 1;
  const UINT height = UINT(s.bottom - s.top), bytes = UINT(s.right - s.left) * sample;
  const UINT rows = height + height / 2;
  auto row = [height, sample](DxvaSurface& plane, const RECT& r, UINT i) {
    const UINT y = i < height ? r.top + i : plane.height + r.top / 2 + i - height;
    return plane.data() + size_t(y) * plane.pitch + r.left * sample;
  };
  const auto from = uintptr_t(src.data()), to = uintptr_t(dst.data());
  if (from < to + dst.bytes && to < from + src.bytes) {
    // The rectangles can alias even through separate system-memory resources.
    std::vector<BYTE> captured(size_t(rows) * bytes);
    for (UINT y = 0; y < rows; ++y) std::memcpy(captured.data() + size_t(y) * bytes, row(src, s, y), bytes);
    for (UINT y = 0; y < rows; ++y) std::memcpy(row(dst, d, y), captured.data() + size_t(y) * bytes, bytes);
  } else {
    for (UINT y = 0; y < rows; ++y) std::memcpy(row(dst, d, y), row(src, s, y), bytes);
  }
  dst.color = src.color;
  return S_OK;
}

bool activeDecodeTarget9(const Device& device, HANDLE token, UINT slot = UINT_MAX) {
  for (const auto& entry : device.decoders) {
    const auto& d = *entry.second;
    if (d.active && d.target == token && (d.subresource == slot || slot == UINT_MAX)) return true;
  }
  return false;
}

DxvaSurface* decodeTarget9(Device& device, const DxvaDecoder& decoder, HANDLE token, UINT slot) {
  auto entry = device.resources.find(token);
  if (entry == device.resources.end() || !entry->second->decodeTarget || slot >= entry->second->videoSurfaces.size() ||
      entry->second->videoFormat != dxvk::umd::dxva9OutputFormat(*decoder.profile)) return nullptr;
  auto& plane = entry->second->videoSurfaces[slot];
  return plane.width >= decoder.desc.width && plane.height >= decoder.desc.height && !plane.locked ? &plane : nullptr;
}

HRESULT APIENTRY createDecoder9(HANDLE handle, D3DDDIARG_CREATEDECODEDEVICE* args) {
  if (!args || !args->pGuid || !args->pConfig) return E_INVALIDARG;
  return operation(handle, [&](Device& device) {
    const auto p = dxvk::umd::dxva9Profile(device.video.profiles, args->pGuid);
    if (!p || !dxvk::umd::dxva9SupportsDesc(*p, args->VideoDesc)) return D3DERR_NOTAVAILABLE;
    const auto config = dxvk::umd::dxva9Config(*p);
    if (std::memcmp(&config, args->pConfig, sizeof(config))) return D3DERR_NOTAVAILABLE;
    auto fresh = std::make_unique<DxvaDecoder>();
    fresh->profile = p;
    fresh->color = args->VideoDesc.SampleFormat;
    fresh->desc = {p->mask, args->VideoDesc.SampleWidth, args->VideoDesc.SampleHeight, UINT(p->format)};
    HANDLE token;
    {
      std::lock_guard lock(devicesMutex);
      if (!nextHandle) return E_OUTOFMEMORY;
      token = reinterpret_cast<HANDLE>(nextHandle++);
    }
    auto& decoder = *device.decoders.emplace(token, std::move(fresh)).first->second;
    HRESULT hr = decoder.context.open(device.video, decoder.desc);
    if (hr == S_OK) args->hDecode = token;
    else device.decoders.erase(token);
    return hr;
  });
}
HRESULT APIENTRY destroyDecoder9(HANDLE handle, HANDLE token) {
  return operation(handle, [&](Device& device) {
    const auto it = device.decoders.find(token);
    if (it == device.decoders.end()) return E_INVALIDARG;
    HRESULT hr = it->second->context.close();
    device.decoders.erase(it);
    return hr;
  }, true);
}
HRESULT APIENTRY setDecodeTarget9(HANDLE handle, const D3DDDIARG_SETDECODERENDERTARGET* args) {
  if (!args) return E_INVALIDARG;
  return operation(handle, [&](Device& device) {
    const auto it = device.decoders.find(args->hDecode);
    if (it == device.decoders.end() || it->second->active ||
        !decodeTarget9(device, *it->second, args->hRenderTarget, args->SubResourceIndex)) return E_INVALIDARG;
    it->second->target = args->hRenderTarget;
    it->second->subresource = args->SubResourceIndex;
    return S_OK;
  });
}
HRESULT APIENTRY beginDecoder9(HANDLE handle, D3DDDIARG_DECODEBEGINFRAME* args) {
  if (!args) return E_INVALIDARG;
  if (args->pPVPSetKey) return D3DERR_NOTAVAILABLE;
  return operation(handle, [&](Device& device) {
    auto it = device.decoders.find(args->hDecode);
    if (it == device.decoders.end()) return E_INVALIDARG;
    auto& d = *it->second;
    if (activeDecodeTarget9(device, d.target, d.subresource)) return D3DERR_WASSTILLDRAWING;
    if (!decodeTarget9(device, d, d.target, d.subresource)) return E_INVALIDARG;
    d.frame.clear();
    d.active = true;
    return S_OK;
  });
}
HRESULT APIENTRY submitDecoder9(HANDLE handle, const D3DDDIARG_DECODEEXECUTE* args) {
  if (!args || !args->NumCompBuffers || args->NumCompBuffers > 32 || !args->pCompressedBuffers) return E_INVALIDARG;
  return operation(handle, [&](Device& device) {
    using namespace dxvk::umd;
    auto it = device.decoders.find(args->hDecode);
    if (it == device.decoders.end() || !it->second->active) return E_INVALIDARG;
    auto& d = *it->second;
    VideoFrameBuffers parts;
    bool any = false;
    for (UINT i = 0; i < args->NumCompBuffers; ++i) {
      const auto& b = args->pCompressedBuffers[i];
      if (!b.hBuffer && !b.DataSize) continue;
      if (b.pCipherCounter) return D3DERR_NOTAVAILABLE;
      auto type = std::find(std::begin(dxva9BufferTypes), std::end(dxva9BufferTypes), b.CompressedBufferType);
      auto res = device.resources.find(b.hBuffer);
      if (type == std::end(dxva9BufferTypes) || res == device.resources.end() ||
          res->second->videoFormat != b.CompressedBufferType || res->second->videoSurfaces.size() != 1)
        return E_INVALIDARG;
      size_t slot = type - std::begin(dxva9BufferTypes);
      auto& input = res->second->videoSurfaces.front();
      if (input.locked || b.DataOffset > input.bytes || b.DataSize > input.bytes - b.DataOffset ||
          !parts[slot].empty() || !d.frame.accepts(*d.profile, slot, b.DataSize)) return E_INVALIDARG;
      const BYTE* src = input.data() + b.DataOffset;
      parts[slot].assign(src, src + b.DataSize);
      any = true;
    }
    return any ? d.frame.append(*d.profile, parts) : E_INVALIDARG;
  });
}
HRESULT APIENTRY endDecoder9(HANDLE handle, D3DDDIARG_DECODEENDFRAME* args) {
  if (!args || args->pHandleComplete) return E_INVALIDARG;
  return operation(handle, [&](Device& device) {
    auto it = device.decoders.find(args->hDecode);
    if (it == device.decoders.end() || !it->second->active) return E_INVALIDARG;
    auto& d = *it->second;
    d.active = false;
    auto surface = decodeTarget9(device, d, d.target, d.subresource);
    if (!surface) return E_INVALIDARG;
    DxvkVideoReport report{};
    HRESULT hr = d.frame.decode(d.context, *d.profile, d.desc, report);
    if (hr != S_OK) return hr;
    auto& pixels = d.frame.pixels;
    if (!pixels.empty()) {
      const UINT rowBytes = d.desc.width * dxvk::umd::planar420SampleBytes(d.profile->format);
      if (!surface->system && surface->height == d.desc.height && surface->pitch == rowBytes) {
        // The previous storage becomes the decoder's readback buffer for its next frame.
        surface->storage.swap(pixels);
      } else {
        for (UINT y = 0; y < d.desc.height + d.desc.height / 2; ++y) {
          const UINT targetRow = y < d.desc.height ? y : y - d.desc.height + surface->height;
          std::memcpy(surface->data() + size_t(targetRow) * surface->pitch, pixels.data() + size_t(y) * rowBytes, rowBytes);
        }
      }
      surface->color = d.color;
    }
    d.reports.push(report);
    return S_OK;
  });
}
HRESULT APIENTRY decoderExtension9(HANDLE handle, const D3DDDIARG_DECODEEXTENSIONEXECUTE* args) {
  if (!args || args->NumBuffers || (args->pPrivateInput && args->pPrivateInput->DataSize)) return E_INVALIDARG;
  return operation(handle, [&](Device& device) {
    auto it = device.decoders.find(args->hDecode);
    if (it == device.decoders.end()) return E_INVALIDARG;
    if (args->Function != 7) return D3DERR_NOTAVAILABLE;
    if (!args->pPrivateOutput) return E_INVALIDARG;
    return it->second->reports.read(*it->second->profile, args->pPrivateOutput->pData, args->pPrivateOutput->DataSize);
  });
}
