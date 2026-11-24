#pragma once
// Audit s15: always-on, log-only ownership invariants.
//
// Every release since 2.0.6 added one rule about who holds what (no hand
// switching, toggle grips, the free-hand draw undo, empty-hand-only takes, no
// drops, owner hands, the control watchdog, classic mode, the Pavlov hips).
// Each was tested alone; the bugs were in how they compose, and the field log
// only showed their symptoms. This monitor states the rules the player relies
// on and checks them every frame from one sample of the ownership state, so
// the next field log names a broken rule directly:
//
//   [VR][Invariant] <name>: <what was seen>
//
// It changes nothing: no input, no state, no command. Each rule logs its
// first violation at once and then at most once per kRepeatMs with a count of
// the ones left out.
//
// std-only (tests/vr_invariants_tests.cpp; the composed harness
// tests/vr_ownership_composed_tests.cpp runs it against every sequence it
// enumerates and requires it to name the violations the harness finds).
#include <cstdint>
#include <cstdio>

namespace l4d2vr_invariant
{
    enum class Id : int
    {
        HeldItemChangedHands = 0, // a held item moved to the other hand without being put away / taken
        DrawNotAnswered,          // an empty hand squeezed at an occupied holster: no draw, no refusal
        DrawInWrongHand,          // ... the item was drawn but is shown in the other hand
        RefusedButDrawn,          // "refused by the game" was reported and the game then switched after all
        PutAwayEaten,             // the owner squeezed at the held item's own holster: not put away
        StowWithoutSqueeze,       // an item was put away although its hand's grip did not move
        ToggleHoldsNothing,       // the toggle grip is "held" while the hands are empty
        StowedItemNotActive,      // an item is marked stowed although another one is active
        DropSent,                 // a drop request left the client although dropping is off
        ClassicPhysicalState,     // classic mode with a physical-only state (swapped hands, stow, toggle hold)
        Count
    };

    inline const char* Name(Id id)
    {
        switch (id)
        {
        case Id::HeldItemChangedHands: return "held-item-changed-hands";
        case Id::DrawNotAnswered: return "draw-not-answered";
        case Id::DrawInWrongHand: return "draw-in-wrong-hand";
        case Id::RefusedButDrawn: return "refused-but-drawn";
        case Id::PutAwayEaten: return "put-away-eaten";
        case Id::StowWithoutSqueeze: return "stow-without-squeeze";
        case Id::ToggleHoldsNothing: return "toggle-holds-nothing";
        case Id::StowedItemNotActive: return "stowed-item-not-active";
        case Id::DropSent: return "drop-sent";
        case Id::ClassicPhysicalState: return "classic-physical-state";
        default: return "?";
        }
    }

    constexpr std::uint64_t kRepeatMs = 10000u;        // one line per rule per 10 s after the first
    constexpr std::uint64_t kDrawAnswerMs = 1500u;     // a draw is answered within this (latency included)
    constexpr std::uint64_t kRefusedWindowMs = 3000u;  // a "refused" draw that still arrives within this was latency
    constexpr std::uint64_t kPutAwayMs = 400u;         // an own-holster squeeze stows within this
    constexpr std::uint64_t kStowSqueezeMs = 500u;     // a put-away follows a grip edge of that hand within this
    constexpr std::uint64_t kToggleEmptyMs = 1500u;    // the toggle may be "held" with empty hands this long (a draw in flight)
    constexpr int kHandChangeFrames = 3;               // the item hand follows a switch or a take within this many frames

