#pragma once
#include <cmath>
#include <cstdint>

// Ambidextrous items (AmbidextrousItemHands): the hand that takes an item holds
// and uses it. The gameplay code calls the item hand "right" and the free hand
// "left"; LeftHanded maps those names to the physical controllers. "Swapped"
// means the configured off hand holds the active item, so the gameplay right
// hand is the other physical controller until the item changes hands. Poses,
// the trigger and grip roles, haptics, the viewmodel and the aim ray all follow
// that one mapping. std-only so the rules are unit-tested offline.
//
// 2.0.6 (headset session 7): a hand gets an item ONLY by taking it from the
// body (a holster, the chest sling, its stowed place in the empty-hands state)
// or the world. A held item never changes hands: the other hand's squeeze on
// it is the foregrip / support grip (or nothing), never ownership. The 2.0.3
// hand-off (squeeze the item with the free hand) and the release transfer
// (let go while the free hand holds the foregrip) are gone. To use a gun in
// the other hand, put it away (squeeze at its holster or the sling) and take
// it with that hand.
namespace l4d2vr_item_hand
{
    enum class Reason : unsigned
    {
        None = 0,
        HolsterDraw,      // the free hand drew from a holster
        SlingTake,        // the free hand took the stowed item (chest sling, its holster) back
        SelfTest,         // -l4d2vrselftest itemhand= / heldhand= (puts the item where a photo needs it)
        Reset,            // death, spectating, VR off, mouse mode, option off
        DrawCancel,       // 2.0.11: a free-hand holster draw that never drew: the item returns to its hand
        AutoReturn,       // 2.0.12: the game switched the active item by itself: it goes to the hand that last held it
        FreeHandDraw,     // 2.0.15: the free hand's holster draw landed (the game switched): the drawn item goes to that hand
    };

    inline const char* ReasonName(Reason reason)
    {
        switch (reason)
        {
        case Reason::HolsterDraw: return "holster draw";
        case Reason::SlingTake: return "sling take";
        case Reason::SelfTest: return "self-test";
        case Reason::Reset: return "reset";
        case Reason::DrawCancel: return "draw cancelled";
        case Reason::AutoReturn: return "auto return";
        case Reason::FreeHandDraw: return "free-hand draw";
        default: return "none";
        }
    }

    // Only these move the item to another hand (RequestItemHand).
    inline bool ChangesHands(Reason reason)
    {
        return reason == Reason::HolsterDraw || reason == Reason::SlingTake ||
            reason == Reason::SelfTest || reason == Reason::Reset || reason == Reason::DrawCancel ||
            reason == Reason::AutoReturn || reason == Reason::FreeHandDraw;
    }

    // The new item hand already squeezes what it took (the slung or stowed
    // gun): its grip adopts the item instead of reading the squeeze as a
    // fresh press. A holster draw starts with a fresh press next frame.
    // A cancelled draw gives the item back to the hand that held it, in the
    // grip state it had.
    inline bool AdoptsGrip(Reason reason)
    {
        return reason == Reason::SlingTake || reason == Reason::SelfTest || reason == Reason::DrawCancel ||
            reason == Reason::AutoReturn || reason == Reason::FreeHandDraw;
    }

    // What names an item in the ownership code (2.0.16, review 2.0.15 C6): its
    // entity handle (index and serial). An address can be reused by the next
    // item of the same class; a handle is not. The address stands in only when
    // the entity gives no handle.
    inline std::uintptr_t ItemTagFrom(std::uintptr_t address, std::uint32_t handle)
    {
        if (address == 0u) return 0u;
        return handle != 0u && handle != 0xffffffffu ? static_cast<std::uintptr_t>(handle) : address;
    }

