// Included by umd_ddi.cpp after the runtime resource and device registries.
struct DecoderView : Child {
  Device* owner = nullptr;
  ComPtr<ID3D11Texture2D> backend;
  D3D11_TEXTURE2D_DESC desc{};
  UINT slice = 0;
  UINT profile = 0;
  bool retired = false;
};

struct VideoDecoder {
  dxvk::umd::VideoContext context;
  qcdx_video_desc desc{};
  const DxvkVideoProfile* profile = nullptr;
  ComPtr<ID3D11Texture2D> output;
  UINT outputSlice = 0;
  dxvk::umd::VideoFrame frame;
  ComPtr<ID3D11Buffer> staging;
  bool active = false;
  bool busy = false;
  bool retired = false;
  dxvk::umd::VideoReports reports;
};

struct VideoProcessorEnum : Child {
  Device* owner = nullptr;
  ComPtr<ID3D11VideoProcessorEnumerator> backend;
  D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
  bool retired = false;
};

struct VideoProcessor : Child {
  Device* owner = nullptr;
  ComPtr<ID3D11VideoProcessor> backend;
  bool retired = false;
};

struct VideoProcessorInputView : Child {
  Device* owner = nullptr;
  ComPtr<ID3D11VideoProcessorInputView> backend;
  std::shared_ptr<dxvk::umd::SharedSurface> shared;
  bool retired = false;
};

struct VideoProcessorOutputView : Child {
  Device* owner = nullptr;
  ComPtr<ID3D11VideoProcessorOutputView> backend;
  std::shared_ptr<dxvk::umd::SharedSurface> shared;
  bool retired = false;
};

dxvk::umd::ProcessStorage<dxvk::umd::PrivateChildren<DecoderView, dxvk::umd::RuntimeService>> decoderViewsLifetime;
auto& decoderViews = decoderViewsLifetime.get();
dxvk::umd::ProcessStorage<dxvk::umd::PrivateChildren<VideoDecoder, dxvk::umd::RuntimeService>> decodersLifetime;
auto& decoders = decodersLifetime.get();
dxvk::umd::ProcessStorage<dxvk::umd::PrivateChildren<VideoProcessorInputView, dxvk::umd::RuntimeService>> vpInputViewsLifetime;
auto& vpInputViews = vpInputViewsLifetime.get();
dxvk::umd::ProcessStorage<dxvk::umd::PrivateChildren<VideoProcessorOutputView, dxvk::umd::RuntimeService>> vpOutputViewsLifetime;
auto& vpOutputViews = vpOutputViewsLifetime.get();
dxvk::umd::ProcessStorage<dxvk::umd::PrivateChildren<VideoProcessor, dxvk::umd::RuntimeService>> videoProcessorsLifetime;
auto& videoProcessors = videoProcessorsLifetime.get();
dxvk::umd::ProcessStorage<dxvk::umd::PrivateChildren<VideoProcessorEnum, dxvk::umd::RuntimeService>> vpEnumsLifetime;
auto& vpEnums = vpEnumsLifetime.get();

constexpr D3D11_1DDI_VIDEO_DECODER_BUFFER_TYPE decodeBufferTypes[] = {
  D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS,
  D3D11_1DDI_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX,
  D3D11_1DDI_VIDEO_DECODER_BUFFER_SLICE_CONTROL,
  D3D11_1DDI_VIDEO_DECODER_BUFFER_BITSTREAM,
};

UINT formatProfiles(DXGI_FORMAT format) {
  UINT mask = 0;
  for (const auto& p : dxvkVideoProfiles) if (p.format == format) mask |= p.mask;
  return mask;
}
const DxvkVideoProfile* decodeProfileInfo(Device* d, const GUID& guid) {
  for (const auto& p : dxvkVideoProfiles)
    if ((d->video.profiles & p.mask) && guid == *p.guid) return &p;
  return nullptr;
}
const DxvkVideoProfile* decodeDesc(Device* d, const D3D11_1DDI_VIDEO_DECODER_DESC* desc) {
  auto p = desc ? decodeProfileInfo(d, desc->Guid) : nullptr;
  if (!p || desc->OutputFormat != p->format) return nullptr;
  const qcdx_video_desc info{p->mask, desc->SampleWidth, desc->SampleHeight, UINT(desc->OutputFormat)};
  return qcdx_video_valid_desc(&info) ? p : nullptr;
}
UINT videoProcessorFormatFlags(Device* device, DXGI_FORMAT format);
void addVideoProcessorFormatSupport(Device* device, DXGI_FORMAT format, UINT* support) {
  if (!support) return;
  const UINT vp = videoProcessorFormatFlags(device, format);
  if (vp & D3D11_1DDI_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT)
    *support |= D3D11_1DDI_FORMAT_SUPPORT_VIDEO_PROCESSOR_INPUT;
  if (vp & D3D11_1DDI_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)
    *support |= D3D11_1DDI_FORMAT_SUPPORT_VIDEO_PROCESSOR_OUTPUT;
}
void APIENTRY checkDecoderFormatSupport(D3D10DDI_HDEVICE h, DXGI_FORMAT format, UINT* support) {
  checkFormat(h, format, support);
  auto device = get(h);
  if (!support || (*support & D3D10_DDI_FORMAT_SUPPORT_NOT_SUPPORTED))
    return;
  if (device->video.profiles & formatProfiles(format))
    *support |= D3D11_1DDI_FORMAT_SUPPORT_DECODER_OUTPUT;
  addVideoProcessorFormatSupport(device, format, support);
  D3D11_FEATURE_DATA_FORMAT_SUPPORT2 fs2 = {format, 0};
  if (device->backend->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &fs2, sizeof(fs2)) == S_OK
      && (fs2.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_OUTPUT_MERGER_LOGIC_OP))
    *support |= D3D11_1DDI_FORMAT_SUPPORT_OUTPUT_MERGER_LOGIC_OP;
}
void APIENTRY decodeProfileCount(D3D10DDI_HDEVICE h, UINT* count) {
  if (!count) { get(h)->error(E_INVALIDARG); return; }
  *count = 0;
  for (const auto& p : dxvkVideoProfiles) if (get(h)->video.profiles & p.mask) ++*count;
}
void APIENTRY decodeProfile(D3D10DDI_HDEVICE h, UINT index, GUID* guid) {
  if (guid) {
    for (const auto& p : dxvkVideoProfiles)
      if ((get(h)->video.profiles & p.mask) && !index--) { *guid = *p.guid; return; }
    *guid = {};
  }
  get(h)->error(E_INVALIDARG);
}
void APIENTRY decodeFormat(D3D10DDI_HDEVICE h, const GUID* guid, DXGI_FORMAT format, BOOL* supported) {
  const auto p = guid ? decodeProfileInfo(get(h), *guid) : nullptr;
  if (supported) *supported = p && p->format == format;
  if (!guid || !supported) get(h)->error(E_INVALIDARG);
}
void APIENTRY decodeConfigCount(D3D10DDI_HDEVICE h, const D3D11_1DDI_VIDEO_DECODER_DESC* desc, UINT* count) {
  if (count) *count = decodeDesc(get(h), desc) ? 1 : 0;
  if (!desc || !count) get(h)->error(E_INVALIDARG);
}
D3D11_1DDI_VIDEO_DECODER_CONFIG nativeDecodeConfig(const DxvkVideoProfile& p) {
  D3D11_1DDI_VIDEO_DECODER_CONFIG config{};
  config.guidConfigBitstreamEncryption = DXVA_NoEncrypt;
  config.guidConfigMBcontrolEncryption = DXVA_NoEncrypt;
  config.guidConfigResidDiffEncryption = DXVA_NoEncrypt;
  config.ConfigBitstreamRaw = p.raw;
  config.ConfigMinRenderTargetBuffCount = USHORT(p.targets);
  return config;
}
void APIENTRY decodeConfig(D3D10DDI_HDEVICE h, const D3D11_1DDI_VIDEO_DECODER_DESC* desc,
    UINT index, D3D11_1DDI_VIDEO_DECODER_CONFIG* config) {
  if (config) *config = {};
  const auto p = decodeDesc(get(h), desc);
  if (!config || index || !p) { get(h)->error(E_INVALIDARG); return; }
  *config = nativeDecodeConfig(*p);
}
void APIENTRY decodeBufferCount(D3D10DDI_HDEVICE h, const D3D11_1DDI_VIDEO_DECODER_DESC* desc, UINT* count) {
  const auto p = decodeDesc(get(h), desc);
  if (count) *count = p ? (p->matrixBytes ? 4 : 3) : 0;
  if (!desc || !count) get(h)->error(E_INVALIDARG);
}
void APIENTRY decodeBufferInfo(D3D10DDI_HDEVICE h, const D3D11_1DDI_VIDEO_DECODER_DESC* desc,
    UINT index, D3D11_1DDI_VIDEO_DECODER_BUFFER_INFO* info) {
  if (info) *info = {};
  const auto p = decodeDesc(get(h), desc);
  if (!info || !p || index >= (p->matrixBytes ? 4u : 3u)) { get(h)->error(E_INVALIDARG); return; }
  const UINT slot = index + (!p->matrixBytes && index ? 1 : 0);
  const UINT bytes = dxvk::umd::videoBufferAllocationSize(*p, slot, desc->SampleWidth, desc->SampleHeight);
  *info = {decodeBufferTypes[slot], bytes, D3D10_DDI_USAGE_DYNAMIC};
}

