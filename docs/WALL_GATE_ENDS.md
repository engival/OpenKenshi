# Made wall: gate ends and turrets, the proposals in order

Bead kenshi-ffmi.120, written by ksim-helper 2026-12-11. A design proposal (kind 6): step 1 is built (kenshi-k16.7.612, result under it); steps 0, 2-4 are not. It collects every
proposal from the k16.7.607 / .609 / .610 rounds and the user's review of them, and says which to try first and what decides the
next. The rules that are built are in `MADE_WALL.md` "Open" (the gate-end bullet); this doc does not repeat them.

## Why

User, 2026-12-11, on the turret rule of k16.7.610 (built as c2ea9d7cd):

> Right, I hope you're not altering the original path of the wall too much. You can deviate by a few U at most. If you're 30-40 U
> off, you're drastically changing the layout of pre-built maps.
>
> This is why I suggest anchoring your 'start position' to always draw from gates. If there's 2 gates on the same wall segment,
> then activate special code to do the calculation twice, cut the line by 50%, and place the turrets coming from both gates toward
> the center. [...] You always want the turrets to "look nice" at the gates.

> I think you need before/after screenshots of your affected areas to see if my "move too much" is *actually* a problem [...]
> I'd start with the 'from the gates' changes, and see what happens.

And, on "the wall has to jog to reach [the turret]": "What happened to our "move the turret" rule? We accepted that turrets will
NOT match 1:1 with the original spots." The turret follows the wall, never the wall the turret. This replaces the 2026-12-08 lab
line "a turret never moves for the wall's sake (posts move)" in `MADE_WALL.md` "Decisions".

Then: "I think the only agressive wall snap is for ramp placements, since the ramps are in the world, and the top of the ramp MUST
hit the walkable edge of the wall. And turrets, I think when we talked about it, since they're at regular intervals, they won't be
off by more than... what... a small distance I think... You can notice the shift, but I don't think it'll be game breaking." So a
ramp is the one thing the line must reach (pins and balcony anchors stay); a turret's shift is accepted.

`MADE_WALL.md` also has 2026-12-08 "drift from the original is fine, the wall never matches the game and need not". Read here as
the wall's shape (one line, not N blocks); the 2026-12-11 limit is on where the line runs. Step 0 measures which reading the
screenshots support.

## Facts this rests on (code at ksim 9b18b050a)

- **Two kinds of turret.** (1) The game's placed turrets: pieces of the town layout. Each is already seated on the built wall
  (`record_attachment` / `place_attachment`: its distance along the run's control line and its offset across, put on the
  stations, set on the top; the sim moves the MachineSite there, kenshi-k16.7.589). So it follows the wall: round 4 of k16.7.607
  moved 43 turrets more than 2 u (kenshi-k16.2.574). (2) Turret nodes: the places a block lets a player build a turret, one per
  stretch of a sculpted side at the block's own phase, moved to the nearest stretch place (the count stays the game's).
