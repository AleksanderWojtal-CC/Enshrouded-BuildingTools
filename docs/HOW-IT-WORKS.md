# How the mod works

This is the design overview. Exact addresses and the research history are in
[reverse-engineering-notes.md](reverse-engineering-notes.md). All addresses are RVAs in the
2026-10-20 1.0 client unless noted; the 0.24.1 section of the notes lists what moved in
Patch #1 (1.0.1.0); Hotfix #4 (1.0.1.1) and Hotfix #5 (1.0.1.2) needed no changes.
The update of 2026-12-01 moved many struct fields and code sites; 0.35.2 follows it (see the reverse-engineering notes, "0.35.2").

## Loading

Windows loads `dinput8.dll` from the game folder before the system one, so the mod is
a *proxy DLL*. It exports `DirectInput8Create`, which loads the real
`System32\dinput8.dll` and forwards the call. On load it starts:

- an **init thread**, which waits for the game to unpack, finds all code by byte signatures
  and installs the hooks. If any required signature is missing, the mod does nothing and
  logs why.
- an **input thread** for the hotkeys and a **mouse hook thread** for Q + wheel and the
  tools wheel.

No C runtime is linked. The DLL has its own entry point, `memcpy`/`memset` and a stack probe.
Hooks are 5–10 byte inline jumps to a relay within ±2 GB of the target, plus a
trampoline holding the stolen instructions; relays, trampolines and the replace blit
share one 64 KB block next to the game image. If another mod already put a jump at a
function's entry, the hook chains to that jump. Two functions that Creative Mode also
finds by their first bytes (`PayCost` and 9bc1a0) are not patched at all: the mod
retargets the `call` instructions that reach them instead, so both mods work whichever
starts first. The play-state UI (the menu's entry point) is reached the same way, through
its one call; Find and The Worst Map Mod hook its first bytes, so when its signature does
not match the mod looks for it with the 18-byte prologue left out and calls whatever the
call reached before.

The DLL also works when loaded by another loader (for example as `BuildingTools.dll`
listed in the XHL Native Core's `dinput8-chain.ini`, or by Shroudforge from
`mods/building-tools/` through its `native-plugin.ini`): everything starts from `DllMain`,
and the ini, log, languages and blueprints are kept next to `enshrouded.exe` (the folder of
the process's exe, not of the DLL). The Vulkan drawing needs the DLL in the process before
the game looks up `vkGetInstanceProcAddr` (it patches the game's `GetProcAddress` import);
the dinput8 proxy, the XHL chain and Shroudforge (which loads native DLLs while it still
holds the game's entry point) all do that. Only one copy runs per process: the first copy
sets the environment variable `BUILDINGTOOLS_LOADED` to its path, a later copy (two loaders
set up at once) returns from `DllMain` without doing anything and leaves its path in
`BUILDINGTOOLS_SECOND_COPY`, which the first copy writes to the log.

The Shroudforge package's manifests (`package/shroudforge/`) must use only the fields and
link names Shroudforge accepts, or it rejects the whole mod ("Mod rejected ... unsupported mod
link"): `mod.json` fields id, name, version, description, authors, license, icon,
dependencies, capabilities; `extended.mod.json` links only source, source-github, issues,
wiki, website, store and support-* (the Nexus page is under `website`).

Shroudforge (checked at its 1.7.9 source) hooks its own building cursor and building dispatch
through per-game-build profiles; for the current client build (26430625) its profile has no
code hooks, and the patches it does install (unlimited flight, no fall damage, stamina) are in
functions this mod does not touch. Its main menu patch is in the title screen's menu builder,
not in the play-state UI. Recheck when Shroudforge adds hooks for a new game build.

## The game's building pipeline

Enshrouded's engine is an ECS. Building runs in the `player_building_blueprints`
(placing) and `player_building_dismantle` (removing) systems. In single player both run
in the in-process **server world** and in one or more **client prediction worlds**.

For one click the server does:

1. **Dry run.** `PlaceShape` (48a660) or `RemoveShape` (48b180) measures the shape through
   the voxel blit with a "count only" flag and appends cost entries to the undo step's
   cost list.
2. **Payment.** `PayCost` (48eeb0) charges (or, for removal, refunds) the list via the
   player's inventory transaction.
3. **Commit.** `PlaceCommit` (487270) or `RemoveCommit` (487af0) writes the voxels and adds
   one undo record to the current undo step.

Clients receive the result as voxel data from the server. That is why the mod acts only
in the server world: clients only lend their live aim cursor and skip their prediction.

## Area mode

`place_hook` (on `PlaceShape`) and `remove_hook` (on `RemoveShape`) turn clicks into
corners. Corner clicks build and remove nothing, and the following commit is suppressed.
On the last corner, the area is planned (`core::plan_fill`):

- Corners are stored as **shape centres** from the shape's bounding box. The cursor
  position depends on which face was clicked, so it can't be used directly.
- Shapes are laid exactly one shape size apart, starting at corner 1, with
  `round(distance / size) + 1` shapes per axis.
- Fill modes keep the boundary cells (hollow) or only the side boundaries (walls).
- Thickness `t` keeps cells within `t` of the boundary (hollow, walls).
- Roof fill (`core::plan_area`, `core::roof_column`): each column's distance `d` from the
  eave (gable / gambrel: across the shorter side, turned: the longer; hip / mansard: to the
  nearest edge; shed: from one side) gives its top via a profile (linear; gambrel and
  mansard steep then flat) scaled so the ridge distance `D` reaches the roof height. A flat
  area grows upward to `D + 1` shapes (about 45 degrees); a 3D area keeps its height. A
  column holds the shapes from just above the previous column's top up to its own, `t`
  deeper, so the steps touch. Overhang widens the plan on every side and extends the
  profile to negative `d`, so the plan also grows downward (`roofBase`). The preview shader
  (`cells.vert`) repeats the same rule from bits packed into the push constants.
- Cone and dome roofs (`core::roof_round_span`): the outline is the full round fill's ellipse
  of the plan (overhang included). With `r` = the column centre's distance from the middle,
  1 on the area's ellipse, the top is `h * (1 - r)` (cone) or `h * sqrt(1 - r^2)` (dome; a flat
  brim past `r = 1`), rounded; `h` as for the hip roof. A column runs from just above its
  lowest 4-neighbour's top to its own top, `t` deeper. The preview computes the cells on the
  CPU (bits). On a server they travel as the roof fill with thickness field 3 (no other roof
  sends it) and roof pose `(shape - cone) * 3 + thickness - 1`.
- Round fill (`core::round_inside`, `core::round_keep`): a cell of the round's plane is in
  when its centre is inside the ellipse that fills the box (half: centre on the middle of one
  side, quarter: on a corner, the ellipse twice as big). Hollow keeps inside cells within one
  diagonal step plus `t - 1` straight steps of an outside cell, so the wall is face-connected
  (no diagonal gaps); past a half's or quarter's straight sides the ellipse continues, so those
  sides stay open. The plane is the ground plan, the vertical plane of an area one cell thin,
  or (lying) the cross-section across the longer horizontal side; the shape repeats along the
  remaining axis. The preview computes the same cells on the CPU and uploads them as bits.
  On a dedicated server the round settings travel as the roof fill with roof poses 10..15.
- Diagonal fill (`core::diag_keep`): a 4-connected digital line from one corner of a plane
  of the box to the opposite one. Cell (u, v) in box space is kept when
  `f = u * dv - v * du` lies in `[-W/2, W - W/2)`, `W = t * (du + dv)`, so consecutive cells
  share faces and `t` widens it by whole steps. The plane is the ground plan (standing), the
  plane of an area one cell thin, or (lying) the upright plane along the longer horizontal
  side; a flat lying area grows upward to a 45 degree ramp. It repeats along the remaining
  axis. On a server it travels as round values 18..23 (no round uses them).

Every position is dry-run priced in the game's own cost list, so the normal payment step
charges the total. The single commit is then replaced by one commit per position.

**Undo budget.** An undo step holds at most 32 records, and the record pool and snapshot
memory are small (about 30 small blocks in total). When they are full, the game drops
the oldest undo steps, even the one being written, which corrupts the pool. The mod
therefore records undo only while the current step's own records clearly fit. The rest
is committed without undo, and the step's cost list is trimmed so undo refunds exactly
what it takes back. A hook on the "drop undo step" function (492480) detects any loss.

**Preview.** The client cursor's hover function (28e2f0) runs every frame. When the
hammer aims at an existing block, it highlights that block's voxels with one looped VFX
per voxel. The mod starts its own set of the same highlight, using the same start,
stop and time functions on the same thread, along the 12 edges of the area being set
up. Up to 256 voxels are used, thinned evenly. The effect is drawn on block surfaces,
so edges in open air stay invisible. The game's own blue ghost block is a tinted model
render, which the mod does not reuse.

The live corner is the live cursor position plus corner 1's offset from cursor to shape
centre. Where the cursor sits inside the shape depends on its rotation (it follows the
aimed face), so the offset is turned into the shape's frame with corner 1's rotation and
back out with the live cursor's.

**Drawn 3D box** (`DrawBox=1`, default; `src/vkdraw.h`). The game renders with Vulkan and
gets `vkGetInstanceProcAddr` with GetProcAddress, so the mod patches that one import and
hands out wrappers for the few Vulkan functions it needs. At each present it records its
own small command buffer (own render pass, pipelines, fence and semaphore per swapchain
image) that draws into the image being presented; the submit waits on the game's present
semaphores and the present waits on the mod's. The camera is the client cursor system's
(position and rotation each game frame), predicted a quarter frame ahead because the frame
on screen is drawn from slightly newer data (`DrawBoxDelay100=-25`). The game's scene depth
(the depth image of its last world pass with an HDR colour target) is sampled, so parts
behind the world are drawn dimmer; points near the player's character (a capsule below the
camera's look-at point) never count as in front. The blocks inside are one instanced draw
(one instance per grid cell; only faces between a kept and a left-out cell are drawn). For
delete and overlap replace the client world's own "is this blueprint blocked" query (the
hover function's call at +0x2ff) is run over the area in 16-voxel regions, 1.5 ms per frame,
and one bit per cell goes to the shader through a small host-visible buffer. If the GPU
offers fewer than 144 bytes of push constants or anything fails, nothing is drawn and the
edge highlights come back. Client only: the server never loads these hooks.

**Base-area box** (`Preview=2`). The renderer of the build-zone borders reads the client
world's BuildZoneVisualizationState (world+0xffd0; 0xffc0 before Patch #1) through a getter once per frame; the
flame altar cursor fills its preview box there (min/max in metres, valid flag). The mod
redirects that one getter call and returns a copy of the state with the area's box, so
the game's state is never written.

**Partial actions.** Before an area or connected action is paid, the mod checks whether
the whole cost list is affordable, using the material counts of the picker's lists
(`updateInventoryStocks`, noted every frame: backpack plus magic chests, all bases with
GlobalMagicChests, exactly what the charge takes from). If not, it finds
the largest number of shapes, in planned order, whose costs are, cuts the cost list and
the queued shapes to them, and for Replace rebuilds the refund from a per-shape log of
repainted old-material voxels, so refunds and undo match the shapes actually written.

## Replace

Placement normally never touches existing building voxels. Materials 0x80–0xff are
building materials, 1–0x7f terrain, 0 air. The mod patches the existing-material checks in
the voxel blit callback (a81350) with `src/cave.S`. In Replace mode an existing building
voxel of another material is counted and handed back to the point where the game picks
the write path by the new material: a building material takes the block path (material
byte, density byte 0), a terrain material the terrain path (material and density byte).
The terrain path sees the old block as density 0, so it always writes.
An existing terrain voxel (material 1–0x7f, density > 0) that the removal dry run allows
is repainted too: a new building material takes the block path; a new terrain material
keeps the voxel's density and is priced by it (full shape then raises the density to the
shape's, as the game's terrain placement does). The cave tallies terrain in density units
(255 = a full voxel) and the refund turns them into density / 255, the unit the game's
removal uses. Materials the game would not let you remove at that spot are left alone: they
are found by a removal dry run, which feeds the `allow[]` table.

The dry run runs with the patch active, so the game prices exactly what will be written.
The counted old voxels go through the game's refund builder (48ae10), and the resulting
entries are paid back after the charge.

**Refund pop-up.** Items added by an inventory transaction produce `PickupEvent`s (the
"+N item" pop-up) only if the transaction has an event writer and flag bit 0. The
placement system has no such writer. The mod records the dismantle system's writer per
world (from the system dependency block copied by 9bc1a0) and plugs it into the
placement transaction before refunding.

**Undo.** The game's undo refunds the step's cost list (the new material) and restores
the old voxels. The mod remembers, per undo step, the refund it paid for the shapes that
undo covers. When undo refunds that step, the mod first takes the old material back. If
it is no longer in the inventory, the undo is refused.

## Connected replace (fill bucket)

With Replace style "connected" in Prefab mode, the click starts a breadth-first walk
over a grid of cells the size of the selected shape, from the aimed shape along the six
world axes. Each new cell is probed with a removal dry run (`RemoveShape` with refunds
suppressed), which reports the volume of every material it would remove there; a cell
joins when it contains the clicked material (the building material with the most volume
in the first cell). The walk stops at `FillLimit` cells. The found cells are then priced
and committed like an Area replace in overlap style, with the blit's allow table holding
only the clicked material, so other materials in the same cells are left alone.
The clicked material can be terrain too, when the removal dry run reports it (a terrain
material is selected). When the clicked material is a roof material (`isRoofBlock` in the
game's material config, looked up the way the removal table builder does), the walk
also takes the 20 diagonal neighbours, so it follows sloped roofs.

## Connected delete

With the same style, a right click starts the same walk from the dismantle system's
dry run (`RemoveShape`). Removal builds a 256-entry "may remove" table per material
(48f1c0) both in the dry run and in `RemoveCommit`, and the removal blit leaves every
voxel whose entry is 0. The mod redirects both calls; while it removes connected cells
on its thread, every material but the clicked one is cleared from the table. Every
found cell is then dry-run in the dismantle's own context (so the game builds the
refund for the clicked material only) and committed with one `RemoveCommit` per cell,
with the same undo budget as Area remove.

Area remove commits only the shapes whose dry run found something (`g_rpendHit`, from the
dry run's result or its volumes via the refund builder tap `g_volTapTid`); a shape of air
would cost a `RemoveCommit` and remove nothing. Skipped shapes add no undo record, so the
undo budget covers more of the box. The log gives the time of pricing and of the commit.
The box preview's block read (`occ_update`, the game's blueprint-blocked query per 16-voxel
region, at most 1.5 ms a frame) pauses 500 ms after each full pass over the box, except for
2 s after the mod placed or removed something (`occ_refresh`), when the game is still
applying the edit.

## Magic chests of all bases

With `GlobalMagicChests=1`, building and crafting use the magic chests of every base
(flame altar area), not only the one the player stands in.

The game keeps every base in a `PlayerBases` system (one in the server world, one in
the client world): the number of bases at +0x24 and up to 16 records of 0x130 bytes from
+0x30. A record starts with the list of the base's magic chest entity ids and holds the
base's area box. Three places in the game use "the chests of the base the player is in",
and the mod widens each of them. All three are reached through redirected `call`
instructions; the game functions themselves are not patched.

1. **Payments and crafting (server).** An inventory transaction (building costs,
   crafting, station queues) takes from the backpack and then from the chests that
   `ChestList` (468660) returns for the player's position. The mod returns the chests of
   every base instead, the current base first, so local chests are used before distant
   ones. Outside every base, where the game would answer "not in a base", it returns all
   bases' chests too. Two callers keep the normal list:
   - the **loot deposit** (`area_deposit_trigger`), which would otherwise put loot into
     chests of other bases;
   - **client worlds** (the UI's per-recipe checks ask several thousand times per
     second). Their counts come from the client stock map below, so widening them would
     only cost time; in testing it dropped the game to 2 FPS with a crafting bench open.
   If the deposit's call site is not found in a game version, only the building systems'
   payments are widened (a thread flag set in `pay_hook`) and crafting stays local.
   One client-world change is needed: the crafting menu chooses "backpack only" when
   its chest list is empty (a base without chests of its own, or no base), and
   "backpack and chests" otherwise. In that case the mod hands it one chest of another
   base, so the menu takes its counts from the client stock map (all bases) and lets
   the craft go to the server, which then uses every base's chests.
2. **Client stock map (picker, ghost, crafting menu).** The client's
   `cache_crafting_stock` system adds up the current base's chests into one stock map,
   40 chests per frame, through the iterator `ClientStock` (4680b0). The material picker,
   the red "missing materials" ghost and the crafting menu read that map. For the length
   of each iterator call the mod points the base's chest list at a list of every base's
   chests and restores it afterwards. The list starts with the base's own chests, and the
   pointer is swapped in before the count and out after it, so another thread reading the
   record never sees an id past the end. The list is rebuilt only when a new pass starts
   or the player changes base. Outside every base it uses the first base and a point
   inside that base's area, so the map is built for the player anywhere.
3. **Server cursor check.** Before a click turns into a building action, the server
   (`server_cursor_no_prediction`) runs the same missing-materials check as the client
   (2865e0). It counts the material in a per-base stock map (`StockCount`, 469610), and
   those server maps do not hold what the chests contain (they read 0 in testing even
   for materials in the local chests). For a material that is only in another base, the
   server therefore dropped the click: the animation played, nothing was built or paid.
   With the option on, the server's count answers "plenty" and the payment (1) decides:
   it takes from every chest, or refuses the placement when there is not enough
   anywhere. The client's check is unchanged and still turns the ghost red when you are
   short. In a hosted game, server and client worlds are told apart by the client world's
   system, which the mod learns in (2); until then the check is left alone. A dedicated
   server has no client world, so there every count answers "plenty" (before 0.33.1 the
   server counted only the local base and dropped the click, #57). The two `StockCount`
   calls are found by scanning the missing-materials function for calls to it (exactly
   two), since their offsets differ between the game (+0x137 / +0x2d7) and the dedicated
   server build (about +0x140 / +0x2fb); with fixed offsets the server logged "not
   available (game code differs)".

Chests whose entity is not loaded are skipped by the game itself (the entity lookup
fails), so a base far away may only count once the game has it in memory.

## Object undo

The game can undo a placed object: an undo record of type 1 (entity id, dismantle method)
makes its undo remove the object with the same function that picking an object up uses
(it destroys the entity and plays the pick-up effect), after refunding the step's cost
list. The game switches this off in three places, and the mod opens all three while
Object lines is on:

1. The place-object system starts an undo step only for a few item kinds. A small patch
   at that test also starts it for every object (single placements, and the click that
   ends a line; never for a click that only marks a point, whose step would refund
   something that was not placed).
2. PlaceProp adds the undo record only when a check says so, and that check always says
   no. The mod redirects that one call.
3. The server cursor tells the client whether undo is possible with the same item test.
   The mod redirects that call too, so an object in hand also gets "can undo".

With an object in hand the game never reads its undo key: only the hammer's controls
produce the BuildingUndo input. The mod reads its own key (default Y, `ObjectUndo`) and,
in the client's action code, sets that input for one call of the game's undo-key
function. The game drops an undo request while the place animation still plays, so the
press is sent again every 0.3 s for up to 1.5 s until the undo's refund runs. Lines use
the existing undo budget (one record per object, at most 30 per step).

## Exact rotation and nudge of objects

`props.h`. The place-object system takes an object's position and rotation from the
player's place cursor: the transform the player's game sends with its input every frame
(`ClientPlayerInputData` +0x2f8, the server's `PlayerInput` +0x300; for some modes the
aim at +0x330 / +0x338). That cursor is the ghost `client_cursor` works out each frame.
So a dedicated server places an object wherever the client's ghost is, and the feature
needs nothing on the server.

- **Ghost.** `client_cursor` first gets the spot and the surface normal from the cursor
  transform (the one Object lines reads; its +0x18 is the normal, not a rotation), then
  the placement check (2994d0) turns them and the game's own turn into the object's
  transform (position, rotation quaternion) and stores it, once for the place cursor and
  once for the aim. `prop_check_hook` (both calls) puts the turns and the nudge on top of
  what it stored: rotation = the game's rotation × turn (about the object's y) × tilt (x)
  × roll (z), so the game's own turning still works and the mod's turns follow the
  object; the nudge in cm along the object's axes as the game holds it (before the mod's
  turns, so the turns turn the object where it is), or the world's. The game then draws
  and sends the moved ghost. The check does not store a transform every frame (an invalid
  ghost): the mod keeps the game's last one and puts the turns and the nudge on it again,
  so a key pressed meanwhile shows at once.
- **Keys kept from the game.** The game reads the keyboard only through raw input
  (`WM_INPUT` -> its import of `GetRawInputData` -> its keyboard handler, which skips a key
  whose `MakeCode` is 0xff). The mod points that import at `raw_input_hook`: while an object
  is in hand (no menu, settings window or other screen) a key whose scan code is bound to an
  object action (also the fine-step key; never Shift / Ctrl / Alt alone or mouse buttons)
  reaches the game as 0xff, so the player does not walk or crouch. The mod reads its keys
  with `GetAsyncKeyState`, which this does not touch. No stuck keys: a release is kept back
  only when its press was, and a key the game saw go down also gets its release; a key still
  held after the object left the hand reaches the game with its next repeat. Default keys
  are all on the numpad (since 0.34.0-dev5); an ini without `ObjectKeysLayout=2` whose object keys are all the dev4 defaults (arrows, Ctrl) moves
  to them once.
- **Keys.** The nudge keys follow the camera: right / left and away / closer step the
  axis of the nudge's frame (the object's or the world's) that points most that way,
  level (`core::prop_nudge_axis`); numpad + / - the one most up. The placement check (red ghost) has already run on the
  game's spot, so a nudge can push an object into a wall.
- **Input.** `input_encode_hook` compares the place cursor and the aim that go out with
  the last 8 ghosts. Still a ghost from before the move: the mod moves it for that packet
  (and puts it back after the encoder ran). The result is logged on each click.
- **Single player.** The place hook does the same for the click's place info, in case the
  in-process server got the ghost from before the move.

With the other object features:

- **Overlap objects.** 29bfb0 runs after the placement check, on the moved transform (on
  the client and again on the server). Without the option a nudge into another object
  turns the ghost red (bit 8); with it the bit is cleared and the objects can merge. A
  nudge into voxels passes either way (the collider query does not test voxels).
- **Free placement.** The free cursor replaces the cursor transform before the placement
  check, so the turns and the nudge go on the ghost in the air the same way.
- **Object lines.** The click's place info is moved to the moved ghost
  (`prop_place_fix`) before Object lines reads it, and `prop_ghost` moves the lines'
  ghost (`g_ghost`) by the same nudge. So the clicked points carry the nudge (the whole
  line moves) and every object gets the click's rotation with the turns, then the line's
  own turn (`obj_spot_rot`). With the reference plane Ground the spots stand on the
  ground, so `obj_plan_body` tests the ground without the nudge's height
  (`prop_nudge_dy`) and adds it back to the spots and the drawn path.

The values are plain settings (`[Objects]` Turn, Tilt, Roll, NudgeX/Y/Z,
`NudgeWorldAxes`), changed by keys while an object is in hand (they stay the game's
otherwise) or in the Object settings window; keys write the ini 2 s after the last press.

## Dedicated servers

`enshrouded_server.exe` loads the same DLL (`g_dedicated`, from the exe name). It has
the server-side building code, so every server hook installs; the UI, input and preview
hooks are skipped. The server never sees a player's keys, so the client sends them:

- **Client.** `input_encode_hook` wraps the encoder of `ClientPlayerInputData` (client
  3a5640, sent every frame). After the original runs, the mod's state is packed into
  the lowest 16 bits of the int64 camera position x/y/z (`core::net_pack`: tag, on,
  area, replace, style, fill, corner count, a 3-bit click counter, a check word). That
  moves the camera by under 0.02 mm and is sent losslessly. While a building item is in
  hand the encoder is also told to send the secondary (aim) cursor transform, which the
  game otherwise sends only while the right button is held, so Replace has an aim.
- **Server.** The decoded input is the PlayerInput component: camera at +0x28, primary
  cursor at +0x300, aim at +0x338. `NetScope` loads the clicking player's settings and
  area corners into the mod's globals for one hook call and saves the corners back.
  The dismantle context holds PlayerInput at +0x58; the blueprint system fills that
  field only after `PlaceShape`, so `place_hook` takes PlayerInput from the caller's
  frame (the cursor component it read the transform from, rbp-0x58 = xf-0x118).
  A player whose camera bits fail the check (no mod) or with the mod off builds vanilla.
- **Corners in step.** The client counts its own corner clicks and mirrors the corners
  for its HUD and guide lines; the server uses the client's count and click counter
  (`core::net_corner_index`) to skip repeated clicks and restart when it missed one.
- **Remote or local.** The client mirrors corners only when no in-process server world
  builds (`remote_session`). The server world reads the building cursor only while the
  hammer or a material is in hand, so the choice is made only while the game draws its
  building box (`building_now`: no server world read for a second of building, while this
  game's own blueprint system reads the cursor, = remote; flying stops both reads)
  and kept when the player switches to a weapon or tool. Mirrored clicks also need the
  building box, so attack and mining clicks never count as corners. The hoe, seeds and the
  wrench draw that box too: `building_screen` also wants the hammer's HUD screen (29, its
  catalog 30, the mod's 52) or screen 1 with the blueprint system reading the cursor (a
  material in hand).
  Switches made outside building (Creative building, Blueprint mode) are refused only
  when the session is known to be remote (`remote_known`), not while it is undecided.
- **Flying.** The blueprint system stops reading the cursor while flying (as with the free
  camera far away), so its item is the shape held before. The client cursor's query
  (`cursor_query_hook`, 4th argument) still gets the selected shape every frame
  (`g_queryShape`). The aimed cell comes from the ray hit (`query_cursor`); a hit on two grid
  lines (near a block's edge) steps across the face the cursor's normal points out of.

## Hosted games

A game you host runs every player's building in its own server world, so before 0.35.4 the
host's settings (Replace, Area, fill, the host's aim) were applied to the friends' clicks too;
with Replace on, a friend's click found no aim and placed nothing. Now the server-world hooks
first ask whose click it is (`foreign_input`):

- Only PlayerInputs the server world's cursor read used lately are judged (`srv_input_note`).
- The host's own PlayerInput carries the camera this game's input encoder sent:
  `input_encode_hook` notes the last 128 cameras (`sent_cam_note`, before and after the
  settings bits). A camera that matches one, or lies within 2 m of this game's camera
  (`latest_cam`), is the host's. When the encoder sent nothing lately the click is the host's
  too, so anything unsure behaves as before.
- Another player's click runs under `NetScope` as on a dedicated server (their settings from
  their camera bits, their own corners, their aim at +0x338). `HostState` keeps the host's
  settings and corners aside and puts them back afterwards; a toggle the host changed during
  the click stays. `g_foreignTid` marks the thread meanwhile: messages and sounds are skipped,
  the exact window and this game's camera and ray are not used. The pending commit
  (`Pending.foreign`, `RemovePending.foreign`) stays quiet as well.
- The dismantle's piece check (`bt_piece_check`) leaves another player's piece removal to
  the game: their PlayerInput is at the dismantle context's +0x58 (rbp+0x50+0x58 in the
  2026-12-01 client).