    // A level change is no reason to move the item to the other hand (2.0.16,
    // review 2.0.15 C8): while there is no local player, and until the survivor
    // stands in the new map, the hands stay as they were. Death, spectating or
    // a long time without a game start over with the configured hands.
    class LevelTransition
    {
    public:
        static constexpr std::uint64_t kNoPlayerMs = 180000u;   // a slow map load
        static constexpr std::uint64_t kArriveMs = 30000u;      // observer until the survivor is placed
        // Every update. True: nobody holds anything, the hands start over.
        bool Update(bool hasPlayer, bool observer, std::uint64_t nowMs)
        {
            if (!hasPlayer)
            {
                if (!m_Travelling || m_Arrived) { m_Travelling = true; m_Arrived = false; m_SinceMs = nowMs; }
                return nowMs - m_SinceMs >= kNoPlayerMs;
            }
            if (!observer) { m_Travelling = false; return false; }
            if (!m_Travelling) return true;
            if (!m_Arrived) { m_Arrived = true; m_SinceMs = nowMs; }
            return nowMs - m_SinceMs >= kArriveMs;
        }
    private:
        bool m_Travelling = false, m_Arrived = false;
        std::uint64_t m_SinceMs = 0u;
    };

    // 2.0.12 (review s12 issue 15, E13, G5): every item remembers the physical
    // hand that last held it. When the GAME changes the active item by itself
    // (heal / pills / adrenaline / defib finished, a grenade thrown, an upgrade
    // pack deployed, a primary run dry, the M60 or chainsaw used up, a pickup,
    // a server-side switch, dismounting a mounted gun) the new item goes to
    // its own hand, never to the hand that happened to hold the consumable.
    // A switch the mod asked for (a holster draw, a sling take, a grip pickup:
    // the caller reports it with ModSelected) makes the drawing hand the owner.
    // Unknown items go to the dominant hand; while incapacitated the pistol
    // goes to the dominant hand.
    class OwnerHands
    {
    public:
        static constexpr int kSlots = 5;
        static constexpr std::uint64_t kModSwitchWindowMs = 1500u;

        struct Decision
        {
            bool autoSwitch = false;   // the game changed the active item by itself
            bool change = false;       // ... and it belongs to the other hand now
            bool physicalLeft = false; // the hand it goes to
        };

        void Reset()
        {
            for (int& o : m_Owner) o = -1;
            for (std::uintptr_t& i : m_Item) i = 0u;
            m_LastItem = 0u;
            m_ModValid = false;
            m_PickupValid = false;
        }
        // owner: -1 unknown, 0 right, 1 left (physical).
        int Owner(int slot) const { return slot >= 0 && slot < kSlots ? m_Owner[slot] : -1; }
        // item: the entity now in that slot (0 = keep the one recorded).
        void Note(int slot, bool physicalLeft, std::uintptr_t item = 0u)
        {
            if (slot >= 0 && slot < kSlots)
            {
                m_Owner[slot] = physicalLeft ? 1 : 0;
                if (item != 0u)
                    m_Item[slot] = item;
            }
        }
        // 2.0.15 (s15 F14): the switch the mod asked for was refused: a later
        // game switch is the game's own again.
        void CancelModSelected() { m_ModValid = false; }
        // The mod is about to switch the active item (holster draw, pickup).
        void ModSelected(std::uint64_t nowMs)
        {
            m_ModMs = nowMs;
            m_ModValid = true;
        }
        // 2.0.16 (review 2.0.15 C2): the hand asked for a world item. Only an
        // item that was not carried before can be that pickup: when nothing was
        // picked up, a later switch to a carried item is the game's own.
        void PickupRequested(const std::uintptr_t* carriedBefore, int count, std::uint64_t nowMs)
        {
            for (int i = 0; i < kSlots; ++i)
                m_PickupCarried[i] = carriedBefore && i < count ? carriedBefore[i] : 0u;
            m_PickupMs = nowMs;
            m_PickupValid = true;
        }

