#include "umd_video_context.h"
#include <algorithm>
#include <cstring>
#include <utility>

namespace dxvk::umd {

HRESULT VideoContext::request(qcdx_video_request& msg, const BYTE* input, BYTE* output) {
  const bool read = msg.operation == QCDX_VIDEO_READ;
  if (!m_context || msg.bytes > QCDX_VIDEO_CHUNK || (msg.bytes && !(read ? output : input)))
    return E_INVALIDARG;
  const UINT bytes = msg.bytes;
  const UINT offset = msg.offset;
  const UINT operation = msg.operation;
  msg.magic = QCDX_VIDEO_MAGIC;
  msg.version = QCDX_VIDEO_VERSION;
  msg.session = m_session;
  msg.ticket = m_ticket;
  msg.result = 0xc0000001u;
  // Escapes with no payload, including teardown, do not allocate.
  if (bytes) {
    m_chunk.resize(sizeof(msg) + bytes);
    std::memcpy(m_chunk.data(), &msg, sizeof(msg));
    if (!read) std::memcpy(m_chunk.data() + sizeof(msg), input, bytes);
  }
  D3DDDICB_ESCAPE escape{};
  escape.hDevice = m_runtime->device;
  escape.hContext = m_context;
  escape.pPrivateDriverData = bytes ? static_cast<void*>(m_chunk.data()) : &msg;
  escape.PrivateDriverDataSize = sizeof(msg) + bytes;
  HRESULT hr = m_runtime->escape(m_runtime->adapter, &escape);
  if (m_closed && operation != QCDX_VIDEO_CLOSE) return DXGI_ERROR_DEVICE_REMOVED;
  if (hr != S_OK) return FAILED(hr) ? hr : E_FAIL;
  if (bytes) std::memcpy(&msg, m_chunk.data(), sizeof(msg));
  if (msg.magic != QCDX_VIDEO_MAGIC || msg.version != QCDX_VIDEO_VERSION || msg.operation != operation)
    return E_FAIL;
  if (msg.result == 0x103u) return E_PENDING;
  if (msg.result) return LONG(msg.result) < 0 ? HRESULT_FROM_NT(msg.result) : E_FAIL;
  if (read && bytes) {
    if (msg.offset != offset) return E_FAIL;
    // The first field of a pair can complete before a displayable picture.
    if (!offset && !msg.bytes) return S_FALSE;
    if (msg.bytes != bytes) return E_FAIL;
    std::memcpy(output, m_chunk.data() + sizeof(msg), bytes);
  }
  return S_OK;
}

HRESULT VideoContext::open(const VideoRuntime& runtime, const qcdx_video_desc& desc) {
  if (m_context || m_closed || !runtime.device || !(runtime.profiles & desc.profile)) return DXGI_ERROR_UNSUPPORTED;
  m_runtime = &runtime;
  D3DDDICB_CREATECONTEXT create{};
  create.NodeOrdinal = QCDX_VIDEO_NODE;
  create.EngineAffinity = 1;
  m_creating = &create;
  HRESULT hr = runtime.create(runtime.device, &create);
  m_creating = nullptr;
  if (m_closed) {
    // A nested decoder destruction can run before CreateContextCb writes
    // its handle. A nested device destruction already released that device.
    if (create.hContext && runtime.device) {
      D3DDDICB_DESTROYCONTEXT destroy{create.hContext};
      runtime.destroy(runtime.device, &destroy);
    }
    return DXGI_ERROR_DEVICE_REMOVED;
  }
  m_context = create.hContext;
  m_commands = create.pCommandBuffer;
  m_capacity = create.CommandBufferSize;
  if (hr == S_OK && (!m_context || !m_commands || m_capacity < sizeof(qcdx_video_ticket))) hr = E_FAIL;
  if (hr == S_OK) {
    qcdx_video_request msg{};
    msg.operation = QCDX_VIDEO_OPEN;
    msg.desc = desc;
    hr = request(msg);
    if (hr == S_OK && !(m_session = msg.session)) hr = E_FAIL;
  }
  if (hr == S_OK)
    m_pollTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                         TIMER_MODIFY_STATE | SYNCHRONIZE);
  else close();
  return hr;
}