template<typename Desc>
SIZE_T APIENTRY decodePrivateSize(D3D10DDI_HDEVICE, const Desc*) { return sizeof(RegisteredChildPrivate); }

void retireDecoder(VideoDecoder& decoder) {
  decoder.retired = true;
  decoder.context.close();
  decoder.output.Reset();
  decoder.staging.Reset();
}
void clearVideoChildren(Device* d) noexcept {
  vpInputViews.clear(d->service, [&](auto v) {
    v->shared.reset();
    retireRegisteredChild(d, *v, v->backend);
  });
  vpOutputViews.clear(d->service, [&](auto v) {
    v->shared.reset();
    retireRegisteredChild(d, *v, v->backend);
  });
  videoProcessors.clear(d->service, [&](auto v) { retireRegisteredChild(d, *v, v->backend); });
  vpEnums.clear(d->service, [&](auto v) { retireRegisteredChild(d, *v, v->backend); });
  decoders.clear(d->service, [](auto v) { retireDecoder(*v); });
  decoderViews.clear(d->service, [&](auto v) { retireRegisteredChild(d, *v, v->backend); });
}
HRESULT APIENTRY createDecoder(D3D10DDI_HDEVICE h, const D3D11_1DDIARG_CREATEVIDEODECODER* args,
    D3D11_1DDI_HDECODE handle, D3D11_1DDI_HRTDECODE) {
  auto d = get(h);
  if (!args || !handle.pDrvPrivate || uintptr_t(handle.pDrvPrivate) % alignof(RegisteredChildPrivate))
    return E_INVALIDARG;
  const auto p = decodeDesc(d, &args->Desc);
  if (!p) return DXGI_ERROR_UNSUPPORTED;
  auto config = nativeDecodeConfig(*p);
  // The client sizes its output surface pool for the stream. Venus manages
  // reference pictures separately using the per-picture DXVA parameters.
  config.ConfigMinRenderTargetBuffCount = args->Config.ConfigMinRenderTargetBuffCount;
  if (std::memcmp(&args->Config, &config, sizeof(config))) return DXGI_ERROR_UNSUPPORTED;
  auto reservation = decoders.begin(handle.pDrvPrivate, d->service);
  if (!reservation) return E_INVALIDARG;
  auto decoder = std::make_shared<VideoDecoder>();
  decoder->profile = p;
  decoder->desc = {p->mask, args->Desc.SampleWidth, args->Desc.SampleHeight, UINT(args->Desc.OutputFormat)};
  // DestroyDevice may reenter a context creation/escape callback.
  if (!reservation.publish(decoder)) return DXGI_ERROR_DEVICE_REMOVED;
  decoder->busy = true;
  HRESULT hr = decoder->context.open(d->video, decoder->desc);
  decoder->busy = false;
  if (hr != S_OK) decoders.remove(handle.pDrvPrivate, d->service, decoder);
  return hr;
}
void APIENTRY destroyDecoder(D3D10DDI_HDEVICE h, D3D11_1DDI_HDECODE handle) {
  auto d = get(h);
  auto decoder = decoders.lookup(handle.pDrvPrivate, d->service);
  if (decoders.remove(handle.pDrvPrivate, d->service, decoder)) retireDecoder(*decoder);
}

HRESULT APIENTRY createDecoderView(D3D10DDI_HDEVICE h, const D3D11_1DDIARG_CREATEVIDEODECODEROUTPUTVIEW* args,
    D3D11_1DDI_HVIDEODECODEROUTPUTVIEW out, D3D11_1DDI_HRTVIDEODECODEROUTPUTVIEW) {
  if (!args || args->ArraySize != 1 || args->MipSlice) return E_INVALIDARG;
  auto device = get(h);
  return createRegisteredChild<DecoderView>(device, decoderViews, out.pDrvPrivate, [&](DecoderView& view) {
    auto resource = get(args->hDrvResource);
    {
      std::lock_guard lock(resourceStorageMutex);
      auto it = resourceStorage.find(resource);
      if (it == resourceStorage.end() || it->second.phase != ResourcePhase::Live || it->second.owner != device
          || !(resource->nativeBindFlags & D3D11_DDI_BIND_DECODER) || !resource->backend
          || FAILED(resource->backend.As(&view.backend))) return E_INVALIDARG;
    }
    view.backend->GetDesc(&view.desc);
    const auto p = decodeProfileInfo(device, args->DecodeProfile);
    if (!p || args->FirstArraySlice >= view.desc.ArraySize || view.desc.MipLevels != 1
        || p->format != view.desc.Format) return E_INVALIDARG;
    view.slice = args->FirstArraySlice;
    view.profile = p->mask;
    return S_OK;
  });
}
void APIENTRY destroyDecoderView(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEODECODEROUTPUTVIEW out) {
  auto device = get(h);
  auto view = decoderViews.lookup(out.pDrvPrivate, device->service);
  if (decoderViews.remove(out.pDrvPrivate, device->service, view))
    retireRegisteredChild(device, *view, view->backend);
}

template<typename Sample>
void clearDecoderRects(Device* device, const DecoderView& view, const FLOAT color[4], const RECT* rects, UINT count) {
  // ClearView takes Y, Cb and Cr as unsigned sample values for these video
  // formats. P010 stores each ten-bit sample in the high bits of a word.
  const auto sample = [](float value) -> Sample {
    constexpr UINT bits = sizeof(Sample) == 1 ? 8 : 10;
    constexpr UINT max = (1u << bits) - 1;
    const UINT clipped = value > 0.0f ? UINT(std::min(value, float(max))) : 0;
    return Sample(clipped << (sizeof(Sample) * 8 - bits));
  };
  const Sample y = sample(color[0]), cb = sample(color[1]), cr = sample(color[2]);
  const RECT full{0, 0, LONG(view.desc.Width), LONG(view.desc.Height)};
  if (!count) { rects = &full; count = 1; }
  const auto texture = view.backend;
  const auto context = device->context;
  std::vector<Sample> pixels;
  for (UINT i = 0; i < count && !device->retired; ++i) {
    const LONG left = std::max(0L, rects[i].left), top = std::max(0L, rects[i].top);
    const LONG right = std::min(full.right, rects[i].right), bottom = std::min(full.bottom, rects[i].bottom);
    if (left >= right || top >= bottom) continue;
    // The runtime supplies rectangles aligned to complete 2x2 chroma blocks.
    if ((left | top | right | bottom) & 1) continue;
    const UINT width = UINT(right - left);
    const size_t luma = size_t(width) * (bottom - top);
    pixels.resize(luma + luma / 2);
    std::fill_n(pixels.data(), luma, y);
    for (size_t j = luma; j < pixels.size(); j += 2) {
      pixels[j] = cb;
      pixels[j + 1] = cr;
    }
    const D3D11_BOX box{UINT(left), UINT(top), 0, UINT(right), UINT(bottom), 1};
    context->UpdateSubresource(texture.Get(), view.slice, &box, pixels.data(),
      width * sizeof(Sample), UINT(pixels.size() * sizeof(Sample)));
  }
}

void clearDecoderView(Device* device, void* handle, const FLOAT color[4], const RECT* rects, UINT count) {
  const auto view = registeredChild(device, decoderViews, handle);
  if (!view) return;
  try {
    if (view->desc.Format == DXGI_FORMAT_NV12)
      clearDecoderRects<BYTE>(device, *view, color, rects, count);
    else
      clearDecoderRects<USHORT>(device, *view, color, rects, count);
    if (!device->retired) device->error(device->backend->GetDeviceRemovedReason());
  } catch (const std::bad_alloc&) {
    if (!device->retired) device->error(E_OUTOFMEMORY);
  }
}

template<typename Desc>
HRESULT APIENTRY beginDecode(D3D10DDI_HDEVICE h, D3D11_1DDI_HDECODE key, const Desc* args) {
  auto device = get(h);
  if (!args) return E_INVALIDARG;
  if (args->pContentKey || args->ContentKeySize) return DXGI_ERROR_UNSUPPORTED;
  if constexpr (!std::is_same_v<Desc, D3D11_1DDIARG_VIDEODECODERBEGINFRAME>) {
    for (const auto& hist : args->Histograms) if (hist.hBuffer.pDrvPrivate) return DXGI_ERROR_UNSUPPORTED;
  }
  auto decoder = decoders.lookup(key.pDrvPrivate, device->service);
  auto view = decoderViews.lookup(args->hOutputView.pDrvPrivate, device->service);
  if (!decoder || !view || view->retired || decoder->retired) return E_INVALIDARG;
  if (decoder->active || decoder->busy) return DXGI_ERROR_WAS_STILL_DRAWING;
  if (view->desc.Width < decoder->desc.width || view->desc.Height < decoder->desc.height
      || view->profile != decoder->desc.profile || view->desc.Format != decoder->desc.format) return E_INVALIDARG;
  decoder->frame.clear();
  decoder->output = view->backend;
  decoder->outputSlice = view->slice;
  decoder->active = true;
  return S_OK;
}

