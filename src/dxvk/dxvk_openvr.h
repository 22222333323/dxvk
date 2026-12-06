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

namespace dxvk {

  class DxvkInstance;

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
    bool submitTexture(
      const Rc<DxvkDevice>& device,
      const Rc<DxvkImage>& leftImage,
      const Rc<DxvkImage>& rightImage,
      uint64_t imageRecreationCount);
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
    EVRCompositorError m_waitError = EVRCompositorError_VRCompositorError_None;
    uint64_t m_frameIndex = 0;
    std::string m_lastError;
    std::array<TrackedDevicePose_t, k_unMaxTrackedDeviceCount> m_poses = { };
    HmdMatrix34_t         m_cachedHmdPose = { };
    bool                  m_cachedHmdPoseValid = false;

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
  };

  extern VrInstance g_vrInstance;
  
}