HRESULT VideoContext::submit() {
  if (!m_commands || m_capacity < sizeof(qcdx_video_ticket)) return E_FAIL;
  const qcdx_video_ticket cmd{QCDX_VIDEO_MAGIC, QCDX_VIDEO_VERSION, m_session, m_ticket};
  std::memcpy(m_commands, &cmd, sizeof(cmd));
  D3DDDICB_RENDER render{};
  render.hContext = m_context;
  render.CommandLength = sizeof(cmd);
  HRESULT hr = m_runtime->render(m_runtime->device, &render);
  if (m_closed) return DXGI_ERROR_DEVICE_REMOVED;
  m_commands = render.pNewCommandBuffer;
  m_capacity = render.NewCommandBufferSize;
  return hr == S_OK || FAILED(hr) ? hr : E_FAIL;
}

HRESULT VideoContext::decode(UINT index, const VideoFrameBuffers& buffers, std::vector<BYTE>& image) {
  if (m_closed || !m_session) return DXGI_ERROR_DEVICE_REMOVED;
  if (m_ticket || image.empty()) return E_INVALIDARG;
  qcdx_video_request msg{};
  msg.operation = QCDX_VIDEO_PREPARE;
  msg.output_index = index;
  msg.picture_bytes = UINT(buffers[0].size());
  msg.matrix_bytes = UINT(buffers[1].size());
  msg.slice_bytes = UINT(buffers[2].size());
  msg.bitstream_bytes = UINT(buffers[3].size());
  HRESULT hr = request(msg);
  if (hr != S_OK) return hr;
  if (!(m_ticket = msg.ticket)) return E_FAIL;
  try {
    UINT offset = 0;
    for (const auto& part : buffers) {
      for (UINT done = 0; hr == S_OK && done < part.size();) {
        msg = {};
        msg.operation = QCDX_VIDEO_WRITE;
        msg.offset = offset;
        msg.bytes = std::min<UINT>(QCDX_VIDEO_CHUNK, UINT(part.size()) - done);
        const UINT bytes = msg.bytes;
        hr = request(msg, part.data() + done);
        done += bytes;
        offset += bytes;
      }
    }
    if (hr == S_OK) hr = submit();
    const ULONGLONG start = GetTickCount64();
    UINT pollUs = 125;
    for (UINT done = 0; hr == S_OK && done < image.size();) {
      msg = {};
      msg.operation = QCDX_VIDEO_READ;
      msg.offset = done;
      msg.bytes = std::min<UINT>(QCDX_VIDEO_CHUNK, UINT(image.size()) - done);
      hr = request(msg, nullptr, image.data() + done);
      if (hr == E_PENDING) {
        if (GetTickCount64() - start >= 5000) { hr = DXGI_ERROR_DEVICE_HUNG; break; }
        // Sleep until the next read without rounding short firmware replies
        // up to the process's default Windows timer tick.
        LARGE_INTEGER due;
        due.QuadPart = -10LL * pollUs;
        if (!m_pollTimer || !SetWaitableTimer(m_pollTimer, &due, 0, nullptr, nullptr, FALSE)
            || WaitForSingleObject(m_pollTimer, 16) == WAIT_FAILED)
          Sleep(1);
        pollUs = std::min(pollUs * 2, 1000u);
        hr = S_OK;
      } else if (hr == S_FALSE) {
        image.clear();
        hr = S_OK;
        break;
      } else if (hr == S_OK) done += msg.bytes;
    }
  } catch (const std::bad_alloc&) { hr = E_OUTOFMEMORY; }
  if (m_closed) return DXGI_ERROR_DEVICE_REMOVED;
  msg = {};
  msg.operation = QCDX_VIDEO_CANCEL;
  const HRESULT cleanup = request(msg);
  if (cleanup == S_OK) m_ticket = 0;
  else close();
  return hr == S_OK ? cleanup : hr;
}

HRESULT VideoContext::close() {
  if (m_closed) return S_OK;
  m_closed = true;
  if (m_pollTimer) CloseHandle(std::exchange(m_pollTimer, nullptr));
  if (!m_context && m_creating) m_context = std::exchange(m_creating->hContext, nullptr);
  if (!m_context) return S_OK;
  HRESULT hr = S_OK;
  if (m_session) {
    qcdx_video_request msg{};
    msg.operation = QCDX_VIDEO_CLOSE;
    hr = request(msg);
  }
  D3DDDICB_DESTROYCONTEXT destroy{std::exchange(m_context, nullptr)};
  if (!m_runtime->device) return DXGI_ERROR_DEVICE_REMOVED;
  const HRESULT result = m_runtime->destroy(m_runtime->device, &destroy);
  return FAILED(result) ? result : hr;
}

}
