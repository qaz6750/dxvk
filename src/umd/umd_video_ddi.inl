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
  UINT sliceBase = 0;
  dxvk::umd::VideoFrameBuffers buffers;
  ComPtr<ID3D11Buffer> staging;
  bool active = false;
  bool busy = false;
  bool retired = false;
  std::array<DxvkVideoReport, 128> reports{};
  UINT reportHead = 0;
  UINT reportCount = 0;
};

dxvk::umd::PrivateChildren<DecoderView, dxvk::umd::RuntimeService> decoderViews;
dxvk::umd::PrivateChildren<VideoDecoder, dxvk::umd::RuntimeService> decoders;

constexpr D3D11_1DDI_VIDEO_DECODER_BUFFER_TYPE decodeBufferTypes[] = {
  D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS,
  D3D11_1DDI_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX,
  D3D11_1DDI_VIDEO_DECODER_BUFFER_SLICE_CONTROL,
  D3D11_1DDI_VIDEO_DECODER_BUFFER_BITSTREAM,
};

UINT decodeBufferLimit(const DxvkVideoProfile& p, size_t slot) {
  switch (slot) {
    case 0: return p.pictureBytes;
    case 1: return p.matrixBytes;
    case 2: return QCDX_VIDEO_MAX_SLICES;
    case 3: return QCDX_VIDEO_MAX_BITSTREAM;
    default: return 0;
  }
}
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
void APIENTRY checkDecoderFormatSupport(D3D10DDI_HDEVICE h, DXGI_FORMAT format, UINT* support) {
  checkFormat(h, format, support);
  if (support && (get(h)->video.profiles & formatProfiles(format)))
    *support |= D3D11_1DDI_FORMAT_SUPPORT_DECODER_OUTPUT;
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
  const UINT macroblocks = ((desc->SampleWidth + 15) / 16) * ((desc->SampleHeight + 15) / 16);
  UINT bytes = decodeBufferLimit(*p, slot);
  if (slot == 2) bytes = std::min<UINT>(bytes / p->sliceBytes, macroblocks) * p->sliceBytes;
  if (slot == 3) bytes = std::min<UINT>(bytes, std::max<UINT>(65536, macroblocks * (p->format == DXGI_FORMAT_P010 ? 768 : 384) + 4096));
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
  const auto config = nativeDecodeConfig(*p);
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
  for (auto& buffer : decoder->buffers) buffer.clear();
  decoder->sliceBase = 0;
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
    if (!parts[slot].empty() || !b.DataSize || b.DataSize > decodeBufferLimit(*decoder->profile, slot) - decoder->buffers[slot].size())
      return E_INVALIDARG;
    if (slot <= 1 && (b.DataSize != decodeBufferLimit(*decoder->profile, slot) || !decoder->buffers[slot].empty())) return E_INVALIDARG;
    if (slot == 2 && b.DataSize % decoder->profile->sliceBytes) return E_INVALIDARG;
    HRESULT hr = captureDecoderBuffer(device, *decoder, b.hResource, b.BufferType, b.DataOffset, b.DataSize, parts[slot]);
    if (device->retired || decoder->retired) return DXGI_ERROR_DEVICE_REMOVED;
    if (hr != S_OK) return hr;
  }
  // A short-slice location is relative to the corresponding bitstream
  // buffer, including when a frame is delivered in multiple batches.
  const UINT base = parts[3].empty() ? decoder->sliceBase : UINT(decoder->buffers[3].size());
  if (!parts[2].empty()) {
    const UINT end = parts[3].empty() ? UINT(QCDX_VIDEO_MAX_BITSTREAM) : base + UINT(parts[3].size());
    HRESULT hr = dxvkVideoSlices(decoder->profile, parts[2].data(), UINT(parts[2].size()), base, end);
    if (hr != S_OK) return hr;
  }
  // Reserve everything first, so an allocation failure can't append half a batch.
  for (size_t i = 0; i < parts.size(); ++i) decoder->buffers[i].reserve(decoder->buffers[i].size() + parts[i].size());
  for (size_t i = 0; i < parts.size(); ++i)
    decoder->buffers[i].insert(decoder->buffers[i].end(), parts[i].begin(), parts[i].end());
  decoder->sliceBase = base;
  return S_OK;
}

