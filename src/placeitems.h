// Placing inventory items as world objects (0.35.0 research, docs/reverse-engineering-notes.md
// "Placing inventory items"). Diagnostics (off by default) plus the pickup template watch the
// Place item tool below needs:
//
// - [Debug] DumpItems=1 (off by default): on the first object placed in a session, every item of the game's item
//   registry goes to BuildingTools-items.txt (id, name, category, flags, placed-object template,
//   pickup template, models), read only.
// - The game's item pickups (items lying in the world): random_pickup_loot_spawner spawns a
//   template with CurrentTransform + PickupItem + PickupItemModelSetup through 95f7f0;
//   pickup_item_model_setup_static then gives it the item's pickup model (or its icon model).
//   The mod watches that call and remembers the templates it spawns (log "pickup template").
// - [Debug] PlaceAsPickup=1 (hidden dev test, not written to the ini, off by default; own world only): an object you place is spawned as that
//   template with the object's item in PickupItem instead of the object, so in game we can see
//   whether such a pickup shows the item, stays where it was put, can be taken back with the
//   game's own pick-up (E), survives saving and shows for other players. The object's own cost
//   (the item itself) is paid by the game as usual; nothing else is changed.

static const uint32_t kHashCurrentTransform = 0x027ac564;   // keen::ecs::CurrentTransform (low 32 bits of the reflection hash)
static const uint32_t kHashPickupItem       = 0xc6bfba33;   // keen::ecs::DynamicRuntimePickupItem (0x8: PickupItemData {itemId, level, rarity, amount +6});
                                                              // since the Dec 2026 update the game spawns dropped items with this, not PickupItem (0x08775a90)
static const uint32_t kHashPickupModelSetup = 0xba7e7a9e;   // keen::ecs::PickupItemModelSetup (tag, 1 byte)

struct PiSpawnEntry { uint32_t hash; uint32_t pad; void* data; uint64_t size; };   // 0x18, the spawn's component list
struct PiSpawnList { PiSpawnEntry* e; uint64_t n; };
typedef uint32_t* (*PiSpawnFn)(void* writer, uint32_t* out, uint32_t a, uint32_t b, const uint8_t* guid, PiSpawnList* list, uint8_t c, uint8_t d);
static PiSpawnFn g_piSpawn = nullptr;

struct PiTemplate { uint8_t guid[16]; uint32_t seen; uint32_t firstItem; bool pickup; };   // pickup: the spawn had a PickupItem
static PiTemplate g_piTpl[8];
static volatile LONG g_piTplN = 0;
static volatile LONG g_piTplNew = 0;           // an item pickup's template was seen: work out and save the generic one
static CRITICAL_SECTION g_piLock;

static void pi_guid(Buf& b, const uint8_t* g) { for (int k = 0; k < 16; k++) b.u(g[k], 16, 2); }
static bool pi_zero(const uint8_t* g) { for (int k = 0; k < 16; k++) if (g[k]) return false; return true; }

// ---- the game's item pickups: remember their templates
static uint32_t* pi_pickup_spawn_hook(void* writer, uint32_t* out, uint32_t a, uint32_t b, const uint8_t* guid, PiSpawnList* list, uint8_t c, uint8_t d) {
    if (guid && readable(guid, 16) && !pi_zero(guid) && list && readable(list, 16) && list->n < 64 && readable(list->e, list->n * sizeof(PiSpawnEntry))) {
        uint32_t item = 0; bool pickup = false;
        for (uint64_t k = 0; k < list->n; k++)
            if (list->e[k].hash == kHashPickupItem && list->e[k].size >= 4 && readable(list->e[k].data, 4)) { item = *(uint32_t*)list->e[k].data; pickup = true; }
        EnterCriticalSection(&g_piLock);
        int i = 0;
        for (; i < g_piTplN; i++) if (!memcmp(g_piTpl[i].guid, guid, 16)) break;
        bool fresh = false;
        if (i == g_piTplN && i < 8) { memcpy(g_piTpl[i].guid, guid, 16); g_piTpl[i].seen = 0; g_piTpl[i].firstItem = item; g_piTpl[i].pickup = pickup; g_piTplN = i + 1; fresh = true; }
        if (fresh && pickup) g_piTplNew = 1;                    // saved to BuildingTools-PlaceItems.ini by the input thread (pi_tpl_poll)
        if (i < g_piTplN) g_piTpl[i].seen++;
        LeaveCriticalSection(&g_piLock);
        if (fresh) {
            Buf l; l.str("place items: pickup template ").i(i).str(" = "); pi_guid(l, guid);
            l.str(" (first item ").u(item).str("; components");
            for (uint64_t k = 0; k < list->n; k++) l.c(' ').x(list->e[k].hash).c('/').x(list->e[k].size);
            l.c(')'); log_line(l);
        }
    }
    return g_piSpawn(writer, out, a, b, guid, list, c, d);
}
// the template seen most often (the generic one; an item's own pickup template is rarer)
static bool pi_template(uint8_t* guid) {
    EnterCriticalSection(&g_piLock);
    int best = -1;
    for (int i = 0; i < g_piTplN; i++) if (g_piTpl[i].pickup && (best < 0 || g_piTpl[i].seen > g_piTpl[best].seen)) best = i;
    if (best >= 0) memcpy(guid, g_piTpl[best].guid, 16);
    LeaveCriticalSection(&g_piLock);
    return best >= 0;
}

// ---- PlaceProp's spawn: the object as an item pickup (test)
static volatile uint32_t g_piArmItem = 0;      // set by prop_place_hook (objects.h) for the placing thread
static volatile DWORD g_piArmTid = 0;
static volatile LONG g_piPlaced = 0;
static uint32_t* pi_prop_spawn_hook(void* writer, uint32_t* out, uint32_t a, uint32_t b, const uint8_t* guid, PiSpawnList* list, uint8_t c, uint8_t d) {
    const uint32_t item = g_piArmTid == GetCurrentThreadId() ? g_piArmItem : 0;
    uint8_t tpl[16];
    if (!item || !list || !readable(list, 16) || list->n > 30 || !readable(list->e, list->n * sizeof(PiSpawnEntry)) || !pi_template(tpl))
        return g_piSpawn(writer, out, a, b, guid, list, c, d);
    // DynamicRuntimePickupItem {itemId, level, rarity, amount}
    alignas(8) uint8_t pick[8] = {};
    *(uint32_t*)pick = item;
    *(uint16_t*)(pick + 6) = 1;
    alignas(8) uint8_t tag[8] = {};
    PiSpawnEntry e[32]; uint64_t n = 0;
    for (uint64_t k = 0; k < list->n; k++) if (list->e[k].hash == kHashCurrentTransform) e[n++] = list->e[k];
    if (n != 1) { LOG(.str("place items: no transform in the object's spawn (").u(list->n).str(" components): placed as an object")); return g_piSpawn(writer, out, a, b, guid, list, c, d); }
    e[n++] = PiSpawnEntry{ kHashPickupItem, 0, pick, 8 };
    e[n++] = PiSpawnEntry{ kHashPickupModelSetup, 0, tag, 1 };
    PiSpawnList mine = { e, n };
    uint32_t* r = g_piSpawn(writer, out, a, b, tpl, &mine, c, d);
    const uint32_t ent = r && readable(r, 4) ? *r : 0;
    Buf l; l.str("place items: item ").u(item).str(" placed as a pickup, entity ").x(ent).str(" (template "); pi_guid(l, tpl); l.c(')'); log_line(l);
    InterlockedIncrement(&g_piPlaced);
    return r;
}

