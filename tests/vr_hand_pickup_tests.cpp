// 2.0.16 (review 2.0.15 A1, C3): what the empty hand's contact pickup takes.
#include "../L4D2VR/vr_hand_pickup.h"
#include <cstdio>
#include <limits>

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

int main()
{
    using namespace l4d2vr_hand_pickup;
    // Items and their spawners, never what the client does not offer.
    CHECK(ClassTakesPart("weapon_first_aid_kit_spawn", false, false));
    CHECK(ClassTakesPart("weapon_pain_pills", false, false) && ClassTakesPart("weapon_smg_spawn", false, false));
    CHECK(ClassTakesPart("weapon_pumpshotgun", false, false) && ClassTakesPart("weapon_pipe_bomb_spawn", false, false));
    CHECK(ClassTakesPart("weapon_spawn", false, false) && ClassTakesPart("weapon_melee_spawn", false, false));
    CHECK(!ClassTakesPart("weapon_gascan", false, false) && !ClassTakesPart("weapon_gnome", false, false));
    CHECK(!ClassTakesPart("weapon_cola_bottles", false, false) && !ClassTakesPart("weapon_propanetank", false, false));
    CHECK(!ClassTakesPart("prop_door_rotating", false, false) && !ClassTakesPart("player", false, false));
    CHECK(!ClassTakesPart("prop_minigun", false, false) && !ClassTakesPart(nullptr, false, false) && !ClassTakesPart("", false, false));
    // The off hand takes a pistol only (akimbo), never the magnum.
    CHECK(ClassTakesPart("weapon_pistol", true, false) && ClassTakesPart("weapon_pistol_spawn", true, false));
    CHECK(ClassTakesPart("weapon_spawn", true, true) && !ClassTakesPart("weapon_spawn", true, false));
    CHECK(!ClassTakesPart("weapon_pistol_magnum", true, false) && !ClassTakesPart("weapon_pistol_magnum_spawn", true, false));
    CHECK(!ClassTakesPart("weapon_rifle", true, false));

    // The s15d field case: the kit 4 units from the hand is in reach whatever
    // the hand's distance from the body; 10 cm further along another item loses.
    static_assert(kReachUnits > 10.0f && kReachUnits < 11.0f, "24 cm");
    Nearest<int, 4> n;
    CHECK(n.Count() == 0 && !n.HasClosest());
    n.Offer(1, 8.0f);
    n.Offer(2, 4.0f);
    n.Offer(3, 40.0f);
    n.Offer(4, std::numeric_limits<float>::quiet_NaN());
    n.Offer(5, -1.0f);
    CHECK(n.Count() == 2 && n[0].entity == 2 && n[1].entity == 1);
    CHECK(n.HasClosest() && n.ClosestDistance() == 4.0f);
    // More candidates than places: the nearest stay, in order.
    for (int i = 10; i < 20; ++i)
        n.Offer(i, 0.1f * static_cast<float>(20 - i));
    CHECK(n.Count() == 4);
    for (std::size_t i = 1; i < n.Count(); ++i)
        CHECK(n[i - 1].distance <= n[i].distance);
    CHECK(n[0].entity == 19);
    Nearest<int, 4> far;
    far.Offer(7, 20.0f);
    CHECK(far.Count() == 0 && far.HasClosest() && far.ClosestDistance() == 20.0f);

    // Sight: a hand through a wall takes nothing; around a corner it does.
    CHECK(InSight(true, false, false) && InSight(false, true, true));
    CHECK(!InSight(false, false, true) && !InSight(false, true, false) && !InSight(false, false, false));
    CHECK(SightLineClear(false, 1.0f, 30.0f));
    CHECK(SightLineClear(false, 0.9f, 30.0f));      // stopped 3 units short: the table under the item
    CHECK(!SightLineClear(false, 0.5f, 30.0f));
    CHECK(!SightLineClear(true, 1.0f, 30.0f) && !SightLineClear(false, std::numeric_limits<float>::quiet_NaN(), 30.0f));
    if (g_failures == 0)
        std::printf("vr_hand_pickup_tests: all passed\n");
    return g_failures == 0 ? 0 : 1;
}