## Off switch

`ToggleMod` (F5) sets the mod back to vanilla: Prefab mode, Replace, free placement and
creative building off, corners cleared. All hooks stay installed but pass everything
through, and the other mod keys are ignored until the key is pressed again.

## Free placement

The place cursor transform is computed in 28bc80 from the aim ray. With free placement
on and a building shape selected, a post-hook replaces the position with
`camera + forward × distance` (camera position and rotation from the cursor system),
snapped to the 0.5 m grid, with the last valid rotation, and marks the transform valid.
The game then shows its normal ghost there and places at it.

Objects use the same cursor (query mode 4), so free placement works with an object in
hand too (for an object the transform's +0x18 is the surface normal the placement check
turns into the object's rotation; the last valid one is kept). The object wheel has the
Free placement entry, and the building box shows only the object rows then.

An object snaps to the 0.5 m grid only when the game would snap it: the cursor query
(28c430) sets its byte +0xe from the item's `CursorConfig.translationConfig`
(`defaultSnapping`, `canToggleSnapping`) and, for items that can toggle, the player's
`InVoxelGridSnappingMode` flag (the snapping key). With that byte clear the free position
is `camera + forward × distance` unrounded, so the object moves smoothly. Blocks always
stay on the grid. The object's rotation does not depend on the snapping key (its axis
rotation configs come from the item alone), so nothing changes there.