// ---- the item list file
static void pi_dump_items(void* reg) {
    static volatile LONG done = 0;
    if (!g_cfg.dumpItems || !reg || InterlockedExchange(&done, 1)) return;
    uint8_t* m = (uint8_t*)reg + 0x38;               // item id -> ItemInfo* hash map (e86770): +8 bits, +0x10 capacity, +0x28 keys, +0x40 values
    if (!readable(m, 0x58)) return;
    const uint64_t cap = *(uint64_t*)(m + 0x10);
    const uint64_t* bits = *(const uint64_t**)(m + 8);
    const uint32_t* keys = *(const uint32_t**)(m + 0x28);
    uint8_t* const* vals = *(uint8_t* const**)(m + 0x40);
    if (!cap || cap > (1u << 20) || !readable(bits, (cap + 63) / 64 * 8) || !readable(keys, cap * 4) || !readable(vals, cap * 8)) {
        LOG(.str("place items: item registry not readable (capacity ").u(cap).c(')')); return;
    }
    wchar_t p[MAX_PATH];
    lstrcpyW(p, g_dir); lstrcatW(p, L"BuildingTools-items.txt");
    HANDLE h = CreateFileW(p, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    auto put = [&](Buf& b) { b.str("\r\n"); DWORD w; WriteFile(h, b.s, b.n, &w, nullptr); };
    { Buf b; b.str("# Building Tools " MOD_VERSION " item list: id name cat=category flags=ItemFlags slot=equipment slot consume=placementConsume")
          .str(" placed=placedEntity(item+0x3c4) pickupTpl=overridePickupEntity(+0x28) pickupModels=count(+0x20) icon=iconModel(+0x580)")
          .str(" visual=visualModel(+0x158) visualEntity(+0x148) cursor=cursorModel(+0x370) pide=pidEntity(+0x550) stack=maxStackSize"); put(b); }
    int n = 0, placed = 0, icon = 0;
    for (uint64_t i = 0; i < cap; i++) {
        if (!((bits[i >> 6] >> (i & 63)) & 1)) continue;
        uint8_t* it = vals[i];
        if (!readable(it, 0x828)) continue;
        Buf b; b.u(keys[i]).c(' ');
        const int32_t off = *(int32_t*)(it + 0x820); const uint32_t len = *(uint32_t*)(it + 0x824);
        const char* nm = (const char*)(it + 0x820) + off;
        if (off && len && len < 120 && readable(nm, len)) for (uint32_t k = 0; k < len && nm[k]; k++) b.c(nm[k] > ' ' && nm[k] < 127 ? nm[k] : '_');
        else b.c('?');
        b.str(" cat=").u(it[0xcc]).str(" flags=").x(*(uint32_t*)(it + 0x5dc)).str(" slot=").u(it[0x104]).str(" consume=").u(it[0x440]);
        auto g = [&](const char* k, int o) { b.c(' ').str(k); if (pi_zero(it + o)) b.c('-'); else pi_guid(b, it + o); };
        g("placed=", 0x3c4); g("pickupTpl=", 0x28);
        b.str(" pickupModels=").u(*(uint32_t*)(it + 0x24));
        g("icon=", 0x580); g("visual=", 0x158); g("visualEntity=", 0x148); g("cursor=", 0x370); g("pide=", 0x550);
        b.str(" stack=").u(*(uint16_t*)(it + 0x14));
        put(b);
        n++; placed += !pi_zero(it + 0x3c4); icon += !pi_zero(it + 0x580);
    }
    CloseHandle(h);
    LOG(.str("place items: ").i(n).str(" items written to BuildingTools-items.txt (").i(placed).str(" with an object template, ").i(icon).str(" with an icon model)"));
}

// from prop_place_hook (objects.h), server thread, before the game's PlaceProp
static void pi_before_place(void* ctx, const uint8_t* info, uint32_t item) {
    void* reg = ctx && readable((uint8_t*)ctx + 0x28, 8) ? *(void**)((uint8_t*)ctx + 0x28) : nullptr;
    pi_dump_items(reg);
    g_piArmItem = 0;
    if (!g_cfg.placeAsPickup || !g_piSpawn || !item || g_dedicated || !info || !own_click((const float*)(info + 0x10))) return;
    uint8_t t[16];
    if (!pi_template(t)) {
        static LONG told = 0;
        if (InterlockedIncrement(&told) <= 3) LOG(.str("place items: no pickup template seen yet (walk past items lying in a ruin): placed as an object"));
        return;
    }
    g_piArmItem = item; g_piArmTid = GetCurrentThreadId();
}
static void pi_after_place() { g_piArmItem = 0; }

static void install_place_item_tool();
static void install_place_items() {
    InitializeCriticalSection(&g_piLock);
    auto rel = [](uint8_t* at) -> uint8_t* { return at && at[0] == 0xE8 ? at + 5 + *(int32_t*)(at + 1) : nullptr; };
    uint8_t* ps = find_unique("PickupSpawnCall", SIG_PI_PICKUP_SPAWN);
    uint8_t* os = find_unique("PropSpawnCall", SIG_PI_PROP_SPAWN);
    uint8_t* pickSite = ps ? ps + 0x17 : nullptr;
    uint8_t* propSite = os ? os + 0x17 : nullptr;
    uint8_t* fn = rel(pickSite);
    if (!fn || rel(propSite) != fn || memcmp(fn, "\x40\x53\x48\x83\xEC\x60", 6)) {   // 95f7f0: push rbx; sub rsp,60h
        LOG(.str("place items: not available (spawn calls ").i(fn != nullptr).i(rel(propSite) == fn && fn).c(')')); return;
    }
    g_piSpawn = (PiSpawnFn)fn;
    int a = hook_calls(fn, (void*)&pi_pickup_spawn_hook, &pickSite, 1);
    int b = g_dedicated ? 0 : hook_calls(fn, (void*)&pi_prop_spawn_hook, &propSite, 1);
    LOG(.str("place items: pickup watch ").i(a).str(", object spawn ").i(b).str("; DumpItems ").i(g_cfg.dumpItems).str(", PlaceAsPickup ").i(g_cfg.placeAsPickup));
    install_place_item_tool();
}

// ============================================================================================
// 0.35.0-dev2: Place item (hotbar). With a simple item selected in the hotbar (a material,
// resource, food or other consumable: no weapons, armour or tools, nothing with per-item data,
// no placeable objects), [Keys] PlaceItem (default G) puts ONE of it down where the player aims,
// as the game's own item pickup; the game's pick-up (E) takes it back. Own world only (single
// player or hosting) for now. docs/reverse-engineering-notes.md "0.35.0-dev2".
//
// - Client: client_cycle_inventory_stock reads the main hand's item instance (3853c0, EquipmentSlot
//   25) and its ItemInfo (e94470) every frame: the hint and the key are polled there.
// - The request travels as the game's own ItemAction (ClientPlayerInputData +0x1dc: slot, secondary
//   slot, version, type) with type 0 Inspect and a marker in the secondary slot. Without the mod the
//   server would just "inspect" the item (it clears its "new" mark).
// - Server (same process): inventory_actions calls the Inspect handler 3ff670(&action.slot, ctx); the
//   mod takes that call for its own request. It builds a transaction the way the Trash handler 4001c0
//   does (25c030 info from ctx, 2219f0 + 419140), takes ONE item from the hotbar inventory with
//   411330(out, tx, inventory entity, item, 1), spawns the pickup (95f7f0 with the system's writer
//   9bd3e0) and only then applies the transaction (40fe30); a failed spawn rolls it back (418150).
// - loot_pickup_item's hand-over 3fbd70 is watched to log when a placed pickup is taken back.

static const uint32_t kPiMarker = 0x4d544950;      // "PITM" in ItemAction.secondarySlotId.entityId
static const uint8_t  kPiMarkerIdx = 0xa7;

typedef uint8_t* (*PiHandInstFn)(uint8_t* out, uint64_t slot, uint64_t a, uint64_t b, uint64_t c, uint64_t d);
typedef uint8_t* (*PiItemByIdFn)(uint32_t id, void* reg);
typedef uint64_t (*PiInspectFn)(uint8_t* act, uint8_t* ctx);
typedef uint8_t* (*PiSlotItemFn)(uint8_t* out, uint64_t slot, uint64_t inv, uint64_t eq, void* sys);
typedef void*    (*PiWriterFn)(void* sys);
typedef uint32_t* (*PiCurEntFn)(void* sys, void* tmp);
typedef void*    (*PiTx1Fn)(void* tx);
typedef void*    (*PiTxBeginFn)(void* tx, void* info);
typedef uint8_t* (*PiRemoveFn)(uint8_t* out, void* tx, uint32_t inventory, uint32_t item, uint32_t count);
typedef uint64_t (*PiTakeFn)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);   // 9 arguments since the Dec 2026 update (a new 5th)
static PiHandInstFn g_piHandInst = nullptr;
static PiItemByIdFn g_piItemById = nullptr;
static PiInspectFn  g_piInspect = nullptr;
static PiSlotItemFn g_piSlotItem = nullptr;
static PiWriterFn   g_piWriter = nullptr;
static PiCurEntFn   g_piCurEnt = nullptr;
static PiTx1Fn      g_piTxInit = nullptr, g_piTxCommit = nullptr, g_piTxAbort = nullptr, g_piTxFree = nullptr;
static PiTxBeginFn  g_piTxBegin = nullptr;
static PiRemoveFn   g_piRemove = nullptr;
static PiTakeFn     g_piTake = nullptr;
// dev6: the loot multiplier. The pick-up grant 3fbd70 (both the E pick-up 407f00 and the in-range
// one 3fba4c do the same) reads PickupItem.amount (+0x1a) and, when 3ca880(ItemInfo.category) says the
// category is scaled (BuildTools 6, Ammunition 8, Materials 9), replaces it with
// 3c9ff0(rng, amount, multiplier, maxStack): amount * multiplier rounded at random, at least 1, at most
// a stack. The multiplier is the world setting e9a1e0(x) = [[x]+0x90]+0x38 (float), x = the grant's
// 6th argument (5th before the Dec 2026 update). No flag skips it. So a placed pickup of a scaled category gets amount 0: 0 * any
// multiplier = 0 -> clamped to exactly 1, by the game itself, after save/reload and without the mod.
// Other categories are not scaled and keep amount 1 (an amount of 0 there would give nothing).
typedef bool (*PiScaledFn)(uint8_t category);
static PiScaledFn g_piScaled = nullptr;              // 3ca880, checked together with the grant's code
static bool g_piAmountOk = false;                    // the grant scales as above: placing is safe
static void* volatile g_piLootSrc = nullptr;         // [5th argument] of the last grant: its +0x90 -> +0x38 is the multiplier
static bool pi_loot_mult(float* m) {
    uint8_t* x = (uint8_t*)g_piLootSrc;
    uint8_t* s = x && readable(x + 0x90, 8) ? *(uint8_t**)(x + 0x90) : nullptr;
    if (!s || !readable(s + 0x38, 4)) return false;
    *m = *(float*)(s + 0x38);
    return *m == *m;
}
static const uint8_t* g_piSpawnFlag = nullptr;     // the global byte both game spawns pass last
static bool g_piClientOk = false, g_piServerOk = false;

// ---- the item in hand (client, game thread)
struct PiHand { uint8_t slot[8]; uint32_t item, pide; uint8_t* info; DWORD tick; };
static PiHand g_piHandNext;                          // instance read, ItemInfo not yet
static PiHand g_piHand;                              // last complete read

// ---- place mode (dev5, Aleksander's UX): off by default. G with a placeable item in hand turns it
// on for that item (marker + "[RMB] Place <name>  [G] Cancel"); the right mouse button places one
// (kept from the game by the mod's low-level mouse hook, main.cpp wheel_proc); G again, another hotbar
// item (scroll or number key), a menu or another screen turn it off.
// g_piMode (1 = place mode on) and g_piRmbClicks are defined in main.cpp, before the mouse hook
static uint8_t g_piModeSlot[8]; static uint32_t g_piModeItem = 0;
static void pi_mode_off(const char* why) {
    if (InterlockedExchange(&g_piMode, 0)) LOG(.str("place item: place mode off (").str(why).c(')'));
}
static const char* pi_why_not(const uint8_t* it, uint32_t pide) {
    if (!it || !readable(it, 0x828)) return "unknown item";
    if (pide) return "has per-item data (durability, gems, upgrades)";
    const uint32_t fl = *(const uint32_t*)(it + 0x5dc);
    if (fl & 0x2) return "has per-item data (HasPIDE)";
    if (fl & 0x4) return "a container";
    if (fl & 0x8) return "a blueprint";
    if (fl & 0x100) return "an NPC";
    if (!pi_zero(it + 0x3c4)) return "a placeable object (use object placement)";
    const uint8_t slot = it[0x104];                  // EquipmentSlotType: 0 none, 6 Arrow, 8 FishingBait, 36 Consumable
    if (slot != 0 && slot != 6 && slot != 8 && slot != 36) return "equipment (weapon, tool, armour, building material)";
    return nullptr;
}
static uint8_t* pi_hand_inst_hook(uint8_t* out, uint64_t slot, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    uint8_t* r = g_piHandInst(out, slot, a, b, c, d);
    if (r && readable(r, 16)) {
        memcpy(g_piHandNext.slot, r, 8);
        g_piHandNext.item = *(uint32_t*)(r + 8); g_piHandNext.pide = *(uint32_t*)(r + 12);
        g_piHandNext.tick = GetTickCount();
        if (g_piMode && (g_piHandNext.item != g_piModeItem || memcmp(g_piHandNext.slot, g_piModeSlot, 8)))
            pi_mode_off("another hotbar item");
    } else if (g_piMode) pi_mode_off("nothing in hand");
    return r;
}

// ---- the request (client -> server, same process)
enum { PI_IDLE = 0, PI_SEND = 1, PI_SENT = 2, PI_BUSY = 3 };
struct PiReq { uint8_t slot[8]; uint32_t item, seq; DWORD tick; };
static PiReq g_piReq;
static volatile LONG g_piState = PI_IDLE;
static volatile LONG g_piSeq = 0;
static volatile LONG g_piResult = 0;                 // server -> client: 1 placed, -1 failed, -2 no template