        // Every frame: the active item (0 = none) and its slot (-1 unknown),
        // the physical hand that holds the active item now, the dominant hand.
        Decision Update(std::uintptr_t item, int slot, bool currentLeft, bool dominantLeft, bool switchPending,
            bool incapacitated, bool akimbo, std::uint64_t nowMs)
        {
            Decision d{};
            // No item for a moment (between a throw and the switch back) is
            // not a new life: only Reset() forgets the previous item.
            if (item == 0u || item == m_LastItem)
                return d;
            const bool hadItem = m_LastItem != 0u;
            m_LastItem = item;
            if (slot < 0 || slot >= kSlots)
                return d;
            const bool modRequested = m_ModValid && nowMs >= m_ModMs && nowMs - m_ModMs <= kModSwitchWindowMs;
            const bool pickedUp = m_PickupValid && nowMs >= m_PickupMs && nowMs - m_PickupMs <= kModSwitchWindowMs &&
                !WasCarried(item);
            if (modRequested || pickedUp || switchPending || akimbo)
            {
                // The hand that drew it (or the pair of pistols) owns it.
                m_ModValid = false;
                m_PickupValid = false;
                Note(slot, currentLeft, item);
                return d;
            }
            if (!hadItem)
            {
                // Spawned or respawned with it: nothing moved it out of a hand.
                Note(slot, currentLeft, item);
                return d;
            }
            // 2.0.15 (s15 F5): the memory is per item. A new entity in the slot
            // (a pickup that replaced the old one) has no owner yet.
            const int owner = m_Item[slot] == item ? m_Owner[slot] : -1;
            const bool target = incapacitated ? dominantLeft : (owner >= 0 ? owner == 1 : dominantLeft);
            d.autoSwitch = true;
            d.physicalLeft = target;
            d.change = target != currentLeft;
            Note(slot, target, item);
            return d;
        }

    private:
        bool WasCarried(std::uintptr_t item) const
        {
            for (const std::uintptr_t carried : m_PickupCarried)
                if (carried == item)
                    return true;
            return false;
        }

        std::uintptr_t m_PickupCarried[kSlots] = {};
        std::uint64_t m_PickupMs = 0u;
        bool m_PickupValid = false;
        int m_Owner[kSlots] = { -1, -1, -1, -1, -1 };
        std::uintptr_t m_Item[kSlots] = {};   // the entity each owner was noted for
        std::uintptr_t m_LastItem = 0u;
        std::uint64_t m_ModMs = 0u;
        bool m_ModValid = false;
    };