## Overlap objects

After the placement check, `29bfb0(flags, sys, query, transform, ...)` tests the held item's
placement collider at the ghost against the physics and sets `CursorFlag` bit 8
`AreaOccupied` on a hit (the placement check sets the same bit for an uneven surface).
Any flag bit makes the ghost red and the click void. The function runs twice in the
client's `client_cursor` (place cursor, aim) and twice in the server's
`server_cursor_no_prediction`, which tests the transform the client sent and then ORs in
the client's own bits 0, 8, 10 and 15. With `[Objects] AllowOverlap=1` the mod redirects
every call of it (`hook_calls`) and clears bit 8 and bit 10 `InvalidSurfaceNormal` (the
item's attach-angle rule: floor / wall / ceiling; the placement check also turns it into
bit 8 when the cursor hit another entity) when the query's item (+0x60) is an object.
Bits still left are logged by name. So the ghost turns valid and a server running the mod (single player, a hosted
game, or a dedicated server with the mod and the option) takes the click; a server
without it still refuses. `PlaceProp` itself does no collision test.

## Place items from the hotbar

Source: `src/placeitems.h` (research history in the notes, "Placing inventory items" and the
0.35.0-dev sections). A placed item is the game's own world item pickup (the kind lying in
ruins): a pickup template with `CurrentTransform` + `PickupItem` + `PickupItemModelSetup`
spawned through the game's spawn function 95f7f0, so the game draws it with the item's model,
saves it and takes it back with its own pick-up (E).