// The aim (dev3): client_cursor casts its aim ray every frame for whatever is in hand (28caa0, the
// cursor transform's 4th argument): {u8 status (0 = hit), ..., float hit[3] (world metres) +8,
// float normal[3] +0x14}. With a material or food in hand the cursor transform itself stays invalid
// (query mode 0), and the game shows no crosshair, so the mod draws a marker at that hit and places
// the item there. No hit within kPiRange of the camera: no marker, the key refuses.
static const double kPiRange = 12.0;                 // metres from the camera
struct PiAim { int64_t hit[3]; float nrm[3]; double dist; uint8_t status, ok, src; DWORD tick; uint32_t ent; };   // src 1 game ray, 2 voxel ray, 3 physics ray (dev7)
static const char* pi_aim_src(const PiAim& a) { return a.src == 1 ? "game ray" : a.src == 2 ? "voxel ray" : a.src == 3 ? (a.ent ? "physics ray (object)" : "physics ray (voxel)") : "no ray"; }
static PiAim g_piAim;
static volatile LONG g_piAimLogs = 0;
static bool pi_available();
static void set_item_mark(const int64_t* p);          // vkdraw.h
// dev7: the game's physics ray, the one 28caa0 casts (it hits objects: tables, shelves, plates ...).
// 28caa0 (mode != 5) calls a0e090(list, [deps+0x198] physics world, ray {float start[3], pad,
// float end[3], pad} in world metres (16-aligned), [deps+0x5c8] = the player's own entity (left out),
// the same again, flags [query+8] (| bit 14 when [deps+0x5b0] & 4 and bit 13), byte [query+0xc] | 4).
// The list: {data, count, capacity, grow fn (28afa0), allocator} with 0x40 entries of 0x68 inline; a
// list that grew is freed with 89c600(allocator & ~1, data). Entry: +0 / +4 entity ids (2a5b70 takes
// +4 when +0 is the caller's own), +0xc float hit[3], +0x18 float normal[3], +0x40 flags. client_cursor
// runs only for a frame or two after a hand change with a material in hand, so the mod keeps what it
// needs from that run (the physics world, the player entity, the flags) and casts the ray itself, with
// the voxel world of that run as the check that the world is still the same one.
typedef void (*PiPhysRayFn)(void* list, void* world, const float* ray, uint32_t self, uint32_t self2, uint32_t flags, uint32_t mode);
typedef void (*PiPhysFreeFn)(uint64_t alloc, void* data);
static PiPhysRayFn g_piPhysRay = nullptr;
static PiPhysFreeFn g_piPhysFree = nullptr;
static void* g_piPhysGrow = nullptr;
struct PiPhys { void* world; void* voxWorld; uint32_t self, flags; uint8_t mode; DWORD tick; };
static PiPhys g_piPhys;                              // written by client_cursor's thread, read by the hand hook's
static volatile LONG g_piPhysSeq = 0;               // seqlock: odd while written
static volatile LONG g_piPhysLogs = 0, g_piPhysHitLogs = 0;
// dev8: the dev7 capture needed client_cursor to run with a material or food in hand (query mode
// != 4), which in the dev7 test happened only once a blueprint was held, after all placements: every
// aim fell back to the voxel ray and went through tables. The physics world and the player entity
// are not the query's: they sit in client_cursor's deps (the cursor transform's 2nd argument), a
// struct that lives as long as the client world. Its address is kept from every client_cursor call
// of the cursor transform, whatever is in hand (the hammer, an object, the first frame after loading),
// and world / player are read from it at each cast. Flags / mode are the query's: the last ones seen
// with a non-building query, else the values the game used in the dev7 log (0x2009, mode 4).
// dev10 (dev9 test: tables missed again, every aim the voxel ray although the deps were logged): the
// deps are NOT a long-lived struct but sit on the game's stack (0x5e7ae58bf0, ...592a0, ...591b0 in
// one session), and the "same world" key was the voxel world current at capture, which right after
// loading was not known yet; client_cursor then stopped running (food in hand), so the key never
// matched again. Now the values are copied at every capture (world, player, the 0x5b0 flag byte),
// never read through the old address, and readiness is decided per aim by core::pi_phys_ready: a
// capture without a voxel world adopts the first one seen afterwards.
struct PiSysCap { void* world; void* vox; uint32_t self; uint8_t f5b0; };
static PiSysCap g_piCap;                             // written by client_cursor's thread (cursor_xf_hook)
static volatile LONG g_piCapSeq = 0;                 // seqlock: odd while written
static void* g_piCapAdoptW = nullptr; static void* g_piCapAdoptV = nullptr;   // reader side: adopted voxel world
static bool pi_cap_read(PiSysCap* c) {
    for (int tries = 0; tries < 4; tries++) { const LONG s0 = g_piCapSeq; if (s0 & 1) continue; *c = g_piCap; if (g_piCapSeq == s0) return true; }
    return false;
}
static volatile LONG g_piSysLogs = 0;
static const uint32_t kPiPhysFlagsDefault = 0x2009;
static const uint8_t kPiPhysModeDefault = 4;
static bool pi_phys_world_ok(void* w) {
    if (!w || !readable(w, 0x1a8)) return false;
    void* a = *(void**)((uint8_t*)w + 0x1a0); void* b = *(void**)((uint8_t*)w + 0x118);   // a0e090 uses one of them
    return a ? readable(a, 8) : (b && readable(b, 8));
}
static void pi_sys_seen(uint8_t* sys) {
    if (!sys || !readable(sys + 0x1a0, 8) || !readable(sys + 0x5c0, 0x20)) return;
    PiSysCap c = {};
    c.world = *(void**)(sys + 0x1a0); c.self = *(const uint32_t*)(sys + 0x5d8); c.f5b0 = sys[0x5c0]; c.vox = g_objWorld;
    if (!c.world || !c.self) return;                   // a half set-up frame: keep the last good capture
    const PiSysCap o = g_piCap;
    if (o.world == c.world && o.self == c.self && o.f5b0 == c.f5b0 && (o.vox == c.vox || !c.vox)) return;
    if (!c.vox && o.world == c.world) c.vox = o.vox;
    InterlockedIncrement(&g_piCapSeq); g_piCap = c; InterlockedIncrement(&g_piCapSeq);
    if (InterlockedIncrement(&g_piSysLogs) <= 8)
        LOG(.str("place item: client cursor deps ").x((uint64_t)sys).str(" (copied): physics world ").x((uint64_t)c.world).str(pi_phys_world_ok(c.world) ? "" : " (not readable yet)")
            .str(", player entity ").x(c.self).str(", voxel world ").x((uint64_t)c.vox).str(c.vox ? "" : " (not known yet, adopted at the first aim)"));
}
static void pi_phys_seen(const uint8_t* q, uint8_t* sys) {
    if (!g_piPhysRay || !q || !sys || q[3] == 5 || !readable(sys + 0x1a0, 8) || !readable(sys + 0x5c0, 0x20) || !readable(q, 0x10)) return;
    void* w = *(void**)(sys + 0x1a0);
    if (!w || !readable(w, 0x1a8)) return;
    PiPhys p = {};
    p.world = w; p.voxWorld = g_objWorld; p.self = *(const uint32_t*)(sys + 0x5d8);
    p.flags = *(const uint32_t*)(q + 8);
    if ((sys[0x5c0] & 4) && (p.flags & (1u << 13))) p.flags |= 1u << 14;
    p.mode = (uint8_t)(q[0xc] | 4); p.tick = GetTickCount();
    const bool changed = p.world != g_piPhys.world || p.self != g_piPhys.self || p.flags != g_piPhys.flags || p.mode != g_piPhys.mode;
    InterlockedIncrement(&g_piPhysSeq); g_piPhys = p; InterlockedIncrement(&g_piPhysSeq);
    if (changed && InterlockedIncrement(&g_piPhysLogs) <= 8)
        LOG(.str("place item: physics ray from the game's cursor: world ").x((uint64_t)p.world).str(" player entity ").x(p.self)
            .str(" flags ").x(p.flags).str(" mode ").x(p.mode).str(" (query mode ").u(q[3]).c(')'));
}
// dev9 (dev8 test: the aim sometimes hit the own character and the item landed on its head).
// a0e0e0 fills entry +0 with the self argument and +4 with the hit's entity, +0x40 with the hit
// collider's flags (keen::ecs::ColliderFlags bits; 2a5b70 tests Fluid | Sight | BlockCamera). The
// game skips the self entity itself, so the head hit was a collider of the character that is not
// the player entity's own (a part / attachment). Characters are now left out three ways:
//  - IgnorePlayers in the query mode (the game's own filter: entity ids 1..0x3ff) and the same test
//    here on the hit entity;
//  - colliders with PushOthers (bit 22): the capsule characters push each other with (NPCs,
//    animals, enemies); placeable objects do not push;
//  - a safety capsule around the own character: the ray starts at the camera's look-at point
//    (camera + view * camera distance, the character's upper body, as vkdraw draws it), and any hit
//    within 0.55 m of it horizontally, from 0.2 m above the feet (1.5 m below that point) to 0.4 m
//    above it, is taken for the character.
// The nearest remaining hit is the aim. Skipped hits are logged (20 lines) with their flags.
static const uint32_t kPiIgnorePlayers = 0x40;
static const uint32_t kPiColPushOthers = 1u << 22;
static const char* pi_char_hit(uint32_t ent, uint32_t colFlags, const float* h, const float* look) {
    if (ent >= 1 && ent <= 0x3ff) return "player";
    if (colFlags & kPiColPushOthers) return "character";
    if (look) {
        const float dx = h[0] - look[0], dz = h[2] - look[2], dy = h[1] - look[1];
        if (dx * dx + dz * dz < 0.55f * 0.55f && dy > -1.5f && dy < 0.4f) return "own character (capsule)";
    }
    return nullptr;
}
static volatile LONG g_piSkipLogs = 0;
static LONG g_piCharSkips = 0;
static void pi_log_skip(const char* why, uint32_t ent, uint32_t colFlags, const float* h, float d2) {
    g_piCharSkips++;
    if (InterlockedIncrement(&g_piSkipLogs) > 20) return;
    LOG(.str("place item: aim skipped hit on ").str(why).str(" entity ").x(ent).str(" collider flags ").x(colFlags)
        .str(" at (").f(h[0], 2).c(',').f(h[1], 2).c(',').f(h[2], 2).str(") ").f(core::core_sqrt(d2), 2).str(" m from the ray start"));
}
// -1 not available (*why = core::PI_PHYS_*), 0 no hit, 1 hit (out filled, src 3)
static uint64_t g_piPhysPick = 0, g_piPhysCount = 0; static bool g_piPhysFirstNearest = true;
static int pi_phys_cast(const int64_t* cam, const double* fwd, double range, PiAim* out, uint32_t* hitEnt, int* why) {
    PiPhys p = {}; bool ok = false;
    for (int tries = 0; tries < 4 && !ok; tries++) { const LONG s0 = g_piPhysSeq; if (s0 & 1) continue; p = g_piPhys; ok = g_piPhysSeq == s0; }
    // dev10: readiness from the copied deps, checked at every aim (core::pi_phys_ready, unit tested)
    PiSysCap c = {};
    if (!pi_cap_read(&c)) c = {};
    void* const cur = g_objWorld;
    void* capVox = c.vox ? c.vox : (g_piCapAdoptW == c.world ? g_piCapAdoptV : nullptr);
    uint64_t adopt = 0;
    const int rd = core::pi_phys_ready(true, g_piPhysRay && g_piPhysGrow && g_piPhysFree, (uint64_t)c.world, c.self,
                                       (uint64_t)capVox, (uint64_t)cur, pi_phys_world_ok(c.world), &adopt);
    if (why) *why = rd;
    if (rd != core::PI_PHYS_READY) return -1;
    if (adopt) { g_piCapAdoptW = c.world; g_piCapAdoptV = (void*)adopt; }
    // dev7: flags / mode of a non-building cursor run with this physics world, else the defaults
    const bool seen = ok && p.world == c.world;
    if (!seen) {
        p.flags = kPiPhysFlagsDefault; p.mode = kPiPhysModeDefault;
        if ((c.f5b0 & 4) && (p.flags & (1u << 13))) p.flags |= 1u << 14;
    }
    p.world = c.world; p.self = c.self;
    struct alignas(16) List { uint8_t* data; uint64_t count, cap; void* grow; uint64_t alloc; uint8_t pad[8]; uint8_t inl[0x40 * 0x68]; };
    static List l;                                     // 6.7 KB, not on the game's stack; one caller (pi_aim_frame, busy flag)
    l.data = l.inl; l.count = 0; l.cap = 0x40; l.grow = g_piPhysGrow; l.alloc = 0;
    alignas(16) float ray[8] = {};
    const double camDist = g_camDist;                  // the game starts its ray at the character, camDist along the view
    for (int a = 0; a < 3; a++) {
        const double c = (double)cam[a] / core::kFix;
        ray[a] = (float)(c + fwd[a] * camDist);
        ray[4 + a] = (float)(c + fwd[a] * range);
    }
    // dev9: mode bit 6 = CollisionCheckFlag IgnorePlayers (reflection: keen::ecs::CollisionCheckFlag,
    // bit 2 SortByDistance is the | 4): a0e0e0 then drops hits on entities 1..0x3ff, the players
    PROF_VCALL(PF_PIAIM_G, g_piPhysRay(&l, p.world, ray, p.self, p.self, p.flags, (uint32_t)(p.mode | kPiIgnorePlayers)));
    int r = 0;
    if (l.count && l.data) {
        // dev8: 28caa0 takes entry 0; whether a0e090 sorts its list is not proven, so the nearest
        // entry to the ray start (not the player) is taken, and the log says which one that was
        const uint8_t* e = nullptr; uint64_t best = 0; float bestD = 0.f, d0 = -1.f;
        for (uint64_t k = 0; k < l.count && k < 4096; k++) {
            const uint8_t* c = l.data + k * 0x68;
            const float* hh = (const float*)(c + 0xc);
            float dd = 0.f;
            for (int a = 0; a < 3; a++) { const float v = hh[a] - ray[a]; dd += v * v; }
            if (!(dd == dd)) continue;
            if (k == 0) d0 = dd;
            const uint32_t c0 = *(const uint32_t*)c, c1 = *(const uint32_t*)(c + 4);
            if (c0 == p.self && c1 == p.self) continue;      // the player itself (a0e090 should skip it already)
            // dev9: never on a character (own head, other players, NPCs, animals, enemies)
            const uint32_t he = c0 == p.self ? c1 : c0, cf = *(const uint32_t*)(c + 0x40);
            const char* why = pi_char_hit(he, cf, hh, ray);
            if (why) { pi_log_skip(why, he, cf, hh, dd); continue; }
            if (!e || dd < bestD) { e = c; best = k; bestD = dd; }
        }
        g_piPhysPick = best; g_piPhysCount = l.count; g_piPhysFirstNearest = !e || best == 0 || !(d0 >= 0.f) || d0 <= bestD;
        if (!e) l.count = 0;                           // only the player itself: no hit (the list is still freed below)
    }
    if (l.count && l.data) {
        const uint8_t* e = l.data + g_piPhysPick * 0x68;
        const float* h = (const float*)(e + 0xc); const float* n = (const float*)(e + 0x18);
        bool finite = true;
        for (int k = 0; k < 3; k++) if (!(h[k] == h[k]) || h[k] > 1e7f || h[k] < -1e7f || !(n[k] == n[k]) || n[k] > 2.f || n[k] < -2.f) finite = false;
        if (finite) {
            PiAim a = {};
            double d2 = 0;
            for (int k = 0; k < 3; k++) {
                a.hit[k] = (int64_t)((double)h[k] * core::kFix); a.nrm[k] = n[k];
                const double d = (double)(a.hit[k] - cam[k]) / core::kFix; d2 += d * d;
            }
            a.dist = core::core_sqrt((float)d2);
            a.ok = a.dist <= range + 0.5; a.status = a.ok ? 0 : 1; a.src = 3;
            const uint32_t e0 = *(const uint32_t*)e, e1 = *(const uint32_t*)(e + 4);
            a.ent = e0 == p.self ? e1 : e0;
            *out = a; if (hitEnt) *hitEnt = a.ent;
            r = a.ok ? 1 : 0;
            if (InterlockedIncrement(&g_piPhysHitLogs) <= 12) {
                Buf b; b.str("place item: physics ray hit (").f(h[0], 3).c(',').f(h[1], 3).c(',').f(h[2], 3).str(") normal (").f(n[0], 2).c(',').f(n[1], 2).c(',').f(n[2], 2)
                    .str(") ").f((float)a.dist, 2).str(" m, ").u(l.count).str(" hits (nearest #").u(g_piPhysPick).str(g_piPhysPick ? ", not the first" : "")
                    .str("), entity ").x(a.ent).str(a.ent ? " (object)" : " (voxel world)").str(seen ? "" : ", default flags").str("; bytes");
                for (int k = 0; k < 0x68; k++) b.c(' ').u(e[k], 16, 2);
                log_line(b);
            }
        }
    }
    if (l.cap > 0x40 && l.data && l.data != l.inl) g_piPhysFree(l.alloc & ~1ull, l.data);   // the list grew (28d23a)
    return r;
}