    // 2.0.15 (s15 bug 1): a free-hand holster draw. 2.0.11-2.0.14 moved the
    // item hand to the drawing hand first and let the weapon-hand holster
    // logic issue the draw a frame later. Since 2.0.12 that logic only draws
    // for an EMPTY hand, and the hand now counted as holding the still-active
    // item (the magnum), so no draw was ever sent: the held item visibly
    // jumped to the drawing hand for the squeeze and came back ~300 ms later.
    // Now the draw is sent at once and the hands change only when the game
    // has switched to the drawn slot: the held item never changes hands, and a
    // refused draw moves nothing.
    class FreeDraw
    {
    public:
        // 2.0.15 (s15 F3): the one "the game did not deploy it" time for every
        // draw (l4d2vr_control_watchdog::kDrawRefusedMs): a `use` round trip of
        // a few hundred ms is an answer on its way, not a refusal.
        static constexpr std::uint64_t kTimeoutMs = 1000u;
        static constexpr int kMax = 4;
        enum class Result : std::uint8_t { None = 0, Landed, Refused };
        struct Entry
        {
            bool active = false;
            int slot = -1;
            bool physicalLeft = false;
            std::uintptr_t target = 0u;   // the entity the squeeze asked for
            std::uint64_t startMs = 0u;
        };
        // 2.0.15 (s15 F6, F11): several draws can be on their way at once (two
        // holsters squeezed within the round trip, a Use pickup in between);
        // each lands by its own entity. A second squeeze for an item already on
        // its way is not a new draw: false.
        bool Start(int slot, bool physicalLeft, std::uintptr_t target, std::uint64_t nowMs)
        {
            if (slot < 0 || target == 0u)
                return false;
            int freeIndex = -1;
            for (int i = 0; i < kMax; ++i)
            {
                if (m_Entries[i].active && m_Entries[i].target == target)
                {
                    m_Entries[i].physicalLeft = physicalLeft;   // the latest squeezing hand takes it
                    return false;
                }
                if (!m_Entries[i].active && freeIndex < 0)
                    freeIndex = i;
            }
            if (freeIndex < 0)
            {
                // Full: the oldest gives way.
                freeIndex = 0;
                for (int i = 1; i < kMax; ++i)
                    if (m_Entries[i].startMs < m_Entries[freeIndex].startMs)
                        freeIndex = i;
            }
            m_Entries[freeIndex] = Entry{ true, slot, physicalLeft, target, nowMs };
            m_Last = m_Entries[freeIndex];
            return true;
        }
        void Cancel()
        {
            for (Entry& e : m_Entries)
                e.active = false;
            m_Last.active = false;
        }
        void CancelTarget(std::uintptr_t target)
        {
            for (Entry& e : m_Entries)
                if (e.target == target)
                    e.active = false;
            if (m_Last.target == target)
                m_Last.active = false;
        }
        // A draw whose item is no longer carried (replaced by a pickup, used
        // up, thrown) can never land: it is dropped, not reported as refused.
        void Retain(const std::uintptr_t* carried, int count)
        {
            for (Entry& e : m_Entries)
            {
                if (!e.active)
                    continue;
                bool found = false;
                for (int i = 0; i < count && !found; ++i)
                    found = carried[i] == e.target;
                if (!found)
                    e.active = false;
            }
        }
        bool Active() const
        {
            for (const Entry& e : m_Entries)
                if (e.active)
                    return true;
            return false;
        }
        bool Pending(std::uintptr_t target) const
        {
            for (const Entry& e : m_Entries)
                if (e.active && e.target == target)
                    return true;
            return false;
        }
        // The entry the last Start / Update was about.
        const Entry& Last() const { return m_Last; }
        int Slot() const { return m_Last.active ? m_Last.slot : -1; }
        bool PhysicalLeft() const { return m_Last.physicalLeft; }
        // Once per frame with the active item (0 = none or not in control).
        // Landed: the requested entity is the active item now. Refused: a draw
        // got no answer within the timeout. Another item becoming active is
        // NOT a refusal (a pickup or a game switch while the draw is on its way).
        Result Update(std::uintptr_t activeItem, std::uint64_t nowMs, std::uint64_t timeoutMs = kTimeoutMs)
        {
            for (Entry& e : m_Entries)
            {
                if (e.active && activeItem != 0u && e.target == activeItem)
                {
                    m_Last = e;
                    m_Last.active = false;
                    e.active = false;
                    return Result::Landed;
                }
            }
            for (Entry& e : m_Entries)
            {
                if (e.active && nowMs >= e.startMs && nowMs - e.startMs >= timeoutMs)
                {
                    m_Last = e;
                    m_Last.active = false;
                    e.active = false;
                    return Result::Refused;
                }
            }
            return Result::None;
        }

    private:
        Entry m_Entries[kMax]{};
        Entry m_Last{};
    };

    // 2.0.15: why a holster squeeze takes nothing (one log line per press).
    enum class PressRefusal : std::uint8_t
    {
        None = 0,         // it takes (or puts the held item away)
        NotReady,         // incapacitated, pinned, a menu, a dual reload
        NoBodyFrame,
        NoHolsterInReach,
        HandHolds,        // only an empty hand takes from the body (2.0.12)
        OwnHolster,       // the hand is at its own item's holster: that puts it away
    };
    inline const char* PressRefusalName(PressRefusal r)
    {
        switch (r)
        {
        case PressRefusal::None: return "takes";
        case PressRefusal::NotReady: return "not ready (incapacitated, pinned, menu or dual reload)";
        case PressRefusal::NoBodyFrame: return "no body frame";
        case PressRefusal::NoHolsterInReach: return "no holster in reach";
        case PressRefusal::HandHolds: return "the hand holds an item (only an empty hand takes; put it away at its holster or use the other hand)";
        case PressRefusal::OwnHolster: return "own holster (puts the held item away)";
        }
        return "?";
    }
    // zoneUnderHand: the holster an empty hand would take from (-1 none);
    // inOwnHolster: the held item's own holster is under the hand.
    inline PressRefusal ClassifyPress(bool ready, bool frameValid, bool handEmpty, int zoneUnderHand, bool inOwnHolster)
    {
        if (!ready) return PressRefusal::NotReady;
        if (!frameValid) return PressRefusal::NoBodyFrame;
        if (inOwnHolster) return PressRefusal::OwnHolster;
        if (zoneUnderHand < 0) return PressRefusal::NoHolsterInReach;
        if (!handEmpty) return PressRefusal::HandHolds;
        return PressRefusal::None;
    }

