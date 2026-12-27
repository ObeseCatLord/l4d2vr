#include "../L4D2VR/vr_backend/reference_space_rebase.h"
#include <cmath>
#include <cstdio>

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

int main()
{
    using namespace l4d2vr_space_rebase;
    CHECK(IsIdentityChange(0, 0, 0, 0, 0, 0, 1));
    CHECK(IsIdentityChange(0.001f, 0, 0, 0, 0, 0, -1));
    CHECK(!IsIdentityChange(0.3f, 0, 0, 0, 0, 0, 1));
    CHECK(!IsIdentityChange(0, 0, 0, 0, 0.2588f, 0, 0.9659f)); // 30 deg yaw

    // No change announced: a big step is real motion (or a hitch), never re-based.
    {
        Rebaser r;
        CHECK(!r.ShouldRebase(1000, 0.5f, 40.0f));
    }
    // Announced: small steps pass through, the jump is taken once.
    {
        Rebaser r;
        r.OnChange(1000);
        CHECK(r.Pending(1000));
        CHECK(!r.ShouldRebase(1010, 0.02f, 1.0f));
        CHECK(r.ShouldRebase(1020, 0.8f, 2.0f));
        CHECK(!r.Pending(1030));
        CHECK(!r.ShouldRebase(1030, 0.8f, 2.0f));
    }
    // A yaw-only recentre.
    {
        Rebaser r;
        r.OnChange(0);
        CHECK(r.ShouldRebase(15, 0.01f, -90.0f));
    }
    // The window ends without a jump (identity-like change that still moved nothing).
    {
        Rebaser r;
        r.OnChange(1000);
        CHECK(!r.ShouldRebase(1000 + Rebaser::kWindowMs + 1, 0.5f, 0.0f));
        CHECK(!r.Pending(1000 + Rebaser::kWindowMs + 2));
    }
    // 2.0.16 (C10): the event's pose tells the jump from a long frame of real motion.
    {
        Change turn{};
        turn.known = true;
        turn.position = { 1.0f, 0.0f, 0.0f };
        turn.qy = 0.38268343f; turn.qw = 0.92387953f;               // 45 degrees about up
        CHECK(std::fabs(turn.YawDeg() - 45.0f) < 0.01f);
        const Vec3 origin = turn.InNewSpace({ 1.0f, 0.0f, 0.0f });
        CHECK(std::fabs(origin.x) < 1e-5f && std::fabs(origin.y) < 1e-5f && std::fabs(origin.z) < 1e-5f);
        // One metre ahead (-z) of the new origin, seen from a space turned 45 degrees to the left.
        const Vec3 ahead = turn.InNewSpace({ 1.0f, 0.0f, -1.0f });
        CHECK(std::fabs(ahead.x - 0.70710678f) < 1e-4f && std::fabs(ahead.z + 0.70710678f) < 1e-4f);

        Change shift{};
        shift.known = true;
        shift.position = { 0.3f, 0.0f, 0.0f };
        Rebaser r;
        r.OnChange(1000, shift);
        const Vec3 head{ 0.0f, 1.6f, 0.0f };
        CHECK(!r.ShouldRebase(1010, head, { 0.01f, 1.6f, 0.0f }, 0.5f));
        CHECK(!r.ShouldRebase(1160, head, { 0.13f, 1.6f, 0.02f }, 11.0f));   // a 150 ms frame, head turning and moving
        CHECK(r.Pending(1160));
        CHECK(r.ShouldRebase(1170, head, { -0.29f, 1.61f, 0.0f }, 0.4f));    // the jump
        CHECK(!r.Pending(1171));
        // A step no head makes is the jump even if the pose does not match.
        r.OnChange(2000, shift);
        CHECK(r.ShouldRebase(2010, head, { 0.9f, 1.6f, 0.0f }, 0.0f));
        // Two changes at once: unknown, the fixed limits apply.
        r.OnChange(3000, shift);
        r.OnChange(3005, shift);
        CHECK(r.ShouldRebase(3010, head, { 0.0f, 1.6f, 0.2f }, 0.0f));
        // The hand-over: a change nobody took yet makes the next one unknown.
        PublishChange(shift);
        CHECK(TakeChange().known);
        PublishChange(shift);
        PublishChange(shift);
        CHECK(!TakeChange().known);
    }
    CHECK(YawStep(170.0f, -170.0f) == 20.0f);
    CHECK(YawStep(-170.0f, 170.0f) == -20.0f);
    {
        BurstLog log;
        uint32_t folded = 99;
        CHECK(log.OnEvent(1000, folded) && folded == 0);
        for (int i = 0; i < 111; ++i)
            CHECK(!log.OnEvent(1100 + i * 10, folded));
        CHECK(log.OnEvent(1000 + BurstLog::kBurstMs + 5, folded) && folded == 111);
    }
    if (g_failures == 0)
        std::printf("vr_space_rebase_tests: all passed\n");
    return g_failures == 0 ? 0 : 1;
}