HRESULT captureDecoderBuffer(Device* device, VideoDecoder& decoder, D3D10DDI_HRESOURCE handle,
    D3D11_1DDI_VIDEO_DECODER_BUFFER_TYPE type, UINT offset, UINT bytes, std::vector<BYTE>& dst) {
  ComPtr<ID3D11Buffer> buffer;
  {
    auto src = get(handle);
    std::lock_guard lock(resourceStorageMutex);
    auto it = resourceStorage.find(src);
    if (it == resourceStorage.end() || it->second.owner != device || it->second.phase != ResourcePhase::Live
        || !src->backend || FAILED(src->backend.As(&buffer))
        || (src->decoderBuffer != D3D11_1DDI_VIDEO_DECODER_BUFFER_UNKNOWN && src->decoderBuffer != type))
      return E_INVALIDARG;
  }
  D3D11_BUFFER_DESC desc{};
  buffer->GetDesc(&desc);
  if (!bytes || offset > desc.ByteWidth || bytes > desc.ByteWidth - offset) return E_INVALIDARG;
  const auto ctx = device->context;
  ComPtr<ID3D11Buffer> stage = buffer;
  UINT mappedOffset = offset;
  if (desc.Usage != D3D11_USAGE_STAGING || !(desc.CPUAccessFlags & D3D11_CPU_ACCESS_READ)) {
    D3D11_BUFFER_DESC staging{};
    if (decoder.staging) decoder.staging->GetDesc(&staging);
    if (staging.ByteWidth < bytes) {
      staging = {};
      staging.ByteWidth = bytes;
      staging.Usage = D3D11_USAGE_STAGING;
      staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      ComPtr<ID3D11Buffer> next;
      HRESULT hr = device->backend->CreateBuffer(&staging, nullptr, &next);
      if (FAILED(hr)) return hr;
      decoder.staging = next;
    }
    stage = decoder.staging;
    const D3D11_BOX box{offset, 0, 0, offset + bytes, 1, 1};
    ctx->CopySubresourceRegion(stage.Get(), 0, 0, 0, 0, buffer.Get(), 0, &box);
    mappedOffset = 0;
  }
  dst.resize(bytes);
  D3D11_MAPPED_SUBRESOURCE mapping{};
  HRESULT hr = ctx->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &mapping);
  if (FAILED(hr)) return hr;
  if (mapping.pData) std::memcpy(dst.data(), static_cast<const BYTE*>(mapping.pData) + mappedOffset, bytes);
  ctx->Unmap(stage.Get(), 0);
  return mapping.pData ? S_OK : E_FAIL;
}

template<typename Desc>
HRESULT APIENTRY submitDecode(D3D10DDI_HDEVICE h, D3D11_1DDI_HDECODE key, UINT count, const Desc* descs) {
  auto device = get(h);
  auto decoder = decoders.lookup(key.pDrvPrivate, device->service);
  if (!decoder || !decoder->active || decoder->busy || !count || count > std::size(decodeBufferTypes) || !descs)
    return E_INVALIDARG;
  decoder->busy = true;
  struct Leave { VideoDecoder& d; ~Leave() { d.busy = false; } } leave{*decoder};
  dxvk::umd::VideoFrameBuffers parts;
  for (UINT i = 0; i < count; ++i) {
    const auto& b = descs[i];
    if (b.pIV || b.IVSize) return DXGI_ERROR_UNSUPPORTED;
    if constexpr (std::is_same_v<Desc, D3D11_1DDI_VIDEO_DECODER_BUFFER_DESC>) {
      if (b.PartialEncryption) return DXGI_ERROR_UNSUPPORTED;
    } else {
      if (b.SubSampleMappingCount || b.pSubSampleMappingBlock) return DXGI_ERROR_UNSUPPORTED;
      if constexpr (std::is_same_v<Desc, D3DWDDM2_4DDI_VIDEO_DECODER_BUFFER_DESC>)
        if (b.cBlocksStripeEncrypted || b.cBlocksStripeClear) return DXGI_ERROR_UNSUPPORTED;
    }
    const auto entry = std::find(std::begin(decodeBufferTypes), std::end(decodeBufferTypes), b.BufferType);
    if (entry == std::end(decodeBufferTypes)) return E_INVALIDARG;
    size_t slot = entry - std::begin(decodeBufferTypes);
    if (!parts[slot].empty() || !decoder->frame.accepts(*decoder->profile, slot, b.DataSize)) return E_INVALIDARG;
    HRESULT hr = captureDecoderBuffer(device, *decoder, b.hResource, b.BufferType, b.DataOffset, b.DataSize, parts[slot]);
    if (device->retired || decoder->retired) return DXGI_ERROR_DEVICE_REMOVED;
    if (hr != S_OK) return hr;
  }
  return decoder->frame.append(*decoder->profile, parts);
}

HRESULT finishDecode(Device* device, VideoDecoder& decoder) {
  const auto target = decoder.output;
  const auto ctx = device->context;
  const UINT width = decoder.desc.width, height = decoder.desc.height;
  const UINT pitch = width * dxvk::umd::planar420SampleBytes(decoder.profile->format);
  DxvkVideoReport report{};
  const HRESULT ready = device->memory.waitForAcquire();
  if (ready != S_OK) return ready;
  HRESULT hr = decoder.frame.decode(decoder.context, *decoder.profile, decoder.desc, report);
  if (hr != S_OK || decoder.retired || device->retired) return FAILED(hr) ? hr : DXGI_ERROR_DEVICE_REMOVED;
  const auto& pixels = decoder.frame.pixels;
  if (!pixels.empty()) {
    const D3D11_BOX region{0, 0, 0, width, height, 1};
    ctx->UpdateSubresource(target.Get(), decoder.outputSlice, &region, pixels.data(), pitch, UINT(pixels.size()));
    hr = device->backend->GetDeviceRemovedReason();
  }
  if (hr == S_OK) decoder.reports.push(report);
  return hr;
}
void APIENTRY endDecode(D3D10DDI_HDEVICE h, D3D11_1DDI_HDECODE key) {
  auto device = get(h);
  auto decoder = decoders.lookup(key.pDrvPrivate, device->service);
  if (!decoder || !decoder->active || decoder->busy) { device->error(E_INVALIDARG); return; }
  decoder->active = false;
  decoder->busy = true;
  HRESULT hr;
  try { hr = finishDecode(device, *decoder); }
  catch (const std::bad_alloc&) { hr = E_OUTOFMEMORY; }
  decoder->output.Reset();
  decoder->busy = false;
  if (!device->retired) device->error(hr);
}

HRESULT APIENTRY decodeExtension(D3D10DDI_HDEVICE h, D3D11_1DDI_HDECODE key,
    const D3D11_1DDIARG_VIDEODECODEREXTENSION* args) {
  auto decoder = decoders.lookup(key.pDrvPrivate, get(h)->service);
  if (!decoder || !args) return E_INVALIDARG;
  if (!decoder->profile->statusBytes || args->Function != 7) return DXGI_ERROR_UNSUPPORTED; // DXVA_STATUS_REPORTING_FUNCTION
  if (args->ResourceCount || args->PrivateInputDataSize || !args->pPrivateOutputData
      || args->PrivateOutputDataSize < decoder->profile->statusBytes) return E_INVALIDARG;
  return decoder->reports.read(*decoder->profile, args->pPrivateOutputData, args->PrivateOutputDataSize);
}
void APIENTRY queryDecodeCaps(D3D10DDI_HDEVICE h, D3DWDDM2_0DDI_VIDEO_CAPABILITY_QUERY type, UINT size, void* data) {
  auto device = get(h);
  if (!data) { device->error(E_INVALIDARG); return; }
  switch (type) {
    case D3DWDDM2_0DDI_VIDEO_CAPABILITY_QUERY_DECODER_CAPS:
      if (size == sizeof(D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_CAPS)) {
        auto& caps = *static_cast<D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_CAPS*>(data);
        const auto p = decodeProfileInfo(device, caps.DecodeProfile);
        const D3D11_1DDI_VIDEO_DECODER_DESC desc{caps.DecodeProfile, caps.SampleWidth, caps.SampleHeight, p ? p->format : DXGI_FORMAT_UNKNOWN};
        if (!decodeDesc(device, &desc) || (caps.pCryptoType && *caps.pCryptoType != DXVA_NoEncrypt))
          caps.Caps = D3DWDDM2_0DDI_VIDEO_DECODER_CAP_UNSUPPORTED;
        else caps.Caps = caps.FrameRate.Denominator && caps.FrameRate.Numerator > UINT64(60) * caps.FrameRate.Denominator
          ? D3DWDDM2_0DDI_VIDEO_DECODER_CAP_NON_REAL_TIME : 0;
        return;
      }
      break;
    case D3DWDDM2_0DDI_VIDEO_CAPABILITY_QUERY_DECODER_DOWNSAMPLING:
      if (size == sizeof(D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_DOWNSAMPLING)) {
        auto& caps = *static_cast<D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_DOWNSAMPLING*>(data);
        caps.Supported = FALSE;
        caps.RealTime = FALSE;
        return;
      }
      break;
    case D3DWDDM2_0DDI_VIDEO_CAPABILITY_QUERY_DECODER_DOWNSAMPLE_OUTPUT_FORMAT:
      if (size == sizeof(D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_DOWNSAMPLE_OUTPUT_FORMAT)) {
        static_cast<D3DWDDM2_0DDI_VIDEO_CAPABILITY_DECODER_DOWNSAMPLE_OUTPUT_FORMAT*>(data)->Supported = FALSE;
        return;
      }
      break;
    case D3DWDDM2_0DDI_VIDEO_CAPABILITY_QUERY_RECOMMEND_DECODER_DOWNSAMPLING:
      if (size == sizeof(D3DWDDM2_0DDI_VIDEO_CAPABILITY_RECOMMEND_DECODER_DOWNSAMPLING)) {
        auto& caps = *static_cast<D3DWDDM2_0DDI_VIDEO_CAPABILITY_RECOMMEND_DECODER_DOWNSAMPLING*>(data);
        if (!caps.pInputDesc || !caps.pOutputDesc) { device->error(E_INVALIDARG); return; }
        *caps.pOutputDesc = *caps.pInputDesc;
        caps.OutputColorSpace = caps.InputColorSpace;
        return;
      }
      break;
    case D3DWDDM2_4DDI_VIDEO_CAPABILITY_QUERY_DECODER_HISTOGRAM:
      if (size == sizeof(D3DWDDM2_4DDI_VIDEO_CAPABILITY_DECODER_HISTOGRAM)) {
        auto& caps = *static_cast<D3DWDDM2_4DDI_VIDEO_CAPABILITY_DECODER_HISTOGRAM*>(data);
        caps.Components = {};
        caps.BinCount = 0;
        caps.CounterBitDepth = 0;
        return;
      }
      break;
    default: device->error(DXGI_DDI_ERR_UNSUPPORTED); return;
  }
  device->error(E_INVALIDARG);
}