static void pi_cursor_seen(const uint8_t* out, const uint8_t* q, uint8_t* sys, const uint8_t* ray) {
    (void)out;
    pi_phys_seen(q, sys);
    if (!sys || !ray || !readable(sys + kSysCamPos, 0x40) || !readable(ray, 0x20) || !g_piMode || !pi_available()) return;
    const DWORD now = GetTickCount();
    const int64_t* cam = (const int64_t*)(sys + kSysCamPos);
    PiAim a = {};
    a.status = ray[0];
    const float* h = (const float*)(ray + 8);
    const float* nn = (const float*)(ray + 0x14);
    bool finite = true;
    for (int k = 0; k < 3; k++) { if (!(h[k] == h[k]) || h[k] > 1e7f || h[k] < -1e7f || !(nn[k] == nn[k])) finite = false; }
    double d2 = 0;
    if (finite) for (int k = 0; k < 3; k++) {
        a.hit[k] = (int64_t)((double)h[k] * core::kFix);
        a.nrm[k] = nn[k];
        const double d = (double)(a.hit[k] - cam[k]) / core::kFix; d2 += d * d;
    }
    a.dist = finite ? core::core_sqrt((float)d2) : -1.0;
    a.ok = a.status == 0 && finite && (h[0] != 0.f || h[1] != 0.f || h[2] != 0.f) && a.dist <= kPiRange;
    bool onChar = false;
    if (a.ok && readable(sys + kSysCamRot, 0x24)) {           // dev9: the game's cursor ray on the own character: not an aim
        const float* r = (const float*)(sys + kSysCamRot);
        const float x = r[0], y = r[1], z = r[2], w = r[3];
        const float fw[3] = { 2.f * (x * z + w * y), 2.f * (y * z - w * x), 1.f - 2.f * (x * x + y * y) };
        const float cd = *(const float*)(sys + kSysCamDist);
        if (cd >= 0.f && cd < 50.f) {
            float look[3];
            for (int k = 0; k < 3; k++) look[k] = (float)((double)cam[k] / core::kFix) + fw[k] * cd;
            if (const char* why = pi_char_hit(0, 0, h, look)) {
                float d2 = 0.f; for (int k = 0; k < 3; k++) { const float v = h[k] - look[k]; d2 += v * v; }
                pi_log_skip(why, 0, 0, h, d2); a.ok = false; onChar = true;
            }
        }
    }
    a.tick = now; a.src = onChar ? 0 : 1;                // 0: the hand hook casts its own ray instead
    g_piAim = a;
    if (InterlockedIncrement(&g_piAimLogs) <= 4) {      // the first few, to check the layout in the next test
        Buf l; l.str("place item: aim ray status ").u(a.status).str(" hit (").f(h[0], 3).c(',').f(h[1], 3).c(',').f(h[2], 3).str(") normal (")
            .f(nn[0], 2).c(',').f(nn[1], 2).c(',').f(nn[2], 2).str(") camera (").fix(cam[0]).c(',').fix(cam[1]).c(',').fix(cam[2]).str(") ")
            .f((float)a.dist, 2).str(" m: ").str(a.ok ? "ok" : "no surface in range").str("; bytes");
        for (int k = 0; k < 0x20; k++) l.c(' ').u(ray[k], 16, 2);
        log_line(l);
    }
    // the drawn marker needs the camera of the frame (as with an object in hand)
    cam_ring_push(sys, cam, (const float*)(sys + kSysCamRot), now);
    g_cursorCamTick = now;
    { float dd = *(const float*)(sys + kSysCamDist); g_camDist = dd >= 0.f && dd < 50.f ? dd : 0.f; }
    if (a.ok && g_cfg.drawBox) {
        int64_t m[3];
        for (int k = 0; k < 3; k++) m[k] = a.hit[k] + (int64_t)((double)a.nrm[k] * 0.05 * core::kFix);
        set_item_mark(m);
    }
}
static bool pi_aim_ok(PiAim* out) { const PiAim a = g_piAim; if (out) *out = a; return a.ok && GetTickCount() - a.tick < 500; }

