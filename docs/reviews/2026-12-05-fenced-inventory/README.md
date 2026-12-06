# Fenced test inventory on recipe 154 (kenshi-k16.15.108)

Base ds/k16.15.108 = origin/ksim beefd0782. Build: `cpp/build-nav` with `-DKSIM_NAV_TESTS=ON`, shared nav cache
at recipe 154 (`w154_bfd16213c8f9e5f6`, all zones hit, no bake). The 311 tests that the two `if(NOT KSIM_NAV_TESTS)`
blocks and the by-name fence disable (listed from the OFF build's DISABLED property; includes knav_bake_world_sample and the
readers of its fixtures) ran through `tools/wtest.sh` in 11 batches of 30 (-j2). Fixture setup tests that ctest pulled in are not counted.
Each red got one rerun, **at -j1** (one at a time, all reds in one wtest call). Raw logs stay on the dev worker (.inputs/fenced-logs in its worktree, uncommitted: they hold host paths).

## Summary
- 311 tests: 246 passed, 64 red, 1 not run (ksim_brawl_freeze stays DISABLED in its own CMake, not by the fence)
- all 64 reds reproduced on the solo rerun: **0 load flakes**
- first kind (guess; most are UNSURE): (a) 29, (b) 8, (c) 6, (d) 21
- kinds: (a) mesh wrong at a named place, (b) obsolete old-mesh / shipped-tile assertion, (c) fixture / drift / recipe / cache keys, (d) sim fault, not nav
- Family: 9 tests die with `bad_function_call` (body_layer, body_rest, carry, containers, delta_store, follow, player_sleep, world_fighters, world_follow_saveLoad = 9): one std::function left unset; likely one cause, probably (d) or (c). First guess only.
- Many (a) reds sit in the Hub (x -51300..-50600, z 1000..3500); a few places may explain many tests (unverified).

## Reds