    // One frame of ownership state, read where the holster logic has it all
    // (the end of the holster block of VR::ProcessInput).
    struct Sample
    {
        std::uint64_t nowMs = 0u;
        bool watched = false;            // live player in control: in game, not observing, not incapacitated or pinned
        bool classic = false;            // GameplayMode classic is effective
        std::uintptr_t activeItem = 0u;  // the game's active weapon (0 none)
        int activeSlot = -1;             // its inventory slot (0..4), -1 for a carried prop / none
        std::uintptr_t slotItem[5] = { 0u, 0u, 0u, 0u, 0u };
        bool slotDeployable[5] = { true, true, true, true, true };   // false: clip 0 and reserve 0 (the game refuses it)
        bool itemHandLeft = false;       // the physical hand that holds the active item
        std::uintptr_t stowedItem = 0u;  // the item marked stowed (empty hands), 0 none
        bool toggleMode = true;          // GripToggle (false: hold grips, the item is let go on the release)
        bool toggleHeld = false;         // the toggle grip holds
        // The two physical hands (index 0 left, 1 right).
        bool gripDown[2] = { false, false };   // the physical squeeze
        int holsterUnderHand[2] = { -1, -1 };  // the occupied holster an EMPTY hand would take from (-1 none)
        bool handEmpty[2] = { true, true };    // the hand holds nothing (no item, foregrip, magazine)
        bool inOwnHolster = false;             // the item hand is inside the held item's own holster
        // Counters (monotonic).
        std::uint32_t refusedCount = 0u;       // draws reported as refused by the game
        std::uint32_t stowCount = 0u;          // items put away
        std::uint32_t takeCount = 0u;          // stowed items taken back
        std::uint32_t dropSendCount = 0u;      // drop requests sent to the server
        // 2.0.15 (s15b #5): self-test shortcuts (a setup stow, a scripted hand
        // change). They are not player actions: the hand-change and the
        // stow-without-squeeze rules do not judge them.
        std::uint32_t shortcutCount = 0u;
    };

    class Monitor
    {
    public:
        void Reset() { *this = Monitor{}; }