// dev4: the aim of every frame. dev3's test showed client_cursor (and with it the game's ray above)
// runs only for a frame or two after the hand item changes when a material or food is held (4 rays
// in 40 s), so the marker never showed and G found no aim. The mod casts its own ray from the camera
// of the frame (the render camera, vkdraw's ring) through the voxel world, with the hover code's voxel
// query (one column of 48 voxels per (x, z), cached), from the hand hook (client_cycle_inventory_stock
// runs every frame). Objects (props) are not voxels: the ray goes through them. The game's ray, when it
// did run in the last 100 ms, is used as before.
// dev6 (FPS): dev5 checked the voxel world with readable_len (VirtualQuery, about 1 ms in this
// process) for every column it read, up to 32 columns a frame, recast every frame and forgot columns
// after 1.5 s: in place mode that was tens of ms a frame. Now: the world is checked once per cast with
// the page-cached readable(), the ray is cast again only when the camera moved or turned (else the last
// aim is kept, refreshed every 250 ms for edits), at most kPiColsPerFrame new columns a frame, columns
// kept 5 s. [Debug] Profile=1: "place aim" / "game:place aim" slots and a "place item: aim" line.
static const int kPiColsPerFrame = 6;
struct PiCol { int32_t vx, vz, v0; DWORD tick; uint64_t bits; };
static PiCol g_piCol[1024];
static int g_piColBudget = 0;
static void* g_piW0 = nullptr; static void* g_piW1 = nullptr;     // the voxel world of this cast
static LONG g_piCasts = 0, g_piSkips = 0, g_piCols = 0;
static int pi_vox_solid(int64_t x, int64_t y, int64_t z) {
    if (x < 0 || z < 0 || y < 24 || x > 0x7fffffff || z > 0x7fffffff || y > 0x7fffffff) return 0;
    const int32_t vx = (int32_t)x, vz = (int32_t)z, vy = (int32_t)y;
    const int32_t v0 = (int32_t)core::floor_div(vy - 24, 16) * 16;    // vy - v0 in [24, 40): inside the 48 voxels
    const uint32_t h = ((uint32_t)vx * 73856093u ^ (uint32_t)vz * 19349663u ^ (uint32_t)v0 * 83492791u) & 1023;
    PiCol& c = g_piCol[h];
    const DWORD now = GetTickCount();
    if (!(c.tick && c.vx == vx && c.vz == vz && c.v0 == v0 && now - c.tick < 5000)) {
        void* w0 = g_piW0; void* w1 = g_piW1;
        if (g_piColBudget <= 0 || !g_voxQuery || !w0 || !w1) return -1;
        g_piColBudget--; g_piCols++;
        static uint8_t ones[48];
        static int32_t hits[48][3];
        if (!ones[0]) memset(ones, 1, sizeof ones);
        VoxQuery q = {};
        q.data = ones; q.count = 48; q.bits = 0;
        q.size[0] = q.rsize[0] = 1; q.size[1] = q.rsize[1] = 48; q.size[2] = q.rsize[2] = 1;
        q.pos[0] = vx; q.pos[1] = v0; q.pos[2] = vz;
        for (int a = 0; a < 3; a++) { q.axis[a] = (uint32_t)a; q.pos3[a] = 1; }
        VoxList list = { hits, 0, 48, nullptr, 0 };
        PROF_VCALL(PF_PIAIM_G, g_voxQuery(&list, w0, w1, &q));
        uint64_t bits = 0; const uint64_t nh = list.count < 48 ? list.count : 48;
        for (uint64_t k = 0; k < nh; k++) {
            const int d = hits[k][1] - v0;
            if (hits[k][0] == vx && hits[k][2] == vz && d >= 0 && d < 48) bits |= 1ull << d;
        }
        c.vx = vx; c.vz = vz; c.v0 = v0; c.bits = bits; c.tick = now ? now : 1;
    }
    return (int)((c.bits >> (vy - v0)) & 1);
}
static volatile LONG g_piVoxLogs = 0;
static LONG g_piPhysCasts = 0, g_piPhysHits = 0, g_piPhysObj = 0;
static void pi_mark(const PiAim& a) {
    if (!a.ok || !g_cfg.drawBox) return;
    int64_t m[3];
    for (int k = 0; k < 3; k++) m[k] = a.hit[k] + (int64_t)((double)a.nrm[k] * 0.05 * core::kFix);
    set_item_mark(m);
}
// dev7: one physics ray for this view; true when it hit (g_piAim set), false: use the voxel ray
static bool pi_phys_try(const int64_t* cam, const float* q, const double* fwd0, double fl, DWORD now,
                        int64_t* castCam, float* castRot, DWORD& castTick, bool& castDone) {
    if (!g_cfg.placeOnObjects) {
        static bool logged = false;
        if (!logged) { logged = true; LOG(.str("place item: physics ray not used: ").str(core::pi_phys_why(core::PI_PHYS_OFF)).str(" -> voxel ray")); }
        return false;
    }
    double fwd[3];
    for (int a = 0; a < 3; a++) fwd[a] = fwd0[a] / fl;
    PiAim a = {};
    uint32_t ent = 0;
    int why = core::PI_PHYS_READY;
    const int r = pi_phys_cast(cam, fwd, kPiRange, &a, &ent, &why);
    static int lastWhy = -1;                           // dev10: the reason, once per change
    if (why != lastWhy) {
        if (why == core::PI_PHYS_READY) LOG(.str("place item: physics ray ready (objects are hit)"));
        else LOG(.str("place item: physics ray not used: ").str(core::pi_phys_why(why)).str(" -> voxel ray"));
        lastWhy = why;
    }
    if (r < 0) return false;
    g_piPhysCasts++;
    if (r != 1) return false;                          // nothing within reach: the voxel ray decides
    g_piPhysHits++; if (ent) g_piPhysObj++;
    a.tick = now;
    g_piAim = a;
    memcpy(castCam, cam, 24); memcpy(castRot, q, 16); castTick = now; castDone = true;
    pi_mark(a);
    return true;
}
static void pi_aim_frame() {
    static DWORD last = 0; static LONG busy = 0;
    const DWORD now = GetTickCount();
    if (now - last < 8 || !g_piMode || !pi_available()) return;
    if (InterlockedExchange(&busy, 1)) return;
    PROF(PF_PIAIM);
    last = now;
    const PiAim prev = g_piAim;
    static int64_t castCam[3]; static float castRot[4]; static DWORD castTick = 0; static bool castDone = false;
    static int lastWhy = -1;
    int why = 0;                                          // why there is no voxel ray (logged once per reason)
    if (prev.src == 1 && now - prev.tick < 100) why = -1; // the game's own ray is live: keep it
    else if (!g_voxQuery) why = 1;
    else if (!g_objWorld) why = 2;
    else if (now - g_camSysTick > 250 || g_camN < 1) why = 3;
    if (why == 0) {
        int64_t cam[3] = {}; float q[4] = { 0, 0, 0, 1 }; bool ok = false;
        for (int tries = 0; tries < 4 && !ok; tries++) {
            const CamSnap& c = g_camRing[(g_camN - 1) & 15];
            const LONG s0 = c.seq; if (s0 & 1) continue;
            memcpy(cam, c.cam, 24); memcpy(q, c.rot, 16);
            ok = c.seq == s0;
        }
        const float x = q[0], y = q[1], z = q[2], w = q[3];
        double fwd[3] = { 2.0 * (x * z + w * y), 2.0 * (y * z - w * x), 1.0 - 2.0 * (x * x + y * y) };
        const double fl = core::core_sqrt((float)(fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2]));
        // the same view as the last complete cast (under 1 cm, about 0.1 degree) and fresh: keep its aim
        bool same = castDone && (prev.src == 2 || prev.src == 3) && now - castTick < 250;
        if (same) for (int a = 0; a < 3; a++) {
            const int64_t dd = cam[a] - castCam[a];
            if (dd > (int64_t)(0.01 * core::kFix) || dd < -(int64_t)(0.01 * core::kFix)) same = false;
        }
        if (same) for (int a = 0; a < 4; a++) { const float dq = q[a] - castRot[a]; if (dq > 0.001f || dq < -0.001f) same = false; }
        void* world = g_objWorld;
        if (!ok || !(fl > 0.5 && fl < 1.5)) why = 4;
        else if (same) {
            g_piSkips++;
            PiAim a = prev; a.tick = now; g_piAim = a;
            if (a.ok && g_cfg.drawBox) {
                int64_t m[3];
                for (int k = 0; k < 3; k++) m[k] = a.hit[k] + (int64_t)((double)a.nrm[k] * 0.05 * core::kFix);
                set_item_mark(m);
            }
        } else if (pi_phys_try(cam, q, fwd, fl, now, castCam, castRot, castTick, castDone)) {
            // dev7: the game's physics ray hit (objects included)
        } else if (!readable(world, 16) || !((void**)world)[0] || !((void**)world)[1]) why = 2;
        else {
            g_piW0 = ((void**)world)[0]; g_piW1 = ((void**)world)[1];
            g_piCasts++;
            for (int a = 0; a < 3; a++) fwd[a] /= fl;
            double o[3], hit[3], dist = 0; int nrm[3];
            for (int a = 0; a < 3; a++) o[a] = (double)cam[a] / core::kFix;
            g_piColBudget = kPiColsPerFrame;
            const int r = core::voxel_ray(o, fwd, 0.5, 0.3, kPiRange, pi_vox_solid, hit, nrm, &dist);
            castDone = r >= 0;
            if (r >= 0) { memcpy(castCam, cam, 24); memcpy(castRot, q, 16); castTick = now; }
            else if (prev.src == 2 && prev.ok && now - prev.tick < 400) {   // columns still to read: keep the last marker meanwhile
                PiAim a = prev; a.tick = now; g_piAim = a;
                if (g_cfg.drawBox) {
                    int64_t m[3];
                    for (int k = 0; k < 3; k++) m[k] = a.hit[k] + (int64_t)((double)a.nrm[k] * 0.05 * core::kFix);
                    set_item_mark(m);
                }
            }
            if (r >= 0) {                                     // r < 0: columns still to read, next frame
                PiAim a = {};
                a.src = 2; a.tick = now; a.status = r == 1 ? 0 : 1; a.ok = r == 1; a.dist = r == 1 ? dist : -1.0;
                if (r == 1) for (int k = 0; k < 3; k++) { a.hit[k] = (int64_t)(hit[k] * core::kFix); a.nrm[k] = (float)nrm[k]; }
                g_piAim = a;
                if (a.ok && InterlockedIncrement(&g_piVoxLogs) <= 3)
                    LOG(.str("place item: voxel ray hit (").f((float)hit[0], 3).c(',').f((float)hit[1], 3).c(',').f((float)hit[2], 3).str(") normal (")
                        .i(nrm[0]).c(',').i(nrm[1]).c(',').i(nrm[2]).str(") ").f((float)dist, 2).str(" m from the camera (").fix(cam[0]).c(',').fix(cam[1]).c(',').fix(cam[2]).c(')'));
                if (a.ok && g_cfg.drawBox) {
                    int64_t m[3];
                    for (int k = 0; k < 3; k++) m[k] = a.hit[k] + (int64_t)((double)a.nrm[k] * 0.05 * core::kFix);
                    set_item_mark(m);
                }
            }
        }
    }
    {   // dev8: which ray the aim came from, each time that changes (path, object / terrain)
        const PiAim cur = g_piAim;
        static uint8_t lastSrc = 0xff; static uint32_t lastEnt = 0xffffffff; static LONG pathLogs = 0;
        if (cur.ok && (cur.src != lastSrc || cur.ent != lastEnt)) {
            lastSrc = cur.src; lastEnt = cur.ent;
            if (InterlockedIncrement(&pathLogs) <= 60)
                LOG(.str("place item: aim now ").str(pi_aim_src(cur)).str(" entity ").x(cur.ent).c(' ').f((float)cur.dist, 2).str(" m at (")
                    .fix(cur.hit[0]).c(',').fix(cur.hit[1]).c(',').fix(cur.hit[2]).str(")")
                    .str(cur.src == 3 ? (g_piPhysFirstNearest ? "" : ", nearest was not the game's first hit") : ""));
        }
    }
    if (why > 0 && why != lastWhy) {
        static const char* const txt[] = { "", "no voxel query (block query not available)", "no voxel world seen yet",
                                           "no camera of this frame (render camera not found yet)", "camera not readable" };
        LOG(.str("place item: no aim this frame: ").str(txt[why]));
    }
    if (why >= 0) lastWhy = why;
    static DWORD statTick = 0;
    if (g_prof && now - statTick > 10000) {
        if (statTick) LOG(.str("place item: aim in 10 s: ").i(g_piPhysCasts).str(" physics rays (").i(g_piPhysHits).str(" hits, ").i(g_piPhysObj)
            .str(" on objects, ").i(g_piCharSkips).str(" character hits skipped), ").i(g_piCasts).str(" voxel rays cast, ").i(g_piSkips).str(" frames kept the last aim (camera still), ")
            .i(g_piCols).str(" voxel columns read"));
        statTick = now; g_piCasts = g_piSkips = g_piCols = g_piPhysCasts = g_piPhysHits = g_piPhysObj = g_piCharSkips = 0;
    }
    InterlockedExchange(&busy, 0);
}
static int64_t g_piPos[3]; static float g_piRot[4];  // the spawn transform of the current request

