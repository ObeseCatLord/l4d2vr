#pragma once

// Always-on, cheap frame-time breakdown (2.0.12, review s12 issue 11 / E3).
// The 2.0.11 logs showed 4-5 fps in third person and spectator views but not
// where the ~200 ms per frame went. The hooks add microseconds and counts to
// a few relaxed atomics; at each outer RenderView the counters of the frame
// that just ended are taken, and a frame longer than 3x the display period
// writes one "[VR][Perf] slow frame" line (at most one per second) naming the
// parts. std-only (no Windows.h) so the decision and the line are unit tested.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <initializer_list>

namespace l4d2vr_frame_perf
{
    enum Counter : int
    {
        kRenderViewUs,      // outer RenderView hook, inclusive
        kStereoUs,          // both eye scenes
        kPasses,            // scene passes (eyes, scope, mirror, front view)
        kExtraPassUs,       // render-to-texture passes after the eyes
        kModelDraws,        // DrawModelExecute calls (outermost)
        kModelDrawUs,       // DrawModelExecute, inclusive (outermost)
        kModelEngineUs,     // of that, inside the engine's own draw
        kWorldPoseCalls,    // player world-model VR pose requests
        kWorldPoseSolves,   // of those, full IK solves (cache misses)
        kWorldPoseUs,
        kWeaponPoseUs,      // held world weapon alignment
        kVrUpdateUs,        // VR::Update
        kCreateMoveUs,
        kHudUs,             // wrist/hand HUD overlays
        kLogLines,
        kLogUs,
        kFaults,            // memory reads and guarded blocks caught by SEH (expensive under Wine)
        // 2.0.16 (review 2.0.15 B3): the phases of VR::Update, in order.
        kUpdLockUs,         // the config lock and the compositor frame lock
        kUpdPreUs,          // up to the submit (menu, focus, self-test shot)
        kUpdSubmitUs,       // SubmitVRTextures
        kUpdPosesUs,        // xrWaitFrame, poses, actions
        kUpdSettingsUs,
        kUpdPlayerUs,
        kUpdTrackingUs,
        kUpdInputUs,
        kUpdTailUs,
        // ... and the waits inside them (and inside the HUD).
        kTextureLockUs,     // m_TextureMutex before the submit
        kDxvkPrepareUs,     // TransferSurface of the eyes and overlays
        kDxvkSyncUs,        // LockSubmissionQueue: flush, CS thread, VkQueue
        kSwapchainWaitUs,   // xrAcquireSwapchainImage + xrWaitSwapchainImage
        kGpuFenceUs,        // the eye and overlay copy fences (the GPU's own work)
        kXrFrameCallsUs,    // xrBeginFrame + xrEndFrame
        kOverlayCopies,     // overlay images copied to the runtime (all of it inside the times above)
        kOverlayCpuCopies,  // of those, through the CPU (an alpha below 1 without the colour scale extension)
        kOverlayCopyUs,
        kCounterCount
    };

    // 2.0.16: running totals of DXVK's own statistics (dxvk_stats.h). The GPU
    // is busy while a submission is unfinished, so frame time minus the idle
    // time is what the GPU (not the game thread) needed.
    struct GpuTotals
    {
        bool valid = false;
        uint64_t gpuIdleUs = 0;
        uint64_t csIdleUs = 0;
        uint64_t csSyncUs = 0;
        uint64_t gpuSyncUs = 0;
        uint64_t draws = 0;
        uint64_t renderPasses = 0;
        uint64_t barriers = 0;
        uint64_t submits = 0;
        uint64_t pipelines = 0;   // graphics pipelines and libraries built so far
    };

    // The difference between two totals (a counter never runs backwards; a new
    // device starts again at 0).
    inline GpuTotals Delta(const GpuTotals& now, const GpuTotals& before)
    {
        GpuTotals d{};
        if (!now.valid || !before.valid)
            return d;
        const auto diff = [](uint64_t a, uint64_t b) { return a > b ? a - b : uint64_t{ 0 }; };
        d.valid = true;
        d.gpuIdleUs = diff(now.gpuIdleUs, before.gpuIdleUs);
        d.csIdleUs = diff(now.csIdleUs, before.csIdleUs);
        d.csSyncUs = diff(now.csSyncUs, before.csSyncUs);
        d.gpuSyncUs = diff(now.gpuSyncUs, before.gpuSyncUs);
        d.draws = diff(now.draws, before.draws);
        d.renderPasses = diff(now.renderPasses, before.renderPasses);
        d.barriers = diff(now.barriers, before.barriers);
        d.submits = diff(now.submits, before.submits);
        d.pipelines = diff(now.pipelines, before.pipelines);
        return d;
    }

    inline std::atomic<uint64_t> g_Counters[kCounterCount]{};

    inline void Add(Counter counter, uint64_t value)
    {
        g_Counters[counter].fetch_add(value, std::memory_order_relaxed);
    }

    // The filter of every guarded block in the mod (EXCEPTION_EXECUTE_HANDLER is
    // 1): "faults" in the line counts them all (2.0.16, review 2.0.15 B4).
    inline int CountFault()
    {
        Add(kFaults, 1);
        return 1;
    }

