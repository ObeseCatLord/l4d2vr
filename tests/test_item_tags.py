"""2.0.16 (review 2.0.15 C6): the ownership code names an item by VR::ItemTag.

A raw weapon address compared with a tag never matches: one leftover
(ReadGripGameplaySession) made the grip forget the item it held on every
command. No weapon address may be turned into an integer in this code.
"""
import os
import re
import unittest

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "L4D2VR"))
FILES = ["hooks.cpp", "vr/vr_item_hand.inl", "vr/vr_chest_sling.inl", "vr/vr_process_input.inl", "vr/vr_holsters.inl",
         "vr/vr_selftest.inl", "vr/vr_selftest_sling.inl"]
RAW = re.compile(r"reinterpret_cast<(?:std::)?uintptr_t>\(\s*(?:active\b|(?:\w+->)?(?:GetActiveWeapon|Weapon_GetSlot)\()")


class ItemTags(unittest.TestCase):
    def read(self, name):
        with open(os.path.join(ROOT, name), encoding="utf-8", errors="replace") as f:
            return f.read()

    def test_no_raw_weapon_address(self):
        for name in FILES:
            text = self.read(name)
            for m in RAW.finditer(text):
                line = text.count("\n", 0, m.start()) + 1
                # Reading a field of the weapon is not naming it.
                if re.match(r"[^;\n]*\)\s*\+", text[m.start():]):
                    continue
                self.fail(f"{name}:{line}: use VR::ItemTag: {m.group(0)}")

    def test_the_grip_latch_gets_tags(self):
        text = self.read("hooks/hooks_createmove.inl")
        self.assertIn("const uintptr_t activeWeaponTag = VR::ItemTag(activeWeapon);", text)
        self.assertIn("s_weaponGripRelease.ObserveSession(session.gameplay, session.itemTag);", text)
        hooks = self.read("hooks.cpp")
        self.assertIn("state.itemTag = VR::ItemTag(activeWeapon);", hooks)
        # Shot poses and muzzles are keyed by the address.
        self.assertIn("state.weapon = reinterpret_cast<uintptr_t>(activeWeapon);", hooks)


if __name__ == "__main__":
    unittest.main()