| test | result | time s | rerun (-j1) | kind | cause |
|---|---|---|---|---|---|
| knav_coarse | fail | 1.87 | failed | a UNSURE | coarse route is not within 25% of the plain Detour path (coarse graph vs new mesh) |
| knav_components_incremental | fail | 0.76 | failed | c UNSURE | known k16.15.91: 'one whole build per radius' (1 zone from cache, 0 baked); resident phases/cache-hit accounting vs the test's build count |
| knav_furniture | fail | 0.72 | failed | a UNSURE | walkable at the centre of Interior Wall@-51312,3529 (Hub); furniture cut-out missed |
| knav_tower_exit | abort | 1.04 | abort | a UNSURE | roof->ground routes end 0.0 away but drop y 1609->1569 (Hub tower near -51341,2538); aborts (exception) after FAIL lines |
| knav_walk | fail | 0.07 | failed | b UNSURE | random drive: 3959/6000 steps within 3 u of terrain; test assumes surface = terrain height, mesh now follows collision |
| knav_water | fail | 10.66 | failed | b UNSURE | coarse: swimmer route vs dry-only: dry-only found 0, failure 4; old water-cost expectations |
| ksim_arrest | fail | 23.77 | failed | a UNSURE | guard whose route was dropped 100 times never cages the target (k16.6.15 case) |
| ksim_bar_spread | fail | 10.47 | failed | a UNSURE | patron not seated on RELAX goal after 31 game min (Hub bar; seat reachability?) |
| ksim_barman_trade | fail | 3.96 | failed | d UNSURE | dies right after 'MENU_ENTRIES: talk applies (bit 0), nothing else'; no FAIL text (silent exit) |
| ksim_body_layer | fail | 4.72 | failed | d UNSURE | bad_function_call (std::function unset; same family as 7 others) |
| ksim_body_rest | fail | 35.63 | failed | d UNSURE | bad_function_call after all checks ok, at the final step |
| ksim_building_membership | fail | 2.60 | failed | a UNSURE | 'the walk never ended' |
| ksim_caravan_idle | fail | 26.16 | failed | a UNSURE | squad leaves the table before the departure (goal 3 until 0, now 79364) |
| ksim_carry | fail | 16.08 | failed | d UNSURE | bad_function_call |
| ksim_char_stats | fail | 2.87 | failed | d | 'a pending assault: crime 5 with its timer'; no nav in the assertion |
| ksim_containers | fail | 4.54 | failed | d UNSURE | bad_function_call after loot/itemtype lines (loot 0 stacks out of the cabinet) |
| ksim_delta_store | fail | 9.22 | failed | d UNSURE | bad_function_call |
| ksim_delta_untouched | fail | 5.26 | failed | c UNSURE | 'the members' hash is the base build's' (build/hash fixture) |
| ksim_discovery | fail | 6.54 | failed | d UNSURE | 'the check runs on the whole second'; timing, not nav |
| ksim_dismember_scen | fail | 34.10 | failed | d UNSURE | 'Right Arm severed before Left Arm' (scenario ordering) |
| ksim_far_move | fail | 33.02 | failed | a UNSURE | far walk: 21 ticks under quarter speed, 87 reroutes; no explicit FAIL line found in first 3 output lines, see log |
| ksim_fight_levels | fail | 0.54 | failed | a UNSURE | fighter flip-flops between two heights (y 1627.2 <-> 1628.6) at -51125,2620 |
| ksim_follow | fail | 42.32 | failed | d UNSURE | bad_function_call |
| ksim_height_sweep | fail | 10.51 | failed | a | sweep: Heft 1534/6496 and Rebel Base 83/217 faces fail /face-hit/ (max 60 u) |
| ksim_home_sit | fail | 7.91 | failed | c UNSURE | 'no Bar staff to name the Bar building' (fixture/name lookup) |
| ksim_homebase | fail | 12.55 | failed | a UNSURE | 'member arrives and the sit's hold starts' not reached |
| ksim_interact | fail | 2.58 | failed | a UNSURE | walker did not open the closed door on its way (state 1, dist 25, blocked 0) |
| ksim_interact_gate_lock | fail | 8.68 | failed | a UNSURE | walker ended by the stall stop after 252 ticks |
| ksim_item_nodes | fail | 2.21 | failed | a UNSURE | item node use point is off the node (Hub mesh) |
| ksim_mine_node_cut | fail | 3.68 | failed | a UNSURE | no walkable ground inside the collision's cover |
| ksim_move | fail | 0.22 | failed | a | nearestWalkable missed walkable ground under the point at reach 40 (1 of 10301) |
| ksim_move_detour | fail | 57.42 | failed | b UNSURE | ramp-top click (no y) routes to the click itself |
| ksim_native_cache | fail | 83.18 | failed | c UNSURE | 'a build with another source hash missed the shared tree' (cache-key / shared tree assumption) |
| ksim_native_stale | fail | 1.36 | failed | b UNSURE | zone 10,10 is not shipped (shipped-tile test of a zone the tiles lack) |
| ksim_nav_cache_canary | fail | 3.61 | failed | c | kNativeCacheRecipe is 154, pinned 50: kPinnedRecipe/kPinnedDigest need the new values (0x18e6b8f2ef82d3f7) |
| ksim_nav_islands | fail | 34.08 | failed | a | 105 islands, 24 unreachable regions not in the baseline (e.g. 10204 u2 at -16191,780,-29130); the baseline TSV is old |
| ksim_nav_regions | fail | 11.93 | failed | b UNSURE | 'walk is the same whatever else is resident at the start' (bake-world regions test) |
| ksim_newgame_settled | fail | 9.05 | failed | d UNSURE | 4 residents within 300 u of the Wanderer walking at the first frame, max 2 |
| ksim_overlap_push | fail | 7.52 | failed | a UNSURE | 'the walk push is not radial' |
| ksim_path_walk | fail | 36.86 | failed | b UNSURE | door dt 0.40: centre passed within 0.8 u of the doorway vertex (0.34); door-vertex expectation of the old mesh |
| ksim_player_sleep | fail | 5.95 | failed | d UNSURE | bad_function_call |
| ksim_road_exe_rule | fail | 68.46 | failed | a UNSURE | 62 markers 0 missed but ended 1236 u from the goal |
| ksim_route_walk | fail | 5.76 | failed | a UNSURE | 8 bad legs, pinned at 1 |
| ksim_route_wall_start | fail | 1.17 | failed | a UNSURE | route 15.9 u for a 10.1 u move at -50631,-1160 (detour around a wall) |
| ksim_scenario_load | fail | 6.76 | failed | a UNSURE | 31 characters not within reach of the navmesh; nothing placed |
| ksim_server_native_default | fail | 3.05 | failed | c UNSURE | cmake script: 'default: the navigator is not the native one' |
| ksim_simlink | fail | 79.79 | failed | d UNSURE | 'far ring: a promoted member is still low detail' |
| ksim_siv_residents | fail | 39.90 | failed | a UNSURE | seated resident at y 1253.8, chair at 1320.0 has a mesh surface (66 u below) |
| ksim_slaver_caravan | fail | 24.63 | failed | d UNSURE | AI gives the caravan a trade trip, staying in the Hub |
| ksim_slaver_route_0 | fail | 128.75 | failed | a UNSURE | captive stayed >250 u behind the boss 1443 ticks (worst 978 u) |
| ksim_slaver_route_5 | fail | 126.21 | failed | a UNSURE | same as _0: captive 1441 ticks behind (worst 977 u) |
| ksim_slavers_capture | fail | 73.74 | failed | d UNSURE | seed 2 awake: 65 GET_UP at the wake then 171 FOLLOW_SLAVEMASTER (sequence expectation) |
| ksim_slavers_sheathe | fail | 80.30 | failed | d | known k16.15.86: seed 706960716 member 40864: weapon sheathed |
| ksim_spectate_fight | fail | 4.32 | failed | d UNSURE | two squadmates 5.84 u apart: allies stack under a swing (capture 6.98) |
| ksim_stair_chase | fail | 41.51 | failed | a UNSURE | raider runs the stairs at 37.9 u/s against run speed 70 (stairs slowed) |
| ksim_stair_silent | fail | 4.04 | failed | a UNSURE | the body never climbed (y 1079.3 -> max 1081.1) |
| ksim_stand_building | fail | 5.01 | failed | a UNSURE | the building's collision removed walkable ground |
| ksim_storm_door | fail | 3.15 | failed | a UNSURE | out -50610,-1159 -> -50642,-1095: walked 135 u on a 91 u route (backs off and retries) |
| ksim_straight_walk | abort | 0.96 | abort | b UNSURE | not straight: 2 points, end off by 0.32 u (-50649.36 -1137.46 vs click -1137.78); aborts after FAIL |
| ksim_taskprogress | fail | 31.10 | failed | d UNSURE | 'a roll succeeded at chance 0.9' (RNG roll expectation) |
| ksim_town_beds_shopNight | fail | 6.01 | failed | d UNSURE | shop does not open again in the morning (06.71) |
| ksim_walk_kinematics | fail | 5.65 | failed | b | 'taut path does not bend at the gap's vertex (the mesh changed)': message says so itself |
| ksim_world_fighters | fail | 19.35 | failed | d UNSURE | bad_function_call |
| ksim_world_follow_saveLoad | fail | 8.45 | failed | d UNSURE | bad_function_call |

