// Placing inventory items as world objects (0.35.0 research, docs/reverse-engineering-notes.md
// "Placing inventory items"). dev1 is diagnostics plus one opt-in test:
//
// - [Debug] DumpItems=1: on the first object placed in a session, every item of the game's item
//   registry goes to BuildingTools-items.txt (id, name, category, flags, placed-object template,
//   pickup template, models), read only.
// - The game's item pickups (items lying in the world): random_pickup_loot_spawner spawns a
//   template with CurrentTransform + PickupItem + PickupItemModelSetup through 95f7f0;
//   pickup_item_model_setup_static then gives it the item's pickup model (or its icon model).
//   The mod watches that call and remembers the templates it spawns (log "pickup template").
// - [Debug] PlaceAsPickup=1 (test, own world only): an object you place is spawned as that
//   template with the object's item in PickupItem instead of the object, so in game we can see
//   whether such a pickup shows the item, stays where it was put, can be taken back with the
//   game's own pick-up (E), survives saving and shows for other players. The object's own cost
//   (the item itself) is paid by the game as usual; nothing else is changed.

static const uint32_t kHashCurrentTransform = 0x027ac564;   // keen::ecs::CurrentTransform (low 32 bits of the reflection hash)
static const uint32_t kHashPickupItem       = 0x08775a90;   // keen::ecs::PickupItem (0x1c)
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
    // PickupItem {itemId, ItemReference (left 0, as the game's spawner), level, rarity, amount}
    alignas(8) uint8_t pick[0x1c] = {};
    *(uint32_t*)pick = item;
    *(uint16_t*)(pick + 0x1a) = 1;
    alignas(8) uint8_t tag[8] = {};
    PiSpawnEntry e[32]; uint64_t n = 0;
    for (uint64_t k = 0; k < list->n; k++) if (list->e[k].hash == kHashCurrentTransform) e[n++] = list->e[k];
    if (n != 1) { LOG(.str("place items: no transform in the object's spawn (").u(list->n).str(" components): placed as an object")); return g_piSpawn(writer, out, a, b, guid, list, c, d); }
    e[n++] = PiSpawnEntry{ kHashPickupItem, 0, pick, 0x1c };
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
          .str(" placed=placedEntity(item+0x3c0) pickupTpl=overridePickupEntity(+0x28) pickupModels=count(+0x20) icon=iconModel(+0x57c)")
          .str(" visual=visualModel(+0x158) visualEntity(+0x148) cursor=cursorModel(+0x36c) pide=pidEntity(+0x54c) stack=maxStackSize"); put(b); }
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
        b.str(" cat=").u(it[0xcc]).str(" flags=").x(*(uint32_t*)(it + 0x5d8)).str(" slot=").u(it[0x104]).str(" consume=").u(it[0x43c]);
        auto g = [&](const char* k, int o) { b.c(' ').str(k); if (pi_zero(it + o)) b.c('-'); else pi_guid(b, it + o); };
        g("placed=", 0x3c0); g("pickupTpl=", 0x28);
        b.str(" pickupModels=").u(*(uint32_t*)(it + 0x24));
        g("icon=", 0x57c); g("visual=", 0x158); g("visualEntity=", 0x148); g("cursor=", 0x36c); g("pide=", 0x54c);
        b.str(" stack=").u(*(uint16_t*)(it + 0x14));
        put(b);
        n++; placed += !pi_zero(it + 0x3c0); icon += !pi_zero(it + 0x57c);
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
typedef uint64_t (*PiTakeFn)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
static PiHandInstFn g_piHandInst = nullptr;
static PiItemByIdFn g_piItemById = nullptr;
static PiInspectFn  g_piInspect = nullptr;
static PiSlotItemFn g_piSlotItem = nullptr;
static PiWriterFn   g_piWriter = nullptr;
static PiCurEntFn   g_piCurEnt = nullptr;
static PiTx1Fn      g_piInfoInit = nullptr, g_piTxInit = nullptr, g_piTxCommit = nullptr, g_piTxAbort = nullptr, g_piTxFree = nullptr;
static PiTxBeginFn  g_piTxBegin = nullptr;
static PiRemoveFn   g_piRemove = nullptr;
static PiTakeFn     g_piTake = nullptr;
static const uint8_t* g_piSpawnFlag = nullptr;     // the global byte both game spawns pass last
static bool g_piClientOk = false, g_piServerOk = false;