HRESULT APIENTRY videoProtectionCaps(D3D10DDI_HDEVICE, const GUID*, const GUID*, D3D11_1DDI_VIDEO_CONTENT_PROTECTION_CAPS* caps) {
  if (!caps) return E_INVALIDARG;
  *caps = {};
  return S_OK;
}
void APIENTRY videoCryptoSizes(D3D10DDI_HDEVICE, const GUID*, const GUID*, const GUID*, UINT* in, UINT* out) {
  if (in) *in = 0;
  if (out) *out = 0;
}
void APIENTRY videoCertificateSize(D3D10DDI_HDEVICE, const D3D11_1DDI_CERTIFICATE_INFO*, UINT* size) {
  if (size) *size = 0;
}

UINT videoProcessorFormatFlags(Device* device, DXGI_FORMAT format) {
  if (!device || !device->backend || !device->videoDevice || !device->videoContext) return 0;
  UINT support = 0;
  if (device->backend->CheckFormatSupport(format, &support) != S_OK) return 0;
  UINT flags = 0;
  switch (format) {
    case DXGI_FORMAT_NV12:
      if (support & D3D11_FORMAT_SUPPORT_TEXTURE2D)
        flags |= D3D11_1DDI_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT | D3D11_1DDI_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT;
      break;
    case DXGI_FORMAT_P010:
    case DXGI_FORMAT_YUY2:
    case DXGI_FORMAT_AYUV:
      if (support & D3D11_FORMAT_SUPPORT_TEXTURE2D)
        flags |= D3D11_1DDI_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT;
      break;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
      if (support & D3D11_FORMAT_SUPPORT_TEXTURE2D)
        flags |= D3D11_1DDI_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT;
      if (support & D3D11_FORMAT_SUPPORT_RENDER_TARGET)
        flags |= D3D11_1DDI_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT;
      break;
    default:
      break;
  }
  return flags;
}

bool videoProcessorColorSpaceSupported(D3DDDI_COLOR_SPACE_TYPE cs) {
  switch (cs) {
    case D3DDDI_COLOR_SPACE_RGB_FULL_G22_NONE_P709:
    case D3DDDI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:
    case D3DDDI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709:
    case D3DDDI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P2020:
    case D3DDDI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020:
    case D3DDDI_COLOR_SPACE_RGB_STUDIO_G24_NONE_P709:
    case D3DDDI_COLOR_SPACE_RGB_STUDIO_G24_NONE_P2020:
    case D3DDDI_COLOR_SPACE_YCBCR_FULL_G22_NONE_P709_X601:
    case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601:
    case D3DDDI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601:
    case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709:
    case D3DDDI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709:
    case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020:
    case D3DDDI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020:
    case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G22_TOPLEFT_P2020:
    case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G24_LEFT_P709:
    case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G24_LEFT_P2020:
    case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G24_TOPLEFT_P2020:
      return true;
    default:
      return false;
  }
}

D3D11_VIDEO_PROCESSOR_COLOR_SPACE translateVideoColorSpace(D3DDDI_COLOR_SPACE_TYPE cs) {
  D3D11_VIDEO_PROCESSOR_COLOR_SPACE out{};
  switch (cs) {
    case D3DDDI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709:
    case D3DDDI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P2020:
    case D3DDDI_COLOR_SPACE_RGB_STUDIO_G24_NONE_P709:
    case D3DDDI_COLOR_SPACE_RGB_STUDIO_G24_NONE_P2020:
      out.RGB_Range = 1;
      out.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
      break;
    case D3DDDI_COLOR_SPACE_RGB_FULL_G22_NONE_P709:
    case D3DDDI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:
    case D3DDDI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020:
      out.RGB_Range = 0;
      out.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
      break;
    case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601:
      out.YCbCr_Matrix = 0;
      out.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
      break;
    case D3DDDI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601:
    case D3DDDI_COLOR_SPACE_YCBCR_FULL_G22_NONE_P709_X601:
      out.YCbCr_Matrix = 0;
      out.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
      break;
    case D3DDDI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709:
    case D3DDDI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020:
      out.YCbCr_Matrix = 1;
      out.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
      break;
    case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709:
    case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020:
    case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G22_TOPLEFT_P2020:
    case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G24_LEFT_P709:
    case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G24_LEFT_P2020:
    case D3DDDI_COLOR_SPACE_YCBCR_STUDIO_G24_TOPLEFT_P2020:
    default:
      out.YCbCr_Matrix = 1;
      out.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
      break;
  }
  return out;
}

D3D11_VIDEO_PROCESSOR_COLOR_SPACE translateVideoColorSpace(const D3D11_1DDI_VIDEO_PROCESSOR_COLOR_SPACE& src) {
  D3D11_VIDEO_PROCESSOR_COLOR_SPACE dst{};
  dst.Usage = src.Usage;
  dst.RGB_Range = src.RGB_Range;
  dst.YCbCr_Matrix = src.YCbCr_Matrix;
  dst.YCbCr_xvYCC = src.YCbCr_xvYCC;
  dst.Nominal_Range = src.Nominal_Range;
  return dst;
}

HRESULT APIENTRY createVideoProcessorEnum(D3D10DDI_HDEVICE h,
    const D3D11_1DDIARG_CREATEVIDEOPROCESSORENUM* args,
    D3D11_1DDI_HVIDEOPROCESSORENUM out, D3D11_1DDI_HRTVIDEOPROCESSORENUM) {
  auto device = get(h);
  if (!args) return E_INVALIDARG;
  if (!device->videoDevice || !device->videoContext) return DXGI_ERROR_UNSUPPORTED;
  if (!args->Desc.InputWidth || !args->Desc.InputHeight || !args->Desc.OutputWidth || !args->Desc.OutputHeight)
    return E_INVALIDARG;
  return createRegisteredChild<VideoProcessorEnum>(device, vpEnums, out.pDrvPrivate, [&](VideoProcessorEnum& vpEnum) {
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
    desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT(args->Desc.InputFrameFormat);
    desc.InputFrameRate = args->Desc.InputFrameRate;
    desc.InputWidth = args->Desc.InputWidth;
    desc.InputHeight = args->Desc.InputHeight;
    desc.OutputFrameRate = args->Desc.OutputFrameRate;
    desc.OutputWidth = args->Desc.OutputWidth;
    desc.OutputHeight = args->Desc.OutputHeight;
    desc.Usage = D3D11_VIDEO_USAGE(args->Desc.Usage);
    vpEnum.desc = desc;
    return device->videoDevice->CreateVideoProcessorEnumerator(&desc, &vpEnum.backend);
  });
}

void APIENTRY destroyVideoProcessorEnum(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORENUM handle) {
  auto device = get(h);
  auto vpEnum = vpEnums.lookup(handle.pDrvPrivate, device->service);
  if (vpEnums.remove(handle.pDrvPrivate, device->service, vpEnum))
    retireRegisteredChild(device, *vpEnum, vpEnum->backend);
}

void APIENTRY checkVideoProcessorFormat(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORENUM handle,
    DXGI_FORMAT format, UINT* flags) {
  auto device = get(h);
  auto vpEnum = registeredChild(device, vpEnums, handle.pDrvPrivate);
  if (!vpEnum || !flags) { device->error(E_INVALIDARG); return; }
  *flags = videoProcessorFormatFlags(device, format);
}

