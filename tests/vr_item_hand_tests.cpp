#include "../L4D2VR/vr_item_hand.h"
#include "../L4D2VR/vr_grip_toggle.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

using namespace l4d2vr_item_hand;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

static void TestMapping()
{
    // Right-handed: the item hand is the right controller until the left takes an item.
    CHECK(!ItemHandIsPhysicalLeft(false, false));
    CHECK(ItemHandIsPhysicalLeft(false, true));
    // LeftHanded: mirrored.
    CHECK(ItemHandIsPhysicalLeft(true, false));
    CHECK(!ItemHandIsPhysicalLeft(true, true));
    for (int lh = 0; lh < 2; ++lh)
        for (int left = 0; left < 2; ++left)
            CHECK(ItemHandIsPhysicalLeft(lh != 0, SwappedForPhysicalHand(lh != 0, left != 0)) == (left != 0));
}

static void TestSwitchCommitsOnce()
{
    Switch sw;
    bool swapped = false;
    Reason reason = Reason::None;
    CHECK(!sw.Commit(swapped, reason) && reason == Reason::None);
    sw.Request(true, Reason::HolsterDraw);
    CHECK(sw.Pending() && sw.PendingTarget());
    CHECK(!swapped);                                  // nothing changes before the commit
    CHECK(sw.Commit(swapped, reason) && swapped && reason == Reason::HolsterDraw);
    CHECK(!sw.Pending());
    CHECK(!sw.Commit(swapped, reason) && swapped);    // once
    sw.Request(true, Reason::SlingTake);              // already there: no change, reason reported
    CHECK(!sw.Commit(swapped, reason) && swapped && reason == Reason::SlingTake);
    sw.Request(false, Reason::SlingTake);
    sw.Request(true, Reason::HolsterDraw);            // the last request wins
    CHECK(!sw.Commit(swapped, reason) && swapped);
    sw.Request(false, Reason::Reset);
    sw.Cancel();
    CHECK(!sw.Commit(swapped, reason) && swapped);
}

static void TestOnlyTakesChangeHands()
{
    // 2.0.6: only taking an item from the body moves it to a hand.
    CHECK(ChangesHands(Reason::HolsterDraw));
    CHECK(ChangesHands(Reason::SlingTake));
    CHECK(ChangesHands(Reason::Reset));
    CHECK(ChangesHands(Reason::SelfTest));
    CHECK(!ChangesHands(Reason::None));
    CHECK(AdoptsGrip(Reason::SlingTake));             // the squeezing hand keeps the slung gun
    CHECK(!AdoptsGrip(Reason::HolsterDraw));          // a draw presses afresh next frame
    CHECK(!AdoptsGrip(Reason::Reset));
    CHECK(ChangesHands(Reason::DrawCancel));          // 2.0.11: undo of a draw that never drew
    CHECK(AdoptsGrip(Reason::DrawCancel));            // ... the old hand keeps its grip state
}

static Under At(bool takeable, bool ownHolster, bool foregrip, bool heldItem)
{
    Under u{};
    u.takeable = takeable; u.ownHolster = ownHolster; u.foregrip = foregrip; u.heldItem = heldItem;
    return u;
}

static void TestOwnershipToggle()
{
    const int L = 0, R = 1;
    const Under air = At(false, false, false, false);
    const Under holster = At(true, false, false, false);
    const Under own = At(false, true, false, false);
    const Under handle = At(false, false, false, true);
    const Under fore = At(false, false, true, false);
    Ownership o(true, true);
    CHECK(o.Owner() == -1);
    CHECK(o.Press(R, air) == Action::None);           // an empty squeeze takes nothing
    CHECK(o.Press(R, holster) == Action::Take && o.Owner() == R);
    CHECK(o.Release(R, air) == Action::None && o.Owner() == R);   // letting go never drops
    // The free hand grips the held gun's handle: never ownership.
    CHECK(o.Press(L, handle) == Action::None && o.Owner() == R);
    CHECK(o.Release(L, handle) == Action::None && o.Owner() == R);
    // ... and its foregrip: the support grip, a toggle.
    CHECK(o.Press(L, fore) == Action::SupportGrip && o.Support() && o.Owner() == R);
    CHECK(o.Release(L, fore) == Action::None && o.Support());
    CHECK(o.Press(L, fore) == Action::SupportRelease && !o.Support() && o.Owner() == R);
    // The support hand's squeeze never drops or holsters the gun, wherever it is.
    CHECK(o.Press(L, own) == Action::None && o.Owner() == R);
    // The owner's squeeze in the open drops it (and the support hand lets go).
    CHECK(o.Press(L, fore) == Action::SupportGrip);
    CHECK(o.Press(R, air) == Action::Drop && o.Owner() == -1 && !o.Support());
    // Taken again, the owner's squeeze at its own holster puts it away.
    CHECK(o.Press(R, holster) == Action::Take);
    CHECK(o.Press(R, own) == Action::PutAway && o.Owner() == -1);
    // The only way into the other hand: from the body.
    CHECK(o.Press(L, holster) == Action::Take && o.Owner() == L);
    CHECK(o.Press(R, handle) == Action::None && o.Owner() == L);
    CHECK(o.Press(L, own) == Action::PutAway);
    CHECK(o.Press(R, holster) == Action::Take && o.Owner() == R);
    // A different item from a holster with the free hand: that hand owns it.
    CHECK(o.Press(L, holster) == Action::Take && o.Owner() == L && !o.Support());
}

