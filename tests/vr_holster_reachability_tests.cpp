// Audit s15: every occupied slot has a holster a hand can actually win.
//
// FindZone picks ONE holster for a hand (nearest grab wins, item bodies count,
// the magazine pouch can take the hand away from all of them). The unit tests
// place a hand on one holster at a time; this test sweeps the whole reach
// volume with the REAL geometry (vr_holster.h) for every combination of
// occupied slots, both layouts, both hands of the sidearm (Pavlov hips) and
// with / without the item bodies, and measures the volume in which each
// occupied slot is the one FindZone returns. A slot whose volume is (nearly)
// zero cannot be drawn although its holster "exists".
//
// --report prints the table (smallest winning volume per slot).
#include <limits>
#if defined(VECTOR_PARANOIA) && !defined(VEC_T_NAN)
#define VEC_T_NAN std::numeric_limits<float>::quiet_NaN()
#endif
#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include "../L4D2VR/sdk/vector.h"
#ifdef _MSC_VER
#pragma warning(pop)
#endif
#include "../L4D2VR/vr_holster.h"
#include <cstdio>
#include <cstring>

using namespace l4d2vr_holster;

namespace
{
    constexpr float kS = 40.0f;          // units per metre
    constexpr float kStep = 0.03f;       // grid, metres
    constexpr float kCellLitres = kStep * kStep * kStep * 1000.0f;

    BodyFrame Frame(const Layout& layout, bool leftHanded)
    {
        BodyFrame f = MakeFrame(Vector(100.0f, 50.0f, 1.7f * kS), 0.0f, leftHanded, kS, 1.0f);
        const Vector fwd(1.0f, 0.0f, 0.0f), right(0.0f, -1.0f, 0.0f), up(0.0f, 0.0f, 1.0f);
        ApplyPavlovRoot(f, layout, fwd, right, up, leftHanded, -1.0f);
        return f;
    }

    struct Case
    {
        LayoutKind kind;
        bool offHip;      // Pavlov hips: the sidearm hangs on the off-hand hip
        bool bodies;      // the items' drawn bodies take part (2.0.9)
    };

    int g_failures = 0;
    int g_checks = 0;
    void Check(bool ok, const char* what)
    {
        ++g_checks;
        if (!ok) { std::printf("FAIL %s\n", what); ++g_failures; }
    }
}

int main(int argc, char** argv)
{
    const bool report = argc > 1 && !std::strcmp(argv[1], "--report");
    const Case cases[] = {
        { LayoutKind::Forefront, false, true }, { LayoutKind::Forefront, false, false },
        { LayoutKind::Pavlov, false, true }, { LayoutKind::Pavlov, true, true }, { LayoutKind::Pavlov, false, false },
    };
    for (const Case& c : cases)
    {
        Layout layout = MakeLayout(c.kind);
        layout.secondaryOffHip = c.offHip && layout.pavlovHips;
        const BodyFrame frame = Frame(layout, false);
        // Smallest winning volume (litres) of each slot over all occupied masks
        // that contain it, and the mask where it happens.
        float minLitres[kZoneCount];
        unsigned minMask[kZoneCount];
        bool centreWins[kZoneCount];
        for (int z = 0; z < kZoneCount; ++z) { minLitres[z] = 1.0e9f; minMask[z] = 0u; centreWins[z] = true; }
        for (unsigned mask = 1u; mask < 32u; ++mask)
        {
            BodyItems items{};
            items.mask = c.bodies ? mask : 0u;
            int cells[kZoneCount] = {};
            for (float x = -0.60f; x <= 0.70f; x += kStep)
                for (float y = -0.60f; y <= 0.60f; y += kStep)
                    for (float z = -1.20f; z <= 0.30f; z += kStep)
                    {
                        const Zone zone = FindZone(frame, layout, ToWorld(frame, Vector(x, y, z)), mask, nullptr,
                            c.bodies ? &items : nullptr);
                        if (zone != Zone::None) ++cells[SlotIndex(zone)];
                    }
            for (int z = 0; z < kZoneCount; ++z)
            {
                if ((mask & (1u << z)) == 0u) continue;
                const float litres = static_cast<float>(cells[z]) * kCellLitres;
                if (litres < minLitres[z]) { minLitres[z] = litres; minMask[z] = mask; }
                // Where a hand reaches for the slot (ZoneCenterWorld) it wins.
                if (FindZone(frame, layout, ZoneCenterWorld(frame, layout, static_cast<Zone>(z)), mask, nullptr,
                        c.bodies ? &items : nullptr) != static_cast<Zone>(z))
                    centreWins[z] = false;
            }
        }
        char name[96];
        std::snprintf(name, sizeof(name), "%s%s%s", LayoutKindName(c.kind), c.offHip ? ", sidearm on the off hip" : "",
            c.bodies ? "" : ", holsters only (no item bodies)");
        if (report) std::printf("%s\n", name);
        for (int z = 0; z < kZoneCount; ++z)
        {
            if (report)
                std::printf("  slot%d: smallest winning volume %6.2f l (occupied mask 0x%02X)%s\n", z + 1, minLitres[z], minMask[z],
                    centreWins[z] ? "" : "; its reach point is won by another slot or the pouch for some mask");
            char what[256];
            // A fist is ~0.4 l: below 1 l a hand can hardly find the holster.
            std::snprintf(what, sizeof(what), "%s: slot%d keeps at least 1 litre of winning volume (%.2f l with mask 0x%02X)",
                name, z + 1, minLitres[z], minMask[z]);
            Check(minLitres[z] >= 1.0f, what);
        }
    }
    if (g_failures)
    {
        std::printf("vr_holster_reachability_tests: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("vr_holster_reachability_tests: %d checks passed\n", g_checks);
    return 0;
}
