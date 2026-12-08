#include "dxvk_instance.h"
#include "dxvk_openvr.h"

#include "../../../shared/ez2vr_bridge.h"
#include <algorithm>
#include <cstring>
#include <psapi.h>
#include <sstream>

namespace dxvk {

  using VR_InitInternalProc = intptr_t (__cdecl *)(EVRInitError*, EVRApplicationType);
  using VR_ShutdownInternalProc = void (__cdecl *)();
  using VR_GetGenericInterfaceProc = intptr_t (__cdecl *)(const char*, EVRInitError*);
  using VR_IsHmdPresentProc = bool (__cdecl *)();
  using VR_GetInitErrorDescriptionProc = const char* (__cdecl *)(EVRInitError);

  struct VrFunctions {
    VR_InitInternalProc initInternal = nullptr;
    VR_ShutdownInternalProc shutdownInternal = nullptr;
    VR_GetGenericInterfaceProc getGenericInterface = nullptr;
    VR_IsHmdPresentProc isHmdPresent = nullptr;
    VR_GetInitErrorDescriptionProc getInitErrorDescription = nullptr;
  };

  static VrFunctions g_vrFunctions;
  VrInstance VrInstance::s_instance;


  VrInstance::VrInstance()
  : m_no_vr(env::getEnvVar("EZ2_VR") != "1") {
    if (m_no_vr)
      Logger::info("OpenVR: disabled; set EZ2_VR=1 to enable the bridge");
  }


  VrInstance::~VrInstance() {
    shutdown();
  }


  std::string_view VrInstance::getName() {
    return "OpenVR";
  }


  DxvkExtensionList VrInstance::getInstanceExtensions() {
    std::lock_guard<dxvk::mutex> lock(m_mutex);
    return m_insExtensions;
  }


  DxvkExtensionList VrInstance::getDeviceExtensions(uint32_t adapterId) {
    std::lock_guard<dxvk::mutex> lock(m_mutex);

    if (adapterId < m_devExtensions.size())
      return m_devExtensions[adapterId];

    return DxvkExtensionList();
  }


  void VrInstance::initInstanceExtensions() {
    std::lock_guard<dxvk::mutex> lock(m_mutex);

    if (m_no_vr || m_initializedInsExt)
      return;

    if (!initializeOpenVR())
      return;

    m_insExtensions = queryInstanceExtensions();
    m_initializedInsExt = true;
  }


  void VrInstance::initDeviceExtensions(const DxvkInstance* instance) {
    std::lock_guard<dxvk::mutex> lock(m_mutex);

    if (m_no_vr || !m_initializedInsExt || m_initializedDevExt)
      return;

    for (uint32_t i = 0; instance->enumAdapters(i) != nullptr; i++)
      m_devExtensions.push_back(queryDeviceExtensions(instance->enumAdapters(i)));

    m_initializedDevExt = true;
    m_active = true;
    Logger::info("OpenVR: Vulkan instance and device extensions initialized");
  }


