#include <iomanip>
#include <version.h>

#include "dxvk_shader_cache.h"

#include "../util/util_time.h"

namespace dxvk {

  namespace {

    constexpr std::array<char, 4u> ExternalCacheMagic = { 'D', 'X', 'V', 'K' };
    constexpr uint32_t ExternalCacheFormatVersion = 1u;
    constexpr size_t ExternalCacheMaxBytes = 64u * 1024u * 1024u;

    struct ByteBufferStream {
      std::vector<uint8_t> data;

      bool append(size_t size, const void* bytes) {
        if (!size)
          return true;
        if (!bytes || data.size() > ExternalCacheMaxBytes || size > ExternalCacheMaxBytes - data.size())
          return false;
        const auto* begin = static_cast<const uint8_t*>(bytes);
        data.insert(data.end(), begin, begin + size);
        return true;
      }

      bool read(size_t offset, size_t size, void* out) const {
        if (offset > data.size() || size > data.size() - offset)
          return false;
        if (size)
          std::memcpy(out, data.data() + offset, size);
        return true;
      }

      size_t size() const {
        return data.size();
      }
    };

    struct ByteViewStream {
      const uint8_t* data = nullptr;
      size_t length = 0u;

      bool read(size_t offset, size_t size, void* out) const {
        if (offset > length || size > length - offset)
          return false;
        if (size)
          std::memcpy(out, data + offset, size);
        return true;
      }

      size_t size() const {
        return length;
      }
    };

  }

  DxvkShaderCache::Instance DxvkShaderCache::s_instance;

  DxvkShaderCache::DxvkShaderCache()
  : m_filePaths(getDefaultFilePaths()) {

  }


  DxvkShaderCache::~DxvkShaderCache() {
    if (m_writer.joinable()) {
      { std::unique_lock lock(m_writeMutex);
        m_writeQueue.push(nullptr);
        m_writeCond.notify_one();
      }

      m_writer.join();
    }
  }


  Rc<DxvkIrShader> DxvkShaderCache::lookupShader(
    const std::string&                name,
    const DxvkIrShaderCreateInfo&     options) {
    if (!ensureStatus(Status::OpenReadWrite))
      return nullptr;

    LutKey k = { };
    k.name = name;
    k.createInfo = options;

    auto entry = m_lut.find(k);

    if (entry == m_lut.end()) {
      if (Logger::logLevel() <= LogLevel::Debug)
        Logger::debug(str::format("Shader cache miss: ", name));

      return nullptr;
    }

    if (Logger::logLevel() <= LogLevel::Debug) {
      Logger::debug(str::format("Shader cache hit: ", name,
        " (offset: ", entry->second.offset,
        ", size: ", entry->second.binarySize,
        ", metadata: ", entry->second.metadataSize, ")"));
    }

    std::unique_lock lock(m_fileMutex);
    auto shader = loadCachedShaderLocked(entry->first, entry->second);

    if (!shader) {
      Logger::warn(str::format("Failed to load cached shader ", name));

      m_lut.clear();
      if (!openWriteOnlyLocked())
        Logger::warn(str::format("Failed to re-initialize shader cache ", name));

      m_status.store(Status::OpenWriteOnly);
    }

    return shader;
  }


  void DxvkShaderCache::addShader(Rc<DxvkIrShader> shader) {
    if (!ensureStatus(Status::OpenWriteOnly))
      return;

    LutKey k = { };
    k.name = shader->debugName();
    k.createInfo = shader->getShaderCreateInfo();

    if (m_lut.find(k) == m_lut.end()) {
      std::unique_lock lock(m_writeMutex);
      m_writeQueue.push(std::move(shader));
      m_writeCond.notify_one();

      if (!m_writer.joinable())
        m_writer = dxvk::thread([this] { runWriter(); });
    }
  }


  bool DxvkShaderCache::ensureStatus(Status status) {
    auto currentStatus = m_status.load();

    if (currentStatus == Status::Uninitialized)
      currentStatus = initialize();

    return currentStatus >= status;
  }


