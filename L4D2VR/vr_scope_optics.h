#pragma once
#include "sdk/vector.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <cstdlib>
#include <limits>

namespace l4d2vr_optics
{
    // The aspect of world geometry in an eye view: the view's own when it has
    // one (it follows the lens, not the render target), else the target's.
    inline float SceneAspect(float viewAspect, int width, int height)
    {
        if (std::isfinite(viewAspect) && viewAspect > 0.1f && viewAspect < 10.0f) return viewAspect;
        return width > 0 && height > 0 ? static_cast<float>(width) / static_cast<float>(height) : 1.0f;
    }
    // The old scope overlay (a flat picture by the gun). With the physical lens
    // configured there is no scope to look through in third person, so it stays
    // hidden there; only the third-person front view shows its picture. (Until
    // 2.0.16 it was fed every frame, hidden, while pinned, downed, healing or
    // spectating: under Proton a 200 ms copy per frame.)
    inline bool LegacyOverlayHidden(bool physicalLens, bool mouseMode, bool thirdPerson, bool thirdPersonFrontView)
    {
        return physicalLens && !mouseMode && thirdPerson && !thirdPersonFrontView;
    }

    inline bool Finite(const Vector& v)
    { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }
    inline bool Normalize(Vector& v)
    {
        if (!Finite(v)) return false;
        const float length = DotProduct(v, v);
        if (!std::isfinite(length) || !(length > 0.000001f)) return false;
        v *= 1.0f / std::sqrt(length); return true;
    }
    // 2.0.12 (s12 issue 18c): 250 ms (was 100): one hitch or a slow frame no
    // longer turns the lens black; the last image is held meanwhile.
    constexpr std::uint64_t kFreshMs = 250u;
    inline bool Fresh(std::uint64_t now, std::uint64_t at)
    { return at != 0u && now >= at && now - at <= kFreshMs; }
    struct Pose { Vector origin{}, forward{}, right{}, up{}; };
    inline bool Valid(const Pose& p)
    { return Finite(p.origin) && Finite(p.forward) && Finite(p.right) && Finite(p.up); }
    inline bool RebaseVector(const Vector& v, const Pose& previous, const Pose& current, Vector& result)
    {
        if (!Finite(v) || !Valid(previous) || !Valid(current)) return false;
        const Vector next = current.forward * DotProduct(v,previous.forward) +
            current.right * DotProduct(v,previous.right) + current.up * DotProduct(v,previous.up);
        if (!Finite(next)) return false;
        result = next; return true;
    }
    inline bool RebasePoint(const Vector& p, const Pose& previous, const Pose& current, Vector& result)
    {
        if (!Finite(p) || !Valid(previous) || !Valid(current)) return false;
        Vector offset(0,0,0);
        if (!RebaseVector(p - previous.origin,previous,current,offset)) return false;
        const Vector next = current.origin + offset;
        if (!Finite(next)) return false;
        result = next; return true;
    }
    inline constexpr bool HasOptic(int id)
    { return id == 6 || id == 10 || id == 34 || id == 35 || id == 36; }
    struct WeaponIdentity
    {
        std::uintptr_t owner = 0u;
        std::uint32_t handle = 0u;
        int id = 0;
        std::uint64_t generation = 0u;
        bool Valid() const { return owner && handle && handle != 0xffffffffu && HasOptic(id) && generation; }
        bool operator==(const WeaponIdentity& other) const
        { return owner == other.owner && handle == other.handle && id == other.id && generation == other.generation; }
    };
    class WeaponTracker
    {
    public:
        const WeaponIdentity& Current() const { return m_Current; }
        bool Observe(std::uintptr_t owner, std::uint32_t handle, int id)
        {
            if (!owner || !handle || handle == 0xffffffffu || !HasOptic(id))
            {
                const bool changed = m_Current.Valid(); m_Current = {}; return changed;
            }
            if (m_Current.Valid() && m_Current.owner == owner && m_Current.handle == handle && m_Current.id == id)
                return false;
            if (m_Generation == (std::numeric_limits<std::uint64_t>::max)())
            { m_Current = {}; return true; }
            m_Current = {owner, handle, id, ++m_Generation}; return true;
        }
    private:
        WeaponIdentity m_Current{};
        std::uint64_t m_Generation = 0u;
    };
    struct ImageStamp
    {
        WeaponIdentity weapon{};
        float magnification = 0.0f;
        std::uint64_t completedAt = 0u;
        std::uint32_t renderEpoch = 0u;
    };
    inline bool ImageMatches(const ImageStamp& image, const WeaponIdentity& weapon,
        float magnification, std::uint32_t renderEpoch, std::uint64_t now)
    {
        return weapon.Valid() && image.weapon == weapon && image.renderEpoch == renderEpoch &&
            Fresh(now, image.completedAt) && std::isfinite(magnification) && magnification >= 1.0f &&
            std::isfinite(image.magnification) && std::fabs(image.magnification - magnification) <= 0.001f;
    }
    inline float Magnification(float controlFov, float maxControlFov, float base)
    {
        if (!std::isfinite(controlFov) || !std::isfinite(maxControlFov) || !std::isfinite(base) ||
            controlFov < 1.0f || maxControlFov < controlFov || maxControlFov >= 179.0f)
            return 1.0f;
        constexpr float radians = 3.14159265358979323846f / 360.0f;
        return std::clamp(base * std::tan(maxControlFov * radians) /
            std::tan(controlFov * radians), 1.0f, 16.0f);
    }
    inline bool ValidClipPlanes(float nearPlane, float farPlane)
    {
        return std::isfinite(nearPlane) && std::isfinite(farPlane) &&
            nearPlane > 0.0f && farPlane > nearPlane;
    }
    inline float ResolveNearPlane(float value, float previous)
    {
        const float fallback = std::isfinite(previous) && previous > 0.0f ? previous : 2.0f;
        return std::clamp(std::isfinite(value) && value > 0.0f ? value : fallback, 0.1f, 64.0f);
    }
    inline bool ValidRenderFov(float fov)
    { return std::isfinite(fov) && fov >= 0.1f && fov <= 120.0f; }
    inline float RenderFov(float radius, float eyeRelief, float magnification)
    {
        if (!std::isfinite(radius) || !std::isfinite(eyeRelief) || !std::isfinite(magnification) ||
            radius <= 0.0f || eyeRelief <= 0.0f || magnification < 1.0f) return 0.0f;
        const float fov = 2.0f * std::atan(radius / (eyeRelief * magnification)) *
            (180.0f / 3.14159265358979323846f);
        return ValidRenderFov(fov) ? fov : 0.0f;
    }
    // How much of the scope picture an eye sees, from where it is behind the
    // rear lens: an eyebox in degrees off the scope's axis.
    // 2.0.12 (s12 issue 18 addendum): full inside `eyeboxDeg` (default 30, was
    // 15), fading to nothing at 1.5x (was 2x from 1x), the eye 1-80 cm behind
    // the lens (was 2-50 cm). Outside it the lens is dimmed, not black
    // (LensBrightness): the picture is there as soon as the scope is roughly
    // in front of the eye, as in HL2VR and Pavlov.
    constexpr float kDefaultEyeboxDeg = 30.0f;  // ScopeEyeboxDeg
    constexpr float kEyeboxFadeFactor = 1.5f;
    constexpr float kMinEyeReliefMeters = 0.01f; // ScopeEyeReliefRangeMeters
    constexpr float kMaxEyeReliefMeters = 0.80f;
    constexpr float kDefaultOutsideEyeboxBrightness = 0.35f; // ScopeOutsideEyeboxBrightness
    struct EyeSample
    {
        float alpha = 0.0f, relief = 0.0f, offAxisDeg = 0.0f;
        bool behind = false; // the eye is behind the lens (it can see the lens face at all)
    };
    inline EyeSample EvaluateEye(const Vector& eye, const Vector& lens, Vector axis,
        float radius, float unitsPerMeter, float magnification, float eyeboxDeg = kDefaultEyeboxDeg,
        float minReliefMeters = kMinEyeReliefMeters, float maxReliefMeters = kMaxEyeReliefMeters)
    {
        if (!Finite(eye) || !Finite(lens) || !Normalize(axis) || !std::isfinite(radius) ||
            !std::isfinite(unitsPerMeter) || !std::isfinite(magnification) || !std::isfinite(eyeboxDeg) ||
            radius <= 0.0f || unitsPerMeter <= 0.0f || magnification < 1.0f)
            return {};
        eyeboxDeg = std::clamp(eyeboxDeg, 1.0f, 60.0f);
        if (!std::isfinite(minReliefMeters) || minReliefMeters < 0.0f) minReliefMeters = kMinEyeReliefMeters;
        if (!std::isfinite(maxReliefMeters) || maxReliefMeters <= minReliefMeters) maxReliefMeters = kMaxEyeReliefMeters;
        const Vector delta = lens - eye;
        const float relief = DotProduct(delta, axis);
        if (!std::isfinite(relief) || relief <= 0.0f) return {};
        const Vector lateral = delta - axis * relief;
        const float offAxisDeg = std::atan2(std::sqrt((std::max)(0.0f, DotProduct(lateral, lateral))), relief) *
            (180.0f / 3.14159265358979323846f);
        EyeSample sample{0.0f, relief, offAxisDeg, true};
        if (relief < minReliefMeters * unitsPerMeter || relief > maxReliefMeters * unitsPerMeter) return sample;
        const float fade = (kEyeboxFadeFactor - 1.0f) * eyeboxDeg;
        sample.alpha = std::clamp((kEyeboxFadeFactor * eyeboxDeg - offAxisDeg) / fade, 0.0f, 1.0f);
        return sample;
    }
    // 2.0.14 (Physical, Pavlov AttachmentSight / Sight_Base): the scope picture
    // is active only while the eye is within maxDistanceMeters of the lens and
    // within maxAxisMeters of the scope's line (point-to-line distance), with
    // the eye behind the lens. A limit <= 0 is off.
    inline bool PavlovActivation(const Vector& eye, const Vector& lens, Vector axis, float unitsPerMeter,
        float maxDistanceMeters, float maxAxisMeters)
    {
        if (!Finite(eye) || !Finite(lens) || !Normalize(axis) || !std::isfinite(unitsPerMeter) ||
            !(unitsPerMeter > 0.0f))
            return false;
        const Vector delta = lens - eye;
        const float along = DotProduct(delta, axis);
        if (!std::isfinite(along) || along <= 0.0f)
            return false;
        if (std::isfinite(maxDistanceMeters) && maxDistanceMeters > 0.0f &&
            std::sqrt(DotProduct(delta, delta)) > maxDistanceMeters * unitsPerMeter)
            return false;
        const Vector lateral = delta - axis * along;
        if (std::isfinite(maxAxisMeters) && maxAxisMeters > 0.0f &&
            std::sqrt((std::max)(0.0f, DotProduct(lateral, lateral))) > maxAxisMeters * unitsPerMeter)
            return false;
        return true;
    }
    // 2.0.14: Pavlov's fixed scope FOV per optic (SceneCapture FOVAngle):
    // Sight_ScopeX8 5.625 deg (AWP, SCAR20 class: the military sniper),
    // Sight_Scope_Kar98 5.332 (Scout), Sight_ACOG 11.25 (SKS: the hunting
    // rifle; the SG552's 4x). 0 for guns without a scope. Used as the scope's
    // control FOV (ScopeMagnificationFovRange) when it was never adjusted.
    inline float PavlovOpticFov(int weaponId)
    {
        switch (weaponId)
        {
        case 35: return 5.625f;  // awp      <- AWP (X8)
        case 10: return 5.625f;  // military <- SCAR20 / AutoSniper class (X8)
        case 36: return 5.332f;  // scout    <- Kar98 scope
        case 6: return 11.25f;   // hunting  <- SKS (ACOG)
        case 34: return 11.25f;  // sg552    <- 4x (ACOG)
        default: return 0.0f;
        }
    }
    // How bright the lens picture is drawn: the eyebox alpha, never below the
    // dimmed "outside the eye box" level while the eye is behind the lens.
    inline float LensBrightness(const EyeSample& sample, float outsideBrightness)
    {
        const float floor = std::isfinite(outsideBrightness) ? std::clamp(outsideBrightness, 0.0f, 1.0f) : 0.0f;
        return std::max(sample.alpha, sample.behind ? floor : 0.0f);
    }
    // Outside the eye box the scope camera renders at this rate (full rate inside).
    constexpr std::uint64_t kDimRenderIntervalMs = 100u;
    inline bool DimRenderDue(std::uint64_t now, std::uint64_t lastRender)
    { return lastRender == 0u || now < lastRender || now - lastRender >= kDimRenderIntervalMs; }
    struct ModelLens
    {
        std::string_view path;
        std::uint32_t checksum;
        int weaponId;
        Vector bindCenter;
        float radius;
    };
    // Rear optic apertures measured from the installed stock LOD0 geometry.
    // Checksum matching excludes replacement models with different geometry.
    inline const ModelLens* FindModel(std::string_view path, std::uint32_t checksum)
    {
        static const ModelLens models[] = {
            {"models/v_models/v_huntingrifle.mdl", 4068759009u, 6, {14.039f, 0.504f, 48.94f}, 0.66f},
            {"models/v_models/v_sniper_military.mdl", 1046396963u, 10, {16.340f, 0.517f, 42.72f}, 0.37f},
            {"models/v_models/v_rif_sg552.mdl", 1582432951u, 34, {16.869f, 0.413f, 44.77f}, 0.46f},
            {"models/v_models/v_snip_awp.mdl", 1241414224u, 35, {15.222f, 0.583f, 43.78f}, 1.20f},
            {"models/v_models/v_snip_scout.mdl", 2116180069u, 36, {14.525f, 0.818f, 53.15f}, 0.80f},
        };
        for (const auto& model : models)
            if (path == model.path && (checksum == model.checksum || checksum == 0u)) return &model;
        return nullptr;
    }
    // 2.0.12 (s12 issue 18.2): a replacement model (a skin) with another
    // checksum keeps the stock lens of its path; most keep the scope where
    // it is. The caller logs it once.
    inline const ModelLens* FindModelOrStock(std::string_view path, std::uint32_t checksum, bool& replacement)
    {
        replacement = false;
        if (const ModelLens* exact = FindModel(path, checksum)) return exact;
        const ModelLens* stock = FindModel(path, 0u);
        replacement = stock != nullptr;
        return stock;
    }
    // ScopeLensOverrides entry "<model>:x,y,z,r" (bone 3 bind space, model
    // units): `model` matches a substring of the model path, e.g.
    // "v_huntingrifle:14.04,0.50,48.94,0.66".
    struct LensOverride { std::string model; Vector bindCenter{}; float radius = 0.0f; };
    inline bool ParseLensOverride(std::string_view entry, LensOverride& out)
    {
        out = {};
        const auto colon = entry.find(':');
        if (colon == std::string_view::npos || colon == 0u) return false;
        std::string name(entry.substr(0, colon));
        while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) name.pop_back();
        while (!name.empty() && (name.front() == ' ' || name.front() == '\t')) name.erase(name.begin());
        if (name.empty()) return false;
        for (char& c : name) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        const std::string numbers(entry.substr(colon + 1));
        float v[4]{};
        int count = 0;
        const char* p = numbers.c_str();
        while (*p && count < 4)
        {
            char* end = nullptr;
            v[count] = std::strtof(p, &end);
            if (end == p || !std::isfinite(v[count])) return false;
            ++count;
            p = end;
            while (*p == ' ' || *p == '\t') ++p;
            if (*p == ',') ++p;
            else break;
        }
        while (*p == ' ' || *p == '\t') ++p;
        if (count != 4 || *p || !(v[3] > 0.01f) || v[3] > 8.0f) return false;
        out.model = name; out.bindCenter = Vector(v[0], v[1], v[2]); out.radius = v[3];
        return true;
    }
}
