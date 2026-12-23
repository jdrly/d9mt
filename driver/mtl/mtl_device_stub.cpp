#include <cstdlib>
#include <cstring>

#include "mtl_device.h"

#include "../wsi/wsi_platform.h"
#include "mtl_context.h"
#include "mtl_state_cache.h"

#include "../util/log/log.h"
#include "../util/util_env.h"
#include "../util/config/config.h"

namespace dxvk {

  // Field by field, not over the bytes: the padding after compareEnable is not initialized
  // by whoever fills the key, so equal keys could hash and compare different.
  static uint32_t floatBits(float f) {
    uint32_t u;
    std::memcpy(&u, &f, sizeof(u));
    return u;
  }

  size_t MtlSamplerKey::hash() const {
    const uint32_t words[] = {
      uint32_t(magFilter), uint32_t(minFilter), uint32_t(mipMode),
      uint32_t(addressU), uint32_t(addressV), uint32_t(addressW), maxAnisotropy,
      floatBits(mipLodBias), floatBits(minLod), floatBits(maxLod),
      uint32_t(compareOp), uint32_t(compareEnable), uint32_t(borderColor) };
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t w : words)
      h = (h ^ w) * 0x100000001b3ull;
    return size_t(h ^ (h >> 32));
  }

  bool MtlSamplerKey::eq(const MtlSamplerKey& other) const {
    return magFilter == other.magFilter && minFilter == other.minFilter && mipMode == other.mipMode
        && addressU == other.addressU && addressV == other.addressV && addressW == other.addressW
        && maxAnisotropy == other.maxAnisotropy
        && floatBits(mipLodBias) == floatBits(other.mipLodBias)
        && floatBits(minLod) == floatBits(other.minLod) && floatBits(maxLod) == floatBits(other.maxLod)
        && compareOp == other.compareOp && compareEnable == other.compareEnable
        && borderColor == other.borderColor;
  }

  const char* memCategoryName(MtlMemCategory c) {
    static const char* const names[] = {
      "other", "texManaged", "texDefault", "texSysmem", "texDynamic", "texRT", "texDS",
      "texMapManaged", "texMap", "vbibGpu", "vbibStaging", "vbibDirect",
      "constBuf", "staging", "up" };
    static_assert(sizeof(names) / sizeof(names[0]) == size_t(MtlMemCategory::Count));
    return uint32_t(c) < uint32_t(MtlMemCategory::Count) ? names[uint32_t(c)] : "?";
  }

  MtlDevice::MtlDevice() {
    static const auto config = overlay::parse(std::getenv("D9MT_OVERLAY"), std::getenv("D9MT_OVERLAY_POS"),
      std::getenv("D9MT_OVERLAY_OFFSET"), std::getenv("D9MT_OVERLAY_SCALE"),
      [](const char* warning) { Logger::warn(warning); });
    m_overlay = config;
  }
  MtlDevice::~MtlDevice() { }

  void MtlDevice::setStateCache(const Rc<MtlStateCache>& cache) {
    m_stateCache = cache;
    m_stateCachePtr.store(cache.ptr(), std::memory_order_release);
  }

  Rc<MtlBuffer> MtlDevice::createBuffer(const MtlBufferCreateInfo& info) {
    Logger::warn("MtlDevice::createBuffer: stub");
    return nullptr;
  }

  Rc<MtlTexture> MtlDevice::createImage(const MtlImageCreateInfo& info) {
    Logger::warn("MtlDevice::createImage: stub");
    return nullptr;
  }

  Rc<MtlTextureView> MtlDevice::createImageView(
    const Rc<MtlTexture>& image, const MtlImageViewKey& key) {
    Logger::warn("MtlDevice::createImageView: stub");
    return nullptr;
  }

  Rc<MtlSamplerState> MtlDevice::createSampler(const MtlSamplerKey& key) {
    Logger::warn("MtlDevice::createSampler: stub");
    return nullptr;
  }

  Rc<MtlShaderFunction> MtlDevice::createShaderFunction(
    MtlShaderStage stage, const void* metallib, size_t size, const void* fallback, size_t fallbackSize) {
    Logger::warn("MtlDevice::createShaderFunction: stub");
    return nullptr;
  }

  void MtlDevice::submitCompile(const Rc<MtlCompileTask>& task, bool urgent) { }

  size_t MtlDevice::pendingCompiles() {
    return 0u;
  }

  Rc<MtlContext> MtlDevice::createContext() {
    Logger::warn("MtlDevice::createContext: stub");
    return nullptr;
  }

  uint64_t MtlDevice::getCompletedSerial() {
    return 0u;
  }

  bool MtlDevice::isSerialComplete(uint64_t serial) {
    return serial <= getCompletedSerial();
  }

  uint64_t MtlDevice::getNextSerial() {
    return 1u;
  }

  void MtlDevice::waitForIdle() {
    Logger::warn("MtlDevice::waitForIdle: stub");
  }

  bool MtlDevice::supportsFormat(MtlFormat format, MtlUsage usage) const {
    return format != MtlFormat::Invalid;
  }

  const MtlDeviceInfo& MtlDevice::deviceInfo() const {
    return m_info;
  }

  Rc<MtlAllocation> MtlDevice::renameBuffer(MtlBuffer* buffer) {
    Logger::warn("MtlDevice::renameBuffer: stub");
    return nullptr;
  }

  MtlStageMask MtlDevice::getShaderStages() const {
    return MtlStageVertex | MtlStageFragment;
  }

  void MtlDevice::waitForResource(const MtlResource& resource) {
    (void) resource;
    Logger::warn("MtlDevice::waitForResource: stub");
  }

  Rc<MtlStagingBuffer> MtlDevice::createStagingBuffer(MtlDeviceSize size) {
    MtlBufferCreateInfo info = { };
    info.size = size;
    info.usage = MtlUsage::Staging;
    info.cpuAccess = MtlCpuAccess::Write;
    info.category = MtlMemCategory::Staging;
    Rc<MtlBuffer> buffer = createBuffer(info);
    return buffer != nullptr ? new MtlStagingBuffer(std::move(buffer), size) : nullptr;
  }

  MtlStagingBufferStats MtlDevice::getStagingMemoryStatistics() {
    return MtlStagingBufferStats();
  }

  MtlGpuQueryStatus MtlQuery::getData(MtlQueryData& out) {
    out = MtlQueryData{};
    return MtlGpuQueryStatus::Available;
  }

  MtlGpuEventStatus MtlEvent::test() {
    return MtlGpuEventStatus::Signaled;
  }

  Rc<MtlQuery> MtlDevice::createGpuQuery(MtlQueryType type) {
    Rc<MtlQuery> q = new MtlQuery();
    q->type = type;
    return q;
  }

  Rc<MtlEvent> MtlDevice::createGpuEvent() {
    return new MtlEvent();
  }

  uint64_t MtlDevice::getTimestampFrequency() const {
    return 1000000000ull;
  }

  uint64_t MtlDevice::allocatedBytes() {
    return 0u;
  }

  const MtlDeviceInfo& MtlAdapter::deviceInfo() const {
    return m_info;
  }

  bool MtlAdapter::supportsFormat(MtlFormat format, MtlUsage usage) const {
    return format != MtlFormat::Invalid;
  }

  Rc<MtlDevice> MtlAdapter::createDevice() {
    extern Rc<MtlDevice> backendCreateDevice(const MtlMemoryProfile& profile, const AppProfile& app);
    Rc<MtlDevice> device = backendCreateDevice(m_memProfile, m_appProfile);
    if (device == nullptr) {
      Logger::err("MtlAdapter::createDevice: backend device unavailable");
      return new MtlDevice();
    }
    return device;
  }

  MtlInstance::MtlInstance() {
    wsi::init();

    // GetModuleFileNameW(NULL), read here, in Direct3DCreate9, not at DLL load (d3d9.dll's
    // DllMain only sets Metal's shader cache path). The built-in config and the app profile both
    // match on it.
    const std::string exePath = env::getExePath();

    m_config.merge(Config::getUserConfig());
    m_config.merge(Config::getAppConfig(exePath));
    m_config.logOptions();

    const std::string profileEnv = env::getEnvVar("D9MT_APP_PROFILE");
    AppProfileOverride how = AppProfileOverride::Unset;
    m_appProfile = resolveAppProfile(exePath, profileEnv, how);
    if (how == AppProfileOverride::Unknown)
      Logger::warn("d9mt: D9MT_APP_PROFILE names no app profile (generic, swtor or swg), ignored");
    Logger::info(appProfileLogLine(m_appProfile, exePath, how));
    const AppProfileOverride staticHow = applyAppProfileSwitch(
      env::getEnvVar("D9MT_STATIC_BUFFERS_DIRECT"), m_appProfile.staticBuffersDirect);
    if (staticHow == AppProfileOverride::Unknown)
      Logger::warn("d9mt: D9MT_STATIC_BUFFERS_DIRECT is neither 0 nor 1, ignored");
    const AppProfileOverride inpassHow = applyAppProfileSwitch(
      env::getEnvVar("D9MT_INPASS_CLEAR"), m_appProfile.inpassClear);
    if (inpassHow == AppProfileOverride::Unknown)
      Logger::warn("d9mt: D9MT_INPASS_CLEAR is neither 0 nor 1, ignored");
    const AppProfileOverride visitHow = applyAppProfileSwitch(
      env::getEnvVar("D9MT_KEEP_PASS_OVER_CLEAR_VISIT"), m_appProfile.keepPassOverClearVisit);
    if (visitHow == AppProfileOverride::Unknown)
      Logger::warn("d9mt: D9MT_KEEP_PASS_OVER_CLEAR_VISIT is neither 0 nor 1, ignored");
    const AppProfileOverride psHow = applyAppProfileLegacySwitch(
      env::getEnvVar("D9MT_PS_PREFETCH"), m_appProfile.psPrefetch);
    if (psHow == AppProfileOverride::Legacy)
      Logger::warn("d9mt: D9MT_PS_PREFETCH is neither 0 nor 1, read as 1 (as before)");
    const AppProfileOverride psIrHow = applyAppProfileSwitch(
      env::getEnvVar("D9MT_PS_IR_PREFETCH"), m_appProfile.psIrPrefetch);
    if (psIrHow == AppProfileOverride::Unknown)
      Logger::warn("d9mt: D9MT_PS_IR_PREFETCH is neither 0 nor 1, ignored");
    const AppProfileOverride flushCapHow = applyAppProfileLegacySwitch(
      env::getEnvVar("D9MT_FLUSH_CAP"), m_appProfile.flushCap, false);
    if (flushCapHow == AppProfileOverride::Legacy)
      Logger::warn("d9mt: D9MT_FLUSH_CAP is neither 0 nor 1, read as 0 (as before)");
    const AppProfileOverride discardDsHow = applyAppProfileSwitch(
      env::getEnvVar("D9MT_DISCARD_DEPTH_AT_PRESENT"), m_appProfile.discardDepthAtPresent);
    if (discardDsHow == AppProfileOverride::Unknown)
      Logger::warn("d9mt: D9MT_DISCARD_DEPTH_AT_PRESENT is neither 0 nor 1, ignored");
    const AppProfileOverride dropDsHow = applyAppProfileSwitch(
      env::getEnvVar("D9MT_DROP_UNUSED_DEPTH_ATTACHMENT"), m_appProfile.dropUnusedDepthAttachment);
    if (dropDsHow == AppProfileOverride::Unknown)
      Logger::warn("d9mt: D9MT_DROP_UNUSED_DEPTH_ATTACHMENT is neither 0 nor 1, ignored");
    const AppProfileOverride align16How = applyAppProfileSwitch(
      env::getEnvVar("D9MT_CONST_UPLOAD_ALIGN16"), m_appProfile.constUploadAlign16);
    if (align16How == AppProfileOverride::Unknown)
      Logger::warn("d9mt: D9MT_CONST_UPLOAD_ALIGN16 is neither 0 nor 1, ignored");
    const AppProfileOverride reorderShadowHow = applyAppProfileSwitch(
      env::getEnvVar("D9MT_REORDER_SHADOW_VISITS"), m_appProfile.reorderShadowVisits);
    if (reorderShadowHow == AppProfileOverride::Unknown)
      Logger::warn("d9mt: D9MT_REORDER_SHADOW_VISITS is neither 0 nor 1, ignored");
    const AppProfileOverride clearCarryHow = applyAppProfileSwitch(
      env::getEnvVar("D9MT_CLEAR_VISIT_CARRY"), m_appProfile.clearVisitCarry);
    if (clearCarryHow == AppProfileOverride::Unknown)
      Logger::warn("d9mt: D9MT_CLEAR_VISIT_CARRY is neither 0 nor 1, ignored");
    if (applyPresentFoldResolve(m_appProfile, env::getEnvVar("D9MT_PRESENT_FOLD_RESOLVE")) == AppProfileOverride::Unknown)
      Logger::warn("d9mt: D9MT_PRESENT_FOLD_RESOLVE is neither 0 nor 1, ignored");
    if (m_appProfile.presentFoldResolve)
      Logger::info("d9mt: presentFoldResolve on (D9MT_PRESENT_FOLD_RESOLVE)");
    if (applyLowSpin(m_appProfile, env::getEnvVar("D9MT_LOW_SPIN")) == AppProfileOverride::Unknown)
      Logger::warn("d9mt: D9MT_LOW_SPIN is neither 0 nor 1, ignored");
    if (m_appProfile.lowSpin)
      Logger::info("d9mt: lowSpin on (D9MT_LOW_SPIN)");
    const auto lead = applyFrameLead(m_appProfile, std::getenv("D9MT_LIMIT_FRAME_LEAD"));
    if (lead == AppProfileOverride::Unknown)
      Logger::warn("d9mt: invalid D9MT_LIMIT_FRAME_LEAD ignored (expected 0, 1, 2 or 3)");
    if (lead == AppProfileOverride::Used)
      Logger::info("d9mt: limitFrameLead " + std::to_string(m_appProfile.limitFrameLead) + " (D9MT_LIMIT_FRAME_LEAD)");
    const auto promotion = applyPromotion(m_appProfile, std::getenv("D9MT_PROMOTION"));
    if (promotion == AppProfileOverride::Unknown)
      Logger::warn("d9mt: D9MT_PROMOTION is neither 0 nor 1, ignored");
    const auto deadline = applyStrictSwitch(std::getenv("D9MT_PRESENT_DEADLINE"), m_appProfile.presentDeadline);
    if (deadline == AppProfileOverride::Unknown)
      Logger::warn("d9mt: D9MT_PRESENT_DEADLINE is neither 0 nor 1, ignored");
    const auto drawRange = applyStrictSwitch(std::getenv("D9MT_DRAW_VB_RANGE"), m_appProfile.drawVbRange);
    if (drawRange == AppProfileOverride::Unknown)
      Logger::warn("d9mt: D9MT_DRAW_VB_RANGE is neither 0 nor 1, ignored");
    const auto csConstants = applyStrictSwitch(std::getenv("D9MT_CS_CONSTANTS"), m_appProfile.csConstants);
    if (csConstants == AppProfileOverride::Unknown)
      Logger::warn("d9mt: D9MT_CS_CONSTANTS is neither 0 nor 1, ignored");
    const auto retryAppend = applyStrictSwitch(std::getenv("D9MT_CS_RETRY_APPEND"), m_appProfile.csRetryAppend);
    if (retryAppend == AppProfileOverride::Unknown)
      Logger::warn("d9mt: D9MT_CS_RETRY_APPEND is neither 0 nor 1, ignored");
    const auto queueWake = applyStrictSwitch(std::getenv("D9MT_CS_QUEUE_WAKE"), m_appProfile.csQueueWake);
    if (queueWake == AppProfileOverride::Unknown)
      Logger::warn("d9mt: D9MT_CS_QUEUE_WAKE is neither 0 nor 1, ignored");
    const auto abMask = applyStrictSwitch(std::getenv("D9MT_AB_USED_MASK"), m_appProfile.abUsedMask);
    if (abMask == AppProfileOverride::Unknown)
      Logger::warn("d9mt: D9MT_AB_USED_MASK is neither 0 nor 1, ignored");
    const auto abEqual = applyStrictSwitch(std::getenv("D9MT_AB_SKIP_EQUAL"), m_appProfile.abSkipEqual);
    if (abEqual == AppProfileOverride::Unknown)
      Logger::warn("d9mt: D9MT_AB_SKIP_EQUAL is neither 0 nor 1, ignored");
    const auto bulkNull = applyStrictSwitch(std::getenv("D9MT_BULK_NULL_TABLE"), m_appProfile.bulkNullTable);
    if (bulkNull == AppProfileOverride::Unknown)
      Logger::warn("d9mt: D9MT_BULK_NULL_TABLE is neither 0 nor 1, ignored");
    const auto releaseArray = applyStrictSwitch(std::getenv("D9MT_RELEASE_ARRAY"), m_appProfile.releaseArray);
    if (releaseArray == AppProfileOverride::Unknown)
      Logger::warn("d9mt: D9MT_RELEASE_ARRAY is neither 0 nor 1, ignored");
    Logger::info(appProfileFieldsLine(m_appProfile, staticHow, inpassHow, visitHow, psHow, psIrHow, flushCapHow,
      discardDsHow, dropDsHow, align16How, reorderShadowHow, clearCarryHow)
      + ", promotion " + (m_appProfile.promotion ? "on" : "off")
      + (promotion == AppProfileOverride::Used ? " (D9MT_PROMOTION)" : "")
      + ", presentDeadline " + (m_appProfile.presentDeadline ? "on" : "off")
      + (deadline == AppProfileOverride::Used ? " (D9MT_PRESENT_DEADLINE)" : "")
      + ", drawVbRange " + (m_appProfile.drawVbRange ? "on" : "off")
      + (drawRange == AppProfileOverride::Used ? " (D9MT_DRAW_VB_RANGE)" : "")
      + ", csConstants " + (m_appProfile.csConstants ? "on" : "off")
      + (csConstants == AppProfileOverride::Used ? " (D9MT_CS_CONSTANTS)" : "")
      + ", csRetryAppend " + (m_appProfile.csRetryAppend ? "on" : "off")
      + (retryAppend == AppProfileOverride::Used ? " (D9MT_CS_RETRY_APPEND)" : "")
      + ", csQueueWake " + (m_appProfile.csQueueWake ? "on" : "off")
      + (queueWake == AppProfileOverride::Used ? " (D9MT_CS_QUEUE_WAKE)" : "")
      + ", abUsedMask " + (m_appProfile.abUsedMask ? "on" : "off")
      + (abMask == AppProfileOverride::Used ? " (D9MT_AB_USED_MASK)" : "")
      + ", abSkipEqual " + (m_appProfile.abSkipEqual ? "on" : "off")
      + (abEqual == AppProfileOverride::Used ? " (D9MT_AB_SKIP_EQUAL)" : "")
      + ", bulkNullTable " + (m_appProfile.bulkNullTable ? "on" : "off")
      + (bulkNull == AppProfileOverride::Used ? " (D9MT_BULK_NULL_TABLE)" : "")
      + ", releaseArray " + (m_appProfile.releaseArray ? "on" : "off")
      + (releaseArray == AppProfileOverride::Used ? " (D9MT_RELEASE_ARRAY)" : ""));

    // after the app profile: its staticBuffersDirect is one of the memory profile's inputs
    m_memProfile = resolveMemoryProfile(m_config, m_appProfile.staticBuffersDirect);
  }

  MtlInstance::~MtlInstance() {
    wsi::quit();
  }

  uint32_t MtlInstance::adapterCount() const {
    return 1u;
  }

  Rc<MtlAdapter> MtlInstance::enumAdapters(uint32_t index) {
    return index == 0u ? new MtlAdapter(m_memProfile, m_appProfile) : nullptr;
  }

}
