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

struct PiTemplate { uint8_t guid[16]; uint32_t seen; uint32_t firstItem; };
static PiTemplate g_piTpl[8];
static volatile LONG g_piTplN = 0;
static CRITICAL_SECTION g_piLock;

static void pi_guid(Buf& b, const uint8_t* g) { for (int k = 0; k < 16; k++) b.u(g[k], 16, 2); }
static bool pi_zero(const uint8_t* g) { for (int k = 0; k < 16; k++) if (g[k]) return false; return true; }

// ---- the game's item pickups: remember their templates
static uint32_t* pi_pickup_spawn_hook(void* writer, uint32_t* out, uint32_t a, uint32_t b, const uint8_t* guid, PiSpawnList* list, uint8_t c, uint8_t d) {
    if (guid && readable(guid, 16) && !pi_zero(guid) && list && readable(list, 16) && list->n < 64 && readable(list->e, list->n * sizeof(PiSpawnEntry))) {
        uint32_t item = 0;
        for (uint64_t k = 0; k < list->n; k++)
            if (list->e[k].hash == kHashPickupItem && list->e[k].size >= 4 && readable(list->e[k].data, 4)) item = *(uint32_t*)list->e[k].data;
        EnterCriticalSection(&g_piLock);
        int i = 0;
        for (; i < g_piTplN; i++) if (!memcmp(g_piTpl[i].guid, guid, 16)) break;
        bool fresh = false;
        if (i == g_piTplN && i < 8) { memcpy(g_piTpl[i].guid, guid, 16); g_piTpl[i].seen = 0; g_piTpl[i].firstItem = item; g_piTplN = i + 1; fresh = true; }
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
    for (int i = 0; i < g_piTplN; i++) if (best < 0 || g_piTpl[i].seen > g_piTpl[best].seen) best = i;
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
}