## Passed (246) with time in s

knav_bake_cache_reuse 68.03, knav_bake_world_sample 408.04, knav_counter_arm 0.70, knav_deterministic 0.04, knav_door_occupied 0.09, knav_first_corner 0.02, knav_gate_leaf 0.37, knav_hub 0.67, knav_interior_walk 23.54, knav_navhash 12.81, knav_outpost_floor2 3.87, knav_outpost_floor2_bake 3.61, knav_route_shared 0.91, knav_snap 0.74, ksim_after_fight 11.92, ksim_aggro_drop 83.26, ksim_ai 110.81, ksim_arena_strides 27.30, ksim_army_travel 5.04, ksim_arrest_auto 59.42, ksim_arrest_vs_capture_a 54.70, ksim_arrest_vs_capture_b 52.24, ksim_arrest_vs_capture_c 50.40, ksim_arrest_vs_capture_d 53.85, ksim_arrest_vs_capture_e 47.46, ksim_arrest_vs_capture_f 106.07, ksim_arrest_vs_capture_g 52.33, ksim_bar_brawl 42.65, ksim_bar_brawl_s12 23.82, ksim_bar_brawl_thug 40.85, ksim_bar_brawl_thug_s12 29.35, ksim_bar_fight 180.07, ksim_bar_thugs 7.78, ksim_bar_thugs_s12 6.86, ksim_barman_node 12.17, ksim_bed_choice 15.39, ksim_bed_pose 0.32, ksim_bodyguard 4.70, ksim_buildings_build 19.67, ksim_buildings_place 7.51, ksim_bw_orders 133.73, ksim_cage_capture 16.06, ksim_cage_inside 11.42, ksim_cage_putin_shop 4.89, ksim_cage_scenario 16.64, ksim_cage_watchers 14.87, ksim_cage_wire 57.65, ksim_capture_actions 455.75, ksim_capture_live 49.53, ksim_capture_unreachable 45.66, ksim_carry_cage 6.09, ksim_char_names 4.72, ksim_chase_giveup 9.66, ksim_chase_intercept 11.05, ksim_chase_scen 23.14, ksim_chase_stuck 2.10, ksim_cheat_slavers 107.05, ksim_collapse 2.20, ksim_combat_armed 1.94, ksim_combat_facing 0.18, ksim_combat_flag 3.45, ksim_combat_flag_scen 5.06, ksim_combat_flag_scen_late 5.44, ksim_combat_join 2.09, ksim_combat_replay 0.77, ksim_combat_sim 7.98, ksim_counter_path 11.26, ksim_crawl 2.60, ksim_crowd_penalty 0.68, ksim_crowd_penalty_s12 0.53, ksim_crowd_ring 0.28, ksim_crowd_spacing 0.22, ksim_debug_spawn 13.34, ksim_demote_weapon 5.17, ksim_dialogue_events 145.00, ksim_dialogue_menu 90.26, ksim_door_plan 0.04, ksim_door_sweep 4.28, ksim_doors 24.71, ksim_economy_caravan 18.51, ksim_empty_machine 5.63, ksim_factionrel 14.73, ksim_far_squad_step 13.89, ksim_fight_1v1 88.78, ksim_fight_across_prop 1.06, ksim_fight_crowd 17.40, ksim_fight_crowd_real 24.81, ksim_fight_prop 1.70, ksim_fight_real 13.18, ksim_fight_spread 0.24, ksim_fight_synthetic 9.80, ksim_fight_trace 8.87, ksim_fight_trace_s12 8.48, ksim_fight_wall 0.39, ksim_follow_goals 20.70, ksim_food_raid_scenario 29.15, ksim_foyer_route 1.14, ksim_fresh_carry 6.46, ksim_gate_crew 60.28, ksim_get_out_of_bed 4.24, ksim_graft_cage_camp 6.09, ksim_group_settle 9.27, ksim_group_stop 11.13, ksim_home_walk 17.43, ksim_hub_residents 2.05, ksim_hub_stair_seam 0.08, ksim_hunger_stride 0.40, ksim_hunting_smell 2.06, ksim_hunting_smell_floor 27.93, ksim_indoors 6.11, ksim_interact_abandon 3.95, ksim_intruder_scenario 3.59, ksim_inventory_grid 4.13, ksim_item_stats 2.23, ksim_jobs 30.22, ksim_journey 25.68, ksim_ko_fate 0.23, ksim_ko_long 3.60, ksim_ko_stale_attack 2.40, ksim_ko_wake 2.35, ksim_kscen_doors 13.04, ksim_kscen_doors_server 7.00, ksim_kscen_fight 3.59, ksim_kscen_radius 7.15, ksim_leg_speed 2.48, ksim_limb_tint 16.15, ksim_lockpick_seq 8.44, ksim_los 4.49, ksim_manhunter_hunt 21.95, ksim_medic 8.77, ksim_medic_follower_patient 3.87, ksim_medic_hold_order 3.89, ksim_melee_table 1.65, ksim_member_slot 5.27, ksim_move_no_route 3.79, ksim_move_under_attack 0.30, ksim_native_nav 165.30, ksim_nav_bake_pool 29.81, ksim_nav_cache_key 2.02, ksim_nav_cache_prune 0.04, ksim_nav_resident 0.75, ksim_newgame 18.74, ksim_offmesh_travel 151.24, ksim_offscreen_medical 106.90, ksim_order_attack_far 0.35, ksim_path_corridor_save 3.85, ksim_path_offroute 28.08, ksim_path_retry 27.94, ksim_patrol_threat 17.08, ksim_perception_cheese 118.96, ksim_player_detail_follow 6.93, ksim_player_raids 73.21, ksim_producers 32.61, ksim_profile_wire 2.60, ksim_progress_scen 86.73, ksim_prospect 12.14, ksim_raid_goals 92.53, ksim_raid_loot 7.74, ksim_raid_occupy 9.58, ksim_raid_occupy_s12 8.43, ksim_raid_phases 8.60, ksim_raid_phases_s12 8.19, ksim_raid_takeover_scenario 39.93, ksim_raid_victory_stay 62.83, ksim_regions_squads 0.05, ksim_reload_hygiene 88.42, ksim_research_wire 2.51, ksim_residents_arrive 7.49, ksim_road_lookahead 78.37, ksim_road_normalized_walk 4.75, ksim_road_route 28.00, ksim_route_corners 1.78, ksim_route_longhouse 0.83, ksim_route_negative_cache 0.05, ksim_route_soak 2.77, ksim_run_away 18.00, ksim_save_import 8.65, ksim_saves 4.30, ksim_scenario_ai 6.89, ksim_self_aid 81.38, ksim_server_duel_armour 2.97, ksim_server_import 109.09, ksim_server_scenario_file 3.21, ksim_server_squad 3.00, ksim_shackle_orders 2.34, ksim_shackled_escape_scen 91.65, ksim_siv_floors 6.10, ksim_slave_escape 223.41, ksim_slave_goals 25.69, ksim_slave_loot 11.91, ksim_slave_obedience 222.94, ksim_slave_trade 12.00, ksim_slaver_deliver 58.95, ksim_slaver_route_npc 126.31, ksim_slavers_trading 109.95, ksim_slavers_trading_s12 94.78, ksim_sneak_break 22.73, ksim_soak_csv 8.27, ksim_spawn 0.22, ksim_spawn_biome 2.11, ksim_spawn_bounty 6.76, ksim_spawn_sex 2.13, ksim_spawn_stats 0.22, ksim_speed_modes 7.48, ksim_squads 14.45, ksim_stair_click 0.82, ksim_stair_walks 27.86, ksim_stolen_mark 4.20, ksim_stragglers 18.26, ksim_thug_walk 21.42, ksim_token_fights 21.22, ksim_token_speed 4.75, ksim_town_aggro 7.66, ksim_town_bar_realHeng 110.11, ksim_town_bar_realHub 10.91, ksim_town_bar_synthetic 22.82, ksim_town_beds_determinism 13.70, ksim_town_beds_sharedYard 5.42, ksim_town_beds_shooEscalation 123.31, ksim_town_beds_sleepAndWake 10.85, ksim_town_beds_staleDoors 4.42, ksim_town_beds_strangers 12.56, ksim_town_circle 2.22, ksim_town_fighters 12.09, ksim_town_fighters_s12 12.28, ksim_town_goals 0.29, ksim_town_guards 27.05, ksim_town_guards_s12 26.54, ksim_town_patrol 55.28, ksim_town_scorer 61.83, ksim_town_soak 8.59, ksim_town_state 3.37, ksim_trade 44.60, ksim_travel_town 5.80, ksim_venge_beams 19.24, ksim_venge_scen 11.85, ksim_wait_slot_aggro 0.20, ksim_wilderness 2.11, ksim_wilderness_gates 20.91, ksim_world_follow_carrotRecovery 10.67, ksim_world_follow_dayRegression 93.16, ksim_world_follow_scenario 7.60, ksim_world_follow_traceReadOnly 11.48, ksim_world_hub 29.87, kworld_pathing 0.21, kworld_towns 1.54

## Not run

- ksim_brawl_freeze: Not Run (Disabled) even with KSIM_NAV_TESTS=ON (disabled by its own CMake line).