- **Client.** The hand item is read from `client_cycle_inventory_stock`; simple items only
  (EquipmentSlotType none / Arrow / FishingBait / Consumable, no per-item data, no container,
  blueprint or placeable object). G (`[Keys] PlaceItem`, polled in the input thread) turns
  place mode on for that hand item; it goes off on G, a hand change, a menu or another screen.
  The right mouse button is taken in the low-level mouse hook while place mode is on. The aim
  is the game's physics ray (a0e090, the call `client_cursor` makes; world and player copied
  from the cursor's deps at each capture) with `IgnorePlayers`, character colliders and the
  own capsule skipped, nearest hit first; a voxel ray through the block world is the
  fallback. Within 12 m of the camera. A marker and a hint box above the hotbar (with the
  game's key icons) show the spot and the keys.
- **Request.** The request rides in the player's input packet as an Inspect item action with
  a marker in its secondary slot, kept in every packet until the game's own item action
  version changes, so the server never replays the player's last real action.
- **Server.** The Inspect handler call is taken over for marked requests: a transaction like
  the game's Trash removes one item from the owner's inventories, the pickup is spawned at
  the aim with the item's template (item's own, else the generic one seen at runtime and
  kept in `BuildingTools-PlaceItems.ini`), and the transaction is applied only if the
  spawn gave an entity (else rolled back: nothing taken). The pick-up grant scales the
  amount by the world's loot multiplier for some categories, so those are placed with
  amount 0 (the game clamps it to 1): picking up gives exactly one. The grant code is
  checked byte for byte at start; if it differs the server refuses placing.