    inline uint64_t ToUs(std::chrono::steady_clock::duration d)
    {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(d).count();
        return us > 0 ? static_cast<uint64_t>(us) : 0u;
    }

    inline void AddLog(std::chrono::steady_clock::duration d)
    {
        Add(kLogLines, 1);
        Add(kLogUs, ToUs(d));
    }

    // Adds the scope's duration to one counter (and 1 to an optional count).
    class Scope
    {
    public:
        explicit Scope(Counter us, int count = -1)
            : m_Us(us), m_Count(count), m_Start(std::chrono::steady_clock::now()) {}
        ~Scope()
        {
            Add(m_Us, ToUs(std::chrono::steady_clock::now() - m_Start));
            if (m_Count >= 0)
                Add(static_cast<Counter>(m_Count), 1);
        }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        Counter m_Us;
        int m_Count;
        std::chrono::steady_clock::time_point m_Start;
    };

    struct Sample
    {
        uint64_t frameUs = 0;
        uint64_t values[kCounterCount] = {};
        GpuTotals gpu{};   // this frame's share
    };

    // Splits one stretch of code into consecutive phases: each Mark adds the
    // time since the previous one to a counter. Always on (two clock reads).
    class PhaseClock
    {
    public:
        explicit PhaseClock(std::chrono::steady_clock::time_point start) : m_Start(start) {}
        PhaseClock() : m_Start(std::chrono::steady_clock::now()) {}
        uint64_t Mark(Counter counter)
        {
            const auto now = std::chrono::steady_clock::now();
            const uint64_t us = ToUs(now - m_Start);
            Add(counter, us);
            m_Start = now;
            return us;
        }

    private:
        std::chrono::steady_clock::time_point m_Start;
    };

    // Takes (and clears) everything counted since the previous call.
    inline void Take(Sample& out)
    {
        for (int i = 0; i < kCounterCount; ++i)
            out.values[i] = g_Counters[i].exchange(0, std::memory_order_relaxed);
    }

    // Sums frames for an average line (self-test runs compare first and third
    // person with it; a player's log only gets the slow-frame line).
    class Averager
    {
    public:
        void Add(const Sample& s)
        {
            ++m_Frames;
            m_Sum.frameUs += s.frameUs;
            m_MaxFrameUs = s.frameUs > m_MaxFrameUs ? s.frameUs : m_MaxFrameUs;
            for (int i = 0; i < kCounterCount; ++i)
                m_Sum.values[i] += s.values[i];
            if (!s.gpu.valid)
                return;
            m_Sum.gpu.valid = true;
            m_Sum.gpu.gpuIdleUs += s.gpu.gpuIdleUs;
            m_Sum.gpu.csIdleUs += s.gpu.csIdleUs;
            m_Sum.gpu.csSyncUs += s.gpu.csSyncUs;
            m_Sum.gpu.gpuSyncUs += s.gpu.gpuSyncUs;
            m_Sum.gpu.draws += s.gpu.draws;
            m_Sum.gpu.renderPasses += s.gpu.renderPasses;
            m_Sum.gpu.barriers += s.gpu.barriers;
            m_Sum.gpu.submits += s.gpu.submits;
            m_Sum.gpu.pipelines += s.gpu.pipelines;
        }
        uint32_t Frames() const { return m_Frames; }
        uint64_t MaxFrameUs() const { return m_MaxFrameUs; }
        // The average frame since the last Take (pipelines stay a total).
        Sample Take()
        {
            Sample a = m_Sum;
            const uint64_t n = m_Frames ? m_Frames : 1u;
            a.frameUs /= n;
            for (uint64_t& v : a.values)
                v /= n;
            for (uint64_t* v : { &a.gpu.gpuIdleUs, &a.gpu.csIdleUs, &a.gpu.csSyncUs, &a.gpu.gpuSyncUs, &a.gpu.draws,
                    &a.gpu.renderPasses, &a.gpu.barriers, &a.gpu.submits })
                *v /= n;
            *this = Averager{};
            return a;
        }

    private:
        Sample m_Sum{};
        uint32_t m_Frames = 0;
        uint64_t m_MaxFrameUs = 0;
    };

    // Slow frame: longer than 3 display periods (and 50 ms at least, so a
    // 144 Hz headset does not report every 21 ms hitch); one line per second.
    class SlowFrameLog
    {
    public:
        bool ShouldLog(uint64_t frameUs, float displayHz, uint64_t nowMs)
        {
            const float hz = displayHz > 20.0f && displayHz < 1000.0f ? displayHz : 90.0f;
            uint64_t threshold = static_cast<uint64_t>(3.0e6 / hz);
            if (threshold < 50000u)
                threshold = 50000u;
            // A frame of more than 5 s is a load or a pause, not a slow frame.
            if (frameUs <= threshold || frameUs > 5000000u)
                return false;
            ++m_SlowSinceLog;
            if (m_LastLogMs != 0 && nowMs - m_LastLogMs < 1000u)
                return false;
            m_LastLogMs = nowMs == 0 ? 1 : nowMs;
            return true;
        }

