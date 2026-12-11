#pragma once

#include <array>
#include <mutex>
#include <vector>

#if defined(__WIN32)
#define DXVK_RESTORE_WIN32_MACRO
#undef __WIN32
#endif
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-variable"
#endif
#include "../../../third_party/openvr/headers/openvr_capi.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
#if defined(DXVK_RESTORE_WIN32_MACRO)
#define __WIN32 1
#undef DXVK_RESTORE_WIN32_MACRO
#endif
#include "dxvk_device.h"
#include "dxvk_extension_provider.h"
#include "dxvk_image.h"
#include "../../../shared/ez2vr_bridge.h"

namespace dxvk {

  class DxvkInstance;

  struct VrPresentDiagnostic {
    const char* skipReason = nullptr;
    const char* overlayStatus = nullptr;
    int waitCode = -1;
    int nextWaitCode = -1;
    int leftCode = -1;
    int rightCode = -1;
    int setOverlayTextureCode = -1;
    int showOverlayCode = -1;
  };

  /**
   * \brief OpenVR instance
   * 
   * Loads Initializes OpenVR to provide
   * access to Vulkan extension queries.
   */
  class VrInstance : public DxvkExtensionProvider {
    
  public:
    
    VrInstance();
    ~VrInstance();

    std::string_view getName();

    DxvkExtensionList getInstanceExtensions();

    DxvkExtensionList getDeviceExtensions(
            uint32_t      adapterId);
    
    void initInstanceExtensions();

    void initDeviceExtensions(
      const DxvkInstance* instance);

    bool isActive();
    bool autoSubmitBackbuffer();
    void setAutoSubmitBackbuffer(bool enabled);
    bool waitGetPoses();
    int getProjectionRaw(int eye, float* left, float* right, float* top, float* bottom);
    int getEyeToHeadTransform(int eye, float outMat3x4[12]);
    int getHmdPose(float outMat3x4[12], int* outPoseValid);
    int getControllerPose(int hand, float outMat3x4[12], int* outPoseValid);
    int getInputState(EZ2VR_InputState* outState);
    EZ2VR_MenuMode takeMenuFrameMode(EZ2VR_MenuMode& menuBackbuffer);
    void setMenuOverlayMode(EZ2VR_MenuMode mode, bool recenter);
    void markMenuBackbuffer(EZ2VR_MenuMode mode);
    int getMenuPointer(int* hit, float* u, float* v, float* distance);
    void releaseMenuTexture(const Rc<DxvkImage>& image);
    bool submitTexture(
      const Rc<DxvkDevice>& device,
      const Rc<DxvkImage>& leftImage,
      const Rc<DxvkImage>& rightImage,
      const Rc<DxvkImage>& menuImage,
      bool allowImplicitPoseWait,
      uint64_t imageRecreationCount,
      VrPresentDiagnostic& diagnostic);
    void getRecommendedRenderTargetSize(uint32_t* width, uint32_t* height);
    void getLastError(char* buffer, uint32_t bufferSize);
    int submitActiveRenderTarget(int eye);
    void setLastError(const char* message);

    static VrInstance s_instance;

  private:

    dxvk::mutex           m_mutex;
    std::mutex            m_poseMutex;
    struct VR_IVRSystem_FnTable* m_system = nullptr;
    struct VR_IVRCompositor_FnTable* m_compositor = nullptr;
    struct VR_IVRInput_FnTable* m_input = nullptr;
    struct VR_IVROverlay_FnTable* m_overlay = nullptr;
    HMODULE               m_ovrApi     = nullptr;
    Rc<DxvkDevice>        m_device;

    bool m_no_vr = true;
    bool m_loadedOvrApi      = false;
    bool m_initializedOpenVr = false;
    bool m_initializedInsExt = false;
    bool m_initializedDevExt = false;
    bool m_active = false;
    bool m_autoSubmitBackbuffer = false;
    bool m_loggedDeferredPoseWait = false;
    bool m_waitedForFrame = false;
    bool m_sourcePoseRead = false;
    EVRCompositorError m_waitError = EVRCompositorError_VRCompositorError_None;
    uint64_t m_frameIndex = 0;
    std::string m_lastError;
    std::array<TrackedDevicePose_t, k_unMaxTrackedDeviceCount> m_poses = { };
    HmdMatrix34_t         m_cachedHmdPose = { };
    bool                  m_cachedHmdPoseValid = false;
    std::array<TrackedDevicePose_t, 2> m_controllerPoses = { };
    EZ2VR_InputState       m_inputState = { };

    enum InputAction {
      Move, Turn, Fire, LeftTrigger, AltFire, Use, Reload, Jump, Crouch,
      Sprint, Flashlight, Menu, WeaponNext, Kick, ActionCount
    };
    VRActionSetHandle_t m_actionSet = k_ulInvalidActionSetHandle;
    std::array<VRActionHandle_t, ActionCount> m_actions = { };
    std::string m_manifestPath;
    bool m_loggedInputInitError = false;
    bool m_loggedInputReadError = false;
    bool m_loggedInactiveActions = false;

    VROverlayHandle_t m_menuOverlay = k_ulOverlayHandleInvalid;
    VROverlayHandle_t m_pointerOverlay = k_ulOverlayHandleInvalid;
    EZ2VR_MenuMode m_menuMode = EZ2VR_MENU_HIDDEN;
    EZ2VR_MenuMode m_menuBackbuffer = EZ2VR_MENU_HIDDEN;
    bool m_menuVisible = false;
    bool m_menuNeedsAnchor = true;
    float m_menuHeight = 0.0f;
    HmdMatrix34_t m_menuTransform = { };
    Rc<DxvkImage> m_menuTexture;
    EVROverlayError m_lastOverlayError = EVROverlayError_VROverlayError_None;

    DxvkExtensionList              m_insExtensions;
    std::vector<DxvkExtensionList> m_devExtensions;
    
    DxvkExtensionList queryInstanceExtensions() const;

    DxvkExtensionList queryDeviceExtensions(
            Rc<DxvkAdapter>           adapter) const;

    DxvkExtensionList parseExtensionList(
      const std::string&              str) const;

    void shutdown();

    HMODULE loadLibrary();

    void* getSym(const char* sym);

    bool initializeOpenVR();
    bool waitGetPosesLocked();
    void initializeInput();
    bool readActionInput(EZ2VR_InputState& state);
    EZ2VR_InputState readLegacyInput(const std::array<TrackedDeviceIndex_t, 2>& devices);
    void initializeMenuOverlay();
    bool checkOverlay(EVROverlayError error, const char* operation);
    void hideMenuOverlay();
    void submitMenuTexture(const Rc<DxvkImage>& image, Texture_t& texture,
      VrPresentDiagnostic& diagnostic);
    bool menuPointerLocked(float& u, float& v, float& distance);
    void updatePointerOverlay();
  };

  extern VrInstance g_vrInstance;
  
}