- Requests from other players and clients in a joined world are refused for now.

## Creative building

With `CreativeBuilding=1`:

- **Payment.** `PayCost` is reached through redirected `call` instructions, so the mod
  knows which game system is paying (the return address). For the calls of the
  blueprint (place), dismantle (shape and prefab) and undo systems it returns success
  without touching the inventory; every other caller (props, crafting, chests) pays
  normally. Replace's own refund of the old material is skipped too.
- **Preview.** The client's "missing materials" check (red ghost, Build greyed out) is
  answered with "enough" for building shapes and prefabs.
- **Material picker.** The picker's lists are rebuilt every frame by
  `updateInventoryStocks` (4076b0) from the backpack, the magic chests and the
  favourites. While the hammer is out, the mod adds every item of the terrain, block,
  roof and overgrowth item groups (count 0) to the list on screen, in its "backpack and
  magic chests" order only, just before the game finalises it. The ids are collected
  once; each frame only missing entries are appended.
- **Empty types.** When the material chosen last is not in a list, the game picks the
  selected entry and sends it as the new choice, but refuses an entry with count 0
  (406020). The mod accepts it, so a type with nothing in the inventory gets a material.
- **Dedicated server.** Payment runs on the server, so the server's `CreativeBuilding`
  decides what is paid. The picker list is built in the player's game (the server has no
  stocks update), so the player's own `CreativeBuilding` decides whether every material is
  listed; the two should match. The menu refuses to switch Creative while the session is
  remote, and there is no way yet to switch the server's setting from the game.