void APIENTRY getVideoProcessorCaps(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORENUM handle,
    D3D11_1DDI_VIDEO_PROCESSOR_CAPS* caps) {
  auto device = get(h);
  auto vpEnum = registeredChild(device, vpEnums, handle.pDrvPrivate);
  if (!vpEnum || !caps) { device->error(E_INVALIDARG); return; }
  D3D11_VIDEO_PROCESSOR_CAPS native{};
  HRESULT hr = vpEnum->backend->GetVideoProcessorCaps(&native);
  if (FAILED(hr)) { device->error(hr); return; }
  *caps = {};
  caps->DeviceCaps = D3D11_1DDI_VIDEO_PROCESSOR_DEVICE_CAPS_RGB_RANGE_CONVERSION
    | D3D11_1DDI_VIDEO_PROCESSOR_DEVICE_CAPS_YCbCr_MATRIX_CONVERSION
    | D3D11_1DDI_VIDEO_PROCESSOR_DEVICE_CAPS_NOMINAL_RANGE;
  caps->RateConversionCapsCount = native.RateConversionCapsCount;
  caps->MaxInputStreams = native.MaxInputStreams;
  caps->MaxStreamStates = native.MaxStreamStates;
}

void APIENTRY getVideoProcessorRateConversionCaps(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORENUM handle,
    UINT index, D3D11_1DDI_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS* caps) {
  auto device = get(h);
  auto vpEnum = registeredChild(device, vpEnums, handle.pDrvPrivate);
  if (!vpEnum || !caps) { device->error(E_INVALIDARG); return; }
  D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS native{};
  HRESULT hr = vpEnum->backend->GetVideoProcessorRateConversionCaps(index, &native);
  if (FAILED(hr)) { device->error(hr); return; }
  *caps = {};
  caps->PastFrames = native.PastFrames;
  caps->FutureFrames = native.FutureFrames;
  caps->ConversionCaps = native.ProcessorCaps;
  caps->ITelecineCaps = native.ITelecineCaps;
  caps->CustomRateCount = native.CustomRateCount;
}

void APIENTRY getVideoProcessorCustomRate(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORENUM handle,
    UINT, UINT, D3D11_1DDI_VIDEO_PROCESSOR_CUSTOM_RATE* rate) {
  auto device = get(h);
  auto vpEnum = registeredChild(device, vpEnums, handle.pDrvPrivate);
  if (rate) *rate = {};
  if (!vpEnum || !rate) device->error(E_INVALIDARG);
}

void APIENTRY getVideoProcessorFilterRange(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORENUM handle,
    D3D11_1DDI_VIDEO_PROCESSOR_FILTER, D3D11_1DDI_VIDEO_PROCESSOR_FILTER_RANGE* range) {
  auto device = get(h);
  auto vpEnum = registeredChild(device, vpEnums, handle.pDrvPrivate);
  if (range) *range = {};
  if (!vpEnum || !range) device->error(E_INVALIDARG);
}

void APIENTRY checkVideoProcessorFormatConversion(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORENUM handle,
    D3DWDDM2_0DDI_CHECK_VIDEO_PROCESSOR_FORMAT_CONVERSION* conversion) {
  auto device = get(h);
  auto vpEnum = registeredChild(device, vpEnums, handle.pDrvPrivate);
  if (!vpEnum || !conversion) { device->error(E_INVALIDARG); return; }
  const UINT inFlags = videoProcessorFormatFlags(device, conversion->InputFormat);
  const UINT outFlags = videoProcessorFormatFlags(device, conversion->OutputFormat);
  const bool csOk = (conversion->InputColorSpace == conversion->OutputColorSpace)
    || (videoProcessorColorSpaceSupported(conversion->InputColorSpace)
        && videoProcessorColorSpaceSupported(conversion->OutputColorSpace));
  conversion->Supported = (inFlags & D3D11_1DDI_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT)
    && (outFlags & D3D11_1DDI_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT) && csOk;
}

HRESULT APIENTRY createVideoProcessor(D3D10DDI_HDEVICE h, const D3D11_1DDIARG_CREATEVIDEOPROCESSOR* args,
    D3D11_1DDI_HVIDEOPROCESSOR out, D3D11_1DDI_HRTVIDEOPROCESSOR) {
  auto device = get(h);
  if (!args) return E_INVALIDARG;
  if (!device->videoDevice || !device->videoContext) return DXGI_ERROR_UNSUPPORTED;
  auto vpEnum = registeredChild(device, vpEnums, args->hVideoProcessorEnum.pDrvPrivate);
  if (!vpEnum) return E_INVALIDARG;
  return createRegisteredChild<VideoProcessor>(device, videoProcessors, out.pDrvPrivate, [&](VideoProcessor& vp) {
    return device->videoDevice->CreateVideoProcessor(vpEnum->backend.Get(), args->RateConversionCapsIndex, &vp.backend);
  });
}

void APIENTRY destroyVideoProcessor(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle) {
  auto device = get(h);
  auto vp = videoProcessors.lookup(handle.pDrvPrivate, device->service);
  if (videoProcessors.remove(handle.pDrvPrivate, device->service, vp))
    retireRegisteredChild(device, *vp, vp->backend);
}

HRESULT APIENTRY createVideoProcessorInputView(D3D10DDI_HDEVICE h,
    const D3D11_1DDIARG_CREATEVIDEOPROCESSORINPUTVIEW* args,
    D3D11_1DDI_HVIDEOPROCESSORINPUTVIEW out, D3D11_1DDI_HRTVIDEOPROCESSORINPUTVIEW) {
  auto device = get(h);
  if (!args) return E_INVALIDARG;
  if (!device->videoDevice || !device->videoContext) return DXGI_ERROR_UNSUPPORTED;
  auto vpEnum = registeredChild(device, vpEnums, args->hDrvVideoProcessorEnum.pDrvPrivate);
  if (!vpEnum) return E_INVALIDARG;
  return createRegisteredChild<VideoProcessorInputView>(device, vpInputViews, out.pDrvPrivate,
      [&](VideoProcessorInputView& view) {
    ComPtr<ID3D11Resource> res;
    {
      auto resource = get(args->hDrvResource);
      std::lock_guard lock(resourceStorageMutex);
      auto it = resourceStorage.find(resource);
      if (it == resourceStorage.end() || it->second.phase != ResourcePhase::Live || it->second.owner != device
          || !resource->backend) return E_INVALIDARG;
      res = resource->backend;
      view.shared = resource->shared;
    }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC desc{};
    desc.FourCC = args->FourCC;
    desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    desc.Texture2D.MipSlice = args->MipSlice;
    desc.Texture2D.ArraySlice = args->FirstArraySlice;
    return device->videoDevice->CreateVideoProcessorInputView(res.Get(), vpEnum->backend.Get(), &desc, &view.backend);
  });
}

void APIENTRY destroyVideoProcessorInputView(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSORINPUTVIEW handle) {
  auto device = get(h);
  auto view = vpInputViews.lookup(handle.pDrvPrivate, device->service);
  if (vpInputViews.remove(handle.pDrvPrivate, device->service, view)) {
    view->shared.reset();
    retireRegisteredChild(device, *view, view->backend);
  }
}

HRESULT APIENTRY createVideoProcessorOutputView(D3D10DDI_HDEVICE h,
    const D3D11_1DDIARG_CREATEVIDEOPROCESSOROUTPUTVIEW* args,
    D3D11_1DDI_HVIDEOPROCESSOROUTPUTVIEW out, D3D11_1DDI_HRTVIDEOPROCESSOROUTPUTVIEW) {
  auto device = get(h);
  if (!args) return E_INVALIDARG;
  if (!device->videoDevice || !device->videoContext) return DXGI_ERROR_UNSUPPORTED;
  auto vpEnum = registeredChild(device, vpEnums, args->hDrvVideoProcessorEnum.pDrvPrivate);
  if (!vpEnum) return E_INVALIDARG;
  return createRegisteredChild<VideoProcessorOutputView>(device, vpOutputViews, out.pDrvPrivate,
      [&](VideoProcessorOutputView& view) {
    ComPtr<ID3D11Resource> res;
    {
      auto resource = get(args->hDrvResource);
      std::lock_guard lock(resourceStorageMutex);
      auto it = resourceStorage.find(resource);
      if (it == resourceStorage.end() || it->second.phase != ResourcePhase::Live || it->second.owner != device
          || !resource->backend) return E_INVALIDARG;
      res = resource->backend;
      view.shared = resource->shared;
    }
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC desc{};
    if (args->ArraySize > 1 || args->FirstArraySlice > 0) {
      desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2DARRAY;
      desc.Texture2DArray.MipSlice = args->MipSlice;
      desc.Texture2DArray.FirstArraySlice = args->FirstArraySlice;
      desc.Texture2DArray.ArraySize = args->ArraySize ? args->ArraySize : 1;
    } else {
      desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
      desc.Texture2D.MipSlice = args->MipSlice;
    }
    return device->videoDevice->CreateVideoProcessorOutputView(res.Get(), vpEnum->backend.Get(), &desc, &view.backend);
  });
}

