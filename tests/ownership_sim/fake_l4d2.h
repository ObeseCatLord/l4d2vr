#pragma once
// Audit s15: a fake Left 4 Dead 2 inventory for the composed ownership harness
// (tests/vr_ownership_composed_tests.cpp). It models the rules the mod's
// ownership code depends on. It is NOT the game: every rule is tagged with
// where it comes from, and the doubtful ones are switches (Rules) so a finding
// that needs one of them is reported as "needs in-game confirmation".
//
//   [log]    seen in a field or self-test log under testtools/ (cited)
//   [code]   stated by the mod's own code or comments (file cited)
//   [game]   stock L4D2 behaviour from memory, not corroborated here
//
// R1  [game] five slots; a pickup replaces the item in its slot (the old one
//            drops to the floor). Every pickup is a NEW entity (fresh tag).
// R2  [log]  picking up a primary or a sidearm switches to it
//            (s15 log 22:52:46 "the game switched to slot1" after a rifle
//            pickup; 22:54:42 "switched to slot2" after the magnum pickup).
//     [game] grenades, kits and pills are not switched to (Rules::switchOnPickupOther).
// R3  [code] "use <class>" / "slotN" reach the server and come back after the
//            round trip (vr_process_input.inl:2057-2073). Latency = Rules::latencyMs.
// R4  [code] the game refuses to deploy a gun with clip 0 and reserve 0
//            (vr_process_input.inl:2011-2015 "a draw the game refuses (an empty
//            primary, the grenade launcher at 0/0)", review s12 G4).
// R5  [game] a consumable used up / a grenade thrown / a pack deployed is
//            removed and the game switches to the previous weapon when it can
//            be deployed, else the primary, else the sidearm.
//     [log]  s15 log: "auto return: the game switched to slot2" after the gascan left.
// R6  [game] a primary that ran dry: the game itself switches to the sidearm
//            (Rules::gameSwitchesOnDry; the mod has its own 400 ms switch,
//            vr_hand_vr_bridge.cpp:12003-12031, so both settings are run).
// R7  [game] incapacitated: the game forces a pistol (a temporary one when
//            slot 2 holds a melee weapon) and refuses every switch; revived:
//            the melee weapon is back. Pinned / ledge: switches refused.
// R8  [game] a carried prop (gascan) is the active weapon and is in no slot;
//            switching away or throwing it removes it.
#include <cstdint>
#include <cstdio>

namespace sim
{
    // C_WeaponCSBase::WeaponID values used by the mod's tables.
    enum : int
    {
        kNone = 0, kPistol = 1, kSmg = 2, kPump = 3, kAutoShotgun = 4, kRifle = 5, kHuntingRifle = 6,
        kMedkit = 12, kMolotov = 13, kPipe = 14, kPills = 15, kGascan = 16, kMelee = 19, kChainsaw = 20,
        kGrenadeLauncher = 21, kAdrenaline = 23, kDefib = 24, kVomitjar = 25, kAk47 = 26,
        kUpgradeIncendiary = 30, kMagnum = 32, kM60 = 37,
    };

    inline int SlotForWeaponId(int id)
    {
        switch (id)
        {
        case kSmg: case kPump: case kAutoShotgun: case kRifle: case kHuntingRifle: case kGrenadeLauncher:
        case kAk47: case kM60: return 0;
        case kPistol: case kMagnum: case kMelee: case kChainsaw: return 1;
        case kMolotov: case kPipe: case kVomitjar: return 2;
        case kMedkit: case kDefib: case kUpgradeIncendiary: return 3;
        case kPills: case kAdrenaline: return 4;
        default: return -1;   // carried props
        }
    }
    inline const char* WeaponName(int id)
    {
        switch (id)
        {
        case kPistol: return "pistol"; case kSmg: return "smg"; case kPump: return "pumpshotgun";
        case kAutoShotgun: return "autoshotgun"; case kRifle: return "rifle"; case kHuntingRifle: return "hunting_rifle";
        case kMedkit: return "medkit"; case kMolotov: return "molotov"; case kPipe: return "pipe_bomb";
        case kPills: return "pills"; case kGascan: return "gascan"; case kMelee: return "melee";
        case kChainsaw: return "chainsaw"; case kGrenadeLauncher: return "grenade_launcher";
        case kAdrenaline: return "adrenaline"; case kDefib: return "defib"; case kVomitjar: return "vomitjar";
        case kAk47: return "ak47"; case kUpgradeIncendiary: return "upgradepack"; case kMagnum: return "magnum";
        case kM60: return "m60"; default: return "none";
        }
    }
    inline bool HasFiniteAmmo(int id) { return SlotForWeaponId(id) == 0 || id == kChainsaw; }
    inline bool IsUsedUp(int id)   // removed by using it
    {
        const int slot = SlotForWeaponId(id);
        return slot == 2 || slot == 3 || slot == 4;
    }