// The hand item stays known after its last read: client_cycle_inventory_stock does not run every
// frame (dev2's 500 ms limit hid the item, so G did nothing and logged nothing). The server
// checks the slot still holds the item.
static volatile LONG g_piHandReads = 0;
static bool pi_hand_simple(const PiHand& h) { return h.item && !pi_why_not(h.info, h.pide); }
static bool pi_available() { return g_cfg.keyPlaceItem > 0 && !g_modOff && g_piClientOk && pi_hand_simple(g_piHand); }

static void pi_press(const PiAim& aim) {
    const PiHand h = g_piHand;
    if (remote_known() || g_dedicated) { flash(T(S_PI_REMOTE)); beep(MB_ICONHAND); LOG(.str("place item: refused, joined someone else's world")); return; }
    if (!g_piServerOk) { flash(T(S_PI_UNAVAILABLE)); beep(MB_ICONHAND); LOG(.str("place item: refused, the server part is not available")); return; }
    if (g_piState != PI_IDLE && GetTickCount() - g_piReq.tick < 3000) { LOG(.str("place item: refused, request ").u(g_piReq.seq).str(" still waits for the server")); return; }
    if (!aim.ok || GetTickCount() - aim.tick >= 500) {
        flash(T(S_PI_NO_SURFACE)); beep(MB_ICONHAND);
        LOG(.str("place item: refused, no surface in aim (").str(pi_aim_src(aim)).str(", status ").u(aim.status).str(", ").f((float)aim.dist, 2).str(" m, age ")
            .u(aim.tick ? GetTickCount() - aim.tick : 0).str(" ms)"));
        return;
    }
    for (int a = 0; a < 3; a++) g_piPos[a] = aim.hit[a] + (int64_t)((double)aim.nrm[a] * 0.05 * core::kFix);   // 5 cm off the surface
    g_piRot[0] = g_piRot[1] = g_piRot[2] = 0.f; g_piRot[3] = 1.f;
    const DWORD now = GetTickCount();
    memcpy(g_piReq.slot, h.slot, 8); g_piReq.item = h.item; g_piReq.seq = (uint32_t)InterlockedIncrement(&g_piSeq); g_piReq.tick = now;
    g_piResult = 0;
    LOG(.str("place item: request ").u(g_piReq.seq).str(" item ").u(h.item).str(" from slot ").x(*(uint32_t*)h.slot).c('/').u(h.slot[4])
        .str(" at (").fix(g_piPos[0]).c(',').fix(g_piPos[1]).c(',').fix(g_piPos[2]).str("), ").str(pi_aim_src(aim)).c(' ').f((float)aim.dist, 2).str(" m from the camera, normal (")
        .f(aim.nrm[0], 2).c(',').f(aim.nrm[1], 2).c(',').f(aim.nrm[2], 2).c(')'));
    InterlockedExchange(&g_piState, PI_SEND);
}

// client input packet (input_encode_hook): the request as an Inspect ItemAction with the marker.
// dev4: the encoder's src is a COPY of the ClientPlayerInput component made for each frame (3a8cf0
// copies 0x3b8 bytes into the input history at 3a9099, then encodes it), and the server runs an item
// action whenever its version differs from the last one it ran (inventory_actions 404e10 / 404f2b).
// dev3 changed one frame only: the next frame would carry the game's own action again with its old
// version, and the server would have run THAT action a second time (a Trash, say, on whatever now
// sits in that slot). dev4 keeps our action in every packet until the game makes its own next action
// (the component's version changes; the game takes it from a world tick counter, 9bd990), and gives
// ours versions with the top bit set, which that counter does not reach.
static volatile LONG g_piOvOn = 0;            // our action replaces the game's in every packet
static uint32_t g_piOvGameVer = 0;            // the game's own action version when ours went in
static uint8_t g_piOvAct[0x18];               // our ItemAction
static void pi_input(uint8_t* src) {
    if (!src || !readable(src + 0x1dc, 0x18)) return;
    uint8_t* a = src + 0x1dc;
    const uint32_t ver = *(uint32_t*)(a + 0x10);
    static uint32_t lastVer = 0; static bool seen = false;
    const bool gameActed = seen && ver != lastVer;            // the game made an action this frame
    lastVer = ver; seen = true;
    if (g_piOvOn && ver != g_piOvGameVer) {
        InterlockedExchange(&g_piOvOn, 0);
        LOG(.str("place item: the game made its own item action (type ").u(a[0x14]).str(", v").u(ver).str("): it goes out as usual"));
    }
    if (g_piState == PI_SEND && !gameActed) {
        uint8_t act[0x18];
        memcpy(act, g_piReq.slot, 8);
        *(uint32_t*)(act + 8) = kPiMarker; act[0xc] = kPiMarkerIdx; act[0xd] = act[0xe] = act[0xf] = 0;
        const uint32_t prev = g_piOvOn ? *(uint32_t*)(g_piOvAct + 0x10) : ver;
        *(uint32_t*)(act + 0x10) = (prev + 1) | 0x80000000u;
        *(uint32_t*)(act + 0x14) = 0;                                 // ItemActionType Inspect (+ padding)
        memcpy(g_piOvAct, act, 0x18);
        g_piOvGameVer = ver;
        InterlockedExchange(&g_piOvOn, 1);
        g_piReq.tick = GetTickCount();
        InterlockedExchange(&g_piState, PI_SENT);
        LOG(.str("place item: request ").u(g_piReq.seq).str(" sent as item action v").x(*(uint32_t*)(act + 0x10)).str(" (game's own v").u(ver).c(')'));
    }
    if (g_piOvOn) memcpy(a, g_piOvAct, 0x18);
}

// game thread (client_cycle_inventory_stock, every frame: 5173 reads in 2 minutes in the dev3 log): the hand's ItemInfo
static uint8_t* pi_hand_info_hook(uint32_t item, void* reg) {
    uint8_t* it = g_piItemById(item, reg);
    InterlockedIncrement(&g_piHandReads);
    if (g_piHandNext.item == item && GetTickCount() - g_piHandNext.tick < 100) {
        PiHand h = g_piHandNext; h.info = it;
        static uint32_t lastItem = 0xffffffff; static uint64_t lastSlot = 0;
        if (h.item != lastItem || *(uint64_t*)h.slot != lastSlot) {
            lastItem = h.item; lastSlot = *(uint64_t*)h.slot;
            const char* why = pi_why_not(it, h.pide);
            LOG(.str("place item: in hand item ").u(h.item).str(" slot ").x(*(uint32_t*)h.slot).c('/').u(h.slot[4]).str(" pide ").x(h.pide)
                .str(it ? " cat " : "").u(it ? it[0xcc] : 0).str(" equip ").u(it ? it[0x104] : 0).str(" flags ").x(it ? *(uint32_t*)(it + 0x5dc) : 0)
                .str(why ? ": not placeable, " : ": can be placed").str(why ? why : ""));
        }
        g_piHand = h;
        if (!g_bpItemReg && reg) g_bpItemReg = reg;           // item names for the hint (bpobjects.h)
    }
    pi_aim_frame();                                           // every frame: the aim and its marker
    return it;
}

static void pi_tpl_poll();
// main.cpp: right mouse button presses taken from the game in place mode (wheel_proc), the hook thread
static bool pi_rmb_block_now() {
    if (!g_piMode || g_modOff || g_menuOpen || g_objWin) return false;
    return wheel_screen(g_hudScreen) && GetTickCount() - g_hudScreenTick < 500;
}
// input thread, every 15 ms (input_thread in main.cpp): the key, the right mouse button, the server's
// answer, the template file
static void pi_key_poll(bool focus) {
    pi_tpl_poll();
    if (!g_piClientOk) return;
    const DWORD now = GetTickCount();
    // dev4: the HUD screen as the UI hook saw it (g_hudScreen, the "hud screen N" log line), as every
    // other key reads it (hud_screen_byte() has no UI context on this thread: always -1).
    const int screen = (int)g_hudScreen; const DWORD screenAge = now - g_hudScreenTick;
    const bool onGame = wheel_screen(screen) && screenAge < 500;
    const char* off = g_modOff ? "mod off" : g_menuOpen ? "menu open" : g_objWin ? "object window open" :
                      !onGame ? "not on the game screen" : !pi_available() ? "item not placeable" : nullptr;
    if (g_piMode && off) pi_mode_off(off);
    static bool was = false;
    const bool down = g_cfg.keyPlaceItem > 0 && focus && key_down(g_cfg.keyPlaceItem);
    if (down && !was) {
        const PiHand h = g_piHand;
        const char* why = h.item ? pi_why_not(h.info, h.pide) : "nothing in hand read yet";
        char k[32]; vk_name(g_cfg.keyPlaceItem, k);
        if (g_piMode) pi_mode_off("key pressed again");
        else {
            const char* gate = g_modOff ? "mod off" : g_menuOpen ? "menu open" : g_objWin ? "object window open" :
                               !onGame ? "not on the game screen" : why ? "item not placeable" : nullptr;
            LOG(.str("place item: key ").str(k).str(" pressed: hand item ").u(h.item).str(" slot ").x(*(uint32_t*)h.slot).c('/').u(h.slot[4])
                .str(" (read ").u(h.tick ? now - h.tick : 0).str(" ms ago, ").i(g_piHandReads).str(" reads) ").str(why ? why : "can be placed")
                .str("; screen ").i(screen).str(" (").u(screenAge).str(" ms ago) -> ").str(gate ? gate : "place mode on"));
            if (!gate) {
                memcpy(g_piModeSlot, h.slot, 8); g_piModeItem = h.item;
                g_piAim = PiAim{};                         // no marker from an earlier aim
                InterlockedExchange(&g_piMode, 1);
                InterlockedExchange(&g_piRmbClicks, 0);
                if (g_wheelTid) PostThreadMessageW(g_wheelTid, WM_NULL, 0, 0);   // the mouse hook goes on now
            }
        }
    }
    was = down;
    // the right mouse button (taken from the game by the mouse hook while in place mode)
    const LONG clicks = InterlockedExchange(&g_piRmbClicks, 0);
    if (clicks && g_piMode) {
        PiAim aim; const bool aimOk = pi_aim_ok(&aim);
        LOG(.str("place item: right mouse button: item ").u(g_piModeItem).str("; aim ").str(aimOk ? "ok " : "none ").str(pi_aim_src(aim)).c(' ')
            .f((float)aim.dist, 2).str(" m status ").u(aim.status).str(" entity ").x(aim.ent).str(" age ").u(aim.tick ? now - aim.tick : 0).str(" ms"));
        pi_press(aim);
    }
    // the answer
    const LONG res = InterlockedExchange(&g_piResult, 0);
    if (res == 1) { flash(T(S_PI_PLACED)); beep(MB_ICONASTERISK); }
    else if (res == -1) { flash(T(S_PI_FAILED)); beep(MB_ICONHAND); }
    else if (res == -2) { flash(T(S_PI_NO_TEMPLATE)); beep(MB_ICONHAND); }
    if ((g_piState == PI_SENT || g_piState == PI_SEND) && GetTickCount() - g_piReq.tick > 3000) {
        const bool unsent = g_piState == PI_SEND;
        InterlockedExchange(&g_piState, PI_IDLE);
        flash(T(S_PI_NO_ANSWER)); beep(MB_ICONHAND);
        LOG(.str("place item: request ").u(g_piReq.seq).str(unsent ? " was never sent (the input packet hook did not run)" : " got no answer from the server (not this process's world?)"));
    }
}