  bool VrInstance::initializeOpenVR() {
    if (!m_compositor) {
      m_ovrApi = loadLibrary();

      if (!m_ovrApi) {
        m_lastError = "Could not load openvr_api.dll";
        Logger::warn(str::format("OpenVR: ", m_lastError));
        return false;
      }

      g_vrFunctions.initInternal = reinterpret_cast<VR_InitInternalProc>(getSym("VR_InitInternal"));
      g_vrFunctions.shutdownInternal = reinterpret_cast<VR_ShutdownInternalProc>(getSym("VR_ShutdownInternal"));
      g_vrFunctions.getGenericInterface = reinterpret_cast<VR_GetGenericInterfaceProc>(getSym("VR_GetGenericInterface"));
      g_vrFunctions.isHmdPresent = reinterpret_cast<VR_IsHmdPresentProc>(getSym("VR_IsHmdPresent"));
      g_vrFunctions.getInitErrorDescription = reinterpret_cast<VR_GetInitErrorDescriptionProc>(
        getSym("VR_GetVRInitErrorAsEnglishDescription"));

      if (!g_vrFunctions.initInternal || !g_vrFunctions.shutdownInternal
       || !g_vrFunctions.getGenericInterface || !g_vrFunctions.isHmdPresent) {
        m_lastError = "OpenVR entry points are missing";
        Logger::warn(str::format("OpenVR: ", m_lastError));
        shutdown();
        return false;
      }

      if (!g_vrFunctions.isHmdPresent()) {
        m_lastError = "No HMD is connected";
        Logger::info(str::format("OpenVR: ", m_lastError));
        shutdown();
        return false;
      }

      EVRInitError error = EVRInitError_VRInitError_None;
      g_vrFunctions.initInternal(&error, EVRApplicationType_VRApplication_Scene);
      if (error != EVRInitError_VRInitError_None) {
        const char* description = g_vrFunctions.getInitErrorDescription
          ? g_vrFunctions.getInitErrorDescription(error) : nullptr;
        m_lastError = description ? description : "VR_InitInternal failed";
        Logger::warn(str::format("OpenVR: ", m_lastError));
        shutdown();
        return false;
      }

      m_initializedOpenVr = true;
      EVRInitError systemError = EVRInitError_VRInitError_None;
      EVRInitError compositorError = EVRInitError_VRInitError_None;
      std::string systemVersion = std::string("FnTable:") + IVRSystem_Version;
      std::string compositorVersion = std::string("FnTable:") + IVRCompositor_Version;

      m_system = reinterpret_cast<VR_IVRSystem_FnTable*>(
        g_vrFunctions.getGenericInterface(systemVersion.c_str(), &systemError));
      m_compositor = reinterpret_cast<VR_IVRCompositor_FnTable*>(
        g_vrFunctions.getGenericInterface(compositorVersion.c_str(), &compositorError));

      if (systemError != EVRInitError_VRInitError_None || compositorError != EVRInitError_VRInitError_None
       || !m_system || !m_compositor) {
        m_lastError = "Could not acquire OpenVR system/compositor function tables";
        Logger::warn(str::format("OpenVR: ", m_lastError));
        shutdown();
        return false;
      }

      if (!m_system->IsTrackedDeviceConnected(k_unTrackedDeviceIndex_Hmd)) {
        m_lastError = "No HMD is connected";
        Logger::info(str::format("OpenVR: ", m_lastError));
        shutdown();
        return false;
      }

      m_compositor->SetTrackingSpace(ETrackingUniverseOrigin_TrackingUniverseStanding);
      Logger::info("OpenVR: tracking space set to Standing");

      uint32_t width = 0;
      uint32_t height = 0;
      m_system->GetRecommendedRenderTargetSize(&width, &height);
      if (width == 0 || height == 0) {
        m_lastError = "OpenVR returned an invalid recommended render target size";
        Logger::warn(str::format("OpenVR: ", m_lastError));
        shutdown();
        return false;
      }

      m_lastError.clear();
      Logger::info(str::format("OpenVR: initialized with recommended target ", width, "x", height));
    }

    return m_compositor != nullptr;
  }


  DxvkExtensionList VrInstance::queryInstanceExtensions() const {
    uint32_t length = m_compositor->GetVulkanInstanceExtensionsRequired(nullptr, 0);
    if (!length) {
      Logger::info("OpenVR: required Vulkan instance extensions: (none)");
      return DxvkExtensionList();
    }

    std::vector<char> extensionList(length + 1, '\0');
    m_compositor->GetVulkanInstanceExtensionsRequired(extensionList.data(), length);
    std::string extensions(extensionList.data());
    Logger::info(str::format("OpenVR: required Vulkan instance extensions: ", extensions));
    return parseExtensionList(extensions);
  }


  DxvkExtensionList VrInstance::queryDeviceExtensions(Rc<DxvkAdapter> adapter) const {
    uint32_t length = m_compositor->GetVulkanDeviceExtensionsRequired(adapter->handle(), nullptr, 0);
    if (!length) {
      Logger::info(str::format(
        "OpenVR: required Vulkan device extensions for adapter ", adapter->handle(), ": (none)"));
      return DxvkExtensionList();
    }

    std::vector<char> extensionList(length + 1, '\0');
    m_compositor->GetVulkanDeviceExtensionsRequired(adapter->handle(), extensionList.data(), length);
    std::string extensions(extensionList.data());
    Logger::info(str::format(
      "OpenVR: required Vulkan device extensions for adapter ", adapter->handle(), ": ", extensions));
    return parseExtensionList(extensions);
  }


  DxvkExtensionList VrInstance::parseExtensionList(const std::string& value) const {
    DxvkExtensionList result;
    std::istringstream stream(value);
    std::string extension;

    while (stream >> extension)
      result.push_back(vk::makeExtension(extension.c_str()));

    return result;
  }