void APIENTRY destroyVideoProcessorOutputView(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOROUTPUTVIEW handle) {
  auto device = get(h);
  auto view = vpOutputViews.lookup(handle.pDrvPrivate, device->service);
  if (vpOutputViews.remove(handle.pDrvPrivate, device->service, view)) {
    view->shared.reset();
    retireRegisteredChild(device, *view, view->backend);
  }
}

void APIENTRY vpSetOutputTargetRect(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle, BOOL enable, const RECT* rect) {
  auto device = get(h);
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  if (!vp || !device->videoContext) return;
  if (enable && !rect) enable = FALSE;
  device->videoContext->VideoProcessorSetOutputTargetRect(vp->backend.Get(), enable, rect);
}

void APIENTRY vpSetOutputBackgroundColor(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle, BOOL ycbcr,
    const D3D11_1DDI_VIDEO_COLOR* color) {
  auto device = get(h);
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  if (!vp || !device->videoContext || !color) return;
  D3D11_VIDEO_COLOR native{};
  std::memcpy(&native, color, sizeof(native));
  device->videoContext->VideoProcessorSetOutputBackgroundColor(vp->backend.Get(), ycbcr, &native);
}

void APIENTRY vpSetOutputColorSpace(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle,
    const D3D11_1DDI_VIDEO_PROCESSOR_COLOR_SPACE* cs) {
  auto device = get(h);
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  if (!vp || !device->videoContext || !cs) return;
  const auto native = translateVideoColorSpace(*cs);
  device->videoContext->VideoProcessorSetOutputColorSpace(vp->backend.Get(), &native);
}

void APIENTRY vpSetOutputColorSpace1(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle,
    D3DDDI_COLOR_SPACE_TYPE cs) {
  auto device = get(h);
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  if (!vp || !device->videoContext) return;
  const auto native = translateVideoColorSpace(cs);
  device->videoContext->VideoProcessorSetOutputColorSpace(vp->backend.Get(), &native);
}

void APIENTRY vpSetOutputAlphaFillMode(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle,
    D3D11_1DDI_VIDEO_PROCESSOR_ALPHA_FILL_MODE mode, UINT streamIndex) {
  auto device = get(h);
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  if (!vp || !device->videoContext) return;
  device->videoContext->VideoProcessorSetOutputAlphaFillMode(vp->backend.Get(),
    D3D11_VIDEO_PROCESSOR_ALPHA_FILL_MODE(mode), streamIndex);
}

void APIENTRY vpSetOutputConstriction(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle, BOOL enable, SIZE size) {
  auto device = get(h);
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  if (!vp || !device->videoContext) return;
  device->videoContext->VideoProcessorSetOutputConstriction(vp->backend.Get(), enable, size);
}

void APIENTRY vpSetOutputStereoMode(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle, BOOL enable) {
  auto device = get(h);
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  if (!vp || !device->videoContext) return;
  device->videoContext->VideoProcessorSetOutputStereoMode(vp->backend.Get(), enable);
}

void APIENTRY vpSetOutputShaderUsage(D3D10DDI_HDEVICE, D3D11_1DDI_HVIDEOPROCESSOR, BOOL) {}
void APIENTRY vpSetOutputHDRMetaData(D3D10DDI_HDEVICE, D3D11_1DDI_HVIDEOPROCESSOR, D3DDDI_HDR_METADATA_TYPE, UINT, const void*) {}
void APIENTRY vpSetStreamHDRMetaData(D3D10DDI_HDEVICE, D3D11_1DDI_HVIDEOPROCESSOR, UINT, D3DDDI_HDR_METADATA_TYPE, UINT, const void*) {}
void APIENTRY vpInputViewHazard(D3D10DDI_HDEVICE, D3D11_1DDI_HVIDEOPROCESSORINPUTVIEW, D3D10DDI_HRESOURCE) {}

void APIENTRY vpSetStreamFrameFormat(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle, UINT streamIndex,
    D3D11_1DDI_VIDEO_FRAME_FORMAT format) {
  auto device = get(h);
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  if (!vp || !device->videoContext) return;
  device->videoContext->VideoProcessorSetStreamFrameFormat(vp->backend.Get(), streamIndex,
    D3D11_VIDEO_FRAME_FORMAT(format));
}

void APIENTRY vpSetStreamColorSpace(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle, UINT streamIndex,
    const D3D11_1DDI_VIDEO_PROCESSOR_COLOR_SPACE* cs) {
  auto device = get(h);
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  if (!vp || !device->videoContext || !cs) return;
  const auto native = translateVideoColorSpace(*cs);
  device->videoContext->VideoProcessorSetStreamColorSpace(vp->backend.Get(), streamIndex, &native);
}

void APIENTRY vpSetStreamColorSpace1(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle, UINT streamIndex,
    D3DDDI_COLOR_SPACE_TYPE cs) {
  auto device = get(h);
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  if (!vp || !device->videoContext) return;
  const auto native = translateVideoColorSpace(cs);
  device->videoContext->VideoProcessorSetStreamColorSpace(vp->backend.Get(), streamIndex, &native);
}

void APIENTRY vpSetStreamOutputRate(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle, UINT streamIndex,
    D3D11_1DDI_VIDEO_PROCESSOR_OUTPUT_RATE rate, BOOL repeat, const DXGI_RATIONAL* customRate) {
  auto device = get(h);
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  if (!vp || !device->videoContext) return;
  device->videoContext->VideoProcessorSetStreamOutputRate(vp->backend.Get(), streamIndex,
    D3D11_VIDEO_PROCESSOR_OUTPUT_RATE(rate), repeat, customRate);
}

void APIENTRY vpSetStreamSourceRect(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle, UINT streamIndex,
    BOOL enable, const RECT* rect) {
  auto device = get(h);
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  if (!vp || !device->videoContext) return;
  if (enable && !rect) enable = FALSE;
  device->videoContext->VideoProcessorSetStreamSourceRect(vp->backend.Get(), streamIndex, enable, rect);
}

void APIENTRY vpSetStreamDestRect(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle, UINT streamIndex,
    BOOL enable, const RECT* rect) {
  auto device = get(h);
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  if (!vp || !device->videoContext) return;
  if (enable && !rect) enable = FALSE;
  device->videoContext->VideoProcessorSetStreamDestRect(vp->backend.Get(), streamIndex, enable, rect);
}

void APIENTRY vpSetStreamAlpha(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle, UINT streamIndex,
    BOOL enable, FLOAT alpha) {
  auto device = get(h);
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  if (!vp || !device->videoContext) return;
  device->videoContext->VideoProcessorSetStreamAlpha(vp->backend.Get(), streamIndex, enable, alpha);
}

void APIENTRY vpSetStreamPalette(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle, UINT streamIndex,
    UINT count, const UINT* entries) {
  auto device = get(h);
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  if (!vp || !device->videoContext) return;
  device->videoContext->VideoProcessorSetStreamPalette(vp->backend.Get(), streamIndex, count, entries);
}

void APIENTRY vpSetStreamPixelAspectRatio(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle, UINT streamIndex,
    BOOL enable, const DXGI_RATIONAL* srcRatio, const DXGI_RATIONAL* dstRatio) {
  auto device = get(h);
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  if (!vp || !device->videoContext) return;
  device->videoContext->VideoProcessorSetStreamPixelAspectRatio(vp->backend.Get(), streamIndex, enable, srcRatio, dstRatio);
}

void APIENTRY vpSetStreamLumaKey(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle, UINT streamIndex,
    BOOL enable, FLOAT lower, FLOAT upper) {
  auto device = get(h);
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  if (!vp || !device->videoContext) return;
  device->videoContext->VideoProcessorSetStreamLumaKey(vp->backend.Get(), streamIndex, enable, lower, upper);
}

void APIENTRY vpSetStreamStereoFormat(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle, UINT streamIndex,
    BOOL enable, D3D11_1DDI_VIDEO_PROCESSOR_STEREO_FORMAT format, BOOL left0, BOOL base0,
    D3D11_1DDI_VIDEO_PROCESSOR_STEREO_FLIP_MODE flipMode, int monoOffset) {
  auto device = get(h);
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  if (!vp || !device->videoContext) return;
  device->videoContext->VideoProcessorSetStreamStereoFormat(vp->backend.Get(), streamIndex, enable,
    D3D11_VIDEO_PROCESSOR_STEREO_FORMAT(format), left0, base0, D3D11_VIDEO_PROCESSOR_STEREO_FLIP_MODE(flipMode), monoOffset);
}

void APIENTRY vpSetStreamAutoProcessingMode(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle,
    UINT streamIndex, BOOL enable) {
  auto device = get(h);
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  if (!vp || !device->videoContext) return;
  device->videoContext->VideoProcessorSetStreamAutoProcessingMode(vp->backend.Get(), streamIndex, enable);
}

void APIENTRY vpSetStreamFilter(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle, UINT streamIndex,
    D3D11_1DDI_VIDEO_PROCESSOR_FILTER filter, BOOL enable, int level) {
  auto device = get(h);
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  if (!vp || !device->videoContext) return;
  device->videoContext->VideoProcessorSetStreamFilter(vp->backend.Get(), streamIndex,
    D3D11_VIDEO_PROCESSOR_FILTER(filter), enable, level);
}