        // Returns the number of lines written to `sink` (a printf-style
        // callback taking one finished line), 0 when every rule holds.
        template <class Sink>
        int Update(const Sample& s, Sink&& sink)
        {
            int lines = 0;
            char text[320];
            if (!s.watched)
            {
                // Death, spectating, incapacitated, pinned, a map change: nothing
                // is expected of the hands; forget what was pending.
                m_Draw = Draw{};
                m_PutAway = PutAway{};
                m_ToggleEmptySince = 0u;
                m_HavePrev = false;
                m_LastGripEdgeMs[0] = m_LastGripEdgeMs[1] = 0u;
                m_PrevGrip[0] = s.gripDown[0];
                m_PrevGrip[1] = s.gripDown[1];
                m_PrevHandEmpty[0] = m_PrevHandEmpty[1] = false;
                m_PrevDropSends = s.dropSendCount;
                m_PrevRefused = s.refusedCount;
                return 0;
            }
            const bool stowed = s.stowedItem != 0u && s.stowedItem == s.activeItem;
            const int itemHand = s.itemHandLeft ? 0 : 1;

            m_FramesSinceActiveChange = (m_HavePrev && s.activeItem != m_PrevActive) ? 0 : Bump(m_FramesSinceActiveChange);
            m_FramesSinceTake = (m_HavePrev && s.takeCount != m_PrevTakes) ? 0 : Bump(m_FramesSinceTake);
            m_FramesSinceShortcut = (m_HavePrev && s.shortcutCount != m_PrevShortcuts) ? 0 : Bump(m_FramesSinceShortcut);

            // 1. A held item never changes hands.
            if (m_HavePrev && s.activeItem != 0u && s.activeItem == m_PrevActive && !stowed && !m_PrevStowed &&
                s.itemHandLeft != m_PrevItemHandLeft && m_FramesSinceActiveChange > kHandChangeFrames &&
                m_FramesSinceTake > kHandChangeFrames && m_FramesSinceShortcut > kHandChangeFrames)
            {
                std::snprintf(text, sizeof(text), "the active item (slot%d) moved from the %s to the %s hand while it stayed in a hand",
                    s.activeSlot + 1, HandName(m_PrevItemHandLeft ? 0 : 1), HandName(itemHand));
                lines += Emit(Id::HeldItemChangedHands, s.nowMs, text, sink);
            }

            // 2-4. A squeeze of an empty hand at an occupied holster is answered.
            for (int hand = 0; hand < 2; ++hand)
            {
                const bool pressed = s.gripDown[hand] && !m_PrevGrip[hand];
                const int slot = s.holsterUnderHand[hand];
                // Empty before the press too: the squeeze that puts an item away
                // is not a squeeze of an empty hand at the item it just stowed.
                if (!pressed || s.classic || !s.handEmpty[hand] || !m_PrevHandEmpty[hand] || slot < 0 || slot > 4 ||
                    s.slotItem[slot] == 0u)
                    continue;
                // The item in the other hand is not this hand's to take.
                if (s.slotItem[slot] == s.activeItem && !stowed)
                    continue;
                // 2.0.15: this squeeze took the stowed item back (nearest grab
                // wins; the sample is taken after the take): answered.
                if (m_FramesSinceTake == 0)
                    continue;
                m_Draw.pending = true;
                m_Draw.hand = hand;
                m_Draw.slot = slot;
                m_Draw.item = s.slotItem[slot];
                m_Draw.deployable = s.slotDeployable[slot] || s.slotItem[slot] == s.activeItem;
                m_Draw.atMs = s.nowMs;
                m_Draw.refused = false;
            }
            if (s.refusedCount != m_PrevRefused)
            {
                // The mod said "refused" (a reason was given: the squeeze is
                // answered). Remember what was active: if the game switches to
                // another inventory item right after, the refusal was latency.
                m_Refused.pending = true;
                m_Refused.activeAtRefusal = s.activeItem;
                m_Refused.atMs = s.nowMs;
                m_Draw.refused = true;
            }
            if (m_Draw.pending)
            {
                const bool arrived = s.activeItem == m_Draw.item && !stowed;
                if (arrived && itemHand == m_Draw.hand)
                {
                    m_Draw.pending = false;
                }
                else if (s.nowMs >= m_Draw.atMs && s.nowMs - m_Draw.atMs >= kDrawAnswerMs)
                {
                    m_Draw.pending = false;
                    if (arrived)
                    {
                        std::snprintf(text, sizeof(text), "the %s hand squeezed at slot%d; the item was drawn but is in the %s hand",
                            HandName(m_Draw.hand), m_Draw.slot + 1, HandName(itemHand));
                        lines += Emit(Id::DrawInWrongHand, s.nowMs, text, sink);
                    }
                    else if (!m_Draw.refused && m_Draw.deployable && FindSlot(s, m_Draw.item) >= 0)
                    {
                        std::snprintf(text, sizeof(text), "the empty %s hand squeezed at the occupied slot%d %llu ms ago: not drawn and no refusal reported (active slot%d%s)",
                            HandName(m_Draw.hand), m_Draw.slot + 1, static_cast<unsigned long long>(s.nowMs - m_Draw.atMs),
                            s.activeSlot + 1, stowed ? ", stowed" : "");
                        lines += Emit(Id::DrawNotAnswered, s.nowMs, text, sink);
                    }
                }
            }
            if (m_Refused.pending)
            {
                if (s.activeItem != 0u && s.activeItem != m_Refused.activeAtRefusal && s.activeSlot >= 0)
                {
                    std::snprintf(text, sizeof(text), "a draw was reported as refused by the game, and %llu ms later the game switched to slot%d (a slow answer, not a refusal)",
                        static_cast<unsigned long long>(s.nowMs - m_Refused.atMs), s.activeSlot + 1);
                    lines += Emit(Id::RefusedButDrawn, s.nowMs, text, sink);
                    m_Refused.pending = false;
                }
                else if (s.nowMs < m_Refused.atMs || s.nowMs - m_Refused.atMs > kRefusedWindowMs)
                {
                    m_Refused.pending = false;
                }
            }

            // 5. The owner's squeeze at the held item's own holster puts it away
            // (toggle grips: on the squeeze; hold grips: on letting go there).
            {
                const bool edge = s.toggleMode ? (s.gripDown[itemHand] && !m_PrevGrip[itemHand])
                    : (!s.gripDown[itemHand] && m_PrevGrip[itemHand]);
                if (edge && !s.classic && s.inOwnHolster && s.activeItem != 0u && !stowed && s.activeSlot >= 0 &&
                    m_FramesSinceActiveChange > kHandChangeFrames)
                {
                    m_PutAway.pending = true;
                    m_PutAway.item = s.activeItem;
                    m_PutAway.atMs = s.nowMs;
                    m_PutAway.stowsAtStart = s.stowCount;
                }
                if (m_PutAway.pending)
                {
                    if (s.stowCount != m_PutAway.stowsAtStart || s.activeItem != m_PutAway.item)
                    {
                        m_PutAway.pending = false;
                    }
                    else if (s.nowMs >= m_PutAway.atMs && s.nowMs - m_PutAway.atMs >= kPutAwayMs)
                    {
                        m_PutAway.pending = false;
                        std::snprintf(text, sizeof(text), "the %s hand squeezed with the held slot%d item inside its own holster: not put away (toggle %s)",
                            HandName(itemHand), s.activeSlot + 1, s.toggleHeld ? "still held" : "released");
                        lines += Emit(Id::PutAwayEaten, s.nowMs, text, sink);
                    }
                }
            }

            // 5b. Only the owner's own squeeze (or letting go) puts an item away. A
            // pickup that replaces the held item, or a game-side switch, must not.
            for (int hand = 0; hand < 2; ++hand)
                if (s.gripDown[hand] != m_PrevGrip[hand])
                    m_LastGripEdgeMs[hand] = s.nowMs;
            if (m_HavePrev && s.stowCount != m_PrevStows && !s.classic && m_FramesSinceShortcut > kHandChangeFrames)
            {
                const std::uint64_t edge = m_LastGripEdgeMs[itemHand];
                if (edge == 0u || s.nowMs - edge > kStowSqueezeMs)
                {
                    std::snprintf(text, sizeof(text), "the slot%d item was put away (hands empty) although the %s grip did not move in the last %llu ms",
                        s.activeSlot + 1, HandName(itemHand), static_cast<unsigned long long>(kStowSqueezeMs));
                    lines += Emit(Id::StowWithoutSqueeze, s.nowMs, text, sink);
                }
            }

            // 6. The toggle grip holds an item, never empty hands.
            if (s.toggleHeld && (s.activeItem == 0u || stowed) && !s.gripDown[0] && !s.gripDown[1])
            {
                if (m_ToggleEmptySince == 0u)
                    m_ToggleEmptySince = s.nowMs;
                else if (s.nowMs - m_ToggleEmptySince >= kToggleEmptyMs)
                {
                    std::snprintf(text, sizeof(text), "the toggle grip is held while the hands are empty (active slot%d%s): the next squeeze only lets go",
                        s.activeSlot + 1, stowed ? ", stowed" : "");
                    lines += Emit(Id::ToggleHoldsNothing, s.nowMs, text, sink);
                    m_ToggleEmptySince = s.nowMs;
                }
            }
            else
            {
                m_ToggleEmptySince = 0u;
            }

            // 7. The stowed item is the active item.
            if (s.stowedItem != 0u && s.stowedItem != s.activeItem && m_FramesSinceActiveChange > kHandChangeFrames)
            {
                std::snprintf(text, sizeof(text), "an item is marked stowed although the active item is another one (slot%d)", s.activeSlot + 1);
                lines += Emit(Id::StowedItemNotActive, s.nowMs, text, sink);
            }

            // 8. Nothing is dropped (dropping is off since 2.0.12).
            if (s.dropSendCount != m_PrevDropSends)
            {
                std::snprintf(text, sizeof(text), "%u drop request(s) sent to the server with slot%d active although dropping is off",
                    s.dropSendCount - m_PrevDropSends, s.activeSlot + 1);
                lines += Emit(Id::DropSent, s.nowMs, text, sink);
            }

            // 9. Classic mode has no physical ownership state.
            if (s.classic && (stowed || s.toggleHeld))
            {
                std::snprintf(text, sizeof(text), "classic mode with %s%s", stowed ? "a stowed item " : "", s.toggleHeld ? "a held toggle grip" : "");
                lines += Emit(Id::ClassicPhysicalState, s.nowMs, text, sink);
            }

            m_HavePrev = true;
            m_PrevActive = s.activeItem;
            m_PrevStowed = stowed;
            m_PrevItemHandLeft = s.itemHandLeft;
            m_PrevTakes = s.takeCount;
            m_PrevShortcuts = s.shortcutCount;
            m_PrevStows = s.stowCount;
            m_PrevGrip[0] = s.gripDown[0];
            m_PrevGrip[1] = s.gripDown[1];
            m_PrevHandEmpty[0] = s.handEmpty[0];
            m_PrevHandEmpty[1] = s.handEmpty[1];
            m_PrevDropSends = s.dropSendCount;
            m_PrevRefused = s.refusedCount;
            return lines;
        }