  DxvkShaderCache::Status DxvkShaderCache::initialize() {
    std::unique_lock lock(m_fileMutex);
    auto status = m_status.load();

    if (status != Status::Uninitialized)
      return status;

    status = tryInitializeLocked();

    m_status.store(status);
    return status;
  }


  DxvkShaderCache::Status DxvkShaderCache::tryInitializeLocked() {
    if (m_filePaths.directory.empty() || m_filePaths.binFile.empty() || m_filePaths.lutFile.empty()) {
      Logger::warn("No path found for shader cache, consider setting DXVK_SHADER_CACHE_PATH.");
      return Status::CacheDisabled;
    }

    if (openReadWriteLocked()) {
      if (parseLut())
        return Status::OpenReadWrite;
    }

    if (openWriteOnlyLocked())
      return Status::OpenWriteOnly;

    return Status::CacheDisabled;
  }


  bool DxvkShaderCache::openReadWriteLocked() {
    // Try to open both files in read-only mode for now, re-open
    // in read-write mode when we actually add new cache entries.
    auto path = m_filePaths.directory + env::PlatformDirSlash;

    auto flags = util::FileFlags(
      util::FileFlag::AllowRead,
      util::FileFlag::AllowWrite,
      util::FileFlag::Exclusive);

    m_binFile.open(path + m_filePaths.binFile, flags);
    m_lutFile.open(path + m_filePaths.lutFile, flags);

    if (!m_binFile || !m_lutFile)
      return false;

    Logger::info(str::format("Found cache file: ", path + m_filePaths.binFile));
    return true;
  }


  bool DxvkShaderCache::openWriteOnlyLocked() {
    // Didn't have a lot of success so far, nuke the files and retry.
    auto path = m_filePaths.directory + env::PlatformDirSlash;

    auto flags = util::FileFlags(
      util::FileFlag::AllowWrite,
      util::FileFlag::Truncate,
      util::FileFlag::Exclusive);

    m_binFile.open(path + m_filePaths.binFile, flags);
    m_lutFile.open(path + m_filePaths.lutFile, flags);

    if (!m_binFile || !m_lutFile) {
      if (!env::createDirectory(m_filePaths.directory)) {
        Logger::warn(str::format("Failed to create directory: ", m_filePaths.directory));
        return false;
      }

      m_binFile.open(path + m_filePaths.binFile, flags);
      m_lutFile.open(path + m_filePaths.lutFile, flags);
    }

    if (!m_binFile)
      Logger::warn(str::format("Failed to create ", path + m_filePaths.binFile, ", disabling cache"));

    if (!m_lutFile)
      Logger::warn(str::format("Failed to create ", path + m_filePaths.lutFile, ", disabling cache"));

    if (!m_binFile || !m_lutFile)
      return false;

    Logger::info(str::format("Created cache file: ", path + m_filePaths.binFile));

    LutHeader header = { };
    header.magic = { 'D', 'X', 'V', 'K' };
    header.versionString = DXVK_VERSION;

    if (!writeHeader(m_lutFile, header)) {
      Logger::warn(str::format("Failed to write cache header: ", path + m_filePaths.lutFile));
      return false;
    }

    return true;
  }


  bool DxvkShaderCache::parseLut() {
    LutHeader header;

    size_t size = m_lutFile.size();
    size_t offset = 0u;

    if (!readBytes(m_lutFile, header.magic.data(), offset, header.magic.size())
     || !readString(m_lutFile, offset, header.versionString)) {
      Logger::warn("Failed to parse cache file header.");
      return false;
    }

    if (header.versionString != DXVK_VERSION) {
      Logger::warn(str::format("Cache was created with DXVK version ", header.versionString,
        ", but current version is ", DXVK_VERSION, ". Discarding old cache."));
      return false;
    }

    while (offset < size) {
      LutKey k;
      LutEntry e;

      if (!readShaderLutEntry(k, e, offset)) {
        Logger::warn("Failed to parse cache look-up table.");
        return false;
      }

      m_lut.insert_or_assign(k, e);
    }

    auto cacheSize = m_binFile.size();;

    std::stringstream message;
    message << "Cache: " << m_lut.size() << " shaders (";

    if (cacheSize >= (1ull << 20)) {
      auto mib = (10ull * cacheSize) >> 20;
      message << (mib / 10ull) << "." << (mib % 10ull) << " MB";
    } else {
      message << (cacheSize >> 10u) << " kB";
    }

    message << ")";

    Logger::info(message.str());
    return true;
  }