void APIENTRY vpSetStreamRotation(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle, UINT streamIndex,
    BOOL enable, D3D11_1DDI_VIDEO_PROCESSOR_ROTATION rotation) {
  auto device = get(h);
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  if (!vp || !device->videoContext) return;
  device->videoContext->VideoProcessorSetStreamRotation(vp->backend.Get(), streamIndex, enable,
    D3D11_VIDEO_PROCESSOR_ROTATION(rotation));
}

void APIENTRY vpSetStreamMirror(D3D10DDI_HDEVICE, D3D11_1DDI_HVIDEOPROCESSOR, UINT, BOOL, BOOL, BOOL) {}

HRESULT APIENTRY vpGetBehaviorHints(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle,
    UINT, UINT, DXGI_FORMAT, UINT, const D3DWDDM2_0DDI_VIDEO_PROCESSOR_STREAM_BEHAVIOR_HINT*, UINT* hints) {
  auto device = get(h);
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  if (!vp || !hints) return E_INVALIDARG;
  *hints = 0;
  return S_OK;
}

HRESULT APIENTRY videoProcessorBlt(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEOPROCESSOR handle,
    D3D11_1DDI_HVIDEOPROCESSOROUTPUTVIEW outputHandle, UINT outputFrame, UINT streamCount,
    const D3D11_1DDI_VIDEO_PROCESSOR_STREAM* streams) {
  auto device = get(h);
  if (!device->videoContext) return DXGI_ERROR_UNSUPPORTED;
  if (streamCount && !streams) return E_INVALIDARG;
  auto vp = registeredChild(device, videoProcessors, handle.pDrvPrivate);
  auto outputView = registeredChild(device, vpOutputViews, outputHandle.pDrvPrivate);
  if (!vp || !outputView) return E_INVALIDARG;

  std::vector<std::shared_ptr<VideoProcessorInputView>> retainedInputs;
  std::vector<D3D11_VIDEO_PROCESSOR_STREAM> nativeStreams(streamCount);
  std::vector<std::vector<ID3D11VideoProcessorInputView*>> pastArrays(streamCount);
  std::vector<std::vector<ID3D11VideoProcessorInputView*>> futureArrays(streamCount);

  for (UINT i = 0; i < streamCount; ++i) {
    const auto& src = streams[i];
    auto& dst = nativeStreams[i];
    dst = {};
    dst.Enable = src.Enable;
    dst.OutputIndex = src.OutputIndex;
    dst.InputFrameOrField = src.InputFrameOrField;
    if (!src.Enable) continue;
    auto inputView = registeredChild(device, vpInputViews, src.hInputSurface.pDrvPrivate);
    if (!inputView) return E_INVALIDARG;
    if (!readSharedSurface(device, inputView->shared)) return DXGI_ERROR_DEVICE_REMOVED;
    retainedInputs.push_back(inputView);
    dst.pInputSurface = inputView->backend.Get();
    if (src.PastFrames && src.pPastSurfaces) {
      pastArrays[i].reserve(src.PastFrames);
      for (UINT j = 0; j < src.PastFrames; ++j) {
        auto past = registeredChild(device, vpInputViews, src.pPastSurfaces[j].pDrvPrivate);
        if (!past) return E_INVALIDARG;
        if (!readSharedSurface(device, past->shared)) return DXGI_ERROR_DEVICE_REMOVED;
        retainedInputs.push_back(past);
        pastArrays[i].push_back(past->backend.Get());
      }
      dst.PastFrames = src.PastFrames;
      dst.ppPastSurfaces = pastArrays[i].data();
    }
    if (src.FutureFrames && src.pFutureSurfaces) {
      futureArrays[i].reserve(src.FutureFrames);
      for (UINT j = 0; j < src.FutureFrames; ++j) {
        auto future = registeredChild(device, vpInputViews, src.pFutureSurfaces[j].pDrvPrivate);
        if (!future) return E_INVALIDARG;
        if (!readSharedSurface(device, future->shared)) return DXGI_ERROR_DEVICE_REMOVED;
        retainedInputs.push_back(future);
        futureArrays[i].push_back(future->backend.Get());
      }
      dst.FutureFrames = src.FutureFrames;
      dst.ppFutureSurfaces = futureArrays[i].data();
    }
  }

  if (outputView->shared && !readSharedSurface(device, outputView->shared))
    return DXGI_ERROR_DEVICE_REMOVED;
  HRESULT hr = device->videoContext->VideoProcessorBlt(vp->backend.Get(), outputView->backend.Get(),
    outputFrame, streamCount, nativeStreams.data());
  if (SUCCEEDED(hr))
    wroteSharedSurface(device, outputView->shared);
  return hr;
}

// Protected-video and extension calls fail at their first DDI. Use
// correctly typed rejection entries for the remaining slots of each table.
template<typename F> struct UnsupportedVideoEntry;
template<typename R, typename... A>
struct UnsupportedVideoEntry<R (APIENTRY *)(D3D10DDI_HDEVICE, A...)> {
  static R APIENTRY call(D3D10DDI_HDEVICE h, A...) {
    if constexpr (std::is_same_v<R, HRESULT>) return DXGI_ERROR_UNSUPPORTED;
    else if constexpr (std::is_same_v<R, SIZE_T>) return 0;
    else get(h)->error(DXGI_ERROR_UNSUPPORTED);
  }
};
template<typename... F>
void rejectVideoFunctions(F&... fields) {
  ((fields = deviceEntry<UnsupportedVideoEntry<F>::call>), ...);
}

