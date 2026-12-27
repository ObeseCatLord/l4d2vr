#include "vr.h"
#include "vr_reload_tuning.h"
#include "vr_mag_slap.h"

#include "game.h"
#include "hooks.h"
#include "sdk.h"
#include "trace.h"
#include "vr_hand_system.h"
#include "../vr_skeletal_data.h"
#include "vr_hand_math.h"
#include "vr_hand_vm_pose.h"
#include "vr_magazine_policy.h"
#include "vr_reload_rules.h"
#include "vr_interaction_protocol.h"
#include "vr_ammo_grip.h"

#include <d3d9.h>
#include <d3d9_vr.h>

#include <algorithm>
#include <cfloat>
#include <cstdarg>
#include <cmath>
#include <cctype>
#include <cstdio>
#include <string>
#include <memory>
#include <vector>

VR::VR() = default;

VR::~VR() = default;

namespace
{
    std::string MagazineInteractionPrepareConsoleSoundSample(const std::string& rawSample);
    std::string MagazineInteractionPrepareSoundSamplePath(const std::string& rawSample);
    bool MagazineInteractionReprojectScenePointToViewmodelLayer(
        const VR* vr,
        const Vector& scenePoint,
        Vector& outViewmodelPoint);
    bool MagazineInteractionPlaySyntheticSound(
        VR* vr,
        const std::string& rawSample,
        std::string& pendingSample,
        std::chrono::steady_clock::time_point& pendingStarted,
        const char* label);
    int MagazineInteractionFindClientEntityIndex(Game* game, const void* entity);

    bool TryReadOpenVRSkeletalSummary(
        l4d2vr_backend::IVrInput* input,
        vr::VRActionHandle_t action,
        vr::EVRSummaryType summaryType,
        vr::VRSkeletalSummaryData_t& outSummary,
        const char* label)
    {
        outSummary = {};
        if (!input || action == vr::k_ulInvalidActionHandle)
            return false;

        vr::EVRInputError result = vr::VRInputError_None;
        bool faulted = false;
        __try
        {
            result = input->GetSkeletalSummaryData(action, summaryType, &outSummary);
        }
        __except (l4d2vr_frame_perf::CountFault())
        {
            faulted = true;
        }

        if (faulted)
        {
            static DWORD s_lastFaultLogTick = 0;
            const DWORD now = GetTickCount();
            if (now - s_lastFaultLogTick >= 1000u)
            {
                s_lastFaultLogTick = now;
                Game::logMsg(
                    "[VR][OpenVR] GetSkeletalSummaryData faulted for %s; ignoring skeletal curl this frame",
                    (label && label[0] != '\0') ? label : "unknown action");
            }
            return false;
        }

        return result == vr::VRInputError_None;
    }

    bool ReadOpenVRSkeletalFingerCurls(
        l4d2vr_backend::IVrInput* input,
        l4d2vr_backend::IVrSystem* system,
        const l4d2vr_input::ActionFrame& actionFrame,
        vr::TrackedDeviceIndex_t expectedDevice,
        const char* sourcePath,
        vr::VRActionHandle_t& action,
        const char* actionPath,
        std::array<float, 5>& outCurls,
        const char* label)
    {
        outCurls = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
        const auto frame = actionFrame.Read();
        if (!input || !system || !sourcePath || !l4d2vr_input::ActionFrame::Ready(frame) || !actionPath || actionPath[0] == '\0')
            return false;
        // Self-test fingercurls=: the same curls on either backend.
        {
            float overrideCurls[5];
            if (l4d2vr_selftest::LookupCurls(l4d2vr_selftest::HandOfSourcePath(sourcePath), overrideCurls))
            {
                for (int finger = 0; finger < 5; ++finger)
                    outCurls[static_cast<size_t>(finger)] = overrideCurls[finger];
                return actionFrame.Matches(frame);
            }
        }

        if (action == vr::k_ulInvalidActionHandle)
        {
            if (input->GetActionHandle(actionPath, &action) != vr::VRInputError_None ||
                action == vr::k_ulInvalidActionHandle)
            {
                return false;
            }
        }

        vr::InputSkeletalActionData_t actionData{};
        vr::VRInputValueHandle_t source = vr::k_ulInvalidInputValueHandle;
        if (input->GetSkeletalActionData(action, &actionData, sizeof(actionData)) != vr::VRInputError_None ||
            !actionData.bActive ||
            input->GetInputSourceHandle(sourcePath, &source) != vr::VRInputError_None ||
            !l4d2vr_hand_input::ValidateOrigin(input, system, actionData.activeOrigin, source, expectedDevice))
        {
            return false;
        }

        vr::VRSkeletalSummaryData_t summary{};
        if (!TryReadOpenVRSkeletalSummary(
                input,
                action,
                vr::VRSummaryType_FromAnimation,
                summary,
                label) || !l4d2vr_skeletal::ValidSummaryCurls(summary))
        {
            return false;
        }

        for (int finger = 0; finger < 5; ++finger)
            outCurls[static_cast<size_t>(finger)] = summary.flFingerCurl[finger];

        if (!actionFrame.Matches(frame))
        {
            outCurls = {};
            return false;
        }
        return true;
    }

    constexpr std::uint32_t kVrHandsLeftTargetDebugBoxMaxAgeMs = 500u;
    constexpr float kVrHandsLeftTargetDebugBoxHalfExtentMeters = 0.05f;

    int FindVrHandsSnapshotBoneIndex(const VrHandVmPose::Snapshot& snapshot, const char* boneName)
    {
        if (!boneName || boneName[0] == '\0')
            return -1;

        const size_t maxBones = std::min(snapshot.boneNames.size(), snapshot.boneWorldMatrices.size());
        for (size_t i = 0; i < maxBones; ++i)
        {
            if (snapshot.boneNames[i] == boneName)
                return static_cast<int>(i);
        }
        return -1;
    }

    bool TryBuildLeftHandTargetDebugBox(
        float sourceUnitsPerMeter,
        float targetBoxScale,
        VrHandMatrix4& outWorld,
        Vector& outMins,
        Vector& outMaxs)
    {
        VrHandVmPose::Snapshot snapshot{};
        if (!VrHandVmPose::GetLatest(snapshot, kVrHandsLeftTargetDebugBoxMaxAgeMs))
            return false;

        static const char* kLeftMiddleFingerBones[] =
        {
            "ValveBiped.Bip01_L_Finger2",
            "ValveBiped.Bip01_L_Finger21",
            "ValveBiped.Bip01_L_Finger22",
        };

        int orientationBone = -1;
        Vector center(0.0f, 0.0f, 0.0f);
        int centerBoneCount = 0;
        for (const char* boneName : kLeftMiddleFingerBones)
        {
            const int bone = FindVrHandsSnapshotBoneIndex(snapshot, boneName);
            if (bone < 0 || bone >= static_cast<int>(snapshot.boneWorldMatrices.size()))
                continue;

            if (orientationBone < 0)
                orientationBone = bone;

            const VrHandMatrix4& boneWorld = snapshot.boneWorldMatrices[static_cast<size_t>(bone)];
            center += Vector(
                VrHandMath::Get(boneWorld, 0, 3),
                VrHandMath::Get(boneWorld, 1, 3),
                VrHandMath::Get(boneWorld, 2, 3));
            ++centerBoneCount;
        }

        if (orientationBone >= 0 && centerBoneCount > 0)
        {
            center *= 1.0f / static_cast<float>(centerBoneCount);
            outWorld = snapshot.boneWorldMatrices[static_cast<size_t>(orientationBone)];
            VrHandMath::Set(outWorld, 0, 3, center.x);
            VrHandMath::Set(outWorld, 1, 3, center.y);
            VrHandMath::Set(outWorld, 2, 3, center.z);
        }
        else
        {
            const int handBone = FindVrHandsSnapshotBoneIndex(snapshot, "ValveBiped.Bip01_L_Hand");
            if (handBone < 0 || handBone >= static_cast<int>(snapshot.boneWorldMatrices.size()))
                return false;
            outWorld = snapshot.boneWorldMatrices[static_cast<size_t>(handBone)];
        }

        const float halfExtent = std::max(
            0.1f,
            kVrHandsLeftTargetDebugBoxHalfExtentMeters *
                std::clamp(targetBoxScale, 0.25f, 8.0f) *
                sourceUnitsPerMeter);
        outMins = Vector(-halfExtent, -halfExtent, -halfExtent);
        outMaxs = Vector(halfExtent, halfExtent, halfExtent);
        return true;
    }

    bool TryBuildMountFriendlyTwoHandedGripBox(
        const VR* vr,
        float sourceUnitsPerMeter,
        const std::chrono::steady_clock::time_point& now,
        MagazineInteractionBoxSnapshot& outBox)
    {
        if (!vr ||
            !(sourceUnitsPerMeter > 0.001f) ||
            !std::isfinite(sourceUnitsPerMeter))
        {
            return false;
        }

        Vector forward = VrHandMath::Normalize(vr->m_RightControllerForward);
        Vector right = VrHandMath::Normalize(vr->m_RightControllerRight);
        Vector up = VrHandMath::Normalize(vr->m_RightControllerUp);
        if (forward.IsZero() || right.IsZero() || up.IsZero())
        {
            QAngle::AngleVectors(vr->m_RightControllerAngAbs, &forward, &right, &up);
            forward = VrHandMath::Normalize(forward);
            right = VrHandMath::Normalize(right);
            up = VrHandMath::Normalize(up);
            if (forward.IsZero() || right.IsZero() || up.IsZero())
                return false;
        }

        Vector viewmodelOrigin{};
        if (!MagazineInteractionReprojectScenePointToViewmodelLayer(
                vr,
                vr->m_RightControllerPosAbs,
                viewmodelOrigin))
        {
            return false;
        }

        constexpr float kLengthMeters = 0.50f;
        constexpr float kWidthMeters = 0.20f;
        constexpr float kHeightMeters = 0.20f;
        const float halfLength = 0.5f * kLengthMeters * sourceUnitsPerMeter;
        const float halfWidth = 0.5f * kWidthMeters * sourceUnitsPerMeter;
        const float halfHeight = 0.5f * kHeightMeters * sourceUnitsPerMeter;

        outBox = MagazineInteractionBoxSnapshot{};
        outBox.origin = viewmodelOrigin + forward * halfLength;
        outBox.axisX = right;
        outBox.axisY = up;
        outBox.axisZ = forward;
        outBox.mins = Vector(-halfWidth, -halfHeight, -halfLength);
        outBox.maxs = Vector(halfWidth, halfHeight, halfLength);
        outBox.modelName = "two_hand_mount_friendly_target";
        outBox.publishedAt = now;
        return true;
    }

    class ScopedVrHandsQueuedD3DLock
    {
    public:
        explicit ScopedVrHandsQueuedD3DLock(bool enabled)
        {
            if (enabled && g_D3DVR9 && SUCCEEDED(g_D3DVR9->LockDevice()))
                m_Locked = true;
        }

        ~ScopedVrHandsQueuedD3DLock()
        {
            if (m_Locked && g_D3DVR9)
                g_D3DVR9->UnlockDevice();
        }

        ScopedVrHandsQueuedD3DLock(const ScopedVrHandsQueuedD3DLock&) = delete;
        ScopedVrHandsQueuedD3DLock& operator=(const ScopedVrHandsQueuedD3DLock&) = delete;

    private:
        bool m_Locked = false;
    };

    class ScopedVrHandsD3DTarget
    {
    public:
        ScopedVrHandsD3DTarget(
            IDirect3DDevice9* device,
            IDirect3DSurface9* target,
            uint32_t width,
            uint32_t height,
            bool forceBindTarget)
            : m_Device(device),
            m_ForceBindTarget(forceBindTarget)
        {
            if (!m_Device || !target || !m_ForceBindTarget)
                return;

            if (SUCCEEDED(m_Device->GetRenderTarget(0, &m_OldRenderTarget)))
                m_HaveOldRenderTarget = true;
            m_HaveOldViewport = SUCCEEDED(m_Device->GetViewport(&m_OldViewport));

            if (FAILED(m_Device->SetRenderTarget(0, target)))
                return;

            if (width > 0 && height > 0)
            {
                D3DVIEWPORT9 viewport{};
                viewport.X = 0;
                viewport.Y = 0;
                viewport.Width = width;
                viewport.Height = height;
                viewport.MinZ = 0.0f;
                viewport.MaxZ = 1.0f;
                m_Device->SetViewport(&viewport);
            }

            m_Bound = true;
        }

        ~ScopedVrHandsD3DTarget()
        {
            if (!m_Device || !m_ForceBindTarget)
                return;

            if (m_Bound)
            {
                if (m_HaveOldRenderTarget)
                    m_Device->SetRenderTarget(0, m_OldRenderTarget);
                if (m_HaveOldViewport)
                    m_Device->SetViewport(&m_OldViewport);
            }
            if (m_OldRenderTarget)
                m_OldRenderTarget->Release();
        }

        bool IsBound() const { return !m_ForceBindTarget || m_Bound; }

        ScopedVrHandsD3DTarget(const ScopedVrHandsD3DTarget&) = delete;
        ScopedVrHandsD3DTarget& operator=(const ScopedVrHandsD3DTarget&) = delete;

    private:
        IDirect3DDevice9* m_Device = nullptr;
        IDirect3DSurface9* m_OldRenderTarget = nullptr;
        D3DVIEWPORT9 m_OldViewport{};
        bool m_ForceBindTarget = false;
        bool m_HaveOldRenderTarget = false;
        bool m_HaveOldViewport = false;
        bool m_Bound = false;
    };

    class ScopedVrHandsRenderSnapshot
    {
    public:
        explicit ScopedVrHandsRenderSnapshot(bool enabled)
            : m_Enabled(enabled),
            m_Previous(VR::t_UseRenderFrameSnapshot)
        {
            if (m_Enabled)
                VR::t_UseRenderFrameSnapshot = true;
        }

        ~ScopedVrHandsRenderSnapshot()
        {
            if (m_Enabled)
                VR::t_UseRenderFrameSnapshot = m_Previous;
        }

        ScopedVrHandsRenderSnapshot(const ScopedVrHandsRenderSnapshot&) = delete;
        ScopedVrHandsRenderSnapshot& operator=(const ScopedVrHandsRenderSnapshot&) = delete;

    private:
        bool m_Enabled = false;
        bool m_Previous = false;
    };

    Vector MagazineInteractionNormalizeAxis(const Vector& axis, const Vector& fallback)
    {
        const Vector normalized = VrHandMath::Normalize(axis);
        return normalized.Length() > 0.0001f ? normalized : fallback;
    }

    int MagazineInteractionDominantAxis(const Vector& value)
    {
        const float ax = std::fabs(value.x);
        const float ay = std::fabs(value.y);
        const float az = std::fabs(value.z);
        if (ay >= ax && ay >= az)
            return 1;
        if (az >= ax && az >= ay)
            return 2;
        return 0;
    }

    float MagazineInteractionDistanceToBoxSourceUnits(
        const MagazineInteractionBoxSnapshot& box,
        const Vector& worldPoint)
    {
        return l4d2vr_interaction::OrientedBoxDistance(worldPoint, box.origin,
            box.axisX, box.axisY, box.axisZ, box.mins, box.maxs);
    }

    float MagazineInteractionResolveAspect(float preferred, uint32_t width, uint32_t height)
    {
        if (preferred > 0.001f)
            return preferred;
        if (height > 0)
            return static_cast<float>(width) / static_cast<float>(height);
        return 1.0f;
    }

    float MagazineInteractionProjectionXScale(float horizontalFovDeg)
    {
        constexpr float kPi = 3.14159265358979323846f;
        const float fov = std::clamp(horizontalFovDeg, 1.0f, 179.0f) * kPi / 180.0f;
        return 1.0f / std::tan(fov * 0.5f);
    }

    bool MagazineInteractionResolveViewFrame(
        const VR* vr,
        Vector& outViewOrigin,
        Vector& outForward,
        Vector& outRight,
        Vector& outUp)
    {
        if (!vr)
            return false;

        VR* mutableVr = const_cast<VR*>(vr);
        const Vector viewAngles = mutableVr->GetViewAngle();
        const Vector viewLeft = mutableVr->GetViewOriginLeft();
        const Vector viewRight = mutableVr->GetViewOriginRight();

        QAngle eyeAngles(viewAngles.x, viewAngles.y, viewAngles.z);
        Vector forward{};
        Vector right{};
        Vector up{};
        QAngle::AngleVectors(eyeAngles, &forward, &right, &up);
        forward = VrHandMath::Normalize(forward);
        right = VrHandMath::Normalize(right);
        up = VrHandMath::Normalize(up);
        if (forward.Length() <= 0.0001f || right.Length() <= 0.0001f || up.Length() <= 0.0001f)
            return false;

        const Vector viewOrigin = (viewLeft + viewRight) * 0.5f;
        if (!std::isfinite(viewOrigin.x) || !std::isfinite(viewOrigin.y) || !std::isfinite(viewOrigin.z))
            return false;

        outViewOrigin = viewOrigin;
        outForward = forward;
        outRight = right;
        outUp = up;
        return true;
    }

    bool MagazineInteractionReprojectScenePointToViewmodelLayer(
        const VR* vr,
        const Vector& scenePoint,
        Vector& outViewmodelPoint)
    {
        if (!vr)
            return false;

        const float sceneFov = (vr->m_Fov > 0.001f) ? vr->m_Fov : 90.0f;
        const float viewmodelFov = sceneFov;
        const float sceneAspect = MagazineInteractionResolveAspect(
            vr->m_Aspect,
            vr->m_RenderWidth,
            vr->m_RenderHeight);
        const float viewmodelAspect = (vr->m_RenderHeight > 0)
            ? static_cast<float>(vr->m_RenderWidth) / static_cast<float>(vr->m_RenderHeight)
            : sceneAspect;

        const float sceneXScale = MagazineInteractionProjectionXScale(sceneFov);
        const float viewmodelXScale = MagazineInteractionProjectionXScale(viewmodelFov);
        const float sceneYScale = sceneXScale * sceneAspect;
        const float viewmodelYScale = viewmodelXScale * viewmodelAspect;
        if (!(viewmodelXScale > 0.0001f) || !(viewmodelYScale > 0.0001f))
            return false;

        Vector viewOrigin{};
        Vector forward{};
        Vector right{};
        Vector up{};
        if (!MagazineInteractionResolveViewFrame(vr, viewOrigin, forward, right, up))
            return false;

        const Vector delta = scenePoint - viewOrigin;
        const float viewX = VrHandMath::Dot(delta, right);
        const float viewY = VrHandMath::Dot(delta, up);
        const float viewZ = VrHandMath::Dot(delta, forward);
        if (!std::isfinite(viewX) || !std::isfinite(viewY) || !std::isfinite(viewZ))
            return false;

        outViewmodelPoint =
            viewOrigin +
            right * (viewX * (sceneXScale / viewmodelXScale)) +
            up * (viewY * (sceneYScale / viewmodelYScale)) +
            forward * viewZ;
        return true;
    }

    float MagazineInteractionNearestLeftHandProbeDistanceSourceUnits(
        const MagazineInteractionBoxSnapshot& box,
        const Vector& controllerOrigin,
        const QAngle& controllerAngles,
        float sourceUnitsPerMeter,
        const VR* viewmodelReprojectVr = nullptr)
    {
        Vector forward{};
        Vector right{};
        Vector up{};
        QAngle::AngleVectors(controllerAngles, &forward, &right, &up);
        forward = VrHandMath::Normalize(forward);
        right = VrHandMath::Normalize(right);
        up = VrHandMath::Normalize(up);

        const float nearOffset = 0.06f * sourceUnitsPerMeter;
        const float farOffset = 0.12f * sourceUnitsPerMeter;
        const Vector probes[] =
        {
            controllerOrigin,
            controllerOrigin + forward * nearOffset,
            controllerOrigin - forward * nearOffset,
            controllerOrigin + right * nearOffset,
            controllerOrigin - right * nearOffset,
            controllerOrigin + up * nearOffset,
            controllerOrigin - up * nearOffset,
            controllerOrigin + forward * farOffset,
            controllerOrigin - forward * farOffset,
            controllerOrigin + up * farOffset,
            controllerOrigin - up * farOffset
        };

        float nearest = FLT_MAX;
        for (const Vector& probe : probes)
        {
            Vector testPoint = probe;
            if (viewmodelReprojectVr)
            {
                Vector reprojected{};
                if (MagazineInteractionReprojectScenePointToViewmodelLayer(viewmodelReprojectVr, probe, reprojected))
                    testPoint = reprojected;
            }
            nearest = std::min(nearest, MagazineInteractionDistanceToBoxSourceUnits(box, testPoint));
        }
        return nearest;
    }

    // Distance from the hand itself (no probe cloud) to a box.
    float MagazineInteractionHandPointDistanceSourceUnits(
        const MagazineInteractionBoxSnapshot& box,
        const Vector& controllerOrigin,
        const VR* viewmodelReprojectVr)
    {
        Vector point = controllerOrigin;
        Vector reprojected{};
        if (viewmodelReprojectVr &&
            MagazineInteractionReprojectScenePointToViewmodelLayer(viewmodelReprojectVr, controllerOrigin, reprojected))
            point = reprojected;
        return MagazineInteractionDistanceToBoxSourceUnits(box, point);
    }

    VrHandMatrix4 MagazineInteractionBuildBoxWorld(const MagazineInteractionBoxSnapshot& box)
    {
        VrHandMatrix4 out = VrHandMath::Identity();
        VrHandMath::Set(out, 0, 0, box.axisX.x);
        VrHandMath::Set(out, 1, 0, box.axisX.y);
        VrHandMath::Set(out, 2, 0, box.axisX.z);
        VrHandMath::Set(out, 0, 1, box.axisY.x);
        VrHandMath::Set(out, 1, 1, box.axisY.y);
        VrHandMath::Set(out, 2, 1, box.axisY.z);
        VrHandMath::Set(out, 0, 2, box.axisZ.x);
        VrHandMath::Set(out, 1, 2, box.axisZ.y);
        VrHandMath::Set(out, 2, 2, box.axisZ.z);
        VrHandMath::Set(out, 0, 3, box.origin.x);
        VrHandMath::Set(out, 1, 3, box.origin.y);
        VrHandMath::Set(out, 2, 3, box.origin.z);
        return out;
    }

    VrHandMatrix4 MagazineInteractionBuildControllerWorldFromAxes(
        const Vector& origin,
        const Vector& forwardIn,
        const Vector& rightIn,
        const Vector& upIn)
    {
        Vector forward = VrHandMath::Normalize(forwardIn);
        Vector right = VrHandMath::Normalize(rightIn);
        Vector up = VrHandMath::Normalize(upIn);
        if (forward.Length() <= 0.0001f)
            forward = Vector(1.0f, 0.0f, 0.0f);
        if (right.Length() <= 0.0001f)
            right = Vector(0.0f, -1.0f, 0.0f);
        if (up.Length() <= 0.0001f)
            up = Vector(0.0f, 0.0f, 1.0f);

        VrHandMatrix4 out = VrHandMath::Identity();
        VrHandMath::Set(out, 0, 0, right.x);
        VrHandMath::Set(out, 1, 0, right.y);
        VrHandMath::Set(out, 2, 0, right.z);
        VrHandMath::Set(out, 0, 1, up.x);
        VrHandMath::Set(out, 1, 1, up.y);
        VrHandMath::Set(out, 2, 1, up.z);
        VrHandMath::Set(out, 0, 2, -forward.x);
        VrHandMath::Set(out, 1, 2, -forward.y);
        VrHandMath::Set(out, 2, 2, -forward.z);
        VrHandMath::Set(out, 0, 3, origin.x);
        VrHandMath::Set(out, 1, 3, origin.y);
        VrHandMath::Set(out, 2, 3, origin.z);
        return out;
    }

    VrHandMatrix4 MagazineInteractionBuildViewmodelReprojectedControllerWorld(
        const VR* vr,
        const Vector& origin,
        const Vector& forward,
        const Vector& right,
        const Vector& up)
    {
        Vector reprojectedOrigin = origin;
        Vector candidate{};
        if (MagazineInteractionReprojectScenePointToViewmodelLayer(vr, origin, candidate))
            reprojectedOrigin = candidate;

        return MagazineInteractionBuildControllerWorldFromAxes(
            reprojectedOrigin,
            forward,
            right,
            up);
    }

    float MagazineInteractionWrapDegrees(float angle)
    {
        if (!std::isfinite(angle))
            return 0.0f;
        angle -= 360.0f * std::floor((angle + 180.0f) / 360.0f);
        return angle;
    }

    bool MagazineInteractionBuildHorizontalBasisFromYaw(
        float yawDegrees,
        Vector& outForward,
        Vector& outRight)
    {
        const Vector worldUp(0.0f, 0.0f, 1.0f);
        Vector bodyForward{};
        Vector unusedRight{};
        Vector unusedUp{};
        QAngle::AngleVectors(QAngle(0.0f, yawDegrees, 0.0f), &bodyForward, &unusedRight, &unusedUp);
        bodyForward.z = 0.0f;
        bodyForward = VrHandMath::Normalize(bodyForward);
        if (bodyForward.Length() <= 0.0001f)
            bodyForward = Vector(1.0f, 0.0f, 0.0f);

        Vector bodyRight(
            bodyForward.y * worldUp.z - bodyForward.z * worldUp.y,
            bodyForward.z * worldUp.x - bodyForward.x * worldUp.z,
            bodyForward.x * worldUp.y - bodyForward.y * worldUp.x);
        bodyRight = VrHandMath::Normalize(bodyRight);
        if (bodyRight.Length() <= 0.0001f)
            bodyRight = Vector(0.0f, -1.0f, 0.0f);

        outForward = bodyForward;
        outRight = bodyRight;
        return true;
    }

    bool MagazineInteractionBuildFreshPickupBodyBasis(
        const VR* vr,
        float hmdYawOffsetDeg,
        Vector& outForward,
        Vector& outRight)
    {
        if (!vr)
            return false;

        return MagazineInteractionBuildHorizontalBasisFromYaw(
            vr->m_RotationOffset + hmdYawOffsetDeg,
            outForward,
            outRight);
    }

    bool MagazineInteractionComputeFreshPickupHmdYawOffset(
        const VR* vr,
        float& outOffsetDeg)
    {
        if (!vr)
            return false;

        Vector bodyForward{};
        Vector bodyRight{};
        if (!MagazineInteractionBuildHorizontalBasisFromYaw(vr->m_RotationOffset, bodyForward, bodyRight))
            return false;

        Vector hmdForward = vr->m_HmdForward;
        hmdForward.z = 0.0f;
        hmdForward = VrHandMath::Normalize(hmdForward);
        if (hmdForward.Length() <= 0.0001f)
            return false;

        const float dot = std::clamp(DotProduct(bodyForward, hmdForward), -1.0f, 1.0f);
        const float crossZ = bodyForward.x * hmdForward.y - bodyForward.y * hmdForward.x;
        constexpr float kRadToDeg = 180.0f / 3.14159265358979323846f;
        outOffsetDeg = MagazineInteractionWrapDegrees(std::atan2(crossZ, dot) * kRadToDeg);
        return true;
    }

    bool MagazineInteractionEnsureFreshPickupBodyBasis(VR* vr)
    {
        if (!vr)
            return false;

        constexpr float kHmdRefreshThresholdDeg = 60.0f;
        float currentHmdYawOffsetDeg = 0.0f;
        const bool hasHmdYawOffset =
            MagazineInteractionComputeFreshPickupHmdYawOffset(vr, currentHmdYawOffsetDeg);
        const bool logFirstCapture = !vr->m_MagazineInteractionFreshPickupBasisValid;
        bool hmdYawRefreshed = false;
        float hmdYawDeltaDeg = 0.0f;
        if (!vr->m_MagazineInteractionFreshPickupBasisValid)
        {
            vr->m_MagazineInteractionFreshPickupHmdYawOffsetDeg =
                hasHmdYawOffset ? currentHmdYawOffsetDeg : 0.0f;
        }
        else if (hasHmdYawOffset)
        {
            hmdYawDeltaDeg = MagazineInteractionWrapDegrees(
                currentHmdYawOffsetDeg - vr->m_MagazineInteractionFreshPickupHmdYawOffsetDeg);
            if (std::fabs(hmdYawDeltaDeg) >= kHmdRefreshThresholdDeg)
            {
                vr->m_MagazineInteractionFreshPickupHmdYawOffsetDeg = currentHmdYawOffsetDeg;
                hmdYawRefreshed = true;
            }
        }

        Vector bodyForward{};
        Vector bodyRight{};
        if (!MagazineInteractionBuildFreshPickupBodyBasis(
            vr,
            vr->m_MagazineInteractionFreshPickupHmdYawOffsetDeg,
            bodyForward,
            bodyRight))
            return false;

        vr->m_MagazineInteractionFreshPickupForward = bodyForward;
        vr->m_MagazineInteractionFreshPickupRight = bodyRight;
        vr->m_MagazineInteractionFreshPickupRotationOffset = vr->m_RotationOffset;
        vr->m_MagazineInteractionFreshPickupBasisValid = true;
        if (logFirstCapture)
        {
            Game::logMsg(
                "[VR][MagazineInteraction] fresh magazine waist pickup basis initialized hmdLatchOffset=%.1f threshold=%.1f forward=(%.2f %.2f %.2f) right=(%.2f %.2f %.2f)",
                vr->m_MagazineInteractionFreshPickupHmdYawOffsetDeg,
                kHmdRefreshThresholdDeg,
                bodyForward.x,
                bodyForward.y,
                bodyForward.z,
                bodyRight.x,
                bodyRight.y,
                bodyRight.z);
        }
        else if (hmdYawRefreshed)
        {
            Game::logMsg(
                "[VR][MagazineInteraction] fresh magazine waist pickup basis refreshed by HMD yaw delta=%.1f newLatchOffset=%.1f threshold=%.1f forward=(%.2f %.2f %.2f) right=(%.2f %.2f %.2f)",
                hmdYawDeltaDeg,
                vr->m_MagazineInteractionFreshPickupHmdYawOffsetDeg,
                kHmdRefreshThresholdDeg,
                bodyForward.x,
                bodyForward.y,
                bodyForward.z,
                bodyRight.x,
                bodyRight.y,
                bodyRight.z);
        }
        return true;
    }

    bool MagazineInteractionResolveFreshPickupBodyAxes(
        const VR* vr,
        Vector& outForward,
        Vector& outRight)
    {
        if (!vr)
            return false;

        const Vector worldUp(0.0f, 0.0f, 1.0f);
        Vector bodyForward{};
        Vector bodyRight{};
        if (vr->m_MagazineInteractionFreshPickupBasisValid)
        {
            bodyForward = vr->m_MagazineInteractionFreshPickupForward;
            bodyRight = vr->m_MagazineInteractionFreshPickupRight;
        }
        else
        {
            float hmdYawOffsetDeg = 0.0f;
            MagazineInteractionComputeFreshPickupHmdYawOffset(vr, hmdYawOffsetDeg);
            if (!MagazineInteractionBuildFreshPickupBodyBasis(vr, hmdYawOffsetDeg, bodyForward, bodyRight))
                return false;
        }

        bodyForward = VrHandMath::Normalize(bodyForward);
        if (bodyForward.Length() <= 0.0001f)
            bodyForward = Vector(1.0f, 0.0f, 0.0f);

        if (!vr->m_MagazineInteractionFreshPickupBasisValid)
        {
            bodyRight = Vector(
                bodyForward.y * worldUp.z - bodyForward.z * worldUp.y,
                bodyForward.z * worldUp.x - bodyForward.x * worldUp.z,
                bodyForward.x * worldUp.y - bodyForward.y * worldUp.x);
        }
        bodyRight = VrHandMath::Normalize(bodyRight);
        if (bodyRight.Length() <= 0.0001f)
            bodyRight = Vector(0.0f, -1.0f, 0.0f);

        outForward = bodyForward;
        outRight = bodyRight;
        return true;
    }

    Vector MagazineInteractionFreshMagazinePickupOffsetMeters(const VR* vr)
    {
        Vector offset = vr ? vr->m_MagazineInteractionFreshMagazinePickupOffsetMeters : Vector(0.0f, 0.0f, 0.0f);
        if (vr && !vr->IsGameplayHandLeftPhysical(vr->MagazineReloadSupportIsLeft()))
            offset.y = -offset.y;
        return offset;
    }

    // The magazine pouch of the body layout (vr_holster.h Layout::magPouch:
    // Forefront's ammo pouch on the off-hand upper chest since 2.0.5; Pavlov's
    // off-hand hip before), relative to the equipment root.
    constexpr float kPavlovHandRadiusMeters = 0.115f;

    bool MagazineInteractionResolvePavlovPouch(const VR* vr, Vector& point, Vector& forward, Vector& right)
    {
        if (!vr || !vr->m_HolsterPavlovLayoutEnabled)
            return false;
        l4d2vr_holster::BodyFrame frame{};
        if (!vr->GetHolsterBodyFrame(frame) || !frame.valid)
            return false;
        // The pouch stays on the configured off-hand upper chest (Forefront's
        // fixed ammo pouch). When the other hand holds the gun (vr_item_hand.h)
        // the free hand reaches across the chest for it: mirroring it would put
        // it on top of the grenade holster.
        const Vector pouchLocal = l4d2vr_holster::PouchLocal(vr->m_HolsterLayout);
        point = l4d2vr_holster::RootToWorld(frame, pouchLocal);
        // 2.0.14 (pavlov layout, Physical): both hips are pouches; the spare is
        // at the hip the support hand reaches (UpdateMagazineInteraction).
        if (vr->m_HolsterLayout.pavlovHips && vr->m_PavlovHipPouchValid.load(std::memory_order_acquire))
            point = Vector(vr->m_PavlovHipPouchPos[0].load(std::memory_order_relaxed),
                vr->m_PavlovHipPouchPos[1].load(std::memory_order_relaxed),
                vr->m_PavlovHipPouchPos[2].load(std::memory_order_relaxed));
        forward = frame.forward;
        right = VrHandMath::Normalize(Vector(frame.forward.y, -frame.forward.x, 0.0f));
        return l4d2vr_interaction::Finite(point) && right.Length() > 0.5f;
    }

    // Hand reach to the pouch: the grab range plus the hand's own radius, at
    // most the layout's pouch reach (on the chest the pouch sits 20 cm from
    // the grenade: a reach past it would take a magazine instead).
    float MagazineInteractionPouchReachMeters(const VR* vr)
    {
        if (!vr)
            return 0.0f;
        Vector point{}, forward{}, right{};
        const float range = std::max(0.0f, vr->m_MagazineInteractionFreshMagazineGrabRangeMeters);
        return MagazineInteractionResolvePavlovPouch(vr, point, forward, right)
            ? std::min(range + kPavlovHandRadiusMeters, l4d2vr_holster::PouchReachMeters(vr->m_HolsterLayout)) : range;
    }

    bool MagazineInteractionBuildFreshMagazinePickupBox(
        VR* vr,
        MagazineInteractionBoxSnapshot& outBox,
        QAngle& outAngles)
    {
        if (!vr)
            return false;

        Vector pavlovPoint{}, pavlovForward{}, pavlovRight{};
        if (MagazineInteractionResolvePavlovPouch(vr, pavlovPoint, pavlovForward, pavlovRight))
        {
            Vector viewmodelPouch = pavlovPoint;
            Vector reprojectedPouch{};
            if (MagazineInteractionReprojectScenePointToViewmodelLayer(vr, pavlovPoint, reprojectedPouch))
                viewmodelPouch = reprojectedPouch;
            const Vector half(
                std::max(0.005f, vr->m_MagazineInteractionFreshMagazineBoxHalfExtentsMeters.x) * vr->m_VRScale,
                std::max(0.005f, vr->m_MagazineInteractionFreshMagazineBoxHalfExtentsMeters.y) * vr->m_VRScale,
                std::max(0.005f, vr->m_MagazineInteractionFreshMagazineBoxHalfExtentsMeters.z) * vr->m_VRScale);
            outBox = {};
            outBox.origin = viewmodelPouch;
            outBox.axisX = pavlovForward;
            outBox.axisY = pavlovRight * -1.0f;
            outBox.axisZ = Vector(0.0f, 0.0f, 1.0f);
            outBox.mins = Vector(-half.x, -half.y, -half.z);
            outBox.maxs = Vector(half.x, half.y, half.z);
            outBox.publishedAt = std::chrono::steady_clock::now();
            QAngle::VectorAngles(pavlovForward, outAngles);
            outAngles.x = 0.0f;
            outAngles.z = 0.0f;
            return true;
        }

        MagazineInteractionEnsureFreshPickupBodyBasis(vr);
        Vector bodyForward{};
        Vector bodyRight{};
        if (!MagazineInteractionResolveFreshPickupBodyAxes(vr, bodyForward, bodyRight))
            return false;
        const Vector worldUp(0.0f, 0.0f, 1.0f);

        Vector bodyOrigin = vr->m_HmdPosAbs
            + bodyForward * (vr->m_InventoryBodyOriginOffset.x * vr->m_VRScale)
            + bodyRight * (vr->m_InventoryBodyOriginOffset.y * vr->m_VRScale)
            + worldUp * (vr->m_InventoryBodyOriginOffset.z * vr->m_VRScale);
        if (vr->m_BodyGripInventoryEnabled)
            vr->GetBodyInventoryPose(bodyOrigin, bodyForward, bodyRight);
        const Vector pickupOffsetMeters = MagazineInteractionFreshMagazinePickupOffsetMeters(vr);
        const Vector pickup = bodyOrigin
            + bodyForward * (pickupOffsetMeters.x * vr->m_VRScale)
            + bodyRight * (pickupOffsetMeters.y * vr->m_VRScale)
            + worldUp * (pickupOffsetMeters.z * vr->m_VRScale);
        Vector viewmodelPickup = pickup;
        Vector reprojectedPickup{};
        if (MagazineInteractionReprojectScenePointToViewmodelLayer(vr, pickup, reprojectedPickup))
            viewmodelPickup = reprojectedPickup;

        const Vector half(
            std::max(0.005f, vr->m_MagazineInteractionFreshMagazineBoxHalfExtentsMeters.x) * vr->m_VRScale,
            std::max(0.005f, vr->m_MagazineInteractionFreshMagazineBoxHalfExtentsMeters.y) * vr->m_VRScale,
            std::max(0.005f, vr->m_MagazineInteractionFreshMagazineBoxHalfExtentsMeters.z) * vr->m_VRScale);

        outBox = {};
        outBox.origin = viewmodelPickup;
        outBox.axisX = bodyForward;
        outBox.axisY = bodyRight * -1.0f;
        outBox.axisZ = worldUp;
        outBox.mins = Vector(-half.x, -half.y, -half.z);
        outBox.maxs = Vector(half.x, half.y, half.z);
        outBox.publishedAt = std::chrono::steady_clock::now();

        QAngle::VectorAngles(bodyForward, outAngles);
        outAngles.x = 0.0f;
        outAngles.z = 0.0f;
        return true;
    }

    VrHandMatrix4 MagazineInteractionBuildLocalTransform(
        float sourceUnitsPerMeter,
        const Vector& localPositionOffsetMeters,
        const Vector& localRotationOffsetDeg)
    {
        constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
        const float rx = localRotationOffsetDeg.x * kDegToRad;
        const float ry = localRotationOffsetDeg.y * kDegToRad;
        const float rz = localRotationOffsetDeg.z * kDegToRad;
        const float sx = std::sin(rx), cx = std::cos(rx);
        const float sy = std::sin(ry), cy = std::cos(ry);
        const float sz = std::sin(rz), cz = std::cos(rz);

        VrHandMatrix4 local = VrHandMath::Identity();
        VrHandMath::Set(local, 0, 0, cz * cy);
        VrHandMath::Set(local, 0, 1, cz * sy * sx - sz * cx);
        VrHandMath::Set(local, 0, 2, cz * sy * cx + sz * sx);
        VrHandMath::Set(local, 1, 0, sz * cy);
        VrHandMath::Set(local, 1, 1, sz * sy * sx + cz * cx);
        VrHandMath::Set(local, 1, 2, sz * sy * cx - cz * sx);
        VrHandMath::Set(local, 2, 0, -sy);
        VrHandMath::Set(local, 2, 1, cy * sx);
        VrHandMath::Set(local, 2, 2, cy * cx);
        VrHandMath::Set(local, 0, 3, localPositionOffsetMeters.x * sourceUnitsPerMeter);
        VrHandMath::Set(local, 1, 3, localPositionOffsetMeters.y * sourceUnitsPerMeter);
        VrHandMath::Set(local, 2, 3, localPositionOffsetMeters.z * sourceUnitsPerMeter);
        return local;
    }

    Vector MagazineInteractionMatrixOrigin(const VrHandMatrix4& matrix);
    Vector MagazineInteractionMatrixLocalVectorToWorld(
        const VrHandMatrix4& matrix,
        const Vector& localVector);
    bool MagazineInteractionMatrixLooksRenderable(const VrHandMatrix4& matrix);

    VrHandMatrix4 MagazineInteractionBuildFreshHandMagazineWorld(const VR* vr)
    {
        if (!vr)
            return VrHandMath::Identity();

        const bool supportLeft = vr->MagazineReloadSupportIsLeft();
        const VrHandMatrix4 controllerWorld = MagazineInteractionBuildViewmodelReprojectedControllerWorld(
            vr,
            supportLeft ? vr->m_LeftControllerPosAbs : vr->m_RightControllerPosAbs,
            supportLeft ? vr->m_LeftControllerForward : vr->m_RightControllerForward,
            supportLeft ? vr->m_LeftControllerRight : vr->m_RightControllerRight,
            supportLeft ? vr->m_LeftControllerUp : vr->m_RightControllerUp);
        const VrHandMatrix4 local = MagazineInteractionBuildLocalTransform(
            vr->m_VRScale,
            vr->m_MagazineInteractionMagazineHandOffsetMeters,
            vr->m_MagazineInteractionMagazineHandRotationOffsetDeg);
        return VrHandMath::Multiply(controllerWorld, local);
    }

    VrHandMatrix4 MagazineInteractionBuildNativeLeftHandWorldFromController(
        const VR* vr,
        const VrHandMatrix4& controllerWorld)
    {
        if (!vr)
            return controllerWorld;

        const bool left = vr->MagazineReloadSupportIsLeft();

        if (vr->m_VrHandsEnabled)
        {
            // Use the glove renderer's GLB Euler convention, not Source's
            // pitch/yaw/roll convention. Remove model scale from the anchor.
            return VrHandMath::BuildControllerWorld(MagazineInteractionMatrixOrigin(controllerWorld),
                left ? const_cast<VR*>(vr)->GetLeftControllerAbsAngle() : const_cast<VR*>(vr)->GetRightControllerAbsAngle(), vr->m_VRScale,
                1.0f / std::max(0.001f, vr->m_VRScale), left ? vr->m_VrHandsLeftPoseOffsetMeters : vr->m_VrHandsRightPoseOffsetMeters,
                left ? vr->m_VrHandsLeftPoseRotationOffsetDeg : vr->m_VrHandsRightPoseRotationOffsetDeg);
        }

        const VrHandMatrix4 handLocal = MagazineInteractionBuildLocalTransform(
            vr->m_VRScale,
            left ? vr->m_NativeViewmodelLeftHandPoseOffsetMeters : vr->m_NativeViewmodelRightHandPoseOffsetMeters,
            left ? vr->m_NativeViewmodelLeftHandPoseRotationOffsetDeg : vr->m_NativeViewmodelRightHandPoseRotationOffsetDeg);
        VrHandMatrix4 handWorld = VrHandMath::Multiply(controllerWorld, handLocal);

        const VrHandMatrix4 magazineOffsetLocal = MagazineInteractionBuildLocalTransform(
            vr->m_VRScale,
            vr->m_MagazineInteractionMagazineHandOffsetMeters,
            Vector(0.0f, 0.0f, 0.0f));
        handWorld = VrHandMath::Multiply(handWorld, magazineOffsetLocal);
        return handWorld;
    }

    Vector MagazineInteractionNativeLeftHandPalmAnchorWorld(
        const VR* vr,
        const VrHandMatrix4& nativeLeftHandWorld)
    {
        const float scale = vr ? vr->m_VRScale : 1.0f;
        Vector palmLocalMeters(0.0f, 0.0f, 0.07f);
        if (vr && !vr->m_VrHandsEnabled)
            palmLocalMeters += vr->m_MagazineInteractionFreshMagazineWristAnchorOffsetMeters;
        return MagazineInteractionMatrixOrigin(nativeLeftHandWorld) +
            MagazineInteractionMatrixLocalVectorToWorld(
                nativeLeftHandWorld,
                palmLocalMeters * scale);
    }

    Vector MagazineInteractionFreshMagazineWristAnchorOffsetWorld(
        const VR* vr,
        const VrHandMatrix4& wristWorld)
    {
        if (!vr)
            return MagazineInteractionMatrixOrigin(wristWorld);

        return MagazineInteractionMatrixOrigin(wristWorld) +
            MagazineInteractionMatrixLocalVectorToWorld(
                wristWorld,
                vr->m_MagazineInteractionFreshMagazineWristAnchorOffsetMeters * vr->m_VRScale);
    }

    bool MagazineInteractionNativeFist(const VR* vr, Vector& outWorld);
    bool MagazineInteractionNativePinch(const VR* vr, Vector& outWorld);

    // 2.0.12 (review s12 issue 5; Pavlov grip SPEC 3.1): a shell is pinched
    // between the thumb tip and the index tip. Without a drawn pinch (GLB
    // gloves, bones missing) the same point is taken from the controller: 4 cm
    // forward, 1 cm up, no lateral offset, so both hands hold it alike.
    constexpr float kShellPinchForwardMeters = 0.04f;
    constexpr float kShellPinchUpMeters = 0.01f;
    constexpr float kShellPinchPitchDownDeg = 5.0f;

    bool MagazineInteractionResolveFreshMagazineHandAnchorWorld(
        const VR* vr,
        const VrHandMatrix4& controllerWorld,
        Vector& outAnchorWorld,
        bool& outUsedWristAnchor)
    {
        outUsedWristAnchor = false;
        if (!vr)
        {
            outAnchorWorld = MagazineInteractionMatrixOrigin(controllerWorld);
            return false;
        }

        if (vr->m_MagazineInteractionShotgunShellMode)
        {
            if (MagazineInteractionNativePinch(vr, outAnchorWorld))
                return true;
            outAnchorWorld = MagazineInteractionMatrixOrigin(controllerWorld) +
                MagazineInteractionMatrixLocalVectorToWorld(controllerWorld,
                    Vector(0.0f, kShellPinchUpMeters, -kShellPinchForwardMeters) * vr->m_VRScale);
            return true;
        }

        // The drawn hand's fist, where the spare is seen to be held.
        if (MagazineInteractionNativeFist(vr, outAnchorWorld))
            return true;

        const VrHandMatrix4 nativeLeftHandWorld =
            MagazineInteractionBuildNativeLeftHandWorldFromController(vr, controllerWorld);
        if (MagazineInteractionMatrixLooksRenderable(nativeLeftHandWorld))
        {
            outAnchorWorld =
                MagazineInteractionNativeLeftHandPalmAnchorWorld(vr, nativeLeftHandWorld);
            return true;
        }

        VrHandMatrix4 wristWorld{};
        if (vr->MagazineReloadSupportIsLeft() && vr->GetMagazineInteractionNativeLeftWristAnchor(wristWorld))
        {
            outAnchorWorld =
                MagazineInteractionFreshMagazineWristAnchorOffsetWorld(vr, wristWorld);
            outUsedWristAnchor = true;
            return true;
        }

        outAnchorWorld = MagazineInteractionMatrixOrigin(controllerWorld);
        return false;
    }

    bool MagazineInteractionMatrixBasisLooksValid(const VrHandMatrix4& matrix)
    {
        for (int column = 0; column < 3; ++column)
        {
            const Vector axis(
                VrHandMath::Get(matrix, 0, column),
                VrHandMath::Get(matrix, 1, column),
                VrHandMath::Get(matrix, 2, column));
            const float length = axis.Length();
            if (!std::isfinite(length) || length < 0.001f || length > 100.0f)
                return false;
        }
        return true;
    }

    bool MagazineInteractionMatrixLooksRenderable(const VrHandMatrix4& matrix)
    {
        for (float value : matrix.m)
        {
            if (!std::isfinite(value))
                return false;
        }

        const Vector origin(
            VrHandMath::Get(matrix, 0, 3),
            VrHandMath::Get(matrix, 1, 3),
            VrHandMath::Get(matrix, 2, 3));
        if (std::fabs(origin.x) > 1000000.0f ||
            std::fabs(origin.y) > 1000000.0f ||
            std::fabs(origin.z) > 1000000.0f)
        {
            return false;
        }

        for (int column = 0; column < 3; ++column)
        {
            const Vector axis(
                VrHandMath::Get(matrix, 0, column),
                VrHandMath::Get(matrix, 1, column),
                VrHandMath::Get(matrix, 2, column));
            const float length = axis.Length();
            if (!std::isfinite(length) || length < 0.001f || length > 100.0f)
                return false;
        }
        return true;
    }

    VrHandMatrix4 MagazineInteractionBuildSocketOrientedMagazineWorldAtCenter(const VR* vr, const Vector& desiredCenter)
    {
        if (!vr)
            return VrHandMath::Identity();

        VrHandMatrix4 out =
            vr->m_MagazineInteractionSocketValid &&
            MagazineInteractionMatrixLooksRenderable(vr->m_MagazineInteractionSocketCaptureWorld)
            ? vr->m_MagazineInteractionSocketCaptureWorld
            : vr->m_MagazineInteractionSocketValid
            ? vr->m_MagazineInteractionSocketWorld
            : VrHandMath::Identity();
        const Vector centerLocal = (vr->m_MagazineInteractionSocketBox.mins +
            vr->m_MagazineInteractionSocketBox.maxs) * 0.5f;
        const Vector axisX = MagazineInteractionNormalizeAxis(
            Vector(VrHandMath::Get(out, 0, 0), VrHandMath::Get(out, 1, 0), VrHandMath::Get(out, 2, 0)),
            Vector(1.0f, 0.0f, 0.0f));
        const Vector axisY = MagazineInteractionNormalizeAxis(
            Vector(VrHandMath::Get(out, 0, 1), VrHandMath::Get(out, 1, 1), VrHandMath::Get(out, 2, 1)),
            Vector(0.0f, 1.0f, 0.0f));
        const Vector axisZ = MagazineInteractionNormalizeAxis(
            Vector(VrHandMath::Get(out, 0, 2), VrHandMath::Get(out, 1, 2), VrHandMath::Get(out, 2, 2)),
            Vector(0.0f, 0.0f, 1.0f));
        const Vector targetClipOrigin =
            desiredCenter -
            axisX * centerLocal.x -
            axisY * centerLocal.y -
            axisZ * centerLocal.z;
        VrHandMath::Set(out, 0, 3, targetClipOrigin.x);
        VrHandMath::Set(out, 1, 3, targetClipOrigin.y);
        VrHandMath::Set(out, 2, 3, targetClipOrigin.z);
        return out;
    }

    VrHandMatrix4 MagazineInteractionBuildFreshSocketOrientedMagazineWorld(const VR* vr)
    {
        if (!vr)
            return VrHandMath::Identity();

        const VrHandMatrix4 handPlaced = MagazineInteractionBuildFreshHandMagazineWorld(vr);
        return MagazineInteractionBuildSocketOrientedMagazineWorldAtCenter(
            vr,
            Vector(
                VrHandMath::Get(handPlaced, 0, 3),
                VrHandMath::Get(handPlaced, 1, 3),
                VrHandMath::Get(handPlaced, 2, 3)));
    }

    Vector MagazineInteractionMatrixOrigin(const VrHandMatrix4& matrix)
    {
        return Vector(
            VrHandMath::Get(matrix, 0, 3),
            VrHandMath::Get(matrix, 1, 3),
            VrHandMath::Get(matrix, 2, 3));
    }

    Vector MagazineInteractionMatrixAxis(const VrHandMatrix4& matrix, int column)
    {
        return VrHandMath::Normalize(Vector(
            VrHandMath::Get(matrix, 0, column),
            VrHandMath::Get(matrix, 1, column),
            VrHandMath::Get(matrix, 2, column)));
    }

    Vector MagazineInteractionWorldVectorToMatrixLocal(
        const VrHandMatrix4& matrix,
        const Vector& worldVector)
    {
        return Vector(
            VrHandMath::Dot(worldVector, MagazineInteractionMatrixAxis(matrix, 0)),
            VrHandMath::Dot(worldVector, MagazineInteractionMatrixAxis(matrix, 1)),
            VrHandMath::Dot(worldVector, MagazineInteractionMatrixAxis(matrix, 2)));
    }

    Vector MagazineInteractionMatrixLocalVectorToWorld(
        const VrHandMatrix4& matrix,
        const Vector& localVector)
    {
        return
            MagazineInteractionMatrixAxis(matrix, 0) * localVector.x +
            MagazineInteractionMatrixAxis(matrix, 1) * localVector.y +
            MagazineInteractionMatrixAxis(matrix, 2) * localVector.z;
    }

    VrHandMatrix4 MagazineInteractionMatrixWithOrigin(const VrHandMatrix4& matrix, const Vector& origin)
    {
        VrHandMatrix4 out = matrix;
        VrHandMath::Set(out, 0, 3, origin.x);
        VrHandMath::Set(out, 1, 3, origin.y);
        VrHandMath::Set(out, 2, 3, origin.z);
        return out;
    }

    Vector MagazineInteractionBoxCenterLocal(const MagazineInteractionBoxSnapshot& box);
    Vector MagazineInteractionMatrixPointWorld(const VrHandMatrix4& matrix, const Vector& localPoint);

    int MagazineInteractionResolveWeaponIdForConfig(const VR* vr)
    {
        if (!vr)
            return 0;

        if (vr->m_MagazineInteractionWeaponId > 0)
            return vr->m_MagazineInteractionWeaponId;

        return vr->m_MagazineInteractionCurrentWeaponId.load(std::memory_order_relaxed);
    }

    int MagazineInteractionInferWeaponIdFromModelName(const std::string& modelName)
    {
        std::string lowerModel = modelName;
        std::transform(lowerModel.begin(), lowerModel.end(), lowerModel.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        const int stockId = l4d2vr_weapon_models::StockWeaponId(lowerModel);
        if (stockId > 0) return stockId;
        if (lowerModel.find("shotgun_chrome") != std::string::npos ||
            lowerModel.find("chrome_shotgun") != std::string::npos)
        {
            return static_cast<int>(C_WeaponCSBase::WeaponID::SHOTGUN_CHROME);
        }
        if (lowerModel.find("pumpshotgun") != std::string::npos ||
            lowerModel.find("pump_shotgun") != std::string::npos)
        {
            return static_cast<int>(C_WeaponCSBase::WeaponID::PUMPSHOTGUN);
        }
        if (lowerModel.find("autoshotgun") != std::string::npos ||
            lowerModel.find("auto_shotgun") != std::string::npos)
        {
            return static_cast<int>(C_WeaponCSBase::WeaponID::AUTOSHOTGUN);
        }
        if (lowerModel.find("shotgun_spas") != std::string::npos ||
            lowerModel.find("spas") != std::string::npos)
        {
            return static_cast<int>(C_WeaponCSBase::WeaponID::SPAS);
        }
        return 0;
    }

    template <typename T>
    bool MagazineInteractionFindWeaponOverride(
        const VR* vr,
        const std::unordered_map<int, T>& overrides,
        T& outValue,
        int& outMatchedWeaponId)
    {
        outMatchedWeaponId = 0;
        if (!vr || overrides.empty())
            return false;

        const int weaponId = MagazineInteractionResolveWeaponIdForConfig(vr);
        const int inferredWeaponId = MagazineInteractionInferWeaponIdFromModelName(vr->m_MagazineInteractionMagazineModelName);
        const int candidates[] = { weaponId, inferredWeaponId };
        for (int candidate : candidates)
        {
            if (candidate <= 0)
                continue;
            if (candidate != weaponId && candidate == candidates[0])
                continue;

            const auto it = overrides.find(candidate);
            if (it == overrides.end())
                continue;

            outValue = it->second;
            outMatchedWeaponId = candidate;
            return true;
        }
        return false;
    }

    std::string MagazineInteractionCurrentProfileKey(const VR* vr)
    {
        if (!vr)
            return std::string();

        const uint32_t modelFingerprint =
            vr->m_MagazineInteractionCurrentModelFingerprint.load(std::memory_order_relaxed);
        const uint32_t boneSignature =
            vr->m_MagazineInteractionCurrentBoneSignature.load(std::memory_order_relaxed);
        (void)modelFingerprint;
        if (boneSignature == 0)
            return std::string();

        char text[16] = {};
        std::snprintf(text, sizeof(text), "bs%08x", boneSignature);
        return std::string(text);
    }

    template <typename T>
    bool MagazineInteractionFindProfileOverride(
        const VR* vr,
        const std::unordered_map<std::string, T>& profileOverrides,
        T& outValue)
    {
        if (!vr || profileOverrides.empty())
            return false;

        const std::string profileKey = MagazineInteractionCurrentProfileKey(vr);
        if (profileKey.empty())
            return false;

        const auto it = profileOverrides.find(profileKey);
        if (it == profileOverrides.end())
            return false;

        outValue = it->second;
        return true;
    }

    template <typename T>
    bool MagazineInteractionFindProfileOrWeaponOverride(
        const VR* vr,
        const std::unordered_map<std::string, T>& profileOverrides,
        const std::unordered_map<int, T>& weaponOverrides,
        T& outValue)
    {
        if (MagazineInteractionFindProfileOverride(vr, profileOverrides, outValue))
            return true;

        int matchedWeaponId = 0;
        return MagazineInteractionFindWeaponOverride(vr, weaponOverrides, outValue, matchedWeaponId);
    }

    Vector MagazineInteractionResolveSocketCaptureBoxHalfExtentsMeters(const VR* vr)
    {
        if (!vr)
            return Vector(0.0f, 0.0f, 0.0f);

        Vector value = vr->m_MagazineInteractionSocketCaptureBoxHalfExtentsMeters;
        MagazineInteractionFindProfileOrWeaponOverride(
            vr,
            vr->m_MagazineInteractionSocketCaptureBoxHalfExtentsMetersProfileOverrides,
            vr->m_MagazineInteractionSocketCaptureBoxHalfExtentsMetersOverrides,
            value);

        value.x = std::clamp(value.x, 0.0f, 0.50f);
        value.y = std::clamp(value.y, 0.0f, 0.50f);
        value.z = std::clamp(value.z, 0.0f, 0.50f);
        return value;
    }

    Vector MagazineInteractionResolveSocketCaptureBoxLocalOffsetMeters(const VR* vr)
    {
        if (!vr)
            return Vector(0.0f, 0.0f, 0.0f);

        Vector value = vr->m_MagazineInteractionSocketCaptureBoxLocalOffsetMeters;
        MagazineInteractionFindProfileOrWeaponOverride(
            vr,
            vr->m_MagazineInteractionSocketCaptureBoxLocalOffsetMetersProfileOverrides,
            vr->m_MagazineInteractionSocketCaptureBoxLocalOffsetMetersOverrides,
            value);

        value.x = std::clamp(value.x, -0.50f, 0.50f);
        value.y = std::clamp(value.y, -0.50f, 0.50f);
        value.z = std::clamp(value.z, -0.50f, 0.50f);
        return value;
    }

    Vector MagazineInteractionResolveSocketCaptureBoxLocalRotationOffsetDeg(const VR* vr)
    {
        if (!vr)
            return Vector(0.0f, 0.0f, 0.0f);

        Vector value = vr->m_MagazineInteractionSocketCaptureBoxLocalRotationOffsetDeg;
        MagazineInteractionFindProfileOrWeaponOverride(
            vr,
            vr->m_MagazineInteractionSocketCaptureBoxLocalRotationOffsetDegProfileOverrides,
            vr->m_MagazineInteractionSocketCaptureBoxLocalRotationOffsetDegOverrides,
            value);

        value.x = std::clamp(value.x, -180.0f, 180.0f);
        value.y = std::clamp(value.y, -180.0f, 180.0f);
        value.z = std::clamp(value.z, -180.0f, 180.0f);
        return value;
    }

    // Built-in Pavlov tuning for the active weapon (ReloadPavlovTuning); the
    // player's own per-weapon overrides still win.
    bool MagazineInteractionPavlovTuning(const VR* vr, l4d2vr_reload_tuning::Tuning& out)
    {
        return vr && vr->m_ReloadPavlovTuning &&
            l4d2vr_reload_tuning::ForWeapon(MagazineInteractionResolveWeaponIdForConfig(vr), out);
    }

    // Pavlov magazine slap for this gun (MagazineSlapEnabled); false on guns
    // whose magazine cannot be slapped out.
    bool MagazineInteractionSlapParams(const VR* vr, int weaponId, l4d2vr_mag_slap::Params& out)
    {
        l4d2vr_reload_tuning::Slap slap{};
        if (!vr || !vr->m_MagazineSlapEnabled || !l4d2vr_reload_tuning::SlapForWeapon(weaponId, slap))
            return false;
        out = {};
        out.speedMetersPerSecond = slap.speedMetersPerSecond;
        out.forwardDot = slap.forwardDot;
        out.reinsertSeconds = slap.reinsertSeconds;
        return true;
    }

    l4d2vr_mag_slap::Vec3 MagazineSlapVec(const Vector& v)
    {
        return { v.x, v.y, v.z };
    }

    Vector MagazineSlapVector(const l4d2vr_mag_slap::Vec3& v)
    {
        return Vector(v.x, v.y, v.z);
    }

    l4d2vr_mag_slap::Box MagazineSlapBox(const MagazineInteractionBoxSnapshot& box)
    {
        l4d2vr_mag_slap::Box out{};
        out.origin = MagazineSlapVec(box.origin);
        out.axisX = MagazineSlapVec(box.axisX);
        out.axisY = MagazineSlapVec(box.axisY);
        out.axisZ = MagazineSlapVec(box.axisZ);
        out.mins = MagazineSlapVec(box.mins);
        out.maxs = MagazineSlapVec(box.maxs);
        return out;
    }

    // A magazine with the bounds of localBox placed at world (the held magazine).
    l4d2vr_mag_slap::Box MagazineSlapBoxAt(const VrHandMatrix4& world, const MagazineInteractionBoxSnapshot& localBox)
    {
        l4d2vr_mag_slap::Box out = MagazineSlapBox(localBox);
        out.origin = MagazineSlapVec(MagazineInteractionMatrixOrigin(world));
        out.axisX = MagazineSlapVec(MagazineInteractionMatrixAxis(world, 0));
        out.axisY = MagazineSlapVec(MagazineInteractionMatrixAxis(world, 1));
        out.axisZ = MagazineSlapVec(MagazineInteractionMatrixAxis(world, 2));
        return out;
    }

    float MagazineInteractionResolveSocketCaptureAngleDeg(const VR* vr)
    {
        if (!vr)
            return 35.0f;

        float value = vr->m_MagazineInteractionSocketCaptureAngleDeg;
        MagazineInteractionFindProfileOrWeaponOverride(
            vr,
            vr->m_MagazineInteractionSocketCaptureAngleDegProfileOverrides,
            vr->m_MagazineInteractionSocketCaptureAngleDegOverrides,
            value);
        return std::clamp(value, 0.0f, 89.0f);
    }

    float MagazineInteractionResolveSocketRequiredDepthMeters(const VR* vr)
    {
        if (!vr)
            return 0.04f;

        float value = vr->m_MagazineInteractionSocketRequiredDepthMeters;
        {
            l4d2vr_reload_tuning::Tuning tuning{};
            if (MagazineInteractionPavlovTuning(vr, tuning))
                value = tuning.insertDepthMeters;
        }
        MagazineInteractionFindProfileOrWeaponOverride(
            vr,
            vr->m_MagazineInteractionSocketRequiredDepthMetersProfileOverrides,
            vr->m_MagazineInteractionSocketRequiredDepthMetersOverrides,
            value);
        return std::clamp(value, 0.0f, 0.25f);
    }

    float MagazineInteractionResolveSocketRequiredOverlapFraction(const VR* vr)
    {
        if (!vr)
            return 0.45f;

        float value = vr->m_MagazineInteractionSocketRequiredOverlapFraction;
        MagazineInteractionFindProfileOrWeaponOverride(
            vr,
            vr->m_MagazineInteractionSocketRequiredOverlapFractionProfileOverrides,
            vr->m_MagazineInteractionSocketRequiredOverlapFractionOverrides,
            value);
        return std::clamp(value, 0.0f, 1.0f);
    }

    bool MagazineInteractionBuildSocketCaptureBox(
        const VR* vr,
        const MagazineInteractionBoxSnapshot& socketBox,
        MagazineInteractionBoxSnapshot& outBox,
        VrHandMatrix4& outWorld)
    {
        if (!vr)
            return false;

        const VrHandMatrix4 socketWorld = MagazineInteractionBuildBoxWorld(socketBox);
        if (!MagazineInteractionMatrixLooksRenderable(socketWorld))
            return false;

        const Vector centerLocal = MagazineInteractionBoxCenterLocal(socketBox);
        const Vector centerWorld = MagazineInteractionMatrixPointWorld(socketWorld, centerLocal);
        VrHandMatrix4 centerSocketWorld = socketWorld;
        VrHandMath::Set(centerSocketWorld, 0, 3, centerWorld.x);
        VrHandMath::Set(centerSocketWorld, 1, 3, centerWorld.y);
        VrHandMath::Set(centerSocketWorld, 2, 3, centerWorld.z);

        const VrHandMatrix4 local = MagazineInteractionBuildLocalTransform(
            vr->m_VRScale,
            MagazineInteractionResolveSocketCaptureBoxLocalOffsetMeters(vr),
            MagazineInteractionResolveSocketCaptureBoxLocalRotationOffsetDeg(vr));
        outWorld = VrHandMath::Multiply(centerSocketWorld, local);
        if (!MagazineInteractionMatrixLooksRenderable(outWorld))
            return false;

        const Vector sourceHalf = (socketBox.maxs - socketBox.mins) * 0.5f;
        const Vector configuredHalfMeters = MagazineInteractionResolveSocketCaptureBoxHalfExtentsMeters(vr);
        const Vector half(
            (configuredHalfMeters.x > 0.0001f) ? configuredHalfMeters.x * vr->m_VRScale : std::max(0.001f, sourceHalf.x),
            (configuredHalfMeters.y > 0.0001f) ? configuredHalfMeters.y * vr->m_VRScale : std::max(0.001f, sourceHalf.y),
            (configuredHalfMeters.z > 0.0001f) ? configuredHalfMeters.z * vr->m_VRScale : std::max(0.001f, sourceHalf.z));

        outBox = socketBox;
        outBox.origin = MagazineInteractionMatrixOrigin(outWorld);
        outBox.axisX = MagazineInteractionMatrixAxis(outWorld, 0);
        outBox.axisY = MagazineInteractionMatrixAxis(outWorld, 1);
        outBox.axisZ = MagazineInteractionMatrixAxis(outWorld, 2);
        outBox.mins = Vector(-half.x, -half.y, -half.z);
        outBox.maxs = Vector(half.x, half.y, half.z);
        return true;
    }

    Vector MagazineInteractionResolveBoltPullAxisLocal(const VR* vr)
    {
        if (!vr)
            return Vector(0.0f, 1.0f, 0.0f);

        Vector value = vr->m_MagazineInteractionBoltPullAxisLocal;
        MagazineInteractionFindProfileOrWeaponOverride(
            vr,
            vr->m_MagazineInteractionBoltPullAxisLocalProfileOverrides,
            vr->m_MagazineInteractionBoltPullAxisLocalOverrides,
            value);

        return value;
    }

    bool MagazineInteractionHasBoltPullAxisProfileOverride(const VR* vr)
    {
        if (!vr)
            return false;

        Vector unused{};
        return MagazineInteractionFindProfileOverride(
            vr,
            vr->m_MagazineInteractionBoltPullAxisLocalProfileOverrides,
            unused);
    }

    Vector MagazineInteractionBuildBoltInputAxisWorld(const VR* vr, const Vector& fallbackAxis)
    {
        if (!vr)
            return VrHandMath::Normalize(fallbackAxis);
        const bool gunLeft = vr->GetPrimaryPistolHand() == l4d2vr_dual::Hand::Left;
        const Vector forward = gunLeft ? vr->m_LeftControllerForward :
            (vr->m_RightControllerForwardUnforced.IsZero() ? vr->m_RightControllerForward : vr->m_RightControllerForwardUnforced);
        const Vector rear = VrHandMath::Normalize(forward * -1.0f);
        return rear.IsZero() ? VrHandMath::Normalize(fallbackAxis) : rear;
    }

    Vector MagazineInteractionAlignBoltVisualAxisToInputAxis(
        const VR* vr,
        const Vector& visualAxis,
        const Vector& inputAxis)
    {
        Vector visual = VrHandMath::Normalize(visualAxis);
        if (!vr)
            return visual;

        const Vector input = VrHandMath::Normalize(inputAxis);
        if (visual.Length() <= 0.0001f || input.Length() <= 0.0001f)
            return visual;

        return (VrHandMath::Dot(visual, input) < -0.15f) ? (visual * -1.0f) : visual;
    }

    // The pump or chrome shotgun with the manual pump: its fore-end follows
    // l4d2vr_physical::PumpStroke and the ManualPump... settings.
    bool MagazineInteractionManualPumpWeapon(const VR* vr)
    {
        if (!vr || !vr->m_ManualPumpEnabled)
            return false;
        const auto weaponId = static_cast<C_WeaponCSBase::WeaponID>(MagazineInteractionResolveWeaponIdForConfig(vr));
        return weaponId == C_WeaponCSBase::WeaponID::PUMPSHOTGUN ||
            weaponId == C_WeaponCSBase::WeaponID::SHOTGUN_CHROME;
    }

    float MagazineInteractionResolveBoltGrabPaddingMeters(const VR* vr)
    {
        if (!vr)
            return 0.10f;

        // A pump is caught from further away than a slide or charging handle:
        // the support hand is already near it and comes to it quickly.
        float value = MagazineInteractionManualPumpWeapon(vr)
            ? vr->m_ManualPumpGrabPaddingMeters : vr->m_MagazineInteractionBoltGrabPaddingMeters;
        MagazineInteractionFindProfileOrWeaponOverride(
            vr,
            vr->m_MagazineInteractionBoltGrabPaddingMetersProfileOverrides,
            vr->m_MagazineInteractionBoltGrabPaddingMetersOverrides,
            value);
        return std::clamp(value, 0.0f, 0.25f);
    }

    float MagazineInteractionResolveBoltPullDistanceMeters(const VR* vr)
    {
        if (!vr)
            return 0.055f;

        float value = vr->m_MagazineInteractionBoltPullDistanceMeters;
        if (MagazineInteractionManualPumpWeapon(vr))
            value = vr->m_ManualPumpTravelMeters; // the fore-end's full hand travel
        else
        {
            l4d2vr_reload_tuning::Tuning tuning{};
            if (MagazineInteractionPavlovTuning(vr, tuning))
                value = tuning.pullMeters;
        }
        MagazineInteractionFindProfileOrWeaponOverride(
            vr,
            vr->m_MagazineInteractionBoltPullDistanceMetersProfileOverrides,
            vr->m_MagazineInteractionBoltPullDistanceMetersOverrides,
            value);
        const auto weaponId = static_cast<C_WeaponCSBase::WeaponID>(MagazineInteractionResolveWeaponIdForConfig(vr));
        const bool pump = weaponId == C_WeaponCSBase::WeaponID::PUMPSHOTGUN ||
            weaponId == C_WeaponCSBase::WeaponID::SHOTGUN_CHROME;
        return l4d2vr_magazine::ResolveBoltPullDistanceMeters(value, pump, vr->m_VRScale);
    }

    float MagazineInteractionResolveBoltReturnDistanceMeters(const VR* vr)
    {
        if (!vr)
            return 0.018f;

        float value = vr->m_MagazineInteractionBoltReturnDistanceMeters;
        if (MagazineInteractionManualPumpWeapon(vr))
        {
            // Within this of closed the forward stroke chambers (PumpStroke).
            return l4d2vr_physical::ResolvePumpThresholds(MagazineInteractionResolveBoltPullDistanceMeters(vr),
                vr->m_ManualPumpCockFraction, vr->m_ManualPumpChamberFraction).chamber;
        }
        {
            l4d2vr_reload_tuning::Tuning tuning{};
            if (MagazineInteractionPavlovTuning(vr, tuning))
                value = tuning.returnMeters;
        }
        MagazineInteractionFindProfileOrWeaponOverride(
            vr,
            vr->m_MagazineInteractionBoltReturnDistanceMetersProfileOverrides,
            vr->m_MagazineInteractionBoltReturnDistanceMetersOverrides,
            value);
        return std::clamp(value, 0.0f, 0.10f);
    }

    Vector MagazineInteractionBuildBoltPullAxisWorld(
        const VR* vr,
        const MagazineInteractionBoxSnapshot& boltBox,
        const VrHandMatrix4& boltRestWorld)
    {
        if (!vr)
            return Vector(-1.0f, 0.0f, 0.0f);

        Vector publishedAxis = VrHandMath::Normalize(boltBox.pullAxisWorld);
        if (publishedAxis.Length() > 0.0001f)
            return publishedAxis;

        Vector localAxis = VrHandMath::Normalize(MagazineInteractionResolveBoltPullAxisLocal(vr));
        if (localAxis.Length() > 0.0001f && MagazineInteractionMatrixBasisLooksValid(boltRestWorld))
        {
            Vector worldAxis = MagazineInteractionMatrixLocalVectorToWorld(boltRestWorld, localAxis);
            worldAxis = VrHandMath::Normalize(worldAxis);
            if (worldAxis.Length() > 0.0001f)
                return worldAxis;
        }

        return Vector(-1.0f, 0.0f, 0.0f);
    }

    VrHandMatrix4 MagazineInteractionBuildControllerRelation(
        const VrHandMatrix4& controllerWorld,
        const VrHandMatrix4& magazineWorld)
    {
        VrHandMatrix4 relation = VrHandMath::Identity();

        const Vector controllerOrigin = MagazineInteractionMatrixOrigin(controllerWorld);
        const Vector controllerAxes[3] =
        {
            MagazineInteractionMatrixAxis(controllerWorld, 0),
            MagazineInteractionMatrixAxis(controllerWorld, 1),
            MagazineInteractionMatrixAxis(controllerWorld, 2)
        };
        const Vector magazineOrigin = MagazineInteractionMatrixOrigin(magazineWorld);
        const Vector delta = magazineOrigin - controllerOrigin;
        const Vector localOrigin(
            VrHandMath::Dot(delta, controllerAxes[0]),
            VrHandMath::Dot(delta, controllerAxes[1]),
            VrHandMath::Dot(delta, controllerAxes[2]));

        for (int column = 0; column < 3; ++column)
        {
            const Vector magazineAxis = MagazineInteractionMatrixAxis(magazineWorld, column);
            VrHandMath::Set(relation, 0, column, VrHandMath::Dot(magazineAxis, controllerAxes[0]));
            VrHandMath::Set(relation, 1, column, VrHandMath::Dot(magazineAxis, controllerAxes[1]));
            VrHandMath::Set(relation, 2, column, VrHandMath::Dot(magazineAxis, controllerAxes[2]));
        }
        VrHandMath::Set(relation, 0, 3, localOrigin.x);
        VrHandMath::Set(relation, 1, 3, localOrigin.y);
        VrHandMath::Set(relation, 2, 3, localOrigin.z);
        return relation;
    }

    VrHandMatrix4 MagazineInteractionBuildWorldFromControllerRelation(
        const VrHandMatrix4& controllerWorld,
        const VrHandMatrix4& relation)
    {
        VrHandMatrix4 out = VrHandMath::Identity();

        const Vector controllerOrigin = MagazineInteractionMatrixOrigin(controllerWorld);
        const Vector controllerAxes[3] =
        {
            MagazineInteractionMatrixAxis(controllerWorld, 0),
            MagazineInteractionMatrixAxis(controllerWorld, 1),
            MagazineInteractionMatrixAxis(controllerWorld, 2)
        };

        for (int column = 0; column < 3; ++column)
        {
            const Vector localAxis(
                VrHandMath::Get(relation, 0, column),
                VrHandMath::Get(relation, 1, column),
                VrHandMath::Get(relation, 2, column));
            const Vector worldAxis =
                controllerAxes[0] * localAxis.x +
                controllerAxes[1] * localAxis.y +
                controllerAxes[2] * localAxis.z;
            VrHandMath::Set(out, 0, column, worldAxis.x);
            VrHandMath::Set(out, 1, column, worldAxis.y);
            VrHandMath::Set(out, 2, column, worldAxis.z);
        }

        const Vector localOrigin(
            VrHandMath::Get(relation, 0, 3),
            VrHandMath::Get(relation, 1, 3),
            VrHandMath::Get(relation, 2, 3));
        const Vector worldOrigin =
            controllerOrigin +
            controllerAxes[0] * localOrigin.x +
            controllerAxes[1] * localOrigin.y +
            controllerAxes[2] * localOrigin.z;
        VrHandMath::Set(out, 0, 3, worldOrigin.x);
        VrHandMath::Set(out, 1, 3, worldOrigin.y);
        VrHandMath::Set(out, 2, 3, worldOrigin.z);
        return out;
    }

    Vector MagazineInteractionBoxCenterLocal(const MagazineInteractionBoxSnapshot& box)
    {
        return (box.mins + box.maxs) * 0.5f;
    }

    Vector MagazineInteractionMatrixPointWorld(const VrHandMatrix4& matrix, const Vector& localPoint)
    {
        return MagazineInteractionMatrixOrigin(matrix) +
            MagazineInteractionMatrixAxis(matrix, 0) * localPoint.x +
            MagazineInteractionMatrixAxis(matrix, 1) * localPoint.y +
            MagazineInteractionMatrixAxis(matrix, 2) * localPoint.z;
    }

    MagazineInteractionBoxSnapshot MagazineInteractionBuildWorldBoxSnapshot(
        const MagazineInteractionBoxSnapshot& localBox,
        const VrHandMatrix4& world)
    {
        MagazineInteractionBoxSnapshot out = localBox;
        out.origin = MagazineInteractionMatrixOrigin(world);
        out.axisX = MagazineInteractionMatrixAxis(world, 0);
        out.axisY = MagazineInteractionMatrixAxis(world, 1);
        out.axisZ = MagazineInteractionMatrixAxis(world, 2);
        out.publishedAt = std::chrono::steady_clock::now();
        return out;
    }

    MagazineInteractionBoxSnapshot MagazineInteractionBuildWorldBoxSnapshotAtCenter(
        const MagazineInteractionBoxSnapshot& localBox,
        const VrHandMatrix4& world,
        const Vector& desiredCenter)
    {
        MagazineInteractionBoxSnapshot out = MagazineInteractionBuildWorldBoxSnapshot(localBox, world);
        const Vector centerLocal = MagazineInteractionBoxCenterLocal(out);
        out.origin =
            desiredCenter -
            out.axisX * centerLocal.x -
            out.axisY * centerLocal.y -
            out.axisZ * centerLocal.z;
        return out;
    }

    void MagazineInteractionInflateLocalBox(Vector& mins, Vector& maxs, float padding)
    {
        if (!(padding > 0.0f))
            return;

        mins.x -= padding;
        mins.y -= padding;
        mins.z -= padding;
        maxs.x += padding;
        maxs.y += padding;
        maxs.z += padding;
    }

    Vector MagazineInteractionFreshMagazineHalfExtentsSourceUnits(const VR* vr)
    {
        if (!vr)
            return Vector(0.0f, 0.0f, 0.0f);

        return Vector(
            std::max(0.005f, vr->m_MagazineInteractionFreshMagazineBoxHalfExtentsMeters.x) * vr->m_VRScale,
            std::max(0.005f, vr->m_MagazineInteractionFreshMagazineBoxHalfExtentsMeters.y) * vr->m_VRScale,
            std::max(0.005f, vr->m_MagazineInteractionFreshMagazineBoxHalfExtentsMeters.z) * vr->m_VRScale);
    }

    // The drawn native off hand's fist, when it holds the spare (see
    // l4d2vr_ammo_grip::FistCenter): the spare is placed in it.
    // 2.0.12 (review s12 5b): the drawn hand AT the support controller, left or
    // right, through one construction (it used to be the model's left hand
    // only, so a gun in the left hand reloaded with a different anchor).
    Vector MagazineInteractionSupportControllerInViewmodelLayer(const VR* vr)
    {
        const Vector scene = vr->MagazineReloadSupportIsLeft() ? vr->m_LeftControllerPosAbs : vr->m_RightControllerPosAbs;
        Vector layer = scene;
        Vector reprojected{};
        if (MagazineInteractionReprojectScenePointToViewmodelLayer(vr, scene, reprojected))
            layer = reprojected;
        return layer;
    }

    bool MagazineInteractionNativeFist(const VR* vr, Vector& outWorld)
    {
        if (!vr || vr->m_VrHandsEnabled)
            return false;
        return vr->GetMagazineInteractionNativeSupportGrip(MagazineInteractionSupportControllerInViewmodelLayer(vr),
            &outWorld, nullptr);
    }

    // 2.0.12 (review s12 5a): the support hand's thumb-index pinch (shells).
    bool MagazineInteractionNativePinch(const VR* vr, Vector& outWorld)
    {
        if (!vr || vr->m_VrHandsEnabled)
            return false;
        return vr->GetMagazineInteractionNativeSupportGrip(MagazineInteractionSupportControllerInViewmodelLayer(vr),
            nullptr, &outWorld);
    }

    // How far up a spare magazine the fist closes, from its base (Pavlov holds
    // magazines low, the feed end clear of the hand to go in).
    constexpr float kSpareGripFromBase = 0.30f;
    constexpr float kShellBoxGripFromBase = 0.80f;

    Vector MagazineInteractionFreshMagazineHandAnchorLocal(
        const VR* vr,
        const MagazineInteractionBoxSnapshot& magazineBox)
    {
        Vector anchorLocal = MagazineInteractionBoxCenterLocal(magazineBox);
        if (vr && vr->m_VrHandsEnabled) return anchorLocal;
        Vector fist{};
        const bool inFist = MagazineInteractionNativeFist(vr, fist);
        const Vector size = magazineBox.maxs - magazineBox.mins;
        const int insertion = MagazineInteractionDominantAxis(vr ? vr->m_MagazineInteractionMagazineInsertionAxisLocal : Vector(0.0f, -1.0f, 0.0f));
        const int longest = size.x >= size.y && size.x >= size.z ? 0 : size.y >= size.z ? 1 : 2;
        // The pump and Chrome shotguns' shell bone box (about 0.13 m); the auto
        // shotgun and SPAS use their clip bone, whose larger box already sits
        // clear of the fingers with the grip offset below.
        constexpr float kSingleShellBoxMaxMeters = 0.15f;
        const float insertionLength = insertion == 0 ? size.x : insertion == 1 ? size.y : size.z;
        if (vr && vr->m_MagazineInteractionShotgunShellMode && longest == insertion &&
            insertionLength <= kSingleShellBoxMaxMeters * std::max(0.001f, vr->m_VRScale))
        {
            // 2.0.12: a single shell is pinched at its middle between the
            // thumb and index tips (Pavlov), not held by its base in the fist.
            return anchorLocal;
        }
        // In the drawn fist: the magazine passes through it along its length,
        // held low on that length.
        // The auto shotgun and SPAS draw their shell at the feed end of their
        // larger clip box: the fist closes there.
        if (inFist)
            return l4d2vr_ammo_grip::SpareGripPoint(magazineBox.mins, magazineBox.maxs,
                vr->m_MagazineInteractionMagazineInsertionAxisLocal,
                vr->m_MagazineInteractionShotgunShellMode ? kShellBoxGripFromBase : kSpareGripFromBase);
        const Vector freshHalf = MagazineInteractionFreshMagazineHalfExtentsSourceUnits(vr);
        const float configuredHeight = freshHalf.z * 2.0f;
        const float fallbackHeight = std::max(0.0f, magazineBox.maxs.z - magazineBox.mins.z);
        const float boxHeight = configuredHeight > 0.0f ? configuredHeight : fallbackHeight;
        anchorLocal.z -= boxHeight * 0.5f;
        return anchorLocal;
    }

    bool MagazineInteractionBuildModelBasisWorld(
        const MagazineInteractionBoxSnapshot& box,
        VrHandMatrix4& outWorld)
    {
        if (!box.modelBasisValid)
            return false;

        outWorld = VrHandMath::Identity();
        const Vector axisX = MagazineInteractionNormalizeAxis(box.modelAxisX, Vector(1.0f, 0.0f, 0.0f));
        const Vector axisY = MagazineInteractionNormalizeAxis(box.modelAxisY, Vector(0.0f, 1.0f, 0.0f));
        const Vector axisZ = MagazineInteractionNormalizeAxis(box.modelAxisZ, Vector(0.0f, 0.0f, 1.0f));
        VrHandMath::Set(outWorld, 0, 0, axisX.x);
        VrHandMath::Set(outWorld, 1, 0, axisX.y);
        VrHandMath::Set(outWorld, 2, 0, axisX.z);
        VrHandMath::Set(outWorld, 0, 1, axisY.x);
        VrHandMath::Set(outWorld, 1, 1, axisY.y);
        VrHandMath::Set(outWorld, 2, 1, axisY.z);
        VrHandMath::Set(outWorld, 0, 2, axisZ.x);
        VrHandMath::Set(outWorld, 1, 2, axisZ.y);
        VrHandMath::Set(outWorld, 2, 2, axisZ.z);
        VrHandMath::Set(outWorld, 0, 3, box.modelOrigin.x);
        VrHandMath::Set(outWorld, 1, 3, box.modelOrigin.y);
        VrHandMath::Set(outWorld, 2, 3, box.modelOrigin.z);
        return MagazineInteractionMatrixLooksRenderable(outWorld);
    }

    bool MagazineInteractionBuildCurrentViewmodelModelBasisWorld(
        const VR* vr,
        VrHandMatrix4& outWorld,
        l4d2vr_dual::Hand hand = l4d2vr_dual::Hand::Right)
    {
        if (!vr)
            return false;

        VR* mutableVr = const_cast<VR*>(vr);
        const Vector origin = mutableVr->GetRecommendedViewmodelAbsPos();
        const QAngle angles = mutableVr->GetRecommendedViewmodelAbsAngle();

        Vector forward{};
        Vector right{};
        Vector up{};
        QAngle::AngleVectors(angles, &forward, &right, &up);
        forward = MagazineInteractionNormalizeAxis(forward, Vector(1.0f, 0.0f, 0.0f));
        right = MagazineInteractionNormalizeAxis(right, Vector(0.0f, 1.0f, 0.0f));
        up = MagazineInteractionNormalizeAxis(up, Vector(0.0f, 0.0f, 1.0f));

        outWorld = VrHandMath::Identity();
        VrHandMath::Set(outWorld, 0, 0, forward.x);
        VrHandMath::Set(outWorld, 1, 0, forward.y);
        VrHandMath::Set(outWorld, 2, 0, forward.z);
        VrHandMath::Set(outWorld, 0, 1, right.x);
        VrHandMath::Set(outWorld, 1, 1, right.y);
        VrHandMath::Set(outWorld, 2, 1, right.z);
        VrHandMath::Set(outWorld, 0, 2, up.x);
        VrHandMath::Set(outWorld, 1, 2, up.y);
        VrHandMath::Set(outWorld, 2, 2, up.z);
        VrHandMath::Set(outWorld, 0, 3, origin.x);
        VrHandMath::Set(outWorld, 1, 3, origin.y);
        VrHandMath::Set(outWorld, 2, 3, origin.z);
        if (hand == l4d2vr_dual::Hand::Left)
        {
            VrHandMatrix4 rightController{}, leftController{};
            if (!vr->BuildPistolControllerWorld(false, rightController) ||
                !vr->BuildPistolControllerWorld(true, leftController)) return false;
            l4d2vr_dual::Matrix3x4 rightFrame{}, leftFrame{}, identity{}, delta{};
            for (int row = 0; row < 3; ++row)
            {
                identity.m[row][row] = 1.0f;
                for (int col = 0; col < 4; ++col)
                {
                    rightFrame.m[row][col] = VrHandMath::Get(rightController, row, col);
                    leftFrame.m[row][col] = VrHandMath::Get(leftController, row, col);
                }
            }
            if (!l4d2vr_dual::Retarget(rightFrame, leftFrame, identity, identity, delta)) return false;
            VrHandMatrix4 transfer = VrHandMath::Identity();
            for (int row = 0; row < 3; ++row)
                for (int col = 0; col < 4; ++col)
                    VrHandMath::Set(transfer, row, col, delta.m[row][col]);
            outWorld = VrHandMath::Multiply(transfer, outWorld);
        }
        else if (hand != l4d2vr_dual::Hand::Right) return false;
        return MagazineInteractionMatrixLooksRenderable(outWorld);
    }

    bool MagazineInteractionBuildPublishedViewmodelAnchorWorld(
        const MagazineInteractionBoxSnapshot& box,
        VrHandMatrix4& outWorld)
    {
        if (!box.viewmodelAnchorBasisValid)
            return false;

        outWorld = VrHandMath::Identity();
        const Vector axisX = MagazineInteractionNormalizeAxis(box.viewmodelAnchorAxisX, Vector(1.0f, 0.0f, 0.0f));
        const Vector axisY = MagazineInteractionNormalizeAxis(box.viewmodelAnchorAxisY, Vector(0.0f, 1.0f, 0.0f));
        const Vector axisZ = MagazineInteractionNormalizeAxis(box.viewmodelAnchorAxisZ, Vector(0.0f, 0.0f, 1.0f));
        VrHandMath::Set(outWorld, 0, 0, axisX.x);
        VrHandMath::Set(outWorld, 1, 0, axisX.y);
        VrHandMath::Set(outWorld, 2, 0, axisX.z);
        VrHandMath::Set(outWorld, 0, 1, axisY.x);
        VrHandMath::Set(outWorld, 1, 1, axisY.y);
        VrHandMath::Set(outWorld, 2, 1, axisY.z);
        VrHandMath::Set(outWorld, 0, 2, axisZ.x);
        VrHandMath::Set(outWorld, 1, 2, axisZ.y);
        VrHandMath::Set(outWorld, 2, 2, axisZ.z);
        VrHandMath::Set(outWorld, 0, 3, box.viewmodelAnchorOrigin.x);
        VrHandMath::Set(outWorld, 1, 3, box.viewmodelAnchorOrigin.y);
        VrHandMath::Set(outWorld, 2, 3, box.viewmodelAnchorOrigin.z);
        return MagazineInteractionMatrixLooksRenderable(outWorld);
    }

    bool MagazineInteractionRebaseBoxToCurrentViewmodelModelBasis(
        const VR* vr,
        const MagazineInteractionBoxSnapshot& sourceBox,
        MagazineInteractionBoxSnapshot& outBox,
        VrHandMatrix4& outWorld)
    {
        VrHandMatrix4 oldAnchorWorld{};
        if (!MagazineInteractionBuildPublishedViewmodelAnchorWorld(sourceBox, oldAnchorWorld))
            return false;

        VrHandMatrix4 currentAnchorWorld{};
        if (!vr || !l4d2vr_dual::ContactHandMatches(sourceBox.anchorHand, vr->GetPrimaryPistolHand()) ||
            !MagazineInteractionBuildCurrentViewmodelModelBasisWorld(vr, currentAnchorWorld, sourceBox.anchorHand))
            return false;

        const VrHandMatrix4 sourceWorld = MagazineInteractionBuildBoxWorld(sourceBox);
        if (!MagazineInteractionMatrixLooksRenderable(sourceWorld))
            return false;

        const VrHandMatrix4 anchorToBox = MagazineInteractionBuildControllerRelation(
            oldAnchorWorld,
            sourceWorld);
        if (!MagazineInteractionMatrixBasisLooksValid(anchorToBox))
            return false;

        outWorld = MagazineInteractionBuildWorldFromControllerRelation(
            currentAnchorWorld,
            anchorToBox);
        if (!MagazineInteractionMatrixLooksRenderable(outWorld))
            return false;

        outBox = sourceBox;
        outBox.origin = MagazineInteractionMatrixOrigin(outWorld);
        outBox.axisX = MagazineInteractionMatrixAxis(outWorld, 0);
        outBox.axisY = MagazineInteractionMatrixAxis(outWorld, 1);
        outBox.axisZ = MagazineInteractionMatrixAxis(outWorld, 2);
        outBox.viewmodelAnchorBasisValid = true;
        outBox.viewmodelAnchorOrigin = MagazineInteractionMatrixOrigin(currentAnchorWorld);
        outBox.viewmodelAnchorAxisX = MagazineInteractionMatrixAxis(currentAnchorWorld, 0);
        outBox.viewmodelAnchorAxisY = MagazineInteractionMatrixAxis(currentAnchorWorld, 1);
        outBox.viewmodelAnchorAxisZ = MagazineInteractionMatrixAxis(currentAnchorWorld, 2);
        const Vector sourcePullAxis = VrHandMath::Normalize(sourceBox.pullAxisWorld);
        if (sourcePullAxis.Length() > 0.0001f)
        {
            Vector rebasedPullAxis = MagazineInteractionMatrixLocalVectorToWorld(
                currentAnchorWorld,
                MagazineInteractionWorldVectorToMatrixLocal(oldAnchorWorld, sourcePullAxis));
            rebasedPullAxis = VrHandMath::Normalize(rebasedPullAxis);
            if (rebasedPullAxis.Length() > 0.0001f)
                outBox.pullAxisWorld = rebasedPullAxis;
        }
        outBox.publishedAt = std::chrono::steady_clock::now();
        return true;
    }

    void MagazineInteractionProjectBoxOntoAxis(
        const VrHandMatrix4& world,
        const MagazineInteractionBoxSnapshot& box,
        const Vector& axis,
        float& outMin,
        float& outMax)
    {
        outMin = FLT_MAX;
        outMax = -FLT_MAX;
        for (int z = 0; z <= 1; ++z)
        {
            for (int y = 0; y <= 1; ++y)
            {
                for (int x = 0; x <= 1; ++x)
                {
                    const Vector local(
                        x ? box.maxs.x : box.mins.x,
                        y ? box.maxs.y : box.mins.y,
                        z ? box.maxs.z : box.mins.z);
                    const float projected = VrHandMath::Dot(
                        MagazineInteractionMatrixPointWorld(world, local),
                        axis);
                    outMin = std::min(outMin, projected);
                    outMax = std::max(outMax, projected);
                }
            }
        }
    }

    float MagazineInteractionIntervalOverlap(float aMin, float aMax, float bMin, float bMax)
    {
        return std::max(0.0f, std::min(aMax, bMax) - std::max(aMin, bMin));
    }

    VrHandMatrix4 MagazineInteractionBuildWorldAtBoxCenter(
        const VrHandMatrix4& orientationWorld,
        const MagazineInteractionBoxSnapshot& box,
        const Vector& desiredCenter)
    {
        VrHandMatrix4 out = orientationWorld;
        const Vector axisX = MagazineInteractionMatrixAxis(orientationWorld, 0);
        const Vector axisY = MagazineInteractionMatrixAxis(orientationWorld, 1);
        const Vector axisZ = MagazineInteractionMatrixAxis(orientationWorld, 2);
        const Vector centerLocal = MagazineInteractionBoxCenterLocal(box);
        const Vector origin =
            desiredCenter -
            axisX * centerLocal.x -
            axisY * centerLocal.y -
            axisZ * centerLocal.z;

        VrHandMath::Set(out, 0, 0, axisX.x);
        VrHandMath::Set(out, 1, 0, axisX.y);
        VrHandMath::Set(out, 2, 0, axisX.z);
        VrHandMath::Set(out, 0, 1, axisY.x);
        VrHandMath::Set(out, 1, 1, axisY.y);
        VrHandMath::Set(out, 2, 1, axisY.z);
        VrHandMath::Set(out, 0, 2, axisZ.x);
        VrHandMath::Set(out, 1, 2, axisZ.y);
        VrHandMath::Set(out, 2, 2, axisZ.z);
        VrHandMath::Set(out, 0, 3, origin.x);
        VrHandMath::Set(out, 1, 3, origin.y);
        VrHandMath::Set(out, 2, 3, origin.z);
        return out;
    }

    VrHandMatrix4 MagazineInteractionBuildFreshHandMagazineWorldFromController(
        const VR* vr,
        const VrHandMatrix4& controllerWorld)
    {
        if (!vr)
            return VrHandMath::Identity();

        const VrHandMatrix4 local = MagazineInteractionBuildLocalTransform(
            vr->m_VRScale,
            vr->m_MagazineInteractionMagazineHandOffsetMeters,
            vr->m_MagazineInteractionMagazineHandRotationOffsetDeg);
        return VrHandMath::Multiply(controllerWorld, local);
    }

    VrHandMatrix4 MagazineInteractionBuildRenderSnapshotLeftControllerWorld(const VR* vr)
    {
        if (!vr)
            return VrHandMath::Identity();

        VR* mutableVr = const_cast<VR*>(vr);
        const bool supportLeft = vr->MagazineReloadSupportIsLeft();
        const Vector leftControllerPos = supportLeft ? mutableVr->GetLeftControllerAbsPos() : mutableVr->GetRightControllerAbsPos();
        const QAngle leftControllerAng = supportLeft ? mutableVr->GetLeftControllerAbsAngle() : mutableVr->GetRightControllerAbsAngle();
        Vector leftForward{};
        Vector leftRight{};
        Vector leftUp{};
        QAngle::AngleVectors(leftControllerAng, &leftForward, &leftRight, &leftUp);
        return MagazineInteractionBuildViewmodelReprojectedControllerWorld(
            vr,
            leftControllerPos,
            leftForward,
            leftRight,
            leftUp);
    }

    bool MagazineInteractionTryBuildHeldMagazineWorldFromRenderSnapshot(
        const VR* vr,
        bool freshMagazine,
        VrHandMatrix4& outWorld)
    {
        if (!vr || !VR::t_UseRenderFrameSnapshot || !vr->m_MagazineInteractionSocketValid)
            return false;

        const VrHandMatrix4 controllerWorld = MagazineInteractionBuildRenderSnapshotLeftControllerWorld(vr);
        if (!MagazineInteractionMatrixLooksRenderable(controllerWorld))
            return false;

        if (freshMagazine)
        {
            const l4d2vr_ammo_grip::Pose pose{vr->m_MagazineInteractionControllerToMagazine,
                vr->m_MagazineInteractionHeldMagazineCenterOffsetLocal};
            return l4d2vr_ammo_grip::Follow(controllerWorld, pose,
                MagazineInteractionBoxCenterLocal(vr->m_MagazineInteractionSocketBox), outWorld);
        }

        VrHandMatrix4 orientationWorld = MagazineInteractionBuildWorldFromControllerRelation(
            controllerWorld,
            vr->m_MagazineInteractionControllerToMagazine);
        if (!MagazineInteractionMatrixBasisLooksValid(orientationWorld))
            orientationWorld = MagazineInteractionBuildFreshHandMagazineWorldFromController(vr, controllerWorld);
        if (freshMagazine && !MagazineInteractionMatrixBasisLooksValid(orientationWorld))
            orientationWorld = controllerWorld;
        if (!MagazineInteractionMatrixBasisLooksValid(orientationWorld))
            return false;

        const Vector desiredCenter =
            MagazineInteractionMatrixOrigin(controllerWorld) +
            MagazineInteractionMatrixLocalVectorToWorld(
                controllerWorld,
                vr->m_MagazineInteractionHeldMagazineCenterOffsetLocal);
        outWorld = MagazineInteractionBuildWorldAtBoxCenter(
            orientationWorld,
            vr->m_MagazineInteractionSocketBox,
            desiredCenter);
        return MagazineInteractionMatrixLooksRenderable(outWorld);
    }

    bool MagazineInteractionTryGetRenderSnapshotHmdPosAbs(const VR* vr, Vector& outHmdPosAbs)
    {
        if (!vr || !VR::t_UseRenderFrameSnapshot)
            return false;

        Vector viewOrigin{};
        Vector forward{};
        Vector right{};
        Vector up{};
        if (!MagazineInteractionResolveViewFrame(vr, viewOrigin, forward, right, up))
            return false;

        const float eyeZ = vr->m_EyeZ * vr->m_VRScale;
        if (!std::isfinite(eyeZ))
            return false;

        outHmdPosAbs = viewOrigin + forward * eyeZ;
        return std::isfinite(outHmdPosAbs.x) &&
            std::isfinite(outHmdPosAbs.y) &&
            std::isfinite(outHmdPosAbs.z);
    }

    bool MagazineInteractionTryBuildWaitingFreshMagazineWorldFromRenderSnapshot(
        const VR* vr,
        VrHandMatrix4& outWorld)
    {
        if (!vr || !VR::t_UseRenderFrameSnapshot || !vr->m_MagazineInteractionSocketValid)
            return false;

        {
            Vector pouch{}, forward{}, right{};
            if (MagazineInteractionResolvePavlovPouch(vr, pouch, forward, right))
            {
                Vector reprojected{};
                if (MagazineInteractionReprojectScenePointToViewmodelLayer(vr, pouch, reprojected))
                    pouch = reprojected;
                return l4d2vr_ammo_grip::BodyWorldUpright(forward, right, pouch,
                    MagazineInteractionBoxCenterLocal(vr->m_MagazineInteractionSocketBox), outWorld) &&
                    MagazineInteractionMatrixLooksRenderable(outWorld);
            }
        }

        Vector hmdPosAbs{};
        if (!MagazineInteractionTryGetRenderSnapshotHmdPosAbs(vr, hmdPosAbs))
            return false;

        Vector bodyForward{};
        Vector bodyRight{};
        if (!MagazineInteractionResolveFreshPickupBodyAxes(vr, bodyForward, bodyRight))
            return false;

        const Vector worldUp(0.0f, 0.0f, 1.0f);
        Vector bodyOrigin = hmdPosAbs
            + bodyForward * (vr->m_InventoryBodyOriginOffset.x * vr->m_VRScale)
            + bodyRight * (vr->m_InventoryBodyOriginOffset.y * vr->m_VRScale)
            + worldUp * (vr->m_InventoryBodyOriginOffset.z * vr->m_VRScale);
        if (vr->m_BodyGripInventoryEnabled)
            vr->GetBodyInventoryPose(bodyOrigin, bodyForward, bodyRight);
        const Vector pickupOffsetMeters = MagazineInteractionFreshMagazinePickupOffsetMeters(vr);
        const Vector pickup = bodyOrigin
            + bodyForward * (pickupOffsetMeters.x * vr->m_VRScale)
            + bodyRight * (pickupOffsetMeters.y * vr->m_VRScale)
            + worldUp * (pickupOffsetMeters.z * vr->m_VRScale);

        Vector viewmodelPickup = pickup;
        Vector reprojectedPickup{};
        if (MagazineInteractionReprojectScenePointToViewmodelLayer(vr, pickup, reprojectedPickup))
            viewmodelPickup = reprojectedPickup;

        return l4d2vr_ammo_grip::BodyWorld(bodyForward, bodyRight, viewmodelPickup,
            MagazineInteractionBoxCenterLocal(vr->m_MagazineInteractionSocketBox), outWorld) &&
            MagazineInteractionMatrixLooksRenderable(outWorld);
    }

    bool MagazineInteractionTryReadInt(const void* entity, int offset, int& out)
    {
        if (!entity || offset < 0)
            return false;
#if defined(_MSC_VER)
        __try
        {
#endif
            out = *reinterpret_cast<const int*>(reinterpret_cast<const unsigned char*>(entity) + offset);
            return true;
#if defined(_MSC_VER)
        }
        __except (l4d2vr_frame_perf::CountFault())
        {
            out = 0;
            return false;
        }
#endif
    }

    template <typename T>
    bool MagazineInteractionTryReadValue(const void* entity, int offset, T& out)
    {
        if (!entity || offset < 0)
            return false;
#if defined(_MSC_VER)
        __try
        {
#endif
            out = *reinterpret_cast<const T*>(reinterpret_cast<const unsigned char*>(entity) + offset);
            return true;
#if defined(_MSC_VER)
        }
        __except (l4d2vr_frame_perf::CountFault())
        {
            out = {};
            return false;
        }
#endif
    }

    template <typename T>
    bool MagazineInteractionTryWriteValue(void* entity, int offset, const T& value)
    {
        if (!entity || offset < 0)
            return false;
#if defined(_MSC_VER)
        __try
        {
#endif
            *reinterpret_cast<T*>(reinterpret_cast<unsigned char*>(entity) + offset) = value;
            return true;
#if defined(_MSC_VER)
        }
        __except (l4d2vr_frame_perf::CountFault())
        {
            return false;
        }
#endif
    }

    bool MagazineInteractionWeaponUsesDetachableMagazine(C_WeaponCSBase::WeaponID weaponId)
    {
        switch (weaponId)
        {
        case C_WeaponCSBase::WeaponID::PISTOL:
        case C_WeaponCSBase::WeaponID::UZI:
        case C_WeaponCSBase::WeaponID::M16A1:
        case C_WeaponCSBase::WeaponID::HUNTING_RIFLE:
        case C_WeaponCSBase::WeaponID::MAC10:
        case C_WeaponCSBase::WeaponID::SCAR:
        case C_WeaponCSBase::WeaponID::SNIPER_MILITARY:
        case C_WeaponCSBase::WeaponID::AK47:
        case C_WeaponCSBase::WeaponID::MAGNUM:
        case C_WeaponCSBase::WeaponID::MP5:
        case C_WeaponCSBase::WeaponID::SG552:
        case C_WeaponCSBase::WeaponID::AWP:
        case C_WeaponCSBase::WeaponID::SCOUT:
            return true;
        default:
            return false;
        }
    }

    bool MagazineInteractionWeaponUsesShotgunShells(C_WeaponCSBase::WeaponID weaponId)
    {
        switch (weaponId)
        {
        case C_WeaponCSBase::WeaponID::PUMPSHOTGUN:
        case C_WeaponCSBase::WeaponID::SHOTGUN_CHROME:
        case C_WeaponCSBase::WeaponID::AUTOSHOTGUN:
        case C_WeaponCSBase::WeaponID::SPAS:
            return true;
        default:
            return false;
        }
    }

    bool MagazineInteractionPublishedBoxMatchesWeapon(
        const MagazineInteractionBoxSnapshot& box,
        C_WeaponCSBase::WeaponID activeWeaponId)
    {
        const int modelWeaponId = MagazineInteractionInferWeaponIdFromModelName(box.modelName);
        return modelWeaponId <= 0 || modelWeaponId == static_cast<int>(activeWeaponId);
    }

    bool MagazineInteractionWeaponUsesSinglePumpSound(C_WeaponCSBase::WeaponID weaponId)
    {
        return weaponId == C_WeaponCSBase::WeaponID::PUMPSHOTGUN ||
            weaponId == C_WeaponCSBase::WeaponID::SHOTGUN_CHROME;
    }

    bool MagazineInteractionWeaponUsesPhysicalReload(C_WeaponCSBase::WeaponID weaponId)
    {
        return MagazineInteractionWeaponUsesDetachableMagazine(weaponId) ||
            MagazineInteractionWeaponUsesShotgunShells(weaponId);
    }

    bool VrHandsLongWeapon(C_WeaponCSBase::WeaponID weaponId)
    {
        switch (weaponId)
        {
        case C_WeaponCSBase::WeaponID::UZI:
        case C_WeaponCSBase::WeaponID::PUMPSHOTGUN:
        case C_WeaponCSBase::WeaponID::AUTOSHOTGUN:
        case C_WeaponCSBase::WeaponID::M16A1:
        case C_WeaponCSBase::WeaponID::HUNTING_RIFLE:
        case C_WeaponCSBase::WeaponID::MAC10:
        case C_WeaponCSBase::WeaponID::SHOTGUN_CHROME:
        case C_WeaponCSBase::WeaponID::SCAR:
        case C_WeaponCSBase::WeaponID::SNIPER_MILITARY:
        case C_WeaponCSBase::WeaponID::SPAS:
        case C_WeaponCSBase::WeaponID::GRENADE_LAUNCHER:
        case C_WeaponCSBase::WeaponID::AK47:
        case C_WeaponCSBase::WeaponID::MP5:
        case C_WeaponCSBase::WeaponID::SG552:
        case C_WeaponCSBase::WeaponID::AWP:
        case C_WeaponCSBase::WeaponID::SCOUT:
        case C_WeaponCSBase::WeaponID::M60:
        case C_WeaponCSBase::WeaponID::MACHINEGUN:
            return true;
        default:
            return false;
        }
    }

    float GetMagazineInteractionEmptyClipAutoEjectFreezeDelaySeconds(C_WeaponCSBase::WeaponID weaponId)
    {
        switch (weaponId)
        {
        case C_WeaponCSBase::WeaponID::PISTOL:
            return 0.12f;
        case C_WeaponCSBase::WeaponID::MAGNUM:
            return 0.12f;
        case C_WeaponCSBase::WeaponID::UZI:
            return 0.15f;
        case C_WeaponCSBase::WeaponID::MAC10:
            return 0.15f;
        case C_WeaponCSBase::WeaponID::MP5:
            return 0.15f;
        case C_WeaponCSBase::WeaponID::M16A1:
            return 0.08f;
        case C_WeaponCSBase::WeaponID::AK47:
            return 0.08f;
        case C_WeaponCSBase::WeaponID::SCAR:
            return 0.08f;
        case C_WeaponCSBase::WeaponID::SG552:
            return 0.005f;
            return 0.0f;
        case C_WeaponCSBase::WeaponID::SNIPER_MILITARY:
            return 0.0f;
        case C_WeaponCSBase::WeaponID::AWP:
            return 0.0f;
        case C_WeaponCSBase::WeaponID::SCOUT:
            return 0.0f;
        case C_WeaponCSBase::WeaponID::M60:
            return 0.0f;
        case C_WeaponCSBase::WeaponID::PUMPSHOTGUN:
            return 0.25f;
        case C_WeaponCSBase::WeaponID::SHOTGUN_CHROME:
            return 0.25f;
        case C_WeaponCSBase::WeaponID::AUTOSHOTGUN:
            return 0.25f;
        case C_WeaponCSBase::WeaponID::SPAS:
            return 0.25f;
        default:
            return 0.18f;
        }
    }

    bool MagazineInteractionClearDetachableClientReloadState(C_WeaponCSBase* clientWeapon)
    {
        if (!clientWeapon)
            return false;

        constexpr int kClientNextPrimaryAttackOffset = 0x960;       // DT_BaseCombatWeapon::m_flNextPrimaryAttack
        constexpr int kClientNextSecondaryAttackOffset = 0x964;     // DT_BaseCombatWeapon::m_flNextSecondaryAttack
        constexpr int kClientTimeWeaponIdleOffset = 0x990;          // DT_BaseCombatWeapon::m_flTimeWeaponIdle
        constexpr int kClientBaseWeaponInReloadOffset = 0x9BD;      // DT_BaseCombatWeapon::m_bInReload
        constexpr int kClientPartialReloadStageOffset = 0xCE8;      // DT_WeaponCSBase::m_partialReloadStage
        constexpr int kClientReloadFromEmptyOffset = 0xCEF;         // DT_WeaponCSBase::m_reloadFromEmpty

        const bool wroteNextPrimaryAttack =
            MagazineInteractionTryWriteValue<float>(clientWeapon, kClientNextPrimaryAttackOffset, 0.0f);
        const bool wroteNextSecondaryAttack =
            MagazineInteractionTryWriteValue<float>(clientWeapon, kClientNextSecondaryAttackOffset, 0.0f);
        const bool wroteTimeWeaponIdle =
            MagazineInteractionTryWriteValue<float>(clientWeapon, kClientTimeWeaponIdleOffset, 0.0f);
        const bool wroteInReload =
            MagazineInteractionTryWriteValue<unsigned char>(clientWeapon, kClientBaseWeaponInReloadOffset, 0);
        const bool wrotePartialReloadStage =
            MagazineInteractionTryWriteValue<unsigned char>(clientWeapon, kClientPartialReloadStageOffset, 0);
        const bool wroteReloadFromEmpty =
            MagazineInteractionTryWriteValue<unsigned char>(clientWeapon, kClientReloadFromEmptyOffset, 0);
        return wroteNextPrimaryAttack || wroteNextSecondaryAttack || wroteTimeWeaponIdle ||
            wroteInReload || wrotePartialReloadStage || wroteReloadFromEmpty;
    }

    bool MagazineInteractionReserveValueLooksPlausible(int value)
    {
        return value >= 0 && value <= 5000;
    }

    bool MagazineInteractionWeaponRequiresManualBolt(C_WeaponCSBase::WeaponID weaponId)
    {
        return MagazineInteractionWeaponUsesPhysicalReload(weaponId);
    }

    int MagazineInteractionDefaultMaxClip(C_WeaponCSBase::WeaponID weaponId, const std::string& modelName)
    {
        std::string lowerModel = modelName;
        std::transform(lowerModel.begin(), lowerModel.end(), lowerModel.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        switch (weaponId)
        {
        case C_WeaponCSBase::WeaponID::PISTOL:
            return (lowerModel.find("dual_pistol") != std::string::npos || lowerModel.find("dual_pistola") != std::string::npos) ? 30 : 15;
        case C_WeaponCSBase::WeaponID::MAGNUM: return 8;
        case C_WeaponCSBase::WeaponID::UZI: return 50;
        case C_WeaponCSBase::WeaponID::MAC10: return 50;
        case C_WeaponCSBase::WeaponID::MP5: return 50;
        case C_WeaponCSBase::WeaponID::M16A1: return 50;
        case C_WeaponCSBase::WeaponID::AK47: return 40;
        case C_WeaponCSBase::WeaponID::SCAR: return 60;
        case C_WeaponCSBase::WeaponID::SG552: return 50;
        case C_WeaponCSBase::WeaponID::HUNTING_RIFLE: return 15;
        case C_WeaponCSBase::WeaponID::SNIPER_MILITARY: return 30;
        case C_WeaponCSBase::WeaponID::AWP: return 20;
        case C_WeaponCSBase::WeaponID::SCOUT: return 15;
        case C_WeaponCSBase::WeaponID::M60: return 150;
        case C_WeaponCSBase::WeaponID::PUMPSHOTGUN: return 8;
        case C_WeaponCSBase::WeaponID::SHOTGUN_CHROME: return 8;
        case C_WeaponCSBase::WeaponID::AUTOSHOTGUN: return 10;
        case C_WeaponCSBase::WeaponID::SPAS: return 10;
        default: return 0;
        }
    }

    std::string MagazineInteractionClipOutSoundSample(const VR* vr)
    {
        if (!vr)
            return std::string();

        std::string lowerModel = vr->m_MagazineInteractionMagazineModelName;
        std::transform(lowerModel.begin(), lowerModel.end(), lowerModel.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (lowerModel.find("dual_pistol") != std::string::npos ||
            lowerModel.find("dual_pistola") != std::string::npos)
        {
            return "weapons/dual_pistol/gunother/dualpistol_clip_out_1.wav";
        }
        if (lowerModel.find("desert_eagle") != std::string::npos ||
            lowerModel.find("magnum") != std::string::npos)
        {
            return "weapons/magnum/gunother/pistol_clip_out_1.wav";
        }
        if (lowerModel.find("pistol") != std::string::npos)
            return "weapons/pistol/gunother/pistol_clip_out_1.wav";
        if (lowerModel.find("rifle_ak47") != std::string::npos ||
            lowerModel.find("ak47") != std::string::npos)
        {
            return "weapons/rifle_ak47/gunother/rifle_clip_out_1.wav";
        }
        if (lowerModel.find("desert_rifle") != std::string::npos)
            return "weapons/rifle_desert/gunother/rifle_clip_out_1.wav";
        if (lowerModel.find("sg552") != std::string::npos)
            return "weapons/sg552/gunother/sg552_clipout.wav";
        if (lowerModel.find("silenced_smg") != std::string::npos ||
            lowerModel.find("smg_silenced") != std::string::npos)
        {
            return "weapons/smg_silenced/gunother/smg_clip_out_1.wav";
        }
        if (lowerModel.find("mp5") != std::string::npos)
            return "weapons/mp5navy/gunother/mp5_clipout.wav";
        if (lowerModel.find("smg") != std::string::npos ||
            lowerModel.find("uzi") != std::string::npos)
        {
            return "weapons/smg/gunother/smg_clip_out_1.wav";
        }
        if (lowerModel.find("huntingrifle") != std::string::npos ||
            lowerModel.find("hunting_rifle") != std::string::npos)
        {
            return "weapons/hunting_rifle/gunother/hunting_rifle_clipout.wav";
        }
        if (lowerModel.find("sniper_military") != std::string::npos)
            return "weapons/sniper_military/gunother/sniper_military_clip_out_1.wav";
        if (lowerModel.find("awp") != std::string::npos)
            return "weapons/awp/gunother/awp_clipout.wav";
        if (lowerModel.find("scout") != std::string::npos)
            return "weapons/scout/gunother/scout_clipout.wav";
        if (lowerModel.find("m60") != std::string::npos ||
            lowerModel.find("machinegun_m60") != std::string::npos)
        {
            return "weapons/machinegun_m60/gunother/rifle_clip_out_1.wav";
        }
        if (lowerModel.find("rifle") != std::string::npos ||
            lowerModel.find("sg552") != std::string::npos)
        {
            return "weapons/rifle/gunother/rifle_clip_out_1.wav";
        }
        return std::string();
    }

    std::string MagazineInteractionClipInSoundSample(const VR* vr)
    {
        if (!vr)
            return std::string();

        std::string lowerModel = vr->m_MagazineInteractionMagazineModelName;
        std::transform(lowerModel.begin(), lowerModel.end(), lowerModel.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (lowerModel.find("dual_pistol") != std::string::npos ||
            lowerModel.find("dual_pistola") != std::string::npos)
        {
            return "weapons/dual_pistol/gunother/dualpistol_clip_in_1.wav";
        }
        if (lowerModel.find("desert_eagle") != std::string::npos ||
            lowerModel.find("magnum") != std::string::npos)
        {
            return "weapons/magnum/gunother/pistol_clip_in_1.wav";
        }
        if (lowerModel.find("pistol") != std::string::npos)
            return "weapons/pistol/gunother/pistol_clip_in_1.wav";
        if (lowerModel.find("rifle_ak47") != std::string::npos ||
            lowerModel.find("ak47") != std::string::npos)
        {
            return "weapons/rifle_ak47/gunother/rifle_clip_in_1.wav";
        }
        if (lowerModel.find("desert_rifle") != std::string::npos)
            return "weapons/rifle_desert/gunother/rifle_clip_in_1.wav";
        if (lowerModel.find("sg552") != std::string::npos)
            return "weapons/sg552/gunother/sg552_clipin.wav";
        if (lowerModel.find("silenced_smg") != std::string::npos ||
            lowerModel.find("smg_silenced") != std::string::npos)
        {
            return "weapons/smg_silenced/gunother/smg_clip_in_1.wav";
        }
        if (lowerModel.find("mp5") != std::string::npos)
            return "weapons/mp5navy/gunother/mp5_clipin.wav";
        if (lowerModel.find("smg") != std::string::npos ||
            lowerModel.find("uzi") != std::string::npos)
        {
            return "weapons/smg/gunother/smg_clip_in_1.wav";
        }
        if (lowerModel.find("huntingrifle") != std::string::npos ||
            lowerModel.find("hunting_rifle") != std::string::npos)
        {
            return "weapons/hunting_rifle/gunother/hunting_rifle_clipin.wav";
        }
        if (lowerModel.find("sniper_military") != std::string::npos)
            return "weapons/sniper_military/gunother/sniper_military_clip_in_1.wav";
        if (lowerModel.find("awp") != std::string::npos)
            return "weapons/awp/gunother/awp_clipin.wav";
        if (lowerModel.find("scout") != std::string::npos)
            return "weapons/scout/gunother/scout_clipin.wav";
        if (lowerModel.find("m60") != std::string::npos ||
            lowerModel.find("machinegun_m60") != std::string::npos)
        {
            return "weapons/machinegun_m60/gunother/rifle_clip_in_1.wav";
        }
        if (lowerModel.find("rifle") != std::string::npos)
            return "weapons/rifle/gunother/rifle_clip_in_1.wav";
        return std::string();
    }

    std::string MagazineInteractionShotgunShellInSoundSample(const VR* vr)
    {
        if (!vr)
            return std::string();

        std::string lowerModel = vr->m_MagazineInteractionMagazineModelName;
        std::transform(lowerModel.begin(), lowerModel.end(), lowerModel.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (lowerModel.find("shotgun_chrome") != std::string::npos ||
            lowerModel.find("chrome") != std::string::npos)
        {
            return "weapons/shotgun/gunother/shotgun_load_shell_2.wav";
        }
        if (lowerModel.find("autoshotgun") != std::string::npos ||
            lowerModel.find("auto_shotgun") != std::string::npos)
        {
            return "weapons/auto_shotgun/gunother/auto_shotgun_load_shell_2.wav";
        }
        if (lowerModel.find("shotgun_spas") != std::string::npos ||
            lowerModel.find("spas") != std::string::npos)
        {
            return "weapons/auto_shotgun/gunother/auto_shotgun_load_shell_2.wav";
        }
        if (lowerModel.find("pumpshotgun") != std::string::npos ||
            lowerModel.find("pump_shotgun") != std::string::npos ||
            lowerModel.find("shotgun") != std::string::npos)
        {
            return "weapons/shotgun/gunother/shotgun_load_shell_2.wav";
        }
        return std::string();
    }

    std::string MagazineInteractionBoltSoundSample(const VR* vr, bool forward)
    {
        if (!vr)
            return std::string();

        std::string lowerModel = vr->m_MagazineInteractionMagazineModelName;
        std::transform(lowerModel.begin(), lowerModel.end(), lowerModel.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        const char* suffix = forward ? "forward" : "back";
        auto slide = [&](const char* directory, const char* stem, bool numbered = true) -> std::string
        {
            std::string sample = std::string("weapons/") + directory + "/gunother/" + stem + "_slide" + suffix;
            if (numbered)
                sample += "_1";
            sample += ".wav";
            return sample;
        };
        auto bolt = [&](const char* directory, const char* stem) -> std::string
        {
            return std::string("weapons/") + directory + "/gunother/" + stem + "_bolt" + suffix + ".wav";
        };

        if (lowerModel.find("dual_pistol") != std::string::npos ||
            lowerModel.find("dual_pistola") != std::string::npos)
        {
            return slide("dual_pistol", "dualpistol");
        }
        if (lowerModel.find("desert_eagle") != std::string::npos ||
            lowerModel.find("magnum") != std::string::npos)
        {
            return slide("magnum", "pistol");
        }
        if (lowerModel.find("pistol") != std::string::npos)
            return slide("pistol", "pistol");
        if (lowerModel.find("rifle_ak47") != std::string::npos ||
            lowerModel.find("ak47") != std::string::npos)
        {
            return slide("rifle_ak47", "rifle", false);
        }
        if (lowerModel.find("desert_rifle") != std::string::npos)
            return slide("rifle_desert", "rifle");
        if (lowerModel.find("sg552") != std::string::npos)
        {
            return forward
                ? "weapons/sg552/gunother/sg552_boltpullforward.wav"
                : "weapons/sg552/gunother/sg552_boltpull.wav";
        }
        if (lowerModel.find("silenced_smg") != std::string::npos ||
            lowerModel.find("smg_silenced") != std::string::npos)
        {
            return slide("smg_silenced", "smg");
        }
        // 2.0.14: the game ships mp5_slideback.wav only (no slideforward).
        if (lowerModel.find("mp5") != std::string::npos)
            return forward ? "weapons/smg/gunother/smg_slideforward_1.wav" : slide("mp5navy", "mp5", false);
        if (lowerModel.find("smg") != std::string::npos ||
            lowerModel.find("uzi") != std::string::npos)
        {
            return slide("smg", "smg");
        }
        if (lowerModel.find("huntingrifle") != std::string::npos ||
            lowerModel.find("hunting_rifle") != std::string::npos)
        {
            return bolt("hunting_rifle", "hunting_rifle");
        }
        if (lowerModel.find("sniper_military") != std::string::npos)
            return slide("sniper_military", "sniper_military");
        // 2.0.14: the AWP and Scout bolts are awp_bolt / awp_bolt_forward (there is
        // no *_boltback / *_boltforward), the M60's slides are not numbered.
        if (lowerModel.find("awp") != std::string::npos)
            return forward ? "weapons/awp/gunother/awp_bolt_forward.wav" : "weapons/awp/gunother/awp_bolt.wav";
        if (lowerModel.find("scout") != std::string::npos)
            return forward ? "weapons/scout/gunother/scout_bolt_forward.wav" : "weapons/scout/gunother/scout_bolt.wav";
        if (lowerModel.find("m60") != std::string::npos ||
            lowerModel.find("machinegun_m60") != std::string::npos)
        {
            return slide("machinegun_m60", "rifle", false);
        }
        if (lowerModel.find("shotgun_chrome") != std::string::npos ||
            lowerModel.find("pumpshotgun") != std::string::npos ||
            lowerModel.find("pump_shotgun") != std::string::npos)
        {
            return forward ? std::string() : "weapons/shotgun/gunother/shotgun_pump_1.wav";
        }
        if (lowerModel.find("autoshotgun") != std::string::npos ||
            lowerModel.find("auto_shotgun") != std::string::npos)
        {
            return forward
                ? "weapons/auto_shotgun/gunother/autoshotgun_boltforward.wav"
                : "weapons/auto_shotgun/gunother/autoshotgun_boltback.wav";
        }
        if (lowerModel.find("shotgun_spas") != std::string::npos ||
            lowerModel.find("spas") != std::string::npos)
        {
            return forward
                ? "weapons/auto_shotgun/gunother/autoshotgun_boltforward.wav"
                : "weapons/auto_shotgun/gunother/autoshotgun_boltback.wav";
        }
        if (lowerModel.find("rifle") != std::string::npos ||
            lowerModel.find("sg552") != std::string::npos)
        {
            return slide("rifle", "rifle");
        }
        return std::string();
    }

    std::string MagazineInteractionLowerAscii(std::string value)
    {
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return value;
    }

    bool MagazineInteractionSoundMatchesCurrentWeapon(const VR* vr, const char* sample)
    {
        if (!vr || !sample || !*sample)
            return false;

        const std::string lower = MagazineInteractionLowerAscii(sample);
        const std::string model = MagazineInteractionLowerAscii(vr->m_MagazineInteractionMagazineModelName);
        auto has = [&](const char* token) -> bool
            {
                return token && *token && lower.find(token) != std::string::npos;
            };
        auto modelHas = [&](const char* token) -> bool
            {
                return token && *token && model.find(token) != std::string::npos;
            };

        const bool knownSpecificWeapon =
            has("hunting_rifle") ||
            has("sniper_military") ||
            has("rifle_ak47") ||
            has("ak47") ||
            has("rifle_desert") ||
            has("desert_rifle") ||
            has("smg_silenced") ||
            has("silenced_smg") ||
            has("smg_mp5") ||
            has("mp5") ||
            has("desert_eagle") ||
            has("magnum") ||
            has("dual_pistol") ||
            has("dualpistol") ||
            has("snip_awp") ||
            has("awp") ||
            has("snip_scout") ||
            has("scout") ||
            has("machinegun_m60") ||
            has("m60") ||
            has("pumpshotgun") ||
            has("pump_shotgun") ||
            has("shotgun_chrome") ||
            has("autoshotgun") ||
            has("auto_shotgun") ||
            has("shotgun_spas") ||
            has("spas") ||
            has("shotgun");

        switch (static_cast<C_WeaponCSBase::WeaponID>(vr->m_MagazineInteractionWeaponId))
        {
        case C_WeaponCSBase::WeaponID::PISTOL:
            return has("pistol") && !has("magnum") && !has("desert_eagle");
        case C_WeaponCSBase::WeaponID::MAGNUM:
            return has("magnum") || has("desert_eagle") ||
                (has("pistol") && modelHas("desert_eagle"));
        case C_WeaponCSBase::WeaponID::UZI:
            return has("weapons/smg/gunother/") || has("weapons\\smg\\gunother\\") ||
                (has("smg") && !has("silenced") && !has("mp5"));
        case C_WeaponCSBase::WeaponID::MAC10:
            return has("smg_silenced") || has("silenced_smg") ||
                (has("smg") && modelHas("silenced_smg"));
        case C_WeaponCSBase::WeaponID::MP5:
            return has("mp5") || has("smg_mp5");
        case C_WeaponCSBase::WeaponID::M16A1:
            return has("weapons/rifle/gunother/") || has("weapons\\rifle\\gunother\\") ||
                (has("rifle") && modelHas("v_rifle.mdl"));
        case C_WeaponCSBase::WeaponID::AK47:
            return has("rifle_ak47") || has("ak47") ||
                ((has("weapons/rifle/gunother/") || has("weapons\\rifle\\gunother\\")) && modelHas("ak47"));
        case C_WeaponCSBase::WeaponID::SCAR:
            return has("rifle_desert") || has("desert_rifle") || has("scar");
        case C_WeaponCSBase::WeaponID::SG552:
            return has("sg552") ||
                ((has("weapons/rifle/gunother/") || has("weapons\\rifle\\gunother\\")) && modelHas("sg552"));
        case C_WeaponCSBase::WeaponID::HUNTING_RIFLE:
            return has("hunting_rifle") || has("huntingrifle");
        case C_WeaponCSBase::WeaponID::SNIPER_MILITARY:
            if (has("hunting_rifle") || has("huntingrifle"))
                return false;
            return has("sniper_military") || has("military_sniper");
        case C_WeaponCSBase::WeaponID::AWP:
            return has("awp") || has("snip_awp");
        case C_WeaponCSBase::WeaponID::SCOUT:
            return has("scout") || has("snip_scout");
        case C_WeaponCSBase::WeaponID::M60:
            return has("m60") || has("machinegun_m60") ||
                ((has("weapons/rifle/gunother/") || has("weapons\\rifle\\gunother\\")) && modelHas("m60"));
        case C_WeaponCSBase::WeaponID::PUMPSHOTGUN:
            return has("pumpshotgun") || has("pump_shotgun") ||
                ((has("weapons/shotgun/") || has("weapons\\shotgun\\")) && !has("chrome") && !has("spas"));
        case C_WeaponCSBase::WeaponID::SHOTGUN_CHROME:
            return has("shotgun_chrome") || has("chrome") ||
                ((has("weapons/shotgun/") || has("weapons\\shotgun\\")) && modelHas("shotgun_chrome"));
        case C_WeaponCSBase::WeaponID::AUTOSHOTGUN:
            return has("autoshotgun") || has("auto_shotgun");
        case C_WeaponCSBase::WeaponID::SPAS:
            return has("shotgun_spas") || has("spas");
        default:
            break;
        }

        return !knownSpecificWeapon;
    }

    void MagazineInteractionPlayClipOutSound(VR* vr)
    {
        if (!vr || !vr->m_Game)
            return;

        const std::string sample = MagazineInteractionClipOutSoundSample(vr);
        if (sample.empty())
        {
            Game::logMsg(
                "[VR][MagazineInteraction][Audio] no synthetic clip-out sample for model=%s weaponId=%d",
                vr->m_MagazineInteractionMagazineModelName.c_str(),
                vr->m_MagazineInteractionWeaponId);
            return;
        }

        if (!MagazineInteractionPlaySyntheticSound(
            vr,
            sample,
            vr->m_MagazineInteractionSyntheticClipOutSample,
            vr->m_MagazineInteractionSyntheticClipOutStarted,
            "clip-out"))
        {
            Game::logMsg(
                "[VR][MagazineInteraction][Audio] failed to play synthetic clip-out sample=%s",
                sample.c_str());
        }
    }

    void MagazineInteractionPlayClipInSound(VR* vr)
    {
        if (!vr || !vr->m_Game)
            return;

        const std::string sample =
            vr->m_MagazineInteractionShotgunShellMode
            ? MagazineInteractionShotgunShellInSoundSample(vr)
            : MagazineInteractionClipInSoundSample(vr);
        if (sample.empty())
        {
            Game::logMsg(
                "[VR][MagazineInteraction][Audio] no synthetic clip-in sample for model=%s weaponId=%d",
                vr->m_MagazineInteractionMagazineModelName.c_str(),
                vr->m_MagazineInteractionWeaponId);
            return;
        }

        if (!MagazineInteractionPlaySyntheticSound(
            vr,
            sample,
            vr->m_MagazineInteractionSyntheticClipInSample,
            vr->m_MagazineInteractionSyntheticClipInStarted,
            "clip-in"))
        {
            Game::logMsg(
                "[VR][MagazineInteraction][Audio] failed to play synthetic clip-in sample=%s",
                sample.c_str());
        }
    }

    void MagazineInteractionPlayBoltSound(VR* vr, bool forward)
    {
        if (!vr || !vr->m_Game)
            return;

        const auto weaponId = static_cast<C_WeaponCSBase::WeaponID>(vr->m_MagazineInteractionWeaponId);
        if (forward && MagazineInteractionWeaponUsesSinglePumpSound(weaponId))
        {
            Game::logMsg(
                "[VR][MagazineInteraction][Audio] skipped bolt-forward sound for single-sample pump shotgun model=%s weaponId=%d",
                vr->m_MagazineInteractionMagazineModelName.c_str(),
                vr->m_MagazineInteractionWeaponId);
            return;
        }

        const std::string sample = MagazineInteractionBoltSoundSample(vr, forward);
        if (MagazineInteractionPrepareSoundSamplePath(sample).empty())
        {
            Game::logMsg(
                "[VR][MagazineInteraction][Audio] no configured bolt-%s sample for model=%s weaponId=%d",
                forward ? "forward" : "back",
                vr->m_MagazineInteractionMagazineModelName.c_str(),
                vr->m_MagazineInteractionWeaponId);
            return;
        }

        if (forward)
        {
            MagazineInteractionPlaySyntheticSound(
                vr,
                sample,
                vr->m_MagazineInteractionSyntheticBoltForwardSample,
                vr->m_MagazineInteractionSyntheticBoltForwardStarted,
                "bolt-forward");
        }
        else
        {
            MagazineInteractionPlaySyntheticSound(
                vr,
                sample,
                vr->m_MagazineInteractionSyntheticBoltBackSample,
                vr->m_MagazineInteractionSyntheticBoltBackStarted,
                "bolt-back");
        }
    }

    const char* MagazineInteractionBlockedFireEmptySound(int weaponId)
    {
        const auto id = static_cast<C_WeaponCSBase::WeaponID>(weaponId);
        return (id == C_WeaponCSBase::WeaponID::PISTOL ||
            id == C_WeaponCSBase::WeaponID::MAGNUM)
            ? "ClipEmpty_Pistol"
            : "ClipEmpty_Rifle";
    }

    bool MagazineInteractionSoundLooksShotgunFire(const char* sample)
    {
        if (!sample || !*sample)
            return false;

        std::string lower(sample);
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return lower.find("shotgun_fire") != std::string::npos;
    }

    bool MagazineInteractionSoundLooksShotgunPump(const char* sample)
    {
        if (!sample || !*sample)
            return false;

        std::string lower(sample);
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return lower.find("shotgun_pump") != std::string::npos;
    }

    bool MagazineInteractionSoundLooksClipEmpty(const char* sample)
    {
        if (!sample || !*sample)
            return false;

        std::string lower(sample);
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return lower.find("clipempty") != std::string::npos ||
            lower.find("clip_empty") != std::string::npos ||
            lower.find("clip.empty") != std::string::npos ||
            lower.find("clip-empty") != std::string::npos;
    }

    uint32_t MagazineInteractionActiveWeaponHandle(Game* game, C_BasePlayer* player, C_WeaponCSBase* weapon)
    {
        if (!game || !game->m_ClientEntityList || !player || !weapon) return 0u;
        const int offset = game->FindRecvPropOffset("DT_TerrorPlayer", "m_hActiveWeapon");
        uint32_t handle = 0u;
        if (offset <= 0 || !MagazineInteractionTryReadValue(player, offset, handle) ||
            handle == 0u || handle == 0xffffffffu) return 0u;
#ifdef _MSC_VER
        __try
        {
#endif
            return game->m_ClientEntityList->GetClientEntityFromHandle(static_cast<int>(handle)) == weapon
                ? handle : 0u;
#ifdef _MSC_VER
        }
        __except (l4d2vr_frame_perf::CountFault()) { return 0u; }
#endif
    }

    bool MagazineInteractionReadActiveWeapon(
        C_BasePlayer* localPlayer,
        C_WeaponCSBase*& outWeapon,
        C_WeaponCSBase::WeaponID& outWeaponId,
        int& outClip)
    {
        outWeapon = nullptr;
        outWeaponId = C_WeaponCSBase::WeaponID::NONE;
        outClip = -1;
        if (!localPlayer)
            return false;
#if defined(_MSC_VER)
        __try
        {
#endif
            outWeapon = reinterpret_cast<C_WeaponCSBase*>(localPlayer->GetActiveWeapon());
            if (!outWeapon)
                return false;
            outWeaponId = outWeapon->GetWeaponID();
            if (!MagazineInteractionTryReadInt(outWeapon, VR::kClip1Offset, outClip))
                return false;
            return true;
#if defined(_MSC_VER)
        }
        __except (l4d2vr_frame_perf::CountFault())
        {
            outWeapon = nullptr;
            outWeaponId = C_WeaponCSBase::WeaponID::NONE;
            outClip = -1;
            return false;
        }
#endif
    }
}

l4d2vr_dual::Hand VR::GetPrimaryPistolHand() const
{
    return l4d2vr_dual::PrimaryHand(m_IsVREnabled && m_DualPistolsIndependentHandsEnabled && !m_MouseModeEnabled &&
        m_LeftHandPistolActive.load(std::memory_order_acquire),
        m_DualPistolsActive.load(std::memory_order_acquire), m_PistolOwnershipMask.load(std::memory_order_acquire));
}

bool VR::MagazineReloadSupportIsLeft() const
{
    return l4d2vr_dual::ReloadSupportIsLeft(GetPrimaryPistolHand());
}

unsigned VR::MagazineGripPhysicalMask() const
{
    unsigned mask = l4d2vr_dual::ReloadGripPhysicalMask(
        m_MagazineInteractionLeftHandPoseActive.load(std::memory_order_acquire) != 0u,
        GetPrimaryPistolHand(), ItemHandIsPhysicalLeft());
    // Dual reload: the free hand closes around the double magazine or a slide
    // (named targets HandRole::StackedMagazines / Slide, vr_dual_reload.h).
    for (int hand = 0; hand < 2; ++hand)
    {
        const auto role = GetDualReloadHandRole(hand == 1);
        if (role == l4d2vr_dual_reload::HandRole::StackedMagazines || role == l4d2vr_dual_reload::HandRole::Slide)
            mask |= IsGameplayHandLeftPhysical(hand == 1) ? 1u : 2u;
    }
    return mask;
}

bool VR::BuildPistolControllerWorld(bool left, VrHandMatrix4& outWorld) const
{
    outWorld = VrHandMath::Identity();
    {
        std::lock_guard<std::mutex> lock(m_WorldPoseTrackingSnapshotMutex);
        const auto now = GetTickCount64();
        const bool physicalLeft = IsGameplayHandLeftPhysical(left);
        const bool handValid = physicalLeft ? m_WorldPoseTrackingSnapshot.leftHandValid : m_WorldPoseTrackingSnapshot.rightHandValid;
        if (!m_WorldPoseTrackingSnapshot.initialized ||
            !l4d2vr_dual::ControllerFrameAvailable(m_WorldPoseTrackingSnapshot.hmdValid, handValid,
                m_WorldPoseTrackingSnapshot.capturedAtMs, now)) return false;
    }
    VR* mutableVr = const_cast<VR*>(this);
    const Vector origin = left ? mutableVr->GetLeftControllerAbsPos() : mutableVr->GetRightControllerAbsPos();
    const QAngle angles = left ? mutableVr->GetLeftControllerAbsAngle() : mutableVr->GetRightControllerAbsAngle();
    if (!std::isfinite(origin.x) || !std::isfinite(origin.y) || !std::isfinite(origin.z) ||
        !std::isfinite(angles.x) || !std::isfinite(angles.y) || !std::isfinite(angles.z)) return false;
    Vector forward{}, right{}, up{};
    QAngle::AngleVectors(angles, &forward, &right, &up);
    outWorld = MagazineInteractionBuildViewmodelReprojectedControllerWorld(this, origin, forward, right, up);
    return MagazineInteractionMatrixLooksRenderable(outWorld);
}

bool VR::ReadLeftPistolGloveWrist(Vector& wrist) const
{
    if (!m_VrHandsEnabled || !m_VrHandsGlovesEnabled || !m_VrHands || m_VrHandsTwoHandedGripActive) return false;
    Vector local{};
    if (!m_VrHands->ReadFreeWristModelPosition(IsGameplayHandLeftPhysical(true),m_InputActionFrame,local)) return false;
    VrHandMatrix4 tracked{};
    if (!BuildPistolControllerWorld(true,tracked)) return false;
    VR* mutableVr = const_cast<VR*>(this);
    const auto glove = VrHandMath::BuildControllerWorld(mutableVr->GetLeftControllerAbsPos(),
        mutableVr->GetLeftControllerAbsAngle(),m_VRScale,std::clamp(m_VrHandsModelScale,0.25f,4.0f),
        m_VrHandsLeftPoseOffsetMeters,m_VrHandsLeftPoseRotationOffsetDeg);
    wrist = MagazineInteractionMatrixPointWorld(glove,local);
    Vector projected{};
    if (!l4d2vr_interaction::Finite(wrist) ||
        !MagazineInteractionReprojectScenePointToViewmodelLayer(this,wrist,projected)) return false;
    wrist = projected;
    return l4d2vr_interaction::Finite(wrist);
}

void VR::PublishMagazineInteractionBox(
    const Vector& origin,
    const Vector& axisX,
    const Vector& axisY,
    const Vector& axisZ,
    const Vector& mins,
    const Vector& maxs,
    uint32_t frameSeq,
    int entityIndex,
    int boneIndex,
    const char* modelName,
    bool modelBasisValid,
    const Vector& modelOrigin,
    const Vector& modelAxisX,
    const Vector& modelAxisY,
    const Vector& modelAxisZ)
{
    if (t_MagazineContactHand == l4d2vr_dual::Hand::None) return;
    if (!m_MagazineInteractionEnabled &&
        !m_MagazineBoxDebugEnabled &&
        !m_MagazineInteractionCalibrationOverlayActive.load(std::memory_order_relaxed) &&
        !(m_IsVREnabled && (m_VrHandsEnabled || m_NativeViewmodelHandsOnly)))
    {
        return;
    }

    if (!l4d2vr_interaction::ValidBox(origin, axisX, axisY, axisZ, mins, maxs))
    {
        std::lock_guard<std::mutex> lock(m_MagazineInteractionBoxMutex);
        m_MagazineInteractionBoxValid = false;
        m_MagazineInteractionBox = {};
        return;
    }

    MagazineInteractionBoxSnapshot snapshot{};
    snapshot.origin = origin;
    snapshot.axisX = MagazineInteractionNormalizeAxis(axisX, Vector(1.0f, 0.0f, 0.0f));
    snapshot.axisY = MagazineInteractionNormalizeAxis(axisY, Vector(0.0f, 1.0f, 0.0f));
    snapshot.axisZ = MagazineInteractionNormalizeAxis(axisZ, Vector(0.0f, 0.0f, 1.0f));
    snapshot.modelBasisValid = modelBasisValid;
    if (modelBasisValid)
    {
        snapshot.modelOrigin = modelOrigin;
        snapshot.modelAxisX = MagazineInteractionNormalizeAxis(modelAxisX, Vector(1.0f, 0.0f, 0.0f));
        snapshot.modelAxisY = MagazineInteractionNormalizeAxis(modelAxisY, Vector(0.0f, 1.0f, 0.0f));
        snapshot.modelAxisZ = MagazineInteractionNormalizeAxis(modelAxisZ, Vector(0.0f, 0.0f, 1.0f));
    }
    snapshot.anchorHand = t_MagazineContactHand;
    VrHandMatrix4 viewmodelAnchorWorld{};
    if (MagazineInteractionBuildCurrentViewmodelModelBasisWorld(this, viewmodelAnchorWorld, snapshot.anchorHand))
    {
        snapshot.viewmodelAnchorBasisValid = true;
        snapshot.viewmodelAnchorOrigin = MagazineInteractionMatrixOrigin(viewmodelAnchorWorld);
        snapshot.viewmodelAnchorAxisX = MagazineInteractionMatrixAxis(viewmodelAnchorWorld, 0);
        snapshot.viewmodelAnchorAxisY = MagazineInteractionMatrixAxis(viewmodelAnchorWorld, 1);
        snapshot.viewmodelAnchorAxisZ = MagazineInteractionMatrixAxis(viewmodelAnchorWorld, 2);
        if (snapshot.anchorHand == l4d2vr_dual::Hand::Left && snapshot.modelBasisValid)
        {
            VrHandMatrix4 nativeAnchor{}, inverse{}, modelWorld{};
            if (!MagazineInteractionBuildCurrentViewmodelModelBasisWorld(this, nativeAnchor) ||
                !VrHandMath::Invert4x4(nativeAnchor, inverse) ||
                !MagazineInteractionBuildModelBasisWorld(snapshot, modelWorld)) return;
            const auto transfer = VrHandMath::Multiply(viewmodelAnchorWorld, inverse);
            modelWorld = VrHandMath::Multiply(transfer, modelWorld);
            if (!MagazineInteractionMatrixLooksRenderable(modelWorld)) return;
            snapshot.modelOrigin = MagazineInteractionMatrixOrigin(modelWorld);
            snapshot.modelAxisX = MagazineInteractionMatrixAxis(modelWorld, 0);
            snapshot.modelAxisY = MagazineInteractionMatrixAxis(modelWorld, 1);
            snapshot.modelAxisZ = MagazineInteractionMatrixAxis(modelWorld, 2);
        }
    }
    else if (snapshot.anchorHand == l4d2vr_dual::Hand::Left) return;
    snapshot.mins = mins;
    snapshot.maxs = maxs;
    snapshot.frameSeq = frameSeq;
    snapshot.entityIndex = entityIndex;
    snapshot.boneIndex = boneIndex;
    snapshot.modelName = modelName ? modelName : "";
    snapshot.publishedAt = std::chrono::steady_clock::now();

    std::lock_guard<std::mutex> lock(m_MagazineInteractionBoxMutex);
    snapshot.publishSeq = ++m_MagazineInteractionPublishSeq;
    m_MagazineInteractionBox = snapshot;
    m_MagazineInteractionBoxValid = true;
}

void VR::PublishMagazineInteractionBoltBox(
    const Vector& origin,
    const Vector& axisX,
    const Vector& axisY,
    const Vector& axisZ,
    const Vector& mins,
    const Vector& maxs,
    const Vector& pullAxisWorld,
    uint32_t frameSeq,
    int entityIndex,
    int boneIndex,
    const char* modelName)
{
    if (t_MagazineContactHand == l4d2vr_dual::Hand::None) return;
    if (!m_MagazineInteractionEnabled &&
        !m_MagazineBoxDebugEnabled &&
        !m_MagazineInteractionCalibrationOverlayActive.load(std::memory_order_relaxed))
    {
        return;
    }

    if (!l4d2vr_interaction::ValidBox(origin, axisX, axisY, axisZ, mins, maxs))
    {
        std::lock_guard<std::mutex> lock(m_MagazineInteractionBoltBoxMutex);
        m_MagazineInteractionBoltBoxValid = false;
        m_MagazineInteractionBoltBox = {};
        return;
    }

    MagazineInteractionBoxSnapshot snapshot{};
    snapshot.origin = origin;
    snapshot.axisX = MagazineInteractionNormalizeAxis(axisX, Vector(1.0f, 0.0f, 0.0f));
    snapshot.axisY = MagazineInteractionNormalizeAxis(axisY, Vector(0.0f, 1.0f, 0.0f));
    snapshot.axisZ = MagazineInteractionNormalizeAxis(axisZ, Vector(0.0f, 0.0f, 1.0f));
    snapshot.pullAxisWorld = MagazineInteractionNormalizeAxis(pullAxisWorld, Vector(0.0f, 0.0f, 0.0f));
    snapshot.mins = mins;
    snapshot.maxs = maxs;
    snapshot.frameSeq = frameSeq;
    snapshot.entityIndex = entityIndex;
    snapshot.boneIndex = boneIndex;
    snapshot.modelName = modelName ? modelName : "";
    snapshot.publishedAt = std::chrono::steady_clock::now();

    snapshot.anchorHand = t_MagazineContactHand;
    VrHandMatrix4 anchor{};
    if (MagazineInteractionBuildCurrentViewmodelModelBasisWorld(this, anchor, snapshot.anchorHand))
    {
        snapshot.viewmodelAnchorBasisValid = true;
        snapshot.viewmodelAnchorOrigin = MagazineInteractionMatrixOrigin(anchor);
        snapshot.viewmodelAnchorAxisX = MagazineInteractionMatrixAxis(anchor, 0);
        snapshot.viewmodelAnchorAxisY = MagazineInteractionMatrixAxis(anchor, 1);
        snapshot.viewmodelAnchorAxisZ = MagazineInteractionMatrixAxis(anchor, 2);
    }
    else if (snapshot.anchorHand == l4d2vr_dual::Hand::Left) return;

    std::lock_guard<std::mutex> lock(m_MagazineInteractionBoltBoxMutex);
    snapshot.publishSeq = ++m_MagazineInteractionBoltPublishSeq;
    m_MagazineInteractionBoltBox = snapshot;
    m_MagazineInteractionBoltBoxValid = true;
}

void VR::PublishVrHandsTwoHandedGripWeaponBox(
    const Vector& origin,
    const Vector& axisX,
    const Vector& axisY,
    const Vector& axisZ,
    const Vector& mins,
    const Vector& maxs,
    uint32_t frameSeq,
    int entityIndex,
    const char* modelName)
{
    if (!m_IsVREnabled || (!m_VrHandsEnabled && !m_NativeViewmodelHandsOnly))
        return;

    if (!l4d2vr_interaction::ValidBox(origin, axisX, axisY, axisZ, mins, maxs))
    {
        std::lock_guard<std::mutex> lock(m_VrHandsTwoHandedGripWeaponBoxMutex);
        m_VrHandsTwoHandedGripWeaponBoxValid = false;
        m_VrHandsTwoHandedGripWeaponBox = {};
        return;
    }

    MagazineInteractionBoxSnapshot snapshot{};
    snapshot.origin = origin;
    snapshot.axisX = MagazineInteractionNormalizeAxis(axisX, Vector(1.0f, 0.0f, 0.0f));
    snapshot.axisY = MagazineInteractionNormalizeAxis(axisY, Vector(0.0f, 1.0f, 0.0f));
    snapshot.axisZ = MagazineInteractionNormalizeAxis(axisZ, Vector(0.0f, 0.0f, 1.0f));
    snapshot.mins = mins;
    snapshot.maxs = maxs;
    snapshot.frameSeq = frameSeq;
    snapshot.entityIndex = entityIndex;
    snapshot.boneIndex = -1;
    snapshot.modelName = modelName ? modelName : "";
    snapshot.publishedAt = std::chrono::steady_clock::now();

    std::lock_guard<std::mutex> lock(m_VrHandsTwoHandedGripWeaponBoxMutex);
    snapshot.publishSeq = ++m_VrHandsTwoHandedGripWeaponBoxPublishSeq;
    m_VrHandsTwoHandedGripWeaponBox = snapshot;
    m_VrHandsTwoHandedGripWeaponBoxValid = true;
}

void VR::PublishMagazineInteractionNativeLeftWristAnchor(
    const Vector& origin,
    const Vector& axisX,
    const Vector& axisY,
    const Vector& axisZ)
{
    if (!m_MagazineInteractionEnabled &&
        !m_MagazineBoxDebugEnabled &&
        !m_MagazineInteractionCalibrationOverlayActive.load(std::memory_order_relaxed))
    {
        return;
    }

    const Vector normalizedX = MagazineInteractionNormalizeAxis(axisX, Vector(1.0f, 0.0f, 0.0f));
    const Vector normalizedY = MagazineInteractionNormalizeAxis(axisY, Vector(0.0f, 1.0f, 0.0f));
    const Vector normalizedZ = MagazineInteractionNormalizeAxis(axisZ, Vector(0.0f, 0.0f, 1.0f));

    VrHandMatrix4 world = VrHandMath::Identity();
    VrHandMath::Set(world, 0, 0, normalizedX.x);
    VrHandMath::Set(world, 1, 0, normalizedX.y);
    VrHandMath::Set(world, 2, 0, normalizedX.z);
    VrHandMath::Set(world, 0, 1, normalizedY.x);
    VrHandMath::Set(world, 1, 1, normalizedY.y);
    VrHandMath::Set(world, 2, 1, normalizedY.z);
    VrHandMath::Set(world, 0, 2, normalizedZ.x);
    VrHandMath::Set(world, 1, 2, normalizedZ.y);
    VrHandMath::Set(world, 2, 2, normalizedZ.z);
    VrHandMath::Set(world, 0, 3, origin.x);
    VrHandMath::Set(world, 1, 3, origin.y);
    VrHandMath::Set(world, 2, 3, origin.z);

    if (!MagazineInteractionMatrixLooksRenderable(world))
        return;

    std::lock_guard<std::mutex> lock(m_MagazineInteractionHandAnchorMutex);
    m_MagazineInteractionNativeLeftWristWorld = world;
    m_MagazineInteractionNativeLeftWristPublishedAt = std::chrono::steady_clock::now();
    m_MagazineInteractionNativeLeftWristValid = true;
}

void VR::PublishMagazineInteractionCalibrationSnapshot(
    const char* modelName,
    const char* sourceClassName,
    uint32_t modelFingerprint,
    uint32_t boneSignature,
    uint32_t renderFrameSeq,
    int entityIndex,
    int weaponId,
    int inferredWeaponId,
    int sourceScore,
    int numBones,
    int recommendedMagazineBone,
    int recommendedBoltBone,
    bool sourceIsViewmodelClass,
    const std::vector<MagazineInteractionCalibrationBone>& bones)
{
    if (!modelName || !*modelName || numBones <= 0)
        return;

    MagazineInteractionCalibrationSnapshot snapshot{};
    snapshot.valid = true;
    snapshot.modelName = modelName;
    snapshot.sourceClassName = (sourceClassName && *sourceClassName) ? sourceClassName : "";
    snapshot.modelFingerprint = modelFingerprint;
    snapshot.boneSignature = boneSignature;
    snapshot.renderFrameSeq = renderFrameSeq;
    snapshot.entityIndex = entityIndex;
    snapshot.weaponId = weaponId;
    snapshot.inferredWeaponId = inferredWeaponId;
    snapshot.sourceScore = sourceScore;
    snapshot.numBones = numBones;
    snapshot.recommendedMagazineBone = recommendedMagazineBone;
    snapshot.recommendedBoltBone = recommendedBoltBone;
    snapshot.sourceIsViewmodelClass = sourceIsViewmodelClass;
    snapshot.bones = bones;
    const auto now = std::chrono::steady_clock::now();
    snapshot.publishedAt = now;

    std::lock_guard<std::mutex> lock(m_MagazineInteractionCalibrationMutex);
    bool sameSelectionWindow = false;
    float existingAgeSeconds = 9999.0f;
    if (m_MagazineInteractionCalibrationSnapshot.valid)
    {
        existingAgeSeconds = std::chrono::duration<float>(
            now - m_MagazineInteractionCalibrationSnapshot.publishedAt).count();
        if (renderFrameSeq != 0 &&
            m_MagazineInteractionCalibrationSnapshot.renderFrameSeq == renderFrameSeq)
        {
            sameSelectionWindow = true;
        }
        else if (renderFrameSeq == 0 &&
            m_MagazineInteractionCalibrationSnapshot.renderFrameSeq == 0 &&
            existingAgeSeconds >= 0.0f &&
            existingAgeSeconds < 0.10f)
        {
            sameSelectionWindow = true;
        }
    }

    const bool currentSnapshotIsStrongViewmodel =
        m_MagazineInteractionCalibrationSnapshot.valid &&
        existingAgeSeconds >= 0.0f &&
        existingAgeSeconds < 1.5f &&
        m_MagazineInteractionCalibrationSnapshot.sourceScore >= 900;
    const bool candidateIsWeakNonViewmodel = sourceScore < 900;
    const bool shouldKeepCurrent =
        m_MagazineInteractionCalibrationSnapshot.valid &&
        m_MagazineInteractionCalibrationSnapshot.sourceScore > sourceScore &&
        (sameSelectionWindow || (currentSnapshotIsStrongViewmodel && candidateIsWeakNonViewmodel));
    if (shouldKeepCurrent)
        return;

    snapshot.publishSeq = ++m_MagazineInteractionCalibrationPublishSeq;
    m_MagazineInteractionCalibrationSnapshot = std::move(snapshot);
}

bool VR::GetMagazineInteractionBox(MagazineInteractionBoxSnapshot& outSnapshot) const
{
    std::lock_guard<std::mutex> lock(m_MagazineInteractionBoxMutex);
    if (!m_MagazineInteractionBoxValid ||
        !l4d2vr_dual::ContactHandMatches(m_MagazineInteractionBox.anchorHand, GetPrimaryPistolHand()))
        return false;
    outSnapshot = m_MagazineInteractionBox;
    return true;
}

bool VR::GetMagazineInteractionBoltBox(MagazineInteractionBoxSnapshot& outSnapshot) const
{
    std::lock_guard<std::mutex> lock(m_MagazineInteractionBoltBoxMutex);
    if (!m_MagazineInteractionBoltBoxValid ||
        !l4d2vr_dual::ContactHandMatches(m_MagazineInteractionBoltBox.anchorHand, GetPrimaryPistolHand()))
        return false;
    outSnapshot = m_MagazineInteractionBoltBox;
    return true;
}

bool VR::GetVrHandsTwoHandedGripWeaponBox(MagazineInteractionBoxSnapshot& outSnapshot) const
{
    std::lock_guard<std::mutex> lock(m_VrHandsTwoHandedGripWeaponBoxMutex);
    if (!m_VrHandsTwoHandedGripWeaponBoxValid)
        return false;
    outSnapshot = m_VrHandsTwoHandedGripWeaponBox;
    return true;
}

void VR::PublishMagazineInteractionNativeLeftFist(const Vector& fistWorld)
{
    if (!l4d2vr_ammo_grip::Finite(fistWorld))
        return;
    std::lock_guard<std::mutex> lock(m_MagazineInteractionHandAnchorMutex);
    m_MagazineInteractionNativeLeftFistWorld = fistWorld;
    m_MagazineInteractionNativeLeftFistPublishedAt = std::chrono::steady_clock::now();
    m_MagazineInteractionNativeLeftFistValid = true;
}

void VR::PublishMagazineInteractionNativeHandGrip(bool modelLeft, const Vector& wrist, const Vector& fist,
    bool fistValid, const Vector& pinch, bool pinchValid)
{
    if (!l4d2vr_ammo_grip::Finite(wrist))
        return;
    std::lock_guard<std::mutex> lock(m_MagazineInteractionHandAnchorMutex);
    NativeHandGrip& grip = m_MagazineInteractionNativeHandGrip[modelLeft ? 0 : 1];
    grip.wrist = wrist;
    grip.fist = fist;
    grip.fistValid = fistValid && l4d2vr_ammo_grip::Finite(fist);
    grip.pinch = pinch;
    grip.pinchValid = pinchValid && l4d2vr_ammo_grip::Finite(pinch);
    grip.publishedAt = std::chrono::steady_clock::now();
}

bool VR::GetMagazineInteractionNativeSupportGrip(const Vector& nearPoint, Vector* fist, Vector* pinch) const
{
    std::lock_guard<std::mutex> lock(m_MagazineInteractionHandAnchorMutex);
    const float staleSeconds = std::max(0.02f, m_MagazineInteractionStaleSeconds);
    const auto now = std::chrono::steady_clock::now();
    int best = -1;
    float bestDistance = 0.30f * std::max(1.0f, m_VRScale);   // the drawn hand within 30 cm of its controller
    for (int i = 0; i < 2; ++i)
    {
        const NativeHandGrip& grip = m_MagazineInteractionNativeHandGrip[i];
        if (grip.publishedAt.time_since_epoch().count() == 0 ||
            std::chrono::duration<float>(now - grip.publishedAt).count() > staleSeconds)
            continue;
        const float distance = (grip.wrist - nearPoint).Length();
        if (std::isfinite(distance) && distance < bestDistance)
        {
            bestDistance = distance;
            best = i;
        }
    }
    if (best < 0)
        return false;
    const NativeHandGrip& grip = m_MagazineInteractionNativeHandGrip[best];
    if (fist && !grip.fistValid)
        return false;
    if (pinch && !grip.pinchValid)
        return false;
    if (fist) *fist = grip.fist;
    if (pinch) *pinch = grip.pinch;
    return true;
}

bool VR::GetMagazineInteractionNativeLeftFist(Vector& outWorld) const
{
    std::lock_guard<std::mutex> lock(m_MagazineInteractionHandAnchorMutex);
    if (!m_MagazineInteractionNativeLeftFistValid)
        return false;
    const float staleSeconds = std::max(0.02f, m_MagazineInteractionStaleSeconds);
    if (std::chrono::duration<float>(std::chrono::steady_clock::now() -
        m_MagazineInteractionNativeLeftFistPublishedAt).count() > staleSeconds)
        return false;
    outWorld = m_MagazineInteractionNativeLeftFistWorld;
    return true;
}

bool VR::GetMagazineInteractionNativeLeftWristAnchor(VrHandMatrix4& outWorld) const
{
    std::lock_guard<std::mutex> lock(m_MagazineInteractionHandAnchorMutex);
    if (!m_MagazineInteractionNativeLeftWristValid ||
        m_MagazineInteractionNativeLeftWristPublishedAt.time_since_epoch().count() == 0)
    {
        return false;
    }

    const float staleSeconds = std::max(0.02f, m_MagazineInteractionStaleSeconds);
    const float ageSeconds = std::chrono::duration<float>(
        std::chrono::steady_clock::now() -
        m_MagazineInteractionNativeLeftWristPublishedAt).count();
    if (ageSeconds > staleSeconds)
        return false;

    outWorld = m_MagazineInteractionNativeLeftWristWorld;
    return MagazineInteractionMatrixLooksRenderable(outWorld);
}

void VR::RecordDualPistolCommand(int command, l4d2vr_dual::Hand hand, bool firing, uintptr_t owner, uintptr_t weapon)
{
    l4d2vr_dual::Shot shot{};
    shot.command = command;
    shot.hand = hand;
    shot.owner = owner; shot.weapon = weapon;
    shot.capturedAtMs = GetTickCount64();
    shot.weaponHandle = MagazineInteractionActiveWeaponHandle(m_Game,
        reinterpret_cast<C_BasePlayer*>(owner), reinterpret_cast<C_WeaponCSBase*>(weapon));
    {
        const unsigned hands = m_IsVREnabled && m_DualPistolsIndependentHandsEnabled && !m_MouseModeEnabled
            ? (m_DualPistolsActive.load(std::memory_order_acquire) ? 3u :
                m_LeftHandPistolActive.load(std::memory_order_acquire) ? 2u : 0u) : 0u;
        std::lock_guard<std::mutex> lock(m_PistolMuzzleMutex);
        m_PistolMuzzles.Observe({owner, weapon, shot.weaponHandle, hands});
    }
    if (hand != l4d2vr_dual::Hand::None)
    {
        const bool left = hand == l4d2vr_dual::Hand::Left;
        Vector position = left ? GetLeftControllerAbsPos() : GetRightControllerAbsPos();
        QAngle angles = left ? GetLeftControllerAbsAngle() : GetRightControllerAbsAngle();
        // Each pistol fires along its own iron sights (vr/vr_sight_alignment.inl).
        Vector sightDir{};
        if (left ? GetLeftPistolSightRay(position, sightDir) : GetIronSightRay(position, sightDir))
        {
            QAngle::VectorAngles(sightDir, angles);
            angles.x = std::clamp(angles.x > 180.0f ? angles.x - 360.0f : angles.x, -89.0f, 89.0f);
        }
        shot.position = { position.x, position.y, position.z };
        shot.angles = { angles.x, angles.y, angles.z };
    }
    std::lock_guard<std::mutex> lock(m_DualPistolShotMutex);
    m_DualPistolCommandShots.Store(shot);
    if (firing && hand != l4d2vr_dual::Hand::None)
        m_LatestDualPistolShot = shot;
    else if (!m_DualPistolsActive.load(std::memory_order_acquire) && !m_LeftHandPistolActive.load(std::memory_order_acquire))
        m_LatestDualPistolShot = {};
}

bool VR::GetDualPistolCommandPose(int command, Vector& position, QAngle& angles, l4d2vr_dual::Hand& hand) const
{
    std::lock_guard<std::mutex> lock(m_DualPistolShotMutex);
    l4d2vr_dual::Shot shot{};
    if (!m_DualPistolCommandShots.Get(command, shot)) return false;
    position = Vector(shot.position[0], shot.position[1], shot.position[2]);
    angles = QAngle(shot.angles[0], shot.angles[1], shot.angles[2]);
    hand = shot.hand;
    return true;
}

bool VR::GetLatestDualPistolShotPose(uintptr_t owner, uintptr_t weapon, Vector& position,
    QAngle& angles, l4d2vr_dual::Hand& hand) const
{
    std::lock_guard<std::mutex> lock(m_DualPistolShotMutex);
    const auto& shot = m_LatestDualPistolShot;
    if (!l4d2vr_dual::LiveShotMatches(shot, owner, weapon, GetTickCount64())) return false;
    position = Vector(shot.position[0], shot.position[1], shot.position[2]);
    angles = QAngle(shot.angles[0], shot.angles[1], shot.angles[2]);
    hand = shot.hand;
    return true;
}

bool VR::GetExecutingDualPistolShotPose(int command, uintptr_t owner, uintptr_t weapon,
    Vector& position, QAngle& angles, l4d2vr_dual::Hand& hand) const
{
    const auto handle = MagazineInteractionActiveWeaponHandle(m_Game,
        reinterpret_cast<C_BasePlayer*>(owner), reinterpret_cast<C_WeaponCSBase*>(weapon));
    std::lock_guard<std::mutex> lock(m_DualPistolShotMutex);
    l4d2vr_dual::Shot shot{};
    if (!m_DualPistolCommandShots.GetForExecution(command, owner, weapon, handle, GetTickCount64(), shot)) return false;
    position = Vector(shot.position[0], shot.position[1], shot.position[2]);
    angles = QAngle(shot.angles[0], shot.angles[1], shot.angles[2]);
    hand = shot.hand;
    return true;
}

l4d2vr_pistol_fx::Key VR::ReadPistolMuzzleKey() const
{
    std::lock_guard<std::mutex> lock(m_PistolMuzzleMutex);
    return m_PistolMuzzles.Current();
}

void VR::PublishPistolMuzzle(const l4d2vr_pistol_fx::Key& key, l4d2vr_dual::Hand hand,
    const l4d2vr_dual::Matrix3x4& controller, const l4d2vr_dual::Matrix3x4& muzzle)
{
    std::lock_guard<std::mutex> lock(m_PistolMuzzleMutex);
    m_PistolMuzzles.Capture(key, hand, controller, muzzle, m_VRScale, GetTickCount64());
}

bool VR::GetExecutingPistolMuzzle(int command, uintptr_t owner, uintptr_t weapon, Vector& origin) const
{
    Vector position{}; QAngle angles{}; l4d2vr_dual::Hand hand = l4d2vr_dual::Hand::None;
    if (!GetExecutingDualPistolShotPose(command, owner, weapon, position, angles, hand)) return false;
    Vector forward{}, right{}, up{};
    QAngle::AngleVectors(angles, &forward, &right, &up);
    const auto controller = l4d2vr_dual::ControllerFrame<l4d2vr_dual::Matrix3x4>(
        {position.x,position.y,position.z}, {forward.x,forward.y,forward.z},
        {right.x,right.y,right.z}, {up.x,up.y,up.z});
    const auto handle = MagazineInteractionActiveWeaponHandle(m_Game,
        reinterpret_cast<C_BasePlayer*>(owner), reinterpret_cast<C_WeaponCSBase*>(weapon));
    std::lock_guard<std::mutex> lock(m_PistolMuzzleMutex);
    const auto key = m_PistolMuzzles.Current();
    if (key.owner != owner || key.weapon != weapon || key.handle != handle) return false;
    l4d2vr_dual::Matrix3x4 muzzle{};
    if (!m_PistolMuzzles.Resolve(key, hand, controller, GetTickCount64(), muzzle)) return false;
    origin = Vector(muzzle.m[0][3],muzzle.m[1][3],muzzle.m[2][3]);
    return true;
}

void VR::OfferRemoteShellProtocol(unsigned version, uint32_t token)
{
    std::lock_guard<std::mutex> lock(m_RemoteShellMutex);
    m_RemoteShellRequest.Offer(version, token);
    if (m_RemoteShellRequest.Supported())
        Game::logMsg("[VR][RemoteShell][client] protocol=%u offered", version);
}
void VR::ReceiveRemoteShellReply(const l4d2vr_shell::Reply& reply)
{
    std::lock_guard<std::mutex> lock(m_RemoteShellMutex);
    m_RemoteShellRequest.Receive(reply);
}
void VR::DisconnectRemoteShellProtocol()
{
    std::lock_guard<std::mutex> lock(m_RemoteShellMutex);
    m_RemoteShellRequest.Disconnect();
}
void VR::CancelRemoteShellRequest()
{
    std::lock_guard<std::mutex> lock(m_RemoteShellMutex);
    m_RemoteShellRequest.Cancel();
}
bool VR::RemoteShellProtocolSupported() const
{
    if (!m_IsVREnabled || !m_EncodeVRUsercmd || m_ForceNonVRServerMovement ||
        !l4d2vr_wire::SupportsPhysicalVersion(m_ServerPhysicalInteractionVersion.load(std::memory_order_acquire)))
        return false;
    std::lock_guard<std::mutex> lock(m_RemoteShellMutex);
    return m_RemoteShellRequest.Supported();
}
bool VR::RemoteShellRequestPending() const
{
    std::lock_guard<std::mutex> lock(m_RemoteShellMutex);
    return m_RemoteShellRequest.Pending();
}
void VR::UpdatePhysicalScopeWeapon(C_BasePlayer* owner, C_WeaponCSBase* weapon)
{
    const int id = weapon ? static_cast<int>(weapon->GetWeaponID()) : 0;
    const uint32_t handle = l4d2vr_optics::HasOptic(id)
        ? MagazineInteractionActiveWeaponHandle(m_Game, owner, weapon) : 0u;
    std::lock_guard<std::mutex> lock(m_PhysicalScopeLensMutex);
    if (m_PhysicalScopeWeapons.Observe(reinterpret_cast<uintptr_t>(owner), handle, id))
    {
        m_PhysicalScopeLenses[0] = {}; m_PhysicalScopeLenses[1] = {};
        m_PhysicalScopeImage = {}; m_PhysicalScopeProcessedImage = {}; m_PhysicalScopeRender = {};
    }
    m_PhysicalScopeWeaponId.store(m_PhysicalScopeWeapons.Current().Valid() ? id : 0, std::memory_order_release);
}

bool VR::HasFreshMagazineInteractionTracking() const
{
    // Self-test (simulated headset): no controller action frame exists.
    if (l4d2vr_selftest::Get().active.load(std::memory_order_acquire))
        return true;
    if (!IsInputActionFrameAvailable() || !IsMagazineGripInputAvailable())
        return false;
    VRWorldPoseTrackingSnapshot pose{};
    if (!ReadWorldPoseTrackingSnapshot(pose) ||
        !l4d2vr_magazine::TrackingAllowsGesture(pose.hmdValid, pose.leftHandValid, pose.rightHandValid,
            pose.capturedAtMs, GetTickCount64())) return false;
    const auto finiteAngles = [](const QAngle& value) {
        return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
    };
    return l4d2vr_interaction::Finite(pose.hmdPosition) && finiteAngles(pose.hmdAngles) &&
        l4d2vr_interaction::Finite(pose.leftHandPosition) && finiteAngles(pose.leftHandAngles) &&
        l4d2vr_interaction::Finite(pose.rightHandPosition) && finiteAngles(pose.rightHandAngles);
}

bool VR::BeginRemoteShellRequest(uint32_t handle, int id, int clip, int reserve,
    uintptr_t owner, uint32_t generation)
{
    if (!RemoteShellProtocolSupported() || !m_Game || !m_Game->m_EngineClient ||
        m_Game->m_EngineClient->IsPaused() || m_MouseModeEnabled || m_SuppressPlayerInput ||
        !m_FirstPersonControlReady.load(std::memory_order_acquire) ||
        IncapBlocksPhysicalReload() ||
        m_RenderPlayerControlledBySI.load(std::memory_order_acquire) ||
        (m_Game->m_VguiSurface && m_Game->m_VguiSurface->IsCursorVisible() &&
            !l4d2vr_selftest::Get().active.load(std::memory_order_acquire))) return false;
    if (!HasFreshMagazineInteractionTracking()) return false;
    l4d2vr_shell::Request request{};
    {
        std::lock_guard<std::mutex> lock(m_RemoteShellMutex);
        if (m_CurrentPredictedHitFeedbackCmdNumber <= 0 || !m_RemoteShellRequest.Begin(handle, id, clip, reserve,
            static_cast<uint32_t>(m_CurrentPredictedHitFeedbackCmdNumber), owner, generation, GetTickCount64(), request))
            return false;
    }
    SendRemoteShellRequest(request,false);
    return true;
}

void VR::SendRemoteShellRequest(const l4d2vr_shell::Request& request, bool retry)
{
    if (!m_Game) return;
    char command[192]{};
    std::snprintf(command, sizeof(command), "l4d2vr_shell_insert_v1 %u %u %u %u %d %d %d\n",
        request.token, request.sequence, request.handle, request.command, request.weaponId, request.clip, request.reserve);
    m_Game->ServerCmd(command, true);
    Game::logMsg("[VR][RemoteShell][client] %s seq=%u weaponId=%d clip=%d reserve=%d",
        retry ? "retry" : "requested", request.sequence, request.weaponId, request.clip, request.reserve);
}
l4d2vr_shell::ClientRequest::Poll VR::PollRemoteShellReply(uint32_t handle, int id,
    uintptr_t owner, uint32_t generation, int clip, int reserve, l4d2vr_shell::Reply& reply)
{
    l4d2vr_shell::Request retry{};
    bool sendRetry = false;
    l4d2vr_shell::ClientRequest::Poll result{};
    {
        std::lock_guard<std::mutex> lock(m_RemoteShellMutex);
        const auto now = GetTickCount64();
        result = m_RemoteShellRequest.Update(handle,id,owner,generation,now,reply,clip,reserve);
        if (result == l4d2vr_shell::ClientRequest::Poll::Waiting && m_Game && m_Game->m_EngineClient &&
            !m_Game->m_EngineClient->IsPaused() && !m_MouseModeEnabled && !m_SuppressPlayerInput &&
            m_FirstPersonControlReady.load(std::memory_order_acquire) &&
            !IncapBlocksPhysicalReload() && !m_RenderPlayerControlledBySI.load(std::memory_order_acquire))
            sendRetry = m_RemoteShellRequest.NextRetry(now,retry);
    }
    // Replies may be dispatched synchronously. Never send while owning the request mutex.
    if (sendRetry) SendRemoteShellRequest(retry,true);
    return result;
}

void VR::OfferRemoteMagazineProtocol(unsigned version, uint32_t token)
{
    {
        std::lock_guard<std::mutex> lock(m_RemoteMagazineMutex);
        m_RemoteMagazineRequest.Offer(version, token);
    }
    // The dual-pistol reload transaction shares the magazine token.
    if (version == l4d2vr_remote_mag::kVersion && token)
    {
        std::lock_guard<std::mutex> lock(m_DualReloadMutex);
        m_DualReloadRequest.Offer(token);
    }
}
void VR::OfferPistolAmmoProtocol(unsigned version, uint32_t token)
{
    bool accepted = false;
    const bool ammoModeAvailable = m_Game && m_Game->GetConVarIntDirect("sv_infinite_ammo", -1) >= 0;
    {
        std::lock_guard<std::mutex> lock(m_PistolAmmoClientMutex);
        const auto previousToken = m_PistolAmmoClient.Token();
        if (!m_PistolMagazineRequest.Blocked(token) && ammoModeAvailable && m_IsVREnabled && m_EncodeVRUsercmd && !m_ForceNonVRServerMovement &&
            l4d2vr_wire::SupportsPhysicalVersion(m_ServerPhysicalInteractionVersion.load(std::memory_order_acquire)) &&
            m_DualPistolsIndependentHandsEnabled && Hooks::hkClientPistolRunCommand.isEnabled &&
            Hooks::hkClientPistolGunFire.isEnabled)
            accepted = m_PistolAmmoClient.Offer(version, token);
        else m_PistolAmmoClient.Disconnect();
        if (accepted) m_PistolMagazineRequest.Offer(token);
        else if (!m_PistolMagazineRequest.Blocked(token)) m_PistolMagazineRequest.Disconnect();
        if (!accepted || m_PistolAmmoClient.Token() != previousToken)
        {
            m_PistolAmmoPrediction.Reset();
            m_PistolMagazineReplyReady = false;
            m_PistolAmmoCounts.store(0xffffffffffffffffull, std::memory_order_release);
        }
    }
    if (m_Game && version == l4d2vr_pistol_sync::kVersion && token)
    {
        char command[96]{};
        std::snprintf(command, sizeof(command), "l4d2vr_pistol_ammo_ack %u %u\n",
            accepted ? l4d2vr_pistol_sync::kVersion : 0u, token);
        m_Game->ServerCmd(command, true);
    }
}
void VR::ReceivePistolAmmoState(const l4d2vr_pistol_sync::State& state)
{
    std::lock_guard<std::mutex> lock(m_PistolAmmoClientMutex);
    m_PistolAmmoClient.Receive(state, GetTickCount64());
}
void VR::DisconnectPistolAmmoProtocol()
{
    std::lock_guard<std::mutex> lock(m_PistolAmmoClientMutex);
    m_PistolAmmoClient.Disconnect();
    m_PistolAmmoPrediction.Reset();
    m_PistolMagazineRequest.Disconnect(); m_PistolMagazineReplyReady = false;
    m_PistolAmmoCounts.store(0xffffffffffffffffull, std::memory_order_release);
}
namespace
{
    bool ReadClientPistolAmmoSnapshot(Game* game, C_BasePlayer* player, C_WeaponCSBase* weapon,
        uint32_t& handle, int& clip, bool& dual)
    {
        if (!game || !player || !weapon) return false;
#ifdef _MSC_VER
        __try
        {
#endif
            if (weapon->GetWeaponID() != C_WeaponCSBase::WeaponID::PISTOL ||
                !MagazineInteractionTryReadInt(weapon, VR::kClip1Offset, clip)) return false;
            handle = MagazineInteractionActiveWeaponHandle(game, player, weapon);
            dual = game->IsDualPistolWeapon(weapon);
            return l4d2vr_shell::ValidHandle(handle) && clip >= 0 && clip <= 30;
#ifdef _MSC_VER
        }
        __except (l4d2vr_frame_perf::CountFault()) { return false; }
#endif
    }
    bool ReadClientPistolMagazineContext(Game* game, C_BasePlayer*& player, C_WeaponCSBase*& weapon,
        uint32_t& handle, int& clip, int& reserve, bool& dual)
    {
        if (!game || !game->m_EngineClient) return false;
#ifdef _MSC_VER
        __try
        {
#endif
            player = reinterpret_cast<C_BasePlayer*>(game->GetClientEntity(game->m_EngineClient->GetLocalPlayer()));
            weapon = player ? reinterpret_cast<C_WeaponCSBase*>(player->GetActiveWeapon()) : nullptr;
            int ammoType = -1;
            return ReadClientPistolAmmoSnapshot(game, player, weapon, handle, clip, dual) &&
                MagazineInteractionTryReadValue(weapon, VR::kPrimaryAmmoTypeOffset, ammoType) && ammoType >= 0 && ammoType < 32 &&
                MagazineInteractionTryReadValue(player, VR::kAmmoArrayOffset + ammoType * static_cast<int>(sizeof(int)), reserve);
#ifdef _MSC_VER
        }
        __except (l4d2vr_frame_perf::CountFault()) { return false; }
#endif
    }
}
namespace
{
    void SendPistolMagazineRequest(Game* game, const l4d2vr_pistol_reload::Request& request)
    {
        if (!game) return;
        char command[192]{};
        std::snprintf(command, sizeof(command), "l4d2vr_pistol_mag_v1 %u %u %u %u %d %d %u %u\n",
            request.token, request.sequence, request.handle, request.command, request.clip, request.reserve,
            static_cast<unsigned>(request.hand), static_cast<unsigned>(request.action));
        game->ServerCmd(command, true);
    }
}
void VR::UpdatePistolAmmoSnapshot(C_BasePlayer* player, C_WeaponCSBase* weapon)
{
    int right = -1, left = -1, clip = -1;
    uint32_t handle = 0u; bool dual = false;
    const bool nativeReady = m_Game && player && weapon && m_IsVREnabled && m_EncodeVRUsercmd && !m_ForceNonVRServerMovement &&
        m_DualPistolsIndependentHandsEnabled && m_FirstPersonControlReady.load(std::memory_order_acquire) &&
        Hooks::hkClientPistolRunCommand.isEnabled && Hooks::hkClientPistolGunFire.isEnabled &&
        !IncapBlocksPhysicalReload() && !m_RenderPlayerControlledBySI.load(std::memory_order_relaxed) &&
        l4d2vr_wire::SupportsPhysicalVersion(m_ServerPhysicalInteractionVersion.load(std::memory_order_acquire)) &&
        ReadClientPistolAmmoSnapshot(m_Game, player, weapon, handle, clip, dual);
    if (!nativeReady) handle = 0u;
    l4d2vr_pistol_sync::State state{};
    // Serialize publication with disconnect and renegotiation, so an older input
    // sample cannot restore counts after those paths cleared the session.
    uint32_t revokeToken = 0u;
    l4d2vr_pistol_reload::Request retry{};
    bool resend = false;
    {
    std::lock_guard<std::mutex> lock(m_PistolAmmoClientMutex);
    const uint64_t now = GetTickCount64();
    const auto owner = handle ? reinterpret_cast<uintptr_t>(player) : 0u;
    if (!m_PistolAmmoClient.ReadBaseline(owner, handle, dual, now, state))
        m_PistolAmmoPrediction.Reset();
    else if (m_PistolAmmoPrediction.Refresh(owner, state))
        m_PistolAmmoPrediction.Counts(clip, 0u, 0u, right, left);
    const uint64_t packed = l4d2vr_pistol_prediction::Pack(right, left, state.physical, state.chambered);
    l4d2vr_pistol_reload::Reply reloadReply{};
    const bool reloadAvailable = m_MagazineInteractionEnabled &&
        Hooks::hkClientPistolReload.isEnabled && Hooks::hkClientPistolFinishReload.isEnabled;
    const auto reloadPoll = m_PistolMagazineRequest.Update(reloadAvailable ? owner : 0u, handle, dual, now, state,
        packed != 0xffffffffffffffffull, reloadReply);
    if (reloadPoll == l4d2vr_pistol_reload::Client::Poll::Result || reloadPoll == l4d2vr_pistol_reload::Client::Poll::Timeout)
    { m_PistolMagazineReply = reloadReply; m_PistolMagazineReplyReady = true; }
    if (reloadPoll == l4d2vr_pistol_reload::Client::Poll::Timeout)
    {
        revokeToken = m_PistolAmmoClient.Token();
        m_PistolAmmoClient.Disconnect(); m_PistolAmmoPrediction.Reset();
        m_PistolAmmoCounts.store(0xffffffffffffffffull, std::memory_order_release);
    }
    else m_PistolAmmoCounts.store(packed, std::memory_order_release);
    if (reloadPoll == l4d2vr_pistol_reload::Client::Poll::Waiting &&
        !m_MouseModeEnabled && !m_SuppressPlayerInput &&
        m_Game && m_Game->m_EngineClient &&
        !m_Game->m_EngineClient->IsPaused() &&
        !(m_Game->m_VguiSurface && m_Game->m_VguiSurface->IsCursorVisible()))
        resend = m_PistolMagazineRequest.NextRetry(now, retry);
    }
    // A native command can synchronously deliver its reply through this mutex.
    if (resend)
    {
        SendPistolMagazineRequest(m_Game, retry);
        Game::logMsg("[VR][PistolMagazine][client] retry seq=%u hand=%u action=%u",
            retry.sequence, static_cast<unsigned>(retry.hand), static_cast<unsigned>(retry.action));
    }
    if (revokeToken && m_Game)
    {
        char command[96]{};
        std::snprintf(command, sizeof(command), "l4d2vr_pistol_ammo_ack 0 %u\n", revokeToken);
        m_Game->ServerCmd(command, true);
    }
}

bool VR::PreparePistolPredictionFire(C_BasePlayer* player, C_WeaponCSBase* weapon, int command,
    unsigned ordinal, l4d2vr_dual::Hand hand, l4d2vr_pistol_prediction::Fire& fire, bool& blocked)
{
    blocked = false;
    int clip = -1; uint32_t handle = 0u; bool dual = false;
    if (!m_IsVREnabled || !m_EncodeVRUsercmd || m_ForceNonVRServerMovement ||
        !l4d2vr_wire::SupportsPhysicalVersion(m_ServerPhysicalInteractionVersion.load(std::memory_order_acquire)) ||
        !m_DualPistolsIndependentHandsEnabled || !Hooks::hkClientPistolRunCommand.isEnabled ||
        !Hooks::hkClientPistolGunFire.isEnabled || command <= 0 || !ordinal || ordinal > 64u ||
        (hand != l4d2vr_dual::Hand::Right && hand != l4d2vr_dual::Hand::Left) ||
        !ReadClientPistolAmmoSnapshot(m_Game, player, weapon, handle, clip, dual)) return false;
    const auto owner = reinterpret_cast<uintptr_t>(player);
    const bool consumesAmmo = m_Game->GetConVarIntDirect("sv_infinite_ammo", -1) == 0;
    l4d2vr_pistol_sync::State state{};
    std::lock_guard<std::mutex> lock(m_PistolAmmoClientMutex);
    if (!m_PistolAmmoClient.ReadBaseline(owner, handle, dual, GetTickCount64(), state) ||
        !m_PistolAmmoPrediction.Refresh(owner, state)) return false;
    int right = -1, left = -1;
    m_PistolAmmoPrediction.Counts(clip, static_cast<uint32_t>(command), ordinal, right, left);
    blocked = l4d2vr_pistol_prediction::BlocksEmptyHand(dual, consumesAmmo, hand, right, left);
    const unsigned bit = l4d2vr_pistol::Bit(hand);
    blocked = blocked || (consumesAmmo && right >= 0 && left >= 0 &&
        (state.physical & bit) != 0u && (state.chambered & bit) == 0u);
    fire = {owner, reinterpret_cast<uintptr_t>(weapon), state.token, handle,
        static_cast<uint32_t>(command), ordinal, hand, clip, dual};
    fire.handRemainingAfter = l4d2vr_pistol_fx::RemainingAfterShot(consumesAmmo, hand, right, left);
    return true;
}

void VR::RecordPistolPredictionFire(const l4d2vr_pistol_prediction::Fire& fire, unsigned bullets)
{
    int clip = -1; uint32_t handle = 0u; bool dual = false;
    const bool nativeReady = ReadClientPistolAmmoSnapshot(m_Game,
        reinterpret_cast<C_BasePlayer*>(fire.owner), reinterpret_cast<C_WeaponCSBase*>(fire.weapon), handle, clip, dual);
    l4d2vr_pistol_sync::State state{};
    std::lock_guard<std::mutex> lock(m_PistolAmmoClientMutex);
    if (fire.token != m_PistolAmmoClient.Token()) return;
    if (!nativeReady || handle != fire.handle || dual != fire.dual ||
        !m_PistolAmmoClient.ReadBaseline(fire.owner, handle, dual, GetTickCount64(), state))
        m_PistolAmmoPrediction.Reset();
    else if (m_PistolAmmoPrediction.Refresh(fire.owner, state))
        m_PistolAmmoPrediction.Record(fire.command, fire.ordinal, fire.hand, fire.clip, clip, bullets);
    int right = -1, left = -1;
    m_PistolAmmoPrediction.Counts(clip, 0u, 0u, right, left);
    m_PistolAmmoCounts.store(l4d2vr_pistol_prediction::Pack(right, left, state.physical, state.chambered), std::memory_order_release);
}

void VR::CancelPistolPredictionFire(const l4d2vr_pistol_prediction::Fire& fire)
{
    std::lock_guard<std::mutex> lock(m_PistolAmmoClientMutex);
    if (fire.token == m_PistolAmmoClient.Token()) m_PistolAmmoPrediction.Cancel(fire.command, fire.ordinal);
}

namespace
{
    bool MagazineInteractionClearPistolReloadFlags(C_WeaponCSBase* weapon)
    {
        unsigned char inReload = 0u, fromEmpty = 0u; int stage = 0;
        bool changed = false;
        if (MagazineInteractionTryReadValue(weapon, 0x9bd, inReload) && inReload <= 1u && inReload)
            changed |= MagazineInteractionTryWriteValue<unsigned char>(weapon, 0x9bd, 0u);
        if (MagazineInteractionTryReadValue(weapon, 0xce8, stage) && stage >= 0 && stage <= 4 && stage)
            changed |= MagazineInteractionTryWriteValue<int>(weapon, 0xce8, 0);
        if (MagazineInteractionTryReadValue(weapon, 0xcef, fromEmpty) && fromEmpty <= 1u && fromEmpty)
            changed |= MagazineInteractionTryWriteValue<unsigned char>(weapon, 0xcef, 0u);
        return changed;
    }
}

bool VR::PistolMagazineProtocolSupported() const
{
    if (!m_Game || !m_IsVREnabled || !m_EncodeVRUsercmd || m_ForceNonVRServerMovement ||
        !m_MagazineInteractionEnabled || !m_DualPistolsIndependentHandsEnabled ||
        !Hooks::hkClientPistolRunCommand.isEnabled || !Hooks::hkClientPistolGunFire.isEnabled ||
        !Hooks::hkClientPistolReload.isEnabled || !Hooks::hkClientPistolFinishReload.isEnabled ||
        !l4d2vr_wire::SupportsPhysicalVersion(m_ServerPhysicalInteractionVersion.load(std::memory_order_acquire)) ||
        !m_FirstPersonControlReady.load(std::memory_order_acquire) ||
        IncapBlocksPhysicalReload() || m_RenderPlayerControlledBySI.load(std::memory_order_relaxed) ||
        m_Game->GetConVarIntDirect("sv_infinite_ammo", -1) != 0) return false;
    std::lock_guard<std::mutex> lock(m_PistolAmmoClientMutex);
    return m_PistolAmmoClient.Token() != 0u;
}

bool VR::ReadPistolMagazineState(C_BasePlayer* player, C_WeaponCSBase* weapon, l4d2vr_pistol_sync::State& state)
{
    state = {};
    if (!PistolMagazineProtocolSupported()) return false;
    C_BasePlayer* currentPlayer = nullptr; C_WeaponCSBase* currentWeapon = nullptr;
    uint32_t handle = 0u; int clip = -1, reserve = -1; bool dual = false;
    if (!ReadClientPistolMagazineContext(m_Game, currentPlayer, currentWeapon, handle, clip, reserve, dual) ||
        player != currentPlayer || weapon != currentWeapon) return false;
    std::lock_guard<std::mutex> lock(m_PistolAmmoClientMutex);
    return m_PistolAmmoClient.ReadBaseline(reinterpret_cast<uintptr_t>(player), handle, dual, GetTickCount64(), state);
}

bool VR::PistolMagazineRequestPending() const
{
    std::lock_guard<std::mutex> lock(m_PistolAmmoClientMutex);
    return m_PistolMagazineRequest.Pending();
}

bool VR::BeginPistolMagazineRequest(int commandNumber, l4d2vr_pistol::Hand hand, l4d2vr_pistol::MagazineAction action)
{
    if (commandNumber <= 0 || !m_Game || !m_Game->m_EngineClient || !m_IsVREnabled || !m_MagazineInteractionEnabled || !m_DualPistolsIndependentHandsEnabled ||
        !Hooks::hkClientPistolReload.isEnabled || !Hooks::hkClientPistolFinishReload.isEnabled ||
        !m_FirstPersonControlReady.load(std::memory_order_acquire) ||
        m_Game->GetConVarIntDirect("sv_infinite_ammo", -1) != 0 || m_MouseModeEnabled || m_SuppressPlayerInput ||
        IncapBlocksPhysicalReload() || m_RenderPlayerControlledBySI.load(std::memory_order_relaxed) ||
        m_Game->m_EngineClient->IsPaused() ||
        (m_Game->m_VguiSurface && m_Game->m_VguiSurface->IsCursorVisible())) return false;
    C_BasePlayer* player = nullptr; C_WeaponCSBase* weapon = nullptr;
    uint32_t handle = 0u; int clip = -1, reserve = -1; bool dual = false;
    if (!ReadClientPistolMagazineContext(m_Game, player, weapon, handle, clip, reserve, dual)) return false;
    l4d2vr_pistol_sync::State available{};
    if (!ReadPistolMagazineState(player, weapon, available) || !HasFreshMagazineInteractionTracking()) return false;
    l4d2vr_pistol_reload::Request request{};
    {
        std::lock_guard<std::mutex> lock(m_PistolAmmoClientMutex);
        l4d2vr_pistol_sync::State state{};
        if (!m_PistolAmmoClient.ReadBaseline(reinterpret_cast<uintptr_t>(player), handle, dual, GetTickCount64(), state) ||
            !m_PistolMagazineRequest.Begin(handle, clip, reserve, hand, action,
                static_cast<uint32_t>(commandNumber), reinterpret_cast<uintptr_t>(player), dual, GetTickCount64(), request))
            return false;
        m_PistolMagazineReplyReady = false;
    }
    SendPistolMagazineRequest(m_Game, request);
    Game::logMsg("[VR][PistolMagazine][client] requested seq=%u hand=%u action=%u clip=%d reserve=%d",
        request.sequence, static_cast<unsigned>(hand), static_cast<unsigned>(action), clip, reserve);
    return true;
}

void VR::ReceivePistolMagazineReply(const l4d2vr_pistol_reload::Reply& reply)
{
    std::lock_guard<std::mutex> lock(m_PistolAmmoClientMutex);
    m_PistolMagazineRequest.Receive(reply);
}

bool VR::ConsumePistolMagazineReply(l4d2vr_pistol_reload::Reply& reply)
{
    std::lock_guard<std::mutex> lock(m_PistolAmmoClientMutex);
    if (!m_PistolMagazineReplyReady) return false;
    reply = m_PistolMagazineReply; m_PistolMagazineReplyReady = false; return true;
}

bool VR::BlockPistolNativeReload(C_WeaponCSBase* candidate)
{
    if (!m_Game || !candidate || !m_IsVREnabled || !m_EncodeVRUsercmd || m_ForceNonVRServerMovement ||
        !m_DualPistolsIndependentHandsEnabled || !m_MagazineInteractionEnabled ||
        !Hooks::hkClientPistolReload.isEnabled || !Hooks::hkClientPistolFinishReload.isEnabled ||
        !m_FirstPersonControlReady.load(std::memory_order_acquire) ||
        IncapBlocksPhysicalReload() || m_RenderPlayerControlledBySI.load(std::memory_order_relaxed) ||
        m_Game->GetConVarIntDirect("sv_infinite_ammo", -1) != 0) return false;
    C_BasePlayer* player = nullptr; C_WeaponCSBase* weapon = nullptr;
    uint32_t handle = 0u; int clip = -1, reserve = -1; bool dual = false;
    if (!ReadClientPistolMagazineContext(m_Game, player, weapon, handle, clip, reserve, dual) || weapon != candidate) return false;
    bool blocked = false;
    {
        std::lock_guard<std::mutex> lock(m_PistolAmmoClientMutex);
        l4d2vr_pistol_sync::State state{};
        blocked = m_PistolAmmoClient.ReadBaseline(reinterpret_cast<uintptr_t>(player), handle, dual, GetTickCount64(), state) &&
            l4d2vr_pistol_reload::BlocksNativeReload(true, state.physical,
                !dual && m_PhysicalReloadOwnsStockInput.load(std::memory_order_acquire) &&
                l4d2vr_pistol_reload::MatchesSingleHand(state,GetPrimaryPistolHand()));
    }
    if (!blocked) return false;
    // Clear only reload ownership. Shared firing cadence and native ammo stay
    // untouched, including a loaded pistol in the other hand.
    MagazineInteractionClearPistolReloadFlags(weapon);
    return true;
}
// The hooked client reload (offset ClientPistolReload, C_TerrorGun::Reload)
// is shared by every detachable-magazine gun. While the host's magazine
// transactions own the gun, the host refuses its stock reload; predicting it
// here made an emptied gun show (and briefly act on) a full magazine.
bool VR::BlockPhysicalNativeReload(C_WeaponCSBase* candidate)
{
    if (BlockPistolNativeReload(candidate))
        return true;
    // Dual pistols reloaded through the host transaction: the host refuses the
    // stock reload, so the client must not predict one either.
    if (candidate && m_Game && m_DualReloadHostOwned.load(std::memory_order_acquire) &&
        m_Game->IsDualPistolWeapon(candidate) && !m_DualReloadNativePulse.load(std::memory_order_acquire))
    {
        MagazineInteractionClearPistolReloadFlags(candidate);
        return true;
    }
    if (!m_Game || !candidate || !m_IsVREnabled || !m_MagazineInteractionEnabled ||
        !m_PhysicalReloadOwnsStockInput.load(std::memory_order_acquire) ||
        m_NativeAmmoReloadFallbackActive.load(std::memory_order_acquire) ||
        (m_DualPistolNativeReloadState.load(std::memory_order_acquire) & 1u) != 0u ||
        m_LeftHandPistolActive.load(std::memory_order_acquire) ||
        IsMagazineInteractionReloadCommandActive())
        return false;
    if (!m_Game->m_EngineClient)
        return false;
    const int index = m_Game->m_EngineClient->GetLocalPlayer();
    C_BasePlayer* player = index > 0 ? reinterpret_cast<C_BasePlayer*>(m_Game->GetClientEntity(index)) : nullptr;
    C_WeaponCSBase* weapon = nullptr;
    C_WeaponCSBase::WeaponID id = C_WeaponCSBase::WeaponID::NONE;
    int clip = -1;
    if (!MagazineInteractionReadActiveWeapon(player, weapon, id, clip) || weapon != candidate ||
        m_Game->IsDualPistolWeapon(weapon) || !MagazineInteractionWeaponUsesDetachableMagazine(id) ||
        !IsMagazineInteractionDetachableBackendActive(static_cast<int>(id)))
        return false;
    MagazineInteractionClearPistolReloadFlags(weapon);
    static uint64_t s_lastLog = 0u;
    const uint64_t nowMs = GetTickCount64();
    if (nowMs - s_lastLog >= 2000u)
    {
        s_lastLog = nowMs;
        LogMagazineInteractionEvent("stock reload prediction refused weaponId=%d clip=%d (the host owns this magazine)",
            static_cast<int>(id), clip);
    }
    return true;
}

void VR::ReceiveRemoteMagazineReply(const l4d2vr_remote_mag::Reply& reply)
{
    std::lock_guard<std::mutex> lock(m_RemoteMagazineMutex);
    m_RemoteMagazineRequest.Receive(reply);
}
void VR::DisconnectRemoteMagazineProtocol()
{
    {
        std::lock_guard<std::mutex> lock(m_RemoteMagazineMutex);
        m_RemoteMagazineRequest.Disconnect();
    }
    std::lock_guard<std::mutex> lock(m_DualReloadMutex);
    m_DualReloadRequest.Disconnect();
}
void VR::CancelRemoteMagazineRequest()
{
    std::lock_guard<std::mutex> lock(m_RemoteMagazineMutex);
    m_RemoteMagazineRequest.Cancel();
}
bool VR::RemoteMagazineProtocolSupported() const
{
    if (!m_IsVREnabled || !m_EncodeVRUsercmd || m_ForceNonVRServerMovement ||
        !l4d2vr_wire::SupportsPhysicalVersion(m_ServerPhysicalInteractionVersion.load(std::memory_order_acquire)))
        return false;
    std::lock_guard<std::mutex> lock(m_RemoteMagazineMutex);
    return m_RemoteMagazineRequest.Supported();
}
bool VR::RemoteMagazineRequestPending() const
{
    std::lock_guard<std::mutex> lock(m_RemoteMagazineMutex);
    return m_RemoteMagazineRequest.Pending();
}
bool VR::BeginRemoteMagazineRequest(uint32_t handle, int id, int clip, int reserve,
    l4d2vr_remote_mag::Action action, uintptr_t owner, uint32_t generation)
{
    if (!RemoteMagazineProtocolSupported() || !m_Game || !m_Game->m_EngineClient ||
        m_Game->m_EngineClient->IsPaused() || m_MouseModeEnabled || m_SuppressPlayerInput ||
        !m_FirstPersonControlReady.load(std::memory_order_acquire) ||
        IncapBlocksPhysicalReload() ||
        m_RenderPlayerControlledBySI.load(std::memory_order_acquire) ||
        (m_Game->m_VguiSurface && m_Game->m_VguiSurface->IsCursorVisible() &&
            !l4d2vr_selftest::Get().active.load(std::memory_order_acquire))) return false;
    if (!HasFreshMagazineInteractionTracking()) return false;
    l4d2vr_remote_mag::Request request{};
    {
        std::lock_guard<std::mutex> lock(m_RemoteMagazineMutex);
        if (m_CurrentPredictedHitFeedbackCmdNumber <= 0 || !m_RemoteMagazineRequest.Begin(handle, id, clip, reserve,
            action, static_cast<uint32_t>(m_CurrentPredictedHitFeedbackCmdNumber), owner, generation, GetTickCount64(), request))
            return false;
    }
    SendRemoteMagazineRequest(request,false);
    return true;
}
void VR::SendRemoteMagazineRequest(const l4d2vr_remote_mag::Request& request, bool retry)
{
    if (!m_Game) return;
    char command[192]{};
    std::snprintf(command, sizeof(command), "l4d2vr_mag_action_v2 %u %u %u %u %d %d %d %u\n",
        request.token, request.sequence, request.handle, request.command, request.weaponId,
        request.clip, request.reserve, static_cast<unsigned>(request.action));
    m_Game->ServerCmd(command,true);
    Game::logMsg("[VR][RemoteMagazine][client] %s seq=%u action=%u weaponId=%d clip=%d reserve=%d",
        retry ? "retry" : "requested",request.sequence,static_cast<unsigned>(request.action),
        request.weaponId,request.clip,request.reserve);
}
l4d2vr_remote_mag::ClientRequest::Poll VR::PollRemoteMagazineReply(uint32_t handle, int id,
    uintptr_t owner, uint32_t generation, int clip, int reserve, l4d2vr_remote_mag::Reply& reply)
{
    l4d2vr_remote_mag::Request retry{};
    bool resend = false;
    l4d2vr_remote_mag::ClientRequest::Poll result{};
    {
        std::lock_guard<std::mutex> lock(m_RemoteMagazineMutex);
        const uint64_t now = GetTickCount64();
        result = m_RemoteMagazineRequest.Update(handle,id,owner,generation,now,reply,clip,reserve);
        if (result == l4d2vr_remote_mag::ClientRequest::Poll::Waiting && m_Game && m_Game->m_EngineClient &&
            !m_Game->m_EngineClient->IsPaused() && !m_MouseModeEnabled && !m_SuppressPlayerInput &&
            m_FirstPersonControlReady.load(std::memory_order_acquire) &&
            !IncapBlocksPhysicalReload() && !m_RenderPlayerControlledBySI.load(std::memory_order_acquire) &&
            !(m_Game->m_VguiSurface && m_Game->m_VguiSurface->IsCursorVisible()))
            resend = m_RemoteMagazineRequest.NextRetry(now,retry);
    }
    if (resend) SendRemoteMagazineRequest(retry,true);
    return result;
}

// Developer self-test: run one server magazine/shell transaction on the active
// weapon without the hand choreography. kind: 0 eject, 1 insert, 2 one shell,
// 3 read only. Returns 1 applied (or read), 0 waiting, -1 failed; clip/reserve
// are the replicated values.
int VR::SelfTestAmmoTransaction(C_BasePlayer* player, int kind, bool begin, int& clipOut, int& reserveOut)
{
    clipOut = reserveOut = -1;
    C_WeaponCSBase* const weapon = player ? static_cast<C_WeaponCSBase*>(player->GetActiveWeapon()) : nullptr;
    if (!weapon)
        return -1;
    const int id = static_cast<int>(weapon->GetWeaponID());
    int ammoType = -1;
    MagazineInteractionTryReadValue(weapon, kClip1Offset, clipOut);
    if (MagazineInteractionTryReadValue(weapon, kPrimaryAmmoTypeOffset, ammoType) && ammoType >= 0 && ammoType < 32)
        MagazineInteractionTryReadValue(player, kAmmoArrayOffset + ammoType * static_cast<int>(sizeof(int)), reserveOut);
    if (kind == 3)
        return 1;
    const uint32_t handle = MagazineInteractionActiveWeaponHandle(m_Game, player, weapon);
    const uint32_t generation = m_MagazineInteractionSessionGeneration.load(std::memory_order_acquire);
    const uintptr_t owner = reinterpret_cast<uintptr_t>(player);
    if (begin)
    {
        bool started = false;
        if (kind == 2)
            started = BeginRemoteShellRequest(handle, id, clipOut, reserveOut, owner, generation);
        else
            started = BeginRemoteMagazineRequest(handle, id, clipOut, reserveOut,
                kind == 0 ? l4d2vr_remote_mag::Action::Eject : l4d2vr_remote_mag::Action::Insert, owner, generation);
        if (!started)
            Game::logMsg("[VR][SelfTest] ammo request not started kind=%d weapon=%d handle=%u shellProto=%d magProto=%d fresh=%d cmd=%d",
                kind, id, handle, RemoteShellProtocolSupported() ? 1 : 0, RemoteMagazineProtocolSupported() ? 1 : 0,
                HasFreshMagazineInteractionTracking() ? 1 : 0, m_CurrentPredictedHitFeedbackCmdNumber);
        return started ? 0 : -1;
    }
    unsigned status = 0u;
    bool result = false, waiting = false;
    if (kind == 2)
    {
        l4d2vr_shell::Reply reply{};
        const auto poll = PollRemoteShellReply(handle, id, owner, generation, clipOut, reserveOut, reply);
        waiting = poll == l4d2vr_shell::ClientRequest::Poll::Waiting;
        result = poll == l4d2vr_shell::ClientRequest::Poll::Result;
        status = static_cast<unsigned>(reply.status);
        if (result) { clipOut = reply.clip; reserveOut = reply.reserve; }
    }
    else
    {
        l4d2vr_remote_mag::Reply reply{};
        const auto poll = PollRemoteMagazineReply(handle, id, owner, generation, clipOut, reserveOut, reply);
        waiting = poll == l4d2vr_remote_mag::ClientRequest::Poll::Waiting;
        result = poll == l4d2vr_remote_mag::ClientRequest::Poll::Result;
        status = static_cast<unsigned>(reply.status);
        if (result) { clipOut = reply.clip; reserveOut = reply.reserve; }
    }
    if (waiting)
        return 0;
    if (!result || status != 0u)
    {
        Game::logMsg("[VR][SelfTest] ammo transaction kind=%d ended without success (result=%d status=%u)",
            kind, result ? 1 : 0, status);
        return -1;
    }
    return 1;
}

bool VR::GetMagazineSlapSelfTestPoints(Vector& pouch, Vector& heldCenter, bool& heldValid)
{
    heldValid = false;
    MagazineInteractionBoxSnapshot pouchBox{};
    QAngle pouchAngles{};
    if (!MagazineInteractionBuildFreshMagazinePickupBox(this, pouchBox, pouchAngles))
        return false;
    pouch = pouchBox.origin;
    if (m_MagazineInteractionSocketValid &&
        (m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazineForSlap ||
            m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazine))
    {
        VrHandMatrix4 held{};
        {
            std::lock_guard<std::mutex> lock(m_MagazineInteractionPoseMutex);
            held = m_MagazineInteractionDetachedMagazineWorld;
        }
        if (MagazineInteractionMatrixLooksRenderable(held))
        {
            heldCenter = MagazineInteractionMatrixPointWorld(held, MagazineInteractionBoxCenterLocal(m_MagazineInteractionSocketBox));
            heldValid = true;
        }
    }
    return true;
}

bool VR::GetReloadSelfTestGeometry(ReloadSelfTestGeometry& out)
{
    out = {};
    out.state = static_cast<int>(m_MagazineInteractionState);
    if (!m_Game || !m_Game->m_EngineClient)
        return false;
    const int index = m_Game->m_EngineClient->GetLocalPlayer();
    C_BasePlayer* player = index > 0 ? reinterpret_cast<C_BasePlayer*>(m_Game->GetClientEntity(index)) : nullptr;
    C_WeaponCSBase* weapon = nullptr;
    C_WeaponCSBase::WeaponID id = C_WeaponCSBase::WeaponID::NONE;
    int clip = -1;
    if (!MagazineInteractionReadActiveWeapon(player, weapon, id, clip))
        return false;
    out.weaponId = static_cast<int>(id);
    out.clip = clip;
    int ammoType = -1;
    if (MagazineInteractionTryReadValue(weapon, kPrimaryAmmoTypeOffset, ammoType) && ammoType >= 0 && ammoType < 32)
        MagazineInteractionTryReadValue(player, kAmmoArrayOffset + ammoType * static_cast<int>(sizeof(int)), out.reserve);
    const auto now = std::chrono::steady_clock::now();
    const float stale = std::max(0.02f, m_MagazineInteractionStaleSeconds);
    const float scale = std::max(0.001f, m_VRScale);
    auto boxCenter = [](const MagazineInteractionBoxSnapshot& box)
    {
        return MagazineInteractionMatrixPointWorld(MagazineInteractionBuildBoxWorld(box), MagazineInteractionBoxCenterLocal(box));
    };
    MagazineInteractionBoxSnapshot box{};
    if (GetMagazineInteractionBox(box))
    {
        out.magazineBoxAge = std::chrono::duration<float>(now - box.publishedAt).count();
        out.modelName = box.modelName;
        out.magazineBoxFresh = out.magazineBoxAge >= -0.01f && out.magazineBoxAge <= stale &&
            MagazineInteractionPublishedBoxMatchesWeapon(box, id);
        out.magazineCenter = boxCenter(box);
    }
    MagazineInteractionBoxSnapshot bolt{};
    if (GetMagazineInteractionBoltBox(bolt))
    {
        out.boltBoxAge = std::chrono::duration<float>(now - bolt.publishedAt).count();
        MagazineInteractionBoxSnapshot rebased{};
        VrHandMatrix4 rebasedWorld{};
        if (MagazineInteractionRebaseBoxToCurrentViewmodelModelBasis(this, bolt, rebased, rebasedWorld))
            bolt = rebased;
        out.boltBoxFresh = out.boltBoxAge >= -0.01f && out.boltBoxAge <= stale &&
            MagazineInteractionPublishedBoxMatchesWeapon(bolt, id);
        out.boltCenter = boxCenter(bolt);
    }
    MagazineInteractionBoxSnapshot pickup{};
    QAngle pickupAngles{};
    if (MagazineInteractionBuildFreshMagazinePickupBox(this, pickup, pickupAngles))
    {
        out.pickupValid = true;
        out.pickupCenter = pickup.origin;
    }
    if (m_MagazineInteractionSocketValid)
    {
        // The well or port the last fit check used (rebased to the live
        // viewmodel), else the session's capture box.
        const bool fit = m_MagazineInteractionFitValid && MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionFitSocketWorld);
        const bool capture = MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionSocketCaptureWorld);
        const VrHandMatrix4& world = fit ? m_MagazineInteractionFitSocketWorld :
            capture ? m_MagazineInteractionSocketCaptureWorld : m_MagazineInteractionSocketWorld;
        const MagazineInteractionBoxSnapshot& socket = fit ? m_MagazineInteractionFitSocketBox :
            capture ? m_MagazineInteractionSocketCaptureBox : m_MagazineInteractionSocketBox;
        out.fitDistance = m_MagazineInteractionFitDistance;
        {
            const Vector size = m_MagazineInteractionSocketBox.maxs - m_MagazineInteractionSocketBox.mins;
            const int axis = MagazineInteractionDominantAxis(m_MagazineInteractionMagazineInsertionAxisLocal);
            out.spareLength = std::fabs(axis == 0 ? size.x : axis == 1 ? size.y : size.z) / scale;
        }
        if (MagazineInteractionMatrixLooksRenderable(world))
        {
            out.socketValid = true;
            out.socketCenter = MagazineInteractionMatrixPointWorld(world, MagazineInteractionBoxCenterLocal(socket));
            l4d2vr_mag_slap::Vec3 outward{};
            if (l4d2vr_mag_slap::OutwardAxis(MagazineSlapBox(m_MagazineInteractionSocketBox),
                    MagazineSlapVec(m_MagazineInteractionMagazineInsertionAxisLocal), outward))
                out.socketOutward = MagazineSlapVector(outward);
        }
        VrHandMatrix4 held{};
        {
            std::lock_guard<std::mutex> lock(m_MagazineInteractionPoseMutex);
            held = m_MagazineInteractionDetachedMagazineWorld;
        }
        if (m_MagazineInteractionLeftHandHolding && MagazineInteractionMatrixLooksRenderable(held))
        {
            out.heldValid = true;
            out.heldCenter = MagazineInteractionMatrixPointWorld(held, MagazineInteractionBoxCenterLocal(m_MagazineInteractionSocketBox));
        }
    }
    if (m_MagazineInteractionBoltRestValid && MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionBoltRestWorld))
    {
        out.boltStage = m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBoltGrab ||
            m_MagazineInteractionState == MagazineInteractionManualState::HoldingBolt;
        const bool moved = m_ManualPumpEnabled && MagazineInteractionWeaponUsesSinglePumpSound(id) &&
            MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionBoltWorld);
        out.boltGrabCenter = MagazineInteractionMatrixPointWorld(
            moved ? m_MagazineInteractionBoltWorld : m_MagazineInteractionBoltRestWorld,
            MagazineInteractionBoxCenterLocal(m_MagazineInteractionBoltRestBox));
        out.boltPull = m_MagazineInteractionBoltPullDistance / scale;
        out.boltRequiredPull = m_MagazineInteractionBoltMaxPullDistance / scale;
        out.boltReturn = MagazineInteractionResolveBoltReturnDistanceMeters(this);
        out.boltReachedRear = m_MagazineInteractionBoltReachedRear;
    }
    const bool supportLeft = MagazineReloadSupportIsLeft();
    out.gunForward = supportLeft
        ? (m_RightControllerForwardUnforced.IsZero() ? m_RightControllerForward : m_RightControllerForwardUnforced)
        : m_LeftControllerForward;
    out.gunRight = supportLeft ? m_RightControllerRight : m_LeftControllerRight;
    out.gunUp = supportLeft ? m_RightControllerUp : m_LeftControllerUp;
    out.supportHand = supportLeft ? m_LeftControllerPosAbs : m_RightControllerPosAbs;
    out.fireBlocked = IsMagazineInteractionBlockingFire();
    out.pumpNeedsCycle = m_ManualPumpBlockingFire.load(std::memory_order_acquire);
    out.shellsLoaded = m_MagazineInteractionShotgunShellsLoadedThisSession;
    out.chamberEmpty = m_MagazineInteractionChamberEmpty;
    out.pouchRange = MagazineInteractionPouchReachMeters(this);
    out.boltRange = MagazineInteractionResolveBoltGrabPaddingMeters(this);
    return true;
}

bool VR::SelfTestMeasureSpareInFist(SelfTestSpareInFist& out)
{
    out = {};
    if (!m_MagazineInteractionSocketValid || !m_MagazineInteractionLeftHandHolding)
        return false;
    if (!GetMagazineInteractionNativeLeftFist(out.fist))
        return false;
    VrHandMatrix4 held{};
    {
        std::lock_guard<std::mutex> lock(m_MagazineInteractionPoseMutex);
        held = m_MagazineInteractionDetachedMagazineWorld;
    }
    if (!MagazineInteractionMatrixLooksRenderable(held))
        return false;
    const MagazineInteractionBoxSnapshot& box = m_MagazineInteractionSocketBox;
    const Vector delta = out.fist - MagazineInteractionMatrixOrigin(held);
    const Vector local(DotProduct(delta, VrHandMath::Normalize(MagazineInteractionMatrixAxis(held, 0))),
        DotProduct(delta, VrHandMath::Normalize(MagazineInteractionMatrixAxis(held, 1))),
        DotProduct(delta, VrHandMath::Normalize(MagazineInteractionMatrixAxis(held, 2))));
    const Vector& outward = m_MagazineInteractionMagazineInsertionAxisLocal;
    const int axis = MagazineInteractionDominantAxis(outward);
    const float toward = axis == 0 ? outward.x : axis == 1 ? outward.y : outward.z;
    const float lo = axis == 0 ? box.mins.x : axis == 1 ? box.mins.y : box.mins.z;
    const float hi = axis == 0 ? box.maxs.x : axis == 1 ? box.maxs.y : box.maxs.z;
    const float base = toward < 0.0f ? lo : hi, top = toward < 0.0f ? hi : lo;
    const float at = axis == 0 ? local.x : axis == 1 ? local.y : local.z;
    out.alongFromBase = std::fabs(top - base) > 0.001f ? (at - base) / (top - base) : 0.0f;
    const Vector center = MagazineInteractionBoxCenterLocal(box);
    float lateral = 0.0f, halfThick = 0.0f;
    for (int other = 0; other < 3; ++other)
    {
        if (other == axis) continue;
        const float d = local[other] - center[other];
        lateral += d * d;
        halfThick = std::max(halfThick, 0.5f * (box.maxs[other] - box.mins[other]));
    }
    const float scale = std::max(0.001f, m_VRScale);
    out.lateralMeters = std::sqrt(lateral) / scale;
    out.halfThicknessMeters = halfThick / scale;
    out.lengthMeters = std::fabs(top - base) / scale;
    return true;
}

bool VR::SelfTestMeasureHeldMagazine(SelfTestHeldMagazine& out)
{
    out = {};
    if (!m_MagazineInteractionSocketValid || !m_MagazineInteractionLeftHandHolding)
        return false;
    VrHandMatrix4 held{};
    {
        std::lock_guard<std::mutex> lock(m_MagazineInteractionPoseMutex);
        held = m_MagazineInteractionDetachedMagazineWorld;
    }
    // Where the spare sits when it is in: the shell in the port, or the
    // magazine in the well the fit check uses (both on the live viewmodel).
    VrHandMatrix4 seated = m_MagazineInteractionSocketWorld;
    {
        MagazineInteractionBoxSnapshot rebasedBox{};
        VrHandMatrix4 rebasedWorld{};
        if (MagazineInteractionRebaseBoxToCurrentViewmodelModelBasis(this, m_MagazineInteractionSocketBox, rebasedBox, rebasedWorld))
            seated = rebasedWorld;
    }
    if (!m_MagazineInteractionShotgunShellMode)
    {
        if (m_MagazineInteractionFitValid && MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionFitSocketWorld))
            seated = m_MagazineInteractionFitSocketWorld;
        else if (MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionSocketCaptureWorld))
            seated = m_MagazineInteractionSocketCaptureWorld;
    }
    VrHandMatrix4 heldRotation{}, seatedRotation{}, hand{};
    const bool supportLeft = MagazineReloadSupportIsLeft();
    const VrHandMatrix4 controller = MagazineInteractionBuildControllerWorldFromAxes(
        supportLeft ? m_LeftControllerPosAbs : m_RightControllerPosAbs,
        supportLeft ? m_LeftControllerForward : m_RightControllerForward,
        supportLeft ? m_LeftControllerRight : m_RightControllerRight,
        supportLeft ? m_LeftControllerUp : m_RightControllerUp);
    if (!MagazineInteractionMatrixLooksRenderable(held) || !MagazineInteractionMatrixLooksRenderable(seated) ||
        !l4d2vr_ammo_grip::RotationOf(held, heldRotation) || !l4d2vr_ammo_grip::RotationOf(seated, seatedRotation) ||
        !l4d2vr_ammo_grip::RotationOf(controller, hand))
        return false;
    constexpr float kDeg = 180.0f / 3.14159265358979323846f;
    auto axisAngle = [&](const Vector& local)
    {
        const Vector a = VrHandMath::Normalize(l4d2vr_ammo_grip::Rotate(heldRotation, local));
        const Vector b = VrHandMath::Normalize(l4d2vr_ammo_grip::Rotate(seatedRotation, local));
        return std::acos(std::clamp(VrHandMath::Dot(a, b), -1.0f, 1.0f)) * kDeg;
    };
    out.shell = m_MagazineInteractionShotgunShellMode;
    // The box's longest side: a magazine's height, a shell's length.
    const Vector size = m_MagazineInteractionSocketBox.maxs - m_MagazineInteractionSocketBox.mins;
    const int longAxis = size.x >= size.y && size.x >= size.z ? 0 : size.y >= size.z ? 1 : 2;
    const Vector longLocal(longAxis == 0 ? 1.0f : 0.0f, longAxis == 1 ? 1.0f : 0.0f, longAxis == 2 ? 1.0f : 0.0f);
    out.liveLongAxisDeg = axisAngle(longLocal);
    // The port's shell bone moves with the viewmodel's animations, so a shell
    // is compared with where it sat in the gun, relative to the gun hand,
    // when it was taken (a magazine well is rigid: compared live).
    VrHandMatrix4 gun{};
    if (out.shell && m_MagazineInteractionHoldWellInGunHandValid &&
        l4d2vr_ammo_grip::RotationOf(MagazineInteractionBuildControllerWorldFromAxes(
            supportLeft ? m_RightControllerPosAbs : m_LeftControllerPosAbs,
            supportLeft ? m_RightControllerForward : m_LeftControllerForward,
            supportLeft ? m_RightControllerRight : m_LeftControllerRight,
            supportLeft ? m_RightControllerUp : m_LeftControllerUp), gun))
        seatedRotation = VrHandMath::Multiply(gun, m_MagazineInteractionHoldWellInGunHand);
    out.fullDeg = l4d2vr_ammo_grip::AngleBetweenDeg(heldRotation, seatedRotation);
    out.insertionDeg = axisAngle(VrHandMath::Normalize(m_MagazineInteractionMagazineInsertionAxisLocal));
    out.longAxisDeg = axisAngle(longLocal);
    out.longAxis = longAxis;
    out.heldInHandDeg = l4d2vr_ammo_grip::CalibrationDegrees(l4d2vr_ammo_grip::Relative(hand, heldRotation));
    out.seatedInHandDeg = l4d2vr_ammo_grip::CalibrationDegrees(l4d2vr_ammo_grip::Relative(hand, seatedRotation));
    // The seated magazine's axes in the hand frame (x right, y up, z back).
    const VrHandMatrix4 seatedInHand = l4d2vr_ammo_grip::Relative(hand, seatedRotation);
    for (int axis = 0; axis < 3; ++axis)
        out.seatedAxesInHand[axis] = l4d2vr_ammo_grip::Axis(seatedInHand, axis);
    return true;
}

bool VR::SelfTestAlignHeldMagazine(const QAngle& handWorldAngles, QAngle& alignedWorldAngles, float& errorDeg)
{
    errorDeg = 180.0f;
    if (!m_MagazineInteractionSocketValid)
        return false;
    VrHandMatrix4 held{};
    {
        std::lock_guard<std::mutex> lock(m_MagazineInteractionPoseMutex);
        held = m_MagazineInteractionDetachedMagazineWorld;
    }
    const VrHandMatrix4& socket =
        m_MagazineInteractionFitValid && MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionFitSocketWorld)
        ? m_MagazineInteractionFitSocketWorld
        : MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionSocketCaptureWorld)
        ? m_MagazineInteractionSocketCaptureWorld : m_MagazineInteractionSocketWorld;
    if (!MagazineInteractionMatrixLooksRenderable(held) || !MagazineInteractionMatrixLooksRenderable(socket))
        return false;
    Vector h[3], w[3];
    for (int axis = 0; axis < 3; ++axis)
    {
        h[axis] = VrHandMath::Normalize(MagazineInteractionMatrixAxis(held, axis));
        w[axis] = VrHandMath::Normalize(MagazineInteractionMatrixAxis(socket, axis));
    }
    // The world rotation that turns the held magazine into the well's frame;
    // the magazine is rigid in the hand, so the hand turns by the same amount.
    auto turn = [&](const Vector& v)
    {
        return w[0] * VrHandMath::Dot(h[0], v) + w[1] * VrHandMath::Dot(h[1], v) + w[2] * VrHandMath::Dot(h[2], v);
    };
    const float trace = VrHandMath::Dot(w[0], h[0]) + VrHandMath::Dot(w[1], h[1]) + VrHandMath::Dot(w[2], h[2]);
    errorDeg = std::acos(std::clamp((trace - 1.0f) * 0.5f, -1.0f, 1.0f)) * 180.0f / 3.14159265358979f;
    Vector forward{}, right{}, up{};
    QAngle::AngleVectors(handWorldAngles, &forward, &right, &up);
    QAngle::VectorAngles(turn(forward), turn(up), alignedWorldAngles);
    return std::isfinite(alignedWorldAngles.x) && std::isfinite(alignedWorldAngles.y) && std::isfinite(alignedWorldAngles.z);
}

void VR::RecordMeleeCommand(int command, bool eligible, uintptr_t owner, uintptr_t weapon)
{
    if (command <= 0) return;
    VRMeleeTrackingSnapshot tracking{};
    {
        std::lock_guard<std::mutex> lock(m_WorldPoseTrackingSnapshotMutex);
        tracking = m_MeleeTrackingSnapshot;
    }
    l4d2vr_physical::MeleeCommand sample{};
    sample.command = command;
    sample.position = { tracking.position.x, tracking.position.y, tracking.position.z };
    sample.angles = { tracking.angles.x, tracking.angles.y, tracking.angles.z };
    sample.valid = eligible && tracking.valid && sample.Finite() &&
        l4d2vr_physical::MeleeTrackingFresh(static_cast<uint32_t>(GetTickCount64()), tracking.sampledAtMs);
    std::lock_guard<std::mutex> lock(m_MeleeCommandMutex);
    if (command < m_LastMeleeRecordedCommand)
    {
        m_MeleeCommands.Reset(); m_MeleeMotion.Reset(); m_LastMeleeRecordedCommand = 0;
    }
    if (command == m_LastMeleeRecordedCommand) return;
    m_LastMeleeRecordedCommand = command;
    const bool legacySwing = m_MeleeMotion.Update(sample.valid, owner, weapon,
        tracking.relativeVelocity.Length(), tracking.angularVelocity.Length());
    // The blade-tip swing detector (vr_melee_motion.inl) decides swings; the
    // chainsaw is never swing-triggered.
    sample.swinging = sample.valid && (m_MeleeInertiaEnabled
        ? (m_MeleeMotionSwingEligible && m_MeleeSwingActive.load(std::memory_order_acquire))
        : legacySwing);
    m_MeleeCommands.Store(sample);
    if (m_VrHandsDebugLog && eligible)
    {
        static uint32_t lastLogAt = 0u;
        static bool lastValid = false, lastSwinging = false;
        const uint32_t logAt = static_cast<uint32_t>(GetTickCount64());
        if (sample.valid != lastValid || sample.swinging != lastSwinging || logAt - lastLogAt >= 1000u)
        {
            lastLogAt = logAt; lastValid = sample.valid; lastSwinging = sample.swinging;
            Game::logMsg("[VR][PhysicalMelee][client] command=%d valid=%d swinging=%d ageMs=%u linear=%.3f angularDeg=%.1f tracked=%d",
                command, sample.valid ? 1 : 0, sample.swinging ? 1 : 0,
                logAt - tracking.sampledAtMs, tracking.relativeVelocity.Length(),
                tracking.angularVelocity.Length(), tracking.valid ? 1 : 0);
        }
    }
}

bool VR::GetMeleeCommand(int command, l4d2vr_physical::MeleeCommand& sample) const
{
    std::lock_guard<std::mutex> lock(m_MeleeCommandMutex);
    return m_MeleeCommands.Get(command, sample);
}

void VR::CancelMeleeMotion()
{
    std::lock_guard<std::mutex> lock(m_MeleeCommandMutex);
    m_MeleeMotion.Reset();
    m_MeleeCommands.Reset();
    m_LastMeleeRecordedCommand = 0;
}

void VR::RecordManualPumpShot()
{
    if (!m_ManualPumpEnabled || !m_IsVREnabled || !m_Game || !m_Game->m_EngineClient)
        return;
    const int index = m_Game->m_EngineClient->GetLocalPlayer();
    C_BasePlayer* player = index > 0 ? reinterpret_cast<C_BasePlayer*>(m_Game->GetClientEntity(index)) : nullptr;
    C_WeaponCSBase* weapon = nullptr;
    C_WeaponCSBase::WeaponID id = C_WeaponCSBase::WeaponID::NONE;
    int clip = -1;
    if (!MagazineInteractionReadActiveWeapon(player, weapon, id, clip) || !MagazineInteractionWeaponUsesSinglePumpSound(id))
        return;
    if (!IsMagazineInteractionShotgunServerHookActive(static_cast<int>(id))) return;
    const uint32_t handle = MagazineInteractionActiveWeaponHandle(m_Game, player, weapon);
    int reserve = -1, ammoType = -1;
    if (MagazineInteractionTryReadValue(weapon, kPrimaryAmmoTypeOffset, ammoType) && ammoType >= 0 && ammoType < 32)
        MagazineInteractionTryReadValue(player, kAmmoArrayOffset + ammoType * static_cast<int>(sizeof(int)), reserve);
    std::lock_guard<std::mutex> lock(m_ManualPumpMutex);
    m_ManualPumpCycles.ObserveOwner(true, reinterpret_cast<uintptr_t>(player));
    m_ManualPumpCycles.SetEveryShot(m_ManualPumpEveryShot);
    m_ManualPumpCycles.NotifyShot(reinterpret_cast<uintptr_t>(weapon), static_cast<int>(id), clip, handle,
        reserve, GetTickCount64());
    Game::logMsg("[VR][ManualPump] shot observed weaponId=%d clip=%d", static_cast<int>(id), clip);
}

namespace
{
    bool TraceHmdFlashlightMount(IEngineTrace* engine, const Ray_t& ray, CTraceFilter* filter, CGameTrace& trace)
    {
        if (!engine) return false;
#ifdef _MSC_VER
        __try
#endif
        {
            engine->TraceRay(ray, MASK_STATICWORLD | CONTENTS_MOVEABLE, filter, &trace);
            return true;
        }
#ifdef _MSC_VER
        __except (l4d2vr_frame_perf::CountFault()) { return false; }
#endif
    }
}

void VR::UpdateHmdFlashlightPose(C_BasePlayer* player)
{
    l4d2vr_flashlight::Pose pose{};
    VRWorldPoseTrackingSnapshot tracking{};
    const auto now = GetTickCount64();
    const bool eligible = player && m_IsVREnabled && m_FlashlightFollowHmd && !m_MouseModeEnabled &&
        !IsThirdPersonCameraActive() && !m_RenderTpObserver.load(std::memory_order_acquire) &&
        m_Game && m_Game->m_EngineClient && m_Game->m_EngineClient->IsInGame() &&
        ReadWorldPoseTrackingSnapshot(tracking) && tracking.hmdValid && tracking.capturedAtMs != 0u &&
        now >= tracking.capturedAtMs && now - tracking.capturedAtMs <= 150u &&
        std::isfinite(tracking.hmdAngles.x) && std::isfinite(tracking.hmdAngles.y) && std::isfinite(tracking.hmdAngles.z);
    if (eligible)
    {
        Vector forward{},right{},up{};
        QAngle::AngleVectors(tracking.hmdAngles,&forward,&right,&up);
        const float offset = l4d2vr_flashlight::OffsetMeters(m_FlashlightHmdForwardOffsetMeters);
        float fraction = 0.0f;
        bool startSolid = false, allSolid = false;
        if (offset == 0.0f) fraction = 1.0f;
        else if (l4d2vr_interaction::Finite(tracking.hmdPosition) && std::isfinite(m_VRScale) && m_VRScale > 0.001f)
        {
            // CreateMove owns collision queries. Render callbacks consume only
            // this published sample, including its matching head basis.
            const float radius = 0.015f * m_VRScale;
            const Vector target = tracking.hmdPosition + forward * (offset * m_VRScale);
            if (std::isfinite(radius) && l4d2vr_interaction::Finite(target) && l4d2vr_interaction::Finite(forward))
            {
                Ray_t ray;
                ray.Init(tracking.hmdPosition,target,Vector(-radius,-radius,-radius),Vector(radius,radius,radius));
                CTraceFilterSkipThreeEntities filter(reinterpret_cast<IHandleEntity*>(player), nullptr,
                    reinterpret_cast<IHandleEntity*>(player->GetActiveWeapon()),0);
                CGameTrace trace{};
                if (TraceHmdFlashlightMount(m_Game->m_EngineTrace,ray,&filter,trace))
                {
                    fraction = trace.fraction; startSolid = trace.startsolid; allSolid = trace.allsolid;
                }
            }
        }
        l4d2vr_flashlight::Capture(reinterpret_cast<uintptr_t>(player),tracking.capturedAtMs,
            tracking.hmdPosition,forward,right,up,m_VRScale,offset,fraction,startSolid,allSolid,pose);
    }
    std::lock_guard<std::mutex> lock(m_HmdFlashlightMutex);
    m_HmdFlashlightPose = pose;
}

bool VR::ReadHmdFlashlightPose(uintptr_t owner, l4d2vr_flashlight::Pose& pose) const
{
    std::lock_guard<std::mutex> lock(m_HmdFlashlightMutex);
    return l4d2vr_flashlight::Resolve(m_HmdFlashlightPose,owner,GetTickCount64(),
        m_VRScale,m_FlashlightHmdForwardOffsetMeters,pose);
}

void VR::PublishBodyInventoryModelPose(uintptr_t owner, uintptr_t model, uint64_t generation,
    const Vector& referenceHead, const Vector& pelvis, float bodyYaw)
{
    l4d2vr_body_inventory::ModelPose pose{};
    if (!l4d2vr_body_inventory::Capture(owner, model, generation, referenceHead, pelvis,
        bodyYaw, m_RotationOffset, m_VRScale, GetTickCount64(), pose))
    {
        ClearBodyInventoryModelPose();
        return;
    }
    std::lock_guard<std::mutex> lock(m_BodyInventoryModelMutex);
    m_BodyInventoryModelPose = pose;
}

void VR::ClearBodyInventoryModelPose()
{
    std::lock_guard<std::mutex> lock(m_BodyInventoryModelMutex);
    m_BodyInventoryModelPose = {};
}

bool VR::ResolveBodyInventoryModelPose(const Vector& head, Vector& origin, Vector& forward, Vector& right) const
{
    if (!m_BodyGripInventoryUseModelPelvis || !m_FirstPersonBodyEnabled ||
        m_RenderPlayerIncap.load(std::memory_order_acquire) || m_RenderTpObserver.load(std::memory_order_acquire))
        return false;
    l4d2vr_body_inventory::ModelPose pose{};
    {
        std::lock_guard<std::mutex> lock(m_BodyInventoryModelMutex);
        pose = m_BodyInventoryModelPose;
    }
    return l4d2vr_body_inventory::Resolve(pose, m_BodyInventoryOwnerTag.load(std::memory_order_acquire),
        GetTickCount64(), head, m_InventoryBodyOriginOffset, m_VRScale, m_RotationOffset, origin, forward, right);
}

void VR::UpdateBodyInventoryPose()
{
    const int index = m_Game && m_Game->m_EngineClient ? m_Game->m_EngineClient->GetLocalPlayer() : -1;
    m_BodyInventoryOwnerTag.store(index > 0 ? reinterpret_cast<uintptr_t>(m_Game->GetClientEntity(index)) : 0u,
        std::memory_order_release);
    std::lock_guard<std::mutex> lock(m_BodyInventoryPoseMutex);
    if (!m_IsVREnabled || !m_Game || !m_Game->m_EngineClient || !m_Game->m_EngineClient->IsInGame() ||
        !l4d2vr_interaction::Finite(m_HmdPosAbs) || !l4d2vr_interaction::Finite(m_HmdForward) ||
        !std::isfinite(m_RotationOffset) || !std::isfinite(m_VRScale) || m_VRScale <= 0.001f)
    {
        m_BodyInventoryPoseValid = false;
        return;
    }
    // Tracking already rotated the head's forward vector into game space.
    const float turnDelta = MagazineInteractionWrapDegrees(m_RotationOffset - m_BodyInventoryRotationOffset);
    const auto updateNow = std::chrono::steady_clock::now();
    const float updateDt = m_BodyInventoryLastUpdate.time_since_epoch().count() == 0 ? 0.0f :
        std::chrono::duration<float>(updateNow - m_BodyInventoryLastUpdate).count();
    m_BodyInventoryLastUpdate = updateNow;
    if (m_HolsterPavlovLayoutEnabled)
    {
        // Pavlov: the inventory yaw interpolates toward the head yaw every frame
        // (speed 20, no dead band); stick/snap turns move it immediately.
        m_BodyInventoryYaw = l4d2vr_holster::FollowBodyYaw(m_BodyInventoryYaw, m_BodyInventoryPoseValid,
            m_BodyInventoryHeadYaw = l4d2vr_holster::HeadYawDegrees(m_HmdForward, m_BodyInventoryYaw),
            m_BodyInventoryPoseValid ? turnDelta : 0.0f, updateDt,
            // 2.0.14: 0 = the layout's default (pavlov: Pavlov's RInterpTo 20) in Physical mode.
            PhysicalGameplayActive() ? l4d2vr_holster::EffectiveYawFollowSpeed(m_HolsterLayout, m_HolsterYawFollowSpeed)
                                     : std::max(0.0f, m_HolsterYawFollowSpeed));
    }
    else
    {
        m_BodyInventoryYaw = l4d2vr_interaction::BodyYaw(m_HmdForward,
            m_BodyInventoryPoseValid ? m_BodyInventoryYaw : m_RotationOffset,
            m_BodyInventoryPoseValid ? turnDelta : 0.0f, m_BodyInventoryPoseValid);
    }
    m_BodyInventoryRotationOffset = m_RotationOffset;
    const float radians = m_BodyInventoryYaw * 3.14159265358979323846f / 180.0f;
    m_BodyInventoryForward = Vector(std::cos(radians), std::sin(radians), 0.0f);
    m_BodyInventoryRight = Vector(m_BodyInventoryForward.y, -m_BodyInventoryForward.x, 0.0f);
    m_BodyInventoryHeadPosAbs = m_HmdPosAbs;
    m_BodyInventoryHeadForward = m_HmdForward;
    m_BodyInventoryHeadRight = m_HmdRight;
    m_BodyInventoryHeadUp = m_HmdUp;
    // Off hand height above the play-space floor (the tracking origin sits 64
    // units below the camera anchor), for Pavlov's reach-to-the-floor push.
    m_BodyInventoryOffHandHeight = (m_VRScale > 0.001f && l4d2vr_interaction::Finite(m_LeftControllerPosAbs))
        ? (m_LeftControllerPosAbs.z - (m_CameraAnchor.z - 64.0f)) / m_VRScale : -1.0f;
    m_BodyInventoryOrigin = l4d2vr_interaction::BodyOrigin(m_BodyInventoryHeadPosAbs,
        m_BodyInventoryForward, m_BodyInventoryRight, m_InventoryBodyOriginOffset, m_VRScale);
    // Keep the cached head frame as the fallback. A model sample may expire or
    // be invalidated on the render worker between input updates.
    Vector fittedOrigin = m_BodyInventoryOrigin;
    Vector fittedForward = m_BodyInventoryForward, fittedRight = m_BodyInventoryRight;
    const bool modelFitted = ResolveBodyInventoryModelPose(m_BodyInventoryHeadPosAbs,
        fittedOrigin, fittedForward, fittedRight);
    m_BodyInventoryPoseValid = true;
    if (m_BodyGripInventoryEnabled && m_VrHandsDebugLog)
    {
        static std::chrono::steady_clock::time_point lastLog{};
        const auto now = std::chrono::steady_clock::now();
        if (lastLog.time_since_epoch().count() == 0 || now-lastLog >= std::chrono::seconds(1))
        {
            lastLog = now;
            Game::logMsg("[VR][BodyInventory] head=(%.2f %.2f %.2f) body=(%.2f %.2f %.2f) yaw=%.1f turn=%.1f modelFitted=%d",
                m_BodyInventoryHeadPosAbs.x, m_BodyInventoryHeadPosAbs.y, m_BodyInventoryHeadPosAbs.z,
                fittedOrigin.x, fittedOrigin.y, fittedOrigin.z,
                m_BodyInventoryYaw, m_RotationOffset, modelFitted ? 1 : 0);
        }
    }
}

bool VR::GetBodyInventoryPose(Vector& origin, Vector& forward, Vector& right) const
{
    std::lock_guard<std::mutex> lock(m_BodyInventoryPoseMutex);
    if (!m_BodyInventoryPoseValid)
        return false;
    origin = m_BodyInventoryOrigin;
    Vector head = m_BodyInventoryHeadPosAbs;
    Vector renderHead{};
    if (VR::t_UseRenderFrameSnapshot && MagazineInteractionTryGetRenderSnapshotHmdPosAbs(this, renderHead))
    {
        origin += renderHead - m_BodyInventoryHeadPosAbs;
        head = renderHead;
    }
    forward = m_BodyInventoryForward;
    right = m_BodyInventoryRight;
    ResolveBodyInventoryModelPose(head, origin, forward, right);
    return true;
}

bool VR::GetHolsterBodyFrame(l4d2vr_holster::BodyFrame& frame) const
{
    frame = {};
    Vector head{}, headForward{}, headRight{}, headUp{};
    float yaw = 0.0f, offHandHeight = -1.0f;
    {
        std::lock_guard<std::mutex> lock(m_BodyInventoryPoseMutex);
        if (!m_BodyInventoryPoseValid)
            return false;
        head = m_BodyInventoryHeadPosAbs;
        yaw = m_BodyInventoryYaw;
        headForward = m_BodyInventoryHeadForward;
        headRight = m_BodyInventoryHeadRight;
        headUp = m_BodyInventoryHeadUp;
        offHandHeight = m_BodyInventoryOffHandHeight;
    }
    Vector renderHead{};
    if (VR::t_UseRenderFrameSnapshot && MagazineInteractionTryGetRenderSnapshotHmdPosAbs(this, renderHead))
        head = renderHead;
    frame = l4d2vr_holster::MakeFrame(head, yaw, m_LeftHanded, m_VRScale, m_HolsterHeightScale);
    l4d2vr_holster::ApplyPavlovRoot(frame, m_HolsterLayout, headForward, headRight, headUp, m_LeftHanded, offHandHeight);
    return frame.valid;
}

bool VR::GetBodyAmmoPreviewWorld(const MagazineInteractionBoxSnapshot& box, VrHandMatrix4& outWorld) const
{
    if (!m_BodyGripInventoryEnabled || !m_BodyAmmoAvailable.load(std::memory_order_acquire))
        return false;
    Vector origin{}, forward{}, right{};
    Vector pickup{};
    const bool chestPouch = MagazineInteractionResolvePavlovPouch(this, pickup, forward, right);
    if (!chestPouch)
    {
        if (!GetBodyInventoryPose(origin, forward, right))
            return false;
        const Vector offset = MagazineInteractionFreshMagazinePickupOffsetMeters(this);
        pickup = origin + forward * (offset.x * m_VRScale) +
            right * (offset.y * m_VRScale) + Vector(0.0f, 0.0f, offset.z * m_VRScale);
    }
    Vector reprojected{};
    if (MagazineInteractionReprojectScenePointToViewmodelLayer(this, pickup, reprojected))
        pickup = reprojected;
    return (chestPouch ? l4d2vr_ammo_grip::BodyWorldUpright(forward, right, pickup,
        MagazineInteractionBoxCenterLocal(box), outWorld) :
        l4d2vr_ammo_grip::BodyWorld(forward, right, pickup, MagazineInteractionBoxCenterLocal(box), outWorld)) && MagazineInteractionMatrixLooksRenderable(outWorld);
}

bool VR::HasFreshMagazineInteractionDebugBoxWork() const
{
    if (!m_MagazineBoxDebugEnabled &&
        !m_MagazineInteractionCalibrationOverlayActive.load(std::memory_order_relaxed))
    {
        return false;
    }

    if (m_MagazineInteractionSocketValid &&
        (m_MagazineInteractionState == MagazineInteractionManualState::WaitingForFreshMagazine ||
            m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazine))
    {
        return true;
    }

    const auto now = std::chrono::steady_clock::now();
    const float staleSeconds = std::max(0.02f, m_MagazineInteractionStaleSeconds);
    auto fresh = [&](const MagazineInteractionBoxSnapshot& snapshot) -> bool
    {
        return snapshot.publishedAt.time_since_epoch().count() != 0 &&
            std::chrono::duration<float>(now - snapshot.publishedAt).count() <= staleSeconds;
    };

    MagazineInteractionBoxSnapshot box{};
    if (GetMagazineInteractionBox(box) && fresh(box))
        return true;

    MagazineInteractionBoxSnapshot boltBox{};
    return GetMagazineInteractionBoltBox(boltBox) && fresh(boltBox);
}

bool VR::GetMagazineInteractionCalibrationSnapshot(MagazineInteractionCalibrationSnapshot& outSnapshot) const
{
    std::lock_guard<std::mutex> lock(m_MagazineInteractionCalibrationMutex);
    if (!m_MagazineInteractionCalibrationSnapshot.valid)
        return false;
    outSnapshot = m_MagazineInteractionCalibrationSnapshot;
    return true;
}

void VR::PublishPlayerModelMaterialsSnapshot(
    uint32_t session,
    int entityIndex,
    const std::string& characterName,
    const std::string& modelName,
    const std::vector<std::string>& materialNames,
    bool localPlayer)
{
    if (characterName.empty() || modelName.empty() || materialNames.empty())
        return;

    std::lock_guard<std::mutex> lock(m_PlayerModelMaterialsSnapshotMutex);
    auto existing = m_LoadedPlayerModelMaterialsSnapshots.find(characterName);
    const bool cacheMatches =
        existing != m_LoadedPlayerModelMaterialsSnapshots.end() &&
        existing->second.session == session &&
        existing->second.entityIndex == entityIndex &&
        existing->second.modelName == modelName &&
        existing->second.materialNames == materialNames;
    if (!cacheMatches)
    {
        PlayerModelMaterialsSnapshot snapshot{};
        snapshot.valid = true;
        snapshot.session = session;
        snapshot.publishSeq = ++m_PlayerModelMaterialsSnapshotPublishSeq;
        snapshot.entityIndex = entityIndex;
        snapshot.characterName = characterName;
        snapshot.modelName = modelName;
        snapshot.materialNames = materialNames;
        existing = m_LoadedPlayerModelMaterialsSnapshots.insert_or_assign(
            characterName,
            std::move(snapshot)).first;
    }

    if (localPlayer && existing != m_LoadedPlayerModelMaterialsSnapshots.end())
        m_PlayerModelMaterialsSnapshot = existing->second;
}

void VR::ClearPlayerModelMaterialsSnapshot()
{
    std::lock_guard<std::mutex> lock(m_PlayerModelMaterialsSnapshotMutex);
    if (!m_PlayerModelMaterialsSnapshot.valid &&
        m_LoadedPlayerModelMaterialsSnapshots.empty())
        return;

    PlayerModelMaterialsSnapshot snapshot{};
    snapshot.publishSeq = ++m_PlayerModelMaterialsSnapshotPublishSeq;
    m_PlayerModelMaterialsSnapshot = std::move(snapshot);
    m_LoadedPlayerModelMaterialsSnapshots.clear();
}

bool VR::GetPlayerModelMaterialsSnapshot(
    PlayerModelMaterialsSnapshot& outSnapshot) const
{
    std::lock_guard<std::mutex> lock(m_PlayerModelMaterialsSnapshotMutex);
    outSnapshot = m_PlayerModelMaterialsSnapshot;
    return outSnapshot.valid;
}

void VR::GetLoadedPlayerModelMaterialsSnapshots(
    std::vector<PlayerModelMaterialsSnapshot>& outSnapshots) const
{
    std::lock_guard<std::mutex> lock(m_PlayerModelMaterialsSnapshotMutex);
    outSnapshots.clear();
    outSnapshots.reserve(m_LoadedPlayerModelMaterialsSnapshots.size());
    for (const auto& entry : m_LoadedPlayerModelMaterialsSnapshots)
        outSnapshots.push_back(entry.second);
}

bool VR::IsMagazineInteractionLeftHandActive() const
{
    if (m_MagazineInteractionState == MagazineInteractionManualState::WaitingForServerShell ||
        m_MagazineInteractionState == MagazineInteractionManualState::WaitingForServerMagazine ||
        m_MagazineInteractionState == MagazineInteractionManualState::WaitingForServerPistolCycle) return true;
    if (m_MagazineInteractionShotgunShellMode &&
        m_MagazineInteractionState == MagazineInteractionManualState::WaitingForFreshMagazine &&
        m_MagazineInteractionShotgunShellsLoadedThisSession > 0)
    {
        return true;
    }

    return m_MagazineInteractionState == MagazineInteractionManualState::HoldingOldMagazine ||
        m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazine ||
        m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazineForSlap ||
        m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBackendReload ||
        m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBoltGrab ||
        m_MagazineInteractionState == MagazineInteractionManualState::HoldingBolt ||
        m_MagazineInteractionSuppressLeftInputUntilRelease ||
        m_MagazineInteractionLeftHandHolding;
}

bool VR::IsMagazineInteractionManualActive() const
{
    return m_MagazineInteractionState != MagazineInteractionManualState::Idle;
}

bool VR::MagazineInteractionOwnsGrip(bool gameplayLeft) const
{
    return (gameplayLeft == MagazineReloadSupportIsLeft() && IsMagazineInteractionLeftHandActive()) ||
        DualReloadActive();   // a physical dual reload owns both grips (no holster, pickup or drop)
}

bool VR::IsMagazineInteractionNativeReloadSuppressActive() const
{
    return m_MagazineInteractionNativeReloadSuppressUntil.time_since_epoch().count() != 0 &&
        std::chrono::steady_clock::now() <= m_MagazineInteractionNativeReloadSuppressUntil;
}

bool VR::IsMagazineInteractionViewmodelOverrideActive() const
{
    if (IsMagazineInteractionManualActive())
        return true;

    return IsMagazineInteractionNativeReloadSuppressActive();
}

void VR::MarkMagazineInteractionReloadCommandIssued()
{
    if (m_MagazineInteractionReloadCommandPending && !m_MagazineInteractionReloadCommandIssued)
    {
        Game::logMsg(
            "[VR][MagazineInteraction] backend reload command issued after physical old magazine pull");
    }
    m_MagazineInteractionReloadCommandPending = false;
    m_MagazineInteractionReloadCommandIssued = true;
}

bool VR::IsMagazineInteractionReloadCommandActive() const
{
    if (m_MagazineInteractionShotgunShellMode &&
        m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBackendReload &&
        m_MagazineInteractionReloadTriggered &&
        m_MagazineInteractionReloadCommandIssued)
    {
        return true;
    }

    return m_MagazineInteractionReloadCommandPending ||
        (m_MagazineInteractionReloadTriggered && m_MagazineInteractionReloadCommandIssued &&
            m_MagazineInteractionReloadCommandHoldUntil.time_since_epoch().count() != 0 &&
            std::chrono::steady_clock::now() < m_MagazineInteractionReloadCommandHoldUntil);
}

bool VR::ShouldSuppressMagazineInteractionEmptyClipAutoReload(C_BasePlayer* localPlayer) const
{
    if ((m_DualPistolNativeReloadState.load(std::memory_order_acquire) & 1u) != 0u)
        return false;
    // m_MagazineInteractionOneInChamber is only maintained by the detachable-magazine
    // settlement path. Shotguns never set it, so it cannot gate generic empty-clip suppression.
    if (!m_MagazineInteractionEnabled ||
        !m_IsVREnabled ||
        (!m_VrHandsEnabled && !m_NativeViewmodelHandsOnly))
    {
        return false;
    }
    if (IsMagazineInteractionReloadCommandActive())
        return false;

    C_BasePlayer* player = localPlayer;
    if (!player && m_Game && m_Game->m_EngineClient)
    {
        const int localPlayerIndex = m_Game->m_EngineClient->GetLocalPlayer();
        if (localPlayerIndex > 0)
            player = reinterpret_cast<C_BasePlayer*>(m_Game->GetClientEntity(localPlayerIndex));
    }

    C_WeaponCSBase* activeWeapon = nullptr;
    C_WeaponCSBase::WeaponID activeWeaponId = C_WeaponCSBase::WeaponID::NONE;
    int activeClip = -1;
    if (!MagazineInteractionReadActiveWeapon(player, activeWeapon, activeWeaponId, activeClip) ||
        !activeWeapon ||
        !MagazineInteractionWeaponUsesPhysicalReload(activeWeaponId) ||
        activeClip != 0)
    {
        return false;
    }

    const bool usesShotgunShells =
        MagazineInteractionWeaponUsesShotgunShells(activeWeaponId);
    if (usesShotgunShells && !IsMagazineInteractionShotgunServerHookActive(static_cast<int>(activeWeaponId)))
        return false; // conventional empty reload on a server without a physical shell backend
    if (!usesShotgunShells && !IsMagazineInteractionDetachableBackendActive(static_cast<int>(activeWeaponId)))
        return false;
    const bool forceShotgunMagazineInteraction =
        usesShotgunShells && m_MagazineInteractionShotgunShellMode;
    if (!m_MagazineInteractionSuppressEmptyClipAutoReload &&
        !forceShotgunMagazineInteraction)
    {
        return false;
    }

    static std::chrono::steady_clock::time_point s_lastLog{};
    const auto now = std::chrono::steady_clock::now();
    if (s_lastLog.time_since_epoch().count() == 0 ||
        std::chrono::duration<float>(now - s_lastLog).count() >= 1.0f)
    {
        s_lastLog = now;
        Game::logMsg(
            "[VR][MagazineInteraction] suppressing empty-clip automatic reload weaponId=%d clip=%d; physical %s reload required",
            static_cast<int>(activeWeaponId),
            activeClip,
            usesShotgunShells ? "shell" : "magazine");
    }
    return true;
}

bool VR::IsMagazineInteractionBlockingFire() const
{
    // Physical dual reload: from the release until both guns are back in their hands.
    if (DualReloadActive()) return true;
    // ... and until the game's own reload of the pair has ended (2.0.16).
    if (m_DualReloadRoundsPending.load(std::memory_order_acquire)) return true;
    const uint32_t nativeDualReload = m_DualPistolNativeReloadState.load(std::memory_order_acquire);
    if ((nativeDualReload & 1u) != 0u) return (nativeDualReload & 2u) != 0u;
    if (m_ManualPumpBlockingFire.load(std::memory_order_acquire))
        return true;
    if (RemoteShellRequestPending()) return true;
    if (RemoteMagazineRequestPending()) return true;
    if (m_IsVREnabled && m_MagazineInteractionEnabled && m_Game && m_Game->m_EngineClient &&
        m_Game->m_EngineClient->IsInGame())
    {
        const int playerIndex = m_Game->m_EngineClient->GetLocalPlayer();
        auto* player = playerIndex > 0 ? static_cast<C_BasePlayer*>(m_Game->GetClientEntity(playerIndex)) : nullptr;
        C_WeaponCSBase* weapon = nullptr;
        C_WeaponCSBase::WeaponID weaponId = C_WeaponCSBase::WeaponID::NONE;
        int clip = -1;
        if (MagazineInteractionReadActiveWeapon(player, weapon, weaponId, clip) && clip > 0)
        {
            const int id = static_cast<int>(weaponId);
            const bool supported = MagazineInteractionWeaponUsesShotgunShells(weaponId)
                ? IsMagazineInteractionShotgunServerHookActive(id) : IsMagazineInteractionDetachableBackendActive(id);
            const auto handle = MagazineInteractionActiveWeaponHandle(m_Game, player, weapon);
            if (supported && l4d2vr_shell::ValidHandle(handle) &&
                m_PhysicalReloadChambers.HasEmptyChamber(reinterpret_cast<uintptr_t>(player),
                    reinterpret_cast<uintptr_t>(weapon), handle, id))
                return true;
        }
    }
    // A fresh magazine held for a slap: the seated one still feeds the gun.
    if (m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazineForSlap)
        return false;
    if (m_MagazineInteractionShotgunShellMode)
    {
        const bool cycling =
            m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBoltGrab ||
            m_MagazineInteractionState == MagazineInteractionManualState::HoldingBolt ||
            m_MagazineInteractionState == MagazineInteractionManualState::AutoBolting;
        return l4d2vr_magazine::ShotgunBlocksFire(m_MagazineInteractionChamberEmpty,
            m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazine,
            cycling, m_MagazineInteractionReloadTriggered ||
                m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBackendReload ||
                m_MagazineInteractionState == MagazineInteractionManualState::WaitingForServerShell,
            RemoteShellRequestPending());
    }

    return IsMagazineInteractionManualActive() && !m_MagazineInteractionOneInChamber;
}

void VR::PlayMagazineInteractionBlockedFireEmptySound()
{
    if (!m_Game)
        return;

    const bool magazineInteractionBlocksFire = IsMagazineInteractionBlockingFire();
    int weaponId = magazineInteractionBlocksFire ? m_MagazineInteractionWeaponId : 0;

    if (weaponId == 0 || !magazineInteractionBlocksFire)
    {
        C_BasePlayer* player = nullptr;
        if (m_Game->m_EngineClient)
        {
            const int localPlayerIndex = m_Game->m_EngineClient->GetLocalPlayer();
            if (localPlayerIndex > 0)
                player = reinterpret_cast<C_BasePlayer*>(m_Game->GetClientEntity(localPlayerIndex));
        }

        C_WeaponCSBase* activeWeapon = nullptr;
        C_WeaponCSBase::WeaponID activeWeaponId = C_WeaponCSBase::WeaponID::NONE;
        int activeClip = -1;
        if (!MagazineInteractionReadActiveWeapon(player, activeWeapon, activeWeaponId, activeClip) ||
            activeClip != 0)
        {
            if (!magazineInteractionBlocksFire)
                return;
        }
        else
        {
            weaponId = static_cast<int>(activeWeaponId);
        }
    }

    const auto now = std::chrono::steady_clock::now();
    if (m_MagazineInteractionEmptyFireSoundLastPlayed.time_since_epoch().count() != 0 &&
        std::chrono::duration<float>(now - m_MagazineInteractionEmptyFireSoundLastPlayed).count() < 0.12f)
    {
        return;
    }

    const char* soundName = MagazineInteractionBlockedFireEmptySound(weaponId);
    const char* soundPath = (std::strcmp(soundName, "ClipEmpty_Pistol") == 0)
        ? "weapons/clipempty_pistol.wav"
        : "weapons/clipempty_rifle.wav";
    const std::string soundSpec = std::string("game:") + soundPath;
    const bool feedbackPlayed = TryPlayKillSoundSpec(soundSpec, 1.0f, nullptr, false);
    if (!feedbackPlayed)
    {
        const std::string command = std::string("play ") + soundPath;
        m_Game->ClientCmd_Unrestricted(command.c_str());
    }
    m_MagazineInteractionEmptyFireSoundLastPlayed = now;
    Game::logMsg(
        "[VR][MagazineInteraction][Audio] played blocked-fire empty sound name=%s spec=%s feedback=%d weaponId=%d state=%d blocking=%d",
        soundName,
        soundSpec.c_str(),
        feedbackPlayed ? 1 : 0,
        weaponId,
        static_cast<int>(m_MagazineInteractionState),
        magazineInteractionBlocksFire ? 1 : 0);
}

bool VR::ShouldFreezeMagazineInteractionViewmodel() const
{
    if ((m_DualPistolNativeReloadState.load(std::memory_order_acquire) & 1u) != 0u)
        return false;
    if (m_MagazineInteractionViewmodelFreezeDeferredUntil.time_since_epoch().count() != 0 &&
        std::chrono::steady_clock::now() < m_MagazineInteractionViewmodelFreezeDeferredUntil)
    {
        return false;
    }

    if (IsMagazineInteractionNativeReloadSuppressActive())
        return true;

    if (m_MagazineInteractionShotgunShellMode)
    {
        return m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBackendReload ||
            m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBoltGrab ||
            m_MagazineInteractionState == MagazineInteractionManualState::AutoBolting ||
            m_MagazineInteractionState == MagazineInteractionManualState::HoldingBolt ||
            ((m_MagazineInteractionState == MagazineInteractionManualState::WaitingForFreshMagazine ||
                m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazine) &&
                (m_MagazineInteractionShotgunShellsLoadedThisSession > 0 ||
                    (m_MagazineInteractionSuppressEmptyClipAutoReload &&
                        m_MagazineInteractionChamberEmpty)));
    }

    return m_MagazineInteractionState == MagazineInteractionManualState::HoldingOldMagazine ||
        m_MagazineInteractionState == MagazineInteractionManualState::WaitingForFreshMagazine ||
        m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazine ||
        m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBackendReload ||
        m_MagazineInteractionState == MagazineInteractionManualState::WaitingForServerMagazine ||
        m_MagazineInteractionState == MagazineInteractionManualState::WaitingForServerPistolCycle ||
        m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBoltGrab ||
        m_MagazineInteractionState == MagazineInteractionManualState::HoldingBolt ||
        m_MagazineInteractionState == MagazineInteractionManualState::AutoBolting;
}

void VR::MarkMagazineInteractionServerHookSeen(int serverWeaponId)
{
    const auto now = std::chrono::steady_clock::now();
    m_MagazineInteractionAnyServerHookWeaponId = serverWeaponId;
    m_MagazineInteractionAnyServerHookLastSeen = now;

    if (!MagazineInteractionWeaponUsesPhysicalReload(static_cast<C_WeaponCSBase::WeaponID>(serverWeaponId)))
        return;

    m_MagazineInteractionServerHookWeaponId = serverWeaponId;
    m_MagazineInteractionServerHookLastSeen = now;
}

bool VR::IsMagazineInteractionAnyServerHookActive() const
{
    if (m_MagazineInteractionAnyServerHookLastSeen.time_since_epoch().count() == 0)
        return false;

    constexpr float kServerHookFreshSeconds = 1.50f;
    return std::chrono::duration<float>(
        std::chrono::steady_clock::now() -
        m_MagazineInteractionAnyServerHookLastSeen).count() <= kServerHookFreshSeconds;
}

bool VR::IsMagazineInteractionServerHookActive(int weaponId) const
{
    if (weaponId <= 0 ||
        m_MagazineInteractionServerHookWeaponId != weaponId ||
        m_MagazineInteractionServerHookLastSeen.time_since_epoch().count() == 0)
    {
        return false;
    }

    constexpr float kServerHookFreshSeconds = 1.50f;
    return std::chrono::duration<float>(
        std::chrono::steady_clock::now() -
        m_MagazineInteractionServerHookLastSeen).count() <= kServerHookFreshSeconds;
}

void VR::MarkMagazineInteractionShotgunServerHookSeen(int serverWeaponId)
{
    if (!MagazineInteractionWeaponUsesShotgunShells(static_cast<C_WeaponCSBase::WeaponID>(serverWeaponId)))
        return;

    MarkMagazineInteractionServerHookSeen(serverWeaponId);
    m_MagazineInteractionShotgunServerHookWeaponId = serverWeaponId;
    m_MagazineInteractionShotgunServerHookLastSeen = std::chrono::steady_clock::now();
}

bool VR::IsMagazineInteractionShotgunServerHookActive(int weaponId) const
{
    return l4d2vr_shell::IsShotgun(weaponId) && RemoteShellProtocolSupported();
}

bool VR::IsMagazineInteractionDetachableBackendActive(int weaponId) const
{
    if (weaponId == static_cast<int>(C_WeaponCSBase::WeaponID::PISTOL) && PistolMagazineProtocolSupported())
        return true;
    return l4d2vr_remote_mag::IsDetachable(weaponId) &&
        RemoteMagazineProtocolSupported();
}

bool VR::ApplyMagazineInteractionShotgunClientReloadAbort(
    C_WeaponCSBase* clientWeapon,
    int clientWeaponId,
    const char*)
{
    if (!clientWeapon ||
        !MagazineInteractionWeaponUsesShotgunShells(static_cast<C_WeaponCSBase::WeaponID>(clientWeaponId)))
        return false;

    constexpr int kClientNextPrimaryAttackOffset = 0x960;       // DT_BaseCombatWeapon::m_flNextPrimaryAttack
    constexpr int kClientNextSecondaryAttackOffset = 0x964;     // DT_BaseCombatWeapon::m_flNextSecondaryAttack
    constexpr int kClientTimeWeaponIdleOffset = 0x990;          // DT_BaseCombatWeapon::m_flTimeWeaponIdle
    constexpr int kClientBaseWeaponInReloadOffset = 0x9BD;      // DT_BaseCombatWeapon::m_bInReload
    constexpr int kClientPartialReloadStageOffset = 0xCE8;      // DT_WeaponCSBase::m_partialReloadStage
    constexpr int kClientReloadFromEmptyOffset = 0xCEF;         // DT_WeaponCSBase::m_reloadFromEmpty
    constexpr int kClientShotgunReloadStateOffset = 0xD40;      // DT_BaseShotgun::m_reloadState
    constexpr int kClientShotgunReloadNumShellsOffset = 0xD44;  // DT_BaseShotgun::m_reloadNumShells
    constexpr int kClientShotgunReloadStartTimeOffset = 0xD48;  // DT_BaseShotgun::m_reloadStartTime
    constexpr int kClientShotgunReloadStartDurationOffset = 0xD4C;
    constexpr int kClientShotgunReloadInsertDurationOffset = 0xD50;
    constexpr int kClientShotgunReloadEndDurationOffset = 0xD54;
    constexpr int kClientShotgunReloadAnimStateOffset = 0xD58;  // DT_BaseShotgun::m_reloadAnimState
    constexpr int kClientShotgunShellsInsertedOffset = 0xD5C;   // DT_BaseShotgun::m_shellsInserted

    const bool wroteReloadState =
        MagazineInteractionTryWriteValue<int>(clientWeapon, kClientShotgunReloadStateOffset, 0);
    const bool wroteReloadNumShells =
        MagazineInteractionTryWriteValue<int>(clientWeapon, kClientShotgunReloadNumShellsOffset, 0);
    const bool wroteReloadAnimState =
        MagazineInteractionTryWriteValue<int>(clientWeapon, kClientShotgunReloadAnimStateOffset, 0);
    const bool wroteShellsInserted =
        MagazineInteractionTryWriteValue<int>(clientWeapon, kClientShotgunShellsInsertedOffset, 0);
    const bool wrotePartialReloadStage =
        MagazineInteractionTryWriteValue<unsigned char>(clientWeapon, kClientPartialReloadStageOffset, 0);
    const bool wroteReloadFromEmpty =
        MagazineInteractionTryWriteValue<unsigned char>(clientWeapon, kClientReloadFromEmptyOffset, 0);
    const bool wroteInReload =
        MagazineInteractionTryWriteValue<unsigned char>(clientWeapon, kClientBaseWeaponInReloadOffset, 0);
    const bool wroteReloadStartTime =
        MagazineInteractionTryWriteValue<float>(clientWeapon, kClientShotgunReloadStartTimeOffset, 0.0f);
    const bool wroteReloadStartDuration =
        MagazineInteractionTryWriteValue<float>(clientWeapon, kClientShotgunReloadStartDurationOffset, 0.0f);
    const bool wroteReloadInsertDuration =
        MagazineInteractionTryWriteValue<float>(clientWeapon, kClientShotgunReloadInsertDurationOffset, 0.0f);
    const bool wroteReloadEndDuration =
        MagazineInteractionTryWriteValue<float>(clientWeapon, kClientShotgunReloadEndDurationOffset, 0.0f);
    const bool wroteNextPrimaryAttack =
        MagazineInteractionTryWriteValue<float>(clientWeapon, kClientNextPrimaryAttackOffset, 0.0f);
    const bool wroteNextSecondaryAttack =
        MagazineInteractionTryWriteValue<float>(clientWeapon, kClientNextSecondaryAttackOffset, 0.0f);
    const bool wroteTimeWeaponIdle =
        MagazineInteractionTryWriteValue<float>(clientWeapon, kClientTimeWeaponIdleOffset, 0.0f);

    const bool wroteAny =
        wroteReloadState || wroteReloadNumShells || wroteReloadAnimState || wroteShellsInserted ||
        wrotePartialReloadStage || wroteReloadFromEmpty || wroteInReload ||
        wroteReloadStartTime || wroteReloadStartDuration || wroteReloadInsertDuration ||
        wroteReloadEndDuration || wroteNextPrimaryAttack || wroteNextSecondaryAttack ||
        wroteTimeWeaponIdle;
    return wroteAny;
}

bool VR::ShouldHideMagazineInteractionNativeClip() const
{
    if (m_MagazineInteractionShotgunShellMode)
        return false;

    return m_MagazineInteractionState == MagazineInteractionManualState::HoldingOldMagazine ||
        m_MagazineInteractionState == MagazineInteractionManualState::WaitingForFreshMagazine ||
        m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazine;
}

bool VR::ShouldDrawMagazineInteractionDetachedMagazine() const
{
    const bool pouchSpare = m_PouchSpareAvailable.load(std::memory_order_acquire);
    return m_MagazineInteractionState == MagazineInteractionManualState::HoldingOldMagazine ||
        (m_MagazineInteractionState == MagazineInteractionManualState::WaitingForFreshMagazine && pouchSpare) ||
        m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazine ||
        m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazineForSlap ||
        (m_MagazineInteractionState == MagazineInteractionManualState::WaitingForServerMagazine &&
            m_MagazineInteractionSlapEjectPending && m_MagazineInteractionLeftHandPoseActive.load(std::memory_order_relaxed) != 0) ||
        (m_MagazineInteractionState == MagazineInteractionManualState::WaitingForServerShell && m_MagazineInteractionLeftHandHolding) ||
        (MagazineInteractionPumpWaitShowsPouch() && pouchSpare);
}

bool VR::MagazineInteractionPumpWaitShowsPouch() const
{
    // Shells stay at the waist while the pump or bolt waits to be cycled.
    // 2.0.12: every shell-fed gun (the SPAS and the auto shotgun too), so a
    // shotgun whose bolt stage is armed can still take shells (s12 issue 2b).
    return m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBoltGrab &&
        m_MagazineInteractionShotgunShellMode;
}

bool VR::GetMagazineInteractionDetachedMagazineWorld(VrHandMatrix4& outWorld) const
{
    if (!ShouldDrawMagazineInteractionDetachedMagazine())
        return false;

    if (m_MagazineInteractionState == MagazineInteractionManualState::WaitingForFreshMagazine ||
        MagazineInteractionPumpWaitShowsPouch())
    {
        if (MagazineInteractionTryBuildWaitingFreshMagazineWorldFromRenderSnapshot(this, outWorld))
            return true;
    }

    const bool freshInHand =
        m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazine ||
        m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazineForSlap ||
        m_MagazineInteractionState == MagazineInteractionManualState::WaitingForServerMagazine;
    if (m_MagazineInteractionState == MagazineInteractionManualState::HoldingOldMagazine || freshInHand)
    {
        if (MagazineInteractionTryBuildHeldMagazineWorldFromRenderSnapshot(
            this,
            freshInHand,
            outWorld))
        {
            return true;
        }
    }

    std::lock_guard<std::mutex> lock(m_MagazineInteractionPoseMutex);
    outWorld = m_MagazineInteractionDetachedMagazineWorld;
    return MagazineInteractionMatrixLooksRenderable(outWorld);
}

bool VR::ShouldMoveMagazineInteractionBolt() const
{
    // 2.0.14: a slide or bolt locked open is drawn back while it waits (for
    // the fresh magazine on HK guns, then for the take-and-let-go or the
    // magazine / bolt release button).
    const bool lockedOpenWaiting = m_MagazineInteractionBoltLockedOpen &&
        (m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBoltGrab ||
            m_MagazineInteractionState == MagazineInteractionManualState::WaitingForFreshMagazine ||
            m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazine);
    return (m_MagazineInteractionState == MagazineInteractionManualState::HoldingBolt ||
        m_MagazineInteractionState == MagazineInteractionManualState::AutoBolting || lockedOpenWaiting ||
        (m_ManualPumpEnabled &&
            MagazineInteractionWeaponUsesSinglePumpSound(static_cast<C_WeaponCSBase::WeaponID>(m_MagazineInteractionWeaponId)) &&
            (m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBoltGrab ||
                m_ManualPumpShellTakenDuringCycle))) &&
        m_MagazineInteractionBoltRestValid &&
        MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionBoltWorld);
}

bool VR::GetMagazineInteractionBoltWorld(VrHandMatrix4& outWorld) const
{
    if (!ShouldMoveMagazineInteractionBolt())
        return false;
    outWorld = m_MagazineInteractionBoltWorld;
    return MagazineInteractionMatrixLooksRenderable(outWorld);
}

void VR::ResetMagazineInteractionSession()
{
    m_NativeAmmoReloadFallbackPulse.Reset();
    CancelRemoteShellRequest();
    CancelRemoteMagazineRequest();
    // Fence old updates before waiting for a server-side settlement in progress.
    m_MagazineInteractionSessionGeneration.fetch_add(1, std::memory_order_acq_rel);
    CancelMagazineInteractionManual();
    {
        std::lock_guard<std::mutex> lock(m_ManualPumpMutex);
        const uintptr_t owner = m_MagazineInteractionSession.OwnerTag();
        m_ManualPumpCycles.ObserveOwner(m_ManualPumpEnabled && owner != 0u, owner);
    }
    m_ManualPumpClosedBoltValid = false;
    m_ManualPumpClosedBoltWeapon = 0;
    m_BodyAmmoAvailable.store(false, std::memory_order_release);
    if (m_ReloadCmdOwned)
    {
        if (m_Game && m_Game->m_EngineClient)
            m_Game->ClientCmd_Unrestricted("-reload");
        m_ReloadCmdOwned = false;
    }
    m_MagazineInteractionSuppressLeftInputUntilRelease = false;
    m_MagazineInteractionNativeReloadSuppressUntil = {};
    m_MagazineInteractionNativeReloadSuppressWeaponId = 0;
    m_VrHandsTwoHandedGripActive = false;
    m_VrHandsTwoHandedGripWeaponId = 0;
    m_VrHandsTwoHandedGripWeaponTag = 0;
    m_VrHandsTwoHandedMountFriendlyGripEnteredAt = {};
    m_VrHandsTwoHandedMountFriendlyGripContact = false;
    {
        std::lock_guard<std::mutex> lock(m_MagazineInteractionCommitMutex);
    }
    {
        std::lock_guard<std::mutex> lock(m_MagazineInteractionBoxMutex);
        m_MagazineInteractionBoxValid = false;
        m_MagazineInteractionBox = {};
    }
    {
        std::lock_guard<std::mutex> lock(m_MagazineInteractionBoltBoxMutex);
        m_MagazineInteractionBoltBoxValid = false;
        m_MagazineInteractionBoltBox = {};
    }
    {
        std::lock_guard<std::mutex> lock(m_VrHandsTwoHandedGripWeaponBoxMutex);
        m_VrHandsTwoHandedGripWeaponBoxValid = false;
        m_VrHandsTwoHandedGripWeaponBox = {};
    }
    {
        std::lock_guard<std::mutex> lock(m_MagazineInteractionHandAnchorMutex);
        m_MagazineInteractionNativeLeftWristValid = false;
        m_MagazineInteractionNativeLeftWristPublishedAt = {};
    }
}

void VR::CancelMagazineInteractionManual()
{
    m_MagazineButtonGripSources.Reset();
    // 2.0.14: no handle is held or locked open once the reload is over.
    m_HandleTravelTicker.Release();
    m_HandleSoundTracker.Ungrab();
    m_MagazineSlideCue.Reset();
    m_MagazineInteractionBoltLockedOpen = false;
    m_HkRackBeforeMagazine = false;
    m_HkBoltLockedOpen = false;
    m_HkBoltLockedWeapon = 0u;
    m_MagazineInteractionTransactionGripHeld = false;
    m_ShellRetryContact.Reset();
    m_ManualPumpBlockingFire.store(false, std::memory_order_release);
    const bool wasActive = IsMagazineInteractionManualActive() || m_MagazineInteractionLeftHandHolding;
    m_MagazineInteractionState = MagazineInteractionManualState::Idle;
    m_MagazineInteractionLeftHandHolding = false;
    m_MagazineInteractionReloadTriggered = false;
    m_MagazineInteractionReloadCommandPending = false;
    m_MagazineInteractionReloadCommandIssued = false;
    m_MagazineInteractionReloadCommandHoldUntil = {};
    m_MagazineInteractionOldMagazinePulled = false;
    m_MagazineInteractionRetainedMagazineHeld = false;
    m_MagazineInteractionEjectByHand = false;
    m_MagazineInteractionReleaseResumed = false;
    m_MagazineInteractionSlapEjectPending = false;
    m_MagazineInteractionSlapAt = {};
    m_MagazineInteractionSlapReinsertSeconds = 0.0f;
    m_PistolMagazineCycleSuppressInput = false;
    m_MagazineInteractionPistolHandle = 0u;
    m_RetainedMagazineInsertGate.Reset();
    m_FreshAmmoInsertGate.Reset();
    m_ManualPumpShellTakenDuringCycle = false;
    m_MagazineInteractionFitValid = false;
    m_MagazineInteractionFitDistance = -1.0f;
    m_MagazineInteractionChamberEmpty = false;
    m_MagazineInteractionOneInChamber = false;
    m_MagazineInteractionOldMagazineContactActive = false;
    m_MagazineInteractionFreshMagazineContactActive = false;
    m_MagazineInteractionBoltContactActive = false;
    m_MagazineInteractionShotgunShellMode = false;
    {
        std::lock_guard<std::mutex> lock(m_MagazineInteractionCommitMutex);
    }
    m_MagazineInteractionShotgunShellsLoadedThisSession = 0;
    m_MagazineInteractionShotgunLastInterruptedClip = -1;
    m_MagazineInteractionWeapon = nullptr;
    m_MagazineInteractionWeaponId = 0;
    m_MagazineInteractionWeaponEntityIndex = -1;
    m_MagazineInteractionStartClip = -1;
    m_MagazineInteractionMagazineBoneIndex = -1;
    m_MagazineInteractionViewmodelEntityIndex = -1;
    m_MagazineInteractionMagazineModelName.clear();
    m_MagazineInteractionCurrentModelFingerprint.store(0, std::memory_order_relaxed);
    m_MagazineInteractionCurrentBoneSignature.store(0, std::memory_order_relaxed);
    m_MagazineInteractionSocketValid = false;
    m_MagazineInteractionBoltRestValid = false;
    m_MagazineInteractionSocketWorld = {};
    m_MagazineInteractionSocketCaptureWorld = {};
    m_MagazineInteractionShotgunStableCaptureModelLocal = {};
    m_MagazineInteractionBoltRestWorld = {};
    m_MagazineInteractionBoltWorld = {};
    m_MagazineInteractionControllerToMagazine = {};
    m_MagazineInteractionFreshPickupBasisValid = false;
    m_MagazineInteractionFreshPickupForward = {};
    m_MagazineInteractionFreshPickupRight = {};
    m_MagazineInteractionFreshPickupHmdYawOffsetDeg = 0.0f;
    m_MagazineInteractionFreshPickupRotationOffset = 0.0f;
    {
        std::lock_guard<std::mutex> lock(m_MagazineInteractionPoseMutex);
        m_MagazineInteractionDetachedMagazineWorld = {};
    }
    m_MagazineInteractionBoltRestBox = {};
    m_MagazineInteractionSocketCaptureBox = {};
    m_MagazineInteractionShotgunStableCaptureBox = {};
    m_MagazineInteractionBoltPullAxisWorld = {};
    m_MagazineInteractionBoltInputAxisWorld = {};
    m_MagazineInteractionGrabStartLeftControllerPosAbs = {};
    m_MagazineInteractionHeldMagazineCenterOffsetLocal = {};
    m_MagazineInteractionBoltGrabStartLeftControllerPosAbs = {};
    m_MagazineInteractionBoltGrabStartPullDistance = 0.0f;
    m_MagazineInteractionBoltPullDistance = 0.0f;
    m_MagazineInteractionBoltMaxPullDistance = 0.0f;
    m_MagazineInteractionBoltGrabRequiresGripRelease = false;
    m_MagazineInteractionBoltReachedRear = false;
    m_MagazineInteractionBoltPullAxisSignLocked = false;
    m_MagazineInteractionBoltStageBeforeBackendReloadComplete = false;
    m_MagazineInteractionBoltCompletedBeforeBackendReload = false;
    m_MagazineInteractionShotgunStableCaptureValid = false;
    m_MagazineInteractionStarted = {};
    m_MagazineInteractionFreshGrabbedAt = {};
    m_MagazineInteractionPostInsertStarted = {};
    m_MagazineInteractionBoltStageStarted = {};
    m_MagazineInteractionBoltGrabbedAt = {};
    m_MagazineInteractionViewmodelFreezeDeferredUntil = {};
    m_MagazineInteractionSyntheticClipOutSample.clear();
    m_MagazineInteractionSyntheticClipOutStarted = {};
    m_MagazineInteractionSyntheticClipInSample.clear();
    m_MagazineInteractionSyntheticClipInStarted = {};
    m_MagazineInteractionSyntheticBoltBackSample.clear();
    m_MagazineInteractionSyntheticBoltBackStarted = {};
    m_MagazineInteractionSyntheticBoltForwardSample.clear();
    m_MagazineInteractionSyntheticBoltForwardStarted = {};
    m_MagazineInteractionCapturedBoltBackSample.clear();
    m_MagazineInteractionCapturedBoltForwardSample.clear();
    m_MagazineInteractionCapturedBoltBackSoundScore = -1;
    m_MagazineInteractionCapturedBoltForwardSoundScore = -1;
    m_MagazineInteractionEmptyFireSoundLastPlayed = {};
    m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
    if (wasActive)
        Game::logMsg("[VR][MagazineInteraction] reset manual magazine interaction state");
}

bool VR::ReadMagazineInteractionFingerCurls(std::array<float, 5>& outCurls)
{
    outCurls = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
    if (!m_Input)
        return false;

    const bool physicalLeftHand = IsGameplayHandLeftPhysical(MagazineReloadSupportIsLeft());
    vr::VRActionHandle_t& action = physicalLeftHand
        ? m_NativeViewmodelLeftHandOpenVRAction
        : m_NativeViewmodelRightHandOpenVRAction;
    const char* actionPath = physicalLeftHand
        ? "/actions/base/in/skeleton_lefthand"
        : "/actions/base/in/skeleton_righthand";

    return ReadOpenVRSkeletalFingerCurls(
        m_Input,
        m_System,
        m_InputActionFrame,
        GetPhysicalControllerIndexForHand(physicalLeftHand),
        physicalLeftHand ? "/user/hand/left" : "/user/hand/right",
        action,
        actionPath,
        outCurls,
        physicalLeftHand ? "magazine left hand" : "magazine right hand");
}

void VR::UpdateNativeViewmodelLeftHandOpenVRFingerCurls()
{
    std::array<float, 5> curls{};
    const bool valid =
        m_NativeViewmodelLeftHandOpenVRSkeleton &&
        m_Input &&
        ReadOpenVRSkeletalFingerCurls(
            m_Input,
            m_System,
            m_InputActionFrame,
            GetPhysicalControllerIndexForHand(true),
            "/user/hand/left",
            m_NativeViewmodelLeftHandOpenVRAction,
            "/actions/base/in/skeleton_lefthand",
            curls,
            "native viewmodel left hand");

    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(m_NativeViewmodelLeftHandOpenVRFingerCurlMutex);
    if (valid)
    {
        m_NativeViewmodelLeftHandOpenVRFingerCurls = curls;
        m_NativeViewmodelLeftHandOpenVRFingerCurlsAt = now;
        m_NativeViewmodelLeftHandOpenVRFingerCurlsValid = true;
        return;
    }

    m_NativeViewmodelLeftHandOpenVRFingerCurlsValid = false;
}

bool VR::GetNativeViewmodelLeftHandOpenVRFingerCurls(std::array<float, 5>& outCurls) const
{
    outCurls = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
    if (!m_NativeViewmodelLeftHandOpenVRSkeleton || !IsInputActionFrameAvailable())
        return false;

    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(m_NativeViewmodelLeftHandOpenVRFingerCurlMutex);
    if (!m_NativeViewmodelLeftHandOpenVRFingerCurlsValid ||
        std::chrono::duration<float>(now - m_NativeViewmodelLeftHandOpenVRFingerCurlsAt).count() > 0.35f)
    {
        return false;
    }

    outCurls = m_NativeViewmodelLeftHandOpenVRFingerCurls;
    return true;
}

void VR::UpdateNativeViewmodelRightHandOpenVRFingerCurls()
{
    std::array<float, 5> curls{};
    const bool physicalLeftHand = IsGameplayHandLeftPhysical(false);
    vr::VRActionHandle_t& action = physicalLeftHand
        ? m_NativeViewmodelLeftHandOpenVRAction
        : m_NativeViewmodelRightHandOpenVRAction;
    const char* actionPath = physicalLeftHand
        ? "/actions/base/in/skeleton_lefthand"
        : "/actions/base/in/skeleton_righthand";
    const bool valid =
        m_NativeViewmodelLeftHandOpenVRSkeleton &&
        m_Input &&
        ReadOpenVRSkeletalFingerCurls(
            m_Input,
            m_System,
            m_InputActionFrame,
            GetPhysicalControllerIndexForHand(physicalLeftHand),
            physicalLeftHand ? "/user/hand/left" : "/user/hand/right",
            action,
            actionPath,
            curls,
            physicalLeftHand
                ? "native viewmodel gameplay right hand (physical left)"
                : "native viewmodel right hand");

    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(m_NativeViewmodelRightHandOpenVRFingerCurlMutex);
    if (valid)
    {
        m_NativeViewmodelRightHandOpenVRFingerCurls = curls;
        m_NativeViewmodelRightHandOpenVRFingerCurlsAt = now;
        m_NativeViewmodelRightHandOpenVRFingerCurlsValid = true;
        return;
    }

    m_NativeViewmodelRightHandOpenVRFingerCurlsValid = false;
}

bool VR::GetNativeViewmodelRightHandOpenVRFingerCurls(std::array<float, 5>& outCurls) const
{
    outCurls = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
    if (!m_NativeViewmodelLeftHandOpenVRSkeleton || !IsInputActionFrameAvailable())
        return false;

    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(m_NativeViewmodelRightHandOpenVRFingerCurlMutex);
    if (!m_NativeViewmodelRightHandOpenVRFingerCurlsValid ||
        std::chrono::duration<float>(now - m_NativeViewmodelRightHandOpenVRFingerCurlsAt).count() > 0.35f)
    {
        return false;
    }

    outCurls = m_NativeViewmodelRightHandOpenVRFingerCurls;
    return true;
}

bool VR::GetWorldPoseAnatomicalRightHandOpenVRFingerCurls(
    std::array<float, 5>& outCurls) const
{
    outCurls = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };

    // In the normal right-handed layout the existing gameplay-right cache is
    // already the anatomical physical-right hand. Left-handed mode maps the
    // gameplay-right cache to the physical-left controller, so read the
    // physical-right skeleton action directly for network world-pose data.
    if (!ItemHandIsPhysicalLeft())
        return GetNativeViewmodelRightHandOpenVRFingerCurls(outCurls);

    if (!m_NativeViewmodelLeftHandOpenVRSkeleton || !m_Input)
        return false;

    return ReadOpenVRSkeletalFingerCurls(
        m_Input,
        m_System,
        m_InputActionFrame,
        GetPhysicalControllerIndexForHand(false),
        "/user/hand/right",
        m_NativeViewmodelRightHandOpenVRAction,
        "/actions/base/in/skeleton_righthand",
        outCurls,
        "world pose anatomical right hand");
}

bool VR::UpdateNativeAmmoReloadButtonContext(C_BasePlayer* localPlayer)
{
    C_WeaponCSBase* weapon = nullptr;
    C_WeaponCSBase::WeaponID weaponId = C_WeaponCSBase::WeaponID::NONE;
    int clip = -1;
    const bool liveWeapon = m_IsVREnabled && m_Game && m_Game->m_EngineClient &&
        m_Game->m_EngineClient->IsInGame() &&
        MagazineInteractionReadActiveWeapon(localPlayer, weapon, weaponId, clip);
    const int id = static_cast<int>(weaponId);
    const uint32_t handle = liveWeapon ? MagazineInteractionActiveWeaponHandle(m_Game, localPlayer, weapon) : 0u;
    const bool reloadable = l4d2vr_remote_mag::IsDetachable(id) || l4d2vr_shell::IsShotgun(id) ||
        weaponId == C_WeaponCSBase::WeaponID::GRENADE_LAUNCHER;
    const bool enabled = liveWeapon && l4d2vr_shell::ValidHandle(handle) && reloadable &&
        (!m_MagazineInteractionEnabled || (!m_VrHandsEnabled && !m_NativeViewmodelHandsOnly) ||
            m_NativeAmmoReloadFallbackActive.load(std::memory_order_acquire));
    const unsigned mode = (m_MagazineInteractionEnabled ? 1u : 0u) |
        (m_VrHandsEnabled ? 2u : 0u) | (m_NativeViewmodelHandsOnly ? 4u : 0u);
    if (m_NativeAmmoReloadButtonSession.Observe(enabled, reinterpret_cast<uintptr_t>(localPlayer),
            reinterpret_cast<uintptr_t>(weapon), id, mode, handle))
        m_NativeAmmoReloadFallbackPulse.Reset();
    return enabled;
}

void VR::LogMagazineInteractionEvent(const char* format, ...)
{
    char text[640]{};
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    unsigned dropped = 0u;
    if (!m_MagazineInteractionLogLimiter.Allow(GetTickCount64(), dropped))
        return;
    if (dropped)
        Game::logMsg("[VR][MagazineInteraction][Event] %s (%u reload lines dropped)", text, dropped);
    else
        Game::logMsg("[VR][MagazineInteraction][Event] %s", text);
}

void VR::LogMagazineInteractionTransition(C_BasePlayer* player, C_WeaponCSBase* weapon, int weaponId, int clip)
{
    const int state = static_cast<int>(m_MagazineInteractionState);
    const int previous = m_MagazineInteractionLoggedState;
    if (state == previous && (state == 0 || weaponId == m_MagazineInteractionLoggedWeaponId))
        return;
    m_MagazineInteractionLoggedState = state;
    m_MagazineInteractionLoggedWeaponId = weaponId;
    if (state == previous)
        return; // an idle weapon switch is not a reload transition
    int ammoType = -1, reserve = -1;
    if (weapon && player && MagazineInteractionTryReadValue(weapon, kPrimaryAmmoTypeOffset, ammoType) &&
        ammoType >= 0 && ammoType < 32)
        MagazineInteractionTryReadValue(player, kAmmoArrayOffset + ammoType * static_cast<int>(sizeof(int)), reserve);
    unsigned dropped = 0u;
    if (!m_MagazineInteractionLogLimiter.Allow(GetTickCount64(), dropped))
        return;
    const float scale = std::max(0.001f, m_VRScale);
    Game::logMsg(
        "[VR][MagazineInteraction][State] %s -> %s weaponId=%d clip=%d reserve=%d chamberEmpty=%d oneInChamber=%d "
        "held=%d shells=%d pumpBlocking=%d boltRest=%d pull=%.3f/%.3f m magPulled=%d%s",
        l4d2vr_reload_log::StateName(previous), l4d2vr_reload_log::StateName(state), weaponId, clip, reserve,
        m_MagazineInteractionChamberEmpty ? 1 : 0, m_MagazineInteractionOneInChamber ? 1 : 0,
        m_MagazineInteractionLeftHandHolding ? 1 : 0, m_MagazineInteractionShotgunShellsLoadedThisSession,
        m_ManualPumpBlockingFire.load(std::memory_order_acquire) ? 1 : 0, m_MagazineInteractionBoltRestValid ? 1 : 0,
        m_MagazineInteractionBoltPullDistance / scale, m_MagazineInteractionBoltMaxPullDistance / scale,
        m_MagazineInteractionOldMagazinePulled ? 1 : 0, dropped ? " (earlier reload lines dropped)" : "");
}

bool VR::UpdateMagazineInteraction(
    C_BasePlayer* localPlayer,
    bool leftGripDown,
    bool leftGripJustPressed,
    bool leftSupportHandDown,
    bool leftSupportHandJustPressed,
    bool allowGameplayInputOnTwoHandedGripRelease,
    bool foregripSplit,
    bool foregripInputDown,
    bool foregripInputJustPressed)
{
    // The foregrip's own input: the grip when the trigger does the reload
    // interactions (Pavlov), else the same input as everything else.
    const bool foregripDown = foregripSplit ? foregripInputDown : leftGripDown;
    const bool foregripJustPressed = foregripSplit ? foregripInputJustPressed : leftGripJustPressed;
    // 2.0.9: the support hand is busy with the held gun (re-set below when it
    // touches a gun part): the item bodies on the body leave its squeeze alone.
    m_SupportHandAtGunPart = m_VrHandsTwoHandedGripActive || IsMagazineInteractionLeftHandActive();
    m_SupportHandAtGunPartLeft = MagazineReloadSupportIsLeft();
    // Pavlov: the support hand that holds the pump shotgun's fore-end (the
    // foregrip, with its grip) works the pump without also squeezing the
    // trigger. Only with the grip/trigger split, where the grip is the foregrip.
    auto pumpForegripHeld = [&]() -> bool
    {
        return m_ManualPumpForegripRacks && foregripSplit && foregripDown && m_VrHandsTwoHandedGripActive;
    };
    m_NativeAmmoReloadFallbackActive.store(false, std::memory_order_release);
    m_PhysicalReloadOwnsStockInput.store(false, std::memory_order_release);
    C_WeaponCSBase* activeWeapon = nullptr;
    C_WeaponCSBase::WeaponID activeWeaponId = C_WeaponCSBase::WeaponID::NONE;
    int activeClip = -1;
    const bool hasActiveWeapon = MagazineInteractionReadActiveWeapon(
        localPlayer,
        activeWeapon,
        activeWeaponId,
        activeClip);
    m_MagazineInteractionCurrentWeaponId.store(
        hasActiveWeapon ? static_cast<int>(activeWeaponId) : 0,
        std::memory_order_relaxed);
    // Every reload state change is logged when this update returns (and a
    // change made elsewhere, such as a session reset, on the next update).
    struct TransitionLog
    {
        VR* vr;
        C_BasePlayer* player;
        C_WeaponCSBase* const& weapon;
        const C_WeaponCSBase::WeaponID& weaponId;
        const int& clip;
        ~TransitionLog() { vr->LogMagazineInteractionTransition(player, weapon, static_cast<int>(weaponId), clip); }
    } transitionLog{ this, localPlayer, activeWeapon, activeWeaponId, activeClip };
    // 2.0.12 (s12 issues 4, 8, G7): the reload cue mask is published on every
    // exit. It used to be written once in the middle of this update, so every
    // early return (dual pistols, the left-hand pistol, incapacitated,
    // observer, no weapon, native fallback) left the previous gun's cue lit.
    uint32_t reloadHintMask = 0u;
    struct ReloadHintPublication
    {
        std::atomic<uint32_t>& destination;
        const uint32_t& value;
        ~ReloadHintPublication() { destination.store(value, std::memory_order_release); }
    } reloadHintPublication{ m_ReloadHintMask, reloadHintMask };
    // A pump that is not the held gun cannot block firing (stale after a switch).
    if (!l4d2vr_reload_rules::IsManualPump(static_cast<int>(activeWeaponId)))
        m_ManualPumpBlockingFire.store(false, std::memory_order_release);

    unsigned char lifeState = 0xFF;
    // 2.0.12 (s12 issue 10): downed survivors keep the physical reload for
    // the pistol, dual pistols and magnum (IncapBlocksPhysicalReload).
    const bool vrHandsInteractionAvailable = m_IsVREnabled &&
        (m_VrHandsEnabled || m_NativeViewmodelHandsOnly) &&
        m_Game && m_Game->m_EngineClient && m_Game->m_EngineClient->IsInGame() &&
        !IncapBlocksPhysicalReload() &&
        !m_RenderTpObserver.load(std::memory_order_acquire) && hasActiveWeapon &&
        MagazineInteractionTryReadValue(localPlayer, kLifeStateOffset, lifeState) && lifeState == 0;
    const int activeWeaponIdInt = static_cast<int>(activeWeaponId);
    const uint32_t activeWeaponHandle = vrHandsInteractionAvailable
        ? MagazineInteractionActiveWeaponHandle(m_Game, localPlayer, activeWeapon) : 0u;
    m_PhysicalReloadChambers.ObserveOwner(vrHandsInteractionAvailable && m_MagazineInteractionEnabled &&
        m_MagazineInteractionSuppressEmptyClipAutoReload,
        reinterpret_cast<uintptr_t>(localPlayer));
    {
        // A predicted last shot the host overturns (rounds back, reserve
        // untouched, nothing reloading) leaves the chamber loaded.
        int chamberReserve = -1, ammoType = -1;
        unsigned char inReload = 0u;
        constexpr int kClientBaseWeaponInReloadOffset = 0x9BD; // DT_BaseCombatWeapon::m_bInReload
        if (vrHandsInteractionAvailable &&
            MagazineInteractionTryReadValue(activeWeapon, kPrimaryAmmoTypeOffset, ammoType) && ammoType >= 0 && ammoType < 32)
            MagazineInteractionTryReadValue(localPlayer, kAmmoArrayOffset + ammoType * static_cast<int>(sizeof(int)), chamberReserve);
        if (vrHandsInteractionAvailable)
            MagazineInteractionTryReadValue(activeWeapon, kClientBaseWeaponInReloadOffset, inReload);
        const bool refillPossible = !vrHandsInteractionAvailable || inReload != 0u ||
            IsMagazineInteractionManualActive() || m_MagazineInteractionLeftHandHolding ||
            m_MagazineInteractionReloadTriggered || IsMagazineInteractionReloadCommandActive() ||
            RemoteMagazineRequestPending() || RemoteShellRequestPending() || PistolMagazineRequestPending() ||
            m_MagazineSeats.Ejected(reinterpret_cast<uintptr_t>(localPlayer), reinterpret_cast<uintptr_t>(activeWeapon),
                activeWeaponHandle, activeWeaponIdInt);
        const bool wasEmpty = l4d2vr_shell::ValidHandle(activeWeaponHandle) &&
            m_PhysicalReloadChambers.HasEmptyChamber(reinterpret_cast<uintptr_t>(localPlayer),
                reinterpret_cast<uintptr_t>(activeWeapon), activeWeaponHandle, activeWeaponIdInt);
        m_PhysicalReloadObservedEmpty = m_PhysicalReloadChambers.Observe(
            reinterpret_cast<uintptr_t>(activeWeapon),
            activeWeaponHandle, activeWeaponIdInt,
            MagazineInteractionWeaponUsesPhysicalReload(activeWeaponId) ? activeClip : -1,
            chamberReserve, refillPossible, GetTickCount64());
        if (wasEmpty && !m_PhysicalReloadObservedEmpty && activeClip > 0)
            LogMagazineInteractionEvent("host overturned the predicted last shot weaponId=%d clip=%d reserve=%d: "
                "the round is still chambered, no rack needed", activeWeaponIdInt, activeClip, chamberReserve);
    }
    // An ejected magazine stays out across session resets and weapon switches;
    // only an insertion or a native refill seats one again.
    m_MagazineSeats.ObserveOwner(reinterpret_cast<uintptr_t>(localPlayer));
    if (vrHandsInteractionAvailable && MagazineInteractionWeaponUsesDetachableMagazine(activeWeaponId))
        m_MagazineSeats.Observe(reinterpret_cast<uintptr_t>(activeWeapon), activeWeaponHandle,
            activeWeaponIdInt, activeClip);
    // Use one native transaction path for the listen-host and joining clients.
    // Latch its availability into the session identity so a late capability or
    // timeout cannot mix a predicted local ejection with a server insertion.
    const auto pistolHand = GetPrimaryPistolHand();
    const unsigned pistolBit = l4d2vr_pistol::Bit(pistolHand);
    l4d2vr_pistol_sync::State pistolMagazineState{};
    const bool pistolGestureEligible = vrHandsInteractionAvailable &&
        activeWeaponId == C_WeaponCSBase::WeaponID::PISTOL &&
        l4d2vr_shell::ValidHandle(activeWeaponHandle) &&
        !m_Game->IsDualPistolWeapon(activeWeapon) &&
        PistolMagazineProtocolSupported();
    const bool havePistolMagazineState = pistolGestureEligible &&
        ReadPistolMagazineState(localPlayer, activeWeapon, pistolMagazineState);
    const bool authoritativePistol = pistolGestureEligible &&
        ((havePistolMagazineState && l4d2vr_pistol_reload::MatchesSingleHand(pistolMagazineState, pistolHand)) ||
            (IsMagazineInteractionManualActive() && m_MagazineInteractionPistolHandle == activeWeaponHandle &&
                m_MagazineInteractionWeapon == activeWeapon &&
                m_MagazineInteractionSession.OwnerTag() == reinterpret_cast<uintptr_t>(localPlayer)));
    if (havePistolMagazineState && (pistolMagazineState.physical & pistolBit) != 0u)
        m_PhysicalReloadObservedEmpty = (pistolMagazineState.chambered & pistolBit) == 0u || activeClip <= 0;
    const bool authoritativeMagazine = !authoritativePistol && vrHandsInteractionAvailable &&
        l4d2vr_magazine::UseAuthoritativeMagazine(RemoteMagazineProtocolSupported(),
            MagazineInteractionWeaponUsesDetachableMagazine(activeWeaponId),
            m_Game->IsDualPistolWeapon(activeWeapon),
            m_LeftHandPistolActive.load(std::memory_order_acquire));
    const bool authoritativeShell = vrHandsInteractionAvailable &&
        MagazineInteractionWeaponUsesShotgunShells(activeWeaponId) && RemoteShellProtocolSupported();
    // Servers without physical transactions still get the physical flow: it
    // drives the stock reload command in step with the gestures.
    // (2.0.12: only while the physical flow can run; otherwise the stock
    // reload must stay usable, e.g. downed on a server without IncapReload.)
    const bool choreographedNativeReload = vrHandsInteractionAvailable && m_PhysicalReloadOnUnsupportedServers &&
        MagazineInteractionWeaponUsesPhysicalReload(activeWeaponId) &&
        !m_Game->IsDualPistolWeapon(activeWeapon) &&
        !m_LeftHandPistolActive.load(std::memory_order_acquire) &&
        !(authoritativePistol || authoritativeMagazine || authoritativeShell);
    m_PhysicalReloadOwnsStockInput.store(m_MagazineInteractionEnabled &&
        m_FirstPersonControlReady.load(std::memory_order_acquire) && !m_MouseModeEnabled &&
        !m_SuppressPlayerInput &&
        (authoritativePistol || authoritativeMagazine || authoritativeShell || choreographedNativeReload),
        std::memory_order_release);
    const unsigned int interactionInputMode = (m_MagazineInteractionEnabled ? 1u : 0u) |
        (m_VrHandsEnabled ? 2u : 0u) | (m_NativeViewmodelHandsOnly ? 4u : 0u) |
        (m_DualPistolsNativeReloadFallbackEnabled ? 8u : 0u) |
        (m_DualPistolsActive.load(std::memory_order_acquire) ? 16u : 0u) |
        (m_LeftHandPistolActive.load(std::memory_order_acquire) ? 32u : 0u) |
        (authoritativeMagazine ? l4d2vr_magazine::kAuthoritativeMagazineInputMode : 0u) |
        (authoritativeShell ? l4d2vr_magazine::kAuthoritativeShellInputMode : 0u) |
        (authoritativePistol ? l4d2vr_magazine::kAuthoritativePistolInputMode : 0u);
    if (m_MagazineInteractionSession.Observe(vrHandsInteractionAvailable,
            reinterpret_cast<uintptr_t>(localPlayer), reinterpret_cast<uintptr_t>(activeWeapon),
            activeWeaponIdInt, interactionInputMode, activeWeaponHandle))
    {
        if (m_VrHandsDebugLog && vrHandsInteractionAvailable)
            Game::logMsg("[VR][ReloadChamber] weapon=%p handle=0x%X weaponId=%d empty=%d retainedAcrossDraws=%d",
                activeWeapon, activeWeaponHandle, activeWeaponIdInt, m_PhysicalReloadObservedEmpty ? 1 : 0,
                activeWeaponHandle != 0u && m_MagazineInteractionEnabled &&
                    m_MagazineInteractionSuppressEmptyClipAutoReload ? 1 : 0);
        ResetMagazineInteractionSession();
    }
    if (!vrHandsInteractionAvailable)
        return false;

    {
        // A refill nobody reloaded by hand: the stock reload ran on the host.
        const uintptr_t weaponTag = reinterpret_cast<uintptr_t>(activeWeapon);
        int ammoType = -1, reserve = -1;
        if (MagazineInteractionTryReadValue(activeWeapon, kPrimaryAmmoTypeOffset, ammoType) && ammoType >= 0 && ammoType < 32)
            MagazineInteractionTryReadValue(localPlayer, kAmmoArrayOffset + ammoType * static_cast<int>(sizeof(int)), reserve);
        const uint32_t gaps = m_ReloadGateGapCommands.load(std::memory_order_acquire);
        const bool handReloadPending = m_MagazineInteractionReloadTriggered ||
            m_MagazineInteractionState == MagazineInteractionManualState::WaitingForServerMagazine ||
            m_MagazineInteractionState == MagazineInteractionManualState::WaitingForServerShell ||
            m_MagazineInteractionState == MagazineInteractionManualState::WaitingForServerPistolCycle ||
            m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBackendReload ||
            RemoteMagazineRequestPending() || RemoteShellRequestPending() || PistolMagazineRequestPending();
        if (weaponTag == m_NativeRefillWatchWeapon && m_NativeRefillWatchClip >= 0 && activeClip > m_NativeRefillWatchClip &&
            reserve >= 0 && reserve < m_NativeRefillWatchReserve && !handReloadPending &&
            MagazineInteractionWeaponUsesPhysicalReload(activeWeaponId))
        {
            const uint32_t reason = m_ReloadGateGapReason.load(std::memory_order_acquire);
            LogMagazineInteractionEvent(
                "stock reload refilled weaponId=%d clip %d -> %d reserve %d -> %d with no magazine inserted; "
                "%u command(s) left the host reload gate open (last reason 0x%X impulse %u)",
                activeWeaponIdInt, m_NativeRefillWatchClip, activeClip, m_NativeRefillWatchReserve, reserve,
                gaps - m_NativeRefillWatchGaps, reason & 0xFFFFu, reason >> 16);
        }
        m_NativeRefillWatchWeapon = weaponTag;
        m_NativeRefillWatchClip = activeClip;
        m_NativeRefillWatchReserve = reserve;
        if (activeClip > 0)
            m_NativeRefillWatchGaps = gaps;
    }

    const bool activeDualPistols = m_Game && localPlayer &&
        m_Game->IsDualPistolWeapon(reinterpret_cast<C_WeaponCSBase*>(localPlayer->GetActiveWeapon()));
    // Dual pistols reload through UpdateDualPistolReload (physical) or the native button.
    if (!authoritativePistol && m_Game && localPlayer &&
        ((m_DualPistolsNativeReloadFallbackEnabled && (m_LeftHandPistolActive.load(std::memory_order_acquire) || activeDualPistols)) ||
            (activeDualPistols && DualReloadUsesPhysicalPath())))
    {
        m_PhysicalReloadChambers.Forget(reinterpret_cast<uintptr_t>(activeWeapon));
        m_PhysicalReloadObservedEmpty = false;
        if (IsMagazineInteractionManualActive() || m_VrHandsTwoHandedGripActive)
            ResetMagazineInteractionSession();
        CancelMagazineInteractionManual();
        m_MagazineInteractionSuppressLeftInputUntilRelease = false;
        m_BodyAmmoAvailable.store(false, std::memory_order_release);
        return false;
    }
    bool bodyAmmoAvailable = false;
    const bool nativeAmmoFallback = !choreographedNativeReload && l4d2vr_magazine::UseNativeReloadFallback(
        m_MagazineInteractionEnabled, activeWeaponIdInt,
        MagazineInteractionWeaponUsesPhysicalReload(activeWeaponId),
        authoritativeMagazine || authoritativePistol || authoritativeShell);
    if (m_VrHandsDebugLog && MagazineInteractionWeaponUsesPhysicalReload(activeWeaponId))
    {
        static uint32_t lastHandle = 0u;
        static unsigned lastMode = ~0u;
        static uint64_t lastLogAt = 0u;
        const unsigned mode = (authoritativeMagazine ? 1u : 0u) | (authoritativePistol ? 2u : 0u) |
            (authoritativeShell ? 4u : 0u) | (nativeAmmoFallback ? 8u : 0u);
        const uint64_t logAt = GetTickCount64();
        if ((activeWeaponHandle != lastHandle || mode != lastMode) && logAt - lastLogAt >= 1000u)
        {
            lastHandle = activeWeaponHandle; lastMode = mode; lastLogAt = logAt;
            Game::logMsg("[VR][ReloadBackend] weaponId=%d physicalMagazine=%d physicalPistol=%d physicalShell=%d nativeFallback=%d protocol=%u encode=%d",
                activeWeaponIdInt, authoritativeMagazine ? 1 : 0, authoritativePistol ? 1 : 0,
                authoritativeShell ? 1 : 0, nativeAmmoFallback ? 1 : 0,
                m_ServerPhysicalInteractionVersion.load(std::memory_order_acquire), m_EncodeVRUsercmd ? 1 : 0);
        }
    }
    if (nativeAmmoFallback)
    {
        // Native reload owns the counters when this server cannot negotiate
        // physical magazine transactions. Do not synthesize a magazine or
        // retain an empty-chamber latch through a stock reload.
        m_PhysicalReloadChambers.Forget(reinterpret_cast<uintptr_t>(activeWeapon));
        m_PhysicalReloadObservedEmpty = false;
        if (IsMagazineInteractionManualActive()) CancelMagazineInteractionManual();
        m_MagazineInteractionSuppressLeftInputUntilRelease = false;
        m_BodyAmmoAvailable.store(false, std::memory_order_release);
        m_NativeAmmoReloadFallbackActive.store(true, std::memory_order_release);
        m_MagazineInteractionNativeReloadSuppressUntil = {};
        m_MagazineInteractionNativeReloadSuppressWeaponId = 0;
        m_ManualPumpBlockingFire.store(false, std::memory_order_release);
        if (MagazineInteractionWeaponUsesShotgunShells(activeWeaponId))
        {
            std::lock_guard<std::mutex> lock(m_ManualPumpMutex);
            m_ManualPumpCycles.ObserveOwner(false, 0u);
        }
    }
    struct BodyAmmoPublication
    {
        std::atomic<bool>& destination;
        bool& value;
        ~BodyAmmoPublication() { destination.store(value, std::memory_order_release); }
    } bodyAmmoPublication{ m_BodyAmmoAvailable, bodyAmmoAvailable };
    // Glow the gun's magazine while it is empty and nothing is reloading it.
    const bool emptyMagazineHint = m_MagazineEmptyGlowEnabled && activeClip == 0 &&
        MagazineInteractionWeaponUsesDetachableMagazine(activeWeaponId) &&
        !IsMagazineInteractionManualActive();
    m_MagazineEmptyGlowActive.store(emptyMagazineHint, std::memory_order_release);
    {
        // Glow whatever the next reload step needs: the bolt, slide or pump only
        // while the gun cannot fire until it is worked, and the spare at the
        // pouch once the old magazine is out (vr_reload_rules.h).
        l4d2vr_reload_rules::HintInput hint{};
        hint.enabled = m_MagazineEmptyGlowEnabled;
        hint.interactionAvailable = !nativeAmmoFallback && MagazineInteractionWeaponUsesPhysicalReload(activeWeaponId);
        hint.emptyMagazine = emptyMagazineHint;
        const bool sessionActive = IsMagazineInteractionManualActive();
        hint.waitingForBoltGrab = m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBoltGrab;
        hint.waitingForFresh = m_MagazineInteractionState == MagazineInteractionManualState::WaitingForFreshMagazine;
        hint.holdingSpare = m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazine ||
            m_MagazineInteractionState == MagazineInteractionManualState::WaitingForServerShell ||
            m_MagazineInteractionState == MagazineInteractionManualState::WaitingForServerMagazine ||
            m_MagazineInteractionState == MagazineInteractionManualState::HoldingOldMagazine;
        hint.holdingForSlap = m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazineForSlap;
        hint.spareNear = m_ReloadSpareNear.load(std::memory_order_acquire);
        hint.pouchHasSpare = m_PouchSpareAvailable.load(std::memory_order_acquire);
        hint.manualPumpBlocksFire = m_ManualPumpBlockingFire.load(std::memory_order_acquire);
        hint.shellMode = MagazineInteractionWeaponUsesShotgunShells(activeWeaponId);
        // A magazine gun with its magazine out needs the spare first, not the bolt.
        const bool magazineOutForSpare = !hint.shellMode && hint.waitingForFresh;
        hint.chamberEmpty = !magazineOutForSpare &&
            (sessionActive ? m_MagazineInteractionChamberEmpty : m_PhysicalReloadObservedEmpty);
        hint.clip = activeClip;
        if (!hint.waitingForFresh)
            m_ReloadSpareNear.store(false, std::memory_order_release);
        reloadHintMask = l4d2vr_reload_rules::BuildReloadHintMask(hint);
        // 2.0.15: one line per cue change, so a missing glow can be told
        // apart from a cue that was never asked for.
        static uint32_t s_LastReloadHintMask = ~0u;
        static int s_LastReloadHintWeapon = -1;
        if (reloadHintMask != s_LastReloadHintMask || activeWeaponIdInt != s_LastReloadHintWeapon)
        {
            s_LastReloadHintMask = reloadHintMask;
            s_LastReloadHintWeapon = activeWeaponIdInt;
            Game::logMsg("[VR][ReloadCue] mask=0x%X weaponId=%d clip=%d chamberEmpty=%d holdingSpare=%d pumpBlocks=%d waitingForFresh=%d boltGrab=%d",
                reloadHintMask, activeWeaponIdInt, activeClip, hint.chamberEmpty ? 1 : 0, hint.holdingSpare ? 1 : 0,
                hint.manualPumpBlocksFire ? 1 : 0, hint.waitingForFresh ? 1 : 0, hint.waitingForBoltGrab ? 1 : 0);
        }
    }
    const bool supportLeft = MagazineReloadSupportIsLeft();
    const Vector supportPosition = supportLeft ? m_LeftControllerPosAbs : m_RightControllerPosAbs;
    const QAngle supportAngles = supportLeft ? m_LeftControllerAngAbs : m_RightControllerAngAbs;
    const Vector supportForward = supportLeft ? m_LeftControllerForward : m_RightControllerForward;
    const Vector supportRight = supportLeft ? m_LeftControllerRight : m_RightControllerRight;
    const Vector supportUp = supportLeft ? m_LeftControllerUp : m_RightControllerUp;
    const Vector gunPosition = supportLeft ? m_RightControllerPosAbs : m_LeftControllerPosAbs;
    const Vector gunForward = supportLeft ? m_RightControllerForward : m_LeftControllerForward;
    const Vector gunForwardUnforced = supportLeft ? m_RightControllerForwardUnforced : m_LeftControllerForward;
    const Vector gunRight = supportLeft ? m_RightControllerRight : m_LeftControllerRight;
    const Vector gunUp = supportLeft ? m_RightControllerUp : m_LeftControllerUp;
    const auto now = std::chrono::steady_clock::now();
    const bool magazineInteractionPhysicalLeftHand = IsGameplayHandLeftPhysical(MagazineReloadSupportIsLeft());
    if (m_MagazineInteractionSuppressLeftInputUntilRelease && !leftGripDown)
    {
        m_MagazineInteractionSuppressLeftInputUntilRelease = false;
        Game::logMsg("[VR][MagazineInteraction] interaction gesture released after physical reload; normal left-hand input restored");
    }
    if (m_MagazineInteractionSuppressLeftInputUntilRelease &&
        !(m_ManualPumpEnabled && MagazineInteractionWeaponUsesSinglePumpSound(
            static_cast<C_WeaponCSBase::WeaponID>(m_MagazineInteractionCurrentWeaponId.load(std::memory_order_relaxed)))))
        return false;
    auto reloadCommandPending = [&]() -> bool
    {
        if (m_MagazineInteractionReloadCommandPending && !m_MagazineInteractionReloadCommandIssued)
            return true;
        if (m_MagazineInteractionShotgunShellMode &&
            m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBackendReload &&
            m_MagazineInteractionReloadTriggered &&
            m_MagazineInteractionReloadCommandIssued)
        {
            return true;
        }
        return m_MagazineInteractionReloadTriggered &&
            m_MagazineInteractionReloadCommandIssued &&
            m_MagazineInteractionReloadCommandHoldUntil.time_since_epoch().count() != 0 &&
            now < m_MagazineInteractionReloadCommandHoldUntil;
    };

    // Choreographed native backend: queue the stock reload so its server-side
    // timer runs while the player physically swaps the magazine.
    auto startImmediateReloadCommand = [&](const char* reason)
    {
        constexpr float kReloadCommandHoldSeconds = 0.35f;
        m_MagazineInteractionReloadTriggered = true;
        m_MagazineInteractionReloadCommandPending = true;
        m_MagazineInteractionReloadCommandIssued = false;
        m_MagazineInteractionReloadCommandHoldUntil =
            now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::duration<float>(kReloadCommandHoldSeconds));
        Game::logMsg("[VR][MagazineInteraction] native backend reload queued reason=%s shotgun=%d",
            reason ? reason : "unknown", m_MagazineInteractionShotgunShellMode ? 1 : 0);
    };

    auto stopNativeShellReloadPrediction = [&](const char*)
    {
        if (!m_Game)
            return;

        m_Game->ClientCmd_Unrestricted("-reload");
        m_ReloadCmdOwned = false;
        m_MagazineInteractionReloadTriggered = false;
        m_MagazineInteractionReloadCommandPending = false;
        m_MagazineInteractionReloadCommandIssued = false;
        m_MagazineInteractionReloadCommandHoldUntil = {};
        m_Game->ClientCmd_Unrestricted("-attack");
    };

    auto triggerMagazineInteractionHapticForHand = [&](
        bool physicalLeftHand,
        float durationSeconds,
        float frequency,
        float amplitude,
        int priority = 2)
    {
        TriggerPhysicalHandHapticPulse(
            physicalLeftHand,
            durationSeconds,
            frequency,
            amplitude,
            priority);
    };

    auto triggerMagazineInteractionHaptic = [&](float durationSeconds, float frequency, float amplitude, int priority = 2)
    {
        triggerMagazineInteractionHapticForHand(
            magazineInteractionPhysicalLeftHand,
            durationSeconds,
            frequency,
            amplitude,
            priority);
    };

    auto triggerMagazineInteractionWeaponHandHaptic = [&](float durationSeconds, float frequency, float amplitude, int priority = 2)
    {
        triggerMagazineInteractionHapticForHand(
            IsGameplayHandLeftPhysical(!MagazineReloadSupportIsLeft()),
            durationSeconds,
            frequency,
            amplitude,
            priority);
    };

    auto triggerMagazineInteractionBothHandsHaptic = [&](float durationSeconds, float frequency, float amplitude, int priority = 2)
    {
        triggerMagazineInteractionHapticForHand(true, durationSeconds, frequency, amplitude, priority);
        triggerMagazineInteractionHapticForHand(false, durationSeconds, frequency, amplitude, priority);
    };

    // 2.0.14 Pavlov effects (vr_pavlov_feel.h) on the support hand (magazine,
    // handle, foregrip) and on the gun hand, and the game's own sounds.
    const bool pavlovSupportPhysicalLeft = magazineInteractionPhysicalLeftHand;
    const bool pavlovGunPhysicalLeft = IsGameplayHandLeftPhysical(!MagazineReloadSupportIsLeft());
    auto playPavlovSupport = [&](l4d2vr_pavlov_feel::Effect effect)
    {
        PlayPavlovHaptic(pavlovSupportPhysicalLeft, effect);
    };
    auto playPavlovGun = [&](l4d2vr_pavlov_feel::Effect effect)
    {
        PlayPavlovHaptic(pavlovGunPhysicalLeft, effect);
    };
    auto playGameSound = [&](const char* path, float volume)
    {
        if (path && *path)
            TryPlayKillSoundSpec(std::string("game:") + path, volume, nullptr, false);
    };
    // Magazine (or shell) seated: Pavlov's Generic pulse on the magazine hand
    // and the contact double tick on the gun hand.
    auto playMagazineSeatedHaptics = [&]()
    {
        playPavlovSupport(l4d2vr_pavlov_feel::Effect::GenericPulse);
        playPavlovGun(l4d2vr_pavlov_feel::Effect::GenericTick);
    };

    auto leftControllerPosRelativeToWeapon = [&]() -> Vector
    {
        Vector local{};
        const Vector forward = gunForwardUnforced.IsZero()
            ? gunForward : gunForwardUnforced;
        if (!l4d2vr_interaction::LocalHandPosition(supportPosition, gunPosition,
                forward, gunUp, local))
            return Vector(std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f);
        return local;
    };

    // 2.0.9 grab hover (vr_grab_hover.h): one light tick when the free support
    // hand reaches a gun part it can grab, with hysteresis (overMeters: how far
    // outside the part's grab range the hand is). contactActive mirrors the
    // latch; a state change that clears it re-arms the tick.
    auto updateGrabHoverContact = [&](
        bool& contactActive,
        bool touching,
        l4d2vr_grab_hover::Source source,
        float overMeters)
    {
        if (touching)
        {
            m_SupportHandAtGunPart = true;
            m_SupportHandAtGunPartLeft = MagazineReloadSupportIsLeft();
        }
        l4d2vr_grab_hover::Latch& latch =
            m_GrabHoverLatch[magazineInteractionPhysicalLeftHand ? 0 : 1][static_cast<int>(source)];
        if (!contactActive)
            latch.Reset();
        GrabHoverUpdate(magazineInteractionPhysicalLeftHand, source, touching ? 1 : 0,
            std::isfinite(overMeters) ? overMeters : std::numeric_limits<float>::infinity(),
            !m_MagazineInteractionLeftHandHolding);
        contactActive = latch.Key() != 0;
    };
    const float grabHoverUnitsPerMeter = std::max(0.001f, m_VRScale);

    auto updateMagazineInteractionContactHaptic = [&](
        bool& contactActive,
        bool touching,
        float durationSeconds,
        float frequency,
        float amplitude)
    {
        if (touching && !contactActive)
            triggerMagazineInteractionHaptic(durationSeconds, frequency, amplitude, 2);
        contactActive = touching;
    };

    MagazineInteractionBoxSnapshot inputSocketBox{};
    MagazineInteractionBoxSnapshot inputSocketCaptureBox{};
    VrHandMatrix4 inputSocketWorld{};
    VrHandMatrix4 inputSocketCaptureWorld{};
    bool inputSocketValid = false;
    bool isSeparateInput = m_MagazineInteractionSeparateButtonInput;

    auto rebuildInputSocketFromSessionBox = [&]() -> bool
    {
        inputSocketValid = false;
        if (!m_MagazineInteractionSocketValid)
            return false;

        inputSocketBox = m_MagazineInteractionSocketBox;
        inputSocketWorld = m_MagazineInteractionSocketWorld;
        {
            MagazineInteractionBoxSnapshot rebasedBox{};
            VrHandMatrix4 rebasedWorld{};
            if (MagazineInteractionRebaseBoxToCurrentViewmodelModelBasis(
                    this,
                    m_MagazineInteractionSocketBox,
                    rebasedBox,
                    rebasedWorld))
            {
                inputSocketBox = rebasedBox;
                inputSocketWorld = rebasedWorld;
            }
        }

        if (!MagazineInteractionMatrixLooksRenderable(inputSocketWorld))
            return false;

        inputSocketCaptureBox = m_MagazineInteractionSocketCaptureBox;
        if (MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionSocketWorld) &&
            MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionSocketCaptureWorld))
        {
            const VrHandMatrix4 socketToCapture = MagazineInteractionBuildControllerRelation(
                m_MagazineInteractionSocketWorld,
                m_MagazineInteractionSocketCaptureWorld);
            inputSocketCaptureWorld = MagazineInteractionBuildWorldFromControllerRelation(
                inputSocketWorld,
                socketToCapture);
            if (MagazineInteractionMatrixLooksRenderable(inputSocketCaptureWorld))
            {
                inputSocketCaptureBox.origin = MagazineInteractionMatrixOrigin(inputSocketCaptureWorld);
                inputSocketCaptureBox.axisX = MagazineInteractionMatrixAxis(inputSocketCaptureWorld, 0);
                inputSocketCaptureBox.axisY = MagazineInteractionMatrixAxis(inputSocketCaptureWorld, 1);
                inputSocketCaptureBox.axisZ = MagazineInteractionMatrixAxis(inputSocketCaptureWorld, 2);
            }
            else
            {
                inputSocketCaptureBox = inputSocketBox;
                inputSocketCaptureWorld = inputSocketWorld;
            }
        }
        else
        {
            inputSocketCaptureBox = inputSocketBox;
            inputSocketCaptureWorld = inputSocketWorld;
        }

        inputSocketValid = true;
        return true;
    };

    auto setDetachedMagazineWorld = [&](const VrHandMatrix4& world)
    {
        if (!MagazineInteractionMatrixLooksRenderable(world))
        {
            static std::chrono::steady_clock::time_point s_lastBadWorldLog{};
            if (s_lastBadWorldLog.time_since_epoch().count() == 0 ||
                std::chrono::duration<float>(now - s_lastBadWorldLog).count() >= 0.50f)
            {
                s_lastBadWorldLog = now;
                Game::logMsg(
                    "[VR][MagazineInteraction] ignored invalid detached magazine world origin=(%.2f %.2f %.2f)",
                    VrHandMath::Get(world, 0, 3),
                    VrHandMath::Get(world, 1, 3),
                    VrHandMath::Get(world, 2, 3));
            }
            return;
        }
        std::lock_guard<std::mutex> lock(m_MagazineInteractionPoseMutex);
        m_MagazineInteractionDetachedMagazineWorld = world;
    };

    auto buildHeldMagazineWorldFromLeftHand = [&]() -> VrHandMatrix4
    {
        const VrHandMatrix4 controllerWorld = MagazineInteractionBuildViewmodelReprojectedControllerWorld(
            this,
            supportPosition,
            supportForward,
            supportRight,
            supportUp);
        VrHandMatrix4 orientationWorld = MagazineInteractionBuildWorldFromControllerRelation(
            controllerWorld,
            m_MagazineInteractionControllerToMagazine);
        if (!MagazineInteractionMatrixBasisLooksValid(orientationWorld))
            orientationWorld = MagazineInteractionBuildFreshHandMagazineWorld(this);

        const Vector desiredCenter =
            MagazineInteractionMatrixOrigin(controllerWorld) +
            MagazineInteractionMatrixLocalVectorToWorld(
                controllerWorld,
                m_MagazineInteractionHeldMagazineCenterOffsetLocal);
        return MagazineInteractionBuildWorldAtBoxCenter(
            orientationWorld,
            m_MagazineInteractionSocketBox,
            desiredCenter);
    };

    auto buildFreshHeldMagazineWorldFromLeftHand = [&]() -> VrHandMatrix4
    {
        const VrHandMatrix4 controllerWorld = MagazineInteractionBuildViewmodelReprojectedControllerWorld(
            this,
            supportPosition,
            supportForward,
            supportRight,
            supportUp);
        const l4d2vr_ammo_grip::Pose pose{m_MagazineInteractionControllerToMagazine,
            m_MagazineInteractionHeldMagazineCenterOffsetLocal};
        VrHandMatrix4 world{};
        l4d2vr_ammo_grip::Follow(controllerWorld, pose,
            MagazineInteractionBoxCenterLocal(m_MagazineInteractionSocketBox), world);
        return world;
    };

    auto snapFreshMagazineCenterOffsetToLeftHandAnchor =
        [&](const VrHandMatrix4& controllerWorld,
            bool& outUsedWristAnchor,
            Vector& outTargetHandAnchorWorld,
            Vector& outFreshHandAnchorLocal,
            Vector& outFreshCenterLocal) -> bool
    {
        outFreshCenterLocal = MagazineInteractionBoxCenterLocal(m_MagazineInteractionSocketBox);
        outFreshHandAnchorLocal =
            MagazineInteractionFreshMagazineHandAnchorLocal(this, m_MagazineInteractionSocketBox);
        if (!MagazineInteractionResolveFreshMagazineHandAnchorWorld(
            this,
            controllerWorld,
            outTargetHandAnchorWorld,
            outUsedWristAnchor))
        {
            return false;
        }

        // Hold the spare as it sits in the gun relative to the gun hand (the
        // well, or for a shell the shell in the port, rebased to the live
        // viewmodel), leaned like Pavlov's magazines; the configured rotation
        // turns it further in the hand. Without a usable well pose the
        // configured rotation alone sets it, as before.
        rebuildInputSocketFromSessionBox();
        const VrHandMatrix4& well = inputSocketValid
            ? (m_MagazineInteractionShotgunShellMode ? inputSocketWorld : inputSocketCaptureWorld)
            : (!m_MagazineInteractionShotgunShellMode &&
                MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionSocketCaptureWorld))
            ? m_MagazineInteractionSocketCaptureWorld : m_MagazineInteractionSocketWorld;
        const VrHandMatrix4 gunController = MagazineInteractionBuildControllerWorldFromAxes(
            gunPosition, gunForward, gunRight, gunUp);
        VrHandMatrix4 hold{}, gunRotation{}, wellRotation{};
        // 2.0.12 (review s12 5a): a shell sits in the pinch along the hand's
        // forward (crimp out past the fingertips, brass toward the palm),
        // the same in either hand and whatever the gun is doing.
        const bool pinchHold = m_MagazineInteractionShotgunShellMode &&
            l4d2vr_ammo_grip::ShellPinchHold(m_MagazineInteractionMagazineInsertionAxisLocal,
                kShellPinchPitchDownDeg, hold);
        const bool natural = !pinchHold && m_MagazineInteractionSocketValid && MagazineInteractionMatrixLooksRenderable(well) &&
            l4d2vr_ammo_grip::NaturalHold(gunController, well,
                l4d2vr_reload_tuning::MagazineHoldTiltDeg(activeWeaponIdInt),
                m_MagazineInteractionMagazineHandRotationOffsetDeg, hold);
        if (!natural && !pinchHold)
            hold = l4d2vr_ammo_grip::Calibration(m_MagazineInteractionMagazineHandRotationOffsetDeg);
        m_MagazineInteractionHoldWellInGunHandValid = natural &&
            l4d2vr_ammo_grip::RotationOf(gunController, gunRotation) && l4d2vr_ammo_grip::RotationOf(well, wellRotation);
        if (m_MagazineInteractionHoldWellInGunHandValid)
            m_MagazineInteractionHoldWellInGunHand = l4d2vr_ammo_grip::Relative(gunRotation, wellRotation);
        {
            const Vector euler = l4d2vr_ammo_grip::CalibrationDegrees(hold);
            Game::logMsg("[VR][MagazineInteraction][Event] spare held %s: weaponId=%d tilt=%.0f hand rotation=(%.1f %.1f %.1f)",
                pinchHold ? "pinched (thumb and index)" : natural ? "as in the gun" : "by the configured rotation", activeWeaponIdInt,
                l4d2vr_reload_tuning::MagazineHoldTiltDeg(activeWeaponIdInt), euler.x, euler.y, euler.z);
        }
        l4d2vr_ammo_grip::Pose pose{};
        if (!l4d2vr_ammo_grip::Capture(controllerWorld, hold,
            outTargetHandAnchorWorld, outFreshCenterLocal, outFreshHandAnchorLocal, pose)) return false;
        m_MagazineInteractionControllerToMagazine = pose.orientationLocal;
        m_MagazineInteractionHeldMagazineCenterOffsetLocal = pose.centerOffsetLocal;
        return true;
    };

    auto updateDetachedMagazineFromLeftHand = [&]()
    {
        setDetachedMagazineWorld(buildHeldMagazineWorldFromLeftHand());
    };

    auto updateFreshDetachedMagazineFromLeftHand = [&]()
    {
        setDetachedMagazineWorld(buildFreshHeldMagazineWorldFromLeftHand());
    };

    auto applyShotgunStableSocketCapture = [&]() -> bool
    {
        if (!m_MagazineInteractionShotgunStableCaptureValid)
            return false;

        VrHandMatrix4 modelWorld{};
        if (!MagazineInteractionBuildModelBasisWorld(m_MagazineInteractionSocketBox, modelWorld))
            return false;

        const VrHandMatrix4 captureWorld = MagazineInteractionBuildWorldFromControllerRelation(
            modelWorld,
            m_MagazineInteractionShotgunStableCaptureModelLocal);
        if (!MagazineInteractionMatrixLooksRenderable(captureWorld))
            return false;

        MagazineInteractionBoxSnapshot captureBox = m_MagazineInteractionShotgunStableCaptureBox;
        captureBox.origin = MagazineInteractionMatrixOrigin(captureWorld);
        captureBox.axisX = MagazineInteractionMatrixAxis(captureWorld, 0);
        captureBox.axisY = MagazineInteractionMatrixAxis(captureWorld, 1);
        captureBox.axisZ = MagazineInteractionMatrixAxis(captureWorld, 2);
        captureBox.entityIndex = m_MagazineInteractionSocketBox.entityIndex;
        captureBox.boneIndex = m_MagazineInteractionSocketBox.boneIndex;
        captureBox.modelName = m_MagazineInteractionSocketBox.modelName;
        captureBox.frameSeq = m_MagazineInteractionSocketBox.frameSeq;
        captureBox.publishSeq = m_MagazineInteractionSocketBox.publishSeq;
        captureBox.publishedAt = now;
        captureBox.modelBasisValid = m_MagazineInteractionSocketBox.modelBasisValid;
        captureBox.modelOrigin = m_MagazineInteractionSocketBox.modelOrigin;
        captureBox.modelAxisX = m_MagazineInteractionSocketBox.modelAxisX;
        captureBox.modelAxisY = m_MagazineInteractionSocketBox.modelAxisY;
        captureBox.modelAxisZ = m_MagazineInteractionSocketBox.modelAxisZ;
        m_MagazineInteractionSocketCaptureBox = captureBox;
        m_MagazineInteractionSocketCaptureWorld = captureWorld;
        return true;
    };

    auto captureShotgunStableSocketCapture = [&](const char*) -> bool
    {
        if (!m_MagazineInteractionShotgunShellMode ||
            !MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionSocketCaptureWorld))
        {
            return false;
        }

        VrHandMatrix4 modelWorld{};
        if (!MagazineInteractionBuildModelBasisWorld(m_MagazineInteractionSocketBox, modelWorld))
            return false;

        const VrHandMatrix4 stableLocal = MagazineInteractionBuildControllerRelation(
            modelWorld,
            m_MagazineInteractionSocketCaptureWorld);
        if (!MagazineInteractionMatrixBasisLooksValid(stableLocal))
            return false;

        m_MagazineInteractionShotgunStableCaptureModelLocal = stableLocal;
        m_MagazineInteractionShotgunStableCaptureBox = m_MagazineInteractionSocketCaptureBox;
        m_MagazineInteractionShotgunStableCaptureValid = true;
        return true;
    };

    auto rebuildSocketCaptureFromSocket = [&]()
    {
        if (m_MagazineInteractionShotgunShellMode &&
            (m_MagazineInteractionShotgunShellsLoadedThisSession > 0 ||
                (m_MagazineInteractionSuppressEmptyClipAutoReload &&
                    m_MagazineInteractionChamberEmpty)) &&
            applyShotgunStableSocketCapture())
        {
            return;
        }

        MagazineInteractionBoxSnapshot captureBox{};
        VrHandMatrix4 captureWorld{};
        if (MagazineInteractionBuildSocketCaptureBox(
            this,
            m_MagazineInteractionSocketBox,
            captureBox,
            captureWorld))
        {
            m_MagazineInteractionSocketCaptureBox = captureBox;
            m_MagazineInteractionSocketCaptureWorld = captureWorld;
            return;
        }

        m_MagazineInteractionSocketCaptureBox = m_MagazineInteractionSocketBox;
        m_MagazineInteractionSocketCaptureWorld = m_MagazineInteractionSocketWorld;
    };

    auto refreshSocketFromPublishedViewmodelBox = [&]()
    {
        if (!m_MagazineInteractionSocketValid)
            return;

        MagazineInteractionBoxSnapshot box{};
        if (!GetMagazineInteractionBox(box))
            return;

        const float ageSeconds = std::chrono::duration<float>(now - box.publishedAt).count();
        if (ageSeconds > std::max(0.02f, m_MagazineInteractionStaleSeconds))
            return;
        if (m_MagazineInteractionViewmodelEntityIndex >= 0 &&
            box.entityIndex != m_MagazineInteractionViewmodelEntityIndex)
        {
            return;
        }
        if (m_MagazineInteractionMagazineBoneIndex >= 0 &&
            box.boneIndex != m_MagazineInteractionMagazineBoneIndex)
        {
            return;
        }
        if (!m_MagazineInteractionMagazineModelName.empty() &&
            !box.modelName.empty() &&
            box.modelName != m_MagazineInteractionMagazineModelName)
        {
            return;
        }

        const VrHandMatrix4 boxWorld = MagazineInteractionBuildBoxWorld(box);
        if (!MagazineInteractionMatrixLooksRenderable(boxWorld))
            return;

        m_MagazineInteractionSocketBox = box;
        m_MagazineInteractionSocketWorld = boxWorld;
        rebuildSocketCaptureFromSocket();
    };

    auto setBoltPullDistance = [&](float pullDistance)
    {
        const float maxPull = std::max(
            0.0f,
            std::max(m_MagazineInteractionBoltMaxPullDistance,
                MagazineInteractionResolveBoltPullDistanceMeters(this) * m_VRScale));
        m_MagazineInteractionBoltPullDistance = std::clamp(pullDistance, 0.0f, maxPull);
        if (!m_MagazineInteractionBoltRestValid ||
            !MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionBoltRestWorld))
        {
            m_MagazineInteractionBoltWorld = {};
            return;
        }

        Vector axis = VrHandMath::Normalize(m_MagazineInteractionBoltPullAxisWorld);
        if (axis.Length() <= 0.0001f)
            axis = MagazineInteractionBuildBoltPullAxisWorld(this, m_MagazineInteractionBoltRestBox, m_MagazineInteractionBoltRestWorld);
        axis = MagazineInteractionAlignBoltVisualAxisToInputAxis(
            this,
            axis,
            m_MagazineInteractionBoltInputAxisWorld);
        m_MagazineInteractionBoltPullAxisWorld = axis;

        const Vector restOrigin = MagazineInteractionMatrixOrigin(m_MagazineInteractionBoltRestWorld);
        // Hand travel maps onto the slide's own travel (Pavlov style): a long
        // pull never drags the slide off the gun.
        float visualPull = m_MagazineInteractionBoltPullDistance;
        {
            l4d2vr_reload_tuning::Tuning tuning{};
            if (maxPull > 0.001f && MagazineInteractionPavlovTuning(this, tuning))
            {
                const float visualTravel = tuning.visualTravelMeters * m_VRScale;
                if (visualTravel > 0.0f && visualTravel < maxPull)
                    visualPull *= visualTravel / maxPull;
            }
        }
        m_MagazineInteractionBoltWorld = MagazineInteractionMatrixWithOrigin(
            m_MagazineInteractionBoltRestWorld,
            restOrigin + axis * visualPull);
    };

    auto getFreshBoltBoxForActiveViewmodel = [&](MagazineInteractionBoxSnapshot& box) -> bool
    {
        if (!GetMagazineInteractionBoltBox(box))
            return false;

        const float ageSeconds = std::chrono::duration<float>(now - box.publishedAt).count();
        if (ageSeconds > std::max(0.02f, m_MagazineInteractionStaleSeconds))
            return false;
        if (m_MagazineInteractionViewmodelEntityIndex >= 0 &&
            box.entityIndex != m_MagazineInteractionViewmodelEntityIndex)
        {
            return false;
        }
        if (!m_MagazineInteractionMagazineModelName.empty() &&
            !box.modelName.empty() &&
            box.modelName != m_MagazineInteractionMagazineModelName)
        {
            return false;
        }
        {
            MagazineInteractionBoxSnapshot rebasedBox{};
            VrHandMatrix4 rebasedWorld{};
            if (MagazineInteractionRebaseBoxToCurrentViewmodelModelBasis(
                    this,
                    box,
                    rebasedBox,
                    rebasedWorld))
            {
                box = rebasedBox;
            }
        }
        return MagazineInteractionMatrixLooksRenderable(MagazineInteractionBuildBoxWorld(box));
    };

    auto refreshBoltFromPublishedViewmodelBox = [&]()
    {
        if (!m_MagazineInteractionBoltRestValid)
            return;

        MagazineInteractionBoxSnapshot box{};
        const bool manualPump = m_ManualPumpEnabled &&
            MagazineInteractionWeaponUsesSinglePumpSound(activeWeaponId) &&
            m_ManualPumpClosedBoltValid && m_ManualPumpClosedBoltWeapon == reinterpret_cast<uintptr_t>(activeWeapon);
        if (manualPump)
        {
            VrHandMatrix4 rebasedWorld{};
            if (!MagazineInteractionRebaseBoxToCurrentViewmodelModelBasis(this, m_ManualPumpClosedBoltBox, box, rebasedWorld)) return;
        }
        else if (!getFreshBoltBoxForActiveViewmodel(box)) return;

        const VrHandMatrix4 boxWorld = MagazineInteractionBuildBoxWorld(box);
        if (!MagazineInteractionMatrixLooksRenderable(boxWorld))
            return;

        m_MagazineInteractionBoltRestBox = box;
        m_MagazineInteractionBoltRestWorld = boxWorld;
        m_MagazineInteractionBoltPullAxisWorld =
            MagazineInteractionBuildBoltPullAxisWorld(this, m_MagazineInteractionBoltRestBox, m_MagazineInteractionBoltRestWorld);
        m_MagazineInteractionBoltInputAxisWorld =
            MagazineInteractionBuildBoltInputAxisWorld(this, m_MagazineInteractionBoltPullAxisWorld);
        setBoltPullDistance(m_MagazineInteractionBoltPullDistance);
    };

    auto beginBoltStage = [&](C_WeaponCSBase::WeaponID weaponId, const char* reason, bool backendReloadStillPending = false) -> bool
    {
        // Whether a bolt cycle is required depends on the chamber state at the
        // start of this physical reload, not on the option that suppresses the
        // game's empty-clip auto reload. A tactical magazine change keeps the
        // chambered round and must not leave the viewmodel frozen waiting for a
        // bolt grab when that suppression option is disabled.
        if (!m_MagazineInteractionChamberEmpty)
            return false;

        if (!MagazineInteractionWeaponRequiresManualBolt(weaponId))
            return false;

        MagazineInteractionBoxSnapshot boltBox{};
        bool haveBoltBox = false;
        if (m_ManualPumpEnabled && MagazineInteractionWeaponUsesSinglePumpSound(weaponId) &&
            m_ManualPumpClosedBoltValid && m_ManualPumpClosedBoltWeapon == reinterpret_cast<uintptr_t>(activeWeapon))
        {
            VrHandMatrix4 currentWorld{};
            haveBoltBox = MagazineInteractionRebaseBoxToCurrentViewmodelModelBasis(this,
                m_ManualPumpClosedBoltBox, boltBox, currentWorld);
        }
        if (!haveBoltBox)
            haveBoltBox = getFreshBoltBoxForActiveViewmodel(boltBox);
        if (!haveBoltBox)
        {
            LogMagazineInteractionEvent("cannot start bolt stage: no fresh bolt/slide box weaponId=%d reason=%s",
                static_cast<int>(weaponId), reason ? reason : "unknown");
            Game::logMsg(
                "[VR][MagazineInteraction] cannot start bolt stage: no fresh bolt/slide box weaponId=%d model=%s reason=%s",
                static_cast<int>(weaponId),
                m_MagazineInteractionMagazineModelName.c_str(),
                reason ? reason : "unknown");
            return false;
        }

        const float requiredPull = std::max(0.0f, MagazineInteractionResolveBoltPullDistanceMeters(this)) * m_VRScale;
        if (!std::isfinite(requiredPull) || requiredPull <= l4d2vr_magazine::kMinimumBoltPullSourceUnits)
        {
            Game::logMsg(
                "[VR][MagazineInteraction] cannot start bolt stage: invalid scaled pull distance weaponId=%d reason=%s",
                static_cast<int>(weaponId),
                reason ? reason : "unknown");
            return false;
        }

        m_MagazineInteractionState = MagazineInteractionManualState::WaitingForBoltGrab;
        m_MagazineInteractionLeftHandHolding = false;
        m_MagazineInteractionBoltRestBox = boltBox;
        m_MagazineInteractionBoltRestValid = true;
        m_MagazineInteractionBoltRestWorld = MagazineInteractionBuildBoxWorld(boltBox);
        m_MagazineInteractionBoltPullAxisWorld =
            MagazineInteractionBuildBoltPullAxisWorld(this, m_MagazineInteractionBoltRestBox, m_MagazineInteractionBoltRestWorld);
        m_MagazineInteractionBoltInputAxisWorld =
            MagazineInteractionBuildBoltInputAxisWorld(this, m_MagazineInteractionBoltPullAxisWorld);
        m_MagazineInteractionBoltGrabStartLeftControllerPosAbs = {};
        m_MagazineInteractionBoltGrabStartPullDistance = 0.0f;
        m_MagazineInteractionBoltPullDistance = 0.0f;
        m_MagazineInteractionBoltMaxPullDistance = requiredPull;
        m_MagazineInteractionBoltGrabRequiresGripRelease =
            leftGripDown && !m_MagazineInteractionShotgunShellMode;
        m_MagazineInteractionBoltReachedRear = false;
        m_MagazineInteractionBoltPullAxisSignLocked = false;
        m_MagazineInteractionBoltContactActive = false;
        m_MagazineInteractionBoltStageBeforeBackendReloadComplete = backendReloadStillPending;
        m_MagazineInteractionBoltCompletedBeforeBackendReload = false;
        m_MagazineInteractionBoltStageStarted = now;
        m_MagazineInteractionBoltGrabbedAt = {};
        setBoltPullDistance(0.0f);
        // Pavlov bLockBolt: a gun that ran dry waits with its slide or bolt
        // locked open. Taking it and letting go chambers the round (a full
        // rack still works); the handle is drawn back while it waits.
        // 2.0.14 Pavlov bBoltLockManual: an HK handle racked and locked with
        // the magazine out waits the same way.
        const bool hkLocked = m_HkBoltLockedOpen && !m_HkRackBeforeMagazine &&
            m_HkBoltLockedWeapon == reinterpret_cast<uintptr_t>(activeWeapon) &&
            l4d2vr_reload_tuning::LocksOpenOnManualRack(static_cast<int>(weaponId));
        m_MagazineInteractionBoltLockedOpen = false;
        if (!m_MagazineInteractionShotgunShellMode && m_ReloadPavlovTuning &&
            (l4d2vr_reload_tuning::LocksOpenWhenEmpty(static_cast<int>(weaponId)) || hkLocked))
        {
            setBoltPullDistance(requiredPull);
            m_MagazineInteractionBoltReachedRear = true;
            m_MagazineInteractionBoltLockedOpen = true;
            LogMagazineInteractionEvent("slide/bolt locked open on the empty gun weaponId=%d%s: take it and let go, or press the magazine release",
                static_cast<int>(weaponId), hkLocked ? " (HK lock)" : "");
        }
        m_HkBoltLockedOpen = false;
        m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
        LogMagazineInteractionEvent("bolt stage armed weaponId=%d pull=%.3f m return=%.3f m backendPending=%d reason=%s",
            static_cast<int>(weaponId), requiredPull / std::max(0.001f, m_VRScale),
            MagazineInteractionResolveBoltReturnDistanceMeters(this), backendReloadStillPending ? 1 : 0,
            reason ? reason : "unknown");
        const Vector boltBoxOffsetMeters =
            (m_VRScale > 0.001f)
            ? ((boltBox.mins + boltBox.maxs) * (0.5f / m_VRScale))
            : Vector(0.0f, 0.0f, 0.0f);
        const Vector boltBoxHalfExtentsMeters =
            (m_VRScale > 0.001f)
            ? ((boltBox.maxs - boltBox.mins) * (0.5f / m_VRScale))
            : Vector(0.0f, 0.0f, 0.0f);
        Game::logMsg(
            "[VR][MagazineInteraction] %s; bolt stage armed weaponId=%d ent=%d bone=%d pull=%.2f return=%.2f visualAxis=(%.2f %.2f %.2f) inputAxis=(%.2f %.2f %.2f) boxOffsetMeters=(%.3f %.3f %.3f) boxHalfExtentsMeters=(%.3f %.3f %.3f) model=%s reason=%s",
            backendReloadStillPending ? "backend reload still pending" : "backend reload complete",
            static_cast<int>(weaponId),
            boltBox.entityIndex,
            boltBox.boneIndex,
            requiredPull,
            std::max(0.0f, MagazineInteractionResolveBoltReturnDistanceMeters(this)) * m_VRScale,
            m_MagazineInteractionBoltPullAxisWorld.x,
            m_MagazineInteractionBoltPullAxisWorld.y,
            m_MagazineInteractionBoltPullAxisWorld.z,
            m_MagazineInteractionBoltInputAxisWorld.x,
            m_MagazineInteractionBoltInputAxisWorld.y,
            m_MagazineInteractionBoltInputAxisWorld.z,
            boltBoxOffsetMeters.x,
            boltBoxOffsetMeters.y,
            boltBoxOffsetMeters.z,
            boltBoxHalfExtentsMeters.x,
            boltBoxHalfExtentsMeters.y,
            boltBoxHalfExtentsMeters.z,
            boltBox.modelName.c_str(),
            reason ? reason : "unknown");
        if (m_MagazineInteractionBoltGrabRequiresGripRelease)
            Game::logMsg("[VR][MagazineInteraction] bolt stage armed while interaction gesture is still held; bolt grab requires release first");
        else if (leftGripDown && m_MagazineInteractionShotgunShellMode)
            Game::logMsg("[VR][MagazineInteraction] shotgun bolt stage armed while interaction gesture is still held; allowing continuous grip transition");
        return true;
    };

    auto beginBoltHoldFromCurrentLeftHand = [&](float grabDistance, float grabRange)
    {
        const Vector handLocal = leftControllerPosRelativeToWeapon();
        if (!l4d2vr_interaction::Finite(handLocal))
            return;
        m_MagazineInteractionState = MagazineInteractionManualState::HoldingBolt;
        m_MagazineInteractionLeftHandHolding = true;
        m_MagazineInteractionBoltGrabStartLeftControllerPosAbs = handLocal;
        m_MagazineInteractionBoltGrabStartPullDistance = m_MagazineInteractionBoltPullDistance;
        m_MagazineInteractionBoltGrabbedAt = now;
        {
            // 2.0.14 Pavlov handle: the first travel tick on the grab; a slide
            // locked open is taken at its cock point (no open/lock sound).
            const float grabInput = l4d2vr_reload_tuning::HandleInput(activeWeaponIdInt,
                m_MagazineInteractionBoltPullDistance / std::max(0.001f, m_VRScale));
            m_HandleTravelTicker.Grab(grabInput);
            m_HandleSoundTracker.Grab(grabInput, l4d2vr_reload_tuning::HandleInput(activeWeaponIdInt,
                m_MagazineInteractionBoltMaxPullDistance / std::max(0.001f, m_VRScale)));
            // Bolt-action rifles: the bolt lifts (AWP_BoltHaptic).
            if (l4d2vr_reload_tuning::IsBoltAction(activeWeaponIdInt))
                playPavlovSupport(l4d2vr_pavlov_feel::Effect::BoltTick);
        }
        // A pump is taken where it was left, with its cock latch.
        if (MagazineInteractionManualPumpWeapon(this))
            m_ManualPumpStroke.Grab(m_MagazineInteractionBoltPullDistance, m_MagazineInteractionBoltReachedRear, handLocal.x);
        else
            m_ManualPumpStroke.Reset();
        m_MagazineInteractionBoltPullAxisSignLocked = false;
        m_MagazineInteractionBoltInputAxisWorld =
            MagazineInteractionBuildBoltInputAxisWorld(this, m_MagazineInteractionBoltPullAxisWorld);
        m_MagazineInteractionBoltPullAxisWorld =
            MagazineInteractionAlignBoltVisualAxisToInputAxis(
                this,
                m_MagazineInteractionBoltPullAxisWorld,
                m_MagazineInteractionBoltInputAxisWorld);
        m_MagazineInteractionLeftHandPoseActive.store(1, std::memory_order_relaxed);
        LogMagazineInteractionEvent("bolt grabbed distance=%.3f m range=%.3f m pull needed=%.3f m",
            grabDistance / std::max(0.001f, m_VRScale), grabRange / std::max(0.001f, m_VRScale),
            m_MagazineInteractionBoltMaxPullDistance / std::max(0.001f, m_VRScale));
        Game::logMsg(
            "[VR][MagazineInteraction] bolt grabbed distance=%.2f range=%.2f pull=%.2f visualAxis=(%.2f %.2f %.2f) inputAxis=(%.2f %.2f %.2f) model=%s",
            grabDistance,
            grabRange,
            m_MagazineInteractionBoltMaxPullDistance,
            m_MagazineInteractionBoltPullAxisWorld.x,
            m_MagazineInteractionBoltPullAxisWorld.y,
            m_MagazineInteractionBoltPullAxisWorld.z,
            m_MagazineInteractionBoltInputAxisWorld.x,
            m_MagazineInteractionBoltInputAxisWorld.y,
            m_MagazineInteractionBoltInputAxisWorld.z,
            m_MagazineInteractionBoltRestBox.modelName.c_str());
    };

    auto completeBoltStage = [&](const char* reason, bool suppressLeftInputUntilRelease, bool pistolCycleConfirmed = false)
    {
        LogMagazineInteractionEvent("bolt stroke complete weaponId=%d clip=%d reason=%s",
            activeWeaponIdInt, activeClip, reason ? reason : "unknown");
        if (authoritativePistol && !pistolCycleConfirmed)
        {
            if (BeginPistolMagazineRequest(m_CurrentPredictedHitFeedbackCmdNumber,
                pistolHand, l4d2vr_pistol::MagazineAction::Cycle))
            {
                m_MagazineInteractionState = MagazineInteractionManualState::WaitingForServerPistolCycle;
                m_PistolMagazineCycleSuppressInput = suppressLeftInputUntilRelease;
                m_MagazineInteractionLeftHandHolding = false;
                m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
                setBoltPullDistance(0.0f);
            }
            return;
        }
        const bool manualPump = m_ManualPumpEnabled &&
            MagazineInteractionWeaponUsesSinglePumpSound(static_cast<C_WeaponCSBase::WeaponID>(m_MagazineInteractionWeaponId));
        if (manualPump)
        {
            bool chamberReady = false;
            {
                std::lock_guard<std::mutex> lock(m_ManualPumpMutex);
                chamberReady = m_ManualPumpCycles.Complete(reinterpret_cast<uintptr_t>(m_MagazineInteractionWeapon), activeWeaponHandle);
            }
            if (!chamberReady)
            {
                setBoltPullDistance(0.0f);
                m_MagazineInteractionBoltReachedRear = false;
                m_MagazineInteractionState = MagazineInteractionManualState::WaitingForFreshMagazine;
                m_MagazineInteractionChamberEmpty = true;
                m_MagazineInteractionOneInChamber = false;
                m_MagazineInteractionLeftHandHolding = false;
                m_MagazineInteractionBoltContactActive = false;
                m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
                MagazineInteractionPlayBoltSound(this, true);
                playPavlovSupport(l4d2vr_pavlov_feel::Effect::PumpReleased);
                Game::logMsg("[VR][ManualPump] empty stroke completed; load shells before chambering weaponId=%d clip=%d",
                    activeWeaponIdInt, activeClip);
                return;
            }
            m_ManualPumpBlockingFire.store(false, std::memory_order_release);
            suppressLeftInputUntilRelease = false;
            m_MagazineInteractionSuppressLeftInputUntilRelease = false;
        }
        m_PhysicalReloadChambers.Complete(reinterpret_cast<uintptr_t>(m_MagazineInteractionWeapon));
        m_PhysicalReloadObservedEmpty = false;
        m_MagazineInteractionChamberEmpty = false;
        m_MagazineInteractionBoltLockedOpen = false;
        m_HkBoltLockedOpen = false;
        m_HandleTravelTicker.Release();
        m_HandleSoundTracker.Ungrab();
        setBoltPullDistance(0.0f);
        MagazineInteractionPlayBoltSound(this, true);
        triggerMagazineInteractionWeaponHandHaptic(0.030f, 95.0f, 0.45f, 2);
        // 2.0.14 Pavlov: the pump slams home (ShotgunPumpReleased), a bolt
        // goes forward and down (AWP_BoltHaptic).
        if (manualPump)
            playPavlovSupport(l4d2vr_pavlov_feel::Effect::PumpReleased);
        else if (l4d2vr_reload_tuning::IsBoltAction(m_MagazineInteractionWeaponId))
            playPavlovSupport(l4d2vr_pavlov_feel::Effect::BoltTick);
        if (m_MagazineInteractionBoltStageBeforeBackendReloadComplete)
        {
            m_MagazineInteractionState = MagazineInteractionManualState::WaitingForBackendReload;
            m_MagazineInteractionLeftHandHolding = false;
            m_MagazineInteractionBoltRestValid = false;
            m_MagazineInteractionBoltRestWorld = {};
            m_MagazineInteractionBoltWorld = {};
            m_MagazineInteractionBoltInputAxisWorld = {};
            m_MagazineInteractionBoltGrabStartLeftControllerPosAbs = {};
            m_MagazineInteractionBoltGrabStartPullDistance = 0.0f;
            m_MagazineInteractionBoltPullDistance = 0.0f;
            m_MagazineInteractionBoltMaxPullDistance = 0.0f;
            m_MagazineInteractionBoltGrabRequiresGripRelease = false;
            m_MagazineInteractionBoltReachedRear = false;
            m_MagazineInteractionBoltPullAxisSignLocked = false;
            m_MagazineInteractionBoltStageBeforeBackendReloadComplete = false;
            m_MagazineInteractionBoltCompletedBeforeBackendReload = true;
            m_MagazineInteractionBoltStageStarted = {};
            m_MagazineInteractionBoltGrabbedAt = {};
            m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
            Game::logMsg(
                "[VR][MagazineInteraction] bolt returned to battery before backend reload completed; fire remains blocked reason=%s",
                reason ? reason : "unknown");
            return;
        }
        Game::logMsg(
            "[VR][MagazineInteraction] bolt returned to battery; physical reload complete reason=%s",
            reason ? reason : "unknown");
        const auto sessionWeaponId =
            static_cast<C_WeaponCSBase::WeaponID>(m_MagazineInteractionWeaponId);
        const bool shouldSuppressDetachedNativeReload =
            !m_MagazineInteractionShotgunShellMode &&
            m_MagazineInteractionQuickReloadMode &&
            (MagazineInteractionWeaponUsesDetachableMagazine(sessionWeaponId) ||
                m_MagazineInteractionWeaponId != 0);
        if (shouldSuppressDetachedNativeReload)
        {
            const auto until = now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::duration<float>(m_MagazineInteractionQuickReloadMode ? 1.15f : 0.85f));
            if (m_MagazineInteractionNativeReloadSuppressUntil.time_since_epoch().count() == 0 ||
                until > m_MagazineInteractionNativeReloadSuppressUntil)
            {
                m_MagazineInteractionNativeReloadSuppressUntil = until;
            }
            m_MagazineInteractionNativeReloadSuppressWeaponId =
                m_MagazineInteractionWeaponId != 0
                    ? m_MagazineInteractionWeaponId
                    : 0;
            if (authoritativePistol) MagazineInteractionClearPistolReloadFlags(m_MagazineInteractionWeapon);
            else MagazineInteractionClearDetachableClientReloadState(m_MagazineInteractionWeapon);
            if (m_Game)
            {
                m_Game->ClientCmd_Unrestricted("-reload");
                m_Game->ClientCmd_Unrestricted("-attack");
            }
            m_ReloadCmdOwned = false;
        }
        CancelMagazineInteractionManual();
        if (suppressLeftInputUntilRelease)
        {
            m_MagazineInteractionSuppressLeftInputUntilRelease = true;
            Game::logMsg("[VR][MagazineInteraction] bolt completed while interaction gesture is still held; suppressing normal reload until release");
        }
    };

    auto detachedMagazineFitsSocket = [&]() -> bool
    {
        if (!m_MagazineInteractionSocketValid)
            return false;

        const bool useInputSocket = inputSocketValid;
        VrHandMatrix4 socketWorld = m_MagazineInteractionSocketWorld;
        if (useInputSocket)
        {
            socketWorld = MagazineInteractionMatrixLooksRenderable(inputSocketCaptureWorld)
                ? inputSocketCaptureWorld
                : inputSocketWorld;
        }
        else if (MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionSocketCaptureWorld))
        {
            socketWorld = m_MagazineInteractionSocketCaptureWorld;
        }
        const VrHandMatrix4 detachedWorld = m_MagazineInteractionDetachedMagazineWorld;
        if (!MagazineInteractionMatrixLooksRenderable(socketWorld) ||
            !MagazineInteractionMatrixLooksRenderable(detachedWorld))
        {
            return false;
        }

        const MagazineInteractionBoxSnapshot& socketCaptureBox = useInputSocket
            ? (MagazineInteractionMatrixLooksRenderable(inputSocketCaptureWorld)
                ? inputSocketCaptureBox
                : inputSocketBox)
            : (MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionSocketCaptureWorld)
                ? m_MagazineInteractionSocketCaptureBox
                : m_MagazineInteractionSocketBox);
        // The well or port this check used, for the self-test and diagnostics.
        m_MagazineInteractionFitSocketWorld = socketWorld;
        m_MagazineInteractionFitSocketBox = socketCaptureBox;
        m_MagazineInteractionFitValid = true;
        if (m_MagazineInteractionShotgunShellMode)
        {
            // A loose cylindrical shell is loaded by contact with the port.
            // Its roll is not constrained like a rectangular detachable magazine.
            const Vector shellCenter = MagazineInteractionMatrixPointWorld(detachedWorld,
                MagazineInteractionBoxCenterLocal(m_MagazineInteractionSocketBox));
            const Vector portCenter = MagazineInteractionMatrixPointWorld(socketWorld,
                MagazineInteractionBoxCenterLocal(socketCaptureBox));
            const float radius = std::max(0.02f, m_MagazineInteractionSocketCaptureRadiusMeters) * m_VRScale;
            const bool touching = l4d2vr_interaction::ShellTouchesPort(shellCenter, portCenter, radius);
            m_MagazineInteractionFitDistance = (shellCenter - portCenter).Length() / std::max(0.001f, m_VRScale);
            if (m_VrHandsDebugLog)
            {
                static uint64_t lastLogAt = 0u;
                const uint64_t logAt = GetTickCount64();
                if (logAt - lastLogAt >= 1000u)
                {
                    lastLogAt = logAt;
                    Game::logMsg("[VR][ShellInsert][client] weaponId=%d touching=%d distanceUnits=%.2f radiusUnits=%.2f inputSocket=%d clip=%d",
                        activeWeaponIdInt, touching ? 1 : 0, (shellCenter - portCenter).Length(), radius,
                        useInputSocket ? 1 : 0, activeClip);
                }
            }
            return touching;
        }
        const Vector socketAxes[3] =
        {
            MagazineInteractionMatrixAxis(socketWorld, 0),
            MagazineInteractionMatrixAxis(socketWorld, 1),
            MagazineInteractionMatrixAxis(socketWorld, 2)
        };

        auto detachedInsertProbeTouchesSocket = [&]() -> bool
        {
            const int insertionAxis = std::clamp(
                MagazineInteractionDominantAxis(m_MagazineInteractionMagazineInsertionAxisLocal),
                0,
                2);
            const int sideAxisA = (insertionAxis + 1) % 3;
            const int sideAxisB = (insertionAxis + 2) % 3;
            const Vector detachedMins = m_MagazineInteractionSocketBox.mins;
            const Vector detachedMaxs = m_MagazineInteractionSocketBox.maxs;
            const Vector detachedCenter = (detachedMins + detachedMaxs) * 0.5f;
            auto axisValue = [](const Vector& value, int axis) -> float
            {
                return (axis == 0) ? value.x : (axis == 1) ? value.y : value.z;
            };
            auto setAxisValue = [](Vector value, int axis, float component) -> Vector
            {
                if (axis == 0)
                    value.x = component;
                else if (axis == 1)
                    value.y = component;
                else
                    value.z = component;
                return value;
            };

            Vector probes[15]{};
            int probeCount = 0;
            const float insertionValues[] =
            {
                axisValue(detachedMins, insertionAxis),
                axisValue(detachedCenter, insertionAxis),
                axisValue(detachedMaxs, insertionAxis)
            };
            for (float insertionValue : insertionValues)
            {
                Vector probe = setAxisValue(detachedCenter, insertionAxis, insertionValue);
                probes[probeCount++] = probe;
                probes[probeCount++] = setAxisValue(probe, sideAxisA, axisValue(detachedMins, sideAxisA));
                probes[probeCount++] = setAxisValue(probe, sideAxisA, axisValue(detachedMaxs, sideAxisA));
                probes[probeCount++] = setAxisValue(probe, sideAxisB, axisValue(detachedMins, sideAxisB));
                probes[probeCount++] = setAxisValue(probe, sideAxisB, axisValue(detachedMaxs, sideAxisB));
            }

            const Vector socketOrigin = MagazineInteractionMatrixOrigin(socketWorld);
            const float inflate = std::max(0.001f, 0.012f * m_VRScale);
            const Vector socketMins = socketCaptureBox.mins - Vector(inflate, inflate, inflate);
            const Vector socketMaxs = socketCaptureBox.maxs + Vector(inflate, inflate, inflate);
            for (int i = 0; i < probeCount; ++i)
            {
                const Vector probeWorld = MagazineInteractionMatrixPointWorld(detachedWorld, probes[i]);
                const Vector delta = probeWorld - socketOrigin;
                const Vector local(
                    VrHandMath::Dot(delta, socketAxes[0]),
                    VrHandMath::Dot(delta, socketAxes[1]),
                    VrHandMath::Dot(delta, socketAxes[2]));
                if (local.x >= socketMins.x && local.x <= socketMaxs.x &&
                    local.y >= socketMins.y && local.y <= socketMaxs.y &&
                    local.z >= socketMins.z && local.z <= socketMaxs.z)
                {
                    return true;
                }
            }
            return false;
        };

        m_MagazineInteractionFitDistance = (MagazineInteractionMatrixPointWorld(detachedWorld,
            MagazineInteractionBoxCenterLocal(m_MagazineInteractionSocketBox)) -
            MagazineInteractionMatrixPointWorld(socketWorld, MagazineInteractionBoxCenterLocal(socketCaptureBox))).Length() /
            std::max(0.001f, m_VRScale);
        if (!m_MagazineInteractionShotgunShellMode)
        {
            // The spare is held as it sits in the gun, so it must also face
            // the way it goes in: backwards or upside down does not seat.
            const float minDot = std::cos(MagazineInteractionResolveSocketCaptureAngleDeg(this) *
                3.14159265358979323846f / 180.0f);
            if (!l4d2vr_ammo_grip::AxesAgree(detachedWorld, socketWorld, minDot))
                return false;
        }

        const int insertionAxis = std::clamp(
            MagazineInteractionDominantAxis(m_MagazineInteractionMagazineInsertionAxisLocal),
            0,
            2);
        const float overlapFraction = MagazineInteractionResolveSocketRequiredOverlapFraction(this);
        const float requiredDepth = MagazineInteractionResolveSocketRequiredDepthMeters(this) * m_VRScale;
        bool strictOverlapSatisfied = true;
        for (int axis = 0; axis < 3; ++axis)
        {
            float socketMin = 0.0f;
            float socketMax = 0.0f;
            float detachedMin = 0.0f;
            float detachedMax = 0.0f;
            MagazineInteractionProjectBoxOntoAxis(
                socketWorld,
                socketCaptureBox,
                socketAxes[axis],
                socketMin,
                socketMax);
            MagazineInteractionProjectBoxOntoAxis(
                detachedWorld,
                m_MagazineInteractionSocketBox,
                socketAxes[axis],
                detachedMin,
                detachedMax);

            const float socketSpan = std::max(0.001f, socketMax - socketMin);
            const float detachedSpan = std::max(0.001f, detachedMax - detachedMin);
            const float overlap = MagazineInteractionIntervalOverlap(
                socketMin,
                socketMax,
                detachedMin,
                detachedMax);
            const float requiredOverlap = (axis == insertionAxis)
                ? std::max(requiredDepth, std::min(socketSpan, detachedSpan) * overlapFraction)
                : std::min(socketSpan, detachedSpan) * overlapFraction;
            if (overlap < requiredOverlap)
            {
                strictOverlapSatisfied = false;
                break;
            }
        }
        if (strictOverlapSatisfied)
            return true;

        const bool probeTouchesSocket = detachedInsertProbeTouchesSocket();
        if (probeTouchesSocket)
            Game::logMsg("[VR][MagazineInteraction] detached magazine insert accepted by socket probe fallback");
        return probeTouchesSocket;
    };

    bool activePumpNeedsCycle = false;
    bool pumpShotOverturned = false;
    {
        int pumpReserve = -1;
        if (hasActiveWeapon && m_ManualPumpEnabled && MagazineInteractionWeaponUsesSinglePumpSound(activeWeaponId))
        {
            int ammoType = -1;
            if (MagazineInteractionTryReadValue(activeWeapon, kPrimaryAmmoTypeOffset, ammoType) && ammoType >= 0 && ammoType < 32)
                MagazineInteractionTryReadValue(localPlayer, kAmmoArrayOffset + ammoType * static_cast<int>(sizeof(int)), pumpReserve);
            // A shell going in is loading, never an overturned shot: no
            // reserve reading while the host loads it ends the provisional shot.
            if (RemoteShellRequestPending())
                pumpReserve = -1;
        }
        std::lock_guard<std::mutex> lock(m_ManualPumpMutex);
        m_ManualPumpCycles.SetEveryShot(m_ManualPumpEveryShot);
        if (!m_ManualPumpEnabled)
            m_ManualPumpCycles.Reset();
        else if (hasActiveWeapon && MagazineInteractionWeaponUsesSinglePumpSound(activeWeaponId))
            activePumpNeedsCycle = m_ManualPumpCycles.Observe(reinterpret_cast<uintptr_t>(activeWeapon), static_cast<int>(activeWeaponId), activeClip, activeWeaponHandle,
                pumpReserve, GetTickCount64());
        pumpShotOverturned = m_ManualPumpCycles.TakeOverturned();
    }
    // A shot the host never fired leaves the pump closed: stop waiting for a
    // stroke that would cycle nothing.
    if (pumpShotOverturned && m_MagazineInteractionWeapon == activeWeapon &&
        m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBoltGrab)
    {
        setBoltPullDistance(0.0f);
        m_MagazineInteractionBoltReachedRear = false;
        m_MagazineInteractionState = MagazineInteractionManualState::WaitingForFreshMagazine;
        m_MagazineInteractionChamberEmpty = false;
        m_MagazineInteractionOneInChamber = false;
        m_MagazineInteractionLeftHandHolding = false;
        m_MagazineInteractionBoltContactActive = false;
        m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
        LogMagazineInteractionEvent("host overturned the predicted pump shot weaponId=%d clip=%d: no pump needed",
            activeWeaponIdInt, activeClip);
    }
    if (m_ManualPumpEnabled && MagazineInteractionWeaponUsesSinglePumpSound(activeWeaponId) &&
        !activePumpNeedsCycle && activeClip > 0 &&
        (m_MagazineInteractionState == MagazineInteractionManualState::Idle ||
            m_MagazineInteractionState == MagazineInteractionManualState::WaitingForFreshMagazine))
    {
        MagazineInteractionBoxSnapshot closedBox{};
        if (getFreshBoltBoxForActiveViewmodel(closedBox))
        {
            m_ManualPumpClosedBoltBox = closedBox;
            m_ManualPumpClosedBoltWeapon = reinterpret_cast<uintptr_t>(activeWeapon);
            m_ManualPumpClosedBoltValid = true;
        }
    }
    if (!activePumpNeedsCycle)
        m_ManualPumpBlockingFire.store(false, std::memory_order_release);

    if (m_DualPistolsActive.load(std::memory_order_acquire) || m_LeftHandPistolActive.load(std::memory_order_acquire))
    {
        m_VrHandsTwoHandedGripActive = false;
        m_VrHandsTwoHandedGripWeaponId = 0;
        m_VrHandsTwoHandedGripWeaponTag = 0;
    }

    const bool activeWeaponUsesShotgunShells =
        MagazineInteractionWeaponUsesShotgunShells(activeWeaponId);
    const bool activeWeaponUsesPhysicalReload =
        MagazineInteractionWeaponUsesPhysicalReload(activeWeaponId);
    if (!nativeAmmoFallback && m_BodyGripInventoryEnabled && m_MagazineInteractionEnabled && activeWeaponUsesPhysicalReload &&
        !m_ManualInventoryEmptyHandsActive.load(std::memory_order_acquire))
    {
        int ammoType = -1;
        int reserve = 0;
        const bool infinitePistol = activeWeaponId == C_WeaponCSBase::WeaponID::PISTOL ||
            activeWeaponId == C_WeaponCSBase::WeaponID::MAGNUM;
        const bool reserveRead = MagazineInteractionTryReadValue(activeWeapon, kPrimaryAmmoTypeOffset, ammoType) &&
            ammoType >= 0 && ammoType < 32 &&
            MagazineInteractionTryReadValue(localPlayer, kAmmoArrayOffset + ammoType * static_cast<int>(sizeof(int)), reserve) &&
            reserve > 0 && reserve <= 5000;
        bodyAmmoAvailable = infinitePistol || reserveRead;
    }
    const bool releaseButtonRequired =
        l4d2vr_magazine::ReleaseButtonRequiredFor(m_MagazineReleaseButtonRequired, activeWeaponIdInt);
    // Pulling the seated magazine out by hand (Pavlov's hand pull): always on
    // the AK-47; with trigger interactions also on the other slap guns (SG552,
    // military sniper), whose magazine otherwise needs the release button.
    l4d2vr_mag_slap::Params slapProbe{};
    const bool slapGun = MagazineInteractionSlapParams(this, activeWeaponIdInt, slapProbe);
    // 2.0.12: MagazineHandPullEnabled offers the hand pull on every
    // detachable-magazine gun (the release button keeps working).
    const bool handPullAllowed = !releaseButtonRequired || m_MagazineHandPullEnabled || (foregripSplit && slapGun);
    if (releaseButtonRequired && m_MagazineReleaseJustPressed &&
        MagazineInteractionWeaponUsesDetachableMagazine(activeWeaponId) &&
        !(m_MagazineInteractionBoltLockedOpen &&
            m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBoltGrab))
    {
        m_VrHandsTwoHandedGripActive = false;
        m_VrHandsTwoHandedGripWeaponId = 0;
        m_VrHandsTwoHandedGripWeaponTag = 0;
    }
    const bool activeShotgunManualReloadAvailable =
        activeWeaponUsesShotgunShells &&
        IsMagazineInteractionShotgunServerHookActive(static_cast<int>(activeWeaponId));
    const bool activeAuthoritativeMagazineBackend = authoritativeMagazine || authoritativePistol;

    if (m_VrHandsTwoHandedGripActive &&
        (m_VrHandsTwoHandedGripWeaponId != activeWeaponIdInt ||
         m_VrHandsTwoHandedGripWeaponTag != reinterpret_cast<uintptr_t>(activeWeapon)))
    {
        if (m_VrHandsDebugLog)
        {
            Game::logMsg(
                "[VR][Hands] two-hand grip released weaponChanged=%d oldWeapon=%d newWeapon=%d",
                (m_VrHandsTwoHandedGripWeaponId != activeWeaponIdInt) ? 1 : 0,
                m_VrHandsTwoHandedGripWeaponId,
                activeWeaponIdInt);
        }
        m_VrHandsTwoHandedGripActive = false;
        m_VrHandsTwoHandedGripWeaponId = 0;
        m_VrHandsTwoHandedMountFriendlyGripEnteredAt = {};
        m_VrHandsTwoHandedMountFriendlyGripContact = false;
    }

    auto boxFreshForActiveWeapon = [&](const MagazineInteractionBoxSnapshot& box) -> bool
    {
        if (!MagazineInteractionPublishedBoxMatchesWeapon(box, activeWeaponId))
            return false;
        const float ageSeconds = std::chrono::duration<float>(now - box.publishedAt).count();
        return ageSeconds >= -0.01f && ageSeconds <= std::max(0.02f, m_MagazineInteractionStaleSeconds);
    };

    auto buildTwoHandedGripTargetBox = [&](MagazineInteractionBoxSnapshot& outBox) -> bool
    {
        VrHandMatrix4 targetWorld{};
        Vector targetMins(0.0f, 0.0f, 0.0f);
        Vector targetMaxs(0.0f, 0.0f, 0.0f);
        if (!TryBuildLeftHandTargetDebugBox(
                m_VRScale,
                m_VrHandsTwoHandedGripTargetBoxScale,
                targetWorld,
                targetMins,
                targetMaxs) ||
            !MagazineInteractionMatrixLooksRenderable(targetWorld))
        {
            return false;
        }

        outBox = MagazineInteractionBoxSnapshot{};
        outBox.origin = MagazineInteractionMatrixOrigin(targetWorld);
        outBox.axisX = MagazineInteractionMatrixAxis(targetWorld, 0);
        outBox.axisY = MagazineInteractionMatrixAxis(targetWorld, 1);
        outBox.axisZ = MagazineInteractionMatrixAxis(targetWorld, 2);
        outBox.mins = targetMins;
        outBox.maxs = targetMaxs;
        outBox.modelName = "two_hand_left_target";
        outBox.publishedAt = now;
        return true;
    };

    // 2.0.12: Pavlov's per-class foregrip box (vr_grab_volumes.h) in the gun
    // frame at the gun hand, against the support hand's 11.5 cm sphere.
    auto supportInGunFrame = [&]() -> l4d2vr_grab::Vec3
    {
        // The gun frame's origin is the gun hand's grip, where the drawn hand
        // sits relative to the controller point (NativeViewmodelRightHandPose-
        // OffsetMeters: right, up, back), like Pavlov's gun root vs its
        // controller point.
        const float s = std::max(0.001f, m_VRScale);
        const Vector d = supportPosition - gunPosition;
        const Vector& hand = GunHandPoseOffsetMeters();
        return l4d2vr_grab::Vec3{ DotProduct(d, gunForward) / s + hand.z, DotProduct(d, gunRight) / s - hand.x,
            DotProduct(d, gunUp) / s - hand.y };
    };
    auto pavlovForegripBox = [&](l4d2vr_grab::Box& box) -> bool
    {
        return m_VrHandsPavlovForegripBoxes && l4d2vr_grab::ForegripBox(activeWeaponIdInt, box) &&
            l4d2vr_interaction::Finite(gunForward) && l4d2vr_interaction::Finite(gunRight) &&
            l4d2vr_interaction::Finite(gunUp) && l4d2vr_interaction::Finite(gunPosition);
    };

    auto leftHandTouchesTwoHandedGripTarget = [&](float& outDistance) -> bool
    {
        outDistance = FLT_MAX;
        l4d2vr_grab::Box pavlovBox{};
        if (pavlovForegripBox(pavlovBox))
        {
            // Source units like the target box: <= 0 when the hand sphere overlaps.
            outDistance = l4d2vr_grab::SphereGap(supportInGunFrame(), pavlovBox) * m_VRScale;
            return outDistance <= 0.0f;
        }
        MagazineInteractionBoxSnapshot targetBox{};
        if (!buildTwoHandedGripTargetBox(targetBox))
            return false;

        outDistance = MagazineInteractionNearestLeftHandProbeDistanceSourceUnits(
            targetBox,
            supportPosition,
            supportAngles,
            m_VRScale,
            this);
        return outDistance <= 0.0f;
    };

    auto leftHandTouchesMagazineForGripExclusion = [&]() -> bool
    {
        MagazineInteractionBoxSnapshot box{};
        if (!GetMagazineInteractionBox(box) || !boxFreshForActiveWeapon(box))
            return false;

        const int maxClip = MagazineInteractionDefaultMaxClip(activeWeaponId, box.modelName);
        if (maxClip > 0 && activeClip >= maxClip)
            return false;

        MagazineInteractionBoxSnapshot magazineTouchBox = box;
        if (!activeWeaponUsesShotgunShells)
        {
            MagazineInteractionBoxSnapshot rebasedBox{};
            VrHandMatrix4 rebasedWorld{};
            if (MagazineInteractionRebaseBoxToCurrentViewmodelModelBasis(
                    this,
                    box,
                    rebasedBox,
                    rebasedWorld))
            {
                magazineTouchBox = rebasedBox;
            }
        }

        const float exclusionPadding = std::max(0.0f, 0.006f * m_VRScale);
        const float distance = MagazineInteractionNearestLeftHandProbeDistanceSourceUnits(
            magazineTouchBox,
            supportPosition,
            supportAngles,
            m_VRScale,
            this);
        return distance <= exclusionPadding;
    };

    auto clearMountFriendlyGripContact = [&]()
    {
        m_VrHandsTwoHandedMountFriendlyGripEnteredAt = {};
        m_VrHandsTwoHandedMountFriendlyGripContact = false;
    };

    auto leftHandTouchesMountFriendlyGripBox = [&](float& outDistance) -> bool
    {
        outDistance = FLT_MAX;
        MagazineInteractionBoxSnapshot stockBox{};
        if (!TryBuildMountFriendlyTwoHandedGripBox(this, m_VRScale, now, stockBox))
            return false;

        outDistance = MagazineInteractionNearestLeftHandProbeDistanceSourceUnits(
            stockBox,
            supportPosition,
            supportAngles,
            m_VRScale,
            this);
        return outDistance <= 0.0f;
    };

    auto nativeReloadSuppressWindowActiveForWeapon = [&]() -> bool
    {
        if (m_MagazineInteractionNativeReloadSuppressUntil.time_since_epoch().count() == 0 ||
            now > m_MagazineInteractionNativeReloadSuppressUntil)
        {
            return false;
        }
        return m_MagazineInteractionNativeReloadSuppressWeaponId == 0 ||
            m_MagazineInteractionNativeReloadSuppressWeaponId == static_cast<int>(activeWeaponId);
    };

    const bool continuousPumpSupport = m_ManualPumpEnabled && activeWeaponUsesShotgunShells &&
        m_VrHandsTwoHandedGripHeldMode && foregripDown &&
        (m_MagazineInteractionState == MagazineInteractionManualState::WaitingForFreshMagazine ||
            m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBoltGrab ||
            m_MagazineInteractionState == MagazineInteractionManualState::HoldingBolt);
    const bool manualReloadOwnsOffhandInput = !continuousPumpSupport &&
        (IsMagazineInteractionManualActive() || nativeReloadSuppressWindowActiveForWeapon());

    auto releaseMountFriendlyGrip = [&](const char* reason, bool feedback)
    {
        clearMountFriendlyGripContact();
        m_VrHandsTwoHandedGripActive = false;
        m_VrHandsTwoHandedGripWeaponId = 0;
        if (feedback)
            triggerMagazineInteractionHaptic(0.018f, 85.0f, 0.28f, 2);
        if (m_VrHandsDebugLog)
        {
            Game::logMsg(
                "[VR][Hands] mount-friendly two-hand grip released reason=%s weaponId=%d",
                (reason && reason[0] != '\0') ? reason : "unknown",
                activeWeaponIdInt);
        }
    };

    if (manualReloadOwnsOffhandInput)
        clearMountFriendlyGripContact();

    if (m_VrHandsTwoHandedAimMountFriendly && manualReloadOwnsOffhandInput)
    {
        if (m_VrHandsTwoHandedGripActive)
            releaseMountFriendlyGrip("manual-reload", false);
    }
    else if (m_VrHandsTwoHandedAimMountFriendly)
    {
        if (m_VrHandsTwoHandedGripActive)
        {
            if (foregripJustPressed)
            {
                if (!foregripSplit && leftGripDown && !allowGameplayInputOnTwoHandedGripRelease)
                    m_MagazineInteractionSuppressLeftInputUntilRelease = true;
                releaseMountFriendlyGrip("grip", true);
                return false;
            }

            m_VrHandsTwoHandedMountFriendlyGripContact = true;
            return false;
        }

        const bool magazineExclusion = leftHandTouchesMagazineForGripExclusion();
        if (magazineExclusion)
        {
            clearMountFriendlyGripContact();
        }
        else
        {
            float stockDistance = FLT_MAX;
            const bool touchesStockRegion = leftHandTouchesMountFriendlyGripBox(stockDistance);
            if (touchesStockRegion)
            {
                if (!m_VrHandsTwoHandedMountFriendlyGripContact)
                {
                    m_VrHandsTwoHandedMountFriendlyGripContact = true;
                    m_VrHandsTwoHandedMountFriendlyGripEnteredAt = now;
                    triggerMagazineInteractionHaptic(0.008f, 55.0f, 0.10f, 1);
                }

                if (!m_VrHandsTwoHandedGripActive &&
                    m_VrHandsTwoHandedMountFriendlyGripEnteredAt.time_since_epoch().count() != 0)
                {
                    const float dwellSeconds = std::chrono::duration<float>(
                        now - m_VrHandsTwoHandedMountFriendlyGripEnteredAt).count();
                    if (dwellSeconds >= 0.5f)
                    {
                        m_VrHandsTwoHandedGripPistol = false;
                        m_VrHandsTwoHandedGripActive = true;
                        m_VrHandsTwoHandedGripWeaponId = activeWeaponIdInt;
                        m_VrHandsTwoHandedGripWeaponTag = reinterpret_cast<uintptr_t>(activeWeapon);
                        triggerMagazineInteractionHaptic(0.020f, 95.0f, 0.32f, 2);
                        if (m_VrHandsDebugLog)
                        {
                            Game::logMsg(
                                "[VR][Hands] mount-friendly two-hand grip auto enabled weaponId=%d stockDistance=%.2f dwell=%.2f",
                                activeWeaponIdInt,
                                stockDistance,
                                dwellSeconds);
                        }
                        return false;
                    }
                }
            }
            else
            {
                clearMountFriendlyGripContact();
            }
        }
    }
    else
    {
        clearMountFriendlyGripContact();

        {
            // 2.0.9 grab hover: a light tick when the free support hand reaches
            // the held gun's foregrip (the two-hand grip target).
            const bool supportFree = !m_VrHandsTwoHandedGripActive && !m_MagazineInteractionLeftHandHolding &&
                !manualReloadOwnsOffhandInput;
            float foregripDistance = FLT_MAX;
            const bool touchingForegrip = supportFree && leftHandTouchesTwoHandedGripTarget(foregripDistance);
            if (touchingForegrip)
            {
                m_SupportHandAtGunPart = true;
                m_SupportHandAtGunPartLeft = MagazineReloadSupportIsLeft();
            }
            GrabHoverUpdate(magazineInteractionPhysicalLeftHand, l4d2vr_grab_hover::Source::Foregrip,
                touchingForegrip ? 1 : 0,
                foregripDistance != FLT_MAX ? foregripDistance / grabHoverUnitsPerMeter
                    : std::numeric_limits<float>::infinity(),
                supportFree);
        }

        // Pavlov's auto-ungrip: the support hand lets go of the foregrip once it
        // is more than MaxTwoHandGripDistance (20 cm) away, so the next squeeze
        // (at the pouch, the bolt...) does what it is aimed at instead of only
        // toggling the two-hand grip off.
        if (m_VrHandsTwoHandedGripActive)
        {
            // 2.0.12: Pavlov's 30 cm from the foregrip (was 20 cm past the box).
            l4d2vr_grab::Box ungripBox{};
            if (pavlovForegripBox(ungripBox))
            {
                const l4d2vr_grab::Vec3 hand = supportInGunFrame();
                if (l4d2vr_grab::AutoUngrip(hand, ungripBox))
                {
                    m_VrHandsTwoHandedGripActive = false;
                    m_VrHandsTwoHandedGripWeaponId = 0;
                    m_VrHandsTwoHandedGripWeaponTag = 0;
                    playPavlovSupport(l4d2vr_pavlov_feel::Effect::GenericTick);   // the auto-ungrip tick (2.0.16, review F1)
                    LogMagazineInteractionEvent("two-hand grip released: support hand %.2f m from the foregrip",
                        l4d2vr_grab::Distance(hand, ungripBox.center));
                }
            }
            constexpr float kTwoHandAutoUngripMeters = 0.20f;
            float targetDistance = FLT_MAX;
            if (m_VrHandsTwoHandedGripActive && !pavlovForegripBox(ungripBox) &&
                !leftHandTouchesTwoHandedGripTarget(targetDistance) && targetDistance != FLT_MAX &&
                targetDistance > kTwoHandAutoUngripMeters * m_VRScale)
            {
                m_VrHandsTwoHandedGripActive = false;
                m_VrHandsTwoHandedGripWeaponId = 0;
                playPavlovSupport(l4d2vr_pavlov_feel::Effect::GenericTick);   // 2.0.14: auto-ungrip tick
                LogMagazineInteractionEvent("two-hand grip released: support hand %.2f m from the foregrip",
                    targetDistance / std::max(0.001f, m_VRScale));
            }
        }

        if ((
                (!isSeparateInput && (m_VrHandsTwoHandedGripHeldMode ? !foregripDown : foregripJustPressed)) ||
                (isSeparateInput && (m_VrHandsTwoHandedGripHeldMode ? !leftSupportHandDown : leftSupportHandJustPressed))
            ) &&
            m_VrHandsTwoHandedGripActive)
        {
            m_VrHandsTwoHandedGripActive = false;
            m_VrHandsTwoHandedGripWeaponId = 0;
            if (!foregripSplit && leftGripDown && !allowGameplayInputOnTwoHandedGripRelease)
                m_MagazineInteractionSuppressLeftInputUntilRelease = true;
            playPavlovSupport(l4d2vr_pavlov_feel::Effect::GenericTick);   // 2.0.14: the same tick on release
            if (m_VrHandsDebugLog)
            {
                Game::logMsg(
                    "[VR][Hands] two-hand grip toggled off weaponId=%d",
                    activeWeaponIdInt);
            }
            return false;
        }

        // A grip on a magazine that comes out by hand is not the foregrip.
        if ((
                (!isSeparateInput && foregripJustPressed) ||
                (isSeparateInput && leftSupportHandJustPressed)
            ) &&
            (!IsMagazineInteractionManualActive() || activeWeaponUsesShotgunShells) &&
            !m_MagazineInteractionLeftHandHolding &&
            (!leftHandTouchesMagazineForGripExclusion() || isSeparateInput || !handPullAllowed))
        {
            float twoHandTargetDistance = FLT_MAX;
            if (leftHandTouchesTwoHandedGripTarget(twoHandTargetDistance))
            {
                m_VrHandsTwoHandedGripPistol = !VrHandsLongWeapon(activeWeaponId);
                m_VrHandsTwoHandedGripActive = true;
                m_VrHandsTwoHandedGripWeaponId = activeWeaponIdInt;
                m_VrHandsTwoHandedGripWeaponTag = reinterpret_cast<uintptr_t>(activeWeapon);
                {
                    // 2.0.12 (Pavlov): the aim's support point starts on the bore
                    // line and slides onto the real hand at 5/s (no aim jump).
                    const float along = DotProduct(supportPosition - gunPosition, gunForward);
                    m_TwoHandSupportSlideOffset = (gunPosition + gunForward * along) - supportPosition;
                    m_TwoHandSupportSlideStart = now;
                }
                if (!foregripSplit && leftGripDown && !m_VrHandsTwoHandedGripHeldMode)
                    m_MagazineInteractionSuppressLeftInputUntilRelease = true;
                // 2.0.14 Pavlov: the contact double tick on the support hand and
                // the grab foley (TwoHandGripSound).
                playPavlovSupport(l4d2vr_pavlov_feel::Effect::GenericTick);
                playGameSound(l4d2vr_pavlov_feel::ForegripGrabSound(activeWeaponIdInt),
                    l4d2vr_pavlov_feel::ForegripGrabVolume(activeWeaponIdInt));
                if (m_VrHandsDebugLog)
                {
                    Game::logMsg(
                        "[VR][Hands] two-hand grip toggled on weaponId=%d targetDistance=%.2f",
                        activeWeaponIdInt,
                        twoHandTargetDistance);
                }
                return false;
            }
        }
    }

    if (nativeAmmoFallback) return false; // support grip above remains available
    if (!m_MagazineInteractionEnabled || !activeWeaponUsesPhysicalReload)
    {
        CancelMagazineInteractionManual();
        return false;
    }

    auto readClientPrimaryAmmo = [&](int& ammoType, int& reserve, int& reserveOffset) -> bool
    {
        ammoType = -1;
        reserve = -1;
        reserveOffset = -1;
        if (!activeWeapon || !localPlayer)
            return false;

        auto readAmmoSlot = [&](int candidateAmmoType, int& outReserve, int& outReserveOffset) -> bool
        {
            if (candidateAmmoType < 0 || candidateAmmoType >= 32)
                return false;

            const int candidateReserveOffset =
                VR::kAmmoArrayOffset + candidateAmmoType * static_cast<int>(sizeof(int));
            int candidateReserve = -1;
            if (!MagazineInteractionTryReadValue(localPlayer, candidateReserveOffset, candidateReserve) ||
                !MagazineInteractionReserveValueLooksPlausible(candidateReserve))
            {
                return false;
            }

            outReserve = candidateReserve;
            outReserveOffset = candidateReserveOffset;
            return true;
        };

        int primaryAmmoType = -1;
        if (MagazineInteractionTryReadValue(activeWeapon, VR::kPrimaryAmmoTypeOffset, primaryAmmoType) &&
            primaryAmmoType >= 0 &&
            primaryAmmoType < 32 &&
            readAmmoSlot(primaryAmmoType, reserve, reserveOffset))
        {
            ammoType = primaryAmmoType;
            return true;
        }

        return false;
    };

    auto clearNativeClientReloadState = [&](const char* reason) -> bool
    {
        if (!activeWeapon)
            return false;
        if (authoritativePistol)
            return MagazineInteractionClearPistolReloadFlags(activeWeapon);
        if (m_MagazineInteractionShotgunShellMode ||
            MagazineInteractionWeaponUsesShotgunShells(activeWeaponId))
        {
            return ApplyMagazineInteractionShotgunClientReloadAbort(
                activeWeapon,
                static_cast<int>(activeWeaponId),
                reason ? reason : "native-reload-suppress");
        }
        return MagazineInteractionClearDetachableClientReloadState(activeWeapon);
    };

    auto suppressNativeReloadPlayback = [&](float seconds, const char* reason)
    {
        const auto until = now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<float>(std::max(0.05f, seconds)));
        if (m_MagazineInteractionNativeReloadSuppressUntil.time_since_epoch().count() == 0 ||
            until > m_MagazineInteractionNativeReloadSuppressUntil)
        {
            m_MagazineInteractionNativeReloadSuppressUntil = until;
        }
        m_MagazineInteractionNativeReloadSuppressWeaponId =
            m_MagazineInteractionWeaponId != 0
                ? m_MagazineInteractionWeaponId
                : static_cast<int>(activeWeaponId);
        clearNativeClientReloadState(reason);
        if (m_Game)
        {
            m_Game->ClientCmd_Unrestricted("-reload");
            m_Game->ClientCmd_Unrestricted("-attack");
        }
        m_ReloadCmdOwned = false;
    };

    if (nativeReloadSuppressWindowActiveForWeapon())
    {
        clearNativeClientReloadState("native-reload-suppress-window");
        if (m_Game)
        {
            m_Game->ClientCmd_Unrestricted("-reload");
        }
        m_ReloadCmdOwned = false;
    }

    auto quickReloadShouldAutoBolt = [&]() -> bool
    {
        return !authoritativePistol && m_MagazineInteractionQuickReloadMode &&
            !m_MagazineInteractionShotgunShellMode &&
            m_MagazineInteractionStartClip > 0 &&
            MagazineInteractionWeaponUsesDetachableMagazine(activeWeaponId);
    };

    auto suppressQuickReloadNativeTail = [&](const char* reason)
    {
        const auto sessionWeaponId =
            static_cast<C_WeaponCSBase::WeaponID>(m_MagazineInteractionWeaponId);
        const bool sessionWeaponMatchesActive =
            m_MagazineInteractionWeaponId != 0 &&
            m_MagazineInteractionWeaponId == static_cast<int>(activeWeaponId);
        const bool quickReloadWeaponMatches =
            MagazineInteractionWeaponUsesDetachableMagazine(activeWeaponId) ||
            MagazineInteractionWeaponUsesDetachableMagazine(sessionWeaponId) ||
            sessionWeaponMatchesActive;
        if (m_MagazineInteractionQuickReloadMode &&
            !m_MagazineInteractionShotgunShellMode &&
            quickReloadWeaponMatches)
        {
            suppressNativeReloadPlayback(1.15f, reason);
        }
    };

    auto suppressRegularPhysicalReloadNativeTail = [&](const char* reason)
    {
        const auto sessionWeaponId =
            static_cast<C_WeaponCSBase::WeaponID>(m_MagazineInteractionWeaponId);
        const bool sessionWeaponMatchesActive =
            m_MagazineInteractionWeaponId != 0 &&
            m_MagazineInteractionWeaponId == static_cast<int>(activeWeaponId);
        const bool detachableWeaponMatches =
            MagazineInteractionWeaponUsesDetachableMagazine(activeWeaponId) ||
            MagazineInteractionWeaponUsesDetachableMagazine(sessionWeaponId) ||
            sessionWeaponMatchesActive;
        if (!m_MagazineInteractionQuickReloadMode &&
            !m_MagazineInteractionShotgunShellMode &&
            detachableWeaponMatches)
        {
            suppressNativeReloadPlayback(0.85f, reason);
        }
    };

    auto completeQuickReloadAutoBoltFallback = [&](const char* reason, bool suppressLeftInputUntilRelease)
    {
        m_PhysicalReloadChambers.Complete(reinterpret_cast<uintptr_t>(activeWeapon));
        m_PhysicalReloadObservedEmpty = false;
        MagazineInteractionPlayBoltSound(this, false);
        MagazineInteractionPlayBoltSound(this, true);
        triggerMagazineInteractionWeaponHandHaptic(0.030f, 100.0f, 0.45f, 2);
        Game::logMsg(
            "[VR][MagazineInteraction] quick reload auto-bolt complete reason=%s clip=%d startClip=%d",
            reason ? reason : "unknown",
            activeClip,
            m_MagazineInteractionStartClip);
        suppressQuickReloadNativeTail(reason);
        CancelMagazineInteractionManual();
        if (suppressLeftInputUntilRelease)
            m_MagazineInteractionSuppressLeftInputUntilRelease = true;
    };

    auto beginQuickReloadAutoBoltAnimation = [&](const char* reason) -> bool
    {
        if (!quickReloadShouldAutoBolt())
            return false;

        MagazineInteractionBoxSnapshot boltBox{};
        if (!getFreshBoltBoxForActiveViewmodel(boltBox))
        {
            Game::logMsg(
                "[VR][MagazineInteraction] quick reload auto-bolt animation fallback: no fresh bolt/slide box weaponId=%d model=%s reason=%s",
                static_cast<int>(activeWeaponId),
                m_MagazineInteractionMagazineModelName.c_str(),
                reason ? reason : "unknown");
            return false;
        }

        const float requiredPull = std::max(0.0f, MagazineInteractionResolveBoltPullDistanceMeters(this)) * m_VRScale;
        if (!std::isfinite(requiredPull) || requiredPull <= l4d2vr_magazine::kMinimumBoltPullSourceUnits)
        {
            Game::logMsg(
                "[VR][MagazineInteraction] quick reload auto-bolt animation fallback: invalid scaled pull distance weaponId=%d reason=%s",
                static_cast<int>(activeWeaponId),
                reason ? reason : "unknown");
            return false;
        }

        m_MagazineInteractionState = MagazineInteractionManualState::AutoBolting;
        m_MagazineInteractionLeftHandHolding = false;
        m_MagazineInteractionBoltRestBox = boltBox;
        m_MagazineInteractionBoltRestValid = true;
        m_MagazineInteractionBoltRestWorld = MagazineInteractionBuildBoxWorld(boltBox);
        m_MagazineInteractionBoltPullAxisWorld =
            MagazineInteractionBuildBoltPullAxisWorld(this, m_MagazineInteractionBoltRestBox, m_MagazineInteractionBoltRestWorld);
        m_MagazineInteractionBoltInputAxisWorld =
            MagazineInteractionBuildBoltInputAxisWorld(this, m_MagazineInteractionBoltPullAxisWorld);
        m_MagazineInteractionBoltGrabStartLeftControllerPosAbs = {};
        m_MagazineInteractionBoltGrabStartPullDistance = 0.0f;
        m_MagazineInteractionBoltPullDistance = 0.0f;
        m_MagazineInteractionBoltMaxPullDistance = requiredPull;
        m_MagazineInteractionBoltGrabRequiresGripRelease = false;
        m_MagazineInteractionBoltReachedRear = false;
        m_MagazineInteractionBoltPullAxisSignLocked = true;
        m_MagazineInteractionBoltContactActive = false;
        m_MagazineInteractionBoltStageBeforeBackendReloadComplete = false;
        m_MagazineInteractionBoltCompletedBeforeBackendReload = false;
        m_MagazineInteractionBoltStageStarted = now;
        m_MagazineInteractionBoltGrabbedAt = {};
        setBoltPullDistance(0.0f);
        m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
        Game::logMsg(
            "[VR][MagazineInteraction] quick reload auto-bolt animation started weaponId=%d pull=%.2f visualAxis=(%.2f %.2f %.2f) inputAxis=(%.2f %.2f %.2f) model=%s reason=%s",
            static_cast<int>(activeWeaponId),
            requiredPull,
            m_MagazineInteractionBoltPullAxisWorld.x,
            m_MagazineInteractionBoltPullAxisWorld.y,
            m_MagazineInteractionBoltPullAxisWorld.z,
            m_MagazineInteractionBoltInputAxisWorld.x,
            m_MagazineInteractionBoltInputAxisWorld.y,
            m_MagazineInteractionBoltInputAxisWorld.z,
            boltBox.modelName.c_str(),
            reason ? reason : "unknown");
        return true;
    };

    auto beginMagazineInteractionSession = [&](const MagazineInteractionBoxSnapshot& box)
    {
        m_MagazineInteractionPistolHandle = authoritativePistol ? activeWeaponHandle : 0u;
        m_MagazineInteractionReloadTriggered = false;
        m_MagazineInteractionReloadCommandPending = false;
        m_MagazineInteractionReloadCommandIssued = false;
        m_MagazineInteractionReloadCommandHoldUntil = {};
        m_MagazineInteractionSuppressLeftInputUntilRelease = false;
        m_MagazineInteractionOldMagazinePulled = false;
        m_MagazineInteractionRetainedMagazineHeld = false;
        m_MagazineInteractionEjectByHand = false;
        m_MagazineInteractionReleaseResumed = false;
        m_MagazineInteractionSlapEjectPending = false;
        m_MagazineInteractionSlapAt = {};
        m_MagazineInteractionSlapReinsertSeconds = 0.0f;
        m_RetainedMagazineInsertGate.Reset();
        m_MagazineInteractionOldMagazineContactActive = false;
        m_MagazineInteractionFreshMagazineContactActive = false;
        m_MagazineInteractionBoltContactActive = false;
        m_MagazineInteractionShotgunShellMode = MagazineInteractionWeaponUsesShotgunShells(activeWeaponId);
        // Capture this before the interaction mutates the client/server clip.
        // The chamber state remains authoritative for the eventual bolt stage,
        // even when empty-clip auto-reload suppression is disabled.
        m_MagazineInteractionChamberEmpty = m_PhysicalReloadObservedEmpty || activeClip <= 0;
        m_MagazineInteractionShotgunShellsLoadedThisSession = 0;
        m_MagazineInteractionShotgunLastInterruptedClip = -1;
        m_MagazineInteractionShotgunStableCaptureValid = false;
        m_MagazineInteractionBoltStageBeforeBackendReloadComplete = false;
        m_MagazineInteractionBoltCompletedBeforeBackendReload = false;
        m_MagazineInteractionShotgunStableCaptureBox = {};
        m_MagazineInteractionShotgunStableCaptureModelLocal = {};
        m_MagazineInteractionWeapon = activeWeapon;
        m_MagazineInteractionWeaponId = static_cast<int>(activeWeaponId);
        m_MagazineInteractionWeaponEntityIndex =
            MagazineInteractionFindClientEntityIndex(m_Game, activeWeapon);
        m_MagazineInteractionStartClip = m_PhysicalReloadObservedEmpty &&
            !MagazineInteractionWeaponUsesShotgunShells(activeWeaponId) ? 0 : activeClip;
        m_MagazineInteractionMagazineBoneIndex = box.boneIndex;
        m_MagazineInteractionViewmodelEntityIndex = box.entityIndex;
        m_MagazineInteractionMagazineModelName = box.modelName;
        m_MagazineInteractionSocketBox = box;
        m_MagazineInteractionSocketValid = true;
        m_MagazineInteractionSocketWorld = MagazineInteractionBuildBoxWorld(box);
        rebuildSocketCaptureFromSocket();
        if (m_MagazineInteractionShotgunShellMode)
            captureShotgunStableSocketCapture("session-begin");
        setDetachedMagazineWorld(m_MagazineInteractionSocketWorld);
        m_MagazineInteractionFreshPickupBasisValid = false;
        m_MagazineInteractionFreshPickupForward = {};
        m_MagazineInteractionFreshPickupRight = {};
        // The hand pull measures the hand in the gun's frame
        // (leftControllerPosRelativeToWeapon), so it starts in that frame too;
        // a head-relative start made every grab of the AK-47's magazine count
        // as a full pull at once.
        m_MagazineInteractionGrabStartLeftControllerPosAbs = leftControllerPosRelativeToWeapon();
        m_MagazineInteractionStarted = now;
        m_MagazineInteractionFreshGrabbedAt = {};
        m_MagazineInteractionPostInsertStarted = {};
        m_MagazineInteractionViewmodelFreezeDeferredUntil = {};
        m_MagazineInteractionSyntheticClipOutSample.clear();
        m_MagazineInteractionSyntheticClipOutStarted = {};
        m_MagazineInteractionSyntheticClipInSample.clear();
        m_MagazineInteractionSyntheticClipInStarted = {};
        m_MagazineInteractionEmptyFireSoundLastPlayed = {};
        m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);

        const Vector captureOffsetMeters = MagazineInteractionResolveSocketCaptureBoxLocalOffsetMeters(this);
        const Vector captureRotationDeg = MagazineInteractionResolveSocketCaptureBoxLocalRotationOffsetDeg(this);
        const Vector captureHalfExtentsMeters =
            (m_VRScale > 0.001f)
            ? ((m_MagazineInteractionSocketCaptureBox.maxs - m_MagazineInteractionSocketCaptureBox.mins) * (0.5f / m_VRScale))
            : Vector(0.0f, 0.0f, 0.0f);
        Vector captureHalfExtentsOverride{};
        Vector captureOffsetOverride{};
        Vector captureRotationOverride{};
        float captureAngleOverride = 0.0f;
        int captureHalfExtentsOverrideWeaponId = 0;
        int captureOffsetOverrideWeaponId = 0;
        int captureRotationOverrideWeaponId = 0;
        int captureAngleOverrideWeaponId = 0;
        MagazineInteractionFindWeaponOverride(
            this,
            m_MagazineInteractionSocketCaptureBoxHalfExtentsMetersOverrides,
            captureHalfExtentsOverride,
            captureHalfExtentsOverrideWeaponId);
        MagazineInteractionFindWeaponOverride(
            this,
            m_MagazineInteractionSocketCaptureBoxLocalOffsetMetersOverrides,
            captureOffsetOverride,
            captureOffsetOverrideWeaponId);
        MagazineInteractionFindWeaponOverride(
            this,
            m_MagazineInteractionSocketCaptureBoxLocalRotationOffsetDegOverrides,
            captureRotationOverride,
            captureRotationOverrideWeaponId);
        MagazineInteractionFindWeaponOverride(
            this,
            m_MagazineInteractionSocketCaptureAngleDegOverrides,
            captureAngleOverride,
            captureAngleOverrideWeaponId);
        Game::logMsg(
            "[VR][MagazineInteraction] socket capture tuning weaponId=%d modelWeaponId=%d overrideWeaponIds=(half:%d offset:%d rot:%d angle:%d) offsetMeters=(%.3f %.3f %.3f) rotationDeg=(%.1f %.1f %.1f) halfExtentsMeters=(%.3f %.3f %.3f) angleDeg=%.1f model=%s",
            static_cast<int>(activeWeaponId),
            MagazineInteractionInferWeaponIdFromModelName(box.modelName),
            captureHalfExtentsOverrideWeaponId,
            captureOffsetOverrideWeaponId,
            captureRotationOverrideWeaponId,
            captureAngleOverrideWeaponId,
            captureOffsetMeters.x,
            captureOffsetMeters.y,
            captureOffsetMeters.z,
            captureRotationDeg.x,
            captureRotationDeg.y,
            captureRotationDeg.z,
            captureHalfExtentsMeters.x,
            captureHalfExtentsMeters.y,
            captureHalfExtentsMeters.z,
            MagazineInteractionResolveSocketCaptureAngleDeg(this),
            box.modelName.c_str());
    };

    auto getMagazineBoxForAutoEject = [&](MagazineInteractionBoxSnapshot& box, float& ageSeconds, bool& usedCachedBox) -> bool
    {
        ageSeconds = -1.0f;
        usedCachedBox = false;
        const float freshMaxAgeSeconds = std::max(0.02f, m_MagazineInteractionStaleSeconds);
        static std::chrono::steady_clock::time_point s_lastAutoEjectBoxLog{};
        auto logLimited = [&](const char* reason, int entityIndex, int boneIndex)
        {
            if (s_lastAutoEjectBoxLog.time_since_epoch().count() != 0 &&
                std::chrono::duration<float>(now - s_lastAutoEjectBoxLog).count() < 1.0f)
            {
                return;
            }
            s_lastAutoEjectBoxLog = now;
            Game::logMsg(
                "[VR][MagazineInteraction] empty clip auto-eject cannot start: %s age=%.3fs freshMax=%.3fs ent=%d bone=%d",
                reason ? reason : "unknown",
                ageSeconds,
                freshMaxAgeSeconds,
                entityIndex,
                boneIndex);
        };

        if (!GetMagazineInteractionBox(box))
        {
            logLimited("no published magazine box", -1, -1);
            return false;
        }

        ageSeconds = std::chrono::duration<float>(now - box.publishedAt).count();
        if (ageSeconds <= freshMaxAgeSeconds)
            return true;

        if (MagazineInteractionMatrixLooksRenderable(MagazineInteractionBuildBoxWorld(box)))
        {
            usedCachedBox = true;
            if (s_lastAutoEjectBoxLog.time_since_epoch().count() == 0 ||
                std::chrono::duration<float>(now - s_lastAutoEjectBoxLog).count() >= 1.0f)
            {
                s_lastAutoEjectBoxLog = now;
                Game::logMsg(
                    "[VR][MagazineInteraction] empty clip auto-eject using last known magazine box age=%.3fs freshMax=%.3fs ent=%d bone=%d model=%s",
                    ageSeconds,
                    freshMaxAgeSeconds,
                    box.entityIndex,
                    box.boneIndex,
                    box.modelName.c_str());
            }
            return true;
        }

        logLimited("last known magazine box invalid", box.entityIndex, box.boneIndex);
        return false;
    };

    if (IsMagazineInteractionManualActive() && activeWeapon != m_MagazineInteractionWeapon)
    {
        Game::logMsg("[VR][MagazineInteraction] active weapon changed; canceling manual magazine interaction");
        CancelMagazineInteractionManual();
        return false;
    }

    auto beginRemoteMagazineAction = [&](l4d2vr_remote_mag::Action action) -> bool
    {
        int ammoType = -1, reserve = -1, reserveOffset = -1;
        if (authoritativePistol)
        {
            if (!BeginPistolMagazineRequest(m_CurrentPredictedHitFeedbackCmdNumber, pistolHand,
                static_cast<l4d2vr_pistol::MagazineAction>(action))) return false;
        }
        else if (!readClientPrimaryAmmo(ammoType, reserve, reserveOffset) ||
            !BeginRemoteMagazineRequest(activeWeaponHandle, activeWeaponIdInt, activeClip, reserve, action,
                reinterpret_cast<uintptr_t>(localPlayer),
                m_MagazineInteractionSessionGeneration.load(std::memory_order_acquire))) return false;
        m_MagazineInteractionTransactionGripHeld =
            m_MagazineInteractionLeftHandHolding || m_MagazineInteractionRetainedMagazineHeld;
        m_MagazineInteractionState = MagazineInteractionManualState::WaitingForServerMagazine;
        m_MagazineInteractionLeftHandHolding = false;
        m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
        m_MagazineInteractionFreshMagazineContactActive = false;
        m_MagazineInteractionReloadTriggered = false;
        m_MagazineInteractionReloadCommandPending = false;
        m_MagazineInteractionReloadCommandIssued = false;
        m_MagazineInteractionReloadCommandHoldUntil = {};
        suppressNativeReloadPlayback(0.35f, "remote-magazine-pending");
        return true;
    };

    // anywhere: the hand pulled the magazine out itself and still holds it, so
    // it stays in the hand however far it was pulled.
    auto catchRetainedMagazine = [&](bool anywhere = false) -> bool
    {
        // (The self-test's unfocused window reports a visible cursor.)
        if (!leftGripDown || m_MagazineInteractionShotgunShellMode || m_MouseModeEnabled || m_SuppressPlayerInput ||
            !m_FirstPersonControlReady.load(std::memory_order_acquire) || m_Game->m_EngineClient->IsPaused() ||
            (m_Game->m_VguiSurface && m_Game->m_VguiSurface->IsCursorVisible() &&
                !l4d2vr_selftest::Get().active.load(std::memory_order_acquire))) return false;
        const bool tracked = HasFreshMagazineInteractionTracking();
        refreshSocketFromPublishedViewmodelBox();
        rebuildInputSocketFromSessionBox();
        const auto controller = MagazineInteractionBuildViewmodelReprojectedControllerWorld(this,
            supportPosition, supportForward, supportRight, supportUp);
        Vector palm(0.0f, 0.0f, 0.0f);
        bool wrist = false;
        if (!MagazineInteractionResolveFreshMagazineHandAnchorWorld(this, controller, palm, wrist)) return false;
        const auto& socket = inputSocketValid ? inputSocketBox : m_MagazineInteractionSocketBox;
        const float distance = MagazineInteractionDistanceToBoxSourceUnits(socket, palm);
        const float padding = std::clamp(m_MagazineInteractionGrabPaddingMeters, 0.0f, 0.05f) * m_VRScale;
        if (!(anywhere && tracked) && !l4d2vr_magazine::MayCatchEjectedMagazine(leftGripDown, tracked, distance, padding)) return false;
        Vector gripPoint(0.0f, 0.0f, 0.0f), center(0.0f, 0.0f, 0.0f);
        if (!snapFreshMagazineCenterOffsetToLeftHandAnchor(controller, wrist, palm, gripPoint, center)) return false;
        m_MagazineInteractionRetainedMagazineHeld = true;
        m_RetainedMagazineCatchHandLocal = leftControllerPosRelativeToWeapon();
        m_RetainedMagazineInsertGate.Reset();
        m_RetainedMagazineHandPulled = anywhere;
        m_RetainedPullMaxDepth = -1e9f;
        m_MagazineInteractionState = MagazineInteractionManualState::HoldingFreshMagazine;
        m_MagazineInteractionLeftHandHolding = true;
        m_MagazineInteractionFreshGrabbedAt = now;
        m_MagazineInteractionLeftHandPoseActive.store(1, std::memory_order_relaxed);
        setDetachedMagazineWorld(buildFreshHeldMagazineWorldFromLeftHand());
        Game::logMsg("[VR][RetainedMagazine] %s weaponId=%d distance=%.2f", anywhere ? "pulled out and held" : "caught",
            activeWeaponIdInt, distance);
        return true;
    };

    // Pavlov magazine slap. The gun hand's motion carries the slapped magazine,
    // plus half of the strike's speed relative to the gun.
    const int slapGunHandIndex = MagazineReloadSupportIsLeft() ? 1 : 0;
    auto keepFreshMagazineAfterSlap = [&]()
    {
        if (!leftGripDown || !HasFreshMagazineInteractionTracking())
        {
            // Let go while the ejection was in flight: the fresh magazine went
            // back to the pouch.
            m_MagazineInteractionState = MagazineInteractionManualState::WaitingForFreshMagazine;
            m_MagazineInteractionLeftHandHolding = false;
            m_MagazineInteractionFreshPickupBasisValid = false;
            m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
            return;
        }
        m_MagazineInteractionState = MagazineInteractionManualState::HoldingFreshMagazine;
        m_MagazineInteractionRetainedMagazineHeld = false;
        m_MagazineInteractionLeftHandHolding = true;
        m_RetainedMagazineInsertGate.Reset();
        m_FreshAmmoInsertGate.Reset();
        m_MagazineInteractionLeftHandPoseActive.store(1, std::memory_order_relaxed);
        setDetachedMagazineWorld(buildFreshHeldMagazineWorldFromLeftHand());
    };

    // Ejects the seated magazine exactly like a hand pull or the release button
    // (one ejection; rounds to the reserve on transaction servers, the stock
    // reload on plain servers). The off hand keeps the fresh magazine.
    auto performMagazineSlap = [&](const char* reason, const Vector& dropVelocity,
        const l4d2vr_mag_slap::Params& slap) -> bool
    {
        m_MagazineInteractionSlapAt = now;
        m_MagazineInteractionSlapReinsertSeconds = slap.reinsertSeconds;
        m_MagazineInteractionSlapDropVelocity = dropVelocity;
        m_MagazineInteractionOldMagazinePulled = true;
        m_MagazineInteractionOldMagazineContactActive = false;
        m_MagazineSlapSerial.fetch_add(1u, std::memory_order_acq_rel);
        triggerMagazineInteractionHaptic(0.035f, 120.0f, 0.65f, 3);
        if (activeAuthoritativeMagazineBackend)
        {
            // The old magazine drops when the host confirms; the fresh one stays
            // drawn in the hand meanwhile.
            m_MagazineInteractionEjectByHand = false;
            m_MagazineInteractionSlapEjectPending = true;
            if (!beginRemoteMagazineAction(l4d2vr_remote_mag::Action::Eject))
            {
                CancelMagazineInteractionManual();
                return false;
            }
            m_MagazineInteractionLeftHandPoseActive.store(1, std::memory_order_relaxed);
            Game::logMsg("[VR][MagazineSlap] %s: ejection requested weaponId=%d clip=%d",
                reason ? reason : "slap", activeWeaponIdInt, activeClip);
            return false;
        }
        if (!choreographedNativeReload)
        {
            CancelMagazineInteractionManual();
            return false;
        }
        m_MagazineSeats.Eject(reinterpret_cast<uintptr_t>(activeWeapon), activeWeaponHandle,
            activeWeaponIdInt, activeClip);
        ++m_MagazineEjectSerial;
        // The stock reload refills the gun, so it waits for the fresh magazine
        // to seat; an empty well never reloads.
        MagazineInteractionPlayClipOutSound(this);
        triggerMagazineInteractionBothHandsHaptic(0.026f, 95.0f, 0.42f, 2);
        refreshSocketFromPublishedViewmodelBox();
        SpawnDroppedMagazine(m_MagazineInteractionMagazineModelName, m_MagazineInteractionMagazineBoneIndex,
            m_MagazineInteractionSocketWorld, !MagazineReloadSupportIsLeft(), &m_MagazineInteractionSlapDropVelocity);
        keepFreshMagazineAfterSlap();
        Game::logMsg("[VR][MagazineSlap] %s: magazine out (stock reload waits for the fresh magazine) weaponId=%d clip=%d",
            reason ? reason : "slap", activeWeaponIdInt, activeClip);
        return reloadCommandPending();
    };

    if (m_MagazineInteractionState == MagazineInteractionManualState::WaitingForServerPistolCycle)
    {
        l4d2vr_pistol_reload::Reply reply{};
        if (!authoritativePistol) { CancelMagazineInteractionManual(); return false; }
        if (!ConsumePistolMagazineReply(reply))
        {
            if (!PistolMagazineRequestPending()) CancelMagazineInteractionManual();
            return false;
        }
        const auto outcome = l4d2vr_pistol_reload::SettleGesture(reply, pistolHand);
        if (outcome == l4d2vr_pistol_reload::GestureOutcome::Cycled)
            completeBoltStage("pistol-cycle-confirmed", m_PistolMagazineCycleSuppressInput, true);
        else if (outcome == l4d2vr_pistol_reload::GestureOutcome::RetryCycle)
        {
            if (activeClip <= 0 || (havePistolMagazineState && (pistolMagazineState.chambered & pistolBit) != 0u))
                CancelMagazineInteractionManual();
            else
            {
                m_MagazineInteractionChamberEmpty = true;
                if (!beginBoltStage(activeWeaponId, "pistol-cycle-rejected"))
                    m_MagazineInteractionState = MagazineInteractionManualState::WaitingForBoltGrab;
            }
        }
        else CancelMagazineInteractionManual();
        return false;
    }

    if (m_MagazineInteractionState == MagazineInteractionManualState::WaitingForServerMagazine)
    {
        const bool magazineInputAvailable = IsInputActionFrameAvailable() && IsMagazineGripInputAvailable();
        m_MagazineInteractionTransactionGripHeld = l4d2vr_shell::ShellRemainsHeld(
            m_MagazineInteractionTransactionGripHeld, leftGripDown,
            m_MagazineInteractionQuickReloadMode && !m_MagazineInteractionRetainedMagazineHeld,
            magazineInputAvailable);
        clearNativeClientReloadState("remote-magazine-pending");
        if (m_MagazineInteractionSlapEjectPending)
        {
            // A slap's ejection is in flight: the fresh magazine stays in the hand.
            const bool freshHeld = leftGripDown && HasFreshMagazineInteractionTracking();
            m_MagazineInteractionLeftHandPoseActive.store(freshHeld ? 1u : 0u, std::memory_order_relaxed);
            if (freshHeld)
                setDetachedMagazineWorld(buildFreshHeldMagazineWorldFromLeftHand());
        }
        l4d2vr_remote_mag::Reply reply{};
        int ammoType = -1, replicatedReserve = -1, reserveOffset = -1;
        auto poll = l4d2vr_remote_mag::ClientRequest::Poll::None;
        if (authoritativePistol)
        {
            l4d2vr_pistol_reload::Reply pistolReply{};
            if (!ConsumePistolMagazineReply(pistolReply))
            {
                if (!PistolMagazineRequestPending()) CancelMagazineInteractionManual();
                return false;
            }
            const auto outcome = l4d2vr_pistol_reload::SettleGesture(pistolReply, pistolHand);
            if (outcome == l4d2vr_pistol_reload::GestureOutcome::Cancel ||
                outcome == l4d2vr_pistol_reload::GestureOutcome::Cycled ||
                outcome == l4d2vr_pistol_reload::GestureOutcome::RetryCycle)
            { CancelMagazineInteractionManual(); return false; }
            poll = l4d2vr_remote_mag::ClientRequest::Poll::Result;
            reply.status = pistolReply.status;
            reply.request.action = static_cast<l4d2vr_remote_mag::Action>(pistolReply.request.action);
            reply.clip = pistolReply.result.clip;
            reply.reserve = pistolReply.result.reserve;
            if (pistolReply.status == l4d2vr_pistol_reload::Status::Applied)
            {
                m_MagazineInteractionOneInChamber =
                    (pistolReply.result.state.chambered & pistolBit) != 0u && activeClip > 0;
                m_MagazineInteractionChamberEmpty = !m_MagazineInteractionOneInChamber;
            }
        }
        else
        {
            readClientPrimaryAmmo(ammoType, replicatedReserve, reserveOffset);
            poll = PollRemoteMagazineReply(activeWeaponHandle, activeWeaponIdInt,
                reinterpret_cast<uintptr_t>(localPlayer),
                m_MagazineInteractionSessionGeneration.load(std::memory_order_acquire), activeClip, replicatedReserve, reply);
        }
        if (poll == l4d2vr_remote_mag::ClientRequest::Poll::Waiting) return false;
        m_MagazineInteractionFreshPickupBasisValid = false;
        if (poll != l4d2vr_remote_mag::ClientRequest::Poll::Result || reply.status != l4d2vr_remote_mag::Status::Applied)
        {
            Game::logMsg("[VR][RemoteMagazine][client] action ended poll=%u status=%u",
                static_cast<unsigned>(poll), static_cast<unsigned>(reply.status));
            // Restore native reload after a timeout/backend failure. A rejected
            // insertion leaves the magazine out and lets the player try again.
            if ((!authoritativePistol && !RemoteMagazineProtocolSupported()) || poll != l4d2vr_remote_mag::ClientRequest::Poll::Result ||
                reply.request.action == l4d2vr_remote_mag::Action::Eject) CancelMagazineInteractionManual();
            else if (l4d2vr_remote_mag::RetainsRejectedHeldMagazine(reply.status, reply.request.action,
                m_MagazineInteractionTransactionGripHeld, magazineInputAvailable, leftGripDown,
                m_MagazineInteractionRetainedMagazineHeld, authoritativePistol))
            {
                m_MagazineInteractionState = MagazineInteractionManualState::HoldingFreshMagazine;
                m_MagazineInteractionLeftHandHolding = true;
                m_MagazineInteractionLeftHandPoseActive.store(1, std::memory_order_relaxed);
                if (magazineInputAvailable)
                    m_RetainedMagazineCatchHandLocal = leftControllerPosRelativeToWeapon();
                m_RetainedMagazineInsertGate.Reset();
                m_FreshAmmoInsertGate.Reset();
            }
            else
            {
                m_MagazineInteractionRetainedMagazineHeld = false;
                m_MagazineInteractionState = MagazineInteractionManualState::WaitingForFreshMagazine;
            }
            return false;
        }
        m_MagazineInteractionStartClip = reply.clip;
        m_MagazineInteractionState = MagazineInteractionManualState::WaitingForFreshMagazine;
        if (reply.request.action == l4d2vr_remote_mag::Action::Eject)
        {
            m_MagazineInteractionOldMagazinePulled = true;
            m_MagazineSeats.Eject(reinterpret_cast<uintptr_t>(activeWeapon), activeWeaponHandle,
                activeWeaponIdInt, reply.clip);
            ++m_MagazineEjectSerial;
            if (!authoritativePistol)
            {
                m_MagazineInteractionOneInChamber = l4d2vr_magazine::ChamberReadyAfterEject(
                    m_PhysicalReloadObservedEmpty || m_MagazineInteractionChamberEmpty, reply.clip);
                m_MagazineInteractionChamberEmpty = !m_MagazineInteractionOneInChamber;
            }
            MagazineInteractionPlayClipOutSound(this);
            triggerMagazineInteractionBothHandsHaptic(0.026f, 95.0f, 0.42f, 2);
            // The magazine falls once the host has taken it out. A caught
            // magazine falls when the hand lets go of it instead. A slapped one
            // falls from the well while the hand keeps the fresh magazine.
            if (m_MagazineInteractionSlapEjectPending)
            {
                m_MagazineInteractionSlapEjectPending = false;
                refreshSocketFromPublishedViewmodelBox();
                SpawnDroppedMagazine(m_MagazineInteractionMagazineModelName, m_MagazineInteractionMagazineBoneIndex,
                    m_MagazineInteractionSocketWorld, !MagazineReloadSupportIsLeft(), &m_MagazineInteractionSlapDropVelocity);
                keepFreshMagazineAfterSlap();
            }
            else if (!catchRetainedMagazine(m_MagazineInteractionEjectByHand))
            {
                if (!m_MagazineInteractionEjectByHand) refreshSocketFromPublishedViewmodelBox();
                SpawnDroppedMagazine(m_MagazineInteractionMagazineModelName, m_MagazineInteractionMagazineBoneIndex,
                    m_MagazineInteractionEjectByHand ? m_MagazineInteractionDetachedMagazineWorld : m_MagazineInteractionSocketWorld,
                    m_MagazineInteractionEjectByHand ? MagazineReloadSupportIsLeft() : !MagazineReloadSupportIsLeft());
            }
            Game::logMsg("[VR][RemoteMagazine][client] magazine out weaponId=%d clip=%d reserve=%d",
                activeWeaponIdInt, reply.clip, reply.reserve);
        }
        else
        {
            m_MagazineSeats.Seat(reinterpret_cast<uintptr_t>(activeWeapon), activeWeaponHandle, activeWeaponIdInt);
            m_MagazineInteractionRetainedMagazineHeld = false;
            MagazineInteractionPlayClipInSound(this);
            playMagazineSeatedHaptics();   // 2.0.14 Pavlov seat (was one 26 ms pulse on both hands)
            if (quickReloadShouldAutoBolt())
            {
                if (!beginQuickReloadAutoBoltAnimation("remote-magazine-confirmed"))
                    completeQuickReloadAutoBoltFallback("remote-magazine-confirmed", leftGripDown);
            }
            else if (!beginBoltStage(activeWeaponId, "remote-magazine-confirmed"))
            {
                // A loaded chamber needs no slide stroke. An empty chamber
                // must remain blocked if its slide region is unavailable.
                if (!m_MagazineInteractionChamberEmpty) CancelMagazineInteractionManual();
                else m_MagazineInteractionState = MagazineInteractionManualState::WaitingForBoltGrab;
            }
        }
        return false;
    }

    if (authoritativePistol && havePistolMagazineState && !IsMagazineInteractionManualActive() &&
        (pistolMagazineState.physical & pistolBit) != 0u &&
        ((pistolMagazineState.attached & pistolBit) == 0u || (m_PhysicalReloadObservedEmpty && activeClip > 0)))
    {
        // Restore the host's magazine/chamber state after a weapon or player
        // lifecycle boundary. Do not eject a magazine that is already out.
        MagazineInteractionBoxSnapshot box{};
        float age = -1.0f; bool cached = false;
        if (!getMagazineBoxForAutoEject(box, age, cached)) return false;
        beginMagazineInteractionSession(box);
        m_MagazineInteractionOneInChamber = !m_PhysicalReloadObservedEmpty;
        m_MagazineInteractionChamberEmpty = m_PhysicalReloadObservedEmpty;
        m_MagazineInteractionOldMagazinePulled = (pistolMagazineState.attached & pistolBit) == 0u;
        m_MagazineInteractionState = MagazineInteractionManualState::WaitingForFreshMagazine;
        if (!m_MagazineInteractionOldMagazinePulled && activeClip > 0)
        {
            if (!beginBoltStage(activeWeaponId, "pistol-resume-empty-chamber"))
                m_MagazineInteractionState = MagazineInteractionManualState::WaitingForBoltGrab;
        }
    }

    const bool retainedMagazineChamberEmpty = l4d2vr_shell::ValidHandle(activeWeaponHandle) &&
        m_PhysicalReloadChambers.HasEmptyChamber(reinterpret_cast<uintptr_t>(localPlayer),
            reinterpret_cast<uintptr_t>(activeWeapon), activeWeaponHandle, activeWeaponIdInt);
    if (l4d2vr_magazine::ShouldResumeMagazineCycle(authoritativeMagazine,
            IsMagazineInteractionManualActive(), retainedMagazineChamberEmpty, activeClip))
    {
        MagazineInteractionBoxSnapshot box{};
        if (!GetMagazineInteractionBox(box) || !boxFreshForActiveWeapon(box)) return false;
        beginMagazineInteractionSession(box);
        m_MagazineInteractionOneInChamber = false;
        m_MagazineInteractionChamberEmpty = true;
        if (!beginBoltStage(activeWeaponId, "magazine-resume-empty-chamber"))
            m_MagazineInteractionState = MagazineInteractionManualState::WaitingForBoltGrab;
    }

    if (activeAuthoritativeMagazineBackend && m_MagazineInteractionOldMagazinePulled && activeClip == 0)
    {
        m_MagazineInteractionOneInChamber = false;
        m_MagazineInteractionChamberEmpty = true;
    }
    // Without host transactions the server's clip keeps its rounds while the
    // magazine is out; only the chambered one may be fired.
    if (choreographedNativeReload && !m_MagazineInteractionShotgunShellMode && m_MagazineInteractionOldMagazinePulled &&
        m_MagazineInteractionOneInChamber && activeClip < m_MagazineInteractionStartClip &&
        (m_MagazineInteractionState == MagazineInteractionManualState::WaitingForFreshMagazine ||
            m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazine))
    {
        m_MagazineInteractionOneInChamber = false;
        m_MagazineInteractionChamberEmpty = true;
    }

    if (m_MagazineInteractionState == MagazineInteractionManualState::WaitingForServerShell)
    {
        ApplyMagazineInteractionShotgunClientReloadAbort(activeWeapon, activeWeaponIdInt, "remote-shell-pending");
        const bool shellInputAvailable = IsInputActionFrameAvailable() && IsMagazineGripInputAvailable();
        // 2.0.12: shells are sticky (s12 issue 2d): a shell let go at the port
        // stays in the hand until the host answers, and comes back to the hand
        // if the host refuses it.
        const bool shellHeld = l4d2vr_shell::ShellRemainsHeld(m_MagazineInteractionLeftHandHolding,
            true, m_MagazineInteractionQuickReloadMode, shellInputAvailable);
        m_MagazineInteractionLeftHandHolding = shellHeld;
        m_MagazineInteractionLeftHandPoseActive.store(shellHeld ? 1u : 0u,std::memory_order_relaxed);
        if (shellHeld && shellInputAvailable) updateFreshDetachedMagazineFromLeftHand();
        l4d2vr_shell::Reply reply{};
        int ammoType = -1, replicatedReserve = -1;
        if (MagazineInteractionTryReadValue(activeWeapon, kPrimaryAmmoTypeOffset, ammoType) && ammoType >= 0 && ammoType < 32)
            MagazineInteractionTryReadValue(localPlayer, kAmmoArrayOffset + ammoType * static_cast<int>(sizeof(int)), replicatedReserve);
        const auto poll = PollRemoteShellReply(activeWeaponHandle, activeWeaponIdInt,
            reinterpret_cast<uintptr_t>(localPlayer),
            m_MagazineInteractionSessionGeneration.load(std::memory_order_acquire), activeClip, replicatedReserve, reply);
        if (poll == l4d2vr_shell::ClientRequest::Poll::Waiting) return false;
        m_MagazineInteractionLeftHandHolding = false;
        m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
        m_MagazineInteractionState = MagazineInteractionManualState::WaitingForFreshMagazine;
        if (poll != l4d2vr_shell::ClientRequest::Poll::Result || reply.status != l4d2vr_shell::Status::Applied)
        {
            if (shellHeld && poll == l4d2vr_shell::ClientRequest::Poll::Result && l4d2vr_shell::RetainRejectedShell(reply.status))
            {
                m_ShellRetryContact.Reject(reply.status);
                m_MagazineInteractionState = MagazineInteractionManualState::HoldingFreshMagazine;
                m_MagazineInteractionLeftHandHolding = true;
                m_MagazineInteractionLeftHandPoseActive.store(1u,std::memory_order_relaxed);
                if (shellInputAvailable) updateFreshDetachedMagazineFromLeftHand();
            }
            else
            {
                m_ShellRetryContact.Reset();
                m_MagazineInteractionFreshPickupBasisValid = false;
            }
            Game::logMsg("[VR][RemoteShell][client] insertion ended poll=%u status=%u",
                static_cast<unsigned>(poll), static_cast<unsigned>(reply.status));
            return false;
        }
        m_ShellRetryContact.Reset();
        m_MagazineInteractionFreshPickupBasisValid = false;
        // Both the acknowledgement and Source's replicated ammo must arrive.
        // Remote shell loading never writes predicted client ammunition.
        ++m_MagazineInteractionShotgunShellsLoadedThisSession;
        m_MagazineInteractionShotgunLastInterruptedClip = activeClip;
        m_MagazineInteractionStartClip = activeClip;
        m_MagazineInteractionReloadTriggered = false;
        ApplyMagazineInteractionShotgunClientReloadAbort(activeWeapon, activeWeaponIdInt, "remote-shell-confirmed");
        playMagazineSeatedHaptics();   // 2.0.14 Pavlov seat
        MagazineInteractionPlayClipInSound(this);
        Game::logMsg("[VR][RemoteShell][client] confirmed seq=%u clip=%d reserve=%d", reply.request.sequence, reply.clip, reply.reserve);
        // s12 issue 2a: the input that carried this shell must be let go
        // before a press can count as "finished loading".
        m_ShellConfirmedAt = now;
        m_ShellFinishRequiresRelease = leftGripDown;
        const int maxClip = MagazineInteractionDefaultMaxClip(activeWeaponId, m_MagazineInteractionMagazineModelName);
        if (maxClip > 0 && activeClip >= maxClip && !beginBoltStage(activeWeaponId, "remote-shell-full"))
            CancelMagazineInteractionManual();
        return false;
    }

    // Poll submitted transactions above even during tracking loss. New physical
    // movement below must never use retained controller poses as live input.
    if (!nativeAmmoFallback && m_MagazineInteractionEnabled && activeWeaponUsesPhysicalReload &&
        !HasFreshMagazineInteractionTracking())
    {
        if (m_MagazineInteractionState == MagazineInteractionManualState::HoldingBolt)
        {
            // Reacquisition can jump the controller pose. Require a new grip
            // origin instead of counting that jump as a mechanical stroke.
            // A pump (no spring, it stays where it is) is simply taken again
            // from the new pose while the hand still holds it: a dropout in the
            // middle of a fast rack must not cost the player a re-squeeze.
            const bool pump = MagazineInteractionManualPumpWeapon(this);
            m_ManualPumpStroke.Release();
            m_MagazineInteractionState = MagazineInteractionManualState::WaitingForBoltGrab;
            m_MagazineInteractionLeftHandHolding = false;
            m_MagazineInteractionBoltGrabRequiresGripRelease = !pump;
            m_MagazineInteractionBoltContactActive = false;
            m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
        }
        return false;
    }

    if (IsMagazineInteractionManualActive() &&
        m_MagazineInteractionShotgunShellMode &&
        !activeShotgunManualReloadAvailable)
    {
        CancelMagazineInteractionManual();
        return false;
    }

    if (!IsMagazineInteractionManualActive() &&
        activeShotgunManualReloadAvailable)
    {
        MagazineInteractionBoxSnapshot box{};
        if (GetMagazineInteractionBox(box))
        {
            const float ageSeconds = std::chrono::duration<float>(now - box.publishedAt).count();
            if (ageSeconds <= std::max(0.02f, m_MagazineInteractionStaleSeconds) &&
                MagazineInteractionPublishedBoxMatchesWeapon(box, activeWeaponId))
            {
                beginMagazineInteractionSession(box);
                m_MagazineInteractionState = MagazineInteractionManualState::WaitingForFreshMagazine;
                m_MagazineInteractionLeftHandHolding = false;
                m_MagazineInteractionFreshPickupBasisValid = false;
            }
        }
    }

    if (activePumpNeedsCycle &&
        m_MagazineInteractionWeapon == activeWeapon &&
        (m_MagazineInteractionState == MagazineInteractionManualState::WaitingForFreshMagazine ||
            m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBoltGrab ||
            m_MagazineInteractionState == MagazineInteractionManualState::HoldingBolt))
    {
        if (m_MagazineInteractionState == MagazineInteractionManualState::WaitingForFreshMagazine)
        {
            m_MagazineInteractionChamberEmpty = true;
            m_MagazineInteractionOneInChamber = false;
            if (l4d2vr_magazine::PumpShouldStartAfterShot(activePumpNeedsCycle, activeClip))
            {
                const bool fromLoading = m_ManualPumpShellTakenDuringCycle ||
                    m_MagazineInteractionShotgunShellsLoadedThisSession > 0;
                if (m_ManualPumpShellTakenDuringCycle && m_MagazineInteractionBoltRestValid)
                {
                    // A shell went in (or back to the pouch) while the pump
                    // waited: the pump waits again, where it was left.
                    m_MagazineInteractionState = MagazineInteractionManualState::WaitingForBoltGrab;
                    m_MagazineInteractionLeftHandHolding = false;
                    m_MagazineInteractionBoltContactActive = false;
                    m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
                    m_MagazineInteractionBoltGrabRequiresGripRelease = leftGripDown;
                }
                else if (beginBoltStage(activeWeaponId, "spent-shell-needs-manual-pump"))
                {
                    // The hand that just loaded a shell lets go before it takes
                    // the pump; a support hand already on the gun keeps it
                    // (its trigger, or its grip on the foregrip with
                    // ManualPumpForegripRacks).
                    m_MagazineInteractionBoltGrabRequiresGripRelease = fromLoading && leftGripDown;
                    if (!fromLoading && m_VrHandsTwoHandedGripActive && (leftGripDown || pumpForegripHeld()))
                        beginBoltHoldFromCurrentLeftHand(0.0f,
                            MagazineInteractionResolveBoltGrabPaddingMeters(this) * m_VRScale);
                }
                m_ManualPumpShellTakenDuringCycle = false;
            }
        }
        // Only block once a valid interactive pump pose is available. A model
        // lacking the required bone must not leave the player permanently stuck.
        m_ManualPumpBlockingFire.store(m_MagazineInteractionBoltRestValid, std::memory_order_release);
    }

    const bool shotgunWaitingForPhysicalShell =
        m_MagazineInteractionShotgunShellMode &&
        (m_MagazineInteractionState == MagazineInteractionManualState::WaitingForFreshMagazine ||
            m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazine);
    const bool suppressEmptyShotgunAutoReload =
        shotgunWaitingForPhysicalShell &&
        m_MagazineInteractionSuppressEmptyClipAutoReload &&
        activeClip == 0;
    if (suppressEmptyShotgunAutoReload)
        m_MagazineInteractionChamberEmpty = true;

    if (m_MagazineInteractionState == MagazineInteractionManualState::WaitingForFreshMagazine ||
        m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazine)
    {
        refreshSocketFromPublishedViewmodelBox();
    }
    if (m_MagazineInteractionState == MagazineInteractionManualState::HoldingOldMagazine ||
        m_MagazineInteractionState == MagazineInteractionManualState::WaitingForFreshMagazine ||
        m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazine)
    {
        rebuildInputSocketFromSessionBox();
    }

    if (shotgunWaitingForPhysicalShell &&
        (m_MagazineInteractionShotgunShellsLoadedThisSession > 0 ||
            suppressEmptyShotgunAutoReload))
    {
        ApplyMagazineInteractionShotgunClientReloadAbort(
            activeWeapon,
            static_cast<int>(activeWeaponId),
            suppressEmptyShotgunAutoReload
                ? "shotgun-empty-clip-auto-reload"
                : "shotgun-between-shells");
        if (suppressEmptyShotgunAutoReload)
            stopNativeShellReloadPrediction("shotgun-empty-clip-auto-reload");
    }

    if (m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBackendReload)
    {
        const float elapsed = std::chrono::duration<float>(now - m_MagazineInteractionPostInsertStarted).count();
        const int maxClip = MagazineInteractionDefaultMaxClip(activeWeaponId, m_MagazineInteractionMagazineModelName);
        const bool clipUpdated =
            activeClip > m_MagazineInteractionStartClip ||
            (maxClip > 0 && activeClip >= maxClip && activeClip != m_MagazineInteractionStartClip);
        if ((elapsed >= 0.20f && clipUpdated) || elapsed >= 3.0f)
        {
            // An early physical cycle can finish while Source still reports an
            // empty predicted clip. Clear that temporary observation once the
            // backend supplies ammo, including the full-tube completion path.
            if (m_MagazineInteractionBoltCompletedBeforeBackendReload && activeClip > 0)
            {
                m_PhysicalReloadChambers.Complete(reinterpret_cast<uintptr_t>(activeWeapon));
                m_PhysicalReloadObservedEmpty = false;
            }
            if (m_MagazineInteractionShotgunShellMode)
            {
                m_MagazineInteractionReloadTriggered = false;
                m_MagazineInteractionReloadCommandPending = false;
                m_MagazineInteractionReloadCommandIssued = false;
                m_MagazineInteractionReloadCommandHoldUntil = {};

                if (clipUpdated)
                {
                    ++m_MagazineInteractionShotgunShellsLoadedThisSession;
                    m_MagazineInteractionShotgunLastInterruptedClip = activeClip;
                    ApplyMagazineInteractionShotgunClientReloadAbort(
                        activeWeapon,
                        static_cast<int>(activeWeaponId),
                        "shotgun-shell-loaded");
                    if (!(maxClip > 0 && activeClip >= maxClip))
                        stopNativeShellReloadPrediction("shotgun-shell-loaded");
                }

                if (maxClip > 0 && activeClip >= maxClip)
                {
                    if (!beginBoltStage(activeWeaponId, clipUpdated ? "shotgun-full" : "shotgun-timeout-full"))
                    {
                        const bool suppressLeftInputUntilRelease = leftGripDown;
                        CancelMagazineInteractionManual();
                        if (suppressLeftInputUntilRelease)
                            m_MagazineInteractionSuppressLeftInputUntilRelease = true;
                    }
                    return false;
                }

                if (m_MagazineInteractionBoltCompletedBeforeBackendReload)
                {
                    Game::logMsg(
                        "[VR][MagazineInteraction] shotgun backend reload complete after early physical bolt elapsed=%.3fs clip=%d startClip=%d max=%d updated=%d",
                        elapsed,
                        activeClip,
                        m_MagazineInteractionStartClip,
                        maxClip,
                        clipUpdated ? 1 : 0);
                    const bool suppressLeftInputUntilRelease = leftGripDown;
                    CancelMagazineInteractionManual();
                    if (suppressLeftInputUntilRelease)
                        m_MagazineInteractionSuppressLeftInputUntilRelease = true;
                    return false;
                }

                m_MagazineInteractionState = MagazineInteractionManualState::WaitingForFreshMagazine;
                m_MagazineInteractionLeftHandHolding = false;
                m_MagazineInteractionFreshPickupBasisValid = false;
                m_MagazineInteractionPostInsertStarted = {};
                m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
                if (leftGripDown)
                    m_MagazineInteractionSuppressLeftInputUntilRelease = true;
                return false;
            }

            if (m_MagazineInteractionBoltCompletedBeforeBackendReload)
            {
                Game::logMsg(
                    "[VR][MagazineInteraction] backend reload complete after early physical bolt elapsed=%.3fs clip=%d startClip=%d max=%d updated=%d",
                    elapsed,
                    activeClip,
                    m_MagazineInteractionStartClip,
                    maxClip,
                    clipUpdated ? 1 : 0);
                const bool suppressLeftInputUntilRelease = leftGripDown;
                suppressQuickReloadNativeTail("quick-reload-early-bolt-backend-complete");
                suppressRegularPhysicalReloadNativeTail("regular-reload-early-bolt-backend-complete");
                CancelMagazineInteractionManual();
                if (suppressLeftInputUntilRelease)
                    m_MagazineInteractionSuppressLeftInputUntilRelease = true;
                return false;
            }

            if (quickReloadShouldAutoBolt())
            {
                const char* autoBoltReason = clipUpdated ? "quick-reload-clip-updated" : "quick-reload-backend-timeout";
                if (!beginQuickReloadAutoBoltAnimation(autoBoltReason))
                    completeQuickReloadAutoBoltFallback(autoBoltReason, leftGripDown);
                return false;
            }

            Game::logMsg(
                "[VR][MagazineInteraction] native reload animation skipped; backend reload wait complete elapsed=%.3fs clip=%d startClip=%d max=%d updated=%d; entering bolt stage",
                elapsed,
                activeClip,
                m_MagazineInteractionStartClip,
                maxClip,
                clipUpdated ? 1 : 0);

            suppressRegularPhysicalReloadNativeTail(
                clipUpdated ? "regular-reload-clip-updated" : "regular-reload-backend-timeout");

            if (!beginBoltStage(activeWeaponId, clipUpdated ? "clip-updated" : "backend-timeout"))
            {
                const bool suppressLeftInputUntilRelease = leftGripDown;
                suppressQuickReloadNativeTail(clipUpdated ? "quick-reload-no-bolt-clip-updated" : "quick-reload-no-bolt-backend-timeout");
                CancelMagazineInteractionManual();
                if (suppressLeftInputUntilRelease)
                {
                    m_MagazineInteractionSuppressLeftInputUntilRelease = true;
                    Game::logMsg("[VR][MagazineInteraction] backend reload complete while interaction gesture is still held; suppressing normal reload until release");
                }
            }
        }
        return reloadCommandPending();
    }

    if (m_MagazineInteractionState == MagazineInteractionManualState::AutoBolting)
    {
        refreshBoltFromPublishedViewmodelBox();

        if (!m_MagazineInteractionBoltRestValid ||
            !MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionBoltRestWorld))
        {
            Game::logMsg("[VR][MagazineInteraction] quick reload auto-bolt lost rest pose; completing without visible animation");
            completeQuickReloadAutoBoltFallback("quick-reload-auto-bolt-lost-rest-pose", leftGripDown);
            return false;
        }

        constexpr float kQuickReloadAutoBoltDurationSeconds = 0.38f;
        constexpr float kQuickReloadAutoBoltRearFraction = 0.45f;
        const float elapsed = (m_MagazineInteractionBoltStageStarted.time_since_epoch().count() != 0)
            ? std::chrono::duration<float>(now - m_MagazineInteractionBoltStageStarted).count()
            : 0.0f;
        const float normalized = std::clamp(
            elapsed / std::max(0.05f, kQuickReloadAutoBoltDurationSeconds),
            0.0f,
            1.0f);
        const float requiredPull = std::max(0.001f, m_MagazineInteractionBoltMaxPullDistance);
        float pullDistance = 0.0f;
        if (normalized < kQuickReloadAutoBoltRearFraction)
        {
            pullDistance = requiredPull * (normalized / kQuickReloadAutoBoltRearFraction);
        }
        else
        {
            if (!m_MagazineInteractionBoltReachedRear)
            {
                m_MagazineInteractionBoltReachedRear = true;
                MagazineInteractionPlayBoltSound(this, false);
                triggerMagazineInteractionWeaponHandHaptic(0.024f, 110.0f, 0.38f, 2);
                Game::logMsg(
                    "[VR][MagazineInteraction] quick reload auto-bolt rear threshold reached pull=%.2f elapsed=%.3fs",
                    requiredPull,
                    elapsed);
            }

            const float returnProgress = (normalized - kQuickReloadAutoBoltRearFraction) /
                std::max(0.001f, 1.0f - kQuickReloadAutoBoltRearFraction);
            pullDistance = requiredPull * (1.0f - std::clamp(returnProgress, 0.0f, 1.0f));
        }

        setBoltPullDistance(pullDistance);
        m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);

        if (normalized >= 1.0f)
        {
            m_PhysicalReloadChambers.Complete(reinterpret_cast<uintptr_t>(activeWeapon));
            m_PhysicalReloadObservedEmpty = false;
            setBoltPullDistance(0.0f);
            MagazineInteractionPlayBoltSound(this, true);
            triggerMagazineInteractionWeaponHandHaptic(0.030f, 100.0f, 0.45f, 2);
            Game::logMsg(
                "[VR][MagazineInteraction] quick reload auto-bolt animation complete elapsed=%.3fs clip=%d startClip=%d",
                elapsed,
                activeClip,
                m_MagazineInteractionStartClip);
            const bool suppressLeftInputUntilRelease = leftGripDown;
            suppressQuickReloadNativeTail("quick-reload-auto-bolt-complete");
            CancelMagazineInteractionManual();
            if (suppressLeftInputUntilRelease)
                m_MagazineInteractionSuppressLeftInputUntilRelease = true;
        }
        return false;
    }

    if (m_MagazineInteractionShotgunShellMode &&
        m_MagazineInteractionState == MagazineInteractionManualState::WaitingForFreshMagazine &&
        m_MagazineInteractionShotgunShellsLoadedThisSession > 0 &&
        m_MagazineInteractionShotgunLastInterruptedClip >= 0 &&
        activeClip > m_MagazineInteractionShotgunLastInterruptedClip)
    {
        const int maxClip = MagazineInteractionDefaultMaxClip(activeWeaponId, m_MagazineInteractionMagazineModelName);
        m_MagazineInteractionShotgunLastInterruptedClip = activeClip;
        ApplyMagazineInteractionShotgunClientReloadAbort(
            activeWeapon,
            static_cast<int>(activeWeaponId),
            "shotgun-stray-client-reload");
        stopNativeShellReloadPrediction("regular-release-did-not-stop-shell-reload");
        if (maxClip > 0 && activeClip >= maxClip)
        {
            if (!beginBoltStage(activeWeaponId, "shotgun-full-after-interrupt-fallback"))
                CancelMagazineInteractionManual();
            return false;
        }
    }

    // The waist pouch: shows the spare magazine or shell there and moves it to
    // the off hand on a grip press made at the pouch, never on the gun's bolt,
    // slide or pump. The reach is measured from the hand itself; the wider
    // probe cloud used for gun parts reached the pouch from the slide, so a
    // rack next to the pouch took (and then seated) a fresh magazine.
    // 2.0.12 (Pavlov pouch): what the pouch can give. Shells and magazines
    // come out only while the reserve has rounds (pistols and the magnum are
    // infinite); on plain servers the ejected magazine's rounds are still
    // counted in the clip and come back with the next magazine.
    auto readPouchAmmo = [&](int& pouchReserve, bool& infinite)
    {
        int ammoType = -1, reserve = -1, reserveOffset = -1;
        readClientPrimaryAmmo(ammoType, reserve, reserveOffset);
        // TODO(s12 merge): use l4d2vr_weapon::HasInfiniteReserve (vr_weapon_reserve.h,
        // agent/s12-hud) once merged; same rule: pistol, magnum, sv_infinite_ammo.
        infinite = activeWeaponId == C_WeaponCSBase::WeaponID::PISTOL ||
            activeWeaponId == C_WeaponCSBase::WeaponID::MAGNUM ||
            (m_Game && m_Game->GetConVarIntDirect("sv_infinite_ammo", -1) > 0);
        pouchReserve = std::max(0, reserve);
        if (choreographedNativeReload && !m_MagazineInteractionShotgunShellMode && activeClip > 0)
            pouchReserve += activeClip;
        // An unreadable reserve must not strand the player: treat it as available.
        if (reserve < 0) infinite = true;
    };
    auto updateFreshAmmoPouch = [&](bool allowTake) -> bool
    {
        // 2.0.14 (pavlov layout, Physical): Pavlov's hips are both pouches for
        // the gun in this hand's other hand: the one the support hand reaches,
        // except the hip where the sidearm hangs.
        if (m_HolsterLayout.pavlovHips)
        {
            l4d2vr_holster::BodyFrame pouchFrame{};
            Vector pouchPoint{};
            float pouchDistance = 0.0f;
            const bool pouchValid = GetHolsterBodyFrame(pouchFrame) &&
                l4d2vr_holster::PavlovHipPouch(pouchFrame, m_HolsterLayout, supportPosition,
                    m_PavlovSidearmOnBody.load(std::memory_order_acquire), pouchPoint, pouchDistance);
            if (pouchValid)
            {
                m_PavlovHipPouchPos[0].store(pouchPoint.x, std::memory_order_relaxed);
                m_PavlovHipPouchPos[1].store(pouchPoint.y, std::memory_order_relaxed);
                m_PavlovHipPouchPos[2].store(pouchPoint.z, std::memory_order_relaxed);
            }
            m_PavlovHipPouchValid.store(pouchValid, std::memory_order_release);
        }
        else
        {
            m_PavlovHipPouchValid.store(false, std::memory_order_release);
        }
        const int maxClip = MagazineInteractionDefaultMaxClip(activeWeaponId, m_MagazineInteractionMagazineModelName);
        int pouchReserve = 0;
        bool pouchInfinite = false;
        readPouchAmmo(pouchReserve, pouchInfinite);
        const bool pouchSpare = l4d2vr_reload_rules::ShowPouchSpare(m_MagazineInteractionShotgunShellMode,
            activeClip, maxClip, pouchReserve, pouchInfinite);
        m_PouchSpareAvailable.store(pouchSpare, std::memory_order_release);
        MagazineInteractionBoxSnapshot pickupBox{};
        VrHandMatrix4 pickupMagazineWorld{};
        MagazineInteractionBoxSnapshot freshGrabBox{};
        bool hasPickupBox = false;
        QAngle pickupAngles{};
        if (m_MagazineInteractionSocketValid &&
            MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionSocketWorld) &&
            MagazineInteractionBuildFreshMagazinePickupBox(this, pickupBox, pickupAngles))
        {
            pickupMagazineWorld = MagazineInteractionBuildWorldAtBoxCenter(
                MagazineInteractionBuildBoxWorld(pickupBox),
                m_MagazineInteractionSocketBox,
                pickupBox.origin);
            if (MagazineInteractionMatrixLooksRenderable(pickupMagazineWorld))
            {
                freshGrabBox = MagazineInteractionBuildWorldBoxSnapshotAtCenter(
                    pickupBox,
                    pickupMagazineWorld,
                    pickupBox.origin);
                hasPickupBox = true;
            }
        }
        if (hasPickupBox && pouchSpare)
            setDetachedMagazineWorld(pickupMagazineWorld);
        else
            m_MagazineInteractionFreshMagazineContactActive = false;

        float freshGrabDistance = 999999.0f;
        const float freshGrabRange = MagazineInteractionPouchReachMeters(this) * m_VRScale;
        if (hasPickupBox)
        {
            freshGrabDistance = MagazineInteractionHandPointDistanceSourceUnits(freshGrabBox, supportPosition, this);
            updateGrabHoverContact(
                m_MagazineInteractionFreshMagazineContactActive,
                pouchSpare && freshGrabDistance <= freshGrabRange,
                l4d2vr_grab_hover::Source::Magazine,
                (freshGrabDistance - freshGrabRange) / grabHoverUnitsPerMeter);
        }
        {
            // Pavlov's pouch highlight: within 35 cm of the empty off hand the
            // spare glows brighter, with a tick when it lights up.
            // (2.0.9: no tick here any more; the grab hover ticks once when the
            // hand reaches the spare.)
            const bool spareInReach = hasPickupBox && pouchSpare &&
                freshGrabDistance <= kReloadPouchHighlightMeters * m_VRScale;
            m_ReloadSpareNear.store(spareInReach, std::memory_order_release);
        }
        if (!allowTake || !hasPickupBox)
        {
            if (allowTake && leftGripJustPressed && !hasPickupBox)
                LogMagazineInteractionEvent("fresh %s not taken: the pouch box could not be built (socket valid=%d)",
                    m_MagazineInteractionShotgunShellMode ? "shell" : "magazine", m_MagazineInteractionSocketValid ? 1 : 0);
            return false;
        }

        float boltDistance = FLT_MAX;
        const float boltRange = std::max(0.0f, MagazineInteractionResolveBoltGrabPaddingMeters(this)) * m_VRScale;
        {
            MagazineInteractionBoxSnapshot boltBox{};
            if (getFreshBoltBoxForActiveViewmodel(boltBox))
                boltDistance = MagazineInteractionNearestLeftHandProbeDistanceSourceUnits(
                    boltBox, supportPosition, supportAngles, m_VRScale, this);
        }
        // 2.0.14 (pavlov hips): a holstered item nearer to the hand than the
        // hip pouch (a vest pocket, the sidearm) takes the squeeze instead.
        const bool holsterNearer = m_HolsterLayout.pavlovHips && m_HolsterHoverZone[0] != l4d2vr_holster::Zone::None;
        const bool atPouch = !holsterNearer &&
            l4d2vr_magazine::MayTakeFreshAmmo(freshGrabDistance, freshGrabRange, boltDistance, boltRange, m_VRScale);
        const bool quickFreshAutoGrab = m_MagazineInteractionQuickReloadMode && atPouch;
        if (!quickFreshAutoGrab && !(leftGripJustPressed && atPouch))
        {
            if (leftGripJustPressed)
            {
                const float scale = std::max(0.001f, m_VRScale);
                LogMagazineInteractionEvent(
                    "fresh %s not taken: hand %.3f m from the pouch (range %.3f m), %.3f m from the bolt (range %.3f m)",
                    m_MagazineInteractionShotgunShellMode ? "shell" : "magazine", freshGrabDistance / scale,
                    freshGrabRange / scale, boltDistance < FLT_MAX ? boltDistance / scale : -1.0f, boltRange / scale);
            }
            return false;
        }
        if (!HasFreshMagazineInteractionTracking())
        {
            if (leftGripJustPressed)
                LogMagazineInteractionEvent("fresh %s not taken: off-hand tracking is not fresh",
                    m_MagazineInteractionShotgunShellMode ? "shell" : "magazine");
            return false;
        }
        {
            // Pavlov: one spare per squeeze, only for the gun in the other
            // hand, never with an empty reserve, at most one per 0.15 s
            // (shotguns) / 0.25 s.
            l4d2vr_reload_rules::PouchInput pouch{};
            pouch.pressed = true;
            pouch.gunInOtherHand = !m_ManualInventoryEmptyHandsActive.load(std::memory_order_acquire) &&
                !ChestSlingHolds(reinterpret_cast<uintptr_t>(activeWeapon));
            pouch.shellMode = m_MagazineInteractionShotgunShellMode;
            pouch.clip = activeClip;
            pouch.maxClip = maxClip;
            pouch.reserve = pouchReserve;
            pouch.infiniteReserve = pouchInfinite;
            pouch.secondsSinceLastTake = m_PouchLastTakeAt.time_since_epoch().count() != 0
                ? std::chrono::duration<float>(now - m_PouchLastTakeAt).count() : 1e9f;
            pouch.weaponId = activeWeaponIdInt;
            const auto verdict = l4d2vr_reload_rules::EvaluatePouchTake(pouch);
            if (verdict != l4d2vr_reload_rules::PouchResult::Take)
            {
                if (leftGripJustPressed)
                {
                    LogMagazineInteractionEvent("fresh %s not taken: %s weaponId=%d clip=%d max=%d reserve=%d%s",
                        m_MagazineInteractionShotgunShellMode ? "shell" : "magazine",
                        l4d2vr_reload_rules::PouchResultName(verdict), activeWeaponIdInt, activeClip, maxClip,
                        pouchReserve, pouchInfinite ? " (infinite)" : "");
                    // Pavlov OutOfAmmoSound: a double tick on the empty hand.
                    if (verdict == l4d2vr_reload_rules::PouchResult::NoReserve)
                        triggerMagazineInteractionHaptic(0.012f, 60.0f, 0.30f, 2);
                }
                return false;
            }
        }

        const VrHandMatrix4 controllerWorld = MagazineInteractionBuildViewmodelReprojectedControllerWorld(
            this,
            supportPosition,
            supportForward,
            supportRight,
            supportUp);
        bool usedWristAnchor = false;
        Vector targetHandAnchorWorld{};
        Vector freshHandAnchorLocal{};
        Vector freshCenterLocal{};
        if (!snapFreshMagazineCenterOffsetToLeftHandAnchor(
            controllerWorld,
            usedWristAnchor,
            targetHandAnchorWorld,
            freshHandAnchorLocal,
            freshCenterLocal))
        {
            LogMagazineInteractionEvent("fresh %s not taken: the hand anchor could not be resolved",
                m_MagazineInteractionShotgunShellMode ? "shell" : "magazine");
            return false;
        }
        m_VrHandsTwoHandedGripActive = false;
        m_VrHandsTwoHandedGripWeaponId = 0;
        m_VrHandsTwoHandedGripWeaponTag = 0;
        m_MagazineInteractionState = MagazineInteractionManualState::HoldingFreshMagazine;
        m_MagazineInteractionRetainedMagazineHeld = false;
        m_MagazineInteractionLeftHandHolding = true;
        m_MagazineInteractionFreshGrabbedAt = now;
        m_PouchLastTakeAt = now;
        m_FreshAmmoReleasedAt = {};
        playPavlovSupport(l4d2vr_pavlov_feel::Effect::AmmoGrab);   // 2.0.14 Pavlov AmmoGrab_Haptic
        m_FreshAmmoInsertGate.Reset();
        if (m_MagazineInteractionShotgunShellMode) m_ShellRetryContact.Reset();
        m_MagazineInteractionLeftHandPoseActive.store(1, std::memory_order_relaxed);
        const VrHandMatrix4 snappedFreshMagazineWorld = buildFreshHeldMagazineWorldFromLeftHand();
        setDetachedMagazineWorld(snappedFreshMagazineWorld);
        LogMagazineInteractionEvent("fresh %s taken from the pouch weaponId=%d clip=%d distance=%.3f m range=%.3f m",
            m_MagazineInteractionShotgunShellMode ? "shell" : "magazine", activeWeaponIdInt, activeClip,
            freshGrabDistance / std::max(0.001f, m_VRScale), freshGrabRange / std::max(0.001f, m_VRScale));
        const Vector freshClipOrigin = MagazineInteractionMatrixOrigin(snappedFreshMagazineWorld);
        const Vector freshCenterWorld = MagazineInteractionMatrixPointWorld(
            snappedFreshMagazineWorld,
            freshCenterLocal);
        const Vector freshHandAnchorWorld = MagazineInteractionMatrixPointWorld(
            snappedFreshMagazineWorld,
            freshHandAnchorLocal);
        Game::logMsg(
            "[VR][MagazineInteraction] fresh ammo snapped to calibrated hand grip distance=%.2f range=%.2f calibratedGrip=%d quickAutoGrab=%d wristAnchor=%d clipOrigin=(%.2f %.2f %.2f) visibleCenter=(%.2f %.2f %.2f) handAnchor=(%.2f %.2f %.2f) targetHandAnchor=(%.2f %.2f %.2f) centerLocalOffset=(%.2f %.2f %.2f) centerLocal=(%.2f %.2f %.2f) anchorLocal=(%.2f %.2f %.2f) model=%s; move it into MagazineSocket",
            freshGrabDistance,
            freshGrabRange,
            1,
            quickFreshAutoGrab ? 1 : 0,
            usedWristAnchor ? 1 : 0,
            freshClipOrigin.x,
            freshClipOrigin.y,
            freshClipOrigin.z,
            freshCenterWorld.x,
            freshCenterWorld.y,
            freshCenterWorld.z,
            freshHandAnchorWorld.x,
            freshHandAnchorWorld.y,
            freshHandAnchorWorld.z,
            targetHandAnchorWorld.x,
            targetHandAnchorWorld.y,
            targetHandAnchorWorld.z,
            m_MagazineInteractionHeldMagazineCenterOffsetLocal.x,
            m_MagazineInteractionHeldMagazineCenterOffsetLocal.y,
            m_MagazineInteractionHeldMagazineCenterOffsetLocal.z,
            freshCenterLocal.x,
            freshCenterLocal.y,
            freshCenterLocal.z,
            freshHandAnchorLocal.x,
            freshHandAnchorLocal.y,
            freshHandAnchorLocal.z,
            m_MagazineInteractionMagazineModelName.c_str());
        return true;
    };

    if (m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBoltGrab)
    {
        if (activeAuthoritativeMagazineBackend && m_MagazineInteractionChamberEmpty &&
            !m_MagazineInteractionBoltRestValid)
        {
            // A late render snapshot must not auto-complete an empty reload.
            // Retry acquisition while leaving firing blocked until a real cycle.
            if (m_MagazineInteractionBoltStageStarted.time_since_epoch().count() == 0 ||
                std::chrono::duration<float>(now - m_MagazineInteractionBoltStageStarted).count() >= 1.0f)
            {
                beginBoltStage(activeWeaponId, "remote-magazine-slide-region-retry");
                m_MagazineInteractionBoltStageStarted = now;
            }
            if (!m_MagazineInteractionBoltRestValid) return false;
        }
        refreshBoltFromPublishedViewmodelBox();
        m_MagazineInteractionLeftHandHolding = false;
        m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
        const bool manualPump = m_ManualPumpEnabled && MagazineInteractionWeaponUsesSinglePumpSound(activeWeaponId);
        // A slide or bolt locked open (bLockBolt) stays back until it is taken.
        const bool lockedOpen = !manualPump && !m_MagazineInteractionShotgunShellMode && m_ReloadPavlovTuning &&
            m_MagazineInteractionBoltReachedRear && m_MagazineInteractionBoltLockedOpen;
        if (!manualPump)
            setBoltPullDistance(lockedOpen ? m_MagazineInteractionBoltMaxPullDistance : 0.0f);
        // 2.0.14 Pavlov MagBoltRelease: with the fresh magazine seated, the
        // magazine release button releases the locked slide or bolt.
        if (lockedOpen && l4d2vr_pavlov_feel::MagBoltRelease(m_MagazineReleaseJustPressed, true, true,
                std::max(activeClip, 1), MagazineInteractionWeaponUsesDetachableMagazine(activeWeaponId)) ==
            l4d2vr_pavlov_feel::MagButtonAction::ReleaseBolt)
        {
            LogMagazineInteractionEvent("slide/bolt released by the magazine release button weaponId=%d",
                activeWeaponIdInt);
            completeBoltStage("bolt-release-button", false);
            return m_MagazineInteractionBoltStageBeforeBackendReloadComplete
                ? reloadCommandPending()
                : false;
        }

        if (m_MagazineInteractionBoltGrabRequiresGripRelease)
        {
            if (leftGripDown)
            {
                return m_MagazineInteractionBoltStageBeforeBackendReloadComplete
                    ? reloadCommandPending()
                    : false;
            }

            m_MagazineInteractionBoltGrabRequiresGripRelease = false;
            Game::logMsg("[VR][MagazineInteraction] interaction gesture released after magazine insertion; bolt grab enabled");
        }

        if (!m_MagazineInteractionBoltRestValid)
        {
            m_MagazineInteractionBoltContactActive = false;
            const float elapsed = std::chrono::duration<float>(now - m_MagazineInteractionBoltStageStarted).count();
            if (elapsed >= 2.0f)
            {
                Game::logMsg("[VR][MagazineInteraction] bolt stage lost rest pose; completing reload without physical bolt after %.3fs", elapsed);
                const bool suppressLeftInputUntilRelease = leftGripDown;
                CancelMagazineInteractionManual();
                if (suppressLeftInputUntilRelease)
                    m_MagazineInteractionSuppressLeftInputUntilRelease = true;
            }
            return false;
        }

        MagazineInteractionBoxSnapshot grabBox = m_MagazineInteractionBoltRestBox;
        if (manualPump && MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionBoltWorld))
        {
            // A released fore-end stays where it was pulled. Re-grab its visible
            // position, rather than the closed rest position nine centimetres away.
            grabBox.origin = MagazineInteractionMatrixOrigin(m_MagazineInteractionBoltWorld);
            grabBox.axisX = MagazineInteractionMatrixAxis(m_MagazineInteractionBoltWorld, 0);
            grabBox.axisY = MagazineInteractionMatrixAxis(m_MagazineInteractionBoltWorld, 1);
            grabBox.axisZ = MagazineInteractionMatrixAxis(m_MagazineInteractionBoltWorld, 2);
        }
        const float grabDistance = MagazineInteractionNearestLeftHandProbeDistanceSourceUnits(
            grabBox,
            supportPosition,
            supportAngles,
            m_VRScale,
            this);
        const float grabRange = std::max(0.0f, MagazineInteractionResolveBoltGrabPaddingMeters(this)) * m_VRScale;
        const bool touchingBolt = grabDistance <= grabRange;
        updateGrabHoverContact(
            m_MagazineInteractionBoltContactActive,
            touchingBolt,
            l4d2vr_grab_hover::Source::Bolt,
            (grabDistance - grabRange) / grabHoverUnitsPerMeter);

        // A pump waiting to be cycled leaves the tube open: shells stay at the
        // waist and can be loaded first. Firing used to arm this stage and take
        // the shell display and pickup away until the pump had been cycled.
        // 2.0.12 (s12 issue 2b): every shell-fed gun keeps the pouch while its
        // pump or bolt waits (the SPAS and auto shotgun had none and dead-ended
        // here); the pouch/bolt arbitration (MayTakeFreshAmmo) decides which
        // one a press at the chest takes.
        if (m_MagazineInteractionShotgunShellMode && updateFreshAmmoPouch(true))
        {
            if (manualPump) m_ManualPumpShellTakenDuringCycle = true;
            return false;
        }

        if (leftGripDown || (manualPump && pumpForegripHeld()))
        {
            if (touchingBolt)
            {
                beginBoltHoldFromCurrentLeftHand(grabDistance, grabRange);
            }
            else if (leftGripJustPressed)
            {
                LogMagazineInteractionEvent("bolt grab ignored: hand %.3f m from the bolt (range %.3f m)",
                    grabDistance / std::max(0.001f, m_VRScale), grabRange / std::max(0.001f, m_VRScale));
                Game::logMsg(
                    "[VR][MagazineInteraction] bolt grab ignored; left hand outside bolt box distance=%.2f range=%.2f ent=%d bone=%d model=%s",
                    grabDistance,
                    grabRange,
                    m_MagazineInteractionBoltRestBox.entityIndex,
                    m_MagazineInteractionBoltRestBox.boneIndex,
                    m_MagazineInteractionBoltRestBox.modelName.c_str());
            }
        }
        return m_MagazineInteractionBoltStageBeforeBackendReloadComplete
            ? reloadCommandPending()
            : false;
    }

    if (m_MagazineInteractionState == MagazineInteractionManualState::HoldingBolt)
    {
        if (!m_MagazineInteractionBoltRestValid ||
            !MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionBoltRestWorld))
        {
            Game::logMsg("[VR][MagazineInteraction] bolt hold lost rest pose; canceling bolt hold");
            m_HandleTravelTicker.Release();
            m_HandleSoundTracker.Ungrab();
            m_MagazineInteractionState = m_HkRackBeforeMagazine
                ? MagazineInteractionManualState::WaitingForFreshMagazine
                : MagazineInteractionManualState::WaitingForBoltGrab;
            m_HkRackBeforeMagazine = false;
            m_MagazineInteractionLeftHandHolding = false;
            m_MagazineInteractionBoltGrabRequiresGripRelease =
                leftGripDown && !m_MagazineInteractionShotgunShellMode;
            m_MagazineInteractionBoltContactActive = false;
            m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
            return m_MagazineInteractionBoltStageBeforeBackendReloadComplete
                ? reloadCommandPending()
                : false;
        }

        const float requiredPull = std::max(0.001f, m_MagazineInteractionBoltMaxPullDistance);
        const float returnDistance = std::clamp(
            MagazineInteractionResolveBoltReturnDistanceMeters(this) * m_VRScale,
            0.0f,
            requiredPull);
        const bool holdingManualPump = m_ManualPumpEnabled && MagazineInteractionWeaponUsesSinglePumpSound(activeWeaponId);

        if (!leftGripDown && !(holdingManualPump && pumpForegripHeld()))
        {
            if (m_HkRackBeforeMagazine)
            {
                // 2.0.14 Pavlov bBoltLockManual: racked with the magazine out
                // and let go past the cock point, the handle locks open; let go
                // before it, it runs home. The fresh magazine is next either way.
                m_HkRackBeforeMagazine = false;
                m_HandleTravelTicker.Release();
                const bool ungrabSound = m_HandleSoundTracker.Ungrab();
                m_MagazineInteractionState = MagazineInteractionManualState::WaitingForFreshMagazine;
                m_MagazineInteractionLeftHandHolding = false;
                m_MagazineInteractionBoltContactActive = false;
                m_MagazineInteractionBoltGrabbedAt = {};
                m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
                if (l4d2vr_pavlov_feel::HkRackRelease(m_MagazineInteractionBoltReachedRear, false) ==
                    l4d2vr_pavlov_feel::HkRackResult::LockedOpen)
                {
                    m_HkBoltLockedOpen = true;
                    m_HkBoltLockedWeapon = reinterpret_cast<uintptr_t>(activeWeapon);
                    m_MagazineInteractionBoltLockedOpen = true;
                    setBoltPullDistance(requiredPull);
                    playGameSound(l4d2vr_pavlov_feel::HandleLockSound(activeWeaponIdInt), 0.8f);
                    playPavlovSupport(l4d2vr_pavlov_feel::Effect::GenericTick);
                    LogMagazineInteractionEvent("HK handle locked open with the magazine out weaponId=%d", activeWeaponIdInt);
                }
                else
                {
                    m_MagazineInteractionBoltReachedRear = false;
                    m_MagazineInteractionBoltLockedOpen = false;
                    setBoltPullDistance(0.0f);
                    if (ungrabSound)
                        MagazineInteractionPlayBoltSound(this, true);
                }
                return reloadCommandPending();
            }
            if (holdingManualPump)
            {
                // A pump has no return spring. Keep its position and rear latch
                // so the next grip can finish the forward stroke.
                m_ManualPumpStroke.Release();
                m_MagazineInteractionState = MagazineInteractionManualState::WaitingForBoltGrab;
                m_MagazineInteractionLeftHandHolding = false;
                m_MagazineInteractionBoltGrabRequiresGripRelease = false;
                m_MagazineInteractionBoltContactActive = false;
                m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
                return false;
            }
            if (m_MagazineInteractionBoltReachedRear)
            {
                completeBoltStage("released-after-rear", false);
            }
            else
            {
                // 2.0.14 Pavlov UngrabSound: let go past 0.25 of its travel,
                // the handle is heard running home.
                m_HandleTravelTicker.Release();
                if (m_HandleSoundTracker.Ungrab())
                    MagazineInteractionPlayBoltSound(this, true);
                setBoltPullDistance(0.0f);
                m_MagazineInteractionState = MagazineInteractionManualState::WaitingForBoltGrab;
                m_MagazineInteractionLeftHandHolding = false;
                m_MagazineInteractionBoltGrabRequiresGripRelease = false;
                m_MagazineInteractionBoltGrabbedAt = {};
                m_MagazineInteractionBoltContactActive = false;
                m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
                LogMagazineInteractionEvent("bolt released before the rear threshold pull=%.3f m required=%.3f m",
                    m_MagazineInteractionBoltPullDistance / std::max(0.001f, m_VRScale),
                    requiredPull / std::max(0.001f, m_VRScale));
            }
            return m_MagazineInteractionBoltStageBeforeBackendReloadComplete
                ? reloadCommandPending()
                : false;
        }

        Vector visualAxis = VrHandMath::Normalize(m_MagazineInteractionBoltPullAxisWorld);
        if (visualAxis.Length() <= 0.0001f)
            visualAxis = MagazineInteractionBuildBoltPullAxisWorld(this, m_MagazineInteractionBoltRestBox, m_MagazineInteractionBoltRestWorld);
        if (visualAxis.Length() > 0.0001f)
            m_MagazineInteractionBoltPullAxisWorld = visualAxis;

        Vector inputAxis = VrHandMath::Normalize(m_MagazineInteractionBoltInputAxisWorld);
        if (inputAxis.Length() <= 0.0001f)
            inputAxis = MagazineInteractionBuildBoltInputAxisWorld(this, visualAxis);
        if (inputAxis.Length() > 0.0001f)
            m_MagazineInteractionBoltInputAxisWorld = inputAxis;
        visualAxis = MagazineInteractionAlignBoltVisualAxisToInputAxis(this, visualAxis, inputAxis);
        if (visualAxis.Length() > 0.0001f)
            m_MagazineInteractionBoltPullAxisWorld = visualAxis;

        const Vector handLocal = leftControllerPosRelativeToWeapon();
        if (!l4d2vr_interaction::Finite(handLocal))
            return false;

        if (holdingManualPump)
        {
            // The fore-end follows the hand's motion along the gun between its
            // stops (sideways drift is ignored: only the motion along the gun
            // counts, and the hand stays on the pump until it lets go). It
            // cocks at ManualPumpCockFraction of the travel and chambers when
            // it comes back within ManualPumpChamberFraction of closed.
            if (!m_ManualPumpStroke.Held())
                m_ManualPumpStroke.Grab(m_MagazineInteractionBoltPullDistance, m_MagazineInteractionBoltReachedRear, handLocal.x);
            const l4d2vr_physical::PumpThresholds pumpThresholds = l4d2vr_physical::ResolvePumpThresholds(
                requiredPull, m_ManualPumpCockFraction, m_ManualPumpChamberFraction);
            const unsigned pumpEvents = m_ManualPumpStroke.Update(handLocal.x, pumpThresholds);
            setBoltPullDistance(m_ManualPumpStroke.Pull());
            m_MagazineInteractionLeftHandPoseActive.store(1, std::memory_order_relaxed);
            if ((pumpEvents & l4d2vr_physical::PumpStroke::Cocked) != 0u)
            {
                m_MagazineInteractionBoltReachedRear = true;
                MagazineInteractionPlayBoltSound(this, false);
                // 2.0.14 Pavlov ShotgunPumpPulled: 0.59, 0.25, then the 1.0 click.
                playPavlovSupport(l4d2vr_pavlov_feel::Effect::PumpPulled);
                LogMagazineInteractionEvent("pump cocked pull=%.3f m (cock %.3f m of %.3f m travel)",
                    m_ManualPumpStroke.Peak() / std::max(0.001f, m_VRScale),
                    pumpThresholds.cock / std::max(0.001f, m_VRScale),
                    pumpThresholds.travel / std::max(0.001f, m_VRScale));
            }
            if ((pumpEvents & l4d2vr_physical::PumpStroke::Chambered) != 0u)
            {
                m_ManualPumpStroke.Release();
                LogMagazineInteractionEvent("pump chambered pull=%.3f m (within %.3f m of closed)",
                    m_ManualPumpStroke.Pull() / std::max(0.001f, m_VRScale),
                    pumpThresholds.chamber / std::max(0.001f, m_VRScale));
                completeBoltStage("returned-to-battery", leftGripDown);
            }
            return m_MagazineInteractionBoltStageBeforeBackendReloadComplete
                ? reloadCommandPending()
                : false;
        }

        const float handPullDistance = m_MagazineInteractionBoltGrabStartLeftControllerPosAbs.x - handLocal.x;
        if (!m_MagazineInteractionBoltPullAxisSignLocked)
        {
            const float signLockDistance = std::max(0.10f, 0.006f * m_VRScale);
            if (std::fabs(handPullDistance) >= signLockDistance)
            {
                m_MagazineInteractionBoltPullAxisSignLocked = true;
                Game::logMsg(
                    "[VR][MagazineInteraction] bolt pull input locked visualAxis=(%.2f %.2f %.2f) inputAxis=(%.2f %.2f %.2f) firstProjected=%.2f",
                    visualAxis.x,
                    visualAxis.y,
                    visualAxis.z,
                    inputAxis.x,
                    inputAxis.y,
                    inputAxis.z,
                    handPullDistance);
            }
        }
        const float desiredPull = std::max(
            0.0f,
            m_MagazineInteractionBoltGrabStartPullDistance + handPullDistance);
        setBoltPullDistance(desiredPull);
        m_MagazineInteractionLeftHandPoseActive.store(1, std::memory_order_relaxed);

        // 2.0.14 Pavlov handle (SPEC 4.1): a 10 ms tick every 0.01 of handle
        // input, stronger toward the rear; the open sound once the input
        // passes 0.1, a click at the cock point.
        const l4d2vr_reload_tuning::HandleHaptic handleHaptic =
            l4d2vr_reload_tuning::HandleHapticForWeapon(activeWeaponIdInt);
        const bool pavlovHandle = handleHaptic.enabled || l4d2vr_reload_tuning::IsBoltAction(activeWeaponIdInt);
        if (pavlovHandle)
        {
            const float scale = std::max(0.001f, m_VRScale);
            const float input = l4d2vr_reload_tuning::HandleInput(activeWeaponIdInt,
                m_MagazineInteractionBoltPullDistance / scale);
            float tickAmplitude = 0.0f;
            if (handleHaptic.enabled &&
                m_HandleTravelTicker.Update(input, handleHaptic.minAmp, handleHaptic.maxAmp, tickAmplitude))
                triggerMagazineInteractionHaptic(l4d2vr_pavlov_feel::kHandlePulseSeconds, 0.0f, tickAmplitude, 2);
            const l4d2vr_pavlov_feel::HandleSoundEvents handleSounds = m_HandleSoundTracker.Update(input,
                l4d2vr_reload_tuning::HandleInput(activeWeaponIdInt, requiredPull / scale));
            if (handleSounds.grab)
                MagazineInteractionPlayBoltSound(this, false);
            if (handleSounds.lock)
                playGameSound(l4d2vr_pavlov_feel::HandleLockSound(activeWeaponIdInt), 0.8f);
        }

        if (!m_MagazineInteractionBoltReachedRear &&
            m_MagazineInteractionBoltPullDistance >= requiredPull)
        {
            m_MagazineInteractionBoltReachedRear = true;
            if (!pavlovHandle)
            {
                MagazineInteractionPlayBoltSound(this, false);
                triggerMagazineInteractionHaptic(0.024f, 110.0f, 0.38f, 2);
            }
            else if (l4d2vr_reload_tuning::IsBoltAction(activeWeaponIdInt))
            {
                playPavlovSupport(l4d2vr_pavlov_feel::Effect::BoltTick);   // the bolt is back
            }
            LogMagazineInteractionEvent("bolt rear threshold reached pull=%.3f m required=%.3f m",
                m_MagazineInteractionBoltPullDistance / std::max(0.001f, m_VRScale),
                requiredPull / std::max(0.001f, m_VRScale));
            Game::logMsg(
                "[VR][MagazineInteraction] bolt rear threshold reached pull=%.2f required=%.2f handProjected=%.2f",
                m_MagazineInteractionBoltPullDistance,
                requiredPull,
                handPullDistance);
        }

        if (m_HkRackBeforeMagazine)
        {
            // Pushed home by hand with no magazine: nothing to chamber.
            if (l4d2vr_physical::PumpCycles::StrokeComplete(
                m_MagazineInteractionBoltReachedRear, m_MagazineInteractionBoltPullDistance, returnDistance))
            {
                m_MagazineInteractionBoltReachedRear = false;
                MagazineInteractionPlayBoltSound(this, true);
            }
            return reloadCommandPending();
        }
        if (l4d2vr_physical::PumpCycles::StrokeComplete(
            m_MagazineInteractionBoltReachedRear, m_MagazineInteractionBoltPullDistance, returnDistance))
        {
            completeBoltStage("returned-to-battery", leftGripDown);
        }
        return m_MagazineInteractionBoltStageBeforeBackendReloadComplete
            ? reloadCommandPending()
            : false;
    }

    if (m_MagazineInteractionState == MagazineInteractionManualState::WaitingForFreshMagazine)
    {
        m_MagazineInteractionOldMagazineContactActive = false;
        m_MagazineInteractionLeftHandHolding = false;
        m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
        // 2.0.12 (s12 issue 2a/2.2): the pouch first. A press at the pouch
        // takes the next shell; only a fresh press that is not a take (and not
        // the input still held from the last shell) arms the bolt or pump.
        if (!leftGripDown) m_ShellFinishRequiresRelease = false;
        if (updateFreshAmmoPouch(true))
            return reloadCommandPending();
        // 2.0.14 Pavlov bBoltLockManual (MP5, military sniper): with the
        // magazine out and the chamber empty, the handle can be racked and
        // locked open before the fresh magazine goes in.
        if (m_HkBoltLockedOpen)
            refreshBoltFromPublishedViewmodelBox();
        else if (!m_MagazineInteractionShotgunShellMode && m_ReloadPavlovTuning && m_MagazineInteractionChamberEmpty &&
            l4d2vr_reload_tuning::LocksOpenOnManualRack(activeWeaponIdInt) && leftGripJustPressed)
        {
            MagazineInteractionBoxSnapshot hkBoltBox{};
            if (getFreshBoltBoxForActiveViewmodel(hkBoltBox))
            {
                const float grabDistance = MagazineInteractionNearestLeftHandProbeDistanceSourceUnits(
                    hkBoltBox, supportPosition, supportAngles, m_VRScale, this);
                const float grabRange = std::max(0.0f, MagazineInteractionResolveBoltGrabPaddingMeters(this)) * m_VRScale;
                if (grabDistance <= grabRange && beginBoltStage(activeWeaponId, "hk-rack-magazine-out"))
                {
                    m_HkRackBeforeMagazine = true;
                    beginBoltHoldFromCurrentLeftHand(grabDistance, grabRange);
                    return reloadCommandPending();
                }
            }
        }
        const uint64_t msSinceShellConfirm = m_ShellConfirmedAt.time_since_epoch().count() != 0
            ? static_cast<uint64_t>(std::max(0.0f, std::chrono::duration<float>(now - m_ShellConfirmedAt).count()) * 1000.0f)
            : UINT64_MAX;
        if (l4d2vr_reload_rules::MayFinishShotgunLoading(m_MagazineInteractionShotgunShellMode,
                m_MagazineInteractionChamberEmpty, activeClip, m_MagazineInteractionShotgunShellsLoadedThisSession,
                leftGripJustPressed,
                m_ManualPumpEnabled && MagazineInteractionWeaponUsesSinglePumpSound(activeWeaponId) && pumpForegripHeld(),
                m_ShellFinishRequiresRelease, msSinceShellConfirm))
        {
            MagazineInteractionBoxSnapshot boltBox{};
            if (getFreshBoltBoxForActiveViewmodel(boltBox))
            {
                const float grabDistance = MagazineInteractionNearestLeftHandProbeDistanceSourceUnits(
                    boltBox,
                    supportPosition,
                    supportAngles,
                    m_VRScale,
                    this);
                const float grabRange = std::max(0.0f, MagazineInteractionResolveBoltGrabPaddingMeters(this)) * m_VRScale;
                if (grabDistance <= grabRange)
                {
                    if (beginBoltStage(activeWeaponId, "shotgun-player-finished-loading"))
                        beginBoltHoldFromCurrentLeftHand(grabDistance, grabRange);
                    return false;
                }
            }
        }
        return reloadCommandPending();
    }

    if (m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazine)
    {
        if (m_HkBoltLockedOpen)
            refreshBoltFromPublishedViewmodelBox();
        const float freshGrabAgeSeconds =
            (m_MagazineInteractionFreshGrabbedAt.time_since_epoch().count() != 0)
            ? std::chrono::duration<float>(now - m_MagazineInteractionFreshGrabbedAt).count()
            : 999.0f;
        const bool quickReloadKeepsFreshMagazineAttached =
            m_MagazineInteractionQuickReloadMode && !m_MagazineInteractionRetainedMagazineHeld;
        // 2.0.12 (s12 issue 2d, G8): a taken spare is sticky (Pavlov: the
        // round stays in the hand). A tap no longer loses it 0.2 s later; it
        // goes when it is inserted, when the input is pressed again away from
        // the port, or after it was let go for 3 s. Let go at the port, it
        // goes in. A caught old magazine still falls when let go.
        if (leftGripDown) m_FreshAmmoReleasedAt = {};
        else if (m_FreshAmmoReleasedAt.time_since_epoch().count() == 0) m_FreshAmmoReleasedAt = now;
        const float freshReleasedSeconds = m_FreshAmmoReleasedAt.time_since_epoch().count() != 0
            ? std::chrono::duration<float>(now - m_FreshAmmoReleasedAt).count() : 0.0f;
        const auto heldVerdict = quickReloadKeepsFreshMagazineAttached ? l4d2vr_reload_rules::HeldSpare::Keep :
            l4d2vr_reload_rules::EvaluateHeldSpare(m_MagazineInteractionRetainedMagazineHeld, leftGripDown,
                leftGripJustPressed, freshGrabAgeSeconds, freshReleasedSeconds,
                !m_MagazineInteractionRetainedMagazineHeld && detachedMagazineFitsSocket());
        if (heldVerdict != l4d2vr_reload_rules::HeldSpare::Keep)
        {
            if (heldVerdict == l4d2vr_reload_rules::HeldSpare::DropSecondPress)
                m_MagazineInteractionSuppressLeftInputUntilRelease = true; // the press that dropped it takes nothing
            // A caught old magazine falls with the hand's motion when let go.
            if (m_MagazineInteractionRetainedMagazineHeld)
                SpawnDroppedMagazine(m_MagazineInteractionMagazineModelName, m_MagazineInteractionMagazineBoneIndex,
                    m_MagazineInteractionDetachedMagazineWorld, MagazineReloadSupportIsLeft());
            m_MagazineInteractionState = MagazineInteractionManualState::WaitingForFreshMagazine;
            m_MagazineInteractionRetainedMagazineHeld = false;
            m_MagazineInteractionLeftHandHolding = false;
            m_MagazineInteractionFreshPickupBasisValid = false;
            if (m_MagazineInteractionShotgunShellMode) m_ShellRetryContact.Reset();
            m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
            LogMagazineInteractionEvent("fresh %s dropped before insertion age=%.2fs (%s)",
                m_MagazineInteractionShotgunShellMode ? "shell" : "magazine", freshGrabAgeSeconds,
                heldVerdict == l4d2vr_reload_rules::HeldSpare::DropSecondPress ? "pressed again away from the port" :
                heldVerdict == l4d2vr_reload_rules::HeldSpare::DropReleasedTooLong ? "let go for 3 s" : "let go");
            return reloadCommandPending();
        }

        const int maxClip = MagazineInteractionDefaultMaxClip(activeWeaponId, m_MagazineInteractionMagazineModelName);
        if (m_MagazineInteractionShotgunShellMode && maxClip > 0 && activeClip >= maxClip)
        {
            m_MagazineInteractionState = MagazineInteractionManualState::WaitingForFreshMagazine;
            m_MagazineInteractionLeftHandHolding = false;
            m_MagazineInteractionFreshPickupBasisValid = false;
            m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
            if (leftGripDown)
                m_MagazineInteractionSuppressLeftInputUntilRelease = true;
            return false;
        }

        m_MagazineInteractionLeftHandPoseActive.store(1, std::memory_order_relaxed);
        updateFreshDetachedMagazineFromLeftHand();
        const bool fitsSocket = detachedMagazineFitsSocket();
        // 2.0.14 Pavlov MagSlide: the magazine hand feels the magazine enter the
        // well's capture bounds and again half way in (detachable magazines).
        if (!m_MagazineInteractionShotgunShellMode && m_MagazineInteractionFitValid &&
            MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionFitSocketWorld) &&
            MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionDetachedMagazineWorld))
        {
            const Vector heldCenter = MagazineInteractionMatrixPointWorld(m_MagazineInteractionDetachedMagazineWorld,
                MagazineInteractionBoxCenterLocal(m_MagazineInteractionSocketBox));
            const Vector wellCenter = MagazineInteractionMatrixPointWorld(m_MagazineInteractionFitSocketWorld,
                MagazineInteractionBoxCenterLocal(m_MagazineInteractionFitSocketBox));
            const l4d2vr_pavlov_feel::MagazineSlideEvents slide = m_MagazineSlideCue.Update(
                (heldCenter - wellCenter).Length() / std::max(0.001f, m_VRScale),
                l4d2vr_reload_tuning::SlotLateralBoundMeters(activeWeaponIdInt));
            if ((slide.start || slide.half) && !fitsSocket)
                playPavlovSupport(l4d2vr_pavlov_feel::Effect::MagSlide);
        }
        // Taken with the hand already at the gun, fresh ammo seats only after
        // it has been outside the well or port once (updated every frame).
        const bool freshGateOpen = m_MagazineInteractionRetainedMagazineHeld || m_FreshAmmoInsertGate.Update(fitsSocket);
        if (m_MagazineInteractionShotgunShellMode && !m_ShellRetryContact.Allows(fitsSocket)) return false;
        // Pavlov SlapReinsertTime: the fresh magazine seats a moment after a slap.
        if (fitsSocket && m_MagazineInteractionSlapAt.time_since_epoch().count() != 0 &&
            !l4d2vr_mag_slap::MayReinsert(std::chrono::duration<float>(now - m_MagazineInteractionSlapAt).count(),
                m_MagazineInteractionSlapReinsertSeconds))
            return reloadCommandPending();
        if (m_MagazineInteractionRetainedMagazineHeld)
        {
            // Catching while the hand is still under the well must not insert
            // the old magazine immediately. Withdraw it, then return it.
            if (m_RetainedMagazineHandPulled)
            {
                // A magazine the hand pulled out goes back in when it was
                // pulled clear (6 cm out along the well) and is then pushed
                // back in (3 cm from the furthest point), never while it is
                // still being pulled out. (The well catches a magazine a long
                // way out, so leaving its catch zone is no test.)
                if (!inputSocketValid)
                    rebuildInputSocketFromSessionBox();
                const MagazineInteractionBoxSnapshot& depthBox = inputSocketValid ? inputSocketBox : m_MagazineInteractionSocketBox;
                const VrHandMatrix4& depthWorld = inputSocketValid ? inputSocketWorld : m_MagazineInteractionSocketWorld;
                const Vector centerLocal = MagazineInteractionBoxCenterLocal(depthBox);
                const Vector held = MagazineInteractionMatrixPointWorld(m_MagazineInteractionDetachedMagazineWorld, centerLocal);
                const Vector socket = MagazineInteractionMatrixPointWorld(depthWorld, centerLocal);
                l4d2vr_mag_slap::Vec3 outward{};
                if (!l4d2vr_mag_slap::OutwardAxis(MagazineSlapBox(depthBox),
                        MagazineSlapVec(m_MagazineInteractionMagazineInsertionAxisLocal), outward))
                    return false;
                const float depth = DotProduct(held - socket, MagazineSlapVector(outward));
                if (!std::isfinite(depth))
                    return false;
                m_RetainedPullMaxDepth = std::max(m_RetainedPullMaxDepth, depth);
                const bool pulledClear = m_RetainedPullMaxDepth >= 0.06f * m_VRScale;
                const bool pushedBack = depth <= m_RetainedPullMaxDepth - 0.03f * m_VRScale;
                if (!(fitsSocket && pulledClear && pushedBack)) return false;
            }
            else
            {
                const float travel = (leftControllerPosRelativeToWeapon() - m_RetainedMagazineCatchHandLocal).Length();
                const float required = std::max(0.03f, m_MagazineInteractionPullTriggerMeters) * m_VRScale;
                if (!m_RetainedMagazineInsertGate.Update(fitsSocket, travel, required)) return false;
            }
        }
        else if (!freshGateOpen)
        {
            return reloadCommandPending();
        }
        if (fitsSocket)
        {
            if (RemoteShellRequestPending() || RemoteMagazineRequestPending()) return false;
            {
                // Where the spare was when it went in, for the self-test and diagnostics.
                const Vector held = MagazineInteractionMatrixPointWorld(m_MagazineInteractionDetachedMagazineWorld,
                    MagazineInteractionBoxCenterLocal(m_MagazineInteractionSocketBox));
                const Vector hand = supportPosition;
                LogMagazineInteractionEvent("fresh %s fits: %.3f m from the %s centre, held centre (%.1f %.1f %.1f) hand (%.1f %.1f %.1f) %.2fs after taking it",
                    m_MagazineInteractionShotgunShellMode ? "shell" : "magazine", m_MagazineInteractionFitDistance,
                    m_MagazineInteractionShotgunShellMode ? "port" : "well", held.x, held.y, held.z, hand.x, hand.y, hand.z,
                    freshGrabAgeSeconds);
            }
            if (choreographedNativeReload)
            {
                m_MagazineInteractionFreshMagazineContactActive = false;
                playMagazineSeatedHaptics();   // 2.0.14 Pavlov seat
                MagazineInteractionPlayClipInSound(this);
                m_MagazineSeats.Seat(reinterpret_cast<uintptr_t>(activeWeapon), activeWeaponHandle, activeWeaponIdInt);
                // The stock reload is the refill: it runs only once the fresh
                // magazine (or shell) is in, never at the ejection or a rack.
                m_MagazineInteractionReleaseResumed = false;
                m_MagazineInteractionStartClip = activeClip;
                startImmediateReloadCommand(m_MagazineInteractionShotgunShellMode
                    ? "shotgun-shell-inserted" : "magazine-inserted");
                m_MagazineInteractionLeftHandHolding = false;
                m_MagazineInteractionPostInsertStarted = now;
                m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
                const bool quickAutoBoltAfterBackend = quickReloadShouldAutoBolt();
                const bool boltArmedBeforeBackend = !quickAutoBoltAfterBackend &&
                    !m_MagazineInteractionShotgunShellMode &&
                    beginBoltStage(activeWeaponId, "magazine-inserted-backend-pending", true);
                if (!boltArmedBeforeBackend)
                    m_MagazineInteractionState = MagazineInteractionManualState::WaitingForBackendReload;
                LogMagazineInteractionEvent("fresh %s inserted; stock reload queued clip=%d boltArmed=%d",
                    m_MagazineInteractionShotgunShellMode ? "shell" : "magazine", activeClip, boltArmedBeforeBackend ? 1 : 0);
                Game::logMsg("[VR][MagazineInteraction] fresh %s inserted; native backend reload clip=%d startClip=%d boltArmed=%d",
                    m_MagazineInteractionShotgunShellMode ? "shell" : "magazine", activeClip,
                    m_MagazineInteractionStartClip, boltArmedBeforeBackend ? 1 : 0);
                return reloadCommandPending();
            }
            if (m_MagazineInteractionShotgunShellMode)
            {
                captureShotgunStableSocketCapture("shell-insert-request");
                int ammoType = -1, reserve = -1, reserveOffset = -1;
                const bool ammoRead = readClientPrimaryAmmo(ammoType, reserve, reserveOffset);
                if (ammoRead && BeginRemoteShellRequest(activeWeaponHandle, activeWeaponIdInt, activeClip, reserve,
                    reinterpret_cast<uintptr_t>(localPlayer),
                    m_MagazineInteractionSessionGeneration.load(std::memory_order_acquire)))
                {
                    m_MagazineInteractionState = MagazineInteractionManualState::WaitingForServerShell;
                    m_MagazineInteractionLeftHandHolding = l4d2vr_shell::ShellRemainsHeld(
                        m_MagazineInteractionLeftHandHolding, true, m_MagazineInteractionQuickReloadMode);
                    m_MagazineInteractionLeftHandPoseActive.store(m_MagazineInteractionLeftHandHolding ? 1u : 0u,
                        std::memory_order_relaxed);
                }
                else
                {
                    static uint64_t lastLogAt = 0u;
                    const uint64_t logAt = GetTickCount64();
                    if (logAt - lastLogAt >= 1000u)
                    {
                        lastLogAt = logAt;
                        LogMagazineInteractionEvent("shell at the port but the request could not start ammoRead=%d reserve=%d handleValid=%d command=%d controlReady=%d supported=%d",
                            ammoRead ? 1 : 0, reserve, l4d2vr_shell::ValidHandle(activeWeaponHandle) ? 1 : 0,
                            m_CurrentPredictedHitFeedbackCmdNumber, m_FirstPersonControlReady.load(std::memory_order_acquire) ? 1 : 0,
                            RemoteShellProtocolSupported() ? 1 : 0);
                        Game::logMsg("[VR][ShellInsert][client] request deferred ammoRead=%d ammoType=%d reserve=%d handleValid=%d command=%d controlReady=%d supported=%d",
                            ammoRead ? 1 : 0, ammoType, reserve, l4d2vr_shell::ValidHandle(activeWeaponHandle) ? 1 : 0,
                            m_CurrentPredictedHitFeedbackCmdNumber, m_FirstPersonControlReady.load(std::memory_order_acquire) ? 1 : 0,
                            RemoteShellProtocolSupported() ? 1 : 0);
                    }
                }
                return false;
            }
            if (activeAuthoritativeMagazineBackend && !m_MagazineInteractionShotgunShellMode)
            {
                beginRemoteMagazineAction(m_MagazineInteractionRetainedMagazineHeld
                    ? l4d2vr_remote_mag::Action::Reinsert : l4d2vr_remote_mag::Action::Insert);
                return false;
            }

            m_MagazineSeats.Seat(reinterpret_cast<uintptr_t>(activeWeapon), activeWeaponHandle, activeWeaponIdInt);
            CancelMagazineInteractionManual();
            return false;
        }
        return reloadCommandPending();
    }

    if (m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazineForSlap)
    {
        if (!leftGripDown)
        {
            // Letting go puts the fresh magazine back in the pouch; nothing changed.
            // A hand that relaxes for a moment mid-swing keeps it (and may still slap).
            if (m_MagazineSlapReleasedAt.time_since_epoch().count() == 0)
                m_MagazineSlapReleasedAt = now;
            if (std::chrono::duration<float>(now - m_MagazineSlapReleasedAt).count() >= l4d2vr_mag_slap::kReleaseGraceSeconds)
            {
                Game::logMsg("[VR][MagazineSlap] fresh magazine returned to the pouch; old magazine still seated");
                CancelMagazineInteractionManual();
                return false;
            }
        }
        else
        {
            m_MagazineSlapReleasedAt = {};
        }
        l4d2vr_mag_slap::Params slap{};
        if (!MagazineInteractionSlapParams(this, activeWeaponIdInt, slap) ||
            !(activeAuthoritativeMagazineBackend || choreographedNativeReload))
        {
            CancelMagazineInteractionManual();
            m_MagazineInteractionSuppressLeftInputUntilRelease = true;
            return false;
        }
        refreshSocketFromPublishedViewmodelBox();
        rebuildInputSocketFromSessionBox();
        m_MagazineInteractionLeftHandPoseActive.store(1, std::memory_order_relaxed);
        const VrHandMatrix4 heldWorld = buildFreshHeldMagazineWorldFromLeftHand();
        setDetachedMagazineWorld(heldWorld);
        const Vector gunHandVelocity = m_DroppedMagazineHandVelocity[slapGunHandIndex];

        // Tactical reload on guns with a release button: pressing it while the
        // fresh magazine is held drops the old one the same way.
        if (releaseButtonRequired && m_MagazineReleaseJustPressed)
            return performMagazineSlap("release-button-tactical", gunHandVelocity, slap);

        const MagazineInteractionBoxSnapshot& seatedBox = inputSocketValid ? inputSocketBox : m_MagazineInteractionSocketBox;
        if (!MagazineInteractionMatrixLooksRenderable(heldWorld))
            return false;
        const l4d2vr_mag_slap::Box seated = MagazineSlapBox(seatedBox);
        const l4d2vr_mag_slap::Box held = MagazineSlapBoxAt(heldWorld, m_MagazineInteractionSocketBox);
        l4d2vr_mag_slap::Vec3 outward{};
        if (!l4d2vr_mag_slap::OutwardAxis(seated, MagazineSlapVec(m_MagazineInteractionMagazineInsertionAxisLocal), outward))
            return false;
        const float unitsPerMeter = std::max(0.001f, m_VRScale);
        const float gapMeters = l4d2vr_mag_slap::Gap(seated, held) / unitsPerMeter;
        m_MagazineSlapSeatedCenter = MagazineSlapVector(l4d2vr_mag_slap::Center(seated));
        m_MagazineSlapHeldCenter = MagazineSlapVector(l4d2vr_mag_slap::Center(held));
        m_MagazineSlapCentersAtMs = GetTickCount64();
        const l4d2vr_mag_slap::PhysicsParams physics = l4d2vr_mag_slap::Physical(slap);

        // Strike velocity estimates, all the spare relative to the gun so
        // walking and stick turns never count: the held box's own motion
        // against the seated magazine since the last frame (what the sweep
        // moves), the runtime's hand velocities, and the hands' tracked
        // positions since the last frame.
        const bool supportIsLeft = MagazineReloadSupportIsLeft();
        const TrackedDevicePoseData& supportPose = supportIsLeft ? m_LeftControllerPose : m_RightControllerPose;
        const TrackedDevicePoseData& gunPose = supportIsLeft ? m_RightControllerPose : m_LeftControllerPose;
        l4d2vr_mag_slap::Vec3 strikes[3];
        int strikeCount = 0;
        strikes[strikeCount++] = l4d2vr_mag_slap::RelativeVelocity(
            MagazineSlapVec(supportPose.TrackedDeviceVel), MagazineSlapVec(gunPose.TrackedDeviceVel), m_RotationOffset);
        {
            const float dt = m_MagazineSlapPrevAt.time_since_epoch().count() != 0
                ? std::chrono::duration<float>(now - m_MagazineSlapPrevAt).count() : 0.0f;
            const l4d2vr_mag_slap::Vec3 relative = l4d2vr_mag_slap::RelativeOrigin(seated, held);
            if (m_MagazineSlapPrevTrackingValid && dt >= 0.002f && dt <= 0.1f)
            {
                const Vector moved = (supportPose.TrackedDevicePos - m_MagazineSlapPrevSupportTracking) -
                    (gunPose.TrackedDevicePos - m_MagazineSlapPrevGunTracking);
                strikes[strikeCount++] = l4d2vr_mag_slap::RotateYaw(MagazineSlapVec(moved * (1.0f / dt)), m_RotationOffset);
                if (m_MagazineSlapPrevHeldValid)
                {
                    const l4d2vr_mag_slap::Vec3 local = l4d2vr_mag_slap::Scale(
                        l4d2vr_mag_slap::Sub(relative, m_MagazineSlapPrevHeldRel), 1.0f / (dt * unitsPerMeter));
                    strikes[strikeCount++] = l4d2vr_mag_slap::Add(l4d2vr_mag_slap::Scale(seated.axisX, local.x),
                        l4d2vr_mag_slap::Add(l4d2vr_mag_slap::Scale(seated.axisY, local.y),
                            l4d2vr_mag_slap::Scale(seated.axisZ, local.z)));
                }
            }
            if (!m_MagazineSlapPrevTrackingValid || dt >= 0.002f)
            {
                m_MagazineSlapPrevSupportTracking = supportPose.TrackedDevicePos;
                m_MagazineSlapPrevGunTracking = gunPose.TrackedDevicePos;
                m_MagazineSlapPrevAt = now;
                m_MagazineSlapPrevTrackingValid = true;
                m_MagazineSlapPrevHeldRel = relative;
                m_MagazineSlapPrevHeldValid = l4d2vr_mag_slap::Finite(relative);
            }
        }
        const float slapClock = std::chrono::duration<float>(now - m_MagazineInteractionFreshGrabbedAt).count();
        const l4d2vr_mag_slap::Collider::Outcome result = m_MagazineSlapCollider.Update(physics, slapClock,
            seated, held, strikes, strikeCount, outward, MagazineSlapVec(gunForward), unitsPerMeter);
        // A light tick when the magazines touch, a strong one for the slap.
        updateMagazineInteractionContactHaptic(
            m_MagazineInteractionOldMagazineContactActive,
            result.touching || result.contactBegan,
            0.012f,
            150.0f,
            0.22f);
        if (result.touching && l4d2vr_mag_slap::Length(result.clampOffset) > 0.0f)
        {
            // Below the threshold the spare rests on the old magazine instead of
            // passing through it.
            VrHandMatrix4 clamped = heldWorld;
            const Vector origin = MagazineInteractionMatrixOrigin(heldWorld) + MagazineSlapVector(result.clampOffset);
            VrHandMath::Set(clamped, 0, 3, origin.x);
            VrHandMath::Set(clamped, 1, 3, origin.y);
            VrHandMath::Set(clamped, 2, 3, origin.z);
            setDetachedMagazineWorld(clamped);
        }
        if (result.contactBegan)
        {
            // Every strike estimate at the touch (diagnostics): runtime velocity,
            // tracked positions, the held box against the seated one.
            const l4d2vr_mag_slap::Vec3 rel = l4d2vr_mag_slap::RelativeOrigin(seated, held);
            Game::logMsg("[VR][MagazineSlap] touch: estimates (%.2f %.2f %.2f) (%.2f %.2f %.2f) (%.2f %.2f %.2f) m/s, spare at (%.3f %.3f %.3f) m in the old magazine's frame",
                strikes[0].x, strikes[0].y, strikes[0].z,
                strikeCount > 1 ? strikes[1].x : 0.0f, strikeCount > 1 ? strikes[1].y : 0.0f, strikeCount > 1 ? strikes[1].z : 0.0f,
                strikeCount > 2 ? strikes[2].x : 0.0f, strikeCount > 2 ? strikes[2].y : 0.0f, strikeCount > 2 ? strikes[2].z : 0.0f,
                rel.x / unitsPerMeter, rel.y / unitsPerMeter, rel.z / unitsPerMeter);
        }
        if (result.contactBegan && !result.hit)
        {
            m_MagazineSlapNearMissSerial.fetch_add(1u, std::memory_order_acq_rel);
            if (m_MagazineSlapNearMissLogAt.time_since_epoch().count() == 0 ||
                std::chrono::duration<float>(now - m_MagazineSlapNearMissLogAt).count() >= 0.5f)
            {
                m_MagazineSlapNearMissLogAt = now;
                Game::logMsg(
                    "[VR][MagazineSlap] the spare hit the old magazine without a slap: closing %.2f m/s, %.2f m/s along its release (needs %.2f), into-well %.2f (max %.2f), face normal (%.2f %.2f %.2f)",
                    result.impulse.approach, result.impulse.release, physics.releaseSpeedMetersPerSecond,
                    result.impulse.intoWell, physics.maxIntoWellDot, result.normal.x, result.normal.y, result.normal.z);
            }
        }
        if (!result.hit)
            return false;
        Game::logMsg(
            "[VR][MagazineSlap] slap weaponId=%d closing %.2f m/s, %.2f m/s along its release (needs %.2f) into-well=%.2f face normal (%.2f %.2f %.2f) release (%.2f %.2f %.2f) gap=%.3f m outward=(%.2f %.2f %.2f)",
            activeWeaponIdInt, result.impulse.approach, result.impulse.release, physics.releaseSpeedMetersPerSecond,
            result.impulse.intoWell, result.normal.x, result.normal.y, result.normal.z,
            result.impulse.releaseDirection.x, result.impulse.releaseDirection.y, result.impulse.releaseDirection.z,
            gapMeters, outward.x, outward.y, outward.z);
        // The old magazine leaves with the gun's motion plus most of what the
        // strike gave it along its release direction, then falls.
        const float flySpeed = std::max(0.6f, 0.8f * result.impulse.release);
        return performMagazineSlap("slap",
            gunHandVelocity + MagazineSlapVector(result.impulse.releaseDirection) * (flySpeed * m_VRScale), slap);
    }

    if (m_MagazineInteractionState == MagazineInteractionManualState::HoldingOldMagazine)
    {
        if (!leftGripDown)
        {
            if (m_MagazineInteractionOldMagazinePulled ||
                m_MagazineInteractionReloadTriggered)
            {
                m_MagazineInteractionState = MagazineInteractionManualState::WaitingForFreshMagazine;
                m_MagazineInteractionLeftHandHolding = false;
                m_MagazineInteractionFreshPickupBasisValid = false;
                m_MagazineInteractionLeftHandPoseActive.store(0, std::memory_order_relaxed);
                // Letting go of the pulled magazine drops it with the hand's motion.
                SpawnDroppedMagazine(m_MagazineInteractionMagazineModelName, m_MagazineInteractionMagazineBoneIndex,
                    m_MagazineInteractionDetachedMagazineWorld, MagazineReloadSupportIsLeft());
                Game::logMsg("[VR][MagazineInteraction] pulled old magazine released; dropped, waiting for fresh magazine");
                return reloadCommandPending();
            }
            else
            {
                Game::logMsg("[VR][MagazineInteraction] old magazine released before pull threshold; restoring native magazine");
                CancelMagazineInteractionManual();
            }
            return false;
        }

        const VrHandMatrix4 heldMagazineWorld = buildHeldMagazineWorldFromLeftHand();
        setDetachedMagazineWorld(heldMagazineWorld);
        m_MagazineInteractionLeftHandPoseActive.store(1, std::memory_order_relaxed);
        const float handPullDistance =
            (leftControllerPosRelativeToWeapon() -
                m_MagazineInteractionGrabStartLeftControllerPosAbs).Length();
        const float handTriggerDistance = std::max(0.0f, m_MagazineInteractionPullTriggerMeters) * m_VRScale;
        float magazinePullDistance = 0.0f;
        const bool useInputSocket = inputSocketValid;
        const MagazineInteractionBoxSnapshot& socketBoxForPull =
            useInputSocket ? inputSocketBox : m_MagazineInteractionSocketBox;
        const VrHandMatrix4 socketWorldForPull =
            useInputSocket ? inputSocketWorld : m_MagazineInteractionSocketWorld;
        if ((useInputSocket || m_MagazineInteractionSocketValid) &&
            MagazineInteractionMatrixLooksRenderable(socketWorldForPull) &&
            MagazineInteractionMatrixLooksRenderable(heldMagazineWorld))
        {
            const Vector centerLocal = MagazineInteractionBoxCenterLocal(socketBoxForPull);
            const Vector socketCenter = MagazineInteractionMatrixPointWorld(
                socketWorldForPull,
                centerLocal);
            const Vector heldCenter = MagazineInteractionMatrixPointWorld(
                heldMagazineWorld,
                centerLocal);
            // Measured from where the held magazine sat when it was taken (the
            // held and seated poses come from different frames and can start a
            // few centimetres apart) and along the well, out of it: rocking it
            // sideways or pushing it in is not a pull.
            const Vector offset = heldCenter - socketCenter;
            if (!m_MagazineInteractionOldPullBaselineValid)
            {
                m_MagazineInteractionOldPullBaseline = offset;
                m_MagazineInteractionOldPullBaselineValid = true;
            }
            const Vector moved = offset - m_MagazineInteractionOldPullBaseline;
            l4d2vr_mag_slap::Vec3 outward{};
            magazinePullDistance = l4d2vr_mag_slap::OutwardAxis(MagazineSlapBox(socketBoxForPull),
                    MagazineSlapVec(m_MagazineInteractionMagazineInsertionAxisLocal), outward)
                ? DotProduct(moved, MagazineSlapVector(outward)) : moved.Length();
        }
        const float magazineTriggerDistance =
            std::max(0.0f, m_MagazineInteractionPullTriggerByMagazineMeters) * m_VRScale;
        // 2.0.12 (Pavlov MagSlideBounds): a hand that leaves the well
        // sideways before the magazine is out lets it go back in.
        if (!m_MagazineInteractionOldMagazinePulled && m_MagazineHandPull.Current() ==
                l4d2vr_reload_rules::MagazineHandPull::State::Gripping)
        {
            const float scale = std::max(0.001f, m_VRScale);
            const float lateral = std::sqrt(std::max(0.0f, handPullDistance * handPullDistance -
                magazinePullDistance * magazinePullDistance)) / scale;
            const float bound = l4d2vr_reload_tuning::SlotLateralBoundMeters(activeWeaponIdInt);
            if (m_MagazineHandPull.Update(true, magazinePullDistance / scale, lateral,
                    std::max(0.005f, magazineTriggerDistance / scale), bound) ==
                l4d2vr_reload_rules::MagazineHandPull::State::Aborted)
            {
                LogMagazineInteractionEvent("seated magazine left the well sideways (%.3f m > %.3f m) before it was out: seated again",
                    lateral, bound);
                CancelMagazineInteractionManual();
                return false;
            }
        }
        const bool handPulled = handTriggerDistance <= 0.0f || handPullDistance >= handTriggerDistance;
        const bool magazinePulled = magazineTriggerDistance <= 0.0f || magazinePullDistance >= magazineTriggerDistance;
        if (!m_MagazineInteractionOldMagazinePulled && (handPulled || magazinePulled))
        {
            LogMagazineInteractionEvent("old magazine pulled out by hand: hand %.3f m (needs %.3f), magazine %.3f m out of the well (needs %.3f)",
                handPullDistance / std::max(0.001f, m_VRScale), handTriggerDistance / std::max(0.001f, m_VRScale),
                magazinePullDistance / std::max(0.001f, m_VRScale), magazineTriggerDistance / std::max(0.001f, m_VRScale));
            m_MagazineInteractionOldMagazinePulled = true;
            m_MagazineInteractionOldMagazineContactActive = false;
            if (activeAuthoritativeMagazineBackend)
            {
                m_MagazineInteractionEjectByHand = true;
                if (!beginRemoteMagazineAction(l4d2vr_remote_mag::Action::Eject)) CancelMagazineInteractionManual();
                return false;
            }
            if (!choreographedNativeReload)
            {
                CancelMagazineInteractionManual();
                return false;
            }

            m_MagazineSeats.Eject(reinterpret_cast<uintptr_t>(activeWeapon), activeWeaponHandle,
                activeWeaponIdInt, activeClip);
            ++m_MagazineEjectSerial;
            // No stock reload yet: it refills the gun, so it runs when the
            // fresh magazine seats.
            MagazineInteractionPlayClipOutSound(this);
            triggerMagazineInteractionBothHandsHaptic(0.026f, 95.0f, 0.42f, 2);
            Game::logMsg(
                "[VR][MagazineInteraction] old magazine pull threshold reached after clip-out handDistance=%.2f handThreshold=%.2f magazineDistance=%.2f magazineThreshold=%.2f",
                handPullDistance,
                handTriggerDistance,
                magazinePullDistance,
                magazineTriggerDistance);
            return reloadCommandPending();
        }
        return reloadCommandPending();
    }

    // A magazine that is already out (session reset, weapon switch, or the
    // host's pistol state) is never ejected again: wait for a fresh magazine.
    // The release button does nothing until one is seated.
    const bool pistolHostTracksMagazine = authoritativePistol && havePistolMagazineState &&
        (pistolMagazineState.physical & pistolBit) != 0u;
    const bool magazineOut = MagazineInteractionWeaponUsesDetachableMagazine(activeWeaponId) &&
        (pistolHostTracksMagazine ? (pistolMagazineState.attached & pistolBit) == 0u :
            m_MagazineSeats.Ejected(reinterpret_cast<uintptr_t>(localPlayer), reinterpret_cast<uintptr_t>(activeWeapon),
                activeWeaponHandle, activeWeaponIdInt));
    if (magazineOut)
    {
        MagazineInteractionBoxSnapshot box{};
        float boxAgeSeconds = -1.0f;
        bool usedCachedBox = false;
        if (getMagazineBoxForAutoEject(box, boxAgeSeconds, usedCachedBox))
        {
            beginMagazineInteractionSession(box);
            m_MagazineInteractionState = MagazineInteractionManualState::WaitingForFreshMagazine;
            m_MagazineInteractionOldMagazinePulled = true;
            m_MagazineInteractionOneInChamber =
                l4d2vr_magazine::ChamberReadyAfterEject(m_PhysicalReloadObservedEmpty, activeClip);
            m_MagazineInteractionChamberEmpty = !m_MagazineInteractionOneInChamber;
            m_MagazineInteractionReleaseResumed = choreographedNativeReload;
            Game::logMsg("[VR][MagazineInteraction] magazine still out; waiting for fresh magazine weaponId=%d clip=%d",
                activeWeaponIdInt, activeClip);
        }
        return reloadCommandPending();
    }

    // Running empty never ejects or reloads on its own; the magazine glows instead.
    if (l4d2vr_magazine::ShouldEject(releaseButtonRequired,
        m_MagazineReleaseJustPressed, m_MagazineInteractionAutoEjectWhenEmpty,
        activeClip, MagazineInteractionWeaponUsesDetachableMagazine(activeWeaponId), magazineOut))
    {
        MagazineInteractionBoxSnapshot box{};
        float boxAgeSeconds = -1.0f;
        bool usedCachedBox = false;
        if (getMagazineBoxForAutoEject(box, boxAgeSeconds, usedCachedBox))
        {
            beginMagazineInteractionSession(box);
            m_MagazineInteractionState = MagazineInteractionManualState::WaitingForFreshMagazine;
            m_MagazineInteractionChamberEmpty = m_PhysicalReloadObservedEmpty || activeClip <= 0;
            m_MagazineInteractionOneInChamber =
                    l4d2vr_magazine::ChamberRoundsAfterEject(m_PhysicalReloadObservedEmpty ? 0 : activeClip) != 0;
            m_MagazineInteractionLeftHandHolding = false;
            m_MagazineInteractionOldMagazinePulled = true;
            m_MagazineInteractionFreshPickupBasisValid = false;
            m_MagazineInteractionViewmodelFreezeDeferredUntil =
                now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                    std::chrono::duration<float>(GetMagazineInteractionEmptyClipAutoEjectFreezeDelaySeconds(activeWeaponId)));
            if (activeAuthoritativeMagazineBackend)
            {
                // The magazine drops when the host confirms the ejection. A
                // rejected request leaves it seated, so nothing falls.
                m_MagazineInteractionEjectByHand = false;
                if (!beginRemoteMagazineAction(l4d2vr_remote_mag::Action::Eject)) CancelMagazineInteractionManual();
                return false;
            }
            // No host confirms the ejection here; the magazine is out now and
            // falls out of the well.
            m_MagazineSeats.Eject(reinterpret_cast<uintptr_t>(activeWeapon), activeWeaponHandle,
                activeWeaponIdInt, activeClip);
            ++m_MagazineEjectSerial;
            SpawnDroppedMagazine(m_MagazineInteractionMagazineModelName, m_MagazineInteractionMagazineBoneIndex,
                m_MagazineInteractionSocketWorld, !MagazineReloadSupportIsLeft());
            if (choreographedNativeReload)
            {
                // The stock reload waits for the fresh magazine to seat.
                MagazineInteractionPlayClipOutSound(this);
                triggerMagazineInteractionBothHandsHaptic(0.020f, 95.0f, 0.30f, 2);
                LogMagazineInteractionEvent("magazine out (stock reload waits for the fresh magazine) weaponId=%d clip=%d",
                    activeWeaponIdInt, activeClip);
                return reloadCommandPending();
            }

                m_MagazineInteractionReloadTriggered = false;
                m_MagazineInteractionReloadCommandPending = false;
                m_MagazineInteractionReloadCommandIssued = false;
                m_MagazineInteractionReloadCommandHoldUntil = {};
                clearNativeClientReloadState("empty-clip-auto-eject-defer-reload");
                if (m_Game)
                {
                    m_Game->ClientCmd_Unrestricted("-reload");
                    m_Game->ClientCmd_Unrestricted("-attack");
                }
                m_ReloadCmdOwned = false;

            MagazineInteractionPlayClipOutSound(this);
            Game::logMsg(
                "[VR][MagazineInteraction] magazine released; waiting for fresh magazine weaponId=%d clip=%d ent=%d bone=%d age=%.3fs cached=%d freezeDelay=%.2fs model=%s",
                static_cast<int>(activeWeaponId),
                activeClip,
                box.entityIndex,
                box.boneIndex,
                boxAgeSeconds,
                usedCachedBox ? 1 : 0,
                GetMagazineInteractionEmptyClipAutoEjectFreezeDelaySeconds(activeWeaponId),
                box.modelName.c_str());
            return reloadCommandPending();
        }
    }

    const float oldMagazineGrabPadding = std::max(0.0f, m_MagazineInteractionGrabPaddingMeters) * m_VRScale;

    // Pavlov tactical reload (MagazineSlapEnabled): on guns whose magazine can be
    // slapped out, the off hand takes a fresh magazine from the pouch while the
    // old one is still seated. Other guns offer it only once the old one is out.
    {
        l4d2vr_mag_slap::Params slap{};
        int ammoType = -1, reserve = -1, reserveOffset = -1;
        MagazineInteractionBoxSnapshot seatedBox{};
        MagazineInteractionBoxSnapshot pouchBox{};
        QAngle pouchAngles{};
        VrHandMatrix4 pouchWorld{};
        const bool slapReady = MagazineInteractionSlapParams(this, activeWeaponIdInt, slap) &&
            MagazineInteractionWeaponUsesDetachableMagazine(activeWeaponId) && !magazineOut &&
            (activeAuthoritativeMagazineBackend || choreographedNativeReload) &&
            !m_MagazineInteractionLeftHandHolding && !m_VrHandsTwoHandedGripActive &&
            readClientPrimaryAmmo(ammoType, reserve, reserveOffset) && reserve > 0 &&
            GetMagazineInteractionBox(seatedBox) && boxFreshForActiveWeapon(seatedBox) &&
            MagazineInteractionBuildFreshMagazinePickupBox(this, pouchBox, pouchAngles);
        if (slapReady)
        {
            pouchWorld = MagazineInteractionBuildWorldAtBoxCenter(
                MagazineInteractionBuildBoxWorld(pouchBox),
                seatedBox,
                pouchBox.origin);
        }
        const bool pouchValid = slapReady && MagazineInteractionMatrixLooksRenderable(pouchWorld);
        float pouchDistance = 999999.0f;
        if (pouchValid)
        {
            const MagazineInteractionBoxSnapshot pouchGrabBox = MagazineInteractionBuildWorldBoxSnapshotAtCenter(
                pouchBox,
                pouchWorld,
                pouchBox.origin);
            pouchDistance = MagazineInteractionHandPointDistanceSourceUnits(pouchGrabBox, supportPosition, this);
        }
        const float pouchRange = MagazineInteractionPouchReachMeters(this) * m_VRScale;
        float boltDistance = FLT_MAX;
        if (pouchValid && pouchDistance <= pouchRange)
        {
            MagazineInteractionBoxSnapshot boltBox{};
            if (getFreshBoltBoxForActiveViewmodel(boltBox))
                boltDistance = MagazineInteractionNearestLeftHandProbeDistanceSourceUnits(
                    boltBox, supportPosition, supportAngles, m_VRScale, this);
        }
        const bool pouchInReach = pouchValid && l4d2vr_magazine::MayTakeFreshAmmo(pouchDistance, pouchRange, boltDistance,
            std::max(0.0f, MagazineInteractionResolveBoltGrabPaddingMeters(this)) * m_VRScale, m_VRScale);
        updateGrabHoverContact(m_MagazineSlapPouchContactActive, pouchInReach, l4d2vr_grab_hover::Source::Pouch,
            pouchValid ? (pouchDistance - pouchRange) / grabHoverUnitsPerMeter : std::numeric_limits<float>::infinity());
        // A hand on the seated magazine pulls it out (below) rather than taking
        // a spare from a pouch that is also in reach.
        bool handOnSeatedMagazine = false;
        if (pouchInReach && leftGripJustPressed && handPullAllowed)
        {
            MagazineInteractionBoxSnapshot touchBox = seatedBox;
            MagazineInteractionBoxSnapshot rebasedBox{};
            VrHandMatrix4 rebasedWorld{};
            if (MagazineInteractionRebaseBoxToCurrentViewmodelModelBasis(this, seatedBox, rebasedBox, rebasedWorld))
                touchBox = rebasedBox;
            const float seatedDistance = MagazineInteractionNearestLeftHandProbeDistanceSourceUnits(
                touchBox, supportPosition, supportAngles, m_VRScale, this);
            // Whichever the hand is closer to: the seated magazine or the pouch.
            handOnSeatedMagazine = seatedDistance <= oldMagazineGrabPadding && seatedDistance <= pouchDistance;
            if (handOnSeatedMagazine)
                LogMagazineInteractionEvent("hand on the seated magazine (%.3f m): pulling it out, not taking a spare (pouch %.3f m)",
                    seatedDistance / std::max(0.001f, m_VRScale), pouchDistance / std::max(0.001f, m_VRScale));
        }
        if (pouchInReach && leftGripJustPressed && !handOnSeatedMagazine && HasFreshMagazineInteractionTracking())
        {
            beginMagazineInteractionSession(seatedBox);
            const VrHandMatrix4 controllerWorld = MagazineInteractionBuildViewmodelReprojectedControllerWorld(
                this,
                supportPosition,
                supportForward,
                supportRight,
                supportUp);
            bool usedWristAnchor = false;
            Vector targetHandAnchorWorld{};
            Vector freshHandAnchorLocal{};
            Vector freshCenterLocal{};
            if (!snapFreshMagazineCenterOffsetToLeftHandAnchor(
                controllerWorld,
                usedWristAnchor,
                targetHandAnchorWorld,
                freshHandAnchorLocal,
                freshCenterLocal))
            {
                CancelMagazineInteractionManual();
                return false;
            }
            m_VrHandsTwoHandedGripActive = false;
            m_VrHandsTwoHandedGripWeaponId = 0;
            m_VrHandsTwoHandedGripWeaponTag = 0;
            m_MagazineSlapPouchContactActive = false;
            m_MagazineInteractionState = MagazineInteractionManualState::HoldingFreshMagazineForSlap;
            m_MagazineInteractionLeftHandHolding = true;
            m_MagazineInteractionFreshGrabbedAt = now;
            m_MagazineSlapCollider.Reset();
            m_MagazineSlapPrevHeldValid = false;
            m_MagazineSlapPrevTrackingValid = false;
            m_MagazineSlapPrevAt = {};
            m_MagazineSlapReleasedAt = {};
            m_MagazineInteractionLeftHandPoseActive.store(1, std::memory_order_relaxed);
            setDetachedMagazineWorld(buildFreshHeldMagazineWorldFromLeftHand());
            Game::logMsg(
                "[VR][MagazineSlap] fresh magazine taken with the old one seated weaponId=%d clip=%d reserve=%d distance=%.2f range=%.2f slap>=%.2f m/s dot>=%.2f model=%s",
                activeWeaponIdInt, activeClip, reserve, pouchDistance, pouchRange,
                slap.speedMetersPerSecond, slap.forwardDot, seatedBox.modelName.c_str());
            return false;
        }
    }

    m_MagazineInteractionFreshMagazineContactActive = false;
    m_MagazineInteractionBoltContactActive = false;

    // Attached magazines require the release button in physical-controls mode.
    // An off-hand grip near the magazine well must not start an ejection (slap
    // guns with trigger interactions may be pulled by hand, see above).
    if (!handPullAllowed)
        return reloadCommandPending();

    if (!MagazineInteractionWeaponUsesDetachableMagazine(activeWeaponId))
    {
        m_MagazineInteractionOldMagazineContactActive = false;
        return false;
    }

    MagazineInteractionBoxSnapshot box{};
    if (!GetMagazineInteractionBox(box))
    {
        m_MagazineInteractionOldMagazineContactActive = false;
        return false;
    }

    // A full magazine stays put for a grip that brushes it; the trigger is a
    // deliberate pull, so with trigger interactions a full one comes out too.
    const int maxClip = MagazineInteractionDefaultMaxClip(activeWeaponId, box.modelName);
    if (maxClip > 0 && activeClip >= maxClip && !foregripSplit)
    {
        m_MagazineInteractionOldMagazineContactActive = false;
        if (leftGripJustPressed)
        {
            Game::logMsg(
                "[VR][MagazineInteraction] ignored full magazine weaponId=%d clip=%d max=%d",
                static_cast<int>(activeWeaponId),
                activeClip,
                maxClip);
        }
        return false;
    }

    const float ageSeconds = std::chrono::duration<float>(now - box.publishedAt).count();
    if (ageSeconds > std::max(0.02f, m_MagazineInteractionStaleSeconds))
    {
        m_MagazineInteractionOldMagazineContactActive = false;
        return false;
    }

    const float grabPadding = oldMagazineGrabPadding;
    MagazineInteractionBoxSnapshot oldMagazineTouchBox = box;
    VrHandMatrix4 oldMagazineTouchWorld = MagazineInteractionBuildBoxWorld(box);
    if (!activeWeaponUsesShotgunShells)
    {
        MagazineInteractionBoxSnapshot rebasedBox{};
        VrHandMatrix4 rebasedWorld{};
        if (MagazineInteractionRebaseBoxToCurrentViewmodelModelBasis(
                this,
                box,
                rebasedBox,
                rebasedWorld))
        {
            oldMagazineTouchBox = rebasedBox;
            oldMagazineTouchWorld = rebasedWorld;
        }
    }
    const float distance = MagazineInteractionNearestLeftHandProbeDistanceSourceUnits(
        oldMagazineTouchBox,
        supportPosition,
        supportAngles,
        m_VRScale,
        this);
    const bool touchingOldMagazine = distance <= grabPadding;
    // 2.0.12: the seated magazine is a grab-hover source (one light tick when
    // the empty off hand reaches it) and a debug-view volume.
    updateGrabHoverContact(m_MagazineInteractionOldMagazineContactActive, touchingOldMagazine,
        l4d2vr_grab_hover::Source::SeatedMagazine, (distance - grabPadding) / grabHoverUnitsPerMeter);
    {
        std::lock_guard<std::mutex> lock(m_MagazineHandPullVolumeMutex);
        m_MagazineHandPullVolumeBox = oldMagazineTouchBox;
        m_MagazineHandPullVolumeReach = grabPadding;
        m_MagazineHandPullVolumeValid = true;
    }

    // A hand holding the foregrip holds nothing else (its trigger may still
    // work a pump or bolt above).
    if (!leftGripJustPressed || (foregripSplit && m_VrHandsTwoHandedGripActive))
        return false;

    if (!touchingOldMagazine)
    {
        static std::chrono::steady_clock::time_point s_lastMissLog{};
        if (s_lastMissLog.time_since_epoch().count() == 0 ||
            std::chrono::duration<float>(now - s_lastMissLog).count() >= 0.50f)
        {
            s_lastMissLog = now;
            Game::logMsg(
                "[VR][MagazineInteraction] interaction gesture pressed but magazine box is out of reach nearest=%.2f padding=%.2f ent=%d bone=%d age=%.3fs",
                distance,
                grabPadding,
                box.entityIndex,
                box.boneIndex,
                ageSeconds);
        }
        return false;
    }

    beginMagazineInteractionSession(box);
    m_MagazineInteractionState = MagazineInteractionManualState::HoldingOldMagazine;
    m_MagazineInteractionLeftHandHolding = true;
    m_MagazineInteractionOldPullBaselineValid = false;
    m_MagazineHandPull.Reset();
    m_MagazineHandPull.Begin(true, true, distance / std::max(0.001f, m_VRScale), grabPadding / std::max(0.001f, m_VRScale), true);
    LogMagazineInteractionEvent("seated magazine taken by hand: %.3f m from it (reach %.3f m), clip %d",
        distance / std::max(0.001f, m_VRScale), grabPadding / std::max(0.001f, m_VRScale), activeClip);
    if (!MagazineInteractionMatrixLooksRenderable(oldMagazineTouchWorld))
        oldMagazineTouchWorld = m_MagazineInteractionSocketWorld;
    const VrHandMatrix4 controllerWorld = MagazineInteractionBuildViewmodelReprojectedControllerWorld(
        this,
        supportPosition,
        supportForward,
        supportRight,
        supportUp);
    {
        m_MagazineInteractionControllerToMagazine =
            MagazineInteractionBuildControllerRelation(controllerWorld, oldMagazineTouchWorld);
    }
    const Vector socketCenterLocal = MagazineInteractionBoxCenterLocal(oldMagazineTouchBox);
    const Vector socketCenterWorld = MagazineInteractionMatrixPointWorld(
        oldMagazineTouchWorld,
        socketCenterLocal);
    {
        m_MagazineInteractionHeldMagazineCenterOffsetLocal =
            MagazineInteractionWorldVectorToMatrixLocal(
                controllerWorld,
                socketCenterWorld - MagazineInteractionMatrixOrigin(controllerWorld));
    }
    setDetachedMagazineWorld(buildHeldMagazineWorldFromLeftHand());
    m_MagazineInteractionLeftHandPoseActive.store(1, std::memory_order_relaxed);
    Game::logMsg(
        "[VR][MagazineInteraction] old magazine grabbed; froze viewmodel and hid native clip weaponId=%d weaponEnt=%d clip=%d ent=%d bone=%d distance=%.2f padding=%.2f centerLocalOffset=(%.2f %.2f %.2f) model=%s",
        static_cast<int>(activeWeaponId),
        m_MagazineInteractionWeaponEntityIndex,
        activeClip,
        box.entityIndex,
        box.boneIndex,
        distance,
        grabPadding,
        m_MagazineInteractionHeldMagazineCenterOffsetLocal.x,
        m_MagazineInteractionHeldMagazineCenterOffsetLocal.y,
        m_MagazineInteractionHeldMagazineCenterOffsetLocal.z,
        box.modelName.c_str());
    return false;
}

bool VR::DrawVrHandsForEye(const CViewSetup& view, int eyeIndex, VrHandDrawPass drawPass)
{
    return DrawVrHandsForEyeImmediate(view, eyeIndex, drawPass, false);
}

void VR::FallbackVrHandsGlovesToNative(const char* reason)
{
    if (!m_VrHandsEnabled && m_NativeViewmodelHandsOnly)
        return;

    if (!m_VrHandsGlovesRuntimeFallback)
        m_VrHandsGlovesHideArmsBeforeFallback = m_HideArms;
    m_VrHandsEnabled = false;
    m_NativeViewmodelHandsOnly = true;
    m_HideArms = false;
    m_VrHandsGlovesRuntimeFallback = true;

    if (!m_VrHandsGlovesFallbackLogged)
    {
        m_VrHandsGlovesFallbackLogged = true;
        Game::logMsg(
            "[VR][Hands] VR glove assets unavailable (%s); using native hands while retrying",
            (reason && reason[0] != '\0') ? reason : "unknown dependency failure");
    }
}

bool VR::DrawVrHandsForEyeImmediate(
    const CViewSetup& view,
    int eyeIndex,
    VrHandDrawPass drawPass,
    bool allowQueuedMode)
{
    const bool emptyHandsPlaceholderActive =
        m_ManualInventoryEmptyHandsActive.load(std::memory_order_acquire);
    const bool drawGloves =
        m_VrHandsEnabled && (!emptyHandsPlaceholderActive || m_GripReleaseDropEnabled) && m_Input;
    const bool calibrationOverlayActive =
        m_MagazineInteractionCalibrationOverlayActive.load(std::memory_order_relaxed);
    const bool drawMagazineDebugBoxes =
        (m_MagazineBoxDebugEnabled || calibrationOverlayActive) &&
        drawPass != VrHandDrawPass::WorldVisibilityMask &&
        HasFreshMagazineInteractionDebugBoxWork();
    const bool drawLeftHandTargetDebugBox =
        (m_MagazineBoxDebugEnabled || calibrationOverlayActive) &&
        drawPass != VrHandDrawPass::WorldVisibilityMask &&
        (m_VrHandsEnabled || m_NativeViewmodelHandsOnly);
    // 2.0.12: every interaction volume, local eye pass only; never in a
    // self-test screenshot (self-tests do not request it).
    const bool drawInteractionVolumes = m_DebugInteractionVolumes && !m_SelfTestEnabled &&
        drawPass != VrHandDrawPass::WorldVisibilityMask && !m_MouseModeEnabled;
    if ((!drawGloves && !drawMagazineDebugBoxes && !drawLeftHandTargetDebugBox && !drawInteractionVolumes) ||
        !m_IsVREnabled ||
        !m_Game)
    {
        return false;
    }

    const int queueMode = m_Game->GetMatQueueMode();
    if (queueMode != 0 && !allowQueuedMode)
        return false;

    if (queueMode != 0 && !g_D3DVR9)
        return false;

    IDirect3DSurface9* surface = nullptr;
    {
        // 2.0.11: on the material worker (queued) only try: the main thread can
        // hold m_TextureMutex while it waits for this worker (texture
        // recreation); skipping one draw is harmless.
        std::unique_lock<TextureStateMutex> textureLock(m_TextureMutex, std::defer_lock);
        if (queueMode != 0) { if (!textureLock.try_lock()) return false; }
        else textureLock.lock();
        if (m_CreatingTextureID != Texture_None)
            return false;

        surface = (eyeIndex == 0) ? m_D9LeftEyeSurface : m_D9RightEyeSurface;
        if (surface)
            surface->AddRef();
    }
    if (!surface)
        return false;

    IDirect3DDevice9* device = nullptr;
    if (FAILED(surface->GetDevice(&device)) || !device)
    {
        surface->Release();
        return false;
    }

    bool drewAny = false;
    {
        ScopedVrHandsQueuedD3DLock queuedLock(queueMode != 0);
        ScopedVrHandsD3DTarget targetScope(
            device,
            surface,
            m_RenderWidth,
            m_RenderHeight,
            queueMode != 0);
        if (!targetScope.IsBound())
        {
            device->Release();
            surface->Release();
            return false;
        }

        if (!m_VrHands)
            m_VrHands = std::make_unique<VrHandSystem>();

        ScopedVrHandsRenderSnapshot renderSnapshot(queueMode != 0 && allowQueuedMode);

        float sceneLightScale = 1.0f;
        if (m_AutoFlashlightHasScreenLuma)
        {
            const float localLuma = std::max(
                m_AutoFlashlightCenterMedianLuma,
                m_AutoFlashlightPeripheralMedianLuma * 0.35f);
            sceneLightScale = std::clamp(localLuma / 110.0f, 0.08f, 1.0f);
        }

        // Detached magazines are primarily rendered by repeating the native Source
        // viewmodel draw with every non-clip bone moved out of view. While a fresh
        // magazine is waiting/held, keep a lightweight standalone wire box visible as a
        // fallback because the matching weapon viewmodel draw is not guaranteed to
        // occur every frame.
        VrHandMatrix4 standaloneMagazineBoxWorld{};
        const VrHandMatrix4* standaloneMagazineBoxWorldPtr = nullptr;
        Vector standaloneMagazineBoxMins(0.0f, 0.0f, 0.0f);
        Vector standaloneMagazineBoxMaxs(0.0f, 0.0f, 0.0f);
        const bool standaloneMagazineBoxUseViewmodelLayer = true;
        VrHandMatrix4 magazineSocketCaptureBoxWorld{};
        const VrHandMatrix4* magazineSocketCaptureBoxWorldPtr = nullptr;
        Vector magazineSocketCaptureBoxMins(0.0f, 0.0f, 0.0f);
        Vector magazineSocketCaptureBoxMaxs(0.0f, 0.0f, 0.0f);
        const bool magazineSocketCaptureBoxUseViewmodelLayer = true;
        VrHandMatrix4 currentMagazineBoxWorld{};
        const VrHandMatrix4* currentMagazineBoxWorldPtr = nullptr;
        Vector currentMagazineBoxMins(0.0f, 0.0f, 0.0f);
        Vector currentMagazineBoxMaxs(0.0f, 0.0f, 0.0f);
        const bool currentMagazineBoxUseViewmodelLayer = true;
        VrHandMatrix4 currentBoltBoxWorld{};
        const VrHandMatrix4* currentBoltBoxWorldPtr = nullptr;
        Vector currentBoltBoxMins(0.0f, 0.0f, 0.0f);
        Vector currentBoltBoxMaxs(0.0f, 0.0f, 0.0f);
        const bool currentBoltBoxUseViewmodelLayer = true;
        VrHandMatrix4 leftHandTargetBoxWorld{};
        const VrHandMatrix4* leftHandTargetBoxWorldPtr = nullptr;
        Vector leftHandTargetBoxMins(0.0f, 0.0f, 0.0f);
        Vector leftHandTargetBoxMaxs(0.0f, 0.0f, 0.0f);
        bool leftHandTargetBoxUseViewmodelLayer = true;
    if (drawMagazineDebugBoxes &&
        (m_MagazineInteractionState == MagazineInteractionManualState::WaitingForFreshMagazine ||
            m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazine) &&
        m_MagazineInteractionSocketValid &&
        GetMagazineInteractionDetachedMagazineWorld(standaloneMagazineBoxWorld))
    {
        standaloneMagazineBoxWorldPtr = &standaloneMagazineBoxWorld;
        const Vector centerLocal = MagazineInteractionBoxCenterLocal(m_MagazineInteractionSocketBox);
        const Vector freshHalf = MagazineInteractionFreshMagazineHalfExtentsSourceUnits(this);
        standaloneMagazineBoxMins = centerLocal - freshHalf;
        standaloneMagazineBoxMaxs = centerLocal + freshHalf;
        MagazineInteractionInflateLocalBox(
            standaloneMagazineBoxMins,
            standaloneMagazineBoxMaxs,
            std::max(0.0f, m_MagazineInteractionFreshMagazineGrabRangeMeters) * m_VRScale);
    }
    if (drawMagazineDebugBoxes &&
        m_MagazineInteractionSocketValid &&
        (m_MagazineInteractionState == MagazineInteractionManualState::WaitingForFreshMagazine ||
            m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazine))
    {
        MagazineInteractionBoxSnapshot socketBox = m_MagazineInteractionSocketBox;
        VrHandMatrix4 socketWorld = m_MagazineInteractionSocketWorld;
        MagazineInteractionBoxSnapshot rebasedSocketBox{};
        VrHandMatrix4 rebasedSocketWorld{};
        if (MagazineInteractionRebaseBoxToCurrentViewmodelModelBasis(
                this,
                m_MagazineInteractionSocketBox,
                rebasedSocketBox,
                rebasedSocketWorld))
        {
            socketBox = rebasedSocketBox;
            socketWorld = rebasedSocketWorld;
        }

        MagazineInteractionBoxSnapshot captureBox = socketBox;
        magazineSocketCaptureBoxWorld = socketWorld;
        if (MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionSocketWorld) &&
            MagazineInteractionMatrixLooksRenderable(m_MagazineInteractionSocketCaptureWorld))
        {
            const VrHandMatrix4 socketToCapture = MagazineInteractionBuildControllerRelation(
                m_MagazineInteractionSocketWorld,
                m_MagazineInteractionSocketCaptureWorld);
            const VrHandMatrix4 captureWorld = MagazineInteractionBuildWorldFromControllerRelation(
                socketWorld,
                socketToCapture);
            if (MagazineInteractionMatrixLooksRenderable(captureWorld))
            {
                captureBox = m_MagazineInteractionSocketCaptureBox;
                captureBox.origin = MagazineInteractionMatrixOrigin(captureWorld);
                captureBox.axisX = MagazineInteractionMatrixAxis(captureWorld, 0);
                captureBox.axisY = MagazineInteractionMatrixAxis(captureWorld, 1);
                captureBox.axisZ = MagazineInteractionMatrixAxis(captureWorld, 2);
                magazineSocketCaptureBoxWorld = captureWorld;
            }
        }

        magazineSocketCaptureBoxWorldPtr = &magazineSocketCaptureBoxWorld;
        magazineSocketCaptureBoxMins = captureBox.mins;
        magazineSocketCaptureBoxMaxs = captureBox.maxs;
    }
    if (drawMagazineDebugBoxes)
    {
        auto tryUseDebugBox = [&](
            const MagazineInteractionBoxSnapshot& debugBox,
            VrHandMatrix4& outWorld,
            const VrHandMatrix4*& outWorldPtr,
            Vector& outMins,
            Vector& outMaxs)
            {
                const float ageSeconds = std::chrono::duration<float>(
                    std::chrono::steady_clock::now() - debugBox.publishedAt).count();
                if (ageSeconds > std::max(0.02f, m_MagazineInteractionStaleSeconds))
                    return false;

                outWorld = MagazineInteractionBuildBoxWorld(debugBox);
                if (!MagazineInteractionMatrixLooksRenderable(outWorld))
                    return false;

                outWorldPtr = &outWorld;
                outMins = debugBox.mins;
                outMaxs = debugBox.maxs;
                return true;
            };

        MagazineInteractionBoxSnapshot debugBox{};
        if (GetMagazineInteractionBox(debugBox) &&
            tryUseDebugBox(debugBox, currentMagazineBoxWorld, currentMagazineBoxWorldPtr, currentMagazineBoxMins, currentMagazineBoxMaxs))
        {
            MagazineInteractionInflateLocalBox(
                currentMagazineBoxMins,
                currentMagazineBoxMaxs,
                std::max(0.0f, m_MagazineInteractionGrabPaddingMeters) * m_VRScale);
        }

        MagazineInteractionBoxSnapshot boltDebugBox{};
        if (GetMagazineInteractionBoltBox(boltDebugBox) &&
            tryUseDebugBox(boltDebugBox, currentBoltBoxWorld, currentBoltBoxWorldPtr, currentBoltBoxMins, currentBoltBoxMaxs))
        {
            MagazineInteractionInflateLocalBox(
                currentBoltBoxMins,
                currentBoltBoxMaxs,
                std::max(0.0f, MagazineInteractionResolveBoltGrabPaddingMeters(this)) * m_VRScale);
        }
    }
    if (drawLeftHandTargetDebugBox)
    {
        if (m_VrHandsTwoHandedAimMountFriendly)
        {
            MagazineInteractionBoxSnapshot stockBox{};
            if (TryBuildMountFriendlyTwoHandedGripBox(
                    this,
                    m_VRScale,
                    std::chrono::steady_clock::now(),
                    stockBox))
            {
                leftHandTargetBoxWorld = MagazineInteractionBuildBoxWorld(stockBox);
                if (MagazineInteractionMatrixLooksRenderable(leftHandTargetBoxWorld))
                {
                    leftHandTargetBoxWorldPtr = &leftHandTargetBoxWorld;
                    leftHandTargetBoxMins = stockBox.mins;
                    leftHandTargetBoxMaxs = stockBox.maxs;
                    leftHandTargetBoxUseViewmodelLayer = true;
                }
            }
        }
        else if (TryBuildLeftHandTargetDebugBox(
                    m_VRScale,
                    m_VrHandsTwoHandedGripTargetBoxScale,
                    leftHandTargetBoxWorld,
                    leftHandTargetBoxMins,
                    leftHandTargetBoxMaxs) &&
                MagazineInteractionMatrixLooksRenderable(leftHandTargetBoxWorld))
        {
            leftHandTargetBoxWorldPtr = &leftHandTargetBoxWorld;
            leftHandTargetBoxUseViewmodelLayer = true;
        }
    }
    const Vector leftControllerPosition = GetLeftControllerAbsPos();
    const QAngle leftControllerAngles = GetLeftControllerAbsAngle();
    const Vector rightControllerPosition = GetRightControllerAbsPos();
    const QAngle rightControllerAngles = GetRightControllerAbsAngle();
    const Vector currentViewmodelPosition = GetRecommendedViewmodelAbsPos();
    const QAngle currentViewmodelAngles = GetRecommendedViewmodelAbsAngle();
    Vector rightHandPoseOffsetMeters = m_VrHandsRightPoseOffsetMeters;
    Vector rightHandPoseRotationOffsetDeg = m_VrHandsRightPoseRotationOffsetDeg;
    // A spent shell blocks firing, not the support hand's attachment to the pump.
    const bool twoHandedGripPoseActive = IsVrHandsTwoHandedGripPoseActive();
    Vector leftHandPoseOffsetMeters = twoHandedGripPoseActive
        ? Vector(0.0f, 0.0f, 0.0f)
        : m_VrHandsLeftPoseOffsetMeters;
    const Vector leftHandPoseRotationOffsetDeg = twoHandedGripPoseActive
        ? Vector(0.0f, 0.0f, 0.0f)
        : m_VrHandsLeftPoseRotationOffsetDeg;
    const bool vrHandsRightUseViewmodelPose =
        m_VrHandsRightUseViewmodelPose && !(emptyHandsPlaceholderActive && m_GripReleaseDropEnabled) &&
        // Native throwable animations can retain their release pose. Keep this
        // hand on the controller through preparation and throwing instead.
        (m_ManualThrowViewmodelInputState.load(std::memory_order_acquire) & 1u) == 0u &&
        m_PistolOwnershipMask.load(std::memory_order_acquire) != 2u;
    if (!vrHandsRightUseViewmodelPose)
    {
        rightHandPoseOffsetMeters = m_VrHandsRightFreePoseOffsetMeters;
        rightHandPoseRotationOffsetDeg = m_VrHandsRightFreePoseRotationOffsetDeg;
    }
    if (ItemHandIsPhysicalLeft())
    {
        // Gameplay-right is the physical left/gun hand after the left-handed pose swap.
        rightHandPoseOffsetMeters += m_VrHandsLeftHandedLeftPoseOffsetMeters;

        // Gameplay-left is the physical right/off hand. Apply its dedicated correction
        // only while the off hand is attached to the weapon in a two-hand grip.
        if (twoHandedGripPoseActive)
            leftHandPoseOffsetMeters += m_VrHandsLeftHandedTwoHandedRightPoseOffsetMeters;

        if (vrHandsRightUseViewmodelPose)
        {
            rightHandPoseOffsetMeters += m_VrHandsLeftHandedViewmodelPoseOffsetMeters;
            rightHandPoseRotationOffsetDeg += m_VrHandsLeftHandedViewmodelPoseRotationOffsetDeg;
        }
    }

    if (drawGloves)
    {
        const auto physical = l4d2vr_controller_identity::Unpack(
            m_PhysicalControllerIndexPair.load(std::memory_order_acquire));
        VrHandControllerContext controllers{};
        controllers.system = m_System;
        controllers.physicalIndices = { physical.left, physical.right };
        drewAny = m_VrHands->DrawForEye(
            device,
            m_Input,
            m_InputActionFrame,
            controllers,
            view,
            eyeIndex,
            m_VRScale,
            m_VrHandsModelScale,
            m_VrHandsMotionRangeWithoutController,
            vrHandsRightUseViewmodelPose,
            twoHandedGripPoseActive,
            ItemHandIsPhysicalLeft(),
            m_MouseModeEnabled,
            m_VrHandsDebugLog,
            sceneLightScale,
            leftControllerPosition,
            leftControllerAngles,
            rightControllerPosition,
            rightControllerAngles,
            currentViewmodelPosition,
            currentViewmodelAngles,
            leftHandPoseOffsetMeters,
            leftHandPoseRotationOffsetDeg,
            rightHandPoseOffsetMeters,
            rightHandPoseRotationOffsetDeg,
            standaloneMagazineBoxWorldPtr,
            standaloneMagazineBoxMins,
            standaloneMagazineBoxMaxs,
            standaloneMagazineBoxUseViewmodelLayer,
            magazineSocketCaptureBoxWorldPtr,
            magazineSocketCaptureBoxMins,
            magazineSocketCaptureBoxMaxs,
            magazineSocketCaptureBoxUseViewmodelLayer,
            currentMagazineBoxWorldPtr,
            currentMagazineBoxMins,
            currentMagazineBoxMaxs,
            currentMagazineBoxUseViewmodelLayer,
            currentBoltBoxWorldPtr,
            currentBoltBoxMins,
            currentBoltBoxMaxs,
            currentBoltBoxUseViewmodelLayer,
            leftHandTargetBoxWorldPtr,
            leftHandTargetBoxMins,
            leftHandTargetBoxMaxs,
            leftHandTargetBoxUseViewmodelLayer,
            MagazineGripPhysicalMask(),
            m_VrHandsGloveFingerMaxCurl,
            drawPass);
    }
    else
    {
        drewAny = m_VrHands->DrawMagazineDebugBoxesForEye(
            device,
            view,
            sceneLightScale,
            standaloneMagazineBoxWorldPtr,
            standaloneMagazineBoxMins,
            standaloneMagazineBoxMaxs,
            standaloneMagazineBoxUseViewmodelLayer,
            magazineSocketCaptureBoxWorldPtr,
            magazineSocketCaptureBoxMins,
            magazineSocketCaptureBoxMaxs,
            magazineSocketCaptureBoxUseViewmodelLayer,
            currentMagazineBoxWorldPtr,
            currentMagazineBoxMins,
            currentMagazineBoxMaxs,
            currentMagazineBoxUseViewmodelLayer,
            currentBoltBoxWorldPtr,
            currentBoltBoxMins,
            currentBoltBoxMaxs,
            currentBoltBoxUseViewmodelLayer,
            leftHandTargetBoxWorldPtr,
            leftHandTargetBoxMins,
            leftHandTargetBoxMaxs,
            leftHandTargetBoxUseViewmodelLayer,
            drawPass);
    }

    if (drawInteractionVolumes && m_VrHands)
    {
        // Local eye texture only (see vr_debug_volumes.h); does not count as a
        // hand draw for the caller.
        static thread_local std::vector<l4d2vr_debug_volumes::Line<Vector>> s_DebugVolumeLines;
        BuildDebugInteractionVolumes(s_DebugVolumeLines);
        m_VrHands->DrawDebugLinesForEye(device, view, s_DebugVolumeLines);
    }

    if (drawGloves && !drewAny && m_VrHands && m_VrHands->IsDependencyUnavailable())
        FallbackVrHandsGlovesToNative(m_VrHands->DependencyFailureReason().c_str());
    }
    device->Release();
    surface->Release();
    return drewAny;
}

bool VR::DrawVrHandsWorldDepthMaskForEyeImmediate(const CViewSetup& view, int eyeIndex, bool allowQueuedMode)
{
    const bool emptyHandsPlaceholderActive =
        m_ManualInventoryEmptyHandsActive.load(std::memory_order_acquire);
    if (!m_VrHandsEnabled || (emptyHandsPlaceholderActive && !m_GripReleaseDropEnabled) ||
        !m_IsVREnabled || !m_Input || !m_Game)
        return false;

    const int queueMode = m_Game->GetMatQueueMode();
    if (queueMode != 0 && !allowQueuedMode)
        return false;

    if (queueMode != 0 && !g_D3DVR9)
        return false;

    IDirect3DSurface9* surface = nullptr;
    {
        // 2.0.11: on the material worker (queued) only try: the main thread can
        // hold m_TextureMutex while it waits for this worker (texture
        // recreation); skipping one draw is harmless.
        std::unique_lock<TextureStateMutex> textureLock(m_TextureMutex, std::defer_lock);
        if (queueMode != 0) { if (!textureLock.try_lock()) return false; }
        else textureLock.lock();
        if (m_CreatingTextureID != Texture_None)
            return false;

        surface = (eyeIndex == 0) ? m_D9LeftEyeSurface : m_D9RightEyeSurface;
        if (surface)
            surface->AddRef();
    }
    if (!surface)
        return false;

    IDirect3DDevice9* device = nullptr;
    if (FAILED(surface->GetDevice(&device)) || !device)
    {
        surface->Release();
        return false;
    }

    bool stencilReady = false;
    {
        ScopedVrHandsQueuedD3DLock queuedLock(queueMode != 0);
        ScopedVrHandsD3DTarget targetScope(
            device,
            surface,
            m_RenderWidth,
            m_RenderHeight,
            queueMode != 0);
        if (targetScope.IsBound())
        {
            if (!m_VrHands)
                m_VrHands = std::make_unique<VrHandSystem>();

            stencilReady = m_VrHands->ClearViewmodelOcclusionStencil(device);
        }
    }
    device->Release();
    surface->Release();
    if (!stencilReady)
        return false;

    return DrawVrHandsForEyeImmediate(
        view,
        eyeIndex,
        VrHandDrawPass::WorldVisibilityMask,
        allowQueuedMode);
}

void VR::BeginVrHandsEyeRender(const CViewSetup& view, int eyeIndex)
{
    m_VrHandsActiveEyeView = nullptr;
    m_VrHandsActiveEyeIndex = -1;
    m_VrHandsWorldMaskDrawn = false;
    const bool calibrationOverlayActive =
        m_MagazineInteractionCalibrationOverlayActive.load(std::memory_order_relaxed);
    const bool drawMagazineDebugBoxes =
        (m_MagazineBoxDebugEnabled || calibrationOverlayActive) &&
        HasFreshMagazineInteractionDebugBoxWork();
    if (!m_IsVREnabled || !m_Game)
        return;

    const bool emptyHandsPlaceholderActive =
        m_ManualInventoryEmptyHandsActive.load(std::memory_order_acquire);
    const bool gloveModeRequested = m_VrHandsEnabled || m_VrHandsGlovesRuntimeFallback;
    if (gloveModeRequested && (!emptyHandsPlaceholderActive || m_GripReleaseDropEnabled) &&
        m_Input && m_VrHandsGlovesEnabled &&
        l4d2vr_input::ActionFrame::Ready(m_InputActionFrame.Read()))
    {
        if (!m_VrHands)
            m_VrHands = std::make_unique<VrHandSystem>();

        if (m_VrHands->EnsureAssetsAvailable(m_VrHandsDebugLog))
        {
            if (m_VrHandsGlovesRuntimeFallback)
            {
                m_VrHandsEnabled = true;
                m_NativeViewmodelHandsOnly = false;
                m_HideArms = m_VrHandsGlovesHideArmsBeforeFallback;
                m_VrHandsGlovesRuntimeFallback = false;
                m_VrHandsGlovesFallbackLogged = false;
            }
        }
        else if (m_VrHands->IsDependencyUnavailable())
        {
            FallbackVrHandsGlovesToNative(m_VrHands->DependencyFailureReason().c_str());
        }
    }

    const bool drawVrGloves =
        m_VrHandsEnabled && (!emptyHandsPlaceholderActive || m_GripReleaseDropEnabled);
    const bool drawScopeLens = IsPhysicalScopeMode() && m_ScopeEnabled && ScopeWeaponEligible();
    if (!drawVrGloves && !m_NativeViewmodelHandsOnly && !drawMagazineDebugBoxes && !drawScopeLens)
        return;

    if (eyeIndex >= 0 && eyeIndex < 2)
    {
        std::lock_guard<std::mutex> lock(m_PhysicalScopeLensMutex);
        m_PhysicalScopeLenses[eyeIndex] = {};
    }

    m_VrHandsActiveEyeView = &view;
    m_VrHandsActiveEyeIndex = eyeIndex;
}

void VR::DrawVrHandsWorldDepthMaskBeforeViewmodel()
{
    if (!m_VrHandsActiveEyeView || m_VrHandsActiveEyeIndex < 0 || m_VrHandsWorldMaskDrawn)
        return;

    const int queueMode = (m_Game != nullptr) ? m_Game->GetMatQueueMode() : 0;
    if (queueMode != 0)
    {
        CRefPtr<IMatRenderContext> renderContextRef;
        if (m_Game && m_Game->m_MaterialSystem)
            renderContextRef = m_Game->m_MaterialSystem->GetRenderContext();
        IMatRenderContext* const renderContext = renderContextRef;
        m_VrHandsWorldMaskDrawn = QueueVrHandsDrawForEye(
            renderContext,
            *m_VrHandsActiveEyeView,
            m_VrHandsActiveEyeIndex,
            VrHandDrawPass::WorldVisibilityMask);
        return;
    }

    m_VrHandsWorldMaskDrawn = DrawVrHandsWorldDepthMaskForEyeImmediate(
        *m_VrHandsActiveEyeView,
        m_VrHandsActiveEyeIndex,
        false);
}

void VR::FinishVrHandsEyeRender()
{
    const CViewSetup* view = m_VrHandsActiveEyeView;
    const int eyeIndex = m_VrHandsActiveEyeIndex;
    const bool worldMaskDrawn = m_VrHandsWorldMaskDrawn;
    m_VrHandsActiveEyeView = nullptr;
    m_VrHandsActiveEyeIndex = -1;
    m_VrHandsWorldMaskDrawn = false;

    if (!view || eyeIndex < 0)
        return;

    const VrHandDrawPass drawPass =
        worldMaskDrawn ? VrHandDrawPass::ViewmodelComposite : VrHandDrawPass::WorldDepth;
    const int queueMode = (m_Game != nullptr) ? m_Game->GetMatQueueMode() : 0;
    if (queueMode != 0)
    {
        CRefPtr<IMatRenderContext> renderContextRef;
        if (m_Game && m_Game->m_MaterialSystem)
            renderContextRef = m_Game->m_MaterialSystem->GetRenderContext();
        IMatRenderContext* const renderContext = renderContextRef;
        QueueVrHandsDrawForEye(renderContext, *view, eyeIndex, drawPass);
        return;
    }

    DrawVrHandsForEye(*view, eyeIndex, drawPass);
    PhysicalScopeLensSnapshot lens{};
    if (ReadPhysicalScopeLens(eyeIndex, lens)) DrawPhysicalScopeLensForEye(*view, eyeIndex, lens);
    NativeThrowArcSnapshot arc{};
    if (ReadNativeThrowArc(arc)) DrawNativeThrowArcForEye(*view, eyeIndex, arc);
}

void VR::ReleaseVrHandsD3DResources()
{
    if (m_VrHands)
        m_VrHands->OnDeviceLost();
}

namespace
{
    int MagazineInteractionFindClientEntityIndex(Game* game, const void* entity)
    {
        if (!game || !game->m_ClientEntityList || !entity)
            return -1;

        int highestIndex = 0;
#ifdef _MSC_VER
        __try
        {
            highestIndex = game->m_ClientEntityList->GetHighestEntityIndex();
        }
        __except (l4d2vr_frame_perf::CountFault())
        {
            return -1;
        }
#else
        highestIndex = game->m_ClientEntityList->GetHighestEntityIndex();
#endif
        if (highestIndex < 1)
            return -1;

        highestIndex = (std::min)(highestIndex, 4096);
        for (int i = 1; i <= highestIndex; ++i)
        {
#ifdef _MSC_VER
            __try
            {
                if (game->m_ClientEntityList->GetClientEntity(i) == entity)
                    return i;
            }
            __except (l4d2vr_frame_perf::CountFault())
            {
                return -1;
            }
#else
            if (game->m_ClientEntityList->GetClientEntity(i) == entity)
                return i;
#endif
        }

        return -1;
    }

    bool MagazineInteractionSoundLooksWeaponRelated(const char* sample)
    {
        if (!sample || !*sample)
            return false;

        std::string lower(sample);
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return lower.find("weapon") != std::string::npos ||
            lower.find("reload") != std::string::npos ||
            lower.find("clip") != std::string::npos ||
            lower.find("mag") != std::string::npos ||
            lower.find("bolt") != std::string::npos ||
            lower.find("slide") != std::string::npos ||
            lower.find("shotgun") != std::string::npos ||
            lower.find("shell") != std::string::npos ||
            lower.find("pump") != std::string::npos ||
            lower.find("rifle") != std::string::npos ||
            lower.find("smg") != std::string::npos ||
            lower.find("pistol") != std::string::npos ||
            lower.find("sniper") != std::string::npos;
    }

    bool MagazineInteractionSoundStartsInsertTail(const char* sample)
    {
        if (!sample || !*sample)
            return false;

        std::string lower(sample);
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return lower.find("clip_in") != std::string::npos ||
            lower.find("clip-in") != std::string::npos ||
            lower.find("clipin") != std::string::npos ||
            lower.find("clip.insert") != std::string::npos ||
            lower.find("mag_in") != std::string::npos ||
            lower.find("mag-in") != std::string::npos ||
            lower.find("magin") != std::string::npos ||
            lower.find("magazine_in") != std::string::npos ||
            lower.find("magazine-in") != std::string::npos ||
            lower.find("magazinein") != std::string::npos ||
            lower.find("mag.insert") != std::string::npos ||
            lower.find("insert") != std::string::npos ||
            lower.find("load_shell") != std::string::npos ||
            lower.find("shell_load") != std::string::npos ||
            lower.find("loadshell") != std::string::npos ||
            lower.find("shellin") != std::string::npos ||
            lower.find("clip_locked") != std::string::npos ||
            lower.find("mag_locked") != std::string::npos ||
            lower.find("magazine_locked") != std::string::npos;
    }

    bool MagazineInteractionSoundLooksClipOut(const char* sample)
    {
        if (!sample || !*sample)
            return false;

        std::string lower(sample);
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return lower.find("clip_out") != std::string::npos ||
            lower.find("clip-out") != std::string::npos ||
            lower.find("clipout") != std::string::npos ||
            lower.find("mag_out") != std::string::npos ||
            lower.find("mag-out") != std::string::npos ||
            lower.find("magout") != std::string::npos ||
            lower.find("magazine_out") != std::string::npos ||
            lower.find("magazine-out") != std::string::npos ||
            lower.find("magazineout") != std::string::npos ||
            lower.find("clip.remove") != std::string::npos ||
            lower.find("mag.remove") != std::string::npos ||
            lower.find("magazine.remove") != std::string::npos;
    }

    enum class MagazineInteractionDelayedSoundStage
    {
        Other,
        Insert,
        Lock,
        Ready,
        SlideBack,
        SlideForward
    };

    std::string MagazineInteractionLowerSoundSample(const std::string& sample)
    {
        std::string lower(sample);
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return lower;
    }

    MagazineInteractionDelayedSoundStage MagazineInteractionClassifyDelayedSound(const std::string& sample)
    {
        const std::string lower = MagazineInteractionLowerSoundSample(sample);
        if (lower.find("clip_in") != std::string::npos ||
            lower.find("clip-in") != std::string::npos ||
            lower.find("clipin") != std::string::npos ||
            lower.find("clip.insert") != std::string::npos ||
            lower.find("mag_in") != std::string::npos ||
            lower.find("mag-in") != std::string::npos ||
            lower.find("magin") != std::string::npos ||
            lower.find("magazine_in") != std::string::npos ||
            lower.find("magazine-in") != std::string::npos ||
            lower.find("magazinein") != std::string::npos ||
            lower.find("mag.insert") != std::string::npos ||
            lower.find("insert") != std::string::npos ||
            lower.find("load_shell") != std::string::npos ||
            lower.find("shell_load") != std::string::npos ||
            lower.find("loadshell") != std::string::npos ||
            lower.find("shellin") != std::string::npos)
        {
            return MagazineInteractionDelayedSoundStage::Insert;
        }
        if (lower.find("clip_locked") != std::string::npos ||
            lower.find("clip-locked") != std::string::npos ||
            lower.find("cliplocked") != std::string::npos ||
            lower.find("mag_locked") != std::string::npos ||
            lower.find("mag-locked") != std::string::npos ||
            lower.find("maglocked") != std::string::npos ||
            lower.find("magazine_locked") != std::string::npos ||
            lower.find("magazine-locked") != std::string::npos ||
            lower.find("magazinelocked") != std::string::npos)
        {
            return MagazineInteractionDelayedSoundStage::Lock;
        }
        if (lower.find("slideback") != std::string::npos ||
            lower.find("slide_back") != std::string::npos ||
            lower.find("slide-back") != std::string::npos ||
            lower.find("boltback") != std::string::npos ||
            lower.find("bolt_back") != std::string::npos ||
            lower.find("bolt-back") != std::string::npos)
        {
            return MagazineInteractionDelayedSoundStage::SlideBack;
        }
        if (lower.find("slideforward") != std::string::npos ||
            lower.find("slide_forward") != std::string::npos ||
            lower.find("slide-forward") != std::string::npos ||
            lower.find("boltforward") != std::string::npos ||
            lower.find("bolt_forward") != std::string::npos ||
            lower.find("bolt-forward") != std::string::npos)
        {
            return MagazineInteractionDelayedSoundStage::SlideForward;
        }
        if (lower.find("ready") != std::string::npos)
            return MagazineInteractionDelayedSoundStage::Ready;
        return MagazineInteractionDelayedSoundStage::Other;
    }

    bool MagazineInteractionSoundLooksNativeReloadTail(const char* sample)
    {
        if (!sample || !*sample)
            return false;

        const MagazineInteractionDelayedSoundStage delayedStage = MagazineInteractionClassifyDelayedSound(sample);
        if (delayedStage != MagazineInteractionDelayedSoundStage::Other ||
            MagazineInteractionSoundStartsInsertTail(sample) ||
            MagazineInteractionSoundLooksClipOut(sample))
        {
            return true;
        }

        const std::string lower = MagazineInteractionLowerSoundSample(sample);
        return lower.find("reload") != std::string::npos ||
            lower.find("clip") != std::string::npos ||
            lower.find("mag_in") != std::string::npos ||
            lower.find("mag-in") != std::string::npos ||
            lower.find("magin") != std::string::npos ||
            lower.find("mag_out") != std::string::npos ||
            lower.find("mag-out") != std::string::npos ||
            lower.find("magout") != std::string::npos ||
            lower.find("magazine") != std::string::npos ||
            lower.find("bolt") != std::string::npos ||
            lower.find("slide") != std::string::npos;
    }

    int MagazineInteractionSoundSpecificityScore(const std::string& sample)
    {
        const std::string lower = MagazineInteractionLowerSoundSample(sample);
        if (lower.find("weapons/rifle/gunother/") != std::string::npos ||
            lower.find("weapons\\rifle\\gunother\\") != std::string::npos ||
            lower.find("weapons/smg/gunother/") != std::string::npos ||
            lower.find("weapons\\smg\\gunother\\") != std::string::npos ||
            lower.find("weapons/pistol/gunother/") != std::string::npos ||
            lower.find("weapons\\pistol\\gunother\\") != std::string::npos ||
            lower.find("weapons/sniper/gunother/") != std::string::npos ||
            lower.find("weapons\\sniper\\gunother\\") != std::string::npos)
        {
            return 0;
        }
        return lower.find("weapon") != std::string::npos ? 1 : 0;
    }

    std::string MagazineInteractionPrepareConsoleSoundSample(const std::string& rawSample)
    {
        size_t start = 0;
        while (start < rawSample.size())
        {
            const char c = rawSample[start];
            if (c == '*' || c == '#' || c == '@' || c == '>' || c == '<' ||
                c == '^' || c == ')' || c == '}' || c == '$' || c == '?' || c == '!')
            {
                ++start;
                continue;
            }
            break;
        }

        std::string sample = rawSample.substr(start);
        if (sample.rfind("sound/", 0) == 0 || sample.rfind("sound\\", 0) == 0)
            sample.erase(0, 6);

        std::string escaped;
        escaped.reserve(sample.size());
        for (char c : sample)
        {
            if (c == '"' || c == '\\')
                escaped.push_back('\\');
            if (c == '\r' || c == '\n' || c == ';')
                continue;
            escaped.push_back(c);
        }
        return escaped;
    }

    std::string MagazineInteractionPrepareSoundSamplePath(const std::string& rawSample)
    {
        size_t start = 0;
        while (start < rawSample.size())
        {
            const char c = rawSample[start];
            if (c == '*' || c == '#' || c == '@' || c == '>' || c == '<' ||
                c == '^' || c == ')' || c == '}' || c == '$' || c == '?' || c == '!')
            {
                ++start;
                continue;
            }
            break;
        }

        std::string sample = rawSample.substr(start);
        if (sample.rfind("sound/", 0) == 0 || sample.rfind("sound\\", 0) == 0)
            sample.erase(0, 6);

        std::string cleaned;
        cleaned.reserve(sample.size());
        for (char c : sample)
        {
            if (c == '\r' || c == '\n' || c == ';' || c == '"')
                continue;
            cleaned.push_back(c);
        }
        return cleaned;
    }

    bool MagazineInteractionPlaySyntheticSound(
        VR* vr,
        const std::string& rawSample,
        std::string& pendingSample,
        std::chrono::steady_clock::time_point& pendingStarted,
        const char* label)
    {
        if (!vr || !vr->m_Game)
            return false;

        const std::string pathSample = MagazineInteractionPrepareSoundSamplePath(rawSample);
        if (pathSample.empty())
            return false;

        const std::string prepared = MagazineInteractionPrepareConsoleSoundSample(rawSample);
        if (prepared.empty())
            return false;

        pendingSample = pathSample;
        pendingStarted = std::chrono::steady_clock::now();
        const std::string command = "playvol \"" + prepared + "\" 1.000";
        vr->m_Game->ClientCmd_Unrestricted(command.c_str());
        Game::logMsg(
            "[VR][MagazineInteraction][Audio] played console synthetic %s sample=%s",
            label ? label : "sound",
            prepared.c_str());
        return true;
    }

    std::string MagazineInteractionNormalizeSoundForCompare(const std::string& rawSample)
    {
        return MagazineInteractionLowerAscii(MagazineInteractionPrepareConsoleSoundSample(rawSample));
    }

    bool MagazineInteractionShouldLetSyntheticSoundPlay(
        std::string& pendingSample,
        std::chrono::steady_clock::time_point& pendingStarted,
        const char* sample,
        std::chrono::steady_clock::time_point now)
    {
        if (!sample || !*sample || pendingSample.empty() ||
            pendingStarted.time_since_epoch().count() == 0)
        {
            return false;
        }

        const float ageSeconds = std::chrono::duration<float>(
            now - pendingStarted).count();
        if (ageSeconds < 0.0f || ageSeconds > 0.12f)
        {
            pendingSample.clear();
            pendingStarted = {};
            return false;
        }

        const std::string pending = MagazineInteractionNormalizeSoundForCompare(
            pendingSample);
        const std::string current = MagazineInteractionNormalizeSoundForCompare(sample);
        if (pending.empty() || current.empty() || pending != current)
            return false;

        pendingSample.clear();
        pendingStarted = {};
        return true;
    }

}

bool VR::CaptureMagazineInteractionSound(int entityIndex, const char* sample, float volume, int flags, int pitch)
{
    if ((m_DualPistolNativeReloadState.load(std::memory_order_acquire) & 1u) != 0u)
        return false;
    constexpr int kSoundChangeVolume = (1 << 0);
    constexpr int kSoundChangePitch = (1 << 1);
    constexpr int kSoundStop = (1 << 2);
    constexpr int kSoundStopLooping = (1 << 5);
    constexpr int kNonStartFlags = kSoundChangeVolume | kSoundChangePitch | kSoundStop | kSoundStopLooping;
    if ((flags & kNonStartFlags) != 0)
        return false;
    if (MagazineInteractionSoundLooksClipEmpty(sample))
        return false;

    if(m_MagazineInteractionEnabled)
    {
        if (MagazineInteractionSoundLooksShotgunFire(sample))
            return false;
        if (MagazineInteractionSoundLooksShotgunPump(sample) && !m_ManualPumpEnabled)
            return false;
    }

    const auto now = std::chrono::steady_clock::now();
    const bool nativeReloadSuppressed =
        m_MagazineInteractionNativeReloadSuppressUntil.time_since_epoch().count() != 0 &&
        now <= m_MagazineInteractionNativeReloadSuppressUntil;
    const bool nativeReloadSound = MagazineInteractionSoundLooksNativeReloadTail(sample);
    const bool waitingForInsertTail =
        m_MagazineInteractionState == MagazineInteractionManualState::WaitingForFreshMagazine ||
        m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazine;
    const bool removingOldMagazine =
        m_MagazineInteractionState == MagazineInteractionManualState::HoldingOldMagazine;
    const bool waitingForBoltAction =
        m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBoltGrab ||
        m_MagazineInteractionState == MagazineInteractionManualState::HoldingBolt ||
        m_MagazineInteractionState == MagazineInteractionManualState::AutoBolting;
    const bool suppressingNativeReload =
        removingOldMagazine ||
        waitingForInsertTail ||
        m_MagazineInteractionState == MagazineInteractionManualState::WaitingForBackendReload ||
        waitingForBoltAction ||
        nativeReloadSuppressed;
    const bool shotgunPhysicalSoundState =
        m_MagazineInteractionShotgunShellMode && (waitingForInsertTail || waitingForBoltAction);
    // Semi-auto pumping (ManualPumpEveryShot off): the game's own pump after a
    // normal shot is heard; only a pump the player still owes is silenced.
    const bool manualPumpSound = m_ManualPumpEnabled && (m_ManualPumpEveryShot || waitingForBoltAction) &&
        IsMagazineInteractionShotgunServerHookActive(m_MagazineInteractionCurrentWeaponId.load(std::memory_order_relaxed)) &&
        MagazineInteractionSoundLooksShotgunPump(sample);
    if (!sample || !*sample || !m_Game ||
        (!m_MagazineInteractionReloadTriggered && !shotgunPhysicalSoundState && !nativeReloadSuppressed && !manualPumpSound) ||
        (!suppressingNativeReload && !manualPumpSound))
    {
        return false;
    }

    const int localPlayerIndex = (m_Game->m_EngineClient != nullptr)
        ? m_Game->m_EngineClient->GetLocalPlayer()
        : -1;
    const bool fromConsoleOrWorld = entityIndex <= 0;
    const bool fromViewmodel = m_MagazineInteractionViewmodelEntityIndex > 0 &&
        entityIndex == m_MagazineInteractionViewmodelEntityIndex;
    if (m_MagazineInteractionWeaponEntityIndex <= 0 && m_MagazineInteractionWeapon)
        m_MagazineInteractionWeaponEntityIndex =
            MagazineInteractionFindClientEntityIndex(m_Game, m_MagazineInteractionWeapon);
    const bool fromActiveWeapon = m_MagazineInteractionWeaponEntityIndex > 0 &&
        entityIndex == m_MagazineInteractionWeaponEntityIndex;
    const bool fromLocalWeaponPath =
        (fromConsoleOrWorld || entityIndex == localPlayerIndex || fromActiveWeapon) &&
        MagazineInteractionSoundLooksWeaponRelated(sample);
    const bool fromShotgunReloadPath =
        m_MagazineInteractionShotgunShellMode && fromLocalWeaponPath;
    if (!fromViewmodel &&
        !fromLocalWeaponPath &&
        !fromShotgunReloadPath &&
        !(nativeReloadSuppressed && nativeReloadSound))
    {
        return false;
    }

    if (fromConsoleOrWorld && MagazineInteractionShouldLetSyntheticSoundPlay(
        m_MagazineInteractionSyntheticClipOutSample,
        m_MagazineInteractionSyntheticClipOutStarted,
        sample,
        now))
    {
        Game::logMsg(
            "[VR][MagazineInteraction][Audio] let synthetic clip-out play sample=%s",
            sample);
        return false;
    }

    if (fromConsoleOrWorld && MagazineInteractionShouldLetSyntheticSoundPlay(
        m_MagazineInteractionSyntheticClipInSample,
        m_MagazineInteractionSyntheticClipInStarted,
        sample,
        now))
    {
        Game::logMsg(
            "[VR][MagazineInteraction][Audio] let synthetic clip-in play sample=%s",
            sample);
        return false;
    }
    if (fromConsoleOrWorld && MagazineInteractionShouldLetSyntheticSoundPlay(
        m_MagazineInteractionSyntheticBoltBackSample,
        m_MagazineInteractionSyntheticBoltBackStarted,
        sample,
        now))
    {
        Game::logMsg(
            "[VR][MagazineInteraction][Audio] let synthetic bolt-back play sample=%s",
            sample);
        return false;
    }
    if (fromConsoleOrWorld && MagazineInteractionShouldLetSyntheticSoundPlay(
        m_MagazineInteractionSyntheticBoltForwardSample,
        m_MagazineInteractionSyntheticBoltForwardStarted,
        sample,
        now))
    {
        Game::logMsg(
            "[VR][MagazineInteraction][Audio] let synthetic bolt-forward play sample=%s",
            sample);
        return false;
    }

    if (manualPumpSound &&
        (fromViewmodel || fromLocalWeaponPath))
    {
        Game::logMsg("[VR][ManualPump] suppressed native automatic pump sound sample=%s", sample);
        return true;
    }

    const bool allowVisibleShotgunNativeReloadSound =
        m_MagazineInteractionShotgunShellMode &&
        !ShouldFreezeMagazineInteractionViewmodel();
    if (!nativeReloadSuppressed && allowVisibleShotgunNativeReloadSound)
    {
        Game::logMsg(
            "[VR][MagazineInteraction][Audio] let visible native shotgun sound play sample=%s state=%d",
            sample,
            static_cast<int>(m_MagazineInteractionState));
        return false;
    }

    if (nativeReloadSuppressed)
    {
        if (!nativeReloadSound)
            return false;
    }
    else if (!MagazineInteractionSoundLooksWeaponRelated(sample) &&
        !MagazineInteractionSoundStartsInsertTail(sample) &&
        !MagazineInteractionSoundLooksClipOut(sample))
    {
        return false;
    }

    if (nativeReloadSuppressed && nativeReloadSound)
    {
        Game::logMsg(
            "[VR][MagazineInteraction][Audio] swallowed native reload sound during suppress window sample=%s state=%d",
            sample,
            static_cast<int>(m_MagazineInteractionState));
        return true;
    }

    if (!MagazineInteractionSoundMatchesCurrentWeapon(this, sample))
    {
        Game::logMsg(
            "[VR][MagazineInteraction][Audio] swallowed mismatched native reload sound weaponId=%d model=%s sample=%s state=%d",
            m_MagazineInteractionWeaponId,
            m_MagazineInteractionMagazineModelName.c_str(),
            sample,
            static_cast<int>(m_MagazineInteractionState));
        return true;
    }

    const MagazineInteractionDelayedSoundStage delayedStage = MagazineInteractionClassifyDelayedSound(sample);
    if (delayedStage == MagazineInteractionDelayedSoundStage::SlideBack)
    {
        const int score = MagazineInteractionSoundSpecificityScore(sample);
        if (score >= m_MagazineInteractionCapturedBoltBackSoundScore)
        {
            m_MagazineInteractionCapturedBoltBackSample = sample;
            m_MagazineInteractionCapturedBoltBackSoundScore = score;
            Game::logMsg(
                "[VR][MagazineInteraction][Audio] captured native bolt-back sample score=%d sample=%s",
                score,
                sample);
        }
    }
    else if (delayedStage == MagazineInteractionDelayedSoundStage::SlideForward)
    {
        const int score = MagazineInteractionSoundSpecificityScore(sample);
        if (score >= m_MagazineInteractionCapturedBoltForwardSoundScore)
        {
            m_MagazineInteractionCapturedBoltForwardSample = sample;
            m_MagazineInteractionCapturedBoltForwardSoundScore = score;
            Game::logMsg(
                "[VR][MagazineInteraction][Audio] captured native bolt-forward sample score=%d sample=%s",
                score,
                sample);
        }
    }

    Game::logMsg(
        "[VR][MagazineInteraction][Audio] swallowed native reload sound sample=%s state=%d",
        sample,
        static_cast<int>(m_MagazineInteractionState));
    return true;
}

// Self-test helper: the centre of the box the support hand must touch to take
// the foregrip (the same box UpdateMagazineInteraction tests).
bool VR::GetTwoHandedGripTargetPoint(Vector& point) const
{
    VrHandMatrix4 world{};
    Vector mins(0.0f, 0.0f, 0.0f), maxs(0.0f, 0.0f, 0.0f);
    if (!TryBuildLeftHandTargetDebugBox(m_VRScale, m_VrHandsTwoHandedGripTargetBoxScale, world, mins, maxs) ||
        !MagazineInteractionMatrixLooksRenderable(world))
        return false;
    const Vector c = (mins + maxs) * 0.5f;
    point = MagazineInteractionMatrixOrigin(world) + MagazineInteractionMatrixAxis(world, 0) * c.x +
        MagazineInteractionMatrixAxis(world, 1) * c.y + MagazineInteractionMatrixAxis(world, 2) * c.z;
    return true;
}

// 2.0.12 (s12 E4 / issue 3 / G4 and every other no-hands, no-control path):
// the watchdog (vr_control_watchdog.h) names the stuck gate and recovers.
void VR::NoteHolsterDrawRequest(int slot, uintptr_t weaponTag, bool leftHand)
{
    m_DrawRequestSlot = slot;
    m_DrawRequestTag = weaponTag;
    m_DrawRequestAtMs = GetTickCount64();
    m_DrawRequestLeft = leftHand;
    m_DrawRequestPhysicalLeft = IsGameplayHandLeftPhysical(leftHand);
}

void VR::UpdateControlWatchdog(C_BasePlayer* player, uint32_t gateBits)
{
    namespace wd = l4d2vr_control_watchdog;
    if (!m_IsVREnabled || !m_Game || !m_Game->m_EngineClient) return;
    const uint64_t now = GetTickCount64();
    wd::Sample s{};
    s.inGame = m_Game->m_EngineClient->IsInGame() && player != nullptr;
    s.alive = s.inGame && (gateBits & (1u | 2u | 8u)) == 0u &&
        m_RenderTpDead.load(std::memory_order_relaxed) == 0u && m_RenderTpObserver.load(std::memory_order_relaxed) == 0u;
    s.firstPerson = m_RenderTpWantsThirdPerson.load(std::memory_order_relaxed) == 0u &&
        m_RenderHasViewEntityOverride.load(std::memory_order_relaxed) == 0u;
    s.paused = (gateBits & 64u) != 0u;
    s.menuOpen = (gateBits & (128u | 256u | 512u)) != 0u || m_MouseModeEnabled;
    s.incapacitated = m_RenderPlayerIncap.load(std::memory_order_relaxed) != 0u;
    s.ledge = m_RenderPlayerLedge.load(std::memory_order_relaxed) != 0u;
    s.controlledBySI = m_RenderPlayerControlledBySI.load(std::memory_order_relaxed) != 0u;
    s.mounted = (gateBits & 8192u) != 0u || m_RenderUsingMountedGun.load(std::memory_order_relaxed) != 0u;
    s.useAction = (gateBits & 32u) != 0u || m_RenderTpSelfMedkit.load(std::memory_order_relaxed) != 0u ||
        m_RenderBeingRevived.load(std::memory_order_relaxed) != 0u || m_RenderRevivingOther.load(std::memory_order_relaxed) != 0u;
    C_WeaponCSBase* active = player ? reinterpret_cast<C_WeaponCSBase*>(player->GetActiveWeapon()) : nullptr;
    const uintptr_t activeTag = reinterpret_cast<uintptr_t>(active);
    s.hasActiveWeapon = active != nullptr;
    s.handsStowed = m_ManualInventoryEmptyHandsActive.load(std::memory_order_acquire) ||
        (activeTag != 0u && ChestSlingHolds(activeTag));
    // 2.0.15 (s15 F12): a carried prop (gascan, propane, oxygen, cola, gnome)
    // has no inventory class and stamps no viewmodel: not a stuck gate.
    s.carryingProp = active && !l4d2vr_holster::WeaponClassForId(static_cast<int>(active->GetWeaponID()));
    const uint64_t drawnAt = m_ViewmodelDrawnAtMs.load(std::memory_order_acquire);
    // Never stamped yet (this draw path not seen): unknown, never "stuck".
    s.msSinceViewmodelDrawn = drawnAt == 0u || now < drawnAt ? 0u : now - drawnAt;
    s.gateBits = gateBits;
    s.controlReady = m_FirstPersonControlReady.load(std::memory_order_acquire);
    s.reloadState = static_cast<int>(m_MagazineInteractionState);
    s.reloadWaitsForServer = m_MagazineInteractionState == MagazineInteractionManualState::WaitingForServerShell ||
        m_MagazineInteractionState == MagazineInteractionManualState::WaitingForServerMagazine ||
        m_MagazineInteractionState == MagazineInteractionManualState::WaitingForServerPistolCycle;
    // 2.0.15: a draw whose item is gone from its slot (replaced by a pickup,
    // used up) can never land: forget it, it is no refusal.
    if (m_DrawRequestSlot >= 0 && player && m_DrawRequestSlot < 5 &&
        reinterpret_cast<uintptr_t>(player->Weapon_GetSlot(m_DrawRequestSlot)) != m_DrawRequestTag)
        m_DrawRequestSlot = -1;
    s.drawPending = m_DrawRequestSlot >= 0 && m_DrawRequestAtMs != 0u;
    s.msSinceDrawRequest = s.drawPending && now >= m_DrawRequestAtMs ? now - m_DrawRequestAtMs : 0u;
    s.drawArrived = s.drawPending && m_DrawRequestTag != 0u && activeTag == m_DrawRequestTag;
    if (s.drawArrived || (s.drawPending && s.msSinceDrawRequest > 5000u))
        m_DrawRequestSlot = -1;

    // 2.0.12 (user): a long gun with no rounds left at all (clip 0, reserve 0)
    // switches to the secondary (pistol/melee) once, 0.4 s after it ran dry, so
    // the player is never left holding a gun the game will not let them use.
    // 2.0.13: classic sends no automatic weapon switches (the game's own
    // out-of-ammo behaviour applies).
    // 2.0.15 (s15 F13): a gun the player has put away is not switched, and the
    // 0.4 s grace starts again for every gun that runs dry (the stamp is
    // cleared whenever the active item is not a held primary).
    const bool heldPrimary = player && active && s.alive && !s.incapacitated && !s.ledge && !s.controlledBySI &&
        !s.mounted && !s.useAction && !s.handsStowed && !ClassicGameplayActive() &&
        reinterpret_cast<uintptr_t>(player->Weapon_GetSlot(0)) == activeTag;
    if (!heldPrimary)
        m_EmptyPrimarySinceMs = 0u;
    if (heldPrimary)
    {
        int clip = -1, reserve = -1, ammoType = -1;
        MagazineInteractionTryReadValue(active, kClip1Offset, clip);
        if (MagazineInteractionTryReadValue(active, kPrimaryAmmoTypeOffset, ammoType) && ammoType >= 0 && ammoType < 32)
            MagazineInteractionTryReadValue(player, kAmmoArrayOffset + ammoType * static_cast<int>(sizeof(int)), reserve);
        const bool infiniteAmmo = m_Game->GetConVarIntDirect("sv_infinite_ammo", -1) > 0;
        const bool dry = clip == 0 && reserve == 0 && !infiniteAmmo && !IsMagazineInteractionManualActive();
        if (!dry)
        {
            m_EmptyPrimarySinceMs = 0u;
            if (m_EmptyPrimarySwitchedTag == activeTag && (clip > 0 || reserve > 0)) m_EmptyPrimarySwitchedTag = 0u;
        }
        else if (m_EmptyPrimarySwitchedTag != activeTag)
        {
            if (m_EmptyPrimarySinceMs == 0u) m_EmptyPrimarySinceMs = now;
            C_WeaponCSBase* const secondary = static_cast<C_WeaponCSBase*>(player->Weapon_GetSlot(1));
            const char* const cls = secondary
                ? l4d2vr_holster::WeaponClassForId(static_cast<int>(secondary->GetWeaponID())) : nullptr;
            if (now - m_EmptyPrimarySinceMs >= 400u && cls)
            {
                char command[64];
                std::snprintf(command, sizeof(command), "use %s", cls);
                m_Game->ClientCmd_Unrestricted(command);
                m_EmptyPrimarySwitchedTag = activeTag;
                Game::logMsg("[VR][Watchdog] long gun weaponId=%d is out of ammo (clip 0, reserve 0): switched to the secondary %s",
                    static_cast<int>(active->GetWeaponID()), cls);
            }
        }
    }

    const wd::Result r = m_ControlWatchdog.Update(s, now);
    if (s.hasActiveWeapon) m_ControlWatchdogTriedSlots = 0u;
    if ((r.cleared & wd::kNoViewmodel) != 0u) m_ControlWatchdogRedeploys = 0u;
    if (r.cleared)
        for (uint32_t bit = 1u; bit < wd::kAll; bit <<= 1u)
            if ((r.cleared & bit) != 0u)
                Game::logMsg("[VR][Watchdog] %s recovered", wd::Name(bit));
    if (!r.recover) return;
    auto weaponClass = [&](C_WeaponCSBase* weapon) -> const char*
    {
        return weapon ? l4d2vr_holster::WeaponClassForId(static_cast<int>(weapon->GetWeaponID())) : nullptr;
    };
    if ((r.recover & wd::kDrawRefused) != 0u)
    {
        // G4 / 2.0.15 (s15 F3): the game refused the draw (an empty gun cannot
        // be deployed): say so in Physical and Classic, tick twice on the hand
        // that squeezed and drop the pending draw state.
        C_WeaponCSBase* const requested = player && m_DrawRequestSlot >= 0
            ? static_cast<C_WeaponCSBase*>(player->Weapon_GetSlot(m_DrawRequestSlot)) : nullptr;
        int clip = -1, reserve = -1, ammoType = -1;
        if (requested)
        {
            if (!MagazineInteractionTryReadValue(requested, kClip1Offset, clip))
                clip = -1;
            if (MagazineInteractionTryReadValue(requested, kPrimaryAmmoTypeOffset, ammoType) && ammoType >= 0 && ammoType < 32 &&
                !MagazineInteractionTryReadValue(player, kAmmoArrayOffset + ammoType * static_cast<int>(sizeof(int)), reserve))
                reserve = -1;
        }
        const int requestedId = requested ? static_cast<int>(requested->GetWeaponID()) : 0;
        const bool infiniteAmmo = m_Game->GetConVarIntDirect("sv_infinite_ammo", -1) > 0;
        const bool outOfAmmo = l4d2vr_reload_rules::DrawRefusedOutOfAmmo(requestedId, clip, reserve, infiniteAmmo);
        TriggerPhysicalHandHapticPulse(m_DrawRequestPhysicalLeft, 0.03f, 60.0f, 0.5f, 2);
        Game::logMsg("[VR][Watchdog] draw refused: slot%d %s was not deployed by the game within %llu ms (clip %d reserve %d%s)",
            m_DrawRequestSlot + 1, weaponClass(requested) ? weaponClass(requested) : "(empty slot)",
            static_cast<unsigned long long>(wd::kDrawRefusedMs), clip, reserve, outOfAmmo ? ": out of ammo" : "");
        if (outOfAmmo)
            ShowHudNotice(std::string(l4d2vr_reload_rules::WeaponDisplayName(requestedId)) + " is out of ammo");
        m_HolsterDrawRefusedCount.fetch_add(1u, std::memory_order_acq_rel);
        // 2.0.15 (s15 F14): a later game switch is the game's own again.
        m_ItemOwners.CancelModSelected();
        // An empty long gun cannot be deployed: give the player the secondary
        // instead, but only into empty hands (2.0.15, s15 F16: never replace
        // an item a hand holds, never drop a carried prop).
        const bool handsEmpty = !active || s.handsStowed;
        const bool squeezedLeft = m_DrawRequestLeft, squeezedPhysicalLeft = m_DrawRequestPhysicalLeft;
        bool substituted = false;
        if (outOfAmmo && m_DrawRequestSlot == 0 && player && handsEmpty && !ClassicGameplayActive())
        {
            C_WeaponCSBase* const secondary = static_cast<C_WeaponCSBase*>(player->Weapon_GetSlot(1));
            const char* const cls = weaponClass(secondary);
            if (cls && reinterpret_cast<uintptr_t>(secondary) != activeTag)
            {
                char command[64];
                std::snprintf(command, sizeof(command), "use %s", cls);
                m_Game->ClientCmd_Unrestricted(command);
                // 2.0.16 (review 2.0.15 C1): it is that hand's draw: it lands in
                // the hand that squeezed, not in the pistol's remembered hand.
                const uintptr_t secondaryTag = reinterpret_cast<uintptr_t>(secondary);
                if (m_AmbidextrousItemHands)
                    m_FreeHandDraw.Start(1, squeezedPhysicalLeft, secondaryTag, now);
                NoteHolsterDrawRequest(1, secondaryTag, squeezedLeft);
                m_DrawRequestPhysicalLeft = squeezedPhysicalLeft;
                substituted = true;
                Game::logMsg("[VR][Watchdog] empty long gun refused: drew the secondary %s instead (%s hand)", cls,
                    squeezedPhysicalLeft ? "left" : "right");
            }
        }
        m_HolsterInstantDrawSlot.store(-1, std::memory_order_release);
        m_HolsterInstantDrawUntilMs.store(0u, std::memory_order_release);
        if (!substituted)
            m_DrawRequestSlot = -1;
    }
    // 2.0.13: the recoveries below deploy weapons by command; classic never
    // automates inputs (and has no stowed or held-item states to get stuck in).
    if (ClassicGameplayActive()) return;

    if ((r.recover & wd::kNoActiveWeapon) != 0u && player)
    {
        unsigned occupied = 0u;
        for (int slot = 0; slot < 5; ++slot)
            if (player->Weapon_GetSlot(slot)) occupied |= 1u << slot;
        const int slot = wd::PickRecoverySlot(occupied, m_ControlWatchdogTriedSlots);
        C_WeaponCSBase* const weapon = slot >= 0 ? static_cast<C_WeaponCSBase*>(player->Weapon_GetSlot(slot)) : nullptr;
        const char* const cls = weaponClass(weapon);
        if (slot >= 0) m_ControlWatchdogTriedSlots |= 1u << slot;
        if (cls)
        {
            char command[64];
            std::snprintf(command, sizeof(command), "use %s", cls);
            m_Game->ClientCmd_Unrestricted(command);
        }
        else if (slot >= 0)
        {
            static const char* kSlots[] = { "slot1", "slot2", "slot3", "slot4", "slot5" };
            m_Game->ClientCmd_Unrestricted(kSlots[slot]);
        }
        // Whatever the hands showed for the lost item is gone with it.
        m_ManualInventoryEmptyHandsActive.store(false, std::memory_order_release);
        if (IsMagazineInteractionManualActive()) CancelMagazineInteractionManual();
        Game::logMsg("[VR][Watchdog] stuck gate: no-active-weapon for %.1f s (inventory 0x%X, gate 0x%X): deploying slot%d %s",
            wd::kNoWeaponMs / 1000.0, occupied, gateBits, slot + 1, cls ? cls : "(none)");
    }
    if ((r.recover & wd::kNoViewmodel) != 0u && active)
    {
        // Deploy the held item again: the viewmodel (and the hands drawn from
        // it) comes back. Only once per episode; later repeats only log.
        const char* cls = m_ControlWatchdogRedeploys++ == 0u ? weaponClass(active) : nullptr;
        if (cls)
        {
            char command[64];
            std::snprintf(command, sizeof(command), "use %s", cls);
            m_Game->ClientCmd_Unrestricted(command);
        }
        Game::logMsg("[VR][Watchdog] stuck gate: no viewmodel (hands) drawn for %.1f s with weaponId=%d held "
            "(stowed=%d controlReady=%d gate 0x%X): %s",
            static_cast<double>(s.msSinceViewmodelDrawn) / 1000.0, static_cast<int>(active->GetWeaponID()),
            s.handsStowed ? 1 : 0, s.controlReady ? 1 : 0, gateBits, cls ? "deployed it again" : "logged only");
    }
    if ((r.recover & wd::kInputGate) != 0u)
    {
        if ((gateBits & 1024u) != 0u) m_SuppressPlayerInput = false;
        Game::logMsg("[VR][Watchdog] stuck gate: VR input gated for %.1f s by 0x%X%s%s%s",
            wd::kInputGateMs / 1000.0, gateBits & wd::kUnexplainedGateBits,
            (gateBits & 4u) ? " [no local player state]" : "", (gateBits & 1024u) ? " [input suppressed: cleared]" : "",
            (gateBits & 2048u) ? " [first-person control not ready]" : "");
    }
    if ((r.recover & wd::kControlNotReady) != 0u)
    {
        // The latch waits for the render path's first-person camera report; a
        // live, unfrozen survivor without a view entity is controllable.
        if (s.alive && s.firstPerson && (gateBits & 32u) == 0u)
            m_FirstPersonControlReady.store(true, std::memory_order_release);
        Game::logMsg("[VR][Watchdog] stuck gate: first-person control not ready for %.1f s (alive=%d firstPerson=%d): %s",
            wd::kControlNotReadyMs / 1000.0, s.alive ? 1 : 0, s.firstPerson ? 1 : 0,
            m_FirstPersonControlReady.load(std::memory_order_acquire) ? "set ready" : "left as is");
    }
    if ((r.recover & wd::kReloadStuck) != 0u)
    {
        Game::logMsg("[VR][Watchdog] stuck gate: reload state %s unchanged (%s): session reset",
            l4d2vr_reload_log::StateName(s.reloadState), s.reloadWaitsForServer ? "no host answer" : "two minutes");
        CancelMagazineInteractionManual();
        ResetMagazineInteractionSession();
        m_MagazineInteractionSuppressLeftInputUntilRelease = false;
        m_ControlWatchdog.RestartReloadClock(now);
    }
}

bool VR::GetMagazineHandPullVolume(MagazineInteractionBoxSnapshot& box, float& reachUnits) const
{
    std::lock_guard<std::mutex> lock(m_MagazineHandPullVolumeMutex);
    if (!m_MagazineHandPullVolumeValid || !m_MagazineHandPullEnabled) return false;
    const float age = std::chrono::duration<float>(std::chrono::steady_clock::now() -
        m_MagazineHandPullVolumeBox.publishedAt).count();
    if (!(age >= -0.01f && age <= 0.25f)) return false;
    box = m_MagazineHandPullVolumeBox;
    reachUnits = m_MagazineHandPullVolumeReach;
    return true;
}

// 2.0.12 (s12 issues 9, 10): downed, the physical reload stays on for a
// pistol, dual pistols or the magnum when the server accepts it.
bool VR::IncapBlocksPhysicalReload() const
{
    if (m_RenderPlayerIncap.load(std::memory_order_acquire) == 0u) return false;
    if (m_RenderPlayerLedge.load(std::memory_order_acquire) != 0u) return true;
    return !(ServerFeature(l4d2vr_features::IncapReload) && l4d2vr_reload_rules::UsableWhileIncapacitated(
        m_MagazineInteractionCurrentWeaponId.load(std::memory_order_relaxed)));
}

#include "vr_dual_reload_bridge.inl"

// 2.0.12 (review s12, "Interaction volumes to show in a local debug view"):
// every grab / interaction volume as a wire outline (vr_debug_volumes.h),
// drawn into the local eye textures only (DrawVrHandsForEyeImmediate). Grey
// (per-type tint) idle, green with a hand inside, yellow where a press would
// take or use it, red where a hand is inside but the press is refused.
void VR::BuildDebugInteractionVolumes(std::vector<l4d2vr_debug_volumes::Line<Vector>>& out)
{
    namespace dv = l4d2vr_debug_volumes;
    using dv::Kind;
    using dv::State;
    out.clear();
    dv::Builder<Vector> b(out, true);
    const float s = std::max(1.0f, m_VRScale);
    const Vector hands[2] = { m_LeftControllerPosAbs, m_RightControllerPosAbs };   // gameplay left (free), right (item)

    // Each hand's 11.5 cm grab sphere (Pavlov) and grab point.
    for (int i = 0; i < 2; ++i)
    {
        b.Sphere(Kind::HandSphere, State::Idle, hands[i], l4d2vr_grab::kHandSphereRadiusMeters * s, 16);
        b.Cross(Kind::HandSphere, State::Idle, hands[i], 0.012f * s);
        // World grip pickup volume (HandContactPickupEnabled): a cube of the same size.
        if (HandContactPickupActive())
        {
            const float e = l4d2vr_grab::kHandSphereRadiusMeters * s;
            b.Box(Kind::Pickup, State::Idle, hands[i], Vector(1, 0, 0), Vector(0, 1, 0), Vector(0, 0, 1),
                Vector(-e, -e, -e), Vector(e, e, e));
        }
    }

    // Holsters, the items hanging on the body, the sling catch, the pouch.
    l4d2vr_holster::BodyFrame frame{};
    if (m_BodyGripInventoryEnabled && m_HolsterPavlovLayoutEnabled && GetHolsterBodyFrame(frame))
    {
        const l4d2vr_holster::Layout& layout = m_HolsterLayout;
        const int highlight = m_HolsterHighlightSlot.load(std::memory_order_acquire);
        const bool itemHandHolds = m_HolsterHandOverOtherZone.load(std::memory_order_acquire) == false &&
            m_HolsterHoverZone[1] == l4d2vr_holster::Zone::None;
        for (int z = 0; z < l4d2vr_holster::kZoneCount; ++z)
        {
            const auto zone = static_cast<l4d2vr_holster::Zone>(z);
            float dl = 1.0e9f, dr = 1.0e9f;
            const bool inLeft = l4d2vr_holster::HandFitsZone(frame, layout, zone, hands[0], dl);
            const bool inRight = l4d2vr_holster::HandFitsZone(frame, layout, zone, hands[1], dr);
            State state = State::Idle;
            if (highlight == z)
                state = State::WouldTake;
            else if (inRight && itemHandHolds && m_HolsterGrabRequiresEmptyHand)
                state = State::Refused;
            else if (inLeft || inRight)
                state = State::Inside;
            const float reach = l4d2vr_holster::ZoneReachMeters(layout, zone) * s;
            switch (l4d2vr_holster::KindOf(layout, zone))
            {
            case l4d2vr_holster::ZoneKind::Sling:
            {
                Vector handle{}, foregrip{};
                l4d2vr_holster::SlingHandle(frame, layout, handle, foregrip);
                b.Capsule(Kind::HolsterZone, state, handle, foregrip, reach);
                b.Sphere(Kind::SlingCatch, State::Idle, handle, m_ChestSlingDropDistanceMeters * s, 28);
                break;
            }
            case l4d2vr_holster::ZoneKind::Hip:
            {
                Vector top{}, bottom{};
                l4d2vr_holster::HipSegment(frame, layout, zone, top, bottom);
                b.Capsule(Kind::HolsterZone, state, top, bottom, reach);
                break;
            }
            case l4d2vr_holster::ZoneKind::Back:
                b.Sphere(Kind::HolsterZone, state, l4d2vr_holster::HeadToWorld(frame, layout.backCenterHead),
                    layout.backRadiusMeters * s, 24);
                break;
            default:
                b.Sphere(Kind::HolsterZone, state, l4d2vr_holster::ZoneCenterWorld(frame, layout, zone), reach, 16);
                break;
            }
            b.Cross(Kind::HolsterZone, state, l4d2vr_holster::ZoneCenterWorld(frame, layout, zone), 0.015f * s);
        }
        // The drawn bodies of the items hanging on the body (+ their grab margin).
        const l4d2vr_holster::BodyItems items = m_HolsterBodyItems;
        for (int z = 0; z < l4d2vr_holster::kZoneCount; ++z)
        {
            if ((items.mask & (1u << z)) == 0u)
                continue;
            const auto zone = static_cast<l4d2vr_holster::Zone>(z);
            const l4d2vr_holster::ItemShape shape = zone == l4d2vr_holster::Zone::Primary
                ? l4d2vr_holster::ItemShape::LongGun : items.shape[z];
            const l4d2vr_holster::ItemPose pose = l4d2vr_holster::BuildItemPose(frame, layout, zone, shape);
            if (!pose.valid)
                continue;
            Vector c{}, h{};
            l4d2vr_holster::ItemBodyBox(shape, c, h);
            const float margin = (l4d2vr_holster::KindOf(layout, zone) == l4d2vr_holster::ZoneKind::Pocket
                ? layout.pocketItemGrabMarginMeters : layout.itemGrabMarginMeters) * s;
            const Vector m(margin, margin, margin);
            b.Box(Kind::ItemBody, highlight == z ? State::WouldTake : State::Idle, pose.origin, pose.axisX, pose.axisY,
                pose.axisZ, c - h - m, c + h + m);
        }
        // Magazine / shell pouch reach.
        // (The pouch the reload really uses: with Pavlov hips the hip the support
        // hand reaches; 2.0.16, review F3.)
        Vector pouch{}, pouchForward{}, pouchRight{};
        if (!MagazineInteractionResolvePavlovPouch(this, pouch, pouchForward, pouchRight))
            pouch = l4d2vr_holster::RootToWorld(frame, l4d2vr_holster::PouchLocal(layout));
        const float pouchReach = l4d2vr_holster::PouchReachMeters(layout) * s;
        const bool atPouch = (hands[0] - pouch).Length() <= pouchReach || (hands[1] - pouch).Length() <= pouchReach;
        b.Sphere(Kind::Pouch, atPouch ? State::Inside : State::Idle, pouch, pouchReach, 16);
        // Adrenaline chest target.
        b.Sphere(Kind::Consumable, State::Idle, l4d2vr_holster::ToWorld(frame, Vector(0.12f, 0.0f, -0.30f)),
            m_AdrenalineGesture.GetParams().hitRadius * s, 12);
    }

    // Pills to the mouth (head frame), adrenaline arm target (the free hand's forearm).
    {
        const l4d2vr_gesture::PillsParams& pills = m_PillsGesture.GetParams();
        Vector forward = m_HmdForward, up = m_HmdUp;
        if (forward.Length() > 0.5f && up.Length() > 0.5f)
        {
            const Vector mouth = m_HmdPosAbs - up * (pills.mouthDown * s) + forward * (pills.mouthForward * s);
            b.Sphere(Kind::Consumable, State::Idle, mouth, pills.radius * s, 12);
        }
        const l4d2vr_gesture::AdrenalineParams& adrenaline = m_AdrenalineGesture.GetParams();
        b.Sphere(Kind::Consumable, State::Idle, m_LeftControllerPosAbs - m_LeftControllerForward * (adrenaline.armBackOffset * s),
            adrenaline.hitRadius * s, 12);
    }

    // Gun parts (viewmodel layer): magazine well / shell port, capture box, bolt/slide/pump.
    {
        MagazineInteractionBoxSnapshot box{};
        if (GetMagazineInteractionBox(box))
            b.Box(Kind::MagWell, m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazine
                ? State::WouldTake : State::Idle, box.origin, box.axisX, box.axisY, box.axisZ, box.mins, box.maxs, true);
        if (m_MagazineInteractionSocketValid)
        {
            const MagazineInteractionBoxSnapshot& capture = m_MagazineInteractionSocketCaptureBox;
            const float r = std::max(0.0f, m_MagazineInteractionSocketCaptureRadiusMeters) * s;
            b.Box(Kind::MagWell, State::Idle, capture.origin, capture.axisX, capture.axisY, capture.axisZ,
                capture.mins - Vector(r, r, r), capture.maxs + Vector(r, r, r), true);
            if (m_MagazineInteractionState == MagazineInteractionManualState::HoldingFreshMagazineForSlap)
                b.Box(Kind::MagSlap, State::WouldTake, capture.origin, capture.axisX, capture.axisY, capture.axisZ,
                    capture.mins, capture.maxs, true);
        }
        MagazineInteractionBoxSnapshot bolt{};
        if (GetMagazineInteractionBoltBox(bolt))
        {
            const float pad = 0.10f * s;
            b.Box(Kind::Bolt, State::Idle, bolt.origin, bolt.axisX, bolt.axisY, bolt.axisZ, bolt.mins, bolt.maxs, true);
            b.Box(Kind::Bolt, State::Idle, bolt.origin, bolt.axisX, bolt.axisY, bolt.axisZ,
                bolt.mins - Vector(pad, pad, pad), bolt.maxs + Vector(pad, pad, pad), true);
        }
        MagazineInteractionBoxSnapshot pouchBox{};
        QAngle pouchAngles{};
        if (MagazineInteractionBuildFreshMagazinePickupBox(this, pouchBox, pouchAngles))
            b.Box(Kind::Pouch, State::Idle, pouchBox.origin, pouchBox.axisX, pouchBox.axisY, pouchBox.axisZ,
                pouchBox.mins, pouchBox.maxs, true);
    }

    // The foregrip (Pavlov per-class box in the gun frame at the gun hand), the pump travel.
    {
        const int weaponId = m_ActiveGunWeaponId.load(std::memory_order_acquire);
        l4d2vr_grab::Box box{};
        const bool supportLeft = MagazineReloadSupportIsLeft();
        const Vector gunPos = supportLeft ? m_RightControllerPosAbs : m_LeftControllerPosAbs;
        const Vector f = supportLeft ? m_RightControllerForward : m_LeftControllerForward;
        const Vector r = supportLeft ? m_RightControllerRight : m_LeftControllerRight;
        const Vector u = supportLeft ? m_RightControllerUp : m_LeftControllerUp;
        if (l4d2vr_grab::ForegripBox(weaponId, box) && f.Length() > 0.5f)
        {
            const Vector& hand = GunHandPoseOffsetMeters();   // right, up, back
            const Vector grip = gunPos + (f * -hand.z + r * hand.x + u * hand.y) * s;
            const Vector center = grip + (f * box.center.x + r * box.center.y + u * box.center.z) * s;
            const Vector support = supportLeft ? m_LeftControllerPosAbs : m_RightControllerPosAbs;
            const Vector d = support - grip;
            const l4d2vr_grab::Vec3 local{ DotProduct(d, f) / s, DotProduct(d, r) / s, DotProduct(d, u) / s };
            const State state = m_VrHandsTwoHandedGripActive ? State::Inside :
                l4d2vr_grab::SphereGap(local, box) <= 0.0f ? State::WouldTake : State::Idle;
            const Vector half(box.half.x * s, box.half.y * s, box.half.z * s);
            b.Box(Kind::Foregrip, state, center, f, r, u, half * -1.0f, half);
            b.Sphere(Kind::Foregrip, State::Idle, center, l4d2vr_grab::kAutoUngripMeters * s, 20);
            if (m_ManualPumpEnabled && (weaponId == 3 || weaponId == 8))
                b.Segment(Kind::Pump, State::Idle, center, center - f * (m_ManualPumpTravelMeters * s));
            // Gun bash tip and the aim ray (the old sight debug line).
            const l4d2vr_gesture::GunBashParams& bash = m_GunBash.GetParams();
            b.Cross(Kind::BashTip, State::Idle, gunPos + f * (bash.tipLength * s), 0.03f * s);
            b.Segment(Kind::SightLine, State::Idle, gunPos, gunPos + f * (2.0f * s));
        }
        // Melee blade: the hand along the item's forward.
        if (m_Game && m_Game->m_IsMeleeWeaponActive)
        {
            const Vector item = m_RightControllerPosAbs;
            b.Segment(Kind::MeleeBlade, State::Idle, item, item + m_RightControllerForward * (0.80f * s));
            b.Cross(Kind::MeleeBlade, State::Idle, item + m_RightControllerForward * (0.80f * s), 0.02f * s);
        }
    }

    // Held spare anchors: fist and thumb-index pinch of both drawn hands.
    {
        std::lock_guard<std::mutex> lock(m_MagazineInteractionHandAnchorMutex);
        for (const NativeHandGrip& grip : m_MagazineInteractionNativeHandGrip)
        {
            if (grip.publishedAt.time_since_epoch().count() == 0)
                continue;
            if (grip.fistValid)
                b.Cross(Kind::HeldSpare, State::Idle, grip.fist, 0.015f * s, true);
            if (grip.pinchValid)
                b.Sphere(Kind::HeldSpare, State::Idle, grip.pinch, 0.01f * s, 8, true);
        }
    }

    // Dual-pistol reload: the stack seat, both slides, the double-magazine pouch.
    if (m_DualPistolsActive.load(std::memory_order_acquire))
    {
        DualReloadSelfTestPoints points{};
        if (GetDualReloadSelfTestPoints(points) && points.enabled)
        {
            b.Sphere(Kind::DualReload, State::Idle, points.freeSeatTarget, 0.12f * s, 12);
            for (int i = 0; i < 2; ++i)
                if (points.slideValid[i])
                    b.Segment(Kind::DualReload, State::Idle, points.slideTarget[i], points.slideBack[i]);
            if (points.pouchValid)
                b.Cross(Kind::DualReload, State::Idle, points.pouchTarget, 0.04f * s);
        }
    }

    // Dropped magazines (visual only, no pickup volume).
    {
        std::lock_guard<std::mutex> lock(m_DroppedMagazineMutex);
        for (const auto& mag : m_DroppedMagazinePool.mags)
            if (mag.active)
                b.Cross(Kind::DroppedMag, State::Idle, mag.position, 0.04f * s);
    }

    // Object pull: the ray and its current target.
    {
        std::lock_guard<std::mutex> lock(m_ObjectPullClientTargetStateMutex);
        const ObjectPullClientTargetSnapshot& t = m_ObjectPullClientTargetSnapshot;
        const Vector from = m_ObjectPullArmPosition.Length() > 0.0f ? m_ObjectPullArmPosition : m_LeftControllerPosAbs;
        if (t.valid && t.hitAnything)
        {
            b.Segment(Kind::ObjectPull, t.entityIndex > 0 ? State::WouldTake : State::Idle, from, t.hitPosition);
            b.Sphere(Kind::ObjectPull, State::Idle, t.hitPosition, m_ObjectPullTargetAssistRadiusMeters * s, 12);
        }
    }

    // Scope lens discs and eye-box cones (scene).
    {
        std::lock_guard<std::mutex> lock(m_PhysicalScopeLensMutex);
        const uint64_t nowMs = GetTickCount64();
        for (const PhysicalScopeLensSnapshot& lens : m_PhysicalScopeLenses)
        {
            if (lens.publishedAt == 0u || nowMs - lens.publishedAt > 500u || !(lens.sceneRadius > 0.0f))
                continue;
            Vector up = lens.sceneUp, fwd = lens.sceneForward;
            Vector right{};
            CrossProduct(fwd, up, right);
            b.Circle(Kind::ScopeEyebox, State::Idle, lens.sceneCenter, right, up, lens.sceneRadius, 20);
            b.Cone(Kind::ScopeEyebox, State::Idle, lens.sceneCenter, fwd * -1.0f, 0.50f * s,
                m_ScopeEyeboxDeg * 3.14159265f / 180.0f, 16);
        }
    }

    // The last hand-throw release point.
    {
        std::lock_guard<std::mutex> lock(m_HandThrowMutex);
        if (m_HandThrowLastReleasePos.Length() > 0.0f)
            b.Cross(Kind::ThrowRelease, State::Idle, m_HandThrowLastReleasePos, 0.05f * s);
    }
}