// ---- the item in hand (client, game thread)
struct PiHand { uint8_t slot[8]; uint32_t item, pide; uint8_t* info; DWORD tick; };
static PiHand g_piHandNext;                          // instance read, ItemInfo not yet
static PiHand g_piHand;                              // last complete read
static const char* pi_why_not(const uint8_t* it, uint32_t pide) {
    if (!it || !readable(it, 0x828)) return "unknown item";
    if (pide) return "has per-item data (durability, gems, upgrades)";
    const uint32_t fl = *(const uint32_t*)(it + 0x5d8);
    if (fl & 0x2) return "has per-item data (HasPIDE)";
    if (fl & 0x4) return "a container";
    if (fl & 0x8) return "a blueprint";
    if (fl & 0x100) return "an NPC";
    if (!pi_zero(it + 0x3c0)) return "a placeable object (use object placement)";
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
    }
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
struct PiAim { int64_t hit[3]; float nrm[3]; double dist; uint8_t status, ok; DWORD tick; };
static PiAim g_piAim;
static volatile LONG g_piAimLogs = 0;
static bool pi_available();
static void set_item_mark(const int64_t* p);          // vkdraw.h
static void pi_cursor_seen(const uint8_t* out, const uint8_t* q, uint8_t* sys, const uint8_t* ray) {
    (void)out; (void)q;
    if (!sys || !ray || !readable(sys + 0x640, 0x40) || !readable(ray, 0x20) || !pi_available()) return;
    const DWORD now = GetTickCount();
    const int64_t* cam = (const int64_t*)(sys + 0x640);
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
    a.tick = now;
    g_piAim = a;
    if (InterlockedIncrement(&g_piAimLogs) <= 4) {      // the first few, to check the layout in the next test
        Buf l; l.str("place item: aim ray status ").u(a.status).str(" hit (").f(h[0], 3).c(',').f(h[1], 3).c(',').f(h[2], 3).str(") normal (")
            .f(nn[0], 2).c(',').f(nn[1], 2).c(',').f(nn[2], 2).str(") camera (").fix(cam[0]).c(',').fix(cam[1]).c(',').fix(cam[2]).str(") ")
            .f((float)a.dist, 2).str(" m: ").str(a.ok ? "ok" : "no surface in range").str("; bytes");
        for (int k = 0; k < 0x20; k++) l.c(' ').u(ray[k], 16, 2);
        log_line(l);
    }
    // the drawn marker needs the camera of the frame (as with an object in hand)
    cam_ring_push(sys, cam, (const float*)(sys + 0x658), now);
    g_cursorCamTick = now;
    { float dd = *(const float*)(sys + 0x678); g_camDist = dd >= 0.f && dd < 50.f ? dd : 0.f; }
    if (a.ok && g_cfg.drawBox) {
        int64_t m[3];
        for (int k = 0; k < 3; k++) m[k] = a.hit[k] + (int64_t)((double)a.nrm[k] * 0.05 * core::kFix);
        set_item_mark(m);
    }
}
static bool pi_aim_ok(PiAim* out) { const PiAim a = g_piAim; if (out) *out = a; return a.ok && GetTickCount() - a.tick < 500; }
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
        LOG(.str("place item: refused, no surface in aim (ray status ").u(aim.status).str(", ").f((float)aim.dist, 2).str(" m, age ")
            .u(aim.tick ? GetTickCount() - aim.tick : 0).str(" ms)"));
        return;
    }
    for (int a = 0; a < 3; a++) g_piPos[a] = aim.hit[a] + (int64_t)((double)aim.nrm[a] * 0.05 * core::kFix);   // 5 cm off the surface
    g_piRot[0] = g_piRot[1] = g_piRot[2] = 0.f; g_piRot[3] = 1.f;
    const DWORD now = GetTickCount();
    memcpy(g_piReq.slot, h.slot, 8); g_piReq.item = h.item; g_piReq.seq = (uint32_t)InterlockedIncrement(&g_piSeq); g_piReq.tick = now;
    g_piResult = 0;
    LOG(.str("place item: request ").u(g_piReq.seq).str(" item ").u(h.item).str(" from slot ").x(*(uint32_t*)h.slot).c('/').u(h.slot[4])
        .str(" at (").fix(g_piPos[0]).c(',').fix(g_piPos[1]).c(',').fix(g_piPos[2]).str("), ").f((float)aim.dist, 2).str(" m from the camera, normal (")
        .f(aim.nrm[0], 2).c(',').f(aim.nrm[1], 2).c(',').f(aim.nrm[2], 2).c(')'));
    InterlockedExchange(&g_piState, PI_SEND);
}