    struct Entity
    {
        std::uintptr_t tag = 0u;
        int weaponId = kNone;
        int clip = 0;
        int reserve = 0;      // -1: infinite (pistols)
        bool dual = false;    // a pair of pistols (m_hasDualWeapons)
    };

    struct Rules
    {
        int latencyMs = 157;               // R3: command -> the client sees the result
        bool gameSwitchesOnDry = true;     // R6
        bool switchOnPickupOther = false;  // R2 (grenades, kits, pills)
    };

    struct Game
    {
        static constexpr int kSlots = 5;
        static constexpr int kQueue = 8;
        enum class Op : int { None, SwitchTag, SwitchClass, PickupId, RemoveTag, AutoSwitch, DropActive };
        struct Pending
        {
            Op op = Op::None;
            std::uint64_t at = 0u;
            std::uintptr_t tag = 0u;
            int weaponId = 0;
            bool fromMod = false;
        };

        Rules rules{};
        Entity slots[kSlots]{};
        Entity carried{};
        Entity stashedMelee{};          // R7: the melee weapon while a temporary pistol replaces it
        std::uintptr_t active = 0u;
        std::uintptr_t previous = 0u;   // "last weapon"
        bool alive = true, incap = false, ledge = false, pinned = false;
        std::uintptr_t nextTag = 0x1000u;
        Pending queue[kQueue]{};
        // Counters the invariants read.
        unsigned modCommands = 0u;      // use / slot commands issued by the mod
        unsigned modDrops = 0u;         // drops the mod asked for (R: never, since 2.0.12)
        unsigned refusedSwitches = 0u;  // switches the game refused
        unsigned performedSwitches = 0u;
        std::uintptr_t lastRefusedTag = 0u;
        int lastDroppedWeaponId = 0;

        // ---- queries (what the client reads) ----
        std::uintptr_t Weapon_GetSlot(int slot) const { return slot >= 0 && slot < kSlots ? slots[slot].tag : 0u; }
        std::uintptr_t GetActiveWeapon() const { return alive ? active : 0u; }
        const Entity* Find(std::uintptr_t tag) const
        {
            if (tag == 0u) return nullptr;
            for (const Entity& e : slots) if (e.tag == tag) return &e;
            if (carried.tag == tag) return &carried;
            return nullptr;
        }
        Entity* FindMutable(std::uintptr_t tag) { return const_cast<Entity*>(Find(tag)); }
        int WeaponIdOf(std::uintptr_t tag) const { const Entity* e = Find(tag); return e ? e->weaponId : kNone; }
        int SlotOfTag(std::uintptr_t tag) const
        {
            for (int i = 0; tag != 0u && i < kSlots; ++i) if (slots[i].tag == tag) return i;
            return -1;
        }
        int ActiveSlot() const { return SlotOfTag(GetActiveWeapon()); }
        int ActiveWeaponId() const { return WeaponIdOf(GetActiveWeapon()); }
        bool ActiveDual() const { const Entity* e = Find(GetActiveWeapon()); return e && e->dual; }
        // Hanging from a ledge is an incapacitated state for the client
        // (m_isIncapacitated is set with m_isHangingFromLedge).
        bool Down() const { return incap || ledge; }
        bool CarriedPropActive() const { return carried.tag != 0u && active == carried.tag; }
        unsigned OccupiedMask() const
        {
            unsigned mask = 0u;
            for (int i = 0; i < kSlots; ++i) if (slots[i].tag != 0u) mask |= 1u << i;
            return mask;
        }
        // R4, R7.
        bool CanDeploy(std::uintptr_t tag) const
        {
            const Entity* e = Find(tag);
            if (!e || !alive || ledge || pinned) return false;
            if (incap) return false;
            if (HasFiniteAmmo(e->weaponId) && e->clip == 0 && e->reserve == 0) return false;
            return true;
        }