- **The leftover that makes the wall jog.** Besides its seat, each placed turret is still a fixed point of the wall line: the
  point of the original centreline under it is a path node (`madewall.cpp` "turret: stands on a wall; the point of the centreline
  below it is pinned", from the 2026-12-08 lab rule), and it anchors the stretch phase (`lay_out`). The seat makes both
  unnecessary: the turret's height comes from the top it is set on (its saved height is not on the wall, `up` is 0), and its
  place from the line.
- **How a sculpted side is laid** (`wallbuild.cpp` `lay_out`): the block's head piece at the edge line's start, its tail at the
  end, whole stretches between, each stretched evenly (0.6 .. 1.6) to a whole count. Anchors tie a stretch's phase to a place:
  ramp balconies must hold (`first`), placed turrets hold where they still fit. Between two anchors the stretches share the slack.
- **The start is not chosen.** The head goes where the block mesh's z runs from (`forward = f.xIsLeft`), which follows the run's
  direction and the outer side, never a gate. A turret node sits at a fixed phase inside its stretch, so the first node from one end
  and the last from the other are not mirror images (head + phase x pitch at one end, tail + (1 - phase) x pitch at the other).
- **Why a placed turret by a gate folds the strip.** The pin is the point of the original centreline under the turret. When the
  gate-end snap or the held end (k16.7.607) moves the end off the original line, that pin is suddenly off the gate's axis: the
  "side" offset at the end is the end's own shift. A lead out of the gate then jogs to the pin (50,33: 9.18 u2).
- **How far c2ea9d7cd moves ends**, sideways along the gate face, every turret end of the 88 sites (trial knob on dev,
  `~/ksim-helper-live/f609/`): within 6 u at 13,23 (0.3), 24,31 (3.0), 23,22 (4.0), 45,21 (4.4), 18,51 (5.6), 29,23 (6.9),
  50,32 (7.2), 48,30 (7.8); 8 to 21 u at 45,21 (8.3), 39,16 (8.8, 20.5), 34,7 (11.0), 38,29 (11.3), 17,53 (12.3), 50,12 (12.6),
  14,56 (13.5), 42,13 (16.1), 43,11 (16.2), 44,5 (17.4), 34,45 (20.5). The turret behind the plane at 20,32 takes the end 17.4 u
  into its gate. The gate-end snap itself moved 44,39's end 22.5 u (k16.7.607 round 3); not measured over all ends.

## The steps

Each step has a "go on when". Stop at the first step whose result is good.

### Step 0: look before changing anything (ksim-helper, kenshi-ffmi.120)

Before/after screenshots of every end in the table above that moves more than 6 u, plus 20,32 and 44,39: the original game
(inspect session, never the user's own instance), our wall before c2ea9d7cd (c5a47b77) and after. Same camera for all three.
Result written here: for each end, whether the move changes the layout visibly (a wall standing somewhere else, a gap, a wall
into a building) or not.

- Go on to step 1 in any case (the user's order).
- What it decides: the limit for step 3 ("a few u" or larger), and whether the slide in c2ea9d7cd may stay until step 2 replaces it.

**Result: overtaken, not taken as planned (2026-12-11).** Step 2 (ksim 0ac5fb8e1) removed the c2ea9d7cd slide before these
shots were taken. The looks at steps 1 and 2 (kenshi-k16.7.613, .615) used the original blocks as the original's wall instead of an
inspect session, and they answer the question: a move of 20 to 55 u is visible (39,16's S-bend before step 2; 26,13, 43,11 and
50,32 in the step 2 look). The limit for step 3 stays at the user's "a few U". Whether a gate end may stand up to 34 u off the
game's line to keep the snap is the user's call: ask kenshi-ffmi.122.

### Step 1: lay the stretches from the gates (try first)

A run end at a gate becomes an anchor that must hold: the head piece (or the first whole stretch, when the head is dropped) starts
at the gate's end plane, whichever way the mesh's z runs. Then:

- One gate end: the stretches go from the gate; the slack and any tail land at the far end.
- Gate ends at both ends of one run: laid from both gates toward the middle; the run is split at half its edge length and the
  leftover goes in the middle (the user's form). The alternative the code already has (both ends anchored, every stretch shares
  the slack) puts no odd stretch anywhere; try the user's form first, the shared form only if the middle stretch looks wrong.
- A gate anchor is laid before the placed turrets' anchors: a turret anchor that no longer fits beside it is given up (the turret
  stays where it stands; only its stretch phase is not tied to it).

Measure: the distance from each gate's end plane to its first turret node (all gate ends, before and after); the anchors given up;
the zone folds of the k16.7.610 list (50,33 20,23 50,12 27,31 30,21 39,16) and the whole-world navcheck; screenshots of two gates
(a plain gate and Gate4) against the original.

- Good when: turret nodes sit at the same distance from every gate, no new fold, the screenshots look like a gate a wall was
  built from.
- Step 1 does not touch the path. Go on to step 2 in any case: it is what removes the jog.

**Result (kenshi-k16.7.612, built; ksim c8d7fc5d7, recipe 173).** `lay_out` takes the gate ends as anchors
(`SideAnchor::gate`; set in `madewall.cpp` for a run end with `butt` and kind gate). One gate: the whole stretch next to it is at
its own length (a knot at `head + pitch`, or `total - tail - pitch`), the slack goes to the far end. Gates at both ends: half the
edge each (`floor((half - piece - pitch/2) / pitch)` whole stretches from each gate, at their own length), the leftover in the
middle (the user's form; the shared-slack form was not needed, the middle stretch is 0.8 .. 1.2 of its length where looked at).
A placed-turret anchor inside a gate's first whole stretch is given up (counted in the run line's "given up").
- Measure (generator, 87 sites, 164 gate ends, 2026-12-11; the nearest turret node PLACE along the sculpted edge from each gate end,
  before / after): head ends, Wall3 (33): 41.5..46.7 u both (sd 1.0; a head end was already at its own length); Wall4 (19):
  29.4..32.7 / 29.5..32.4. Tail ends, Wall3 (30): 37.7..53.5 (sd 3.3) -> 39.7..48.8 (sd 1.8); Wall4 (19): 26.6..40.8, unchanged.
  The rest of the spread is the place's phase, not the layout: the two sides of one block have different pitch and end pieces
  (Wall3 73.4 / 55.4 u, Wall4 89.3 / 63.8), and a node in the end piece sits at a fixed phase; e.g. 30,21 run 2: 35.2 tail + 0.114 x
  55.4 = 41.5 u. A head and a tail end of one block are not mirror images (stated above). The printed line per gate end is in the
  generator's output ("gate end first|last (mesh head|tail) ...").
- Turret nodes measured are places, not the game's moved nodes (those stay the game's count and go to the nearest place).
- Folds in 50,33 20,23 50,12 27,31 30,21 39,16: rows identical to w172 (no change). Whole-world navcheck w173 vs w172: 4 of 4096
  zone rows differ (44,5; 45,24; 48,32; 33,50). Flagged worse: 5; four of them (44,6 use_off, 45,25, 8,46 area ratio, 38,57 area
  ratio) have rows identical to w172, so they are the accepted ones; new: 44,5 slivers 16 -> 23 (tolerance 5.8), sl_ground 11 -> 18,
  from the wall at that town laid differently at its gates (first node 13.6 -> 8.1 u). No fold change anywhere.

**Result (ksim c8d7fc5d7, kenshi-k16.7.613, 2026-12-11): good, keep it.** Shots of three gates (the 44,5 Gate3, the 13,23
Gate4, the 39,16 Gate3; one overhead and four obliques each) from the original wall blocks, ksim 2b627b14d (before step 1) and
c8d7fc5d7 (after), same camera: `~/git/kenshi/kenshi-inspect/findings/kenshi-k16.7.613/` (`blocks/`, `before/`, `after/`,
side by side in `cmp/`).

- Gate4 (13,23): before and after look the same; both stand where the blocks stood.
- 44,5: the wall leaves the gate cleanly, with no gap or overlap at the end plane; the first turret block is a little closer to the
  gate than before (first node 13.6 → 8.1 u). The slivers going from 16 to 23 do not show in the shots. Acceptable.
- 39,16: next to the gate, before and after both have an S-bend with a hole in the walkway, and the blocks run straight there.
  The bend is the c2ea9d7cd turret slide (20.5 u here, the largest), not step 1: after step 1 it is the same shape, moved along
  by one stretch. Step 2 is what removes it.
- Anchors given up: no separate count needed. Step 2 takes the placed turrets out of the anchors, after which the generator's
  "given up" line counts ramps only, and any ramp given up is a bug.
- Next: step 2.

### Step 2: a placed turret is no fixed point of the wall (replaces the c2ea9d7cd slide)

The user's 2026-12-11 rule (the turret follows the wall) carried through: a placed turret is no longer a path node and no longer a
stretch anchor, anywhere on a wall (not only by gates). Its seat is found on the built wall as now, then moved along the wall to
the nearest turret node of the step 1 layout, so the turrets by a gate "come from the gate" too. The c2ea9d7cd rule (slide the
end onto a turret's axis, or take the end to it) and the k16.7.607 rule (b) for turrets (a pinned turret holds the end where it
was) then have no case left and go; ramps keep rule (b).

**Look before merge (ksim-helper, kenshi-k16.7.615, 2026-12-11): rework, do not merge as built (ds/k16.7.614 b54012f57).**
Shots (original blocks / ksim 7ce75e211 / b54012f57, same camera): `~/git/kenshi/kenshi-inspect/findings/kenshi-k16.7.615/`
(`blocks/`, `before/`, `after/`, side by side in `cmp/`). Run points compared from the generator at edc71c3c7 and at b54012f57
(dev `~/ksim-helper-live/out/k615b/` and `out/k615/`, `spec_site_wall_*.tsv`). Coordinates below are site-local.

- **26,13 run 0 (turret 60.5 u): defect, this step.** A turret pin was also a point of the original centreline. Run 0 had two of
  them, (-362.7, -385.0) and (-324.0, -425.5), and without them the run goes straight from (-487.8, -254.2) to the gate lead.
  That chord is 44 u off the original line, and the wall stands in the hill (`cmp/t26_13_o2.png`).
- **43,11 run 3 (turret 61 u): defect, this step and the gate lead.** The dropped turret point (812.8, 2520.6) is 55 u from the
  new line. Before step 2 the same point made a zigzag behind the gate lead. Neither version matches the blocks, which leave the
  gate on a slant (`cmp/t43_11_top.png`).
- **50,32 (island 3464 → 7983 u2): the island is fine, the wall is a defect.** The new island is the gate's roof at y 1546.6, a
  walkable polygon the original's own navmesh has (`knav_draw --native --probe 84228 4528`). It was missing at w173, and only
  this zone's mesh sees it as cut off. The defect is next to it: with the slide gone, run 3's end stays on the gate's attachment
  point, 28.5 u along the gate face from where the original line meets it. Its lead then goes 47.7 u straight out, past the ramp
  point (139.8, 252.7), and the walkway doubles back in a fan with merlons across it (`cmp/g50_32_top_zoom.png`). Before step 2
  this wall was straight, like the blocks.
- **39,16 run 0 gate end (fold 1.19 u2): acceptable.** The wall meets the gate face cleanly in every shot, and the S-bend is gone.
  The fold is a bake overlap at the gate end.
- **24,31 (steps 2 → 6): acceptable as seen.** The shots show no visible change. Measure it again after the rework.
- **Seats 3 to 17 u outside the strip edge (finding 4): fine.** The game's own turret spots stand there too (median 10 u). One
  condition: check that the `use_off +1` rows (22,20, 19,29, 55,31, 34,46, 35,46) are not moved turrets a person can no longer
  reach. If they are, it is this step's.

Rework, in this order. Measure each against step 3's deviation report:

1. A dropped turret pin keeps its centreline point as a free point of the path: kind `-`, not fixed, no anchor, no lead rule.
   The exception is a point within a gate end's lead (2 half widths of the end), which goes. This fixes 26,13 and 43,11, and the
   39,16 S-bend stays gone, because the bend came from the slide of the end, not from the point.
2. A gate end stays where the original centreline crosses the gate's end plane, held inside the gate's face. It is no longer
   moved to the attachment point (rule (a) moved it 28.5 u at 50,32 and 33.8 u at 42,13). The lead goes no further than the
   next point's distance along the normal, minus a margin, so it never passes the next point. The c2ea9d7cd slide hid this rule;
   with the slide gone it must change in the same merge.
3. Step 3's report (every end and point more than 3 u from the original centreline) comes with the rework, so these cases are
   listed rather than found by eye. 19,29's end moved 336.7 u in the worker's list, and nobody has looked at it yet.

Trial evidence (dev, knob `KWALL_PINLEAD=4`, `f609/k610_trial.diff`, which dropped only the node of a turret by a gate): 50,33 and
the 20,23 sliver cleared with no sideways move. The same trial reported 4 turrets "off the walkway" by 2.3 to 17.4 u and the top
under a turret 5 u lower (45,21); both measured the game's saved turret position, not the seat, so they say nothing against this
step: the seat is on the stations by construction. Check it anyway: every seat on the walkway, and where a seat behind a gate's
end plane lands (20,32's turret stood 17.4 u inside its gate; the seat is clamped to the run's line, so expect it at the end).

- Measure: how far each turret moves from the game's spot (before: seat only; after: seat plus node), folds of the k16.7.610 list
  and the whole-world navcheck, ends moved sideways (should be none from turrets).
- Good when: no new fold, every seat on the walkway, no turret by a gate at an odd spot in the screenshots.
- If moving a turret to the nearest node moves it too far (over one stretch, 40 to 60 u per style; not measured), keep the seat
  without the node move and say so here.

**Result (kenshi-k16.7.614, built; recipe 174 on the branch, ksim renumbers).** A placed turret is no pin (`madewall.cpp`, the
"turret" pin and the anchors under turrets are gone) and the c2ea9d7cd slide and rule (b) for turrets are gone (`wallpath.cpp`;
ramps keep (b) and (c)). The seat is found as before, then slid along the sculpted side (`slide_to`: same place across, same
height) to the nearest free turret node place of its face; a move over one stretch (median gap between the places) keeps the seat
and prints "seat kept": none happened. Sliding along keeps the seat's height: copying the node's whole place put 121 turrets
about 20 u above the walkway and 10 u out, so the node gives only the distance along the wall.
- Generator over the 87 sites: 422 turrets; 291 sit on a sculpted side and move to a node, 131 keep the seat (a side that is not
  sculpted has no places; 1 in 42,22 stands on no run). Distance from the game's spot, seat only -> seat plus node: median 0.1 ->
  14.2 u, mean 3.6 -> 16.1, p90 14.1 -> 28.8, max 56.0 -> 61.0; node move alone median 14.1, p90 26.7, max 45.7 (half a pitch is
  the expected median). Largest ten, seat+node (zone, u): 43,11 61.0; 26,13 60.5; 26,13 44.8; 27,31 44.0; 20,32 43.5; 28,25 42.0;
  20,23 41.5; 44,39 40.6; 23,22 40.5; 13,23 38.8. The 20,32 turret behind the gate's plane: seat 35.1 u from the game's spot
  (clamped to the run), node move 30.6 u more.
- Seats against the walkway strip (every turret of the 87 sites): height off the strip top median 0.00, max 0.91 u for the moved
  turrets; across, 118 of the 291 moved turrets (and the same 118 before the node move: the seat's own place across) stand 3 to
  17 u outside the strip's edge, level with it (on the wall's top beside the strip, not on the strip). Not changed by this step.
- Ends moved sideways: none from turrets by construction (the only sideways move left is a ramp pin within 2.5 half widths).
- Anchors given up: 44 in 21 runs, **all ramp balcony anchors** (the only anchors a sculpted side has now; the run line lists each as
  "anchors given up: [reason, d of total, RAMP]"): 12 inside a gate's first stretch (the step 1 rule drops them, `first` or not),
  12 that do not fit between the knots, 18 too near the far end (some runs lose two reasons at one anchor). The base (edc71c3c7,
  same print) gives up the same 44 at the same places (runs differ by under 8 u in total length only): not from this step, and no
  turret anchor was ever given up there. Whether a ramp without its balcony is a defect is not checked: the fix would be a ramp
  anchor that wins over the gate's first stretch (changes step 1's layout), a separate item.
