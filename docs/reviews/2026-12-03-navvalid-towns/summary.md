# Navvalid levels 0-2 on the 102 towns of nav_towns.tsv (kenshi-k16.7.464)

Recipe 137 tree, `knav_navvalid` of this branch, one process per town through the heavy lane. Cases = every rule row of levels 0-2 (edge_two_way counts per link, so it is the bulk). 825 failed rows in 64 towns: door_on_mesh 73, door_to_door 33, door_to_gate_out 346, gate_out_reaches_door 7, gate_out_to_door 342, gate_point_snap 24. All are in `cpp/tests/nav_known_failures.tsv` (one `*` row per town, rule and cause); the run exits 0.

## Findings

- **Cause 1 (mesh): a gate door with no door polygons.** About 70 gates in 51 towns have no polygon carrying their door key (`<placement>#0`) on the mesh (73 `door_on_mesh` rows, 2 of them buildings: the Stationhouse of Blister Hill `23,22/854782-rebirth-INGAME` and the Bughouse of Admag `12,35/721-rebirth-INGAME`). By gate record: every `Defensive Gate III` (36 of 36), `Defensive Gate level 2` (2 of 2), `Makeshift Gate` (16 of 16) and `Ancient Lab Ramp Gate` (8 of 8) lacks them; `Defensive Gate II` and `Defensive Gate IV` always have them (50 of 50). The records `Ancient Lab Ramp`, `Wall B Solo Gate` and `Lagoon Platform` have no `doors` list at all (nothing to lock). Such a gate cannot be shut, so the tool's Locked state does nothing and its generated origin (the fallback) is no snap point: the town's `gate_point_snap` cases (24 rows) and its `enclosed=yes` sealing rows follow from it, listed as one row per town. The door keys are attached to shipped-tile polygons by proximity to the door's collision hull (`nativeDoorKeys`, native_tiles.cpp); why those gate records get none is not diagnosed (no navgen change here). Defensive Gate III's door record has a part with collision (12 triangles, found by `tools/nav_towns.py`), so the data is there.
- **Sealing with every gate door present (unexplained):** Manhunter Base (2 Defensive Gate II, 48 rows), Flotsam Village (1 Gate II, 18), Cult Village (1 Gate II, 11 + reach), Blister Hill (3 Gate IV, 44), Slave Farm South and South Stone Camp (Gate II, 24 / 42): the route from a gate's outside point reaches the building doors with the gates Locked. Fish Isle (Gate II) and Squin, Mongrel, Black Scratch, Admag (Gate IV) seal. Table value (`enclosed`) vs terrain closure vs a wall gap: kenshi-k16.7.460's question. A route from Flotsam's outside point heads straight through the gate slab's position and on into the town (no detour), which looks like a gate door that does not close; not verified. Place (`tools/name_site.py`) and wall / gap position not done.
- **Reach failures (unexplained, doors open or shut):** Holy Military Base (8 door_to_door + 1 gate), Slave Farm (7), Fishing Village (9 + 1), Trader's Edge (4 + 1), Cult Village (5 + 1): "search closed short of the goal" (a gap too narrow for the 4 u body or a closed door), except one "out of search nodes" (kNodes 32768 in a large town).
- **Test points / table values:** the tool change on 463 (door-centre gate points) is in place; no further test-point defect was found and no `enclosed` value was shown wrong. The 29 `enclosed=yes` towns: 4 pass sealing (Mongrel, Fish Isle, Black Scratch, Squin), 6 fail with every gate door present (above), 19 have a gate that cannot be shut (cause 1). Value judgement for those 19 waits on cause 1.
- The known list takes a trailing `*` in a key since this run (`knav_navvalid`); it holds mesh and unexplained cases only.

## Wall time

Whole run 142 s for 102 towns, one process each (nice 10 under the heavy lane): median 0.2 s, slowest Cannibal Capital 10.7 s (zone load dominates). Levels 0-2 on every town fit in `tools/ci_navcheck.sh` (kenshi-k16.7.458): about 2.4 min serial.

## Per town

