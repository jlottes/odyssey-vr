#pragma once

#include <glm/detail/type_mat4x4.hpp>
#include <glm/detail/type_quat.hpp>
#include <safetyhook/inline_hook.hpp>

namespace sdk
{
    struct Camera;
    struct CameraNode;
    struct ProjectionParameters;
} // namespace sdk

class EngineCameraModule
{
public:
    void InstallHooks();

    // True while the game is showing something other than the gameplay HUD (menus, map, title...).
    static bool IsShowingUi();
    // No main camera for a few frames (the scene shown while a save loads).
    static bool MainCameraMissing();
    static bool NothingDrawn();
    // One of the game's dialogs or cut-scenes (it has its black bars up), and the player wants those
    // on the flat screen. Call once per engine frame: it decides for the whole frame.
    static bool SceneOnScreen();

    // Re-applies HUD scale / HUD anchoring to the game's UI rectangle. Call once per engine frame.
    static void UpdateUiViewport();

    static EngineCameraModule* Get()
    {
        static auto instance(new EngineCameraModule);
        return instance;
    }

private:
    EngineCameraModule()  = default;
    ~EngineCameraModule() = default;

    safetyhook::InlineHook m_onCalcProjectionHook{};
    safetyhook::InlineHook m_onCalcMvpHook{};
    safetyhook::InlineHook m_onCameraGetForwardHook{};
    safetyhook::InlineHook m_onCalcUIViewportHook{};

public:
    static uintptr_t onCalcProjection(glm::mat4* pOutMatrix, float nearPlane, float farPlane, float fovy, float aspectRatio, float* pInputVector);
    static uintptr_t onCalcMvp(sdk::Camera* camera, uintptr_t a2, float* pNormalizedViewportRect, float* pOutRenderDimensions, float* pOutAbsoluteViewport,
                               float* pOutScaledViewport, float* pOutViewportScale, float* viewport, glm::mat4* pOutViewMatrix, glm::mat4* pOutViewProjectionMatrix,
                               glm::mat4* pOutProjectionMatrix, glm::mat4* pOutInverseViewMatrix, glm::mat4* pOutInverseProjectionMatrix, glm::mat4* pOutInvViewProjMatrix,
                               float* fovY, float* pAspectRatio, float nearPlane, float farPlane, uintptr_t pFrustum, uintptr_t a20);
    static glm::vec4* onCameraGetForwardHook(sdk::CameraNode* node, glm::vec4 *forward);
    static void onCalcUIViewportHook();

    // Camera sync experiment (mode 4): keep the engine's own camera node rotated with the head.
    // Safe to call from any engine task; does nothing unless that mode is on.
    static void SyncCameraNodes();
    // Mode 5: right after any engine task, if the engine has refreshed a camera's own matrix,
    // put the head rotation into it straight away (before other systems read it).
    static void SyncCameraMatrices();


};
