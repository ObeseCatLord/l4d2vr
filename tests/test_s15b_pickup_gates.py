"""2.0.15 (s15b #1): a Use pickup stays vanilla. Only the item hand's contact
pickup follows HandContactPickupEnabled; the off hand's akimbo pistol pickup
and the server-side pistol pickup ammo merge keep the 2.0.14 gate
(GripReleaseDropEnabled). In the s15b run, opening them for every physical Use
turned magnum pickups into dual pistols."""
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1] / 'L4D2VR'
MISC = (ROOT / 'hooks' / 'hooks_misc.inl').read_text(encoding='utf-8', errors='replace')
MOVE = (ROOT / 'hooks' / 'hooks_createmove.inl').read_text(encoding='utf-8', errors='replace')
INPUT = (ROOT / 'vr' / 'vr_process_input.inl').read_text(encoding='utf-8', errors='replace')


def body(text, start, length=1500):
    i = text.index(start)
    return text[i:i + length]


class PickupGates(unittest.TestCase):
    def test_server_pistol_ammo_merge_keeps_the_old_gate(self):
        b = body(MISC, 'static void BeginPistolPickupAmmo(')
        self.assertIn('m_GripReleaseDropEnabled', b)
        self.assertNotIn('HandContactPickupActive', b)

    def test_left_contact_offer_keeps_the_old_gate(self):
        for start in ('static bool GripPickupCandidateTouchesHand(', 'static C_BaseEntity* RefreshGripPickupContact('):
            b = body(MISC, start, 600)
            self.assertRegex(b, r'left \? vr->m_GripReleaseDropEnabled : vr->HandContactPickupActive\(\)')

    def test_left_pistol_pickup_keeps_the_old_gate(self):
        b = body(INPUT, 'const bool leftPistolPickup =', 200)
        self.assertIn('m_GripReleaseDropEnabled', b)
        self.assertNotIn('HandContactPickupActive', b)

    def test_pistol_grip_mode_does_not_follow_contact_pickup(self):
        m = re.search(r'const bool gripPickupEligible = ([^;]*);', MOVE)
        self.assertIsNotNone(m)
        self.assertNotIn('HandContactPickupActive', m.group(1))
        self.assertIn('rightPickupAllowed = s_rightGripReservation.AllowPickup(contactPickupEligible', MOVE)


if __name__ == '__main__':
    unittest.main()