// client input packet (input_encode_hook): the request as an Inspect ItemAction with the marker
static void pi_input(uint8_t* src) {
    if (g_piState != PI_SEND || !src || !readable(src + 0x1dc, 0x18)) return;
    uint8_t* a = src + 0x1dc;
    memcpy(a, g_piReq.slot, 8);
    *(uint32_t*)(a + 8) = kPiMarker; a[0xc] = kPiMarkerIdx; a[0xd] = a[0xe] = a[0xf] = 0;
    *(uint32_t*)(a + 0x10) += 1;
    a[0x14] = 0;                                              // ItemActionType Inspect
    g_piReq.tick = GetTickCount();
    InterlockedExchange(&g_piState, PI_SENT);
    LOG(.str("place item: request ").u(g_piReq.seq).str(" sent as item action v").u(*(uint32_t*)(a + 0x10)));
}

// game thread (client_cycle_inventory_stock, not every frame): the hand's ItemInfo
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
                .str(it ? " cat " : "").u(it ? it[0xcc] : 0).str(" equip ").u(it ? it[0x104] : 0).str(" flags ").x(it ? *(uint32_t*)(it + 0x5d8) : 0)
                .str(why ? ": not placeable, " : ": can be placed").str(why ? why : ""));
        }
        g_piHand = h;
        if (!g_bpItemReg && reg) g_bpItemReg = reg;           // item names for the hint (bpobjects.h)
    }
    return it;
}

