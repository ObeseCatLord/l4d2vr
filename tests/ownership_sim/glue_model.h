#pragma once
// Audit s15: the mod's ownership glue, composed.
//
// The state machines are the REAL std-only headers of the DLL (GrabFsm,
// FindZone and the holster geometry, Toggle, Switch, DrawWatch, OwnerHands,
// ReleaseLatch, pistol Ownership, PickupIntent, the chest sling rules, the
// drop policy, the control watchdog). What joins them in the DLL lives in
// three big translation units that cannot be built here; it is transcribed
// below, one function per source block, in the DLL's per-frame order, with the
// file:line range each block mirrors (2.0.14, 9c49276). The function-static
// latches of the DLL are members here.
//
// A transcription can drift. tests/test_ownership_glue_fingerprint.py hashes
// the mirrored source ranges and fails when one changes, and the harness first
// replays two sequences of the s15 field log and must print the same lines in
// the same order (calibration) before it enumerates anything.
//
// Akimbo is modelled since 2.0.16 as far as the put-away and the draws go (G1).
// NOT modelled (out of scope, see the report): the left-held single pistol,
// the magazine and shell interactions, the physical reload, melee, the HUD,
// rendering, haptics, the legacy body inventory, mouse mode, third person.
#include <limits>
#if defined(VECTOR_PARANOIA) && !defined(VEC_T_NAN)
#define VEC_T_NAN std::numeric_limits<float>::quiet_NaN()
#endif
#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include "../../L4D2VR/sdk/vector.h"
#ifdef _MSC_VER
#pragma warning(pop)
#endif
#include "../../L4D2VR/vr_holster.h"
#include "../../L4D2VR/vr_item_hand.h"
#include "../../L4D2VR/vr_grip_toggle.h"
#include "../../L4D2VR/vr_grip_release.h"
#include "../../L4D2VR/vr_physical_controls.h"
#include "../../L4D2VR/vr_pistol_detachment.h"
#include "../../L4D2VR/vr_chest_sling.h"
#include "../../L4D2VR/vr_drop_policy.h"
#include "../../L4D2VR/vr_control_watchdog.h"
#include "../../L4D2VR/vr_invariants.h"
#include "../../L4D2VR/vr_reload_rules.h"
#include "fake_l4d2.h"
#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace sim
{
    namespace hol = l4d2vr_holster;
    namespace ih = l4d2vr_item_hand;

    // Where a physical hand is. Points are computed from the real layout.
    enum class Loc : int
    {
        Ready = 0,      // held out in front (self-test body::RightReady / LeftReady)
        ArmsLength,     // 0.75 m in front of the head
        Zone0, Zone1, Zone2, Zone3, Zone4,   // at the holster of slot 1..5 (ZoneCenterWorld)
        Foregrip,       // on the foregrip of the gun in the other hand
        Count
    };
    inline const char* LocName(Loc loc)
    {
        static const char* names[] = { "ready", "arm's length", "slot1 holster", "slot2 holster", "slot3 holster",
            "slot4 holster", "slot5 holster", "the held gun's foregrip" };
        return names[static_cast<int>(loc)];
    }
    inline Loc ZoneLoc(int slot) { return static_cast<Loc>(static_cast<int>(Loc::Zone0) + slot); }

    struct Config
    {
        bool fix15 = false;                     // the 2.0.15 tree (agent/s15-fixes); false = 2.0.14 as shipped (calibration)
        bool leftHanded = false;
        bool classic = false;                   // GameplayMode classic (vr_gameplay_mode.inl:44-51 forces the flags off)
        hol::LayoutKind layout = hol::LayoutKind::Forefront;
        bool gripReleaseDropEnabled = false;    // config default (contact pickup by grip is off)
        bool holdGrip = false;                  // GripToggle=false (Pavlov's hold mode)
    };

    // Physical inputs of one frame. Index 0 = physical left, 1 = physical right.
    struct Inputs
    {
        bool grip[2] = { false, false };
        Loc loc[2] = { Loc::Ready, Loc::Ready };
        bool trigger[2] = { false, false };
        bool use = false;
    };

    struct Mod
    {
        // ---- configuration (vr.h defaults; classic overrides) ----
        Config cfg{};
        bool m_LeftHanded = false;
        bool m_GripToggleEnabled = true;
        bool m_GripReleaseDropEnabled = false;
        bool m_HolsterReleaseDropEnabled = true;
        bool m_HolsterInstantDraw = true;
        bool m_HolsterGrabRequiresEmptyHand = true;
        bool m_AmbidextrousItemHands = true;
        bool m_HolsterEmptyHands = true;
        bool m_ChestSlingEnabled = true;
        bool m_DualPistolsIndependentHandsEnabled = true;
        bool m_DualPistolsActive = false, m_DualTriggerRouterEligible = false;
        bool AkimboInHands() const { return m_DualPistolsActive && !ChestSlingActive(); }   // 2.0.16 (G1)
        bool m_BodyGripInventoryEnabled = true;
        bool m_HolsterPavlovLayoutEnabled = true;
        bool physicalServer = true;             // the server acknowledged the plugin (not classic)
        hol::Layout m_HolsterLayout{};
        float m_ChestSlingDropDistanceMeters = 0.6f;
        float m_ChestSlingGrabRadiusMeters = 0.15f;
        static constexpr float kS = 40.0f;      // units per metre

        // ---- state (names as in vr.h / the function statics) ----
        bool m_ItemHandSwapped = false;
        ih::Switch m_ItemHandSwitch;
        ih::DrawWatch m_ItemHandDrawWatch;
        ih::FreeDraw m_FreeHandDraw;            // 2.0.15 only
        ih::LevelTransition m_ItemHandTransition{};   // 2.0.16
        bool m_ItemHandStartOver = false;
        bool m_ItemHandCachedObserver = true, m_ItemHandCachedAkimbo = false;   // 2.0.15
        std::uintptr_t m_HolsterGrabItem = 0u;  // 2.0.15 (F17)
        bool m_HandContactPickupEnabled = true; // 2.0.15 (s15 #4)
        bool m_DrawRequestLeft = false;
        bool m_DrawRequestPhysicalLeft = false;
        std::uint32_t m_ItemOwnerPickupSerial = 0u;
        std::uintptr_t m_ItemOwnerCarried[ih::OwnerHands::kSlots] = {};
        ih::OwnerHands m_ItemOwners;
        std::uint32_t m_ItemOwnerModSerial = 0u;
        bool m_ItemHandAdoptGrip = false, m_ItemHandAdoptHeld = false;
        bool m_ItemHandForceGripUpFrame = false, m_ItemHandFreshPress = false;
        bool m_ItemHandFreeDrawPending = false, m_ItemHandFreeDrawPrevLeft = false, m_ItemHandFreeDrawPrevHeld = false;
        std::uint64_t m_ItemHandFreeDrawMs = 0u;
        l4d2vr_grip_toggle::Toggle m_GripToggle;
        bool m_GripToggleRehold = false;
        std::uint32_t m_GripToggleHeldTag = 0u;
        bool m_WeaponGripPhysicalDown = false;
        std::uint32_t m_WeaponGripInputState = 0u, m_PistolOffhandGripState = 0u;
        std::uint32_t m_GripDrawSerial = 0u, m_BodyGripSelectionSerial = 0u, m_GripTogglePickupSerial = 0u,
            m_GripToggleAdoptSerial = 0u, m_ChestSlingTakeSerial = 0u, m_DrawLandedSerial = 0u;
        bool m_HolsterHandInOwnZone = false, m_HolsterHandOverOtherZone = false, m_HolsterHandOverWrongZone = false;
        hol::GrabFsm m_HolsterGrab;
        hol::Zone m_HolsterHoverZone[2] = { hol::Zone::None, hol::Zone::None };
        hol::BodyItems m_HolsterBodyItems{};
        std::uintptr_t m_ChestSlungWeapon = 0u;
        int m_StowedSlot = -1;
        int m_LeftHolsterRequestSlot = -1;
        bool s_LeftHolsterLatched = false;
        bool s_PrevHolsterGripDown = false;
        bool s_PrevItemGrip = false, s_PrevSupportGrip = false;   // UpdateChestSling
        int m_HolsterDrawWatchSlot = -1;
        std::uint64_t m_HolsterDrawWatchMs = 0u;
        bool m_HolsterDrawWatchHandChanged = false, m_HolsterDrawWatchPrevLeft = false,
            m_HolsterDrawWatchPrevHeld = false, m_HolsterDrawWatchPhysicalLeft = false;
        bool m_VrHandsTwoHandedGripActive = false;
        // CreateMove statics.
        l4d2vr_grip::ReleaseLatch s_weaponGripRelease;
        l4d2vr_physical::PickupIntent s_gripPickup, s_holsterDrawPickup;
        l4d2vr_pistol::Ownership s_pistolOwnership;
        l4d2vr_physical::ReservedGrip s_rightGripReservation;
        std::uintptr_t s_pendingGripAdoption = 0u, s_previousGripWeapon = 0u;
        std::uint32_t s_gripDrawSerial = 0u, s_chestSlingTakeSerial = 0u;
        std::uint64_t s_chestSlingAdoptUntilMs = 0u;
        bool s_prevGripDownForDropLog = false;
        bool s_manualInventoryThrowArmed = false, s_manualCarryThrowPhysicalAttackDown = false,
            s_manualInventoryThrowPhysicalUseDown = false;
        std::uintptr_t s_manualCarryThrowWeapon = 0u;
        // Watchdog.
        l4d2vr_control_watchdog::Watchdog m_ControlWatchdog;
        int m_DrawRequestSlot = -1;
        std::uintptr_t m_DrawRequestTag = 0u;
        std::uint64_t m_DrawRequestAtMs = 0u;
        std::uint64_t m_EmptyPrimarySinceMs = 0u;
        std::uintptr_t m_EmptyPrimarySwitchedTag = 0u;
        unsigned m_ControlWatchdogTriedSlots = 0u, m_ControlWatchdogRedeploys = 0u;
        std::uint64_t m_ViewmodelDrawnAtMs = 0u;
        // Per-physical-hand action edges (the runtime's bChanged).
        bool prevGrip[2] = { false, false };
        bool prevTrigger[2] = { false, false };

        // ---- what the harness reads ----
        std::vector<std::string>* log = nullptr;
        unsigned itemHandChanges = 0u;      // commits that moved the item hand
        unsigned drawCancels = 0u;
        unsigned stows = 0u, unstows = 0u;
        l4d2vr_invariant::Sample invariantSample{};   // what VR::UpdateOwnershipInvariants would sample this frame
        unsigned m_HolsterDrawRefusedCount = 0u;      // vr.h: 2.0.14 the 300 ms holster watch; 2.0.15 the watchdog
        unsigned refusedLogs = 0u;          // "refused by the game" / watchdog "draw refused"
        unsigned unsolicitedCommands = 0u;  // switch commands no squeeze asked for (watchdog)
        unsigned unsolicitedWhileCarrying = 0u;
        unsigned unsolicitedWhileHolding = 0u;   // ... while a hand held another usable item
        unsigned dropRequests = 0u;
        unsigned keptReleases = 0u;
        std::uintptr_t lastSelectTag = 0u;  // the item the last player draw asked for
        std::uint64_t lastSelectMs = 0u;
        bool lastSelectByFreeHandRequest = false;

        void Configure(const Config& c)
        {
            cfg = c;
            m_LeftHanded = c.leftHanded;
            m_GripReleaseDropEnabled = c.gripReleaseDropEnabled;
            m_HolsterLayout = hol::MakeLayout(c.layout);
            m_GripToggleEnabled = !c.holdGrip;
            if (c.classic)
            {
                // vr_gameplay_mode.inl:33,44-51 (the classic overlay).
                m_GripToggleEnabled = false;
                m_GripReleaseDropEnabled = false;
                m_HolsterReleaseDropEnabled = false;
                m_HolsterInstantDraw = false;
                m_HolsterGrabRequiresEmptyHand = false;
                m_AmbidextrousItemHands = false;
                m_HolsterEmptyHands = false;
                m_ChestSlingEnabled = false;
                m_DualPistolsIndependentHandsEnabled = false;
                m_HandContactPickupEnabled = false;   // 2.0.15
                physicalServer = false;
                m_HolsterLayout.pavlovHips = false;   // vr_holster.h:279-280
            }
        }

        // ---- small accessors (vr.h) ----
        bool ItemHandIsPhysicalLeft() const { return ih::ItemHandIsPhysicalLeft(m_LeftHanded, m_ItemHandSwapped); }
        // IsGameplayHandLeftPhysical: the gameplay left (free) hand is the physical
        // left controller exactly when the item hand is the physical right one.
        bool IsGameplayHandLeftPhysical(bool gameplayLeft) const { return gameplayLeft != ItemHandIsPhysicalLeft(); }
        bool ChestSlingActive() const { return m_ChestSlungWeapon != 0u; }
        int StowedSlot() const { return ChestSlingActive() ? m_StowedSlot : -1; }
        bool ClassicGameplayActive() const { return cfg.classic; }
        int ItemPhys() const { return ItemHandIsPhysicalLeft() ? 0 : 1; }
        int FreePhys() const { return 1 - ItemPhys(); }

        void Log(const char* format, ...)
        {
            if (!log) return;
            char buffer[512];
            va_list args;
            va_start(args, format);
            std::vsnprintf(buffer, sizeof(buffer), format, args);
            va_end(args);
            log->emplace_back(buffer);
        }

        // ---- geometry (the real layout; GetHolsterBodyFrame, vr_holsters.inl) ----
        hol::BodyFrame BodyFrameNow() const
        {
            hol::BodyFrame f = hol::MakeFrame(Vector(100.0f, 50.0f, 1.7f * kS), 0.0f, m_LeftHanded, kS, 1.0f);
            const Vector fwd(1.0f, 0.0f, 0.0f), right(0.0f, -1.0f, 0.0f), up(0.0f, 0.0f, 1.0f);
            hol::ApplyPavlovRoot(f, m_HolsterLayout, fwd, right, up, m_LeftHanded, -1.0f);
            return f;
        }
        Vector HandPos(const hol::BodyFrame& frame, const Inputs& in, int phys) const
        {
            // "dominant" is the configured dominant side of the body frame.
            const bool dominantHand = (phys == 1) != m_LeftHanded;
            const float side = dominantHand ? 1.0f : -1.0f;
            const Loc loc = in.loc[phys];
            switch (loc)
            {
            case Loc::Ready: return hol::ToWorld(frame, Vector(0.40f, side * 0.16f, -0.35f));
            case Loc::ArmsLength: return hol::ToWorld(frame, Vector(0.75f, side * 0.16f, -0.25f));
            case Loc::Foregrip:
            {
                // Both hands "on the other's gun" cannot be: the other one is at ready.
                Inputs otherIn = in;
                if (otherIn.loc[1 - phys] == Loc::Foregrip) otherIn.loc[1 - phys] = Loc::Ready;
                const Vector other = HandPos(frame, otherIn, 1 - phys);
                return other + frame.forward * (0.25f * kS);
            }
            default:
                return hol::ZoneCenterWorld(frame, m_HolsterLayout,
                    static_cast<hol::Zone>(static_cast<int>(loc) - static_cast<int>(Loc::Zone0)));
            }
        }

        // =====================================================================
        // vr_item_hand.inl:6-18
        void RequestItemHand(bool physicalLeft, ih::Reason reason)
        {
            if (!ih::ChangesHands(reason)) return;
            if (!m_AmbidextrousItemHands && reason != ih::Reason::Reset) return;
            if (reason == ih::Reason::SelfTest) m_ItemHandAdoptHeld = m_GripToggle.Held();
            if (reason != ih::Reason::HolsterDraw) m_ItemHandDrawWatch.Cancel();
            if (reason == ih::Reason::DrawCancel) ++drawCancels;
            if (cfg.fix15 && reason == ih::Reason::Reset) m_FreeHandDraw.Cancel();   // a5e78cd vr_item_hand.inl
            m_ItemHandSwitch.Request(ih::SwappedForPhysicalHand(m_LeftHanded, physicalLeft), reason);
        }

        // vr_item_hand.inl:28-69
        void CommitItemHandSwitch()
        {
            if (!m_AmbidextrousItemHands && m_ItemHandSwapped && !m_ItemHandSwitch.Pending())
                m_ItemHandSwitch.Request(false, ih::Reason::Reset);
            bool swapped = m_ItemHandSwapped;
            ih::Reason reason = ih::Reason::None;
            if (!m_ItemHandSwitch.Commit(swapped, reason)) return;
            m_ItemHandSwapped = swapped;
            ++itemHandChanges;
            m_VrHandsTwoHandedGripActive = false;
            m_ItemHandAdoptGrip = ih::AdoptsGrip(reason);
            m_ItemHandForceGripUpFrame = reason == ih::Reason::HolsterDraw;
            m_ItemHandFreshPress = reason == ih::Reason::HolsterDraw;
            if (reason == ih::Reason::HolsterDraw)
            {
                m_HolsterHandOverOtherZone = true;
                m_HolsterHandInOwnZone = false;
            }
            Log("[VR][ItemHand] %s: item now in the %s hand (swapped=%d)", ih::ReasonName(reason),
                ItemHandIsPhysicalLeft() ? "left" : "right", swapped ? 1 : 0);
        }

        // vr_item_hand.inl:75-82
        bool ItemHandReady(const Game& game) const
        {
            return m_AmbidextrousItemHands && game.alive && !game.Down() && !game.pinned;
        }

        // vr_item_hand.inl:85-168
        void UpdateItemHandGripTransitions(const Game& game, bool akimbo, bool gripValid, bool& gripDown,
            bool& gripJustPressed, std::uint32_t& weaponGripInputState, std::uint64_t nowMs)
        {
            const bool localPlayer = game.alive;
            if (m_ItemHandSwapped && !m_ItemHandSwitch.Pending() && (!m_AmbidextrousItemHands || (cfg.fix15 ? m_ItemHandStartOver : !localPlayer)))
                RequestItemHand(m_LeftHanded, ih::Reason::Reset);
            if (m_ItemHandForceGripUpFrame)
            {
                m_ItemHandForceGripUpFrame = false;
                gripDown = false;
                gripJustPressed = false;
                weaponGripInputState = gripValid ? 1u : 0u;
            }
            {
                const std::uintptr_t activeItem = game.GetActiveWeapon();
                if (m_ItemHandDrawWatch.Update(m_GripDrawSerial, activeItem, m_ItemHandSwitch.Pending(), nowMs))
                {
                    const bool previousLeft = m_ItemHandDrawWatch.PreviousPhysicalLeft();
                    m_ItemHandAdoptHeld = m_ItemHandDrawWatch.PreviousHeld();
                    RequestItemHand(previousLeft, ih::Reason::DrawCancel);
                    Log("[VR][ItemHand] the free-hand draw did not happen: item back to the %s hand",
                        previousLeft ? "left" : "right");
                }
            }
            if (cfg.fix15)
            {
                // 2.0.15 vr_item_hand.inl: the owner rule runs in
                // UpdateItemHandFollowsGame, before the tracking update.
                m_ItemHandCachedObserver = !localPlayer;
                m_ItemHandCachedAkimbo = akimbo;
                return;
            }
            {
                const std::uint32_t modSerial = m_BodyGripSelectionSerial + m_GripDrawSerial + m_GripTogglePickupSerial +
                    m_GripToggleAdoptSerial + m_ChestSlingTakeSerial;
                if (modSerial != m_ItemOwnerModSerial)
                {
                    m_ItemOwnerModSerial = modSerial;
                    m_ItemOwners.ModSelected(nowMs);
                }
                if (!m_AmbidextrousItemHands || !localPlayer)
                {
                    m_ItemOwners.Reset();
                }
                else
                {
                    const std::uintptr_t active = game.GetActiveWeapon();
                    const int slot = game.SlotOfTag(active);
                    const ih::OwnerHands::Decision decision = m_ItemOwners.Update(active, slot, ItemHandIsPhysicalLeft(),
                        m_LeftHanded, m_ItemHandSwitch.Pending() || m_ItemHandDrawWatch.Active() ||
                            (cfg.fix15 && m_FreeHandDraw.Active()), game.Down(), akimbo, nowMs);
                    if (decision.autoSwitch)
                    {
                        if (decision.change)
                        {
                            m_ItemHandAdoptHeld = false;
                            RequestItemHand(decision.physicalLeft, ih::Reason::AutoReturn);
                        }
                        Log("[VR][ItemHand] auto return: the game switched to slot%d; it goes to the %s hand (%s)",
                            slot + 1, decision.physicalLeft ? "left" : "right", decision.change ? "moved" : "already there");
                    }
                }
            }
        }

        // 2.0.15 vr_item_hand.inl VR::UpdateItemHandFollowsGame (before UpdateTracking).
        void UpdateItemHandFollowsGame(const Game& game, std::uint64_t nowMs)
        {
            // 2.0.16 (C8): the model stays on one map: a dead player is an observer.
            m_ItemHandStartOver = m_ItemHandTransition.Update(true, !game.alive || m_ItemHandCachedObserver, nowMs);
            const std::uintptr_t activeTag = game.GetActiveWeapon();
            const int slot = game.SlotOfTag(activeTag);
            const bool inControl = game.alive && !m_ItemHandCachedObserver && !game.Down() && !game.pinned;
            {
                std::uintptr_t carried[Game::kSlots] = {};
                for (int i = 0; i < Game::kSlots; ++i) carried[i] = game.Weapon_GetSlot(i);
                m_FreeHandDraw.Retain(carried, Game::kSlots);
                const ih::FreeDraw::Result result = m_FreeHandDraw.Update(inControl ? activeTag : 0u, nowMs);
                const ih::FreeDraw::Entry& entry = m_FreeHandDraw.Last();
                if (result == ih::FreeDraw::Result::Landed)
                {
                    m_ItemHandAdoptHeld = true;
                    RequestItemHand(entry.physicalLeft, ih::Reason::FreeHandDraw);
                    m_ItemOwners.Note(entry.slot, entry.physicalLeft, entry.target);
                    m_HolsterGrab.Reset();
                    ++m_DrawLandedSerial;   // s15b #3
                    Log("[VR][Holster] draw of slot%d landed: it goes to the %s hand", entry.slot + 1,
                        entry.physicalLeft ? "left" : "right");
                }
                else if (result == ih::FreeDraw::Result::Refused)
                {
                    m_ItemOwners.CancelModSelected();
                    const bool handsEmpty = activeTag == 0u || m_ChestSlungWeapon == activeTag;
                    if (handsEmpty && entry.physicalLeft == ItemHandIsPhysicalLeft() && m_GripToggle.Held())
                    {
                        m_GripToggle.Adopt(m_WeaponGripPhysicalDown, false);
                        m_HolsterGrab.Reset();
                    }
                    Log("[VR][Holster] draw of slot%d did not land within %d ms (active slot%d): nothing moved",
                        entry.slot + 1, static_cast<int>(ih::FreeDraw::kTimeoutMs), slot + 1);
                }
            }
            const std::uint32_t modSerial = m_BodyGripSelectionSerial + m_GripDrawSerial + m_ChestSlingTakeSerial;
            if (modSerial != m_ItemOwnerModSerial)
            {
                m_ItemOwnerModSerial = modSerial;
                m_ItemOwners.ModSelected(nowMs);
            }
            // 2.0.16 (C2): the pickup's item was not carried before the request.
            if (m_GripTogglePickupSerial != m_ItemOwnerPickupSerial)
            {
                m_ItemOwnerPickupSerial = m_GripTogglePickupSerial;
                m_ItemOwners.PickupRequested(m_ItemOwnerCarried, Game::kSlots, nowMs);
            }
            for (int i = 0; i < Game::kSlots; ++i) m_ItemOwnerCarried[i] = game.Weapon_GetSlot(i);
            if (!m_AmbidextrousItemHands || !game.alive || m_ItemHandCachedObserver)
            {
                m_ItemOwners.Reset();
                return;
            }
            const bool currentLeft = m_ItemHandSwitch.Pending()
                ? ih::ItemHandIsPhysicalLeft(m_LeftHanded, m_ItemHandSwitch.PendingTarget()) : ItemHandIsPhysicalLeft();
            const ih::OwnerHands::Decision decision = m_ItemOwners.Update(activeTag, slot, currentLeft,
                m_LeftHanded, m_ItemHandSwitch.Pending() || m_ItemHandDrawWatch.Active() || m_FreeHandDraw.Active(),
                game.Down(), m_ItemHandCachedAkimbo, nowMs);
            if (decision.autoSwitch)
            {
                if (decision.change)
                {
                    m_ItemHandAdoptHeld = false;
                    RequestItemHand(decision.physicalLeft, ih::Reason::AutoReturn);
                }
                Log("[VR][ItemHand] auto return: the game switched to slot%d; it goes to the %s hand (%s)",
                    slot + 1, decision.physicalLeft ? "left" : "right", decision.change ? "moved" : "already there");
            }
        }

        // vr_chest_sling.inl:32-47
        void StowActiveWeapon(std::uintptr_t weaponTag, int slot, const char* why)
        {
            if (weaponTag == 0u || slot < 0 || slot >= hol::kZoneCount) return;
            m_StowedSlot = slot;
            m_ChestSlungWeapon = weaponTag;
            ++stows;
            m_VrHandsTwoHandedGripActive = false;
            Log("[VR][EmptyHands] slot%d put away (%s): both hands empty", slot + 1, why ? why : "");
        }

        // vr_chest_sling.inl:156-183
        bool HandAtStowedItem(const hol::BodyFrame& frame, const Vector& hand, std::uint32_t occupiedMask,
            const hol::BodyItems* items) const
        {
            const int slot = StowedSlot();
            if (slot < 0 || slot >= hol::kZoneCount || !frame.valid) return false;
            if (slot == 0 && hol::IsSlingZone(m_HolsterLayout, hol::Zone::Primary))
            {
                Vector handle{}, foregrip{};
                hol::SlingHandle(frame, m_HolsterLayout, handle, foregrip);
                if (hol::DistanceToSegment(hand, handle, foregrip) / kS <= m_ChestSlingGrabRadiusMeters) return true;
                if (!items || (items->mask & 1u) == 0u) return false;
                const float body = hol::ItemBodyDistanceMeters(frame, m_HolsterLayout, hol::Zone::Primary,
                    hol::ItemShape::LongGun, hand);
                if (!(body <= m_HolsterLayout.itemGrabMarginMeters)) return false;
                return hol::FindZone(frame, m_HolsterLayout, hand, occupiedMask | 1u, nullptr, items) == hol::Zone::Primary;
            }
            return hol::FindZone(frame, m_HolsterLayout, hand, occupiedMask | (1u << slot), nullptr, items) ==
                static_cast<hol::Zone>(slot);
        }

        // vr_chest_sling.inl:185-199 (called at the top of ProcessInput)
        void ForgetStaleStowedWeapon(const Game& game)
        {
            if (m_ChestSlungWeapon == 0u) return;
            const std::uintptr_t active = game.GetActiveWeapon();
            const char* why = !active ? "no player" : active != m_ChestSlungWeapon ? "the active weapon changed" : nullptr;
            if (!why) return;
            m_ChestSlungWeapon = 0u;
            Log("[VR][ChestSling] cleared slot%d (%s)", m_StowedSlot + 1, why);
        }

        // vr_holsters.inl:172-191
        void RefreshHolsterBodyItems(const Game* game)
        {
            hol::BodyItems items{};
            if (game)
            {
                const std::uintptr_t active = game->GetActiveWeapon();
                const int stowed = StowedSlot();
                for (int slot = 0; slot < hol::kZoneCount; ++slot)
                {
                    const std::uintptr_t weapon = game->Weapon_GetSlot(slot);
                    if (!weapon) continue;
                    if (weapon == active && stowed != slot) continue;
                    items.mask |= 1u << slot;
                    items.shape[slot] = hol::ItemShapeForWeaponId(game->WeaponIdOf(weapon));
                }
            }
            m_HolsterBodyItems = items;
        }

        // vr_chest_sling.inl:49-91
        bool ChestSlingCatchRelease(const hol::BodyFrame& frame, const Vector& itemHand, std::uintptr_t weaponTag, int weaponId)
        {
            if (weaponTag == 0u) return false;
            l4d2vr_chest_sling::ReleaseInput in{};
            in.enabled = m_ChestSlingEnabled && m_BodyGripInventoryEnabled && m_HolsterPavlovLayoutEnabled;
            in.dropRequested = true;
            in.weaponId = weaponId;
            in.dropDistanceMeters = m_ChestSlingDropDistanceMeters;
            Vector handle{}, foregrip{};
            hol::SlingHandle(frame, m_HolsterLayout, handle, foregrip);
            in.handToSlingMeters = (itemHand - handle).Length() / kS;
            if (!hol::IsSlingZone(m_HolsterLayout, hol::Zone::Primary))
            {
                float distance = 1.0e9f;
                const bool inBack = in.enabled &&
                    hol::HandFitsZone(frame, m_HolsterLayout, hol::Zone::Primary, itemHand, distance);
                Log("[VR][ChestSling] owner squeeze weaponId=%d: %s", weaponId,
                    inBack ? "on the back" : "not caught (stays in the hand)");
                if (!inBack) return false;
                StowActiveWeapon(weaponTag, 0, "let go of the long gun: on the back");
                return true;
            }
            const l4d2vr_chest_sling::ReleaseAction action = l4d2vr_chest_sling::OnRelease(in);
            Log("[VR][ChestSling] %s weaponId=%d: %s", m_GripToggleEnabled ? "owner squeeze" : "release", weaponId,
                action == l4d2vr_chest_sling::ReleaseAction::Sling ? "slung" : "not caught (stays in the hand)");
            if (action != l4d2vr_chest_sling::ReleaseAction::Sling) return false;
            StowActiveWeapon(weaponTag, 0, "let go of the long gun: on the chest sling");
            return true;
        }

        // vr_chest_sling.inl:93-154
        bool HolsterCatchRelease(const hol::BodyFrame& frame, const Vector& itemHand, std::uintptr_t weaponTag, int weaponId)
        {
            if (weaponTag == 0u) return false;
            float handToHolster = -1.0f;
            bool sidearmOffHip = m_HolsterLayout.secondaryOffHip;
            if (m_HolsterLayout.pavlovHips)
            {
                handToHolster = hol::SidearmHipDistanceMeters(frame, m_HolsterLayout, itemHand, sidearmOffHip);
            }
            else
            {
                Vector top{}, bottom{};
                hol::HipSegment(frame, m_HolsterLayout, hol::Zone::Secondary, top, bottom);
                handToHolster = hol::DistanceToSegment(itemHand, top, bottom) / kS;
            }
            l4d2vr_chest_sling::ReleaseInput in{};
            in.enabled = m_HolsterEmptyHands && m_BodyGripInventoryEnabled && m_HolsterPavlovLayoutEnabled;
            in.dropRequested = true;
            in.weaponId = weaponId;
            in.handToSlingMeters = handToHolster;
            in.dropDistanceMeters = m_ChestSlingDropDistanceMeters;
            in.toggleGrip = m_GripToggleEnabled;
            in.putAwayReachMeters = hol::ZoneReachMeters(m_HolsterLayout, hol::Zone::Secondary);
            const l4d2vr_chest_sling::ReleaseAction action = l4d2vr_chest_sling::OnSidearmRelease(in);
            if (action == l4d2vr_chest_sling::ReleaseAction::None) return false;
            Log("[VR][EmptyHands] %s weaponId=%d: %s", in.toggleGrip ? "owner squeeze" : "release", weaponId,
                action == l4d2vr_chest_sling::ReleaseAction::Sling ? "holstered" : "not caught (stays in the hand)");
            if (action != l4d2vr_chest_sling::ReleaseAction::Sling)
            {
                if (cfg.fix15 && in.toggleGrip && handToHolster >= 0.0f && handToHolster <= 3.0f * in.putAwayReachMeters)
                    Log("[VR][Holster] put-away refused: the hand is not at the hip holster yet (the item stays in the hand)");
                return false;
            }
            if (m_HolsterLayout.pavlovHips && sidearmOffHip != m_HolsterLayout.secondaryOffHip)
                m_HolsterLayout.secondaryOffHip = sidearmOffHip;
            StowActiveWeapon(weaponTag, 1, "let go of the sidearm: back in the hip holster");
            return true;
        }

        // vr_chest_sling.inl:201-339
        void UpdateChestSling(const Game& game, bool ready, const hol::BodyFrame& frame, const Vector& leftPos,
            const Vector& rightPos, std::uint32_t occupiedMask, bool itemHandGripDown, bool itemHandClaimed)
        {
            const bool supportGrip = (m_PistolOffhandGripState & 3u) == 3u;
            const bool itemPress = itemHandGripDown && !s_PrevItemGrip;
            const bool supportPress = supportGrip && !s_PrevSupportGrip;
            s_PrevItemGrip = itemHandGripDown;
            s_PrevSupportGrip = supportGrip;
            const std::uintptr_t slung = m_ChestSlungWeapon;
            if (slung == 0u) return;
            const int stowedSlot = m_StowedSlot;
            const bool onSling = stowedSlot == 0 && hol::IsSlingZone(m_HolsterLayout, hol::Zone::Primary);
            const std::uintptr_t active = game.GetActiveWeapon();
            const bool alive = ready && game.alive;
            const bool optionOn = onSling ? (m_ChestSlingEnabled || m_HolsterEmptyHands) : m_HolsterEmptyHands;
            if (!optionOn || !alive || active != slung)
            {
                m_ChestSlungWeapon = 0u;
                Log("[VR][ChestSling] cleared slot%d (%s)", stowedSlot + 1,
                    !optionOn ? "option off" : !alive ? "not ready" : "the active weapon changed");
                return;
            }
            const hol::Zone stowedZone = static_cast<hol::Zone>(stowedSlot);
            const std::uint32_t stowedBit = 1u << stowedSlot;
            l4d2vr_chest_sling::GrabInput grab{};
            grab.pressEdge[0] = supportPress;
            grab.pressEdge[1] = itemPress;
            const hol::BodyItems* const items = &m_HolsterBodyItems;
            grab.claimed[0] = !HandAtStowedItem(frame, leftPos, occupiedMask, items) &&
                hol::FindZone(frame, m_HolsterLayout, leftPos, occupiedMask, nullptr, items) != hol::Zone::None;
            grab.claimed[1] = itemHandClaimed;
            if (onSling)
            {
                Vector handle{}, foregrip{};
                hol::SlingHandle(frame, m_HolsterLayout, handle, foregrip);
                grab.radiusMeters = m_ChestSlingGrabRadiusMeters;
                grab.toHandleMeters[0] = (leftPos - handle).Length() / kS;
                grab.toHandleMeters[1] = (rightPos - handle).Length() / kS;
                grab.toForegripMeters[0] = hol::DistanceToSegment(leftPos, handle, foregrip) / kS;
                grab.toForegripMeters[1] = hol::DistanceToSegment(rightPos, handle, foregrip) / kS;
                const Vector* const hands[2] = { &leftPos, &rightPos };
                for (int i = 0; i < 2; ++i)
                {
                    if (!(grab.toForegripMeters[i] > grab.radiusMeters) ||
                        !HandAtStowedItem(frame, *hands[i], occupiedMask, items))
                        continue;
                    const float body = hol::ItemBodyDistanceMeters(frame, m_HolsterLayout, hol::Zone::Primary,
                        hol::ItemShape::LongGun, *hands[i]);
                    grab.toForegripMeters[i] = (std::max)(0.0f, grab.radiusMeters + (std::min)(0.0f,
                        body - m_HolsterLayout.itemGrabMarginMeters));
                }
            }
            else
            {
                grab.radiusMeters = hol::ZoneReachMeters(m_HolsterLayout, stowedZone);
                auto toHolster = [&](const Vector& hand)
                {
                    float score = 1.0e9f;
                    const std::uint32_t mask = occupiedMask | stowedBit;
                    if (hol::FindZone(frame, m_HolsterLayout, hand, mask, nullptr, items, &score) != stowedZone)
                        return -1.0f;
                    return (std::max)(0.0f, grab.radiusMeters + (std::min)(0.0f, score));
                };
                grab.toHandleMeters[0] = toHolster(leftPos);
                grab.toHandleMeters[1] = toHolster(rightPos);
            }
            const int hand = l4d2vr_chest_sling::GrabHand(grab);
            if (hand < 0) return;
            m_ChestSlungWeapon = 0u;
            ++unstows;
            const bool physicalLeft = IsGameplayHandLeftPhysical(hand == 0);
            m_ItemOwners.Note(stowedSlot, physicalLeft);
            if (hand == 0)
            {
                m_ItemHandAdoptHeld = true;
                RequestItemHand(physicalLeft, ih::Reason::SlingTake);
                ++m_ChestSlingTakeSerial;
            }
            else
            {
                ++m_ChestSlingTakeSerial;
                ++m_GripToggleAdoptSerial;
            }
            Log("[VR][ChestSling] slot%d taken from the %s by the %s hand (%s)", stowedSlot + 1,
                onSling ? "sling" : "holster", physicalLeft ? "left" : "right",
                hand == 0 ? "the free hand: it is now the trigger hand" : "the trigger hand");
        }

        // vr_process_input.inl:2057-2073
        void SelectInventorySlot(Game& game, int slot, std::uint64_t nowMs, bool freeHandRequest)
        {
            const std::uintptr_t weapon = game.Weapon_GetSlot(slot);
            lastSelectTag = weapon;
            lastSelectMs = nowMs;
            lastSelectByFreeHandRequest = freeHandRequest;
            const char* const weaponClass = weapon ? hol::WeaponClassForId(game.WeaponIdOf(weapon)) : nullptr;
            if (weaponClass) game.ClientCmdUse(game.WeaponIdOf(weapon), nowMs);
            else game.ClientCmdSlot(slot, nowMs);
        }

        // =====================================================================
        // ProcessInput, in source order.
        void ProcessInput(Game& game, const Inputs& in, std::uint64_t nowMs)
        {
            const bool localPlayer = game.alive;
            const bool isObserverOrIdle = !game.alive;
            ForgetStaleStowedWeapon(game);                                   // vr_process_input.inl:94
            const hol::BodyFrame frame = BodyFrameNow();
            const int itemPhys = ItemPhys(), freePhys = FreePhys();
            const Vector rightPos = HandPos(frame, in, itemPhys);            // m_RightControllerPosAbs: the item hand
            const Vector leftPos = HandPos(frame, in, freePhys);             // m_LeftControllerPosAbs: the free hand
            const bool leftHeldPistol = false;                               // the left-held single pistol is not modelled
            const bool dualPistolsActive = m_DualPistolsIndependentHandsEnabled && game.ActiveDual();
            m_DualPistolsActive = dualPistolsActive;

            // ---- vr_process_input.inl:535-556: the item hand's grip ----
            bool rightGripValid = true;
            bool rightGripDown = in.grip[itemPhys];
            bool rightGripJustPressed = rightGripDown && !prevGrip[itemPhys];
            std::uint32_t weaponGripInputState = 1u | (rightGripDown ? 2u : 0u);

            // ---- vr_process_input.inl:604-671: toggle grip ----
            {
                const bool toggleApplies = m_GripToggleEnabled && !leftHeldPistol &&
                    (m_GripReleaseDropEnabled || m_BodyGripInventoryEnabled);
                l4d2vr_grip_toggle::Input toggleInput{};
                toggleInput.enabled = toggleApplies;
                toggleInput.active = rightGripValid;
                toggleInput.rawDown = rightGripDown;
                toggleInput.ready = localPlayer && !isObserverOrIdle && !game.Down() && !game.pinned;
                toggleInput.nowMs = nowMs;
                toggleInput.takeSerial = m_GripDrawSerial + m_GripToggleAdoptSerial;
                toggleInput.pickupSerial = m_GripTogglePickupSerial;
                toggleInput.heldItemTag = static_cast<std::uint32_t>(game.GetActiveWeapon());
                toggleInput.inOwnHolster = m_HolsterHandInOwnZone;
                toggleInput.inOtherHolster = m_HolsterHandOverOtherZone;
                m_WeaponGripPhysicalDown = rightGripValid && rightGripDown;
                if (m_ItemHandFreshPress)
                {
                    m_ItemHandFreshPress = false;
                    m_GripToggle.ExpectFreshPress();
                }
                if (m_ItemHandAdoptGrip)
                {
                    m_ItemHandAdoptGrip = false;
                    m_GripToggle.Adopt(rightGripValid && rightGripDown, toggleApplies && m_ItemHandAdoptHeld);
                }
                if (m_GripToggleRehold && toggleApplies)
                    m_GripToggle.Adopt(rightGripValid && rightGripDown, true);
                m_GripToggleRehold = false;
                const bool wasHeld = m_GripToggle.Held();
                const bool virtualDown = m_GripToggle.Update(toggleInput);
                m_GripToggleHeldTag = toggleApplies ? m_GripToggle.PinnedTag() : 0u;
                if (toggleApplies && rightGripValid)
                {
                    rightGripJustPressed = virtualDown && !wasHeld;
                    rightGripDown = virtualDown;
                    weaponGripInputState = 1u | (virtualDown ? 2u : 0u);
                }
                UpdateItemHandGripTransitions(game, leftHeldPistol || dualPistolsActive, rightGripValid, rightGripDown,
                    rightGripJustPressed, weaponGripInputState, nowMs);
            }

            // ---- vr_process_input.inl:721-826: the free hand at a holster ----
            bool offHandGripDown = in.grip[freePhys];
            bool offHandGripJustPressed = offHandGripDown && !prevGrip[freePhys];
            if (m_BodyGripInventoryEnabled && m_HolsterPavlovLayoutEnabled)
            {
                if (s_LeftHolsterLatched)
                {
                    if (!offHandGripDown) s_LeftHolsterLatched = false;
                    offHandGripDown = offHandGripJustPressed = false;
                }
                else if (offHandGripJustPressed && localPlayer && !isObserverOrIdle)
                {
                    std::uint32_t occupied = game.OccupiedMask();
                    const std::uintptr_t active = game.GetActiveWeapon();
                    const int activeSlot = game.SlotOfTag(active);
                    RefreshHolsterBodyItems(&game);
                    const hol::BodyItems* const leftItems = in.loc[freePhys] == Loc::Foregrip ? nullptr : &m_HolsterBodyItems;
                    const bool stowedNearest = m_HolsterEmptyHands && activeSlot >= 0 && ChestSlingActive() &&
                        StowedSlot() == activeSlot &&
                        HandAtStowedItem(frame, leftPos, occupied & ~(1u << activeSlot), leftItems);
                    if (m_HolsterEmptyHands && activeSlot >= 0) occupied &= ~(1u << activeSlot);
                    hol::Zone zone = stowedNearest ? hol::Zone::None :
                        hol::FindZone(frame, m_HolsterLayout, leftPos, occupied, nullptr, leftItems, nullptr,
                            m_HolsterHoverZone[0]);
                    Log("[VR][Holster] grip pressed (left): zone=%d active=slot%d", static_cast<int>(zone), activeSlot + 1);
                    if (zone != hol::Zone::None && m_HolsterGrabRequiresEmptyHand)
                    {
                        const bool leftEmpty = !leftHeldPistol && !AkimboInHands() && !m_VrHandsTwoHandedGripActive;
                        const bool itemHandEmpty = activeSlot < 0 || (ChestSlingActive() && StowedSlot() == activeSlot);
                        const char* refused = !leftEmpty ? "the hand holds something" :
                            (!m_AmbidextrousItemHands && !itemHandEmpty) ? "the item hand holds something" : nullptr;
                        if (refused)
                        {
                            Log("[VR][Holster] free hand at slot%d: no take (%s)", hol::SlotIndex(zone) + 1, refused);
                            zone = hol::Zone::None;
                        }
                    }
                    if (cfg.fix15 && zone != hol::Zone::None && m_AmbidextrousItemHands && hol::SlotIndex(zone) != activeSlot &&
                        !leftHeldPistol && !AkimboInHands() && ItemHandReady(game))
                    {
                        // a5e78cd vr_process_input.inl:803-818: send the draw now,
                        // change hands when the game has switched.
                        const bool drawLeft = IsGameplayHandLeftPhysical(true);
                        const int drawSlot = hol::SlotIndex(zone);
                        if (m_FreeHandDraw.Start(drawSlot, drawLeft, game.Weapon_GetSlot(drawSlot), nowMs))
                            m_LeftHolsterRequestSlot = drawSlot;
                        s_LeftHolsterLatched = true;
                        offHandGripDown = offHandGripJustPressed = false;
                        Log("[VR][Holster] free hand draws slot=%d into the %s hand (the held item stays until the switch lands)",
                            hol::SlotIndex(zone) + 1, drawLeft ? "left" : "right");
                    }
                    else if (zone != hol::Zone::None && m_AmbidextrousItemHands && hol::SlotIndex(zone) != activeSlot &&
                        !leftHeldPistol && !AkimboInHands() && ItemHandReady(game))
                    {
                        m_ItemHandDrawWatch.Start(m_GripDrawSerial, active, ItemHandIsPhysicalLeft(), m_GripToggle.Held(), nowMs);
                        m_ItemHandFreeDrawPending = true;
                        m_ItemHandFreeDrawMs = nowMs;
                        m_ItemHandFreeDrawPrevLeft = ItemHandIsPhysicalLeft();
                        m_ItemHandFreeDrawPrevHeld = m_GripToggle.Held();
                        RequestItemHand(IsGameplayHandLeftPhysical(true), ih::Reason::HolsterDraw);
                        s_LeftHolsterLatched = true;
                        offHandGripDown = offHandGripJustPressed = false;
                        Log("[VR][Holster] free hand draws slot=%d into the %s hand", hol::SlotIndex(zone) + 1,
                            IsGameplayHandLeftPhysical(true) ? "left" : "right");
                    }
                    else if (zone != hol::Zone::None)
                    {
                        m_LeftHolsterRequestSlot = hol::SlotIndex(zone);
                        s_LeftHolsterLatched = true;
                        offHandGripDown = offHandGripJustPressed = false;
                    }
                }
            }
            m_PistolOffhandGripState = 1u | (offHandGripDown ? 2u : 0u);

            // The foregrip (UpdateMagazineInteraction; NOT a transcription: the
            // free hand's squeeze on the held gun's foregrip toggles the
            // two-handed grip, vr_item_hand.h Ownership).
            // A second squeeze anywhere ends it (foregrip toggle, Pavlov bTwoHandToggle).
            if (offHandGripJustPressed && m_VrHandsTwoHandedGripActive)
                m_VrHandsTwoHandedGripActive = false;
            else if (offHandGripJustPressed && in.loc[freePhys] == Loc::Foregrip && game.ActiveSlot() == 0 && !ChestSlingActive())
                m_VrHandsTwoHandedGripActive = true;
            if (game.ActiveSlot() != 0 || ChestSlingActive()) m_VrHandsTwoHandedGripActive = false;

            // ---- vr_process_input.inl:1762-2137: the item hand at the holsters ----
            if (m_BodyGripInventoryEnabled && m_HolsterPavlovLayoutEnabled)
            {
                const bool gripActive = (weaponGripInputState & 1u) != 0u;
                const bool gripDown = gripActive && (weaponGripInputState & 2u) != 0u;
                const bool ready = localPlayer && !isObserverOrIdle && !game.Down() && !game.pinned;
                const std::uint32_t occupiedMask = game.OccupiedMask();
                const std::uintptr_t active = game.GetActiveWeapon();
                const int activeSlot = game.SlotOfTag(active);
                const bool frameValid = frame.valid;
                const bool activeStowed = activeSlot >= 0 && StowedSlot() == activeSlot;
                const int heldSlot = activeStowed ? -1 : activeSlot;
                const std::uint32_t drawableMask = activeSlot >= 0 ? (occupiedMask & ~(1u << activeSlot)) : occupiedMask;
                hol::GrabInput grabInput{};
                grabInput.ready = ready && frameValid;
                grabInput.gripDown = gripDown;
                grabInput.activeSlot = heldSlot;
                grabInput.occupiedMask = occupiedMask;
                grabInput.selectOnly = cfg.fix15 && ClassicGameplayActive();   // 2.0.15 (s15 #3)
                RefreshHolsterBodyItems(ready ? &game : nullptr);
                const hol::BodyItems* const rightItems = &m_HolsterBodyItems;
                const hol::BodyItems* const leftItems = in.loc[freePhys] == Loc::Foregrip ? nullptr : &m_HolsterBodyItems;
                if (frameValid)
                {
                    grabInput.handZone = hol::FindZone(frame, m_HolsterLayout, rightPos, drawableMask, nullptr, rightItems,
                        nullptr, m_HolsterHoverZone[1]);
                    if (activeStowed && grabInput.handZone != hol::Zone::None &&
                        HandAtStowedItem(frame, rightPos, drawableMask, rightItems))
                        grabInput.handZone = hol::Zone::None;
                    if (heldSlot == 1 && m_HolsterLayout.pavlovHips)
                    {
                        bool offSide = m_HolsterLayout.secondaryOffHip;
                        const float hipDistance = hol::SidearmHipDistanceMeters(frame, m_HolsterLayout, rightPos, offSide);
                        if (hipDistance <= hol::HipCapsuleReachMeters(m_HolsterLayout) &&
                            offSide != m_HolsterLayout.secondaryOffHip)
                        {
                            m_HolsterLayout.secondaryOffHip = offSide;
                            Log("[VR][Holster] sidearm holster: %s hip", offSide ? "off-hand" : "dominant");
                        }
                    }
                    const bool inOwnVolume = heldSlot >= 0 && hol::HandInHolsterVolume(frame, m_HolsterLayout,
                        static_cast<hol::Zone>(heldSlot), rightPos, occupiedMask);
                    grabInput.ownZoneUnderHand = inOwnVolume ? static_cast<hol::Zone>(heldSlot)
                        : hol::FindZone(frame, m_HolsterLayout, rightPos, 0x1Fu);
                    if (hol::OwnHolsterWins(inOwnVolume, grabInput.handZone))
                        grabInput.handZone = hol::Zone::None;
                }
                {
                    const bool carryingOther = localPlayer && activeSlot < 0 && active != 0u;
                    grabInput.handEmpty = !m_HolsterGrabRequiresEmptyHand || (heldSlot < 0 && !carryingOther);
                    if (!grabInput.handEmpty) grabInput.handZone = hol::Zone::None;
                }
                m_HolsterHoverZone[1] = grabInput.handZone;
                if (gripDown && !s_PrevHolsterGripDown)
                    Log("[VR][Holster] grip pressed (right): zone=%d active=slot%d", static_cast<int>(grabInput.handZone),
                        activeSlot + 1);
                s_PrevHolsterGripDown = gripDown;
                m_HolsterHandOverOtherZone = frameValid && grabInput.handZone != hol::Zone::None;
                m_HolsterHandInOwnZone = frameValid && heldSlot >= 0 &&
                    grabInput.ownZoneUnderHand == static_cast<hol::Zone>(heldSlot);
                m_HolsterHandOverWrongZone = frameValid && heldSlot >= 0 && grabInput.ownZoneUnderHand != hol::Zone::None &&
                    grabInput.ownZoneUnderHand != static_cast<hol::Zone>(heldSlot);
                if (cfg.fix15 && active != m_HolsterGrabItem)
                {
                    // 2.0.15 (s15 F17): a replaced item drops the stale grab hold.
                    if (m_HolsterGrab.Holding()) m_HolsterGrab.Reset();
                    m_HolsterGrabItem = active;
                }
                const hol::GrabOutput grab = m_HolsterGrab.Update(grabInput);
                UpdateChestSling(game, ready, frame, leftPos, rightPos, drawableMask, m_WeaponGripPhysicalDown,
                    grab.selectSlot >= 0 || grab.holsterTo >= 0 || grab.putAwaySlot >= 0 ||
                        grabInput.handZone != hol::Zone::None);
                {
                    // vr_process_input.inl:1937-1951 (only the hover zone of the free hand).
                    const std::uint32_t hoverMask = drawableMask | (activeStowed ? (1u << activeSlot) : 0u);
                    const bool leftFree = !m_VrHandsTwoHandedGripActive && (m_PistolOffhandGripState & 3u) != 3u;
                    if (ready && frameValid)
                    {
                        const hol::Zone zone = hol::FindZone(frame, m_HolsterLayout, leftPos, hoverMask, nullptr, leftItems,
                            nullptr, m_HolsterHoverZone[0]);
                        m_HolsterHoverZone[0] = leftFree ? zone : hol::Zone::None;
                    }
                }
                // vr_process_input.inl:2016-2039: the 300 ms draw watch (2.0.14 only;
                // 2.0.15 reports refusals through the watchdog alone).
                if (!cfg.fix15 && m_HolsterDrawWatchSlot >= 0)
                {
                    if (activeSlot == m_HolsterDrawWatchSlot)
                        m_HolsterDrawWatchSlot = -1;
                    else if (nowMs - m_HolsterDrawWatchMs > 300u)
                    {
                        Log("[VR][Holster] draw of slot%d refused by the game (active slot%d): cleared",
                            m_HolsterDrawWatchSlot + 1, activeSlot + 1);
                        ++refusedLogs;
                        ++m_HolsterDrawRefusedCount;
                        if (m_HolsterDrawWatchHandChanged && ItemHandIsPhysicalLeft() != m_HolsterDrawWatchPrevLeft &&
                            !m_ItemHandSwitch.Pending())
                        {
                            m_ItemHandAdoptHeld = m_HolsterDrawWatchPrevHeld;
                            RequestItemHand(m_HolsterDrawWatchPrevLeft, ih::Reason::DrawCancel);
                        }
                        m_HolsterDrawWatchSlot = -1;
                    }
                }
                auto watchDraw = [&](int slot, bool physicalLeft)
                {
                    const bool handChanged = m_ItemHandFreeDrawPending && nowMs - m_ItemHandFreeDrawMs < 500u;
                    m_HolsterDrawWatchHandChanged = handChanged;
                    if (handChanged)
                    {
                        m_HolsterDrawWatchPrevLeft = m_ItemHandFreeDrawPrevLeft;
                        m_HolsterDrawWatchPrevHeld = m_ItemHandFreeDrawPrevHeld;
                    }
                    m_ItemHandFreeDrawPending = false;
                    if (cfg.fix15) return;   // 2.0.15: no holster watch
                    m_HolsterDrawWatchSlot = slot;
                    m_HolsterDrawWatchMs = nowMs;
                    m_HolsterDrawWatchPhysicalLeft = physicalLeft;
                };
                if (m_LeftHolsterRequestSlot >= 0)
                {
                    const int slot = m_LeftHolsterRequestSlot;
                    m_LeftHolsterRequestSlot = -1;
                    const int target = (ready && slot == activeSlot)
                        ? ((cfg.fix15 && ClassicGameplayActive()) ? -1 : hol::GrabFsm::NextSlotAfterHolster(slot, occupiedMask))
                        : (ready ? slot : -1);
                    if (target >= 0 && target < hol::kZoneCount && target != activeSlot)
                    {
                        ++m_BodyGripSelectionSerial;
                        const bool freeDraw = cfg.fix15 && m_FreeHandDraw.Pending(game.Weapon_GetSlot(target));
                        if (cfg.fix15)
                        {
                            m_DrawRequestSlot = target;                       // NoteHolsterDrawRequest (2.0.15: every draw)
                            m_DrawRequestTag = game.Weapon_GetSlot(target);
                            m_DrawRequestAtMs = nowMs;
                            m_DrawRequestLeft = true;
                            m_DrawRequestPhysicalLeft = IsGameplayHandLeftPhysical(true);
                        }
                        SelectInventorySlot(game, target, nowMs, true);
                        watchDraw(target, freeDraw ? m_FreeHandDraw.PhysicalLeft() : IsGameplayHandLeftPhysical(false));
                        Log("[VR][Holster] off-hand %s slot=%d -> slot=%d",
                            freeDraw ? "draw" : slot == activeSlot ? "holstered" : "swap", slot + 1, target + 1);
                    }
                    else if (cfg.fix15 && m_FreeHandDraw.Active())
                    {
                        Log("[VR][Holster] free-hand draw of slot%d not sent (ready=%d active slot%d)", slot + 1,
                            ready ? 1 : 0, activeSlot + 1);
                        m_FreeHandDraw.CancelTarget(game.Weapon_GetSlot(slot));
                    }
                }
                if (grab.selectSlot >= 0 && grab.selectSlot < hol::kZoneCount)
                {
                    m_DrawRequestSlot = grab.selectSlot;                      // NoteHolsterDrawRequest
                    m_DrawRequestTag = game.Weapon_GetSlot(grab.selectSlot);
                    m_DrawRequestAtMs = nowMs;
                    m_DrawRequestLeft = false;
                    m_DrawRequestPhysicalLeft = IsGameplayHandLeftPhysical(false);
                    ++m_BodyGripSelectionSerial;
                    ++m_GripDrawSerial;
                    if (cfg.fix15) m_FreeHandDraw.Start(grab.selectSlot, ItemHandIsPhysicalLeft(), game.Weapon_GetSlot(grab.selectSlot), nowMs);
                    SelectInventorySlot(game, grab.selectSlot, nowMs, false);
                    watchDraw(grab.selectSlot, IsGameplayHandLeftPhysical(false));
                    Log("[VR][Holster] grip draw slot=%d", grab.selectSlot + 1);
                }
                if (grab.putAwaySlot >= 0 && grab.putAwaySlot == activeSlot && m_HolsterEmptyHands && localPlayer)
                {
                    StowActiveWeapon(active, activeSlot, "put away in its holster");
                    Log("[VR][Holster] holstered slot=%d -> empty hand", activeSlot + 1);
                }
                else if (grab.holsterTo >= 0 && grab.holsterTo < hol::kZoneCount)
                {
                    ++m_BodyGripSelectionSerial;
                    SelectInventorySlot(game, grab.holsterTo, nowMs, false);
                    Log("[VR][Holster] holstered slot=%d -> slot=%d", activeSlot + 1, grab.holsterTo + 1);
                }
            }
            UpdateOwnershipInvariants(game, in, nowMs);
            m_WeaponGripInputState = weaponGripInputState;
            prevGrip[0] = in.grip[0];
            prevGrip[1] = in.grip[1];
        }

        // The mirror of VR::UpdateOwnershipInvariants (vr_item_hand.inl, the audit's
        // invariant patch): the sample the DLL takes at the end of the holster block.
        void UpdateOwnershipInvariants(const Game& game, const Inputs& in, std::uint64_t nowMs)
        {
            namespace inv = l4d2vr_invariant;
            inv::Sample s{};
            const hol::BodyFrame frame = BodyFrameNow();
            const bool ready = game.alive && !game.Down() && !game.pinned;
            const std::uintptr_t active = game.GetActiveWeapon();
            const int activeSlot = game.SlotOfTag(active);
            s.nowMs = nowMs;
            s.watched = ready && frame.valid;
            s.classic = ClassicGameplayActive();
            s.activeItem = active;
            s.activeSlot = activeSlot;
            for (int slot = 0; slot < 5; ++slot) s.slotItem[slot] = game.Weapon_GetSlot(slot);
            const bool itemLeft = ItemHandIsPhysicalLeft();
            const int itemHand = itemLeft ? 0 : 1;
            s.itemHandLeft = itemLeft;
            s.stowedItem = m_ChestSlungWeapon;
            s.toggleMode = m_GripToggleEnabled;
            s.toggleHeld = m_GripToggleEnabled && m_GripToggle.Held();
            s.gripDown[itemHand] = m_WeaponGripPhysicalDown;
            s.gripDown[1 - itemHand] = in.grip[1 - itemHand];
            const bool stowed = activeSlot >= 0 && StowedSlot() == activeSlot;
            const int heldSlot = stowed ? -1 : activeSlot;
            const bool carryingOther = active != 0u && activeSlot < 0;
            s.handEmpty[itemHand] = heldSlot < 0 && !carryingOther;
            s.handEmpty[1 - itemHand] = !m_VrHandsTwoHandedGripActive && !AkimboInHands();
            if (s.watched)
            {
                std::uint32_t mask = game.OccupiedMask();
                if (heldSlot >= 0) mask &= ~(1u << heldSlot);
                const hol::BodyItems* const freeItems = in.loc[1 - itemHand] == Loc::Foregrip ? nullptr : &m_HolsterBodyItems;
                s.holsterUnderHand[itemHand] = static_cast<int>(hol::FindZone(frame, m_HolsterLayout,
                    HandPos(frame, in, itemHand), mask, nullptr, &m_HolsterBodyItems));
                s.holsterUnderHand[1 - itemHand] = static_cast<int>(hol::FindZone(frame, m_HolsterLayout,
                    HandPos(frame, in, 1 - itemHand), mask, nullptr, freeItems));
                if (cfg.fix15 && stowed)
                {
                    // 2.0.15: the stowed item nearer than any other holster is taken back.
                    const std::uint32_t others = mask & ~(1u << activeSlot);
                    if (HandAtStowedItem(frame, HandPos(frame, in, itemHand), others, &m_HolsterBodyItems))
                        s.holsterUnderHand[itemHand] = activeSlot;
                    if (HandAtStowedItem(frame, HandPos(frame, in, 1 - itemHand), others, freeItems))
                        s.holsterUnderHand[1 - itemHand] = activeSlot;
                }
            }
            s.inOwnHolster = m_HolsterHandInOwnZone;
            s.refusedCount = m_HolsterDrawRefusedCount;
            s.stowCount = stows;
            s.takeCount = unstows;
            s.dropSendCount = dropRequests;
            invariantSample = s;
        }

        // =====================================================================
        // vr_hand_vr_bridge.cpp:11958-12160
        void UpdateControlWatchdog(Game& game, std::uint64_t now)
        {
            namespace wd = l4d2vr_control_watchdog;
            const bool player = game.alive;
            wd::Sample s{};
            s.inGame = true;
            s.alive = game.alive;
            s.firstPerson = true;
            s.incapacitated = game.Down();
            s.ledge = game.ledge;
            s.controlledBySI = game.pinned;
            const std::uintptr_t activeTag = game.GetActiveWeapon();
            s.hasActiveWeapon = activeTag != 0u;
            s.handsStowed = activeTag != 0u && m_ChestSlungWeapon == activeTag;
            if (cfg.fix15) s.carryingProp = activeTag != 0u && !hol::WeaponClassForId(game.WeaponIdOf(activeTag));   // F12
            // m_ViewmodelDrawnAtMs: stamped by the render path. A carried prop does
            // not stamp it (s15 log 22:51:38: "no viewmodel (hands) drawn for 8.1 s
            // with weaponId=16 held").
            if (activeTag != 0u && !game.CarriedPropActive() && !s.handsStowed)
                m_ViewmodelDrawnAtMs = now;
            s.msSinceViewmodelDrawn = m_ViewmodelDrawnAtMs == 0u || now < m_ViewmodelDrawnAtMs ? 0u : now - m_ViewmodelDrawnAtMs;
            s.gateBits = 0u;
            s.controlReady = true;
            if (cfg.fix15 && m_DrawRequestSlot >= 0 && game.Weapon_GetSlot(m_DrawRequestSlot) != m_DrawRequestTag)
                m_DrawRequestSlot = -1;   // 2.0.15: the item is gone: no refusal
            s.drawPending = m_DrawRequestSlot >= 0 && m_DrawRequestAtMs != 0u;
            s.msSinceDrawRequest = s.drawPending && now >= m_DrawRequestAtMs ? now - m_DrawRequestAtMs : 0u;
            s.drawArrived = s.drawPending && m_DrawRequestTag != 0u && activeTag == m_DrawRequestTag;
            if (s.drawArrived || (s.drawPending && s.msSinceDrawRequest > 5000u))
                m_DrawRequestSlot = -1;

            // vr_hand_vr_bridge.cpp:11998-12031: the empty-primary auto-switch.
            const bool heldPrimary = player && activeTag != 0u && s.alive && !s.incapacitated && !s.ledge && !s.controlledBySI &&
                !ClassicGameplayActive() && game.Weapon_GetSlot(0) == activeTag && (!cfg.fix15 || !s.handsStowed);
            if (cfg.fix15 && !heldPrimary) m_EmptyPrimarySinceMs = 0u;   // F13
            if (heldPrimary)
            {
                const Entity* const e = game.Find(activeTag);
                const int clip = e ? e->clip : -1, reserve = e ? e->reserve : -1;
                const bool dry = clip == 0 && reserve == 0;
                if (!dry)
                {
                    m_EmptyPrimarySinceMs = 0u;
                    if (m_EmptyPrimarySwitchedTag == activeTag && (clip > 0 || reserve > 0)) m_EmptyPrimarySwitchedTag = 0u;
                }
                else if (m_EmptyPrimarySwitchedTag != activeTag)
                {
                    if (m_EmptyPrimarySinceMs == 0u) m_EmptyPrimarySinceMs = now;
                    const std::uintptr_t secondary = game.Weapon_GetSlot(1);
                    const char* const cls = secondary ? hol::WeaponClassForId(game.WeaponIdOf(secondary)) : nullptr;
                    if (now - m_EmptyPrimarySinceMs >= 400u && cls)
                    {
                        Unsolicited(game);
                        game.ClientCmdUse(game.WeaponIdOf(secondary), now);
                        m_EmptyPrimarySwitchedTag = activeTag;
                        Log("[VR][Watchdog] long gun weaponId=%d is out of ammo (clip 0, reserve 0): switched to the secondary %s",
                            game.WeaponIdOf(activeTag), cls);
                    }
                }
            }

            const wd::Result r = m_ControlWatchdog.Update(s, now);
            if (s.hasActiveWeapon) m_ControlWatchdogTriedSlots = 0u;
            if ((r.cleared & wd::kNoViewmodel) != 0u) m_ControlWatchdogRedeploys = 0u;
            if (!r.recover) return;
            if (cfg.fix15 && (r.recover & wd::kDrawRefused) != 0u)
            {
                // 2.0.15 vr_hand_vr_bridge.cpp: the one refusal report (Physical and
                // Classic), the owner window disarmed (F14), the secondary only into
                // empty hands (F16).
                const std::uintptr_t requested = m_DrawRequestSlot >= 0 ? game.Weapon_GetSlot(m_DrawRequestSlot) : 0u;
                const Entity* const e = game.Find(requested);
                const int clip = e ? e->clip : -1, reserve = e ? e->reserve : -1;
                const bool outOfAmmo = e && l4d2vr_reload_rules::DrawRefusedOutOfAmmo(e->weaponId, clip, reserve, false);
                ++refusedLogs;
                ++m_HolsterDrawRefusedCount;
                Log("[VR][Watchdog] draw refused: slot%d was not deployed by the game within %d ms (clip %d reserve %d%s)",
                    m_DrawRequestSlot + 1, static_cast<int>(wd::kDrawRefusedMs), clip, reserve, outOfAmmo ? ": out of ammo" : "");
                m_ItemOwners.CancelModSelected();
                const bool handsEmpty = activeTag == 0u || s.handsStowed;
                bool substituted = false;
                if (outOfAmmo && m_DrawRequestSlot == 0 && player && handsEmpty && !ClassicGameplayActive())
                {
                    const std::uintptr_t secondary = game.Weapon_GetSlot(1);
                    const char* const cls = secondary ? hol::WeaponClassForId(game.WeaponIdOf(secondary)) : nullptr;
                    if (cls && secondary != activeTag)
                    {
                        Unsolicited(game);
                        game.ClientCmdUse(game.WeaponIdOf(secondary), now);
                        // 2.0.16 (C1): that hand's own draw.
                        if (m_AmbidextrousItemHands) m_FreeHandDraw.Start(1, m_DrawRequestPhysicalLeft, secondary, now);
                        m_DrawRequestSlot = 1;
                        m_DrawRequestTag = secondary;
                        m_DrawRequestAtMs = now;
                        substituted = true;
                        Log("[VR][Watchdog] empty long gun refused: drew the secondary %s instead (%s hand)", cls,
                            m_DrawRequestPhysicalLeft ? "left" : "right");
                    }
                }
                if (!substituted) m_DrawRequestSlot = -1;
            }
            if (ClassicGameplayActive()) return;
            if ((r.recover & wd::kNoActiveWeapon) != 0u && player)
            {
                const unsigned occupied = game.OccupiedMask();
                const int slot = wd::PickRecoverySlot(occupied, m_ControlWatchdogTriedSlots);
                if (slot >= 0)
                {
                    m_ControlWatchdogTriedSlots |= 1u << slot;
                    Unsolicited(game);
                    game.ClientCmdUse(game.WeaponIdOf(game.Weapon_GetSlot(slot)), now);
                }
                Log("[VR][Watchdog] stuck gate: no-active-weapon (inventory 0x%X): deploying slot%d", occupied, slot + 1);
            }
            if ((r.recover & wd::kNoViewmodel) != 0u && activeTag != 0u)
            {
                const int id = game.WeaponIdOf(activeTag);
                const char* cls = m_ControlWatchdogRedeploys++ == 0u ? hol::WeaponClassForId(id) : nullptr;
                if (cls)
                {
                    Unsolicited(game);
                    game.ClientCmdUse(id, now);
                }
                Log("[VR][Watchdog] stuck gate: no viewmodel (hands) drawn with weaponId=%d held: %s", id,
                    cls ? "deployed it again" : "logged only");
            }
            if (!cfg.fix15 && (r.recover & wd::kDrawRefused) != 0u)
            {
                const std::uintptr_t requested = m_DrawRequestSlot >= 0 ? game.Weapon_GetSlot(m_DrawRequestSlot) : 0u;
                const Entity* const e = game.Find(requested);
                const int clip = e ? e->clip : -1, reserve = e ? e->reserve : -1;
                ++refusedLogs;
                Log("[VR][Watchdog] draw refused: slot%d was not deployed by the game within 300 ms (clip %d reserve %d%s)",
                    m_DrawRequestSlot + 1, clip, reserve, clip == 0 && reserve == 0 ? ": no ammo" : "");
                if (clip == 0 && reserve == 0 && m_DrawRequestSlot == 0 && player && !ClassicGameplayActive())
                {
                    const std::uintptr_t secondary = game.Weapon_GetSlot(1);
                    const char* const cls = secondary ? hol::WeaponClassForId(game.WeaponIdOf(secondary)) : nullptr;
                    if (cls && secondary != activeTag)
                    {
                        Unsolicited(game);
                        game.ClientCmdUse(game.WeaponIdOf(secondary), now);
                        Log("[VR][Watchdog] empty long gun refused: drew the secondary %s instead", cls);
                    }
                }
                m_DrawRequestSlot = -1;
            }
        }
        void Unsolicited(const Game& game)
        {
            ++unsolicitedCommands;
            if (game.CarriedPropActive()) ++unsolicitedWhileCarrying;
            // An item in a hand that is not the dry primary itself.
            const std::uintptr_t active = game.GetActiveWeapon();
            const Entity* const e = game.Find(active);
            const bool dryPrimary = e && game.SlotOfTag(active) == 0 && e->clip == 0 && e->reserve == 0;
            if (active != 0u && !ChestSlingActive() && !dryPrimary && !game.CarriedPropActive())
                ++unsolicitedWhileHolding;
        }

        // =====================================================================
        // hooks_createmove.inl:1201-1726 (the grip pickup / release block and
        // the Use + trigger inventory throw).
        void CreateMove(Game& game, const Inputs& in, std::uint64_t nowMs)
        {
            UpdateControlWatchdog(game, nowMs);                                // hooks_createmove.inl:218
            const hol::BodyFrame frame = BodyFrameNow();
            const Vector rightPos = HandPos(frame, in, ItemPhys());
            const std::uintptr_t activeWeaponTag = game.GetActiveWeapon();
            const int activeWeaponId = game.WeaponIdOf(activeWeaponTag);
            const bool carriedProp = game.CarriedPropActive();
            const bool inventoryItem = !carriedProp && activeWeaponTag != 0u;   // every slot item needs the custom drop
            const bool gameplay = game.alive;
            const bool physicalAttackDown = in.trigger[ItemPhys()];
            const bool physicalUseDown = in.use;
            const bool manualThrowInputActive = physicalServer && (carriedProp || inventoryItem);
            const bool weaponGripActionActive = (m_WeaponGripInputState & 1u) != 0u;
            const bool weaponGripDown = (m_WeaponGripInputState & 2u) != 0u;
            const std::uint32_t gripNowMs = static_cast<std::uint32_t>(nowMs);
            const bool holsterGripHoldMode = m_HolsterReleaseDropEnabled && m_BodyGripInventoryEnabled &&
                m_HolsterPavlovLayoutEnabled;
            const bool gripPickupEligible = gameplay && (m_GripReleaseDropEnabled || holsterGripHoldMode) && physicalServer &&
                !game.Down() && !game.pinned;
            // 2.0.15 (s15 #4, s15b #1): only the item hand's contact pickup follows HandContactPickupEnabled.
            const bool contactPickupEligible = gripPickupEligible || (gameplay && physicalServer && !game.Down() && !game.pinned &&
                cfg.fix15 && m_HandContactPickupEnabled);
            const bool pistolInventorySession = gameplay && inventoryItem && m_DualPistolsIndependentHandsEnabled &&
                activeWeaponId == kPistol;
            const bool pistolGripMode = pistolInventorySession && gripPickupEligible && manualThrowInputActive;
            const bool nativeDual = pistolInventorySession && game.ActiveDual();
            s_pistolOwnership.Observe(pistolInventorySession, activeWeaponTag, nativeDual, gripNowMs);
            // The dual trigger router (2.0.16, G1): not for pistols on the hip.
            m_DualTriggerRouterEligible = nativeDual && !ChestSlingActive();
            const std::uint32_t leftGrip = m_PistolOffhandGripState;
            const bool rightPickupAllowed = s_rightGripReservation.AllowPickup(contactPickupEligible, weaponGripActionActive,
                weaponGripDown, false, 0u);
            const bool holsterDrawEligible = gameplay && gripPickupEligible;
            if (m_GripDrawSerial != s_gripDrawSerial)
            {
                s_gripDrawSerial = m_GripDrawSerial;
                if (holsterDrawEligible && weaponGripActionActive && weaponGripDown)
                    s_holsterDrawPickup.Begin(gripNowMs, s_previousGripWeapon, 1500u);
            }
            if ((s_holsterDrawPickup.Update(holsterDrawEligible, weaponGripActionActive, weaponGripDown, false, gripNowMs,
                    activeWeaponTag) & l4d2vr_physical::PickupIntent::AdoptWeapon) != 0u)
                s_pendingGripAdoption = activeWeaponTag;
            const bool itemHandEmptyForPickup = !cfg.fix15 || !m_HolsterGrabRequiresEmptyHand || activeWeaponTag == 0u ||
                m_ChestSlungWeapon == activeWeaponTag;   // s15 #4
            const unsigned pickupResult = s_gripPickup.Update(rightPickupAllowed && itemHandEmptyForPickup, weaponGripActionActive, weaponGripDown,
                false, gripNowMs, activeWeaponTag);   // contact pickup: no world items in the model
            if ((pickupResult & l4d2vr_physical::PickupIntent::AdoptWeapon) != 0u)
            {
                s_pendingGripAdoption = activeWeaponTag;
                ++m_GripToggleAdoptSerial;
            }
            s_previousGripWeapon = activeWeaponTag;

            const bool firearmOrMelee = SlotForWeaponId(activeWeaponId) == 0 || SlotForWeaponId(activeWeaponId) == 1;
            const bool gripDropEligible = physicalServer && gameplay && (m_GripReleaseDropEnabled || holsterGripHoldMode) &&
                manualThrowInputActive && inventoryItem && !game.Down() && !game.pinned &&
                l4d2vr_grip::CanReleaseInventoryItem(firearmOrMelee, physicalAttackDown, s_manualCarryThrowPhysicalAttackDown,
                    physicalUseDown, s_manualInventoryThrowArmed);
            const bool gripDropHere = !m_HolsterHandInOwnZone && !m_HolsterHandOverOtherZone;
            const std::uint32_t takeSerial = m_ChestSlingTakeSerial + (cfg.fix15 ? m_DrawLandedSerial : 0u);
            if (takeSerial != s_chestSlingTakeSerial)
            {
                s_chestSlingTakeSerial = takeSerial;
                s_chestSlingAdoptUntilMs = nowMs + 800u;
            }
            if (s_chestSlingAdoptUntilMs != 0u && nowMs < s_chestSlingAdoptUntilMs && weaponGripActionActive && weaponGripDown)
            {
                s_pendingGripAdoption = activeWeaponTag;
                s_chestSlingAdoptUntilMs = 0u;
            }
            else if (s_chestSlingAdoptUntilMs != 0u && nowMs >= s_chestSlingAdoptUntilMs)
            {
                s_chestSlingAdoptUntilMs = 0u;
            }
            if (!weaponGripActionActive || !weaponGripDown || s_pendingGripAdoption != activeWeaponTag)
                s_pendingGripAdoption = 0u;
            if (gripDropEligible && s_pendingGripAdoption != 0u)
            {
                s_weaponGripRelease.AdoptWeapon(activeWeaponTag);
                if (pistolGripMode) s_pistolOwnership.AdoptPickup(l4d2vr_dual::Hand::Right);
                s_pendingGripAdoption = 0u;
                Log("[VR][GripPickup] confirmed weaponId=%d; held grip adopted", activeWeaponId);
            }
            if (gripDropEligible && !pistolGripMode && !s_weaponGripRelease.Owns() && m_GripToggleHeldTag != 0u &&
                m_GripToggleHeldTag == static_cast<std::uint32_t>(activeWeaponTag) && weaponGripActionActive && weaponGripDown)
                s_weaponGripRelease.AdoptWeapon(activeWeaponTag);
            const bool gripOwnedBeforeRelease = s_weaponGripRelease.Owns() ||
                (pistolGripMode && s_pistolOwnership.Owns(l4d2vr_dual::Hand::Right));
            l4d2vr_dual::Hand pistolDropHand = pistolGripMode && gripDropEligible
                ? s_pistolOwnership.Release(weaponGripActionActive, weaponGripDown, (leftGrip & 1u) != 0u,
                    (leftGrip & 2u) != 0u, gripNowMs, 0u, 0u, gripDropHere)
                : l4d2vr_dual::Hand::None;
            const bool gripReleaseRequested = s_weaponGripRelease.Update(gripDropEligible && !pistolGripMode,
                weaponGripActionActive, weaponGripDown, activeWeaponTag, 0u, gripDropHere) ||
                pistolDropHand != l4d2vr_dual::Hand::None;
            const bool alreadyStowed = gripReleaseRequested && ChestSlingActive();
            const bool sidearmCaught = gripReleaseRequested && !alreadyStowed && pistolDropHand == l4d2vr_dual::Hand::Right &&
                !nativeDual && HolsterCatchRelease(frame, rightPos, activeWeaponTag, activeWeaponId);
            if (sidearmCaught) pistolDropHand = l4d2vr_dual::Hand::None;
            const bool slingCaught = alreadyStowed || sidearmCaught || (gripReleaseRequested &&
                pistolDropHand == l4d2vr_dual::Hand::None && !carriedProp &&
                (l4d2vr_chest_sling::IsLongGun(activeWeaponId)
                    ? ChestSlingCatchRelease(frame, rightPos, activeWeaponTag, activeWeaponId)
                    : HolsterCatchRelease(frame, rightPos, activeWeaponTag, activeWeaponId)));
            const bool gripDropRequested = gripReleaseRequested && !slingCaught;
            // hooks_createmove.inl:1547-1573 (vr_drop_policy.h).
            l4d2vr_drop::ReleaseInput dropInput{};
            dropInput.released = gripDropRequested;
            dropInput.weaponId = pistolDropHand != l4d2vr_dual::Hand::None ? static_cast<int>(kPistol) : activeWeaponId;
            dropInput.thrown = false;   // hand throws are not modelled
            dropInput.carriedProp = carriedProp;
            dropInput.deliberateDrop = false;
            const l4d2vr_drop::Outcome dropOutcome = l4d2vr_drop::Resolve(dropInput);
            const bool gripDropSend = dropOutcome == l4d2vr_drop::Outcome::Drop;
            if (dropOutcome == l4d2vr_drop::Outcome::Keep)
            {
                if (pistolDropHand != l4d2vr_dual::Hand::None) s_pistolOwnership.AdoptPickup(pistolDropHand);
                else s_weaponGripRelease.ReclaimWeapon(activeWeaponTag);
                if (pistolDropHand != l4d2vr_dual::Hand::Left) m_GripToggleRehold = true;
                ++keptReleases;
                Log("[VR][GripDrop] release away from a holster weaponId=%d hand=item: kept in the hand (dropping is off)",
                    activeWeaponId);
            }
            if (gripDropSend)
            {
                ++dropRequests;
                game.ClientRequestDropActive(nowMs);
            }
            {
                const bool gripDownNow = weaponGripActionActive && weaponGripDown;
                if (s_prevGripDownForDropLog && !gripDownNow && (holsterGripHoldMode || m_GripReleaseDropEnabled))
                    Log("[VR][GripDrop] release: drop=%d owned=%d eligible=%d weaponId=%d", gripDropSend ? 1 : 0,
                        gripOwnedBeforeRelease ? 1 : 0, gripDropEligible ? 1 : 0, activeWeaponId);
                s_prevGripDownForDropLog = gripDownNow;
            }
            // hooks_createmove.inl:1622-1726: carried props and the Use + trigger
            // inventory throw.
            if (!manualThrowInputActive)
            {
                s_manualCarryThrowWeapon = 0u;
                s_manualCarryThrowPhysicalAttackDown = physicalAttackDown;
                s_manualInventoryThrowPhysicalUseDown = physicalUseDown;
                s_manualInventoryThrowArmed = false;
            }
            else
            {
                if (activeWeaponTag != s_manualCarryThrowWeapon)
                {
                    s_manualCarryThrowWeapon = activeWeaponTag;
                    s_manualCarryThrowPhysicalAttackDown = physicalAttackDown;
                    s_manualInventoryThrowPhysicalUseDown = physicalUseDown;
                    s_manualInventoryThrowArmed = false;
                }
                if (carriedProp)
                {
                    s_manualInventoryThrowArmed = false;
                    if (!physicalAttackDown && s_manualCarryThrowPhysicalAttackDown)
                    {
                        Log("[VR][ManualCarryThrow] client release weaponId=%d", activeWeaponId);
                        game.ThrowCarried(nowMs);
                    }
                }
                else
                {
                    const bool triggerPressedAfterUse = physicalAttackDown && !s_manualCarryThrowPhysicalAttackDown &&
                        physicalUseDown && s_manualInventoryThrowPhysicalUseDown;
                    if (!gripDropSend && !s_manualInventoryThrowArmed && triggerPressedAfterUse &&
                        (!cfg.fix15 || l4d2vr_drop::InventoryThrowEnabled()))   // 2.0.15 (s15 F2)
                        s_manualInventoryThrowArmed = true;
                    if (s_manualInventoryThrowArmed && !physicalAttackDown && s_manualCarryThrowPhysicalAttackDown)
                    {
                        Log("[VR][ManualInventoryThrow] client release weaponId=%d", activeWeaponId);
                        ++dropRequests;
                        game.ClientRequestDropActive(nowMs);
                        s_manualInventoryThrowArmed = false;
                    }
                }
                s_manualCarryThrowPhysicalAttackDown = physicalAttackDown;
                s_manualInventoryThrowPhysicalUseDown = physicalUseDown;
            }
            prevTrigger[0] = in.trigger[0];
            prevTrigger[1] = in.trigger[1];
        }

        // One rendered frame, in the DLL's order: the hand change requested last
        // frame is applied at the start of the tracking update, then the input,
        // then CreateMove.
        void Step(Game& game, const Inputs& in, std::uint64_t nowMs)
        {
            game.Tick(nowMs);
            if (cfg.fix15) UpdateItemHandFollowsGame(game, nowMs);   // 2.0.15 vr_lifecycle_update.inl (s15 F10)
            CommitItemHandSwitch();
            ProcessInput(game, in, nowMs);
            CreateMove(game, in, nowMs);
        }
    };
}
