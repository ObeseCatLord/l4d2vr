// Audit s15: the violations known at 2.0.14 (and with the candidate fix a5e78cd), as found by
// vr_ownership_composed_tests. Ids ending in @2.0.14 are the tree as shipped; @fix-a5e78cd is the same tree
// with the free-hand draw of agent/s15-fixes a5e78cd. Finding numbers: testtools/audit-s15-ownership.md.
// The test fails on an id that is not listed here. An id that no longer happens is printed as NOT FOUND:
// confirm with --full, then delete its line.
//
// F1  I1, I2 (2.0.14), I7, I11, I12, R-held-item-changed-hands, R-toggle-holds-nothing: the free-hand draw
// F2  I5: Use + trigger drops
// F3  I4, I2-draw-lands-in-wrong-hand (407 ms), I7 .../empty-hands, R-refused-but-drawn: the 300 ms timers
// F4  I8, R-put-away-eaten: the eaten put-away squeeze after a take-back
// F6  I2-draw-lands-in-wrong-hand/off @fix-a5e78cd: a second event during a free-hand draw
// F10 I1b: one frame in the previous hand
// F11 R-draw-not-answered: a second squeeze within the round trip puts the item back
// F15 I3: no refusal for a free-hand draw of an empty gun (2.0.14)
// F17 R-stow-without-squeeze: a replacement pickup stows the new item (stale GrabFsm hold)
"I1-held-item-changed-hands @2.0.14",
"I11-item-hand-is-not-the-hand-that-took-it @2.0.14",
"I12-stale-state/toggle-holds-nothing @2.0.14",
"I1b-new-item-flashes-in-the-previous-hand @2.0.14",
"I1b-new-item-flashes-in-the-previous-hand @fix-a5e78cd",
"I2-draw-did-not-happen/dominant @2.0.14",
"I2-draw-did-not-happen/off @2.0.14",
"I2-draw-lands-in-wrong-hand/dominant @2.0.14",
"I2-draw-lands-in-wrong-hand/off @2.0.14",
"I2-draw-lands-in-wrong-hand/off @fix-a5e78cd",
"I3-silent-refusal/off @2.0.14",
"I4-false-refusal @2.0.14",
"I4-false-refusal @fix-a5e78cd",
"I5-item-dropped/long-gun @2.0.14",
"I5-item-dropped/long-gun @fix-a5e78cd",
"I5-item-dropped/other @2.0.14",
"I5-item-dropped/other @fix-a5e78cd",
"I7-cannot-take/slot1/dominant/carrying-prop @2.0.14",
"I7-cannot-take/slot1/dominant/empty-hands @2.0.14",
"I7-cannot-take/slot1/dominant/other-hand-holding @2.0.14",
"I7-cannot-take/slot1/off/carrying-prop @2.0.14",
"I7-cannot-take/slot1/off/empty-hands @2.0.14",
"I7-cannot-take/slot1/off/other-hand-holding @2.0.14",
"I7-cannot-take/slot2/dominant/carrying-prop @2.0.14",
"I7-cannot-take/slot2/dominant/other-hand-holding @2.0.14",
"I7-cannot-take/slot2/off/carrying-prop @2.0.14",
"I7-cannot-take/slot2/off/empty-hands @2.0.14",
"I7-cannot-take/slot2/off/other-hand-holding @2.0.14",
"I7-cannot-take/slot3/dominant/carrying-prop @2.0.14",
"I7-cannot-take/slot3/dominant/empty-hands @2.0.14",
"I7-cannot-take/slot3/dominant/other-hand-holding @2.0.14",
"I7-cannot-take/slot3/off/carrying-prop @2.0.14",
"I7-cannot-take/slot3/off/empty-hands @2.0.14",
"I7-cannot-take/slot3/off/other-hand-holding @2.0.14",
"I7-cannot-take/slot4/dominant/carrying-prop @2.0.14",
"I7-cannot-take/slot4/dominant/empty-hands @2.0.14",
"I7-cannot-take/slot4/dominant/other-hand-holding @2.0.14",
"I7-cannot-take/slot4/off/carrying-prop @2.0.14",
"I7-cannot-take/slot4/off/empty-hands @2.0.14",
"I7-cannot-take/slot4/off/other-hand-holding @2.0.14",
"I7-cannot-take/slot5/dominant/carrying-prop @2.0.14",
"I7-cannot-take/slot5/dominant/empty-hands @2.0.14",
"I7-cannot-take/slot5/dominant/other-hand-holding @2.0.14",
"I7-cannot-take/slot5/off/carrying-prop @2.0.14",
"I7-cannot-take/slot5/off/empty-hands @2.0.14",
"I7-cannot-take/slot5/off/other-hand-holding @2.0.14",
"I8-cannot-put-away/slot1 @2.0.14",
"I8-cannot-put-away/slot1 @fix-a5e78cd",
"I8-cannot-put-away/slot2 @2.0.14",
"I8-cannot-put-away/slot2 @fix-a5e78cd",
"I8-cannot-put-away/slot3 @fix-a5e78cd",
"I8-cannot-put-away/slot4 @fix-a5e78cd",
"I8-cannot-put-away/slot5 @fix-a5e78cd",
"R-draw-not-answered @2.0.14",
"R-draw-not-answered @fix-a5e78cd",
"R-held-item-changed-hands @2.0.14",
"R-put-away-eaten @2.0.14",
"R-put-away-eaten @fix-a5e78cd",
"R-refused-but-drawn @2.0.14",
"R-refused-but-drawn @fix-a5e78cd",
"R-stow-without-squeeze @2.0.14",
"R-stow-without-squeeze @fix-a5e78cd",
"R-toggle-holds-nothing @2.0.14",
""