        // Violations seen so far, per rule (also the ones not logged).
        unsigned Total(Id id) const { return m_Rules[Index(id)].total; }
        unsigned TotalAll() const
        {
            unsigned sum = 0u;
            for (const Rule& r : m_Rules) sum += r.total;
            return sum;
        }

    private:
        struct Rule
        {
            unsigned total = 0u;
            unsigned suppressed = 0u;
            std::uint64_t lastLogMs = 0u;
            bool logged = false;
        };
        struct Draw
        {
            bool pending = false;
            int hand = 0;
            int slot = -1;
            std::uintptr_t item = 0u;
            bool deployable = true;
            bool refused = false;      // a refusal was reported for it (answered; a wrong hand still counts)
            std::uint64_t atMs = 0u;
        };
        struct Refused
        {
            bool pending = false;
            std::uintptr_t activeAtRefusal = 0u;
            std::uint64_t atMs = 0u;
        };
        struct PutAway
        {
            bool pending = false;
            std::uintptr_t item = 0u;
            std::uint64_t atMs = 0u;
            std::uint32_t stowsAtStart = 0u;
        };

        static int Index(Id id)
        {
            const int i = static_cast<int>(id);
            return i >= 0 && i < static_cast<int>(Id::Count) ? i : 0;
        }
        static const char* HandName(int hand) { return hand == 0 ? "left" : "right"; }
        static int Bump(int frames) { return frames < 1000000 ? frames + 1 : frames; }
        static int FindSlot(const Sample& s, std::uintptr_t item)
        {
            for (int slot = 0; slot < 5; ++slot)
                if (item != 0u && s.slotItem[slot] == item) return slot;
            return -1;
        }