  template<typename Stream>
  bool DxvkShaderCache::writeShaderXfbInfo(Stream& stream, const dxbc_spv::ir::IoXfbInfo& xfb) {
    return writeString(stream, xfb.semanticName)
        && write(stream, xfb.semanticIndex)
        && write(stream, xfb.componentMask)
        && write(stream, xfb.stream)
        && write(stream, xfb.buffer)
        && write(stream, xfb.offset)
        && write(stream, xfb.stride);
  }


  template<typename Stream>
  bool DxvkShaderCache::writeShaderCreateInfo(Stream& stream, const DxvkIrShaderCreateInfo& createInfo) {
    bool status = write(stream, createInfo.options)
               && write(stream, createInfo.flatShadingInputs)
               && write(stream, createInfo.rasterizedStream);

    status = status && write(stream, uint32_t(createInfo.xfbEntries.size()));

    for (const auto& xfb : createInfo.xfbEntries)
      status = status && writeShaderXfbInfo(stream, xfb);

    return status;
  }


  Rc<DxvkIrShader> DxvkShaderCache::loadCachedShaderLocked(const LutKey& key, const LutEntry& entry) {
    std::vector<uint8_t> ir(entry.binarySize);

    size_t offset = entry.offset;

    if (!readBytes(m_binFile, ir.data(), offset, entry.binarySize)) {
      Logger::warn("Failed to read cached shader binary");
      return nullptr;
    }

    if (entry.checksum != bit::fnv1a_hash(ir.data(), ir.size())) {
      Logger::warn("Checksum mismatch for cached shader");
      return nullptr;
    }

    DxvkShaderMetadata metadata;

    if (!readShaderMetadata(m_binFile, offset, metadata)) {
      Logger::warn("Failed to read cached shader metadata");
      return nullptr;
    }

    DxvkPipelineLayoutBuilder layout;

    if (!readShaderLayout(m_binFile, offset, layout)) {
      Logger::warn("Failed to read cached shader binding layout");
      return nullptr;
    }

    return new DxvkIrShader(key.name, key.createInfo, std::move(metadata), std::move(layout), std::move(ir));
  }


  bool DxvkShaderCache::writeShaderLutEntry(DxvkIrShader& shader, const LutEntry& entry) {
    return writeString(m_lutFile, shader.debugName())
        && writeShaderCreateInfo(m_lutFile, shader.getShaderCreateInfo())
        && write(m_lutFile, entry);
  }


  bool DxvkShaderCache::writeShaderToCache(DxvkIrShader& shader) {
    auto entry = writeShaderBinary(m_binFile, shader);

    if (!entry)
      return false;

    return writeShaderLutEntry(shader, *entry);
  }


  template<typename Stream>
  bool DxvkShaderCache::readShaderIo(Stream& stream, size_t& offset, DxvkShaderIo& io) {
    uint8_t varCount = 0u;

    if (!read(stream, offset, varCount))
      return false;

    for (uint32_t i = 0u; i < varCount; i++) {
      DxvkShaderIoVar var = { };

      if (!read(stream, offset, var.builtIn)
       || !read(stream, offset, var.location)
       || !read(stream, offset, var.componentIndex)
       || !read(stream, offset, var.componentCount)
       || !read(stream, offset, var.isPatchConstant)
       || !read(stream, offset, var.semanticIndex)
       || !readString(stream, offset, var.semanticName))
        return false;

      io.add(std::move(var));
    }

    return true;
  }