static void TestOwnershipHold()
{
    const int L = 0, R = 1;
    const Under air = At(false, false, false, false);
    const Under holster = At(true, false, false, false);
    const Under own = At(false, true, false, false);
    const Under fore = At(false, false, true, false);
    Ownership o(false, false);                        // GripToggle=false, held foregrip
    CHECK(o.Press(R, holster) == Action::Take);
    CHECK(o.Press(L, fore) == Action::SupportGrip);
    CHECK(o.Release(L, fore) == Action::SupportRelease && o.Owner() == R);
    CHECK(o.Release(R, air) == Action::Drop && o.Owner() == -1);
    CHECK(o.Press(R, holster) == Action::Take);
    CHECK(o.Release(R, own) == Action::PutAway);
    // Letting go while the other hand holds the foregrip still lets it go
    // (no transfer to the foregrip hand).
    CHECK(o.Press(R, holster) == Action::Take);
    CHECK(o.Press(L, fore) == Action::SupportGrip);
    CHECK(o.Release(R, air) == Action::Drop && o.Owner() == -1 && !o.Support());
}

static void TestRoleRemap()
{
    const int invalid = 0, primary = 1, secondary = 2, weaponGrip = 3, offGrip = 4, jump = 5;
    auto r = [&](int a, bool swapped) { return RemapRole(a, swapped, primary, secondary, weaponGrip, offGrip, invalid); };
    for (int a = 0; a <= 5; ++a)
        CHECK(r(a, false) == a);                // right-handed play is untouched
    CHECK(r(primary, true) == secondary);       // the left trigger fires the left-held gun
    CHECK(r(secondary, true) == primary);       // the right trigger is the free hand's
    CHECK(r(weaponGrip, true) == offGrip);
    CHECK(r(offGrip, true) == weaponGrip);
    CHECK(r(jump, true) == jump);               // sticks and buttons stay
    CHECK(r(invalid, true) == invalid);
    // An unbound partner never replaces a bound action.
    CHECK(RemapRole(primary, true, primary, invalid, weaponGrip, offGrip, invalid) == primary);
}

static void TestToggleAdopt()
{
    using namespace l4d2vr_grip_toggle;
    Toggle toggle;
    Input in{};
    in.active = in.ready = true;
    in.heldItemTag = 9u;
    auto step = [&](bool raw) { in.nowMs += 11u; in.rawDown = raw; return toggle.Update(in); };
    // The old hand holds the item (drawn and taken).
    CHECK(step(true));
    in.takeSerial++;
    CHECK(step(true));
    CHECK(step(false));
    CHECK(toggle.Held());
    // A sling take: the taking hand adopts the item with its grip down, which
    // is not a fresh press (no release, no drop).
    toggle.Adopt(true, true);
    CHECK(step(true));
    CHECK(step(false));                         // letting go keeps it (toggle)
    for (int i = 0; i < 200; ++i) CHECK(step(false));
    CHECK(!step(true));                         // the next squeeze lets go
    // Adopting an item the grip never took keeps it not held.
    Toggle loose;
    Input in2{};
    in2.active = in2.ready = true;
    loose.Adopt(true, false);
    in2.rawDown = true; in2.nowMs = 100u;
    CHECK(!loose.Update(in2));                  // no press edge from the taking squeeze
}

// 2.0.11 (review F1): a free-hand draw that never draws is undone.
static void TestDrawWatch()
{
    DrawWatch watch;
    CHECK(!watch.Update(1u, 10u, false, 0u));       // idle
    watch.Start(5u, 10u, false, true, 1000u);
    CHECK(watch.Active() && !watch.PreviousPhysicalLeft() && watch.PreviousHeld());
    CHECK(!watch.Update(5u, 10u, true, 2000u));     // the hand change is still pending
    CHECK(!watch.Update(5u, 10u, false, 1100u));    // within the window
    CHECK(watch.Update(5u, 10u, false, 1300u));     // no draw: undo once
    CHECK(!watch.Active() && !watch.Update(5u, 10u, false, 1400u));
    watch.Start(5u, 10u, true, false, 1000u);
    CHECK(!watch.Update(6u, 10u, false, 1050u));    // the draw happened
    CHECK(!watch.Active() && !watch.Update(6u, 10u, false, 2000u));
    watch.Start(5u, 10u, true, false, 1000u);
    CHECK(!watch.Update(5u, 11u, false, 1050u));    // another item became active (not this draw's business)
    CHECK(!watch.Active());
    watch.Start(5u, 10u, true, false, 1000u);
    watch.Cancel();                                 // a reset / sling take
    CHECK(!watch.Update(5u, 10u, false, 5000u));
}

