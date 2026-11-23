// Audit s15: composed ownership harness.
//
// Drives the DLL's real std-only ownership / holster / grip / drop / owner /
// watchdog headers TOGETHER (tests/ownership_sim/glue_model.h) against a fake
// Left 4 Dead 2 inventory (tests/ownership_sim/fake_l4d2.h), enumerates short
// event sequences and checks invariants after every frame.
//
//   1. Calibration: two sequences of the s15 field log must come out line for
//      line. A model that cannot reproduce the known bug proves nothing.
//   2. Enumeration: breadth first over "bursts" (one event, or two events a
//      short time apart) separated by a 3 s settle; settled states are
//      de-duplicated, so the first sequence that breaks an invariant is a
//      shortest one.
//   3. Manifest: the violations known at 2.0.14 are listed in
//      tests/ownership_sim/known_violations.inc. The test passes while the
//      set found equals the manifest, fails on a NEW violation, and says which
//      known ones no longer happen (fixed: remove them from the manifest).
//
// Usage: vr_ownership_composed_tests [--depth N] [--full] [--report] [--trace ID]
//   default   the ctest configuration (depth 2, a few seconds)
//   --full    every configuration, depth 3 (minutes)
//   --report  print every violation with its minimal sequence (markdown)
//   --trace   replay the minimal sequence of one violation id with the log
#include "ownership_sim/glue_model.h"
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace
{
    using sim::Game;
    using sim::Inputs;
    using sim::Loc;
    using sim::Mod;

    constexpr std::uint64_t kFrameMs = 13u;      // 75 Hz
    constexpr std::uint64_t kSettleMs = 3000u;

    // ------------------------------------------------------------------ events
    enum class Ev : int
    {
        Tap,            // hand a: move to loc b, squeeze and let go (104 ms)
        Hold,           // hand a: move to loc b, squeeze and keep squeezing
        Release,        // hand a: let go
        Pickup,         // Use on a world item of weapon id b
        RunDry,         // fire the active gun until clip 0 / reserve 0
        UseUp,          // heal / swallow / throw / deploy the active consumable
        ThrowCarried,   // trigger release with a carried prop
        Incap, Revive, Pin, Unpin, Ledge, Unledge,
        ServerSwitch,   // the server makes slot b active (script, other plugin)
        Refill,         // ammo pile
        UseTrigger,     // hold Use, pull and release the item hand's trigger
    };
    struct Event
    {
        Ev ev = Ev::Tap;
        int a = 0;      // physical hand (0 left, 1 right)
        int b = 0;      // loc / weapon id / slot
    };
    struct Step
    {
        Event event{};
        int gapMs = 0;  // time after the event before the next one (0 = settle)
    };

    std::string Describe(const Event& e)
    {
        char text[160];
        const char* hand = e.a == 0 ? "left" : "right";
        switch (e.ev)
        {
        case Ev::Tap: std::snprintf(text, sizeof(text), "%s hand: squeeze at %s", hand, sim::LocName(static_cast<Loc>(e.b))); break;
        case Ev::Hold: std::snprintf(text, sizeof(text), "%s hand: squeeze and hold at %s", hand, sim::LocName(static_cast<Loc>(e.b))); break;
        case Ev::Release: std::snprintf(text, sizeof(text), "%s hand: let go", hand); break;
        case Ev::Pickup: std::snprintf(text, sizeof(text), "pick up a %s (Use)", sim::WeaponName(e.b)); break;
        case Ev::RunDry: std::snprintf(text, sizeof(text), "fire the held gun dry (clip 0, reserve 0)"); break;
        case Ev::UseUp: std::snprintf(text, sizeof(text), "use the held consumable up (heal / pills / throw)"); break;
        case Ev::ThrowCarried: std::snprintf(text, sizeof(text), "throw the carried prop"); break;
        case Ev::Incap: std::snprintf(text, sizeof(text), "the player is incapacitated"); break;
        case Ev::Revive: std::snprintf(text, sizeof(text), "the player is revived"); break;
        case Ev::Pin: std::snprintf(text, sizeof(text), "a special infected pins the player"); break;
        case Ev::Unpin: std::snprintf(text, sizeof(text), "the player is freed"); break;
        case Ev::Ledge: std::snprintf(text, sizeof(text), "the player hangs from a ledge"); break;
        case Ev::Unledge: std::snprintf(text, sizeof(text), "the player is pulled up"); break;
        case Ev::ServerSwitch: std::snprintf(text, sizeof(text), "the server switches to slot%d", e.b + 1); break;
        case Ev::Refill: std::snprintf(text, sizeof(text), "ammo refilled"); break;
        case Ev::UseTrigger: std::snprintf(text, sizeof(text), "hold Use, pull and release the trigger"); break;
        default: std::snprintf(text, sizeof(text), "?"); break;
        }
        return text;
    }

    // ------------------------------------------------------------------ world
    struct Violation
    {
        std::string id;       // stable signature (manifest key)
        std::string detail;   // what was observed
    };

    struct Oracle
    {
        bool havePrev = false;
        std::uintptr_t prevActive = 0u;
        bool prevStowed = false, prevItemLeft = false;
        unsigned prevStows = 0u, prevUnstows = 0u;
        // A deliberate draw: an empty hand squeezed at an occupied holster.
        struct Intent
        {
            bool active = false;
            int hand = 0;
            std::uintptr_t tag = 0u;
            int slot = -1;
            std::uint64_t deadline = 0u;
            bool deployable = false;
            bool takeBack = false;
            unsigned refusedAtStart = 0u;
        } intent;
        // The hand that last took each entity on purpose (up to 12 entities).
        std::uintptr_t ownerTag[12] = {};
        int ownerHand[12] = {};
        int ownerCount = 0;
        unsigned refusedSeen = 0u;
        unsigned unsolicitedAtBurst = 0u;
        std::uint64_t lastEventMs = 0u;
        std::uintptr_t activeAtSettleStart = 0u;

        void NoteOwner(std::uintptr_t tag, int hand)
        {
            for (int i = 0; i < ownerCount; ++i)
                if (ownerTag[i] == tag) { ownerHand[i] = hand; return; }
            if (ownerCount < 12) { ownerTag[ownerCount] = tag; ownerHand[ownerCount] = hand; ++ownerCount; }
        }
        int OwnerOf(std::uintptr_t tag) const
        {
            for (int i = 0; i < ownerCount; ++i)
                if (ownerTag[i] == tag) return ownerHand[i];
            return -1;
        }
    };

    struct World
    {
        Game game{};
        Mod mod{};
        Inputs in{};
        std::uint64_t now = 100000u;
        Oracle oracle{};
        std::vector<std::string>* log = nullptr;          // only while tracing
        std::vector<Violation>* violations = nullptr;
    };

    const char* HandRole(const World& w, int phys)
    {
        return ((phys == 1) != w.mod.m_LeftHanded) ? "dominant" : "off";
    }
    const char* SlotClass(const World& w, int slot)
    {
        const int id = w.game.WeaponIdOf(w.game.Weapon_GetSlot(slot));
        return id ? sim::WeaponName(id) : "empty";
    }
    bool Stowed(const World& w) { return w.mod.ChestSlingActive(); }
    bool PlayerFree(const World& w) { return w.game.alive && !w.game.incap && !w.game.pinned && !w.game.ledge; }

    void Report(World& w, const std::string& id, const std::string& detail)
    {
        if (!w.violations) return;
        for (const Violation& v : *w.violations)
            if (v.id == id) return;
        w.violations->push_back(Violation{ id, detail });
    }

    // One frame plus the per-frame invariants.
    void Frame(World& w)
    {
        w.now += kFrameMs;
        w.mod.log = w.log;
        const unsigned refusedBefore = w.mod.refusedLogs;
        bool modSwitchInFlight = false;
        for (const Game::Pending& p : w.game.queue)
            if (p.op == Game::Op::SwitchTag && p.fromMod && w.game.CanDeploy(p.tag) && p.tag == w.mod.lastSelectTag)
                modSwitchInFlight = true;
        w.mod.Step(w.game, w.in, w.now);
        Oracle& o = w.oracle;
        const std::uintptr_t active = w.game.GetActiveWeapon();
        const bool stowed = Stowed(w);
        const bool itemLeft = w.mod.ItemHandIsPhysicalLeft();
        char text[256];

        // I1: a held item changes hands only through a holster draw / a take
        // from the body. Same entity, in a hand before and after, other hand.
        if (o.havePrev && active != 0u && active == o.prevActive && !stowed && !o.prevStowed &&
            itemLeft != o.prevItemLeft && w.mod.stows == o.prevStows && w.mod.unstows == o.prevUnstows)
        {
            std::snprintf(text, sizeof(text), "the held %s moved from the %s to the %s hand while it stayed the active item",
                sim::WeaponName(w.game.WeaponIdOf(active)), o.prevItemLeft ? "left" : "right", itemLeft ? "left" : "right");
            Report(w, std::string("I1-held-item-changed-hands/") + (w.mod.drawCancels ? "after-failed-draw" : "direct"), text);
        }
        // I4: the mod says "refused by the game" while the game is still
        // carrying out that very switch (latency, not a refusal).
        if (w.mod.refusedLogs != refusedBefore && modSwitchInFlight)
        {
            std::snprintf(text, sizeof(text), "\"refused by the game\" after 300 ms although the switch was still on its way "
                "(round trip %d ms); the game then deploys the item", w.game.rules.latencyMs);
            Report(w, "I4-false-refusal", text);
        }
        // I5: nothing is ever dropped (2.0.12).
        if (w.game.modDrops != 0u)
        {
            std::snprintf(text, sizeof(text), "the mod asked the server to drop the %s and the server did",
                sim::WeaponName(w.game.lastDroppedWeaponId));
            Report(w, std::string("I5-item-dropped/") + (sim::SlotForWeaponId(w.game.lastDroppedWeaponId) == 0 ? "long-gun" : "other"), text);
        }
        // I10: classic never runs the physical paths.
        if (w.mod.cfg.classic)
        {
            if (w.mod.itemHandChanges) Report(w, "I10-classic-physical/item-hand-change", "the item hand changed in classic mode");
            if (w.mod.stows) Report(w, "I10-classic-physical/stow", "an item was stowed (empty hands) in classic mode");
            if (w.mod.m_GripToggle.Held()) Report(w, "I10-classic-physical/toggle", "the toggle grip holds in classic mode");
            if (w.mod.unsolicitedCommands) Report(w, "I10-classic-physical/auto-command", "an automatic weapon command in classic mode");
            if (w.mod.dropRequests) Report(w, "I10-classic-physical/drop", "a drop request in classic mode");
        }
        // I2 / I3: a deliberate draw is answered.
        if (o.intent.active)
        {
            const bool have = active == o.intent.tag && !stowed && (itemLeft ? 0 : 1) == o.intent.hand;
            if (have)
            {
                o.NoteOwner(o.intent.tag, o.intent.hand);
                o.intent.active = false;
            }
            else if (!PlayerFree(w) || w.game.Find(o.intent.tag) == nullptr)
            {
                o.intent.active = false;   // the world changed under the draw
            }
            else if (w.now >= o.intent.deadline)
            {
                o.intent.active = false;
                const char* role = HandRole(w, o.intent.hand);
                const int id = w.game.WeaponIdOf(o.intent.tag);
                if (o.intent.deployable && w.game.CanDeploy(o.intent.tag))
                {
                    if (active == o.intent.tag && !stowed)
                    {
                        std::snprintf(text, sizeof(text), "the %s hand squeezed at slot%d (%s); the game deployed it but it is in the %s hand",
                            role, o.intent.slot + 1, sim::WeaponName(id), itemLeft ? "left" : "right");
                        Report(w, std::string("I2-draw-lands-in-wrong-hand/") + role, text);
                    }
                    else
                    {
                        std::snprintf(text, sizeof(text), "the empty %s hand squeezed at the occupied slot%d (%s, deployable); %d ms later the active item is %s%s",
                            role, o.intent.slot + 1, sim::WeaponName(id), static_cast<int>(w.game.rules.latencyMs + 700),
                            sim::WeaponName(w.game.WeaponIdOf(active)), stowed ? " (stowed)" : "");
                        Report(w, std::string("I2-draw-did-not-happen/") + role + (o.intent.takeBack ? "/take-back" : ""), text);
                    }
                }
                else if (w.mod.refusedLogs == o.intent.refusedAtStart)
                {
                    std::snprintf(text, sizeof(text), "the empty %s hand squeezed at slot%d (%s, which the game will not deploy): no refusal was logged or felt",
                        role, o.intent.slot + 1, sim::WeaponName(id));
                    Report(w, std::string("I3-silent-refusal/") + role, text);
                }
            }
        }
        o.havePrev = true;
        o.prevActive = active;
        o.prevStowed = stowed;
        o.prevItemLeft = itemLeft;
        o.prevStows = w.mod.stows;
        o.prevUnstows = w.mod.unstows;
    }

    void Run(World& w, std::uint64_t ms)
    {
        for (std::uint64_t t = 0u; t < ms; t += kFrameMs) Frame(w);
    }

    // The harness presses a grip: is this a deliberate draw / take-back?
    void NotePress(World& w, int hand)
    {
        if (!PlayerFree(w)) return;
        const Loc loc = w.in.loc[hand];
        const int slot = static_cast<int>(loc) - static_cast<int>(Loc::Zone0);
        if (slot < 0 || slot >= 5) return;
        const std::uintptr_t tag = w.game.Weapon_GetSlot(slot);
        if (tag == 0u) return;
        const std::uintptr_t active = w.game.GetActiveWeapon();
        const bool stowed = Stowed(w);
        const bool isItemHand = (w.mod.ItemHandIsPhysicalLeft() ? 0 : 1) == hand;
        const bool handEmpty = isItemHand ? (active == 0u || stowed) : !w.mod.m_VrHandsTwoHandedGripActive;
        if (!handEmpty) return;
        if (tag == active && !stowed) return;          // the other hand holds it
        if (w.mod.cfg.classic) return;                 // classic: holsters are selectors, not hands
        Oracle::Intent& intent = w.oracle.intent;
        intent.active = true;
        intent.hand = hand;
        intent.tag = tag;
        intent.slot = slot;
        intent.takeBack = tag == active && stowed;
        intent.deployable = intent.takeBack || w.game.CanDeploy(tag);
        intent.deadline = w.now + static_cast<std::uint64_t>(w.game.rules.latencyMs) + 700u;
        intent.refusedAtStart = w.mod.refusedLogs;
    }

    void Apply(World& w, const Event& e)
    {
        w.oracle.lastEventMs = w.now;
        switch (e.ev)
        {
        case Ev::Tap:
            w.in.loc[e.a] = static_cast<Loc>(e.b);
            Run(w, 2 * kFrameMs);
            NotePress(w, e.a);
            w.in.grip[e.a] = true;
            Run(w, 8 * kFrameMs);
            w.in.grip[e.a] = false;
            Run(w, kFrameMs);
            break;
        case Ev::Hold:
            w.in.loc[e.a] = static_cast<Loc>(e.b);
            Run(w, 2 * kFrameMs);
            if (!w.in.grip[e.a]) NotePress(w, e.a);
            w.in.grip[e.a] = true;
            Run(w, kFrameMs);
            break;
        case Ev::Release:
            w.in.grip[e.a] = false;
            Run(w, kFrameMs);
            break;
        case Ev::Pickup: w.game.Pickup(e.b, w.now); break;
        case Ev::RunDry: w.game.RunActiveDry(w.now); break;
        case Ev::UseUp: w.game.UseActiveUp(w.now); break;
        case Ev::ThrowCarried:
            w.in.trigger[w.mod.ItemPhys()] = true;
            Run(w, 4 * kFrameMs);
            w.in.trigger[w.mod.ItemPhys()] = false;
            Run(w, kFrameMs);
            break;
        case Ev::Incap: w.game.SetIncap(true); break;
        case Ev::Revive: w.game.SetIncap(false); break;
        case Ev::Pin: w.game.SetPinned(true); break;
        case Ev::Unpin: w.game.SetPinned(false); break;
        case Ev::Ledge: w.game.SetLedge(true); break;
        case Ev::Unledge: w.game.SetLedge(false); break;
        case Ev::ServerSwitch: w.game.ServerSwitchToSlot(e.b, w.now); break;
        case Ev::Refill: w.game.RefillAmmo(); break;
        case Ev::UseTrigger:
            w.in.use = true;
            Run(w, 3 * kFrameMs);
            w.in.trigger[w.mod.ItemPhys()] = true;
            Run(w, 6 * kFrameMs);
            w.in.trigger[w.mod.ItemPhys()] = false;
            Run(w, 2 * kFrameMs);
            w.in.use = false;
            Run(w, kFrameMs);
            break;
        default: break;
        }
    }

    // Can this event happen now at all? (prunes the enumeration)
    bool Applicable(const World& w, const Event& e)
    {
        const Game& g = w.game;
        const int activeId = g.ActiveWeaponId();
        switch (e.ev)
        {
        case Ev::Tap: return !w.in.grip[e.a];
        case Ev::Hold: return !w.in.grip[e.a];
        case Ev::Release: return w.in.grip[e.a];
        case Ev::Pickup: return PlayerFree(w);
        case Ev::RunDry: { const sim::Entity* a = g.Find(g.GetActiveWeapon()); return a && sim::HasFiniteAmmo(a->weaponId) && (a->clip > 0 || a->reserve > 0) && PlayerFree(w) && !Stowed(w); }
        case Ev::UseUp: return sim::IsUsedUp(activeId) && PlayerFree(w) && !Stowed(w);
        case Ev::ThrowCarried: return g.CarriedPropActive() && PlayerFree(w);
        case Ev::Incap: return !g.incap && !g.pinned && !g.ledge;
        case Ev::Revive: return g.incap;
        case Ev::Pin: return !g.pinned && !g.incap && !g.ledge;
        case Ev::Unpin: return g.pinned;
        case Ev::Ledge: return !g.ledge && !g.incap && !g.pinned;
        case Ev::Unledge: return g.ledge;
        case Ev::ServerSwitch: return g.Weapon_GetSlot(e.b) != 0u && g.Weapon_GetSlot(e.b) != g.GetActiveWeapon() && PlayerFree(w);
        case Ev::Refill: { const sim::Entity* p = g.Find(g.Weapon_GetSlot(0)); return p && p->clip == 0 && p->reserve == 0; }
        case Ev::UseTrigger: return PlayerFree(w) && g.ActiveSlot() >= 0 && !Stowed(w);
        default: return false;
        }
    }

    // -------------------------------------------------------- settled checks
    // After 3 s without input changes.
    void SettledChecks(World& w, bool plans);

    // Canonical "get slot k into hand h": let go of everything, put the held
    // item away at its own holster if this hand holds it, squeeze at slot k.
    bool PlanDraw(const World& from, int hand, int slot)
    {
        World w = from;
        w.violations = nullptr;
        w.log = nullptr;
        w.in.grip[0] = w.in.grip[1] = false;
        w.in.trigger[0] = w.in.trigger[1] = false;
        w.in.use = false;
        Run(w, 400u);
        const std::uintptr_t target = w.game.Weapon_GetSlot(slot);
        const bool isItemHand = w.mod.ItemPhys() == hand;
        if (isItemHand && w.game.GetActiveWeapon() != 0u && !Stowed(w) && w.game.ActiveSlot() >= 0)
        {
            Apply(w, Event{ Ev::Tap, hand, static_cast<int>(sim::ZoneLoc(w.game.ActiveSlot())) });
            Run(w, 500u);
        }
        Apply(w, Event{ Ev::Tap, hand, static_cast<int>(sim::ZoneLoc(slot)) });
        Run(w, static_cast<std::uint64_t>(w.game.rules.latencyMs) + 900u);
        return w.game.GetActiveWeapon() == target && !Stowed(w) && w.mod.ItemPhys() == hand;
    }
    // The owner squeezes at the held item's own holster: it is put away.
    bool PlanPutAway(const World& from)
    {
        World w = from;
        w.violations = nullptr;
        w.log = nullptr;
        w.in.grip[0] = w.in.grip[1] = false;
        Run(w, 400u);
        const int hand = w.mod.ItemPhys();
        const std::uintptr_t held = w.game.GetActiveWeapon();
        Apply(w, Event{ Ev::Tap, hand, static_cast<int>(sim::ZoneLoc(w.game.ActiveSlot())) });
        Run(w, 600u);
        return Stowed(w) && w.game.GetActiveWeapon() == held;
    }

    void SettledChecks(World& w, bool plans)
    {
        const Game& g = w.game;
        const Mod& m = w.mod;
        char text[256];
        const std::uintptr_t active = g.GetActiveWeapon();
        bool anyDeployable = false;
        for (int slot = 0; slot < Game::kSlots; ++slot)
            if (g.Weapon_GetSlot(slot) != 0u && g.CanDeploy(g.Weapon_GetSlot(slot))) anyDeployable = true;
        // I6: a live, free player with an item the game would deploy holds something.
        if (PlayerFree(w) && anyDeployable && active == 0u)
            Report(w, "I6-no-item-in-hands", "settled, alive and free, with deployable items, and no active item");
        // I9: the watchdog does not fight the player.
        if (m.unsolicitedWhileCarrying != 0u)
            Report(w, "I9-watchdog/command-while-carrying-a-prop",
                "the watchdog sent a weapon command while a carried prop was held as designed");
        if (m.unsolicitedCommands - w.oracle.unsolicitedAtBurst >= 2u)
        {
            std::snprintf(text, sizeof(text), "%u automatic weapon commands within one burst and its 3 s settle",
                m.unsolicitedCommands - w.oracle.unsolicitedAtBurst);
            Report(w, "I9-watchdog/repeated-automatic-commands", text);
        }
        // I11: the item hand matches the hand that took the active item on purpose.
        if (PlayerFree(w) && active != 0u && !Stowed(w) && !m.cfg.classic)
        {
            const int owner = w.oracle.OwnerOf(active);
            if (owner >= 0 && owner != m.ItemPhys())
            {
                std::snprintf(text, sizeof(text), "the %s was last taken on purpose by the %s hand and is shown in the %s hand",
                    sim::WeaponName(g.WeaponIdOf(active)), owner == 0 ? "left" : "right", m.ItemPhys() == 0 ? "left" : "right");
                Report(w, "I11-item-hand-is-not-the-hand-that-took-it", text);
            }
        }
        // I12: no latch or pending state survives 3 s with both grips up.
        if (!w.in.grip[0] && !w.in.grip[1])
        {
            if (m.s_LeftHolsterLatched) Report(w, "I12-stale-state/left-holster-latch", "the free hand's holster latch is still set");
            if (m.m_ItemHandDrawWatch.Active()) Report(w, "I12-stale-state/draw-watch", "the free-hand draw watch is still running");
            if (m.m_ItemHandSwitch.Pending()) Report(w, "I12-stale-state/hand-switch-pending", "a hand change is still pending");
            if (m.m_GripToggle.Held() && (active == 0u || Stowed(w)) && PlayerFree(w))
                Report(w, "I12-stale-state/toggle-holds-nothing", "the toggle grip is 'held' while the hands are empty: the next squeeze is eaten");
            if (m.m_HolsterDrawWatchSlot >= 0) Report(w, "I12-stale-state/holster-draw-watch", "the 300 ms draw watch is still armed");
        }
        if (!plans || !PlayerFree(w) || m.cfg.classic) return;
        // I7: every occupied, deployable slot can be taken by each hand.
        for (int slot = 0; slot < Game::kSlots; ++slot)
        {
            const std::uintptr_t tag = g.Weapon_GetSlot(slot);
            if (tag == 0u || !g.CanDeploy(tag)) continue;
            if (tag == active && !Stowed(w)) continue;   // in a hand already
            bool ok[2] = { PlanDraw(w, 0, slot), PlanDraw(w, 1, slot) };
            for (int hand = 0; hand < 2; ++hand)
            {
                if (ok[hand]) continue;
                const bool holdsItem = m.ItemPhys() == hand && active != 0u && !Stowed(w);
                const bool otherHolds = m.ItemPhys() != hand && active != 0u && !Stowed(w);
                std::snprintf(text, sizeof(text), "slot%d (%s) cannot be taken by the %s hand (%s): put away own item, squeeze at its holster, wait",
                    slot + 1, SlotClass(w, slot), HandRole(w, hand),
                    holdsItem ? "which holds the active item" : otherHolds ? "while the other hand holds the active item" : "both hands empty");
                Report(w, std::string("I7-cannot-take/slot") + std::to_string(slot + 1) + "/" + HandRole(w, hand) + "/" +
                    (g.CarriedPropActive() ? "carrying-prop" : holdsItem ? "holding" : otherHolds ? "other-hand-holding" : "empty-hands"), text);
            }
        }
        // I8: the held item can be put away at its own holster.
        if (active != 0u && !Stowed(w) && g.ActiveSlot() >= 0 && !PlanPutAway(w))
        {
            std::snprintf(text, sizeof(text), "the held slot%d item (%s) is not put away by the owner's squeeze at its own holster",
                g.ActiveSlot() + 1, sim::WeaponName(g.ActiveWeaponId()));
            Report(w, std::string("I8-cannot-put-away/slot") + std::to_string(g.ActiveSlot() + 1), text);
        }
    }

    // ------------------------------------------------------------ scenarios
    struct Setup
    {
        const char* name;
        sim::Config cfg;
        sim::Rules rules;
        int loadout;   // 0: pistol only, 1: rifle pistol pipe kit pills (pistol in hand)
    };

    World MakeWorld(const Setup& s)
    {
        World w{};
        w.game.rules = s.rules;
        w.mod.Configure(s.cfg);
        w.game.Give(sim::kPistol, 15, -1);
        if (s.loadout == 1)
        {
            w.game.Give(sim::kRifle, 30, 90);
            w.game.Give(sim::kPipe, 1, 0);
            w.game.Give(sim::kMedkit, 1, 0);
            w.game.Give(sim::kPills, 1, 0);
        }
        Run(w, 500u);
        return w;
    }

    std::string StateKey(const World& w)
    {
        const Game& g = w.game;
        const Mod& m = w.mod;
        char key[256];
        int n = 0;
        for (int slot = 0; slot < Game::kSlots; ++slot)
        {
            const sim::Entity* e = g.Find(g.Weapon_GetSlot(slot));
            n += std::snprintf(key + n, sizeof(key) - static_cast<size_t>(n), "%d%c%d,", e ? e->weaponId : 0,
                e && sim::HasFiniteAmmo(e->weaponId) && e->clip == 0 && e->reserve == 0 ? 'e' : 'a',
                e ? m.m_ItemOwners.Owner(slot) + 1 : 0);
        }
        std::snprintf(key + n, sizeof(key) - static_cast<size_t>(n),
            "|a%d c%d|%d%d%d|s%d st%d t%d r%d p%d f%d|g%d%d l%d%d|2h%d L%d e%d o%d",
            g.ActiveSlot(), g.CarriedPropActive() ? 1 : 0, g.incap ? 1 : 0, g.pinned ? 1 : 0, g.ledge ? 1 : 0,
            m.m_ItemHandSwapped ? 1 : 0, m.StowedSlot(), m.m_GripToggle.Held() ? 1 : 0, m.s_weaponGripRelease.Owns() ? 1 : 0,
            m.s_pistolOwnership.Owns(l4d2vr_dual::Hand::Right) ? 1 : 0, m.m_HolsterGrab.Holding() ? 1 : 0,
            w.in.grip[0] ? 1 : 0, w.in.grip[1] ? 1 : 0, static_cast<int>(w.in.loc[0]), static_cast<int>(w.in.loc[1]),
            m.m_VrHandsTwoHandedGripActive ? 1 : 0, m.s_LeftHolsterLatched ? 1 : 0,
            m.m_EmptyPrimarySwitchedTag != 0u ? 1 : 0, w.oracle.OwnerOf(g.GetActiveWeapon()) + 1);
        return key;
    }

    std::vector<Event> Alphabet(bool full)
    {
        std::vector<Event> events;
        const Loc tapLocs[] = { Loc::Zone0, Loc::Zone1, Loc::Zone2, Loc::Zone3, Loc::Zone4, Loc::Ready, Loc::ArmsLength, Loc::Foregrip };
        for (int hand = 0; hand < 2; ++hand)
        {
            for (Loc loc : tapLocs) events.push_back(Event{ Ev::Tap, hand, static_cast<int>(loc) });
            for (Loc loc : { Loc::Zone0, Loc::Zone1, Loc::Foregrip })
                if (full || loc != Loc::Foregrip) events.push_back(Event{ Ev::Hold, hand, static_cast<int>(loc) });
            events.push_back(Event{ Ev::Release, hand, 0 });
        }
        for (int id : { sim::kMagnum, sim::kMelee, sim::kAutoShotgun, sim::kPipe, sim::kMedkit, sim::kPills, sim::kGascan })
            events.push_back(Event{ Ev::Pickup, 0, id });
        if (full)
            for (int id : { sim::kChainsaw, sim::kM60, sim::kPistol })
                events.push_back(Event{ Ev::Pickup, 0, id });
        events.push_back(Event{ Ev::RunDry, 0, 0 });
        events.push_back(Event{ Ev::UseUp, 0, 0 });
        events.push_back(Event{ Ev::ThrowCarried, 0, 0 });
        events.push_back(Event{ Ev::Incap, 0, 0 });
        events.push_back(Event{ Ev::Revive, 0, 0 });
        events.push_back(Event{ Ev::Pin, 0, 0 });
        events.push_back(Event{ Ev::Unpin, 0, 0 });
        events.push_back(Event{ Ev::ServerSwitch, 0, 0 });
        events.push_back(Event{ Ev::ServerSwitch, 0, 1 });
        events.push_back(Event{ Ev::Refill, 0, 0 });
        events.push_back(Event{ Ev::UseTrigger, 0, 0 });
        if (full)
        {
            events.push_back(Event{ Ev::Ledge, 0, 0 });
            events.push_back(Event{ Ev::Unledge, 0, 0 });
        }
        return events;
    }

    struct Found
    {
        Violation violation;
        std::string setup;
        std::vector<Step> path;
    };

    void Settle(World& w, bool plans)
    {
        Run(w, kSettleMs);
        SettledChecks(w, plans);
        w.oracle.unsolicitedAtBurst = w.mod.unsolicitedCommands;
    }

    // Breadth first over bursts. Returns the number of settled states visited.
    size_t Explore(const Setup& setup, int depth, bool full, std::map<std::string, Found>& found)
    {
        const std::vector<Event> alphabet = Alphabet(full);
        const int gaps[] = { 40, 350 };
        struct Node { World world; std::vector<Step> path; };
        std::vector<Node> frontier;
        std::set<std::string> seen;
        std::vector<Violation> violations;
        auto record = [&](const std::vector<Step>& path)
        {
            for (const Violation& v : violations)
            {
                const std::string key = v.id;
                auto it = found.find(key);
                if (it == found.end() || it->second.path.size() > path.size())
                    found[key] = Found{ v, setup.name, path };
            }
            violations.clear();
        };
        {
            World start = MakeWorld(setup);
            start.violations = &violations;
            Settle(start, true);
            record({});
            seen.insert(StateKey(start));
            frontier.push_back(Node{ start, {} });
        }
        for (int level = 0; level < depth && !frontier.empty(); ++level)
        {
            std::vector<Node> next;
            for (const Node& node : frontier)
            {
                auto finish = [&](World& w, std::vector<Step>& path)
                {
                    Settle(w, true);
                    record(path);
                    if (seen.insert(StateKey(w)).second)
                    {
                        w.violations = nullptr;
                        next.push_back(Node{ w, path });
                    }
                };
                for (const Event& first : alphabet)
                {
                    if (!Applicable(node.world, first)) continue;
                    {
                        World w = node.world;
                        w.violations = &violations;
                        std::vector<Step> path = node.path;
                        Apply(w, first);
                        path.push_back(Step{ first, 0 });
                        finish(w, path);
                    }
                    for (int gap : gaps)
                    {
                        World mid = node.world;
                        mid.violations = &violations;
                        Apply(mid, first);
                        Run(mid, static_cast<std::uint64_t>(gap));
                        for (const Event& second : alphabet)
                        {
                            if (!Applicable(mid, second)) continue;
                            World w = mid;
                            w.violations = &violations;
                            std::vector<Step> path = node.path;
                            path.push_back(Step{ first, gap });
                            Apply(w, second);
                            path.push_back(Step{ second, 0 });
                            finish(w, path);
                        }
                    }
                }
            }
            frontier.swap(next);
        }
        return seen.size();
    }

    // ---------------------------------------------------------- calibration
    std::vector<std::string> Filter(const std::vector<std::string>& log)
    {
        std::vector<std::string> out;
        for (const std::string& line : log)
            if (line.find("[VR][Holster] grip pressed") == 0 || line.find("[VR][Holster] free hand draws") == 0 ||
                line.find("[VR][ItemHand]") == 0 || line.find("[VR][EmptyHands] owner squeeze") == 0 ||
                line.find("[VR][GripDrop]") == 0 || line.find("[VR][Holster] grip draw") == 0)
                out.push_back(line);
        return out;
    }

    int g_failures = 0;
    int g_checks = 0;
    void Expect(bool ok, const char* what)
    {
        ++g_checks;
        if (!ok) { std::printf("FAIL %s\n", what); ++g_failures; }
    }

    bool SameLines(const std::vector<std::string>& got, const std::vector<std::string>& want, const char* name)
    {
        bool same = got.size() == want.size();
        for (size_t i = 0; same && i < got.size(); ++i) same = got[i] == want[i];
        if (!same)
        {
            std::printf("calibration %s: the model does not reproduce the field log\n  expected:\n", name);
            for (const std::string& l : want) std::printf("    %s\n", l.c_str());
            std::printf("  model:\n");
            for (const std::string& l : got) std::printf("    %s\n", l.c_str());
        }
        return same;
    }

    // testtools/s15-evidence/vrmod_log.txt lines 2884-2891 (22:55:08): the
    // magnum picked up with Use (not grip-owned) in the right hand, the left
    // hand squeezes at the slung auto shotgun.
    void CalibrationMagnum()
    {
        World w{};
        w.game.rules.latencyMs = 107;
        w.mod.Configure(sim::Config{});
        w.game.Give(sim::kPistol, 15, -1);
        w.game.Give(sim::kAutoShotgun, 10, 90);
        Run(w, 500u);
        Apply(w, Event{ Ev::Pickup, 0, sim::kMagnum });
        Run(w, 3000u);
        Expect(w.game.ActiveWeaponId() == sim::kMagnum && w.mod.ItemPhys() == 1, "calibration: the picked-up magnum is the active item in the right hand");
        std::vector<std::string> log;
        w.log = &log;
        Apply(w, Event{ Ev::Tap, 0, static_cast<int>(Loc::Zone0) });
        Run(w, 1500u);
        const std::vector<std::string> want = {
            "[VR][Holster] grip pressed (left): zone=0 active=slot2",
            "[VR][Holster] free hand draws slot=1 into the left hand",
            "[VR][ItemHand] holster draw: item now in the left hand (swapped=1)",
            "[VR][Holster] grip pressed (right): zone=-1 active=slot2",
            "[VR][ItemHand] the free-hand draw did not happen: item back to the right hand",
            "[VR][ItemHand] draw cancelled: item now in the right hand (swapped=0)",
            "[VR][GripDrop] release: drop=0 owned=0 eligible=1 weaponId=32",
        };
        Expect(SameLines(Filter(log), want, "s15 22:55:08 (magnum)"), "calibration: s15 22:55:08 sequence");
        Expect(w.game.ActiveWeaponId() == sim::kMagnum, "calibration: the game never switched");
    }

    // Lines 2247-2256 (22:52:23): the chainsaw held by the toggle grip
    // (owned=1), the left hand squeezes at the slung primary.
    void CalibrationChainsawOwned()
    {
        World w{};
        w.game.rules.latencyMs = 107;
        w.mod.Configure(sim::Config{});
        w.game.Give(sim::kChainsaw, 30, 0);
        w.game.Give(sim::kRifle, 30, 90);
        Run(w, 500u);
        // Put it away at the hip and take it back: the grip owns it.
        Apply(w, Event{ Ev::Tap, 1, static_cast<int>(Loc::Zone1) });
        Run(w, 800u);
        Expect(Stowed(w), "calibration: the chainsaw is put away at the hip");
        Apply(w, Event{ Ev::Tap, 1, static_cast<int>(Loc::Zone1) });
        Run(w, 800u);
        Expect(!Stowed(w) && w.mod.m_GripToggle.Held(), "calibration: taken back, held by the toggle grip");
        w.in.loc[1] = Loc::Ready;
        Run(w, 2500u);
        std::vector<std::string> log;
        w.log = &log;
        Apply(w, Event{ Ev::Tap, 0, static_cast<int>(Loc::Zone0) });
        Run(w, 1500u);
        const std::vector<std::string> want = {
            "[VR][Holster] grip pressed (left): zone=0 active=slot2",
            "[VR][Holster] free hand draws slot=1 into the left hand",
            "[VR][ItemHand] holster draw: item now in the left hand (swapped=1)",
            "[VR][EmptyHands] owner squeeze weaponId=20: not caught (stays in the hand)",
            "[VR][GripDrop] release away from a holster weaponId=20 hand=item: kept in the hand (dropping is off)",
            "[VR][GripDrop] release: drop=0 owned=1 eligible=1 weaponId=20",
            "[VR][Holster] grip pressed (right): zone=-1 active=slot2",
            "[VR][ItemHand] the free-hand draw did not happen: item back to the right hand",
            "[VR][ItemHand] draw cancelled: item now in the right hand (swapped=0)",
        };
        Expect(SameLines(Filter(log), want, "s15 22:52:23 (chainsaw, grip-owned)"), "calibration: s15 22:52:23 sequence");
    }

    const char* const kKnownViolations[] = {
#include "ownership_sim/known_violations.inc"
    };

    void PrintPath(const Found& f)
    {
        if (f.path.empty()) { std::printf("    (at the start, nothing done)\n"); return; }
        int n = 1;
        for (const Step& s : f.path)
        {
            if (s.gapMs > 0) std::printf("    %d. %s, then %d ms later\n", n++, Describe(s.event).c_str(), s.gapMs);
            else std::printf("    %d. %s, wait 3 s\n", n++, Describe(s.event).c_str());
        }
    }
}