  template<typename Stream>
  bool DxvkShaderCache::readShaderMetadataT(Stream& stream, size_t& offset, DxvkShaderMetadata& metadata) {
    bool status = read(stream, offset, metadata.stage)
               && read(stream, offset, metadata.flags)
               && read(stream, offset, metadata.specConstantMask)
               && readShaderIo(stream, offset, metadata.inputs)
               && readShaderIo(stream, offset, metadata.outputs)
               && read(stream, offset, metadata.inputTopology)
               && read(stream, offset, metadata.outputTopology)
               && read(stream, offset, metadata.flatShadingInputs)
               && read(stream, offset, metadata.rasterizedStream)
               && read(stream, offset, metadata.patchVertexCount);

    for (auto& xfb : metadata.xfbStrides)
      status = status && read(stream, offset, xfb);

    return status;
  }


  bool DxvkShaderCache::readShaderMetadata(util::File& stream, size_t& offset, DxvkShaderMetadata& metadata) {
    return readShaderMetadataT(stream, offset, metadata);
  }


  template<typename Stream>
  bool DxvkShaderCache::readShaderLayoutT(Stream& stream, size_t& offset, DxvkPipelineLayoutBuilder& layout) {
    VkShaderStageFlags stageMask = { };

    if (!read(stream, offset, stageMask))
      return false;

    layout = DxvkPipelineLayoutBuilder(stageMask);

    // Read push data blocks
    uint32_t pushDataMask = 0u;

    if (!read(stream, offset, pushDataMask))
      return false;

    for (uint32_t i = 0u; i < bit::popcnt(pushDataMask); i++) {
      DxvkPushDataBlock block = { };

      if (!read(stream, offset, block))
        return false;

      layout.addPushData(block);
    }

    // Read shader binding info
    uint32_t bindingCount = 0u;

    if (!read(stream, offset, bindingCount))
      return false;

    for (uint32_t i = 0u; i < bindingCount; i++) {
      DxvkShaderDescriptor binding = { };

      if (!read(stream, offset, binding))
        return false;

      layout.addBindings(1u, &binding);
    }

    // Read sampler heap mappings
    uint32_t samplerHeapCount = 0u;

    if (!read(stream, offset, samplerHeapCount))
      return false;

    for (uint32_t i = 0u; i < samplerHeapCount; i++) {
      DxvkShaderBinding binding = { };

      if (!read(stream, offset, binding))
        return false;

      layout.addSamplerHeap(binding);
    }

    // Read spec data mappings
    uint32_t specDataCount = 0u;

    if (!read(stream, offset, specDataCount))
      return false;

    for (uint32_t i = 0u; i < specDataCount; i++) {
      DxvkShaderBinding binding = { };

      if (!read(stream, offset, binding))
        return false;

      layout.addSpecDataBuffer(binding);
    }

    return true;
  }


  bool DxvkShaderCache::readShaderLayout(util::File& stream, size_t& offset, DxvkPipelineLayoutBuilder& layout) {
    return readShaderLayoutT(stream, offset, layout);
  }


  template<typename Stream>
  bool DxvkShaderCache::readShaderXfbInfo(Stream& stream, size_t& offset, dxbc_spv::ir::IoXfbInfo& xfb) {
    return readString(stream, offset, xfb.semanticName)
        && read(stream, offset, xfb.semanticIndex)
        && read(stream, offset, xfb.componentMask)
        && read(stream, offset, xfb.stream)
        && read(stream, offset, xfb.buffer)
        && read(stream, offset, xfb.offset)
        && read(stream, offset, xfb.stride);
  }


  bool DxvkShaderCache::readShaderLutKey(util::File& stream, size_t& offset, LutKey& key) {
    bool status = readString(stream, offset, key.name)
               && read(stream, offset, key.createInfo.options)
               && read(stream, offset, key.createInfo.flatShadingInputs)
               && read(stream, offset, key.createInfo.rasterizedStream);

    uint32_t xfbCount = 0u;
    status = status && read(stream, offset, xfbCount);

    key.createInfo.xfbEntries.resize(xfbCount);

    for (uint32_t i = 0u; i < xfbCount; i++)
      status = status && readShaderXfbInfo(stream, offset, key.createInfo.xfbEntries[i]);

    return status;
  }