    // 2.0.11: a free-hand holster draw moves the item hand first and draws one
    // or two frames later through the weapon-hand holster logic. If that draw
    // never happens (the hand left the holster, the draw was refused), the
    // hands would stay swapped with the old item in the other hand: a held
    // item switching hands. DrawWatch notices and asks for the change to be
    // undone. Any draw (the draw serial moves) or another active item ends
    // the watch.
    class DrawWatch
    {
    public:
        static constexpr std::uint64_t kTimeoutMs = 300u;
        void Start(std::uint32_t drawSerial, std::uintptr_t activeItem, bool previousPhysicalLeft,
            bool previousHeld, std::uint64_t nowMs)
        {
            m_Active = true;
            m_Serial = drawSerial;
            m_Item = activeItem;
            m_PreviousLeft = previousPhysicalLeft;
            m_PreviousHeld = previousHeld;
            m_StartMs = nowMs;
        }
        void Cancel() { m_Active = false; }
        bool Active() const { return m_Active; }
        bool PreviousPhysicalLeft() const { return m_PreviousLeft; }
        bool PreviousHeld() const { return m_PreviousHeld; }
        // Returns true once when the hand change has to be undone.
        bool Update(std::uint32_t drawSerial, std::uintptr_t activeItem, bool switchPending, std::uint64_t nowMs,
            std::uint64_t timeoutMs = kTimeoutMs)
        {
            if (!m_Active)
                return false;
            if (drawSerial != m_Serial || activeItem != m_Item)
            {
                m_Active = false;
                return false;
            }
            if (switchPending || nowMs < m_StartMs || nowMs - m_StartMs < timeoutMs)
                return false;
            m_Active = false;
            return true;
        }

    private:
        bool m_Active = false;
        bool m_PreviousLeft = false;
        bool m_PreviousHeld = false;
        std::uint32_t m_Serial = 0u;
        std::uintptr_t m_Item = 0u;
        std::uint64_t m_StartMs = 0u;
    };

    // Physical hand that holds the active item.
    inline bool ItemHandIsPhysicalLeft(bool leftHanded, bool swapped) { return leftHanded != swapped; }
    // The swap that puts the item into the given physical hand.
    inline bool SwappedForPhysicalHand(bool leftHanded, bool physicalLeft) { return physicalLeft != leftHanded; }

    // A hand change requested during input processing is applied at the start
    // of the next tracking update, so every frame's poses and inputs agree.
    class Switch
    {
    public:
        void Request(bool swapped, Reason reason)
        {
            m_Pending = true;
            m_Target = swapped;
            m_Reason = reason;
        }
        void Cancel() { m_Pending = false; m_Reason = Reason::None; }
        bool Pending() const { return m_Pending; }
        bool PendingTarget() const { return m_Target; }
        // Returns true when the mapping changes.
        bool Commit(bool& swapped, Reason& reason)
        {
            reason = Reason::None;
            if (!m_Pending)
                return false;
            m_Pending = false;
            reason = m_Reason;
            m_Reason = Reason::None;
            if (swapped == m_Target)
                return false;
            swapped = m_Target;
            return true;
        }
    private:
        bool m_Pending = false;
        bool m_Target = false;
        Reason m_Reason = Reason::None;
    };

    // The whole take / hold / put away / drop rule for the two hands, as one
    // state machine (Pavlov VR's grip modes, decoded from its controller code:
    // EGripMode Click = toggle, Hold = hold; numbers and mechanics only).
    //
    // Toggle grip (GripToggle, the default; Pavlov "Click"): everything happens
    // on the PRESS of the grip, never on its release.
    //   - An empty hand's squeeze at a holster, the sling or a stowed item takes
    //     it: that hand owns it (the trigger hand) and keeps it after letting go.
    //   - The owner's next squeeze lets go: at that item's own holster (or the
    //     sling for a long gun) it is put away (the hand is empty), anywhere else
    //     it is dropped at the hand with the hand's motion.
    //   - The other hand's squeeze on the held item is the support grip: on the
    //     foregrip it starts the two-handed grip, a second squeeze ends it
    //     (VrHandsTwoHandedGripHeldMode=false, Pavlov bTwoHandToggle); anywhere
    //     else on the item (its handle) nothing. It never takes the item.
    //     (Pavlov also lets go into the foregrip hand when the owner squeezes
    //     while two-handed; L4D2VR does not: the item is put away or dropped.)
    // Hold grip (GripToggle=false; Pavlov "Hold"): the owner keeps the item only
    // while squeezing; letting go puts it away near its holster and drops it
    // elsewhere. The support grip holds while squeezed (or toggles).
    enum class Action { None, Take, PutAway, Drop, SupportGrip, SupportRelease };