## Menu and HUD (game UI)

The game's UI is immediate mode: every frame the HUD code calls widget functions
(beginWindow, beginBox, text, buttons...) and the engine lays them out. The mod calls the
same functions, found by signatures, so everything looks like the game.

- **Menu.** The HUD has a screen byte (HudScreenType at hud+0x1cd8); 52 is unused in 1.0. A
  hook on the play UI (the function the game calls for the HUD each frame) opens and closes
  it with the game's toggleHudScreen, and the screen dispatcher's call for 52 is redirected
  to the mod's menu (the call is found by the dispatch signature; when another mod
  patched the screen 52 compare, e.g. Creative Mode 3.2's 9-byte jmp, through the screen
  53 call that follows it; else by the call pair's shape). The window is fullscreen and modal (input stays in the menu), with the
  game's blur, tab bar (menuTabBar with the tab list and tab widget redirected while the
  mod's menu draws it), setting rows (settingOption), buttons and hint bar. Key rebinding is
  captured by the input thread; the ini is rewritten at once.
- **Building box rows.** The building HUD box function draws its key rows with a row
  function (action + binding + label). The mod redirects the two row calls to copy their
  parameters and the call that finishes the box to add its own rows first, drawn with the
  game's bindingHint. Bindings are built from the mod's keys (USB HID codes, modifiers as
  extra inputs), so the game shows its own key icons. On/off rows are built like the
  game's "first person view" row: key row, stretcher, the game's switch.