  bool DxvkShaderCache::readShaderLutEntry(LutKey& key, LutEntry& entry, size_t& offset) {
    return readShaderLutKey(m_lutFile, offset, key) && read(m_lutFile, offset, entry);
  }


  void DxvkShaderCache::runWriter() {
    small_vector<Rc<DxvkIrShader>, 32u> localQueue;

    env::setThreadName("dxvk-cache");

    bool stop = false;

    while (!stop) {
      std::unique_lock lock(m_writeMutex);

      m_writeCond.wait(lock, [this] {
        return !m_writeQueue.empty();
      });

      auto entry = std::move(m_writeQueue.front());
      m_writeQueue.pop();

      lock.unlock();

      stop = !entry;
      bool drain = stop;

      if (entry) {
        localQueue.push_back(std::move(entry));
        drain = localQueue.size() == localQueue.capacity();
      }

      if (drain) {
        std::unique_lock fileLock(m_fileMutex);

        for (const auto& shader : localQueue) {
          if (!writeShaderToCache(*shader)) {
            Logger::err("Failed to write cache file.");
            m_status = Status::CacheDisabled;
            return;
          }
        }

        localQueue.clear();

        m_binFile.flush();
        m_lutFile.flush();
      }
    }
  }


  template<typename Stream>
  bool DxvkShaderCache::writeShaderLayout(Stream& stream, const DxvkPipelineLayoutBuilder& layout) {
    bool status = write(stream, layout.getStageMask())
               && write(stream, layout.getPushDataMask());

    for (auto pushIndex : bit::BitMask(layout.getPushDataMask()))
      status = status && write(stream, layout.getPushDataBlock(pushIndex));

    auto bindings = layout.getBindings();
    status = status && write(stream, uint32_t(bindings.bindingCount));

    for (size_t i = 0u; i < bindings.bindingCount; i++)
      status = status && write(stream, bindings.bindings[i]);

    status = status && write(stream, uint32_t(layout.getSamplerHeapBindingCount()));

    for (size_t i = 0u; i < layout.getSamplerHeapBindingCount(); i++)
      status = status && write(stream, layout.getSamplerHeapBinding(i));

    status = status && write(stream, uint32_t(layout.getSpecDataBindingCount()));

    for (size_t i = 0u; i < layout.getSpecDataBindingCount(); i++)
      status = status && write(stream, layout.getSpecDataBinding(i));

    return status;
  }


  template<typename Stream>
  bool DxvkShaderCache::writeShaderIo(Stream& stream, const DxvkShaderIo& io) {
    if (io.getVarCount() > UINT8_MAX)
      return false;

    bool status = write(stream, uint8_t(io.getVarCount()));

    for (uint32_t i = 0u; i < io.getVarCount(); i++) {
      const auto& var = io.getVar(i);

      status = status && write(stream, var.builtIn)
                      && write(stream, var.location)
                      && write(stream, var.componentIndex)
                      && write(stream, var.componentCount)
                      && write(stream, var.isPatchConstant)
                      && write(stream, var.semanticIndex)
                      && writeString(stream, var.semanticName);
    }

    return status;
  }


  template<typename Stream>
  bool DxvkShaderCache::writeShaderMetadata(Stream& stream, const DxvkShaderMetadata& metadata) {
    bool status = write(stream, metadata.stage)
               && write(stream, metadata.flags)
               && write(stream, metadata.specConstantMask)
               && writeShaderIo(stream, metadata.inputs)
               && writeShaderIo(stream, metadata.outputs)
               && write(stream, metadata.inputTopology)
               && write(stream, metadata.outputTopology)
               && write(stream, metadata.flatShadingInputs)
               && write(stream, metadata.rasterizedStream)
               && write(stream, metadata.patchVertexCount);

    for (const auto& xfb : metadata.xfbStrides)
      status = status && write(stream, xfb);

    return status;
  }