// dev7: the hint ("[G] Place mode" / "[RMB] Place <name>  [G] Cancel") is drawn above the hotbar: draw_place_hint in main.cpp

// ---- server: the generic pickup template, remembered between sessions
static uint8_t g_piSaved[16]; static bool g_piSavedOk = false;
static void pi_tpl_path(wchar_t* p) { lstrcpyW(p, g_dir); lstrcatW(p, L"BuildingTools-PlaceItems.ini"); }
static void pi_tpl_load() {
    wchar_t p[MAX_PATH], v[64] = {}; pi_tpl_path(p);
    GetPrivateProfileStringW(L"Pickup", L"Template", L"", v, 64, p);
    uint8_t g[16] = {}; int n = 0;
    for (int k = 0; v[k] && n < 32; k++) {
        const wchar_t ch = v[k]; int d = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
        if (d < 0) { n = -1; break; }
        g[n / 2] = (uint8_t)(g[n / 2] << 4 | d); n++;
    }
    if (n == 32 && !pi_zero(g)) { memcpy(g_piSaved, g, 16); g_piSavedOk = true; Buf l; l.str("place item: pickup template from the last session "); pi_guid(l, g); log_line(l); }
}
static void pi_tpl_save(const uint8_t* g) {
    if (g_piSavedOk && !memcmp(g_piSaved, g, 16)) { Buf l; l.str("place item: pickup template "); pi_guid(l, g); l.str(" already in BuildingTools-PlaceItems.ini"); log_line(l); return; }
    memcpy(g_piSaved, g, 16); g_piSavedOk = true;
    Buf b; pi_guid(b, g);
    wchar_t v[40], p[MAX_PATH]; for (int k = 0; k <= b.n && k < 39; k++) v[k] = (wchar_t)(uint8_t)b.z()[k]; v[39] = 0;
    pi_tpl_path(p);
    const BOOL ok = WritePrivateProfileStringW(L"Pickup", L"Template", v, p);
    Buf l; l.str("place item: pickup template "); pi_guid(l, g);
    if (ok) l.str(" saved to BuildingTools-PlaceItems.ini"); else l.str(" NOT saved (error ").u(GetLastError()).c(')');
    log_line(l);
}
// input thread: a new item pickup template was seen -> the generic one goes to the file now, so a
// later session can place before any pickup was seen (dev2 only wrote it when placing)
static void pi_tpl_poll() {
    if (!g_piTplNew) return;
    void* reg = g_bpItemReg;
    if (!reg || !g_piItemById) return;                   // item registry not known yet (no item in hand read)
    g_piTplNew = 0;
    EnterCriticalSection(&g_piLock);
    int best = -1, own = 0;
    for (int i = 0; i < g_piTplN; i++) {
        if (!g_piTpl[i].pickup) continue;
        const uint8_t* f = g_piTpl[i].firstItem ? g_piItemById(g_piTpl[i].firstItem, reg) : nullptr;
        if (f && readable(f + 0x28, 16) && !memcmp(f + 0x28, g_piTpl[i].guid, 16)) { own++; continue; }
        if (best < 0 || g_piTpl[i].seen > g_piTpl[best].seen) best = i;
    }
    uint8_t g[16]; if (best >= 0) memcpy(g, g_piTpl[best].guid, 16);
    LeaveCriticalSection(&g_piLock);
    if (best >= 0) pi_tpl_save(g);
    else LOG(.str("place item: pickup templates seen are all items' own (").i(own).str("): nothing saved yet"));
}
// The template for this item: its own overridePickupEntity (+0x28) as the game's spawner does, else
// the generic one (a seen template that is not some item's own override), else last session's.
static bool pi_item_template(const uint8_t* it, void* reg, uint8_t* out, const char** how) {
    if (it && !pi_zero(it + 0x28)) { memcpy(out, it + 0x28, 16); *how = "the item's own"; return true; }
    EnterCriticalSection(&g_piLock);
    int best = -1;
    for (int i = 0; i < g_piTplN; i++) {
        if (!g_piTpl[i].pickup) continue;                                                     // not an item pickup
        const uint8_t* f = g_piTpl[i].firstItem && reg ? g_piItemById(g_piTpl[i].firstItem, reg) : nullptr;
        if (f && readable(f + 0x28, 16) && !memcmp(f + 0x28, g_piTpl[i].guid, 16)) continue;   // that item's own template
        if (best < 0 || g_piTpl[i].seen > g_piTpl[best].seen) best = i;
    }
    uint8_t g[16]; if (best >= 0) memcpy(g, g_piTpl[best].guid, 16);
    LeaveCriticalSection(&g_piLock);
    if (best >= 0) { memcpy(out, g, 16); *how = "generic (seen this session)"; return true; }
    if (g_piSavedOk) { memcpy(out, g_piSaved, 16); *how = "generic (saved)"; return true; }
    return false;
}

// our pickups this session (for the "taken back" log)
struct PiPlaced { uint32_t entity, item; };
static PiPlaced g_piPlacedList[64]; static int g_piPlacedN = 0;

alignas(16) static uint8_t g_piTx[0x7400];           // the transaction (the game keeps it on the stack: 0x71f0)
static void pi_server_place(uint8_t* act, uint8_t* ctx) {
    const PiReq req = g_piReq;
    LOG(.str("place item: server got request ").u(req.seq).str(" (v").x(*(uint32_t*)(act + 0x10)).str(", slot ").x(*(uint32_t*)act).c('/').u(act[4])
        .str(", client state ").i(g_piState).c(')'));
    if (g_piState != PI_SENT || memcmp(req.slot, act, 8)) {
        static LONG n = 0;
        if (InterlockedIncrement(&n) <= 5) LOG(.str("place item: a request from another player (slot ").x(*(uint32_t*)act).c('/').u(act[4]).str(") ignored: own world only for now"));
        return;
    }
    InterlockedExchange(&g_piState, PI_BUSY);
    LONG result = -1;
    void* sys = *(void**)ctx;
    alignas(16) uint8_t inst[0x20] = {};
    uint8_t* in = g_piSlotItem(inst, *(uint64_t*)act, *(uint64_t*)(ctx + 0x148), *(uint64_t*)(ctx + 0x168), sys);
    const uint32_t item = in ? *(uint32_t*)(in + 8) : 0, pide = in ? *(uint32_t*)(in + 12) : 0;
    void* reg = *(void**)(ctx + 0xd8);
    const uint8_t* it = item ? g_piItemById(item, reg) : nullptr;
    const char* why = pi_why_not(it, pide);
    uint8_t tpl[16]; const char* how = "";
    if (!g_piAmountOk) LOG(.str("place item: refused, the game's pick-up code is not the one checked (the loot multiplier could duplicate the item): nothing done"));
    else if (item != req.item) LOG(.str("place item: the slot holds item ").u(item).str(", not ").u(req.item).str(": nothing done"));
    else if (why) LOG(.str("place item: item ").u(item).str(" refused on the server: ").str(why));
    else if (!pi_item_template(it, reg, tpl, &how)) {
        result = -2;
        LOG(.str("place item: no pickup template known yet (walk past an item lying in a ruin once): nothing done"));
    } else {
        { Buf l; l.str("place item: template "); pi_guid(l, tpl); l.str(" (").str(how).str(") for item ").u(item); log_line(l); }
        // the transaction, built like the game's Trash handler
        alignas(16) uint8_t info[0x100] = {};
        info[0] = 1;                                 // the game's (inlined) init: all zero, then the word at +0 = 1
        *(void**)(info + 0x08) = sys;
        auto cp = [&](int to, int from) { *(uint64_t*)(info + to) = *(uint64_t*)(ctx + from); };
        cp(0x10, 0xd8); cp(0x18, 0xa8); cp(0x28, 0x160); cp(0x30, 0x148); cp(0x38, 0x190); cp(0x40, 0x168);
        cp(0x48, 0x178); cp(0x58, 0x158); cp(0xa0, 0x1b0); cp(0xa8, 0x1a0); cp(0xc0, 0xf0);
        alignas(16) uint8_t tmp[16] = {};
        uint32_t* cur = g_piCurEnt(sys, tmp);
        const uint32_t player = cur ? *cur : 0;
        *(uint32_t*)(info + 0xc8) = player;
        memset(g_piTx, 0, sizeof g_piTx);
        g_piTxInit(g_piTx);
        g_piTxBegin(g_piTx, info);
        // dev5: 411330 takes the player (the owner of the inventories), not an inventory: it looks the
        // entity up in the tx's inventory-list component (tx+0x18 = ctx+0x160) and answers 0x16 when the
        // entity has none. dev4 passed the hotbar slot's container 0x2fc6 -> status 22 every time. The
        // game's own calls pass 9bf9e0(sys) (2252a0 -> 411360) or tx+0xe0 = info+0xc8 (PayCost 3f89e0).
        alignas(16) uint8_t out[0x10] = {};
        const uint8_t cat = it[0xcc];
        const bool scaled = g_piScaled(cat);
        const uint16_t amount = scaled ? 0 : 1;      // see g_piScaled: either way the pick-up gives exactly 1
        {
            float m = 0; const bool mk = pi_loot_mult(&m);
            Buf l; l.str("place item: pick-up gives 1 (multiplier ");
            if (mk) l.f(m, 2); else l.str("not read yet");
            l.str(", category ").u(cat).str(scaled ? " scaled by it: pickup amount 0, which the game turns into exactly 1)" : " not scaled: pickup amount 1)");
            log_line(l);
        }
        const uint32_t owner = player ? player : *(uint32_t*)(g_piTx + 0xe0);
        g_piRemove(out, g_piTx, owner, item, 1);
        const bool took = out[0] == 0 && *(uint32_t*)(out + 8) == 0;
        LOG(.str("place item: take item ").u(item).str(" x1 from the inventories of player ").x(owner).str(" (slot ").x(*(uint32_t*)act).c('/').u(act[4])
            .str("): status ").u(out[0]).str(", not taken ").u(*(uint32_t*)(out + 8)).str(took ? " (ok)" : " (failed)"));
        uint32_t ent = 0;
        if (took) {
            alignas(16) uint8_t xf[0x38] = {};
            memcpy(xf, g_piPos, 24); memcpy(xf + 0x18, g_piRot, 16);
            *(float*)(xf + 0x28) = *(float*)(xf + 0x2c) = *(float*)(xf + 0x30) = 1.f;
            alignas(8) uint8_t pick[8] = {};
            *(uint32_t*)pick = item;
            pick[5] = it[0x17];                                    // rarity
            *(uint16_t*)(pick + 6) = amount;
            alignas(8) uint8_t tag[8] = {};
            PiSpawnEntry e[3] = { { kHashCurrentTransform, 0, xf, 0x38 }, { kHashPickupItem, 0, pick, 8 }, { kHashPickupModelSetup, 0, tag, 1 } };
            PiSpawnList list = { e, 3 };
            void* writer = g_piWriter(sys);
            uint32_t outEnt = 0;
            const uint8_t flag = g_piSpawnFlag && readable(g_piSpawnFlag, 1) ? *g_piSpawnFlag : 0;
            LOG(.str("place item: spawn at (").fix(g_piPos[0]).c(',').fix(g_piPos[1]).c(',').fix(g_piPos[2]).str(") rot (").f(g_piRot[0], 3).c(',')
                .f(g_piRot[1], 3).c(',').f(g_piRot[2], 3).c(',').f(g_piRot[3], 3).str("), writer ").x((uint64_t)writer).str(", flag ").u(flag));
            uint32_t* r = writer ? g_piSpawn(writer, &outEnt, player, player, tpl, &list, 0, flag) : nullptr;
            ent = r && readable(r, 4) ? *r : 0;
            LOG(.str("place item: spawn result entity ").x(ent));
        }
        if (took && ent && ent != 0xffffffffu) {
            g_piTxCommit(g_piTx);
            result = 1;
            if (g_piPlacedN < 64) g_piPlacedList[g_piPlacedN++] = PiPlaced{ ent, item };
            LOG(.str("place item: placed item ").u(item).str(" as pickup ").x(ent).str(", one item taken"));
        } else {
            g_piTxAbort(g_piTx);
            LOG(.str("place item: not placed, the transaction was rolled back (nothing taken)"));
        }
        g_piTxFree(g_piTx);
    }
    g_piResult = result;
    InterlockedExchange(&g_piState, PI_IDLE);
}
static uint64_t pi_inspect_hook(uint8_t* act, uint8_t* ctx) {
    if (act && ctx && readable(act, 0x18) && *(uint32_t*)(act + 8) == kPiMarker && act[0xc] == kPiMarkerIdx && act[0x14] == 0) {
        pi_server_place(act, ctx);
        return 0;
    }
    return g_piInspect(act, ctx);
}
// loot_pickup_item hands a pickup's item over (the entity being processed is the pickup)
static uint64_t pi_take_hook(uint64_t out, uint64_t sys, uint64_t a, uint64_t b, uint64_t x, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
    alignas(16) uint8_t tmp[16] = {};
    uint32_t* cur = sys ? g_piCurEnt((void*)sys, tmp) : nullptr;
    const uint32_t ent = cur && readable(cur, 4) ? *cur : 0;
    if (c && readable((void*)c, 8)) g_piLootSrc = *(void**)c;          // the multiplier's settings (see g_piScaled)
    // the pickup's DynamicRuntimePickupItem (a = the grant's 3rd argument, +8): amount 0 = placed by the mod (dev6)
    const uint8_t* pk = a && readable((void*)(a + 8), 8) ? *(const uint8_t**)(a + 8) : nullptr;
    const bool pkOk = pk && readable(pk, 8);
    const uint32_t pkItem = pkOk ? *(const uint32_t*)pk : 0; const uint16_t pkAmount = pkOk ? *(const uint16_t*)(pk + 6) : 0xffff;
    uint64_t r = g_piTake(out, sys, a, b, x, c, d, e, f);
    if (pkOk && pkAmount == 0) {
        float m = 0; const bool mk = pi_loot_mult(&m);
        Buf l; l.str("place item: pick-up gives 1 (multiplier ");
        if (mk) l.f(m, 2); else l.c('?');
        l.str("): placed pickup ").x(ent).str(" item ").u(pkItem).str(" amount 0, result ").u(out && readable((void*)out, 1) ? *(uint8_t*)out : 255);
        log_line(l);
    }
    bool ours = false;
    for (int i = 0; i < g_piPlacedN; i++) if (g_piPlacedList[i].entity == ent) {
        ours = true;
        LOG(.str("place item: pickup ").x(ent).str(" (item ").u(g_piPlacedList[i].item).str(") taken back with the game's pick-up, result ")
            .u(out && readable((void*)out, 1) ? *(uint8_t*)out : 255));
        g_piPlacedList[i] = g_piPlacedList[--g_piPlacedN];
        break;
    }
    static LONG n = 0;
    if (!ours && g_piPlacedN && InterlockedIncrement(&n) <= 10) LOG(.str("place item: pickup ").x(ent).str(" taken (not one placed this session)"));
    return r;
}

