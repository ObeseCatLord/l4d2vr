#!/usr/bin/env python3
"""Audit s15: the ownership glue the composed harness mirrors has not changed.

tests/ownership_sim/glue_model.h transcribes the parts of the DLL that join
the std-only ownership headers (they live in translation units that only build
with MSVC). A transcription drifts silently, so every mirrored source block is
fingerprinted here. When this test fails:

  1. read the diff of the named block,
  2. bring tests/ownership_sim/glue_model.h in line with it,
  3. run vr_ownership_composed_tests (the calibration replays must still match
     the s15 field log; update tests/ownership_sim/known_violations.inc),
  4. run this script with --update to record the new fingerprints.

A block is the text from the first line containing `start` to the first later
line containing `end` (both included), whitespace-normalised.
"""
import hashlib
import json
import os
import sys

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
STORE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "ownership_sim", "glue_fingerprints.json")

# (name, file, start, end, mirrored by)
BLOCKS = [
    ("item hand: request, commit, ready, grip transitions", "L4D2VR/vr/vr_item_hand.inl",
     "void VR::RequestItemHand(", "// Since 2.0.6 letting go never moves the item to the hand on the foregrip",
     "Mod::RequestItemHand, CommitItemHandSwitch, ItemHandReady, UpdateItemHandGripTransitions"),
    ("process input: toggle grip", "L4D2VR/vr/vr_process_input.inl",
     "// Toggle grips: one firm squeeze takes an item and keeps it", "bool primaryAttackJustPressed = false;",
     "Mod::ProcessInput (toggle grip)"),
    ("process input: the free hand at a holster", "L4D2VR/vr/vr_process_input.inl",
     "vr::InputDigitalActionData_t offHandGripData{};", "const bool leftPistolPickup =",
     "Mod::ProcessInput (free hand)"),
    ("process input: the item hand at the holsters", "L4D2VR/vr/vr_process_input.inl",
     "const bool activeStowed = activeSlot >= 0 && StowedSlot() == activeSlot;",
     "UpdateHolsterRenderSnapshot(ready ? localPlayer : nullptr, activeSlot);",
     "Mod::ProcessInput (holster block), SelectInventorySlot"),
    ("chest sling and empty hands", "L4D2VR/vr/vr_chest_sling.inl",
     "void VR::StowActiveWeapon(", "the free hand: it is now the trigger hand",
     "Mod::StowActiveWeapon, ChestSlingCatchRelease, HolsterCatchRelease, HandAtStowedItem, ForgetStaleStowedWeapon, UpdateChestSling"),
    ("holster body items", "L4D2VR/vr/vr_holsters.inl",
     "void VR::RefreshHolsterBodyItems(", "m_HolsterBodyItems = items;", "Mod::RefreshHolsterBodyItems"),
    ("control watchdog and the empty-primary switch", "L4D2VR/vr_hands/vr_hand_vr_bridge.cpp",
     "void VR::UpdateControlWatchdog(", "bool VR::GetMagazineHandPullVolume(", "Mod::UpdateControlWatchdog"),
    ("create move: grip pickup / release, drop policy, Use + trigger throw", "L4D2VR/hooks/hooks_createmove.inl",
     "const bool manualThrowInputActive =", "cmd->buttons = static_cast<int>(carryButtons);", "Mod::CreateMove"),
    ("classic overrides of the ownership flags", "L4D2VR/vr/vr_gameplay_mode.inl",
     '{ "GripToggle", &VR::m_GripToggleEnabled, false },', '{ "ChestSlingEnabled", &VR::m_ChestSlingEnabled, false },',
     "Mod::Configure"),
    ("the hand follows the game (2.0.15)", "L4D2VR/vr/vr_item_hand.inl",
     "void VR::UpdateItemHandFollowsGame()", "// Audit s15: always-on, log-only ownership invariants",
     "Mod::UpdateItemHandFollowsGame"),
    ("its call before the tracking update (2.0.15)", "L4D2VR/vr/vr_lifecycle_update.inl",
     "UpdateItemHandFollowsGame();", "UpdateTracking();", "Mod::Step"),
    ("the invariant sampling", "L4D2VR/vr/vr_item_hand.inl",
     "void VR::UpdateOwnershipInvariants(", "m_OwnershipInvariants.Update(", "Mod::UpdateOwnershipInvariants"),
]


def block_text(path, start, end):
    with open(os.path.join(ROOT, path), encoding="utf-8", errors="replace") as f:
        lines = f.read().splitlines()
    first = next((i for i, line in enumerate(lines) if start in line), None)
    if first is None:
        return None
    last = next((i for i in range(first, len(lines)) if end in lines[i]), None)
    if last is None:
        return None
    return "\n".join(" ".join(line.split()) for line in lines[first:last + 1])


def main():
    update = "--update" in sys.argv
    current = {}
    missing = []
    for name, path, start, end, _ in BLOCKS:
        text = block_text(path, start, end)
        if text is None:
            missing.append(f"{name}: anchors not found in {path}")
            continue
        current[name] = hashlib.sha256(text.encode("utf-8")).hexdigest()
    if update:
        if missing:
            print("\n".join("MISSING " + m for m in missing))
            return 1
        with open(STORE, "w", encoding="utf-8") as f:
            json.dump(current, f, indent=2, sort_keys=True)
            f.write("\n")
        print(f"recorded {len(current)} glue fingerprints")
        return 0
    with open(STORE, encoding="utf-8") as f:
        recorded = json.load(f)
    failures = list(missing)
    for name, path, _, _, mirror in BLOCKS:
        if name in current and recorded.get(name) != current[name]:
            failures.append(f"{name} ({path}) changed: bring {mirror} in tests/ownership_sim/glue_model.h in line, "
                            f"rerun vr_ownership_composed_tests, then run this script with --update")
    if failures:
        print("\n".join("FAIL " + f for f in failures))
        return 1
    print(f"ownership glue fingerprints: {len(current)} blocks unchanged")
    return 0


if __name__ == "__main__":
    sys.exit(main())