  std::optional<DxvkShaderCache::LutEntry> DxvkShaderCache::writeShaderBinary(util::File& stream, DxvkIrShader& shader) {
    auto [data, size] = shader.getSerializedIr();

    LutEntry entry = { };
    entry.offset = stream.size();
    entry.binarySize = size;

    if (!writeBytes(stream, data, size)
     || !writeShaderMetadata(stream, shader.getShaderMetadata())
     || !writeShaderLayout(stream, shader.getLayout()))
      return std::nullopt;


    entry.metadataSize = uint32_t(uint64_t(stream.size()) - (entry.offset + entry.binarySize));
    entry.checksum = bit::fnv1a_hash(data, size);
    return std::make_optional(entry);
  }


  bool DxvkShaderCache::writeHeader(util::File& stream, const LutHeader& header) {
    return writeBytes(stream, header.magic.data(), header.magic.size())
        && writeString(stream, header.versionString);
  }


  DxvkShaderCache::FilePaths DxvkShaderCache::getDefaultFilePaths() {
    std::string cachePath = env::getEnvVar("DXVK_SHADER_CACHE_PATH");

    if (cachePath.empty()) {
      #ifdef _WIN32
      cachePath = env::getEnvVar("LOCALAPPDATA");
      #endif

      if (cachePath.empty())
        cachePath = env::getEnvVar("XDG_CACHE_HOME");

      if (cachePath.empty()) {
        cachePath = env::getEnvVar("HOME");

        if (!cachePath.empty()) {
          cachePath += env::PlatformDirSlash;
          cachePath += ".cache";
        }
      }

      if (!cachePath.empty()) {
        cachePath += env::PlatformDirSlash;
        cachePath += "dxvk";
      }
    }

    if (cachePath.empty())
      return FilePaths();

    // Determine file name based on the actual executable,
    // including the containing directory.
    std::string exePath = env::getExePath();

    if (exePath.empty())
      return FilePaths();

    size_t pathStart = exePath.find_last_of(env::PlatformDirSlash);

    if (pathStart != std::string::npos)
      pathStart = exePath.find_last_of(env::PlatformDirSlash, pathStart);

    if (pathStart == std::string::npos)
      pathStart = 0u;

    uint64_t hash = bit::fnv1a_init();

    for (size_t i = pathStart; i < exePath.size(); i++)
      hash = bit::fnv1a_iter(hash, uint8_t(exePath[i]));

    std::string baseName = str::format(std::hex, std::setw(16u), std::setfill('0'), hash);

    FilePaths paths;
    paths.directory = cachePath;
    paths.lutFile = baseName + ".dxvk.lut";
    paths.binFile = baseName + ".dxvk.bin";
    return paths;
  }


  Rc<DxvkIrShader> DxvkShaderCache::lookupExternal(
    const DxvkExternalShaderCache&    cache,
    const std::string&                name,
    const DxvkIrShaderCreateInfo&     options) {
    if (!cache.getValue)
      return nullptr;

    ByteBufferStream keyStream;
    if (!writeString(keyStream, name) || !writeShaderCreateInfo(keyStream, options))
      return nullptr;

    size_t valueLen = 0u;
    int32_t status = cache.getValue(
      keyStream.data.data(), keyStream.data.size(), nullptr, &valueLen);
    if (status != 0 || !valueLen || valueLen > ExternalCacheMaxBytes)
      return nullptr;

    std::vector<uint8_t> value(valueLen);
    status = cache.getValue(
      keyStream.data.data(), keyStream.data.size(), value.data(), &valueLen);
    if (status != 0 || !valueLen || valueLen > value.size())
      return nullptr;

    ByteViewStream stream { value.data(), valueLen };
    size_t offset = 0u;
    std::array<char, 4u> magic = { };
    uint32_t formatVersion = 0u;
    std::string versionString;
    uint32_t binarySize = 0u;
    uint64_t checksum = 0u;

    if (!readBytes(stream, magic.data(), offset, magic.size())
     || magic != ExternalCacheMagic
     || !read(stream, offset, formatVersion)
     || formatVersion != ExternalCacheFormatVersion
     || !readString(stream, offset, versionString)
     || versionString != DXVK_VERSION
     || !read(stream, offset, binarySize)
     || !read(stream, offset, checksum)
     || !binarySize
     || binarySize > stream.size() - offset) {
      Logger::warn(str::format("Ignoring invalid runtime shader cache entry: ", name));
      return nullptr;
    }

    std::vector<uint8_t> ir(binarySize);
    if (!readBytes(stream, ir.data(), offset, binarySize))
      return nullptr;

    if (checksum != bit::fnv1a_hash(ir.data(), ir.size())) {
      Logger::warn(str::format("Checksum mismatch for runtime cached shader: ", name));
      return nullptr;
    }

    DxvkShaderMetadata metadata;
    if (!readShaderMetadataT(stream, offset, metadata))
      return nullptr;

    DxvkPipelineLayoutBuilder layout;
    if (!readShaderLayoutT(stream, offset, layout))
      return nullptr;

    if (offset != stream.size()) {
      Logger::warn(str::format("Trailing bytes in runtime shader cache entry: ", name));
      return nullptr;
    }

    return new DxvkIrShader(name, options, std::move(metadata), std::move(layout), std::move(ir));
  }