- Whole-world bake at 174 (4096 zones), navcheck against the complete w173: 13 zones worse, 68 zone rows differ. Accepted already
  (identical rows to w173): 8,46, 38,57 (area ratio). One line of cause for the rest (no turret anchor or pin holds the wall now,
  and the gate ends sit on the gate's attachment point instead of the c2ea9d7cd slide: ends moved from the base's, in u):
  43,11 steps 23 -> 26: 3 turrets moved (one 61 u), end 9.7; 51,12 st_ground 161 -> 186: site 50,12 (no turret moved, layout
  change only); 42,13 use_off 2 -> 3: end 33.8 u back to the gate; 22,20 use_off +1: site 21,20 (8 turrets, max 28 u);
  19,29 use_off +1: site 19,28 (ends 11.8, 336.7 u); 24,31 steps 2 -> 6: end 20.5 u, 5 turrets; 55,31 use_off +1: site 55,31
  (no turret moved); 50,32 island_area 3464 -> 7983: ends 19.8, 28.5 u, 12 turrets; 34,46 and 35,46 use_off +1: site 34,45
  (18 turrets, end 6.7); 39,16: below. Not located further (each a few units of one metric; no screenshots).
- **39,16** (fold pairs 1 -> 3, 0.467 -> 3.263 u2; census at the baked zone files, world coordinates): (a) the old pair at
  local (2579, -720) (run 2, 40 u from its stations) grew to two pairs 0.88 + 1.19 u2, where nothing at the path changed: the
  sculpted layout beside it moved (a turret anchor fewer). (b) a new pair 1.19 u2 at local (24, 32), the first gate end of run 0:
  its end was slid 16.3 u along the plane onto a turret's axis by c2ea9d7cd (21.5, 32.8); now it sits on the gate's attachment
  point (5.2, 35.0), and the strip's left corner overlaps another walkable face at the same height (polys 18 / 56, y 1029).
  So the S-bend is gone (the slide is gone: ends moved 16.5 and 25.1 u back), the new fold is the gate end centred on the gate; not
  fixed here, a look at that gate's end face (what is walkable beside the strip at the gate end) is the next item.
