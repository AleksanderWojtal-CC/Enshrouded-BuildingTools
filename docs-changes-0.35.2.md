# Docs changes for 0.35.2-dev1 (game update of 2026-12-01)

## CHANGELOG.md: new section above `## 0.35.1`

```
## 0.35.2

- Works with the Enshrouded update of 1 December 2026. The update moved much of the game
  code and data the mod uses, so 0.35.1 and older are not compatible with it: the mod finds
  the new places itself, and every feature is back (building tools, blueprints, objects,
  menus, the tools wheel, magic chests and placing items from the hotbar).
- Placing items from the hotbar uses the game's new dropped-item data, so a placed item is
  picked up exactly as one dropped by the game.
- Dedicated servers: works with the updated server as well.
```

## README.md

- Line 3: `A mod for **Enshrouded 1.0, Patch #1, Hotfix #4 and Hotfix #5**` becomes
  `A mod for **Enshrouded** (the update of 2026-12-01; single player and dedicated servers)` (keep the rest of the sentence).
- `## Compatibility`: put this paragraph first, keep the older history after it:

```
0.35.2 is built against the Enshrouded update of 2026-12-01 (client and dedicated server).
0.35.1 and older do not work with that update (they disable themselves or parts of themselves:
"not available" lines in BuildingTools.log); use 0.35.2 or newer. Earlier history: the mod was
built against Patch #1 (1.0.1.0, 2026-11-02) and worked unchanged with Hotfix #4 and Hotfix #5.
```

## docs/NEXUS.md (`[b]Compatibility[/b]`)

Replace the first sentence with:
`Built for the Enshrouded update of 1 December 2026 (client and dedicated server). 0.35.1 and older do not work with that update: please update to 0.35.2 or newer.`
Keep the "After a game update the mod disables itself..." sentence.

## docs/HOW-IT-WORKS.md line 6

Append: `The update of 2026-12-01 moved many struct fields and code sites; 0.35.2 follows it (see the reverse-engineering notes, "0.35.2").`

## docs/reverse-engineering-notes.md: new section at the end

```
## 0.35.2: the game update of 2026-12-01 (client exe sha256 9dc2f50d..., server d6037fd6...)

Checked offline against the update's client and server exes (copies in project files
game-exe/2026-12-01/), compared with 1.0.1.1. Every SIG_ matches exactly once on the new
client; the server matches every signature the previous server did.

Signatures rebuilt (wildcards or new shapes): RENDER_FRAME (frame sizes), CURSOR_XF (prologue
now stores rbx/rsi first: hook steals 7 bytes), PROP_CHECK_CALL, PROP_PLACE_CALL, PROP_PAY_B,
PROP_UNDO_TEST, PROP_REC_CALL, CAN_UNDO_CALL, PAY_UNDO, MISSING_CALL, CURSOR_QUERY,
BP_LOCAL_BOUNDS, SERVER_CHECK, CURSOR_CALL, PAY_PLACE, DISM_DEPS, PI_PICKUP_TAKE (grant call at
+0x3d), PI_PHYS_RAY (deps +0x1a0 / +0x5d8), plus wildcard-only fixes (TOGGLE_SCREEN,
UI_SCROLL_SPEED, HUD_UPDATE, HOVER_FX, UI_SOUND, SETTING_OPTION_CALL).

Layout changes the mod now follows:
- Building context (arg 1 of Place/Remove/Commit/Refund/PlaceProp): 16 bytes removed between
  +0x70 and +0x80, fields from +0x80 move -0x10: UndoStorage 0xe8->0xd8, undo step 0xf0->0xe0,
  registry 0xf8->0xe8, event writer 0xe0->0xd0 (constants kCtx* in main.cpp).
- Server check frame: undo step rbp+0x220->0x210, local list 0x430->0x470, read from the code
  (sc+3, sc+0x4d). kUndoTest is searched back from the server check.
- ItemInfo: EquipmentSetup (+0x104) grew by 4 after its +0x268, so voxelData 0x440->0x444,
  voxelObject 0x458->0x45c, terrain 0x468->0x46c, blueprint 0x494->0x498, pool 0x4a4->0x4a8,
  override 0x4b4->0x4b8; ItemInfo fields from 0x544 on move +4 (flags 0x5d8->0x5dc).
- ClientPlayerInputData.digitalInput 0x3a8->0x3b0; GameplayAction BuildingUndo = 41,
  Count 0x8c->0x8d. itemAction stays at +0x1dc.
- Client cursor deps: camera position/rotation/distance +0x10 (0x650/0x668/0x688), physics
  world 0x198->0x1a0, flag byte 0x5b0->0x5c0, player entity 0x5c8->0x5d8; the deps live at
  rbp+0x80 (0x220 bytes), so the cursor's world slot is sys-0x280.
- Cursor query: the 4th argument is now a {status, item} pair; q+0x70 item, q+0x78 shape,
  q+0x80 status. Missing-materials check returns a reason code (0x1f MissingMaterials,
  0x1e NoPermissionMaterial); the selection's item moved to +0x70. CursorFlags has 21 names.
- Dismantle deps: 0x190->0x188 bytes at rbp+0x1c0, pickup writer at deps+0x178 (= size-0x10);
  aim state at rbp+0x1c8.
- Creative material picker: each stock list 0x648->0xa20 bytes, type list at 7*stride (0x46e0);
  both read from the code (st+0x86a stride, st+0x792 type offset).
- UI bundle (FbUiBundle) offsets converted by field path (sounds 0x124c0->0x12ae8 etc.).
  Key hints are 0x50 bytes now (custom label flag +0x38). Small toggle: drawImage call at t+0x61.
- Object undo: the 7-byte flags test at the undo site is copied from the game at install.
- Hotbar item placing: dropped items are spawned with DynamicRuntimePickupItem (component hash
  0xc6bfba33, 8 bytes = PickupItemData {itemId, level +4, rarity +5, amount +6}), not
  PickupItem (now 0x14 bytes, ItemReference + level/rarity/amount, hash low 32 bits no longer
  in code). The pick-up grant (400fd0) takes 9 arguments (a new 5th; the multiplier source is
  now the 6th); multiplier eb9cc0 at +0x221, category check 3cfc00 at +0x236, rounding 3cf370
  at +0x251 (clamp to at least 1 unchanged at +0xa5). Item actions: Trash 405410 at ia+0xbe,
  Inspect call at ia+0xd0; the transaction's info init is inlined (all zero, word +0 = 1);
  current entity +0x1f4, tx init +0x226, begin +0x236, commit +0x2ff, abort +0x337, free
  +0x343. Physics ray a14ba0 at +0x28, list grow fn lea at -0x1d8, free call at +0xc1.
```