HRESULT finishDecode(Device* device, VideoDecoder& decoder) {
  auto& part = decoder.buffers;
  if (part[0].size() != decoder.profile->pictureBytes
      || (!part[1].empty() && part[1].size() != decoder.profile->matrixBytes)
      || part[2].empty() || part[3].empty()) return E_INVALIDARG;
  DxvkVideoReport report{};
  HRESULT hr = dxvkVideoPicture(decoder.profile, part[0].data(), UINT(part[0].size()), &report);
  if (hr != S_OK) return hr;
  hr = dxvkVideoSlices(decoder.profile, part[2].data(), UINT(part[2].size()), 0, UINT(part[3].size()));
  if (hr != S_OK) return hr;
  const auto target = decoder.output;
  const auto ctx = device->context;
  const UINT width = decoder.desc.width, height = decoder.desc.height;
  const UINT pitch = width * dxvk::umd::planar420SampleBytes(decoder.profile->format);
  std::vector<BYTE> pixels(size_t(pitch) * height * 3 / 2);
  hr = decoder.context.decode(report.index, part, pixels);
  if (hr != S_OK || decoder.retired || device->retired) return FAILED(hr) ? hr : DXGI_ERROR_DEVICE_REMOVED;
  if (!pixels.empty()) {
    const D3D11_BOX region{0, 0, 0, width, height, 1};
    ctx->UpdateSubresource(target.Get(), decoder.outputSlice, &region, pixels.data(), pitch, UINT(pixels.size()));
    hr = device->backend->GetDeviceRemovedReason();
  }
  if (hr == S_OK && report.feedback) {
    const UINT count = UINT(decoder.reports.size());
    if (decoder.reportCount == count) {
      decoder.reportHead = (decoder.reportHead + 1) % count;
      --decoder.reportCount;
    }
    decoder.reports[(decoder.reportHead + decoder.reportCount++) % count] = report;
  }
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
  auto output = static_cast<BYTE*>(args->pPrivateOutputData);
  std::memset(output, 0, args->PrivateOutputDataSize);
  const UINT entries = std::min(decoder->reportCount, args->PrivateOutputDataSize / decoder->profile->statusBytes);
  for (UINT i = 0; i < entries; ++i) {
    const auto& report = decoder->reports[decoder->reportHead];
    dxvkVideoStatus(decoder->profile, output + i * decoder->profile->statusBytes, &report);
    decoder->reportHead = (decoder->reportHead + 1) % UINT(decoder->reports.size());
  }
  decoder->reportCount -= entries;
  return S_OK;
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
    case D3DWDDM2_4DDI_VIDEO_CAPABILITY_QUERY_DECODER_HISTOGRAM:
      if (size == sizeof(D3DWDDM2_4DDI_VIDEO_CAPABILITY_DECODER_HISTOGRAM)) {
        auto& caps = *static_cast<D3DWDDM2_4DDI_VIDEO_CAPABILITY_DECODER_HISTOGRAM*>(data);
        caps.Components = {};
        caps.BinCount = 0;
        caps.CounterBitDepth = 0;
        return;
      }
      break;
    default: device->error(DXGI_ERROR_UNSUPPORTED); return;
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

// Processor and protected-video creation fail at their first DDI. Use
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
  t.pfnGetContentProtectionCaps = deviceEntry<videoProtectionCaps>;
  t.pfnGetCertificateSize = deviceEntry<videoCertificateSize>;
  rejectVideoFunctions(
    t.pfnCalcPrivateVideoProcessorEnumSize, t.pfnCreateVideoProcessorEnum,
    t.pfnDestroyVideoProcessorEnum, t.pfnCheckVideoProcessorFormat, t.pfnGetVideoProcessorCaps,
    t.pfnGetVideoProcessorRateConversionCaps, t.pfnGetVideoProcessorCustomRate,
    t.pfnGetVideoProcessorFilterRange, t.pfnCalcPrivateVideoProcessorSize, t.pfnCreateVideoProcessor,
    t.pfnDestroyVideoProcessor, t.pfnVideoProcessorSetOutputTargetRect,
    t.pfnVideoProcessorSetOutputBackgroundColor, t.pfnVideoProcessorSetOutputColorSpace,
    t.pfnVideoProcessorSetOutputAlphaFillMode, t.pfnVideoProcessorSetOutputConstriction,
    t.pfnVideoProcessorSetOutputStereoMode, t.pfnVideoProcessorSetOutputExtension,
    t.pfnVideoProcessorGetOutputExtension, t.pfnVideoProcessorSetStreamFrameFormat,
    t.pfnVideoProcessorSetStreamColorSpace, t.pfnVideoProcessorSetStreamOutputRate,
    t.pfnVideoProcessorSetStreamSourceRect, t.pfnVideoProcessorSetStreamDestRect,
    t.pfnVideoProcessorSetStreamAlpha, t.pfnVideoProcessorSetStreamPalette,
    t.pfnVideoProcessorSetStreamPixelAspectRatio, t.pfnVideoProcessorSetStreamLumaKey,
    t.pfnVideoProcessorSetStreamStereoFormat, t.pfnVideoProcessorSetStreamAutoProcessingMode,
    t.pfnVideoProcessorSetStreamFilter, t.pfnVideoProcessorSetStreamExtension,
    t.pfnVideoProcessorGetStreamExtension, t.pfnVideoProcessorBlt,
    t.pfnCalcPrivateVideoProcessorInputViewSize, t.pfnCreateVideoProcessorInputView,
    t.pfnDestroyVideoProcessorInputView, t.pfnCalcPrivateVideoProcessorOutputViewSize,
    t.pfnCreateVideoProcessorOutputView, t.pfnDestroyVideoProcessorOutputView,
    t.pfnVideoProcessorInputViewReadAfterWriteHazard, t.pfnGetCryptoKeyExchangeType,
    t.pfnCalcPrivateCryptoSessionSize, t.pfnCreateCryptoSession, t.pfnDestroyCryptoSession,
    t.pfnGetCertificate, t.pfnNegotiateCryptoSessionKeyExchange, t.pfnEncryptionBlt, t.pfnDecryptionBlt,
    t.pfnStartSessionKeyRefresh, t.pfnFinishSessionKeyRefresh, t.pfnGetEncryptionBltKey,
    t.pfnCalcPrivateAuthenticatedChannelSize, t.pfnCreateAuthenticatedChannel,
    t.pfnDestroyAuthenticatedChannel, t.pfnNegotiateAuthenticatedChannelKeyExchange,
    t.pfnQueryAuthenticatedChannel, t.pfnConfigureAuthenticatedChannel, t.pfnVideoDecoderGetHandle,
    t.pfnCryptoSessionGetHandle, t.pfnVideoProcessorSetStreamRotation, t.pfnGetCaptureHandle);
  if constexpr (!v11) {
    t.pfnQueryVideoCapabilities = deviceEntry<queryDecodeCaps>;
    t.pfnGetCryptoSessionPrivateDataSize = deviceEntry<videoCryptoSizes>;
    if constexpr (v20 || v21)
      t.pfnVideoDecoderSubmitBuffers1 = deviceEntry<submitDecode<D3DWDDM2_0DDI_VIDEO_DECODER_BUFFER_DESC1>>;
    else t.pfnVideoDecoderSubmitBuffers2 = deviceEntry<submitDecode<D3DWDDM2_4DDI_VIDEO_DECODER_BUFFER_DESC>>;
    rejectVideoFunctions(
      t.pfnGetDataForNewHardwareKey, t.pfnCheckCryptoSessionStatus,
      t.pfnCheckVideoProcessorFormatConversion, t.pfnVideoDecoderEnableDownsampling,
      t.pfnVideoDecoderUpdateDownsampling, t.pfnVideoProcessorSetStreamMirror,
      t.pfnVideoProcessorSetOutputColorSpace1, t.pfnVideoProcessorSetStreamColorSpace1,
      t.pfnVideoProcessorSetOutputShaderUsage, t.pfnVideoProcessorGetBehaviorHints);
  }
  if constexpr (!v11 && !v20)
    rejectVideoFunctions(
      t.pfnVideoProcessorSetOutputHDRMetaData, t.pfnVideoProcessorSetStreamHDRMetaData);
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
