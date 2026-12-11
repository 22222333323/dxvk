#include "d3d9_swapchain.h"
#include "d3d9_surface.h"
#include "d3d9_monitor.h"

#include "../dxvk/dxvk_openvr.h"

#include "d3d9_hud.h"
#include "d3d9_window.h"

#include <cstring>

namespace dxvk {

  static uint16_t MapGammaControlPoint(float x) {
    if (x < 0.0f) x = 0.0f;
    if (x > 1.0f) x = 1.0f;
    return uint16_t(65535.0f * x);
  }

  D3D9SwapChainEx::D3D9SwapChainEx(
          D3D9DeviceEx*          pDevice,
          D3DPRESENT_PARAMETERS* pPresentParams,
    const D3DDISPLAYMODEEX*      pFullscreenDisplayMode,
          bool                   EnableLatencyTracking)
    : D3D9SwapChainExBase(pDevice)
    , m_device           (pDevice->GetDXVKDevice())
    , m_frameLatencyCap  (pDevice->GetOptions()->maxFrameLatency)
    , m_latencyTracking  (EnableLatencyTracking)
    , m_swapchainExt     (this) {
    this->NormalizePresentParameters(pPresentParams);
    m_presentParams = *pPresentParams;
    m_window = m_presentParams.hDeviceWindow;

    UpdateWindowCtx();

    UpdatePresentRegion(nullptr, nullptr);

    if (FAILED(CreateBackBuffers(m_presentParams.BackBufferCount, m_presentParams.Flags)))
      throw DxvkError("D3D9: Failed to create swapchain backbuffers");

    CreateBlitter();

    InitRamp();

    // Apply initial window mode and fullscreen state
    if (!m_presentParams.Windowed && FAILED(EnterFullscreenMode(pPresentParams, pFullscreenDisplayMode)))
      throw DxvkError("D3D9: Failed to set initial fullscreen state");
  }


  D3D9SwapChainEx::~D3D9SwapChainEx() {
    // Avoids hanging when in this state, see comment
    // in DxvkDevice::~DxvkDevice.
    if (this_thread::isInModuleDetachment())
      return;

    {
      // Locking here and in Device::GetFrontBufferData
      // ensures that other threads don't accidentally access a stale pointer.
      D3D9DeviceLock lock = m_parent->LockDevice();

      if (m_parent->GetMostRecentlyUsedSwapchain() == this) {
        m_parent->ResetMostRecentlyUsedSwapchain();
      }
    }

    ResetVRResources();
    DestroyBackBuffers();

    ResetWindowProc(m_window);
    RestoreDisplayMode(m_monitor);

    for (auto& p : m_presenters) {
      if (p.second.presenter) {
        p.second.presenter->destroyResources();
        p.second.presenter = nullptr;
      }
    }

    m_parent->DecrementLosableCounter();
  }


  HRESULT STDMETHODCALLTYPE D3D9SwapChainEx::QueryInterface(REFIID riid, void** ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown)
     || riid == __uuidof(IDirect3DSwapChain9)
     || (m_parent->IsD3DCompatibile(D3DCompatibility::D3D9Ex) &&
         riid == __uuidof(IDirect3DSwapChain9Ex))) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (riid == __uuidof(ID3D9VkExtSwapchain)) {
      *ppvObject = ref(&m_swapchainExt);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(IDirect3DSwapChain9), riid)) {
      Logger::warn("D3D9SwapChainEx::QueryInterface: Unknown interface query");
      Logger::warn(str::format(riid));
    }

    return E_NOINTERFACE;
  }


  HRESULT STDMETHODCALLTYPE D3D9SwapChainEx::Present(
    const RECT*    pSourceRect,
    const RECT*    pDestRect,
          HWND     hDestWindowOverride,
    const RGNDATA* pDirtyRegion,
          DWORD    dwFlags) {
    D3D9DeviceLock lock = m_parent->LockDevice();
    const uint64_t frame = ++m_vrPresentFrameCount;
    VrPresentDiagnostic vrDiagnostic;
    const char* vrPath = nullptr;
    bool logVrFrame = frame <= 5;
    auto logVrPresent = [&] {
      if (!std::exchange(logVrFrame, false))
        return;
      auto formatCode = [] (int code) {
        return code < 0 ? std::string("not_called") : str::format(code);
      };
      Logger::info(str::format(
        "OpenVR Present frame ", frame, " (swapchain ", static_cast<const void*>(this), "): ",
        vrDiagnostic.skipReason ? "SKIPPED: " : "",
        vrDiagnostic.skipReason ? vrDiagnostic.skipReason : vrPath,
        ", WaitGetPoses=", formatCode(vrDiagnostic.waitCode),
        ", WaitGetPoses(next)=", formatCode(vrDiagnostic.nextWaitCode),
        ", Submit(L)=", formatCode(vrDiagnostic.leftCode),
        ", Submit(R)=", formatCode(vrDiagnostic.rightCode),
        ", SetOverlayTexture=", formatCode(vrDiagnostic.setOverlayTextureCode),
        ", ShowOverlay=", formatCode(vrDiagnostic.showOverlayCode),
        vrDiagnostic.overlayStatus ? ", overlay: " : "",
        vrDiagnostic.overlayStatus ? vrDiagnostic.overlayStatus : ""));
    };

    m_parent->SetMostRecentlyUsedSwapchain(this);

    if (unlikely(m_parent->IsDeviceLost())) {
      vrDiagnostic.skipReason = "D3D9 device is lost";
      logVrPresent();
      return D3DERR_DEVICELOST;
    }

    // If we have no backbuffers, error out.
    // This handles the case where a ::Reset failed due to OOM
    // or whatever.
    // I am not sure what the actual HRESULT returned here is
    // or should be, but it is better than crashing... probably!
    if (m_backBuffers.empty()) {
      vrDiagnostic.skipReason = "swapchain has no backbuffers";
      logVrPresent();
      return D3D_OK;
    }

    uint32_t presentInterval = m_presentParams.PresentationInterval;

    // This is not true directly in d3d9 to to timing differences that don't matter for us.
    // For our purposes...
    // D3DPRESENT_INTERVAL_DEFAULT (0) == D3DPRESENT_INTERVAL_ONE (1) which means VSYNC.
    presentInterval = std::max(presentInterval, 1u);

    if (presentInterval == D3DPRESENT_INTERVAL_IMMEDIATE || (dwFlags & D3DPRESENT_FORCEIMMEDIATE))
      presentInterval = 0;

    auto options = m_parent->GetOptions();

    if (options->presentInterval >= 0)
      presentInterval = options->presentInterval;

    HWND window = m_presentParams.hDeviceWindow;

    if (hDestWindowOverride != nullptr)
      window = hDestWindowOverride;

    if (m_window != window) {
      m_window = window;
      m_displayRefreshRateDirty = true;
    }

    if (!UpdateWindowCtx()) {
      vrDiagnostic.skipReason = "swapchain has no window context";
      logVrPresent();
      return D3D_OK;
    }

    if (options->deferSurfaceCreation && IsDeviceReset(m_wctx))
      m_wctx->presenter->invalidateSurface();

    m_wctx->presenter->setSyncInterval(presentInterval);

    UpdatePresentRegion(pSourceRect, pDestRect);
    UpdatePresentParameters();

    if (!SwapWithFrontBuffer() && m_parent->GetOptions()->extraFrontbuffer) {
      // We never actually rotate in the front buffer.
      // Just blit to it for GetFrontBufferData.

      // When we have multiple buffers, the last buffer always acts as the front buffer.
      // (See comment in PresentImage for an explaination why.)
      // Games with a buffer count of 1 rely on the contents of the previous frame still
      // being there, so we can't just add another buffer to the rotation.
      // At the same time, they could call GetFrontBufferData after already rendering to the backbuffer.
      // So we have to do a copy of the backbuffer that will be copied to the Vulkan backbuffer
      // and keep that around for the next frame.

      const auto& backbuffer = m_backBuffers[0];
      const auto& frontbuffer = GetFrontBuffer();
      if (FAILED(m_parent->StretchRect(backbuffer.ptr(), nullptr, frontbuffer.ptr(), nullptr, D3DTEXF_NONE))) {
        Logger::err("Failed to blit to front buffer");
      }
    }

#ifdef _WIN32
    const bool useGDIFallback = m_partialCopy && !SwapWithFrontBuffer();
#else
    const bool useGDIFallback = false;
#endif

    try {
      if (!useGDIFallback) {
        UpdateWindowedRefreshRate();
        UpdateTargetFrameRate(presentInterval);
      }

      auto& vr = VrInstance::s_instance;
      bool vrFrameSubmitted = false;
      if (vr.isActive()) {
        EZ2VR_MenuMode menuBackbuffer;
        const auto menuMode = vr.takeMenuFrameMode(menuBackbuffer);
        const bool vrMenuActive = menuMode != EZ2VR_MENU_HIDDEN;
        const bool autoBackbuffer = vr.autoSubmitBackbuffer();
        auto* vrBackBuffer = m_backBuffers[0]->GetCommonTexture();
        Rc<DxvkImage> vrSourceImage = vrBackBuffer ? vrBackBuffer->GetImage() : nullptr;
        Rc<DxvkImage> leftImage;
        Rc<DxvkImage> rightImage;
        Rc<DxvkImage> menuImage;
        bool neutralEyes = false;
        {
          std::lock_guard<std::mutex> vrSubmitLock(m_vrSubmitMutex);
          const bool leftCaptured = m_eyeCapturedThisFrame[0];
          const bool rightCaptured = m_eyeCapturedThisFrame[1];
          const bool stereoCaptured = leftCaptured && rightCaptured;
          const bool neutralMenu = menuMode == EZ2VR_MENU_NO_SCENE && !stereoCaptured;
          const bool uiOnlyStereo = stereoCaptured && menuBackbuffer != EZ2VR_MENU_HIDDEN;
          if (vrMenuActive && (neutralMenu || uiOnlyStereo)) {
            if (vrSourceImage) {
              try {
                menuImage = PrepareVRMenuFrame(vrBackBuffer, uiOnlyStereo && menuBackbuffer == EZ2VR_MENU_SCENE_KEYED);
                if (neutralMenu)
                  EnsureVRNeutralEyes(menuImage->info().extent);
              } catch (const DxvkError& error) {
                menuImage = nullptr;
                vrDiagnostic.overlayStatus = "menu image preparation failed";
                Logger::err(str::format("OpenVR: failed to prepare menu images: ", error.message()));
              }
            } else {
              vrDiagnostic.overlayStatus = "backbuffer has no Vulkan image";
            }
          }
          if (logVrFrame) {
            Logger::info(str::format(
              "OpenVR Present frame ", frame, " selection: "
              "CaptureActiveRT(0)=", leftCaptured ? "hit" : "miss",
              ", CaptureActiveRT(1)=", rightCaptured ? "hit" : "miss",
              ", menuOverlayMode=", int(menuMode),
              ", menuBackbuffer=", int(menuBackbuffer),
              ", autoSubmitBackbuffer=", autoBackbuffer));
          }
          if (neutralMenu) {
            m_hadStereoFrame = false;
            m_missedStereoFrames = 0;
            if (menuImage) {
              leftImage = m_vrNeutralImages[0];
              rightImage = m_vrNeutralImages[1];
              neutralEyes = true;
            }
          } else if (stereoCaptured) {
            std::swap(m_vrSubmitImages, m_vrCaptureImages);
            leftImage = m_vrSubmitImages[0];
            rightImage = m_vrSubmitImages[1];
            m_hadStereoFrame = true;
            m_missedStereoFrames = 0;
          }
          else if (m_hadStereoFrame) {
            if (m_missedStereoFrames < 16)
              ++m_missedStereoFrames;
          }
          const bool reuseStereoPair = m_hadStereoFrame
            && m_missedStereoFrames <= 15
            && m_vrSubmitImages[0] && m_vrSubmitImages[1];
          if (!neutralMenu && !stereoCaptured) {
            if ((m_hadStereoFrame || leftCaptured != rightCaptured) && m_stereoMissWarningCount < 10) {
              ++m_stereoMissWarningCount;
              Logger::warn(str::format(
                "OpenVR Present frame ", frame,
                ": stereo capture miss ", m_missedStereoFrames,
                " (eye0Captured=", leftCaptured,
                ", eye1Captured=", rightCaptured,
                reuseStereoPair ? "); reusing last complete stereo pair"
                : autoBackbuffer ? "); trying flat backbuffer"
                : "); flat backbuffer disabled"));
            }
            if (reuseStereoPair) {
              leftImage = m_vrSubmitImages[0];
              rightImage = m_vrSubmitImages[1];
            } else if (m_hadStereoFrame) {
              m_hadStereoFrame = false;
              Logger::warn(str::format(
                "OpenVR Present frame ", frame,
                ": stereo capture grace expired after ", m_missedStereoFrames,
                autoBackbuffer ? " frames; trying flat backbuffer submission"
                               : " frames; flat backbuffer disabled"));
            }
          }
          m_eyeCapturedThisFrame = { false, false };
        }

        if (leftImage && rightImage) {
          vrPath = neutralEyes ? "menu_overlay_neutral" : "stereo";
          vrFrameSubmitted = SubmitCapturedVRFrame(
            leftImage, rightImage, menuImage, neutralEyes, lock, vrDiagnostic);
        } else if (autoBackbuffer && vrSourceImage) {
          vrPath = "auto_backbuffer";
          vrFrameSubmitted = SubmitVRFrame(vrSourceImage, lock, vrDiagnostic);
        } else if (vrMenuActive && vrDiagnostic.overlayStatus) {
          vrDiagnostic.skipReason = vrDiagnostic.overlayStatus;
        } else if (autoBackbuffer) {
          vrDiagnostic.skipReason = "backbuffer has no Vulkan image";
        } else {
          vrDiagnostic.skipReason = "no complete stereo pair or usable menu overlay, and AutoSubmitBackbuffer is disabled";
        }
      } else {
        vrDiagnostic.skipReason = "OpenVR bridge is inactive";
      }
      logVrPresent();
#ifdef _WIN32
      if (useGDIFallback)
        return PresentImageGDI(m_window);
#endif
      const bool skipMonitorPresent = vrFrameSubmitted
        && env::getEnvVar("EZ2_VR_SKIP_MONITOR_PRESENT") == "1";
      if (skipMonitorPresent && !std::exchange(m_loggedMonitorPresentSkip, true))
        Logger::info("OpenVR: skipping monitor WSI presentation; D3D9 frame tracking remains active");
      PresentImage(presentInterval, skipMonitorPresent);
      return D3D_OK;
    } catch (const DxvkError& e) {
      vrDiagnostic.skipReason = "DXVK error before VR submission (see error below)";
      logVrPresent();
      Logger::err(e.message());
#ifdef _WIN32
      return PresentImageGDI(m_window);
#else
      return D3DERR_DEVICEREMOVED;
#endif
    }
  }