// 2.0.15 (s15 bug 1): the free hand's draw changes the hands only when the
// game has switched to the drawn slot; a refused draw moves nothing.
static void TestFreeDrawLandsBeforeHandsChange()
{
    FreeDraw draw;
    CHECK(draw.Update(10u, 0u) == FreeDraw::Result::None);   // idle
    // Magnum (tag 10) active in slot2; the left hand draws the shotgun (tag 20) from slot1.
    CHECK(draw.Start(0, true, 20u, 1000u));
    CHECK(draw.Active() && draw.Pending(20u) && draw.Slot() == 0 && draw.PhysicalLeft());
    CHECK(!draw.Start(0, true, 20u, 1040u));                  // s15 F11: a second squeeze for it sends nothing
    CHECK(draw.Update(10u, 1016u) == FreeDraw::Result::None);  // not switched yet: no hand change
    CHECK(draw.Update(20u, 1050u) == FreeDraw::Result::Landed); // the shotgun is active
    CHECK(draw.Last().slot == 0 && draw.Last().physicalLeft && draw.Last().target == 20u);
    CHECK(!draw.Active() && draw.Update(20u, 1060u) == FreeDraw::Result::None);
    // The game refuses (empty gun): nothing lands within the window.
    CHECK(draw.Start(0, true, 20u, 2000u));
    CHECK(draw.Update(10u, 2900u) == FreeDraw::Result::None);   // a 900 ms answer is still coming
    CHECK(draw.Update(10u, 2000u + FreeDraw::kTimeoutMs) == FreeDraw::Result::Refused);
    CHECK(!draw.Active());
    // s15 F6: another item becoming active (a Use pickup, a game switch) is
    // not this draw's refusal; the draw still lands when its item arrives.
    CHECK(draw.Start(0, true, 20u, 3000u));
    CHECK(draw.Update(30u, 3050u) == FreeDraw::Result::None);
    CHECK(draw.Update(20u, 3400u) == FreeDraw::Result::Landed && draw.Last().physicalLeft);
    // Two holsters within one round trip: each lands by its own entity and hand.
    CHECK(draw.Start(0, true, 20u, 4000u));
    CHECK(draw.Start(2, false, 40u, 4040u));
    CHECK(draw.Update(20u, 4300u) == FreeDraw::Result::Landed && draw.Last().target == 20u && draw.Last().physicalLeft);
    CHECK(draw.Active() && draw.Pending(40u));
    CHECK(draw.Update(40u, 4400u) == FreeDraw::Result::Landed && draw.Last().target == 40u && !draw.Last().physicalLeft);
    // A reset cancels everything; a cancelled target never lands.
    CHECK(draw.Start(2, false, 40u, 5000u));
    draw.CancelTarget(40u);
    CHECK(!draw.Active() && draw.Update(40u, 5050u) == FreeDraw::Result::None);
    CHECK(draw.Start(2, false, 40u, 6000u));
    draw.Cancel();
    CHECK(!draw.Active() && draw.Slot() == -1 && draw.Update(40u, 6050u) == FreeDraw::Result::None);
    CHECK(!draw.Start(-1, true, 20u, 7000u) && !draw.Start(0, true, 0u, 7000u));
    // A draw whose item is no longer carried (replaced by a pickup) is
    // dropped, never reported as refused.
    CHECK(draw.Start(0, true, 20u, 8000u));
    const std::uintptr_t carried[5] = { 50u, 10u, 0u, 0u, 0u };
    draw.Retain(carried, 5);
    CHECK(!draw.Active() && draw.Update(10u, 8000u + FreeDraw::kTimeoutMs) == FreeDraw::Result::None);

    // The landed draw adopts the squeeze: the new item hand holds the item
    // (toggle grip held, no fresh press that could put it straight back).
    CHECK(ChangesHands(Reason::FreeHandDraw) && AdoptsGrip(Reason::FreeHandDraw));
    Switch sw;
    bool swapped = false;
    Reason reason = Reason::None;
    CHECK(!sw.Pending());                         // nothing is requested while the draw is in flight
    sw.Request(SwappedForPhysicalHand(false, true), Reason::FreeHandDraw);
    CHECK(sw.Commit(swapped, reason) && swapped && reason == Reason::FreeHandDraw);
    CHECK(ItemHandIsPhysicalLeft(false, swapped));
    l4d2vr_grip_toggle::Toggle toggle;
    toggle.Adopt(true, true);
    CHECK(toggle.Held());
    l4d2vr_grip_toggle::Input in{};
    in.enabled = true;
    in.active = true;
    in.ready = true;
    in.rawDown = true;
    in.heldItemTag = 20u;
    in.nowMs = 5000u;
    CHECK(toggle.Update(in));                     // still squeezing: held
    in.rawDown = false;
    in.nowMs = 5100u;
    CHECK(toggle.Update(in));                     // let go: a toggle grip keeps it
    CHECK(std::string(ReasonName(Reason::FreeHandDraw)) == "free-hand draw");
}