template<typename Table>
void populateVideoFunctions(Table& t) {
  t = {};
  constexpr bool v11 = std::is_same_v<Table, D3D11_1DDI_VIDEODEVICEFUNCS>;
  constexpr bool v20 = std::is_same_v<Table, D3DWDDM2_0DDI_VIDEODEVICEFUNCS>;
  constexpr bool v21 = std::is_same_v<Table, D3DWDDM2_1DDI_VIDEODEVICEFUNCS>;
  constexpr bool rs4 = std::is_same_v<Table, D3DWDDM2_4DDI_VIDEODEVICEFUNCS_RS4_0>;
  t.pfnGetVideoDecoderProfileCount = deviceEntry<decodeProfileCount>;
  t.pfnGetVideoDecoderProfile = deviceEntry<decodeProfile>;
  t.pfnCheckVideoDecoderFormat = deviceEntry<decodeFormat>;
  t.pfnGetVideoDecoderConfigCount = deviceEntry<decodeConfigCount>;
  t.pfnGetVideoDecoderConfig = deviceEntry<decodeConfig>;
  t.pfnGetVideoDecoderBufferTypeCount = deviceEntry<decodeBufferCount>;
  t.pfnGetVideoDecoderBufferInfo = deviceEntry<decodeBufferInfo>;
  t.pfnCalcPrivateVideoDecoderSize = deviceEntry<decodePrivateSize<D3D11_1DDIARG_CREATEVIDEODECODER>>;
  t.pfnCreateVideoDecoder = deviceEntry<createDecoder>;
  t.pfnDestroyVideoDecoder = deviceEntry<destroyDecoder>;
  if constexpr (v11 || v20 || v21)
    t.pfnVideoDecoderBeginFrame = deviceEntry<beginDecode<D3D11_1DDIARG_VIDEODECODERBEGINFRAME>>;
  else if constexpr (rs4)
    t.pfnVideoDecoderBeginFrame = deviceEntry<beginDecode<D3DWDDM2_4DDIARG_VIDEODECODERBEGINFRAME_RS4_0>>;
  else t.pfnVideoDecoderBeginFrame = deviceEntry<beginDecode<D3DWDDM2_4DDIARG_VIDEODECODERBEGINFRAME>>;
  t.pfnVideoDecoderSubmitBuffers = deviceEntry<submitDecode<D3D11_1DDI_VIDEO_DECODER_BUFFER_DESC>>;
  t.pfnVideoDecoderEndFrame = deviceEntry<endDecode>;
  t.pfnVideoDecoderExtension = deviceEntry<decodeExtension>;
  t.pfnCalcPrivateVideoDecoderOutputViewSize = deviceEntry<decodePrivateSize<D3D11_1DDIARG_CREATEVIDEODECODEROUTPUTVIEW>>;
  t.pfnCreateVideoDecoderOutputView = deviceEntry<createDecoderView>;
  t.pfnDestroyVideoDecoderOutputView = deviceEntry<destroyDecoderView>;
  t.pfnCalcPrivateVideoProcessorEnumSize = deviceEntry<decodePrivateSize<D3D11_1DDIARG_CREATEVIDEOPROCESSORENUM>>;
  t.pfnCreateVideoProcessorEnum = deviceEntry<createVideoProcessorEnum>;
  t.pfnDestroyVideoProcessorEnum = deviceEntry<destroyVideoProcessorEnum>;
  t.pfnCheckVideoProcessorFormat = deviceEntry<checkVideoProcessorFormat>;
  t.pfnGetVideoProcessorCaps = deviceEntry<getVideoProcessorCaps>;
  t.pfnGetVideoProcessorRateConversionCaps = deviceEntry<getVideoProcessorRateConversionCaps>;
  t.pfnGetVideoProcessorCustomRate = deviceEntry<getVideoProcessorCustomRate>;
  t.pfnGetVideoProcessorFilterRange = deviceEntry<getVideoProcessorFilterRange>;
  t.pfnCalcPrivateVideoProcessorSize = deviceEntry<decodePrivateSize<D3D11_1DDIARG_CREATEVIDEOPROCESSOR>>;
  t.pfnCreateVideoProcessor = deviceEntry<createVideoProcessor>;
  t.pfnDestroyVideoProcessor = deviceEntry<destroyVideoProcessor>;
  t.pfnVideoProcessorSetOutputTargetRect = deviceEntry<vpSetOutputTargetRect>;
  t.pfnVideoProcessorSetOutputBackgroundColor = deviceEntry<vpSetOutputBackgroundColor>;
  t.pfnVideoProcessorSetOutputColorSpace = deviceEntry<vpSetOutputColorSpace>;
  t.pfnVideoProcessorSetOutputAlphaFillMode = deviceEntry<vpSetOutputAlphaFillMode>;
  t.pfnVideoProcessorSetOutputConstriction = deviceEntry<vpSetOutputConstriction>;
  t.pfnVideoProcessorSetOutputStereoMode = deviceEntry<vpSetOutputStereoMode>;
  t.pfnVideoProcessorSetStreamFrameFormat = deviceEntry<vpSetStreamFrameFormat>;
  t.pfnVideoProcessorSetStreamColorSpace = deviceEntry<vpSetStreamColorSpace>;
  t.pfnVideoProcessorSetStreamOutputRate = deviceEntry<vpSetStreamOutputRate>;
  t.pfnVideoProcessorSetStreamSourceRect = deviceEntry<vpSetStreamSourceRect>;
  t.pfnVideoProcessorSetStreamDestRect = deviceEntry<vpSetStreamDestRect>;
  t.pfnVideoProcessorSetStreamAlpha = deviceEntry<vpSetStreamAlpha>;
  t.pfnVideoProcessorSetStreamPalette = deviceEntry<vpSetStreamPalette>;
  t.pfnVideoProcessorSetStreamPixelAspectRatio = deviceEntry<vpSetStreamPixelAspectRatio>;
  t.pfnVideoProcessorSetStreamLumaKey = deviceEntry<vpSetStreamLumaKey>;
  t.pfnVideoProcessorSetStreamStereoFormat = deviceEntry<vpSetStreamStereoFormat>;
  t.pfnVideoProcessorSetStreamAutoProcessingMode = deviceEntry<vpSetStreamAutoProcessingMode>;
  t.pfnVideoProcessorSetStreamFilter = deviceEntry<vpSetStreamFilter>;
  t.pfnVideoProcessorSetStreamRotation = deviceEntry<vpSetStreamRotation>;
  t.pfnVideoProcessorBlt = deviceEntry<videoProcessorBlt>;
  t.pfnCalcPrivateVideoProcessorInputViewSize = deviceEntry<decodePrivateSize<D3D11_1DDIARG_CREATEVIDEOPROCESSORINPUTVIEW>>;
  t.pfnCreateVideoProcessorInputView = deviceEntry<createVideoProcessorInputView>;
  t.pfnDestroyVideoProcessorInputView = deviceEntry<destroyVideoProcessorInputView>;
  t.pfnCalcPrivateVideoProcessorOutputViewSize = deviceEntry<decodePrivateSize<D3D11_1DDIARG_CREATEVIDEOPROCESSOROUTPUTVIEW>>;
  t.pfnCreateVideoProcessorOutputView = deviceEntry<createVideoProcessorOutputView>;
  t.pfnDestroyVideoProcessorOutputView = deviceEntry<destroyVideoProcessorOutputView>;
  t.pfnVideoProcessorInputViewReadAfterWriteHazard = deviceEntry<vpInputViewHazard>;
  t.pfnGetContentProtectionCaps = deviceEntry<videoProtectionCaps>;
  t.pfnGetCertificateSize = deviceEntry<videoCertificateSize>;
  rejectVideoFunctions(
    t.pfnVideoProcessorSetOutputExtension, t.pfnVideoProcessorGetOutputExtension,
    t.pfnVideoProcessorSetStreamExtension, t.pfnVideoProcessorGetStreamExtension,
    t.pfnGetCryptoKeyExchangeType,
    t.pfnCalcPrivateCryptoSessionSize, t.pfnCreateCryptoSession, t.pfnDestroyCryptoSession,
    t.pfnGetCertificate, t.pfnNegotiateCryptoSessionKeyExchange, t.pfnEncryptionBlt, t.pfnDecryptionBlt,
    t.pfnStartSessionKeyRefresh, t.pfnFinishSessionKeyRefresh, t.pfnGetEncryptionBltKey,
    t.pfnCalcPrivateAuthenticatedChannelSize, t.pfnCreateAuthenticatedChannel,
    t.pfnDestroyAuthenticatedChannel, t.pfnNegotiateAuthenticatedChannelKeyExchange,
    t.pfnQueryAuthenticatedChannel, t.pfnConfigureAuthenticatedChannel, t.pfnVideoDecoderGetHandle,
    t.pfnCryptoSessionGetHandle, t.pfnGetCaptureHandle);
  if constexpr (!v11) {
    t.pfnQueryVideoCapabilities = deviceEntry<queryDecodeCaps>;
    t.pfnGetCryptoSessionPrivateDataSize = deviceEntry<videoCryptoSizes>;
    t.pfnCheckVideoProcessorFormatConversion = deviceEntry<checkVideoProcessorFormatConversion>;
    t.pfnVideoProcessorSetStreamMirror = deviceEntry<vpSetStreamMirror>;
    t.pfnVideoProcessorSetOutputColorSpace1 = deviceEntry<vpSetOutputColorSpace1>;
    t.pfnVideoProcessorSetStreamColorSpace1 = deviceEntry<vpSetStreamColorSpace1>;
    t.pfnVideoProcessorSetOutputShaderUsage = deviceEntry<vpSetOutputShaderUsage>;
    t.pfnVideoProcessorGetBehaviorHints = deviceEntry<vpGetBehaviorHints>;
    if constexpr (v20 || v21)
      t.pfnVideoDecoderSubmitBuffers1 = deviceEntry<submitDecode<D3DWDDM2_0DDI_VIDEO_DECODER_BUFFER_DESC1>>;
    else t.pfnVideoDecoderSubmitBuffers2 = deviceEntry<submitDecode<D3DWDDM2_4DDI_VIDEO_DECODER_BUFFER_DESC>>;
    rejectVideoFunctions(
      t.pfnGetDataForNewHardwareKey, t.pfnCheckCryptoSessionStatus,
      t.pfnVideoDecoderEnableDownsampling, t.pfnVideoDecoderUpdateDownsampling);
  }
  if constexpr (!v11 && !v20) {
    t.pfnVideoProcessorSetOutputHDRMetaData = deviceEntry<vpSetOutputHDRMetaData>;
    t.pfnVideoProcessorSetStreamHDRMetaData = deviceEntry<vpSetStreamHDRMetaData>;
  }
  if constexpr (std::is_same_v<Table, D3DWDDM2_4DDI_VIDEODEVICEFUNCS>)
    rejectVideoFunctions(
      t.pfnNegotiateCryptoSessionKeyExchangeMT);
}

template<typename Input, typename Table>
HRESULT retrieveVideoTable(SIZE_T inSize, void* in, SIZE_T outSize, void* out, Table* Input::* member) {
  if (!in || inSize != sizeof(Input) || (out ? outSize != 1 : outSize != 0)) return E_INVALIDARG;
  auto table = static_cast<Input*>(in)->*member;
  if (!table) return E_INVALIDARG;
  populateVideoFunctions(*table);
  if (out) *static_cast<UINT8*>(out) = 0;
  return S_OK;
}
HRESULT APIENTRY retrieveVideoFunctions(D3D10DDI_HDEVICE, UINT id, SIZE_T inSize, void* in, SIZE_T outSize, void* out) {
  switch (id) {
    case D3D11_1DDI_VIDEO_FUNCTIONS:
      return retrieveVideoTable(inSize, in, outSize, out, &D3D11_1DDI_VIDEO_INPUT::p11VideoDeviceFuncs);
    case D3DWDDM2_0DDI_VIDEO_FUNCTIONS:
      return retrieveVideoTable(inSize, in, outSize, out, &D3DWDDM2_0DDI_VIDEO_INPUT::pWDDM2_0VideoDeviceFuncs);
    case D3DWDDM2_1DDI_VIDEO_FUNCTIONS:
      return retrieveVideoTable(inSize, in, outSize, out, &D3DWDDM2_1DDI_VIDEO_INPUT::pWDDM2_1VideoDeviceFuncs);
    case D3DWDDM2_4DDI_VIDEO_FUNCTIONS_RS4_0:
      return retrieveVideoTable(inSize, in, outSize, out, &D3DWDDM2_4DDI_VIDEO_INPUT_RS4_0::pWDDM2_4VideoDeviceFuncs);
    case D3DWDDM2_4DDI_VIDEO_FUNCTIONS:
      return retrieveVideoTable(inSize, in, outSize, out, &D3DWDDM2_4DDI_VIDEO_INPUT::pWDDM2_4VideoDeviceFuncs);
    default: return E_NOINTERFACE;
  }
}