| town | id | enclosed | cases | failed | failed by rule | cause | wall s |
|---|---|---|---|---|---|---|---|
| The Hub | 18919-Newwworld.mod | no | 244908 | 0 | - | pass | 0.2 |
| Rebirth | 18921-Newwworld.mod | partly | 196252 | 0 | - | pass | 2.7 |
| Stack | 18925-Newwworld.mod | partly | 170940 | 0 | - | pass | 0.7 |
| Deadhive Overrun | 44883-rebirth.mod | no | 43646144 | 0 | - | pass | 10.5 |
| Bark | 1076-gamedata.base | partly | 74835 | 0 | - | pass | 1.0 |
| Okran's Shield | 55657-rebirth.mod | yes | 107202 | 26 | door_on_mesh:2/8 door_to_gate_out:12/12 gate_out_to_door:12/12 | unexplained: reach / sealing | 0.2 |
| Holy Military Base | 18923-Newwworld.mod | partly | 105110 | 0 | - | pass | 0.2 |
| Holy Military Base | 18923-Newwworld.mod#2 | partly | 118524 | 9 | gate_out_reaches_door:1/5 door_to_door:8/20 | unexplained: reach / sealing | 0.1 |
| Holy Mines | 18948-Newwworld.mod | partly | 145855 | 1 | door_on_mesh:1/4 | pass | 0.1 |
| Holy Mine Ruin | 44885-rebirth.mod | no | 43646144 | 0 | - | pass | 10.5 |
| Holy Mine Ruin | 44885-rebirth.mod#2 | no | 43646144 | 0 | - | pass | 10.5 |
| Bad Teeth | 18021-Newwworld.mod | partly | 143045 | 0 | - | pass | 0.5 |
| Holy Mines | 18948-Newwworld.mod#2 | partly | 122584 | 1 | door_on_mesh:1/5 | pass | 0.1 |
| Holy Mines | 18948-Newwworld.mod#3 | partly | 117515 | 1 | door_on_mesh:1/4 | pass | 0.1 |
| Holy Mines | 18948-Newwworld.mod#4 | partly | 88670 | 0 | - | pass | 0.1 |
| Holy Mines | 18948-Newwworld.mod#5 | partly | 107259 | 1 | door_on_mesh:1/4 | pass | 0.1 |
| Mongrel | 18022-Newwworld.mod | yes | 304733 | 0 | - | pass | 2.2 |
| Fishing Village | 1222-gamedata.base | no | 64223 | 0 | - | pass | 0.4 |
| Blister Hill | 12628-Newwworld.mod | yes | 136350 | 45 | door_on_mesh:1/26 door_to_gate_out:22/66 gate_out_to_door:22/66 | unexplained: reach / sealing | 3.4 |
| Gatherer Village | 46401-Newwworld.mod#2 | partly | 108884 | 1 | door_on_mesh:1/3 | pass | 0.1 |
| Swamp Village | 42272-Newwworld.mod#2 | yes | 182672 | 13 | door_on_mesh:1/7 door_to_gate_out:6/6 gate_out_to_door:6/6 | unexplained: reach / sealing | 0.2 |
| Waystation | 44854-rebirth.mod | no | 165904 | 0 | - | pass | 0.1 |
| Ruined Holy Outpost | 44852-rebirth.mod | no | 43646144 | 0 | - | pass | 10.6 |
| Dust King Tower | 44853-rebirth.mod | partly | 127811 | 1 | door_on_mesh:1/2 | pass | 0.1 |
| Waystation | 44854-rebirth.mod#2 | no | 219935 | 0 | - | pass | 0.1 |
| Crab Village | 96157-Dialogue.mod | yes | 129203 | 11 | door_on_mesh:1/6 door_to_gate_out:5/5 gate_out_to_door:5/5 | unexplained: reach / sealing | 0.1 |
| Crab Village | 96157-Dialogue.mod#2 | no | 235934 | 0 | - | pass | 0.2 |
| Island Lab | 96390-Dialogue.mod | no | 36405 | 3 | door_on_mesh:1/1 gate_point_snap:2/2 | pass | 0.0 |
| Fish Isle | 96389-Dialogue.mod | yes | 84545 | 0 | - | pass | 0.0 |
| New Kralia | 96499-Dialogue.mod | no | 185764 | 0 | - | pass | 0.1 |
| Black Dog HQ | 96519-Dialogue.mod | partly | 157407 | 1 | door_on_mesh:1/2 | pass | 0.1 |
| Cult Village | 97071-Dialogue.mod | yes | 139279 | 17 | gate_out_reaches_door:1/6 door_to_door:5/30 door_to_gate_out:6/6 gate_out_to_door:5/6 | unexplained: reach / sealing | 0.2 |
| Stone Rat Village | 66515-Dialogue.mod | partly | 166730 | 2 | door_on_mesh:2/7 | pass | 0.2 |
| Rot | 66517-Dialogue.mod | yes | 197303 | 13 | door_on_mesh:1/7 door_to_gate_out:6/6 gate_out_to_door:6/6 | unexplained: reach / sealing | 0.2 |
| Reaver Camp | 96148-Dialogue.mod | yes | 183855 | 19 | door_on_mesh:1/10 door_to_gate_out:9/9 gate_out_to_door:9/9 | unexplained: reach / sealing | 0.3 |
| Reaver Camp | 96148-Dialogue.mod#2 | yes | 184534 | 7 | door_on_mesh:1/4 door_to_gate_out:3/3 gate_out_to_door:3/3 | unexplained: reach / sealing | 0.1 |
| Reaver Camp | 96148-Dialogue.mod#3 | yes | 208031 | 5 | door_on_mesh:1/3 door_to_gate_out:2/2 gate_out_to_door:2/2 | unexplained: reach / sealing | 0.1 |
| Old Control Tower | 96219-rebirth.mod | no | 128372 | 2 | door_on_mesh:1/1 gate_point_snap:1/2 | pass | 0.0 |
| The Old Prison | 63140-rebirth.mod | partly | 107658 | 1 | door_on_mesh:1/2 | pass | 0.0 |
| The Bastion | 55662-rebirth.mod | partly | 175318 | 1 | door_on_mesh:1/4 | pass | 0.1 |
| Farming Village | 961-gamedata.base | partly | 152739 | 0 | - | pass | 0.2 |
| Tower of Abuse | 95726-rebirth.mod | no | 145793 | 3 | door_on_mesh:1/1 gate_point_snap:2/2 | pass | 0.1 |
| Waystation Ruins | 56152-rebirth.mod | no | 43646144 | 0 | - | pass | 10.5 |
| Manhunter Base | 1081-gamedata.base | yes | 201262 | 48 | door_to_gate_out:24/24 gate_out_to_door:24/24 | unexplained: reach / sealing | 0.5 |
| Mourn | 963-gamedata.base | partly | 110083 | 2 | door_on_mesh:1/4 gate_point_snap:1/2 | pass | 0.1 |
| Slave Farm | 1073-gamedata.base | partly | 106412 | 11 | door_on_mesh:2/10 gate_out_reaches_door:2/16 door_to_door:7/56 | unexplained: reach / sealing | 0.2 |
| Trader's Edge | 55661-rebirth.mod | yes | 180219 | 17 | door_on_mesh:1/7 gate_out_reaches_door:1/5 gate_point_snap:2/4 door_to_door:4/20 door_to_gate_out:5/5 gate_out_to_door:4/5 | unexplained: reach / sealing | 0.5 |
| Abandoned Town | 1221-gamedata.base | no | 43646144 | 0 | - | pass | 10.5 |
| Waystation | 44854-rebirth.mod#3 | no | 73283 | 0 | - | pass | 0.1 |
| Ancient Labs | 51398-rebirth.mod | no | 185611 | 3 | door_on_mesh:1/1 gate_point_snap:2/2 | pass | 0.1 |
| Port South | 55396-rebirth.mod | partly | 63563 | 0 | - | pass | 0.2 |
| Port North | 1220-gamedata.base | yes | 55984 | 19 | door_on_mesh:1/10 door_to_gate_out:9/9 gate_out_to_door:9/9 | unexplained: reach / sealing | 0.2 |
| Drin | 55653-rebirth.mod | partly | 110427 | 0 | - | pass | 0.1 |
| Tengu's Vault | 1200-gamedata.base | no | 74895 | 1 | door_on_mesh:1/1 | pass | 0.0 |
| Fort Simion | 55649-rebirth.mod | yes | 111961 | 11 | door_on_mesh:1/6 door_to_gate_out:5/5 gate_out_to_door:5/5 | unexplained: reach / sealing | 0.1 |
| Black Scratch | 55656-rebirth.mod | yes | 233134 | 0 | - | pass | 0.6 |
| Brink | 962-gamedata.base | partly | 198619 | 2 | door_on_mesh:2/19 | pass | 0.8 |
| Sho-Battai | 55651-rebirth.mod | yes | 90924 | 43 | door_on_mesh:1/23 door_to_gate_out:21/42 gate_out_to_door:21/42 | unexplained: reach / sealing | 1.5 |
| Heng | 1074-gamedata.base | partly | 224640 | 0 | - | pass | 0.4 |
| Stoat | 2601-gamedata.base | yes | 65221 | 172 | door_on_mesh:4/25 door_to_gate_out:84/84 gate_out_to_door:84/84 | unexplained: reach / sealing | 1.4 |
| Eyesocket | 964-gamedata.base | yes | 90438 | 26 | door_on_mesh:2/8 door_to_gate_out:12/12 gate_out_to_door:12/12 | unexplained: reach / sealing | 0.2 |
| Cannibal Village | 1224-gamedata.base#4 | no | 43646144 | 0 | - | pass | 10.4 |
| Heft | 1078-gamedata.base | yes | 121085 | 56 | door_on_mesh:2/30 gate_point_snap:2/8 door_to_gate_out:26/78 gate_out_to_door:26/78 | unexplained: reach / sealing | 4.1 |
| Crumbling Labs | 58703-rebirth.mod | no | 199489 | 3 | door_on_mesh:1/1 gate_point_snap:2/2 | pass | 0.1 |
| Crab Town | 62789-rebirth.mod | no | 131218 | 0 | - | pass | 0.2 |
| Expedition 4 | 1532814-rebirth.mod | no | 197570 | 0 | - | pass | 0.1 |
| Waystation Ruins | 56152-rebirth.mod#2 | no | 43646144 | 0 | - | pass | 10.4 |
| Suspicious Lab | 49369-rebirth.mod | no | 102753 | 3 | door_on_mesh:1/1 gate_point_snap:2/2 | pass | 0.0 |
| Berserker Village | 49365-rebirth.mod | partly | 123373 | 1 | door_on_mesh:1/6 | pass | 0.1 |
| Stone Camp | 1785-gamedata.base | yes | 67426 | 15 | door_on_mesh:1/8 door_to_gate_out:7/7 gate_out_to_door:7/7 | unexplained: reach / sealing | 0.1 |
| Ancient Labs | 51398-rebirth.mod#3 | no | 82924 | 2 | door_on_mesh:1/1 gate_point_snap:1/2 | pass | 0.0 |
| Empty Ruin | 1365-gamedata.base#2 | partly | 116935 | 3 | door_on_mesh:1/1 gate_point_snap:2/2 | pass | 0.0 |
| Expedition 5 | 98552-rebirth.mod | partly | 348276 | 1 | door_on_mesh:1/7 | pass | 0.3 |
| Free Settlement | 1532821-rebirth.mod | partly | 144321 | 1 | door_on_mesh:1/10 | pass | 0.2 |
| World's End | 49386-rebirth.mod | partly | 87586 | 2 | door_on_mesh:2/17 | pass | 0.5 |
| Flotsam Village | 49368-rebirth.mod | yes | 183372 | 18 | door_to_gate_out:9/9 gate_out_to_door:9/9 | unexplained: reach / sealing | 0.2 |
| Cannibal Capital | 50522-rebirth.mod | no | 43646144 | 0 | - | pass | 10.7 |
| Lost Armoury | 49935-rebirth.mod#9 | no | 127926 | 0 | - | pass | 0.1 |
| Barrier Tower | 1532822-rebirth.mod | no | 184519 | 0 | - | pass | 0.1 |
| Slave Farm South | 1533495-__world reactions Slavers.mod | yes | 133800 | 24 | door_to_gate_out:12/12 gate_out_to_door:12/12 | unexplained: reach / sealing | 0.2 |
| South Stone Camp | 1533492-__world reactions Slavers.mod | yes | 172489 | 42 | door_to_gate_out:21/21 gate_out_to_door:21/21 | unexplained: reach / sealing | 0.3 |
| Fishing Village | 1222-gamedata.base#2 | yes | 143252 | 50 | door_on_mesh:1/12 gate_out_reaches_door:2/20 door_to_door:9/90 door_to_gate_out:20/20 gate_out_to_door:18/20 | unexplained: reach / sealing | 0.3 |
| Ancient Tech Lab | 1075-gamedata.base | no | 56491 | 2 | door_on_mesh:1/1 gate_point_snap:1/2 | pass | 0.0 |
| Okran's Fist | 49942-rebirth.mod | partly | 109566 | 2 | door_on_mesh:2/10 | pass | 0.2 |
| Shark | 50321-rebirth.mod | partly | 278166 | 1 | door_on_mesh:1/16 | pass | 0.9 |
| Mud Town | 1201-gamedata.base | yes | 189352 | 30 | door_on_mesh:2/9 door_to_gate_out:14/14 gate_out_to_door:14/14 | unexplained: reach / sealing | 0.3 |
| Catun | 33-gamedata.quack | partly | 139394 | 1 | door_on_mesh:1/16 | pass | 0.5 |
| Admag | 2608-gamedata.base | yes | 307136 | 1 | door_on_mesh:1/14 | pass | 0.9 |
| Squin | 1079-gamedata.base | yes | 242502 | 0 | - | pass | 1.1 |
| The Great Fortress | 51005-rebirth.mod | no | 294237 | 1 | door_on_mesh:1/3 | pass | 0.2 |
| Old Frontlines | 51004-rebirth.mod | no | 43646144 | 0 | - | pass | 10.7 |
| Last Stand | 50994-rebirth.mod | partly | 283521 | 2 | door_on_mesh:2/20 | pass | 1.6 |
| Ancient Tech Lab | 1075-gamedata.base#2 | no | 137698 | 2 | door_on_mesh:1/1 gate_point_snap:1/2 | pass | 0.1 |
| Narko's Trap | 51396-rebirth.mod | partly | 151396 | 3 | door_on_mesh:2/9 gate_point_snap:1/6 | pass | 0.2 |
| Clownsteady | 1364-gamedata.base | partly | 211633 | 0 | - | pass | 0.4 |
| Ancient Labs | 51398-rebirth.mod#4 | no | 122690 | 2 | door_on_mesh:1/1 gate_point_snap:1/2 | pass | 0.1 |
| Drifter's Last | 51402-rebirth.mod | partly | 185675 | 1 | door_on_mesh:1/15 | pass | 0.5 |
| Grayflayer Village | 51381-rebirth.mod | yes | 163347 | 13 | door_on_mesh:1/7 door_to_gate_out:6/6 gate_out_to_door:6/6 | unexplained: reach / sealing | 0.2 |
| Flats Lagoon | 1082-gamedata.base | partly | 102975 | 2 | door_on_mesh:2/11 | pass | 0.2 |
| Slave Markets | 1080-gamedata.base | no | 162484 | 0 | - | pass | 0.2 |
| Waystation | 44854-rebirth.mod#4 | no | 222528 | 0 | - | pass | 0.2 |
| Swamped Lab | 51383-rebirth.mod | no | 186377 | 2 | door_on_mesh:1/1 gate_point_snap:1/2 | pass | 0.1 |
