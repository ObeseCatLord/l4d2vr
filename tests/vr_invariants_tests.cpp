// Audit s15: the log-only ownership invariants (L4D2VR/vr_invariants.h).
// Each rule: silent while it holds, one named line when it breaks, rate
// limited. The composed harness (vr_ownership_composed_tests) runs the same
// monitor on every sequence it enumerates.
#include "../L4D2VR/vr_invariants.h"
#include <string>
#include <vector>

namespace inv = l4d2vr_invariant;

static int g_failures = 0;
static int g_checks = 0;
#define CHECK(cond) do { ++g_checks; if (!(cond)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

namespace
{
    struct Rig
    {
        inv::Monitor monitor;
        inv::Sample s;
        std::vector<std::string> lines;
        Rig()
        {
            s.nowMs = 1000u;
            s.watched = true;
            s.slotItem[0] = 0x100u;   // rifle
            s.slotItem[1] = 0x200u;   // pistol
            s.activeItem = 0x200u;
            s.activeSlot = 1;
            s.itemHandLeft = false;
            s.handEmpty[0] = true;    // left: free
            s.handEmpty[1] = false;   // right: holds the pistol
        }
        int Step(std::uint64_t ms = 13u)
        {
            s.nowMs += ms;
            return monitor.Update(s, [this](const char* line) { lines.emplace_back(line); });
        }
        void Run(std::uint64_t ms) { for (std::uint64_t t = 0u; t < ms; t += 13u) Step(); }
        bool Logged(const char* name) const
        {
            const std::string tag = std::string("[VR][Invariant] ") + name + ":";
            for (const std::string& l : lines) if (l.find(tag) == 0u) return true;
            return false;
        }
    };
}

static void TestQuietWhenRulesHold()
{
    Rig r;
    r.Run(2000u);
    // A draw by the free hand that the game answers: the item arrives in that hand.
    r.s.holsterUnderHand[0] = 0;
    r.s.gripDown[0] = true;
    r.Step();
    r.s.gripDown[0] = false;
    r.Run(150u);
    r.s.activeItem = 0x100u; r.s.activeSlot = 0;          // the game switched
    r.Step();
    r.s.itemHandLeft = true; r.s.handEmpty[0] = false; r.s.handEmpty[1] = true;   // one frame later the hand follows
    r.s.holsterUnderHand[0] = -1;
    r.Run(3000u);
    CHECK(r.lines.empty());
    CHECK(r.monitor.TotalAll() == 0u);
    // Put away at its own holster, taken back by the other hand: no violation.
    r.s.inOwnHolster = true;
    r.s.gripDown[0] = true;
    r.Step();
    r.s.stowedItem = 0x100u; ++r.s.stowCount; r.s.handEmpty[0] = true;
    r.s.gripDown[0] = false; r.s.inOwnHolster = false;
    r.Run(1000u);
    r.s.holsterUnderHand[1] = 0;
    r.s.gripDown[1] = true;
    r.Step();
    r.s.stowedItem = 0u; ++r.s.takeCount;                 // taken ...
    r.Step();
    r.s.itemHandLeft = false; r.s.handEmpty[1] = false;   // ... the hand change is applied a frame later
    r.s.gripDown[1] = false; r.s.holsterUnderHand[1] = -1;
    r.Run(3000u);
    CHECK(r.lines.empty());
}

static void TestHeldItemChangedHands()
{
    // The s15 bug: the free hand's squeeze flips the item hand, the game never
    // switches, 300 ms later it flips back.
    Rig r;
    r.Run(1000u);
    r.s.holsterUnderHand[0] = 0;
    r.s.gripDown[0] = true;
    r.Step();
    r.s.itemHandLeft = true;             // the still-active pistol is drawn in the left hand
    r.s.handEmpty[0] = false; r.s.handEmpty[1] = true;
    r.Step();
    CHECK(r.Logged("held-item-changed-hands"));
    r.Run(300u);
    r.s.itemHandLeft = false;            // ... and back
    r.s.handEmpty[0] = true; r.s.handEmpty[1] = false;
    r.s.gripDown[0] = false;
    r.Step();
    CHECK(r.monitor.Total(inv::Id::HeldItemChangedHands) == 2u);
    // Rate limit: the second one within 10 s is counted, not logged.
    size_t count = 0u;
    for (const std::string& l : r.lines) if (l.find("held-item-changed-hands") != std::string::npos) ++count;
    CHECK(count == 1u);
    // The draw itself was never answered either.
    r.Run(1600u);
    CHECK(r.Logged("draw-not-answered"));
    // After 10 s the next violation is logged with the number left out.
    r.Run(10000u);
    r.s.itemHandLeft = true;
    r.Step();
    CHECK(r.lines.back().find("held-item-changed-hands") != std::string::npos &&
        r.lines.back().find("(+1 more") != std::string::npos);
}