        // ---- the mod's commands (R3) ----
        // "use <class>": the server resolves the class when the command runs
        // (an item replaced while the command was on its way is still found).
        void ClientCmdUse(int weaponId, std::uint64_t nowMs)
        {
            ++modCommands;
            Push(Op::SwitchClass, nowMs + Latency(), 0u, weaponId, true);
        }
        // The entity a pending mod switch would deploy now (0: none pending).
        std::uintptr_t PendingModSwitchTarget() const
        {
            for (const Pending& p : queue)
            {
                if (!p.fromMod) continue;
                if (p.op == Op::SwitchTag) return p.tag;
                if (p.op == Op::SwitchClass)
                    for (const Entity& e : slots)
                        if (e.tag != 0u && e.weaponId == p.weaponId) return e.tag;
            }
            return 0u;
        }
        void ClientCmdSlot(int slot, std::uint64_t nowMs)
        {
            ++modCommands;
            if (Weapon_GetSlot(slot) != 0u) Push(Op::SwitchTag, nowMs + Latency(), Weapon_GetSlot(slot), 0, true);
        }
        // The Use + trigger inventory throw (hooks_createmove.inl:1702-1719,
        // hooks_combat_network.inl:3112-3115): the server drops the active item
        // unless it is a slot-2 item.
        void ClientRequestDropActive(std::uint64_t nowMs)
        {
            Push(Op::DropActive, nowMs + Latency(), active, 0, true);
        }

        // ---- what the player and the world do ----
        void Give(int weaponId, int clip, int reserve)   // set-up only: no switch
        {
            const int slot = SlotForWeaponId(weaponId);
            if (slot < 0) return;
            slots[slot] = Entity{ nextTag++, weaponId, clip, reserve };
            if (active == 0u) active = slots[slot].tag;
        }
        void Pickup(int weaponId, std::uint64_t nowMs) { Push(Op::PickupId, nowMs + Latency(), 0u, weaponId, false); }
        void RunActiveDry(std::uint64_t nowMs)
        {
            Entity* e = FindMutable(active);
            if (!e || !HasFiniteAmmo(e->weaponId)) return;
            e->clip = 0; e->reserve = 0;
            if (e->weaponId == kChainsaw || e->weaponId == kM60)
                Push(Op::RemoveTag, nowMs + Latency(), e->tag, 0, false);       // used up: removed
            else if (rules.gameSwitchesOnDry)
                Push(Op::AutoSwitch, nowMs + Latency(), 0u, 0, false);          // R6
        }
        void UseActiveUp(std::uint64_t nowMs)             // heal, pills, throw, deploy pack
        {
            const Entity* e = Find(active);
            if (e && IsUsedUp(e->weaponId)) Push(Op::RemoveTag, nowMs + Latency(), e->tag, 0, false);
        }
        void ThrowCarried(std::uint64_t nowMs)
        {
            if (CarriedPropActive()) Push(Op::RemoveTag, nowMs + Latency(), carried.tag, 0, false);
        }
        void RefillAmmo()
        {
            for (Entity& e : slots)
                if (e.tag != 0u && SlotForWeaponId(e.weaponId) == 0) { e.clip = 30; e.reserve = 90; }
        }
        void ServerSwitchToSlot(int slot, std::uint64_t nowMs)
        {
            if (Weapon_GetSlot(slot) != 0u) Push(Op::SwitchTag, nowMs + Latency(), Weapon_GetSlot(slot), 0, false);
        }
        void SetIncap(bool on)
        {
            if (on == incap) return;
            incap = on;
            if (on)
            {
                // R7: the game puts a pistol in the hand.
                if (carried.tag != 0u) carried = {};
                const int id = slots[1].weaponId;
                if (slots[1].tag == 0u || id == kMelee || id == kChainsaw)
                {
                    stashedMelee = slots[1];
                    slots[1] = Entity{ nextTag++, kPistol, 15, -1 };
                }
                SetActive(slots[1].tag);
            }
            else if (stashedMelee.tag != 0u || slots[1].weaponId == kPistol)
            {
                if (stashedMelee.tag != 0u)
                {
                    const bool wasActive = active == slots[1].tag;
                    slots[1] = stashedMelee;
                    stashedMelee = {};
                    if (wasActive) SetActive(slots[1].tag);
                }
            }
        }
        void SetPinned(bool on) { pinned = on; }
        void SetLedge(bool on) { ledge = on; }

        void Tick(std::uint64_t nowMs)
        {
            for (Pending& p : queue)
            {
                if (p.op == Op::None || p.at > nowMs) continue;
                const Pending now = p;
                p = {};
                Apply(now);
            }
        }
        bool Idle() const
        {
            for (const Pending& p : queue) if (p.op != Op::None) return false;
            return true;
        }