- **Floating text.** After the play UI, the mod opens a fullscreen window that takes no
  input and draws a centred box below the crosshair like the game's snapping hint: blur
  behind, the soft nine-slice frame, body text.
- **Blur of the wheel and pop-up.** As the game's item wheel and snapping hint, the blur and
  its mask are drawn inside an offscreen UI layer on the box (since 0.33.1); without it the
  mask multiply darkened the screen under the UI (black box on some SDR setups). Hidden,
  diagnostic only ini keys under [Interface]: `BlurStyle` (0 layer, default; 1 no layer;
  2 dark fill without blur) and `BlurLayer` (window layer, default 5). Details:
  [reverse-engineering-notes.md](reverse-engineering-notes.md) (0.33.1-dev2 / dev3).

- **Exact window.** In exact mode the first area click only notes corner 1 and the facing
  (camera forward and right snapped to world x / z) and opens screen 52, which then draws
  the exact window instead of the menu: a full-height panel at the left with its own
  backdrop and no blur, so the drawn box stays visible beside it (the box is clipped to the
  right of the panel). `core::exact_corners` turns reference + sizes into the two corners.
  While the right button is held the mod toggles back to the screen it came from (the game
  has the camera and movement), and back to 52 on release; Material toggles screen 30
  (BlueprintMultiToolMaterialCatalog) and returns when it closes. Build fixes the corners,
  closes the window and the input thread sends a real mouse click (left build / replace,
  right remove; sent again up to twice if the game drops it); the click hooks substitute
  the fixed corners. While that click is on its way the cursor read keeps the ghost valid
  in the air, else the game drops clicks while flying. On a dedicated server the client
  sends two clicks and patches their cursors to the corners.
- **Render camera.** Menu screens pause the cursor system, so the drawn box would lose its
  camera behind the exact window. A hook on the frame render function (13fe20 on
  1.0.1.1) finds the camera in its arguments at run time (arg 2 + 0x8d0 on 1.0.1.1) while
  the cursor camera is live, and feeds the box from it while the cursor camera is paused.
  The detour is an asm thunk that saves rcx..r9 and xmm0..3 and jumps to the original with
  the stack untouched (the function reads eight arguments; a C detour forwarding six
  broke the pickaxe's aim circle).
- **Tools in use.** The Options tab switches tools on or off (ini [Tools]). `act_allowed`
  gates every action, so keys of tools that are off are not read (they stay the game's),
  their wheel entries and hint rows are left out, and switching a tool off puts its state
  back to the game's (Prefab mode, Replace off, a plain fill, free placement off).

## Blueprints

`src/blueprint.h` (logic) and `src/blueprint_ui.h` (windows). The file format is in
`core.h` (`bp_encode` / `bp_decode`, unit tested). Blueprint is a mode next to Prefab and
Area; its action (Save / Place) is on the tools wheel. Both start with one left click,
which notes the clicked block and opens screen 52 with a blueprint window instead of the
exact window; the exact mode machinery does the rest (the right button hides the window,
Save / Build arm the mod and the input thread sends a real left click, the cursor read
keeps the ghost valid).

- **Save.** The box is `core::exact_corners` of the aimed block (the aim cursor +0x338) with
  the window's reference and sizes, drawn like an exact area. On the sent click every cell
  (the held shape's size) is probed with `price_removal` (`RemoveShape` with the mod's
  thread id, so `refund_build_hook` notes the removable volume per material and adds no
  entries). The building material (0x80..0xff) with the most volume is kept when it fills
  at least half of the cell. Each material's item id comes from the game's refund builder
  (48ae10), the cost from `MaterialItem`. The file stores item ids, so a patch that
  renumbers material bytes only costs a lookup. The name is typed while the window is up:
  the input thread reads the keys and turns them into text with `ToUnicodeEx` and the game
  window's keyboard layout.
- **Place.** The ghost's reference point (one of the seven Exact references, as the player
  faces) sits at the aimed shape's centre (`live_centre`: the place cursor plus the click's
  offset, as Area mode's live corner) until Place here fixes it; the move buttons shift it by
  one cell along the facing axes. `area_box_live` returns the turned blueprint's box and
  vkdraw draws its cells from bits (`g_bpBits`, up to 40000 cells), as the round fills do.
- **Build.** PlaceShape's 4th argument is the selected material's item definition (read-only
  game data: +0 item id, +4 the 16 bytes the cost entry copies, +0x454 the voxel material
  byte; writing it crashed 0.32.0-dev1). The mod maps every blueprint material back to a
  material by its saved item id with the game's own item lookup (`BpItemById`, the item
  registry at building context +0x28, as the objects use it) and builds it only when the
  item is a building block (`item_kind` small shape, material byte 0x80..0xff at +0x454);
  otherwise the material is left out. Without the registry it falls back to a read-only
  scan of the held material's allocation (item id at +0 and material byte at +0x454 match,
  the candidate must also pass the block check; cached). It runs one dry run per cell with
  the item, so the game prices the right item. Issue #61: 0.33.0's scan, after missing
  the saved byte, accepted any memory with the item id and a byte >= 0x80 at +0x454, and
  built a game-internal material (0xfa in the report) that the game's removal never
  allows. Since 0.33.2 such blocks can be removed, see "Blocks of the wrong material" below.
  The saved item id is the item the refund builder gives for the
  material; for some block materials that is a plain item, not the block (the #61 file:
  material 0xbf, item 0x57f0f395, which the registry returns as kind 0 with material byte
  0). Then `bp_block_of_material` scans the item data for a small building shape with that
  material byte, accepted only when `BpItemById` returns that same definition for its id;
  the build uses it when the refund builder still gives the saved item for the byte (or
  nothing, in a new world), so a renumbered or game-internal material is never built. The
  save stores that block item instead of the refund item. A material left out is named in
  the message (item name the blueprint window looked up, else its material byte).
  PlaceCommit builds the material the
  player picked (the dry run changes nothing in the placement context, tested), so the
  replace blit patch has a force byte: before each blueprint shape's commit it holds the
  shape's material, and the patch writes it into the blit parameters' material (+0xa1) for
  building placements. Partial build and the undo budget are those of Area mode; with partial
  build off the click is refused when the counts the picker knows do not cover the list.