  bool VrInstance::isActive() {
    std::lock_guard<dxvk::mutex> lock(m_mutex);
    return m_active;
  }


  bool VrInstance::autoSubmitBackbuffer() {
    std::lock_guard<dxvk::mutex> lock(m_mutex);
    return m_active && m_autoSubmitBackbuffer;
  }


  void VrInstance::setAutoSubmitBackbuffer(bool enabled) {
    std::lock_guard<dxvk::mutex> lock(m_mutex);
    m_autoSubmitBackbuffer = enabled;
  }


  bool VrInstance::waitGetPosesLocked() {
    if (!m_active || !m_compositor)
      return false;

    if (m_waitedForFrame)
      return m_waitError == EVRCompositorError_VRCompositorError_None;

    m_frameIndex++;
    m_waitedForFrame = true;
    m_waitError = m_compositor->WaitGetPoses(
      m_poses.data(), k_unMaxTrackedDeviceCount, nullptr, 0);
    if (m_waitError != EVRCompositorError_VRCompositorError_None) {
      m_lastError = str::format("WaitGetPoses failed: ", static_cast<int>(m_waitError));
      Logger::warn(str::format("OpenVR: ", m_lastError));
      return false;
    }

    {
      std::lock_guard<std::mutex> poseLock(m_poseMutex);
      const TrackedDevicePose_t& hmdPose = m_poses[k_unTrackedDeviceIndex_Hmd];
      if (hmdPose.bPoseIsValid) {
        m_cachedHmdPose = hmdPose.mDeviceToAbsoluteTracking;
        m_cachedHmdPoseValid = true;
      }
    }

    return true;
  }


  bool VrInstance::waitGetPoses() {
    std::lock_guard<dxvk::mutex> lock(m_mutex);

    if (m_waitedForFrame)
      return m_waitError == EVRCompositorError_VRCompositorError_None;

    if (!m_device) {
      if (!m_loggedDeferredPoseWait) {
        Logger::info("OpenVR: deferring initial WaitGetPoses until the DXVK graphics queue is available");
        m_loggedDeferredPoseWait = true;
      }
      return false;
    }

    VkQueue graphicsQueue = m_device->queues().graphics.queueHandle;
    if (graphicsQueue == VK_NULL_HANDLE) {
      m_lastError = "Graphics queue is unavailable before WaitGetPoses";
      Logger::err(str::format("OpenVR: ", m_lastError));
      return false;
    }

    m_device->lockSubmission();
    VkResult result = m_device->vkd()->vkQueueWaitIdle(graphicsQueue);
    bool success = false;
    if (result == VK_SUCCESS) {
      success = waitGetPosesLocked();
    } else {
      m_lastError = str::format("Graphics queue idle before WaitGetPoses failed: ", result);
      Logger::warn(str::format("OpenVR: ", m_lastError));
    }
    m_device->unlockSubmission();
    return success;
  }