    inline const char* ActionName(Action action)
    {
        switch (action)
        {
        case Action::Take: return "take";
        case Action::PutAway: return "put away";
        case Action::Drop: return "drop";
        case Action::SupportGrip: return "support grip";
        case Action::SupportRelease: return "support release";
        default: return "none";
        }
    }

    // What is under the squeezing hand.
    struct Under
    {
        bool takeable = false;      // a holster, the sling or the stowed place with an item to take
        bool ownHolster = false;    // the held item's own holster (the sling for a long gun) within reach
        bool foregrip = false;      // the foregrip of the item in the other hand
        bool heldItem = false;      // anywhere else on the item in the other hand (its handle)
    };

    class Ownership
    {
    public:
        explicit Ownership(bool toggleGrip = true, bool foregripToggle = true)
            : m_Toggle(toggleGrip), m_ForegripToggle(foregripToggle) {}

        // hand: 0 left, 1 right (physical). Returns what the edge did.
        Action Press(int hand, const Under& under)
        {
            if (hand < 0 || hand > 1)
                return Action::None;
            if (m_Owner == hand)
            {
                // Hold mode: the grip is already down while held; a press can
                // only come after a release, which let the item go.
                if (!m_Toggle)
                    return Action::None;
                return LetGo(under);
            }
            if (m_Owner >= 0)
            {
                // The other hand holds an item: the squeeze is support only.
                if (m_Support && m_ForegripToggle)
                {
                    m_Support = false;
                    return Action::SupportRelease;
                }
                if (under.foregrip)
                {
                    m_Support = true;
                    return Action::SupportGrip;
                }
                if (under.takeable)
                    return TakeBy(hand);   // a different item from the body: the other one is put away
                return Action::None;       // the held item's handle: never ownership
            }
            if (under.takeable)
                return TakeBy(hand);
            return Action::None;
        }

        Action Release(int hand, const Under& under)
        {
            if (hand < 0 || hand > 1)
                return Action::None;
            if (m_Owner == hand)
                return m_Toggle ? Action::None : LetGo(under);
            if (m_Owner >= 0 && m_Support && !m_ForegripToggle)
            {
                m_Support = false;
                return Action::SupportRelease;
            }
            return Action::None;
        }

        int Owner() const { return m_Owner; }
        bool Support() const { return m_Support; }
        bool Toggle() const { return m_Toggle; }

    private:
        Action TakeBy(int hand)
        {
            m_Owner = hand;
            m_Support = false;
            return Action::Take;
        }
        Action LetGo(const Under& under)
        {
            m_Owner = -1;
            m_Support = false;   // the support hand lets go with the item
            return under.ownHolster ? Action::PutAway : Action::Drop;
        }

        bool m_Toggle = true;
        bool m_ForegripToggle = true;
        int m_Owner = -1;
        bool m_Support = false;
    };

    // Hand-role actions trade places while swapped: the item hand's trigger
    // fires and its grip is the weapon grip. Everything else stays where the
    // bindings put it (sticks, face buttons).
    template <class Handle>
    inline Handle RemapRole(Handle action, bool swapped, Handle primary, Handle secondary,
        Handle weaponGrip, Handle offHandGrip, Handle invalid)
    {
        if (!swapped || action == invalid)
            return action;
        if (action == primary && secondary != invalid) return secondary;
        if (action == secondary && primary != invalid) return primary;
        if (action == weaponGrip && offHandGrip != invalid) return offHandGrip;
        if (action == offHandGrip && weaponGrip != invalid) return weaponGrip;
        return action;
    }
}
