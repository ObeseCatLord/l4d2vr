#pragma once

// OpenXR reference-space changes (2.0.12, review s12 E16). A runtime recentre
// (XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING for the space the mod
// tracks in) moves the origin of every tracked pose at once. The mod builds
// the in-game head position from frame-to-frame HMD steps and its yaw from
// the HMD yaw plus a turn offset, so the jump would teleport and turn the
// player. The backend bumps a sequence for a change that really moves the
// space (Monado also sends bursts of identity changes); the tracking update
// then removes the one HMD step that matches the jump within a short window,
// which re-bases the room-scale offset, the turn offset and with them the
// body/holster frame that follows the head. std-only, unit tested.
#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>

namespace l4d2vr_space_rebase
{
    // Bumped by the backend for each change of the tracking space in use
    // whose pose is not the identity (or is unknown).
    inline std::atomic<uint32_t> g_ChangeSequence{ 0u };

    // Rotation (yaw about the up axis, degrees) and translation (metres) of a
    // change pose, poseValid already checked by the caller.
    inline bool IsIdentityChange(float px, float py, float pz, float qx, float qy, float qz, float qw)
    {
        const float translation = std::sqrt(px * px + py * py + pz * pz);
        // |w| close to 1: a rotation of less than ~0.5 degrees.
        const float w = std::fabs(qw);
        (void)qx; (void)qy; (void)qz;
        return translation < 0.005f && w > 0.99999f;
    }

    struct Vec3 { float x = 0.0f, y = 0.0f, z = 0.0f; };
    // The new space's origin in the previous one (OpenXR axes: y up, metres).
    struct Change
    {
        bool known = false;
        Vec3 position{};
        float qx = 0.0f, qy = 0.0f, qz = 0.0f, qw = 1.0f;

        // Where a head that has not moved is in the new space.
        Vec3 InNewSpace(const Vec3& p) const
        {
            const Vec3 v{ p.x - position.x, p.y - position.y, p.z - position.z };
            // v rotated by the conjugate: v + 2w(u x v) + 2u x (u x v), u = -q.xyz
            const float ux = -qx, uy = -qy, uz = -qz;
            const Vec3 t{ 2.0f * (uy * v.z - uz * v.y), 2.0f * (uz * v.x - ux * v.z), 2.0f * (ux * v.y - uy * v.x) };
            return { v.x + qw * t.x + uy * t.z - uz * t.y, v.y + qw * t.y + uz * t.x - ux * t.z,
                v.z + qw * t.z + ux * t.y - uy * t.x };
        }
        float YawDeg() const
        {
            return std::atan2(2.0f * (qx * qz + qw * qy), 1.0f - 2.0f * (qx * qx + qy * qy)) * 57.2957795f;
        }
    };

    // The backend's event thread hands the change to the tracking update. Two
    // changes before the update looked are "unknown" together.
    inline std::mutex g_ChangeMutex;
    inline Change g_LatestChange;
    inline bool g_ChangeWaiting = false;
    inline void PublishChange(const Change& change)
    {
        {
            std::lock_guard<std::mutex> lock(g_ChangeMutex);
            g_LatestChange = change;
            if (g_ChangeWaiting) g_LatestChange.known = false;
            g_ChangeWaiting = true;
        }
        g_ChangeSequence.fetch_add(1u, std::memory_order_acq_rel);
    }
    inline Change TakeChange()
    {
        std::lock_guard<std::mutex> lock(g_ChangeMutex);
        g_ChangeWaiting = false;
        return g_LatestChange;
    }

    // Logs a burst of change events as one line: the first event logs, later
    // ones within kBurstMs only count; the next line after the burst reports
    // how many there were.
    class BurstLog
    {
    public:
        static constexpr uint64_t kBurstMs = 10000;