#ifdef _WIN32
  #define DCX_USESTYLE 0x00010000

  HRESULT D3D9SwapChainEx::PresentImageGDI(HWND Window) {
    m_parent->EndFrame(nullptr);
    m_parent->Flush();

    if (!std::exchange(m_warnedAboutGDIFallback, true))
      Logger::warn("Using GDI for swapchain presentation. This will impact performance.");

    HDC hDC;
    HRESULT result = m_backBuffers[0]->GetDC(&hDC);
    if (result) {
      Logger::err("D3D9SwapChainEx::BlitGDI Surface GetDC failed");
      return D3DERR_DEVICEREMOVED;
    }

    HDC dstDC = GetDCEx(Window, 0, DCX_CACHE | DCX_USESTYLE);
    if (!dstDC) {
      Logger::err("D3D9SwapChainEx::BlitGDI: GetDCEx failed");
      m_backBuffers[0]->ReleaseDC(hDC);
      return D3DERR_DEVICEREMOVED;
    }

    bool success = StretchBlt(dstDC, m_dstRect.left, m_dstRect.top, m_dstRect.right - m_dstRect.left,
            m_dstRect.bottom - m_dstRect.top, hDC, m_srcRect.left, m_srcRect.top,
            m_srcRect.right - m_srcRect.left, m_srcRect.bottom - m_srcRect.top, SRCCOPY);

    m_backBuffers[0]->ReleaseDC(hDC);
    ReleaseDC(Window, dstDC);

    if (!success) {
      Logger::err("D3D9SwapChainEx::BlitGDI: StretchBlt failed");
      return D3DERR_DEVICEREMOVED;
    }

    return S_OK;
  }