  bool VrInstance::submitTexture(
    const Rc<DxvkDevice>& device,
    const Rc<DxvkImage>& leftImage,
    const Rc<DxvkImage>& rightImage,
    uint64_t imageRecreationCount) {
    if (!device || !leftImage || !rightImage)
      return false;

    std::lock_guard<dxvk::mutex> lock(m_mutex);
    if (!m_active || !m_compositor)
      return false;
    m_device = device;

    if (m_frameIndex && m_frameIndex % 300 == 0) {
      PROCESS_MEMORY_COUNTERS_EX memoryCounters = { };
      memoryCounters.cb = sizeof(memoryCounters);
      if (GetProcessMemoryInfo(GetCurrentProcess(),
          reinterpret_cast<PPROCESS_MEMORY_COUNTERS>(&memoryCounters),
          sizeof(memoryCounters))) {
        Logger::info(str::format(
          "OpenVR heartbeat: frame=", m_frameIndex,
          ", workingSetBytes=", memoryCounters.WorkingSetSize,
          ", privateBytes=", memoryCounters.PrivateUsage,
          ", vrImageRecreations=", imageRecreationCount));
      } else {
        Logger::warn(str::format(
          "OpenVR heartbeat: GetProcessMemoryInfo failed: ", GetLastError()));
      }
    }

    const DxvkDeviceQueueSet& queues = device->queues();
    const bool hasGraphicsQueue = queues.graphics.queueHandle != VK_NULL_HANDLE;
    const VkImageSubresourceRange imageSubresources = {
      VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    const bool validImages =
         leftImage->info().format == VK_FORMAT_R8G8B8A8_UNORM
      && rightImage->info().format == VK_FORMAT_R8G8B8A8_UNORM
      && leftImage->handle() != rightImage->handle()
      && leftImage->info().sampleCount == VK_SAMPLE_COUNT_1_BIT
      && rightImage->info().sampleCount == VK_SAMPLE_COUNT_1_BIT
      && leftImage->queryLayout(imageSubresources) == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
      && rightImage->queryLayout(imageSubresources) == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

    if (!validImages) {
      m_lastError = "OpenVR images must be single-sample R8G8B8A8_UNORM in TRANSFER_SRC_OPTIMAL";
      m_waitedForFrame = false;
      Logger::err(str::format("OpenVR: ", m_lastError));
      return false;
    }

    int leftCode = -1;
    int rightCode = -1;
    VkResult preSubmitQueueIdleResult = VK_SUCCESS;
    VkResult postSubmitQueueIdleResult = VK_SUCCESS;
    VkResult deviceIdleResult = VK_SUCCESS;
    if (m_waitedForFrame
     && m_waitError == EVRCompositorError_VRCompositorError_None
     && hasGraphicsQueue) {
      deviceIdleResult = device->waitForIdle();
      if (deviceIdleResult == VK_SUCCESS) {
        auto createTexture = [&] (const Rc<DxvkImage>& image, VRVulkanTextureData_t& data, Texture_t& texture) {
          VkImage imageHandle = image->handle();
          static_assert(sizeof(data.m_nImage) == sizeof(imageHandle), "Unexpected VkImage ABI");
          std::memcpy(&data.m_nImage, &imageHandle, sizeof(data.m_nImage));
          data.m_pDevice = reinterpret_cast<VkDevice_T*>(device->handle());
          data.m_pPhysicalDevice = reinterpret_cast<VkPhysicalDevice_T*>(device->adapter()->handle());
          data.m_pInstance = reinterpret_cast<VkInstance_T*>(device->instance()->handle());
          data.m_pQueue = reinterpret_cast<VkQueue_T*>(queues.graphics.queueHandle);
          data.m_nQueueFamilyIndex = queues.graphics.queueFamily;
          data.m_nWidth = image->info().extent.width;
          data.m_nHeight = image->info().extent.height;
          data.m_nFormat = static_cast<uint32_t>(image->info().format);
          data.m_nSampleCount = 1;
          texture.handle = &data;
          texture.eType = ETextureType_TextureType_Vulkan;
          texture.eColorSpace = EColorSpace_ColorSpace_Auto;
        };

        VRVulkanTextureData_t leftData = { };
        VRVulkanTextureData_t rightData = { };
        Texture_t leftTexture = { };
        Texture_t rightTexture = { };
        createTexture(leftImage, leftData, leftTexture);
        createTexture(rightImage, rightData, rightTexture);

        device->lockSubmission();
        preSubmitQueueIdleResult = device->vkd()->vkQueueWaitIdle(queues.graphics.queueHandle);
        if (preSubmitQueueIdleResult == VK_SUCCESS) {
          EVRCompositorError left = m_compositor->Submit(
            EVREye_Eye_Left, &leftTexture, nullptr, EVRSubmitFlags_Submit_Default);
          EVRCompositorError right = m_compositor->Submit(
            EVREye_Eye_Right, &rightTexture, nullptr, EVRSubmitFlags_Submit_Default);
          m_compositor->PostPresentHandoff();
          leftCode = static_cast<int>(left);
          rightCode = static_cast<int>(right);
          postSubmitQueueIdleResult = device->vkd()->vkQueueWaitIdle(queues.graphics.queueHandle);
        }
        device->unlockSubmission();
      }
    }

    const bool waitedForFrame = m_waitedForFrame;
    m_waitedForFrame = false;
    bool failed = !hasGraphicsQueue
               || !waitedForFrame
               || m_waitError != EVRCompositorError_VRCompositorError_None
               || deviceIdleResult != VK_SUCCESS
               || leftCode != static_cast<int>(EVRCompositorError_VRCompositorError_None)
               || rightCode != static_cast<int>(EVRCompositorError_VRCompositorError_None)
               || preSubmitQueueIdleResult != VK_SUCCESS
               || postSubmitQueueIdleResult != VK_SUCCESS;
    if (failed) {
      std::string diagnostic = str::format(
        "OpenVR frame ", m_frameIndex,
        ": posesWaited=", waitedForFrame,
        ", WaitGetPoses=", static_cast<int>(m_waitError),
        ", deviceWaitIdle=", static_cast<int>(deviceIdleResult),
        ", image(L)=", leftImage->handle(), " image(R)=", rightImage->handle(),
        ", format(L/R)=", static_cast<uint32_t>(leftImage->info().format), "/",
          static_cast<uint32_t>(rightImage->info().format),
        ", samples(L/R)=", static_cast<uint32_t>(leftImage->info().sampleCount), "/",
          static_cast<uint32_t>(rightImage->info().sampleCount),
        ", size=", leftImage->info().extent.width, "x", leftImage->info().extent.height,
        ", queueFamily=", queues.graphics.queueFamily,
        ", queue=", hasGraphicsQueue ? "available" : "unavailable",
        ", Submit(L)=", leftCode,
        ", Submit(R)=", rightCode,
        ", queueWaitIdle(before Submit)=",
          static_cast<int>(preSubmitQueueIdleResult),
        ", queueWaitIdle(after Submit)=",
          static_cast<int>(postSubmitQueueIdleResult));
      m_lastError = diagnostic;
      Logger::warn(str::format("OpenVR: ", diagnostic));
      return false;
    }

    if (m_frameIndex <= 5) {
      Logger::info(str::format(
        "OpenVR frame ", m_frameIndex,
        ": posesWaited=", waitedForFrame,
        ", WaitGetPoses=", static_cast<int>(m_waitError),
        ", deviceWaitIdle=", static_cast<int>(deviceIdleResult),
        ", image(L)=", leftImage->handle(), " image(R)=", rightImage->handle(),
        ", format(L/R)=", static_cast<uint32_t>(leftImage->info().format), "/",
          static_cast<uint32_t>(rightImage->info().format),
        ", samples(L/R)=", static_cast<uint32_t>(leftImage->info().sampleCount), "/",
          static_cast<uint32_t>(rightImage->info().sampleCount),
        ", size=", leftImage->info().extent.width, "x", leftImage->info().extent.height,
        ", queueFamily=", queues.graphics.queueFamily,
        ", queue=available",
        ", Submit(L)=", leftCode,
        ", Submit(R)=", rightCode,
        ", queueWaitIdle(before Submit)=",
          static_cast<int>(preSubmitQueueIdleResult),
        ", queueWaitIdle(after Submit)=",
          static_cast<int>(postSubmitQueueIdleResult)));
    }

    m_lastError.clear();
    return true;
  }


  void VrInstance::getRecommendedRenderTargetSize(uint32_t* width, uint32_t* height) {
    if (width)
      *width = 0;
    if (height)
      *height = 0;

    std::lock_guard<dxvk::mutex> lock(m_mutex);
    if (m_active && m_system && width && height)
      m_system->GetRecommendedRenderTargetSize(width, height);
  }


  int VrInstance::getProjectionRaw(int eye, float* left, float* right, float* top, float* bottom) {
    if ((eye != 0 && eye != 1) || !left || !right || !top || !bottom)
      return 0;

    std::lock_guard<dxvk::mutex> lock(m_mutex);
    if (!m_active || !m_system)
      return 0;

    m_system->GetProjectionRaw(eye == 0 ? EVREye_Eye_Left : EVREye_Eye_Right,
      left, right, top, bottom);
    return 1;
  }


  int VrInstance::getEyeToHeadTransform(int eye, float outMat3x4[12]) {
    if ((eye != 0 && eye != 1) || !outMat3x4)
      return 0;

    std::lock_guard<dxvk::mutex> lock(m_mutex);
    if (!m_active || !m_system)
      return 0;

    HmdMatrix34_t transform = m_system->GetEyeToHeadTransform(
      eye == 0 ? EVREye_Eye_Left : EVREye_Eye_Right);
    std::memcpy(outMat3x4, transform.m, sizeof(transform.m));
    return 1;
  }


  int VrInstance::getHmdPose(float outMat3x4[12], int* outPoseValid) {
    if (!outMat3x4 || !outPoseValid)
      return 0;

    std::lock_guard<std::mutex> poseLock(m_poseMutex);
    std::memcpy(outMat3x4, m_cachedHmdPose.m, sizeof(m_cachedHmdPose.m));
    *outPoseValid = m_cachedHmdPoseValid ? 1 : 0;
    return 1;
  }


  void VrInstance::getLastError(char* buffer, uint32_t bufferSize) {
    if (!buffer || !bufferSize)
      return;

    std::lock_guard<dxvk::mutex> lock(m_mutex);
    size_t copyLength = std::min<size_t>(m_lastError.size(), bufferSize - 1);
    std::memcpy(buffer, m_lastError.data(), copyLength);
    buffer[copyLength] = '\0';
  }


  int VrInstance::submitActiveRenderTarget(int eye) {
    if (eye != 0 && eye != 1)
      setLastError("Invalid eye index");
    else
      setLastError("SubmitActiveRT is reserved for Stage 2");
    return 0;
  }


  void VrInstance::setLastError(const char* message) {
    std::lock_guard<dxvk::mutex> lock(m_mutex);
    m_lastError = message ? message : "";
  }


  void VrInstance::shutdown() {
    {
      std::lock_guard<std::mutex> poseLock(m_poseMutex);
      m_cachedHmdPoseValid = false;
    }

    if (m_initializedOpenVr && g_vrFunctions.shutdownInternal)
      g_vrFunctions.shutdownInternal();

    if (m_loadedOvrApi && m_ovrApi)
      FreeLibrary(m_ovrApi);

    m_device = nullptr;
    m_system = nullptr;
    m_compositor = nullptr;
    m_ovrApi = nullptr;
    m_loadedOvrApi = false;
    m_initializedOpenVr = false;
    m_active = false;
  }


  HMODULE VrInstance::loadLibrary() {
    HMODULE handle = nullptr;
    if (!GetModuleHandleExA(0, "openvr_api.dll", &handle))
      handle = LoadLibraryA("openvr_api.dll");

    if (!handle) {
      HMODULE dxvkModule = GetModuleHandleA("d3d9.dll");
      char modulePath[MAX_PATH] = { };
      DWORD pathLength = dxvkModule
        ? GetModuleFileNameA(dxvkModule, modulePath, MAX_PATH)
        : 0;

      if (pathLength && pathLength < MAX_PATH) {
        char* separator = std::strrchr(modulePath, '\\');
        if (separator) {
          separator[1] = '\0';
          std::string adjacentPath = std::string(modulePath) + "openvr_api.dll";
          handle = LoadLibraryA(adjacentPath.c_str());
        }
      }
    }

    m_loadedOvrApi = handle != nullptr;
    return handle;
  }


  void* VrInstance::getSym(const char* name) {
    return m_ovrApi ? reinterpret_cast<void*>(GetProcAddress(m_ovrApi, name)) : nullptr;
  }


  extern "C" uint32_t __cdecl EZ2VR_GetBridgeVersion(void) {
    return EZ2VR_BRIDGE_VERSION;
  }


  extern "C" int __cdecl EZ2VR_IsActive(void) {
    return VrInstance::s_instance.isActive() ? 1 : 0;
  }


  extern "C" void __cdecl EZ2VR_GetRecommendedRenderTargetSize(uint32_t* width, uint32_t* height) {
    VrInstance::s_instance.getRecommendedRenderTargetSize(width, height);
  }


  extern "C" int __cdecl EZ2VR_GetProjectionRaw(
      int eye, float* left, float* right, float* top, float* bottom) {
    return VrInstance::s_instance.getProjectionRaw(eye, left, right, top, bottom);
  }


  extern "C" int __cdecl EZ2VR_GetEyeToHeadTransform(int eye, float outMat3x4[12]) {
    return VrInstance::s_instance.getEyeToHeadTransform(eye, outMat3x4);
  }


  extern "C" int __cdecl EZ2VR_GetHmdPose(float outMat3x4[12], int* outPoseValid) {
    return VrInstance::s_instance.getHmdPose(outMat3x4, outPoseValid);
  }


  extern "C" void __cdecl EZ2VR_SetAutoSubmitBackbuffer(int enabled) {
    VrInstance::s_instance.setAutoSubmitBackbuffer(enabled != 0);
  }


  extern "C" int __cdecl EZ2VR_WaitGetPoses(void) {
    return VrInstance::s_instance.waitGetPoses() ? 1 : 0;
  }


  extern "C" int __cdecl EZ2VR_SubmitActiveRT(int eye) {
    return VrInstance::s_instance.submitActiveRenderTarget(eye);
  }


  extern "C" void __cdecl EZ2VR_GetLastError(char* buffer, uint32_t bufferSize) {
    VrInstance::s_instance.getLastError(buffer, bufferSize);
  }

}