// 2.0.15: every holster press that takes nothing says why.
static void TestPressRefusal()
{
    CHECK(ClassifyPress(true, true, true, 0, false) == PressRefusal::None);
    CHECK(ClassifyPress(false, true, true, 0, false) == PressRefusal::NotReady);
    CHECK(ClassifyPress(true, false, true, 0, false) == PressRefusal::NoBodyFrame);
    CHECK(ClassifyPress(true, true, true, -1, false) == PressRefusal::NoHolsterInReach);
    // The magnum hand at the shotgun's holster: only an empty hand takes.
    CHECK(ClassifyPress(true, true, false, 0, false) == PressRefusal::HandHolds);
    // The magnum hand at its own hip: that is the put-away, not a refusal of a take.
    CHECK(ClassifyPress(true, true, false, -1, true) == PressRefusal::OwnHolster);
    for (int r = 0; r <= static_cast<int>(PressRefusal::OwnHolster); ++r)
        CHECK(PressRefusalName(static_cast<PressRefusal>(r))[0] != '?');
}

// 2.0.16 (review 2.0.15 C6): the entity handle names an item, not its address.
static void TestItemTag()
{
    CHECK(ItemTagFrom(0u, 0x123456u) == 0u);
    CHECK(ItemTagFrom(0x5000u, 0x123456u) == 0x123456u);
    CHECK(ItemTagFrom(0x5000u, 0u) == 0x5000u && ItemTagFrom(0x5000u, 0xffffffffu) == 0x5000u);
    // New pills at the used-up pills' address: another item, no owner yet.
    const std::uintptr_t rifle = ItemTagFrom(0x4000u, 0x01007u);
    const std::uintptr_t used = ItemTagFrom(0x5000u, 0x01010u), fresh = ItemTagFrom(0x5000u, 0x02010u);
    OwnerHands owners;
    owners.Reset();
    owners.Update(rifle, 0, false, false, false, false, false, 1000u);
    owners.Note(4, true, used);
    CHECK(owners.Update(used, 4, false, false, false, false, false, 5000u).physicalLeft);
    owners.Update(rifle, 0, true, false, false, false, false, 9000u);
    CHECK(!owners.Update(fresh, 4, false, false, false, false, false, 13000u).physicalLeft);
}

// 2.0.16 (review 2.0.15 C8): a level change keeps the hands, a new life does not.
static void TestLevelTransition()
{
    LevelTransition t;
    CHECK(!t.Update(true, false, 1000u));                                  // playing
    CHECK(!t.Update(false, true, 2000u) && !t.Update(false, true, 60000u)); // loading the next map
    CHECK(!t.Update(true, true, 61000u) && !t.Update(true, true, 70000u));  // not placed yet
    CHECK(!t.Update(true, false, 71000u));                                 // in the new map
    CHECK(t.Update(true, true, 80000u));                                   // died there: a new life
    CHECK(!t.Update(true, false, 90000u));
    CHECK(!t.Update(false, true, 100000u));
    CHECK(!t.Update(true, true, 110000u));
    CHECK(t.Update(true, true, 110000u + LevelTransition::kArriveMs));     // spectating in the new map
    LevelTransition menu;
    CHECK(!menu.Update(false, true, 1000u) && menu.Update(false, true, 1000u + LevelTransition::kNoPlayerMs));
}

int main()
{
    TestItemTag();
    TestLevelTransition();
    TestDrawWatch();
    TestFreeDrawLandsBeforeHandsChange();
    TestPressRefusal();
    TestMapping();
    TestSwitchCommitsOnce();
    TestOnlyTakesChangeHands();
    TestOwnershipToggle();
    TestOwnershipHold();
    TestRoleRemap();
    TestToggleAdopt();
    if (g_failures)
    {
        std::printf("vr_item_hand: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("vr_item_hand tests passed\n");
    return 0;
}