        template <class Sink>
        int Emit(Id id, std::uint64_t nowMs, const char* text, Sink&& sink)
        {
            Rule& rule = m_Rules[Index(id)];
            ++rule.total;
            if (rule.logged && nowMs >= rule.lastLogMs && nowMs - rule.lastLogMs < kRepeatMs)
            {
                ++rule.suppressed;
                return 0;
            }
            char line[420];
            if (rule.suppressed != 0u)
                std::snprintf(line, sizeof(line), "[VR][Invariant] %s: %s (+%u more since the last line, %u in all)",
                    Name(id), text, rule.suppressed, rule.total);
            else
                std::snprintf(line, sizeof(line), "[VR][Invariant] %s: %s", Name(id), text);
            rule.suppressed = 0u;
            rule.logged = true;
            rule.lastLogMs = nowMs;
            sink(static_cast<const char*>(line));
            return 1;
        }

        Rule m_Rules[static_cast<int>(Id::Count)]{};
        Draw m_Draw{};
        Refused m_Refused{};
        PutAway m_PutAway{};
        bool m_HavePrev = false;
        std::uintptr_t m_PrevActive = 0u;
        bool m_PrevStowed = false, m_PrevItemHandLeft = false;
        bool m_PrevGrip[2] = { false, false };
        bool m_PrevHandEmpty[2] = { false, false };
        std::uint32_t m_PrevTakes = 0u, m_PrevStows = 0u, m_PrevDropSends = 0u, m_PrevRefused = 0u;
        std::uint64_t m_LastGripEdgeMs[2] = { 0u, 0u };
        std::uint64_t m_ToggleEmptySince = 0u;
        int m_FramesSinceActiveChange = 1000, m_FramesSinceTake = 1000, m_FramesSinceShortcut = 1000;
        std::uint32_t m_PrevShortcuts = 0u;
    };
}