#endif

  HRESULT STDMETHODCALLTYPE D3D9SwapChainEx::GetFrontBufferData(IDirect3DSurface9* pDestSurface) {
    D3D9DeviceLock lock = m_parent->LockDevice();

    // This function can do absolutely everything!
    // Copies the front buffer between formats with an implicit resolve.
    // Oh, and the dest is systemmem...
    // This is a slow function anyway, it waits for the copy to finish.
    // so there's no reason to not just make and throwaway temp images.

    // If extent of dst > src, then we blit to a subrect of the size
    // of src onto a temp image of dst's extents,
    // then copy buffer back to dst (given dst is subresource)

    // For SWAPEFFECT_COPY and windowed SWAPEFFECT_DISCARD with 1 backbuffer, we just copy the backbuffer data instead.
    // We just copy from the backbuffer instead of the front buffer to avoid having to do another blit.
    // This mostly impacts windowed mode and our implementation was not accurate in that case anyway as Windows D3D9
    // takes a screenshot of the entire screen.

    D3D9Surface* dst = static_cast<D3D9Surface*>(pDestSurface);

    if (unlikely(dst == nullptr))
      return D3DERR_INVALIDCALL;

    D3D9CommonTexture* dstTexInfo = dst->GetCommonTexture();
    D3D9CommonTexture* srcTexInfo = GetFrontBuffer()->GetCommonTexture();

    if (unlikely(dstTexInfo->Desc()->Pool != D3DPOOL_SYSTEMMEM && dstTexInfo->Desc()->Pool != D3DPOOL_SCRATCH))
      return D3DERR_INVALIDCALL;
    
    if (unlikely(m_parent->IsDeviceLost())) {
      return D3DERR_DEVICELOST;
    }

    VkExtent3D dstTexExtent = dstTexInfo->GetExtentMip(dst->GetMipLevel());
    VkExtent3D srcTexExtent = srcTexInfo->GetExtentMip(0);

    const bool clearDst = dstTexInfo->Desc()->MipLevels > 1
                       || dstTexExtent.width > srcTexExtent.width
                       || dstTexExtent.height > srcTexExtent.height;

    dstTexInfo->CreateBuffer(clearDst, dstTexInfo->GetTotalSize());
    DxvkBufferSlice dstBufferSlice = dstTexInfo->GetBufferSlice(dst->GetSubresource());
    Rc<DxvkImage>   srcImage       = srcTexInfo->GetImage();

    if (srcImage->info().sampleCount != VK_SAMPLE_COUNT_1_BIT) {
      DxvkImageCreateInfo resolveInfo;
      resolveInfo.type          = VK_IMAGE_TYPE_2D;
      resolveInfo.format        = srcImage->info().format;
      resolveInfo.flags         = 0;
      resolveInfo.sampleCount   = VK_SAMPLE_COUNT_1_BIT;
      resolveInfo.extent        = srcImage->info().extent;
      resolveInfo.numLayers     = 1;
      resolveInfo.mipLevels     = 1;
      resolveInfo.usage         = VK_IMAGE_USAGE_SAMPLED_BIT
                                | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
                                | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                                | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
      resolveInfo.stages        = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                                | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
                                | VK_PIPELINE_STAGE_TRANSFER_BIT;
      resolveInfo.access        = VK_ACCESS_SHADER_READ_BIT
                                | VK_ACCESS_TRANSFER_WRITE_BIT
                                | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
                                | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
      resolveInfo.tiling        = VK_IMAGE_TILING_OPTIMAL;
      resolveInfo.layout        = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      
      Rc<DxvkImage> resolvedSrc = m_device->createImage(
        resolveInfo, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

      m_parent->EmitCs([
        cDstImage = resolvedSrc,
        cSrcImage = srcImage
      ] (DxvkContext* ctx) {
        VkImageSubresourceLayers resolveSubresource;
        resolveSubresource.aspectMask      = VK_IMAGE_ASPECT_COLOR_BIT;
        resolveSubresource.mipLevel        = 0;
        resolveSubresource.baseArrayLayer  = 0;
        resolveSubresource.layerCount      = 1;

        VkImageResolve resolveRegion;
        resolveRegion.srcSubresource = resolveSubresource;
        resolveRegion.srcOffset      = VkOffset3D { 0, 0, 0 };
        resolveRegion.dstSubresource = resolveSubresource;
        resolveRegion.dstOffset      = VkOffset3D { 0, 0, 0 };
        resolveRegion.extent         = cSrcImage->info().extent;

        ctx->resolveImage(cDstImage, cSrcImage, resolveRegion,
          cSrcImage->info().format, VK_RESOLVE_MODE_AVERAGE_BIT, VK_RESOLVE_MODE_NONE);
      });

      srcImage = std::move(resolvedSrc);
    }

    D3D9Format srcFormat = srcTexInfo->Desc()->Format;
    D3D9Format dstFormat = dstTexInfo->Desc()->Format;

    bool similar = AreFormatsSimilar(srcFormat, dstFormat);

    if (!similar || srcImage->info().extent != dstTexInfo->GetExtent()) {
      DxvkImageCreateInfo blitCreateInfo;
      blitCreateInfo.type          = VK_IMAGE_TYPE_2D;
      blitCreateInfo.format        = dstTexInfo->GetFormatMapping().Format;
      blitCreateInfo.flags         = 0;
      blitCreateInfo.sampleCount   = VK_SAMPLE_COUNT_1_BIT;
      blitCreateInfo.extent        = dstTexInfo->GetExtent();
      blitCreateInfo.numLayers     = 1;
      blitCreateInfo.mipLevels     = 1;
      blitCreateInfo.usage         = VK_IMAGE_USAGE_SAMPLED_BIT
                                   | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
                                   | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                                   | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
      blitCreateInfo.stages        = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                                   | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
                                   | VK_PIPELINE_STAGE_TRANSFER_BIT;
      blitCreateInfo.access        = VK_ACCESS_SHADER_READ_BIT
                                   | VK_ACCESS_TRANSFER_WRITE_BIT
                                   | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
                                   | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
      blitCreateInfo.tiling        = VK_IMAGE_TILING_OPTIMAL;
      blitCreateInfo.layout        = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      
      Rc<DxvkImage> blittedSrc = m_device->createImage(
        blitCreateInfo, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

      const DxvkFormatInfo* dstFormatInfo = lookupFormatInfo(blittedSrc->info().format);
      const DxvkFormatInfo* srcFormatInfo = lookupFormatInfo(srcImage->info().format);

      const VkImageSubresource dstSubresource = dstTexInfo->GetSubresourceFromIndex(dstFormatInfo->aspectMask, 0);
      const VkImageSubresource srcSubresource = srcTexInfo->GetSubresourceFromIndex(srcFormatInfo->aspectMask, 0);

      VkImageSubresourceLayers dstSubresourceLayers = {
        dstSubresource.aspectMask,
        dstSubresource.mipLevel,
        dstSubresource.arrayLayer, 1 };

      VkImageSubresourceLayers srcSubresourceLayers = {
        srcSubresource.aspectMask,
        srcSubresource.mipLevel,
        srcSubresource.arrayLayer, 1 };

      VkExtent3D srcExtent = srcImage->mipLevelExtent(srcSubresource.mipLevel);

      // Blit to a subrect of the src extents
      VkImageBlit blitInfo;
      blitInfo.dstSubresource = dstSubresourceLayers;
      blitInfo.srcSubresource = srcSubresourceLayers;
      blitInfo.dstOffsets[0] = VkOffset3D{ 0, 0, 0 };
      blitInfo.dstOffsets[1] = VkOffset3D{ int32_t(srcExtent.width),  int32_t(srcExtent.height),  1 };
      blitInfo.srcOffsets[0] = VkOffset3D{ 0, 0, 0 };
      blitInfo.srcOffsets[1] = VkOffset3D{ int32_t(srcExtent.width),  int32_t(srcExtent.height),  1 };

#ifdef _WIN32
      if (m_presentParams.Windowed) {
        // In windowed mode, GetFrontBufferData takes a screenshot of the entire screen.
        // So place the copy of the front buffer at the position of the window.
        POINT point = { 0, 0 };
        if (ClientToScreen(m_window, &point) != 0) {
          blitInfo.dstOffsets[0].x = point.x;
          blitInfo.dstOffsets[0].y = point.y;
          blitInfo.dstOffsets[1].x += point.x;
          blitInfo.dstOffsets[1].y += point.y;
        }
      }
#endif

      DxvkImageViewKey dstViewInfo;
      dstViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
      dstViewInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
      dstViewInfo.format = blittedSrc->info().format;
      dstViewInfo.aspects = blitInfo.dstSubresource.aspectMask;
      dstViewInfo.mipIndex = blitInfo.dstSubresource.mipLevel;
      dstViewInfo.mipCount = 1;
      dstViewInfo.layerIndex = blitInfo.dstSubresource.baseArrayLayer;
      dstViewInfo.layerCount = blitInfo.dstSubresource.layerCount;
      dstViewInfo.packedSwizzle = DxvkImageViewKey::packSwizzle(dstTexInfo->GetMapping().Swizzle);

      DxvkImageViewKey srcViewInfo;
      srcViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
      srcViewInfo.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
      srcViewInfo.format = srcImage->info().format;
      srcViewInfo.aspects = blitInfo.srcSubresource.aspectMask;
      srcViewInfo.mipIndex = blitInfo.srcSubresource.mipLevel;
      srcViewInfo.mipCount = 1;
      srcViewInfo.layerIndex = blitInfo.srcSubresource.baseArrayLayer;
      srcViewInfo.layerCount = blitInfo.srcSubresource.layerCount;
      srcViewInfo.packedSwizzle = DxvkImageViewKey::packSwizzle(srcTexInfo->GetMapping().Swizzle);

      m_parent->EmitCs([
        cDstView  = blittedSrc->createView(dstViewInfo),
        cSrcView  = srcImage->createView(srcViewInfo),
        cBlitInfo = blitInfo
      ] (DxvkContext* ctx) {
        ctx->blitImageView(
          cDstView, cBlitInfo.dstOffsets,
          cSrcView, cBlitInfo.srcOffsets,
          VK_FILTER_NEAREST);
      });

      srcImage = std::move(blittedSrc);
    }

    const DxvkFormatInfo* srcFormatInfo = lookupFormatInfo(srcImage->info().format);
    const VkImageSubresource srcSubresource = srcTexInfo->GetSubresourceFromIndex(srcFormatInfo->aspectMask, 0);
    VkImageSubresourceLayers srcSubresourceLayers = {
      srcSubresource.aspectMask,
      srcSubresource.mipLevel,
      srcSubresource.arrayLayer, 1 };
    VkExtent3D srcExtent = srcImage->mipLevelExtent(srcSubresource.mipLevel);

    m_parent->EmitCs([
      cBufferSlice  = std::move(dstBufferSlice),
      cImage        = std::move(srcImage),
      cSubresources = srcSubresourceLayers,
      cLevelExtent  = srcExtent
    ] (DxvkContext* ctx) {
      ctx->copyImageToBuffer(cBufferSlice.buffer(),
        cBufferSlice.offset(), 4, 0, VK_FORMAT_UNDEFINED,
        cImage, cSubresources, VkOffset3D { 0, 0, 0 },
        cLevelExtent);
    });

    dstTexInfo->SetNeedsReadback(dst->GetSubresource(), true);
    m_parent->TrackTextureMappingBufferSequenceNumber(dstTexInfo, dst->GetSubresource());

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9SwapChainEx::GetBackBuffer(
          UINT                iBackBuffer,
          D3DBACKBUFFER_TYPE  Type,
          IDirect3DSurface9** ppBackBuffer) {
    // Could be doing a device reset...
    D3D9DeviceLock lock = m_parent->LockDevice();

    if (unlikely(ppBackBuffer == nullptr))
      return D3DERR_INVALIDCALL;

    if (unlikely(iBackBuffer >= m_presentParams.BackBufferCount)) {
      Logger::err(str::format("D3D9: GetBackBuffer: Invalid back buffer index: ", iBackBuffer));
      return D3DERR_INVALIDCALL;
    }

    if (m_backBuffers.empty()) {
      // The backbuffers were destroyed and not recreated.
      // This can happen when a call to Reset fails.
      *ppBackBuffer = nullptr;
      return D3D_OK;
    }

    *ppBackBuffer = ref(m_backBuffers[iBackBuffer].ptr());
    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9SwapChainEx::GetRasterStatus(D3DRASTER_STATUS* pRasterStatus) {
    // We could use D3DKMTGetScanLine but Wine doesn't implement that.
    // So... we lie here and make some stuff up
    // enough that it makes games work.

    // Assume there's 20 lines in a vBlank.
    constexpr uint32_t vBlankLineCount = 20;

    if (unlikely(pRasterStatus == nullptr))
      return D3DERR_INVALIDCALL;

    D3DDISPLAYMODEEX mode;
    mode.Size = sizeof(mode);
    if (FAILED(this->GetDisplayModeEx(&mode, nullptr)))
      return D3DERR_INVALIDCALL;

    uint32_t scanLineCount = mode.Height + vBlankLineCount;

    auto nowUs = std::chrono::time_point_cast<std::chrono::microseconds>(
      dxvk::high_resolution_clock::now())
      .time_since_epoch();

    auto frametimeUs = std::chrono::microseconds(1000000u / mode.RefreshRate);
    auto scanLineUs  = frametimeUs / scanLineCount;

    pRasterStatus->ScanLine = (nowUs % frametimeUs) / scanLineUs;
    pRasterStatus->InVBlank = pRasterStatus->ScanLine >= mode.Height;

    if (pRasterStatus->InVBlank)
      pRasterStatus->ScanLine = 0;

    return D3D_OK;
  }

  
  HRESULT STDMETHODCALLTYPE D3D9SwapChainEx::GetDisplayMode(D3DDISPLAYMODE* pMode) {
    if (unlikely(pMode == nullptr))
      return D3DERR_INVALIDCALL;

    *pMode = D3DDISPLAYMODE();

    D3DDISPLAYMODEEX mode;
    mode.Size = sizeof(mode);
    HRESULT hr = this->GetDisplayModeEx(&mode, nullptr);

    if (FAILED(hr))
      return hr;

    pMode->Width       = mode.Width;
    pMode->Height      = mode.Height;
    pMode->Format      = mode.Format;
    pMode->RefreshRate = mode.RefreshRate;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9SwapChainEx::GetPresentParameters(D3DPRESENT_PARAMETERS* pPresentationParameters) {
    if (unlikely(pPresentationParameters == nullptr))
      return D3DERR_INVALIDCALL;

    *pPresentationParameters = m_presentParams;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9SwapChainEx::GetLastPresentCount(UINT* pLastPresentCount) {
    static bool s_errorShown = false;

    if (!std::exchange(s_errorShown, true))
      Logger::warn("D3D9SwapChainEx::GetLastPresentCount: Stub");

    if (likely(pLastPresentCount != nullptr))
      *pLastPresentCount = 0;

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9SwapChainEx::GetPresentStats(D3DPRESENTSTATS* pPresentationStatistics) {
    static bool s_errorShown = false;

    if (!std::exchange(s_errorShown, true))
      Logger::warn("D3D9SwapChainEx::GetPresentStats: Stub");

    if (likely(pPresentationStatistics != nullptr)) {
      D3DPRESENTSTATS presentationStatistics = { };
      *pPresentationStatistics = presentationStatistics;
    }

    return D3D_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D9SwapChainEx::GetDisplayModeEx(D3DDISPLAYMODEEX* pMode, D3DDISPLAYROTATION* pRotation) {
    if (unlikely(pMode == nullptr && pRotation == nullptr))
      return D3DERR_INVALIDCALL;

    if (pRotation != nullptr)
      *pRotation = D3DDISPLAYROTATION_IDENTITY;

    if (pMode != nullptr) {
      if (unlikely(pMode->Size != sizeof(D3DDISPLAYMODEEX)))
        return D3DERR_INVALIDCALL;

      wsi::WsiMode devMode = { };

      if (!wsi::getCurrentDisplayMode(wsi::getDefaultMonitor(), &devMode)) {
        Logger::err("D3D9SwapChainEx::GetDisplayModeEx: Failed to enum display settings");
        return D3DERR_INVALIDCALL;
      }

      *pMode = ConvertDisplayMode(devMode);
    }

    return D3D_OK;
  }


  HRESULT D3D9SwapChainEx::Reset(
          D3DPRESENT_PARAMETERS* pPresentParams,
          D3DDISPLAYMODEEX*      pFullscreenDisplayMode) {
    D3D9DeviceLock lock = m_parent->LockDevice();

    HRESULT vrResetResult = ResetVRResources();
    if (FAILED(vrResetResult))
      return vrResetResult;

    HRESULT hr = D3D_OK;

    this->NormalizePresentParameters(pPresentParams);

    bool changeFullscreen = m_presentParams.Windowed != pPresentParams->Windowed;

    if (m_window != pPresentParams->hDeviceWindow) {
      m_window = pPresentParams->hDeviceWindow;
      m_displayRefreshRateDirty = true;
    }

    if (pPresentParams->Windowed) {
      if (changeFullscreen)
        this->LeaveFullscreenMode();
    }
    else {
      m_parent->NotifyFullscreen(m_window, true);

      if (changeFullscreen) {
        hr = this->EnterFullscreenMode(pPresentParams, pFullscreenDisplayMode);
        if (FAILED(hr))
          return hr;
      }

      D3D9WindowMessageFilter filter(m_window);

      if (!changeFullscreen) {
        hr = ChangeDisplayMode(pPresentParams, pFullscreenDisplayMode);
        if (FAILED(hr))
          return hr;

        wsi::updateFullscreenWindow(m_monitor, m_window, true);
      }
    }

    m_presentParams = *pPresentParams;

    if (changeFullscreen)
      SetGammaRamp(0, &m_ramp);

    UpdatePresentParameters();

    hr = CreateBackBuffers(m_presentParams.BackBufferCount, m_presentParams.Flags);
    if (FAILED(hr))
      return hr;

    return D3D_OK;
  }


  HRESULT D3D9SwapChainEx::WaitForVBlank() {
    static bool s_errorShown = false;

    if (!std::exchange(s_errorShown, true))
      Logger::warn("D3D9SwapChainEx::WaitForVBlank: Stub");

    return D3D_OK;
  }

  static bool validateGammaRamp(const WORD (&ramp)[256]) {
    if (ramp[0] >= ramp[std::size(ramp) - 1]) {
      Logger::warn("validateGammaRamp: ramp inverted or flat");
      return false;
    }

    for (size_t i = 1; i < std::size(ramp); i++) {
      if (ramp[i] < ramp[i - 1]) {
        Logger::warn("validateGammaRamp: ramp not monotonically increasing");
        return false;
      }
      if (ramp[i] - ramp[i - 1] >= UINT16_MAX / 2) {
        Logger::warn("validateGammaRamp: huuuge jump");
        return false;
      }
    }

    return true;
  }


  void    D3D9SwapChainEx::SetGammaRamp(
            DWORD         Flags,
      const D3DGAMMARAMP* pRamp) {
    D3D9DeviceLock lock = m_parent->LockDevice();

    if (unlikely(pRamp == nullptr))
      return;

    if (unlikely(!validateGammaRamp(pRamp->red)
              && !validateGammaRamp(pRamp->blue)
              && !validateGammaRamp(pRamp->green)))
      return;

    m_ramp = *pRamp;

    bool isIdentity = true;

    std::array<DxvkGammaCp, NumControlPoints> cp;
      
    for (uint32_t i = 0; i < NumControlPoints; i++) {
      uint16_t identity = MapGammaControlPoint(float(i) / float(NumControlPoints - 1));

      cp[i].r = pRamp->red[i];
      cp[i].g = pRamp->green[i];
      cp[i].b = pRamp->blue[i];
      cp[i].a = 0;

      isIdentity &= cp[i].r == identity
                 && cp[i].g == identity
                 && cp[i].b == identity;
    }

    if (!isIdentity && !m_presentParams.Windowed)
      m_blitter->setGammaRamp(NumControlPoints, cp.data());
    else
      m_blitter->setGammaRamp(0, nullptr);
  }


  void    D3D9SwapChainEx::GetGammaRamp(D3DGAMMARAMP* pRamp) {
    D3D9DeviceLock lock = m_parent->LockDevice();

    if (likely(pRamp != nullptr))
      *pRamp = m_ramp;
  }


  void    D3D9SwapChainEx::Invalidate(HWND hWindow) {
    if (!hWindow)
      hWindow = m_parent->GetWindow();

    auto entry = m_presenters.find(hWindow);

    if (entry != m_presenters.end()) {
      if (entry->second.presenter) {
        entry->second.presenter->destroyResources();
        entry->second.presenter = nullptr;

        if (m_presentParams.hDeviceWindow == hWindow)
          DestroyLatencyTracker();
      }

      if (m_wctx == &entry->second)
        m_wctx = nullptr;

      m_presenters.erase(entry);
    }
  }


  void D3D9SwapChainEx::SetCursorTexture(UINT Width, UINT Height, uint8_t* pCursorBitmap) {
      VkExtent2D cursorSize = { uint32_t(Width), uint32_t(Height) };

      m_blitter->setCursorTexture(
        cursorSize,
        VK_FORMAT_B8G8R8A8_SRGB,
        reinterpret_cast<void*>(pCursorBitmap));
  }


  void D3D9SwapChainEx::SetCursorPosition(int32_t X, int32_t Y, UINT Width, UINT Height) {
      VkOffset2D cursorPosition = { X, Y };
      VkExtent2D cursorSize     = { uint32_t(Width), uint32_t(Height) };

      VkRect2D   cursorRect     = { cursorPosition, cursorSize };

      m_parent->EmitCs([
        cBlitter = m_blitter,
        cRect    = cursorRect
      ] (DxvkContext* ctx) {
        cBlitter->setCursorPos(
          cRect);
      });
  }


  HRESULT D3D9SwapChainEx::SetDialogBoxMode(bool bEnableDialogs) {
    // https://docs.microsoft.com/en-us/windows/win32/api/d3d9/nf-d3d9-idirect3ddevice9-setdialogboxmode
    // The MSDN documentation says this will error out under many weird conditions.
    // However it doesn't appear to error at all in any of my tests of these
    // cases described in the documentation.
    return D3D_OK;
  }


  D3D9Surface* D3D9SwapChainEx::GetBackBuffer(UINT iBackBuffer) {
    if (iBackBuffer >= m_presentParams.BackBufferCount)
      return nullptr;

    return m_backBuffers[iBackBuffer].ptr();
  }


  void D3D9SwapChainEx::NormalizePresentParameters(D3DPRESENT_PARAMETERS* pPresentParams) {
    if (pPresentParams->hDeviceWindow == nullptr)
      pPresentParams->hDeviceWindow    = m_parent->GetWindow();

    pPresentParams->BackBufferCount    = std::max(pPresentParams->BackBufferCount, 1u);

    if (pPresentParams->Windowed) {
      wsi::getWindowSize(pPresentParams->hDeviceWindow,
        pPresentParams->BackBufferWidth  ? nullptr : &pPresentParams->BackBufferWidth,
        pPresentParams->BackBufferHeight ? nullptr : &pPresentParams->BackBufferHeight);
    }
    else {
      wsi::getMonitorClientSize(wsi::getDefaultMonitor(),
        pPresentParams->BackBufferWidth  ? nullptr : &pPresentParams->BackBufferWidth,
        pPresentParams->BackBufferHeight ? nullptr : &pPresentParams->BackBufferHeight);
    }

    if (pPresentParams->BackBufferFormat == D3DFMT_UNKNOWN)
      pPresentParams->BackBufferFormat = D3DFMT_X8R8G8B8;

    if (env::getEnvVar("DXVK_FORCE_WINDOWED") == "1")
      pPresentParams->Windowed         = TRUE;
  }


  void D3D9SwapChainEx::PresentImage(UINT SyncInterval, bool SkipMonitorPresent) {
    m_parent->EndFrame(m_latencyTracker);
    m_parent->Flush();

    if (m_latencyTracker)
      m_latencyTracker->notifyCpuPresentBegin(m_wctx->frameId + 1u);

    VkResult status = VK_SUCCESS;

    if (SkipMonitorPresent) {
      m_wctx->frameId += 1;
      m_wctx->frameLatencySignal->signal(m_wctx->frameId);

      if (m_latencyTracker)
        m_latencyTracker->notifyGpuPresentEnd(m_wctx->frameId);
    } else {
      Rc<DxvkImage> swapImage = m_backBuffers[0]->GetCommonTexture()->GetImage();
      Rc<DxvkImageView> swapImageView = m_backBuffers[0]->GetCommonTexture()->GetSampleView(false);

      PresenterSync sync = { };
      Rc<DxvkImage> backBuffer;

      status = m_wctx->presenter->acquireNextImage(sync, backBuffer);

      if (status >= 0 && status != VK_NOT_READY) {
        VkRect2D srcRect = {
          {  int32_t(m_srcRect.left),                    int32_t(m_srcRect.top)                    },
          { uint32_t(m_srcRect.right - m_srcRect.left), uint32_t(m_srcRect.bottom - m_srcRect.top) } };

        VkRect2D dstRect = {
          {  int32_t(m_dstRect.left),                    int32_t(m_dstRect.top)                    },
          { uint32_t(m_dstRect.right - m_dstRect.left), uint32_t(m_dstRect.bottom - m_dstRect.top) } };

        m_wctx->frameId += 1;

        DxvkImageViewKey viewInfo;
        viewInfo.viewType   = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.usage      = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        viewInfo.format     = backBuffer->info().format;
        viewInfo.aspects    = VK_IMAGE_ASPECT_COLOR_BIT;
        viewInfo.mipIndex   = 0u;
        viewInfo.mipCount   = 1u;
        viewInfo.layerIndex = 0u;
        viewInfo.layerCount = 1u;

        m_parent->EmitCs([
          cDevice         = m_device,
          cPresenter      = m_wctx->presenter,
          cBlitter        = m_blitter,
          cColorSpace     = m_colorspace,
          cSrcView        = swapImageView,
          cSrcRect        = srcRect,
          cDstView        = backBuffer->createView(viewInfo),
          cDstRect        = dstRect,
          cSync           = sync,
          cFrameId        = m_wctx->frameId,
          cLatency        = m_latencyTracker
        ] (DxvkContext* ctx) {
          if (cSrcView->image()->info().colorSpace != cColorSpace) {
            DxvkImageUsageInfo usage = { };
            usage.colorSpace = cColorSpace;

            ctx->ensureImageCompatibility(cSrcView->image(), usage);
          }

          auto contextObjects = ctx->beginExternalRendering();

          cBlitter->present(contextObjects, VkClearColorValue(),
            cDstView, cDstRect, cSrcView, cSrcRect);

          ctx->synchronizeWsi(cSync);
          ctx->flushCommandList(nullptr, nullptr);

          cDevice->presentImage(cPresenter, cLatency, cFrameId, 0, nullptr, nullptr);
        });

        m_parent->FlushCsChunk();
      }
    }

    if (m_latencyTracker) {
      if (status == VK_SUCCESS)
        m_latencyTracker->notifyCpuPresentEnd(m_wctx->frameId);
      else
        m_latencyTracker->discardTimings();
    }

    SyncFrameLatency();

    DxvkLatencyStats latencyStats = { };

    if (m_latencyTracker && status == VK_SUCCESS) {
      latencyStats = m_latencyTracker->getStatistics(m_wctx->frameId);
      m_latencyTracker->sleepAndBeginFrame(m_wctx->frameId + 1, std::abs(m_targetFrameRate));

      m_parent->BeginFrame(m_latencyTracker, m_wctx->frameId + 1u);
    }

    if (m_latencyHud)
      m_latencyHud->accumulateStats(latencyStats);

    // Rotate swap chain buffers so that the back
    // buffer at index 0 becomes the front buffer.
    uint32_t rotatingBufferCount = m_backBuffers.size();
    if (!SwapWithFrontBuffer() && m_parent->GetOptions()->extraFrontbuffer) {
      // The front buffer only exists for GetFrontBufferData
      // and the application cannot obserse buffer swapping in GetBackBuffer()
      rotatingBufferCount -= 1;
    }

    // Backbuffer 0 is the one that gets copied to the Vulkan swapchain backbuffer.
    // => m_backBuffers[1] is the next one that gets presented
    // and the currente m_backBuffers[0] ends up at the end of the vector.
    for (uint32_t i = 1; i < rotatingBufferCount; i++)
      m_backBuffers[i]->Swap(m_backBuffers[i - 1].ptr());

    m_parent->m_dirty.set(D3D9DeviceDirtyFlag::Framebuffer);
  }


  bool D3D9SwapChainEx::SubmitVRFrame(
          const Rc<DxvkImage>& sourceImage,
          D3D9DeviceLock&      deviceLock,
          VrPresentDiagnostic& diagnostic) {
    std::unique_lock<std::mutex> vrSubmitLock(m_vrSubmitMutex);

    const DxvkImageCreateInfo& sourceInfo = sourceImage->info();
    if (sourceInfo.type != VK_IMAGE_TYPE_2D || sourceInfo.numLayers != 1) {
      diagnostic.skipReason = "unsupported D3D9 backbuffer image shape";
      VrInstance::s_instance.setLastError(diagnostic.skipReason);
      Logger::warn(str::format("OpenVR: ", diagnostic.skipReason));
      return false;
    }

    try {
      if (!m_vrSubmitImages[0]
       || !m_vrSubmitImages[1]
       || m_vrSubmitImages[0]->info().format != VK_FORMAT_R8G8B8A8_UNORM
       || m_vrSubmitImages[0]->info().extent != sourceInfo.extent
       || m_vrSubmitImages[1]->info().format != VK_FORMAT_R8G8B8A8_UNORM
       || m_vrSubmitImages[1]->info().extent != sourceInfo.extent) {
        DxvkImageCreateInfo imageInfo;
        imageInfo.type = VK_IMAGE_TYPE_2D;
        imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
        imageInfo.sampleCount = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.extent = sourceInfo.extent;
        imageInfo.numLayers = 1;
        imageInfo.mipLevels = 1;
        imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                        | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                        | VK_IMAGE_USAGE_SAMPLED_BIT
                        | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        imageInfo.stages = VK_PIPELINE_STAGE_TRANSFER_BIT
                         | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                         | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        imageInfo.access = VK_ACCESS_TRANSFER_READ_BIT
                         | VK_ACCESS_TRANSFER_WRITE_BIT
                         | VK_ACCESS_SHADER_READ_BIT
                         | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
                         | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        imageInfo.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        imageInfo.shared = VK_FALSE;
        imageInfo.debugName = "EZ2VR left submission image";
        m_vrSubmitImages[0] = m_device->createImage(
          imageInfo, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

        imageInfo.debugName = "EZ2VR right submission image";
        m_vrSubmitImages[1] = m_device->createImage(
          imageInfo, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        m_vrImageRecreationCount += 1;
      }

      Rc<DxvkImage> leftImage = m_vrSubmitImages[0];
      Rc<DxvkImage> rightImage = m_vrSubmitImages[1];
      m_parent->EmitCs([
        cLeft = leftImage,
        cRight = rightImage,
        cSource = sourceImage
      ] (DxvkContext* context) {
        VkImageSubresourceRange subresources = {
          VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        DxvkImageViewKey dstKey = { };
        dstKey.viewType = VK_IMAGE_VIEW_TYPE_2D;
        dstKey.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        dstKey.format = VK_FORMAT_R8G8B8A8_UNORM;
        dstKey.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
        dstKey.mipCount = 1;
        dstKey.layerCount = 1;

        DxvkImageViewKey srcKey = { };
        srcKey.viewType = VK_IMAGE_VIEW_TYPE_2D;
        srcKey.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        srcKey.format = cSource->info().format;
        srcKey.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
        srcKey.mipCount = 1;
        srcKey.layerCount = 1;

        VkOffset3D srcOffsets[] = {
          { 0, 0, 0 },
          { int32_t(cSource->info().extent.width), int32_t(cSource->info().extent.height), 1 },
        };
        VkOffset3D dstOffsets[] = {
          { 0, 0, 0 },
          { int32_t(cLeft->info().extent.width), int32_t(cLeft->info().extent.height), 1 },
        };

        context->blitImageView(cLeft->createView(dstKey), dstOffsets,
          cSource->createView(srcKey), srcOffsets, VK_FILTER_NEAREST);
        context->transformImage(cLeft, subresources,
          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        context->blitImageView(cRight->createView(dstKey), dstOffsets,
          cSource->createView(srcKey), srcOffsets, VK_FILTER_NEAREST);
        context->transformImage(cRight, subresources,
          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      });

      m_parent->Flush();
      m_parent->SynchronizeCsThread(DxvkCsThread::SynchronizeAll);

      deviceLock = D3D9DeviceLock();
      bool submitted = false;
      try {
        submitted = VrInstance::s_instance.submitTexture(
          m_device, leftImage, rightImage, nullptr, true, m_vrImageRecreationCount, diagnostic);
      } catch (...) {
        vrSubmitLock.unlock();
        deviceLock = m_parent->LockDevice();
        throw;
      }
      vrSubmitLock.unlock();
      deviceLock = m_parent->LockDevice();
      return submitted;
    } catch (const DxvkError& error) {
      if (diagnostic.leftCode < 0)
        diagnostic.skipReason = "failed to prepare or submit the D3D9 backbuffer (see error below)";
      VrInstance::s_instance.setLastError(error.message().c_str());
      Logger::err(str::format("OpenVR: failed to prepare the D3D9 backbuffer: ", error.message()));
      return false;
    }
  }


  static Rc<DxvkImage> CreateVRMenuImage(const Rc<DxvkDevice>& device, VkExtent3D extent, const char* name) {
    DxvkImageCreateInfo info = { };
    info.type = VK_IMAGE_TYPE_2D;
    info.format = VK_FORMAT_R8G8B8A8_UNORM;
    info.sampleCount = VK_SAMPLE_COUNT_1_BIT;
    info.extent = extent;
    info.numLayers = 1;
    info.mipLevels = 1;
    info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
               | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    info.stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    info.access = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT
                | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
                | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    info.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    info.debugName = name;
    return device->createImage(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  }


  Rc<DxvkImage> D3D9SwapChainEx::PrepareVRMenuFrame(D3D9CommonTexture* backBuffer, bool keyed) {
    Rc<DxvkImage> source = backBuffer->GetImage();
    const auto extent = source->info().extent;
    Rc<DxvkImage> resolve;
    if (source->info().sampleCount != VK_SAMPLE_COUNT_1_BIT) {
      resolve = backBuffer->GetResolveImage();
      if (!resolve)
        throw DxvkError("OpenVR menu: could not resolve the multisampled backbuffer");
    }

    if (!m_vrOverlayImage || m_vrOverlayImage->info().extent != extent) {
      VrInstance::s_instance.releaseMenuTexture(m_vrOverlayImage);
      m_vrOverlayImage = CreateVRMenuImage(m_device, extent, "EZ2VR menu overlay image");
      ++m_vrImageRecreationCount;
    }

    m_parent->EmitCs([destination = m_vrOverlayImage, source, resolve, extent, keyed] (DxvkContext* context) {
      if (resolve) {
        VkImageResolve region = { };
        region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        region.dstSubresource = region.srcSubresource;
        region.extent = extent;
        context->resolveImage(resolve, source, region, VK_FORMAT_UNDEFINED,
          VK_RESOLVE_MODE_AVERAGE_BIT, VK_RESOLVE_MODE_NONE);
      }

      const auto& input = resolve ? resolve : source;
      DxvkImageViewKey view = { };
      view.viewType = VK_IMAGE_VIEW_TYPE_2D;
      view.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
      view.mipCount = 1;
      view.layerCount = 1;
      view.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
      view.format = input->info().format;
      auto srcView = input->createView(view);
      view.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
      view.format = destination->info().format;
      VkOffset3D offsets[] = { { 0, 0, 0 }, { int32_t(extent.width), int32_t(extent.height), 1 } };
      auto dstView = destination->createView(view);
      context->blitImageView(dstView, offsets, srcView, offsets, VK_FILTER_NEAREST,
        keyed ? DxvkBlitAlphaMode::Ez2MenuKey : DxvkBlitAlphaMode::Opaque);
      context->transformImage(destination, destination->getAvailableSubresources(),
        dstView->getLayout(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    });
    return m_vrOverlayImage;
  }


  void D3D9SwapChainEx::EnsureVRNeutralEyes(VkExtent3D extent) {
    if (m_vrNeutralImages[0] && m_vrNeutralImages[1]
     && m_vrNeutralImages[0]->info().extent == extent)
      return;

    std::array<Rc<DxvkImage>, 2> eyes = {
      CreateVRMenuImage(m_device, extent, "EZ2VR neutral left eye"),
      CreateVRMenuImage(m_device, extent, "EZ2VR neutral right eye")
    };
    m_parent->EmitCs([eyes] (DxvkContext* context) {
      for (const auto& eye : eyes) {
        context->initImage(eye, VK_IMAGE_LAYOUT_UNDEFINED);
        context->transformImage(eye, eye->getAvailableSubresources(),
          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      }
    });
    m_vrNeutralImages = std::move(eyes);
    ++m_vrImageRecreationCount;
  }


  bool D3D9SwapChainEx::CaptureVRImage(
          D3D9CommonTexture* sourceTexture,
          int               eye,
          uint32_t          srcWidth,
          uint32_t          srcHeight,
          bool              isBackBuffer) {
    if (!sourceTexture || (eye != 0 && eye != 1))
      return false;

    Rc<DxvkImage> sourceImage = sourceTexture->GetImage();
    if (!sourceImage) {
      VrInstance::s_instance.setLastError("Active D3D9 render target has no Vulkan image");
      return false;
    }

    Rc<DxvkImage> resolveImage;
    if (sourceImage->info().sampleCount != VK_SAMPLE_COUNT_1_BIT) {
      resolveImage = sourceTexture->GetResolveImage();
      if (!resolveImage) {
        VrInstance::s_instance.setLastError("Could not resolve multisampled eye render target");
        return false;
      }
    }
    const Rc<DxvkImage> copySource = resolveImage ? resolveImage : sourceImage;
    const DxvkImageCreateInfo& sourceInfo = copySource->info();
    const DxvkImageCreateInfo& activeRTInfo = sourceImage->info();
    if (sourceInfo.type != VK_IMAGE_TYPE_2D || sourceInfo.numLayers != 1) {
      VrInstance::s_instance.setLastError("Unsupported D3D9 eye render target image shape");
      return false;
    }

    const VkExtent3D textureExtent = sourceTexture->GetExtent();
    const uint32_t captureWidth = std::min(
      srcWidth ? srcWidth : textureExtent.width,
      std::min(textureExtent.width, sourceInfo.extent.width));
    const uint32_t captureHeight = std::min(
      srcHeight ? srcHeight : textureExtent.height,
      std::min(textureExtent.height, sourceInfo.extent.height));
    if (!captureWidth || !captureHeight) {
      VrInstance::s_instance.setLastError("Active D3D9 eye render target has an empty capture rectangle");
      return false;
    }

    std::lock_guard<std::mutex> vrSubmitLock(m_vrSubmitMutex);
    Rc<DxvkImage>& eyeImage = m_vrCaptureImages[eye];
    if (!eyeImage
     || eyeImage->info().format != VK_FORMAT_R8G8B8A8_UNORM
     || eyeImage->info().extent.width != captureWidth
     || eyeImage->info().extent.height != captureHeight
     || eyeImage->info().extent.depth != 1) {
      DxvkImageCreateInfo imageInfo;
      imageInfo.type = VK_IMAGE_TYPE_2D;
      imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
      imageInfo.sampleCount = VK_SAMPLE_COUNT_1_BIT;
      imageInfo.extent = VkExtent3D{ captureWidth, captureHeight, 1 };
      imageInfo.numLayers = 1;
      imageInfo.mipLevels = 1;
      imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT
                      | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                      | VK_IMAGE_USAGE_SAMPLED_BIT
                      | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
      imageInfo.stages = VK_PIPELINE_STAGE_TRANSFER_BIT
                       | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                       | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
      imageInfo.access = VK_ACCESS_TRANSFER_READ_BIT
                       | VK_ACCESS_TRANSFER_WRITE_BIT
                       | VK_ACCESS_SHADER_READ_BIT
                       | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
                       | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
      imageInfo.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      imageInfo.shared = VK_FALSE;
      imageInfo.debugName = eye == 0
        ? "EZ2VR left eye transfer image"
        : "EZ2VR right eye transfer image";
      eyeImage = m_device->createImage(
        imageInfo, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      m_vrImageRecreationCount += 1;
    }

    Rc<DxvkImage> destinationImage = eyeImage;
    Rc<DxvkImage> resolveSource = resolveImage;
    Rc<DxvkImage> multisampledSource = sourceImage;
    m_parent->EmitCs([
      cDestination = destinationImage,
      cSource = copySource,
      cResolveSource = resolveSource,
      cMultisampledSource = multisampledSource,
      cCaptureWidth = captureWidth,
      cCaptureHeight = captureHeight
    ] (DxvkContext* context) {
      VkImageSubresourceRange subresources = {
        VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
      if (cResolveSource) {
        VkImageResolve resolveRegion = { };
        resolveRegion.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        resolveRegion.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        resolveRegion.extent = cMultisampledSource->info().extent;
        context->resolveImage(cResolveSource, cMultisampledSource,
          resolveRegion, VK_FORMAT_UNDEFINED,
          VK_RESOLVE_MODE_AVERAGE_BIT, VK_RESOLVE_MODE_NONE);
      }

      DxvkImageViewKey dstKey = { };
      dstKey.viewType = VK_IMAGE_VIEW_TYPE_2D;
      dstKey.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
      dstKey.format = VK_FORMAT_R8G8B8A8_UNORM;
      dstKey.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
      dstKey.mipCount = 1;
      dstKey.layerCount = 1;

      DxvkImageViewKey srcKey = { };
      srcKey.viewType = VK_IMAGE_VIEW_TYPE_2D;
      srcKey.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
      srcKey.format = cSource->info().format;
      srcKey.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
      srcKey.mipCount = 1;
      srcKey.layerCount = 1;

      VkOffset3D srcOffsets[] = {
        { 0, 0, 0 },
        { int32_t(cCaptureWidth), int32_t(cCaptureHeight), 1 },
      };
      VkOffset3D dstOffsets[] = {
        { 0, 0, 0 },
        { int32_t(cCaptureWidth), int32_t(cCaptureHeight), 1 },
      };

      context->blitImageView(cDestination->createView(dstKey), dstOffsets,
        cSource->createView(srcKey), srcOffsets, VK_FILTER_NEAREST);
      context->transformImage(cDestination, subresources,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    });

    m_parent->Flush();
    m_parent->SynchronizeCsThread(DxvkCsThread::SynchronizeAll);
    m_eyeCapturedThisFrame[eye] = true;

    VkImage sourceHandle = sourceImage->handle();
    uint64_t imageHandle = 0;
    static_assert(sizeof(sourceHandle) <= sizeof(imageHandle), "Unexpected VkImage handle size");
    std::memcpy(&imageHandle, &sourceHandle, sizeof(sourceHandle));
    const VrCaptureSourceInfo previous = m_vrCaptureSourceInfo[eye];
    const bool changed = !previous.valid
      || previous.extent.width != activeRTInfo.extent.width
      || previous.extent.height != activeRTInfo.extent.height
      || previous.extent.depth != activeRTInfo.extent.depth
      || previous.format != activeRTInfo.format
      || previous.image != sourceHandle
      || previous.isBackBuffer != isBackBuffer;
    m_vrCaptureSourceInfo[eye] = {
      activeRTInfo.extent, activeRTInfo.format, sourceHandle, isBackBuffer, true };
    if (m_vrPresentFrameCount < 5 || changed) {
      Logger::info(str::format(
        "OpenVR frame ", m_vrPresentFrameCount + 1,
        " capture eye=", eye,
        " RenderTarget[0]=", isBackBuffer ? "swapchain backbuffer" : "offscreen texture",
        " VkImage extent(texW,texH)=", activeRTInfo.extent.width, "x", activeRTInfo.extent.height,
        " captureRect=", captureWidth, "x", captureHeight,
        " VkFormat=", static_cast<uint32_t>(activeRTInfo.format),
        " VkImage=", imageHandle,
        " CaptureActiveRT(0)=", m_eyeCapturedThisFrame[0] ? "hit" : "miss",
        " CaptureActiveRT(1)=", m_eyeCapturedThisFrame[1] ? "hit" : "miss",
        " bothBeforePresent=",
          m_eyeCapturedThisFrame[0] && m_eyeCapturedThisFrame[1] ? "yes" : "no"));
    }
    return true;
  }


  bool D3D9SwapChainEx::SubmitCapturedVRFrame(
          const Rc<DxvkImage>& leftImage,
          const Rc<DxvkImage>& rightImage,
          const Rc<DxvkImage>& menuImage,
          bool                 allowImplicitPoseWait,
          D3D9DeviceLock&      deviceLock,
          VrPresentDiagnostic& diagnostic) {
    bool submitted = false;
    try {
      {
        std::lock_guard<std::mutex> vrSubmitLock(m_vrSubmitMutex);
        m_parent->Flush();
        m_parent->SynchronizeCsThread(DxvkCsThread::SynchronizeAll);

        deviceLock = D3D9DeviceLock();
        submitted = VrInstance::s_instance.submitTexture(
          m_device, leftImage, rightImage, menuImage, allowImplicitPoseWait,
          m_vrImageRecreationCount, diagnostic);
      }
    } catch (...) {
      deviceLock = m_parent->LockDevice();
      throw;
    }
    deviceLock = m_parent->LockDevice();
    return submitted;
  }


  HRESULT D3D9SwapChainEx::ResetVRResources() {
    std::lock_guard<std::mutex> vrSubmitLock(m_vrSubmitMutex);
    VrInstance::s_instance.markMenuBackbuffer(EZ2VR_MENU_HIDDEN);
    if (!m_vrSubmitImages[0] && !m_vrSubmitImages[1]
     && !m_vrCaptureImages[0] && !m_vrCaptureImages[1]
     && !m_vrNeutralImages[0] && !m_vrOverlayImage
     && !m_eyeCapturedThisFrame[0] && !m_eyeCapturedThisFrame[1]) {
      m_vrCaptureSourceInfo = { };
      m_vrPresentFrameCount = 0;
      m_hadStereoFrame = false;
      m_missedStereoFrames = 0;
      return D3D_OK;
    }

    m_parent->Flush();
    m_parent->SynchronizeCsThread(DxvkCsThread::SynchronizeAll);
    const VkResult idleResult = m_device->waitForIdle();
    if (idleResult != VK_SUCCESS) {
      Logger::err(str::format(
        "OpenVR: failed to drain device before clearing eye images: ", idleResult));
      return D3DERR_DEVICELOST;
    }

    VrInstance::s_instance.releaseMenuTexture(m_vrOverlayImage);
    m_vrOverlayImage = nullptr;
    m_vrNeutralImages = { };
    m_vrSubmitImages = { };
    m_vrCaptureImages = { };
    m_eyeCapturedThisFrame = { false, false };
    m_vrCaptureSourceInfo = { };
    m_vrPresentFrameCount = 0;
    m_hadStereoFrame = false;
    m_missedStereoFrames = 0;
    m_stereoMissWarningCount = 0;
    return D3D_OK;
  }


  Rc<Presenter> D3D9SwapChainEx::CreatePresenter(HWND Window, Rc<sync::Signal> Signal) {
    PresenterDesc presenterDesc;
    presenterDesc.deferSurfaceCreation = m_parent->GetOptions()->deferSurfaceCreation;

    Rc<Presenter> presenter = new Presenter(m_device, Signal, presenterDesc, [
      cDevice = m_device,
      cWindow = Window
    ] (VkSurfaceKHR* surface) {
      auto vki = cDevice->adapter()->vki();

      return wsi::createSurface(cWindow,
        vki->getLoaderProc(),
        vki->instance(),
        surface);
    });

    presenter->setSurfaceExtent(m_swapchainExtent);
    presenter->setSurfaceFormat(GetSurfaceFormat());

    if (m_hdrMetadata)
      presenter->setHdrMetadata(*m_hdrMetadata);

    return presenter;
  }


  void D3D9SwapChainEx::DestroyBackBuffers() {
    {
      std::lock_guard<std::mutex> vrSubmitLock(m_vrSubmitMutex);
      m_eyeCapturedThisFrame = { false, false };
      m_hadStereoFrame = false;
      m_missedStereoFrames = 0;
    }

    for (auto& backBuffer : m_backBuffers)
      backBuffer->ClearContainer();

    m_backBuffers.clear();
  }


  bool D3D9SwapChainEx::UpdateWindowCtx() {
    if (!m_window)
      return false;

    auto entry = m_presenters.find(m_window);

    if (entry == m_presenters.end()) {
      entry = m_presenters.emplace(
        std::piecewise_construct,
        std::forward_as_tuple(m_window),
        std::forward_as_tuple()).first;

      entry->second.frameLatencySignal = new sync::Fence(entry->second.frameId);
      entry->second.presenter = CreatePresenter(m_window, entry->second.frameLatencySignal);

      if (m_presentParams.hDeviceWindow == m_window && m_latencyTracking)
        m_latencyTracker = m_device->createLatencyTracker(entry->second.presenter);
    }

    m_wctx = &entry->second;
    return true;
  }


  HRESULT D3D9SwapChainEx::CreateBackBuffers(uint32_t NumBackBuffers, DWORD Flags) {
    // Explicitly destroy current swap image before
    // creating a new one to free up resources
    DestroyBackBuffers();

    const uint32_t frontBufferCount = (SwapWithFrontBuffer() || m_parent->GetOptions()->extraFrontbuffer) ? 1 : 0;
    const uint32_t bufferCount = NumBackBuffers + frontBufferCount;

    m_backBuffers.reserve(bufferCount);

    // Create new back buffer
    D3D9_COMMON_TEXTURE_DESC desc;
    desc.Width              = std::max(m_presentParams.BackBufferWidth,  1u);
    desc.Height             = std::max(m_presentParams.BackBufferHeight, 1u);
    desc.Depth              = 1;
    desc.MipLevels          = 1;
    desc.ArraySize          = 1;
    desc.Format             = EnumerateFormat(m_presentParams.BackBufferFormat);
    desc.MultiSample        = m_presentParams.MultiSampleType;
    desc.MultisampleQuality = m_presentParams.MultiSampleQuality;
    desc.Pool               = D3DPOOL_DEFAULT;
    desc.Usage              = D3DUSAGE_RENDERTARGET;
    desc.Discard            = FALSE;
    desc.IsBackBuffer       = TRUE;
    // The texture will get sampled for presentation.
    desc.IsAttachmentOnly   = FALSE;
    // we cannot respect D3DPRESENTFLAG_LOCKABLE_BACKBUFFER here because
    // we might need to lock for the BlitGDI fallback path
    desc.IsLockable         = true;

    const bool isExtended = m_parent->IsD3DCompatibile(D3DCompatibility::D3D9Ex);

    for (uint32_t i = 0; i < bufferCount; i++) {
      D3D9Surface* surface;
      try {
        surface = new D3D9Surface(m_parent, &desc, isExtended, this, nullptr);
        m_parent->IncrementLosableCounter();
      } catch (const DxvkError& e) {
        DestroyBackBuffers();
        Logger::err(e.message());
        return D3DERR_OUTOFVIDEOMEMORY;
      }

      m_backBuffers.emplace_back(surface);
    }

    // Initialize the image so that we can use it. Clearing
    // to black prevents garbled output for the first frame.
    small_vector<Rc<DxvkImage>, 4> images;

    for (size_t i = 0; i < m_backBuffers.size(); i++)
      images.push_back(m_backBuffers[i]->GetCommonTexture()->GetImage());

    m_parent->InjectCs([
      cImages = std::move(images)
    ] (DxvkContext* ctx) {
      for (size_t i = 0; i < cImages.size(); i++) {
        ctx->initImage(cImages[i], VK_IMAGE_LAYOUT_UNDEFINED);
      }
    });

    return D3D_OK;
  }


  void D3D9SwapChainEx::CreateBlitter() {
    Rc<hud::Hud> hud = hud::Hud::createHud(m_device);

    if (hud) {
      m_apiHud = hud->addItem<hud::HudClientApiItem>("api", 1, GetApiName());

      if (m_latencyTracking)
        m_latencyHud = hud->addItem<hud::HudLatencyItem>("latency", 4);

      hud->addItem<hud::HudSWVPState>("swvp", -1, m_parent);

#ifdef DXVK_USE_UNMAPPABLE_MEMORY
      hud->addItem<hud::HudTextureMemory>("memory", -1, m_parent);
#endif
    }

    m_blitter = new DxvkSwapchainBlitter(m_device, std::move(hud));
  }


  void D3D9SwapChainEx::InitRamp() {
    for (uint32_t i = 0; i < NumControlPoints; i++) {
      DWORD identity = DWORD(MapGammaControlPoint(float(i) / float(NumControlPoints - 1)));

      m_ramp.red[i]   = identity;
      m_ramp.green[i] = identity;
      m_ramp.blue[i]  = identity;
    }
  }


  void D3D9SwapChainEx::DestroyLatencyTracker() {
    if (!m_latencyTracker)
      return;

    m_parent->InjectCs([
      cTracker = std::move(m_latencyTracker)
    ] (DxvkContext* ctx) {
      ctx->endLatencyTracking(cTracker);
    });
  }


  void D3D9SwapChainEx::UpdateTargetFrameRate(uint32_t SyncInterval) {
    double frameRate = double(m_parent->GetOptions()->maxFrameRate);

    if (frameRate != -1.0) {
      if (frameRate == 0.0 && SyncInterval) {
        bool engageLimiter = SyncInterval > 1u || m_monitor ||
          m_device->config().latencySleep == Tristate::True;

        if (engageLimiter)
          frameRate = -m_displayRefreshRate / double(SyncInterval);
      }

      m_wctx->presenter->setFrameRateLimit(frameRate, GetActualFrameLatency());
      m_targetFrameRate = frameRate;
    }
  }


  void D3D9SwapChainEx::SyncFrameLatency() {
    // Wait for the sync event so that we respect the maximum frame latency
    m_wctx->frameLatencySignal->wait(m_wctx->frameId - GetActualFrameLatency());
  }

  uint32_t D3D9SwapChainEx::GetActualFrameLatency() {
    uint32_t maxFrameLatency = m_parent->GetFrameLatency();

    if (m_frameLatencyCap)
      maxFrameLatency = std::min(maxFrameLatency, m_frameLatencyCap);

    maxFrameLatency = std::min(maxFrameLatency, m_presentParams.BackBufferCount + 1);
    return maxFrameLatency;
  }


  VkSurfaceFormatKHR D3D9SwapChainEx::GetSurfaceFormat() {
    D3D9Format format = EnumerateFormat(m_presentParams.BackBufferFormat);

    switch (format) {
      default:
        Logger::warn(str::format("D3D9SwapChainEx: Unexpected format: ", format));
        [[fallthrough]];

      case D3D9Format::A8R8G8B8:
      case D3D9Format::X8R8G8B8:
        return { VK_FORMAT_B8G8R8A8_UNORM, m_colorspace };

      case D3D9Format::A8B8G8R8:
      case D3D9Format::X8B8G8R8:
        return { VK_FORMAT_R8G8B8A8_UNORM, m_colorspace };

      case D3D9Format::A2R10G10B10:
        return { VK_FORMAT_A2R10G10B10_UNORM_PACK32, m_colorspace };

      case D3D9Format::A2B10G10R10:
        return { VK_FORMAT_A2B10G10R10_UNORM_PACK32, m_colorspace };

      case D3D9Format::X1R5G5B5:
      case D3D9Format::A1R5G5B5:
        return { VK_FORMAT_A1R5G5B5_UNORM_PACK16, m_colorspace };

      case D3D9Format::R5G6B5:
        return { VK_FORMAT_R5G6B5_UNORM_PACK16, m_colorspace };

      case D3D9Format::A16B16G16R16F: {
        if (!m_parent->HasFormatsUnlocked()) {
          Logger::warn(str::format("D3D9SwapChainEx: Unexpected format: ", format));
          return VkSurfaceFormatKHR { };
        }

        return { VK_FORMAT_R16G16B16A16_SFLOAT, m_colorspace };
      }
    }
  }


  void D3D9SwapChainEx::UpdateWindowedRefreshRate() {
    // Ignore call if we are in fullscreen mode and
    // know the active display mode already anyway
    if (!m_displayRefreshRateDirty || m_monitor)
      return;

    m_displayRefreshRate = 0.0;
    m_displayRefreshRateDirty = false;

    HMONITOR monitor = wsi::getWindowMonitor(m_window);

    if (!monitor)
      return;

    wsi::WsiMode mode = { };

    if (!wsi::getCurrentDisplayMode(monitor, &mode))
      return;

    if (mode.refreshRate.denominator) {
      m_displayRefreshRate = double(mode.refreshRate.numerator)
                           / double(mode.refreshRate.denominator);
    }
  }


  HRESULT D3D9SwapChainEx::EnterFullscreenMode(
          D3DPRESENT_PARAMETERS* pPresentParams,
    const D3DDISPLAYMODEEX*      pFullscreenDisplayMode) {    
    if (FAILED(ChangeDisplayMode(pPresentParams, pFullscreenDisplayMode))) {
      Logger::err("D3D9: EnterFullscreenMode: Failed to change display mode");
      return D3DERR_INVALIDCALL;
    }

    // Testing shows we shouldn't hook WM_NCCALCSIZE but we shouldn't change
    // windows style either.
    //
    // Some games restore window styles after we have changed it, so hooking is
    // also required. Doing it will allow us to create fullscreen windows
    // regardless of their style and it also appears to work on Windows.
    HookWindowProc(m_window, this);

    D3D9WindowMessageFilter filter(m_window);
    
    m_monitor = wsi::getDefaultMonitor();

    wsi::saveWindowState(m_window, &m_windowState, true);

    if (!wsi::enterFullscreenMode(m_monitor, m_window, &m_windowState, true)) {
        Logger::err("D3D9: EnterFullscreenMode: Failed to enter fullscreen mode");
        return D3DERR_INVALIDCALL;
    }
    
    m_parent->NotifyFullscreen(m_window, true);
    
    return D3D_OK;
  }
  
  
  HRESULT D3D9SwapChainEx::LeaveFullscreenMode() {
    if (!wsi::isWindow(m_window))
      return D3DERR_INVALIDCALL;
    
    if (FAILED(RestoreDisplayMode(m_monitor)))
      Logger::warn("D3D9: LeaveFullscreenMode: Failed to restore display mode");
    
    m_monitor = nullptr;

    ResetWindowProc(m_window);
    
    if (!wsi::leaveFullscreenMode(m_window, &m_windowState)) {
      Logger::err("D3D9: LeaveFullscreenMode: Failed to exit fullscreen mode");
      return D3DERR_NOTAVAILABLE;
    }
    wsi::restoreWindowState(m_window, &m_windowState, false);

    m_parent->NotifyFullscreen(m_window, false);
    
    return D3D_OK;
  }
  
  
  HRESULT D3D9SwapChainEx::ChangeDisplayMode(
          D3DPRESENT_PARAMETERS* pPresentParams,
    const D3DDISPLAYMODEEX*      pFullscreenDisplayMode) {
    D3DDISPLAYMODEEX mode;

    if (pFullscreenDisplayMode) {
      mode = *pFullscreenDisplayMode;
    } else {
      mode.Width            = pPresentParams->BackBufferWidth;
      mode.Height           = pPresentParams->BackBufferHeight;
      mode.Format           = pPresentParams->BackBufferFormat;
      mode.RefreshRate      = pPresentParams->FullScreen_RefreshRateInHz;
      mode.ScanLineOrdering = D3DSCANLINEORDERING_PROGRESSIVE;
      mode.Size             = sizeof(D3DDISPLAYMODEEX);
    }

    wsi::WsiMode wsiMode = ConvertDisplayMode(mode);
    
    HMONITOR monitor = wsi::getDefaultMonitor();

    if (!wsi::setWindowMode(monitor, m_window, &m_windowState, wsiMode))
      return D3DERR_NOTAVAILABLE;

    m_displayRefreshRate = 0.0;

    if (wsi::getCurrentDisplayMode(monitor, &wsiMode)) {
      m_displayRefreshRate = double(wsiMode.refreshRate.numerator)
                           / double(wsiMode.refreshRate.denominator);
    }

    m_displayRefreshRateDirty = false;
    return D3D_OK;
  }
  
  
  HRESULT D3D9SwapChainEx::RestoreDisplayMode(HMONITOR hMonitor) {
    if (hMonitor == nullptr)
      return D3DERR_INVALIDCALL;
    
    if (!wsi::restoreDisplayMode())
      return D3DERR_NOTAVAILABLE;

    m_displayRefreshRateDirty = true;
    return D3D_OK;
  }

  void D3D9SwapChainEx::UpdatePresentRegion(const RECT* pSourceRect, const RECT* pDestRect) {
    const bool isWindowed = m_presentParams.Windowed;

    // Tests show that present regions are ignored in fullscreen

    if (pSourceRect == nullptr || !isWindowed) {
      m_srcRect.top    = 0;
      m_srcRect.left   = 0;
      m_srcRect.right  = m_presentParams.BackBufferWidth;
      m_srcRect.bottom = m_presentParams.BackBufferHeight;
    } else {
      m_srcRect = *pSourceRect;
    }
    
    UINT width, height;
    wsi::getWindowSize(m_window, &width, &height);

    RECT dstRect;
    if (pDestRect == nullptr || !isWindowed) {
      // TODO: Should we hook WM_SIZE message for this?
      dstRect.top    = 0;
      dstRect.left   = 0;
      dstRect.right  = LONG(width);
      dstRect.bottom = LONG(height);
    } else {
      dstRect = *pDestRect;
    }

    m_partialCopy =
       dstRect.left != 0
    || dstRect.top != 0
    || dstRect.right  - dstRect.left != LONG(width)
    || dstRect.bottom - dstRect.top  != LONG(height);

    m_swapchainExtent = { width, height };
    m_dstRect = dstRect;
  }

  void D3D9SwapChainEx::UpdatePresentParameters() {
    if (m_wctx) {
      m_wctx->presenter->setSurfaceExtent(m_swapchainExtent);
      m_wctx->presenter->setSurfaceFormat(GetSurfaceFormat());
    }
  }

  VkExtent2D D3D9SwapChainEx::GetPresentExtent() {
    return m_swapchainExtent;
  }


  std::string D3D9SwapChainEx::GetApiName() {
    if (m_parent->Is9On12Device())
      return m_parent->IsD3DCompatibile(D3DCompatibility::D3D9Ex) ? "D3D9ExOn12" : "D3D9On12";

    return m_parent->IsD3DCompatibile(D3DCompatibility::D3D8) ? "D3D8" :
           m_parent->IsD3DCompatibile(D3DCompatibility::D3D9Ex) ? "D3D9Ex" : "D3D9";
  }


  bool D3D9SwapChainEx::IsDeviceReset(D3D9WindowContext* wctx) {
    uint32_t counter = m_parent->GetResetCounter();

    if (counter == wctx->deviceResetCounter)
      return false;

    wctx->deviceResetCounter = counter;
    return true;
  }


  D3D9VkExtSwapchain::D3D9VkExtSwapchain(D3D9SwapChainEx *pSwapChain)
    : m_swapchain(pSwapChain) {

  }
  
  ULONG STDMETHODCALLTYPE D3D9VkExtSwapchain::AddRef() {
    return m_swapchain->AddRef();
  }
  
  ULONG STDMETHODCALLTYPE D3D9VkExtSwapchain::Release() {
    return m_swapchain->Release();
  }
  
  HRESULT STDMETHODCALLTYPE D3D9VkExtSwapchain::QueryInterface(
          REFIID                  riid,
          void**                  ppvObject) {
    return m_swapchain->QueryInterface(riid, ppvObject);
  }

  BOOL STDMETHODCALLTYPE D3D9VkExtSwapchain::CheckColorSpaceSupport(
          VkColorSpaceKHR           ColorSpace) {
    return m_swapchain->m_wctx->presenter->supportsColorSpace(ColorSpace);
  }

  HRESULT STDMETHODCALLTYPE D3D9VkExtSwapchain::SetColorSpace(
          VkColorSpaceKHR           ColorSpace) {
    if (!CheckColorSpaceSupport(ColorSpace))
      return D3DERR_INVALIDCALL;
    
    m_swapchain->m_colorspace = ColorSpace;

    if (m_swapchain->m_wctx)
      m_swapchain->m_wctx->presenter->setSurfaceFormat(m_swapchain->GetSurfaceFormat());

    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE D3D9VkExtSwapchain::SetHDRMetaData(
    const VkHdrMetadataEXT          *pHDRMetadata) {
    if (!pHDRMetadata)
      return D3DERR_INVALIDCALL;

    m_swapchain->m_hdrMetadata = *pHDRMetadata;

    if (m_swapchain->m_wctx)
      m_swapchain->m_wctx->presenter->setHdrMetadata(*pHDRMetadata);

    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE D3D9VkExtSwapchain::GetCurrentOutputDesc(
          D3D9VkExtOutputMetadata   *pOutputDesc) {
    HMONITOR monitor = m_swapchain->m_monitor;
    if (!monitor)
      monitor = wsi::getDefaultMonitor();
    // ^ this should be the display we are mostly covering someday.

    wsi::WsiEdidData edidData = wsi::getMonitorEdid(monitor);
    wsi::WsiDisplayMetadata metadata = {};
    {
      std::optional<wsi::WsiDisplayMetadata> r_metadata = std::nullopt;
      if (!edidData.empty())
        r_metadata = wsi::parseColorimetryInfo(edidData);

      if (r_metadata)
        metadata = *r_metadata;
      else
        Logger::err("D3D9: Failed to parse display metadata + colorimetry info, using blank.");
    }


    NormalizeDisplayMetadata(CheckColorSpaceSupport(VK_COLOR_SPACE_HDR10_ST2084_EXT), metadata);

    pOutputDesc->RedPrimary[0]         = metadata.redPrimary[0];
    pOutputDesc->RedPrimary[1]         = metadata.redPrimary[1];
    pOutputDesc->GreenPrimary[0]       = metadata.greenPrimary[0];
    pOutputDesc->GreenPrimary[1]       = metadata.greenPrimary[1];
    pOutputDesc->BluePrimary[0]        = metadata.bluePrimary[0];
    pOutputDesc->BluePrimary[1]        = metadata.bluePrimary[1];
    pOutputDesc->WhitePoint[0]         = metadata.whitePoint[0];
    pOutputDesc->WhitePoint[1]         = metadata.whitePoint[1];
    pOutputDesc->MinLuminance          = metadata.minLuminance;
    pOutputDesc->MaxLuminance          = metadata.maxLuminance;
    pOutputDesc->MaxFullFrameLuminance = metadata.maxFullFrameLuminance;
    return S_OK;
  }

  void STDMETHODCALLTYPE D3D9VkExtSwapchain::UnlockAdditionalFormats() {
    Logger::err("ID3D9VkExtSwapchain::UnlockAdditionalFormats is deprecated.\n"
                "Please use ID3D9VkExtInterface::UnlockAdditionalFormats instead.\n");

    Com<ID3D9VkExtInterface> iface;

    if (SUCCEEDED(m_swapchain->GetParent()->QueryInterface(
        __uuidof(ID3D9VkExtInterface), reinterpret_cast<void**>(&iface))))
      iface->UnlockAdditionalFormats();
  }

}