  void DxvkShaderCache::storeExternal(
    const DxvkExternalShaderCache&    cache,
    DxvkIrShader&                     shader) {
    if (!cache.storeValue)
      return;

    const auto& name = shader.debugName();
    const auto& createInfo = shader.getShaderCreateInfo();
    ByteBufferStream keyStream;
    if (!writeString(keyStream, name) || !writeShaderCreateInfo(keyStream, createInfo))
      return;

    auto [data, size] = shader.getSerializedIr();
    if (!data || !size || size > UINT32_MAX)
      return;

    ByteBufferStream valueStream;
    const std::string versionString(DXVK_VERSION);
    const uint64_t checksum = bit::fnv1a_hash(data, size);

    if (!writeBytes(valueStream, ExternalCacheMagic.data(), ExternalCacheMagic.size())
     || !write(valueStream, ExternalCacheFormatVersion)
     || !writeString(valueStream, versionString)
     || !write(valueStream, uint32_t(size))
     || !write(valueStream, checksum)
     || !writeBytes(valueStream, data, size)
     || !writeShaderMetadata(valueStream, shader.getShaderMetadata())
     || !writeShaderLayout(valueStream, shader.getLayout()))
      return;

    cache.storeValue(
      keyStream.data.data(), keyStream.data.size(),
      valueStream.data.data(), valueStream.data.size());
  }


  Rc<DxvkShaderCache> DxvkShaderCache::getInstance() {
    std::unique_lock lock(s_instance.mutex);

    while (s_instance.instance) {
      auto useCount = s_instance.instance->m_useCount.load();

      while (useCount) {
        // Try to acquire reference from a non-zero ref count to
        // ensure the object doesn't get destroyed in the meantime
        if (s_instance.instance->m_useCount.compare_exchange_strong(useCount, useCount + 1u))
          return Rc<DxvkShaderCache>::unsafeCreate(s_instance.instance);
      }

      // If the ref count is zero, don't try to revive the object to avoid
      // weird data races. Instead, wait for the object to get torn down
      // and potentially recreated by another thread.
      // Can't compare the pointers directly since a new cache might get
      // the exact same pointer.
      s_instance.cond.wait(lock, [&, cVersion = s_instance.version] {
        return s_instance.version != cVersion;
      });
    }

    s_instance.instance = new DxvkShaderCache();
    s_instance.version += 1u;
    s_instance.cond.notify_one();
    return s_instance.instance;
  }


  void DxvkShaderCache::freeInstance() {
    std::lock_guard lock(s_instance.mutex);

    if (s_instance.instance == this) {
      s_instance.instance = nullptr;
      s_instance.version += 1u;
      s_instance.cond.notify_one();
    }

    // Keep lock, we want to ensure all files are unlocked before
    // any other thread can recreate the shader cache.
    delete this;
  }


  size_t DxvkShaderCache::LutKey::hash() const {
    DxvkHashState hash;
    hash.add(bit::fnv1a_hash(name.data(), name.size()));
    hash.add(createInfo.hash());
    return hash;
  }


  bool DxvkShaderCache::LutKey::eq(const LutKey& k) const {
    return name == k.name && createInfo.eq(k.createInfo);
  }

}