- Seats and the strip: a seat is the turret's centre (the MachineSite stands there). 118 of 291 moved seats are 3 to 17 u outside the
  strip edge, level with it, and in neither a balcony patch nor the solid's footprint; the same 118 before the node move, and the
  game's own spot is a median 10 u outside the strip too (45,33_1: seat 17.4, game 10.6; 20,32: 12.2 / 12.2; 34,45_1: 10.0 / 10.0),
  so a turret stood there in the game. At 13,23 and 23,22 (10.7 u) the game's spot is on the strip but the seat before the node
  move was already outside: the seat's place across (`record_attachment` / `place_attachment`), not this step.
- Largest seat+node moves: 43,11 run 3 61.0 u; 26,13 run 0 60.5 u and 44.8 u; 27,31 run 0 44.0 u; 20,32 run 4 43.5 u.
- Not done: screenshots. Tests: kworld_made_wall, ksim_turret_wall_seat, knav_cutover, ksim_doors pass (also knav_bake_world_sample).
- **Round 3 (kenshi-k16.7.614, recipe 175 on the branch, ksim renumbers).** (a) A dropped turret pin stays a free path point (kind `-`,
  not fixed, no anchor) unless it lies within a gate end's lead (2 half widths of the end). (b) The lead's length is at most 0.8 of the
  next *fixed* point's distance along the gate axis (a ramp, never a free joint: clamping by a joint left a 6 u lead and a skewed end
  that overlapped the gate's own top in Hub 20,32, `knav_cutover` red until it was limited to fixed points); the snap to the
  attachment point is unchanged (kenshi-k16.7.617). (c) Step 3's report is in: the generator prints `DEVIATION run R node N (kind) D u
  from the original centreline` for every path node over 3 u; over the 87 sites 488 lines, which are 154 gate ends, 144 leads and 180
  joints by kind (leads and snapped ends are the design; the list is for deciding, step 3). No free turret point appears in it.
  (d) 19,28: the 336.7 u end of round 2 is gone; its ends now stand 20.1 and 30.2 u from the line (the snap).
  (e) 19,29 and 55,31 and 34,46 are no longer worse. 22,20 and 35,46 (use_off +1) stay: sites 21,20 and 34,45, turret seats 28 u at
  most from the game's spot; not checked by reaching them (no screenshot, no walk test), so open.
- Whole-world bake at 175, navcheck against the complete w173: 12 zones worse (13 at w174). Accepted: 8,46 and 38,57. Still worse:
  43,11 steps 27 vs 23 (was 26); 51,12 st_ground 186 vs 161 (layout, no turret moved); 42,13 use_off 3 vs 2 (gate end back on the
  attachment point); 22,20 and 35,46 use_off; 50,32 island 7964 vs 3464 (the gate roof polygon, fine as in round 2; the lead fan
  at run 5 is gone: the lead now stops 38 u out); 17,53 fold pairs 21 vs 20 (266.9 u2, as w173). NEW at 175 and not understood:
  30,15 fold 4 pairs 6.0 u2 (site 30,15 run 0 gate end, 18 u from the line, not located) and 30,21 fold 3 pairs 1.13 u2 (run 0 gate
  end, 42.7 u from the line by the snap). 39,16 fold unchanged from w174 (3 pairs 3.26 u2: the gate end overlap, the snap). 24,31 and
  44,5 (steps) are no longer worse. Folds in the six zones: 50,33 0, 20,23 0 (interior 1, as w173), 50,12 0, 27,31 0, 30,21 3 pairs,
  39,16 3 pairs. Route fails (metal_arch_54433_95121, hub_6c0815) are the same at w173.
- Turret moves at 175 (288 moved; seat plus node from the game's spot): median 14.1 u, p90 27.1, max 43.7 (was 61.0). Largest five (zone,
  u): 27,31 43.7; 20,32 43.5; 28,25 40.7; 34,7 38.1; 23,22 36.5. 26,13 and 43,11 are out of the list.
- Tests: kworld_made_wall, ksim_turret_wall_seat, knav_cutover, ksim_doors, knav_bake_world_sample pass.

### Step 3: a deviation check (with steps 1 and 2; keeps them honest)

The generator reports, per run end and per path node, the plan distance from the original centreline, and the wall report lists
every one over the limit step 0 sets (default 3 u until then). It covers the gate-end snap too (44,39: 22.5 u). A check, not a
rule: what to do over the limit is decided from its list.

### Not proposed

- Ramps keep rule (b) and (c) of k16.7.609 unchanged: a ramp is a pin pair with its own direction; sliding an end onto its first
  pin folded 30,21 (6.32 u2) in the k16.7.610 trial.
- Option 1 and 2 of k16.7.610 (no lead at a pin; the lead clamped to the pin): 50,12 +0.40 u2, 50,33 unchanged.

## Refs

kenshi-k16.7.607 (rounds 1-3), .609, .610; kenshi-ffmi.108 (gate attachment points), .118, .119 (folds left), .120 (this);
`MADE_WALL.md` "Decisions", "Open"; dev `~/ksim-helper-live/f609/`: `k610_trial.diff`, `pinlead_all.txt` (every gate end's next
node, along and side), `pincover.py`, `out/s610/folds*.txt`.