static void pi_tpl_poll();
// input thread, every 15 ms (input_thread in main.cpp): the key, the server's answer, the template file
static void pi_key_poll(bool focus) {
    pi_tpl_poll();
    if (!g_piClientOk) return;
    static bool was = false;
    const bool down = g_cfg.keyPlaceItem > 0 && focus && key_down(g_cfg.keyPlaceItem);
    if (down && !was) {
        const PiHand h = g_piHand;
        uint8_t* scr = hud_screen_byte();
        const int screen = scr ? *scr : -1;
        const char* why = h.item ? pi_why_not(h.info, h.pide) : "nothing in hand read yet";
        PiAim aim; const bool aimOk = pi_aim_ok(&aim);
        const DWORD now = GetTickCount();
        const char* gate = g_modOff ? "mod off" : g_menuOpen ? "menu open" : g_objWin ? "object window open" :
                           !wheel_screen(screen) ? "not on the game screen" : why ? "item not placeable" : nullptr;
        char k[32]; vk_name(g_cfg.keyPlaceItem, k);
        LOG(.str("place item: key ").str(k).str(" pressed: hand item ").u(h.item).str(" slot ").x(*(uint32_t*)h.slot).c('/').u(h.slot[4])
            .str(" (read ").u(h.tick ? now - h.tick : 0).str(" ms ago, ").i(g_piHandReads).str(" reads) ").str(why ? why : "can be placed")
            .str("; screen ").i(screen).str("; aim ").str(aimOk ? "ok " : "none ").f((float)aim.dist, 2).str(" m status ").u(aim.status)
            .str(" age ").u(aim.tick ? now - aim.tick : 0).str(" ms -> ").str(gate ? gate : "go"));
        if (!gate) pi_press(aim);
    }
    was = down;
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

// floating text hint
static bool pi_hud_info(Buf& b) {
    if (!pi_available() || g_cfg.keyPlaceItem <= 0) return false;
    char k[32]; vk_name(g_cfg.keyPlaceItem, k);
    b.c('[').str(k).str("] ").str(T(S_HUD_PLACE_ITEM));
    if (const char* n = bp_item_name(g_piHand.item)) b.str(": ").str(n);
    if (!pi_aim_ok(nullptr)) b.str(" (").str(T(S_HUD_PLACE_ITEM_AIM)).c(')');
    return true;
}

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
    if (item != req.item) LOG(.str("place item: the slot holds item ").u(item).str(", not ").u(req.item).str(": nothing done"));
    else if (why) LOG(.str("place item: item ").u(item).str(" refused on the server: ").str(why));
    else if (!pi_item_template(it, reg, tpl, &how)) {
        result = -2;
        LOG(.str("place item: no pickup template known yet (walk past an item lying in a ruin once): nothing done"));
    } else {
        { Buf l; l.str("place item: template "); pi_guid(l, tpl); l.str(" (").str(how).str(") for item ").u(item); log_line(l); }
        // the transaction, built like the game's Trash handler
        alignas(16) uint8_t info[0x100] = {};
        g_piInfoInit(info);
        info[0] = 1;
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
        alignas(16) uint8_t out[0x10] = {};
        const uint32_t inv = *(uint32_t*)act;
        g_piRemove(out, g_piTx, inv, item, 1);
        const bool took = out[0] == 0 && *(uint32_t*)(out + 8) == 0;
        LOG(.str("place item: take item ").u(item).str(" x1 from inventory ").x(inv).str(" of player ").x(player)
            .str(": status ").u(out[0]).str(", left ").u(*(uint32_t*)(out + 8)).str(took ? " (ok)" : " (failed)"));
        uint32_t ent = 0;
        if (took) {
            alignas(16) uint8_t xf[0x38] = {};
            memcpy(xf, g_piPos, 24); memcpy(xf + 0x18, g_piRot, 16);
            *(float*)(xf + 0x28) = *(float*)(xf + 0x2c) = *(float*)(xf + 0x30) = 1.f;
            alignas(8) uint8_t pick[0x1c] = {};
            *(uint32_t*)pick = item;
            pick[0x18] = it[0x17];                                 // rarity
            *(uint16_t*)(pick + 0x1a) = 1;
            alignas(8) uint8_t tag[8] = {};
            PiSpawnEntry e[3] = { { kHashCurrentTransform, 0, xf, 0x38 }, { kHashPickupItem, 0, pick, 0x1c }, { kHashPickupModelSetup, 0, tag, 1 } };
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
static uint64_t pi_take_hook(uint64_t out, uint64_t sys, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
    alignas(16) uint8_t tmp[16] = {};
    uint32_t* cur = sys ? g_piCurEnt((void*)sys, tmp) : nullptr;
    const uint32_t ent = cur && readable(cur, 4) ? *cur : 0;
    uint64_t r = g_piTake(out, sys, a, b, c, d, e, f);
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
    uint8_t* trash = ia ? rel(ia + 0xad) : nullptr;
    uint8_t* inspSite = ia ? ia + 0xc3 : nullptr, *inspFn = rel(inspSite);
    uint8_t* rm = find_unique("PiRemoveItem", SIG_PI_REMOVE_ITEM);
    uint8_t* os = find_unique("PropSpawnCall", SIG_PI_PROP_SPAWN);
    bool ok = slotFn && wrFn && inspFn && rm && g_piItemById && g_piSpawn &&
              trash && !memcmp(trash, "\x40\x55\x57\x41\x56\x48\x8D\xAC\x24\x90\x8D\xFF\xFF\xB8\x70\x73\x00\x00", 18);   // 4001c0 as on 1.0.1.2
    if (ok) {
        g_piInfoInit = (PiTx1Fn)rel(trash + 0x151); g_piCurEnt = (PiCurEntFn)rel(trash + 0x1c0);
        g_piTxInit = (PiTx1Fn)rel(trash + 0x1f2); g_piTxBegin = (PiTxBeginFn)rel(trash + 0x202);
        g_piTxCommit = (PiTx1Fn)rel(trash + 0x2c9); g_piTxAbort = (PiTx1Fn)rel(trash + 0x301); g_piTxFree = (PiTx1Fn)rel(trash + 0x30d);
        ok = g_piInfoInit && g_piCurEnt && g_piTxInit && g_piTxBegin && g_piTxCommit && g_piTxAbort && g_piTxFree &&
             !memcmp((uint8_t*)g_piInfoInit, "\x33\xC0\x66\xC7\x01\x00\x00", 7) && !memcmp((uint8_t*)g_piTxInit, "\x33\xD2\x33\xC0\x48\x89\x11", 7);
    }
    if (ok && os && !memcmp(os - 7, "\x0F\xB6\x05", 3)) g_piSpawnFlag = os + *(int32_t*)(os - 4);
    if (ok) {
        g_piSlotItem = (PiSlotItemFn)slotFn; g_piWriter = (PiWriterFn)wrFn; g_piRemove = (PiRemoveFn)rm; g_piInspect = (PiInspectFn)inspFn;
        g_piServerOk = hook_calls(inspFn, (void*)&pi_inspect_hook, &inspSite, 1) == 1;
    }
    if (uint8_t* tk = find_unique("PiPickupTake", SIG_PI_PICKUP_TAKE)) {
        uint8_t* site = tk + 0x34; uint8_t* fn = rel(site);
        if (fn && g_piCurEnt) { g_piTake = (PiTakeFn)fn; if (hook_calls(fn, (void*)&pi_take_hook, &site, 1) != 1) g_piTake = nullptr; }
    }
    LOG(.str("place item: client ").str(g_piClientOk ? "ok" : "NOT available").str(", server ").str(g_piServerOk ? "ok" : "NOT available")
        .str(", pick-up watch ").str(g_piTake ? "ok" : "no").str(", spawn flag ").str(g_piSpawnFlag ? "ok" : "default 0")
        .str("; key ").i(g_cfg.keyPlaceItem));
}
