# Enter the Matrix: bug sheet
Started 2026-12-10. Sources: 2003-2025 reviews, forums, cheat sites. NOTHING is confirmed by us yet.
Status: reported -> seen (by us) -> cause found -> fixed (own switch) -> checked in play. Reproduce in xemu first: there too = the game's bug; only in our build = ours.

## A. Reported on Xbox, or in every version
| # | Fault | Where | Source | Status |
|---|---|---|---|---|
| A1 | Blue-screen crash, not every time; can come back after restarting the story | before the Mansion boss | GamingBolt, Xbox | reported |
| A2 | Random lock-ups | - | GameSpot, Xbox | reported |
| A3 | Crashes, missing or badly distorted sound, large parts of a level missing (one player; could be a bad disc) | - | MobyGames user, Xbox | reported |
| A4 | Enemy AI breaks (details not given) | - | GameSpot, all | reported |
| A5 | Dead guards clip through walls | - | GameSpot, all | reported |
| A6 | Some sounds drown out others whatever the balance setting | film scenes, driving | Worthplaying, Xbox | reported |
| A7 | Silly animation when climbing a fence | - | Worthplaying, Xbox | reported |
| A8 | AI never moves past a certain point | - | MyGamer, all | reported |

## B. Reported on PS2 / GameCube (check Xbox)
| # | Fault | Where | Source | Status |
|---|---|---|---|---|
| B1 | Player gets stuck in walls and objects | many | HonestGamers PS2; MyGamer PS2 + GameCube | reported |
| B2 | Drive into the building after the alley, right side after the first left turn: car goes inside and cannot leave | Get To The Hardline | AbsolutCheats, PS2 | reported |
| B3 | Niobe's legs sink into the floor (jump to get free) | Vertigo, Sparks' Training Construct | AbsolutCheats, PS2 | reported |
| B4 | Focus-run into the guard's room without shooting him: locked in for good, must reset | Airport, start, Ghost, after the metal detectors | AbsolutCheats, PS2 | cause guessed, fix written (ETM_FIX_TRIGGERSWEEP, not run) |
| B5 | Sword stays in hand after being hit by a blast while using it | after unlocking the sword | AbsolutCheats, PS2 | reported |
| B6 | Cutscene sound lags after a long pause | - | Guru3D user, PS2 | reported |
| B7 | Freezes on several films | - | MyGamer, PS2 | reported |
| B8 | Frame rate drops | - | MyGamer, PS2 + GameCube | reported |
| B9 | Levels too dark to see in | most except the Chateau | HonestGamers, PS2 | reported |
| B10 | With cheats on: black screen and freeze when loading | Breathing Room; Malachi And Bane 2; end of the Airport | AbsolutCheats, PS2 | reported |
| B11 | With unlimited ammo on: the flashlight can never be picked up | Water Way | AbsolutCheats, PS2 | reported |
| B12 | With cheats on and Easy difficulty: progress blocked | several | AbsolutCheats, PS2 | reported; Low Gravity cheat defect found + fixed (ETM_FIX_LOWGRAVITY), link not shown |

## C. Reported, version not stated (check Xbox)
| # | Fault | Where | Source | Status |
|---|---|---|---|---|
| C1 | Black screen, sound loops, cutscene never starts | Airport | Neoseeker | reported |
| C2 | Loading screen never ends | - | Neoseeker | reported |
| C3 | Player stuck in tight spots | - | MobyGames user | reported |
| C4 | SWAT officer bounces between invisible walls | - | MobyGames user | reported |
| C5 | Guards look away while the player stands in front of them | - | AVS Forum user | reported |
| C6 | Crashed car tumbles through building after building | driving | Dragonchasers | reported |
| C7 | Car drives through pipes, falls into a hole, spins in empty space | driving | fan site | reported |
| C8 | Scenery pops in | chases | MobyGames critic | reported |
| C9 | Big clipping errors | flying the Logos | Guru3D user | reported |
| C10 | Partner's driving AI is poor | driving | GameFAQs reviewer | reported |
| C11 | Camera swings about in hand-to-hand fights | fights | MobyGames user; blog | reported |
| C12 | Auto-aim causes wrong hit detection | shooting | ScouseGamer88 | reported |

## D. Reported on PC (an Xbox-based port may not have them)
| # | Fault | Where | Source | Status |
|---|---|---|---|---|
| D1 | Crash when loading after The Freeway (2 reports) | The Truck, Ghost | Guru3D | reported |
| D2 | Crash every time, both characters | The Chase | MyAbandonware user | reported |
| D3 | Crash late in the game | - | MyAbandonware user | reported |
| D4 | Story button does nothing | - | StopGame / Digital Foundry | reported |
| D5 | Character walks by itself | - | StopGame; MyAbandonware user | reported |
| D6 | Waypoint cursor, wall surfaces, paper particles vanish | - | StopGame | reported |
| D7 | 60 to 20 fps in slow motion, random drops, square wheels, wrong lighting | - | StopGame | reported |

## E. Where the developers knew it could break
Warning texts left in the game (read from the PS2 program; look for the same ones in default.xbe). Each marks a fixed limit that can run out.
They are places to LOOK for causes, not proven bugs. Raising a limit is often an easy fix on a PC.
| # | Their message (short) | Could explain |
|---|---|---|
| E1 | TRYING TO SPAWN ACTOR WITH INVALID SECTIONID | missing or broken enemies |
| E2 | Illegal XZ / Y-copying mode in checkcollision; Too many animating objects in 1 section | stuck in walls, sinking into floors |
| E3 | Infinite recursion / restarting in the action script | frozen AI, characters walking by themselves |
| E4 | Trigger connected to too many other triggers; invalid trigger callback | cutscene or story event never starts |
| E5 | async level load failed; async stream failed; CRC CHECK FAILED. HANDLE IT!! | endless loading, missing level parts |
| E6 | TOO MANY STREAMS; not enough free channels; AUDIO STREAM FAILURE NOT ALLOWED | missing or lagging sound |
| E7 | Too many items in draw list / texture chunks / portals; blit buffer overflown | missing walls, missing effects |
| E8 | Ran out of smash objects | broken scenery vanishing |
| E9 | Out of memory: failed allocating | random crashes and lock-ups |