    private:
        std::uint64_t Latency() const { return static_cast<std::uint64_t>(rules.latencyMs > 0 ? rules.latencyMs : 0); }
        void Push(Op op, std::uint64_t at, std::uintptr_t tag, int weaponId, bool fromMod)
        {
            for (Pending& p : queue)
                if (p.op == Op::None) { p = Pending{ op, at, tag, weaponId, fromMod }; return; }
        }
        void SetActive(std::uintptr_t tag)
        {
            if (tag == active) return;
            if (carried.tag != 0u && active == carried.tag) carried = {};   // R8
            previous = active;
            active = tag;
            ++performedSwitches;
        }
        void AutoSwitch()   // R5
        {
            if (previous != 0u && previous != active && CanDeployIgnoringState(previous)) { SetActive(previous); return; }
            if (slots[0].tag != 0u && slots[0].tag != active && CanDeployIgnoringState(slots[0].tag)) { SetActive(slots[0].tag); return; }
            if (slots[1].tag != 0u && slots[1].tag != active) { SetActive(slots[1].tag); return; }
            for (const Entity& e : slots)
                if (e.tag != 0u && e.tag != active) { SetActive(e.tag); return; }
            if (Find(active) == nullptr) { previous = active; active = 0u; }
        }
        bool CanDeployIgnoringState(std::uintptr_t tag) const
        {
            const Entity* e = Find(tag);
            return e && !(HasFiniteAmmo(e->weaponId) && e->clip == 0 && e->reserve == 0);
        }
        void Apply(const Pending& p)
        {
            switch (p.op)
            {
            case Op::SwitchTag:
            case Op::SwitchClass:
            {
                std::uintptr_t tag = p.tag;
                if (p.op == Op::SwitchClass)
                {
                    tag = 0u;
                    for (const Entity& e : slots)
                        if (e.tag != 0u && e.weaponId == p.weaponId) { tag = e.tag; break; }
                }
                if (tag == 0u || tag == active) break;
                if (CanDeploy(tag)) SetActive(tag);
                else { ++refusedSwitches; lastRefusedTag = tag; }
                break;
            }
            case Op::PickupId:
            {
                if (!alive || incap || pinned || ledge) break;
                const int slot = SlotForWeaponId(p.weaponId);
                if (slot < 0)
                {
                    carried = Entity{ nextTag++, p.weaponId, 0, 0 };   // R8
                    previous = active;
                    active = carried.tag;
                    ++performedSwitches;
                    break;
                }
                const bool replacedActive = slots[slot].tag != 0u && slots[slot].tag == active;
                const bool hadNothing = active == 0u;
                const int clip = p.weaponId == kPistol ? 15 : p.weaponId == kMagnum ? 8 : slot == 0 ? 30 : 1;
                const int reserve = slot == 0 ? 90 : (p.weaponId == kPistol || p.weaponId == kMagnum) ? -1 : 0;
                slots[slot] = Entity{ nextTag++, p.weaponId, clip, reserve };   // R1
                if (replacedActive || hadNothing || slot <= 1 || rules.switchOnPickupOther)
                    SetActive(slots[slot].tag);                                  // R2
                break;
            }
            case Op::RemoveTag:
            {
                const int slot = SlotOfTag(p.tag);
                const bool wasActive = p.tag == active;
                const int id = WeaponIdOf(p.tag);
                if (slot >= 0) slots[slot] = {};
                else if (carried.tag == p.tag) carried = {};
                else break;
                if (id == kChainsaw && slot == 1)
                    slots[1] = Entity{ nextTag++, kPistol, 15, -1 };   // the game hands out a pistol
                if (wasActive) AutoSwitch();
                break;
            }
            case Op::AutoSwitch:
                if (Find(active) == nullptr || !CanDeployIgnoringState(active)) AutoSwitch();
                break;
            case Op::DropActive:
            {
                // hooks_combat_network.inl:3112-3115 + vr_drop_policy.h.
                const Entity* e = Find(active);
                if (!e || p.tag != active || SlotForWeaponId(e->weaponId) == 1 || SlotOfTag(active) < 0) break;
                lastDroppedWeaponId = e->weaponId;
                ++modDrops;
                slots[SlotOfTag(active)] = {};
                AutoSwitch();
                break;
            }
            default: break;
            }
        }
    };
}