int main(int argc, char** argv)
{
    int depth = 2;
    bool full = false, report = false;
    const char* trace = nullptr;
    for (int i = 1; i < argc; ++i)
    {
        if (!std::strcmp(argv[i], "--full")) { full = true; depth = 3; }
        else if (!std::strcmp(argv[i], "--report")) report = true;
        else if (!std::strcmp(argv[i], "--depth") && i + 1 < argc) depth = std::atoi(argv[++i]);
        else if (!std::strcmp(argv[i], "--trace") && i + 1 < argc) trace = argv[++i];
    }

    CalibrationMagnum();
    CalibrationChainsawOwned();
    if (g_failures)
    {
        std::printf("vr_ownership_composed_tests: calibration failed (%d of %d checks); nothing enumerated\n", g_failures, g_checks);
        return 1;
    }

    std::vector<Setup> setups;
    {
        sim::Config physical{}, pavlov{}, lefty{}, classic{};
        pavlov.layout = l4d2vr_holster::LayoutKind::Pavlov;
        lefty.leftHanded = true;
        classic.classic = true;
        sim::Rules fast{}, mid{}, slow{}, noDrySwitch{};
        fast.latencyMs = 50; mid.latencyMs = 157; slow.latencyMs = 407;
        noDrySwitch.latencyMs = 157; noDrySwitch.gameSwitchesOnDry = false;
        setups.push_back(Setup{ "physical, forefront layout, 157 ms", physical, mid, 1 });
        setups.push_back(Setup{ "physical, forefront layout, 407 ms", physical, slow, 1 });
        setups.push_back(Setup{ "classic, 407 ms", classic, slow, 1 });
        if (full)
        {
            setups.push_back(Setup{ "physical, forefront layout, 50 ms", physical, fast, 1 });
            setups.push_back(Setup{ "physical, pavlov layout, 157 ms", pavlov, mid, 1 });
            setups.push_back(Setup{ "physical, left-handed, 157 ms", lefty, mid, 1 });
            setups.push_back(Setup{ "physical, forefront, 157 ms, the game does not switch on dry", physical, noDrySwitch, 1 });
            setups.push_back(Setup{ "physical, forefront, 157 ms, pistol only", physical, mid, 0 });
            setups.push_back(Setup{ "classic, 157 ms", classic, mid, 1 });
        }
    }

    std::map<std::string, Found> found;
    size_t states = 0u;
    for (const Setup& s : setups)
    {
        const size_t n = Explore(s, depth, full, found);
        states += n;
        std::printf("  %-62s %zu settled states\n", s.name, n);
    }

    if (trace)
    {
        const auto it = found.find(trace);
        if (it == found.end()) { std::printf("no violation with id %s\n", trace); return 1; }
        for (const Setup& s : setups)
        {
            if (it->second.setup != s.name) continue;
            World w = MakeWorld(s);
            std::vector<std::string> log;
            std::vector<Violation> violations;
            w.violations = &violations;
            Settle(w, false);
            w.log = &log;
            for (const Step& step : it->second.path)
            {
                log.push_back("--- " + Describe(step.event));
                Apply(w, step.event);
                if (step.gapMs > 0) Run(w, static_cast<std::uint64_t>(step.gapMs));
                else Settle(w, false);
            }
            for (const std::string& line : log) std::printf("%s\n", line.c_str());
        }
        return 0;
    }

    std::set<std::string> known;
    for (const char* id : kKnownViolations) if (id && *id) known.insert(id);
    int fresh = 0, fixedCount = 0;
    for (const auto& entry : found)
    {
        const bool isKnown = known.count(entry.first) != 0u;
        if (!isKnown) ++fresh;
        if (report || !isKnown)
        {
            std::printf("\n%s %s\n  setup: %s\n  observed: %s\n  minimal sequence:\n", isKnown ? "KNOWN" : "NEW", entry.first.c_str(),
                entry.second.setup.c_str(), entry.second.violation.detail.c_str());
            PrintPath(entry.second);
        }
    }
    for (const std::string& id : known)
        if (found.find(id) == found.end())
        {
            ++fixedCount;
            std::printf("\nFIXED? %s is in the manifest but was not found (depth %d%s): remove it from known_violations.inc once the fix is confirmed\n",
                id.c_str(), depth, full ? ", full" : "");
        }
    std::printf("\nvr_ownership_composed_tests: %zu settled states, %zu distinct violations (%d new, %d known not found), calibration %d checks\n",
        states, found.size(), fresh, fixedCount, g_checks);
    // Red on a new violation. Known ones that vanished are reported, not
    // failed: the reduced ctest run does not reach all of them.
    return fresh == 0 ? 0 : 1;
}