static void install_place_item_tool() {
    if (g_dedicated) return;
    auto rel = [](uint8_t* at) -> uint8_t* { return at && at[0] == 0xE8 ? at + 5 + *(int32_t*)(at + 1) : nullptr; };
    pi_tpl_load();
    // client: the hand
    uint8_t* hs = find_unique("PiHandItem", SIG_PI_HAND_ITEM);
    uint8_t* instSite = hs ? hs + 0x1d : nullptr, *infoSite = hs ? hs + 0x30 : nullptr;
    uint8_t* instFn = rel(instSite), *infoFn = rel(infoSite);
    if (instFn && infoFn && g_piSpawn) {
        g_piHandInst = (PiHandInstFn)instFn; g_piItemById = (PiItemByIdFn)infoFn;
        g_piClientOk = hook_calls(instFn, (void*)&pi_hand_inst_hook, &instSite, 1) == 1 &&
                       hook_calls(infoFn, (void*)&pi_hand_info_hook, &infoSite, 1) == 1;
    }
    // server: the item actions
    uint8_t* ia = find_unique("PiItemActions", SIG_PI_ITEM_ACTIONS);
    uint8_t* slotFn = ia ? rel(ia + 0x25) : nullptr, *wrFn = ia ? rel(ia + 0x5d) : nullptr;
    uint8_t* trash = ia ? rel(ia + 0xbe) : nullptr;                 // Dec 2026 update: the handlers' calls moved (Trash +0xbe, Inspect +0xd0)
    uint8_t* inspSite = ia ? ia + 0xd0 : nullptr, *inspFn = rel(inspSite);
    uint8_t* rm = find_unique("PiRemoveItem", SIG_PI_REMOVE_ITEM);
    uint8_t* os = find_unique("PropSpawnCall", SIG_PI_PROP_SPAWN);
    bool ok = slotFn && wrFn && inspFn && rm && g_piItemById && g_piSpawn &&
              trash && !memcmp(trash, "\x40\x55\x56\x57\x48\x8D\xAC\x24\x90\x8D\xFF\xFF\xB8\x70\x73\x00\x00", 17);   // 405410 since the Dec 2026 update
    if (ok) {
        // Dec 2026 update: the info block's init is inlined now (all zero, then the word at +0 = 1), so
        // pi_server_place only zeroes its buffer; the other calls moved
        g_piCurEnt = (PiCurEntFn)rel(trash + 0x1f4);
        g_piTxInit = (PiTx1Fn)rel(trash + 0x226); g_piTxBegin = (PiTxBeginFn)rel(trash + 0x236);
        g_piTxCommit = (PiTx1Fn)rel(trash + 0x2ff); g_piTxAbort = (PiTx1Fn)rel(trash + 0x337); g_piTxFree = (PiTx1Fn)rel(trash + 0x343);
        ok = g_piCurEnt && g_piTxInit && g_piTxBegin && g_piTxCommit && g_piTxAbort && g_piTxFree &&
             !memcmp(trash + 0x1b6, "\x66\xC7\x45\xB0\x01\x00", 6) &&            // the inlined info init: word [info] = 1
             !memcmp((uint8_t*)g_piTxInit, "\x33\xD2\x48\x8D\x81\x18\x01\x00\x00", 9);
    }
    if (ok && os && !memcmp(os - 7, "\x0F\xB6\x05", 3)) g_piSpawnFlag = os + *(int32_t*)(os - 4);
    if (ok) {
        g_piSlotItem = (PiSlotItemFn)slotFn; g_piWriter = (PiWriterFn)wrFn; g_piRemove = (PiRemoveFn)rm; g_piInspect = (PiInspectFn)inspFn;
        g_piServerOk = hook_calls(inspFn, (void*)&pi_inspect_hook, &inspSite, 1) == 1;
    }
    if (uint8_t* tk = find_unique("PiPickupTake", SIG_PI_PICKUP_TAKE)) {
        uint8_t* site = tk + 0x3d; uint8_t* fn = rel(site);
        if (fn && g_piCurEnt) { g_piTake = (PiTakeFn)fn; if (hook_calls(fn, (void*)&pi_take_hook, &site, 1) != 1) g_piTake = nullptr; }
        // dev6: the grant (400fd0 since the Dec 2026 update): eb9cc0 (multiplier) at +0x221, category + amount
        // (DynamicRuntimePickupItem +6), 3cfc00 at +0x236, 3cf370 at +0x251 with its "at least 1" clamp (+0xa5)
        uint8_t* scl = fn ? rel(fn + 0x236) : nullptr, *mul = fn ? rel(fn + 0x221) : nullptr, *rnd = fn ? rel(fn + 0x251) : nullptr;
        g_piAmountOk = fn && scl && mul && rnd &&
            !memcmp(fn + 0x226, "\x41\x0F\xB6\x8D\xCC\x00\x00\x00\x0F\x28\xF0\x41\x0F\xB7\x7F\x06", 16) &&
            !memcmp(scl, "\x8D\x41\xFA\xA8\xFC\x75\x08\x80\xF9\x07\x74\x03\xB0\x01\xC3", 15) &&
            !memcmp(mul, "\x48\x8B\x81\x90\x00\x00\x00\xF3\x0F\x10\x40\x38\xC3", 13) &&
            !memcmp(rnd, "\x48\x89\x5C\x24\x08\x0F\x57\xC9", 8) &&
            !memcmp(rnd + 0xa5, "\x83\xF8\x01\x73\x0B\xB8\x01\x00\x00\x00", 10);
        if (g_piAmountOk) g_piScaled = (PiScaledFn)scl;
    }
    // dev7: the physics ray (since the Dec 2026 update: a14ba0 call at +0x28, grow fn lea at -0x1d8, free call at +0xc1)
    if (uint8_t* ph = find_unique("PiPhysRay", SIG_PI_PHYS_RAY)) {
        uint8_t* call = ph + 0x28, *lea = ph - 0x1d8, *fr = ph + 0xc1;
        if (rel(call) && !memcmp(lea, "\x48\x8D\x05", 3) && !memcmp(lea - 7, "\x4C\x89\xBD\x90\x00\x00\x00", 7) &&
            !memcmp(fr - 0xb, "\x48\x8B\x8D\x90\x00\x00\x00\x48\x83\xE1\xFE", 11) && rel(fr) &&
            !memcmp(rel(call), "\x48\x83\xEC\x48\x0F\xB6\x84\x24\x80\x00\x00\x00", 12)) {
            g_piPhysRay = (PiPhysRayFn)rel(call); g_piPhysGrow = lea + 7 + *(int32_t*)(lea + 3); g_piPhysFree = (PiPhysFreeFn)rel(fr);
        }
    }
    LOG(.str("place item: physics ray (objects) ").str(g_piPhysRay ? "ok" : "NOT available (voxel ray only)").str(g_cfg.placeOnObjects ? "" : ", off by [Debug] PlaceOnObjects=0"));
    LOG(.str("place item: client ").str(g_piClientOk ? "ok" : "NOT available").str(", server ").str(g_piServerOk ? "ok" : "NOT available")
        .str(", pick-up watch ").str(g_piTake ? "ok" : "no").str(", loot multiplier code ").str(g_piAmountOk ? "ok" : "NOT as checked (placing refused)").str(", spawn flag ").str(g_piSpawnFlag ? "ok" : "default 0")
        .str("; key ").i(g_cfg.keyPlaceItem));
}