        // Slow frames since the previous line (including the one being logged).
        uint32_t TakeSlowCount()
        {
            const uint32_t n = m_SlowSinceLog;
            m_SlowSinceLog = 0;
            return n;
        }

    private:
        uint64_t m_LastLogMs = 0;
        uint32_t m_SlowSinceLog = 0;
    };

    // The second half of the line: what VR::Update waited for, and the GPU.
    inline int FormatParts(char* out, size_t size, const Sample& s)
    {
        const auto ms = [](uint64_t us) { return us / 1000.0; };
        const uint64_t* v = s.values;
        const int n = std::snprintf(out, size,
            " | Update: locks %.1f pre %.1f submit %.1f poses %.1f settings %.1f player %.1f tracking %.1f input %.1f tail %.1f ms"
            " | waits: textureLock %.1f dxvkPrepare %.1f dxvkSync %.1f swapchain %.1f gpuFence %.1f xrFrame %.1f ms"
            " | overlay copies %llu (%llu by the CPU) %.1f ms",
            ms(v[kUpdLockUs]), ms(v[kUpdPreUs]), ms(v[kUpdSubmitUs]), ms(v[kUpdPosesUs]), ms(v[kUpdSettingsUs]),
            ms(v[kUpdPlayerUs]), ms(v[kUpdTrackingUs]), ms(v[kUpdInputUs]), ms(v[kUpdTailUs]),
            ms(v[kTextureLockUs]), ms(v[kDxvkPrepareUs]), ms(v[kDxvkSyncUs]), ms(v[kSwapchainWaitUs]),
            ms(v[kGpuFenceUs]), ms(v[kXrFrameCallsUs]), (unsigned long long)v[kOverlayCopies],
            (unsigned long long)v[kOverlayCpuCopies], ms(v[kOverlayCopyUs]));
        if (n < 0 || static_cast<size_t>(n) >= size || !s.gpu.valid)
            return n;
        const auto busy = [&](uint64_t idle) { return ms(s.frameUs > idle ? s.frameUs - idle : 0); };
        const int g = std::snprintf(out + n, size - static_cast<size_t>(n),
            " | gpu busy %.1f ms, cs thread busy %.1f ms, %llu draws, %llu passes, %llu barriers, %llu submits, %llu new pipelines",
            busy(s.gpu.gpuIdleUs), busy(s.gpu.csIdleUs), (unsigned long long)s.gpu.draws,
            (unsigned long long)s.gpu.renderPasses, (unsigned long long)s.gpu.barriers,
            (unsigned long long)s.gpu.submits, (unsigned long long)s.gpu.pipelines);
        return g < 0 ? n : n + g;
    }

    inline int Format(char* out, size_t size, const Sample& s, float displayHz, uint32_t slowFrames,
        bool thirdPerson, bool observer, bool incap)
    {
        const auto ms = [](uint64_t us) { return us / 1000.0; };
        const uint64_t* v = s.values;
        const uint64_t outside = s.frameUs > v[kRenderViewUs] ? s.frameUs - v[kRenderViewUs] : 0;
        const uint64_t drawOwn = v[kModelDrawUs] > v[kModelEngineUs] ? v[kModelDrawUs] - v[kModelEngineUs] : 0;
        const int head = std::snprintf(out, size,
            "[VR][Perf] slow frame %.1f ms (display %.1f Hz, %u slow since the last line): renderView %.1f ms "
            "(eyes %.1f ms, %llu passes, extra passes %.1f ms) | models %llu: hook %.1f ms + engine %.1f ms | "
            "worldPose %.1f ms (%llu calls, %llu solves) weaponPose %.1f ms | outside renderView %.1f ms: "
            "VR::Update %.1f ms, CreateMove %.1f ms, HUD %.1f ms | log %llu lines %.1f ms | faults %llu | "
            "thirdPerson=%d observer=%d incap=%d",
            ms(s.frameUs), displayHz, slowFrames, ms(v[kRenderViewUs]), ms(v[kStereoUs]),
            (unsigned long long)v[kPasses], ms(v[kExtraPassUs]), (unsigned long long)v[kModelDraws],
            ms(drawOwn), ms(v[kModelEngineUs]), ms(v[kWorldPoseUs]), (unsigned long long)v[kWorldPoseCalls],
            (unsigned long long)v[kWorldPoseSolves], ms(v[kWeaponPoseUs]), ms(outside), ms(v[kVrUpdateUs]),
            ms(v[kCreateMoveUs]), ms(v[kHudUs]), (unsigned long long)v[kLogLines], ms(v[kLogUs]),
            (unsigned long long)v[kFaults], thirdPerson ? 1 : 0, observer ? 1 : 0, incap ? 1 : 0);
        if (head < 0 || static_cast<size_t>(head) >= size)
            return head;
        const int parts = FormatParts(out + head, size - static_cast<size_t>(head), s);
        return parts < 0 ? head : head + parts;
    }
}