        // Returns true when this event should write a line; outCount is the
        // number of events folded into the previous burst (0 for the first).
        bool OnEvent(uint64_t nowMs, uint32_t& outFolded)
        {
            outFolded = 0;
            if (m_LastLogMs != 0 && nowMs - m_LastLogMs < kBurstMs)
            {
                ++m_Folded;
                return false;
            }
            outFolded = m_Folded;
            m_Folded = 0;
            m_LastLogMs = nowMs == 0 ? 1 : nowMs;
            return true;
        }

    private:
        uint64_t m_LastLogMs = 0;
        uint32_t m_Folded = 0;
    };

    // Per tracking update: after a change was announced, the first HMD step
    // that is larger than a head can move in one frame is the runtime's jump.
    class Rebaser
    {
    public:
        static constexpr uint64_t kWindowMs = 1500;
        static constexpr float kJumpMeters = 0.12f;  // one frame of head motion is a few centimetres
        static constexpr float kJumpYawDeg = 10.0f;

        static constexpr float kSurelyJumpMeters = 0.5f;   // no head does that in one frame, not even a long one
        static constexpr float kSurelyJumpYawDeg = 60.0f;

        void OnChange(uint64_t nowMs, const Change& change = Change{})
        {
            // A second change within the window: their sum is not known.
            const bool overlap = Pending(nowMs);
            m_Change = change;
            if (overlap) m_Change.known = false;
            m_PendingUntilMs = nowMs + kWindowMs;
        }

        // 2.0.16 (review 2.0.15 C10): with the change's pose known, the step is
        // the jump when the head is nearer to where the change puts it than to
        // where it was. A long frame of real motion is not mistaken for it.
        bool ShouldRebase(uint64_t nowMs, const Vec3& before, const Vec3& after, float yawStepDeg)
        {
            const float step = Distance(before, after);
            if (!m_Change.known || step > kSurelyJumpMeters || std::fabs(yawStepDeg) > kSurelyJumpYawDeg)
                return ShouldRebase(nowMs, step, yawStepDeg);
            if (!Pending(nowMs))
            {
                m_PendingUntilMs = 0;
                return false;
            }
            constexpr float kMetersPerDeg = 0.01f;
            float yawLeft = yawStepDeg + m_Change.YawDeg();
            yawLeft -= 360.0f * std::floor((yawLeft + 180.0f) / 360.0f);
            const float fromOld = step + kMetersPerDeg * std::fabs(yawStepDeg);
            const float fromNew = Distance(m_Change.InNewSpace(before), after) + kMetersPerDeg * std::fabs(yawLeft);
            if (!(fromNew < fromOld))
                return false;
            m_PendingUntilMs = 0;
            return true;
        }

        bool Pending(uint64_t nowMs) const { return m_PendingUntilMs != 0 && nowMs <= m_PendingUntilMs; }

        // True when this frame's step is the jump: the caller drops the step
        // (position) and cancels the yaw change. A window that passes without
        // a jump (the runtime's change did not move the head) just ends.
        bool ShouldRebase(uint64_t nowMs, float stepMeters, float yawStepDeg)
        {
            if (m_PendingUntilMs == 0)
                return false;
            if (nowMs > m_PendingUntilMs)
            {
                m_PendingUntilMs = 0;
                return false;
            }
            if (!(stepMeters > kJumpMeters) && !(std::fabs(yawStepDeg) > kJumpYawDeg))
                return false;
            m_PendingUntilMs = 0;
            return true;
        }

    private:
        static float Distance(const Vec3& a, const Vec3& b)
        {
            const float x = b.x - a.x, y = b.y - a.y, z = b.z - a.z;
            return std::sqrt(x * x + y * y + z * z);
        }
        Change m_Change{};
        uint64_t m_PendingUntilMs = 0;
    };

    // Signed smallest difference b - a in degrees.
    inline float YawStep(float fromDeg, float toDeg)
    {
        float d = toDeg - fromDeg;
        d -= 360.0f * std::floor((d + 180.0f) / 360.0f);
        return d;
    }
}
