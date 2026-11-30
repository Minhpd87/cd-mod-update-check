#include <intrin.h>
#include "inventory.h"
#include "inventory_scan.h"

#include <Windows.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>
#include <array>
#include <map>
#include <unordered_map>
#include <algorithm>
#include <thread>

#include <MinHook.h>

#include "offsets.h"
#include "player.h"
#include "equipment.h"
#include "equipment_table.h"
#include "native_character_identity.h"
#include "dye.h"
#include "item_names.h"
#include "friendly.h"
#include "../mem/scanner.h"
#include "../mem/safe_memory.h"
#include "../mem/hooks.h"
#include "../core/logger.h"
#include "../core/text.h"
#include "../core/state.h"
#include "../core/version_detect.h"
#include "../core/bg_threads.h"

namespace trinity::game
{
    using mem::Read64;
    using mem::Read32;
    using mem::Read16;
    using mem::Read8;
    using mem::ReadPtr;
    using mem::Write64;
    using mem::Write32;
    using mem::Write16;
    using mem::Write8;
    using mem::WritePtr;
    using mem::ReadCString;

    inline uintptr_t SlotStride() { return core::GetSlotStride(); }

    namespace
    {
        // Free Crafting (defined at the end of this file).
        void FreeCraftInstall();
        void FreeCraftRemove();
        void QuickUseInstall();
        void QuickUseRemove();
        void FreeCraftTick();
    }

    namespace
    {
        // --- Live handles (set on the game thread by the hook) --------------
        static int64_t g_walletSpoofValue = -1;
        static int64_t g_campSpoofAddedValue = 0;
        using GetMoney_t = int64_t(__fastcall*)(void* rcx);
        GetMoney_t oGetMoney1 = nullptr;
        GetMoney_t oGetMoney2 = nullptr;
        GetMoney_t oGetMoney3 = nullptr;

        static int64_t __fastcall hkGetMoney1(void* rcx) { return g_walletSpoofValue != -1 ? g_walletSpoofValue : oGetMoney1(rcx); }
        static int64_t __fastcall hkGetMoney2(void* rcx) { return g_walletSpoofValue != -1 ? g_walletSpoofValue : oGetMoney2(rcx); }
        static int64_t __fastcall hkGetMoney3(void* rcx) { return g_walletSpoofValue != -1 ? g_walletSpoofValue : oGetMoney3(rcx); }

        using GetItemQty_t = int64_t(__fastcall*)(void* container, uint16_t typeId, void* keyPtr);
        using GetHolder_t  = void*(__fastcall*)(void* container);
        // Per-holder insert: (bucket, err, CONTAINER, itemArr, i16, out, c, c, c).
        // Full 9-arg prototype so the trampoline forwards every argument.
        using HolderInsert_t = void*(__fastcall*)(void*, void*, void*, void*, uint16_t,
                                                  void*, uint8_t, uint8_t, uint8_t);
        // Transaction commit: (holder, err, CONTAINER, items, out, c, c).
        using Commit_t = void*(__fastcall*)(void*, void*, void*, void*, void*, void*, void*, void*, void*, void*, void*, void*);
        // The game's own slot-expansion setter (kSig_InvSetExpandSlots).
        // TU 2.02: (holder, &err, bucketType, expansionCount) - 4 args; the
        // dead 3rd pointer arg of the TU<=2.01 prototype is gone and
        // bucketType moved into r8 (see offsets.h). `count` is the expansion
        // beyond _defaultSlotCount, not the cap.
        using SetExpandSlots_20202_t = void*(__fastcall*)(void*, int*, uint16_t, uint16_t);
        using SetExpandSlots_t = void*(__fastcall*)(void*, int*, void*, uint16_t, uint16_t);
        // --- The add-item primitives (see the add-item note in offsets.h) ----
        // Resolved, not hooked: we CALL these. oHolderInsert above doubles as
        // the insert PLANNER - it is the same function (kSig_InvHolderInsert),
        // and calling its trampoline runs the original without re-entering our
        // own capture hook.
        using ItemValueCtor_t   = void*(__fastcall*)(void* itemVal, uint16_t* typeId, int64_t qty);
        using CommitPlacement_t = void*(__fastcall*)(void* holder, int* err, void* unused,
                                                     void* placement, uint16_t slotIdx,
                                                     uint16_t pad, void* vec1, void* vec2);
        using CommitPlacement4_t = void*(__fastcall*)(void* holder, int* err, void* placement, uint16_t slotIdx);
        // PE 3840 per-bucket commit and its two helpers (see kSig_AddItemRecipe_3840).
        using BucketOfType_t = uint16_t*(__fastcall*)(void* holder, uint16_t* out, uint16_t itemType, uint8_t idx);
        using CommitFlag_t   = uint8_t(__fastcall*)(void* holder);
        using CommitBucket_t = void*(__fastcall*)(void* bucket, int* err, void* placement, uint16_t slotIdx, uint8_t flag);
        BucketOfType_t oBucketOfType = nullptr;
        CommitFlag_t   oCommitFlag   = nullptr;
        CommitBucket_t oCommitBucket = nullptr;
        using FreePlacements_t  = void(__fastcall*)(void* vec);
        using ItemValueDtor_t   = void(__fastcall*)(void* itemVal);
        GetItemQty_t      oGetItemQty      = nullptr;
        GetHolder_t       oGetHolder       = nullptr;
        HolderInsert_t    oHolderInsert    = nullptr;
        Commit_t          oCommit          = nullptr;
        SetExpandSlots_20202_t oSetExpandSlots20202 = nullptr;
        SetExpandSlots_t      oSetExpandSlots      = nullptr;
        ItemValueCtor_t   oItemValueCtor   = nullptr;
        CommitPlacement_t oCommitPlacement = nullptr;
        CommitPlacement4_t oCommitPlacement4 = nullptr;
        FreePlacements_t  oFreePlacements  = nullptr;
        // Bag row list Resize(bucket, rows) - the game's own grow (kSig_BagRowsGrowCall).
        using RowsResize_t = bool(__fastcall*)(void* bucket, int32_t rows);
        RowsResize_t      oRowsResize      = nullptr;
        uintptr_t         g_rowsMaxGlobal  = 0;   // dword: most rows a list may have (1460)
        ItemValueDtor_t   oItemValueDtor   = nullptr;
        void*          g_qtyTarget   = nullptr;
        void*          g_insTarget   = nullptr;
        void*          g_commitTarget = nullptr;
        void*          g_expandTarget = nullptr;

        std::atomic<uintptr_t> g_holder{0};
        std::atomic<ULONGLONG> g_holderTick{0};

        // --- Candidate containers seen on the game thread -------------------
        // Every distinct container the commit hook observes, with the holder it
        // resolved to, recorded WITHOUT any filtering. Filtering at capture time
        // is what used to lose the server container: it is committed at load
        // BEFORE the client container exists, so any "is this the client?" test
        // is guaranteed to fail exactly when it matters. We record blind here
        // and work out which is the server one later, in ServerHolder(), once
        // the client side is resolvable. See kSig_InvCommit for the evidence.
        // `tick` is when the pair was captured, and exists so a candidate can be
        // aged before its liveness is judged: a container is not possessed the
        // instant it is created, so a just-captured entry looks dead to
        // IsLiveCharacter for a moment. Pruning on that would throw away the
        // load-time server capture - the one capture that matters.
        struct Candidate { uintptr_t container; uintptr_t holder; ULONGLONG tick; };
        constexpr int       kMaxCandidates = 16;
        constexpr ULONGLONG kCandGraceMs   = 10000; // before a corpse counts as one
        Candidate            g_cand[kMaxCandidates] = {};
        std::atomic<int>     g_candCount{0};
        CRITICAL_SECTION     g_candLock;
        bool                 g_candLockInit = false;

        // The server-authority holder: resolved lazily from g_cand, then cached.
        // A quantity edit must be written to BOTH holders or the per-frame
        // reconcile reverts it. g_serverContainer is the container that produced
        // it, kept so the cache can be RE-VALIDATED rather than trusted: the
        // holder alone cannot tell us it is still alive (freed memory can still
        // read back as a structurally sane bucket array), but its container can
        // - see IsLiveCharacter.
        std::atomic<uintptr_t> g_serverHolder{0};
        std::atomic<uintptr_t> g_serverContainer{0};
        std::atomic<ULONGLONG> g_serverTick{0};

        // Address of the core global singleton pointer (resolved once from
        // kSig_InvCoreGlobal at Install). Enables holder resolution by a pure
        // pointer walk, independent of the hook ever firing.
        uintptr_t g_coreGlobal = 0;

        // Address at which the item-info table object pointer is stored
        // (resolved once from the "iteminfo" string anchor at Install).
        uintptr_t g_itemTableGlobal = 0;
        uintptr_t g_characterTableGlobal = 0; // resolved at install; identity does no scans

        // Same, for the "ItemGroupInfo" table (the inventory category tree), the
        // "stringinfo" table (icon sprite names), the "InventoryInfo" table
        // (what each storage is called) and the localisation manager (real
        // display names). All optional: without them items fall back to
        // prettified keys in one "Uncategorised" group, storages to their engine
        // key, and nothing draws an icon.
        uintptr_t g_grpTableGlobal = 0;
        uintptr_t g_strTableGlobal = 0;
        uintptr_t g_invTableGlobal = 0;
        uintptr_t g_locMgrGlobal   = 0;

        // --- Global table overrides (Max Stack Size) --------------------------
        // Original per-row values, captured lazily the FIRST time a row is
        // ever overridden this session, so disabling the toggle later restores
        // true vanilla values rather than whatever was last written. Sized to
        // the table's row count on first use; index is the row number, same as
        // DefForRow's `row` parameter.
        std::vector<int64_t> g_origMaxStack;
        std::vector<uint8_t> g_origApplyCap;
        std::vector<bool>    g_stackCaptured;

        // --- Slot Size override (live bucket fields, not a table) ------------
        // These live on the SAME bucket objects the rest of this file already
        // walks, keyed by bucket address (stable for the session) rather than
        // a table row - captured lazily, same reasoning as the stack-size
        // vectors above.
        //
        // We capture the EXPANSION count (kOff_InvBucket_ExpandSlots), not the
        // cap, because that is the value the engine actually stores; the cap
        // is derived from it. Restoring the expansion through the game's own
        // setter puts every dependent field back consistently, which poking
        // the cap back could not do - see offsets.h.
        //
        // Keyed by bucket address AND storage type, not address alone: loading
        // a save FREES every bucket and builds new ones, so an address can be
        // recycled by a different storage. Matching the type too means a stale
        // entry from a previous load can never hand back another storage's
        // expansion count. (Restores only ever walk live buckets, so stale
        // entries are otherwise inert - they simply stop matching.)
        struct BucketCap { uintptr_t bucket; uint16_t type; uint16_t origExpand; };
        std::vector<BucketCap> g_origBucketCap;

        // Guards g_origBucketCap: Tick() (game thread) captures and restores,
        // while hkSetExpandSlots refreshes entries from whichever thread the
        // engine stamps expansions on - the server realm's sync runs off the
        // game thread, so these genuinely race without it.
        CRITICAL_SECTION g_capLock;
        bool             g_capLockInit = false;

        // Persisted vanilla expansions (PE 3663, live-caught 2026-11-14): while
        // Slot Size is on, the bucket expansion (_varyExpandSlotCount, SAVED)
        // holds OUR raised value (target - default), so a save made in that
        // state no longer carries the bought expansion, and turning the
        // feature off after a reload would leave 50 instead of 159 (50 + 109
        // bought slots). The true value is kept on disk instead; bought
        // expansions only grow, so the highest value ever observed within the
        // vanilla limit (max - default) wins.
        const char* SlotExpandPath()
        {
            static char path[MAX_PATH] = {};
            if (!path[0])
            {
                HMODULE self = nullptr;
                GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCSTR>(&SlotExpandPath), &self);
                if (GetModuleFileNameA(self, path, MAX_PATH))
                {
                    char* slash = strrchr(path, '\\');
                    if (slash) strcpy_s(slash + 1, static_cast<size_t>(path + MAX_PATH - slash - 1), "Trinity_SlotExpand.ini");
                    else strcpy_s(path, "Trinity_SlotExpand.ini");
                }
                else strcpy_s(path, "Trinity_SlotExpand.ini");
            }
            return path;
        }

        // Vanilla InventoryInfo max per storage type, kept on disk: after a
        // hot reload the live table still holds the raised values, and
        // reading those as "vanilla" made turning Slot Size off land on the
        // raised cap (live-caught 2026-11-30: bag normal read as 307, not 159).
        // Written once, the first time a type is seen; never overwritten.
        // Last cap Trinity itself wrote per storage type: an expansion that
        // only reproduces it is ours, never a bought one.
        uint16_t g_ourCapByType[64] = {};

        uint16_t VanillaTableMax(uint32_t row, uint16_t live)
        {
            char key[16];
            sprintf_s(key, "max%u", row);
            const UINT v = GetPrivateProfileIntA("vanilla", key, 0, SlotExpandPath());
            if (v > 0 && v <= 0xFFFF) return static_cast<uint16_t>(v);
            if (live == 0) return 0;
            char val[16];
            sprintf_s(val, "%u", static_cast<unsigned>(live));
            WritePrivateProfileStringA("vanilla", key, val, SlotExpandPath());
            return live;
        }

        uint16_t PersistedExpand(uint16_t type)
        {
            char key[16];
            sprintf_s(key, "type%u", static_cast<unsigned>(type));
            const UINT v = GetPrivateProfileIntA("expand", key, 0, SlotExpandPath());
            return static_cast<uint16_t>(v > 700 ? 0 : v);
        }

        // Vanilla InventoryInfo default/max per row (index = storage type),
        // captured once before Slot Size raises the max column.
        std::vector<uint16_t> g_origTableMax;
        std::vector<uint16_t> g_origTableDef;
        bool g_tableMaxCaptured = false;

        // Returns max(observed, persisted) and stores it if it grew.
        bool StorageSlotsForType(uint16_t type, uint16_t* def_, uint16_t* max_);
        uint16_t RecordExpand(uint16_t type, uint16_t observed)
        {
            // Slot Size raises the expansion itself (and that is saved), so
            // only a value the vanilla table allows (max - default) can be a
            // bought expansion; anything above it is ours and is ignored.
            uint16_t d = 0, m = 0;
            if (!StorageSlotsForType(type, &d, &m)) return observed;
            if (g_tableMaxCaptured && type < g_origTableMax.size())
            {
                d = g_origTableDef[type];
                m = g_origTableMax[type];
            }
            const uint16_t vanillaLimit = (m > d) ? static_cast<uint16_t>(m - d) : 0;
            const uint16_t have = PersistedExpand(type);
            // Expansions are per character (camp: +100 per stage; one save
            // had 100, another 400), so a valid observed value is returned
            // as-is - the file only keeps the highest one as a fallback for
            // buckets never seen with a real value.
            if (observed == 0) return have;
            if (observed > 700 || observed > vanillaLimit) return have;
            // Our own raise (default + expansion == the Slot Size value) is
            // not a bought expansion (Housing rows allow up to 990, so the
            // vanilla-limit test alone let 690 through for type 14).
            {
                const State& st = State::Get();
                if (st.invSlotSize && d + observed == st.invSlotSizeVal) return have;
                if (observed + d == 700) return have;
                if (type < 64 && g_ourCapByType[type] && observed + d == g_ourCapByType[type]) return have;
            }
            if (observed <= have) return observed;
            char key[16], val[16];
            sprintf_s(key, "type%u", static_cast<unsigned>(type));
            sprintf_s(val, "%u", static_cast<unsigned>(observed));
            WritePrivateProfileStringA("expand", key, val, SlotExpandPath());
            return observed;
        }

        bool FindOrigBucketCap(uintptr_t bucket, uint16_t type, uint16_t* out)
        {
            if (!g_capLockInit) return false;
            EnterCriticalSection(&g_capLock);
            bool found = false;
            for (const auto& e : g_origBucketCap)
                if (e.bucket == bucket && e.type == type) { *out = e.origExpand; found = true; break; }
            LeaveCriticalSection(&g_capLock);
            return found;
        }

        // First-touch capture for Tick()'s apply path: record the bucket's
        // current expansion once, so a later restore has the vanilla value.
        // A single lock hold covers the lookup and the insert, so a hook
        // refresh landing in between cannot duplicate the entry.
        void CaptureOrigExpandOnce(uintptr_t bucket, uint16_t type)
        {
            if (!g_capLockInit) return;
            EnterCriticalSection(&g_capLock);
            bool have = false;
            for (const auto& e : g_origBucketCap)
                if (e.bucket == bucket && e.type == type) { have = true; break; }
            uint16_t orig = 0;
            if (!have && Read16(bucket + kOff_InvBucket_ExpandSlots, &orig))
                g_origBucketCap.push_back({ bucket, type, RecordExpand(type, orig) });
            LeaveCriticalSection(&g_capLock);
        }

        // Slot Size raises every storage (user decision 2026-11-30). Turning
        // it off puts each back to its normal cap but never below what it
        // holds (ApplySlotCapToHolder). Kept as one switch point in case a
        // storage ever has to be left out.
        bool SlotSizeRaisesType(uint16_t t)
        {
            return t != kInvSlot_EmptyType;
        }

        // Highest cap any live bucket of a storage type needs to hold what it
        // already holds (max over both holders); keeps the InventoryInfo max
        // column from dropping below contents. Game thread only.
        constexpr uint16_t kMaxStorageTypes = 64;
        uint16_t g_typeNeedCap[kMaxStorageTypes] = {};
        // "Name held/normal" list of storages holding more than their normal
        // (vanilla) cap - shown in red under Slot Size.
        std::mutex g_overCapMutex;
        char g_overCapList[320] = "";

        // Refresh-or-insert for the expansion-setter hook: the engine just
        // told us this storage's TRUE vanilla expansion, which beats whatever
        // we captured earlier (the player may have consumed an expansion item
        // since) - so an existing entry is overwritten, not kept.
        void UpsertOrigExpand(uintptr_t bucket, uint16_t type, uint16_t vanilla)
        {
            if (!g_capLockInit) return;
            vanilla = RecordExpand(type, vanilla); // a save made with the feature on reads 0
            EnterCriticalSection(&g_capLock);
            bool have = false;
            for (auto& e : g_origBucketCap)
                if (e.bucket == bucket && e.type == type) { e.origExpand = vanilla; have = true; break; }
            if (!have)
                g_origBucketCap.push_back({ bucket, type, vanilla });
            LeaveCriticalSection(&g_capLock);
        }

        // Edge-tracking for Tick(): only re-walk the (potentially thousands of
        // rows) table when what we last successfully applied differs from what
        // the toggle currently wants - never every frame.
        bool    g_stackApplied  = false;
        int64_t g_stackAppliedVal = 0;
        bool    g_slotApplied     = false;
        int     g_slotAppliedVal  = 0;

        // Transaction guard: set while the engine's commit function is active.
        // All periodic container writes (RepairUsedSlots, SetAllSlotSizes, etc.)
        // must check this flag and SKIP to avoid racing with quest/trade/reward
        // transactions that read container metadata for packet validation.
        std::atomic<unsigned> g_commitActive{0}; // nesting/concurrent hook depth
        std::atomic<uint64_t> g_inventoryMutation{1};

        void EnsureTablesResolved();
        void EarlySlotTableWorker(); // defined after SetAllTableMaxSlots

        bool StringField(uintptr_t fieldAddr, char* out, size_t n);

        // Resolve a def pointer out of one of the shared-layout "*info" tables.
        bool DefForRow(uintptr_t tableGlobal, uint16_t row, uintptr_t* out)
        {
            if (!tableGlobal) return false;
            uintptr_t table = 0;
            if (!ReadPtr(tableGlobal, &table) || table < kMinPointer) return false;
            uint32_t count = 0;
            if (!Read32(table + core::GetTableCountOffset(), &count) || row >= count) return false;
            uintptr_t defs = 0;
            uintptr_t def = 0;
            if (core::IsRowRecordTableLayout())
            {
                // PE 3663+: rows are 0x18-byte records, def* at +8.
                if (!ReadPtr(table + core::GetTableRowsOffset(), &defs) || defs < kMinPointer) return false;
                if (!ReadPtr(defs + static_cast<uintptr_t>(row) * core::GetTableRowStride() +
                             core::GetTableRowDefOffset(), &def)) return false;
            }
            else
            {
                // Try +0x58 (TU 1.17 - 1.18+ modern) first, else +0x50 (TU 1.10 - 1.16 legacy)
                if (!ReadPtr(table + 0x58, &defs) || defs < kMinPointer)
                {
                    if (!ReadPtr(table + 0x50, &defs) || defs < kMinPointer)
                        return false;
                }
                if (!ReadPtr(defs + static_cast<uintptr_t>(row) * 8, &def)) return false;
            }
            if (def < kMinPointer) return false;
            *out = def;
            return true;
        }

        // PE 3840+: a row's string key (row +0x08 -> string object -> char*).
        bool RowKeyForIndex(uintptr_t tableGlobal, uint32_t row, char* out, size_t n)
        {
            if (!tableGlobal || !core::IsStreamedTableLayout()) return false;
            uintptr_t table = 0, rows = 0;
            uint32_t count = 0;
            if (!ReadPtr(tableGlobal, &table) || table < kMinPointer ||
                !Read32(table + core::GetTableCountOffset(), &count) || row >= count ||
                !ReadPtr(table + core::GetTableRowsOffset(), &rows) || rows < kMinPointer)
                return false;
            return StringField(rows + static_cast<uintptr_t>(row) * core::GetTableRowStride() + 0x08, out, n);
        }

        // A plain string field: fieldAddr -> string object -> char*. Shared by
        // every *info row's _stringKey and by stringinfo's _buffer.
        bool StringField(uintptr_t fieldAddr, char* out, size_t n)
        {
            uintptr_t strObj = 0;
            if (!ReadPtr(fieldAddr, &strObj)) return false;
            uintptr_t buf = 0;
            if (!ReadPtr(strObj, &buf)) return false; // *strObj = char*
            return ReadCString(buf, out, n);
        }

        // --- Item name (engine key) via the iteminfo table ------------------
        // typeId -> def -> string object -> char* key. All reads guarded.
        bool KeyForType(uint16_t typeId, char* out, size_t n)
        {
            if (core::IsStreamedTableLayout())
                return RowKeyForIndex(g_itemTableGlobal, typeId, out, n);
            uintptr_t def = 0;
            if (!DefForRow(g_itemTableGlobal, typeId, &def)) return false;
            return StringField(def + kOff_ItemDef_Key, out, n);
        }

        // --- Localised text (see kSig_LocStringGet) --------------------------
        // Replicates the engine's own getter as guarded reads. `structAddr` is
        // any 32-byte localised-string field (ItemInfo._itemName,
        // ItemGroupInfo._groupName, ...). The blob bounds check is load-bearing:
        // text is interned lazily, and a string that has not been interned yet
        // stores -1, which fails the check and makes us fall back rather than
        // read a wild pointer.
        bool LocString(uintptr_t structAddr, char* out, size_t n)
        {
            if (!g_locMgrGlobal) return false;
            uintptr_t provider = 0;
            if (!ReadPtr(structAddr, &provider) || provider < kMinPointer) return false;
            uint32_t off = 0;
            if (!Read32(provider + kOff_LocProv_Offset, &off)) return false;
            uintptr_t mgr = 0;
            if (!ReadPtr(g_locMgrGlobal, &mgr) || mgr < kMinPointer) return false;

            // TU 2.00.00+ (PE >= 2625): string pool is stored directly on LocManager
            // (mgr + 0x58 = char* pool base, mgr + 0x60 = uint32_t size).
            uintptr_t data = 0;
            uint32_t  size = 0;
            if (ReadPtr(mgr + 0x58, &data) && Read32(mgr + 0x60, &size) && data >= kMinPointer && size > 0)
            {
                if (off < size && ReadCString(data + off, out, n) && out[0] != 0)
                    return true;
            }

            // Legacy fallback (TU <= 1.18): mgr + 0x58 points to Blob object (+0x00 char* data, +0x08 uint32 size).
            uintptr_t blob = 0;
            if (ReadPtr(mgr + kOff_LocMgr_Blob, &blob) && blob >= kMinPointer)
            {
                if (Read32(blob + kOff_LocBlob_Size, &size) && off < size)
                {
                    if (ReadPtr(blob + kOff_LocBlob_Data, &data) && data >= kMinPointer)
                    {
                        if (ReadCString(data + off, out, n) && out[0] != 0)
                            return true;
                    }
                }
            }
            return false;
        }

        bool DisplayNameForType(uint16_t typeId, char* out, size_t n)
        {
            uintptr_t def = 0;
            if (!DefForRow(g_itemTableGlobal, typeId, &def)) return false;
            return LocString(def + kOff_ItemDef_Name, out, n);
        }

        // --- The game's own category tree ------------------------------------
        // An item lists the ItemGroupInfo rows it belongs to; _orderIndex says
        // what each one is (see offsets.h). Of those: 65535 never displays,
        // <=5 is the top tab, and the smallest of the rest is the category the
        // inventory shows. `tab` is optional - some items have no top tab.
        struct Category { uint16_t row; uint16_t order; uint16_t tabRow; uint16_t tabOrder; };
        constexpr Category kNoCategory{ 0xFFFF, kGrpOrder_Internal, 0xFFFF, kGrpOrder_Internal };

        bool GroupOrder(uint16_t row, uint16_t* order)
        {
            uintptr_t grp = 0;
            if (!DefForRow(g_grpTableGlobal, row, &grp)) return false;
            return Read16(grp + kOff_GrpDef_Order, order);
        }

        bool CategoryOfType(uint16_t typeId, Category* out)
        {
            uintptr_t def = 0;
            if (!DefForRow(g_itemTableGlobal, typeId, &def)) return false;
            uintptr_t rows = 0;
            uint32_t  count = 0;
            const uintptr_t groupsOff = kOff_ItemDef_Groups + core::GetItemDefLayoutShift();
            if (!ReadPtr(def + groupsOff + kOff_Vec_Data, &rows)) return false;
            if (!Read32(def + groupsOff + kOff_Vec_Count, &count)) return false;
            if (rows < kMinPointer || count == 0 || count > 4096) return false;

            Category c = kNoCategory;
            for (uint32_t i = 0; i < count; ++i)
            {
                uint16_t row = 0, order = 0;
                if (!Read16(rows + static_cast<uintptr_t>(i) * 2, &row)) continue;
                if (!GroupOrder(row, &order) || order == kGrpOrder_Internal) continue;
                if (order <= kGrpOrder_MaxTopTab)
                {
                    if (order < c.tabOrder) { c.tabRow = row; c.tabOrder = order; }
                }
                else if (order < c.order) { c.row = row; c.order = order; }
            }
            if (c.row == 0xFFFF) return false;
            *out = c;
            return true;
        }

        void Prettify(const char* key, char* out, size_t n);

        void CleanCategoryFallback(char* label, size_t n)
        {
            // The engine keys are identifiers rather than prose. Normalize
            // their common vocabulary only when localisation is unavailable;
            // real translated category names never pass through this function.
            struct Rename { const char* from; const char* to; };
            static constexpr Rename exact[] = {
                { "Ammo",             "Ammunition" },
                { "bag",              "Bags" },
                { "ETC Ku Ku Pot All", "Kuku Pot (All)" },
                { "Ku Ku Pot",        "Kuku Pot" },
                { "ETC Lure",         "Lures" },
                { "trade Unpack",     "Unpacked Trade Goods" },
                { "trade Packed",     "Packed Trade Goods" },
                { "Animal Item",      "Animal Items" },
                { "Goods",            "Trade Goods" },
                { "Equip Weapon One Hand",        "One-Handed Weapons" },
                { "Equip Weapon Shield",          "Shields" },
                { "Equip Armor Shield",           "Shields" },
                { "Equip Armor Player Shield",    "Shields" },
                { "Equip Shield",                 "Shields" },
                { "Weapon Shield",                "Shields" },
                { "Armor Shield",                 "Shields" },
                { "Equip Weapon Two Hand",        "Two-Handed Weapons" },
                { "Equip Weapon Range",           "Ranged Weapons" },
                { "Equip Weapon One Hand Dagger", "Daggers" },
                { "Equip Armor Player Helm",      "Helmets" },
                { "Equip Armor Player Armor",     "Armor" },
                { "Equip Armor Player Cloak",     "Cloaks" },
                { "Equip Armor Player Gloves",    "Gloves" },
                { "Equip Armor Player Boots",     "Boots" },
                { "Equip Accessory Necklace",     "Necklaces" },
                { "Equip Accessory Ring",         "Rings" },
                { "Equip Accessory Glasses",      "Glasses" },
                { "Equip Accessory Mask",         "Masks" },
                { "Equip Back Pack",              "Backpacks" },
                { "Equip Riding",                 "Riding Gear" },
                { "Equip Pet Armor",              "Pet Armor" },
                { "Vehicle Special",              "Special Vehicles" },
                { "Korea Food",                   "Korean Food" },
                { "Potion",                       "Potions" },
                { "Food Horse",                   "Horse Food" },
                { "Material Food",                "Food Materials" },
                { "Material Medical",             "Medical Materials" },
                { "Material Object",              "Objects" },
                { "ETC Book",                     "Books" },
                { "ETC Book Recipe",              "Recipe Books" },
                { "ETC Craft Recipe",             "Crafting Recipes" },
                { "ETC Treasure Map",             "Treasure Maps" },
                { "ETC Document",                 "Documents" },
                { "ETC Document Wall Paper",      "Wall Documents" },
                { "ETC Document Wanted",          "Wanted Posters" },
                { "Equip Tool",                   "Tools" },
                { "Money",                        "Currency" },
                { "ETC Quest Memory",             "Quest Memories" },
                { "ETC Quest Equip Special Boss", "Special Boss Quest Equipment" },
                { "ETC Key",                      "Keys" },
                { "Sealed Artifact",              "Sealed Artifacts" },
                { "Control",                      "Controls" },
            };
            for (const Rename& r : exact)
                if (_stricmp(label, r.from) == 0)
                {
                    snprintf(label, n, "%s", r.to);
                    return;
                }

            // Title-case ordinary lowercase words while preserving deliberate
            // all-caps abbreviations such as ETC, HP and MP.
            bool wordStart = true;
            for (char* p = label; *p; ++p)
            {
                if (*p == ' ' || *p == '-' || *p == '(') { wordStart = true; continue; }
                if (wordStart && islower(static_cast<unsigned char>(*p)))
                    *p = static_cast<char>(toupper(static_cast<unsigned char>(*p)));
                wordStart = false;
            }
        }

        bool GroupName(uint16_t row, char* out, size_t n)
        {
            uintptr_t grp = 0;
            if (!DefForRow(g_grpTableGlobal, row, &grp)) return false;

            // 1. Clean game engine key (e.g. "ItemGroup_Equip_Weapon_One_Hand", "ItemGroup_SubCategory_Armor_Shield")
            char key[160]{};
            if (StringField(grp + kOff_GrpDef_Key, key, sizeof(key)) && key[0] != 0)
            {
                const char* readable = key;
                constexpr const char* kSub = "ItemGroup_SubCategory_";
                constexpr const char* kCat = "ItemGroup_Category_";
                constexpr const char* kAny = "ItemGroup_";
                if (_strnicmp(key, kSub, strlen(kSub)) == 0) readable += strlen(kSub);
                else if (_strnicmp(key, kCat, strlen(kCat)) == 0) readable += strlen(kCat);
                else if (_strnicmp(key, kAny, strlen(kAny)) == 0) readable += strlen(kAny);
                if (*readable)
                {
                    Prettify(readable, out, n);
                    CleanCategoryFallback(out, n);
                    if (out[0] != 0 && strlen(out) < 40 && !strstr(out, ".") && !strstr(out, ","))
                        return true;
                }
            }

            // 2. Localized title (validated: reject descriptions/sentences with periods)
            char loc[160]{};
            if (LocString(grp + kOff_GrpDef_Name, loc, sizeof(loc)) && loc[0] != 0 && strlen(loc) < 40 && !strstr(loc, "."))
            {
                snprintf(out, n, "%s", loc);
                return true;
            }

            return out[0] != 0;
        }

        static bool ContainsSubstringCi(const char* str, const char* sub)
        {
            if (!str || !sub || !*sub) return false;
            const size_t slen = strlen(sub);
            for (const char* p = str; *p; ++p)
            {
                if (_strnicmp(p, sub, slen) == 0)
                    return true;
            }
            return false;
        }

        static bool ContainsWord(const char* str, const char* word)
        {
            if (!str || !word || !*word) return false;
            const size_t wlen = strlen(word);
            for (const char* p = str; *p; ++p)
            {
                if (_strnicmp(p, word, wlen) == 0)
                {
                    const bool leftOk = (p == str) || !isalnum(static_cast<unsigned char>(*(p - 1)));
                    const bool rightOk = (*(p + wlen) == 0) || !isalnum(static_cast<unsigned char>(*(p + wlen)));
                    if (leftOk && rightOk) return true;
                }
            }
            return false;
        }

        const char* DeduceCategoryFromItem(const char* key, const char* name)
        {
            if (!key) key = "";
            if (!name) name = "";

            auto matchKey = [&](const char* pat) -> bool {
                return ContainsSubstringCi(key, pat);
            };

            auto match = [&](const char* pat) -> bool {
                return ContainsSubstringCi(key, pat) || ContainsSubstringCi(name, pat);
            };

            auto matchWordKey = [&](const char* word) -> bool {
                return ContainsWord(key, word);
            };

            auto matchWord = [&](const char* word) -> bool {
                return ContainsWord(key, word) || ContainsWord(name, word);
            };

            // 1. Genuine Socketable Abyss Gear
            if ((matchKey("AbyssGear") || matchKey("Item_Stat_AbyssGear") || matchKey("Item_Skill_AbyssGear") ||
                 matchKey("Item_Passive_AbyssGear") || matchKey("Item_Active_AbyssGear")) &&
                !match("Box") && !match("Chest") && !match("Recipe") && !match("Blueprint"))
            {
                return "Abyss Gear";
            }

            // 2. Visione Chips & Sealed Artifacts
            if (matchKey("Visione_Chip") || matchKey("Visione") || matchKey("Sealed") || matchKey("Artifact") ||
                matchKey("AbyssArtifact") || matchKey("Abyss_Artifact") || matchKey("Abyss_Cell") || matchKey("AbyssCell") ||
                matchKey("Abyss_Transporter") || matchKey("AbyssStone") || matchKey("Abyss_InfiniteStat") ||
                matchWord("Rune") || matchWord("Relic") || matchWord("Orb") || matchWord("Totem") || matchWord("Idol") ||
                matchWord("Tablet") || matchWord("Slate") || matchWord("Charm") || matchWord("Reliquary") ||
                match("Ancient_Sculpture") || matchWord("Effigy"))
            {
                return "Sealed Artifacts";
            }

            // 3. Special Boss Quest Equipment
            if (matchKey("Special_Boss") || matchKey("SpecialBoss") || matchKey("Boss_Reward") || matchKey("Quest_Equip_Special"))
                return "Special Boss Quest Equipment";

            // 4. Controls
            if (matchKey("GantryCrane") || matchKey("Control") || matchWord("Controller") || matchWord("Remote") ||
                matchWord("Switch") || matchWord("Lever"))
                return "Controls";

            // 5. Kuku Pot (All)
            if (matchKey("KuKuPot_All") || matchKey("KuKu_Pot_All") || matchKey("KuKu_Item") ||
                matchKey("CraftingRecipe_Kuku_Pot") || matchKey("KuKu_ATAG") || match("KuKu Transmission"))
                return "Kuku Pot (All)";

            // 6. Kuku Pot
            if (matchKey("KuKuPot") || matchKey("KuKu_Pot") || matchWord("KuKu"))
                return "Kuku Pot";

            // 7. Lures
            if (matchKey("Lure") || matchWord("Lure") || matchWord("Bait") || matchWord("Decoy") ||
                matchKey("Trap_Insect") || match("Bandellure"))
                return "Lures";

            // 8. Recipe Books
            if ((match("Recipe") || match("Blueprint")) && match("Book"))
                return "Recipe Books";

            // 9. Crafting Recipes & Blueprints
            if (matchKey("CraftingRecipe") || matchKey("Recipe") || matchKey("Blueprint") || matchKey("Schematic") ||
                matchWord("Recipe") || matchWord("Blueprint") || matchWord("Schematic"))
                return "Crafting Recipes";

            // 10. Treasure Maps
            if (matchKey("Treasure") || matchWord("Treasure") || matchWord("Map") || matchWord("Chart"))
                return "Treasure Maps";

            // 11. Wanted Posters
            if (matchKey("Wanted") || matchWord("Wanted"))
                return "Wanted Posters";

            // 12. Wall Documents
            if (matchKey("WallPaper") || matchKey("Wallpaper") || (matchWord("Wall") && matchWord("Document")) ||
                matchWord("Poster") || matchWord("Posters") || matchKey("BoardPaper"))
                return "Wall Documents";

            // 13. Quest Memories, Notice Papers, Letters, Clues
            if (matchKey("NoticePaper") || matchKey("Memory") || matchKey("Quest") || matchKey("Mission") || matchKey("Bounty") ||
                matchKey("Clue") || matchKey("Evidence") || matchKey("Interaction") || matchKey("Trigger") || matchKey("Gimmick") ||
                matchKey("Cutscene") || matchKey("Request") || matchKey("Notice") || matchKey("Friendly_") ||
                matchWord("Notice") || matchWord("Clue") || matchWord("Evidence") || matchWord("Bounty") || matchWord("Memory") ||
                matchWord("Whereabouts") || matchWord("Profiling") || matchWord("Observation"))
                return "Quest Memories";

            // 14. Books
            if (matchWord("Book") || matchWord("Tome") || matchWord("Journal") || matchWord("Diary") || matchWord("Ledger"))
                return "Books";

            // 15. Documents
            if (matchKey("LostLetter") || matchKey("Letter") || matchKey("Document") || matchKey("Order") ||
                matchWord("Document") || matchWord("Scroll") || matchWord("Note") || matchWord("Letter") || matchWord("Paper") ||
                matchWord("Contract") || matchWord("Treaty") || matchWord("Page") || matchWord("Script") || matchWord("Epistle") ||
                matchWord("Records") || matchWord("Archive") || matchWord("Report") || matchWord("Sighting") || matchWord("Guide") ||
                matchWord("Manual") || matchWord("Pamphlet") || matchWord("Leaflet") || matchWord("Memo") || matchWord("Dispatch") ||
                matchWord("Log") || matchWord("Form") || matchWord("Orders"))
                return "Documents";

            // 16. Packed Trade Goods
            if (matchKey("PackedInVehicle") || matchKey("Packaged") || matchKey("Pack_Trade") || matchKey("Trade_Packed") || matchWord("Freight"))
                return "Packed Trade Goods";

            // 17. Unpacked Trade Goods
            if (matchKey("Trade_Armor") || matchKey("Trade_Weapon") || matchKey("Unpack") || matchKey("Unpacked"))
                return "Unpacked Trade Goods";

            // 18. Animal Items (Insects, small wildlife, frogs, lizards, birds, carcasses)
            if (matchKey("Animal") || matchWord("Carcass") ||
                matchKey("Item_88_Butterfly") || matchKey("Item_Axolotl") || matchKey("Item_Baby_Hedgehog") ||
                matchKey("Item_BananaSpider") || matchKey("Item_Banded_Peacock") || matchKey("Item_Bee") ||
                matchKey("Item_Beetle") || matchKey("Item_BlackTail_Flycatcher") || matchKey("Item_Black_Centipede") ||
                matchKey("Item_BlueJay") || matchKey("Item_Blue_Pansy_Butterfly") || matchKey("Item_Bumblebee") ||
                matchKey("Item_Bunting_Bird") || matchKey("Item_Butterfly") || matchKey("Item_Camel_Cricket") ||
                matchKey("Item_Chameleon") || matchKey("Item_Checkered_White") || matchKey("Item_Cockroach") ||
                matchKey("Item_Colias_Nastes") || matchKey("Item_Common_Buckeye") || matchKey("Item_Common_Green_Birdwing") ||
                matchKey("Item_Common_Nawab") || matchKey("Item_Crimson_Patch") || matchKey("Item_Desert_Orange_tip") ||
                matchKey("Item_Diana_Fritillary") || matchKey("Item_Eastern_Comma") || matchKey("Item_Eastern_Tailed_Blue") ||
                matchKey("Item_Eastern_Tiger_Swallowtail") || matchKey("Item_Firefly") || matchKey("Item_Flying_Squirrel") ||
                matchKey("Item_Frilled_Lizard") || matchKey("Item_Giant_Salamander") || matchKey("Item_Gnat") ||
                matchKey("Item_GnatWide") || matchKey("Item_Goanna") || matchKey("Item_GrassHopper") ||
                matchKey("Item_Great_Purple_Hairstreak") || matchKey("Item_Grizzled_Skipper") || matchKey("Item_Guava_Skipper") ||
                matchKey("Item_Hila_Lizard") || matchKey("Item_Hornet") || matchKey("Item_House_Centipede") ||
                matchKey("Item_Hypaurotis_Crysalus") || matchKey("Item_Iguana") || matchKey("Item_JijeongLeaf_Insect") ||
                matchKey("Item_Kallima_Inachus") || matchKey("Item_Little_Metalmark") || matchKey("Item_Longhorn_Beetle") ||
                matchKey("Item_Longtailedtit") || matchKey("Item_Luna_Moth") || matchKey("Item_Lycaena_Phlaeas") ||
                matchKey("Item_Malachite") || matchKey("Item_Meerkat") || matchKey("Item_Milbert_Tortoiseshell") ||
                matchKey("Item_Mole") || matchKey("Item_Monarch") || matchKey("Item_Moth") || matchKey("Item_Muskrat") ||
                matchKey("Item_Myscelia_Ethusa") || matchKey("Item_Neophasia_Terlooii") || matchKey("Item_Orange_Barred_Sulphur") ||
                matchKey("Item_Oriole") || matchKey("Item_Ornythion_Swallowtail") || matchKey("Item_Oxpecker") ||
                matchKey("Item_Painted_Lady") || matchKey("Item_Pipevine_Swallowtail") || matchKey("Item_Polydamas_Swallowtail") ||
                matchKey("Item_Possum") || matchKey("Item_Purple_Emperor") || matchKey("Item_Rat") ||
                matchKey("Item_Red_Spotted_Purple") || matchKey("Item_Red_Squirrel") || matchKey("Item_Regal_Fritillary") ||
                matchKey("Item_Rhinoceros_Beetle") || matchKey("Item_Ruddy_Daggerwing") || matchKey("Item_Salamander") ||
                matchKey("Item_Sea_Siater") || matchKey("Item_Silkworm_Moth") || matchKey("Item_Sleepy_Orange") ||
                matchKey("Item_Snail") || matchKey("Item_Snow_Chipmunk") || matchKey("Item_Snowy_Plover") ||
                matchKey("Item_Spicebush_Swallowtail") || matchKey("Item_Squirrel") || matchKey("Item_Stag_Beetle") ||
                matchKey("Item_Theona_Checkerspot") || matchKey("Item_Tiger_Mimic_Queen") || matchKey("Item_Viceroy") ||
                matchKey("Item_WhiteWing_Flycatcher") || matchKey("Item_White_M_Hairstreak") || matchKey("Item_White_Peacock") ||
                matchKey("Item_Zebra_Heliconian") || matchKey("Item_Zebra_Swallowtail") || matchKey("Item_dragonfly") ||
                matchKey("burrowingtoad") || matchKey("centipede") || matchKey("greenfrog") || matchKey("scorpion") || matchKey("toad") ||
                matchWord("Butterfly") || matchWord("Beetle") || matchWord("Centipede") || matchWord("Spider") ||
                matchWord("Cricket") || matchWord("Lizard") || matchWord("Salamander") || matchWord("Moth") ||
                matchWord("Flycatcher") || matchWord("Oriole") || matchWord("Oxpecker") || matchWord("Plover") ||
                matchWord("Redstart") || matchWord("Tit") || matchWord("Chipmunk") || matchWord("Squirrel") ||
                matchWord("Opossum") || matchWord("Meerkat") || matchWord("Muskrat") || matchWord("Mole") ||
                matchWord("Toad") || matchWord("Frog") || matchWord("Scorpion") || matchWord("Dragonfly") ||
                matchWord("Swallowtail"))
            {
                return "Animal Items";
            }

            // 19. Collection (Statues, props, ceramics, furniture, lamps, decor)
            if (matchKey("Collection_Prop_") || matchKey("Prop_") || matchKey("Item_Background_Breakable_") ||
                matchKey("Item_bookcase_") || matchKey("Item_closet_") || matchKey("Crow_Bell") || matchKey("Crow_Thurible") || matchKey("Goblin_Pot") ||
                matchWord("Doll") || matchWord("Toy") || matchWord("Figurine") || matchWord("Statue") ||
                matchWord("Ceramic") || matchWord("Pottery") || matchWord("Vase") || matchWord("Jar") ||
                matchWord("Bottle") || matchWord("Goblet") || matchWord("Bowl") || matchWord("Candelabra") ||
                matchWord("Furnishing") || matchWord("Furniture") || matchWord("Decor") || matchWord("Collection") ||
                matchWord("Beaker") || matchWord("Plate") || matchWord("Mortar") || matchWord("Saucer") ||
                matchWord("Trophy") || matchWord("Mirror") || matchWord("Dresser") || matchWord("Chair") ||
                matchWord("Table") || matchWord("Cabinet") || matchWord("Bench") || matchWord("Desk") ||
                matchWord("Chandelier") || matchWord("Stand") || matchWord("Painting") || matchWord("Sculpture") ||
                matchWord("Bed") || matchWord("Lamp") || matchWord("Candle") || matchWord("Prop") ||
                matchWord("Bookshelf") || matchWord("Wardrobe") || matchWord("Censer") || matchWord("Bells") ||
                matchWord("Fan") || matchWord("Pot") || matchWord("Cup"))
            {
                return "Collection";
            }

            // 20. Trade Goods (Commercial cargo, trade packs, barter commodities)
            if (matchKey("Trade_") || matchKey("Goods_") || matchKey("Item_Trade_") ||
                matchWord("Trade") || matchWord("Goods") || matchWord("Cargo") || matchWord("Crate") || matchWord("Bundle") ||
                matchWord("Merchandise") || matchWord("Delivery") || matchWord("Commodity") || matchWord("Export") || matchWord("Import") ||
                matchWord("Parcel") || matchWord("Transport") || matchWord("Bale") || matchWord("Barter") || matchWord("Coffer") ||
                matchWord("Container") || matchWord("Basket"))
            {
                return "Trade Goods";
            }

            // 21. Bags
            if (matchKey("Inventory_Bag") || matchKey("Expand_Bag") || matchKey("Slot_Bag") || _stricmp(key, "bag") == 0 || matchKey("Item_Set_"))
                return "Bags";

            // 22. Backpacks
            if (matchKey("Equip_BackPack") || matchWord("Backpack") || matchWord("BackPack") || matchWord("Knapsack") || matchWord("Rucksack") ||
                matchWord("Resonator") || (matchWord("Bag") && !match("Aging")))
                return "Backpacks";

            // 23. Pet Armor
            if (matchKey("PetArmor_") || matchKey("Pet_Armor") || matchKey("Cat_Armor") || matchKey("Dog_Armor") ||
                (matchWord("Pet") && (matchWord("Armor") || matchWord("Outfit") || matchWord("Hat") || matchWord("Helm"))))
                return "Pet Armor";

            // 24. Riding Gear
            if (matchKey("HorseArmor") || matchKey("Horse_Armor") || matchKey("Equip_Riding") ||
                matchWord("Saddle") || matchWord("Barding") || matchWord("Stirrup") || matchWord("Harness") ||
                matchWord("Horseshoe") || matchWord("Horseshoes") || matchWord("Riding") || matchWord("Mount") || matchWord("Ibex") || matchWord("Rein"))
                return "Riding Gear";

            // 25. Special Vehicles
            if (matchKey("Vehicle_") || matchWord("Vehicle") || matchWord("Wagon") || matchWord("Cart") || matchWord("Ship") || matchWord("Boat"))
                return "Special Vehicles";

            // 26. Ammunition (Cannonballs, bombs, arrows, bullets, shells)
            if (matchKey("CannonBall") || matchKey("Bullet") || matchKey("Arrow") || matchKey("Ammo") ||
                matchKey("Bomb") || matchKey("Explosive") ||
                matchWord("Cannonball") || matchWord("Cannonballs") || matchWord("Arrow") || matchWord("Arrows") ||
                matchWord("Bolt") || matchWord("Bolts") || matchWord("Bullet") || matchWord("Bullets") ||
                matchWord("Shell") || matchWord("Shells") || matchWord("Ammo") || matchWord("Ammunition") ||
                matchWord("Bomb") || matchWord("Explosive") ||
                matchWord("Projectile") || matchWord("Cartridge") || matchWord("Pellet") || matchWord("Quiver"))
            {
                return "Ammunition";
            }

            // 27. Keys & Access Permits
            if (matchKey("Key") || matchKey("Pass") || matchKey("Permit") || matchKey("License") ||
                matchWord("Key") || matchWord("Lockpick") || matchWord("Token") || matchWord("Pass") || matchWord("Emblem") ||
                matchWord("Crest") || matchWord("Badge") || matchWord("Seal") || matchWord("Sigil") || matchWord("Permission") ||
                matchWord("Ticket") || matchWord("Stamp") || matchWord("License") || matchWord("Permit"))
            {
                return "Keys";
            }

            // 28. Tools (Equip_Tool, Logging axes, Mallets, Fishing rods, Sickles, Hoes, Pickaxes, Chainsaws, Knuckledrills)
            if (matchKey("Equip_Tool") || matchKey("Equip_Felling_Axe") || matchKey("Equip_Work_Hammer") ||
                matchKey("Fishing_Rod") || matchKey("ItemCatch_FishingRod") || matchKey("Hammer_Craft") ||
                matchKey("Demeniss_Chainsaw") || matchKey("Mining_Drill") || matchKey("Equip_Broom") || matchKey("Equip_Rake") ||
                matchKey("Equip_TriRake") || matchKey("Equip_Stick") || matchKey("Equip_Trumpet") || matchKey("WarRobot_RepairTool") ||
                matchWord("Pickaxe") || matchWord("Pick") || matchWord("Sickle") || matchWord("Hoe") ||
                matchWord("Fishing") || matchWord("Chisel") || matchWord("Trowel") || matchWord("Shovel") ||
                matchWord("Saw") || matchWord("Chainsaw") || matchWord("Drill") || matchWord("Needle") || matchWord("Trap") || matchWord("Torch") || matchWord("Lighter") ||
                matchWord("Flute") || matchWord("Lute") || matchWord("Instrument") || matchWord("Drum") || matchWord("Lantern") ||
                matchWord("Bucket") || matchWord("Picket") || matchWord("Net") || matchWord("Whistle") ||
                matchWord("Compass") || matchWord("Spyglass") || matchWord("Telescope") || matchWord("Grindstone") ||
                matchWord("Anvil") || matchWord("Scissors") || matchWord("Spade") || matchWord("Mallet") ||
                matchWord("Broom") || matchWord("Rake") || matchWord("Pitchfork") || matchWord("Cane") || matchWord("Trumpet") || matchWord("Pincers") || matchWord("Welder") ||
                (matchWord("Logging") && matchWord("Axe")))
            {
                return "Tools";
            }

            // 29. Shields
            if (matchKey("OneHandShield") || matchKey("OneHandTowerShield") || matchKey("TowerShield") ||
                matchKey("Equip_Weapon_Shield") || matchKey("Equip_Armor_Shield") ||
                matchWord("Shield") || matchWord("Targe") || matchWord("Buckler") || matchWord("Pavise") || matchWord("Aegis"))
            {
                return "Shields";
            }

            // 30. RANGED WEAPONS (Bows, Crossbows, Muskets, Shotguns, Pistols, Cannons/Blasters, Flamespitters)
            bool isRanged = (
                matchKey("OneHandBow") || matchKey("OneHandMusket") || matchKey("OneHandCrossBow") ||
                matchKey("OneHandShotgun") || matchKey("OneHandPistol") || matchKey("OneHandCannon") ||
                matchKey("TwoHandCannon") || matchKey("Range_Weapon") || matchKey("OneHandRange") ||
                matchKey("MarniMusket") || matchKey("WarRobot_Cannon") || matchKey("FlameThrower") ||
                matchKey("IceThrower") || matchKey("LightningThrower") || matchKey("WarRobot_FlameThrower") ||
                matchKey("WarRobot_Gatling") || matchKey("WarRobot_Laser") ||
                matchWord("Bow") || matchWord("Crossbow") || matchWord("Musket") || matchWord("Pistol") ||
                matchWord("Shotgun") || matchWord("Cannon") || matchWord("Rifle") || matchWord("Blaster") ||
                matchWord("Arbalest") || matchWord("Slingshot") || matchWord("Flamespitter") ||
                matchWord("Frostspitter") || matchWord("Boltspitter")
            );
            if (isRanged)
            {
                if (!matchKey("TwoHandSpear") && !matchKey("musket_Flag") && !matchWord("Spear") && !matchWord("Pike"))
                {
                    return "Ranged Weapons";
                }
            }

            // 31. TWO-HANDED WEAPONS (Greatswords, Giant Hammers, Spears, Halberds, Lances, Polearms, Banner Pikes)
            if (matchKey("TwoHand") || matchKey("musket_Flag") || matchKey("demenissnobility_Flag") ||
                matchWord("Greatsword") || matchWord("GreatSword") || matchWord("GiantHammer") || matchWord("GreatHammer") ||
                matchWord("Spear") || matchWord("Lance") || matchWord("Polearm") || matchWord("Halberd") || matchWord("Glaive") ||
                matchWord("Greataxe") || matchWord("BattleAxe") || matchWord("Scythe") || matchWord("Claymore") || matchWord("Sledge") || matchWord("Pike") ||
                matchWord("Staff") || matchWord("Banner"))
            {
                return "Two-Handed Weapons";
            }

            // 32. DAGGERS
            if (matchKey("OneHandDagger") || matchKey("OneHand_Dagger") || matchWord("Dagger") || matchWord("Dirk"))
                return "Daggers";

            // 33. ONE-HANDED WEAPONS (Swords, Maces, Axes, Rapiers, Fists)
            if (((matchKey("OneHandSword") || matchKey("OneHandMace") || matchKey("OneHandAxe") || matchKey("OneHandRapier") ||
                  matchKey("Muscan_Ghost_Fist") || matchKey("WarRobot_Fist") || matchKey("PriestWand") ||
                  matchWord("Sword") || matchWord("Mace") || matchWord("Axe") || matchWord("Rapier") ||
                  matchWord("Hwando") || matchWord("Blade") || matchWord("Cutlass") || matchWord("Sabre") || matchWord("Scimitar") ||
                  matchWord("Wand") || matchWord("Hammer") || matchWord("Katana") || matchWord("Gladius") || matchWord("Flail") || matchWord("Morningstar") ||
                  (matchKey("OneHand") && !matchKey("Shield") && !matchKey("Dagger") && !matchKey("Bow") && !matchKey("Musket") &&
                   !matchKey("Pistol") && !matchKey("Shotgun") && !matchKey("Cannon") && !matchKey("Crossbow") && !matchKey("Range"))) &&
                 !matchWord("Pickaxe") && !matchKey("Hammer_Craft") && !matchWord("Saw")))
            {
                return "One-Handed Weapons";
            }

            // 34. Helmets
            if (matchKey("Fabric_Helm") || matchKey("Leather_Helm") || matchKey("PlateArmor_Helm") || matchKey("Player_Helm") ||
                matchWord("Helm") || matchWord("Helmet") || matchWord("Hat") || matchWord("Cap") || matchWord("Crown") ||
                matchWord("Hood") || matchWord("Tiara") || matchWord("Circlet") || matchWord("Visor") || matchWord("Headgear") ||
                matchWord("Turban") || matchWord("Bonnet"))
                return "Helmets";

            // 35. Cloaks
            if (matchKey("Player_Cloak") || matchKey("Leather_Cloak") || matchKey("Fabric_Cloak") ||
                matchWord("Cloak") || matchWord("Cape") || matchWord("Mantle") || matchWord("Shawl") || matchWord("Poncho") || matchWord("Scarf"))
                return "Cloaks";

            // 36. Gloves
            if (matchKey("Player_Gloves") || matchKey("Fabric_Gloves") || matchKey("Leather_Gloves") || matchKey("PlateArmor_Gloves") ||
                matchWord("Glove") || matchWord("Gloves") || matchWord("Gauntlet") || matchWord("Bracer") || matchWord("Vambrace") ||
                matchWord("Mitt") || matchWord("Cuff"))
                return "Gloves";

            // 37. Boots
            if (matchKey("Player_Boots") || matchKey("Fabric_Boots") || matchKey("Leather_Boots") || matchKey("PlateArmor_Boots") ||
                matchWord("Boot") || matchWord("Boots") || matchWord("Shoe") || matchWord("Shoes") || matchWord("Greave") ||
                matchWord("Sabaton") || matchWord("Sandal") || matchWord("Slipper"))
                return "Boots";

            // 38. Body Armor
            if (matchKey("Player_Armor") || matchKey("Cloth_Armor") || matchKey("Leather_Armor") || matchKey("PlateArmor_Armor") ||
                matchKey("Fabric_Armor") || matchKey("ChainMail_Armor") || matchKey("WarRobot_Body") ||
                matchWord("Armor") || matchWord("Cuirass") || matchWord("Breastplate") || matchWord("Hauberk") ||
                matchWord("Doublet") || matchWord("Tunic") || matchWord("Robe") || matchWord("Brigandine") ||
                matchWord("Gambeson") || matchWord("Attire") || matchWord("Outfit") || matchWord("Costume") ||
                matchWord("Garment") || matchWord("Corset") || matchWord("Jerkin") || matchWord("Surcoat") ||
                matchWord("Tabard") || matchWord("Coat") || matchWord("Vest") || matchWord("Shirt") ||
                matchWord("Dress") || matchWord("Trousers") || matchWord("Pants") || matchWord("Plating"))
                return "Armor";

            // 39. Necklaces
            if (matchKey("Accessory_Necklace") || matchKey("Accessory_Bracelet") || matchKey("TestNeck") ||
                matchWord("Necklace") || matchWord("Amulet") || matchWord("Pendant") || matchWord("Choker") || matchWord("Locket") ||
                matchWord("Talisman") || matchWord("Collar") || matchWord("Bracelet") || matchWord("Bangle") || matchWord("Wristband"))
                return "Necklaces";

            // 40. Earrings
            if (matchKey("Accessory_Earring") || matchWord("Earring") || matchWord("Earrings"))
                return "Equip Accessory Earring";

            // 41. Glasses
            if (matchKey("Accessory_Glasses") || matchWord("Glasses") || matchWord("Monocle") || matchWord("Goggle") ||
                matchWord("Eyepatch") || matchWord("Spectacle"))
                return "Glasses";

            // 42. Masks
            if (matchKey("Accessory_Mask") || matchWord("Mask") || matchWord("Veil") || matchWord("Blindfold") || matchWord("Visage"))
                return "Masks";

            // 43. Rings
            if ((matchKey("Accessory_Ring") || matchWord("Ring") || matchWord("Signet") || matchWord("Band")) &&
                !matchWord("Bandit") && !matchWord("Bandana") && !matchWord("Ringleader") && !matchWord("Offering") &&
                !matchWord("Spring") && !matchWord("String") && !matchWord("Bearing"))
                return "Rings";

            // 44. Horse Food
            if (matchKey("HorseFeed") || matchKey("Food_Horse") ||
                (matchWord("Horse") && (matchWord("Food") || matchWord("Carrot") || matchWord("Fodder") || matchWord("Feed") || matchWord("Hay"))))
                return "Horse Food";

            // 45. Potions & Recovery Consumables
            if (matchKey("Immediate_SubLevel") || matchKey("RevivalItem") ||
                matchWord("Potion") || matchWord("Elixir") || matchWord("Tonic") || matchWord("Flask") || matchWord("Remedy") ||
                matchWord("Draught") || matchWord("Brew") || matchWord("Vial") || matchWord("Salve") || matchWord("Ointment") ||
                matchWord("Balm") || matchWord("Pill") || matchWord("Amplification"))
                return "Potions";

            // 46. Medical Materials
            if (matchKey("Metarial_Medical") || matchWord("Medical") || matchWord("Medicine") || matchWord("Drug") || matchKey("Herb_Tea") ||
                matchWord("Gallbladder") || matchWord("Bile") || matchWord("Venom") || matchWord("Poison") || matchWord("Acid"))
                return "Metarial Medical";

            // 47. Korean Food (Cooked dishes)
            if (matchKey("KoreaFood") || matchKey("Freshly_Grilled_") || matchKey("Grilled_") || matchKey("Fruit_Porridge") ||
                matchKey("Haemuljjim") || matchKey("Japchae") || matchKey("Kimbap") || matchKey("Nureumjeok") ||
                matchKey("Pan_fried_") || matchKey("Jerky") ||
                matchWord("Korea") || matchWord("Soup") || matchWord("Meal") || matchWord("Stew") || matchWord("Roast") || matchWord("Dish") ||
                matchWord("Cook") || matchWord("Bread") || matchWord("Pie") || matchWord("Cake") || matchWord("Wine") || matchWord("Tea") ||
                matchWord("Beer") || matchWord("Juice") || matchWord("Ale") || matchWord("Liquor") || matchWord("Coffee") ||
                matchWord("Sausage") || matchWord("Bacon") || matchWord("Pork") || matchWord("Beef") || matchWord("Chicken") ||
                matchWord("Poultry") || matchWord("Ration") || matchWord("Pincers") || matchWord("Seafood") ||
                matchWord("Punch") || matchWord("Skewers") || matchWord("Roll") || matchWord("Jerky") ||
                (matchWord("Food") && !matchWord("Material")))
                return "Korean Food";

            // 48. Food Materials (Raw harvest, herbs, produce, ingredients)
            if (matchKey("Material_Food") || matchKey("Rare_Collect_") ||
                matchKey("Chickadee") || matchKey("Condola") || matchKey("Croton_") || matchKey("Desert_Watermelon") ||
                matchKey("Figs") || matchKey("Glow_Fruit") || matchKey("GuardianTree_Pear") || matchKey("Haasam") ||
                matchKey("HoneyComb") || matchKey("Lavender_") || matchKey("Navet") || matchKey("Oleander") ||
                matchKey("Possesion_Insam") || matchKey("Rasberry") || matchKey("Redbeet") || matchKey("Rosemary_") ||
                matchKey("SnapDragon") || matchKey("Wild_Insam") || matchKey("peas") ||
                matchWord("Ingredient") || matchWord("Crop") || matchWord("Vegetable") || matchWord("Grain") || matchWord("Wheat") ||
                matchWord("Flour") || matchWord("Apple") || matchWord("Egg") || matchWord("Flax") || matchWord("Ama") || matchWord("Bean") ||
                matchWord("Berry") || matchWord("Mushroom") || matchWord("Fungus") || matchWord("Fungi") || matchWord("Honey") ||
                matchWord("Sugar") || matchWord("Salt") || matchWord("Oil") || matchWord("Milk") || matchWord("Butter") || matchWord("Onion") ||
                matchWord("Garlic") || matchWord("Potato") || matchWord("Carrot") || matchWord("Corn") || matchWord("Rice") || matchWord("Water") ||
                matchWord("Lemon") || matchWord("Grape") || matchWord("Herb") || matchWord("Plant") || matchWord("Flower") || matchWord("Seed") ||
                matchWord("Root") || matchWord("Leaf") || matchWord("Nut") || matchWord("Stalk") || matchWord("Fish") || matchWord("Meat") ||
                matchWord("Seaweed") || matchWord("Clam") || matchWord("Algae") || matchWord("Melon") || matchWord("Fig") ||
                matchWord("Lavender") || matchWord("Rosemary") || matchWord("Ginseng") || matchWord("Raspberry") || matchWord("Beet") ||
                matchWord("Peas") || matchWord("Turnip") || matchWord("Beehive") || matchWord("Cacao") || matchWord("Chocolate"))
                return "Food Materials";

            // 49. Housing
            if (matchKey("Housing") || matchKey("House_Seed") || matchKey("Furniture_Seed") || matchKey("FarmSlot_Expansion"))
                return "Housing";

            // 50. Currency
            if (matchKey("Money_") || matchKey("Contribution_") ||
                matchWord("Money") || matchWord("Coin") || matchWord("Silver") || matchWord("Gold") || matchWord("Copper") ||
                matchWord("Cash") || matchWord("Bill") || matchWord("Currency") || matchWord("Credit") || matchWord("Tribute") ||
                matchWord("Contribution") || matchWord("Price") || matchWord("Wallet") || matchWord("Funds"))
                return "Currency";

            // 51. Metarial Object (Raw crafting materials, ores, minerals, monster drops, parts, coupon, dye)
            if (matchKey("Material_") || matchKey("Item_Material_") || matchKey("Metarial_") ||
                matchKey("BlueStone") || matchKey("GreenStone") || matchKey("RedStone") || matchKey("CharacterCustomize") ||
                matchKey("Small_Mechanical_Powerplant") || matchKey("Spider_Web") || matchKey("Item_ETC_CooltimeReduce") ||
                matchWord("Ore") || matchWord("Ingot") || matchWord("Wood") || matchWord("Timber") || matchWord("Lumber") || matchWord("Log") ||
                matchWord("Plank") || matchWord("Branch") || matchWord("Leather") || matchWord("Hide") || matchWord("Pelt") || matchWord("Fur") ||
                matchWord("Skin") || matchWord("Cloth") || matchWord("Silk") || matchWord("Fabric") || matchWord("Thread") || matchWord("Fiber") ||
                matchWord("Stone") || matchWord("Rock") || matchWord("Gem") || matchWord("Jewel") || matchWord("Diamond") || matchWord("Ruby") ||
                matchWord("Sapphire") || matchWord("Emerald") || matchWord("Topaz") || matchWord("Amber") || matchWord("Pearl") || matchWord("Fragment") ||
                matchWord("Shard") || matchWord("Dust") || matchWord("Powder") || matchWord("Alchemy") || matchWord("Refine") || matchWord("Material") ||
                matchWord("Mat") || matchWord("Craft") || matchWord("Component") || matchWord("Essence") || matchWord("Extract") || matchWord("Mineral") ||
                matchWord("Iron") || matchWord("Copper") || matchWord("Steel") || matchWord("Coal") || matchWord("Crystal") || matchWord("Scale") ||
                matchWord("Bone") || matchWord("Horn") || matchWord("Claw") || matchWord("Fang") || matchWord("Feather") || matchWord("Cell") ||
                matchWord("Fossil") || matchWord("Shell") || matchWord("Resin") || matchWord("Sap") || matchWord("Wool") || matchWord("Bar") ||
                matchWord("Chunk") || matchWord("Fluid") || matchWord("Eye") || matchWord("Heart") || matchWord("Liver") || matchWord("Blood") ||
                matchWord("Tail") || matchWord("Wing") || matchWord("Beak") || matchWord("Carapace") || matchWord("Chitin") || matchWord("Yarn") ||
                matchWord("Clay") || matchWord("Sand") || matchWord("Glass") || matchWord("Metal") || matchWord("Alloy") || matchWord("Charcoal") ||
                matchWord("Ash") || matchWord("Sulfur") || matchWord("Mercury") || matchWord("Sphere") || matchWord("Cog") || matchWord("Gear") ||
                matchWord("Spring") || matchWord("Screw") || matchWord("Wire") || matchWord("Part") || matchWord("Core") || matchWord("Scrap") ||
                matchWord("Customize") || matchWord("Coupon") || matchWord("Appearance") || matchWord("Deaging") || matchWord("Aging") ||
                matchWord("Scar") || matchWord("Dye") || matchWord("Palette") || matchWord("Hair") || matchWord("Face") || matchWord("Tattoo") ||
                matchWord("Gunpowder") || matchWord("Battery") || matchWord("Azurite") || matchWord("Epidote") || matchWord("Bloodstone") ||
                matchWord("Brimstone") || matchWord("Rubber") || matchWord("Stalactite") || matchWord("Platinum"))
            {
                return "Metarial Object";
            }

            return "Uncategorised";
        }

        // --- Category Table Info & Icons (Matching 1.18.0.2 Exactly, 100% verified in pak 12) ---
        struct CatInfoDef {
            const char* name;
            const char* icon;
            uint16_t order;
        };

        static constexpr CatInfoDef kCatInfoTable[] = {
            { "One-Handed Weapons",           "ItemIcon_ItemGroup_Equip_Weapon_OneHand",             1100 },
            { "Shields",                      "ItemIcon_ItemGroup_Equip_Weapon_Shield",              1150 },
            { "Two-Handed Weapons",           "ItemIcon_ItemGroup_twohand_weapon",                   1200 },
            { "Ranged Weapons",               "ItemIcon_ItemGroup_Equip_Weapon_Range",               1300 },
            { "Daggers",                      "ItemIcon_ItemGroup_Equip_Weapon_OneHandDagger",       1400 },
            { "Helmets",                      "ItemIcon_ItemGroup_Equip_Armor_Player_Helm",          1500 },
            { "Armor",                        "ItemIcon_ItemGroup_Equip_Armor_Player_Armor",         1600 },
            { "Cloaks",                       "ItemIcon_ItemGroup_Equip_Armor_Player_Cloak",         1700 },
            { "Gloves",                       "ItemIcon_ItemGroup_Equip_Armor_Player_Gloves",        1800 },
            { "Boots",                        "ItemIcon_ItemGroup_Equip_Armor_Player_Boots",         1900 },
            { "Necklaces",                    "ItemIcon_ItemGroup_Equip_Accessory_Necklace",         2000 },
            { "Equip Accessory Earring",      "ItemIcon_ItemGroup_Equip_Accessory_Earring",          2100 },
            { "Rings",                        "ItemIcon_ItemGroup_Equip_Accessory_Ring",             2200 },
            { "Glasses",                      "ItemIcon_ItemGroup_Equip_Accessory_Glasses",          2300 },
            { "Masks",                        "ItemIcon_ItemGroup_Equip_Accessory_Mask",             2400 },
            { "Backpacks",                    "ItemIcon_ItemGroup_Equip_BackPack",                   2500 },
            { "Riding Gear",                  "ItemIcon_ItemGroup_Equip_Horse_Armor",                2600 },
            { "Pet Armor",                    "ItemIcon_ItemGroup_Equip_Pet_Armor",                  2700 },
            { "Special Vehicles",             "ItemIcon_ItemGroup_Vehicle_Special",                  2800 },
            { "Korean Food",                  "ItemIcon_ItemGroup_dish",                             3100 },
            { "Potions",                      "ItemIcon_ItemGroup_Potion",                           3200 },
            { "Horse Food",                   "ItemIcon_ItemGroup_Food_Horse",                       3300 },
            { "Food Materials",               "ItemIcon_ItemGroup_Material_Food",                    3400 },
            { "Medical Materials",            "ItemIcon_ItemGroup_Metarial_Medical_Poison",          4100 },
            { "Metarial Medical",             "ItemIcon_ItemGroup_Metarial_Medical_Poison",          4100 },
            { "Objects",                      "ItemIcon_ItemGroup_Metarial_Object",                  4200 },
            { "Metarial Object",              "ItemIcon_ItemGroup_Metarial_Object",                  4200 },
            { "Books",                        "ItemIcon_ItemGroup_ETC_Book",                         5100 },
            { "Recipe Books",                 "ItemIcon_ItemGroup_ETC_Book_Recipe",                  5200 },
            { "Crafting Recipes",             "ItemIcon_ItemGroup_ETC_Craft_Recipe",                 5300 },
            { "Treasure Maps",                "ItemIcon_ItemGroup_ETC_TreasureMap",                  5400 },
            { "Documents",                    "ItemIcon_ItemGroup_ETC_Document",                     5500 },
            { "Wall Documents",               "ItemIcon_ItemGroup_ETC_Document_WallPaper",           5600 },
            { "Wanted Posters",               "ItemIcon_ItemGroup_ETC_Document_Wanted",              5700 },
            { "Tools",                        "ItemIcon_ItemGroup_Equip_Tool",                       6100 },
            { "Currency",                     "ItemIcon_ItemGroup_Money",                            6200 },
            { "Quest Memories",               "ItemIcon_ItemGroup_ETC_Quest_Memory",                 6300 },
            { "Special Boss Quest Equipment", "ItemIcon_ItemGroup_ETC_Quest_Equip_Special_Boss",     6400 },
            { "Keys",                         "ItemIcon_ItemGroup_ETC_Key",                          6500 },
            { "Sealed Artifacts",             "ItemIcon_ItemGroup_sealed_artifact",                  6600 },
            { "Controls",                     "ItemIcon_ItemGroup_control",                          6700 },
            { "Abyss Gear",                   "ItemIcon_ItemGroup_abyss",                            6800 },
            { "Ammunition",                   "ItemIcon_ItemGroup_Ammo",                             6900 },
            { "Housing",                      "ItemIcon_ItemGroup_seed",                             7100 },
            { "Bags",                         "ItemIcon_ItemGroup_bag",                              7200 },
            { "Collection",                   "ItemIcon_ItemGroup_collection",                       7300 },
            { "Kuku Pot (All)",               "ItemIcon_ItemGroup_kuku_item",                        7400 },
            { "Kuku Pot",                     "ItemIcon_ItemGroup_kuku_pot",                         7500 },
            { "Lures",                        "ItemIcon_ItemGroup_ETC_Lure",                         7600 },
            { "Unpacked Trade Goods",         "ItemIcon_ItemGroup_trade_unpack",                     8100 },
            { "Animal Items",                 "ItemIcon_ItemGroup_animal",                           8200 },
            { "Trade Goods",                  "ItemIcon_ItemGroup_goods",                            8300 },
            { "Packed Trade Goods",           "ItemIcon_ItemGroup_trade_packed",                     8400 },
            { "Uncategorised",                "ItemIcon_ItemGroup_special_unknown",                  9999 },
        };

        bool GetCategoryInfoByName(const char* name, uint16_t* outOrder, char* outIcon, size_t iconSize)
        {
            if (!name) return false;
            for (const auto& cat : kCatInfoTable)
            {
                if (_stricmp(cat.name, name) == 0)
                {
                    if (outOrder) *outOrder = cat.order;
                    if (outIcon && iconSize > 0) snprintf(outIcon, iconSize, "%s", cat.icon);
                    return true;
                }
            }
            if (outOrder) *outOrder = 9999;
            if (outIcon && iconSize > 0) snprintf(outIcon, iconSize, "ItemIcon_ItemGroup_special_unknown");
            return false;
        }

        // --- The game's own icons (see offsets.h) ----------------------------
        // An icon is named, not pathed: a u16 row in `stringinfo` whose _buffer
        // holds the sprite name ("ItemIcon_Prefab_cd_phm_02_sword_0039"). The
        // UI turns that into a file. This replaced a 6258-entry generated table
        // joined from community TSV dumps - same reason the name table went:
        // the game already knows, and its answer never goes stale.
        bool IconNameForRow(uint16_t row, char* out, size_t n)
        {
            if (row == kIconPath_None) return false;
            uintptr_t def = 0;
            if (!DefForRow(g_strTableGlobal, row, &def)) return false;
            if (!StringField(def + kOff_StrDef_Buffer, out, n)) return false;
            return out[0] != 0;
        }

        // An item's icon: the first entry of _itemIconList. Later entries are
        // conditional variants (gimmick state / sealed / usable); entry 0 is
        // the plain one the inventory draws.
        // TU 2.04.05+: ItemDef re-layouts have moved the icon list before
        // (BucketType went 0x428 -> 0x240). When the pinned offset yields
        // nothing, probe nearby vector-shaped fields and accept the first
        // whose entry 0 resolves to an icon-ish stringinfo name. Resolved
        // once per session and cached.
        std::atomic<uintptr_t> g_iconListOffset{ 0 }; // 0 = not probed yet

        bool ProbeIconListAt(uintptr_t def, uintptr_t off, char* out, size_t n)
        {
            uintptr_t list = 0;
            uint32_t  count = 0;
            if (!ReadPtr(def + off + kOff_Vec_Data, &list)) return false;
            if (!Read32(def + off + kOff_Vec_Count, &count)) return false;
            if (list < kMinPointer || count == 0 || count > 64) return false;
            uint16_t row = 0;
            if (!Read16(list + kOff_IconData_Path, &row)) return false;
            if (!IconNameForRow(row, out, n)) return false;
            // must look like an icon sprite, not an arbitrary string
            return _strnicmp(out, "itemicon", 8) == 0;
        }

        bool IconForType(uint16_t typeId, char* out, size_t n)
        {
            uintptr_t def = 0;
            if (!DefForRow(g_itemTableGlobal, typeId, &def)) return false;

            // 1) pinned offset, or the offset a previous probe discovered
            uintptr_t off = g_iconListOffset.load(std::memory_order_acquire);
            if (!off) off = kOff_ItemDef_Icons + core::GetItemDefLayoutShift();
            if (ProbeIconListAt(def, off, out, n)) return true;

            // 2) adaptive probe (once per session, on the first failure)
            if (g_iconListOffset.load(std::memory_order_acquire) == 0)
            {
                static constexpr uintptr_t kCandidates[] = {
                    0x0F8, 0x100, 0x108, 0x110, 0x118, 0x120, 0x128,
                    0x130, 0x138, 0x140, 0x148, 0x150, 0x158, 0x160,
                };
                for (const uintptr_t cand : kCandidates)
                {
                    char probe[96]{};
                    if (ProbeIconListAt(def, cand, probe, sizeof(probe)))
                    {
                        g_iconListOffset.store(cand, std::memory_order_release);
                        LOG_OK("inventory: item icon list re-located to def+0x%llx (was 0x%llx) - probe hit '%s'.",
                               static_cast<unsigned long long>(cand),
                               static_cast<unsigned long long>(kOff_ItemDef_Icons), probe);
                        memcpy(out, probe, n > sizeof(probe) ? sizeof(probe) : n);
                        return true;
                    }
                }
                // no candidate anywhere - pin the pinned offset so we don't
                // re-probe every call; icons on this TU resolve differently.
                g_iconListOffset.store(kOff_ItemDef_Icons + core::GetItemDefLayoutShift(), std::memory_order_release);
                // Diagnose the chain: is stringinfo itself readable?
                {
                    uintptr_t sdef = 0;
                    const bool strinfoOk = DefForRow(g_strTableGlobal, 0, &sdef) && sdef >= kMinPointer;
                    char sname[96]{};
                    const bool snameOk = strinfoOk && StringField(sdef + kOff_StrDef_Buffer, sname, sizeof(sname));
                    LOG_INFO("inventory: icon probe failed - stringinfo readable=%d row0name='%s' (empty name => stringinfo layout moved, not the icon vector).",
                             strinfoOk ? 1 : 0, sname);
                }
            }
            return false;
        }

        // A category's icon, from the same table via ItemGroupInfo._iconPath.
        // Only the displayed categories carry one; leaf groups store the
        // no-icon sentinel, which IconNameForRow rejects.
        //
        // Some displayed categories store the sentinel too, but only because the
        // sprite they want was never added to stringinfo - the .dds itself ships
        // ("Packaged Trade Goods"). For those, derive the name from the group's
        // own _stringKey; see the convention in offsets.h. A derived name that
        // isn't shipped just misses in DrawItemIcon and draws blank, which is
        // what the row does today anyway.
        bool IconForGroup(uint16_t groupRow, char* out, size_t n)
        {
            uintptr_t grp = 0;
            if (!DefForRow(g_grpTableGlobal, groupRow, &grp)) return false;
            uint16_t row = 0;
            if (Read16(grp + kOff_GrpDef_Icon, &row) && IconNameForRow(row, out, n))
                return true;

            char key[160];
            if (!StringField(grp + kOff_GrpDef_Key, key, sizeof(key))) return false;
            const size_t pfx = strlen(kGrpKey_SubCatPrefix);
            if (_strnicmp(key, kGrpKey_SubCatPrefix, pfx) != 0 || !key[pfx]) return false;
            snprintf(out, n, "%s%s", kIconPrefix_ItemGroup, key + pfx);
            return true;
        }

        uint8_t TierOfType(uint16_t typeId)
        {
            uintptr_t def = 0;
            if (!DefForRow(g_itemTableGlobal, typeId, &def)) return 0;
            uint16_t w = 0; // no Read8 helper; the tier is the low byte
            if (!Read16(def + kOff_ItemDef_Tier, &w)) return 0;
            return static_cast<uint8_t>(w & 0xFF);
        }

        // --- Display categories ---------------------------------------------
        // Both the grouping AND the labels are the game's own: the category is
        // the item's ItemGroupInfo row that the inventory displays, and its
        // name is that row's localised _groupName - the exact text and order
        // the game's own tabs use ("Ranged Weapon", "Elixir", "Crafting and
        // Refinement Material"). Nothing here is hardcoded, so it follows game
        // updates and the player's language for free. See offsets.h.

        void CleanItemName(char* name, size_t n)
        {
            struct Rename { const char* from; const char* to; };
            static constexpr Rename exact[] = {
                { "Ziane Diary", "Jian's Journal" },
                { "Ziane_Diary", "Jian's Journal" },
                { "Ziane One Hand Sword", "Jian's One-Handed Sword" },
                { "Ziane_One_Hand_Sword", "Jian's One-Handed Sword" },
                { "Visione Chip Ziane Tomb", "Vision Chip - Jian's Tomb" },
            };
            for (const Rename& r : exact)
            {
                if (_stricmp(name, r.from) == 0)
                {
                    snprintf(name, n, "%s", r.to);
                    return;
                }
            }

            // Replace leading "Ziane " with "Jian's "
            if (_strnicmp(name, "Ziane ", 6) == 0)
            {
                char rest[64];
                snprintf(rest, sizeof(rest), "%s", name + 6);
                snprintf(name, n, "Jian's %s", rest);
            }
        }

        // Turn an engine key into a readable label: check official in-game
        // name mappings first, else fallback to '_' -> ' ' and space insertion
        // at lowercase/digit -> uppercase boundaries ("OneHandSword" ->
        // "One Hand Sword", "Money_Copper" -> "Money Copper").
        void Prettify(const char* key, char* out, size_t n)
        {
            if (!key || !out || n == 0) return;
            const char* resolved = ResolveItemDisplayName(key);
            if (resolved && resolved[0] != '\0')
            {
                snprintf(out, n, "%s", resolved);
                CleanItemName(out, n);
                return;
            }

            size_t o = 0;
            for (size_t i = 0; key[i] && o < n - 1; ++i)
            {
                const char c = key[i];
                if (c == '_') { if (o && out[o - 1] != ' ') out[o++] = ' '; continue; }
                const char prev = key[i ? i - 1 : 0];
                if (i && o < n - 1 &&
                    (islower(static_cast<unsigned char>(prev)) || isdigit(static_cast<unsigned char>(prev))) &&
                    isupper(static_cast<unsigned char>(c)))
                    out[o++] = ' ';
                if (o < n - 1) out[o++] = c;
            }
            out[o] = 0;
            if (o == 0) snprintf(out, n, "%s", key);
            CleanItemName(out, n);
        }

        // --- Storage presentation: order, and names the game cannot give us ---
        // The only hardcoded display text in this file, and only where the game
        // leaves us no choice: several storages share the localised name
        // "Inventory" (see kOff_InvDef_Name), so the game's own text cannot tell
        // them apart in one flat list. Keyed on the ENGINE key, which is stable
        // across patches and languages - never on the type number, whose
        // meaning we deliberately do not assume (see offsets.h).
        //
        // `name` is deliberately null wherever the game's own name is already
        // unique and correct: Storage, Wardrobe, Bank and Kuku Pot come back
        // right, so they keep the game's text and stay localised. Only the ones
        // the game calls "Inventory" need us to name them.
        //
        // Order is this table's order. Storages not listed (the housing chests,
        // a pet, a wagon) are not an error: they keep the game's own name and
        // sort after these. Both warehouse keys are listed because only one of
        // them is ever present, so either takes the same slot.
        struct StorageStyle { const char* key; const char* name; };
        constexpr StorageStyle kStorageStyle[] = {
            { "Character",          "Inventory"   },
            { "Quest",              "Quest Items" },
            { "Kuku",               nullptr       }, // the game says "Kuku Pot"
            { "BirdFeed",           nullptr       }, // the game says "Bird Feeder"
            { "WareHouse",          nullptr       }, // the game says "Storage"
            { "CampWareHouse",      nullptr       },
            { "Housing_Dresser",    nullptr       }, // the game says "Wardrobe"
            { "Bank",               nullptr       }, // the game says "Bank"
            { "Money",              "Camp"        }, // camp currency: food, timber, contribution
            { "InvisibleInventory", "Invisible"   },
        };
        constexpr int kStorageStyleCount =
            static_cast<int>(sizeof(kStorageStyle) / sizeof(kStorageStyle[0]));

        // Display rank: unlisted storages sort after every listed one.
        int StorageRank(const char* key)
        {
            for (int i = 0; i < kStorageStyleCount; ++i)
                if (strcmp(kStorageStyle[i].key, key) == 0) return i;
            return kStorageStyleCount;
        }

        // Our name for a storage, or null to use the game's.
        const char* StorageStyleName(const char* key)
        {
            for (const auto& s : kStorageStyle)
                if (strcmp(s.key, key) == 0) return s.name;
            return nullptr;
        }

        // --- The game's own storages -----------------------------------------
        // A bucket's type is an InventoryInfo row key, so naming a storage is
        // the same pointer walk as naming an item - just a different table.

        // The localised name ("Private Storage"), or false if the table or the
        // text did not resolve. Callers fall back to the engine key.
        // PE 3840 InventoryInfo def (live 2026-11-28, and the expand setter 0x142446190
        // computes cap = def[+0x0E] + expand): key moved to the row, default +0x0E, max +0x12.
        uintptr_t InvDefSlotsOff() { return core::IsStreamedTableLayout() ? 0x0E : kOff_InvDef_DefSlots; }
        uintptr_t InvDefMaxOff()   { return core::IsStreamedTableLayout() ? 0x12 : kOff_InvDef_MaxSlots; }

        bool StorageNameForType(uint16_t type, char* out, size_t n)
        {
            if (core::IsStreamedTableLayout()) return false; // PE 3840: name field not located yet -> key
            uintptr_t def = 0;
            if (!DefForRow(g_invTableGlobal, type, &def)) return false;
            return LocString(def + kOff_InvDef_Name, out, n);
        }

        // The engine key ("WareHouse"), which every row has.
        bool StorageKeyForType(uint16_t type, char* out, size_t n)
        {
            if (core::IsStreamedTableLayout())
                return RowKeyForIndex(g_invTableGlobal, type, out, n);
            uintptr_t def = 0;
            if (!DefForRow(g_invTableGlobal, type, &def)) return false;
            return StringField(def + kOff_InvDef_Key, out, n);
        }

        // Always read DIRECTLY from the live table - never from a cache.
        // The table must NOT be mutated by the slot-size feature (see
        // ApplySlotCapToHolder / XeTrinityz-reference/src/game/inventory.cpp).
        bool StorageSlotsForType(uint16_t type, uint16_t* def_, uint16_t* max_)
        {
            uintptr_t def = 0;
            if (!DefForRow(g_invTableGlobal, type, &def)) return false;
            return Read16(def + InvDefSlotsOff(), def_) &&
                   Read16(def + InvDefMaxOff(), max_);
        }

        // --- Grouped snapshot (render thread only) --------------------------
        // Storage -> category -> item. Both outer levels are rebuilt each
        // refresh from what is actually present, so they reflect what you own
        // and never show an empty storage or tab.
        // icon[] is generous on purpose: the sprite names run long (the worst
        // shipped one is 71 chars), and a truncated name silently misses its
        // file rather than failing loudly.
        struct Item { uintptr_t slot; uint16_t typeId; int64_t qty; char name[64];
                      char key[64]; char icon[96]; uint32_t bucketIdx; uint16_t slotIdx;
                      Category cat; uint8_t tier; };
        struct Group { Category cat; char label[48]; char tab[32]; char icon[96];
                       std::vector<Item> items; };
        struct Storage { uint16_t type; char name[96]; char key[48]; int rank;
                         uint16_t defSlots; uint16_t maxSlots; bool haveSlots;
                         bool gameNamed; std::vector<Group> groups; };
        std::vector<Storage> g_storages;
        ULONGLONG g_lastRefresh = 0;

        thread_local char t_catNameBuf[128]{};

        const char* GetItemCategoryLabel(const Item& it)
        {
            // 1. First deduce the category using our comprehensive, authenticated 51-category classifier
            const char* deduced = DeduceCategoryFromItem(it.key, it.name);
            if (deduced && strcmp(deduced, "Uncategorised") != 0)
            {
                return deduced;
            }

            // 2. Fallback: Validate engine group name against official category table to prevent corrupted strings
            if (it.cat.row != 0xFFFF && it.cat.row != kNoCategory.row)
            {
                char rawGrp[128]{};
                if (GroupName(it.cat.row, rawGrp, sizeof(rawGrp)) && rawGrp[0] != 0)
                {
                    uint16_t testOrder = 0;
                    if (GetCategoryInfoByName(rawGrp, &testOrder, nullptr, 0))
                    {
                        snprintf(t_catNameBuf, sizeof(t_catNameBuf), "%s", rawGrp);
                        return t_catNameBuf;
                    }
                }
            }

            return "Uncategorised";
        }

        // Bounds-checked accessors for the two outer levels - every public
        // getter goes through these rather than repeating the index checks.
        Storage* StorageAt(int st)
        {
            return (st >= 0 && st < static_cast<int>(g_storages.size())) ? &g_storages[st] : nullptr;
        }
        Group* GroupAt(int st, int cat)
        {
            Storage* s = StorageAt(st);
            if (!s || cat < 0 || cat >= static_cast<int>(s->groups.size())) return nullptr;
            return &s->groups[cat];
        }
        Item* ItemAt(int st, int cat, int idx)
        {
            Group* g = GroupAt(st, cat);
            if (!g || idx < 0 || idx >= static_cast<int>(g->items.size())) return nullptr;
            return &g->items[idx];
        }

        // --- Holder resolution ------------------------------------------------
        // A holder is trusted only if it exposes a structurally sane bucket
        // array - that check doubles as staleness detection after a reload.
        // One bucket per storage type; the Inventory table has 24 rows.
        constexpr uint32_t kMaxHolderBuckets = 64;
        bool HolderLooksValid(uintptr_t holder)
        {
            if (holder < kMinPointer) return false;
            uintptr_t buckets = 0;
            uint32_t  bcount  = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets)) return false;
            if (!Read32(holder + kOff_InvHolder_Count, &bcount)) return false;
            if (buckets < kMinPointer || bcount == 0 || bcount > kMaxHolderBuckets) return false;
            // The engine's expansion setter walks EVERY entry of this array and
            // reads [entry+0x10] with no null check, so every entry must be a
            // live bucket with a plausible storage type. (PE 3663 live crash:
            // the mirror scan accepted a generic 3059-entry object array as a
            // holder; the setter faulted on a non-pointer entry.)
            for (uint32_t i = 0; i < bcount; ++i)
            {
                uintptr_t b = 0;
                uint16_t  t = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(i) * 8, &b) || b < kMinPointer) return false;
                if (!Read16(b + kOff_InvBucket_Type, &t)) return false;
                if (t != kInvSlot_EmptyType && t >= 0x100) return false;
            }
            return true;
        }

        // A container's CURRENT holder: [[container+0x68]+0xB8], which is
        // GetInventoryHolder's own main path replicated as guarded reads, so the
        // render thread never calls into game code. Same walk for either realm -
        // the client and server containers are the same kind of object.
        uintptr_t HolderForContainer(uintptr_t container)
        {
            if (container < kMinPointer) return 0;
            if (HolderLooksValid(container)) return container;

            uintptr_t directH = 0;
            if (ReadPtr(container + kOff_Sub_Holder, &directH) && HolderLooksValid(directH))
                return directH;

            uintptr_t sub = 0, holder = 0;
            if (ReadPtr(container + kOff_Container_Sub, &sub) && sub >= kMinPointer)
            {
                if (HolderLooksValid(sub)) return sub;
                if (ReadPtr(sub + kOff_Sub_Holder, &holder) && HolderLooksValid(holder))
                    return holder;
            }
            return 0;
        }

        // Durable path: core global -> +0x30 -> +0x50 = container, then the
        // holder. Works from load; live-confirmed to resolve the same container
        // the hook captures.
        uintptr_t ResolveClientContainer();
        uintptr_t ResolveHolderByWalk()
        {
            const uintptr_t container = ResolveClientContainer();
            return container ? HolderForContainer(container) : 0;
        }

        // The client inventory CONTAINER (one step short of the holder): core
        // global -> +0x30 -> +0x50. Used to tell the client container apart
        // from the server one in the holder-insert hook.
        uintptr_t ResolveClientContainer()
        {
            // TU 2.04 moved the old mid+0x50 link; the container IS the controlled
            // client character, which the player code already resolves and validates.
            if (core::GetGameVersion().revision >= 3400)
                return Player::Ready() ? Player::GetControlledOwner() : 0;
            if (!g_coreGlobal) return 0;
            uintptr_t g = 0, mid = 0, container = 0;
            if (!ReadPtr(g_coreGlobal, &g) || g < kMinPointer) return 0;
            if (!ReadPtr(g + kOff_Global_Mid, &mid) || mid < kMinPointer) return 0;
            if (!ReadPtr(mid + kOff_Mid_Container, &container) || container < kMinPointer) return 0;
            return container;
        }

        uintptr_t CurrentHolder(); // defined below; used by ServerHolder()
        bool ApplySlotCapToHolder(uintptr_t holder, bool enable, uint16_t value);

        // Bucket count of a holder, or 0 if it does not read back sanely. Used
        // to tell our own server mirror apart from some other container that
        // also passes through commit (a merchant's stock, a loot pile).
        uint32_t HolderBucketCount(uintptr_t holder)
        {
            if (!HolderLooksValid(holder)) return 0;
            uintptr_t buckets = 0;
            uint32_t  bcount  = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets)) return 0;
            if (!Read32(holder + kOff_InvHolder_Count, &bcount)) return 0;
            if (buckets < kMinPointer || bcount == 0 || bcount > 4096) return 0;
            return bcount;
        }

        // --- The client/server realm flag (see kTls_RealmFlag) ---------------
        // Deliberately NOT using mem::ReadPtr/Read8/Write8 here: those reject
        // every address below kMinPointer (0x10000000), and the TEB and the
        // engine's TLS block both live far below it - live-observed TEB
        // 0x246000, TLS block 0x1633060, flag 0x1633252. That range floor is a
        // game-heap sanity check and has no business being applied to thread
        // storage; assuming otherwise silently broke the same lookup once
        // already. These are guarded reads with no floor. The real safety check
        // is the flag validating as a bool - which is far stronger than any
        // address-range heuristic, and matters because we WRITE this byte.
        using NtQueryInformationThread_t = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
        NtQueryInformationThread_t oNtQueryInfoThread = nullptr;

        bool RawReadPtr(uintptr_t addr, uintptr_t* out)
        {
            if (!addr) return false;
            __try { *out = *reinterpret_cast<volatile uintptr_t*>(addr); return true; }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }
        bool RawRead8(uintptr_t addr, uint8_t* out)
        {
            if (!addr) return false;
            __try { *out = *reinterpret_cast<volatile uint8_t*>(addr); return true; }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }
        bool RawWrite8(uintptr_t addr, uint8_t val)
        {
            if (!addr) return false;
            __try { *reinterpret_cast<volatile uint8_t*>(addr) = val; return true; }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }

        // Address of the CALLING thread's realm flag, or 0 if anything about
        // the chain looks wrong. Per-thread by definition - never cache it: the
        // game-thread pump can fire on a thread that is already in the server
        // realm, and each thread has its own flag at its own address.
        // outVal (optional) reports what was actually read at the flag address
        // even when this fails: 0xFF = never read (the chain broke earlier),
        // anything else is the raw byte. Purely diagnostic - the silent add
        // failures needed a way to tell "no TLS chain" from "byte not a bool".
        bool WriteRealmFlagsImpl(uintptr_t heapFlag, uint8_t value)
        {
            const bool r3840 = core::IsStreamedTableLayout();
            if (core::GetGameVersion().revision >= 3400 &&
                !RawWrite8(r3840 ? heapFlag - kTls_RealmHeap_3840 + kTls_RealmGlobals_3840
                                 : heapFlag - kTls_RealmHeap_TU204 + kTls_RealmGlobals_TU204, value))
                return false;
            return RawWrite8(heapFlag, value);
        }

        uintptr_t RealmFlagAddr(uint8_t* outVal = nullptr)
        {
            if (outVal) *outVal = 0xFF;
            if (!oNtQueryInfoThread) return 0;
            // THREAD_BASIC_INFORMATION (48 bytes): TebBaseAddress at +0x08.
            uint8_t tbi[48] = {};
            if (oNtQueryInfoThread(GetCurrentThread(), 0 /*ThreadBasicInformation*/,
                                   tbi, sizeof(tbi), nullptr) < 0)
                return 0;
            uintptr_t teb = 0;
            memcpy(&teb, tbi + 8, sizeof(teb));
            if (!teb) return 0;
            uintptr_t tlsArray = 0, tls = 0;
            if (!RawReadPtr(teb + kOff_Teb_TlsPointer, &tlsArray) || !tlsArray) return 0;
            if (!RawReadPtr(tlsArray, &tls) || !tls) return 0;
            if (core::GetGameVersion().revision >= 3400)
            {
                const uintptr_t addr = tls + (core::IsStreamedTableLayout() ? kTls_RealmHeap_3840 : kTls_RealmHeap_TU204);
                uint8_t v = 0;
                if (!RawRead8(addr, &v) || v > 1) return 0;
                if (outVal) *outVal = v;
                return addr;
            }

            // Try TU 2.01+ offset (509 = 0x1FD) first, then TU 2.00 / legacy (498 = 0x1F2)
            constexpr uintptr_t kRealmOffsets[] = { kTls_RealmFlag_TU201, kTls_RealmFlag };
            for (uintptr_t off : kRealmOffsets)
            {
                const uintptr_t addr = tls + off;
                uint8_t v = 0;
                if (RawRead8(addr, &v) && v <= 1)
                {
                    if (outVal) *outVal = v;
                    return addr;
                }
            }

            // Diagnostic fallback if neither matched:
            const uintptr_t addr = tls + kTls_RealmFlag_TU201;
            uint8_t v = 0;
            if (RawRead8(addr, &v) && outVal) *outVal = v;
            return 0;
        }

        // Is this container a LIVE player character - i.e. the real store, and
        // not a copy of it?
        //
        // This test is load-bearing, and a bucket-count match is NOT enough.
        // Live evidence (2026-07-15): the commit hook does not only see other
        // ENTITIES' inventories - it also sees the insert planner's short-lived
        // DEEP COPIES of the player's own bucket array. Those copies mirror the
        // player ~99%, carry the same type tag, and match on bucket count, so
        // every content-based test waves them through; they are then freed, and
        // reading one later faults (that is exactly what took the in-game editor
        // down - a guarded read of a dead holder+0x18).
        //
        // The engine's own local-player test settles it. Every copy shares the
        // ORIGINAL's possessor pointer, and a possessor can only point back at
        // one character, so only the live one satisfies:
        //     *(*(c + 0xA0) + 0xD0) == c
        // Copies fail it, churned-away characters fail it (the client character
        // reallocates every few seconds - the same SelfPlayer churn god-mode
        // hit), and other entities fail it. It is self-validating: a wrong
        // offset resolves to nothing rather than to a plausible wrong object.
        bool IsLiveCharacter(uintptr_t c)
        {
            if (c < kMinPointer) return false;
            uintptr_t possessor = 0;
            if (!ReadPtr(c + kOff_Owner_Possessor, &possessor) || possessor < kMinPointer) return false;
            uintptr_t pawn = 0;
            if (!ReadPtr(possessor + kOff_Possessor_Pawn, &pawn)) return false;
            return pawn == c;
        }

        // A coherent copy of the capture list. Taken under the lock so a reader
        // can never pair one candidate's container with another's holder while
        // the game thread compacts the array.
        int SnapshotCandidates(Candidate* out)
        {
            if (!g_candLockInit) return 0;
            EnterCriticalSection(&g_candLock);
            const int n = g_candCount.load(std::memory_order_relaxed);
            for (int i = 0; i < n; ++i) out[i] = g_cand[i];
            LeaveCriticalSection(&g_candLock);
            return n;
        }

        // The SERVER-authority holder, resolved from the blind capture list.
        // Deferred to read time on purpose: only now is the client container
        // resolvable, so only now can we say which candidate is NOT it.
        //
        // Live-proven shape (2026-07-15): load-time commit yields two server
        // containers (arena+0xF0200 and +0xF0500) that getHolder() to the SAME
        // holder, plus the client container. A candidate must be a LIVE player
        // character (see IsLiveCharacter) AND mirror the client's bucket count -
        // the first rejects the planner's copies and anything stale, the second
        // rejects a merchant's container passing through commit.
        //
        // Nothing here discards captures when the client container changes,
        // which is tempting and is a trap: loading a save commits the server
        // containers BEFORE the new client container exists, so "the client
        // changed, drop what we gathered against the old one" deletes the new
        // save's server capture moments after taking it - and no further commit
        // fires without a pickup/drop, so the editor stays locked for the rest
        // of the session. That was the reload bug. Staleness is handled by
        // judging each candidate on its own merits below instead: a churned-away
        // client, a freed container and a planner copy all fail IsLiveCharacter,
        // which is what the test is for.
        // The server-realm body hangs off the same possessor as the client
        // one: possessor+0xD8 -> server pawn -> sub+0xB8 -> server holder
        // (live-verified on 3462; see kOff_Possessor_ServerPawn). This is the
        // holder the reconcile actually writes, so resolving it here removes
        // the candidate-scan guesswork entirely.
        uintptr_t ServerPawnHolder()
        {
            const uintptr_t clientC = ResolveClientContainer();
            if (clientC < kMinPointer) return 0;
            const uintptr_t possessor = [&] {
                uintptr_t p = 0;
                return ReadPtr(clientC + kOff_Owner_Possessor, &p) ? p : 0;
            }();
            if (possessor < kMinPointer) return 0;
            uintptr_t serverPawn = 0;
            if (!ReadPtr(possessor + kOff_Possessor_ServerPawn, &serverPawn) ||
                serverPawn < kMinPointer || serverPawn == clientC)
                return 0;
            // Round-trip gate: the server pawn's possessor must hand it back.
            uintptr_t back = 0;
            if (!ReadPtr(serverPawn + kOff_Owner_Possessor, &back) || back < kMinPointer)
                return 0;
            uintptr_t pawn2 = 0;
            if (!ReadPtr(back + kOff_Possessor_ServerPawn, &pawn2) || pawn2 != serverPawn)
                return 0;
            uintptr_t sub = 0;
            if (!ReadPtr(serverPawn + kOff_Container_Sub, &sub) || sub < kMinPointer)
                return 0;
            uintptr_t holder = 0;
            if (!ReadPtr(sub + kOff_Sub_Holder, &holder) || !HolderLooksValid(holder))
                return 0;
            return holder;
        }

        // --- The SAVE copy of the inventory (live-verified 3462) -------------
        // The game keeps TWO independent inventories. What we used to call the
        // "server holder" (possessor+0xD8 -> pawn -> sub+0xB8) turned out to be
        // a THIRD, near-empty holder (count=100, used=1, max=50) that the live
        // systems never read - which is exactly why an added item only appeared
        // after a save+load.
        //
        // The real second copy is a parallel bucket array carrying the SAME
        // instance ids at the same indices (proven by a memory-wide scan: one
        // mirror across 3.3 GB, its own holder, its own container).
        //
        // Resolving it needs NO scan: the commit hook already captures every
        // holder during a save load, so the copy is sitting in g_cand. The old
        // filter rejected it because it demanded IsLiveCharacter(container) -
        // the save copy's container is not a possessed pawn. The discriminator
        // that actually works is the slot signature: the twin's pack bucket has
        // the same COUNT and the same instance id in slot 0 as the client's.
        // Compare the first few rows of two slot arrays. Both -1 rows count
        // as equal (dropped rows). Used to validate a mirror candidate.
        bool LooksLikeSaveCopyRange(uintptr_t candSlots, uintptr_t clientSlots, uint16_t count)
        {
            if (candSlots < kMinPointer || clientSlots < kMinPointer || !count) return false;
            const uintptr_t stride = SlotStride();
            const int probes = count < 8 ? count : 8;
            int eq = 0;
            for (int i = 0; i < probes; ++i)
            {
                uint64_t a = 0, b = 0;
                if (!Read64(candSlots + static_cast<uintptr_t>(i) * stride, &a) ||
                    !Read64(clientSlots + static_cast<uintptr_t>(i) * stride, &b)) return false;
                if (a == b) ++eq;
                else if (a == 0xFFFFFFFFFFFFFFFF && b == 0xFFFFFFFFFFFFFFFF) ++eq;
            }
            return eq >= (probes + 1) / 2; // majority equal
        }

        bool LooksLikeSaveCopy(uintptr_t holder, uintptr_t clientPackSlot0, uint16_t wantCount)
        {
            if (holder < kMinPointer || !clientPackSlot0) return false;
            uintptr_t buckets = 0; uint32_t n = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets) || buckets < kMinPointer) return false;
            if (!Read32(holder + kOff_InvHolder_Count, &n) || !n || n > 4096) return false;
            for (uint32_t i = 0; i < n; ++i)
            {
                uintptr_t b = 0; uint16_t t = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(i) * 8, &b) || b < kMinPointer) continue;
                if (!Read16(b + kOff_InvBucket_Type, &t) || t != 1) continue;
                uint16_t cnt = 0;
                if (!Read16(b + kOff_InvBucket_Count, &cnt) || cnt != wantCount) return false;
                uintptr_t slots = 0;
                if (!ReadPtr(b + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) return false;
                if (slots == clientPackSlot0) return false; // that IS the client array
                uint64_t a = 0, bb = 0;
                if (!Read64(slots, &a) || !Read64(clientPackSlot0, &bb) || a != bb || !a) return false;
                // second slot must line up as well - kills coincidental matches
                uint64_t a2 = 0, b2 = 0;
                if (wantCount > 1 && (!Read64(slots + SlotStride(), &a2) ||
                                      !Read64(clientPackSlot0 + SlotStride(), &b2) || a2 != b2))
                    return false;
                return true;
            }
            return false;
        }

        // --- Background mirror scan (offset-free) ----------------------------
        // The save copy cannot be found from any hardcoded offset: it is a
        // parallel allocation carrying the SAME instance ids at the same slot
        // indices. A memory-wide scan finds exactly one such array (proven at
        // 3462, one mirror in 3.3 GB). Doing that on the game thread would
        // stall for seconds, so it runs on a worker and only publishes.
        constexpr int kMaxPackCopies = 8;
        int ResolveAllPackCopies(uintptr_t clientPackSlots, uint16_t clientCount,
                                 uintptr_t* outSlots);

        std::atomic<uintptr_t> g_mirrorHolder{ 0 };
        // PE 3576 (live-verified 2026-11-08): the mirror pack is the copy the
        // crafting UI counts materials from (a row copied into it by hand made
        // a greyed-out recipe craftable without a reload). It has no owning
        // holder, but ScanForMirror finds the BUCKET that points at it; the
        // bucket's slots pointer is re-read on every use, so it stays right
        // while the bucket lives. Re-found by a scan when it goes stale.
        std::atomic<uintptr_t> g_mirrorBucket{ 0 };
        std::atomic<uintptr_t> g_mirrorScanGeneration{ 0 };
        std::atomic<bool>      g_mirrorScanBusy{ false };
        // Copy cache: the multi-copy scan takes seconds and MUST NOT run on
        // the game thread (frame drop on every add). Resolved once in the
        // background, reused until invalidated (save load, holder change).
        static std::atomic<uintptr_t> g_packCopies[kMaxPackCopies] = {};
        static std::atomic<int>       g_packCopyCount{ 0 };
        static std::atomic<uint64_t>  g_packCopiesGen{ 0 };   // bump = re-scan wanted
        static std::atomic<bool>      g_packCopiesBusy{ false };

        void InvalidatePackCopies()
        {
            g_packCopiesGen.fetch_add(1, std::memory_order_release);
            g_packCopyCount.store(0, std::memory_order_release);
        }

        // Worker: re-resolve all copies into the cache (background thread).
        void ResolvePackCopiesWorker(uintptr_t clientPackSlots, uint16_t clientCount, uint64_t gen)
        {
            if (g_packCopiesBusy.exchange(true, std::memory_order_acq_rel)) return;
            uintptr_t found[kMaxPackCopies] = {};
            const int n = ResolveAllPackCopies(clientPackSlots, clientCount, found);
            if (n > 0 && g_packCopiesGen.load(std::memory_order_acquire) == gen)
            {
                for (int i = 0; i < n; ++i)
                    g_packCopies[i].store(found[i], std::memory_order_release);
                g_packCopyCount.store(n, std::memory_order_release);
            }
            g_packCopiesBusy.store(false, std::memory_order_release);
        }

        // Fast path: cached copies that still validate (2 reads each).
        // If the cache is empty/stale, kick a background re-scan and return
        // just the client (caller still writes the client row synchronously).


        void ScanForMirror(uintptr_t clientSlots, uint16_t wantCount)
        {
            if (!clientSlots || wantCount < 2) return;
            if (g_mirrorScanBusy.exchange(true, std::memory_order_acq_rel)) return;
            g_mirrorScanBusy.store(false, std::memory_order_release); // release immediately:
            // ScanForMirror runs on its own detached worker and never re-enters,
            // so the flag only guards against a double spawn.

            const uintptr_t stride = SlotStride();
            // Five anchors spread across the pack: one match can be a
            // coincidence, five at the same 0xC8 pitch cannot.
            struct Anchor { uint16_t idx; uint64_t id; };
            Anchor anchors[5]{};
            int nAnchors = 0;
            for (uint16_t i = 0; i < wantCount && nAnchors < 5; i += 10)
            {
                uint64_t v = 0;
                if (!Read64(clientSlots + static_cast<uintptr_t>(i) * stride, &v)) break;
                if (v > 0 && v < 0x1000000)
                {
                    anchors[nAnchors].idx = i;
                    anchors[nAnchors].id = v;
                    ++nAnchors;
                }
            }
            if (nAnchors < 2) return;
            const uint64_t id0 = anchors[0].id;
            const uint16_t idx0 = anchors[0].idx;

            // Bulk reads only: a per-qword guarded Read64 over gigabytes is
            // hundreds of millions of SEH frames and would take minutes.
            // No std::vector: __try cannot coexist with object unwinding in
            // this function. A raw block keeps SEH legal.
            static thread_local uint8_t* t_buf = nullptr;
            static thread_local size_t   t_cap = 0;

            uintptr_t foundArray = 0;
            MEMORY_BASIC_INFORMATION mbi{};
            uintptr_t a = 0x10000000000ULL;
            uint64_t scanned = 0;
            const uint64_t budget = 0x180000000ULL; // 6 GB cap
            while (a < 0x7FF000000000ULL && scanned < budget && !foundArray && !bg::Stopping())
            {
                if (!VirtualQueryEx(GetCurrentProcess(), reinterpret_cast<LPCVOID>(a), &mbi, sizeof(mbi)))
                {
                    a += 0x1000000ULL;
                    continue;
                }
                const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
                const size_t size = mbi.RegionSize;
                const bool containsClient =
                    clientSlots >= base && clientSlots < base + size;
                if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE &&
                    mbi.Protect == PAGE_READWRITE && size >= stride * 2 &&
                    size <= 0x10000000 && !containsClient)
                {
                    if (size > t_cap) { free(t_buf); t_buf = static_cast<uint8_t*>(malloc(size)); t_cap = t_buf ? size : 0; }
                    if (!t_buf) return;
                    if (!mem::ReadBytes(base, t_buf, size)) { a = base + size; continue; }
                    const uint8_t* p = t_buf;
                    const size_t n = size;
                    for (size_t off = 0; off + stride + 8 <= n; off += 8)
                    {
                        uint64_t v = 0;
                        memcpy(&v, p + off, 8);
                        if (v != id0) continue;
                        // all anchors must sit at the same 0xC8 pitch
                        bool all = true;
                        for (int k = 1; k < nAnchors; ++k)
                        {
                            const size_t o2 = off + static_cast<size_t>(anchors[k].idx - idx0) * stride;
                            uint64_t vk = 0;
                            if (o2 + 8 > n) { all = false; break; }
                            memcpy(&vk, p + o2, 8);
                            if (vk != anchors[k].id) { all = false; break; }
                        }
                        if (all) { foundArray = base + off; break; }
                    }
                    scanned += size;
                }
                a = base + size;
                if (!size) a += 0x1000000ULL;
            }
            if (!foundArray)
            {
                LOG_INFO("inventory: mirror scan done, no twin found (scanned %llu MB).",
                         static_cast<unsigned long long>(scanned / (1024ull * 1024ull)));
                return;
            }

            // The bucket that points at the mirror array, then the holder whose
            // bucket array contains that bucket.
            uintptr_t bucket = 0;
            {
                uintptr_t a2 = 0x10000000000ULL; uint64_t s2 = 0;
                while (a2 < 0x7FF000000000ULL && s2 < budget && !bucket)
                {
                    if (!VirtualQueryEx(GetCurrentProcess(), reinterpret_cast<LPCVOID>(a2), &mbi, sizeof(mbi)))
                    { a2 += 0x1000000ULL; continue; }
                    const uintptr_t b2 = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
                    const size_t sz2 = mbi.RegionSize;
                    if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE &&
                        mbi.Protect == PAGE_READWRITE && sz2 >= 0x1000 && sz2 <= 0x10000000)
                    {
                        if (sz2 > t_cap) { free(t_buf); t_buf = static_cast<uint8_t*>(malloc(sz2)); t_cap = t_buf ? sz2 : 0; }
                        if (!t_buf) return;
                        if (!mem::ReadBytes(b2, t_buf, sz2)) { a2 = b2 + sz2; continue; }
                        const uint8_t* p = t_buf;
                        for (size_t off = 0; off + 8 <= sz2; off += 8)
                        {
                            uint64_t v = 0;
                            memcpy(&v, p + off, 8);
                            if (v != foundArray) continue;
                            const uintptr_t cand = b2 + off; // bucket+0x00
                            uint16_t bt = 0;
                            if (!Read16(cand + kOff_InvBucket_Type, &bt)) continue;
                            if (bt == 1) { bucket = cand; break; }
                        }
                        s2 += sz2;
                    }
                    a2 = b2 + sz2;
                    if (!sz2) a2 += 0x1000000ULL;
                }
            }

            if (bucket)
                g_mirrorBucket.store(bucket, std::memory_order_release);

            // The holder does NOT point at the bucket directly: holder+0x18 is a
            // separate array of bucket pointers. Pass 1 finds the array slots
            // holding the bucket; pass 2 finds the holder whose +0x18 is that
            // array's start (slot - idx*8) and whose count covers idx.
            // (PE 3663: the one-level search never matched - the visible pack's
            // holder, a different class from CurrentHolder's, stayed unknown.)
            uintptr_t holder = 0;
            constexpr int kMaxElemHits = 4;
            uintptr_t elemHits[kMaxElemHits] = {};
            int nElem = 0;
            auto scanPass = [&](auto&& onQword)
            {
                uintptr_t a3 = 0x10000000000ULL; uint64_t s3 = 0;
                bool stop = false;
                while (a3 < 0x7FF000000000ULL && s3 < budget && !stop)
                {
                    if (!VirtualQueryEx(GetCurrentProcess(), reinterpret_cast<LPCVOID>(a3), &mbi, sizeof(mbi)))
                    { a3 += 0x1000000ULL; continue; }
                    const uintptr_t b3 = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
                    const size_t sz3 = mbi.RegionSize;
                    if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE &&
                        mbi.Protect == PAGE_READWRITE && sz3 >= 0x1000 && sz3 <= 0x10000000)
                    {
                        if (sz3 > t_cap) { free(t_buf); t_buf = static_cast<uint8_t*>(malloc(sz3)); t_cap = t_buf ? sz3 : 0; }
                        if (!t_buf) return;
                        if (mem::ReadBytes(b3, t_buf, sz3))
                        {
                            for (size_t off = 0; off + 8 <= sz3 && !stop; off += 8)
                            {
                                uint64_t v = 0;
                                memcpy(&v, t_buf + off, 8);
                                stop = onQword(b3 + off, v);
                            }
                            s3 += sz3;
                        }
                    }
                    a3 = b3 + sz3;
                    if (!sz3) a3 += 0x1000000ULL;
                }
            };
            if (bucket)
            {
                scanPass([&](uintptr_t at, uint64_t v) {
                    if (v == bucket && at >= 0x10000000000ULL && nElem < kMaxElemHits) elemHits[nElem++] = at;
                    return nElem >= kMaxElemHits;
                });
                if (nElem)
                    scanPass([&](uintptr_t at, uint64_t v) {
                        for (int e = 0; e < nElem; ++e)
                        {
                            if (v > elemHits[e] || elemHits[e] - v > 32 * 8 || (elemHits[e] - v) % 8) continue;
                            const uint32_t idx = static_cast<uint32_t>((elemHits[e] - v) / 8);
                            const uintptr_t cand = at - kOff_InvHolder_Buckets;
                            if (cand < 0x10000000000ULL) continue;
                            uint32_t bc = 0;
                            uintptr_t slotBucket = 0;
                            if (!Read32(cand + kOff_InvHolder_Count, &bc) || !bc || bc > kMaxHolderBuckets || idx >= bc) continue;
                            if (!ReadPtr(v + static_cast<uintptr_t>(idx) * 8, &slotBucket) || slotBucket != bucket) continue;
                            if (!HolderLooksValid(cand)) continue; // full bucket-array check, keep scanning
                            holder = cand;
                            return true;
                        }
                        return false;
                    });
            }
            if (holder)
            {
                g_mirrorHolder.store(holder, std::memory_order_release);
                LOG_OK("inventory: SAVE copy resolved by memory scan @ 0x%p (array 0x%p) - "
                       "added items land where live play reads them.",
                       reinterpret_cast<void*>(holder), reinterpret_cast<void*>(foundArray));
            }
            else
                LOG_INFO("inventory: mirror array found at 0x%p but no owning holder "
                         "(bucket=%p).", reinterpret_cast<void*>(foundArray),
                         reinterpret_cast<void*>(bucket));
        }

        uintptr_t ServerHolder()
        {
            // The REAL save copy wins over every heuristic: writes there are
            // what make an added item visible in live play, not just after a
            // load. It is found among the holders the commit hook captured
            // during the save load (no scan, no hook of our own).
            // The cache is pinned to ONE world load. After a reload the old
            // holder is freed and its pages get reused, so writing through it
            // faults inside the engine's own setter (live-caught: first load
            // fine, second load crashed). Every use re-validates against the
            // live client signature instead of trusting the pointer.
            static uintptr_t s_saveCopy = 0;
            static uintptr_t s_saveCopyContainer = 0;
            static uintptr_t s_saveCopyClientSlots = 0;
            uintptr_t clientContainerNow = ResolveClientContainer();
            if (s_saveCopy && (!HolderLooksValid(s_saveCopy) ||
                               s_saveCopyContainer != clientContainerNow))
            {
                s_saveCopy = 0;
                s_saveCopyContainer = 0;
                s_saveCopyClientSlots = 0;
            }
            if (!s_saveCopy && clientContainerNow)
            {
                const uintptr_t ch = CurrentHolder();
                uintptr_t clientBuckets = 0, pack = 0;
                uint32_t bn = 0;
                if (ch >= kMinPointer &&
                    ReadPtr(ch + kOff_InvHolder_Buckets, &clientBuckets) && clientBuckets >= kMinPointer &&
                    Read32(ch + kOff_InvHolder_Count, &bn) && bn && bn < 4096)
                {
                    for (uint32_t i = 0; i < bn; ++i)
                    {
                        uintptr_t b = 0; uint16_t t = 0;
                        if (!ReadPtr(clientBuckets + static_cast<uintptr_t>(i) * 8, &b) || b < kMinPointer) continue;
                        if (Read16(b + kOff_InvBucket_Type, &t) && t == 1) { pack = b; break; }
                    }
                }
                if (pack)
                {
                    uintptr_t clientSlots = 0; uint16_t wantCount = 0;
                    if (ReadPtr(pack + kOff_InvBucket_Slots, &clientSlots) && clientSlots >= kMinPointer &&
                        Read16(pack + kOff_InvBucket_Count, &wantCount) && wantCount)
                    {
                        Candidate snap[kMaxCandidates] = {};
                        const int n = SnapshotCandidates(snap);
                        for (int i = 0; i < n; ++i)
                        {
                            const uintptr_t h = snap[i].holder ? snap[i].holder
                                                               : HolderForContainer(snap[i].container);
                            if (!h || h == ch) continue;
                            if (LooksLikeSaveCopy(h, clientSlots, wantCount))
                            {
                                s_saveCopy = h;
                                s_saveCopyContainer = clientContainerNow;
                                s_saveCopyClientSlots = clientSlots;
                                LOG_OK("inventory: SAVE copy of the inventory found @ 0x%p - "
                                       "added items now land where live play reads them.",
                                       reinterpret_cast<void*>(h));
                                break;
                            }
                        }
                    }
                }
            }
            if (s_saveCopy && HolderLooksValid(s_saveCopy))
            {
                // Cheap liveness check: the mirrored slot array must still be
                // the one behind the current client pack, and its first id must
                // still match. A reload breaks both.
                uintptr_t stillPackSlots = 0; uint16_t stillCount = 0;
                const uintptr_t chNow = CurrentHolder();
                bool stillValid = false;
                if (chNow >= kMinPointer && s_saveCopyClientSlots)
                {
                    uintptr_t cb = 0; uint32_t cn = 0;
                    if (ReadPtr(chNow + kOff_InvHolder_Buckets, &cb) && cb >= kMinPointer &&
                        Read32(chNow + kOff_InvHolder_Count, &cn) && cn && cn < 4096)
                    {
                        for (uint32_t i = 0; i < cn; ++i)
                        {
                            uintptr_t b = 0; uint16_t t = 0;
                            if (!ReadPtr(cb + static_cast<uintptr_t>(i) * 8, &b) || b < kMinPointer) continue;
                            if (Read16(b + kOff_InvBucket_Type, &t) && t == 1)
                            {
                                uintptr_t sl = 0;
                                if (ReadPtr(b + kOff_InvBucket_Slots, &sl) && sl == s_saveCopyClientSlots &&
                                    Read16(b + kOff_InvBucket_Count, &stillCount))
                                    stillValid = true;
                                break;
                            }
                        }
                    }
                }
                if (stillValid)
                {
                    g_serverHolder.store(s_saveCopy, std::memory_order_release);
                    return s_saveCopy;
                }
                LOG_INFO("inventory: SAVE copy cache dropped (world reloaded) - will re-resolve.");
                s_saveCopy = 0;
                s_saveCopyContainer = 0;
                s_saveCopyClientSlots = 0;
            }
            // The scan result, once a worker has it.
            if (const uintptr_t scannedHolder = g_mirrorHolder.load(std::memory_order_acquire))
            {
                if (HolderLooksValid(scannedHolder))
                {
                    g_serverHolder.store(scannedHolder, std::memory_order_release);
                    return scannedHolder;
                }
                g_mirrorHolder.store(0, std::memory_order_release);
            }
            // Kick one background scan per world load when the cheap paths miss.
            {
                static uintptr_t s_scanForSlots = 0;
                const uintptr_t ch2 = CurrentHolder();
                uintptr_t cb2 = 0, pk2 = 0, slots2 = 0;
                uint32_t bn2 = 0; uint16_t cnt2 = 0;
                if (ch2 >= kMinPointer && ReadPtr(ch2 + kOff_InvHolder_Buckets, &cb2) && cb2 >= kMinPointer &&
                    Read32(ch2 + kOff_InvHolder_Count, &bn2) && bn2 && bn2 < 4096)
                {
                    for (uint32_t i = 0; i < bn2; ++i)
                    {
                        uintptr_t b = 0; uint16_t t = 0;
                        if (!ReadPtr(cb2 + static_cast<uintptr_t>(i) * 8, &b) || b < kMinPointer) continue;
                        if (Read16(b + kOff_InvBucket_Type, &t) && t == 1) { pk2 = b; break; }
                    }
                }
                if (pk2 && ReadPtr(pk2 + kOff_InvBucket_Slots, &slots2) && slots2 >= kMinPointer &&
                    Read16(pk2 + kOff_InvBucket_Count, &cnt2) && slots2 != s_scanForSlots)
                {
                    s_scanForSlots = slots2;

                    bg::Spawn([slots2, cnt2] { ScanForMirror(slots2, cnt2); });
                }
            }
            // Realm-pawn path next: exact, self-validating, realm-independent.
            if (const uintptr_t direct = ServerPawnHolder();
                direct && direct != CurrentHolder() && HolderLooksValid(direct))
            {
                const uintptr_t cc = ResolveClientContainer();
                g_serverHolder.store(direct, std::memory_order_release);
                if (cc >= kMinPointer)
                {
                    uintptr_t possessor = 0;
                    if (ReadPtr(cc + kOff_Owner_Possessor, &possessor) && possessor >= kMinPointer)
                    {
                        uintptr_t sp = 0;
                        if (ReadPtr(possessor + kOff_Possessor_ServerPawn, &sp) && sp >= kMinPointer)
                            g_serverContainer.store(sp, std::memory_order_release);
                    }
                }
                return direct;
            }
            const uintptr_t clientC = ResolveClientContainer();
            const uintptr_t clientH = CurrentHolder();
            if (!clientC || !clientH) return 0;
            const uint32_t want = HolderBucketCount(clientH);
            if (!want) return 0;

            const ULONGLONG now     = GetTickCount64();
            const uintptr_t cached  = g_serverHolder.load(std::memory_order_acquire);
            const uintptr_t cachedC = g_serverContainer.load(std::memory_order_acquire);
            // 1. Fast path: if cached holder is valid and mirrors client buckets
            if (cached && cached != clientH && cachedC != clientC && IsLiveCharacter(cachedC) &&
                HolderForContainer(cachedC) == cached && HolderBucketCount(cached) == want)
            {
                g_serverTick.store(now, std::memory_order_relaxed);
                return cached;
            }

            // 2. Scan candidate list captured from engine commits
            static SRWLOCK scanLock = SRWLOCK_INIT;
            if (!TryAcquireSRWLockExclusive(&scanLock)) return 0;
            struct UnlockScan { SRWLOCK* lock; ~UnlockScan() { ReleaseSRWLockExclusive(lock); } } unlock{&scanLock};
            static ULONGLONG nextScan = 0;
            static uintptr_t scanClient = 0, scanData = 0;
            static uint32_t scanIndex = 0;
            if (scanClient != clientC) { scanClient = clientC; scanData = 0; scanIndex = 0; }
            if (now < nextScan) return 0;
            nextScan = now + 100;
            Candidate snap[kMaxCandidates] = {};
            const int n = SnapshotCandidates(snap);
            for (int i = 0; i < n; ++i)
            {
                const uintptr_t c = snap[i].container;
                if (!c || c == clientC || !IsLiveCharacter(c)) continue;

                uintptr_t h = HolderForContainer(c);
                if (!h || h == clientH) continue;
                if (!HolderLooksValid(h)) continue;
                if (HolderBucketCount(h) != want) continue;
                g_serverHolder.store(h, std::memory_order_release);
                g_serverContainer.store(c, std::memory_order_release);
                g_serverTick.store(now, std::memory_order_relaxed);
                return h;
            }

            // Proactive search uses the same liveness checks as captures.
            for (int p = 0; p < 3; ++p)
            {
                const uintptr_t own = Player::GetOwner(p);
                if (own && own != clientC && IsLiveCharacter(own))
                {
                    uintptr_t h = HolderForContainer(own);
                    if (h && h != clientH && HolderBucketCount(h) == want)
                    {
                        g_serverHolder.store(h, std::memory_order_release);
                        g_serverContainer.store(own, std::memory_order_release);
                        g_serverTick.store(now, std::memory_order_relaxed);
                        return h;
                    }
                }
                const uintptr_t act = Player::GetActor(p);
                if (act && act != clientC && IsLiveCharacter(act))
                {
                    uintptr_t h = HolderForContainer(act);
                    if (h && h != clientH && HolderBucketCount(h) == want)
                    {
                        g_serverHolder.store(h, std::memory_order_release);
                        g_serverContainer.store(act, std::memory_order_release);
                        g_serverTick.store(now, std::memory_order_relaxed);
                        return h;
                    }
                }
            }

            const uintptr_t charMgrGlobal = Player::GetCharMgrGlobal();
            if (charMgrGlobal >= kMinPointer)
            {
                uintptr_t ptrMgr = 0, mgr = 0, data = 0;
                if (ReadPtr(charMgrGlobal, &ptrMgr) && ptrMgr >= kMinPointer &&
                    ReadPtr(ptrMgr, &mgr) && mgr >= kMinPointer)
                {
                    uint32_t cCount = 0;
                    if (ReadPtr(mgr + kOff_CharMgr_ListData, &data) && data >= kMinPointer &&
                        Read32(mgr + kOff_CharMgr_ListCount, &cCount) && cCount > 0 && cCount <= kCharList_MaxCount)
                    {
                        if (scanData != data) { scanData = data; scanIndex = 0; }
                        for (uint32_t inspected = 0; inspected < cCount && inspected < 64; ++inspected)
                        {
                            if (scanIndex >= cCount) scanIndex = 0;
                            const uint32_t i = scanIndex++;
                            uintptr_t candOwner = 0;
                            if (ReadPtr(data + static_cast<uintptr_t>(i) * 8, &candOwner) &&
                                candOwner >= kMinPointer && candOwner != clientC && IsLiveCharacter(candOwner))
                            {
                                uint64_t td = 0;
                                uint8_t tag = 0;
                                if (Read64(candOwner + kOff_Owner_TypeDesc, &td) && td >= kMinPointer &&
                                    Read8(static_cast<uintptr_t>(td) + 1, &tag))
                                {
                                    if (((tag - 1) & 0xF7) == 0 || tag == 4 || tag == 59 || tag == 0x3B)
                                    {
                                        uintptr_t h = HolderForContainer(candOwner);
                                        if (h && h != clientH && HolderBucketCount(h) == want)
                                        {
                                            g_serverHolder.store(h, std::memory_order_release);
                                            g_serverContainer.store(candOwner, std::memory_order_release);
                                            g_serverTick.store(now, std::memory_order_relaxed);
                                            return h;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // Nothing usable yet
            g_serverHolder.store(0, std::memory_order_release);
            g_serverContainer.store(0, std::memory_order_release);
            return 0;
        }

        // The one place holder state is read: the durable walk is the source of
        // truth, and the hook-published holder is only a fallback for when the
        // core global could not be resolved at Install.
        //
        // The walk leads, rather than the cached hook value, because the cache
        // cannot be checked for staleness: loading a save frees the old holder,
        // and freed memory goes on reading back as a structurally sane bucket
        // array, so HolderLooksValid waves the corpse through and the editor
        // spends the session pointed at the previous save's inventory. The walk
        // starts from a global the engine itself repoints on load, so it cannot
        // be stale. It is five guarded reads - cheaper than the mistake.
        uintptr_t CurrentHolder()
        {
            const uintptr_t walked = ResolveHolderByWalk();
            if (walked)
            {
                g_holder.store(walked, std::memory_order_release);
                return walked;
            }
            // Readability is not current-world provenance after a reload.
            // A missing native chain must not revive the old captured holder.
            return 0;
        }

        // TU 2.00 diagnostics: dump the live holder's bucket table (count, each
        static void LogHolderBuckets(uintptr_t holder)
        {
            // Silenced to prevent periodic bucket dump log spam
            (void)holder;
        }

        // --- The hook: capture container + holder on the game thread --------
        int64_t __fastcall hkGetItemQty(void* container, uint16_t typeId, void* keyPtr)
        {
            if (!oGetItemQty) return 0;
            if (container && oGetHolder)
            {
                const ULONGLONG now = GetTickCount64();
                if (g_holder.load(std::memory_order_relaxed) < kMinPointer ||
                    now - g_holderTick.load(std::memory_order_relaxed) > 1000)
                {
                    g_holderTick.store(now, std::memory_order_relaxed);
                    void* h = nullptr;
                    __try { h = oGetHolder(container); }
                    __except (EXCEPTION_EXECUTE_HANDLER) { h = nullptr; }
                    if (reinterpret_cast<uintptr_t>(h) >= kMinPointer)
                    {
                        g_holder.store(reinterpret_cast<uintptr_t>(h), std::memory_order_release);
                    }
                }
            }

            int64_t realQty = 0;
            __try
            {
                realQty = oGetItemQty(container, typeId, keyPtr);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                realQty = 0;
            }

            // NPC Gift requirement check (TU 2.01 IDB sub_14213C290 caller @ 0x14213C4A0, RVA 0x213C4A0):
            // Divides returned quantity by required recipe cost via `idiv [r14]`.
            // If the player owns at least 1 of the item, guarantee idiv >= 1 by returning >= 999.
            const void* retAddr = _ReturnAddress();
            static const uintptr_t s_moduleBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
            const uintptr_t rva = reinterpret_cast<uintptr_t>(retAddr) - s_moduleBase;
            if (rva >= 0x213C490 && rva <= 0x213C4D0)
            {
                if (realQty > 0)
                {
                    return (realQty > 999) ? realQty : 999;
                }

                // If container passed was server-holder or unindexed, check client bag directly
                const uintptr_t clientH = g_holder.load(std::memory_order_relaxed);
                if (clientH >= kMinPointer)
                {
                    uintptr_t buckets = 0;
                    uint32_t bcount = 0;
                    if (ReadPtr(clientH + kOff_InvHolder_Buckets, &buckets) && Read32(clientH + kOff_InvHolder_Count, &bcount) && buckets >= kMinPointer)
                    {
                        for (uint32_t b = 0; b < bcount && b < 16; ++b)
                        {
                            uintptr_t bucket = 0;
                            if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket) || bucket < kMinPointer) continue;
                            uintptr_t slots = 0;
                            uint16_t scount = 0;
                            if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || !Read16(bucket + kOff_InvBucket_Count, &scount) || slots < kMinPointer) continue;
                            for (uint16_t s = 0; s < scount && s < 1024; ++s)
                            {
                                const uintptr_t slotAddr = slots + static_cast<uintptr_t>(s) * core::GetSlotStride();
                                uint16_t tid = 0;
                                int64_t qty = 0;
                                if (Read16(slotAddr + kOff_InvSlot_TypeId, &tid) && tid == typeId)
                                {
                                    if (Read64(slotAddr + kOff_InvSlot_Quantity, &qty) && qty > 0)
                                        return (qty > 999) ? qty : 999;
                                }
                            }
                        }
                    }
                }
            }

            static uint16_t s_moneyTid = 0;
            if (!s_moneyTid)
            {
                s_moneyTid = Inventory::FindTypeIdByKey("Money_Copper");
            }
            if (s_moneyTid && typeId == s_moneyTid && g_walletSpoofValue != -1)
            {
                if (g_walletSpoofValue > realQty)
                    return g_walletSpoofValue;
            }

            if (g_campSpoofAddedValue > 0)
            {
                static uint16_t s_tCampMoney = 0, s_tCampFood = 0, s_tCampWeapon = 0, s_tCampTimber = 0, s_tCampStone = 0;
                static bool s_campInit = false;
                if (!s_campInit)
                {
                    s_tCampMoney = Inventory::FindTypeIdByKey("Money_Camp_Money");
                    s_tCampFood = Inventory::FindTypeIdByKey("Money_Camp_Food");
                    s_tCampWeapon = Inventory::FindTypeIdByKey("Money_Camp_Weapon");
                    s_tCampTimber = Inventory::FindTypeIdByKey("Money_Camp_Timber");
                    s_tCampStone = Inventory::FindTypeIdByKey("Money_Camp_Stone");
                    s_campInit = true;
                }

                if ((s_tCampMoney && typeId == s_tCampMoney) ||
                    (s_tCampFood && typeId == s_tCampFood) ||
                    (s_tCampWeapon && typeId == s_tCampWeapon) ||
                    (s_tCampTimber && typeId == s_tCampTimber) ||
                    (s_tCampStone && typeId == s_tCampStone))
                {
                    return realQty + g_campSpoofAddedValue;
                }
            }

            return realQty;
        }

        // --- Blind container capture (game thread) --------------------------

        // Drop candidates whose container is provably dead, compacting what is
        // left. Every load frees the containers of the one before it, so without
        // this the list fills with corpses after a few reloads and the capture
        // that would have unlocked the editor has nowhere to go. Call with
        // g_candLock held; touches nothing but guarded reads.
        void PruneDeadCandidates()
        {
            const ULONGLONG now = GetTickCount64();
            const int cnt = g_candCount.load(std::memory_order_relaxed);
            int keep = 0;
            for (int i = 0; i < cnt; ++i)
            {
                if (now - g_cand[i].tick > kCandGraceMs &&
                    (!HolderLooksValid(g_cand[i].holder) ||
                     HolderForContainer(g_cand[i].container) != g_cand[i].holder))
                    continue;
                g_cand[keep++] = g_cand[i];
            }
            for (int i = keep; i < cnt; ++i) g_cand[i] = Candidate{};
            g_candCount.store(keep, std::memory_order_release);
        }

        void NoteContainer(void* container)
        {
            const uintptr_t c = reinterpret_cast<uintptr_t>(container);
            if (c < kMinPointer || !oGetHolder || !g_candLockInit) return;

            // Resolving a container mid-construction can fault - never let that
            // take the process down (this runs during load, by definition).
            void* h = nullptr;
            __try { h = oGetHolder(container); }
            __except (EXCEPTION_EXECUTE_HANDLER) { h = nullptr; }
            if (reinterpret_cast<uintptr_t>(h) < kMinPointer) return;

            const ULONGLONG now = GetTickCount64();
            EnterCriticalSection(&g_candLock);
            int cnt = g_candCount.load(std::memory_order_relaxed);
            int at  = -1;
            for (int i = 0; i < cnt; ++i)
                if (g_cand[i].container == c) { at = i; break; }
            if (at < 0 && cnt >= kMaxCandidates)
            {
                PruneDeadCandidates(); // corpses from earlier loads; indices shift
                cnt = g_candCount.load(std::memory_order_relaxed);
            }
            if (at < 0 && cnt < kMaxCandidates) at = cnt;
            if (at < 0 && cnt == kMaxCandidates)
            {
                // Readable old heap objects must not block captures from a new load.
                at = 0;
                for (int i = 1; i < cnt; ++i)
                    if (g_cand[i].tick < g_cand[at].tick) at = i;
            }
            if (at >= 0)
            {
                g_cand[at].container = c;
                g_cand[at].holder    = reinterpret_cast<uintptr_t>(h);
                g_cand[at].tick      = now;
                if (at >= cnt) g_candCount.store(at + 1, std::memory_order_release); // publish last
            }
            LeaveCriticalSection(&g_candLock);
        }

        void NoteHolder(void* holder)
        {
            const uintptr_t h = reinterpret_cast<uintptr_t>(holder);
            if (h < kMinPointer || !g_candLockInit) return;
            if (!HolderLooksValid(h)) return;

            uintptr_t c = 0;
            ReadPtr(h + kOff_InvHolder_Container, &c);

            const ULONGLONG now = GetTickCount64();
            EnterCriticalSection(&g_candLock);
            int cnt = g_candCount.load(std::memory_order_relaxed);
            int at  = -1;
            for (int i = 0; i < cnt; ++i)
            {
                if (g_cand[i].holder == h || (c >= kMinPointer && g_cand[i].container == c))
                {
                    at = i;
                    break;
                }
            }
            if (at < 0 && cnt >= kMaxCandidates)
            {
                PruneDeadCandidates(); // corpses from earlier loads; indices shift
                cnt = g_candCount.load(std::memory_order_relaxed);
            }
            if (at < 0 && cnt < kMaxCandidates) at = cnt;
            if (at < 0 && cnt == kMaxCandidates)
            {
                at = 0;
                for (int i = 1; i < cnt; ++i)
                    if (g_cand[i].tick < g_cand[at].tick) at = i;
            }
            if (at >= 0)
            {
                g_cand[at].container = c;
                g_cand[at].holder    = h;
                g_cand[at].tick      = now;
                if (at >= cnt) g_candCount.store(at + 1, std::memory_order_release); // publish last
            }
            LeaveCriticalSection(&g_candLock);
        }

        // --- The commit hook: where the server container shows up at load ---
        void* __fastcall hkCommit(void* holder, void* err, void* a3, void* items,
                                  void* out, void* a6, void* a7, void* a8, void* a9,
                                  void* a10, void* a11, void* a12)
        {
            if (!oCommit) return nullptr;
            g_commitActive.fetch_add(1, std::memory_order_acq_rel);
            __try
            {
                __try { NoteHolder(holder); } __except (EXCEPTION_EXECUTE_HANDLER) {}
                void* ret = oCommit(holder, err, a3, items, out, a6, a7, a8, a9, a10, a11, a12);
                __try { NoteHolder(holder); } __except (EXCEPTION_EXECUTE_HANDLER) {}
                return ret;
            }
            __finally { g_inventoryMutation.fetch_add(1, std::memory_order_release); g_commitActive.fetch_sub(1, std::memory_order_release); }
        }

        // TU 2.04 capture path: the per-placement commit also receives the holder, in
        // both realms. The old transaction commit no longer carries a container.
        void* g_commitPlacementTarget = nullptr;
        static std::atomic<int> g_dispatchDumps{ 0 };
        static std::atomic<int> g_placementDumps{ 0 };

        void* __fastcall hkCommitPlacement4(void* holder, int* err, void* placement, uint16_t slotIdx)
        {
            g_commitActive.fetch_add(1, std::memory_order_acq_rel);
            __try
            {
                __try { NoteHolder(holder); } __except (EXCEPTION_EXECUTE_HANDLER) {}
                // Placement capture: the dispatcher's output for ONE call. On a
                // game-side add (buy/loot) this names the slot layout our add
                // must reproduce. Max 8 dumps.
                {
                    const int n = g_placementDumps.fetch_add(1, std::memory_order_relaxed);
                    if (n < 8 && placement)
                    {
                        uint8_t buf[0x20]{};
                        for (int i = 0; i < 0x20; ++i)
                            if (!Read8(reinterpret_cast<uintptr_t>(placement) + i, &buf[i])) break;
                        char hex[0x20 * 3 + 1]{};
                        for (int i = 0; i < 0x20; ++i)
                            snprintf(hex + i * 3, 4, "%02X ", buf[i]);
                        LOG("inventory: placement #%d holder=%p slot=%u: %s",
                            n, holder, static_cast<unsigned>(slotIdx), hex);
                    }
                }
                return oCommitPlacement4(holder, err, placement, slotIdx);
            }
            __finally
            {
                g_inventoryMutation.fetch_add(1, std::memory_order_release);
                g_commitActive.fetch_sub(1, std::memory_order_acq_rel);
            }
        }

        // --- The holder-insert hook: second capture path ---------------------
        void* __fastcall hkHolderInsert(void* bucket, void* err, void* container, void* itemArr,
                                        uint16_t a5, void* a6, uint8_t a7, uint8_t a8, uint8_t a9)
        {
            if (!oHolderInsert) return nullptr;
            g_commitActive.fetch_add(1, std::memory_order_acq_rel);
            __try
            {
                __try { NoteContainer(container); } __except (EXCEPTION_EXECUTE_HANDLER) {}
                void* ret = oHolderInsert(bucket, err, container, itemArr, a5, a6, a7, a8, a9);
                __try { NoteContainer(container); } __except (EXCEPTION_EXECUTE_HANDLER) {}
                return ret;
            }
            __finally { g_inventoryMutation.fetch_add(1, std::memory_order_release); g_commitActive.fetch_sub(1, std::memory_order_release); }
        }

        bool OverrideExpandForType(uint16_t type, int value, uint16_t* out,
                                   uint16_t* outDef = nullptr)
        {
            uint16_t defSlots = 0, maxSlots = 0;
            if (!StorageSlotsForType(type, &defSlots, &maxSlots)) return false;
            if (value < 1) value = 1;
            
            // In Pearl Abyss engine, if expansion exceeds (maxSlots - defSlots),
            // the transaction validator rejects the transaction with eErrNoTryOverExpandInventorySlot
            // (Error 298648703 / 0x11CD047F).
            // - On vanilla: maxSlots in table is 240.
            // Dynamically clamp value to live table maxSlots (hard ceiling 700).
            const uint16_t safeMax = (maxSlots > 0 && maxSlots <= 700) ? maxSlots : 700;
            if (value > safeMax)
                value = safeMax;

            *out = (value > defSlots) ? static_cast<uint16_t>(value - defSlots) : 0;
            if (outDef) *outDef = defSlots;
            return true;
        }

        // The bucket this setter call will land on - resolved the same way
        // the setter itself does (bucket+0x10 == type), so the capture is
        // keyed by the exact bucket the write hits.
        uintptr_t BucketByType(uintptr_t holder, uint16_t type)
        {
            uintptr_t buckets = 0;
            uint32_t  bcount  = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets) || buckets < kMinPointer) return 0;
            if (!Read32(holder + kOff_InvHolder_Count, &bcount) || bcount == 0 || bcount > 4096) return 0;
            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bucket = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                if (bucket < kMinPointer) continue;
                uint16_t t = 0;
                if (Read16(bucket + kOff_InvBucket_Type, &t) && t == type) return bucket;
            }
            return 0;
        }

        // Shared post-call bookkeeping for both setter detours: after ANY
        // engine (re-)stamp of a bucket's expansion, re-apply the Slot Size
        // override for that type (or keep the fallback self-consistent when
        // there is no InventoryInfo row). SEH-guarded because it runs on the
        // game thread, possibly mid-transaction.
        void StampExpandOverride(void* holder, uint16_t type, uint16_t count)
        {
            __try
            {
                const State& st = State::Get();
                if (st.invSlotSize && Player::Ready() && !g_commitActive.load(std::memory_order_acquire))
                {
                    if (!SlotSizeRaisesType(type))
                    {
                        // Not ours to raise: let the engine's value stand
                        // (the tick only lifts it if it is below contents).
                        const uintptr_t bucket = BucketByType(reinterpret_cast<uintptr_t>(holder), type);
                        if (bucket) UpsertOrigExpand(bucket, type, count);
                        return;
                    }
                    uint16_t expand = 0;
                    uint16_t defSlots = 0;
                    if (OverrideExpandForType(type, st.invSlotSizeVal, &expand, &defSlots))
                    {
                        const uintptr_t bucket = BucketByType(reinterpret_cast<uintptr_t>(holder), type);
                        if (bucket)
                        {
                            UpsertOrigExpand(bucket, type, count);
                            Write16(bucket + kOff_InvBucket_ExpandSlots, expand);
                            Write16(bucket + kOff_InvBucket_MaxSlots, static_cast<uint16_t>(defSlots + expand));
                        }
                    }
                    else
                    {
                        const uintptr_t bucket = BucketByType(reinterpret_cast<uintptr_t>(holder), type);
                        if (bucket)
                        {
                            uint16_t curCap = 0, curExpand = 0;
                            if (Read16(bucket + kOff_InvBucket_MaxSlots, &curCap))
                            {
                                Read16(bucket + kOff_InvBucket_ExpandSlots, &curExpand);
                                defSlots = (curCap >= curExpand) ? static_cast<uint16_t>(curCap - curExpand) : 0;
                                uint16_t targetCap = static_cast<uint16_t>(st.invSlotSizeVal);
                                if (targetCap > 700) targetCap = 700;
                                expand   = (static_cast<int>(targetCap) > defSlots)
                                           ? static_cast<uint16_t>(targetCap - defSlots) : 0;
                                UpsertOrigExpand(bucket, type, count);
                                Write16(bucket + kOff_InvBucket_ExpandSlots, expand);
                                Write16(bucket + kOff_InvBucket_MaxSlots, static_cast<uint16_t>(defSlots + expand));
                            }
                        }
                    }
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }

        // TU 2.02 detour: the setter is (holder, &err, bucketType r8w, count r9w)
        // - 4 args. The detour signature MUST match the target's convention or
        // MinHook's trampoline misroutes the registers.
        void* __fastcall hkSetExpandSlots20202(void* holder, int* outErr,
                                               uint16_t type, uint16_t count)
        {
            if (!oSetExpandSlots20202) return nullptr;
            void* ret = oSetExpandSlots20202(holder, outErr, type, count);
            StampExpandOverride(holder, type, count);
            return ret;
        }

        // TU <=2.01 detour: (holder, &err, unused, bucketType, count) - 5 args.
        void* __fastcall hkSetExpandSlots(void* holder, int* outErr, void* a3,
                                          uint16_t type, uint16_t count)
        {
            if (!oSetExpandSlots) return nullptr;
            void* ret = oSetExpandSlots(holder, outErr, a3, type, count);
            StampExpandOverride(holder, type, count);
            return ret;
        }

        // --- Used-count repair ------------------------------------------------
        // bucket+0x12 ("slots in use") is an INCREMENTAL accumulator the engine
        // maintains as ceil(quantity/stackMax) deltas inside its own add/remove
        // paths - and our quantity editor and Remove write around those paths
        // by design. A mega-stack quantity makes the discrepancy catastrophic
        // rather than cosmetic: loading a save rebuilds every bucket by pushing
        // each saved stack through that ceil math, so ONE edited stack of
        // 999999 against a vanilla stack max of 50 books 20000 "used" slots.
        // Live-caught 2026-07-15: storage 1 read used=27445 with cap=2000, at
        // which point the insert planner and the pickup free-space gate refuse
        // everything - "inventory full" beside a screen of empty slots, and
        // locked slots in the grouped UI, which derive from the same counter.
        //
        // The repair clamps used DOWN to the bucket's physical occupancy
        // (slots holding a real type with a positive quantity). In any state
        // the engine produced on its own the two are identical - the game
        // splits stacks at stackMax, so every occupied slot books exactly 1 -
        // which makes this a strict no-op on untouched inventories. Never
        // scales up: an undercount cannot refuse a pickup. The engine goes on
        // applying its own deltas on top of what we leave here, and any
        // re-drift (topping up a mega-stack still books a ceil-sized delta)
        // is re-clamped by the next pass.
        void RepairUsedSlots(uintptr_t holder)
        {
            if (!HolderLooksValid(holder)) return;
            // NEVER touch container metadata while a transaction is in flight.
            // Quest/trade/buy commits validate their own metadata checksums;
            // if we write used/cap mid-commit the validator sees a mismatch
            // and throws Error 298648703.
            if (g_commitActive.load(std::memory_order_acquire)) return;

            uintptr_t buckets = 0;
            uint32_t  bcount  = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets)) return;
            if (!Read32(holder + kOff_InvHolder_Count, &bcount) || bcount == 0 || bcount > 4096) return;

            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bucket = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                if (bucket < kMinPointer) continue;
                uint16_t type = 0, used = 0;
                if (!Read16(bucket + kOff_InvBucket_Type, &type) || type == kInvSlot_EmptyType) continue;
                if (!Read16(bucket + kOff_InvBucket_UsedSlots, &used) || used == 0) continue;

                uintptr_t slots  = 0;
                uint16_t  scount = 0;
                if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) continue;
                if (!Read16(bucket + kOff_InvBucket_Count, &scount) || scount > 4096) continue;

                // Count only; item attributes must never be reinitialized here.
                uint16_t occ = 0;
                bool complete = true;
                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t slot = slots + static_cast<uintptr_t>(i) * SlotStride();
                    uint16_t tid = 0;
                    int64_t  qty = 0;
                    if (!Read16(slot + kOff_InvSlot_TypeId, &tid)) { complete = false; break; }
                    if (tid == kInvSlot_EmptyType || tid == 0) continue;
                    if (!Read64(slot + kOff_InvSlot_Quantity, &qty)) { complete = false; break; }
                    if (qty <= 0) continue;
                    ++occ;
                }

                if (complete && occ < used && !g_commitActive.load(std::memory_order_acquire))
                    Write16(bucket + kOff_InvBucket_UsedSlots, occ);
            }
        }

        // --- "*info" table resolvers (multi-anchor with semantic validation) -------
        // Validates candidate table singleton pointers in runtime memory:
        // checks non-zero row count, validity of defs array at +0x58 or +0x50.
        bool ValidateTableGlobal(uintptr_t tableGlobal, const char* expectedName = nullptr)
        {
            if (tableGlobal < kMinPointer) return false;
            uintptr_t table = 0;
            if (!ReadPtr(tableGlobal, &table) || table < kMinPointer) return false;
            uint32_t count = 0;
            if (!Read32(table + core::GetTableCountOffset(), &count) || count == 0 || count > 500000) return false;

            uintptr_t defs = 0;
            if (core::IsRowRecordTableLayout())
                return ReadPtr(table + core::GetTableRowsOffset(), &defs) && defs >= kMinPointer;
            // Check modern +0x58 (TU 1.17 - 1.18+) or legacy +0x50 (TU 1.10 - 1.16)
            if (!ReadPtr(table + 0x58, &defs) || defs < kMinPointer)
            {
                if (!ReadPtr(table + 0x50, &defs) || defs < kMinPointer)
                    return false;
            }
            return true;
        }

        // The 16-bit-key table-resolver clone prologue (TU 1.10 - 1.15 legacy), ending at the
        // Universal Item Table Resolver Clone Prologue Matcher
        // Matches 1.14 (0x40 frame), 1.18 (0x50 frame) and TU 2.00 table resolver clone prologues
        uintptr_t FindItemPrologueAbove(uintptr_t match)
        {
            // TU 2.04 resolver: key arrives in edx (`mov edi,edx; mov rbx,cs:<table>`).
            // Checked first: the loader beside it opens with the old prologue.
            for (size_t back = 0x10; back <= 0x120; ++back)
            {
                __try
                {
                    const uint8_t* p = reinterpret_cast<const uint8_t*>(match - back);
                    if (p[0] == 0x8B && p[1] == 0xFA && p[2] == 0x48 && p[3] == 0x8B && p[4] == 0x1D)
                        return match - back + 2;
                }
                __except (EXCEPTION_EXECUTE_HANDLER) {}
            }
            // Anything else holding the table name is its loader, not the resolver.
            if (core::GetGameVersion().revision >= 3400) return 0;

            for (size_t back = 0x10; back <= 0x120; ++back)
            {
                const uintptr_t cand = match - back;
                __try
                {
                    const uint8_t* p = reinterpret_cast<const uint8_t*>(cand);
                    // 1. sub rsp, 50h / 40h (modern TU 2.00 fast table lookup)
                    if (p[0] == 0x48 && p[1] == 0x83 && p[2] == 0xEC && (p[3] == 0x50 || p[3] == 0x40))
                        return cand;
                    // 2. 48 89 5C 24 10 ...
                    if (p[0] == 0x48 && p[1] == 0x89 && p[2] == 0x5C && p[3] == 0x24 && p[4] == 0x10)
                        return cand;
                }
                __except (EXCEPTION_EXECUTE_HANDLER) {}
            }
            return 0;
        }

        struct TableHunt
        {
            const char* name;
            bool indirect;
            uintptr_t fn;
        };

        bool IsTableRef(uintptr_t match, void* ctx)
        {
            auto* h = static_cast<TableHunt*>(ctx);
            uintptr_t target = mem::ResolveRipAt(match, 7);
            if (h->indirect && (!ReadPtr(target, &target) || target < kMinPointer)) return false;
            char buf[64]{ 0 };
            if (!ReadCString(target, buf, sizeof(buf))) return false;
            if (_stricmp(buf, h->name) != 0) return false;

            const uintptr_t fn = FindItemPrologueAbove(match);
            if (fn)
            {
                h->fn = fn;
                return true;
            }
            return false;
        }

        // PE 3663+: every table has a tiny lookup
        //     movzx r8d,[rcx] ; mov rcx,[rip+G] ; cmp r8d,[rcx+28h] ; ... call <loader>
        // and the loader (the slow path) names its table with `lea r8,"<name>"`.
        // Map every G to its name once; a table whose loader names it out of
        // reach (the storage table "Inventory") is matched by its first rows.
        struct TableName { uintptr_t global; uintptr_t lookup; char name[48]; };
        std::vector<TableName> g_tableNames3663;
        bool g_tableNamesBuilt = false;

        bool ReadRowKey(uintptr_t def, char* out, size_t n)
        {
            uintptr_t obj = 0, text = 0;
            return ReadPtr(def, &obj) && obj >= kMinPointer &&
                   ReadPtr(obj, &text) && text >= kMinPointer &&
                   ReadCString(text, out, n);
        }

        // Name of the table whose lookup's `mov rcx,[rip+G]` sits at `m`: the
        // first call after it is the loader, whose `lea r8,"<name>"` names it.
        void LoaderTableName(uintptr_t m, char* out, size_t n)
        {
            __try
            {
                const uint8_t* p = reinterpret_cast<const uint8_t*>(m);
                for (int i = 11; i < 0x60; ++i)
                {
                    if (p[i] != 0xE8) continue;
                    const uint8_t* fn = p + i + 5 + *reinterpret_cast<const int32_t*>(p + i + 1);
                    for (int j = 0; j < 0x200; ++j)
                    {
                        if (fn[j] == 0x4C && fn[j + 1] == 0x8D && fn[j + 2] == 0x05)
                        {
                            const uint8_t* str = fn + j + 7 + *reinterpret_cast<const int32_t*>(fn + j + 3);
                            ReadCString(reinterpret_cast<uintptr_t>(str), out, n);
                            return;
                        }
                    }
                    return;
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }

        // PE 3840: every table has its own copy of one generic getter
        //     getter(table rcx, key edx): cmp edx,[rcx+20h] ; ... rows [rcx+18h], stride 30h
        // and its loader (a call inside the getter) names the table with
        // `lea r8,"<name>"`. The table global is whatever `mov rcx,[rip+G]`
        // feeds a call to that getter.
        constexpr const char* kSig_TableGetter3840 =
            "48 89 5C 24 08 48 89 6C 24 18 48 89 74 24 20 57 48 83 EC 30 8B EA 48 8B F1 3B 51 20 0F 83";

        struct GlobalHunt { std::vector<TableName>* tables; size_t found; };

        bool VisitTableGlobalLoad(uintptr_t m, void* ctx)
        {
            auto* h = static_cast<GlobalHunt*>(ctx);
            __try
            {
                const uint8_t* p = reinterpret_cast<const uint8_t*>(m);
                for (int k = 7; k < 17; ++k)
                {
                    if (p[k] != 0xE8) continue;
                    const uintptr_t target = mem::ResolveCall(m + k);
                    for (auto& tn : *h->tables)
                        if (tn.lookup == target && !tn.global)
                        {
                            tn.global = mem::ResolveRipAt(m, 7);
                            ++h->found;
                            break;
                        }
                    break;
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
            return h->found >= h->tables->size(); // stop once every getter has its global
        }

        // The getter's loader (one of its calls) names the table with `lea r8,"<name>"`.
        void GetterTableName(uintptr_t g, char* out, size_t n)
        {
            __try
            {
                const uint8_t* p = reinterpret_cast<const uint8_t*>(g);
                for (int i = 0; i < 0x140 && !out[0]; ++i)
                {
                    if (p[i] != 0xE8) continue;
                    const uint8_t* fn = p + i + 5 + *reinterpret_cast<const int32_t*>(p + i + 1);
                    // Stop at the callee's `ret ; int3`: the shared stream helper has no name
                    // but the function after it does ("gamedata/binarymisc__/bin/").
                    for (int j = 0; j < 0x200; ++j)
                    {
                        if (fn[j] == 0xC3 && fn[j + 1] == 0xCC) break;
                        if (fn[j] == 0x4C && fn[j + 1] == 0x8D && fn[j + 2] == 0x05)
                        {
                            const uint8_t* str = fn + j + 7 + *reinterpret_cast<const int32_t*>(fn + j + 3);
                            ReadCString(reinterpret_cast<uintptr_t>(str), out, n);
                            // PE 3850: a stray E8 byte inside another instruction (WantedInfo's
                            // getter +0x29) lands in junk with a lea r8 to garbage. Only a real
                            // table name (letters, digits, '_') counts; keep looking otherwise.
                            bool ident = out[0] != 0;
                            for (const char* c = out; *c && ident; ++c)
                                ident = (*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') ||
                                        (*c >= '0' && *c <= '9') || *c == '_';
                            if (!ident) out[0] = 0;
                            break;
                        }
                    }
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }

        void BuildTableNames3840()
        {
            const auto getters = mem::FindAllMatches(kSig_TableGetter3840, 1024);
            for (const uintptr_t g : getters)
            {
                TableName tn{};
                tn.lookup = g;
                GetterTableName(g, tn.name, sizeof(tn.name));
                g_tableNames3663.push_back(tn);
            }
            GlobalHunt hunt{ &g_tableNames3663, 0 };
            mem::FindPatternIf("48 8B 0D ?? ?? ?? ??", &VisitTableGlobalLoad, &hunt);
            LOG_INFO("inventory: %zu data tables indexed (PE 3840 layout, %zu globals).",
                     g_tableNames3663.size(), hunt.found);
        }

        void BuildTableNames3663()
        {
            if (g_tableNamesBuilt) return;
            g_tableNamesBuilt = true;
            if (core::IsStreamedTableLayout())
            {
                BuildTableNames3840();
                return;
            }
            const auto hits = mem::FindAllMatches("48 8B 0D ?? ?? ?? ?? 44 3B 41 28", 1024);
            for (const uintptr_t m : hits)
            {
                TableName tn{};
                tn.global = mem::ResolveRipAt(m, 7);
                // Lookup entry: `sub rsp,28h ; mov r8d,[rcx]` (u32 keys) or
                // `sub rsp,28h ; movzx r8d,word [rcx]` (u16 keys) right before m.
                uint8_t pre[8]{};
                if (mem::ReadBytes(m - 8, pre, 8))
                {
                    if (pre[1] == 0x48 && pre[2] == 0x83 && pre[3] == 0xEC && pre[4] == 0x28) tn.lookup = m - 7;
                    else if (pre[0] == 0x48 && pre[1] == 0x83 && pre[2] == 0xEC && pre[3] == 0x28) tn.lookup = m - 8;
                }
                LoaderTableName(m, tn.name, sizeof(tn.name));
                g_tableNames3663.push_back(tn);
            }
            LOG_INFO("inventory: %zu data tables indexed (PE 3663+ layout).", g_tableNames3663.size());
        }

        uintptr_t FindTableGlobal3663(const char* name)
        {
            BuildTableNames3663();
            for (const auto& tn : g_tableNames3663)
                if (_stricmp(tn.name, name) == 0)
                {
                    LOG_OK("inventory: table '%s' resolved (3663 lookup) -> %p", name, reinterpret_cast<void*>(tn.global));
                    return tn.global;
                }
            // Storage table: its rows are the storages themselves, in engine order.
            if (_stricmp(name, "Inventory") == 0)
            {
                for (const auto& tn : g_tableNames3663)
                {
                    uintptr_t def0 = 0, def1 = 0;
                    char k0[16]{}, k1[16]{};
                    const bool keys = core::IsStreamedTableLayout()
                        ? (RowKeyForIndex(tn.global, 0, k0, sizeof(k0)) && RowKeyForIndex(tn.global, 1, k1, sizeof(k1)))
                        : (DefForRow(tn.global, 0, &def0) && DefForRow(tn.global, 1, &def1) &&
                           ReadRowKey(def0, k0, sizeof(k0)) && ReadRowKey(def1, k1, sizeof(k1)));
                    if (keys && strcmp(k0, "Money") == 0 && strcmp(k1, "Character") == 0)
                    {
                        LOG_OK("inventory: table 'Inventory' resolved by row data (3663) -> %p",
                               reinterpret_cast<void*>(tn.global));
                        return tn.global;
                    }
                }
            }
            LOG_WARN("inventory: table '%s' not found among %zu indexed tables.", name, g_tableNames3663.size());
            return 0;
        }

        uintptr_t FindTableGlobal(const char* name, bool indirect = false)
        {
            if (core::IsRowRecordTableLayout())
                return FindTableGlobal3663(name);
            TableHunt hunt{ name, indirect, 0 };
            mem::FindPatternIf(indirect ? kSig_MovR8Rip : kSig_LeaR8Rip, &IsTableRef, &hunt);
            if (hunt.fn)
            {
                for (uintptr_t p = hunt.fn; p + 7 <= hunt.fn + 0x60; ++p)
                {
                    __try
                    {
                        const uint8_t* b = reinterpret_cast<const uint8_t*>(p);
                        if (b[0] == 0x48 && b[1] == 0x8B && ((b[2] & 0xC7) == 0x05))
                        {
                            uintptr_t g = mem::ResolveRipAt(p, 7);
                            if (g >= kMinPointer)
                            {
                                LOG_OK("inventory: table '%s' resolved via string-anchor -> %p",
                                       name, reinterpret_cast<void*>(g));
                                return g;
                            }
                        }
                    }
                    __except (EXCEPTION_EXECUTE_HANDLER) {}
                }
            }

            // Fallback for TU 2.00.01 (PE 1.0.0.2625 / 1.0.0.2658)
            uintptr_t gameBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
            const uint16_t revision = core::GetGameVersion().revision;
            if (revision >= 2625 && revision < 3400)
            {
                if (_stricmp(name, "WantedInfo") == 0)
                {
                    uintptr_t g = gameBase + 0x6350EE8;
                    LOG_OK("inventory: table 'WantedInfo' resolved via TU 2.00 fallback -> %p", reinterpret_cast<void*>(g));
                    return g;
                }
                if (_stricmp(name, "tribeinfo") == 0)
                {
                    uintptr_t g = gameBase + 0x63307A8;
                    LOG_OK("inventory: table 'tribeinfo' resolved via TU 2.00 fallback -> %p", reinterpret_cast<void*>(g));
                    return g;
                }
            }

            return 0;
        }

        void EnsureTablesResolved()
        {
            static bool s_resolved = false;
            if (s_resolved) return;
            s_resolved = true;

            if (!g_itemTableGlobal)
                g_itemTableGlobal = FindTableGlobal(kStr_ItemInfoTable);
            if (!g_grpTableGlobal)
                g_grpTableGlobal = FindTableGlobal(kStr_ItemGroupInfoTable);
            if (!g_strTableGlobal)
                g_strTableGlobal = FindTableGlobal(kStr_StringInfoTable);
            if (!g_invTableGlobal)
                g_invTableGlobal = FindTableGlobal(kStr_InventoryInfoTable, /*indirect=*/true);
            if (!g_locMgrGlobal)
            {
                uintptr_t locGet = mem::FindPattern(kSig_LocStringGet);
                if (!locGet) locGet = mem::FindPattern(kSig_LocStringGet_Alt1);
                if (!locGet) locGet = mem::FindPattern(kSig_LocStringGet_Alt2);
                if (!locGet) locGet = mem::FindPattern(kSig_LocStringGet_Legacy);
                if (locGet)
                {
                    for (uintptr_t p = locGet; p + 7 <= locGet + 0x30; ++p)
                    {
                        const uint8_t* b = reinterpret_cast<const uint8_t*>(p);
                        if (b[0] == 0x48 && b[1] == 0x8B && ((b[2] & 0xC7) == 0x05))
                        {
                            uintptr_t g = mem::ResolveRipAt(p, 7);
                            if (g >= kMinPointer)
                            {
                                g_locMgrGlobal = g;
                                break;
                            }
                        }
                    }
                }
            }
        }

        using EvaluateCrimeWantedState_t = uint8_t(__fastcall*)(void* wantedMgr, void* actorCtx);
        EvaluateCrimeWantedState_t oEvaluateCrimeWantedState = nullptr;
        void* g_evalWantedTarget = nullptr;

        uint8_t __fastcall hkEvaluateCrimeWantedState(void* wantedMgr, void* actorCtx)
        {
            const State& st = State::Get();
            if (st.noBounty)
            {
                // 7 = eWantedState_None (completely blocks Witness, Suspect, Assault, and Pursuit)
                return 7;
            }
            return oEvaluateCrimeWantedState ? oEvaluateCrimeWantedState(wantedMgr, actorCtx) : 0;
        }

        // REMOVED (v1.4.5): RegisterCrimeEvent hook was misidentified.
        // The function at CrimsonDesert.exe+0x1E4F170 receives a 64-bit C-string
        // pointer in RDX (crime name), not a uint32_t crimeId. The compiled
        // wrapper truncated the pointer (mov esi,edx / mov edx,esi), causing
        // read access violation at 0x1E4F217 during world loading when the
        // engine dereferenced the truncated pointer.
        //
        // This function is called during ordinary world loading (not just crime),
        // so suppressing it with No Bounty OFF still crashes. The separate
        // wanted-state evaluator and WantedInfo bounty-price handling remain
        // unchanged and provide the No Bounty feature without this hook.
    }

    // --- Top-right money HUD (PE 3663, live-traced 2026-11-14) ---------------
    // The HUD keeps its OWN running total at [ctrl+0xD8] (copper) and only
    // adds the delta of each money event, delivered through the counter
    // function (ctrl, delta, animate, noPopup, total) from a queued UI event
    // on the render thread. It never re-reads the coin stack, so after Set /
    // Add Money it lagged until a save + reload rebuilt it. We hook the
    // counter to learn which object is the money HUD, and pull its total to
    // the real coin stack through the game's own counter function.
    namespace
    {
        using HudMoneyCounter_t = void(__fastcall*)(void* ctrl, int64_t delta,
                                                    uint8_t animate, uint8_t noPopup,
                                                    int64_t total);
        HudMoneyCounter_t      oHudMoneyCounter = nullptr;
        void*                  g_hudMoneyTarget = nullptr;
        uintptr_t              g_hudMoneyRet    = 0; // return address of the queued money-HUD call
        std::atomic<uintptr_t> g_hudMoneyCtrl{ 0 };
        std::atomic<uintptr_t> g_hudMoneyVtbl{ 0 };
        std::atomic<uintptr_t> g_hudMoneyWorld{ 0 };
        std::atomic<DWORD>     g_hudMoneyThread{ 0 };
        std::atomic<int64_t>   g_hudLastReal{ -1 };
        std::atomic<int64_t>   g_hudPendingReal{ -1 };
        std::atomic<ULONGLONG> g_hudPendingSince{ 0 };
        constexpr uintptr_t    kOff_HudMoney_Total = 0xD8;

        int64_t MoneyInHolder(uintptr_t holder, uint16_t moneyTid)
        {
            if (!HolderLooksValid(holder)) return -1;
            uintptr_t buckets = 0;
            uint32_t bcount = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets) ||
                !Read32(holder + kOff_InvHolder_Count, &bcount)) return -1;
            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bucket = 0, slots = 0;
                uint16_t scount = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket) || bucket < kMinPointer) continue;
                if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || !Read16(bucket + kOff_InvBucket_Count, &scount)) continue;
                if (slots < kMinPointer || scount == 0 || scount > 8192) continue;
                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t slot = slots + static_cast<uintptr_t>(i) * SlotStride();
                    uint16_t tid = 0;
                    int64_t q = 0;
                    if (Read16(slot + kOff_InvSlot_TypeId, &tid) && tid == moneyTid &&
                        Read64(slot + kOff_InvSlot_Quantity, &q) && q >= 0)
                        return q;
                }
            }
            return -1;
        }

        int64_t RealCopper()
        {
            static uint16_t s_tid = 0;
            if (!s_tid) s_tid = Inventory::FindTypeIdByKey("Money_Copper");
            if (!s_tid) return -1;
            int64_t q = MoneyInHolder(CurrentHolder(), s_tid);
            if (q < 0) q = MoneyInHolder(ServerHolder(), s_tid);
            return q;
        }

        // The captured HUD object, or 0 if it is unknown or belongs to an
        // earlier world (after a reload the old object is freed).
        uintptr_t HudMoneyCtrl()
        {
            const uintptr_t ctrl = g_hudMoneyCtrl.load(std::memory_order_acquire);
            if (!ctrl) return 0;
            uintptr_t vt = 0;
            if (g_hudMoneyWorld.load() != Player::GetControlledOwner() ||
                !ReadPtr(ctrl, &vt) || vt != g_hudMoneyVtbl.load())
            {
                g_hudMoneyCtrl.store(0);
                return 0;
            }
            return ctrl;
        }

        // Moves the HUD total to `real` with the game's own counter function
        // (no popup, no animation). Render thread only.
        void HudMoneyPullTo(uintptr_t ctrl, int64_t real)
        {
            int64_t total = 0;
            if (!oHudMoneyCounter || !Read64(ctrl + kOff_HudMoney_Total, &total) || total == real) return;
            oHudMoneyCounter(reinterpret_cast<void*>(ctrl), real - total, 0, 1, 0);
            LOG("inventory: money HUD %lld -> %lld copper.", static_cast<long long>(total),
                static_cast<long long>(real));
        }

        void HudMoneyAfterEvent(uintptr_t ctrl, int64_t delta)
        {
            const int64_t real = RealCopper();
            if (real < 0) return;
            if (ctrl != HudMoneyCtrl())
            {
                // Only the money HUD's delta matches the coin stack's own change.
                int64_t total = 0;
                Read64(ctrl + kOff_HudMoney_Total, &total);
                const int64_t last = g_hudLastReal.load();
                const int64_t pending = g_hudPendingReal.load();
                const bool isMoney = total == real ||
                                     (last >= 0 && delta != 0 && real - last == delta) ||
                                     (pending >= 0 && delta != 0 && real - pending == delta);
                if (!isMoney) return;
                uintptr_t vt = 0;
                if (!ReadPtr(ctrl, &vt)) return;
                g_hudMoneyVtbl.store(vt);
                g_hudMoneyWorld.store(Player::GetControlledOwner());
                g_hudMoneyCtrl.store(ctrl, std::memory_order_release);
                LOG_OK("inventory: money HUD resolved @ %p.", reinterpret_cast<void*>(ctrl));
            }
            g_hudMoneyThread.store(GetCurrentThreadId());
            g_hudLastReal.store(real);
            g_hudPendingReal.store(-1);
            HudMoneyPullTo(ctrl, real);
        }

        void __fastcall hkHudMoneyCounter(void* ctrl, int64_t delta, uint8_t animate,
                                          uint8_t noPopup, int64_t total)
        {
            const uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress());
            oHudMoneyCounter(ctrl, delta, animate, noPopup, total);
            if (!ctrl || !g_hudMoneyRet || ret != g_hudMoneyRet) return;
            __try { HudMoneyAfterEvent(reinterpret_cast<uintptr_t>(ctrl), delta); }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }

        // After Set / Add Money: update the HUD now when we are on its thread
        // and know it; otherwise the next money event pulls it over.
        void HudMoneyResync(int64_t real)
        {
            g_hudPendingSince.store(GetTickCount64());
            g_hudPendingReal.store(real);
            g_hudLastReal.store(real);
            __try
            {
                const uintptr_t ctrl = HudMoneyCtrl();
                if (ctrl && GetCurrentThreadId() == g_hudMoneyThread.load())
                {
                    HudMoneyPullTo(ctrl, real);
                    g_hudPendingReal.store(-1);
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
        }

        // Per-frame (Inventory::Tick, game thread): finish a pending Set / Add
        // Money HUD update. Menu actions run on a worker thread, so they can
        // only queue it; the HUD object belongs to this thread. Pulls to the
        // live coin-stack total until it reaches the requested amount (the
        // write may land a frame later) or 5 s pass.
        void HudMoneyTick()
        {
            const int64_t pending = g_hudPendingReal.load();
            if (pending < 0) return;
            if (GetCurrentThreadId() != g_hudMoneyThread.load()) return;
            const uintptr_t ctrl = HudMoneyCtrl();
            if (!ctrl) return;
            const int64_t real = RealCopper();
            if (real < 0) return;
            HudMoneyPullTo(ctrl, real);
            g_hudLastReal.store(real);
            if (real == pending || GetTickCount64() - g_hudPendingSince.load() > 5000)
                g_hudPendingReal.store(-1);
        }
    }

    bool Inventory::Install()
    {
        mem::InstallHook("world: evaluate-wanted-state", kSig_EvaluateCrimeWantedState,
                         "Witnessed/Assault crime bypass disabled",
                         &hkEvaluateCrimeWantedState, &oEvaluateCrimeWantedState, &g_evalWantedTarget, 0);

        // REMOVED (v1.4.5): register-crime-event hook misidentified the target
        // function signature (uint32_t vs const char*), causing pointer truncation
        // and crash at 0x1E4F217 during world loading. No Bounty feature still
        // works via hkEvaluateCrimeWantedState above.

        // TU 2.04 has no standalone item-count accessor to hook. It only ever was a
        // capture convenience: the holder also comes from the controlled character.
        if (!mem::InstallHook("inventory: item-count accessor", kSig_InvGetItemQty, nullptr,
                              &hkGetItemQty, &oGetItemQty, &g_qtyTarget, 4))
        {
            // Never on 2.04+: on PE 3840 this TU <=2.01 sig matches an unrelated function.
            if (core::GetGameVersion().revision < 3400 &&
                !mem::InstallHook("inventory: item-count accessor legacy", kSig_InvGetItemQty_Legacy,
                                  "holder capture uses the controlled character",
                                  &hkGetItemQty, &oGetItemQty, &g_qtyTarget, 4))
                return false;
        }

        uintptr_t gameBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
        // Legacy money display hooks: only valid on TU 1.18.02 (PE rev < 2625).
        // On TU 2.00+ these offsets point to arbitrary/invalid code - skip them.
        if (core::GetGameVersion().revision < 2625)
        {
            MH_CreateHook(reinterpret_cast<void*>(gameBase + 0x16077B0), hkGetMoney1, reinterpret_cast<void**>(&oGetMoney1));
            MH_CreateHook(reinterpret_cast<void*>(gameBase + 0x16078C0), hkGetMoney2, reinterpret_cast<void**>(&oGetMoney2));
            MH_CreateHook(reinterpret_cast<void*>(gameBase + 0x16081D0), hkGetMoney3, reinterpret_cast<void**>(&oGetMoney3));
        }
        else
        {
            LOG("inventory: legacy money hooks skipped (TU 2.00+, offsets no longer valid).");
        }

        // Top-right money HUD counter (PE 3663). Only the queued money-HUD
        // call site is acted on, identified by its return address.
        if (const uintptr_t site = mem::FindPattern(kSig_HudMoneyCallSite_3663))
        {
            g_hudMoneyRet = site + 9; // C6 43 34 01 (4) + E8 rel32 (5)
            mem::InstallHook("inventory: money HUD counter (3663)", kSig_HudMoneyCounter_3663,
                             "top-right money updates only after save + reload",
                             &hkHudMoneyCounter, &oHudMoneyCounter, &g_hudMoneyTarget, 2);
        }
        else
            LOG("inventory: money HUD call site not found - top-right money updates only after save + reload.");

        // Only a capture helper (hkGetItemQty / NoteContainer): on TU 2.04 the
        // holder comes from the core-global walk (CurrentHolder). PE 3663
        // rewrote this function - missing it must not take the whole module down.
        const uintptr_t holderAddr = mem::FindPattern(kSig_InvGetHolder);
        if (holderAddr)
            oGetHolder = reinterpret_cast<GetHolder_t>(holderAddr);
        else if (core::GetGameVersion().revision < 3400)
        {
            LOG_ERR("inventory: holder resolver signature NOT FOUND - inventory disabled.");
            return false;
        }
        else
            LOG_INFO("inventory: holder resolver not found - using the core-global walk only.");

        // --- Add-item primitives (all optional: without any one of them Add
        // Item is refused, and every other inventory feature still works).
        // These are CALLED, not hooked. The insert planner is oHolderInsert,
        // resolved by the hook above - same function.
        static const char* kCtorSigs[] = {
            kSig_TrItemValueCtor,
            "48 89 5C 24 ? 48 89 4C 24 ? 55 56 57 41 54 41 55 41 56 41 57 48 8B EC 48 83 EC ? 4C 8B",
            "48 89 5C 24 ? 48 89 4C 24 ? 55 56 57 41 54 41 55 41 56 41 57 48 8B EC",
            "48 89 5C 24 ? 48 89 4C 24 ? 55 56 57 41 54 41 55 41 56 41 57 48 83 EC",
            "48 89 5C 24 ? 48 89 74 24 ? 57 48 83 EC 20 48 8B D9 48 8B 09",
            "48 89 5C 24 ? 55 56 57 41 54 41 55 41 56 41 57 48 83 EC",
        };
        for (const char* sig : kCtorSigs)
        {
            const uintptr_t addr = mem::FindPattern(sig);
            const size_t matches = mem::CountMatches(sig, 4);
            if (addr && (matches == 1 || matches == 2))
            {
                oItemValueCtor = reinterpret_cast<ItemValueCtor_t>(addr);
                LOG_OK("inventory: TrItemValue native ctor resolved at %p (matches=%zu)", reinterpret_cast<void*>(addr), matches);
                break;
            }
        }
        {
            const uintptr_t m = mem::FindPattern(kSig_BagRowsGrowCall);
            const size_t matches = m ? mem::CountMatches(kSig_BagRowsGrowCall, 2) : 0;
            uint32_t rel = 0, disp = 0;
            uint8_t pro[4] = {};
            if (m && matches == 1 && Read32(m + 52, &rel) && Read32(m + 10, &disp))
            {
                const uintptr_t t = m + 56 + static_cast<intptr_t>(static_cast<int32_t>(rel));
                if (mem::ReadBytes(t, pro, sizeof(pro)) && pro[0] == 0x48 && pro[1] == 0x89)
                {
                    oRowsResize = reinterpret_cast<RowsResize_t>(t);
                    g_rowsMaxGlobal = m + 14 + static_cast<intptr_t>(static_cast<int32_t>(disp));
                    LOG_OK("inventory: bag row grow resolved at %p (max-rows global %p)",
                           reinterpret_cast<void*>(t), reinterpret_cast<void*>(g_rowsMaxGlobal));
                }
            }
            if (!oRowsResize)
                LOG_WARN("inventory: bag row grow not found (matches=%zu) - Trinity adds stop at the bag's allocated rows.", matches);
        }
        if (!oItemValueCtor)
        {
            LOG("inventory: using synthetic TrItemValue constructor for cross-version compatibility.");
        }

        uintptr_t commitAddr = mem::FindPattern(kSig_InvCommitPlacement);
        if (!commitAddr)
            commitAddr = mem::FindPattern(kSig_InvCommitPlacement_Legacy);
        const uintptr_t freeAddr   = mem::FindPattern(kSig_InvFreePlacements);
        const uintptr_t dtorAddr   = mem::FindPattern(kSig_TrItemValueDtor);

        if (commitAddr) oCommitPlacement = reinterpret_cast<CommitPlacement_t>(commitAddr);
        if (freeAddr)   oFreePlacements  = reinterpret_cast<FreePlacements_t>(freeAddr);
        if (dtorAddr)   oItemValueDtor   = reinterpret_cast<ItemValueDtor_t>(dtorAddr);
        if (core::GetGameVersion().revision >= 3400)
        {
            oFreePlacements = nullptr;
            auto recipe = mem::FindAllMatches(kSig_AddItemRecipe, 2);
            uintptr_t planOff = kOff_AddItemRecipe_Plan;
            if (recipe.empty())
            {
                recipe = mem::FindAllMatches(kSig_AddItemRecipe_3663, 2);
                planOff = kOff_AddItemRecipe3663_Plan;
            }
            bool r3840 = false;
            if (recipe.empty())
            {
                recipe = mem::FindAllMatches(kSig_AddItemRecipe_3840, 2);
                planOff = kOff_AddItemRecipe3840_Plan;
                r3840 = true;
            }
            if (recipe.size() == 1 && r3840)
            {
                // PE 3840: called directly, nothing hooked (the commit no longer sees the holder).
                const uintptr_t a = recipe[0];
                oHolderInsert   = reinterpret_cast<HolderInsert_t>(mem::ResolveCall(a + planOff));
                oBucketOfType   = reinterpret_cast<BucketOfType_t>(mem::ResolveCall(a + kOff_AddItemRecipe3840_BucketOfType));
                oCommitFlag     = reinterpret_cast<CommitFlag_t>(mem::ResolveCall(a + kOff_AddItemRecipe3840_Flag));
                oCommitBucket   = reinterpret_cast<CommitBucket_t>(mem::ResolveCall(a + kOff_AddItemRecipe3840_Commit));
                oFreePlacements = reinterpret_cast<FreePlacements_t>(mem::ResolveCall(a + kOff_AddItemRecipe3840_Free));
                oItemValueDtor  = reinterpret_cast<ItemValueDtor_t>(mem::ResolveCall(a + kOff_AddItemRecipe3840_Dtor));
                LOG_OK("inventory: native add-item recipe resolved @ %p (PE 3840 per-bucket commit: plan %p, bucket %p, flag %p, commit %p).",
                       reinterpret_cast<void*>(a), reinterpret_cast<void*>(oHolderInsert),
                       reinterpret_cast<void*>(oBucketOfType), reinterpret_cast<void*>(oCommitFlag),
                       reinterpret_cast<void*>(oCommitBucket));
            }
            else if (recipe.size() == 1)
            {
                const uintptr_t a = recipe[0];
                oHolderInsert     = reinterpret_cast<HolderInsert_t>(mem::ResolveCall(a + planOff));
                oCommitPlacement4 = reinterpret_cast<CommitPlacement4_t>(mem::ResolveCall(a + kOff_AddItemRecipe_Commit));
                oFreePlacements   = reinterpret_cast<FreePlacements_t>(mem::ResolveCall(a + kOff_AddItemRecipe_Free));
                oItemValueDtor    = reinterpret_cast<ItemValueDtor_t>(mem::ResolveCall(a + kOff_AddItemRecipe_Dtor));
                LOG_OK("inventory: native add-item recipe resolved @ %p.", reinterpret_cast<void*>(a));
                void* target = reinterpret_cast<void*>(oCommitPlacement4);
                void* original = nullptr;
                if (MH_CreateHook(target, reinterpret_cast<void*>(&hkCommitPlacement4), &original) == MH_OK &&
                    MH_EnableHook(target) == MH_OK)
                {
                    oCommitPlacement4 = reinterpret_cast<CommitPlacement4_t>(original);
                    g_commitPlacementTarget = target;
                }

                else
                    LOG_WARN("inventory: placement commit hook failed - server holder may stay unresolved.");
            }


            else
            {
                oCommitPlacement = nullptr; // refuses Add Item
                LOG_WARN("inventory: add-item recipe anchor not unique (%zu) - Add Item disabled.", recipe.size());
            }
        }
        // The TEB lookup for the realm flag. Deliberately NtQueryInformationThread
        // rather than a hand-rolled `mov rax, gs:[30h]` stub: that was tried and
        // fails (bogus TEB, then an access violation on the second call - almost
        // certainly CFG rejecting an indirect call into our own page).
        if (const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"))
            oNtQueryInfoThread = reinterpret_cast<NtQueryInformationThread_t>(
                GetProcAddress(ntdll, "NtQueryInformationThread"));
        if (!(oCommitPlacement || oCommitBucket) || !oFreePlacements || !oNtQueryInfoThread)
            LOG_WARN("inventory: add-item path incomplete (commit=%d free=%d teb=%d)"
                     " - Add Item will be refused.",
                     (oCommitPlacement || oCommitBucket) ? 1 : 0, oFreePlacements ? 1 : 0,
                     oNtQueryInfoThread ? 1 : 0);

        if (!g_candLockInit)
        {
            InitializeCriticalSection(&g_candLock);
            g_candLockInit = true;
        }
        if (!g_capLockInit)
        {
            InitializeCriticalSection(&g_capLock);
            g_capLockInit = true;
        }

        // The game's own slot-expansion setter, HOOKED rather than just
        // resolved: the engine re-stamps every storage's VANILLA expansion
        // through it on ordinary inventory events, in both realms (see
        // hkSetExpandSlots20202) - substituting the count inside those
        // re-stamps is what makes Slot Size stable. Installed after the
        // capture lock it uses. Our own applies/restores go through the
        // trampoline. If the hook cannot be installed, ApplySlotCapToHolder
        // falls back to direct bucket expansion seamlessly.
        // TU 2.02 uses the 4-arg convention (kSig_InvSetExpandSlots, unique
        // @ 0x1420801E0). Only if that sig finds nothing at all do we try the
        // 5-arg legacy setter (TU <=2.01) - on 2.02 the legacy sigs either
        // miss or, worse, land on an unrelated function, so they must never
        // be tried while the 2.02 sig resolves.
        if (!mem::InstallHook("inventory: slot-expansion setter", kSig_InvSetExpandSlots, "",
                              &hkSetExpandSlots20202, &oSetExpandSlots20202, &g_expandTarget, 4) &&
            !mem::InstallHook("inventory: slot-expansion setter (3663)", kSig_InvSetExpandSlots_3663, "",
                              &hkSetExpandSlots20202, &oSetExpandSlots20202, &g_expandTarget, 4))
        {
            const uintptr_t expandAddr = mem::FindPattern(kSig_InvSetExpandSlots);
            if (expandAddr)
            {
                oSetExpandSlots20202 = reinterpret_cast<SetExpandSlots_20202_t>(expandAddr);
            }
            else if (!mem::InstallHook("inventory: slot-expansion setter (legacy)",
                                       kSig_InvSetExpandSlots_Legacy,
                                       "direct bucket slot expansion active",
                                       &hkSetExpandSlots, &oSetExpandSlots, &g_expandTarget, 4))
            {
                const uintptr_t legacyAddr = mem::FindPattern(kSig_InvSetExpandSlots_Legacy);
                if (legacyAddr)
                {
                    oSetExpandSlots = reinterpret_cast<SetExpandSlots_t>(legacyAddr);
                }
                else
                {
                    LOG("inventory: slot-expansion setter hook not available - direct bucket slot expansion active.");
                }
            }
        }

        // Capture-hook the transaction COMMIT: this is what makes edits persist
        // with no player action. Loading a save commits the server-authority
        // containers before the client one exists, so this hook sees the server
        // holder seconds after load - no pickup/drop needed. Must be installed
        // before the save loads, which an ASI at process start always is.
        // Optional: without it, edits still apply to the client mirror but the
        // reconcile reverts them (the menu still lists/reads fine).
        if (!mem::InstallHook("inventory: transaction commit", kSig_InvCommit, "",
                              &hkCommit, &oCommit, &g_commitTarget, 4))
        {
            mem::InstallHook("inventory: transaction commit (legacy)", kSig_InvCommit_Legacy,
                             "quantity edits will not persist (revert on reconcile)",
                             &hkCommit, &oCommit, &g_commitTarget, 4);
        }

        // Secondary capture path: fires on a real add/drop/buy, not at load.
        // Catches containers that only appear later (e.g. character swap).
        // TU 2.04: not hooked (the legacy signature lands on an unrelated equipment
        // function); the planner comes from kSig_AddItemRecipe and is called directly.
        if (core::GetGameVersion().revision < 3400 &&
            !mem::InstallHook("inventory: holder-insert", kSig_InvHolderInsert, nullptr,
                              &hkHolderInsert, &oHolderInsert, &g_insTarget, 2))
        {
            if (!mem::InstallHook("inventory: holder-insert (TU 2.00)", kSig_InvHolderInsert_TU200, nullptr,
                                  &hkHolderInsert, &oHolderInsert, &g_insTarget, 2))
            {
                mem::InstallHook("inventory: holder-insert legacy", kSig_InvHolderInsert_Legacy,
                                 "server holder relies on the commit hook alone",
                                 &hkHolderInsert, &oHolderInsert, &g_insTarget, 2);
            }
        }

        // Durable container walk (optional but preferred - without it the
        // list only appears once the game happens to query an item count,
        // which is hit-or-miss at load).
        const uintptr_t globAnchor = mem::FindPattern(kSig_InvCoreGlobal);
        if (globAnchor)
        {
            g_coreGlobal = mem::ResolveRipAt(globAnchor + kOff_InvCoreGlobal_Mov, 7);
            LOG_OK("inventory: core global resolved at 0x%p (anchor 0x%p)", reinterpret_cast<void*>(g_coreGlobal), reinterpret_cast<void*>(globAnchor));
        }
        else
        {
            const uintptr_t legAnchor = mem::FindPattern(kSig_InvCoreGlobal_Legacy);
            if (legAnchor)
            {
                g_coreGlobal = mem::ResolveRipAt(legAnchor + kOff_InvCoreGlobal_Mov_Legacy, 7);
                LOG_OK("inventory: core global resolved via legacy anchor at 0x%p", reinterpret_cast<void*>(g_coreGlobal));
            }
            else
            {
                LOG_WARN("inventory: core global anchor NOT FOUND");
            }
        }

        // Item defs (optional - resolved lazily when inventory is opened).
        g_itemTableGlobal = FindTableGlobal(kStr_ItemInfoTable);

        // TU 2.02 wearer identity comes from native CharacterInfo, not equipment.
        // This resolves the table address once; callers only read resident rows.
        if (core::GetGameVersion().revision < 3400)
            g_characterTableGlobal = FindTableGlobal("characterinfo");

        // The category tree (optional - without it everything lands in one group).
        g_grpTableGlobal = FindTableGlobal(kStr_ItemGroupInfoTable);

        // Icon sprite names (optional - for item sprite rendering).
        g_strTableGlobal = FindTableGlobal(kStr_StringInfoTable);

        // Storage names (optional - labelled by engine key or custom text).
        g_invTableGlobal = FindTableGlobal(kStr_InventoryInfoTable, /*indirect=*/true);

        // Real localised names (optional - falls back to prettified keys).
        const uintptr_t locGet = mem::FindPattern(kSig_LocStringGet);
        if (locGet)
            g_locMgrGlobal = mem::ResolveRipAt(locGet + kOff_LocGet_MovGlobal, 7);

        FreeCraftInstall();
        QuickUseInstall();
        if (core::IsStreamedTableLayout())
            bg::Spawn([] { EarlySlotTableWorker(); });
        return true;
    }

    extern int64_t g_moneyOrigMax;
    static void ApplyMoneyOneStack(bool enable);

    void Inventory::Remove()
    {
        // Leave the tables as vanilla found them on unload, same as World does
        // for Game Speed.
        if (g_stackApplied) { SetAllMaxStackSizes(false, 0); g_stackApplied = false; }
        if (g_moneyOrigMax) ApplyMoneyOneStack(false);
        if (g_slotApplied)  { SetAllSlotSizes(false, 0);     g_slotApplied  = false; }
        FreeCraftRemove();
        QuickUseRemove();

        mem::RemoveHook(&g_qtyTarget);
        if (g_commitPlacementTarget)
        {
            MH_DisableHook(g_commitPlacementTarget);
            MH_RemoveHook(g_commitPlacementTarget);
            g_commitPlacementTarget = nullptr;
        }

        mem::RemoveHook(&g_insTarget);
        mem::RemoveHook(&g_commitTarget);
        mem::RemoveHook(&g_hudMoneyTarget);
        mem::RemoveHook(&g_expandTarget); // after the restore above, which
                                          // still calls its trampoline
        mem::RemoveHook(&g_evalWantedTarget);
        // REMOVED (v1.4.5): g_registerCrimeTarget no longer exists
        g_holder.store(0);
        g_serverHolder.store(0);
        g_serverContainer.store(0);
        g_candCount.store(0);
        g_storages.clear();
    }

    bool Inventory::Ready()
    {
        return CurrentHolder() != 0;
    }

    static void RefreshImplCore(bool force)
    {
        const ULONGLONG now = GetTickCount64();
        if (!force && now - g_lastRefresh < 120) return; // ~8 Hz is plenty for a menu
        g_lastRefresh = now;

        g_storages.clear();

        const uintptr_t holder = CurrentHolder();
        if (!holder) return;

        uintptr_t buckets = 0;
        uint32_t  bcount  = 0;
        if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets)) return;
        if (!Read32(holder + kOff_InvHolder_Count, &bcount)) return;
        if (buckets < kMinPointer || bcount == 0 || bcount > 4096) return;

        // One bucket = one storage (see offsets.h).
        for (uint32_t b = 0; b < bcount; ++b)
        {
            uintptr_t bucket = 0;
            if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                if (bucket < kMinPointer) continue;

            uint16_t stype = 0;
            if (!Read16(bucket + kOff_InvBucket_Type, &stype)) continue;

            uintptr_t slots = 0;
            uint16_t  scount = 0;
            if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) continue;
            if (!Read16(bucket + kOff_InvBucket_Count, &scount) || scount == 0 || scount > 8192) continue;

            Storage store{};
            store.type = stype;
            // Name: the game's own localised text first, then the engine key
            // made readable, then the bare type. Each fallback is one step less
            // informative but never wrong, and never blank. Where that name
            // turns out to be ambiguous (or never resolved), the pass after the
            // walk substitutes ours - it can only tell once every storage is in.
            if (!StorageKeyForType(stype, store.key, sizeof(store.key)))
                store.key[0] = 0;
            store.rank      = store.key[0] ? StorageRank(store.key) : kStorageStyleCount;
            store.gameNamed = StorageNameForType(stype, store.name, sizeof(store.name));
            if (!store.gameNamed)
            {
                if (store.key[0])
                    Prettify(store.key, store.name, sizeof(store.name));
                else
                    snprintf(store.name, sizeof(store.name), "Storage #%u", stype);
            }
            store.haveSlots = StorageSlotsForType(stype, &store.defSlots, &store.maxSlots);

            for (uint16_t i = 0; i < scount; ++i)
            {
                const uintptr_t slot = slots + static_cast<uintptr_t>(i) * SlotStride();
                uint16_t tid = 0;
                int64_t  qty = 0;
                if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid == kInvSlot_EmptyType || tid == 0) continue;
                if (!Read64(slot + kOff_InvSlot_Quantity, &qty) || qty <= 0) continue;

                Item it{};
                it.slot      = slot;
                it.typeId    = tid;
                it.qty       = qty;
                it.bucketIdx = b;
                it.slotIdx   = i;
                it.tier      = TierOfType(tid);

                // Name: the game's own localised text first, then the engine
                // key prettified, then a bare id. Each fallback is one step
                // less informative but never wrong.
                if (!DisplayNameForType(tid, it.name, sizeof(it.name)))
                {
                    if (KeyForType(tid, it.key, sizeof(it.key)))
                        Prettify(it.key, it.name, sizeof(it.name));
                    else
                        snprintf(it.name, sizeof(it.name), "Item #%u", tid);
                }
                if (!it.key[0] && !KeyForType(tid, it.key, sizeof(it.key)))
                    it.key[0] = 0;
                if (!IconForType(tid, it.icon, sizeof(it.icon)))
                    it.icon[0] = 0; // no icon is normal (contribution tokens, ...)

                if (!CategoryOfType(tid, &it.cat))
                    it.cat = kNoCategory; // category tree unreadable for this item

                const char* catName = GetItemCategoryLabel(it);
                Group* g = nullptr;
                for (auto& cand : store.groups)
                    if (_stricmp(cand.label, catName) == 0) { g = &cand; break; }
                if (!g)
                {
                    Group ng{};
                    ng.cat = it.cat;
                    snprintf(ng.label, sizeof(ng.label), "%s", catName);
                    ng.tab[0] = 0;
                    uint16_t order = 9999;
                    GetCategoryInfoByName(catName, &order, ng.icon, sizeof(ng.icon));
                    ng.cat.order = order;
                    store.groups.push_back(std::move(ng));
                    g = &store.groups.back();
                }
                g->items.push_back(it);
            }

            if (store.groups.empty()) continue; // storage holds nothing - don't list it

            for (auto& g : store.groups)
                std::sort(g.items.begin(), g.items.end(), [](const Item& a, const Item& b) {
                    return _stricmp(a.name, b.name) < 0;
                });

            // Tab order, straight out of category info / _orderIndex.
            std::sort(store.groups.begin(), store.groups.end(), [](const Group& a, const Group& b) {
                if (a.cat.order != b.cat.order) return a.cat.order < b.cat.order;
                return _stricmp(a.label, b.label) < 0;
            });

            g_storages.push_back(std::move(store));
        }

        // Curated order (kStorageStyle), then by type so unlisted storages still
        // have a stable order among themselves rather than one inherited from
        // bucket layout.
        std::sort(g_storages.begin(), g_storages.end(), [](const Storage& a, const Storage& b) {
            if (a.rank != b.rank) return a.rank < b.rank;
            return a.type < b.type;
        });

        // Now settle the names the game could not. Several storages share one
        // localised name - it calls your pack, your quest items, your camp
        // currency and the warehouse's player-side pane all "Inventory", because
        // in its own screens the surrounding UI says which you are looking at.
        // Names are compared before ANY is rewritten, or renaming the first
        // would stop the rest from looking like duplicates.
        const size_t n = g_storages.size();
        std::vector<bool> ambiguous(n, false);
        for (size_t i = 0; i < n; ++i)
            for (size_t j = 0; j < n; ++j)
                if (i != j && strcmp(g_storages[i].name, g_storages[j].name) == 0)
                {
                    ambiguous[i] = true;
                    break;
                }
        for (size_t i = 0; i < n; ++i)
        {
            Storage& s = g_storages[i];
            if (!ambiguous[i] && s.gameNamed) continue; // the game's name is good - keep it
            if (!s.key[0]) continue;                    // nothing to go on; leave the fallback
            if (const char* ours = StorageStyleName(s.key))
            {
                snprintf(s.name, sizeof(s.name), "%s", ours);
                continue;
            }
            if (!ambiguous[i]) continue; // unnamed but unique: the key-derived name will do
            // An ambiguous storage we have no name for (a new one, or a patch
            // that renamed a key): qualify it rather than show a second row that
            // reads identically to another.
            char q[sizeof(s.name)];
            snprintf(q, sizeof(q), "%s (%s)", s.name, s.key);
            snprintf(s.name, sizeof(s.name), "%s", q);
        }
    }

    static void RefreshImpl(bool force)
    {
        if (!Player::Ready()) return;
        __try
        {
            RefreshImplCore(force);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            g_storages.clear();
        }
    }

    void Inventory::Refresh()      { RefreshImpl(false); }
    void Inventory::ForceRefresh() { RefreshImpl(true); }

    int Inventory::StorageCount() { return static_cast<int>(g_storages.size()); }

    const char* Inventory::StorageName(int st)
    {
        const Storage* s = StorageAt(st);
        return s ? s->name : "";
    }

    const char* Inventory::StorageKey(int st)
    {
        const Storage* s = StorageAt(st);
        return s ? s->key : "";
    }

    bool Inventory::StorageSlots(int st, int* defaultSlots, int* maxSlots)
    {
        const Storage* s = StorageAt(st);
        if (!s || !s->haveSlots) return false;
        if (defaultSlots) *defaultSlots = s->defSlots;
        if (maxSlots)     *maxSlots     = s->maxSlots;
        return true;
    }

    int Inventory::StorageItemCount(int st)
    {
        const Storage* s = StorageAt(st);
        if (!s) return 0;
        int n = 0;
        for (const auto& g : s->groups) n += static_cast<int>(g.items.size());
        return n;
    }

    int Inventory::CategoryCount(int st)
    {
        const Storage* s = StorageAt(st);
        return s ? static_cast<int>(s->groups.size()) : 0;
    }

    const char* Inventory::CategoryName(int st, int cat)
    {
        const Group* g = GroupAt(st, cat);
        return g ? g->label : "";
    }

    int Inventory::ItemCount(int st, int cat)
    {
        const Group* g = GroupAt(st, cat);
        return g ? static_cast<int>(g->items.size()) : 0;
    }

    bool Inventory::GetItem(int st, int cat, int idx, const char** name, int64_t* qty,
                            const char** icon)
    {
        const Item* it = ItemAt(st, cat, idx);
        if (!it) return false;
        if (name) *name = it->name;
        if (qty)  *qty  = it->qty;
        if (icon) *icon = it->icon;
        return true;
    }

    bool Inventory::GetItemInfo(int st, int cat, int idx, ItemInfo* out)
    {
        if (!out) return false;
        const Item* it = ItemAt(st, cat, idx);
        if (!it) return false;
        out->name   = it->name;
        out->key    = it->key;
        out->icon   = it->icon;
        out->qty    = it->qty;
        out->typeId = it->typeId;
        out->tier   = it->tier;
        return true;
    }

    const char* Inventory::CategoryTab(int st, int cat)
    {
        const Group* g = GroupAt(st, cat);
        return g ? g->tab : "";
    }

    const char* Inventory::CategoryIcon(int st, int cat)
    {
        const Group* g = GroupAt(st, cat);
        return g ? g->icon : "";
    }

    bool Inventory::SetAllMaxStackSizes(bool enable, int64_t value)
    {
        if (!g_itemTableGlobal) return false;
        uintptr_t table = 0;
        if (!ReadPtr(g_itemTableGlobal, &table)) return false;
        uint32_t count = 0;
        if (!Read32(table + core::GetTableCountOffset(), &count) || count == 0 || count > 65536) return false;

        const uintptr_t stackOff = kOff_ItemDef_MaxStackCount;    // 0x18 (i64)
        const uintptr_t capOff   = kOff_ItemDef_ApplyMaxStackCap; // 0x111 (u8 bool)

        if (g_stackCaptured.size() != count)
        {
            g_origMaxStack.assign(count, 0);
            g_origApplyCap.assign(count, 0);
            g_stackCaptured.assign(count, false);
        }
        if (value < 1) value = 1;

        bool any = false;
        for (uint32_t row = 0; row < count; ++row)
        {
            uintptr_t def = 0;
            if (!DefForRow(g_itemTableGlobal, static_cast<uint16_t>(row), &def)) continue;

            if (!g_stackCaptured[row])
            {
                int64_t origVal = 0;
                uint8_t origCap = 0;
                Read64(def + stackOff, &origVal);
                Read8(def + capOff, &origCap);
                g_origMaxStack[row]  = origVal;
                g_origApplyCap[row]  = origCap;
                g_stackCaptured[row] = true;
            }

            // Only scale genuinely stackable items (materials, consumables, arrows, pouches, currency).
            // NEVER alter non-stackable items (Weapons, Shields, Armor, Accessories, Quest Flyers/Docs)
            // because forcing applyMaxStackCap=1 on unique items breaks engine item creation and
            // triggers server validation Error 298648703 when receiving quest rewards.
            const bool isStackable = (g_origMaxStack[row] > 1) || (g_origApplyCap[row] == 1);
            if (!isStackable) continue;
            // Copper's stack max belongs to "Money In One Slot" on current builds.
            if (core::GetGameVersion().revision >= 3800)
            {
                char mk[32]{};
                if (KeyForType(static_cast<uint16_t>(row), mk, sizeof(mk)) && _stricmp(mk, "Money_Copper") == 0)
                    continue;
            }

            if (enable)
            {
                Write64(def + stackOff, static_cast<uint64_t>(value));
                // Currency (Money_Copper) retains applyMaxStackCap=0 so shop purchases work flawlessly,
                // while scaling maxStackCount to value (999,999,999) to keep everything in 1 single slot!
                char k[64]{};
                if (KeyForType(static_cast<uint16_t>(row), k, sizeof(k)) &&
                    (_stricmp(k, "Money_Copper") == 0 || _stricmp(k, "Money_Camp_Money") == 0 || _stricmp(k, "Money_Exchange") == 0))
                {
                    Write8(def + capOff, 0);
                }
                else
                {
                    Write8(def + capOff, 1);
                }
                any = true;
            }
            else if (g_stackCaptured[row])
            {
                Write64(def + stackOff, static_cast<uint64_t>(g_origMaxStack[row]));
                Write8(def + capOff, g_origApplyCap[row]);
                any = true;
            }
        }

        // Automatically consolidate and merge all duplicate stacks (including Money) into 1 master slot
        if (enable && any)
        {
            ConsolidateAllItems();
        }

        return any;
    }

    bool IsTypeStackable(uint16_t typeId)
    {
        if (typeId < g_origMaxStack.size() && g_stackCaptured[typeId])
            return (g_origMaxStack[typeId] > 1) || (g_origApplyCap[typeId] == 1);

        uintptr_t def = 0;
        if (!DefForRow(g_itemTableGlobal, typeId, &def)) return false;
        int64_t maxS = 0;
        uint8_t cap = 0;
        Read64(def + kOff_ItemDef_MaxStackCount, &maxS);
        Read8(def + kOff_ItemDef_ApplyMaxStackCap, &cap);
        return (maxS > 1) || (cap == 1);
    }

    namespace
    {
        bool g_noCooldownApplied = false;
        std::vector<std::vector<uint16_t>> g_origCooltimes;
        std::vector<int64_t> g_origRespawnTimes;
        bool g_cooltimesCaptured = false;

        bool g_charCooltimesCaptured = false;
        std::vector<int64_t> g_origCharCooltimes;

        bool SetAllCharacterCooldowns(bool enable)
        {
            // TU 2.04: _callMercenaryCoolTime at +0x158. The table is found by row data
            // (ResolveCharacterTable), never by this name, which no resolver references.
            const bool tu204 = core::GetGameVersion().revision >= 3400;
            const uintptr_t coolOff = tu204 ? 0x158 : 0x70;
            if (!g_characterTableGlobal && !tu204)
                g_characterTableGlobal = FindTableGlobal("characterinfo");
            if (!g_characterTableGlobal) return false;
            uintptr_t table = 0;
            if (!ReadPtr(g_characterTableGlobal, &table)) return false;
            uint32_t count = 0;
            if (!Read32(table + core::GetTableCountOffset(), &count) || count == 0 || count > 65536) return false;

            if (!g_charCooltimesCaptured || g_origCharCooltimes.size() != count)
            {
                g_origCharCooltimes.assign(count, 0);
                for (uint32_t row = 0; row < count; ++row)
                {
                    uintptr_t def = 0;
                    if (!DefForRow(g_characterTableGlobal, static_cast<uint16_t>(row), &def)) continue;
                    int64_t ct = 0;
                    Read64(def + coolOff, &ct);
                    g_origCharCooltimes[row] = ct;
                }
                g_charCooltimesCaptured = true;
            }

            bool any = false;
            for (uint32_t row = 0; row < count; ++row)
            {
                uintptr_t def = 0;
                if (!DefForRow(g_characterTableGlobal, static_cast<uint16_t>(row), &def)) continue;
                const int64_t targetCt = enable ? 0 : g_origCharCooltimes[row];
                if (Write64(def + coolOff, targetCt))
                    any = true;
            }
            return any;
        }

        // TU 2.04 ItemInfo: _cooltime is a per-row object of three i64 at def+0x1D8;
        // _respawnTimeSeconds is i64 at def+0x220 (-1 = never, left alone).
        // Both move +8 on TU 2.04.05+ (see core::GetItemDefLayoutShift).
        bool SetAllItemCooldowns204(bool enable)
        {
            const uintptr_t kCoolOff    = 0x1D8 + core::GetItemDefLayoutShift();
            const uintptr_t kRespawnOff = 0x220 + core::GetItemDefLayoutShift();
            struct Saved { int64_t cool[3]; int64_t respawn; };
            static std::vector<Saved> s_saved;
            uintptr_t table = 0;
            uint32_t count = 0;
            if (!g_itemTableGlobal || !ReadPtr(g_itemTableGlobal, &table) ||
                !Read32(table + core::GetTableCountOffset(), &count) || count == 0 || count > 65536)
                return false;
            if (s_saved.size() != count)
            {
                if (!enable) return false;
                s_saved.assign(count, Saved{});
                for (uint32_t row = 0; row < count; ++row)
                {
                    uintptr_t def = 0, cool = 0;
                    if (!DefForRow(g_itemTableGlobal, static_cast<uint16_t>(row), &def)) continue;
                    Read64(def + kRespawnOff, &s_saved[row].respawn);
                    if (ReadPtr(def + kCoolOff, &cool) && cool >= kMinPointer)
                        for (int k = 0; k < 3; ++k)
                            Read64(cool + k * 8, &s_saved[row].cool[k]);
                }
            }
            bool any = false;
            for (uint32_t row = 0; row < count; ++row)
            {
                uintptr_t def = 0, cool = 0;
                if (!DefForRow(g_itemTableGlobal, static_cast<uint16_t>(row), &def)) continue;
                const Saved& saved = s_saved[row];
                if (ReadPtr(def + kCoolOff, &cool) && cool >= kMinPointer)
                    for (int k = 0; k < 3; ++k)
                        if (saved.cool[k] > 0 && Write64(cool + k * 8, enable ? 0 : saved.cool[k]))
                            any = true;
                if (saved.respawn > 0)
                    Write64(def + kRespawnOff, enable ? 0 : saved.respawn);
            }
            return any;
        }

        bool SetAllItemCooldowns(bool enable)
        {
            SetAllCharacterCooldowns(enable);
            if (core::GetGameVersion().revision >= 3400) return SetAllItemCooldowns204(enable);

            if (!g_itemTableGlobal) return false;
            uintptr_t table = 0;
            if (!ReadPtr(g_itemTableGlobal, &table)) return false;
            uint32_t count = 0;
            if (!Read32(table + core::GetTableCountOffset(), &count) || count == 0 || count > 65536) return false;

            if (!g_cooltimesCaptured || g_origCooltimes.size() != count)
            {
                g_origCooltimes.resize(count);
                g_origRespawnTimes.assign(count, 0);
                for (uint32_t row = 0; row < count; ++row)
                {
                    uintptr_t def = 0;
                    if (!DefForRow(g_itemTableGlobal, static_cast<uint16_t>(row), &def)) continue;
                    g_origCooltimes[row].resize(10);
                    for (int k = 0; k < 10; ++k)
                    {
                        uint16_t ct = 0;
                        Read16(def + 0x20C + k * 2, &ct);
                        g_origCooltimes[row][k] = ct;
                    }
                    int64_t respawn = 0;
                    Read64(def + 0x3F0, &respawn);
                    g_origRespawnTimes[row] = respawn;
                }
                g_cooltimesCaptured = true;
            }

            bool any = false;
            for (uint32_t row = 0; row < count; ++row)
            {
                uintptr_t def = 0;
                if (!DefForRow(g_itemTableGlobal, static_cast<uint16_t>(row), &def)) continue;

                for (int k = 0; k < 10; ++k)
                {
                    const uint16_t targetCt = enable ? 0 : g_origCooltimes[row][k];
                    if (Write16(def + 0x20C + k * 2, targetCt))
                        any = true;
                }
                const int64_t targetRespawn = enable ? 0 : g_origRespawnTimes[row];
                Write64(def + 0x3F0, targetRespawn);
            }
            return any;
        }
    }

    namespace
    {
        // Stacks a bucket holds: filled rows, or the used counter if higher.
        uint16_t BucketHeld(uintptr_t bucket)
        {
            uint16_t used = 0;
            Read16(bucket + kOff_InvBucket_UsedSlots, &used);
            uintptr_t slots  = 0;
            uint16_t  scount = 0;
            uint16_t  occ    = 0;
            if (ReadPtr(bucket + kOff_InvBucket_Slots, &slots) && slots >= kMinPointer &&
                Read16(bucket + kOff_InvBucket_Count, &scount) && scount <= 4096)
            {
                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t slot = slots + static_cast<uintptr_t>(i) * SlotStride();
                    uint16_t tid = 0;
                    int64_t  qty = 0;
                    if (!Read16(slot + kOff_InvSlot_TypeId, &tid)) break;
                    if (tid == kInvSlot_EmptyType || tid == 0) continue;
                    if (!Read64(slot + kOff_InvSlot_Quantity, &qty) || qty <= 0) continue;
                    ++occ;
                }
            }
            return occ > used ? occ : used;
        }

        // Built by ApplySlotCapToHolder during one SetAllSlotSizes pass,
        // published at its end (g_typeNeedCap / g_overCapList).
        uint16_t    g_needBuild[kMaxStorageTypes] = {};
        // Slot Size off: only lift caps that are below what a storage holds
        // (e.g. a save loaded over-full), never lower anything.
        bool        g_slotRaiseOnly = false;
        uint64_t    g_overSeen = 0;
        std::string g_overBuild;

        void NoteNeed(uint16_t type, uint16_t cap)
        {
            if (type < kMaxStorageTypes && cap > g_needBuild[type]) g_needBuild[type] = cap;
        }

        void NoteOverCap(uint16_t type, uint16_t held, uint16_t normal)
        {
            if (type >= 64 || (g_overSeen & (1ull << type))) return;
            g_overSeen |= 1ull << type;
            char name[48] = "";
            if (type == 1) strcpy_s(name, "Bag");
            else if (!RowKeyForIndex(g_invTableGlobal, type, name, sizeof(name)))
                sprintf_s(name, "storage %u", static_cast<unsigned>(type));
            char item[96];
            sprintf_s(item, "%s%s %u/%u", g_overBuild.empty() ? "" : ", ", name,
                      static_cast<unsigned>(held), static_cast<unsigned>(normal));
            g_overBuild += item;
        }

        // Drives one holder's storage caps.
        //  - Slot Size on, bag/warehouse type: cap = target (never below contents).
        //  - Everything else (other storages while on, every storage while
        //    off): back to the normal cap (vanilla default + bought
        //    expansion), never below what the storage holds. A cap above
        //    normal is only lowered when it is one we set (700, the Slot Size
        //    value, or a captured bucket) - a cap the game set itself stays.
        // Must run on the game thread (Tick() does).
        // NOTE: the InventoryInfo default column is never changed; the extra
        // slots go into the engine's own expansion setter (kSig_InvSetExpandSlots)
        // - see SetAllTableMaxSlots for why.
        bool ApplySlotCapToHolder(uintptr_t holder, bool enable, uint16_t value)
        {
            if (!HolderLooksValid(holder)) return false;
            uintptr_t buckets = 0;
            uint32_t  bcount  = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets)) return false;
            if (!Read32(holder + kOff_InvHolder_Count, &bcount) || bcount == 0 || bcount > 4096) return false;

            const State& st = State::Get();
            bool any = false;
            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bucket = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                if (bucket < kMinPointer) continue;

                // The setter is keyed by storage type, not by bucket address.
                // 0xFFFF is the constructors' "unset" marker - never a storage.
                uint16_t type = 0;
                if (!Read16(bucket + kOff_InvBucket_Type, &type) || type == kInvSlot_EmptyType) continue;

                const uint16_t held = BucketHeld(bucket);
                uint16_t cap = 0;
                if (!Read16(bucket + kOff_InvBucket_MaxSlots, &cap)) continue;

                uint16_t expand = 0;
                uint16_t defSlots = 0;
                if (enable && SlotSizeRaisesType(type))
                {
                    // `value` is a target CAP but the setter takes an EXPANSION,
                    // and the resulting cap is _defaultSlotCount + expansion.
                    if (!OverrideExpandForType(type, value, &expand, &defSlots))
                    {
                        // No InventoryInfo row: derive the default from the live bucket.
                        uint16_t curExpand = 0;
                        Read16(bucket + kOff_InvBucket_ExpandSlots, &curExpand);
                        defSlots = (cap >= curExpand) ? static_cast<uint16_t>(cap - curExpand) : 0;
                        uint16_t targetCap = static_cast<uint16_t>(value);
                        if (targetCap > 700) targetCap = 700;
                        expand   = (static_cast<int>(targetCap) > defSlots)
                                   ? static_cast<uint16_t>(targetCap - defSlots) : 0;
                    }
                    if (defSlots + expand < held) expand = static_cast<uint16_t>(held - defSlots);

                    // This save's own expansion, read before Trinity's first
                    // write (idempotent; a value that is ours is rejected).
                    CaptureOrigExpandOnce(bucket, type);
                    // Normal size of this storage on this save.
                    uint16_t d = 0, m = 0;
                    if (StorageSlotsForType(type, &d, &m))
                    {
                        if (g_tableMaxCaptured && type < g_origTableDef.size()) { d = g_origTableDef[type]; m = g_origTableMax[type]; }
                        uint16_t e = 0;
                        if (!FindOrigBucketCap(bucket, type, &e)) e = PersistedExpand(type);
                        const uint16_t lim = m > d ? static_cast<uint16_t>(m - d) : 0;
                        if (e > lim) e = lim;
                        // Never below the storage's own game size (a fully
                        // upgraded camp storage is 1000 > Slot Size 700).
                        const uint16_t normalCap = static_cast<uint16_t>(d + e);
                        if (normalCap > defSlots + expand && normalCap >= defSlots)
                            expand = static_cast<uint16_t>(normalCap - defSlots);
                    }

                    NoteNeed(type, static_cast<uint16_t>(defSlots + expand));
                    if (cap == static_cast<uint16_t>(defSlots + expand))
                    {
                        any = true; // steady state
                        continue;
                    }
                    // Capture BEFORE the first write (see hkSetExpandSlots).
                    CaptureOrigExpandOnce(bucket, type);
                }
                else
                {
                    uint16_t d = 0, m = 0;
                    if (!StorageSlotsForType(type, &d, &m)) continue; // no row: not ours
                    if (g_tableMaxCaptured && type < g_origTableDef.size()) { d = g_origTableDef[type]; m = g_origTableMax[type]; }
                    uint16_t e = 0;
                    const bool captured = FindOrigBucketCap(bucket, type, &e);
                    if (!captured) e = PersistedExpand(type);
                    const uint16_t lim = m > d ? static_cast<uint16_t>(m - d) : 0;
                    if (e > lim) e = lim;
                    const uint16_t normal = static_cast<uint16_t>(d + e);
                    // Over normal: keep room for what it holds, rounded up to
                    // a ten (38 -> 40, user request 2026-11-30).
                    const uint16_t want = held > normal
                        ? static_cast<uint16_t>(((held + 9) / 10) * 10) : normal;

                    if (cap == want) { NoteNeed(type, want); continue; }
                    if (g_slotRaiseOnly)
                    {
                        NoteNeed(type, cap > want ? cap : want);
                        if (cap >= held) continue;
                        const uint16_t lift = static_cast<uint16_t>(((held + 9) / 10) * 10);
                        NoteNeed(type, lift);
                        defSlots = d;
                        expand   = static_cast<uint16_t>(lift > d ? lift - d : 0);
                        LOG("inventory: over-full storage type%u %u -> %u (holds %u, Slot Size off, holder=%p)",
                            static_cast<unsigned>(type), static_cast<unsigned>(cap),
                            static_cast<unsigned>(lift), static_cast<unsigned>(held),
                            reinterpret_cast<void*>(holder));
                        goto write_cap;
                    }
                    {
                    // Switching off brings EVERY cap above normal back down
                    // (never below contents): the bag expansion is shared
                    // between saves, so a cap set on one save (350) showed up
                    // on another (live-caught 2026-11-30) and must not stick.
                    (void)captured; (void)st;
                    NoteNeed(type, want);
                    defSlots = d;
                    expand   = static_cast<uint16_t>(want - d);
                    LOG("inventory: slot cap type%u %u -> %u (holds %u, normal %u, holder=%p)",
                        static_cast<unsigned>(type), static_cast<unsigned>(cap),
                        static_cast<unsigned>(want), static_cast<unsigned>(held),
                        static_cast<unsigned>(normal), reinterpret_cast<void*>(holder));
                    }
                }

            write_cap:
                // Before the setter: its hook records expansions, and this one is ours.
                if (type < 64) g_ourCapByType[type] = static_cast<uint16_t>(defSlots + expand);
                int err = 0;
                if (oSetExpandSlots20202)
                    oSetExpandSlots20202(reinterpret_cast<void*>(holder), &err, type, expand);
                else if (oSetExpandSlots)
                    oSetExpandSlots(reinterpret_cast<void*>(holder), &err, nullptr, type, expand);

                // Keep the bucket fields consistent even if the setter refused.
                Write16(bucket + kOff_InvBucket_ExpandSlots, expand);
                Write16(bucket + kOff_InvBucket_DeltaRaw, expand);
                Write16(bucket + kOff_InvBucket_DeltaClamped, expand);
                Write16(bucket + kOff_InvBucket_MaxSlots, static_cast<uint16_t>(defSlots + expand));
                any = true;
                {
                    uint16_t capNow = 0;
                    if (Read16(bucket + kOff_InvBucket_MaxSlots, &capNow) && held > capNow)
                        NoteOverCap(type, held, capNow);
                }
                if (type == 1)
                    LOG("inventory: slot cap type1 -> cap=%u (engineSetter=%d err=%d holder=%p)",
                        static_cast<unsigned>(defSlots + expand),
                        oSetExpandSlots20202 || oSetExpandSlots ? 1 : 0, err,
                        reinterpret_cast<void*>(holder));
            }
            return any;
        }

        bool SetAllTableMaxSlots(bool enable, uint16_t value)
        {
            static std::mutex s_tableMutex; // game thread + EarlySlotTableWorker
            const std::lock_guard<std::mutex> lock(s_tableMutex);
            if (!g_invTableGlobal) return false;
            uintptr_t table = 0;
            if (!ReadPtr(g_invTableGlobal, &table) || table < kMinPointer) return false;
            uint32_t count = 0;
            if (!Read32(table + core::GetTableCountOffset(), &count) || count == 0 || count > 4096) return false;

            auto& s_origTableMax = g_origTableMax;
            auto& s_origTableDef = g_origTableDef;
            bool& s_tableMaxCaptured = g_tableMaxCaptured;

            if (!s_tableMaxCaptured || s_origTableMax.size() != count)
            {
                s_origTableMax.assign(count, 0);
                s_origTableDef.assign(count, 0);
                for (uint32_t row = 0; row < count; ++row)
                {
                    uintptr_t def = 0;
                    if (!DefForRow(g_invTableGlobal, static_cast<uint16_t>(row), &def)) continue;
                    uint16_t m = 0, d = 0;
                    Read16(def + InvDefMaxOff(), &m);
                    Read16(def + InvDefSlotsOff(), &d);
                    s_origTableMax[row] = VanillaTableMax(row, m);
                    s_origTableDef[row] = d;
                }
                s_tableMaxCaptured = true;
            }

            const uint16_t targetM = enable ? ((value > 700) ? 700 : value) : 0;
            bool any = false;
            static ULONGLONG s_lastTableLog = 0;
            const ULONGLONG nowT = GetTickCount64();
            const bool logTable = enable && (nowT - s_lastTableLog > 30000);
            if (logTable) s_lastTableLog = nowT;
            int rowsWritten = 0;
            for (uint32_t row = 0; row < count; ++row)
            {
                uintptr_t def = 0;
                if (!DefForRow(g_invTableGlobal, static_cast<uint16_t>(row), &def)) continue;
                // Only the bag / warehouse rows are raised; every row keeps
                // room for what its storage already holds (never below contents).
                uint16_t finalM = s_origTableMax[row];
                if (enable && SlotSizeRaisesType(static_cast<uint16_t>(row)) && targetM > finalM) finalM = targetM;
                if (row < kMaxStorageTypes && g_typeNeedCap[row] > finalM) finalM = g_typeNeedCap[row];
                // Skip rows already at the target (mul0/Trinity b12b614 pattern):
                // re-writing the same value every 100ms tick churns the table
                // the transaction validator checksums for no benefit.
                uint16_t curM = 0;
                if (Read16(def + InvDefMaxOff(), &curM) && curM == finalM)
                    continue;
                if (Write16(def + InvDefMaxOff(), finalM))
                {
                    any = true;
                    ++rowsWritten;
                }
                // PE 3663 (live-confirmed 2026-11-14): the inventory screen and
                // the pickup "inventory full" check use a client copy of the
                // bag that is built from the SAVE at load as default + saved
                // expansion, and is not updated live. Raising the default
                // column while holding the expansion at 0 saved 0, so after a
                // reload the screen showed 88/50 and pickups failed. The
                // default stays vanilla; the extra slots go into the saved
                // expansion, and only the max is raised so the validator
                // accepts that expansion.
                uint16_t finalD = s_origTableDef[row];
                uint16_t curD = 0;
                if (Read16(def + InvDefSlotsOff(), &curD) && curD != finalD &&
                    Write16(def + InvDefSlotsOff(), finalD))
                    any = true;
            }
            if (logTable)
                LOG("inventory: slot table: %d/%u row(s) changed, max=%u (default column kept vanilla).",
                    rowsWritten, static_cast<unsigned>(count),
                    static_cast<unsigned>(targetM));
            return any;
        }
    }

    namespace
    {
        // The InventoryInfo table global, once its rows are loaded (the getter
        // is unnamed on 3840, so it is recognised by its first two row keys).
        // Quiet: called repeatedly while the game is still starting.
        uintptr_t LoadedInventoryTable()
        {
            if (g_invTableGlobal) return g_invTableGlobal;
            for (const auto& tn : g_tableNames3663)
            {
                char k0[16]{}, k1[16]{};
                if (RowKeyForIndex(tn.global, 0, k0, sizeof(k0)) && strcmp(k0, "Money") == 0 &&
                    RowKeyForIndex(tn.global, 1, k1, sizeof(k1)) && strcmp(k1, "Character") == 0)
                    return tn.global;
            }
            return 0;
        }

        // Every row's def resident: the vanilla values are captured from these.
        bool AllRowsLoaded(uintptr_t tableGlobal)
        {
            uintptr_t table = 0;
            uint32_t count = 0;
            if (!ReadPtr(tableGlobal, &table) || table < kMinPointer ||
                !Read32(table + core::GetTableCountOffset(), &count) || !count || count > 4096)
                return false;
            for (uint32_t row = 0; row < count; ++row)
            {
                uintptr_t def = 0;
                if (!DefForRow(tableGlobal, static_cast<uint16_t>(row), &def)) return false;
            }
            return true;
        }

        // A save that loads while the table still says 240 builds the
        // inventory screen with 240. The game-thread tick only runs once the
        // character exists - too late - so raise the table's max from startup
        // until then. Table data only; bags are still handled by the tick.
        void EarlySlotTableWorker()
        {
            bool logged = false;
            while (!bg::Stopping() && !Player::Ready())
            {
                const State& st = State::Get();
                if (st.invSlotSize)
                {
                    const uintptr_t g = LoadedInventoryTable();
                    if (g && AllRowsLoaded(g) && !bg::Stopping())
                    {
                        g_invTableGlobal = g;
                        const int v = st.invSlotSizeVal < 1 ? 1 : st.invSlotSizeVal > 700 ? 700 : st.invSlotSizeVal;
                        SetAllTableMaxSlots(true, static_cast<uint16_t>(v));
                        g_slotApplied = true;
                        g_slotAppliedVal = v;
                        if (!logged)
                        {
                            logged = true;
                            LOG_OK("inventory: slot table raised to %d before the world loaded.", v);
                        }
                    }
                }
                Sleep(100);
            }
        }
    }

    bool Inventory::SetAllSlotSizes(bool enable, int value)
    {
        if (value < 1) value = 1;
        if (value > 700) value = 700;
        const uint16_t v = static_cast<uint16_t>(value);

        bool any = false;
        if (SetAllTableMaxSlots(enable, v)) any = true; // Sets InventoryInfo table denominator so UI renders 700!
        memset(g_needBuild, 0, sizeof(g_needBuild));
        g_overSeen = 0;
        g_overBuild.clear();
        const uintptr_t ch = CurrentHolder();
        const uintptr_t sh = ServerHolder();
        if (ApplySlotCapToHolder(ch, enable, v)) any = true;
        if (sh != ch && ApplySlotCapToHolder(sh, enable, v)) any = true;
        if (HolderLooksValid(ch))
        {
            memcpy(g_typeNeedCap, g_needBuild, sizeof(g_typeNeedCap));
            {
                std::lock_guard<std::mutex> lk(g_overCapMutex);
                strncpy_s(g_overCapList, g_overBuild.c_str(), _TRUNCATE);
            }
            // Second pass: table rows follow what the storages now need.
            SetAllTableMaxSlots(enable, v);
        }

        // Restores are one-shot: once every live bucket has been put back,
        // the captures have served their purpose, and holding them would only
        // let a recycled address hand a stale expansion to a later load.
        if (!enable && any && g_capLockInit)
        {
            EnterCriticalSection(&g_capLock);
            g_origBucketCap.clear();
            LeaveCriticalSection(&g_capLock);
        }
        return any;
    }

    namespace
    {
        void RunPendingAdd(); // defined below, with the add-item path

        struct TrackedItemState
        {
            uint16_t typeId = 0;
            int64_t  qty = 0;
            char     name[64]{};
            char     key[64]{};
            char     icon[96]{};
        };
        void TrackInventoryChanges()
        {
            static InventoryScan scan{};
            static std::map<uint16_t, int64_t> previous, current;
            static uintptr_t previousHolder = 0, previousWorld = 0;
            static bool initialized = false;
            static bool comparing = false;
            static std::map<uint16_t, int64_t>::const_iterator compareAt;
            static ULONGLONG nextLap = 0;
            if (!Player::Ready()) { scan = {}; current.clear(); initialized = comparing = false; return; }
            if (Inventory::IsTransactionActive()) return;
            const ULONGLONG now = GetTickCount64();
            if (now < nextLap) return;
            const uintptr_t holder = CurrentHolder();
            const uintptr_t world = Player::GetControlledOwner();
            const uint64_t mutation = g_inventoryMutation.load(std::memory_order_acquire);
            if (holder != previousHolder || world != previousWorld)
            {
                previousHolder = holder; previousWorld = world;
                initialized = comparing = false; previous.clear(); current.clear(); scan = {};
            }
            if (!comparing)
            {
                if (!scan.Bind(holder, SlotStride(), mutation)) { scan = {}; current.clear(); return; }
                const auto result = scan.Slice([&](uintptr_t slot) {
                    uint16_t tid = 0;
                    int64_t qty = 0;
                    if (!Read16(slot + kOff_InvSlot_TypeId, &tid)) return false;
                    if (!tid || tid == kInvSlot_EmptyType) return true;
                    if (!Read64(slot + kOff_InvSlot_Quantity, &qty)) return false;
                    if (qty > 0)
                    {
                        auto& total = current[tid];
                        if (qty > INT64_MAX - total) return false;
                        total += qty;
                    }
                    return true;
                }, [](const InventoryScan&) { return true; });
                if (result == InventoryScan::Result::Invalid || Inventory::IsTransactionActive() ||
                    !scan.Bind(CurrentHolder(), SlotStride(), g_inventoryMutation.load(std::memory_order_acquire)))
                {
                    scan = {}; current.clear(); return;
                }
                if (result != InventoryScan::Result::Complete) return;
                compareAt = previous.cbegin();
                comparing = true;
            }
            // Resolve names only for actual losses, never every item each lap.
            // Bound final comparison too; one history-file update per visit.
            unsigned compared = 0;
            if (initialized) while (compareAt != previous.cend() && compared++ < 32)
            {
                const auto old = *compareAt++;
                const auto it = current.find(old.first);
                const int64_t qty = it == current.end() ? 0 : it->second;
                if (qty < old.second && !Equipment::IsItemEquippedOnAnyCharacter(old.first))
                {
                    TrackedItemState info{};
                    DisplayNameForType(old.first, info.name, sizeof(info.name));
                    KeyForType(old.first, info.key, sizeof(info.key));
                    IconForType(old.first, info.icon, sizeof(info.icon));
                    Inventory::RecordLostItem(old.first, old.second - qty, info.name, info.key, info.icon, "Sold / Discarded");
                    break;
                }
            }
            if (initialized && compareAt != previous.cend()) return;
            previous.swap(current); current.clear(); initialized = true;
            comparing = false; scan = {}; nextLap = now + 3000;
        }

        void RepairInventorySlice()
        {
            static InventoryScan scan{};
            static uint16_t occupied = 0;
            static bool server = false;
            static ULONGLONG nextLap = 0;
            const ULONGLONG now = GetTickCount64();
            if (now < nextLap || Inventory::IsTransactionActive()) return;
            const uintptr_t holder = server ? ServerHolder() : CurrentHolder();
            const uint64_t mutation = g_inventoryMutation.load(std::memory_order_acquire);
            if (!scan.Bind(holder, SlotStride(), mutation))
            {
                scan = {}; occupied = 0;
                if (!holder) { server = !server; nextLap = now + 1000; }
                return;
            }
            const auto result = scan.Slice([&](uintptr_t slot) {
                uint16_t tid = 0; int64_t qty = 0;
                if (!Read16(slot + kOff_InvSlot_TypeId, &tid)) return false;
                if (!tid || tid == kInvSlot_EmptyType) return true;
                if (!Read64(slot + kOff_InvSlot_Quantity, &qty)) return false;
                if (qty > 0) ++occupied;
                return true;
            }, [&](const InventoryScan& finished) {
                uint16_t used = 0;
                if (Inventory::IsTransactionActive() || mutation != g_inventoryMutation.load(std::memory_order_acquire) ||
                    !scan.Bind(server ? ServerHolder() : CurrentHolder(), SlotStride(), g_inventoryMutation.load(std::memory_order_acquire)) ||
                    !finished.BucketCurrent() ||
                    !Read16(finished.bucket + kOff_InvBucket_UsedSlots, &used)) return false;
                if (occupied < used) Write16(finished.bucket + kOff_InvBucket_UsedSlots, occupied);
                occupied = 0;
                return true;
            });
            if (result != InventoryScan::Result::Pending)
            {
                scan = {}; occupied = 0;
                if (result == InventoryScan::Result::Complete) { server = !server; nextLap = now + 1000; }
            }
        }
    }

    static void InventoryTickTracker()
    {
        __try
        {
            // Real-time tracker for items sold, discarded, or removed
            if (Player::Ready())
            {
                static ULONGLONG s_lastTrack = 0;
                const ULONGLONG now = GetTickCount64();
                if (now - s_lastTrack >= 50)
                {
                    s_lastTrack = now;
                    TrackInventoryChanges();
                }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    // "Money In One Slot" (PE 3850, live 2026-11-30): copper's stack max
    // (100000) makes the bag screen count a big balance as one tile per 1000
    // silver. The option owns copper's max: it captures the vanilla value
    // itself and Max Stack Size skips the copper row, so the two never
    // capture or restore each other's value.
    constexpr int64_t kMoneyOneStackMax = 999999999999LL;
    int64_t g_moneyOrigMax = 0; // vanilla copper max, 0 = not captured

    static void ApplyMoneyOneStack(bool enable)
    {
        const uint16_t moneyTid = Inventory::FindTypeIdByKey("Money_Copper");
        uintptr_t moneyDef = 0;
        int64_t curMax = 0;
        if (!moneyTid || !DefForRow(g_itemTableGlobal, moneyTid, &moneyDef) ||
            !Read64(moneyDef + kOff_ItemDef_MaxStackCount, &curMax)) return;
        if (!g_moneyOrigMax)
            // A core reload finds it already raised: the vanilla value is 100000 (PE 3850).
            g_moneyOrigMax = (curMax == kMoneyOneStackMax || curMax < 1) ? 100000 : curMax;
        const int64_t want = enable ? kMoneyOneStackMax : g_moneyOrigMax;
        if (curMax != want) Write64(moneyDef + kOff_ItemDef_MaxStackCount, static_cast<uint64_t>(want));
    }

    static void InventoryTickRepair()
    {
        __try
        {
            // Heal accounting in bounded slices; only lower used counts after a
            // complete bucket and unchanged holder/transaction epoch.
            if (Player::Ready())
            {
                static ULONGLONG s_lastRepair = 0;
                const ULONGLONG now = GetTickCount64();
                if (now - s_lastRepair >= 50)
                {
                    s_lastRepair = now;
                    RepairInventorySlice();
                    // Keep Money_Copper's max stack count raised and cap flag neutral so money never splits or drops (TU <= 1.18 only)
                    if (core::GetGameVersion().revision >= 3800)
                    {
                        static ULONGLONG lastMoneyMax = 0;
                        if (now - lastMoneyMax >= 2000)
                        {
                            lastMoneyMax = now;
                            ApplyMoneyOneStack(State::Get().moneyOneStack);
                        }
                    }
                    if (core::GetGameVersion().revision < 2625)
                    {
                        static ULONGLONG lastLegacyMoney = 0;
                        if (now - lastLegacyMoney >= 2000)
                        {
                            lastLegacyMoney = now;
                            const uint16_t moneyTid = Inventory::FindTypeIdByKey("Money_Copper");
                            uintptr_t moneyDef = 0;
                            if (moneyTid != 0 && DefForRow(g_itemTableGlobal, moneyTid, &moneyDef))
                            {
                                Write64(moneyDef + kOff_ItemDef_MaxStackCount, 999999999999ULL);
                                Write8(moneyDef + kOff_ItemDef_ApplyMaxStackCap, 0);
                            }
                        }
                    }
                }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    // Defined in the scan section below: warms the parallel-copy cache.
    void PrimePackCopiesFromTick();
    namespace { void FlushPendingMirrorRows(); } // add-item rows that missed the crafting copy

    static void InventoryTickStackSlots()
    {
        __try
        {
            const State& st = State::Get();
            if (st.invStackSize && Player::Ready())
            {
                if (!g_stackApplied || g_stackAppliedVal != st.invStackSizeVal)
                {
                    if (Inventory::SetAllMaxStackSizes(true, st.invStackSizeVal))
                    {
                        g_stackApplied    = true;
                        g_stackAppliedVal = st.invStackSizeVal;
                    }
                }
            }
            else if (g_stackApplied)
            {
                if (Inventory::SetAllMaxStackSizes(false, 0))
                    g_stackApplied = false;
            }

            // Keep the parallel-pack-copy cache warm so add-item never scans
            // on the game thread (frame drop fix).
            if (Player::Ready())
            {
                static ULONGLONG s_lastCopyPrime = 0;
                const ULONGLONG nowC = GetTickCount64();
                if (nowC - s_lastCopyPrime > 2000)
                {
                    s_lastCopyPrime = nowC;
                    PrimePackCopiesFromTick();
                }
                static ULONGLONG s_lastMirrorFlush = 0;
                if (nowC - s_lastMirrorFlush > 500)
                {
                    s_lastMirrorFlush = nowC;
                    FlushPendingMirrorRows();
                }
            }

            // Slot caps live on bucket objects that a save load destroys and rebuilds.
            // SetAllSlotSizes skips buckets that already match, so re-driving it costs a u16 read per bucket.
            if (st.invSlotSize && Player::Ready() && !g_commitActive.load(std::memory_order_acquire))
            {
                static ULONGLONG s_lastSlotTick = 0;
                const ULONGLONG now = GetTickCount64();
                if (now - s_lastSlotTick >= 1000)
                {
                    s_lastSlotTick = now;
                    if (Inventory::SetAllSlotSizes(true, st.invSlotSizeVal))
                    {
                        g_slotApplied    = true;
                        g_slotAppliedVal = st.invSlotSizeVal;
                    }
                }
            }
            else if (!st.invSlotSize && g_slotApplied) // only when switched off, not while the world loads
            {
                if (Inventory::SetAllSlotSizes(false, 0))
                    g_slotApplied = false;
            }
            else if (!st.invSlotSize && Player::Ready() && !g_commitActive.load(std::memory_order_acquire))
            {
                // Off: a storage must never sit below what it holds (a save
                // loaded over-full refuses pick-ups). Lift only, every 2 s.
                static ULONGLONG s_lastLift = 0;
                const ULONGLONG now = GetTickCount64();
                if (now - s_lastLift >= 2000)
                {
                    s_lastLift = now;
                    g_slotRaiseOnly = true;
                    Inventory::SetAllSlotSizes(false, 0);
                    g_slotRaiseOnly = false;
                }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

        // Called from the tick: if the cache is cold and we know the client
        // pack, start a background resolve. Never blocks.
        void PrimePackCopiesFromTick()
        {
            if (g_packCopyCount.load(std::memory_order_acquire) > 0) return;
            if (g_packCopiesBusy.load(std::memory_order_acquire)) return;
            const uintptr_t ch = CurrentHolder();
            if (ch < kMinPointer) return;
            uintptr_t cbk = 0; uint32_t cbn = 0;
            if (!ReadPtr(ch + kOff_InvHolder_Buckets, &cbk) || cbk < kMinPointer ||
                !Read32(ch + kOff_InvHolder_Count, &cbn) || !cbn || cbn >= 4096) return;
            for (uint32_t bi = 0; bi < cbn; ++bi)
            {
                uintptr_t b = 0; uint16_t t = 0;
                if (!ReadPtr(cbk + static_cast<uintptr_t>(bi) * 8, &b) || b < kMinPointer) continue;
                if (!Read16(b + kOff_InvBucket_Type, &t) || t != 1) continue;
                uintptr_t cslots = 0; uint16_t ccount = 0;
                if (ReadPtr(b + kOff_InvBucket_Slots, &cslots) && cslots >= kMinPointer &&
                    Read16(b + kOff_InvBucket_Count, &ccount) && ccount)
                {
                    const uint64_t gen = g_packCopiesGen.load(std::memory_order_acquire);
                    bg::Spawn([cslots, ccount, gen] { ResolvePackCopiesWorker(cslots, ccount, gen); });
                }
                break;
            }
        }

    bool Inventory::IsTransactionActive()
    {
        return g_commitActive.load(std::memory_order_acquire);
    }

        // --- Live-memory add watcher (pure reads, no hooks) ------------------
        // The game's own add funnel never passes through the two functions we
        // can hook on this TU, and hooking them crashed startup. So instead of
        // intercepting the call, WATCH ITS RESULT: the per-bucket registry
        // vector (*(bucket+0x28) -> +0x210 array / +0x218 count) grows by one
        // entry per real add, and the slot array grows with it. Polling both
        // and diffing names the exact bookkeeping our manual write skips.
        struct AddWatchState
        {
            uintptr_t holder = 0;
            uintptr_t bucket = 0;
            uintptr_t regArray = 0;
            uint32_t  regCount = 0;
            uint16_t  slotCount = 0;
            bool      primed = false;
        };
        void WatchGameAdds(const char* realm, uintptr_t holder)
        {
            static AddWatchState s_client{}, s_server{};
            static int s_dumps = 0;
            if (s_dumps >= 12 || holder < kMinPointer) return;
            AddWatchState& st = (realm[0] == 's') ? s_server : s_client;
            if (st.holder != holder)
            {
                st = {};
                st.holder = holder;
            }
            // Resolve the pack bucket (type 1 = Character) directly.
            uintptr_t buckets = 0; uint32_t n = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets) ||
                !Read32(holder + kOff_InvHolder_Count, &n) || !buckets || !n) return;
            uintptr_t packBucket = 0;
            for (uint32_t i = 0; i < n; ++i)
            {
                uintptr_t b = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(i) * 8, &b) || b < kMinPointer) continue;
                uint16_t t = 0;
                if (Read16(b + kOff_InvBucket_Type, &t) && t == 1) { packBucket = b; break; }
            }
            if (!packBucket) return;
            st.bucket = packBucket;

            uint16_t slots = 0;
            Read16(packBucket + kOff_InvBucket_Count, &slots);
            uintptr_t reg = 0, regArr = 0;
            uint32_t regCount = 0;
            if (ReadPtr(packBucket + 0x28, &reg) && reg >= kMinPointer)
            {
                ReadPtr(reg + 0x210, &regArr);
                Read32(reg + 0x218, &regCount);
            }
            if (!st.primed)
            {
                st.primed = true;
                st.slotCount = slots;
                st.regArray = regArr;
                st.regCount = regCount;

                return;
            }
            const bool grew = (slots > st.slotCount) || (regCount > st.regCount);
            if (!grew) { st.slotCount = slots; st.regCount = regCount; st.regArray = regArr; return; }

            ++s_dumps;


            st.slotCount = slots;
            st.regCount = regCount;
            st.regArray = regArr;
        }


    void Inventory::Tick()
    {
        static std::atomic_flag busy = ATOMIC_FLAG_INIT;
        if (busy.test_and_set(std::memory_order_acquire)) return;
        __try
        {
            // One SEH frame per feature. A recurring fault in any scan/helper
            // used to abort the whole impl every tick - live-caught on TU
            // 2.04.02: Add Item still ran (first in the impl) while Stack/Slot
            // Size silently stopped applying. Isolating the frames keeps the
            // other features alive and makes the broken one obvious in logs.
            __try { RunPendingAdd(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
            __try { HudMoneyTick(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
            __try { InventoryTickTracker(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
            // Live-memory add watcher: pure reads, catches the game's own adds
            // (buy/loot) so our manual write can replay their bookkeeping.
            __try
            {
                static ULONGLONG s_nextWatch = 0;
                const ULONGLONG nowW = GetTickCount64();
                if (nowW >= s_nextWatch)
                {
                    s_nextWatch = nowW + 250;
                    const uintptr_t ch = CurrentHolder();
                    if (ch) WatchGameAdds("client", ch);
                    const uintptr_t sh = ServerHolder();
                    if (sh && sh != ch) WatchGameAdds("server", sh);
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
            __try { InventoryTickRepair(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
            __try { InventoryTickStackSlots(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
            __try { FreeCraftTick(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        __finally { busy.clear(std::memory_order_release); }
    }
    namespace
    {
        // Write the quantity of the slot in the SERVER-authority holder that
        // mirrors a given client slot. The two holders are position-perfect
        // mirrors (same bucket index / slot index / typeId), so the fast path
        // is a direct [bucketIdx][slotIdx] hit, verified by typeId. If that
        // ever fails to line up, fall back to the unique slot in the server
        // holder with the same typeId AND the same pre-edit quantity (which
        // disambiguates one stack from another of the same item). Returns true
        // only when a matching server slot was actually written.
        bool WriteServerMirror(uint32_t bucketIdx, uint16_t slotIdx,
                               uint16_t typeId, int64_t oldQty, int64_t value)
        {
            uintptr_t sh = ServerHolder();
            if (!HolderLooksValid(sh))
            {
                Candidate snap[kMaxCandidates] = {};
                const int n = SnapshotCandidates(snap);
                const uintptr_t clientH = CurrentHolder();
                for (int i = 0; i < n; ++i)
                {
                    uintptr_t ch = snap[i].holder ? snap[i].holder : HolderForContainer(snap[i].container);
                    if (ch && ch != clientH && HolderLooksValid(ch))
                    {
                        sh = ch;
                        break;
                    }
                }
            }
            if (!HolderLooksValid(sh)) return false;

            uintptr_t buckets = 0;
            uint32_t  bcount  = 0;
            if (!ReadPtr(sh + kOff_InvHolder_Buckets, &buckets)) return false;
            if (!Read32(sh + kOff_InvHolder_Count, &bcount)) return false;
            if (buckets < kMinPointer || bcount == 0 || bcount > 4096) return false;

            // Fast path: the mirrored position.
            if (bucketIdx < bcount)
            {
                uintptr_t bucket = 0;
                if (ReadPtr(buckets + static_cast<uintptr_t>(bucketIdx) * 8, &bucket) && bucket >= kMinPointer)
                {
                    uintptr_t slots = 0;
                    uint16_t  scount = 0;
                    if (ReadPtr(bucket + kOff_InvBucket_Slots, &slots) && slots >= kMinPointer &&
                        Read16(bucket + kOff_InvBucket_Count, &scount) && slotIdx < scount)
                    {
                        const uintptr_t slot = slots + static_cast<uintptr_t>(slotIdx) * SlotStride();
                        uint16_t tid = 0;
                        if (Read16(slot + kOff_InvSlot_TypeId, &tid) && tid == typeId)
                            return Write64(slot + kOff_InvSlot_Quantity, value);
                    }
                }
            }

            // Fallback: unique (typeId, oldQty) match anywhere in the server holder.
            uintptr_t hitSlot = 0;
            int hits = 0;
            for (uint32_t b = 0; b < bcount && hits < 2; ++b)
            {
                uintptr_t bucket = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                if (bucket < kMinPointer) continue;
                uintptr_t slots = 0;
                uint16_t  scount = 0;
                if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) continue;
                if (!Read16(bucket + kOff_InvBucket_Count, &scount) || scount == 0 || scount > 8192) continue;
                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t slot = slots + static_cast<uintptr_t>(i) * SlotStride();
                    uint16_t tid = 0;
                    int64_t  q   = 0;
                    if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid != typeId) continue;
                    if (!Read64(slot + kOff_InvSlot_Quantity, &q) || q != oldQty) continue;
                    hitSlot = slot;
                    if (++hits >= 2) break; // ambiguous - give up rather than edit the wrong stack
                }
            }
            if (hits == 1 && hitSlot)
                return Write64(hitSlot + kOff_InvSlot_Quantity, value);
            return false;
        }

        // Address of the slot at (bucketIdx, slotIdx) in a holder, but only if
        // that slot's typeId equals wantType (pass kInvSlot_EmptyType to demand
        // an empty target, or a real typeId to demand a specific item). Returns
        // 0 if the position is out of range or the typeId doesn't match - the
        // two holders are position-perfect mirrors, so this doubles as the
        // "same slot in the other holder" lookup.
        uintptr_t SlotByPos(uintptr_t holder, uint32_t bucketIdx, uint16_t slotIdx,
                            uint16_t wantType)
        {
            if (!HolderLooksValid(holder)) return 0;
            uintptr_t buckets = 0;
            uint32_t  bcount  = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets)) return 0;
            if (!Read32(holder + kOff_InvHolder_Count, &bcount)) return 0;
            if (buckets < kMinPointer || bucketIdx >= bcount) return 0;
            uintptr_t bucket = 0;
            if (!ReadPtr(buckets + static_cast<uintptr_t>(bucketIdx) * 8, &bucket) ||
                bucket < kMinPointer) return 0;
            uintptr_t slots  = 0;
            uint16_t  scount = 0;
            if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) return 0;
            if (!Read16(bucket + kOff_InvBucket_Count, &scount) || slotIdx >= scount) return 0;
            const uintptr_t slot = slots + static_cast<uintptr_t>(slotIdx) * SlotStride();
            uint16_t tid = 0;
            if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid != wantType) return 0;
            return slot;
        }
    }

    bool Inventory::SetQuantity(int st, int cat, int idx, int64_t value)
    {
        Item* ip = ItemAt(st, cat, idx);
        if (!ip) return false;
        if (value < 0) value = 0;
        Item& it = *ip;

        // The client mirror (what the list is built from) must take the write.
        if (!Write64(it.slot + kOff_InvSlot_Quantity, value)) return false;
        g_inventoryMutation.fetch_add(1, std::memory_order_release);

        // ...and the server authority, or a per-frame reconcile reverts it.
        // Best-effort: if the server holder has not been captured yet (no
        // inventory transaction this session), the edit still shows but will
        // not persist - Persisted() lets the UI warn about that.
        WriteServerMirror(it.bucketIdx, it.slotIdx, it.typeId, it.qty, value);

        it.qty = value; // reflect immediately until next Refresh
        g_inventoryMutation.fetch_add(1, std::memory_order_release);
        return true;
    }

    bool Inventory::EditsPersist()
    {
        return HolderLooksValid(CurrentHolder()) || HolderLooksValid(ServerHolder());
    }

    // --- Bridges for the dye editor (dye.cpp) -------------------------------
    // Narrow re-exports of internals the dye module needs: item naming for its
    // equipped-slot list, and the character/realm plumbing for reaching each
    // realm's equip component (dual-realm, same rules as the add path - see
    // the comments on RealmFlagAddr / ServerHolder above).
    bool Inventory::NameForTypeId(uint16_t typeId, char* out, size_t n)
    {
        if (DisplayNameForType(typeId, out, n)) return true;
        char key[64]{ 0 };
        if (KeyForType(typeId, key, sizeof(key)))
        {
            Prettify(key, out, n);
            return true;
        }
        return false;
    }

    bool Inventory::IconForTypeId(uint16_t typeId, char* out, size_t n)
    {
        if (n) out[0] = 0;
        return IconForType(typeId, out, n);
    }

    // The two realms' player CHARACTERS. What this file calls a "container" is
    // the character actor itself - the engine's own inventory lookup is
    // *(*(actor + 0x68) + 0xB8) (IDB sub_1CDE460), the very walk
    // HolderForContainer already does - so these are the same objects the
    // holder plumbing above resolves, handed over one step earlier. dye.cpp
    // needs the actor rather than the holder because equipment does not live
    // in a holder at all (see the dye note in offsets.h).
    uintptr_t Inventory::ClientCharacterAddr()
    {
        // Prioritize the live controlled player
        const uintptr_t liveOwner = Player::GetControlledOwner();
        if (liveOwner >= kMinPointer && IsLiveCharacter(liveOwner))
            return liveOwner;

        const uintptr_t c = ResolveClientContainer();
        return IsLiveCharacter(c) ? c : 0;
    }

    uintptr_t Inventory::ServerCharacterAddr()
    {
        ServerHolder(); // resolves/re-validates g_serverContainer as a side effect
        const uintptr_t c = g_serverContainer.load(std::memory_order_acquire);
        return IsLiveCharacter(c) ? c : 0;
    }

    // Identify character identity from a raw EQUIP COMPONENT's equipped items.
    // 0 = Kliff / Default, 1 = Damiane, 2 = Oongka, -1 = unrecognized.
    // Split out from IdentifyCharacterFromEquip below so the LIVE render
    // component (the equip-batch hook's capture, which has no container to
    // walk from) can be identified too - that is what makes
    // ActivePlayerCharacterIdx() correct in Chapter 4: Royal Oath /
    // OneHandRapier on the live component is the one Damiane signal that does
    // not depend on any container walk succeeding. The shared table validator
    // keeps identity and both editors on the same descriptor and stride.
    // NOTE: named ...CharacterIdentity (not ...CharacterComp) so it can never
    // collide with the Inventory::IdentifyCharacterFromComp re-export below -
    // an unqualified call inside that member would otherwise resolve to the
    // member itself and recurse forever.
    // TU 2.04: the characterinfo resolver is virtualized, so no code references its
    // name. Its global sits among the other table globals and is recognized by data:
    // row 0's key is "Kliff". Rows load with the world, hence the throttled retry.
    static uintptr_t ResolveCharacterTable()
    {
        if (g_characterTableGlobal) return g_characterTableGlobal;
        static ULONGLONG s_lastTry = 0;
        const ULONGLONG now = GetTickCount64();
        if (!g_itemTableGlobal || now - s_lastTry < 2000) return 0;
        s_lastTry = now;
        for (uintptr_t g = g_itemTableGlobal - 0x400; g <= g_itemTableGlobal + 0x400; g += 8)
        {
            uintptr_t table = 0, defs = 0, def = 0, key = 0, text = 0;
            uint32_t count = 0;
            char name[8]{};
            if (ReadPtr(g, &table) && table >= kMinPointer &&
                Read32(table + core::GetTableCountOffset(), &count) && count > 0 && count <= 65536 &&
                ReadPtr(table + core::GetTableRowsOffset(), &defs) && defs >= kMinPointer &&
                ReadPtr(defs + core::GetTableRowDefOffset(), &def) && def >= kMinPointer &&
                ReadPtr(KeyField(defs, 0, def, 0), &key) && key >= kMinPointer &&
                ReadPtr(key, &text) && text >= kMinPointer &&
                ReadCString(text, name, sizeof(name)) && strcmp(name, "Kliff") == 0)
            {
                g_characterTableGlobal = g;
                LOG_OK("inventory: table 'characterinfo' resolved by row data -> %p", reinterpret_cast<void*>(g));
                return g;
            }
        }
        return 0;
    }

    static int IdentifyCharacterIdentity(uintptr_t comp)
    {
        const EquipTableDesc table = ReadNativeEquipmentTable(comp);
        if (!table.valid) return -1;

        __try
        {
            // Self-validating back-reference (comp+0x08 -> owning actor)
            uintptr_t owner = 0;
            if (!ReadPtr(comp + kOff_EquipComp_Owner, &owner) || owner < kMinPointer) return -1;

            if (core::GetGameVersion().revision >= 3400)
                return ReadNativeCharacterIdentity(owner, ResolveCharacterTable(), 0);
            if (core::GetGameVersion().revision >= 2800)
                return ReadNativeCharacterIdentity(owner, g_characterTableGlobal);

            // TU 2.02 owner+50 is an entity ID, not a party index. A nested
            // subcontainer's coincidental 1..3 must not override its gear identity.
            uint32_t pIdx = 0;
            if (core::GetGameVersion().revision < 2800 &&
                Read32(owner + kOff_Owner_PartyIndex, &pIdx) && pIdx >= 1 && pIdx <= 3)
                return static_cast<int>(pIdx - 1);

            uintptr_t nestedOwner = 0;
            if (core::GetGameVersion().revision < 2800 &&
                ReadPtr(owner + kOff_Owner_Actor, &nestedOwner) && nestedOwner >= kMinPointer)
            {
                if (Read32(nestedOwner + kOff_Owner_PartyIndex, &pIdx) && pIdx >= 1 && pIdx <= 3)
                    return static_cast<int>(pIdx - 1);
            }

            // Never infer identity from Player's cache: Player calls this while
            // discovering those very handles, and old aliases survive reloads.
            const uintptr_t array = table.array;
            const uint32_t count = table.count;
            const uintptr_t stride = table.stride;

            auto ContainsCi = [](const char* haystack, const char* needle) -> bool {
                if (!haystack || !needle || !*needle) return false;
                const size_t nlen = strlen(needle);
                for (; *haystack; ++haystack)
                {
                    if (_strnicmp(haystack, needle, nlen) == 0)
                        return true;
                }
                return false;
            };

            // Mount gear must not provide a protagonist identity.
            for (uint32_t i = 0; i < count; ++i)
            {
                const uintptr_t entry = array + static_cast<uintptr_t>(i) * stride;
                uint16_t tid = 0;
                if (!Read16(entry + kOff_InvSlot_TypeId, &tid) || tid == kInvSlot_EmptyType || tid == 0) continue;
                char key[96] = "";
                if (KeyForType(tid, key, sizeof(key)) && key[0] != 0)
                {
                    if (ContainsCi(key, "Chamfron") || ContainsCi(key, "Champron") ||
                        ContainsCi(key, "Barding") || ContainsCi(key, "Saddle") ||
                        ContainsCi(key, "Stirrup") || ContainsCi(key, "Exclaire"))
                        return -1;
                }
            }

            for (uint32_t i = 0; i < count; ++i)
            {
                const uintptr_t entry = array + static_cast<uintptr_t>(i) * stride;
                uint16_t tid = 0;
                if (!Read16(entry + kOff_InvSlot_TypeId, &tid) || tid == kInvSlot_EmptyType || tid == 0) continue;

                // Direct TypeID recognition (fast, zero memory overhead)
                // Damiane (1): Demian_OneHandRapier (200901 / row 6142), Royal Oath (53935), Demenissian Hero's Musket (6324), White Wind Rapier (6382), rapier line
                if (tid == 6142 || tid == 53935 || tid == 6324 || tid == 6382 || tid == 6041 || tid == 5306 || tid == 5300 ||
                    tid == 5297 || tid == 5277 || tid == 3463 || (tid >= 5450 && tid <= 5468) ||
                    (tid >= 5270 && tid <= 5310) || (tid >= 6320 && tid <= 6330) || (tid >= 6380 && tid <= 6390))
                    return 1;
                // Oongka (2)
                if (tid == 6560 || tid == 6042 || tid == 6305 || (tid >= 6550 && tid <= 6570) ||
                    tid == 6636 || (tid >= 6630 && tid <= 6645) ||
                    tid == 2299 || tid == 3740 || (tid >= 3762 && tid <= 3777) ||
                    (tid >= 1090 && tid <= 1094) || tid == 1390)
                    return 2;
                // Kliff (0)
                if (tid == 6303 || tid == 6040 || (tid >= 5330 && tid <= 5350))
                    return 0;

                char key[96] = "";
                const bool hasKey = KeyForType(tid, key, sizeof(key)) && key[0] != 0;
                char locName[96] = "";
                const bool hasName = Inventory::NameForTypeId(tid, locName, sizeof(locName)) && locName[0] != 0;

                if (hasKey || hasName)
                {
                    // Damiane (1): Exclusive weapons, rapiers, Spencer, Dewhaven, Rivenheim, Royal Oath
                    if (ContainsCi(key, "Damian") || ContainsCi(key, "Demian") || ContainsCi(key, "Demeniss") ||
                        ContainsCi(key, "OneHandRapier") || ContainsCi(key, "Rapier") ||
                        ContainsCi(key, "RoyalOath") || ContainsCi(key, "Royal_Oath") ||
                        ContainsCi(key, "Spencer") || ContainsCi(key, "Dewhaven") ||
                        ContainsCi(key, "WhiteWind") || ContainsCi(key, "White_Wind") ||
                        ContainsCi(key, "Rivenheim") ||
                        ContainsCi(key, "Hwando") || ContainsCi(key, "DualBlade") ||
                        ContainsCi(locName, "Damiane") || ContainsCi(locName, "Demian") ||
                        ContainsCi(locName, "Spencer") || ContainsCi(locName, "Dewhaven"))
                        return 1; // Damiane

                    // Oongka (2): Exclusive Oongka armor sets, Tynion, Valortread, Belkandor, Ashen Wolf, Brass Warden, Kuku Rocket
                    if (ContainsCi(key, "Oongka") || ContainsCi(key, "OOngka") || ContainsCi(key, "Tynion") ||
                        ContainsCi(key, "Rocket_BackPack") || ContainsCi(key, "Rocket_Helm") ||
                        ContainsCi(key, "Valortread") || ContainsCi(key, "Belkandor") ||
                        ContainsCi(key, "Ashen_Wolf") || ContainsCi(key, "AshenWolf") ||
                        ContainsCi(key, "Brass_Warden") || ContainsCi(key, "BrassWarden") ||
                        ContainsCi(key, "Item_Fist_Oongka") || ContainsCi(key, "Dev_Red_Dragon_Oongka") ||
                        ContainsCi(key, "GiantHammer") || ContainsCi(key, "Giant_Hammer") ||
                        ContainsCi(key, "HeavyPlate") || ContainsCi(key, "HeavyArmor") ||
                        ContainsCi(key, "OOngka_Daeil_Band") || ContainsCi(locName, "Oongka"))
                        return 2; // Oongka

                    // Kliff (0): Darkness King, Balgran, Aeserion, Fated Shadow, Drake Shield, Icewing, Longsword
                    if (ContainsCi(key, "Kliff") || ContainsCi(key, "DarknessKing") || ContainsCi(key, "Darkness_King") ||
                        ContainsCi(key, "Balgran") || ContainsCi(key, "Aeserion") ||
                        ContainsCi(key, "FatedShadow") || ContainsCi(key, "Fated_Shadow") ||
                        ContainsCi(key, "DrakeShield") || ContainsCi(key, "Drake_Shield") ||
                        ContainsCi(key, "Icewing") || ContainsCi(key, "OneHandSword") ||
                        ContainsCi(key, "OneHandShield") || ContainsCi(key, "OneHandBow") ||
                        ContainsCi(locName, "Kliff"))
                        return 0; // Kliff
                }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return -1;
        }

        return -1;
    }

    // Container/Actor/Owner-level wrapper: walk to the equip component and identify.
    int Inventory::IdentifyCharacterFromEquip(uintptr_t container)
    {
        if (container < kMinPointer) return -1;

        // 1. Authoritative party index on container
        uint32_t partyIdx = 0;
        if (core::GetGameVersion().revision < 2800 &&
            Read32(container + kOff_Owner_PartyIndex, &partyIdx) && partyIdx >= 1 && partyIdx <= 3)
            return static_cast<int>(partyIdx - 1);

        uintptr_t nestedOwner = 0;
        if (core::GetGameVersion().revision < 2800 &&
            ReadPtr(container + kOff_Owner_Actor, &nestedOwner) && nestedOwner >= kMinPointer)
        {
            if (Read32(nestedOwner + kOff_Owner_PartyIndex, &partyIdx) && partyIdx >= 1 && partyIdx <= 3)
                return static_cast<int>(partyIdx - 1);
        }

        // A raw component is accepted only after the shared table validator.
        const int directId = IdentifyCharacterIdentity(container);
        if (directId >= 0) return directId;

        uintptr_t sub = 0, comp = 0;

        // Direct component on actor: actor + 0x38
        if (ReadPtr(container + 0x38, &comp) && comp >= kMinPointer)
        {
            const int id = IdentifyCharacterIdentity(comp);
            if (id >= 0) return id;
        }

        uintptr_t nestedActor = 0;
        if (ReadPtr(container + kOff_Owner_Actor, &nestedActor) && nestedActor >= kMinPointer)
        {
            if (ReadPtr(nestedActor + 0x38, &comp) && comp >= kMinPointer)
            {
                const int id = IdentifyCharacterIdentity(comp);
                if (id >= 0) return id;
            }
        }

        // 1. Direct Actor container: actor + 0x68 -> sub, sub + 0x38 / 0x168 -> comp
        if (ReadPtr(container + kOff_Container_Sub, &sub) && sub >= kMinPointer)
        {
            if (ReadPtr(sub + kOff_Sub_EquipComp, &comp) && comp >= kMinPointer)
            {
                const int id = IdentifyCharacterIdentity(comp);
                if (id >= 0) return id;
            }
            if (ReadPtr(sub + 0x168, &comp) && comp >= kMinPointer)
            {
                const int id = IdentifyCharacterIdentity(comp);
                if (id >= 0) return id;
            }
        }

        // 2. Owner entity: owner + 0x68 -> actor, actor + 0x68 -> sub, sub + 0x38 / 0x168 -> comp
        if (nestedActor >= kMinPointer)
        {
            if (ReadPtr(nestedActor + kOff_Container_Sub, &sub) && sub >= kMinPointer)
            {
                if (ReadPtr(sub + kOff_Sub_EquipComp, &comp) && comp >= kMinPointer)
                {
                    const int id = IdentifyCharacterIdentity(comp);
                    if (id >= 0) return id;
                }
                if (ReadPtr(sub + 0x168, &comp) && comp >= kMinPointer)
                {
                    const int id = IdentifyCharacterIdentity(comp);
                    if (id >= 0) return id;
                }
            }
        }

        return -1;
    }

    uintptr_t Inventory::FindEquipComp(uintptr_t entity)
    {
        if (entity < kMinPointer) return 0;
        uintptr_t comp = 0;
        if (ReadPtr(entity + 0x38, &comp) && comp >= kMinPointer && IdentifyCharacterIdentity(comp) >= 0)
            return comp;

        uintptr_t sub = 0;
        if (ReadPtr(entity + kOff_Container_Sub, &sub) && sub >= kMinPointer)
        {
            if (ReadPtr(sub + kOff_Sub_EquipComp, &comp) && comp >= kMinPointer)
                return comp;
            if (ReadPtr(sub + 0x168, &comp) && comp >= kMinPointer)
                return comp;
        }
        uintptr_t nestedActor = 0;
        if (ReadPtr(entity + kOff_Owner_Actor, &nestedActor) && nestedActor >= kMinPointer)
        {
            if (ReadPtr(nestedActor + 0x38, &comp) && comp >= kMinPointer && IdentifyCharacterIdentity(comp) >= 0)
                return comp;
            if (ReadPtr(nestedActor + kOff_Container_Sub, &sub) && sub >= kMinPointer)
            {
                if (ReadPtr(sub + kOff_Sub_EquipComp, &comp) && comp >= kMinPointer)
                    return comp;
                if (ReadPtr(sub + 0x168, &comp) && comp >= kMinPointer)
                    return comp;
            }
        }
        return 0;
    }

    int Inventory::IdentifyCharacterFromComp(uintptr_t comp)
    {
        return IdentifyCharacterIdentity(comp);
    }

    // Identity of the LIVE on-screen protagonist (-1 = unknown). The client
    // container leads; when its walk fails or carries no recognizable gear,
    // the render component captured by the equip-batch hook is scanned - the
    // game updates that component on every dress-up, so while playing Damiane
    // it holds her weapons even if nothing on the container side cooperates.
    static int LiveCharacterIdentity()
    {
        const uintptr_t clientC = Inventory::ClientCharacterAddr();
        if (clientC)
        {
            const int ident = Inventory::IdentifyCharacterFromEquip(clientC);
            if (ident >= 0) return ident;
        }
        const uintptr_t liveComp = Dye::HookedClientComp();
        uintptr_t owner = 0;
        if (liveComp && clientC && ReadPtr(liveComp + kOff_EquipComp_Owner, &owner) && owner == clientC)
        {
            const int ident = IdentifyCharacterIdentity(liveComp);
            if (ident >= 0) return ident;
        }
        return -1;
    }

    // Every container that positively identifies as `index`, most-trusted
    // first: the live client container leads ONLY when its equipped gear
    // really belongs to this character. The old behaviour handed it out for
    // Kliff unconditionally, so while playing Damiane in Chapter 4 Kliff's
    // editor silently received HER container - the root cause of Kliff's menu
    // showing her equipment and of her dyes landing on his slot. Everything
    // after the live container is identified by equipped-gear signature
    // before it may represent the character. Used by CharacterAddr and by the
    // per-character multi-copy syncs, which must never touch another
    // character's containers again.
    int Inventory::CharacterAddrs(int index, uintptr_t* out, int maxCount)
    {
        if (index < 0 || index > 2 || !out || maxCount <= 0) return 0;
        int n = 0;

        auto addMatch = [&](uintptr_t c) {
            if (c < kMinPointer) return;
            for (int i = 0; i < n; ++i)
                if (out[i] == c) return;
            if (n < maxCount) out[n++] = c;
        };

        const uintptr_t clientC = ResolveClientContainer();
        if (clientC && IdentifyCharacterFromEquip(clientC) == index)
            addMatch(clientC);

        // 1. Direct party actor and owner for this character
        const uintptr_t act = Player::GetActor(index);
        if (act) addMatch(act);
        const uintptr_t own = Player::GetOwner(index);
        if (own) addMatch(own);

        // Candidate containers from genuine character sources (includes server containers)
        uintptr_t candidates[64] = {};
        int candCount = 0;

        auto addCand = [&](uintptr_t c) {
            if (c < kMinPointer || c == clientC) return;
            for (int i = 0; i < candCount; ++i)
                if (candidates[i] == c) return;
            if (candCount < 64) candidates[candCount++] = c;
        };

        // 2. Filtered CharacterManager list scan (only entities with matching PartyIndex)
        const uintptr_t charMgrGlobal = Player::GetCharMgrGlobal();
        if (charMgrGlobal >= kMinPointer)
        {
            uintptr_t p = 0, mgr = 0, data = 0;
            if (ReadPtr(charMgrGlobal, &p) && p >= kMinPointer &&
                ReadPtr(p, &mgr) && mgr >= kMinPointer)
            {
                uint32_t cCount = 0;
                // Layout: data at +0xB8, count at +0xC0 (authoritative on TU 2.00 & TU 2.01 per Cheat Engine Table v5.0)
                if (ReadPtr(mgr + kOff_CharMgr_ListData, &data) && data >= kMinPointer &&
                    Read32(mgr + kOff_CharMgr_ListCount, &cCount) && cCount > 0 && cCount <= kCharList_MaxCount)
                {
                    for (uint32_t i = 0; i < cCount; ++i)
                    {
                        uintptr_t candOwner = 0;
                        if (ReadPtr(data + static_cast<uintptr_t>(i) * 8, &candOwner) && candOwner >= kMinPointer)
                        {
                            uint32_t pIdx = 0;
                            if (Read32(candOwner + kOff_Owner_PartyIndex, &pIdx) && pIdx == static_cast<uint32_t>(index + 1))
                            {
                                addCand(candOwner);
                                uintptr_t candAct = 0;
                                if (ReadPtr(candOwner + kOff_Owner_Actor, &candAct) && candAct >= kMinPointer)
                                    addCand(candAct);
                            }
                        }
                    }
                }
            }
        }

        // 3. Commit-hook snapshot candidates (FALLBACK only)
        Candidate snap[kMaxCandidates] = {};
        const int snapN = SnapshotCandidates(snap);
        for (int i = 0; i < snapN; ++i)
        {
            // Offscreen data comes from current manager/profile roots, never a
            // merely readable capture left behind by a previous save.
            if (IsLiveCharacter(snap[i].container) &&
                HolderForContainer(snap[i].container) == snap[i].holder)
                addCand(snap[i].container);
        }

        // Accept only candidates whose equipped gear identifies as `index`
        for (int i = 0; i < candCount; ++i)
        {
            if (IdentifyCharacterFromEquip(candidates[i]) == index)
                addMatch(candidates[i]);
        }

        return n;
    }

    uintptr_t Inventory::CharacterAddr(int index)
    {
        if (index < 0 || index > 2) return 0;

        // For companion indices (1 = Damiane, 2 = Oongka), prioritize live 3D actor if currently spawned
        if (index > 0 && index < 3)
        {
            const uintptr_t partyAct = Player::GetActor(index);
            if (partyAct >= kMinPointer)
            {
                return partyAct;
            }
            const uintptr_t partyOwn = Player::GetOwner(index);
            if (partyOwn >= kMinPointer)
            {
                return partyOwn;
            }
        }

        uintptr_t matches[16] = {};
        const int n = CharacterAddrs(index, matches, 16);
        if (n > 0)
        {
            return matches[0];
        }

        // Fallback: the tracked party actor or owner for a companion.
        if (index > 0 && index < 3)
        {
            const uintptr_t partyOwn = Player::GetOwner(index);
            if (partyOwn >= kMinPointer)
            {
                const int id = IdentifyCharacterFromEquip(partyOwn);
                if (id == index || id < 0) return partyOwn;
            }
        }

        return 0;
    }

    int Inventory::ActivePlayerCharacterIdx()
    {
        const int pIdx = Player::GetActiveCharacterIdx();
        if (pIdx >= 0 && pIdx <= 2)
            return pIdx;
        const int ident = LiveCharacterIdentity();
        if (ident >= 0) return ident;
        return -1; // Loading/unknown must not silently select Kliff.
    }

    bool Inventory::WriteRealmFlags(uintptr_t flagAddress, uint8_t value) { return WriteRealmFlagsImpl(flagAddress, value); }
    uintptr_t Inventory::RealmFlagAddress(uint8_t* outVal) { return RealmFlagAddr(outVal); }

    namespace
    {
        // --- Add item: the game's own create path (see offsets.h) ------------

        // The holder bucket this item belongs in, chosen the way the game
        // chooses it: the item def's own default storage vs bucket+0x10.
        uintptr_t BucketForItem(uintptr_t holder, uintptr_t def)
        {
            uint16_t want = 0;
            // TU 2.00.00 (PE rev >= 2625): BucketType confirmed at ItemDef+0x428
            // by binary analysis of InvHolderInsert (VA 0x142091150) and
            // InvCommitPlacement (VA 0x141DF9CF0) - both read def+0x428 then
            // compare with bucket+0x10. 225 hits across binary vs 7 for +0x420.
            // TU 1.17/1.18: BucketType at ItemDef+0x418 (game's own bucket lookup).
            // Legacy TU <= 1.16: +0x42 (66).
            const uintptr_t bucketOff = core::GetItemDefBucketTypeOffset();
            if (!Read16(def + bucketOff, &want) || want == 0 || want > 64)
            {
                if (!Read16(def + 66, &want) || want == 0 || want > 64)
                    want = 1; // Default to main bag storage (type 1 = Character)
            }

            uintptr_t buckets = 0;
            uint32_t  n = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets)) return 0;
            if (!Read32(holder + kOff_InvHolder_Count, &n) || !n || n > 4096) return 0;

            for (uint32_t i = 0; i < n; ++i)
            {
                uintptr_t b = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(i) * 8, &b)) break;
                if (b < kMinPointer) continue;
                uint16_t t = 0;
                if (Read16(b + kOff_InvBucket_Type, &t) && t == want) return b;
            }

            // Fallback: search for bucket with type == 1 (main bag)
            for (uint32_t i = 0; i < n; ++i)
            {
                uintptr_t b = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(i) * 8, &b)) break;
                if (b < kMinPointer) continue;
                uint16_t t = 0;
                if (Read16(b + kOff_InvBucket_Type, &t) && t == 1) return b;
            }

            // Fallback: return first valid bucket
            for (uint32_t i = 0; i < n; ++i)
            {
                uintptr_t b = 0;
                if (ReadPtr(buckets + static_cast<uintptr_t>(i) * 8, &b) && b >= kMinPointer) return b;
            }
            return 0;
        }

        // The instance-id allocator for a container. Every added item needs an
        // id from here: an item without one is what bricked a save under the
        // old fabricate-a-slot design, so callers MUST treat 0 as "refuse".
        uintptr_t IdAllocator(uintptr_t container)
        {
            uintptr_t tagObj = 0;
            if (!ReadPtr(container + kOff_Owner_TypeDesc, &tagObj) || tagObj < kMinPointer) return 0;
            uint8_t tag = 0;
            if (!Read8(tagObj + 1, &tag)) return 0;
            uintptr_t owner = container;
            if ((tag & 0xF7) != 0 &&
                (!ReadPtr(container + kOff_Owner_Possessor, &owner) || owner < kMinPointer))
                return 0;
            uintptr_t sub = 0, alloc = 0;
            if (!ReadPtr(owner + kOff_Container_Sub, &sub) || sub < kMinPointer) return 0;
            if (!ReadPtr(sub + kOff_Sub_IdAllocator, &alloc) || alloc < kMinPointer) return 0;
            return alloc;
        }

        bool IsWearableGear(const char* k)
        {
            if (!k || !k[0]) return false;
            if (strstr(k, "Money") || strstr(k, "Silver") || strstr(k, "Gold") ||
                strstr(k, "Pack") || strstr(k, "Chest") || strstr(k, "Reward") ||
                strstr(k, "Potion") || strstr(k, "Food") || strstr(k, "Material") ||
                strstr(k, "Stone") || strstr(k, "Ore") || strstr(k, "Herb") ||
                strstr(k, "Seed") || strstr(k, "Cell") || strstr(k, "Artifact") ||
                strstr(k, "Scroll") || strstr(k, "Book") || strstr(k, "Token") ||
                strstr(k, "Item_Skill") || strstr(k, "Ticket") || strstr(k, "Feed") ||
                strstr(k, "Meat") || strstr(k, "Fish") || strstr(k, "Dish") ||
                strstr(k, "Document") || strstr(k, "Notice") || strstr(k, "Letter") ||
                strstr(k, "Diary") || strstr(k, "Report") || strstr(k, "Recipe") ||
                strstr(k, "Key") || strstr(k, "Quest") || strstr(k, "Map") ||
                strstr(k, "Trade") || strstr(k, "Goods") || strstr(k, "Cargo") ||
                strstr(k, "Crate") || strstr(k, "Unpack") || strstr(k, "Prop") ||
                strstr(k, "Doll") || strstr(k, "Toy") || strstr(k, "Figurine") ||
                strstr(k, "Statue") || strstr(k, "Ceramic") || strstr(k, "Vase") ||
                strstr(k, "Jar") || strstr(k, "Goblet") || strstr(k, "Bowl") ||
                strstr(k, "Candelabra") || strstr(k, "Decor") || strstr(k, "Breakable"))
                return false;

            return (strstr(k, "Sword") || strstr(k, "Shield") || strstr(k, "Bow") ||
                    strstr(k, "Armor") || strstr(k, "Helm") || strstr(k, "Helmet") ||
                    strstr(k, "Cloak") || strstr(k, "Glove") || strstr(k, "Boot") ||
                    strstr(k, "Shoe") || strstr(k, "Ring") || strstr(k, "Necklace") ||
                    strstr(k, "Earring") || strstr(k, "Belt") || strstr(k, "Axe") ||
                    strstr(k, "Mace") || strstr(k, "Hammer") || strstr(k, "Spear") ||
                    strstr(k, "Dagger") || strstr(k, "Rapier") || strstr(k, "Barding") ||
                    strstr(k, "Saddle") || strstr(k, "Chamfron") || strstr(k, "Stirrup") ||
                    strstr(k, "Mask") || strstr(k, "Visione") || strstr(k, "Costume") ||
                    strstr(k, "Outfit") || strstr(k, "Headgear") || strstr(k, "Lantern") ||
                    strstr(k, "Weapon") || strstr(k, "Equip") || strstr(k, "Plate"));
        }

        // Build + plan + commit + free, with the realm already switched by the
        // caller. POD locals only: __try/__except is illegal in a function that
        // needs unwinding, which is also why the realm save/restore lives one
        // level up rather than in an RAII guard.



        int AddInRealm(uintptr_t holder, uintptr_t container, uintptr_t bucket,
                       uint16_t typeId, int64_t qty, int64_t id, uintptr_t def, const char* realm)
        {
            const bool tu204 = core::GetGameVersion().revision >= 3400;
            alignas(16) uint8_t itemVal[kItemVal_Size] = {}; // ZEROED: the ctor
            // leaves holes (+0x0C, +0x3A, +0x54, +0x8A..) that would otherwise
            // reach the live slot - the game only gets away with an
            // uninitialised buffer because it copy-constructs first.
            uintptr_t arr[2] = {};  // input vector {ptr, count@8, cap@12}
            uintptr_t out[3] = {};  // placement vector {ptr, count@8, cap@12}
            int err = 0;
            volatile int committed = 0;
            volatile int firstErr2 = 0;      // first failing commit's error code
            volatile uint32_t nPlaced = 0;   // placements the planner produced
            volatile bool built = false, planned = false, excepted = false;

            RepairUsedSlots(holder);

            // Auto-expand bucket if full so AddItem never fails due to full container
            uint16_t used = 0, maxS = 0;
            if (Read16(bucket + kOff_InvBucket_UsedSlots, &used) &&
                Read16(bucket + kOff_InvBucket_MaxSlots, &maxS))
            {
                if (used >= maxS && State::Get().invSlotSize)
                {
                    const uint16_t targetCap = (used + 64 > 700) ? 700 : static_cast<uint16_t>(used + 64);
                    ApplySlotCapToHolder(holder, true, targetCap);
                }
            }

            __try
            {
                if (oItemValueCtor)
                {
                    oItemValueCtor(itemVal, &typeId, qty);
                    built = true;
                    *reinterpret_cast<int64_t*>(itemVal + kOff_ItemVal_InstanceId) = id;
                    if (tu204) *reinterpret_cast<uint16_t*>(itemVal + kOff_ItemVal_Subtype) = 0;
                }
                else
                {
                    memset(itemVal, 0, sizeof(itemVal));
                    built = true;
                    *reinterpret_cast<int64_t*>(itemVal + kOff_ItemVal_InstanceId) = id;
                    *reinterpret_cast<uint16_t*>(itemVal + kOff_InvSlot_TypeId)   = typeId;
                    *reinterpret_cast<int64_t*>(itemVal + kOff_InvSlot_Quantity) = qty;
                    if (def)
                    {
                        uint16_t sub = 0;
                        if (Read16(def + 0x218, &sub))
                            *reinterpret_cast<uint16_t*>(itemVal + kOff_ItemVal_Subtype) = sub;
                        uint16_t maxD = 0;
                        if (Read16(def + core::GetItemDefMaxEnduranceOffset(), &maxD) && maxD > 0)
                        {
                            *reinterpret_cast<uint16_t*>(itemVal + 0x40) = maxD;
                            *reinterpret_cast<uint16_t*>(itemVal + 0x42) = maxD;
                        }
                        *reinterpret_cast<uint16_t*>(itemVal + 0xA0) = 1;
                    }
                }

                arr[0] = reinterpret_cast<uintptr_t>(itemVal);
                reinterpret_cast<uint32_t*>(arr)[2] = 1; // count
                reinterpret_cast<uint32_t*>(arr)[3] = 1; // capacity - MUST be set:
                // the planner deep-copies this vector, and an uninitialised
                // capacity corrupts the heap (a delayed, misleading crash).

                if (tu204)
                    oHolderInsert(reinterpret_cast<void*>(bucket), &err,
                                  reinterpret_cast<void*>(container), arr, 0, out, 0, 0, 1);
                else
                    oHolderInsert(reinterpret_cast<void*>(holder), &err,
                                  reinterpret_cast<void*>(container), arr, 0, out, 1, 1, 0);
                planned = true;

                if (err == 0)
                {
                    const uintptr_t p0 = out[0];
                    const uint32_t  n  = reinterpret_cast<uint32_t*>(out)[2];
                    nPlaced = n;
                    const uintptr_t placementStride = core::GetPlacementStride();
                    const uintptr_t slotIdxOffset   = core::GetPlacementSlotIdxOffset();
                    for (uint32_t i = 0; i < n && p0 >= kMinPointer; ++i)
                    {
                        const uintptr_t p = p0 + static_cast<uintptr_t>(i) * placementStride;
                        const uint16_t slotIdx =
                            *reinterpret_cast<uint16_t*>(p + slotIdxOffset);
                        int err2 = 0;
                        if (tu204 && oCommitBucket)
                        {
                            // PE 3840: the game's own per-placement bucket lookup + commit.
                            uint16_t key = kInvSlot_EmptyType;
                            const uint16_t* pk = oBucketOfType(reinterpret_cast<void*>(holder), &key,
                                                               *reinterpret_cast<uint16_t*>(p + 8), 0);
                            const uintptr_t b = BucketByType(holder, pk ? *pk : kInvSlot_EmptyType);
                            if (!b) { if (!firstErr2) firstErr2 = -2; continue; }
                            const uint8_t flag = oCommitFlag(reinterpret_cast<void*>(holder));
                            oCommitBucket(reinterpret_cast<void*>(b), &err2, reinterpret_cast<void*>(p), slotIdx, flag);
                            if (err2 == 0) ++committed;
                            else if (!firstErr2) firstErr2 = err2;
                            continue;
                        }
                        if (tu204)
                        {
                            oCommitPlacement4(reinterpret_cast<void*>(holder), &err2,
                                              reinterpret_cast<void*>(p), slotIdx);
                            if (err2 == 0) ++committed;
                            else if (!firstErr2) firstErr2 = err2;
                            continue;
                        }
                        struct DummyVec { void* ptr = nullptr; uint32_t count = 0; uint32_t cap = 0; };
                        DummyVec dummy1{}, dummy2{};
                        oCommitPlacement(reinterpret_cast<void*>(holder), &err2, nullptr,
                                         reinterpret_cast<void*>(p), slotIdx, 0, &dummy1, &dummy2);
                        if (err2 == 0)
                        {
                            ++committed;
                            uintptr_t slots = 0;
                            if (ReadPtr(bucket + kOff_InvBucket_Slots, &slots) && slots >= kMinPointer)
                            {
                                const uintptr_t committedSlot = slots + static_cast<uintptr_t>(slotIdx) * core::GetSlotStride();
                                Write16(committedSlot + 0xA0, 1);
                                Write64(committedSlot + 0x30, -1);
                                Write32(committedSlot + 0x8C, 0xFFFFFFFF);
                                uint16_t maxD = 1000;
                                if (def && Read16(def + 0x400, &maxD) && maxD > 0)
                                {
                                    Write16(committedSlot + 0x40, maxD);
                                    Write16(committedSlot + 0x42, maxD);
                                }
                                if (def)
                                {
                                    uint16_t sub = 0;
                                    if (Read16(def + 0x218, &sub))
                                        Write16(committedSlot + kOff_ItemVal_Subtype, sub);
                                }
                            }
                        }
                        else if (!firstErr2) firstErr2 = err2;
                    }
                }

                // Direct container placement fallback:
                // If the native planner failed (err != 0) or produced no placements, place directly into bucket's slots
                // Never on TU 2.04: a hand-placed slot skips the native bookkeeping.
                if (!tu204 && committed == 0 && bucket >= kMinPointer)
                {
                    uintptr_t slots = 0;
                    uint16_t scount = 0;
                    if (ReadPtr(bucket + kOff_InvBucket_Slots, &slots) && slots >= kMinPointer &&
                        Read16(bucket + kOff_InvBucket_Count, &scount) && scount > 0)
                    {
                        const uintptr_t stride = SlotStride();
                        bool stacked = false;

                        // 1. Stack into existing slot if same typeId
                        for (uint16_t i = 0; i < scount; ++i)
                        {
                            const uintptr_t s = slots + static_cast<uintptr_t>(i) * stride;
                            uint16_t sTid = 0;
                            if (Read16(s + kOff_InvSlot_TypeId, &sTid) && sTid == typeId)
                            {
                                int64_t curQty = 0;
                                if (Read64(s + kOff_InvSlot_Quantity, &curQty) && curQty > 0)
                                {
                                    Write64(s + kOff_InvSlot_Quantity, curQty + qty);
                                    stacked = true;
                                    ++committed;
                                    break;
                                }
                            }
                        }

                        // 2. If not stacked, place into first empty slot
                        if (!stacked)
                        {
                            for (uint16_t i = 0; i < scount; ++i)
                            {
                                const uintptr_t s = slots + static_cast<uintptr_t>(i) * stride;
                                uint16_t sTid = 0;
                                if (!Read16(s + kOff_InvSlot_TypeId, &sTid) || sTid == 0 || sTid == kInvSlot_EmptyType)
                                {
                                    const size_t copyBytes = (stride < sizeof(itemVal)) ? stride : sizeof(itemVal);
                                    memcpy(reinterpret_cast<void*>(s), itemVal, copyBytes);
                                    Write16(s + kOff_InvSlot_TypeId, typeId);
                                    Write64(s + kOff_InvSlot_Quantity, qty);
                                    Write64(s + kOff_ItemVal_InstanceId, id);
                                    Write16(s + 0xA0, 1);
                                    Write64(s + 0x30, -1);
                                    Write32(s + 0x8C, 0xFFFFFFFF);

                                    uint16_t maxD = 1000;
                                    if (def && Read16(def + 0x400, &maxD) && maxD > 0)
                                    {
                                        Write16(s + 0x40, maxD);
                                        Write16(s + 0x42, maxD);
                                    }
                                    if (def)
                                    {
                                        uint16_t sub = 0;
                                        if (Read16(def + 0x218, &sub))
                                            Write16(s + kOff_ItemVal_Subtype, sub);
                                    }

                                    uint16_t used = 0;
                                    if (Read16(bucket + kOff_InvBucket_UsedSlots, &used))
                                    {
                                        Write16(bucket + kOff_InvBucket_UsedSlots, used + 1);
                                    }
                                    ++committed;
                                    break;
                                }
                            }
                        }

                        if (committed > 0)
                        {
                            RepairUsedSlots(holder);
                        }
                    }
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) { excepted = true; }

            // Log diagnostics so failures are visible in the log file.
            if (excepted)
                LOG_WARN("inventory: add[%s] tid=%u EXCEPTION in engine path (built=%d planned=%d committed=%d)",
                         realm, typeId, built ? 1 : 0, planned ? 1 : 0, committed);
            else if (!committed)
                LOG_WARN("inventory: add[%s] tid=%u FAILED: err=%d nPlaced=%u firstErr2=%d (built=%d planned=%d)",
                         realm, typeId, err, (unsigned)nPlaced, firstErr2, built ? 1 : 0, planned ? 1 : 0);

            // Freed in the target realm, exactly once each, whatever happened.
            if (planned) { __try { oFreePlacements(out); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
            if (built && oItemValueDtor && (committed == 0 || tu204)) { __try { oItemValueDtor(itemVal); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
            return committed;
        }

        // One holder, switching the realm around the whole operation.
        bool AddIntoHolder(uintptr_t holder, bool serverRealm,
                           uint16_t typeId, int64_t qty, int64_t id, uintptr_t def)
        {
            const char* realm = serverRealm ? "server" : "client";
            uintptr_t container = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Container, &container) ||
                container < kMinPointer)
            {
                LOG_WARN("inventory: add[%s] %u: holder has no container", realm, typeId);
                return false;
            }
            const uintptr_t bucket = BucketForItem(holder, def);
            if (!bucket)
            {
                uint16_t want = 0;
                Read16(def + core::GetItemDefBucketTypeOffset(), &want);
                LOG_WARN("inventory: add[%s] %u: no bucket of type %u in holder",
                         realm, typeId, want);
                return false;
            }

            uint8_t flagVal = 0xFF; // 0xFF = chain broke before the byte was read
            const uintptr_t flagAddr = RealmFlagAddr(&flagVal);
            if (!flagAddr)
            {
                LOG_WARN("inventory: add[%s] %u: realm flag unresolved (byte=0x%02X)",
                         realm, typeId, flagVal);
                return false;
            }
            uint8_t prev = 0;
            if (!RawRead8(flagAddr, &prev)) return false;
            if (!WriteRealmFlagsImpl(flagAddr, serverRealm ? 1 : 0))
            {
                LOG_WARN("inventory: add[%s] %u: realm flag not writable", realm, typeId);
                return false;
            }

            const int committed = AddInRealm(holder, container, bucket, typeId, qty, id, def, realm);

            // Never skipped: leaving a game thread in the wrong realm would
            // corrupt whatever it touches next.
            WriteRealmFlagsImpl(flagAddr, prev);
            return committed > 0;
        }

        int64_t FindMaxInstanceId(uintptr_t holder)
        {
            if (holder < kMinPointer) return 0;
            uintptr_t buckets = 0;
            uint32_t  bcount  = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets)) return 0;
            if (!Read32(holder + kOff_InvHolder_Count, &bcount) || bcount > 4096) return 0;

            int64_t maxId = 0;
            const uintptr_t stride = SlotStride();
            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bucket = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                if (bucket < kMinPointer) continue;

                uintptr_t slots = 0;
                uint16_t  scount = 0;
                if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) continue;
                if (!Read16(bucket + kOff_InvBucket_Count, &scount) || scount == 0 || scount > 8192) continue;

                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t slot = slots + static_cast<uintptr_t>(i) * stride;
                    uint16_t tid = 0;
                    if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid == 0 || tid == kInvSlot_EmptyType) continue;
                    int64_t inst = 0;
                    if (Read64(slot + kOff_ItemVal_InstanceId, &inst) && inst > maxId && inst < 0x7FFFFFFFLL)
                        maxId = inst;
                }
            }
            return maxId;
        }

        // Pending request queue: the UI runs on the render thread, but this path calls
        // into engine code and must run on the game thread (Tick).
        struct AddRequest { uint16_t typeId; int64_t qty; };
        std::mutex              g_singleAddMutex;
        std::vector<AddRequest> g_singleAddQueue;
        std::atomic<int>        g_addState{0}; // mirrors Inventory::AddState

        // The one add, on the GAME thread: resolves both holders, allocates one
        // shared instance id from the authority, and stamps the item into
        // the server mirror then the client one.
        // Stack-merge fast path (ported from the proven Python tool): if the
        // item already exists as a stack in the pack, bump the quantity in the
        // client holder AND in the second copy found by the 5-anchor mirror
        // scan. No engine call, no new slot - and the change is live
        // immediately, which the ghost-holder path never achieved.
        // Find (or re-find) the mirror pack slots for the client pack. Index-
        // aligned to the client (proven live). Returns false if no mirror is
        // currently resolvable; g_mirrorHolder is refreshed by the background
        // scan and validated here on every use.
        // TU 2.04.04 (3549): the engine keeps MULTIPLE parallel copies of the
        // pack (proven live: 5 distinct groups, one per UI/shadow system).
        // A row written into only one copy is invisible to the others. This
        // collects every 0xC8-stride array that matches the client's
        // 5-anchor signature, client included.
        int ResolveAllPackCopies(uintptr_t clientPackSlots, uint16_t clientCount,
                                 uintptr_t* outSlots);

        // The mirror pack's slots via the bucket ScanForMirror found, if that
        // bucket still describes a twin of the client pack.
        bool MirrorSlotsFromBucket(uintptr_t clientPackSlots, uint16_t clientCount, uintptr_t* outSlots)
        {
            const uintptr_t b = g_mirrorBucket.load(std::memory_order_acquire);
            if (b < kMinPointer) return false;
            uintptr_t slots = 0; uint16_t t = 0, cnt = 0;
            if (!Read16(b + kOff_InvBucket_Type, &t) || t != 1 ||
                !ReadPtr(b + kOff_InvBucket_Slots, &slots) || slots < kMinPointer || slots == clientPackSlots ||
                !Read16(b + kOff_InvBucket_Count, &cnt) || cnt != clientCount ||
                !LooksLikeSaveCopyRange(slots, clientPackSlots, clientCount))
                return false;
            *outSlots = slots;
            return true;
        }

        uintptr_t PackBucketOf(uintptr_t holder)
        {
            if (holder < kMinPointer) return 0;
            uintptr_t cb = 0; uint32_t bn = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &cb) || cb < kMinPointer ||
                !Read32(holder + kOff_InvHolder_Count, &bn) || !bn || bn > 4096) return 0;
            for (uint32_t i = 0; i < bn; ++i)
            {
                uintptr_t b = 0; uint16_t t = 0;
                if (!ReadPtr(cb + static_cast<uintptr_t>(i) * 8, &b) || b < kMinPointer) continue;
                if (Read16(b + kOff_InvBucket_Type, &t) && t == 1) return b;
            }
            return 0;
        }

        // Most rows the game lets a list grow to (1460 on PE 3850).
        uint32_t MaxBagRows()
        {
            uint32_t v = 0;
            if (g_rowsMaxGlobal && Read32(g_rowsMaxGlobal, &v) && v >= 100 && v <= 10000) return v;
            return 1460;
        }

        // Grow the bag's row list the game's own way, exactly as its placement
        // routine does on a pick-up (live-caught 2026-11-30: 300 -> 400 on the
        // 301st stack, both holders). Every type-1 list we know - client,
        // save copy, crafting mirror - gets the same size so the parallel
        // copies still line up row for row. Game thread only.
        bool GrowBagRows(uint32_t wantRows)
        {
            if (!oRowsResize) return false;
            const uint32_t maxRows = MaxBagRows();
            wantRows = ((wantRows + 99) / 100) * 100;
            if (wantRows > maxRows) wantRows = maxRows;
            const uintptr_t cands[3] = { PackBucketOf(CurrentHolder()), PackBucketOf(ServerHolder()),
                                         g_mirrorBucket.load(std::memory_order_acquire) };
            int grown = 0, failed = 0;
            for (int i = 0; i < 3; ++i)
            {
                const uintptr_t b = cands[i];
                if (b < kMinPointer) continue;
                bool dup = false;
                for (int j = 0; j < i; ++j) if (cands[j] == b) dup = true;
                if (dup) continue;
                uint16_t t = 0; uint32_t size = 0;
                if (!Read16(b + kOff_InvBucket_Type, &t) || t != 1 || !Read32(b + kOff_InvBucket_Count, &size)) continue;
                if (size >= wantRows) continue;
                __try { oRowsResize(reinterpret_cast<void*>(b), static_cast<int32_t>(wantRows)); }
                __except (EXCEPTION_EXECUTE_HANDLER) { ++failed; continue; }
                uint32_t after = 0;
                if (Read32(b + kOff_InvBucket_Count, &after) && after >= wantRows) ++grown;
                else ++failed;
                LOG("inventory: bag rows %u -> %u (bucket %p)", size, after, reinterpret_cast<void*>(b));
            }
            if (grown) InvalidatePackCopies();
            return grown > 0 && failed == 0;
        }

        // Rows written to the client while no mirror was resolvable. Flushed
        // by the inventory tick once a (re)scan finds the mirror again.
        // Plain data only: touched from the game thread (add) and the tick.
        constexpr int kMaxPendingMirrorRows = 32;
        std::atomic<int> g_pendingMirrorCount{ 0 };
        uint16_t g_pendingMirrorIdx[kMaxPendingMirrorRows] = {};
        uint64_t g_pendingMirrorInst[kMaxPendingMirrorRows] = {};
        ULONGLONG g_lastMirrorRescan = 0;

        void QueuePendingMirrorRow(uint16_t idx, uint64_t inst)
        {
            const int n = g_pendingMirrorCount.load(std::memory_order_acquire);
            for (int i = 0; i < n; ++i)
                if (g_pendingMirrorIdx[i] == idx) { g_pendingMirrorInst[i] = inst; return; }
            if (n >= kMaxPendingMirrorRows) return;
            g_pendingMirrorIdx[n] = idx;
            g_pendingMirrorInst[n] = inst;
            g_pendingMirrorCount.store(n + 1, std::memory_order_release);
        }

        void RequestMirrorRescan(uintptr_t clientPackSlots, uint16_t clientCount)
        {
            const ULONGLONG now = GetTickCount64();
            if (now - g_lastMirrorRescan < 5000) return;
            g_lastMirrorRescan = now;
            bg::Spawn([clientPackSlots, clientCount] { ScanForMirror(clientPackSlots, clientCount); });
        }

        int CachedPackCopies(uintptr_t clientPackSlots, uint16_t clientCount,
                             uintptr_t* outSlots)
        {
            const uint64_t gen = g_packCopiesGen.load(std::memory_order_acquire);
            int n = g_packCopyCount.load(std::memory_order_acquire);
            int ok = 0;
            for (int i = 0; i < n; ++i)
            {
                const uintptr_t c = g_packCopies[i].load(std::memory_order_acquire);
                if (c == clientPackSlots || c < kMinPointer) continue;
                // still the same array? first row must match client row0
                uint64_t a = 0, b = 0;
                if (!Read64(c, &a) || !Read64(clientPackSlots, &b) || a != b) continue;
                outSlots[ok++] = c;
            }
            // The crafting copy: never rely on the anchor-scan cache alone for it.
            uintptr_t mirror = 0;
            if (MirrorSlotsFromBucket(clientPackSlots, clientCount, &mirror))
            {
                bool dup = false;
                for (int i = 0; i < ok; ++i) if (outSlots[i] == mirror) { dup = true; break; }
                if (!dup && ok < kMaxPackCopies) outSlots[ok++] = mirror;
            }
            else
                RequestMirrorRescan(clientPackSlots, clientCount);
            if (ok == 0 && !g_packCopiesBusy.load(std::memory_order_acquire))
            {
                // find the client pack bucket slots for the worker
                bg::Spawn([clientPackSlots, clientCount, gen] { ResolvePackCopiesWorker(clientPackSlots, clientCount, gen); });
            }
            return ok;
        }

        int ResolveAllPackCopies(uintptr_t clientPackSlots, uint16_t clientCount,
                                 uintptr_t* outSlots)
        {
            int n = 0;
            outSlots[n++] = clientPackSlots;
            const uintptr_t stride = SlotStride();
            struct Anchor { uint16_t idx; uint64_t id; };
            Anchor anchors[5]{}; int nA = 0;
            for (uint16_t i = 0; i < clientCount && nA < 5; i += 10)
            {
                uint64_t v = 0;
                if (!Read64(clientPackSlots + static_cast<uintptr_t>(i) * stride, &v)) break;
                if (v > 0 && v < 0x1000000) { anchors[nA++] = { i, v }; }
            }
            if (nA < 2) return n;

            MEMORY_BASIC_INFORMATION mbi{};
            uintptr_t a = 0x10000000000ULL; uint64_t budget = 0x180000000ULL, scanned = 0;
            while (a < 0x7FF000000000ULL && scanned < budget && n < kMaxPackCopies)
            {
                if (!VirtualQueryEx(GetCurrentProcess(), reinterpret_cast<LPCVOID>(a), &mbi, sizeof(mbi)))
                { a += 0x1000000ULL; continue; }
                const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
                const size_t size = mbi.RegionSize;
                const bool containsClient = clientPackSlots >= base && clientPackSlots < base + size;
                if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE &&
                    mbi.Protect == PAGE_READWRITE && size >= stride * 2 &&
                    size <= 0x10000000 && !containsClient)
                {
                    static thread_local uint8_t* tbuf = nullptr; static size_t tcap = 0;
                    if (size > tcap) { free(tbuf); tbuf = static_cast<uint8_t*>(malloc(size)); tcap = tbuf ? size : 0; }
                    if (!tbuf) break;
                    if (!mem::ReadBytes(base, tbuf, size)) { a = base + size; continue; }
                    const uint8_t* p = tbuf; const size_t len = size;
                    for (size_t off = 0; off + stride + 8 <= len && n < kMaxPackCopies; off += 8)
                    {
                        uint64_t v0 = 0; memcpy(&v0, p + off, 8);
                        if (v0 != anchors[0].id) continue;
                        bool all = true;
                        for (int k = 1; k < nA; ++k)
                        {
                            const size_t o2 = off + static_cast<size_t>(anchors[k].idx - anchors[0].idx) * stride;
                            if (o2 + 8 > len) { all = false; break; }
                            uint64_t vk = 0; memcpy(&vk, p + o2, 8);
                            if (vk != anchors[k].id) { all = false; break; }
                        }
                        if (!all) continue;
                        const uintptr_t cand = base + off - static_cast<uintptr_t>(anchors[0].idx) * stride;
                        if (!LooksLikeSaveCopyRange(cand, clientPackSlots, clientCount)) continue;
                        bool dup = false;
                        for (int k = 0; k < n; ++k) if (outSlots[k] == cand) { dup = true; break; }
                        if (!dup) outSlots[n++] = cand;
                        break; // one match per region
                    }
                    scanned += size;
                }
                a = base + size;
                if (!size) a += 0x1000000ULL;
            }
            return n;
        }

        bool ResolveMirrorSlots(uintptr_t clientPackSlots, uint16_t clientCount,
                                uintptr_t* outSlots, uint16_t* outCount)
        {
            *outSlots = 0; *outCount = 0;
            if (!clientPackSlots || clientCount < 1) return false;

            // 0) the crafting copy via its bucket (cheap, live-verified on 3576)
            if (MirrorSlotsFromBucket(clientPackSlots, clientCount, outSlots))
            {
                *outCount = clientCount;
                return true;
            }

            // 1) cached holder still valid? (TUs where the mirror has an owner)
            uintptr_t mh = g_mirrorHolder.load(std::memory_order_acquire);
            if (LooksLikeSaveCopy(mh, clientPackSlots, clientCount))
            {
                uintptr_t buckets = 0; uint32_t n = 0;
                if (ReadPtr(mh + kOff_InvHolder_Buckets, &buckets) && buckets >= kMinPointer &&
                    Read32(mh + kOff_InvHolder_Count, &n) && n && n < 4096)
                {
                    for (uint32_t i = 0; i < n; ++i)
                    {
                        uintptr_t b = 0; uint16_t t = 0;
                        if (!ReadPtr(buckets + static_cast<uintptr_t>(i) * 8, &b) || b < kMinPointer) continue;
                        if (!Read16(b + kOff_InvBucket_Type, &t) || t != 1) continue;
                        if (ReadPtr(b + kOff_InvBucket_Slots, outSlots) &&
                            Read16(b + kOff_InvBucket_Count, outCount))
                            return true;
                    }
                }
            }

            // 2) 5-anchor scan for the bare array (no bucket needed - proven
            // live on TU 2.04: the save copy has NO owning holder). Exactly
            // the anchors ScanForMirror uses.
            const uintptr_t stride = SlotStride();
            struct Anchor { uint16_t idx; uint64_t id; };
            Anchor anchors[5]{}; int nA = 0;
            for (uint16_t i = 0; i < clientCount && nA < 5; i += 10)
            {
                uint64_t v = 0;
                if (!Read64(clientPackSlots + static_cast<uintptr_t>(i) * stride, &v)) break;
                if (v > 0 && v < 0x1000000) { anchors[nA++] = { i, v }; }
            }
            if (nA >= 2)
            {
                MEMORY_BASIC_INFORMATION mbi{};
                uintptr_t a = 0x10000000000ULL; uint64_t budget = 0x180000000ULL, scanned = 0;
                while (a < 0x7FF000000000ULL && scanned < budget)
                {
                    if (!VirtualQueryEx(GetCurrentProcess(), reinterpret_cast<LPCVOID>(a), &mbi, sizeof(mbi)))
                    { a += 0x1000000ULL; continue; }
                    const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
                    const size_t size = mbi.RegionSize;
                    const bool containsClient = clientPackSlots >= base && clientPackSlots < base + size;
                    if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE &&
                        mbi.Protect == PAGE_READWRITE && size >= stride * 2 &&
                        size <= 0x10000000 && !containsClient)
                    {
                        static thread_local uint8_t* tbuf = nullptr; static size_t tcap = 0;
                        if (size > tcap) { free(tbuf); tbuf = static_cast<uint8_t*>(malloc(size)); tcap = tbuf ? size : 0; }
                        if (!tbuf) break;
                        if (!mem::ReadBytes(base, tbuf, size)) { a = base + size; continue; }
                        const uint8_t* p = tbuf; const size_t n = size;
                        for (size_t off = 0; off + stride + 8 <= n; off += 8)
                        {
                            uint64_t v0 = 0; memcpy(&v0, p + off, 8);
                            if (v0 != anchors[0].id) continue;
                            bool all = true;
                            for (int k = 1; k < nA; ++k)
                            {
                                const size_t o2 = off + static_cast<size_t>(anchors[k].idx - anchors[0].idx) * stride;
                                if (o2 + 8 > n) { all = false; break; }
                                uint64_t vk = 0; memcpy(&vk, p + o2, 8);
                                if (vk != anchors[k].id) { all = false; break; }
                            }
                            if (!all) continue;
                            const uintptr_t cand = base + off - static_cast<uintptr_t>(anchors[0].idx) * stride;
                            if (LooksLikeSaveCopyRange(cand, clientPackSlots, clientCount))
                            {
                                *outSlots = cand; *outCount = clientCount;
                                return true;
                            }
                        }
                        scanned += size;
                    }
                    a = base + size;
                    if (!size) a += 0x1000000ULL;
                }
            }
            return false;
        }

        // Full 0xC8 row copy client->mirror at the SAME index. Safe on a -1
        // (dropped) row: the copy re-arms the mirror row so save/load links
        // succeed. Returns false if the mirror row could not be written.
        bool SyncMirrorRowAt(uintptr_t clientPackSlots, uint16_t clientCount,
                             uint16_t idx, int* outCopies = nullptr)
        {
            if (outCopies) *outCopies = 0;
            // Cached copies only - the multi-GB scan never runs on the game
            // thread (it was the frame drop on every add). If the cache is
            // cold, CachedPackCopies kicks a background re-scan; the client
            // row is still written synchronously so the item is not lost.
            uintptr_t copies[kMaxPackCopies] = {};
            const int n = CachedPackCopies(clientPackSlots, clientCount, copies);
            const uintptr_t stride = SlotStride();
            const uintptr_t cSlot = clientPackSlots + static_cast<uintptr_t>(idx) * stride;
            uint8_t row[0xC8];
            if (!mem::ReadBytes(cSlot, row, sizeof(row))) return false;
            uint64_t rowInst = 0;
            memcpy(&rowInst, row + kOff_ItemVal_InstanceId, 8);
            uintptr_t bucketMirror = 0;
            MirrorSlotsFromBucket(clientPackSlots, clientCount, &bucketMirror);
            int ok = 0;
            bool mirrorDone = false;
            uint16_t rowType = 0;
            int64_t  rowQty  = 0;
            memcpy(&rowType, row + kOff_InvSlot_TypeId, 2);
            memcpy(&rowQty, row + kOff_InvSlot_Quantity, 8);
            const bool rowHasItem = rowInst != 0xFFFFFFFFFFFFFFFF && rowInst != 0 &&
                                    rowType != 0 && rowType != kInvSlot_EmptyType;
            for (int i = 0; i < n; ++i)
            {
                const uintptr_t mSlot = copies[i] + static_cast<uintptr_t>(idx) * stride;
                uint64_t before = 0;
                uint16_t beforeType = 0;
                Read64(mSlot + kOff_ItemVal_InstanceId, &before);
                Read16(mSlot + kOff_InvSlot_TypeId, &beforeType);
                const bool copyEmpty = before == 0xFFFFFFFFFFFFFFFF || before == 0 ||
                                       beforeType == 0 || beforeType == kInvSlot_EmptyType;
                // A row is NOT plain data: the item value owns heap vectors
                // (sockets @+0x60 and others). A raw copy makes two holders own
                // the same buffers - freed twice when the world reloads, which
                // corrupted the allocator (PE 3663 crash after adding gear).
                // So: same item -> quantity only; empty slot -> a freshly
                // constructed, independent value; cleared row -> plain copy
                // (no pointers in it); anything else -> leave it alone.
                bool w = true;
                if (rowHasItem && !copyEmpty)
                {
                    if (before != rowInst || beforeType != rowType) continue;
                    w = Write64(mSlot + kOff_InvSlot_Quantity, static_cast<uint64_t>(rowQty));
                }
                else if (rowHasItem && oItemValueCtor)
                {
                    alignas(16) uint8_t fresh[kItemVal_Size] = {};
                    oItemValueCtor(fresh, &rowType, rowQty);
                    // Scalar identity/state fields from the client row - never its pointers.
                    memcpy(fresh + kOff_ItemVal_InstanceId, row + kOff_ItemVal_InstanceId, 8);
                    memcpy(fresh + kOff_ItemVal_Subtype, row + kOff_ItemVal_Subtype, 2);
                    memcpy(fresh + 0x30, row + 0x30, 8);
                    memcpy(fresh + 0x40, row + 0x40, 4);   // durability cur/max
                    memcpy(fresh + 0x8C, row + 0x8C, 4);
                    memcpy(fresh + 0xA0, row + 0xA0, 2);
                    for (size_t bi = 0; bi < stride && w; ++bi)
                        if (!Write8(mSlot + bi, fresh[bi])) w = false;
                }
                else if (!rowHasItem)
                {
                    for (size_t bi = 0; bi < sizeof(row) && w; ++bi)
                        if (!Write8(mSlot + bi, row[bi])) w = false;
                }
                else
                {
                    // No native ctor: the legacy full-row copy (pre-3576 behaviour).
                    for (size_t bi = 0; bi < sizeof(row) && w; ++bi)
                        if (!Write8(mSlot + bi, row[bi])) w = false;
                }
                if (!w) continue;
                ++ok;
                if (copies[i] == bucketMirror)
                {
                    mirrorDone = true;
                    // Same used-slot bookkeeping the client bucket gets.
                    if (before == 0xFFFFFFFFFFFFFFFF && rowInst != 0xFFFFFFFFFFFFFFFF)
                    {
                        uint16_t used = 0;
                        const uintptr_t b = g_mirrorBucket.load(std::memory_order_acquire);
                        if (Read16(b + kOff_InvBucket_UsedSlots, &used))
                            Write16(b + kOff_InvBucket_UsedSlots, used + 1);
                    }
                }
            }
            if (!mirrorDone)
                QueuePendingMirrorRow(idx, rowInst); // the tick retries once the mirror is re-found
            if (outCopies) *outCopies = ok;
            return true; // client row is always written; copies may lag one add
        }

        // Tick: copy rows that missed the mirror into it once it is resolvable.
        // A row is only written while the client row still holds the same item
        // and the mirror row is empty or already that item.
        void FlushPendingMirrorRows()
        {
            const int n = g_pendingMirrorCount.load(std::memory_order_acquire);
            if (n <= 0) return;
            const uintptr_t ch = CurrentHolder();
            uintptr_t cb = 0, slots = 0; uint32_t bn = 0; uint16_t count = 0;
            if (ch < kMinPointer || !ReadPtr(ch + kOff_InvHolder_Buckets, &cb) || cb < kMinPointer ||
                !Read32(ch + kOff_InvHolder_Count, &bn) || !bn || bn > 4096) return;
            for (uint32_t i = 0; i < bn && !slots; ++i)
            {
                uintptr_t b = 0; uint16_t t = 0;
                if (!ReadPtr(cb + static_cast<uintptr_t>(i) * 8, &b) || b < kMinPointer) continue;
                if (Read16(b + kOff_InvBucket_Type, &t) && t == 1 &&
                    (!ReadPtr(b + kOff_InvBucket_Slots, &slots) || !Read16(b + kOff_InvBucket_Count, &count)))
                    slots = 0;
            }
            if (slots < kMinPointer || !count) return;
            uintptr_t mirror = 0;
            if (!MirrorSlotsFromBucket(slots, count, &mirror))
            {
                RequestMirrorRescan(slots, count);
                return;
            }
            const uintptr_t stride = SlotStride();
            int flushed = 0;
            for (int i = 0; i < n; ++i)
            {
                const uint16_t idx = g_pendingMirrorIdx[i];
                if (idx >= count) continue;
                uint64_t cInst = 0, mInst = 0;
                if (!Read64(slots + idx * stride + kOff_ItemVal_InstanceId, &cInst) || cInst != g_pendingMirrorInst[i]) continue;
                if (!Read64(mirror + idx * stride + kOff_ItemVal_InstanceId, &mInst)) continue;
                if (mInst != 0xFFFFFFFFFFFFFFFF && mInst != cInst) continue;
                int copies = 0;
                if (SyncMirrorRowAt(slots, count, idx, &copies)) ++flushed;
            }
            g_pendingMirrorCount.store(0, std::memory_order_release);
            if (flushed)
                LOG_INFO("inventory: %d added row(s) synced into the crafting copy after a mirror rescan.", flushed);
        }

        // Direct slot-append with multi-copy propagation (rev >= 3460):
        // the native add path writes into a holder whose container is no
        // longer the live pack (proven: added InstIDs vanish), so instead we
        // construct the item with the engine's own value-ctor, place it into
        // the first free pack row, and copy that row into every parallel
        // pack copy. The row exists everywhere -> reconcile keeps it and the
        // UI sees it immediately.
        bool DirectSlotAppend(uint16_t typeId, int64_t qty, int64_t id, uintptr_t def,
                              const char** reason)
        {
            if (!oItemValueCtor) { *reason = "no value ctor"; return false; }

            // 1) client pack bucket, exactly like TryStackMerge
            const uintptr_t clientH = CurrentHolder();
            if (clientH < kMinPointer) { *reason = "no client holder"; return false; }
            uintptr_t cb = 0; uint32_t bn = 0;
            if (!ReadPtr(clientH + kOff_InvHolder_Buckets, &cb) || cb < kMinPointer ||
                !Read32(clientH + kOff_InvHolder_Count, &bn) || !bn || bn > 4096)
            { *reason = "no client buckets"; return false; }
            uintptr_t pack = 0;
            for (uint32_t i = 0; i < bn; ++i)
            {
                uintptr_t b = 0; uint16_t t = 0;
                if (!ReadPtr(cb + static_cast<uintptr_t>(i) * 8, &b) || b < kMinPointer) continue;
                if (Read16(b + kOff_InvBucket_Type, &t) && t == 1) { pack = b; break; }
            }
            if (!pack) { *reason = "no pack bucket"; return false; }
            uintptr_t slots = 0; uint16_t count = 0;
            if (!ReadPtr(pack + kOff_InvBucket_Slots, &slots) || slots < kMinPointer ||
                !Read16(pack + kOff_InvBucket_Count, &count) || !count)
            { *reason = "no pack slots"; return false; }

            // A new stack needs a slot under the pack's cap: rows past it are
            // drawn behind the padlocks and leave the bag over-full.
            {
                uint16_t usedNow = 0, capNow = 0;
                if (Read16(pack + kOff_InvBucket_UsedSlots, &usedNow) &&
                    Read16(pack + kOff_InvBucket_MaxSlots, &capNow) && capNow && usedNow >= capNow)
                { *reason = "bag full"; return false; }
            }

            // 2) first free row (empty marker: inst == -1)
            const uintptr_t stride = SlotStride();
            int freeIdx = -1;
            for (uint16_t i = 0; i < count; ++i)
            {
                const uintptr_t s = slots + static_cast<uintptr_t>(i) * stride;
                uint64_t inst = 0; uint16_t tid = 0;
                if (!Read64(s + kOff_ItemVal_InstanceId, &inst) ||
                    !Read16(s + kOff_InvSlot_TypeId, &tid)) continue;
                if (inst == 0xFFFFFFFFFFFFFFFF || tid == 0 || tid == kInvSlot_EmptyType)
                { freeIdx = i; break; }
            }
            if (freeIdx < 0 && count < MaxBagRows() && GrowBagRows(static_cast<uint32_t>(count) + 1))
            {
                // The list moved: re-read it; the first new row is free.
                const uint16_t oldCount = count;
                if (ReadPtr(pack + kOff_InvBucket_Slots, &slots) && slots >= kMinPointer &&
                    Read16(pack + kOff_InvBucket_Count, &count) && count > oldCount)
                    freeIdx = oldCount;
            }
            if (freeIdx < 0) { *reason = "no free slot"; return false; }

            // 3) construct the item with the engine's own ctor
            alignas(16) uint8_t itemVal[kItemVal_Size] = {};
            oItemValueCtor(itemVal, &typeId, qty);
            *reinterpret_cast<int64_t*>(itemVal + kOff_ItemVal_InstanceId) = id;
            *reinterpret_cast<uint16_t*>(itemVal + kOff_ItemVal_Subtype) = 0;
            if (def)
            {
                uint16_t maxD = 0;
                if (Read16(def + core::GetItemDefMaxEnduranceOffset(), &maxD) && maxD > 0)
                {
                    *reinterpret_cast<uint16_t*>(itemVal + 0x40) = maxD;
                    *reinterpret_cast<uint16_t*>(itemVal + 0x42) = maxD;
                }
                *reinterpret_cast<uint16_t*>(itemVal + 0xA0) = 1;
            }
            *reinterpret_cast<uint64_t*>(itemVal + 0x30) = 0xFFFFFFFFFFFFFFFF;
            *reinterpret_cast<uint32_t*>(itemVal + 0x8C) = 0xFFFFFFFF;

            // 4) write into the client row, then propagate to all copies
            const uintptr_t cSlot = slots + static_cast<uintptr_t>(freeIdx) * stride;
            for (size_t bi = 0; bi < stride; ++bi)
                if (!Write8(cSlot + bi, itemVal[bi])) { *reason = "client row write failed"; return false; }

            int copies = 0;
            SyncMirrorRowAt(slots, count, static_cast<uint16_t>(freeIdx), &copies);

            // 5) used-slots bookkeeping on the pack bucket
            uint16_t used = 0;
            if (Read16(pack + kOff_InvBucket_UsedSlots, &used))
                Write16(pack + kOff_InvBucket_UsedSlots, used + 1);

            g_inventoryMutation.fetch_add(1, std::memory_order_release);
            char nm[64] = "";
            if (!DisplayNameForType(typeId, nm, sizeof(nm))) snprintf(nm, sizeof(nm), "Item #%u", typeId);
            LOG("inventory: direct-append %s x%lld -> slot %d (propagated to %d parallel cop%s) - live.",
                nm, static_cast<long long>(qty), freeIdx, copies, copies == 1 ? "y" : "ies");
            return true;
        }

        bool TryStackMerge(uint16_t typeId, int64_t qty, int64_t lim, int64_t* merged, const char** reason)
        {
            *reason = "";
            *merged = 0;
            const uintptr_t clientH = CurrentHolder();
            if (clientH < kMinPointer) { *reason = "no client holder"; return false; }
            uintptr_t cb = 0; uint32_t bn = 0;
            if (!ReadPtr(clientH + kOff_InvHolder_Buckets, &cb) || cb < kMinPointer ||
                !Read32(clientH + kOff_InvHolder_Count, &bn) || !bn || bn > 4096)
            { *reason = "no client buckets"; return false; }
            uintptr_t pack = 0;
            for (uint32_t i = 0; i < bn; ++i)
            {
                uintptr_t b = 0; uint16_t t = 0;
                if (!ReadPtr(cb + static_cast<uintptr_t>(i) * 8, &b) || b < kMinPointer) continue;
                if (Read16(b + kOff_InvBucket_Type, &t) && t == 1) { pack = b; break; }
            }
            if (!pack) { *reason = "no pack bucket"; return false; }
            uintptr_t slots = 0; uint16_t count = 0;
            if (!ReadPtr(pack + kOff_InvBucket_Slots, &slots) || slots < kMinPointer ||
                !Read16(pack + kOff_InvBucket_Count, &count) || !count)
            { *reason = "no pack slots"; return false; }

            // find an existing stack of this type that still has room
            // (lim 0 = no stack limit, e.g. money)
            int idx = -1; int64_t curQty = 0;
            const uintptr_t stride = SlotStride();
            for (uint16_t i = 0; i < count; ++i)
            {
                const uintptr_t s = slots + static_cast<uintptr_t>(i) * stride;
                uint16_t tid = 0; int64_t q = 0;
                if (!Read16(s + kOff_InvSlot_TypeId, &tid) || tid != typeId) continue;
                if (!Read64(s + kOff_InvSlot_Quantity, reinterpret_cast<uint64_t*>(&q)) || q <= 0) continue;
                if (lim > 0 && q >= lim) continue;
                idx = i; curQty = q; break;
            }
            if (idx < 0) { *reason = lim > 0 ? "no stack of this item with room" : "no existing stack of this item"; return false; }
            if (lim > 0 && qty > lim - curQty) qty = lim - curQty;

            // find the mirror (validated save-copy walk first, bounded scan
            // second) - identical rules to the background scan
            uintptr_t mSlots0 = 0; uint16_t mCount0 = 0;
            const bool haveMirror = ResolveMirrorSlots(slots, count, &mSlots0, &mCount0);
            if (!haveMirror) { *reason = "mirror not found"; return false; }

            // find the mirror by the 5-anchor scan (same algorithm as the tool)
            struct Anchor { uint16_t idx; uint64_t id; } anchors[5]{}; int nA = 0;
            for (uint16_t i = 0; i < count && nA < 5; i += 10)
            {
                uint64_t v = 0;
                if (!Read64(slots + static_cast<uintptr_t>(i) * stride, &v)) break;
                if (v > 0 && v < 0x1000000) { anchors[nA++] = { i, v }; }
            }
            if (nA < 2) { *reason = "not enough anchors"; return false; }
            if (g_mirrorScanBusy.exchange(true, std::memory_order_acq_rel)) { *reason = "scan busy"; return false; }
            g_mirrorScanBusy.store(false, std::memory_order_release);

            // reuse the worker: scan synchronously here (it is ~2-5 s, one-shot)
            uintptr_t mirrorSlots = 0;
            {
                // inline scan (bounded) - mirrors ScanForMirror's first pass
                MEMORY_BASIC_INFORMATION mbi{};
                uintptr_t a = 0x10000000000ULL; uint64_t budget = 0x180000000ULL, scanned = 0;
                while (a < 0x7FF000000000ULL && scanned < budget && !mirrorSlots)
                {
                    if (!VirtualQueryEx(GetCurrentProcess(), reinterpret_cast<LPCVOID>(a), &mbi, sizeof(mbi)))
                    { a += 0x1000000ULL; continue; }
                    const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
                    const size_t size = mbi.RegionSize;
                    const bool containsClient = slots >= base && slots < base + size;
                    if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE &&
                        mbi.Protect == PAGE_READWRITE && size >= stride * 2 &&
                        size <= 0x10000000 && !containsClient)
                    {
                        static thread_local uint8_t* tbuf = nullptr; static size_t tcap = 0;
                        if (size > tcap) { free(tbuf); tbuf = static_cast<uint8_t*>(malloc(size)); tcap = tbuf ? size : 0; }
                        if (!tbuf) break;
                        if (!mem::ReadBytes(base, tbuf, size)) { a = base + size; continue; }
                        const uint8_t* p = tbuf; const size_t n = size;
                        for (size_t off = 0; off + stride + 8 <= n; off += 8)
                        {
                            uint64_t v0 = 0; memcpy(&v0, p + off, 8);
                            if (v0 != anchors[0].id) continue;
                            bool all = true;
                            for (int k = 1; k < nA; ++k)
                            {
                                const size_t o2 = off + static_cast<size_t>(anchors[k].idx - anchors[0].idx) * stride;
                                uint64_t vk = 0;
                                if (o2 + 8 > n) { all = false; break; }
                                memcpy(&vk, p + o2, 8);
                                if (vk != anchors[k].id) { all = false; break; }
                            }
                            if (all) { mirrorSlots = base + off; break; }
                        }
                        scanned += size;
                    }
                    a = base + size;
                    if (!size) a += 0x1000000ULL;
                }
            }
            if (!mirrorSlots) { mirrorSlots = mSlots0; }

            if (!mirrorSlots) { *reason = "mirror not found"; return false; }

            // The mirror is INDEX-ALIGNED to the client (proven live: the only
            // mismatches after a drop are rows the engine resets to -1). So the
            // mirror row is at the SAME index - no instance-id search needed,
            // and a dropped-then-re-added item simply gets its row rewritten.
            const uintptr_t clientSlot = slots + static_cast<uintptr_t>(idx) * stride;
            uint16_t mirrorCount = mCount0;
            if (mirrorSlots == mSlots0)
            {
                // bare-array mirror: count = client count, index-aligned
            }
            if (!mirrorSlots || idx >= mirrorCount) { *reason = "mirror row out of range"; return false; }

            // Overwrite the FULL 0xC8 row in the mirror from the client row.
            // This repairs -1 rows after a drop and carries every field the
            // engine expects (both keys, durability, sockets, dye...).
            // Propagate the full row into EVERY parallel pack copy, then
            // bump the client quantity (copies get the same bumped row).
            Write64(clientSlot + kOff_InvSlot_Quantity, static_cast<uint64_t>(curQty + qty));
            *merged = qty;
            int copies = 0;
            SyncMirrorRowAt(slots, count, static_cast<uint16_t>(idx), &copies);
            const int64_t newClient = curQty + qty;
            const int64_t newMirror = curQty + qty;
            g_inventoryMutation.fetch_add(1, std::memory_order_release);
            char nm[64] = "";
            if (!DisplayNameForType(typeId, nm, sizeof(nm))) snprintf(nm, sizeof(nm), "Item #%u", typeId);
            LOG("inventory: stack-merge %s +%lld (client %lld->%lld, propagated to %d cop%s) - live.",
                nm, static_cast<long long>(qty),
                static_cast<long long>(curQty), static_cast<long long>(newClient),
                copies, copies == 1 ? "y" : "ies");
            return true;
        }

        // The item's own stack max, or 0 for "no limit" (money, or a def we
        // cannot read). Read live, so Stack Size (when on) is honoured.
        int64_t AddStackLimit(uint16_t typeId)
        {
            static std::atomic<uint16_t> s_money{ 0 };
            uint16_t money = s_money.load();
            if (!money) { money = Inventory::FindTypeIdByKey("Money_Copper"); s_money.store(money); }
            if (typeId == money) return 0;
            uintptr_t def = 0;
            int64_t m = 0;
            if (!DefForRow(g_itemTableGlobal, typeId, &def) || !Read64(def + kOff_ItemDef_MaxStackCount, &m)) return 0;
            return (m >= 1 && m < 1000000000000LL) ? m : 0;
        }

        // Adds at most one stack's worth; *added = units actually placed.
        bool CommitAddOne(uint16_t typeId, int64_t qty, int64_t lim, int64_t* added)
        {
            *added = 0;
            // Stack-merge fast path: if this item already exists as a stack
            // with room, bump the quantity in both copies - the proven live path.
            {
                const char* mergeReason = "";
                int64_t merged = 0;
                if (TryStackMerge(typeId, qty, lim, &merged, &mergeReason))
                {
                    *added = merged;
                    RefreshImpl(true);
                    return true;
                }
                LOG_INFO("inventory: stack-merge not applicable (%s) - using the native add path.",
                         mergeReason);
            }
            if (lim > 0 && qty > lim) qty = lim; // a new stack never exceeds the item's stack max
            const int64_t requested = qty;
            const bool ready = oHolderInsert && (oCommitPlacement || oCommitBucket) &&
                               (core::GetGameVersion().revision < 3400 || oCommitPlacement4 || oCommitBucket) &&
                               oFreePlacements && oNtQueryInfoThread;
            uintptr_t def = 0;
            const bool haveDef = DefForRow(g_itemTableGlobal, typeId, &def);
            const uintptr_t clientH = CurrentHolder();
            uintptr_t serverH = ServerHolder();
            if (!ready || !haveDef || !clientH)
            {
                LOG_WARN("inventory: add item %u x%lld - not ready (ready=%d client=%p server=%p def=%p ctor=%d ins=%d commit=%d free=%d teb=%d)",
                         typeId, static_cast<long long>(qty),
                         ready ? 1 : 0,
                         reinterpret_cast<void*>(clientH), reinterpret_cast<void*>(serverH),
                         reinterpret_cast<void*>(def),
                         oItemValueCtor ? 1 : 0, oHolderInsert ? 1 : 0, oCommitPlacement ? 1 : 0,
                         oFreePlacements ? 1 : 0, oNtQueryInfoThread ? 1 : 0);
                return false;
            }

            // For wearable equipment (weapons, armor, accessories), enforce qty = 1 so they can be equipped individually
            char itemKey[96] = "";
            KeyForType(typeId, itemKey, sizeof(itemKey));

            if (IsWearableGear(itemKey))
            {
                qty = 1;
            }
            // Gear keeps its old one-per-request behaviour: the whole request is done.
            const int64_t credit = IsWearableGear(itemKey) ? requested : qty;

            // Instance ID allocation
            uintptr_t authorityH = (serverH && serverH != clientH) ? serverH : clientH;
            uintptr_t serverC = 0;
            if (!ReadPtr(authorityH + kOff_InvHolder_Container, &serverC) || serverC < kMinPointer)
            {
                serverC = ResolveClientContainer();
            }
            uintptr_t alloc = IdAllocator(serverC);
            if (!alloc)
            {
                for (int c = 0; c < 3; ++c)
                {
                    const uintptr_t candChar = Inventory::CharacterAddr(c);
                    if (candChar)
                    {
                        alloc = IdAllocator(candChar);
                        if (alloc) break;
                    }
                }
            }
            int64_t maxClient = FindMaxInstanceId(clientH);
            int64_t maxServer = FindMaxInstanceId(serverH);
            int64_t maxExisting = (maxServer > maxClient) ? maxServer : maxClient;

            int64_t id = 0;
            if (alloc)
            {
                id = _InterlockedIncrement64(
                    reinterpret_cast<volatile int64_t*>(alloc + kOff_IdAlloc_Counter));
            }
            if (id <= maxExisting || id < 1000000)
            {
                static std::atomic<int64_t> s_seqId{0};
                int64_t cur = s_seqId.load();
                int64_t base = (cur > maxExisting) ? cur : maxExisting;
                if (base < 1000000) base = 1000000;
                id = base + 1;
                s_seqId.store(id);
            }

            // rev >= 3460 (TU 2.04.05+): the native add path writes into a
            // ghost holder (added InstIDs vanish from memory) - append the
            // row directly into the pack and propagate to every copy.
            if (core::GetGameVersion().revision >= 3460)
            {
                const char* appendReason = "";
                if (def && DirectSlotAppend(typeId, qty, id, def, &appendReason))
                {
                    *added = credit;
                    RefreshImpl(true);
                    return true;
                }
                if (strcmp(appendReason, "bag full") == 0)
                {
                    LOG_WARN("inventory: add %u - bag is full, nothing more added.", typeId);
                    return false;
                }
                // PE 3850 (live 2026-11-30): with the pack's row array full the native
                // path below reported "Added" 1455 times while nothing reached the bag
                // (ghost holder, see above). Fail honestly instead.
                LOG_WARN("inventory: add %u - %s; not using the native add path (it cannot reach the bag on this build).",
                         typeId, appendReason);
                return false;
                LOG_INFO("inventory: direct-append not applicable (%s) - trying the native add path.",
                         appendReason);
            }

            // Server first if available and distinct, then client mirror
            bool okServer = false;
            if (serverH && serverH != clientH)
            {
                okServer = AddIntoHolder(serverH, /*serverRealm=*/true,  typeId, qty, id, def);
            }
            else if (!serverH)
            {
                static ULONGLONG s_lastServerSkip = 0;
                const ULONGLONG now = GetTickCount64();
                if (now - s_lastServerSkip > 5000)
                {
                    s_lastServerSkip = now;
                    LOG_WARN("inventory: add %u - server holder unresolved; client-only item will be wiped by the next server reconcile.",
                             typeId);
                }
            }
            if (!okServer)
            {
                serverH = ServerHolder();
                if (serverH && serverH != clientH)
                {
                    okServer = AddIntoHolder(serverH, /*serverRealm=*/true, typeId, qty, id, def);
                }
            }
            if (!okServer)
            {
                Candidate snap[kMaxCandidates] = {};
                const int n = SnapshotCandidates(snap);
                for (int i = 0; i < n; ++i)
                {
                    uintptr_t ch = snap[i].holder ? snap[i].holder : HolderForContainer(snap[i].container);
                    if (ch && ch != clientH && HolderLooksValid(ch))
                    {
                        if (AddIntoHolder(ch, /*serverRealm=*/true, typeId, qty, id, def))
                        {
                            okServer = true;
                            g_serverHolder.store(ch, std::memory_order_release);
                            if (snap[i].container) g_serverContainer.store(snap[i].container, std::memory_order_release);
                            break;
                        }
                    }
                }
            }
            const bool okClient = AddIntoHolder(clientH, /*serverRealm=*/false, typeId, qty, id, def);

            // CRASH FIX: a client-only row (no mirror twin) poisons the save.
            // After a successful native add, find the slot this instance id
            // landed in and copy the full row into the mirror at the same
            // index. If the mirror is not resolvable, log it - the row will
            // then only be safe after the next stack-merge repairs it.
            if (okClient)
            {
                uintptr_t cbk = 0; uint32_t cbn = 0;
                if (ReadPtr(clientH + kOff_InvHolder_Buckets, &cbk) && cbk >= kMinPointer &&
                    Read32(clientH + kOff_InvHolder_Count, &cbn) && cbn && cbn < 4096)
                {
                    for (uint32_t bi = 0; bi < cbn; ++bi)
                    {
                        uintptr_t b = 0; uint16_t t = 0;
                        if (!ReadPtr(cbk + static_cast<uintptr_t>(bi) * 8, &b) || b < kMinPointer) continue;
                        if (!Read16(b + kOff_InvBucket_Type, &t) || t != 1) continue;
                        uintptr_t cslots = 0; uint16_t ccount = 0;
                        if (!ReadPtr(b + kOff_InvBucket_Slots, &cslots) || cslots < kMinPointer ||
                            !Read16(b + kOff_InvBucket_Count, &ccount) || !ccount) continue;
                        const uintptr_t stride = SlotStride();
                        for (uint16_t i = 0; i < ccount; ++i)
                        {
                            uint64_t iid = 0;
                            if (!Read64(cslots + static_cast<uintptr_t>(i) * stride, &iid) || iid != id) continue;
                            int copies = 0;
                            if (SyncMirrorRowAt(cslots, ccount, i, &copies))
                                LOG("inventory: row synced into %d parallel pack cop%s for new item %u (slot %u) - save-safe.",
                                    copies, copies == 1 ? "y" : "ies", typeId, static_cast<unsigned>(i));
                            else
                                LOG_WARN("inventory: mirror rows for new item %u (slot %u) NOT synced - avoid saving until a stack-merge repairs it.",
                                         typeId, static_cast<unsigned>(i));
                            break;
                        }
                    }
                }
            }

            if (okClient || okServer)
            {
                char itemName[64] = "";
                if (!DisplayNameForType(typeId, itemName, sizeof(itemName)))
                    Prettify(itemKey, itemName, sizeof(itemName));
                LOG("inventory: Added %lldx '%s' (TypeID %u, InstID 0x%llX) [server=%d client=%d].",
                    static_cast<long long>(qty), itemName[0] ? itemName : itemKey, typeId,
                    static_cast<unsigned long long>(id), okServer ? 1 : 0, okClient ? 1 : 0);
                // Force a refresh from the game thread - Player::Ready() should be
                // true here since we just ran engine code successfully.
                *added = credit;
                RefreshImpl(true);
                return true;
            }

            // Both server and client add failed. Log bucket info for diagnosis.
            {
                uint16_t bucketWant = 0;
                const uintptr_t bucketOff = core::GetItemDefBucketTypeOffset();
                uintptr_t dbgDef = 0;
                if (DefForRow(g_itemTableGlobal, typeId, &dbgDef))
                    Read16(dbgDef + bucketOff, &bucketWant);
                LOG_WARN("inventory: add item %u x%lld FAILED (server=%d client=%d) bucketWant=%u clientH=%p serverH=%p",
                         typeId, static_cast<long long>(qty),
                         okServer ? 1 : 0, okClient ? 1 : 0,
                         bucketWant,
                         reinterpret_cast<void*>(clientH), reinterpret_cast<void*>(serverH));
            }
            return false;
        }

        // Splits a request into normal-size stacks: fills stacks that have room
        // first, then opens new ones of at most the item's stack max. Stops when
        // the bag is full (or after kMaxNewStacks) rather than overfilling it.
        bool CommitAdd(uint16_t typeId, int64_t qty)
        {
            constexpr int kMaxNewStacks = 64;
            const int64_t lim = AddStackLimit(typeId);
            int64_t left = qty, total = 0;
            for (int step = 0; left > 0 && step < kMaxNewStacks; ++step)
            {
                int64_t added = 0;
                if (!CommitAddOne(typeId, left, lim, &added) || added <= 0) break;
                left -= added;
                total += added;
            }
            if (total > 0 && left > 0)
                LOG_WARN("inventory: add %u - placed %lld of %lld (stack max %lld); the rest did not fit.",
                         typeId, static_cast<long long>(total), static_cast<long long>(qty),
                         static_cast<long long>(lim));
            if (total > 0)
                g_addState.store(static_cast<int>(Inventory::AddState::Added), std::memory_order_release);
            return total > 0;
        }

        uintptr_t FindSlotByInstanceHelper(uintptr_t holder, int64_t targetInstId)
        {
            if (holder < kMinPointer || targetInstId <= 0) return 0;
            uintptr_t buckets = 0;
            uint32_t  bcount  = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets)) return 0;
            if (!Read32(holder + kOff_InvHolder_Count, &bcount) || bcount > 4096) return 0;

            const uintptr_t stride = SlotStride();
            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bucket = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                if (bucket < kMinPointer) continue;

                uintptr_t slots = 0;
                uint16_t  scount = 0;
                if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) continue;
                if (!Read16(bucket + kOff_InvBucket_Count, &scount) || scount == 0 || scount > 8192) continue;

                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t slot = slots + static_cast<uintptr_t>(i) * stride;
                    uint16_t tid = 0;
                    if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid == 0 || tid == kInvSlot_EmptyType) continue;
                    int64_t inst = 0;
                    if (Read64(slot + kOff_ItemVal_InstanceId, &inst) && inst == targetInstId)
                        return slot;
                }
            }
            return 0;
        }

        // Bulk add ("add X of every item in a category"): the render thread queues
        // a whole batch at once, and the game thread drains it a few per Tick, so
        // hundreds of engine allocations never land in one frame. The counts latch
        // when the queue empties, for the UI to report a summary.
        std::mutex               g_bulkMutex;
        std::vector<AddRequest>  g_bulkQueue; // guarded by g_bulkMutex
        std::atomic<int>         g_bulkTotal{0};
        std::atomic<int>         g_bulkAdded{0};
        std::atomic<int>         g_bulkFailed{0};
        std::atomic<bool>        g_bulkActive{false};

        void RunBulkAdd()
        {
            if (!g_bulkActive.load(std::memory_order_acquire)) return;

            // Drain a bounded slice per game tick so we never stutter the frame.
            // 4 adds per tick = 240/sec at 60 FPS - smooth, fast, safe.
            constexpr int kAddsPerTick = 4;
            for (int i = 0; i < kAddsPerTick; ++i)
            {
                AddRequest req{};
                {
                    std::lock_guard<std::mutex> lk(g_bulkMutex);
                    if (g_bulkQueue.empty()) break;
                    req = g_bulkQueue.back(); // order is irrelevant; pop the cheap end
                    g_bulkQueue.pop_back();
                }
                if (CommitAdd(req.typeId, req.qty))
                    g_bulkAdded.fetch_add(1, std::memory_order_relaxed);
                else
                    g_bulkFailed.fetch_add(1, std::memory_order_relaxed);
            }

            std::lock_guard<std::mutex> lk(g_bulkMutex);
            if (g_bulkQueue.empty())
                g_bulkActive.store(false, std::memory_order_release); // done; counts latch
        }

        // --- Tidy Oversized Stacks: one piece per step, with progress -------
        // Each step moves ONE normal-size piece off an oversized stack: the
        // stack is lowered by the piece, then the piece is added back through
        // CommitAdd (fills a partial stack, else opens a new one). If the add
        // fails the stack is put back, so an interrupted tidy never loses items.
        std::atomic<bool> g_tidyRequested{false};
        std::atomic<bool> g_tidyActive{false};
        std::atomic<int>  g_tidyDone{0};
        std::atomic<int>  g_tidyTotal{0};
        std::atomic<int>  g_tidyResult{-1};   // pieces moved by the last finished run
        std::atomic<int>  g_tidyStop{0};      // 0 finished, 1 bag full, 2 add failed
        std::atomic<int>  g_tidySerial{0};    // bumps when a run ends

        // The pack bucket + its slot array (client holder), or false.
        bool TidyPack(uintptr_t* pack, uintptr_t* slots, uint16_t* count)
        {
            const uintptr_t clientH = CurrentHolder();
            uintptr_t cb = 0; uint32_t bn = 0;
            if (clientH < kMinPointer || !ReadPtr(clientH + kOff_InvHolder_Buckets, &cb) || cb < kMinPointer ||
                !Read32(clientH + kOff_InvHolder_Count, &bn) || !bn || bn > 4096) return false;
            for (uint32_t i = 0; i < bn; ++i)
            {
                uintptr_t b = 0; uint16_t t = 0;
                if (!ReadPtr(cb + static_cast<uintptr_t>(i) * 8, &b) || b < kMinPointer ||
                    !Read16(b + kOff_InvBucket_Type, &t) || t != 1) continue;
                if (!ReadPtr(b + kOff_InvBucket_Slots, slots) || *slots < kMinPointer ||
                    !Read16(b + kOff_InvBucket_Count, count) || !*count) return false;
                *pack = b;
                return true;
            }
            return false;
        }

        void TidyFinish(int stop)
        {
            g_tidyStop.store(stop, std::memory_order_release);
            g_tidyResult.store(g_tidyDone.load(std::memory_order_acquire), std::memory_order_release);
            g_tidyActive.store(false, std::memory_order_release);
            g_tidySerial.fetch_add(1, std::memory_order_acq_rel);
            g_inventoryMutation.fetch_add(1, std::memory_order_release);
            LOG("inventory: tidy %s - %d of %d piece(s) moved.",
                stop == 0 ? "finished" : stop == 1 ? "stopped (bag full)" : "stopped (add failed)",
                g_tidyDone.load(), g_tidyTotal.load());
            RefreshImpl(true);
        }

        void TidyStart()
        {
            uintptr_t pack = 0, slots = 0; uint16_t count = 0;
            if (!TidyPack(&pack, &slots, &count)) return;
            int total = 0;
            const uintptr_t stride = SlotStride();
            for (uint16_t i = 0; i < count; ++i)
            {
                const uintptr_t s = slots + static_cast<uintptr_t>(i) * stride;
                uint16_t tid = 0; int64_t q = 0;
                if (!Read16(s + kOff_InvSlot_TypeId, &tid) || tid == 0 || tid == kInvSlot_EmptyType) continue;
                if (!Read64(s + kOff_InvSlot_Quantity, reinterpret_cast<uint64_t*>(&q)) || q <= 0) continue;
                const int64_t lim = AddStackLimit(tid);
                if (lim > 0 && q > lim) total += static_cast<int>((q - 1) / lim);
            }
            g_tidyDone.store(0, std::memory_order_release);
            g_tidyTotal.store(total, std::memory_order_release);
            g_tidyActive.store(true, std::memory_order_release);
            if (!total) TidyFinish(0);
        }

        // Game thread, paced by the caller.
        void TidyStep()
        {
            uintptr_t pack = 0, slots = 0; uint16_t count = 0;
            if (!TidyPack(&pack, &slots, &count)) { TidyFinish(2); return; }
            const uintptr_t stride = SlotStride();
            for (uint16_t i = 0; i < count; ++i)
            {
                const uintptr_t s = slots + static_cast<uintptr_t>(i) * stride;
                uint16_t tid = 0; int64_t q = 0;
                if (!Read16(s + kOff_InvSlot_TypeId, &tid) || tid == 0 || tid == kInvSlot_EmptyType) continue;
                if (!Read64(s + kOff_InvSlot_Quantity, reinterpret_cast<uint64_t*>(&q)) || q <= 0) continue;
                const int64_t lim = AddStackLimit(tid); // 0 for money / unreadable
                if (lim <= 0 || q <= lim) continue;

                const int64_t piece = (q - lim) < lim ? (q - lim) : lim;
                if (!Write64(s + kOff_InvSlot_Quantity, static_cast<uint64_t>(q - piece))) { TidyFinish(2); return; }
                SyncMirrorRowAt(slots, count, i);
                if (CommitAdd(tid, piece))
                {
                    if (g_tidyDone.fetch_add(1, std::memory_order_acq_rel) + 1 > g_tidyTotal.load() + 2)
                        TidyFinish(2); // safety: never run past the plan
                    return;
                }
                // Not placed (no free room): put the piece back on its stack.
                Write64(s + kOff_InvSlot_Quantity, static_cast<uint64_t>(q));
                SyncMirrorRowAt(slots, count, i);
                TidyFinish(1);
                return;
            }
            TidyFinish(0);
        }

        std::atomic<int> g_oversizedStacks{0};
        std::atomic<int> g_oversizedExtra{0};
        std::mutex       g_oversizedMutex;
        char             g_oversizedList[200] = "";
        std::atomic<int> g_bagUsed{0};
        std::atomic<int> g_bagCap{0};
        std::atomic<int> g_bagFree{0};

        // Game thread, read-only: counts pack stacks above their stack max.
        void CountOversized()
        {
            const uintptr_t clientH = CurrentHolder();
            uintptr_t cb = 0; uint32_t bn = 0;
            if (clientH < kMinPointer || !ReadPtr(clientH + kOff_InvHolder_Buckets, &cb) || cb < kMinPointer ||
                !Read32(clientH + kOff_InvHolder_Count, &bn) || !bn || bn > 4096) return;
            for (uint32_t b = 0; b < bn; ++b)
            {
                uintptr_t pack = 0; uint16_t t = 0;
                if (!ReadPtr(cb + static_cast<uintptr_t>(b) * 8, &pack) || pack < kMinPointer ||
                    !Read16(pack + kOff_InvBucket_Type, &t) || t != 1) continue;
                uintptr_t slots = 0; uint16_t count = 0;
                if (!ReadPtr(pack + kOff_InvBucket_Slots, &slots) || slots < kMinPointer ||
                    !Read16(pack + kOff_InvBucket_Count, &count) || !count) return;
                {
                    uint16_t u = 0, c = 0;
                    if (Read16(pack + kOff_InvBucket_UsedSlots, &u) && Read16(pack + kOff_InvBucket_MaxSlots, &c))
                    {
                        g_bagUsed.store(u, std::memory_order_release);
                        g_bagCap.store(c, std::memory_order_release);
                    }
                }
                int stacks = 0; int64_t extra = 0;
                char list[200] = "";
                const uintptr_t stride = SlotStride();
                int emptyRows = 0;
                for (uint16_t i = 0; i < count; ++i)
                {
                    const uintptr_t s = slots + static_cast<uintptr_t>(i) * stride;
                    uint16_t tid = 0; int64_t q = 0;
                    {
                        uint64_t inst = 0; uint16_t et = 0;
                        if (Read64(s + kOff_ItemVal_InstanceId, &inst) && Read16(s + kOff_InvSlot_TypeId, &et) &&
                            (inst == 0xFFFFFFFFFFFFFFFF || et == 0 || et == kInvSlot_EmptyType)) ++emptyRows;
                    }
                    if (!Read16(s + kOff_InvSlot_TypeId, &tid) || tid == 0 || tid == kInvSlot_EmptyType) continue;
                    if (!Read64(s + kOff_InvSlot_Quantity, reinterpret_cast<uint64_t*>(&q)) || q <= 0) continue;
                    const int64_t lim = AddStackLimit(tid);
                    if (lim <= 0 || q <= lim) continue;
                    ++stacks;
                    extra += (q - 1) / lim; // tiles beyond the first
                    char nm[48] = "";
                    if (!DisplayNameForType(tid, nm, sizeof(nm))) snprintf(nm, sizeof(nm), "Item #%u", tid);
                    char part[96];
                    snprintf(part, sizeof(part), "%s%s %lld (+%lld)", list[0] ? ", " : "", nm,
                             static_cast<long long>(q), static_cast<long long>((q - 1) / lim));
                    if (strlen(list) + strlen(part) < sizeof(list) - 4) strcat_s(list, part);
                    else if (!strstr(list, "...")) strcat_s(list, ", ...");
                }
                {
                    std::lock_guard<std::mutex> lk(g_oversizedMutex);
                    strcpy_s(g_oversizedList, list);
                }
                {
                    const int capFree = g_bagCap.load() - g_bagUsed.load();
                    // Rows the game can still add count as room (GrowBagRows).
                    const int rowRoom = emptyRows + (oRowsResize && MaxBagRows() > count
                                                     ? static_cast<int>(MaxBagRows() - count) : 0);
                    g_bagFree.store(capFree < rowRoom ? capFree : rowRoom, std::memory_order_release);
                }
                g_oversizedStacks.store(stacks, std::memory_order_release);
                g_oversizedExtra.store(static_cast<int>(extra > 100000 ? 100000 : extra), std::memory_order_release);
                return;
            }
        }

        // Runs on the GAME thread, from Tick().
        void RunPendingAdd()
        {
            if (g_tidyRequested.exchange(false, std::memory_order_acq_rel) &&
                !g_tidyActive.load(std::memory_order_acquire))
                TidyStart();
            if (g_tidyActive.load(std::memory_order_acquire))
            {
                // ~25 pieces a second: quick, but the progress is visible.
                static ULONGLONG s_lastTidy = 0;
                const ULONGLONG nowT = GetTickCount64();
                if (nowT - s_lastTidy >= 40) { s_lastTidy = nowT; TidyStep(); }
            }
            {
                static ULONGLONG s_lastCount = 0;
                const ULONGLONG nowC = GetTickCount64();
                if (nowC - s_lastCount >= 2000) { s_lastCount = nowC; CountOversized(); }
            }

            std::vector<AddRequest> toProcess;
            {
                std::lock_guard<std::mutex> lk(g_singleAddMutex);
                if (!g_singleAddQueue.empty())
                {
                    toProcess = std::move(g_singleAddQueue);
                    g_singleAddQueue.clear();
                }
            }

            for (const auto& req : toProcess)
            {
                const bool ok = CommitAdd(req.typeId, req.qty);
                g_addState.store(static_cast<int>(ok ? Inventory::AddState::Added : Inventory::AddState::Failed),
                                 std::memory_order_release);
            }
            RunBulkAdd();
        }
    }

    namespace
    {
        // --- The item catalog -------------------------------------------------
        // The item table is static data: it cannot change while the game runs.
        // So unlike the inventory snapshot this is built ONCE and never
        // refreshed - which matters, because it walks thousands of rows and
        // resolves a name, icon and category for each.
        // Reuses the snapshot's own Item/Group types, so a catalog category is
        // literally the same structure as an inventory category - same labels,
        // same tab, same icon, same ordering rules.
        std::vector<Group> g_catalog;
        bool g_catalogBuilt = false;
        int  g_catalogDiagState = 0;

        void BuildCatalog()
        {
            if (g_catalogBuilt) return;
            EnsureTablesResolved();
            if (!g_itemTableGlobal)
            {
                if (g_catalogDiagState != 1)
                {
                    LOG_WARN("inventory: catalog wait - iteminfo resolver global is missing.");
                    g_catalogDiagState = 1;
                }
                return;
            }

            uintptr_t table = 0;
            if (!ReadPtr(g_itemTableGlobal, &table) || table < kMinPointer)
            {
                if (g_catalogDiagState != 2)
                {
                    LOG_WARN("inventory: catalog wait - iteminfo global=%p has no runtime table (value=%p).",
                             reinterpret_cast<void*>(g_itemTableGlobal), reinterpret_cast<void*>(table));
                    g_catalogDiagState = 2;
                }
                return;
            }
            uint32_t count = 0;
            if (!Read32(table + core::GetTableCountOffset(), &count) || !count || count > 65536)
            {
                if (g_catalogDiagState != 3)
                {
                    LOG_WARN("inventory: catalog wait - table=%p has invalid row count %u at +0x%llX.",
                             reinterpret_cast<void*>(table), static_cast<unsigned>(count),
                             static_cast<unsigned long long>(core::GetTableCountOffset()));
                    g_catalogDiagState = 3;
                }
                return;
            }
            LOG("inventory: catalog table ready - global=%p table=%p rows=%u.",
                reinterpret_cast<void*>(g_itemTableGlobal), reinterpret_cast<void*>(table),
                static_cast<unsigned>(count));
            g_catalogBuilt = true;

            uint32_t named = 0;
            for (uint32_t row = 0; row < count; ++row)
            {
                const uint16_t tid = static_cast<uint16_t>(row);
                if (tid == kInvSlot_EmptyType || tid == 0) continue;
                uintptr_t def = 0;
                if (!DefForRow(g_itemTableGlobal, tid, &def)) continue;

                Item it{};
                it.typeId = tid;
                // readable. Unlike the snapshot there is deliberately no
                // "Item #N" fallback: a row with no name at all is an internal
                // or unused definition, and listing it would just be noise.
                if (!DisplayNameForType(tid, it.name, sizeof(it.name)))
                {
                    if (!KeyForType(tid, it.key, sizeof(it.key))) continue;
                    Prettify(it.key, it.name, sizeof(it.name));
                }
                if (!it.name[0]) continue;
                if (!it.key[0] && !KeyForType(tid, it.key, sizeof(it.key))) it.key[0] = 0;
                if (!IconForType(tid, it.icon, sizeof(it.icon))) it.icon[0] = 0;
                if (!CategoryOfType(tid, &it.cat)) it.cat = kNoCategory;
                it.tier = TierOfType(tid);
                ++named;

                const char* catName = GetItemCategoryLabel(it);
                Group* g = nullptr;
                for (auto& cand : g_catalog)
                    if (_stricmp(cand.label, catName) == 0) { g = &cand; break; }
                if (!g)
                {
                    Group ng{};
                    ng.cat = it.cat;
                    snprintf(ng.label, sizeof(ng.label), "%s", catName);
                    ng.tab[0] = 0;
                    uint16_t order = 9999;
                    GetCategoryInfoByName(catName, &order, ng.icon, sizeof(ng.icon));
                    ng.cat.order = order;
                    g_catalog.push_back(std::move(ng));
                    g = &g_catalog.back();
                }
                g->items.push_back(it);
            }

            for (auto& g : g_catalog)
                std::sort(g.items.begin(), g.items.end(), [](const Item& a, const Item& b) {
                    return _stricmp(a.name, b.name) < 0;
                });
            // Category info / game tab order
            std::sort(g_catalog.begin(), g_catalog.end(), [](const Group& a, const Group& b) {
                if (a.cat.order != b.cat.order) return a.cat.order < b.cat.order;
                return _stricmp(a.label, b.label) < 0;
            });
            LOG("inventory: catalog built - named=%u groups=%u.",
                static_cast<unsigned>(named), static_cast<unsigned>(g_catalog.size()));
        }

        Group* CatGroupAt(int cat)
        {
            BuildCatalog();
            return (cat >= 0 && cat < static_cast<int>(g_catalog.size())) ? &g_catalog[cat] : nullptr;
        }
    }

    bool Inventory::CatalogReady()
    {
        BuildCatalog();
        return !g_catalog.empty();
    }

    int Inventory::CatalogCategoryCount()
    {
        BuildCatalog();
        return static_cast<int>(g_catalog.size());
    }

    const char* Inventory::CatalogCategoryName(int cat)
    {
        const Group* g = CatGroupAt(cat);
        return g ? g->label : "";
    }

    const char* Inventory::CatalogCategoryTab(int cat)
    {
        const Group* g = CatGroupAt(cat);
        return g ? g->tab : "";
    }

    const char* Inventory::CatalogCategoryIcon(int cat)
    {
        const Group* g = CatGroupAt(cat);
        return g ? g->icon : "";
    }

    int Inventory::CatalogItemCount(int cat)
    {
        const Group* g = CatGroupAt(cat);
        return g ? static_cast<int>(g->items.size()) : 0;
    }

    bool Inventory::GetCatalogItem(int cat, int idx, ItemInfo* out)
    {
        if (!out) return false;
        const Group* g = CatGroupAt(cat);
        if (!g || idx < 0 || idx >= static_cast<int>(g->items.size())) return false;
        const Item& it = g->items[idx];
        out->name   = it.name;
        out->key    = it.key;
        out->icon   = it.icon;
        out->qty    = 0; // a catalog entry is a definition, not a stack
        out->typeId = it.typeId;
        out->tier   = it.tier;
        return true;
    }

    uint16_t Inventory::FindTypeIdByKey(const char* key)
    {
        if (!key || !key[0]) return 0;
        BuildCatalog();
        for (const auto& g : g_catalog)
        {
            for (const auto& it : g.items)
            {
                if (_stricmp(it.key, key) == 0)
                    return it.typeId;
            }
        }
        // Fallback: direct table scan in case it had no name or was uncategorized
        if (g_itemTableGlobal)
        {
            uintptr_t table = 0;
            if (ReadPtr(g_itemTableGlobal, &table) && table >= kMinPointer)
            {
                uint32_t count = 0;
                if (Read32(table + core::GetTableCountOffset(), &count) && count > 0 && count <= 65536)
                {
                    char rowKey[64]{};
                    for (uint32_t row = 0; row < count; ++row)
                    {
                        const uint16_t tid = static_cast<uint16_t>(row);
                        if (tid == kInvSlot_EmptyType || tid == 0) continue;
                        if (KeyForType(tid, rowKey, sizeof(rowKey)))
                        {
                            if (_stricmp(rowKey, key) == 0)
                                return tid;
                        }
                    }
                }
            }
        }
        return 0;
    }

    bool Inventory::AddItemByKey(const char* key, int64_t count)
    {
        if (!key || count <= 0) return false;
        uint16_t tid = FindTypeIdByKey(key);
        if (!tid)
        {
            LOG_WARN("inventory: item '%s' not found in item table.", key);
            return false;
        }
        return AddItem(tid, count);
    }

    // Background thread scan for wallet money (WeMod / Heap Scanner from Trinity-1.2.1)
    static void BackgroundCurrencyScan(int64_t origCopper, int64_t copperAmount)
    {
        uintptr_t modBase = 0, modEnd = 0;
        __try {
            HMODULE hMod = GetModuleHandleA(nullptr);
            modBase = reinterpret_cast<uintptr_t>(hMod);
            auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(hMod);
            auto* nt  = reinterpret_cast<IMAGE_NT_HEADERS*>(
                reinterpret_cast<uint8_t*>(hMod) + dos->e_lfanew);
            modEnd = modBase + nt->OptionalHeader.SizeOfImage;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            modEnd = modBase + 0x10000000;
        }

        MEMORY_BASIC_INFORMATION mbi{};
        uintptr_t addr = 0x10000;
        while (VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)) > 0)
        {
            const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
            const size_t    size = mbi.RegionSize;

            const bool writable = (mbi.Protect == PAGE_READWRITE);
            const bool safe =
                mbi.State == MEM_COMMIT && size >= 8 && writable &&
                !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
                !(modEnd > modBase && base >= modBase && base < modEnd);

            if (safe)
            {
                // Heap Scanner disabled: Removed unsafe WeMod memory scanning that caused memory corruption.
            }

            addr = base + size;
            if (addr >= 0x7FFFFFFFFFFF || addr <= base) break;
        }
    }

    // 1. Direct Silver Setter (Sets exact silver balance in bag + server container)
    namespace
    {
        // PE 3663 (live-verified 2026-11-14): the wallet (HUD balance, what
        // shops spend) reads a STANDALONE money item value that no inventory
        // bucket references - only UI wallet entries point at it - and it is
        // copied back over the pack rows. Its layout is the item value's:
        // inst @+0, type u16 @+8, qty @+0x10. Holder walks cannot reach it, so
        // find it by content: every qword-aligned record with the money
        // item's instance id at +0 and its type at +8 gets the new quantity
        // at +0x10 (the copies may already disagree, so not keyed on qty).
        int PatchI64IfEquals(uintptr_t at, int64_t expect, int64_t value)
        {
            __try
            {
                int64_t* q = reinterpret_cast<int64_t*>(at);
                if (*q != expect) return 0;
                *q = value;
                return 1;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
        }

        int ScanRegionForMoney(uint8_t* base, size_t size, uint64_t inst, uint16_t tid,
                               const int64_t* oldQtys, int nOld, int64_t newQty)
        {
            int hits = 0;
            __try
            {
                for (size_t off = 0; off + 0x18 <= size; off += 8)
                {
                    uint64_t* p = reinterpret_cast<uint64_t*>(base + off);
                    // HUD wallet display (live-verified 2026-11-14): the top-right
                    // number is a bare i64 inside UI binding nodes that only apply
                    // deltas (it kept 3047812 - donation while the pack held our
                    // value). Those nodes carry 0x253 markers at value-0x38 /
                    // value-0x30. Marker + exact old balance = display copy. The
                    // HUD redraws it on the next money change.
                    if (off >= 0x38 &&
                        *reinterpret_cast<uint64_t*>(base + off - 0x38) == 0x0000025300000000ULL &&
                        *reinterpret_cast<uint64_t*>(base + off - 0x30) == 0x253ULL)
                    {
                        const int64_t v = static_cast<int64_t>(*p);
                        bool isOld = false;
                        for (int k = 0; k < nOld && !isOld; ++k) isOld = (v == oldQtys[k]);
                        if (isOld && v >= 1000 && v != newQty) // tiny balances: too ambiguous
                        {
                            *reinterpret_cast<int64_t*>(p) = newQty;
                            ++hits;
                            // The HUD's own counter is a hash-map entry with no
                            // marker; one binding node points at it from
                            // value-0x10 (live 2026-11-14: patching only the
                            // nodes left the HUD counting from the old base).
                            const uintptr_t src = *reinterpret_cast<uintptr_t*>(base + off - 0x10);
                            if (src >= 0x10000000000ULL && src < 0x7FF000000000ULL && !(src & 7))
                                hits += PatchI64IfEquals(src, v, newQty);
                            continue;
                        }
                    }
                    if (*p != inst) continue;
                    if (*reinterpret_cast<uint16_t*>(base + off + 8) != tid) continue;
                    int64_t* q = reinterpret_cast<int64_t*>(base + off + 0x10);
                    // Instance id + type identify the money item, but the same
                    // pair also appears in transaction/price records (live:
                    // 100000, 1551). Only a record holding one of the balances
                    // read from the pack copies just before our write is a
                    // balance copy.
                    bool isBalance = false;
                    for (int k = 0; k < nOld && !isBalance; ++k) isBalance = (*q == oldQtys[k]);
                    if (!isBalance || *q == newQty) continue;
                    *q = newQty;
                    ++hits;
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
            return hits;
        }

        void SyncMoneyEverywhereAsync(uint64_t inst, uint16_t tid, const int64_t* oldIn, int nOldIn, int64_t newQty)
        {
            if (!inst || inst == 0xFFFFFFFFFFFFFFFF || inst < 1000 || nOldIn <= 0) return;
            std::array<int64_t, 4> oldQtys{};
            int nOld = 0;
            for (int k = 0; k < nOldIn && nOld < 4; ++k)
                if (oldIn[k] > 0 && oldIn[k] != newQty) oldQtys[nOld++] = oldIn[k];
            if (!nOld) return;
            const int64_t oldQty = oldQtys[0];
            {
                bg::Spawn([inst, tid, oldQtys, nOld, oldQty, newQty] {
                    const ULONGLONG t0 = GetTickCount64();
                    int hits = 0;
                    uintptr_t a = 0x10000;
                    MEMORY_BASIC_INFORMATION mbi{};
                    while (a < 0x7FFFFFFF0000ULL && !bg::Stopping() &&
                           VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)) == sizeof(mbi))
                    {
                        const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
                        if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE &&
                            (mbi.Protect == PAGE_READWRITE) && mbi.RegionSize < 0x40000000)
                            hits += ScanRegionForMoney(reinterpret_cast<uint8_t*>(base), mbi.RegionSize,
                                                       inst, tid, oldQtys.data(), nOld, newQty);
                        a = base + mbi.RegionSize;
                    }
                    LOG("inventory: money sync %lld -> %lld copper: %d record(s) updated in %llu ms.",
                        static_cast<long long>(oldQty), static_cast<long long>(newQty), hits,
                        static_cast<unsigned long long>(GetTickCount64() - t0));
                });
            }
        }
    }

    bool Inventory::SetDirectSilver(int64_t silverAmount)
    {
        if (silverAmount < 0) silverAmount = 0;
        const int64_t copperAmount = silverAmount * 100;
        RefreshImpl(true);

        const uint16_t moneyTid = FindTypeIdByKey("Money_Copper");
        if (moneyTid == 0) return false;

        // ---- Capture original copper BEFORE any writes ----
        int64_t origCopper = 0;
        uint64_t moneyInst = 0;
        for (size_t s = 0; s < g_storages.size(); ++s)
            for (size_t g = 0; g < g_storages[s].groups.size(); ++g)
                for (size_t i = 0; i < g_storages[s].groups[g].items.size(); ++i)
                {
                    const Item& it = g_storages[s].groups[g].items[i];
                    if (it.typeId == moneyTid || (moneyTid == 0 && _stricmp(it.key, "Money_Copper") == 0))
                    {
                        origCopper = it.qty;
                        if (it.slot >= kMinPointer) Read64(it.slot + kOff_ItemVal_InstanceId, &moneyInst);
                        goto origCaptured;
                    }
                }
        origCaptured:;

        // Ensure max stack cap is unlocked for Money_Copper
        uintptr_t moneyDef = 0;
        if (DefForRow(g_itemTableGlobal, moneyTid, &moneyDef))
        {
            Write64(moneyDef + kOff_ItemDef_MaxStackCount, 999999999999ULL);
            Write8(moneyDef + kOff_ItemDef_ApplyMaxStackCap, 0);
        }

        bool written = false;

        // The amount actually in memory right before our first write (the
        // snapshot can already show the target) - the wallet sync needs the
        // OLD value to find the wallet's own copy.
        int64_t memOldCopper = -1;
        uint64_t memInst = 0;
        int64_t oldBalances[4] = {};
        int nOldBalances = 0;

        // A. Write to existing Money_Copper slots in all holders
        auto writeHolderMoney = [&](uintptr_t holder) {
            if (!holder || holder < kMinPointer) return false;
            uintptr_t buckets = 0;
            uint32_t bcount = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets) || !Read32(holder + kOff_InvHolder_Count, &bcount)) return false;
            if (buckets < kMinPointer || bcount == 0 || bcount > 4096) return false;

            bool hWritten = false;
            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bucket = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                if (bucket < kMinPointer) continue;
                uintptr_t slots = 0;
                uint16_t scount = 0;
                if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || !Read16(bucket + kOff_InvBucket_Count, &scount)) continue;
                if (slots < kMinPointer || scount == 0 || scount > 8192) continue;

                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t slot = slots + static_cast<uintptr_t>(i) * SlotStride();
                    uint16_t tid = 0;
                    if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid != moneyTid) continue;
                    {
                        int64_t q = 0;
                        if (Read64(slot + kOff_InvSlot_Quantity, &q) && q > 0 && q != copperAmount)
                        {
                            if (memOldCopper < 0) { memOldCopper = q; Read64(slot + kOff_ItemVal_InstanceId, &memInst); }
                            bool seen = false;
                            for (int k = 0; k < nOldBalances; ++k) seen |= oldBalances[k] == q;
                            if (!seen && nOldBalances < 4) oldBalances[nOldBalances++] = q;
                        }
                    }
                    Write64(slot + kOff_InvSlot_Quantity, copperAmount);
                    hWritten = true;
                }
            }
            return hWritten;
        };

        const uintptr_t clientH = CurrentHolder();
        const uintptr_t serverH = ServerHolder();
        if (writeHolderMoney(clientH)) written = true;
        if (writeHolderMoney(serverH)) written = true;

        for (int c = 0; c < 3; ++c)
        {
            const uintptr_t candChar = CharacterAddr(c);
            if (candChar >= kMinPointer)
            {
                uintptr_t h = HolderForContainer(candChar);
                if (h && writeHolderMoney(h)) written = true;

                uintptr_t sub = 0;
                if (ReadPtr(candChar + kOff_Container_Sub, &sub) && sub >= kMinPointer)
                {
                    uintptr_t subH = 0;
                    if (ReadPtr(sub + kOff_Sub_Holder, &subH) && subH >= kMinPointer)
                        if (writeHolderMoney(subH)) written = true;
                }

                uintptr_t compRoot = 0;
                if (ReadPtr(candChar + 0x68, &compRoot) && compRoot >= kMinPointer)
                {
                    uintptr_t actContainer = 0;
                    if (ReadPtr(compRoot + 0xB8, &actContainer) && actContainer >= kMinPointer)
                    {
                        uintptr_t actH = HolderForContainer(actContainer);
                        if (actH && writeHolderMoney(actH)) written = true;
                    }
                }
            }
        }

        Candidate snap[kMaxCandidates] = {};
        const int n = SnapshotCandidates(snap);
        for (int i = 0; i < n; ++i)
        {
            uintptr_t ch = snap[i].holder ? snap[i].holder : HolderForContainer(snap[i].container);
            if (ch && HolderLooksValid(ch))
            {
                if (writeHolderMoney(ch)) written = true;
            }
        }

        // Also update cached g_storages
        for (size_t s = 0; s < g_storages.size(); ++s)
            for (size_t g = 0; g < g_storages[s].groups.size(); ++g)
                for (size_t i = 0; i < g_storages[s].groups[g].items.size(); ++i)
                {
                    Item& it = g_storages[s].groups[g].items[i];
                    if (it.typeId == moneyTid || (moneyTid == 0 && _stricmp(it.key, "Money_Copper") == 0))
                    {
                        if (Write64(it.slot + kOff_InvSlot_Quantity, copperAmount))
                        {
                            WriteServerMirror(it.bucketIdx, it.slotIdx, it.typeId, it.qty, copperAmount);
                            it.qty = copperAmount;
                            written = true;
                        }
                    }
                }

        // B. If player has no Money_Copper slot yet (brand new save or 0 coins):
        if (!written)
        {
            if (CommitAdd(moneyTid, copperAmount))
            {
                written = true;
            }
            else
            {
                AddItem(moneyTid, copperAmount);
                written = true;
            }
        }

        // The memory injection has been delegated to Wallet Native Hooks.
        // We just update the HUD value through the spoof so the engine saves it automatically upon any transaction.
        if (copperAmount == 0)
            g_walletSpoofValue = -1; // Disable spoof
        else
            g_walletSpoofValue = copperAmount; // Enable spoof

        written = true;

        ConsolidateMoney();
        RefreshImpl(true);
        // The wallet's own money value is outside every holder (see
        // SyncMoneyEverywhereAsync) - bring it and any other copy along.
        if (!nOldBalances && origCopper > 0) oldBalances[nOldBalances++] = origCopper;
        SyncMoneyEverywhereAsync(memInst ? memInst : moneyInst, moneyTid, oldBalances, nOldBalances, copperAmount);
        HudMoneyResync(copperAmount);
        LOG("inventory: SetDirectSilver -> %lld Silver (%lld Copper) [status=%d].", silverAmount, copperAmount, written ? 1 : 0);
        return written;
    }

    // 2. Direct Silver Adder (Adds silver amount to existing balance)
    bool Inventory::AddDirectSilver(int64_t silverAmount)
    {
        if (silverAmount <= 0) return false;
        const int64_t copperAmount = silverAmount * 100;
        RefreshImpl(true);

        const uint16_t moneyTid = FindTypeIdByKey("Money_Copper");
        if (moneyTid == 0) return false;

        // Check current balance
        int64_t curCopper = 0;
        for (size_t s = 0; s < g_storages.size(); ++s)
            for (size_t g = 0; g < g_storages[s].groups.size(); ++g)
                for (size_t i = 0; i < g_storages[s].groups[g].items.size(); ++i)
                {
                    const Item& it = g_storages[s].groups[g].items[i];
                    if (it.typeId == moneyTid || (moneyTid == 0 && _stricmp(it.key, "Money_Copper") == 0))
                    {
                        curCopper = it.qty;
                        break;
                    }
                }

        const int64_t targetSilver = (curCopper + copperAmount) / 100;
        return SetDirectSilver(targetSilver);
    }

    // 3. Spawns Full Silver Pouches (Silver_Pack)
    bool Inventory::SpawnSilverPouches(int64_t count)
    {
        if (count <= 0) return false;
        uint16_t tid = FindTypeIdByKey("Silver_Pack");
        if (!tid)
        {
            LOG_WARN("inventory: Silver_Pack not found in item table.");
            return false;
        }
        return AddItem(tid, count);
    }

    // 4. Liquidates all Full Silver Pouches in bag directly into Silver Coins
    bool Inventory::CashInAllSilverPouches(int64_t* outSilverAdded)
    {
        if (outSilverAdded) *outSilverAdded = 0;
        RefreshImpl(true);

        const uint16_t moneyTid = FindTypeIdByKey("Money_Copper");
        const uint16_t silverPackTid = FindTypeIdByKey("Silver_Pack");

        if (!silverPackTid) return false;

        int64_t addedCopper = 0;
        int pouchesCleared = 0;

        // 1. Scan and wipe from g_storages
        for (size_t s = 0; s < g_storages.size(); ++s)
        {
            for (size_t g = 0; g < g_storages[s].groups.size(); ++g)
            {
                for (size_t i = 0; i < g_storages[s].groups[g].items.size(); ++i)
                {
                    Item& it = g_storages[s].groups[g].items[i];
                    if (it.qty > 0 && (it.typeId == silverPackTid || (it.key && _stricmp(it.key, "Silver_Pack") == 0)))
                    {
                        addedCopper += it.qty * 1000000LL; // 10,000 Silver per Full Silver Pouch
                        Write16(it.slot + kOff_InvSlot_TypeId, kInvSlot_EmptyType);
                        Write64(it.slot + kOff_InvSlot_Quantity, 0);
                        WriteServerMirror(it.bucketIdx, it.slotIdx, kInvSlot_EmptyType, it.qty, 0);
                        it.typeId = kInvSlot_EmptyType;
                        it.qty = 0;
                        ++pouchesCleared;
                    }
                }
            }
        }

        // 2. Scan and wipe from all holders
        auto cleanHolderPouches = [&](uintptr_t holder) {
            if (!holder || holder < kMinPointer) return;
            uintptr_t buckets = 0;
            uint32_t bcount = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets) || !Read32(holder + kOff_InvHolder_Count, &bcount)) return;
            if (buckets < kMinPointer || bcount == 0 || bcount > 4096) return;

            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bucket = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                if (bucket < kMinPointer) continue;
                uintptr_t slots = 0;
                uint16_t scount = 0;
                if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || !Read16(bucket + kOff_InvBucket_Count, &scount)) continue;
                if (slots < kMinPointer || scount == 0 || scount > 8192) continue;

                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t slot = slots + static_cast<uintptr_t>(i) * SlotStride();
                    uint16_t tid = 0;
                    if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid != silverPackTid) continue;
                    Write16(slot + kOff_InvSlot_TypeId, kInvSlot_EmptyType);
                    Write64(slot + kOff_InvSlot_Quantity, 0);
                    WriteServerMirror(b, i, kInvSlot_EmptyType, 0, 0);
                }
            }
            RepairUsedSlots(holder);
        };

        cleanHolderPouches(CurrentHolder());
        cleanHolderPouches(ServerHolder());

        Candidate snap[kMaxCandidates] = {};
        const int n = SnapshotCandidates(snap);
        for (int i = 0; i < n; ++i)
        {
            uintptr_t ch = snap[i].holder ? snap[i].holder : HolderForContainer(snap[i].container);
            if (ch && HolderLooksValid(ch)) cleanHolderPouches(ch);
        }

        if (addedCopper <= 0)
        {
            LOG_WARN("inventory: no Full Silver Pouches found to cash in.");
            return false;
        }

        const int64_t silverToAdd = addedCopper / 100;
        AddDirectSilver(silverToAdd);

        if (outSilverAdded) *outSilverAdded = silverToAdd;
        LOG("inventory: Cashed in %d Full Silver Pouches for +%lld Silver.", pouchesCleared, silverToAdd);
        return true;
    }

    // 5. Adds Camp Provisions & Supplies (Camp Money, Food, Weaponry)
    bool Inventory::AddCampCurrency(int64_t amount)
    {
        if (amount <= 0) return false;
        
        // Instead of AddItem which fails to update the Camp Container, we boost the getter!
        g_campSpoofAddedValue += amount;
        
        // Let's also do AddItem just in case the game needs it for something else
        for (const char* campKey : { "Money_Camp_Money", "Money_Camp_Food", "Money_Camp_Weapon", "Money_Camp_Wood", "Money_Camp_Stone" })
        {
            uint16_t tid = FindTypeIdByKey(campKey);
            if (tid)
            {
                AddItem(tid, amount);
            }
        }
        RefreshImpl(true);
        return true;
    }

    int Inventory::ConsolidateMoney()
    {
        RefreshImpl(true);
        const uint16_t moneyTid = FindTypeIdByKey("Money_Copper");

        // Ensure max stack for Money_Copper in item table is set to 999,999,999,999 so it never splits into 1000.00 slots
        uintptr_t moneyDef = 0;
        if (moneyTid != 0 && DefForRow(g_itemTableGlobal, moneyTid, &moneyDef))
        {
            Write64(moneyDef + kOff_ItemDef_MaxStackCount, 999999999999ULL);
        }

        int64_t totalCopper = 0;
        int duplicateSlotsFound = 0;
        uintptr_t firstSlot = 0;
        uint16_t firstBucket = 0;
        uint16_t firstSlotIdx = 0;

        for (size_t s = 0; s < g_storages.size(); ++s)
        {
            for (size_t g = 0; g < g_storages[s].groups.size(); ++g)
            {
                for (size_t i = 0; i < g_storages[s].groups[g].items.size(); ++i)
                {
                    Item& it = g_storages[s].groups[g].items[i];
                    if (it.typeId == moneyTid || (moneyTid == 0 && _stricmp(it.key, "Money_Copper") == 0))
                    {
                        if (firstSlot == 0)
                        {
                            firstSlot = it.slot;
                            firstBucket = it.bucketIdx;
                            firstSlotIdx = it.slotIdx;
                            totalCopper += it.qty;
                        }
                        else
                        {
                            // Merge and clear duplicate money slot
                            totalCopper += it.qty;
                            Write16(it.slot + kOff_InvSlot_TypeId, kInvSlot_EmptyType);
                            Write64(it.slot + kOff_InvSlot_Quantity, 0);
                            WriteServerMirror(it.bucketIdx, it.slotIdx, kInvSlot_EmptyType, it.qty, 0);
                            it.typeId = kInvSlot_EmptyType;
                            it.qty = 0;
                            ++duplicateSlotsFound;
                        }
                    }
                }
            }
        }

        auto cleanHolderDuplicates = [&](uintptr_t holder, int64_t targetCopper) {
            if (!holder || holder < kMinPointer) return;
            uintptr_t buckets = 0;
            uint32_t bcount = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets) || !Read32(holder + kOff_InvHolder_Count, &bcount))
                return;
            if (buckets < kMinPointer || bcount == 0 || bcount > 4096) return;

            uintptr_t holderFirstSlot = 0;
            int64_t holderCopper = 0;

            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bptr = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bptr)) break;
                if (bptr < kMinPointer) continue;
                uintptr_t slots = 0;
                uint16_t scount = 0;
                if (!ReadPtr(bptr + kOff_InvBucket_Slots, &slots) || !Read16(bptr + kOff_InvBucket_Count, &scount)) continue;
                if (slots < kMinPointer || scount == 0 || scount > 8192) continue;

                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t s = slots + static_cast<uintptr_t>(i) * core::GetSlotStride();
                    uint16_t tid = 0;
                    if (!Read16(s + kOff_InvSlot_TypeId, &tid) || tid == kInvSlot_EmptyType || tid == 0) continue;
                    char key[64] = "";
                    KeyForType(tid, key, sizeof(key));
                    if (tid == moneyTid || (moneyTid == 0 && _stricmp(key, "Money_Copper") == 0) || _stricmp(key, "Money_Copper") == 0)
                    {
                        if (holderFirstSlot == 0)
                        {
                            holderFirstSlot = s;
                            int64_t q = 0;
                            Read64(s + kOff_InvSlot_Quantity, &q);
                            holderCopper += q;
                        }
                        else
                        {
                            // Clear duplicate slot within THIS holder
                            int64_t q = 0;
                            Read64(s + kOff_InvSlot_Quantity, &q);
                            holderCopper += q;
                            Write16(s + kOff_InvSlot_TypeId, kInvSlot_EmptyType);
                            Write64(s + kOff_InvSlot_Quantity, 0);
                            ++duplicateSlotsFound;
                        }
                    }
                }
            }
            if (holderFirstSlot != 0)
            {
                const int64_t finalQty = (targetCopper > 0) ? targetCopper : holderCopper;
                Write64(holderFirstSlot + kOff_InvSlot_Quantity, finalQty);
            }
        };

        const int64_t targetTotal = (totalCopper > 0) ? totalCopper : 0;
        cleanHolderDuplicates(CurrentHolder(), targetTotal);
        cleanHolderDuplicates(ServerHolder(), targetTotal);

        Candidate snap[kMaxCandidates] = {};
        const int n = SnapshotCandidates(snap);
        for (int i = 0; i < n; ++i)
        {
            uintptr_t ch = snap[i].holder ? snap[i].holder : HolderForContainer(snap[i].container);
            if (ch && HolderLooksValid(ch))
            {
                cleanHolderDuplicates(ch, targetTotal);
            }
        }

        if (firstSlot != 0 && totalCopper > 0)
        {
            Write64(firstSlot + kOff_InvSlot_Quantity, totalCopper);
            WriteServerMirror(firstBucket, firstSlotIdx, moneyTid, totalCopper, totalCopper);
        }

        RepairUsedSlots(CurrentHolder());
        RepairUsedSlots(ServerHolder());
        RefreshImpl(true);
        return duplicateSlotsFound;
    }

    int Inventory::ConsolidateAllItems()
    {
        int moneyCleaned = ConsolidateMoney();
        RefreshImpl(true);
        int duplicateSlotsFound = moneyCleaned;

        // Group items by typeId in each storage bucket
        for (size_t s = 0; s < g_storages.size(); ++s)
        {
            for (size_t g = 0; g < g_storages[s].groups.size(); ++g)
            {
                std::unordered_map<uint16_t, size_t> firstItemIndex;
                for (size_t i = 0; i < g_storages[s].groups[g].items.size(); ++i)
                {
                    Item& it = g_storages[s].groups[g].items[i];
                    if (it.typeId == kInvSlot_EmptyType || it.typeId == 0 || it.qty <= 0) continue;
                    if (!IsTypeStackable(it.typeId)) continue;

                    auto itFirst = firstItemIndex.find(it.typeId);
                    if (itFirst == firstItemIndex.end())
                    {
                        firstItemIndex[it.typeId] = i;
                    }
                    else
                    {
                        // Duplicate found! Merge into first item
                        Item& master = g_storages[s].groups[g].items[itFirst->second];
                        master.qty += it.qty;
                        Write64(master.slot + kOff_InvSlot_Quantity, master.qty);
                        WriteServerMirror(master.bucketIdx, master.slotIdx, master.typeId, 0, master.qty);

                        // Clear duplicate slot
                        Write16(it.slot + kOff_InvSlot_TypeId, kInvSlot_EmptyType);
                        Write64(it.slot + kOff_InvSlot_Quantity, 0);
                        WriteServerMirror(it.bucketIdx, it.slotIdx, kInvSlot_EmptyType, it.qty, 0);
                        it.typeId = kInvSlot_EmptyType;
                        it.qty = 0;
                        ++duplicateSlotsFound;
                    }
                }
            }
        }

        // Also sweep through all buckets in client and server holders directly
        auto cleanHolderDuplicates = [&](uintptr_t holder) {
            if (!holder || holder < kMinPointer) return;
            uintptr_t buckets = 0;
            uint32_t bcount = 0;
            if (!ReadPtr(holder + kOff_InvHolder_Buckets, &buckets) || !Read32(holder + kOff_InvHolder_Count, &bcount))
                return;
            if (buckets < kMinPointer || bcount == 0 || bcount > 4096) return;

            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bptr = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bptr)) break;
                if (bptr < kMinPointer) continue;
                uintptr_t slots = 0;
                uint16_t scount = 0;
                if (!ReadPtr(bptr + kOff_InvBucket_Slots, &slots) || !Read16(bptr + kOff_InvBucket_Count, &scount)) continue;
                if (slots < kMinPointer || scount == 0 || scount > 8192) continue;

                std::unordered_map<uint16_t, uintptr_t> firstSlotMap;
                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t slotAddr = slots + static_cast<uintptr_t>(i) * core::GetSlotStride();
                    uint16_t tid = 0;
                    if (!Read16(slotAddr + kOff_InvSlot_TypeId, &tid) || tid == kInvSlot_EmptyType || tid == 0) continue;
                    if (!IsTypeStackable(tid)) continue;

                    auto itSlot = firstSlotMap.find(tid);
                    if (itSlot == firstSlotMap.end())
                    {
                        firstSlotMap[tid] = slotAddr;
                    }
                    else
                    {
                        int64_t qMaster = 0, qDup = 0;
                        Read64(itSlot->second + kOff_InvSlot_Quantity, &qMaster);
                        Read64(slotAddr + kOff_InvSlot_Quantity, &qDup);
                        qMaster += qDup;
                        Write64(itSlot->second + kOff_InvSlot_Quantity, qMaster);

                        Write16(slotAddr + kOff_InvSlot_TypeId, kInvSlot_EmptyType);
                        Write64(slotAddr + kOff_InvSlot_Quantity, 0);
                        ++duplicateSlotsFound;
                    }
                }
            }
        };

        cleanHolderDuplicates(CurrentHolder());
        cleanHolderDuplicates(ServerHolder());

        return duplicateSlotsFound;
    }

    void Inventory::TidyStacks()
    {
        g_tidyRequested.store(true, std::memory_order_release);
    }

    int Inventory::TidyResult()
    {
        return g_tidyResult.load(std::memory_order_acquire);
    }

    Inventory::TidyState Inventory::TidyStatus()
    {
        TidyState s{};
        s.active = g_tidyActive.load(std::memory_order_acquire) || g_tidyRequested.load(std::memory_order_acquire);
        s.done   = g_tidyDone.load(std::memory_order_acquire);
        s.total  = g_tidyTotal.load(std::memory_order_acquire);
        s.stop   = g_tidyStop.load(std::memory_order_acquire);
        s.serial = g_tidySerial.load(std::memory_order_acquire);
        return s;
    }

    void Inventory::BagUsage(int* used, int* cap, int* freeSlots)
    {
        if (used) *used = g_bagUsed.load(std::memory_order_acquire);
        if (cap)  *cap  = g_bagCap.load(std::memory_order_acquire);
        if (freeSlots) *freeSlots = g_bagFree.load(std::memory_order_acquire);
    }

    void Inventory::OverCapList(char* out, size_t n)
    {
        if (!out || !n) return;
        std::lock_guard<std::mutex> lk(g_overCapMutex);
        strncpy_s(out, n, g_overCapList, _TRUNCATE);
    }

    void Inventory::OversizedList(char* out, size_t n)
    {
        if (!out || !n) return;
        std::lock_guard<std::mutex> lk(g_oversizedMutex);
        strncpy_s(out, n, g_oversizedList, _TRUNCATE);
    }

    int Inventory::OversizedStacks(int* extraSlots)
    {
        if (extraSlots) *extraSlots = g_oversizedExtra.load(std::memory_order_acquire);
        return g_oversizedStacks.load(std::memory_order_acquire);
    }

    bool Inventory::AddItem(uint16_t typeId, int64_t qty)
    {
        if (qty < 1) return false;
        if (typeId == kInvSlot_EmptyType || typeId == 0) return false;
        uintptr_t def = 0;
        if (!DefForRow(g_itemTableGlobal, typeId, &def)) return false; // unknown item
        {
            std::lock_guard<std::mutex> lk(g_singleAddMutex);
            g_singleAddQueue.push_back({ typeId, qty });
        }
        g_addState.store(static_cast<int>(AddState::Pending), std::memory_order_release);
        return true;
    }

    Inventory::AddState Inventory::AddStatus()
    {
        return static_cast<AddState>(g_addState.load(std::memory_order_acquire));
    }

    bool Inventory::AddItemsBulk(const uint16_t* typeIds, int count, int64_t qtyEach)
    {
        if (!typeIds || count <= 0 || qtyEach < 1) return false;
        if (g_bulkActive.load(std::memory_order_acquire)) return false; // one bulk at a time

        // Filter to known items up front, on this (render) thread, so the game
        // thread only ever pops requests it can act on and the total it reports
        // is the count it will actually attempt.
        std::vector<AddRequest> batch;
        batch.reserve(static_cast<size_t>(count));
        for (int i = 0; i < count; ++i)
        {
            const uint16_t tid = typeIds[i];
            if (tid == kInvSlot_EmptyType || tid == 0) continue;
            uintptr_t def = 0;
            if (!DefForRow(g_itemTableGlobal, tid, &def)) continue; // unknown item
            batch.push_back({ tid, qtyEach });
        }
        if (batch.empty()) return false;

        const int queued = static_cast<int>(batch.size());
        {
            std::lock_guard<std::mutex> lk(g_bulkMutex);
            g_bulkQueue = std::move(batch);
        }
        g_bulkAdded.store(0, std::memory_order_relaxed);
        g_bulkFailed.store(0, std::memory_order_relaxed);
        g_bulkTotal.store(queued, std::memory_order_release);
        g_bulkActive.store(true, std::memory_order_release); // release last: publishes the queue
        return true;
    }

    Inventory::BulkAdd Inventory::BulkAddStatus()
    {
        BulkAdd s{};
        s.total  = g_bulkTotal.load(std::memory_order_acquire);
        s.added  = g_bulkAdded.load(std::memory_order_acquire);
        s.failed = g_bulkFailed.load(std::memory_order_acquire);
        s.active = g_bulkActive.load(std::memory_order_acquire);
        return s;
    }

    bool Inventory::RemoveItem(int st, int cat, int idx)
    {
        Item* ip = ItemAt(st, cat, idx);
        if (!ip) return false;
        Item& it = *ip;

        // Record into Lost & Sold items tracker
        RecordLostItem(it.typeId, it.qty, it.name, it.key, it.icon, "Deleted via Menu");

        const uintptr_t stride = SlotStride();

        // Fully zero out the client slot except setting typeId to EmptyType (0xFFFF)
        if (it.slot >= kMinPointer)
        {
            memset(reinterpret_cast<void*>(it.slot), 0, stride);
            Write16(it.slot + kOff_InvSlot_TypeId, kInvSlot_EmptyType);
        }

        // ...and the mirrored server slot, or the reconcile restores the item.
        const uintptr_t sh = ServerHolder();
        if (sh)
        {
            uintptr_t sSlot = SlotByPos(sh, it.bucketIdx, it.slotIdx, it.typeId);
            if (sSlot >= kMinPointer)
            {
                memset(reinterpret_cast<void*>(sSlot), 0, stride);
                Write16(sSlot + kOff_InvSlot_TypeId, kInvSlot_EmptyType);
            }
        }

        // Repair bucket occupancy counters
        RepairUsedSlots(CurrentHolder());
        if (sh) RepairUsedSlots(sh);

        it.qty    = 0;
        it.typeId = kInvSlot_EmptyType; // reflect immediately until next Refresh
        return true;
    }

    namespace
    {
        std::mutex g_lostMutex;
        std::vector<Inventory::LostItemRecord> g_lostHistory;
        bool g_lostLoaded = false;

        std::string GetLostFilePath()
        {
            HMODULE mod = nullptr;
            GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(&Inventory::Install), &mod);
            char path[MAX_PATH]{};
            if (mod && GetModuleFileNameA(mod, path, MAX_PATH))
            {
                char* slash = strrchr(path, '\\');
                if (slash)
                {
                    strcpy_s(slash + 1, static_cast<size_t>(path + MAX_PATH - slash - 1), "Trinity_LostItems.txt");
                    return std::string(path);
                }
            }
            return "Trinity_LostItems.txt";
        }
    }

    void Inventory::SaveLostItems()
    {
        std::lock_guard<std::mutex> lk(g_lostMutex);
        const std::string path = GetLostFilePath();
        FILE* fp = _fsopen(path.c_str(), "w", _SH_DENYNO);
        if (!fp) return;

        for (const auto& rec : g_lostHistory)
        {
            fprintf(fp, "%u|%lld|%s|%s|%s|%s|%s\n",
                    rec.typeId, static_cast<long long>(rec.qty),
                    rec.name[0] ? rec.name : "Unknown",
                    rec.key[0] ? rec.key : "none",
                    rec.icon[0] ? rec.icon : "none",
                    rec.source[0] ? rec.source : "Lost",
                    rec.timeStr[0] ? rec.timeStr : "");
        }
        fclose(fp);
    }

    void Inventory::LoadLostItems()
    {
        std::lock_guard<std::mutex> lk(g_lostMutex);
        if (g_lostLoaded) return;
        g_lostLoaded = true;
        g_lostHistory.clear();

        const std::string path = GetLostFilePath();
        FILE* fp = _fsopen(path.c_str(), "r", _SH_DENYNO);
        if (!fp) return;

        char line[512];
        while (fgets(line, sizeof(line), fp))
        {
            char* nl = strpbrk(line, "\r\n");
            if (nl) *nl = 0;
            if (!line[0]) continue;

            LostItemRecord rec{};
            uint32_t tid = 0;
            long long qty = 0;
            char name[64]{}, key[64]{}, icon[96]{}, source[48]{}, timeStr[32]{};

            char* next = nullptr;
            char* token = strtok_s(line, "|", &next);
            if (token) tid = static_cast<uint32_t>(atoi(token));
            token = strtok_s(nullptr, "|", &next);
            if (token) qty = _atoi64(token);
            token = strtok_s(nullptr, "|", &next);
            if (token) snprintf(name, sizeof(name), "%s", token);
            token = strtok_s(nullptr, "|", &next);
            if (token) snprintf(key, sizeof(key), "%s", token);
            token = strtok_s(nullptr, "|", &next);
            if (token) snprintf(icon, sizeof(icon), "%s", token);
            token = strtok_s(nullptr, "|", &next);
            if (token) snprintf(source, sizeof(source), "%s", token);
            token = strtok_s(nullptr, "|", &next);
            if (token) snprintf(timeStr, sizeof(timeStr), "%s", token);

            if (tid > 0 && qty > 0)
            {
                rec.typeId = static_cast<uint16_t>(tid);
                rec.qty    = qty;
                strcpy_s(rec.name, name);
                strcpy_s(rec.key, strcmp(key, "none") != 0 ? key : "");
                strcpy_s(rec.icon, strcmp(icon, "none") != 0 ? icon : "");
                strcpy_s(rec.source, source);
                strcpy_s(rec.timeStr, timeStr);
                g_lostHistory.push_back(rec);
            }
        }
        fclose(fp);
    }

    void Inventory::RecordLostItem(uint16_t typeId, int64_t qty, const char* name, const char* key, const char* icon, const char* source)
    {
        if (typeId == kInvSlot_EmptyType || typeId == 0 || qty <= 0) return;
        LoadLostItems();

        SYSTEMTIME st;
        GetLocalTime(&st);
        char timeBuf[32];
        snprintf(timeBuf, sizeof(timeBuf), "%02d:%02d:%02d", st.wHour, st.wMinute, st.wSecond);

        {
            std::lock_guard<std::mutex> lk(g_lostMutex);
            const char* src = (source && source[0]) ? source : "Sold / Discarded";

            // If same item & source already in top entries, accumulate quantity
            for (auto& existing : g_lostHistory)
            {
                if (existing.typeId == typeId && strcmp(existing.source, src) == 0)
                {
                    existing.qty += qty;
                    snprintf(existing.timeStr, sizeof(existing.timeStr), "%s", timeBuf);
                    goto done_record;
                }
            }

            LostItemRecord rec{};
            rec.typeId = typeId;
            rec.qty    = qty;
            if (name && name[0]) snprintf(rec.name, sizeof(rec.name), "%s", name);
            else snprintf(rec.name, sizeof(rec.name), "Item #%u", typeId);
            if (key && key[0]) snprintf(rec.key, sizeof(rec.key), "%s", key);
            if (icon && icon[0]) snprintf(rec.icon, sizeof(rec.icon), "%s", icon);
            snprintf(rec.source, sizeof(rec.source), "%s", src);
            snprintf(rec.timeStr, sizeof(rec.timeStr), "%s", timeBuf);

            g_lostHistory.insert(g_lostHistory.begin(), rec);
            if (g_lostHistory.size() > 100)
                g_lostHistory.pop_back();
        }

    done_record:
        SaveLostItems();
    }

    int Inventory::GetLostItemsCount()
    {
        LoadLostItems();
        std::lock_guard<std::mutex> lk(g_lostMutex);
        return static_cast<int>(g_lostHistory.size());
    }

    bool Inventory::GetLostItem(int index, LostItemRecord* out)
    {
        if (!out) return false;
        LoadLostItems();
        std::lock_guard<std::mutex> lk(g_lostMutex);
        if (index < 0 || index >= static_cast<int>(g_lostHistory.size())) return false;
        *out = g_lostHistory[index];

        // Self-heal corrupted or truncated icons/names from live item definitions
        if (out->typeId > 0)
        {
            char liveIcon[96]{};
            if (IconForType(out->typeId, liveIcon, sizeof(liveIcon)) && liveIcon[0])
            {
                strcpy_s(out->icon, liveIcon);
                strcpy_s(g_lostHistory[index].icon, liveIcon);
            }
        }
        else if (out->key[0])
        {
            uint16_t tid = FindTypeIdByKey(out->key);
            if (tid > 0)
            {
                out->typeId = tid;
                g_lostHistory[index].typeId = tid;
                char liveIcon[96]{};
                if (IconForType(tid, liveIcon, sizeof(liveIcon)) && liveIcon[0])
                {
                    strcpy_s(out->icon, liveIcon);
                    strcpy_s(g_lostHistory[index].icon, liveIcon);
                }
            }
        }
        return true;
    }

    bool Inventory::RestoreLostItem(int index)
    {
        LoadLostItems();
        LostItemRecord rec{};
        {
            std::lock_guard<std::mutex> lk(g_lostMutex);
            if (index < 0 || index >= static_cast<int>(g_lostHistory.size())) return false;
            rec = g_lostHistory[index];
            g_lostHistory.erase(g_lostHistory.begin() + index);
        }
        SaveLostItems();
        return AddItem(rec.typeId, rec.qty);
    }

    int Inventory::RestoreAllLostItems()
    {
        LoadLostItems();
        std::vector<uint16_t> batchTypes;
        {
            std::lock_guard<std::mutex> lk(g_lostMutex);
            for (const auto& rec : g_lostHistory)
            {
                for (int64_t q = 0; q < rec.qty && q < 999; ++q)
                    batchTypes.push_back(rec.typeId);
            }
            g_lostHistory.clear();
        }
        SaveLostItems();

        if (batchTypes.empty()) return 0;
        if (AddItemsBulk(batchTypes.data(), static_cast<int>(batchTypes.size()), 1))
            return static_cast<int>(batchTypes.size());

        return 0;
    }

    void Inventory::ClearLostItems()
    {
        {
            std::lock_guard<std::mutex> lk(g_lostMutex);
            g_lostHistory.clear();
        }
        SaveLostItems();
    }

    int  Inventory::GetRecentlyRemovedCount()                       { return GetLostItemsCount(); }
    bool Inventory::GetRecentlyRemovedItem(int i, RemovedItemRecord* o) { return GetLostItem(i, o); }
    bool Inventory::RestoreRecentlyRemoved(int i)                   { return RestoreLostItem(i); }
    void Inventory::ClearRecentlyRemoved()                          { ClearLostItems(); }

    bool Inventory::IsTypeIdOwned(uint16_t typeId)
    {
        if (!Player::Ready() || typeId == 0 || typeId == kInvSlot_EmptyType) return false;
        if (g_storages.empty())
            RefreshImpl(false);

        for (const auto& store : g_storages)
        {
            for (const auto& group : store.groups)
            {
                for (const auto& it : group.items)
                {
                    if (it.typeId == typeId && it.qty > 0)
                        return true;
                }
            }
        }
        return false;
    }

    bool Inventory::IsItemKeyOwned(const char* key)
    {
        if (!Player::Ready() || !key || !key[0]) return false;
        if (g_storages.empty())
            RefreshImpl(false);

        for (const auto& store : g_storages)
        {
            for (const auto& group : store.groups)
            {
                for (const auto& it : group.items)
                {
                    if (it.key && _stricmp(it.key, key) == 0 && it.qty > 0)
                        return true;
                }
            }
        }
        return false;
    }

    int Inventory::RestoreCategoryMissing(const char* const* itemKeys, int count)
    {
        if (!Player::Ready() || !itemKeys || count <= 0) return 0;
        RefreshImpl(false);

        std::vector<uint16_t> batch;
        for (int i = 0; i < count; ++i)
        {
            const char* k = itemKeys[i];
            if (!k || !k[0]) continue;
            if (!IsItemKeyOwned(k))
            {
                uint16_t tid = FindTypeIdByKey(k);
                if (tid && tid != kInvSlot_EmptyType)
                {
                    batch.push_back(tid);
                }
            }
        }

        if (batch.empty()) return 0;

        if (AddItemsBulk(batch.data(), static_cast<int>(batch.size()), 1))
            return static_cast<int>(batch.size());

        return 0;
    }

    Inventory::SealedArtifactStatus Inventory::GetSealedArtifactStatus()
    {
        if (!Player::Ready()) return SealedArtifactStatus{};
        RefreshImpl(false);
        SealedArtifactStatus status{};
        status.totalMax = 150;

        for (const auto& store : g_storages)
        {
            for (const auto& group : store.groups)
            {
                for (const auto& it : group.items)
                {
                    if (it.key && strncmp(it.key, "Sealed_Abyss_Artifact_", 22) == 0)
                    {
                        int num = atoi(it.key + 22);
                        if (num >= 1 && num <= 150)
                        {
                            if (!status.owned[num])
                            {
                                status.owned[num] = true;
                                status.totalUniqueOwned++;
                            }
                        }
                    }
                }
            }
        }
        return status;
    }

    int Inventory::AddMissingSealedArtifacts(int targetTotal)
    {
        if (targetTotal < 1) targetTotal = 1;
        if (targetTotal > 150) targetTotal = 150;

        SealedArtifactStatus status = GetSealedArtifactStatus();
        std::vector<uint16_t> batch;

        for (int num = 1; num <= 150 && (status.totalUniqueOwned + static_cast<int>(batch.size())) < targetTotal; ++num)
        {
            if (!status.owned[num])
            {
                char key[64];
                snprintf(key, sizeof(key), "Sealed_Abyss_Artifact_%04d", num);
                uint16_t tid = FindTypeIdByKey(key);
                if (tid && tid != kInvSlot_EmptyType)
                {
                    batch.push_back(tid);
                    status.owned[num] = true;
                }
            }
        }

        if (batch.empty()) return 0;

        if (AddItemsBulk(batch.data(), static_cast<int>(batch.size()), 1))
            return static_cast<int>(batch.size());

        return 0;
    }

    int Inventory::CleanDuplicateSealedArtifacts()
    {
        RefreshImpl(true);
        bool seen[151]{};
        int removed = 0;

        for (int s = 0; s < static_cast<int>(g_storages.size()); ++s)
        {
            for (int g = 0; g < static_cast<int>(g_storages[s].groups.size()); ++g)
            {
                for (int i = static_cast<int>(g_storages[s].groups[g].items.size()) - 1; i >= 0; --i)
                {
                    const auto& it = g_storages[s].groups[g].items[i];
                    if (it.key && strncmp(it.key, "Sealed_Abyss_Artifact_", 22) == 0)
                    {
                        int num = atoi(it.key + 22);
                        if (num >= 1 && num <= 150)
                        {
                            if (seen[num])
                            {
                                if (RemoveItem(s, g, i))
                                    ++removed;
                            }
                            else
                            {
                                seen[num] = true;
                            }
                        }
                    }
                }
            }
        }
        if (removed > 0)
            ForceRefresh();
        return removed;
    }

    uintptr_t Inventory::ClientHolderAddr()
    {
        return CurrentHolder();
    }

    uintptr_t Inventory::ServerHolderAddr()
    {
        return ServerHolder();
    }

    uint64_t Inventory::MutationEpoch() { return g_inventoryMutation.load(std::memory_order_acquire); }
    uintptr_t Inventory::ItemStride() { return SlotStride(); }

    uintptr_t Inventory::FindSlotByInstance(uintptr_t holder, int64_t targetInstId)
    {
        return FindSlotByInstanceHelper(holder, targetInstId);
    }

    int Inventory::FindAndApplyAllHolders(int64_t targetInstId, SlotApplyFn fn, void* userData, uint16_t targetTypeId)
    {
        // A type match cannot authorize overwriting every copy of an item.
        // Equipped companion data is synchronized via native components instead.
        if (targetInstId <= 0 || !fn || IsTransactionActive()) return 0;

        uintptr_t visitedHolders[128] = {};
        int visitedCount = 0;

        auto applyHolder = [&](uintptr_t h) -> int {
            if (h < kMinPointer || !HolderLooksValid(h)) return 0;
            for (int v = 0; v < visitedCount; ++v)
                if (visitedHolders[v] == h) return 0;
            if (visitedCount < 128) visitedHolders[visitedCount++] = h;

            int matchedInHolder = 0;
            __try
            {
                uintptr_t buckets = 0;
                uint32_t  bcount  = 0;
                if (!ReadPtr(h + kOff_InvHolder_Buckets, &buckets)) return 0;
                if (!Read32(h + kOff_InvHolder_Count, &bcount) || bcount > 4096) return 0;

                const uintptr_t stride = SlotStride();
                for (uint32_t b = 0; b < bcount; ++b)
                {
                    uintptr_t bucket = 0;
                    if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                    if (bucket < kMinPointer) continue;

                    uintptr_t slots = 0;
                    uint16_t  scount = 0;
                    if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) continue;
                    if (!Read16(bucket + kOff_InvBucket_Count, &scount) || scount == 0 || scount > 8192) continue;

                    for (uint16_t i = 0; i < scount; ++i)
                    {
                        const uintptr_t slot = slots + static_cast<uintptr_t>(i) * stride;
                        uint16_t tid = 0;
                        if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid == 0 || tid == kInvSlot_EmptyType) continue;
                        int64_t inst = 0;
                        Read64(slot + kOff_ItemVal_InstanceId, &inst);
                        const bool isMatch = inst == targetInstId &&
                                             (targetTypeId == 0 || tid == targetTypeId);
                        if (isMatch)
                        {
                            fn(slot, userData);
                            matchedInHolder++;
                        }
                    }
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
            return matchedInHolder;
        };

        int matched = 0;
        __try
        {
            // 1. Current Client Holder & Server Holder
            matched += applyHolder(CurrentHolder());
            matched += applyHolder(ServerHolder());

            // Never scan arbitrary subcomponent fields or historical captures
            // for write targets: pointer-bearing engine arrays can look like slots.
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}

        return matched;
    }

    int Inventory::SnapshotCandidateHolders(CandidateHolder* out, int maxCount)
    {
        if (!out || maxCount <= 0) return 0;
        Candidate snap[kMaxCandidates] = {};
        const int n = SnapshotCandidates(snap);
        const int toCopy = (n < maxCount) ? n : maxCount;
        for (int i = 0; i < toCopy; ++i)
        {
            out[i].container = snap[i].container;
            out[i].holder    = snap[i].holder;
        }
        return toCopy;
    }

    bool Inventory::SetNoBounty(bool enable)
    {
        // Gating safety: Do NOT modify table definitions during startup / main menu.
        // Wait until player is loaded into world so entity combat flags are not corrupted.
        if (!Player::Ready() && enable)
        {
            return false;
        }

        static int s_activeState = -1;
        const int targetState = enable ? 1 : 0;
        if (s_activeState == targetState) return true;
        s_activeState = targetState;

        EnsureTablesResolved();

        // 1. WantedInfo Table: Zero increase price on crimes
        static uintptr_t s_wantedGlobal = 0;
        static bool      s_wantedLooked = false;
        if (!s_wantedLooked)
        {
            s_wantedLooked = true;
            s_wantedGlobal = FindTableGlobal(kStr_WantedInfoTable);
            LOG(s_wantedGlobal ? "world: WantedInfo table @ %p - No Bounty available."
                               : "world: WantedInfo table not found - bounty price left alone.",
                reinterpret_cast<void*>(s_wantedGlobal));
        }

        int changed = 0;
        uint32_t wantedCount = 0;
        if (s_wantedGlobal)
        {
            uintptr_t table = 0;
            if (ReadPtr(s_wantedGlobal, &table) && table >= kMinPointer)
            {
                if (Read32(table + core::GetTableCountOffset(), &wantedCount) && wantedCount > 0 && wantedCount <= kWantedRows_Max)
                {
                    static std::vector<int64_t> s_origPrice;
                    static std::vector<char>    s_wantedCaptured;
                    if (s_wantedCaptured.size() != wantedCount)
                    {
                        s_origPrice.assign(wantedCount, 0);
                        s_wantedCaptured.assign(wantedCount, 0);
                    }

                    for (uint32_t row = 0; row < wantedCount; ++row)
                    {
                        uintptr_t def = 0;
                        if (!DefForRow(s_wantedGlobal, static_cast<uint16_t>(row), &def) || def < kMinPointer) continue;

                        if (enable)
                        {
                            if (!s_wantedCaptured[row])
                            {
                                int64_t orig = 0;
                                if (!Read64(def + kOff_WantedDef_IncreasePrice, &orig)) continue;
                                s_origPrice[row] = orig;
                                s_wantedCaptured[row] = 1;
                            }
                            if (Write64(def + kOff_WantedDef_IncreasePrice, 0)) ++changed;
                        }
                        else if (s_wantedCaptured[row])
                        {
                            if (Write64(def + kOff_WantedDef_IncreasePrice, static_cast<uint64_t>(s_origPrice[row])))
                                ++changed;
                        }
                    }
                }
            }
        }

        LOG_OK("world: No Bounty %s - price zeroed on %d/%u wanted row(s).",
               enable ? "applied" : "reverted", changed, wantedCount);
        return changed > 0;
    }

    bool Inventory::FindTableLookup3663(const char* name, uintptr_t* lookup, uintptr_t* global)
    {
        BuildTableNames3663();
        for (const auto& tn : g_tableNames3663)
            if (tn.lookup && _stricmp(tn.name, name) == 0)
            {
                *lookup = tn.lookup;
                *global = tn.global;
                return true;
            }
        return false;
    }

    uintptr_t Inventory::FindTableGlobal(const char* name, bool indirect)
    {
        return ::trinity::game::FindTableGlobal(name, indirect);
    }

    bool Inventory::UnlockAllBagSockets(int maxSock, int* modifiedCount)
    {
        if (modifiedCount) *modifiedCount = 0;
        if (maxSock < 0 || maxSock > kSocket_Max || !Player::Ready() || IsTransactionActive()) return false;
        int count = 0;

        // Match Equipment's explicit socket layout; never probe alternate fields.
        const uintptr_t socketOffset = core::GetGameVersion().revision >= 2625
            ? kOff_ItemVal_SocketData : core::GetItemValSocketOffset();

        uintptr_t visitedHolders[2] = {};
        int visitedCount = 0;

        auto processHolder = [&](uintptr_t h, bool server) {
            if (maxSock == 0 || !Player::Ready() || IsTransactionActive()) return;
            if (h < kMinPointer || !HolderLooksValid(h)) return;
            for (int v = 0; v < visitedCount; ++v)
                if (visitedHolders[v] == h) return;
            visitedHolders[visitedCount++] = h;

            uintptr_t buckets = 0;
            uint32_t bcount = 0;
            if (!ReadPtr(h + kOff_InvHolder_Buckets, &buckets) || buckets < kMinPointer) return;
            if (!Read32(h + kOff_InvHolder_Count, &bcount) || bcount == 0 || bcount > 4096) return;

            const uintptr_t stride = SlotStride();
            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bucket = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                if (bucket < kMinPointer) continue;

                uintptr_t slots = 0;
                uint16_t scount = 0;
                if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) continue;
                if (!Read16(bucket + kOff_InvBucket_Count, &scount) || scount == 0 || scount > 8192) continue;

                auto sourceStillCurrent = [&]() {
                    uintptr_t liveBuckets = 0, liveBucket = 0, liveSlots = 0;
                    uint32_t liveBcount = 0;
                    uint16_t liveScount = 0;
                    return Player::Ready() && !IsTransactionActive() &&
                        (server ? ServerHolder() : CurrentHolder()) == h && SlotStride() == stride &&
                        ReadPtr(h + kOff_InvHolder_Buckets, &liveBuckets) && liveBuckets == buckets &&
                        Read32(h + kOff_InvHolder_Count, &liveBcount) && liveBcount == bcount &&
                        ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &liveBucket) && liveBucket == bucket &&
                        ReadPtr(bucket + kOff_InvBucket_Slots, &liveSlots) && liveSlots == slots &&
                        Read16(bucket + kOff_InvBucket_Count, &liveScount) && liveScount == scount;
                };

                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t slot = slots + static_cast<uintptr_t>(i) * stride;
                    uint16_t tid = 0;
                    int64_t qty = 0, inst = 0;
                    if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid == 0 || tid == kInvSlot_EmptyType) continue;
                    if (!Read64(slot + kOff_InvSlot_Quantity, &qty) || qty <= 0) continue;
                    if (!Read64(slot + kOff_ItemVal_InstanceId, &inst) || inst <= 0) continue;

                    char key[64] = {};
                    char name[64] = {};
                    if (!KeyForType(tid, key, sizeof(key)) || !key[0]) continue;
                    DisplayNameForType(tid, name, sizeof(name));
                    const char* cat = DeduceCategoryFromItem(key, name);
                    if (!cat || !cat[0]) continue;

                    if (strstr(cat, "Weapon") || strstr(cat, "Dagger") || strstr(cat, "Shield") ||
                        strstr(cat, "Armor") || strstr(cat, "Helm") || strstr(cat, "Glove") ||
                        strstr(cat, "Boot") || strstr(cat, "Cloak") || strstr(cat, "Necklace") ||
                        strstr(cat, "Earring") || strstr(cat, "Ring") || strstr(cat, "Horse Gear"))
                    {
                        auto slotStillCurrent = [&]() {
                            uint16_t liveTid = 0;
                            int64_t liveQty = 0, liveInst = 0;
                            return sourceStillCurrent() &&
                                Read16(slot + kOff_InvSlot_TypeId, &liveTid) && liveTid == tid &&
                                Read64(slot + kOff_InvSlot_Quantity, &liveQty) && liveQty == qty &&
                                Read64(slot + kOff_ItemVal_InstanceId, &liveInst) && liveInst == inst &&
                                Player::Ready() && !IsTransactionActive();
                        };

                        if (!slotStillCurrent()) return;
                        if (!Equipment::EnsureSocketVector(slot)) continue;
                        const uintptr_t unlockedAddr = slot + socketOffset + 0x10;
                        uint8_t before = 0;
                        if (!Read8(unlockedAddr, &before) || before >= static_cast<uint32_t>(maxSock)) continue;

                        if (!slotStillCurrent()) return;
                        Equipment::OpenAllSockets(slot, maxSock);
                        uint8_t after = 0;
                        if (slotStillCurrent() && Read8(unlockedAddr, &after) &&
                            after > before && after <= static_cast<uint32_t>(maxSock))
                            ++count;
                    }
                }
            }
        };

        // These writes remain inline on the caller's thread. Revalidation narrows
        // stale-pointer exposure but does not serialize against engine mutations.
        processHolder(CurrentHolder(), false);
        processHolder(ServerHolder(), true);

        int eqUnlocked = 0;
        if (Player::Ready() && !IsTransactionActive())
            Equipment::UnlockAllGears(&eqUnlocked);

        if (Player::Ready() && !IsTransactionActive()) ForceRefresh();
        if (modifiedCount) *modifiedCount = count;
        LOG("inventory: Unlocked sockets (up to %d) on %d bag items and %d equipped pieces.", maxSock, count, eqUnlocked);
        return count > 0 || eqUnlocked > 0;
    }

    bool Inventory::RefineAllBagEquipment(int level, int* modifiedCount)
    {
        if (modifiedCount) *modifiedCount = 0;
        if (level < 0 || level > kRefine_Max || !Player::Ready() || IsTransactionActive()) return false;
        int count = 0;

        uintptr_t visitedHolders[2] = {};
        int visitedCount = 0;

        auto processHolder = [&](uintptr_t h, bool server) {
            if (!Player::Ready() || IsTransactionActive()) return;
            if (h < kMinPointer || !HolderLooksValid(h)) return;
            for (int v = 0; v < visitedCount; ++v)
                if (visitedHolders[v] == h) return;
            visitedHolders[visitedCount++] = h;

            uintptr_t buckets = 0;
            uint32_t bcount = 0;
            if (!ReadPtr(h + kOff_InvHolder_Buckets, &buckets) || buckets < kMinPointer) return;
            if (!Read32(h + kOff_InvHolder_Count, &bcount) || bcount == 0 || bcount > 4096) return;

            const uintptr_t stride = SlotStride();
            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bucket = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket)) break;
                if (bucket < kMinPointer) continue;

                uintptr_t slots = 0;
                uint16_t scount = 0;
                if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) continue;
                if (!Read16(bucket + kOff_InvBucket_Count, &scount) || scount == 0 || scount > 8192) continue;

                auto sourceStillCurrent = [&]() {
                    uintptr_t liveBuckets = 0, liveBucket = 0, liveSlots = 0;
                    uint32_t liveBcount = 0;
                    uint16_t liveScount = 0;
                    return Player::Ready() && !IsTransactionActive() &&
                        (server ? ServerHolder() : CurrentHolder()) == h && SlotStride() == stride &&
                        ReadPtr(h + kOff_InvHolder_Buckets, &liveBuckets) && liveBuckets == buckets &&
                        Read32(h + kOff_InvHolder_Count, &liveBcount) && liveBcount == bcount &&
                        ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &liveBucket) && liveBucket == bucket &&
                        ReadPtr(bucket + kOff_InvBucket_Slots, &liveSlots) && liveSlots == slots &&
                        Read16(bucket + kOff_InvBucket_Count, &liveScount) && liveScount == scount;
                };

                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t slot = slots + static_cast<uintptr_t>(i) * stride;
                    uint16_t tid = 0;
                    int64_t qty = 0, inst = 0;
                    if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid == 0 || tid == kInvSlot_EmptyType) continue;
                    if (!Read64(slot + kOff_InvSlot_Quantity, &qty) || qty <= 0) continue;
                    if (!Read64(slot + kOff_ItemVal_InstanceId, &inst) || inst <= 0) continue;

                    char key[64] = {};
                    char name[64] = {};
                    if (!KeyForType(tid, key, sizeof(key)) || !key[0]) continue;
                    DisplayNameForType(tid, name, sizeof(name));
                    const char* cat = DeduceCategoryFromItem(key, name);
                    if (!cat || !cat[0]) continue;

                    if ((strstr(cat, "Weapon") || strstr(cat, "Dagger") || strstr(cat, "Shield") ||
                         strstr(cat, "Armor") || strstr(cat, "Helm") || strstr(cat, "Glove") ||
                         strstr(cat, "Boot") || strstr(cat, "Cloak") || strstr(cat, "Necklace") ||
                         strstr(cat, "Earring") || strstr(cat, "Ring")) &&
                        !strstr(cat, "Tool") && !strstr(name, "Pickaxe") && !strstr(name, "Lantern"))
                    {
                        if (!sourceStillCurrent()) return;
                        uint16_t liveTid = 0, currentLevel = 0;
                        int64_t liveQty = 0, liveInst = 0;
                        if (!Read16(slot + kOff_InvSlot_TypeId, &liveTid) || liveTid != tid ||
                            !Read64(slot + kOff_InvSlot_Quantity, &liveQty) || liveQty != qty ||
                            !Read64(slot + kOff_ItemVal_InstanceId, &liveInst) || liveInst != inst) continue;
                        if (!Read16(slot + kOff_ItemVal_RefineLevel, &currentLevel) || currentLevel == level) continue;
                        if (!Player::Ready() || IsTransactionActive()) return;
                        if (Write16(slot + kOff_ItemVal_RefineLevel, static_cast<uint16_t>(level)))
                            ++count;
                    }
                }
            }
        };

        // Bag writes are still inline, not game-thread queued; header/identity
        // checks cannot eliminate the remaining check-to-write race.
        processHolder(CurrentHolder(), false);
        processHolder(ServerHolder(), true);

        int eqQueued = 0;
        if (Player::Ready() && !IsTransactionActive())
            Equipment::RefineAll(level, &eqQueued);

        if (Player::Ready() && !IsTransactionActive()) ForceRefresh();
        if (modifiedCount) *modifiedCount = count;
        LOG("inventory: Refined %d bag items to +%d; queued refinement for %d equipped pieces.", count, level, eqQueued);
        return count > 0 || eqQueued > 0;
    }

    // ---- Free Crafting -------------------------------------------------------
    // PE 1.0.0.3576, live-verified: the crafting detail panel asks the
    // "can craft" wrapper about the selected recipe from one call site
    // (kSig_CraftPanelCanCraftCall), on the game thread - the same thread as
    // the movement update that drives Inventory::Tick, which does NOT run while
    // the player stands at a station. So the work cannot wait for a tick: the
    // call is redirected through hkPanelCanCraft, which reads the recipe's own
    // definition (exact items @+0x40, stride 0x20; material groups @+0x50,
    // stride 0x18 - e.g. Meliara's Lesser Elixir 0x34B = Empty Bottle x1,
    // "Health Reagent" group 0x9A x2, "Catalyst" group 0xB3 x1), compares with
    // what the pack holds, adds the shortfall through the real add path, and
    // only then lets the game ask "can craft" - so Make is available at once
    // and the craft itself runs unmodified.
    namespace
    {
        // lea r9,[rsp+30h] ; movzx r8d,bx ; mov rcx,[rcx+168h] ; call <can-craft> ; movzx esi,al ; mov rdi,[r15+0C8h]
        constexpr const char* kSig_CraftPanelCanCraftCall =
            "4C 8D 4C 24 30 44 0F B7 C3 48 8B 89 68 01 00 00 E8 ?? ?? ?? ?? 0F B6 F0 49 8B BF C8 00 00 00";
        constexpr size_t kOff_CraftPanelCall = 16;
        // call <recipe lookup> ; mov r12,[rax+50h]
        constexpr const char* kSig_RecipeLookupCall = "8B DE 89 5D C0 8B D6 E8 ?? ?? ?? ?? 4C 8B 60 50";
        constexpr size_t kOff_RecipeLookupCall = 7;
        // call <material-group lookup> ; mov r14,[rax+48h] ; mov ecx,[rax+50h]
        constexpr const char* kSig_GroupLookupCall = "8B D1 E8 ?? ?? ?? ?? 4C 8B 70 48 8B 48 50";
        constexpr size_t kOff_GroupLookupCall = 2;
        // Both lookups open with: mov r11,rsp ; ... ; mov edi,edx ; mov rbx,[rip+table]
        constexpr size_t kOff_Lookup_MovTable = 0x15;

        constexpr uintptr_t kOff_Recipe_Items_3663  = 0x40; // {u16 type, ..., i64 qty @8} stride 0x20
        constexpr uintptr_t kOff_Recipe_Groups_3663 = 0x50; // {u16 group, ..., i64 qty @8} stride 0x18
        // PE 3840 (live 2026-11-29): the def lost its key (now in the row) - both vectors moved -8;
        // entry layouts and ItemGroupInfo members (+0x48) unchanged.
        inline uintptr_t RecipeItemsOff()  { return core::IsStreamedTableLayout() ? 0x38 : kOff_Recipe_Items_3663; }
        inline uintptr_t RecipeGroupsOff() { return core::IsStreamedTableLayout() ? 0x48 : kOff_Recipe_Groups_3663; }
        constexpr uintptr_t kOff_Group_Members = 0x48; // u16[] + u32 count @+8

        using CanCraft_t = uint8_t(__fastcall*)(void*, void*, uint32_t, void*, void*, void*);
        CanCraft_t g_origCanCraft   = nullptr;
        uint8_t*  g_craftCallSite   = nullptr;
        uint8_t   g_craftCallOrig[5] = {};
        uintptr_t g_recipeTableGlob = 0;
        uintptr_t g_groupTableGlob  = 0;

        uintptr_t CallTarget(uintptr_t call)
        {
            int32_t rel = 0;
            if (!mem::ReadBytes(call + 1, &rel, 4)) return 0;
            return call + 5 + static_cast<intptr_t>(rel);
        }

        uintptr_t LookupTableGlobal(uintptr_t fn)
        {
            uint8_t op[3] = {};
            if (!fn || !mem::ReadBytes(fn + kOff_Lookup_MovTable, op, 3) ||
                op[0] != 0x48 || op[1] != 0x8B || op[2] != 0x1D)
                return 0;
            return mem::ResolveRipAt(fn + kOff_Lookup_MovTable, 7);
        }

        uintptr_t TableEntry(uintptr_t glob, uint32_t id)
        {
            uintptr_t def = 0;
            if (id > 0xFFFF || !DefForRow(glob, static_cast<uint16_t>(id), &def)) return 0;
            return def;
        }

        // Total quantity of `type` across the pack bucket(s) (bucket type 1) of
        // the client holder - the storage crafting draws from.
        int64_t PackCount(uint16_t type)
        {
            const uintptr_t h = CurrentHolder();
            uintptr_t buckets = 0;
            uint32_t  bcount  = 0;
            if (!h || !ReadPtr(h + kOff_InvHolder_Buckets, &buckets) || buckets < kMinPointer) return -1;
            if (!Read32(h + kOff_InvHolder_Count, &bcount) || bcount == 0 || bcount > 4096) return -1;
            int64_t total = 0;
            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bucket = 0, slots = 0;
                uint16_t  bt = 0, scount = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket) || bucket < kMinPointer) continue;
                if (!Read16(bucket + kOff_InvBucket_Type, &bt) || bt != 1) continue;
                if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) continue;
                if (!Read16(bucket + kOff_InvBucket_Count, &scount) || scount > 8192) continue;
                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t slot = slots + static_cast<uintptr_t>(i) * SlotStride();
                    uint16_t tid = 0;
                    int64_t  q   = 0;
                    if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid != type) continue;
                    if (Read64(slot + kOff_InvSlot_Quantity, &q) && q > 0) total += q;
                }
            }
            return total;
        }

        // Every type's total in the pack bucket(s), in one pass.
        bool PackCounts(std::unordered_map<uint16_t, int64_t>& out)
        {
            out.clear();
            const uintptr_t h = CurrentHolder();
            uintptr_t buckets = 0;
            uint32_t  bcount  = 0;
            if (!h || !ReadPtr(h + kOff_InvHolder_Buckets, &buckets) || buckets < kMinPointer) return false;
            if (!Read32(h + kOff_InvHolder_Count, &bcount) || bcount == 0 || bcount > 4096) return false;
            for (uint32_t b = 0; b < bcount; ++b)
            {
                uintptr_t bucket = 0, slots = 0;
                uint16_t  bt = 0, scount = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket) || bucket < kMinPointer) continue;
                if (!Read16(bucket + kOff_InvBucket_Type, &bt) || bt != 1) continue;
                if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) continue;
                if (!Read16(bucket + kOff_InvBucket_Count, &scount) || scount > 8192) continue;
                for (uint16_t i = 0; i < scount; ++i)
                {
                    const uintptr_t slot = slots + static_cast<uintptr_t>(i) * SlotStride();
                    uint16_t tid = 0;
                    int64_t  q   = 0;
                    if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid == 0 || tid == kInvSlot_EmptyType) continue;
                    if (Read64(slot + kOff_InvSlot_Quantity, &q) && q > 0) out[tid] += q;
                }
            }
            return true;
        }

        // First material the pack is short of for `recipe`: its type and the
        // missing amount. For a group slot any single member that already
        // covers the amount satisfies it; otherwise the group's first member
        // (the one the station shows) is topped up. Amounts are scaled by
        // kFreeCraftBatch so the player can craft that many in one go.
        constexpr int64_t kFreeCraftBatch = 10;

        bool FirstShortfall(uint16_t recipe, uint16_t skip, uint16_t* outType, int64_t* outQty)
        {
            const uintptr_t r = TableEntry(g_recipeTableGlob, recipe);
            if (!r) return false;

            uintptr_t list = 0;
            uint32_t  n    = 0;
            if (ReadPtr(r + RecipeItemsOff(), &list) && list >= kMinPointer &&
                Read32(r + RecipeItemsOff() + 8, &n) && n <= 16)
            {
                for (uint32_t i = 0; i < n; ++i)
                {
                    const uintptr_t e = list + static_cast<uintptr_t>(i) * 0x20;
                    uint16_t type = 0;
                    int64_t  need = 0;
                    if (!Read16(e, &type) || type == 0xFFFF || type == skip || !Read64(e + 8, &need)) continue;
                    if (need < 1 || need > 9999) continue;
                    need *= kFreeCraftBatch;
                    const int64_t have = PackCount(type);
                    if (have < 0) return false;
                    if (have < need) { *outType = type; *outQty = need - have; return true; }
                }
            }

            list = 0; n = 0;
            if (ReadPtr(r + RecipeGroupsOff(), &list) && list >= kMinPointer &&
                Read32(r + RecipeGroupsOff() + 8, &n) && n <= 16)
            {
                for (uint32_t i = 0; i < n; ++i)
                {
                    const uintptr_t e = list + static_cast<uintptr_t>(i) * 0x18;
                    uint16_t grp = 0;
                    int64_t  need = 0;
                    if (!Read16(e, &grp) || grp == 0xFFFF || !Read64(e + 8, &need)) continue;
                    if (need < 1 || need > 9999) continue;
                    need *= kFreeCraftBatch;
                    const uintptr_t g = TableEntry(g_groupTableGlob, grp);
                    uintptr_t memb = 0;
                    uint32_t  mn  = 0;
                    if (!g || !ReadPtr(g + kOff_Group_Members, &memb) || memb < kMinPointer ||
                        !Read32(g + kOff_Group_Members + 8, &mn) || mn == 0 || mn > 512)
                        continue;
                    bool covered = false;
                    uint16_t first = 0xFFFF;
                    int64_t  firstHave = 0;
                    for (uint32_t m = 0; m < mn && !covered; ++m)
                    {
                        uint16_t t = 0;
                        if (!Read16(memb + m * 2, &t) || t == 0xFFFF) continue;
                        const int64_t have = PackCount(t);
                        if (have < 0) return false;
                        if (first == 0xFFFF) { first = t; firstHave = have; }
                        if (have >= need) covered = true;
                    }
                    if (!covered && first != 0xFFFF)
                    {
                        *outType = first;
                        *outQty  = need - firstHave;
                        return true;
                    }
                }
            }
            return false;
        }

        // Every item type the recipe can consume: its exact items plus every
        // member of its material groups (capped - groups list a few dozen).
        void RecipeMaterialTypes(uint16_t recipe, std::vector<uint16_t>& out)
        {
            out.clear();
            const uintptr_t r = TableEntry(g_recipeTableGlob, recipe);
            if (!r) return;
            uintptr_t list = 0;
            uint32_t  n    = 0;
            if (ReadPtr(r + RecipeItemsOff(), &list) && list >= kMinPointer &&
                Read32(r + RecipeItemsOff() + 8, &n) && n <= 16)
                for (uint32_t i = 0; i < n; ++i)
                {
                    uint16_t t = 0;
                    if (Read16(list + static_cast<uintptr_t>(i) * 0x20, &t) && t != 0xFFFF) out.push_back(t);
                }
            list = 0; n = 0;
            if (ReadPtr(r + RecipeGroupsOff(), &list) && list >= kMinPointer &&
                Read32(r + RecipeGroupsOff() + 8, &n) && n <= 16)
                for (uint32_t i = 0; i < n; ++i)
                {
                    uint16_t grp = 0;
                    if (!Read16(list + static_cast<uintptr_t>(i) * 0x18, &grp) || grp == 0xFFFF) continue;
                    const uintptr_t g = TableEntry(g_groupTableGlob, grp);
                    uintptr_t memb = 0;
                    uint32_t  mn   = 0;
                    if (!g || !ReadPtr(g + kOff_Group_Members, &memb) || memb < kMinPointer ||
                        !Read32(g + kOff_Group_Members + 8, &mn) || mn == 0 || mn > 512)
                        continue;
                    for (uint32_t m = 0; m < mn && m < 256; ++m)
                    {
                        uint16_t t = 0;
                        if (Read16(memb + m * 2, &t) && t != 0xFFFF &&
                            std::find(out.begin(), out.end(), t) == out.end())
                            out.push_back(t);
                    }
                }
        }

        // Count of successful "short of" top-ups (lets UI hooks tell whether a
        // selection just made a recipe affordable).
        uint32_t g_freeCraftTopUps = 0;

        bool AddNow(uint16_t recipe, uint16_t type, int64_t qty, const char* why)
        {
            if (!Inventory::AddItem(type, qty)) return false; // another add pending, or refused
            RunPendingAdd();
            const bool ok = Inventory::AddStatus() == Inventory::AddState::Added;
            LOG("freecraft: recipe 0x%X %s item 0x%X x%lld - %s.", recipe, why, type,
                static_cast<long long>(qty), ok ? "added" : "add failed");
            return ok;
        }

        // Material counts per recipe as of its last panel query. The panel
        // re-queries a recipe right after it is crafted, so a drop since then is
        // what the craft consumed - it is added back (real free craft). Kept per
        // recipe because the panel queries several recipes in a row (the
        // selected one and its neighbours); a single "last recipe" snapshot was
        // overwritten before the post-craft query (live: Thick Hide 36 -> 35).
        struct CraftSnap
        {
            ULONGLONG at = 0;
            std::vector<std::pair<uint16_t, int64_t>> counts;
        };
        std::unordered_map<uint16_t, CraftSnap> g_snaps;
        constexpr ULONGLONG kSnapMaxAgeMs = 10 * 60 * 1000;

        // Materials Free Crafting put into the pack that were not the player's
        // ("on loan"). A craft uses loaned units first, so only the player's
        // own units are refunded; whatever is still on loan when the player
        // leaves the station is taken back (FreeCraftTick), so the inventory
        // ends exactly where it started.
        std::unordered_map<uint16_t, int64_t> g_lent;
        ULONGLONG g_lastPanelAt = 0;

        void FreeCraftNow(uint16_t recipe, uint16_t skip)
        {
            const ULONGLONG now = GetTickCount64();
            g_lastPanelAt = now;

            // 0. Forget stale snapshots so an old one can never refund a drop
            //    that happened long after (selling, dropping, ...).
            for (auto it = g_snaps.begin(); it != g_snaps.end();)
                it = (now - it->second.at > kSnapMaxAgeMs) ? g_snaps.erase(it) : std::next(it);

            std::unordered_map<uint16_t, int64_t> have;
            const auto countOf = [&have](uint16_t t) { const auto f = have.find(t); return f == have.end() ? int64_t(0) : f->second; };

            // 1. Refund what the last craft of this recipe consumed.
            if (const auto it = g_snaps.find(recipe); it != g_snaps.end() && PackCounts(have))
                for (const auto& [type, before] : it->second.counts)
                {
                    const int64_t cur = countOf(type);
                    if (cur >= before) continue;
                    const int64_t used = before - cur;
                    int64_t& lent = g_lent[type];
                    const int64_t fromLoan = used < lent ? used : lent;
                    lent -= fromLoan;
                    const int64_t own = used - fromLoan; // the player's own units
                    if (own > 0 && !AddNow(recipe, type, own, "used"))
                        break;
                }

            // 2. Top up anything still short. At most one add per material type,
            //    so a count that somehow does not move can never loop.
            uint16_t done[16];
            int nd = 0;
            while (nd < 16)
            {
                uint16_t type = 0;
                int64_t  qty  = 0;
                if (!FirstShortfall(recipe, skip, &type, &qty)) break;
                bool seen = false;
                for (int i = 0; i < nd; ++i) seen |= done[i] == type;
                if (seen) break;
                done[nd++] = type;
                if (!AddNow(recipe, type, qty, "short of")) break;
                ++g_freeCraftTopUps;
                g_lent[type] += qty;
            }

            // 3. Remember the counts the next craft will be measured against.
            if (!PackCounts(have)) return;
            std::vector<uint16_t> types;
            RecipeMaterialTypes(recipe, types);
            CraftSnap& snap = g_snaps[recipe];
            snap.at = now;
            snap.counts.clear();
            for (const uint16_t t : types)
            {
                if (t == skip) continue; // the item being upgraded is never given back
                const int64_t c = countOf(t);
                if (c > 0) snap.counts.emplace_back(t, c);
            }
            // A refund of one recipe restores materials other recipes share;
            // bring their snapshots up to date so the same drop is not
            // refunded twice.
            for (auto& [rid, other] : g_snaps)
            {
                if (rid == recipe) continue;
                for (auto& [t, c] : other.counts)
                {
                    const int64_t cur = countOf(t);
                    if (cur > c) c = cur;
                }
            }
        }

        bool SafeFreeCraftNow(uint16_t recipe, uint16_t skip)
        {
            __try { FreeCraftNow(recipe, skip); return true; }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }

        uint8_t __fastcall hkPanelCanCraft(void* a, void* b, uint32_t recipe, void* d, void* e, void* f)
        {
            if (State::Get().freeCraft && !Inventory::IsTransactionActive())
                SafeFreeCraftNow(static_cast<uint16_t>(recipe), 0xFFFF);
            return g_origCanCraft(a, b, recipe, d, e, f);
        }

        // Refinement (smithy "Equipped Gear"): the panel finds the refinement
        // recipe for a gear item with kSig_RefineFindRecipe(ctx, item, flag) -
        // item +8 = type, +0xA = level - which caches the recipe id at
        // ctx+0x378 and returns true when there is one. The refine screen does
        // not go through the crafting planner, so it gets its own hook; the
        // gear itself (the recipe's base entry) is excluded from top-up/refund.
        // PE 3840 @ 0x1405A7720: the ctx fields moved +0x20 (recipe +0x378 -> +0x398).
        constexpr const char* kSig_RefineFindRecipe =
            "48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 57 41 54 41 55 41 56 41 57 "
            "48 83 EC 20 45 0F B6 E8 48 8B F2 48 8B E9 41 BF FF FF 00 00 66 44 39 B9 98 03 00 00";
        constexpr uintptr_t kOff_RefineCtx_Recipe = 0x398;
        constexpr uintptr_t kOff_RefineItem_Type  = 0x08;

        using RefineFind_t = bool(__fastcall*)(uintptr_t ctx, uintptr_t item, uint8_t flag);
        RefineFind_t oRefineFind = nullptr;
        void* g_refineFindTarget = nullptr;

        // The refine item lives on the game thread's stack, which sits far below
        // kMinPointer - mem::Read16 rejects it, so read it under SEH directly.
        bool ReadStackU16(uintptr_t addr, uint16_t* out)
        {
            if (addr < 0x10000) return false;
            __try { *out = *reinterpret_cast<volatile uint16_t*>(addr); return true; }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }

        bool __fastcall hkRefineFind(uintptr_t ctx, uintptr_t item, uint8_t flag)
        {
            const bool found = oRefineFind(ctx, item, flag);
            if (found && State::Get().freeCraft && !Inventory::IsTransactionActive())
            {
                uint16_t recipe = 0xFFFF, base = 0xFFFF;
                if (Read16(ctx + kOff_RefineCtx_Recipe, &recipe) && recipe != 0xFFFF &&
                    ReadStackU16(item + kOff_RefineItem_Type, &base))
                    SafeFreeCraftNow(recipe, base);
            }
            return found;
        }

        // Kuku Pot upgrade tree (UIGamePlayControlRoot_KukuEnchant, e.g. Kuku
        // Cooler): it never calls the crafting-panel can-craft check, so the
        // panel hook misses it. Selecting a node first runs f(ui, node) (PE
        // 3663: 0x141262AF0), which reads the recipe key at node+0xDA and only
        // then evaluates craftability (the '+' badge / Make button) and builds
        // the material list. Topping up here, before the original runs, makes
        // the node craftable in the same click (live-traced: keys 0x2AB3 Kuku
        // Pot, 0x302 Kuku Cooler). Topping up later (at the material list,
        // 0x141255AC0) left Make greyed until the tree was reopened.
        // PE 3840 @ 0x1412E10A0 (node +0xDA recipe / +0xDC cant-make unchanged).
        constexpr const char* kSig_KukuNodeSelect =
            "48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 57 41 56 41 57 48 83 EC 50 48 8B EA 48 8B F1 45 33 C0 "
            "48 89 91 A8 02 00 00";
        constexpr uintptr_t kOff_KukuNode_Recipe = 0xDA;
        constexpr uintptr_t kOff_KukuNode_CantMake = 0xDC; // u8, 1 = Make greyed
        using KukuNodeSelect_t = uintptr_t(__fastcall*)(uintptr_t ui, uintptr_t node);
        KukuNodeSelect_t oKukuNodeSelect = nullptr;
        void* g_kukuNodeSelectTarget = nullptr;

        uintptr_t __fastcall hkKukuNodeSelect(uintptr_t ui, uintptr_t node)
        {
            uint16_t recipe = 0xFFFF;
            if (node && State::Get().freeCraft && !Inventory::IsTransactionActive() &&
                ReadStackU16(node + kOff_KukuNode_Recipe, &recipe) && recipe != 0xFFFF)
            {
                const uint32_t before = g_freeCraftTopUps;
                SafeFreeCraftNow(recipe, 0xFFFF);
                // The node's 'cannot make' byte (+0xDC, written by the node
                // init 0x140EAC870 when the tree opens) is only re-read here,
                // never recomputed, so Make stayed greyed until a reopen.
                // Clear it only when this click actually topped materials up -
                // nodes locked for other reasons are left alone.
                if (g_freeCraftTopUps != before)
                {
                    __try
                    {
                        volatile uint8_t* cant = reinterpret_cast<volatile uint8_t*>(node + kOff_KukuNode_CantMake);
                        if (*cant) { *cant = 0; LOG("freecraft: kuku node recipe 0x%X made craftable after top-up.", recipe); }
                    }
                    __except (EXCEPTION_EXECUTE_HANDLER) {}
                }
            }
            return oKukuNodeSelect(ui, node);
        }

        void FreeCraftInstall()
        {
            void* page = Friendly::SpareCavePage();
            if (!page) { LOG_WARN("freecraft: no cave page reserved - Free Crafting unavailable."); return; }

            const uintptr_t m = mem::FindPattern(kSig_CraftPanelCanCraftCall);
            if (!m || mem::CountMatches(kSig_CraftPanelCanCraftCall) != 1)
            { LOG_WARN("freecraft: crafting panel call site not found/unique - Free Crafting unavailable."); return; }
            const uintptr_t rl = mem::FindPattern(kSig_RecipeLookupCall);
            const uintptr_t gl = mem::FindPattern(kSig_GroupLookupCall);
            g_recipeTableGlob = rl ? LookupTableGlobal(CallTarget(rl + kOff_RecipeLookupCall)) : 0;
            g_groupTableGlob  = gl ? LookupTableGlobal(CallTarget(gl + kOff_GroupLookupCall)) : 0;
            // PE 3663 rewrote the lookups; resolve the same tables by name.
            if (!g_recipeTableGlob) g_recipeTableGlob = FindTableGlobal("multichangeinfo");
            if (!g_groupTableGlob)  g_groupTableGlob  = FindTableGlobal(kStr_ItemGroupInfoTable);
            if (!g_recipeTableGlob || !g_groupTableGlob)
            { LOG_WARN("freecraft: recipe/group tables not resolved - Free Crafting unavailable."); return; }

            uint8_t* site = reinterpret_cast<uint8_t*>(m + kOff_CraftPanelCall);
            const uintptr_t canCraft = CallTarget(reinterpret_cast<uintptr_t>(site));

            uint8_t* cave = static_cast<uint8_t*>(page);
            g_origCanCraft = reinterpret_cast<CanCraft_t>(canCraft);
            // jmp [rip] ; dq hkPanelCanCraft  (the DLL is out of rel32 reach)
            uint8_t stub[14] = { 0xFF, 0x25, 0, 0, 0, 0 };
            const uint64_t det = reinterpret_cast<uint64_t>(&hkPanelCanCraft);
            std::memcpy(stub + 6, &det, 8);
            std::memcpy(cave, stub, sizeof(stub));
            FlushInstructionCache(GetCurrentProcess(), cave, sizeof(stub));

            const int64_t rel = reinterpret_cast<intptr_t>(cave) - reinterpret_cast<intptr_t>(site + 5);
            if (rel < INT32_MIN || rel > INT32_MAX) { LOG_WARN("freecraft: cave out of rel32 range."); return; }
            uint8_t patch[5] = { 0xE8 };
            const int32_t r32 = static_cast<int32_t>(rel);
            std::memcpy(patch + 1, &r32, 4);
            std::memcpy(g_craftCallOrig, site, 5);
            if (!mem::PatchMemory(reinterpret_cast<uintptr_t>(site), patch, 5))
            { LOG_WARN("freecraft: could not patch the panel call site."); return; }
            g_craftCallSite = site;

            mem::InstallHook("freecraft: refine recipe lookup", kSig_RefineFindRecipe,
                             "Free Crafting will not cover refinement",
                             &hkRefineFind, &oRefineFind, &g_refineFindTarget, 2);
            mem::InstallHook("freecraft: kuku tree node select", kSig_KukuNodeSelect,
                             "Free Crafting will not cover the Kuku Pot upgrade tree",
                             &hkKukuNodeSelect, &oKukuNodeSelect, &g_kukuNodeSelectTarget, 2);
            LOG_OK("freecraft: panel hook @ 0x%p -> cave 0x%p (can-craft 0x%p, recipes 0x%p, groups 0x%p)",
                   site, cave, reinterpret_cast<void*>(canCraft),
                   reinterpret_cast<void*>(g_recipeTableGlob), reinterpret_cast<void*>(g_groupTableGlob));
        }

        void FreeCraftRemove()
        {
            if (g_craftCallSite)
                mem::PatchMemory(reinterpret_cast<uintptr_t>(g_craftCallSite), g_craftCallOrig, 5);
            g_craftCallSite = nullptr;
            mem::RemoveHook(&g_refineFindTarget);
            mem::RemoveHook(&g_kukuNodeSelectTarget);
            // The cave page stays: a thread may still be inside it.
        }

        // Infinite Quick-Use Items (PE 3663, live-traced 2026-11-15): eating
        // from the quick-use bar or the inventory screen both reach the server
        // removal pass f(txn, out): txn+0x18 = records (stride 0xE0, each a
        // TrItemValue: type u16 +0x08, quantity i64 +0x10 = amount to take),
        // txn+0x20 = u32 count. Zero the amount for records whose item type
        // sits on the quick-use bar.
        //
        // The quick-use bar lives in the player's EquipSlotActorComponent
        // (owner +0x68 -> actor, actor +0x38 -> comp), in a second array beside
        // the gear table: comp+0x58 -> records (stride 0x110: u16 slot no +0x00,
        // TrItemValue +0x08, so item type at +0x10), u32 count at comp+0x60.
        // Slot 0 is the equipped ammo slot (arrows, type 1 on PE 3663), slots
        // 1-0x0D hold other gear, and slot numbers from 0x0E up are the
        // quick-use bar.
        constexpr uint16_t kAmmoSlot = 0x00;
        constexpr uint16_t kQuickUseFirstSlot = 0x0E;

        // Equip slot number holding `type`, or -1.
        int FindEquipSlotOfType(uint16_t type)

        {
            if (type == 0 || type == kInvSlot_EmptyType) return -1;
            uintptr_t owner = Player::GetControlledOwner(), actor = 0, comp = 0, recs = 0;
            uint32_t n = 0;
            if (owner < kMinPointer || !mem::ReadPtr(owner + kOff_Owner_Actor, &actor) || actor < kMinPointer ||
                !mem::ReadPtr(actor + 0x38, &comp) || comp < kMinPointer ||
                !mem::ReadPtr(comp + 0x58, &recs) || recs < kMinPointer ||
                !mem::Read32(comp + 0x60, &n) || n == 0 || n > 64)
                return -1;
            for (uint32_t i = 0; i < n; ++i)
            {
                const uintptr_t r = recs + static_cast<uintptr_t>(i) * 0x110;
                uint16_t slot = 0, t = 0;
                if (!mem::Read16(r, &slot) || !mem::Read16(r + 0x10, &t)) return -1;
                if (slot != 0xFFFF && t == type) return slot;
            }
            return -1;
        }
        constexpr const char* kSig_ApplyRemovals =
            "48 89 5C 24 10 48 89 6C 24 18 56 57 41 56 48 83 EC 30 48 8B F9 4C 8B F2 48 8B 49 10 E8";
        using ApplyRemovals_t = uint32_t*(__fastcall*)(uintptr_t txn, uint32_t* out);
        ApplyRemovals_t oApplyRemovals = nullptr;
        void* g_applyRemovalsTarget = nullptr;
        std::atomic<int> g_quickUseLogLeft{ 16 };

        // Money is resolved by key (type ids are not fixed: type 1 is arrows on PE 3663).
        uint16_t MoneyTypeId()
        {
            static std::atomic<uint16_t> s_tid{ 0 };
            uint16_t t = s_tid.load();
            if (!t) { t = Inventory::FindTypeIdByKey("Money_Copper"); s_tid.store(t); }
            return t;
        }

        void SpareEquippedRemovals(uintptr_t txn)
        {
            uintptr_t recs = 0;
            uint32_t n = 0;
            if (!mem::ReadPtr(txn + 0x18, &recs) || recs < kMinPointer ||
                !mem::Read32(txn + 0x20, &n) || n == 0 || n > 64)
                return;
            for (uint32_t i = 0; i < n; ++i)
            {
                const uintptr_t r = recs + static_cast<uintptr_t>(i) * 0xE0;
                uint16_t type = 0;
                int64_t qty = 0;
                if (!mem::Read16(r + kOff_InvSlot_TypeId, &type) || !mem::Read64(r + kOff_InvSlot_Quantity, &qty))
                    continue;
                const State& st = State::Get();
                // Infinite Items: every stackable item except money;
                // gear (stack 1) is left alone so equip/move paths cannot duplicate it.
                const int slot = (st.infQuickUse || st.infAmmo) ? FindEquipSlotOfType(type) : -1;
                const bool spare = qty > 0 &&
                    ((st.infQuickUse && slot >= kQuickUseFirstSlot) ||
                     (st.infAmmo && slot == kAmmoSlot) ||
                     (st.infItems && type != MoneyTypeId() && IsTypeStackable(type)));
                if (g_quickUseLogLeft.load() > 0)
                {
                    --g_quickUseLogLeft;
                    LOG_INFO("quickuse: removal type=0x%04X qty=%lld slot=%d spared=%d", type, (long long)qty, slot, spare ? 1 : 0);
                }
                if (spare)
                    *reinterpret_cast<int64_t*>(r + kOff_InvSlot_Quantity) = 0;
            }
        }

        uint32_t* __fastcall hkApplyRemovals(uintptr_t txn, uint32_t* out)
        {
            if ((State::Get().infQuickUse || State::Get().infItems || State::Get().infAmmo) && txn)
            {
                __try { SpareEquippedRemovals(txn); }
                __except (EXCEPTION_EXECUTE_HANDLER) {}
            }
            return oApplyRemovals(txn, out);
        }

        void QuickUseInstall()
        {
            mem::InstallHook("quickuse: apply removals", kSig_ApplyRemovals,
                             "Infinite Quick-Use Items unavailable",
                             &hkApplyRemovals, &oApplyRemovals, &g_applyRemovalsTarget, 1);
        }

        void QuickUseRemove()
        {
            mem::RemoveHook(&g_applyRemovalsTarget);
        }

        // Take `qty` units of `type` back out of the pack: lower stacks (or
        // clear them) in the client pack, the server-authority holder and every
        // parallel pack copy (the crafting copy included), newest rows first.
        int64_t ReclaimType(uint16_t type, int64_t qty)
        {
            const uintptr_t ch = CurrentHolder();
            const uintptr_t sh = ServerHolder();
            uintptr_t buckets = 0;
            uint32_t  bcount  = 0;
            if (!ch || !ReadPtr(ch + kOff_InvHolder_Buckets, &buckets) || buckets < kMinPointer) return 0;
            if (!Read32(ch + kOff_InvHolder_Count, &bcount) || bcount == 0 || bcount > 4096) return 0;
            const uintptr_t stride = SlotStride();
            int64_t taken = 0;
            for (uint32_t b = 0; b < bcount && taken < qty; ++b)
            {
                uintptr_t bucket = 0, slots = 0;
                uint16_t  bt = 0, scount = 0;
                if (!ReadPtr(buckets + static_cast<uintptr_t>(b) * 8, &bucket) || bucket < kMinPointer) continue;
                if (!Read16(bucket + kOff_InvBucket_Type, &bt) || bt != 1) continue;
                if (!ReadPtr(bucket + kOff_InvBucket_Slots, &slots) || slots < kMinPointer) continue;
                if (!Read16(bucket + kOff_InvBucket_Count, &scount) || scount == 0 || scount > 8192) continue;
                for (int i = static_cast<int>(scount) - 1; i >= 0 && taken < qty; --i)
                {
                    const uint16_t idx = static_cast<uint16_t>(i);
                    const uintptr_t slot = slots + static_cast<uintptr_t>(idx) * stride;
                    uint16_t tid = 0;
                    int64_t  q   = 0;
                    if (!Read16(slot + kOff_InvSlot_TypeId, &tid) || tid != type) continue;
                    if (!Read64(slot + kOff_InvSlot_Quantity, &q) || q <= 0) continue;
                    const int64_t take = (qty - taken) < q ? (qty - taken) : q;
                    if (take < q)
                    {
                        if (!Write64(slot + kOff_InvSlot_Quantity, q - take)) continue;
                        WriteServerMirror(b, idx, type, q, q - take);
                    }
                    else
                    {
                        // Whole stack was on loan: clear it like RemoveItem does.
                        const uintptr_t sSlot = sh ? SlotByPos(sh, b, idx, type) : 0;
                        std::memset(reinterpret_cast<void*>(slot), 0, stride);
                        Write16(slot + kOff_InvSlot_TypeId, kInvSlot_EmptyType);
                        if (sSlot >= kMinPointer)
                        {
                            std::memset(reinterpret_cast<void*>(sSlot), 0, stride);
                            Write16(sSlot + kOff_InvSlot_TypeId, kInvSlot_EmptyType);
                        }
                    }
                    SyncMirrorRowAt(slots, scount, idx); // crafting copy + other pack copies
                    taken += take;
                }
            }
            if (taken > 0)
            {
                RepairUsedSlots(ch);
                if (sh) RepairUsedSlots(sh);
                g_inventoryMutation.fetch_add(1, std::memory_order_release);
            }
            return taken;
        }

        // Runs from Inventory::Tick, which only ticks while the player moves -
        // i.e. after leaving the station. Takes back everything still on loan.
        void FreeCraftTick()
        {
            if (g_lent.empty()) return;
            if (GetTickCount64() - g_lastPanelAt < 1500) return;
            if (Inventory::IsTransactionActive()) return;
            for (auto& [type, qty] : g_lent)
            {
                if (qty <= 0) continue;
                const int64_t got = ReclaimType(type, qty);
                LOG("freecraft: returned loaned item 0x%X x%lld (of %lld).", type,
                    static_cast<long long>(got), static_cast<long long>(qty));
            }
            g_lent.clear();
            g_snaps.clear();
        }
    }
}