## F. Not bugs: annoyances (optional changes, off = original)
Right stick only toggles first person, no camera control; awkward controls, little customising; first-person shooting very hard; Focus drains fast on Hard;
Agents trap you in corners; repeated enemy models; jarring cuts between film and game; David Perry said smarter enemy AI was dropped for lack of time.

## H. Likely causes found so far (PS2 code study, NOT tested; see research\driving_camera_timing.md)
| Bugs | Likely cause | Confidence |
|---|---|---|
| C6 car inside a building, B2-style traps | car/world contact deeper than 0.5 m cuts speed to 10% every step; ~34 mph at a 33 ms step can get that deep | medium-high |
| C7 car spinning in empty space | outside the level box, contacts and wheel forces stop; no rescue for the player's car found | medium-high |
| C11 camera swings in fights | camera jumps to the other side in one tick when walls block the view | high (mechanism) |
| C12 wrong hits | outside first person each person is tested as one ball | high (code), medium (as cause) |
| C9 Logos clipping | the ship collides as one ball of radius 40 | medium |
| C10 partner driving | asks for double the road speed, steers randomly when stuck | medium-high |
| C8 pop-in | per-object hide distances, 400 m limit, 200 m traffic box | medium |
| B1 C3 stuck in walls / tight spots | corner test at PS2 0x1c0690 treats leaving a corner as a hit when the character starts slightly inside; walking out moves 0% (checked in machine code + a Python copy) | high (defect), medium (as the cause) |
| A8 AI stuck at a point | path node reached only if dist2 < (radius-40)2: a radius-40 node is never reached, no give-up timer; also rooms unseen for 249 frames freeze enemies | high (defect) |
| C4 SWAT bouncing | AI presses Jump every tick while touching a wall (58 of 126 AI setups) | medium |
| C5 guards ignore player | one chest-to-chest sight ray; "noticed" resets after one failed look; one AI looks per tick | medium |
| A5 dead guards in walls | a body keeps one 42.5-unit sphere, no ragdoll | medium-high |
| B3 legs in the floor | script-set collision offset stays when its blend stalls, until a jump resets it | medium-low |
| E1 bad spawns | prints a fatal message but still spawns; a negative section id passes unchecked | from code |
| B11 flashlight never picked up with unlimited ammo | the flashlight is an MP5 pickup; the pickup rule refuses an MP5 while clip is full + 90 reserve, and the cheat keeps the clip full; the developers' workaround (remove one reserve bullet on a nearby trigger) is probably undone by later ammo | high (cause) |
| C1 cutscene never starts | a request is ignored while another cutscene runs; the same cutscene number never plays twice in a row; a failed load starts nothing, silently; scripts wait for an exact cutscene frame that is skipped if the counter jumps | proven mechanisms, medium which one hits the Airport |
| C2 endless loading | setup retries model/HUD/sound loads forever; the stream queue never drops a failed read, so everything behind it waits | medium |
| B10 cheat freezes | "All Weapons" adds one weapon per weapon type at each level start on top of up to 16 carried; a failed allocation returns NULL after the error box | low |
| B4, B6 | triggers checked at one point per frame (a fast run can skip one); nothing keeps cutscene sound in step with the picture | guess / from code |
Sources: research\movement_ai.md, research\loading_triggers_sound.md (PS2 code study, nothing run).
Timing: game logic = fixed 1/60 s ticks; driving runs at 30 fps and car physics + car AI step once per DISPLAYED frame (33 ms, 50 ms when late).
So higher frame rates need in-between frames, not a higher target. Check every number on the Xbox program.

## G. From the user
- G1 Movement feels like turning on a pivot; wants camera-relative free movement and right-stick camera (2026-12-13, played level 1). Optional, off = original.
- G2 Right stick should be a real 360 degree third-person camera. Today it switches to first person, where looking around is on a stick with inverted controls. Wants: free camera on right stick, no forced first person, not inverted (invert as an option). Status: reported, to be checked and fixed (2026-12-13).

## Status of fixes (2026-12-15)
Written, never built or run: B1/C3 corner (ETM_FIX_CORNER), C12 aim, C10 partner, B11 flashlight, C1 give-up, C4 AI jump, C6/B2/C7 car rescue, C11 fight camera, A8 freeze, E1/E4/E7 limits. C5 notice is written but OFF by default. Not written: A5, C9, B3, B4, B5, A7, B10, B12 (reasons: research\bugs_fixes3.md). Proof: log line "FIX FIRED" (ETM_FIX_LOG=1 for more). Nothing is seen in play yet.

## Status of fixes (2026-12-16, round 4; research\bugs_fixes4.md)
Written, never built or run (game\src\game\fixes4.cpp): B4 door triggers missed while trigger tests are skipped (ETM_FIX_TRIGGERSWEEP, cause of B4 is a guess), Low Gravity cheat never toggles and can stick on (ETM_FIX_LOWGRAVITY, defect proven in code, link to B10/B12 not shown), developer error screen as a non-blocking overlay (ETM_ERROR_OVERLAY=1, opt-in until tested). Still open, reasons in bugs_fixes4.md: A1 (not found; Chateau boss = B3_MC_09 Cain and Abel), B10, B5, B3, A5, C9, A7.