- **Rotation and mirror.** Quarter turns about the vertical axis (`core::bp_turn` /
  `bp_unturn`; objects `bp_turn_point` / `bp_turn_rot`); the cell size swaps x and z for odd
  turns, so the held shape must match the turned size. Mirror flips x before the turn (cells
  i -> nx - 1 - i, object x -> width - x, rotation (x, y, z, w) -> (x, -y, -z, w)).
- **Objects** (`src/bpobjects.h`). The save's objects come from the world's entity table (the
  map 9b25f0 looks ids up in: [[sys]+0x30]+0x148, records at +0x188), walked from inside the
  server system `comfort_energy_gathering` (the mod takes over its call that reads its own
  range query's results, so it runs where entity records are consistent). Every entity in the
  box whose 4-byte item component (`UsedItem`) names a placeable item is kept with its
  CurrentTransform. Build: one cost entry per object (its item, count 1) after the blocks'
  entries, then PlaceProp with the blueprint system's building context after the blocks,
  inside the same undo budget. Logic objects (item flag 0x80000) make PlaceProp write a
  LogicEntityPlacedEvent through context +0xe0, which the blueprint system has no writer for:
  the mod gives it a private writer and the event is dropped. The window's names: ItemInfo
  +0x48 (name loca reference) -> FNV-1a id -> aff9f0, as the game's item rows get them.
- **Dedicated servers.** Not yet: the windows and the scan run in the player's game.

### Blocks of the wrong material (#61)

Removal (RemoveShape's dry run and RemoveCommit) builds a 256-entry "may remove" table per
material; the removal blit leaves every voxel whose entry is 0. `remove_table_hook` sits on
both calls (the same redirect connected delete uses) and always sets the entry of material
0xfa, the material 0.33.0 / 0.33.1 blueprints wrote in issue #61 (`wrong_mat`). No option:
it is on whenever the mod is (the mod-off switch gives the vanilla table back). Only that one
material: it is the only one seen in the report and in the dev1/dev2 tests. The bad fallback
took whatever byte >= 0x80 followed the item id in memory, so no other value can be derived
safely, and allowing every material the game protects would also open ruin walls and roofs,
which share the 0x80..0xff range with player blocks. Everything else keeps the game's rules.

- **No refund.** `refund_build_hook` hides the material's volume from the refund builder
  (restored afterwards); the mod's own dry runs still see it.
- **Area delete.** Its dry runs note the volume per shape, so a shape holding only such
  blocks counts as not empty and is committed. After the commit the log says
  `wrong material removed (area): material 0xfa, <n> voxels, no refund`.
- **Hammer.** The commit removes whatever the dry run's shape holds, so a shape on such a
  block removes it. The hammer's cursor snaps to voxels the game counts as removable
  (CursorConfig snapPositionToRemovableVoxel), so aimed at such a block it can sit in the
  air in front of it. `hammer_remove`: when the aimed shape holds nothing, up to 4 shapes
  along the view (camera to shape, at most 2 shapes away) are probed with dry runs that
  make no refund entries; the first holding the wrong material is priced as the game would
  and `remove_commit_hook` moves the commit there. Other material never moves the shape.
  Not on a dedicated server (no camera of the player there). Log:
  `wrong material removed (hammer): material 0xfa, <n> voxels, no refund[, shape moved along the view]`.
  Area delete is the sure way (it removed these blocks in the dev1 test).
- On a server the server decides: its copy of the mod must be 0.33.2 or newer.

## Sounds

UI sounds come from the game's UI bundle (`FbUiBundle.sounds`). They are played through
the game's UI sound function (a429f0) from a hook on the HUD building update (b25350),
because that function is not thread safe. (The separate info panel window of the early
versions was removed in 0.29.0; the game UI shows everything.)

## Frame time

Before reading game memory the mod checks it is committed and readable (`readable()`,
VirtualQuery). In the game's process each VirtualQuery can take up to a millisecond (it
works out the size of the whole region, and the heaps are large), which cost 2 ms a frame
with an item in hand and 3-4 ms more with the magic chests of all bases before 0.31.1.
Pages found readable are now cached for 3 seconds (1024 slots, page number and tick in one
word), so almost every check is a cache hit. `[Debug] Profile=1` times every per-frame
hook with QueryPerformanceCounter, and the game's own function called from it separately
("game:" entries), and logs the time per frame every 10 seconds from the Vulkan present hook.

## Files written

`BuildingTools.ini` holds settings, written with comments on first start. `BuildingTools.log`
records every action, with the previous session kept as `BuildingTools.prev.log`. A crash
handler logs fatal exceptions as `game+offset` / `mod+offset` with a stack trace, which
is how the bugs during development were found.
