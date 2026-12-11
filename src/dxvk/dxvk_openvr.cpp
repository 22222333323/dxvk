#include "dxvk_instance.h"
#include "dxvk_openvr.h"

#include <algorithm>
#include <cmath>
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
  constexpr float MenuWidth = 2.0f;
  constexpr float MenuDistance = 2.0f;
  constexpr auto Standing = ETrackingUniverseOrigin_TrackingUniverseStanding;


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
    // Seed before any rendering/submission; no Vulkan queue is used at init.
    waitGetPosesLocked();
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

      m_compositor->SetTrackingSpace(Standing);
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
      initializeInput();
      initializeMenuOverlay();
      Logger::info(str::format("OpenVR: initialized VRApplication_Scene with recommended target ", width, "x", height));
    }

    return m_compositor != nullptr;
  }


  void VrInstance::initializeInput() {
    auto fail = [&] (const char* operation, int error) {
      if (!std::exchange(m_loggedInputInitError, true))
        Logger::warn(str::format("OpenVR Input: ", operation, " failed (", error,
          "), manifest: ", m_manifestPath, "; using legacy controller state"));
    };

    char modulePath[MAX_PATH] = { };
    HMODULE module = GetModuleHandleA("d3d9.dll");
    DWORD length = module ? GetModuleFileNameA(module, modulePath, MAX_PATH) : 0;
    char* separator = length && length < MAX_PATH ? std::strrchr(modulePath, '\\') : nullptr;
    if (!separator) {
      m_manifestPath = "<d3d9.dll directory>\\ez2vr_input\\actions.json";
      fail("resolving d3d9.dll path", int(GetLastError()));
      return;
    }

    m_manifestPath = std::string(modulePath, separator + 1) + "ez2vr_input\\actions.json";
    DWORD attributes = GetFileAttributesA(m_manifestPath.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY)) {
      fail("opening action manifest", attributes == INVALID_FILE_ATTRIBUTES
        ? int(GetLastError()) : ERROR_DIRECTORY);
      return;
    }

    EVRInitError initError = EVRInitError_VRInitError_None;
    std::string version = std::string("FnTable:") + IVRInput_Version;
    auto input = reinterpret_cast<VR_IVRInput_FnTable*>(
      g_vrFunctions.getGenericInterface(version.c_str(), &initError));
    if (!input || initError != EVRInitError_VRInitError_None) {
      fail(IVRInput_Version, int(initError));
      return;
    }

    auto error = input->SetActionManifestPath(m_manifestPath.data());
    if (error != EVRInputError_VRInputError_None) {
      fail("SetActionManifestPath", int(error));
      return;
    }

    char actionSet[] = "/actions/gameplay";
    error = input->GetActionSetHandle(actionSet, &m_actionSet);
    if (error != EVRInputError_VRInputError_None) {
      fail("GetActionSetHandle", int(error));
      return;
    }

    constexpr std::array<const char*, ActionCount> names = {
      "move", "turn", "fire", "lefttrigger", "altfire", "use", "reload", "jump", "crouch",
      "sprint", "flashlight", "menu", "weaponnext", "kick"
    };
    for (size_t i = 0; i < names.size(); i++) {
      std::string action = str::format("/actions/gameplay/in/", names[i]);
      error = input->GetActionHandle(action.data(), &m_actions[i]);
      if (error != EVRInputError_VRInputError_None) {
        fail(action.c_str(), int(error));
        return;
      }
    }

    m_input = input;
    Logger::info(str::format("OpenVR Input: registered ", m_manifestPath));
  }


  bool VrInstance::readActionInput(EZ2VR_InputState& state) {
    if (!m_input)
      return false;

    auto check = [&] (EVRInputError error, const char* operation) {
      if (error == EVRInputError_VRInputError_None)
        return true;
      if (!std::exchange(m_loggedInputReadError, true))
        Logger::warn(str::format("OpenVR Input: ", operation, " failed (", int(error),
          "), manifest: ", m_manifestPath, "; using legacy controller state"));
      return false;
    };

    VRActiveActionSet_t actionSet = { };
    actionSet.ulActionSet = m_actionSet;
    if (!check(m_input->UpdateActionState(&actionSet, sizeof(actionSet), 1), "UpdateActionState"))
      return false;

    auto analog = [&] (InputAction action, float& x, float* y) {
      InputAnalogActionData_t data = { };
      auto error = m_input->GetAnalogActionData(
        m_actions[action], &data, sizeof(data), k_ulInvalidInputValueHandle);
      if (error == EVRInputError_VRInputError_NoData)
        return true;
      if (!check(error, "GetAnalogActionData"))
        return false;
      if (data.bActive) {
        state.inputActive = 1;
        x = data.x;
        if (y)
          *y = data.y;
      }
      return true;
    };

    if (!analog(Move, state.moveX, &state.moveY) || !analog(Turn, state.turnX, &state.turnY)
     || !analog(Fire, state.rightTrigger, nullptr) || !analog(LeftTrigger, state.leftTrigger, nullptr))
      return false;

    constexpr std::array<uint32_t, ActionCount - AltFire> bits = {
      EZ2VR_ALT_FIRE, EZ2VR_USE, EZ2VR_RELOAD, EZ2VR_JUMP, EZ2VR_CROUCH,
      EZ2VR_SPRINT, EZ2VR_FLASHLIGHT, EZ2VR_MENU, EZ2VR_WEAPON_NEXT, EZ2VR_KICK_RESERVE
    };
    for (size_t i = 0; i < bits.size(); i++) {
      InputDigitalActionData_t data = { };
      auto error = m_input->GetDigitalActionData(
        m_actions[AltFire + i], &data, sizeof(data), k_ulInvalidInputValueHandle);
      if (error == EVRInputError_VRInputError_NoData)
        continue;
      if (!check(error, "GetDigitalActionData"))
        return false;
      if (data.bActive) {
        state.inputActive = 1;
        if (data.bState)
          state.buttons |= bits[i];
      }
    }

    if (!state.inputActive && !std::exchange(m_loggedInactiveActions, true))
      Logger::info(str::format("OpenVR Input: no active bindings for ", m_manifestPath,
        "; trying legacy controller state"));
    return state.inputActive != 0;
  }


  EZ2VR_InputState VrInstance::readLegacyInput(const std::array<TrackedDeviceIndex_t, 2>& devices) {
    EZ2VR_InputState state = { };
    for (size_t hand = 0; hand < devices.size(); hand++) {
      auto device = devices[hand];
      VRControllerState_t controller = { };
      if (device >= k_unMaxTrackedDeviceCount
       || !m_system->GetControllerState(device, &controller, sizeof(controller)))
        continue;
      state.inputActive = 1;

      int stick = -1;
      int trigger = -1;
      for (int axis = 0; axis < int(k_unControllerStateAxisCount); axis++) {
        auto property = ETrackedDeviceProperty(ETrackedDeviceProperty_Prop_Axis0Type_Int32 + axis);
        auto type = m_system->GetInt32TrackedDeviceProperty(device, property, nullptr);
        if (type == EVRControllerAxisType_k_eControllerAxis_Joystick
         || (stick < 0 && type == EVRControllerAxisType_k_eControllerAxis_TrackPad))
          stick = axis;
        if (trigger < 0 && type == EVRControllerAxisType_k_eControllerAxis_Trigger)
          trigger = axis;
      }

      auto pressed = [&] (int button) { return controller.ulButtonPressed & (uint64_t(1) << button); };
      auto set = [&] (int button, uint32_t bit) { if (pressed(button)) state.buttons |= bit; };
      VRControllerAxis_t axis = stick >= 0 ? controller.rAxis[stick] : VRControllerAxis_t { };
      float pull = trigger >= 0 ? controller.rAxis[trigger].x
        : pressed(EVRButtonId_k_EButton_SteamVR_Trigger) ? 1.0f : 0.0f;
      if (hand == 0) {
        state.moveX = axis.x;
        state.moveY = axis.y;
        state.leftTrigger = pull;
        if (stick >= 0)
          set(EVRButtonId_k_EButton_Axis0 + stick, EZ2VR_SPRINT);
        set(EVRButtonId_k_EButton_A, EZ2VR_FLASHLIGHT);
        set(EVRButtonId_k_EButton_Grip, EZ2VR_KICK_RESERVE);
        set(EVRButtonId_k_EButton_ApplicationMenu, EZ2VR_MENU);
      } else {
        state.turnX = axis.x;
        state.turnY = axis.y;
        state.rightTrigger = pull;
        set(EVRButtonId_k_EButton_A, EZ2VR_ALT_FIRE);
        set(EVRButtonId_k_EButton_Grip, EZ2VR_USE);
      }
    }
    return state;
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
      {
        std::lock_guard<std::mutex> poseLock(m_poseMutex);
        m_controllerPoses = { };
        m_inputState = { };
      }
      m_lastError = str::format("WaitGetPoses failed: ", static_cast<int>(m_waitError));
      Logger::warn(str::format("OpenVR: ", m_lastError));
      return false;
    }

    const std::array<TrackedDeviceIndex_t, 2> controllers = {
      m_system->GetTrackedDeviceIndexForControllerRole(ETrackedControllerRole_TrackedControllerRole_LeftHand),
      m_system->GetTrackedDeviceIndexForControllerRole(ETrackedControllerRole_TrackedControllerRole_RightHand)
    };
    EZ2VR_InputState input = { };
    const bool liveActions = readActionInput(input);
    if (!m_system->IsInputAvailable())
      input = { };
    else if (!liveActions)
      input = readLegacyInput(controllers);

    {
      std::lock_guard<std::mutex> poseLock(m_poseMutex);
      const TrackedDevicePose_t& hmdPose = m_poses[k_unTrackedDeviceIndex_Hmd];
      if (hmdPose.bPoseIsValid) {
        m_cachedHmdPose = hmdPose.mDeviceToAbsoluteTracking;
        m_cachedHmdPoseValid = true;
      }
      for (size_t hand = 0; hand < controllers.size(); hand++) {
        const auto device = controllers[hand];
        m_controllerPoses[hand] = device < m_poses.size() ? m_poses[device] : TrackedDevicePose_t { };
      }
      if (input.rightTrigger >= (m_inputState.buttons & EZ2VR_FIRE ? 0.45f : 0.55f))
        input.buttons |= EZ2VR_FIRE | EZ2VR_MENU_CLICK;
      if (!liveActions && input.leftTrigger >= (m_inputState.buttons & EZ2VR_WEAPON_NEXT ? 0.45f : 0.55f))
        input.buttons |= EZ2VR_WEAPON_NEXT;
      m_inputState = input;
    }

    return true;
  }


  bool VrInstance::waitGetPoses() {
    std::lock_guard<dxvk::mutex> lock(m_mutex);

    if (m_waitedForFrame && m_waitError == EVRCompositorError_VRCompositorError_None) {
      m_sourcePoseRead = true;
      return true;
    }
    m_waitedForFrame = false;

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
    m_sourcePoseRead = success;
    return success;
  }


  bool VrInstance::submitTexture(
    const Rc<DxvkDevice>& device,
    const Rc<DxvkImage>& leftImage,
    const Rc<DxvkImage>& rightImage,
    const Rc<DxvkImage>& menuImage,
    bool allowImplicitPoseWait,
    uint64_t imageRecreationCount,
    VrPresentDiagnostic& diagnostic) {
    std::lock_guard<dxvk::mutex> lock(m_mutex);
    if (m_waitedForFrame)
      diagnostic.waitCode = static_cast<int>(m_waitError);

    if (!m_active || !m_compositor || !device || !leftImage || !rightImage) {
      diagnostic.skipReason = !m_active ? "OpenVR bridge is inactive"
        : !m_compositor ? "OpenVR compositor is unavailable"
        : !device ? "DXVK device is unavailable"
        : "missing Vulkan eye image";
      m_lastError = diagnostic.skipReason;
      Logger::warn(str::format("OpenVR: ", m_lastError));
      return false;
    }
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
      diagnostic.skipReason = "eye images must be distinct single-sample R8G8B8A8_UNORM in TRANSFER_SRC_OPTIMAL";
      m_lastError = diagnostic.skipReason;
      Logger::err(str::format("OpenVR: ", m_lastError));
      return false;
    }

    VkResult preSubmitQueueIdleResult = VK_SUCCESS;
    VkResult postSubmitQueueIdleResult = VK_SUCCESS;
    VkResult deviceIdleResult = VK_SUCCESS;
    if (!hasGraphicsQueue) {
      diagnostic.skipReason = "Vulkan graphics queue is unavailable";
    } else if (!m_sourcePoseRead && !allowImplicitPoseWait) {
      diagnostic.skipReason = "missing Source WaitGetPoses ticket for stereo";
    } else {
      deviceIdleResult = device->waitForIdle();
      if (deviceIdleResult != VK_SUCCESS) {
        diagnostic.skipReason = "Vulkan device idle failed before submission";
      } else {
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
        if (preSubmitQueueIdleResult != VK_SUCCESS) {
          diagnostic.skipReason = "Vulkan graphics queue idle failed before submission";
        } else if (!m_waitedForFrame || m_waitError != EVRCompositorError_VRCompositorError_None) {
          // Recovery primes the next frame, never retags already-rendered pixels.
          diagnostic.skipReason = "no valid cached pose; priming next frame";
          m_waitedForFrame = false;
          m_sourcePoseRead = false;
          waitGetPosesLocked();
          diagnostic.nextWaitCode = static_cast<int>(m_waitError);
        } else {
          diagnostic.waitCode = static_cast<int>(m_waitError);
          diagnostic.leftCode = static_cast<int>(m_compositor->Submit(
            EVREye_Eye_Left, &leftTexture, nullptr, EVRSubmitFlags_Submit_Default));
          diagnostic.rightCode = static_cast<int>(m_compositor->Submit(
            EVREye_Eye_Right, &rightTexture, nullptr, EVRSubmitFlags_Submit_Default));
          m_compositor->PostPresentHandoff();
          if (m_menuMode != EZ2VR_MENU_HIDDEN) {
            if (!m_overlay || m_menuOverlay == k_ulOverlayHandleInvalid) {
              diagnostic.overlayStatus = "OpenVR menu overlay is unavailable";
            } else if (!menuImage) {
              if (!diagnostic.overlayStatus)
                diagnostic.overlayStatus = "no menu image";
            } else if (menuImage->queryLayout(imageSubresources) != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
              diagnostic.overlayStatus = "menu image is not in TRANSFER_SRC_OPTIMAL";
              Logger::warn(str::format("OpenVR Overlay: ", diagnostic.overlayStatus));
            } else {
              VRVulkanTextureData_t menuData = { };
              Texture_t menuTexture = { };
              createTexture(menuImage, menuData, menuTexture);
              submitMenuTexture(menuImage, menuTexture, diagnostic);
            }
          }
          postSubmitQueueIdleResult = device->vkd()->vkQueueWaitIdle(queues.graphics.queueHandle);
          // The submitted pixels belong to the cached pose above. Only now
          // advance prediction and actions for the next Source render frame.
          if (postSubmitQueueIdleResult == VK_SUCCESS) {
            m_waitedForFrame = false;
            m_sourcePoseRead = false;
            waitGetPosesLocked();
            diagnostic.nextWaitCode = static_cast<int>(m_waitError);
          }
        }
        device->unlockSubmission();
      }
    }

    const bool waitedForFrame = diagnostic.waitCode != -1;
    const bool failed = diagnostic.skipReason
      || diagnostic.leftCode != EVRCompositorError_VRCompositorError_None
      || diagnostic.rightCode != EVRCompositorError_VRCompositorError_None
      || postSubmitQueueIdleResult != VK_SUCCESS;
    if (failed || m_frameIndex <= 5) {
      std::string message = str::format(
        "OpenVR frame ", m_frameIndex,
        diagnostic.skipReason ? ": SKIPPED: " : "",
        diagnostic.skipReason ? diagnostic.skipReason : "",
        ": posesWaited=", waitedForFrame,
        ", WaitGetPoses=", diagnostic.waitCode,
        ", WaitGetPoses(next)=", diagnostic.nextWaitCode,
        ", deviceWaitIdle=", static_cast<int>(deviceIdleResult),
        ", image(L)=", leftImage->handle(), " image(R)=", rightImage->handle(),
        ", format(L/R)=", static_cast<uint32_t>(leftImage->info().format), "/",
          static_cast<uint32_t>(rightImage->info().format),
        ", samples(L/R)=", static_cast<uint32_t>(leftImage->info().sampleCount), "/",
          static_cast<uint32_t>(rightImage->info().sampleCount),
        ", size=", leftImage->info().extent.width, "x", leftImage->info().extent.height,
        ", queueFamily=", queues.graphics.queueFamily,
        ", queue=", hasGraphicsQueue ? "available" : "unavailable",
        ", Submit(L)=", diagnostic.leftCode,
        ", Submit(R)=", diagnostic.rightCode,
        ", queueWaitIdle(before Submit)=",
          static_cast<int>(preSubmitQueueIdleResult),
        ", queueWaitIdle(after Submit)=",
          static_cast<int>(postSubmitQueueIdleResult));
      if (failed) {
        m_lastError = message;
        Logger::warn(str::format("OpenVR: ", message));
        return false;
      }
      Logger::info(message);
    }

    if (diagnostic.nextWaitCode == EVRCompositorError_VRCompositorError_None)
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


  int VrInstance::getControllerPose(int hand, float outMat3x4[12], int* outPoseValid) {
    if (hand < 0 || hand > 1 || !outMat3x4 || !outPoseValid) {
      setLastError("Invalid controller pose query");
      return 0;
    }

    std::lock_guard<std::mutex> poseLock(m_poseMutex);
    const auto& pose = m_controllerPoses[hand];
    std::memcpy(outMat3x4, pose.mDeviceToAbsoluteTracking.m, sizeof(pose.mDeviceToAbsoluteTracking.m));
    *outPoseValid = pose.bPoseIsValid && pose.bDeviceIsConnected;
    return 1;
  }


  int VrInstance::getInputState(EZ2VR_InputState* outState) {
    if (!outState) {
      setLastError("Invalid input state destination");
      return 0;
    }

    std::lock_guard<std::mutex> poseLock(m_poseMutex);
    *outState = m_inputState;
    return 1;
  }


  bool VrInstance::checkOverlay(EVROverlayError error, const char* operation) {
    if (error == EVROverlayError_VROverlayError_None)
      return true;
    if (std::exchange(m_lastOverlayError, error) != error)
      Logger::warn(str::format("OpenVR Overlay: ", operation, " failed (", int(error), ")"));
    return false;
  }


  void VrInstance::initializeMenuOverlay() {
    EVRInitError error = EVRInitError_VRInitError_None;
    std::string version = std::string("FnTable:") + IVROverlay_Version;
    m_overlay = reinterpret_cast<VR_IVROverlay_FnTable*>(
      g_vrFunctions.getGenericInterface(version.c_str(), &error));
    if (!m_overlay || error != EVRInitError_VRInitError_None) {
      Logger::warn(str::format("OpenVR Overlay: ", version, " unavailable (", int(error), ")"));
      m_overlay = nullptr;
      return;
    }

    char key[] = "ez2vr.menu";
    char name[] = "EZ2 VR Menu";
    VROverlayHandle_t overlay = k_ulOverlayHandleInvalid;
    if (!checkOverlay(m_overlay->CreateOverlay(key, name, &overlay), "CreateOverlay"))
      return;
    m_menuOverlay = overlay;
    VRTextureBounds_t bounds = { 0.0f, 0.0f, 1.0f, 1.0f };
    if (!checkOverlay(m_overlay->SetOverlayWidthInMeters(m_menuOverlay, MenuWidth), "SetOverlayWidthInMeters")
     || !checkOverlay(m_overlay->SetOverlayTextureBounds(m_menuOverlay, &bounds), "SetOverlayTextureBounds")
     || !checkOverlay(m_overlay->SetOverlayFlag(m_menuOverlay,
          VROverlayFlags_IgnoreTextureAlpha, false), "SetOverlayFlag(IgnoreTextureAlpha)")) {
      checkOverlay(m_overlay->DestroyOverlay(m_menuOverlay), "DestroyOverlay");
      m_menuOverlay = k_ulOverlayHandleInvalid;
      return;
    }

    char pointerKey[] = "ez2vr.menu.pointer";
    char pointerName[] = "EZ2 VR Menu Pointer";
    VROverlayHandle_t pointer = k_ulOverlayHandleInvalid;
    if (!checkOverlay(m_overlay->CreateOverlay(pointerKey, pointerName, &pointer), "CreateOverlay(pointer)"))
      return;
    std::array<uint8_t, 16 * 16 * 4> pixels = { };
    for (int y = 0; y < 16; y++) {
      for (int x = 0; x < 16; x++) {
        const int radius = (2 * x - 15) * (2 * x - 15) + (2 * y - 15) * (2 * y - 15);
        auto* pixel = &pixels[4 * (y * 16 + x)];
        pixel[0] = radius < 100 ? 255 : 0;
        pixel[1] = radius < 100 ? 255 : 0;
        pixel[2] = radius < 100 ? 255 : 0;
        pixel[3] = radius <= 196 ? 255 : 0;
      }
    }
    if (checkOverlay(m_overlay->SetOverlayWidthInMeters(pointer, 0.018f), "SetOverlayWidthInMeters(pointer)")
     && checkOverlay(m_overlay->SetOverlaySortOrder(pointer, 1), "SetOverlaySortOrder(pointer)")
     && checkOverlay(m_overlay->SetOverlayRaw(pointer, pixels.data(), 16, 16, 4), "SetOverlayRaw(pointer)")) {
      m_pointerOverlay = pointer;
    } else {
      checkOverlay(m_overlay->DestroyOverlay(pointer), "DestroyOverlay(pointer)");
    }
  }


  EZ2VR_MenuMode VrInstance::takeMenuFrameMode(EZ2VR_MenuMode& menuBackbuffer) {
    std::lock_guard<dxvk::mutex> lock(m_mutex);
    menuBackbuffer = std::exchange(m_menuBackbuffer, EZ2VR_MENU_HIDDEN);
    return m_active && m_menuOverlay != k_ulOverlayHandleInvalid ? m_menuMode : EZ2VR_MENU_HIDDEN;
  }


  void VrInstance::markMenuBackbuffer(EZ2VR_MenuMode mode) {
    std::lock_guard<dxvk::mutex> lock(m_mutex);
    m_menuBackbuffer = mode;
  }


  void VrInstance::hideMenuOverlay() {
    if (m_pointerOverlay != k_ulOverlayHandleInvalid)
      checkOverlay(m_overlay->HideOverlay(m_pointerOverlay), "HideOverlay(pointer)");
    if (m_menuVisible && checkOverlay(m_overlay->HideOverlay(m_menuOverlay), "HideOverlay"))
      m_menuVisible = false;
  }


  void VrInstance::setMenuOverlayMode(EZ2VR_MenuMode mode, bool recenter) {
    std::lock_guard<dxvk::mutex> lock(m_mutex);
    if (mode == EZ2VR_MENU_HIDDEN)
      hideMenuOverlay();
    else if (m_menuMode == EZ2VR_MENU_HIDDEN || recenter)
      m_menuNeedsAnchor = true;
    m_menuMode = mode;
  }


  void VrInstance::releaseMenuTexture(const Rc<DxvkImage>& image) {
    std::lock_guard<dxvk::mutex> lock(m_mutex);
    if (image && image == m_menuTexture) {
      hideMenuOverlay();
      if (checkOverlay(m_overlay->ClearOverlayTexture(m_menuOverlay), "ClearOverlayTexture")) {
        m_menuTexture = nullptr;
        m_menuHeight = 0.0f;
      }
    }
  }


  void VrInstance::submitMenuTexture(const Rc<DxvkImage>& image, Texture_t& texture,
    VrPresentDiagnostic& diagnostic) {
    if (m_menuNeedsAnchor) {
      const auto& hmd = m_poses[k_unTrackedDeviceIndex_Hmd];
      if (!hmd.bPoseIsValid) {
        diagnostic.overlayStatus = "waiting for a valid HMD pose to anchor the overlay";
        return;
      }
      const auto& h = hmd.mDeviceToAbsoluteTracking.m;
      float x = h[0][2], z = h[2][2]; // Overlay +Z faces the player.
      float length = std::hypot(x, z);
      if (length < 0.001f) {
        x = -h[2][0];
        z = h[0][0];
        length = std::hypot(x, z);
      }
      if (length < 0.001f) {
        diagnostic.overlayStatus = "HMD pose has no usable horizontal axis for the overlay";
        return;
      }
      x /= length;
      z /= length;
      HmdMatrix34_t transform = { {
        { z, 0.0f, x, h[0][3] - MenuDistance * x },
        { 0.0f, 1.0f, 0.0f, h[1][3] },
        { -x, 0.0f, z, h[2][3] - MenuDistance * z }
      } };
      if (!checkOverlay(m_overlay->SetOverlayTransformAbsolute(m_menuOverlay, Standing, &transform),
          "SetOverlayTransformAbsolute")) {
        diagnostic.overlayStatus = "SetOverlayTransformAbsolute failed";
        return;
      }
      m_menuTransform = transform;
      m_menuNeedsAnchor = false;
    }

    const auto setError = m_overlay->SetOverlayTexture(m_menuOverlay, &texture);
    diagnostic.setOverlayTextureCode = static_cast<int>(setError);
    if (!checkOverlay(setError, "SetOverlayTexture"))
      return;
    m_menuTexture = image;
    m_menuHeight = MenuWidth * float(image->info().extent.height) / float(image->info().extent.width);
    if (!m_menuVisible) {
      const auto showError = m_overlay->ShowOverlay(m_menuOverlay);
      diagnostic.showOverlayCode = static_cast<int>(showError);
      m_menuVisible = checkOverlay(showError, "ShowOverlay");
    } else {
      diagnostic.overlayStatus = "already visible";
    }
    if (m_menuVisible)
      m_lastOverlayError = EVROverlayError_VROverlayError_None;
    updatePointerOverlay();
  }


  int VrInstance::getMenuPointer(int* hit, float* u, float* v, float* distance) {
    if (!hit || !u || !v || !distance) {
      setLastError("Invalid menu pointer query");
      return 0;
    }
    *hit = 0;
    *u = *v = *distance = 0.0f;

    std::lock_guard<dxvk::mutex> lock(m_mutex);
    *hit = menuPointerLocked(*u, *v, *distance) ? 1 : 0;
    return 1;
  }


  bool VrInstance::menuPointerLocked(float& u, float& v, float& distance) {
    if (m_menuMode == EZ2VR_MENU_HIDDEN || !m_menuVisible || m_menuNeedsAnchor || m_menuHeight <= 0.0f)
      return false;

    HmdMatrix34_t ray;
    {
      std::lock_guard<std::mutex> poseLock(m_poseMutex);
      const auto valid = [] (const TrackedDevicePose_t& pose) {
        return pose.bPoseIsValid && pose.bDeviceIsConnected;
      };
      const auto& hand = valid(m_controllerPoses[1]) ? m_controllerPoses[1] : m_controllerPoses[0];
      if (!valid(hand))
        return false;
      ray = hand.mDeviceToAbsoluteTracking;
    }

    const auto& q = m_menuTransform.m;
    const auto& r = ray.m;
    const float dx = r[0][3] - q[0][3], dy = r[1][3] - q[1][3], dz = r[2][3] - q[2][3];
    const float denom = -r[0][2] * q[0][2] - r[2][2] * q[2][2];
    if (denom >= -0.0001f)
      return false;
    const float t = -(dx * q[0][2] + dz * q[2][2]) / denom;
    if (t <= 0.0f)
      return false;
    const float localX = (dx - t * r[0][2]) * q[0][0] + (dz - t * r[2][2]) * q[2][0];
    const float localY = dy - t * r[1][2];
    const float hitU = 0.5f + localX / MenuWidth;
    const float hitV = 0.5f - localY / m_menuHeight;
    if (hitU >= 0.0f && hitU <= 1.0f && hitV >= 0.0f && hitV <= 1.0f) {
      u = hitU;
      v = hitV;
      distance = t;
      return true;
    }
    return false;
  }


  void VrInstance::updatePointerOverlay() {
    if (m_pointerOverlay == k_ulOverlayHandleInvalid)
      return;
    float u = 0.0f, v = 0.0f, distance = 0.0f;
    if (!menuPointerLocked(u, v, distance)) {
      checkOverlay(m_overlay->HideOverlay(m_pointerOverlay), "HideOverlay(pointer)");
      return;
    }
    HmdMatrix34_t transform = m_menuTransform;
    const float x = (u - 0.5f) * MenuWidth;
    const float y = (0.5f - v) * m_menuHeight;
    for (int axis = 0; axis < 3; axis++)
      transform.m[axis][3] += x * transform.m[axis][0]
        + y * transform.m[axis][1] + 0.005f * transform.m[axis][2];
    if (checkOverlay(m_overlay->SetOverlayTransformAbsolute(m_pointerOverlay, Standing, &transform),
        "SetOverlayTransformAbsolute(pointer)"))
      checkOverlay(m_overlay->ShowOverlay(m_pointerOverlay), "ShowOverlay(pointer)");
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
      m_controllerPoses = { };
      m_inputState = { };
    }

    if (m_pointerOverlay != k_ulOverlayHandleInvalid) {
      checkOverlay(m_overlay->DestroyOverlay(m_pointerOverlay), "DestroyOverlay(pointer)");
      m_pointerOverlay = k_ulOverlayHandleInvalid;
    }
    if (m_menuOverlay != k_ulOverlayHandleInvalid) {
      hideMenuOverlay();
      checkOverlay(m_overlay->DestroyOverlay(m_menuOverlay), "DestroyOverlay");
      m_menuOverlay = k_ulOverlayHandleInvalid;
    }
    if (m_initializedOpenVr && g_vrFunctions.shutdownInternal)
      g_vrFunctions.shutdownInternal();

    if (m_loadedOvrApi && m_ovrApi)
      FreeLibrary(m_ovrApi);

    m_device = nullptr;
    m_system = nullptr;
    m_compositor = nullptr;
    m_overlay = nullptr;
    m_input = nullptr;
    m_menuVisible = false;
    m_menuTexture = nullptr;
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


  extern "C" int __cdecl EZ2VR_GetControllerPose(int hand, float outMat3x4[12], int* outPoseValid) {
    return VrInstance::s_instance.getControllerPose(hand, outMat3x4, outPoseValid);
  }


  extern "C" int __cdecl EZ2VR_GetInputState(EZ2VR_InputState* outState) {
    return VrInstance::s_instance.getInputState(outState);
  }


  extern "C" void __cdecl EZ2VR_SetMenuOverlayMode(int mode, int recenterNow) {
    if (mode < EZ2VR_MENU_HIDDEN || mode > EZ2VR_MENU_SCENE_KEYED) {
      VrInstance::s_instance.setLastError("Invalid menu overlay mode");
      Logger::warn("OpenVR: invalid menu overlay mode");
      return;
    }
    VrInstance::s_instance.setMenuOverlayMode(static_cast<EZ2VR_MenuMode>(mode), recenterNow != 0);
  }


  extern "C" void __cdecl EZ2VR_MarkMenuBackbuffer(int keyed) {
    VrInstance::s_instance.markMenuBackbuffer(keyed ? EZ2VR_MENU_SCENE_KEYED : EZ2VR_MENU_SCENE_OPAQUE);
  }


  extern "C" int __cdecl EZ2VR_GetMenuPointer(int* hit, float* u, float* v, float* distance) {
    return VrInstance::s_instance.getMenuPointer(hit, u, v, distance);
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