static void TestDrawAnswers()
{
    // Refused with a reason: answered. The item arriving afterwards: the
    // refusal was latency.
    Rig r;
    r.Run(500u);
    r.s.holsterUnderHand[0] = 0;
    r.s.gripDown[0] = true;
    r.Step();
    r.s.gripDown[0] = false;
    r.Run(310u);
    ++r.s.refusedCount;
    r.Step();
    r.Run(100u);
    r.s.activeItem = 0x100u; r.s.activeSlot = 0;   // 410 ms after the squeeze
    r.Step();
    CHECK(r.Logged("refused-but-drawn"));
    // It arrived, but in the hand that did not draw it.
    r.Run(1600u);
    CHECK(r.Logged("draw-in-wrong-hand"));
    CHECK(!r.Logged("draw-not-answered"));

    // A hand that holds something is not expected to take (2.0.12).
    Rig h;
    h.Run(500u);
    h.s.holsterUnderHand[1] = 0;
    h.s.gripDown[1] = true;
    h.Step();
    h.s.gripDown[1] = false;
    h.Run(3000u);
    CHECK(h.lines.empty());

    // Losing control (incapacitated) cancels what was pending.
    Rig d;
    d.Run(500u);
    d.s.holsterUnderHand[0] = 0;
    d.s.gripDown[0] = true;
    d.Step();
    d.s.watched = false;
    d.Run(3000u);
    d.s.watched = true;
    d.Run(3000u);
    CHECK(d.lines.empty());
}

static void TestPutAwayToggleStowDropClassic()
{
    Rig r;
    r.Run(500u);
    // The owner squeezes inside the item's own holster and nothing is stowed.
    r.s.inOwnHolster = true;
    r.s.toggleHeld = true;
    r.s.gripDown[1] = true;
    r.Step();
    r.s.gripDown[1] = false; r.s.toggleHeld = false;
    r.Run(500u);
    CHECK(r.Logged("put-away-eaten"));
    r.s.inOwnHolster = false;

    // The toggle "holds" while the item is stowed and both grips are up.
    r.s.stowedItem = r.s.activeItem; r.s.handEmpty[1] = true; r.s.toggleHeld = true;
    r.Run(1600u);
    CHECK(r.Logged("toggle-holds-nothing"));
    r.s.toggleHeld = false;

    // The stowed mark outlives the item.
    r.s.activeItem = 0x100u; r.s.activeSlot = 0;
    r.Run(200u);
    CHECK(r.Logged("stowed-item-not-active"));
    r.s.stowedItem = 0u;

    // A drop request although dropping is off.
    ++r.s.dropSendCount;
    r.Step();
    CHECK(r.Logged("drop-sent"));

    // A put-away with no squeeze behind it (a replacement pickup stowed the new item).
    Rig p;
    p.Run(2000u);
    p.s.activeItem = 0x300u; p.s.slotItem[1] = 0x300u;    // the magnum replaced the pistol
    p.Step();
    p.s.stowedItem = 0x300u; ++p.s.stowCount; p.s.handEmpty[1] = true;
    p.Step();
    CHECK(p.Logged("stow-without-squeeze"));

    // Hold grips: holding the squeeze inside the own holster is not a put-away;
    // letting go there is.
    Rig h;
    h.s.toggleMode = false;
    h.Run(500u);
    h.s.inOwnHolster = true;
    h.s.gripDown[1] = true;
    h.Run(1500u);
    CHECK(h.lines.empty());
    h.s.gripDown[1] = false;
    h.Run(500u);
    CHECK(h.Logged("put-away-eaten"));

    // Classic with a physical state.
    Rig c;
    c.s.classic = true;
    c.Run(200u);
    CHECK(c.lines.empty());
    c.s.toggleHeld = true;
    c.Step();
    CHECK(c.Logged("classic-physical-state"));
    // Classic holsters are selectors: no draw expectations.
    Rig cs;
    cs.s.classic = true;
    cs.s.holsterUnderHand[0] = 0;
    cs.Run(100u);
    cs.s.gripDown[0] = true;
    cs.Step();
    cs.s.gripDown[0] = false;
    cs.Run(3000u);
    CHECK(cs.lines.empty());
}

// 2.0.15 (s15b #5): self-test shortcuts (a setup stow, a scripted hand change)
// are not player actions: no line; the same changes by play still are.
static void TestSelfTestShortcutsExempt()
{
    Rig r;
    r.Run(1000u);
    ++r.s.shortcutCount;                       // the self-test puts the pistol away for a draw
    r.s.stowedItem = 0x200u; ++r.s.stowCount; r.s.handEmpty[1] = true;
    r.Run(500u);
    r.s.stowedItem = 0u; r.s.handEmpty[1] = false;
    r.Run(500u);
    ++r.s.shortcutCount;                       // the self-test moves the item to the left hand
    r.s.itemHandLeft = true; r.s.handEmpty[0] = false; r.s.handEmpty[1] = true;
    r.Run(1000u);
    CHECK(r.lines.empty());
    // The same moves without a shortcut are reported.
    r.Run(2000u);
    r.s.itemHandLeft = false; r.s.handEmpty[0] = true; r.s.handEmpty[1] = false;
    r.Step();
    CHECK(r.Logged("held-item-changed-hands"));
    r.Run(1000u);
    r.s.stowedItem = 0x200u; ++r.s.stowCount; r.s.handEmpty[1] = true;
    r.Step();
    CHECK(r.Logged("stow-without-squeeze"));
}

int main()
{
    TestSelfTestShortcutsExempt();
    TestQuietWhenRulesHold();
    TestHeldItemChangedHands();
    TestDrawAnswers();
    TestPutAwayToggleStowDropClassic();
    for (int i = 0; i < static_cast<int>(inv::Id::Count); ++i)
        CHECK(std::string(inv::Name(static_cast<inv::Id>(i))) != "?");
    if (g_failures)
    {
        std::printf("vr_invariants_tests: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("vr_invariants_tests: %d checks passed\n", g_checks);
    return 0;
}
