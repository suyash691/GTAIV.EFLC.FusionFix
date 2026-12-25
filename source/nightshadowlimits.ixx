module;

#include <common.hxx>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <vector>
#include "nightshadowlimits.hxx"

export module nightshadowlimits;

import common;
import settings;

// Night shadow limits (GTA IV 1.2.0.59 only): fifteen per-frame shadows instead of seven and forty-eight cached ones
// instead of sixteen, the numbers of 1.0.4.0.
//
// The game keeps its shadow slots and cached shadows in fixed tables that sit back to back, so they can't grow where
// they are. When the game sets its shadows up, the plugin moves them to larger tables of its own: every instruction
// that holds an address inside the tables (nightshadowlimits.hxx lists them) gets the new address, and the few that
// hold a count get the new count. The game's own code then runs sixteen slots and the larger cache; what it does one
// slot at a time (its choice of seven lights, the reset of eight slots) is continued here for slots 8 to 15.
//
// Three things follow from the larger numbers and are handled here as well: the atlas is laid out anew (sixteen
// per-frame tiles and the cached ones no longer fit the game's grid), the render lists a frame has (twenty-four) are
// now all in use, so the shadows give way when another pass needs one, and the cached shadow rendered each frame is
// the next one a light asks for instead of the next row, so three times the rows don't mean a third of the updates.
//
// Nothing is changed unless everything is as expected: the exe is 1.2.0.59, every instruction to change holds what it
// holds in that exe (another plugin's hook there turns this off), and the running game's relocation table shows no
// other reference into the tables. The outcome is written to GTAIV.EFLC.FusionFix.NightShadows.log.
//
// Settings (SHADOWS section, read at start-up; without an entry in the settings description the defaults apply):
//   NightShadowLights        per-frame shadows, 7 to 15 (default 15)
//   NightShadowCache         cached shadows, 16 to 64 in steps of 4 (default 48)
//   NightShadowListMargin    render lists kept free, 0 to 8 (default 0): each costs a per-frame shadow
// An empty file GTAIV.EFLC.FusionFix.NightShadows.off next to the plugin turns all of it off.

namespace NightShadowLimits
{
    using namespace Core;

    // Fusion Fix's own hooks on instructions that hold a table address are taken off while the addresses change
    // (a hook keeps a copy of the instruction it sits on), and the pointers it read from the code are set again
    export struct Host
    {
        void (*removeTableHooks)();
        void (*installTableHooks)();
        void (*tablesMoved)();
    };

    struct GameMemory
    {
        template<class T> T Read(uint32_t address)
        {
            T value;
            std::memcpy(&value, (const void*)uintptr_t(address), sizeof(T));
            return value;
        }

        template<class T> void Write(uint32_t address, T value)
        {
            std::memcpy((void*)uintptr_t(address), &value, sizeof(T));
        }
    };

    struct ImageMemory
    {
        uintptr_t base;

        template<class T> T Read(uint32_t rva)
        {
            T value;
            std::memcpy(&value, (const void*)(base + rva), sizeof(T));
            return value;
        }
    };

    alignas(64) uint8_t storage[StorageSize] = {};
    uint32_t slotCopyBanks[2] = {};
    NewTables tables = {};
    Host host = {};
    uintptr_t base = 0;
    uint32_t delta = 0;
    bool active = false;

    int32_t cacheCount = DefaultCacheCount;
    int32_t perFrameLights = SlotCount - 1;
    int32_t listMargin = 0;

    Layout layout = {};
    ScanBudget budget = {};
    AddedOnce addedOnce = {};
    Candidate candidates[MaxCandidates] = {};
    int32_t candidateCount = 0;
    int32_t shadowPasses = 0;   // the highest slot a shadow pass was seen for, plus one
    int32_t droppedPasses = 0;

    std::vector<SafetyHookMid> hooks;
    SafetyHookInline shAddOnce;

    void Log(const char* format, ...)
    {
        static std::ofstream file;
        static std::mutex mutex;
        char line[512];
        va_list args;
        va_start(args, format);
        vsnprintf(line, sizeof(line), format, args);
        va_end(args);

        std::lock_guard lock(mutex);
        if (!file.is_open())
            file.open(GetThisModulePath() / L"GTAIV.EFLC.FusionFix.NightShadows.log", std::ios::trunc);
        file << line << std::endl;
        OutputDebugStringA(line);
        OutputDebugStringA("\n");
    }

    // A variable of the game by its address in the exe
    template<class T> T& GameVar(uint32_t address)
    {
        return *(T*)uintptr_t(address + delta);
    }

    bool CallGame(uint32_t rva)
    {
        return ((bool(__cdecl*)())(base + rva))();
    }

    // Per-frame shadows past the game's seven that may get a slot now
    int32_t ExtraSlots()
    {
        auto lights = std::min({ perFrameLights, shadowPasses - 1, budget.PerFrame(listMargin) });
        return std::clamp(lights - (PickerSlots - 1), 0, SlotCount - PickerSlots);
    }

    // The selection: a light enters the sorted list. EDX is its index, the flags and the value it is sorted by are
    // on the stack (Fusion Fix's PriorityHook has set the value by now).
    void OnCandidate(SafetyHookContext& regs)
    {
        if (candidateCount < MaxCandidates)
            candidates[candidateCount++] = { int32_t(regs.edx), *(uint32_t*)(regs.esp + 0x1C), *(float*)(regs.esp + 0x20) };
    }

    // The selection: its list of seven goes to slots 1 to 7. The next lights of the same order go to slots 8 to 15.
    void OnCommit(SafetyHookContext& regs)
    {
        GameMemory memory;
        auto compare = (int(__cdecl*)(uint32_t, uint32_t))(base + CompareLightsRva);
        auto used = CommitExtraSlots(memory, tables, GameVar<uint32_t>(LightList), candidates, candidateCount, (const int32_t*)(regs.esp + 0x7C),
            ExtraSlots(), CallGame(VehicleShadowsSupportedRva), compare);

        static int32_t mostUsed = 0;
        if (used > mostUsed)
        {
            mostUsed = used;
            Log("per-frame shadows in use: %d", PickerSlots - 1 + used);
        }
    }

    void OnSlotsReset(SafetyHookContext&)
    {
        GameMemory memory;
        ResetExtraSlots(memory, tables);
    }

    // A shadow pass is about to set its render list up (ECX is the pass, its slot at +0x940). If the lists are about
    // to run out, the pass is left out for the frame like a slot without a light.
    void OnPassBuild(SafetyHookContext& regs)
    {
        auto slot = *(int32_t*)(regs.ecx + 0x940);
        if (slot < 0 || slot >= SlotCount)
            return;
        shadowPasses = std::max(shadowPasses, slot + 1);

        auto row = tables.address[Slots] + slot * SlotStride;
        if (slot == 0 || *(uint8_t*)uintptr_t(row + 0xED) != 1 || budget.MayTake(GameVar<int32_t>(ScanCounter)))
            return;
        *(uint8_t*)uintptr_t(row + 0xED) = 0;
        *(uint32_t*)uintptr_t(row + 0xF8) = 0;
        if (!droppedPasses++)
            Log("render lists ran short: a shadow pass was left out for a frame (slot %d)", slot);
    }

    // The render lists start over
    void OnScanReset(SafetyHookContext&)
    {
        if (budget.EndFrame(GameVar<int32_t>(ScanCounter)))
        {
            Log("render lists: %d taken in a frame (of %d), %d by passes other than the shadows, %d after the shadows; per-frame shadows allowed: %d",
                budget.most, ScanLimit, budget.seenOthers, budget.seenLater, std::min(perFrameLights, budget.PerFrame(listMargin)));
        }
        static int32_t passesLogged = 0;
        if (shadowPasses != passesLogged)
        {
            passesLogged = shadowPasses;
            Log("shadow passes: %d (16 are needed for more than seven per-frame shadows)", shadowPasses);
        }
        addedOnce.Clear();
    }

    // An interior is added to a pass' render list once: lists 16 and up have no bit in the entity for it
    void __cdecl AddOnce(uintptr_t entity, uintptr_t phase)
    {
        auto scan = *(int32_t*)(phase + 0x900);
        if (scan >= 16 && !addedOnce.Add(uint32_t(entity), scan))
            return;
        shAddOnce.ccall<void>(entity, phase);
    }

    // The selection: the cache row whose shadow is rendered again this frame is in ECX, about to be stored
    void OnNextCacheRow(SafetyHookContext& regs)
    {
        GameMemory memory;
        regs.ecx = uint32_t(NextRequestedRow(memory, tables, cacheCount, int32_t(regs.ecx)));
    }

    // A shadow map is copied to its tile (render thread): the game has worked out the tile's place in a grid of four
    // columns (ESI and a local), which the per-frame tiles no longer are in. Arguments: map, target, tile, columns, mode.
    void OnTileCopy(SafetyHookContext& regs)
    {
        if (*(int32_t*)(regs.ebp + 0x18) != 0 || *(uint32_t*)(regs.ebp + 0x0C) != GameVar<uint32_t>(AtlasTarget) || !layout.atlas)
            return;
        auto slot = *(int32_t*)(regs.ebp + 0x10) - OldSlotCount;
        if (slot < 0 || slot >= SlotCount)
            return;
        regs.esi = uint32_t(layout.slotX[slot]);
        *(int32_t*)(regs.esp + 0x14) = layout.slotY[slot];
    }

    const char* Describe(Check check)
    {
        switch (check)
        {
            case Check::DataRef: return "an instruction that holds a table address was changed by something else";
            case Check::LoopEnd: return "a loop over a table was changed by something else";
            case Check::Patch: return "an instruction that holds a count was changed by something else";
            case Check::Hook: return "a place this needs a hook at was changed by something else";
            case Check::Relocations: return "the relocation table could not be read";
            case Check::Scrambled: return "the game's code was not ready";
            case Check::UnknownRef: return "the game refers to the shadow tables from a place this doesn't know";
            default: return "unknown";
        }
    }

    void MoveTables()
    {
        // 7 once the game's set-up has run: the tables are in use then
        if (GameVar<int32_t>(SlotsSetUpMarker) == 7)
        {
            Log("not raised: the game's shadows were set up before this could run");
            return;
        }

        host.removeTableHooks();

        ImageMemory image{ base };
        auto result = CheckCode(image, delta, true);
        if (result.check == Check::Ok)
            result = CheckRelocations(image, delta);
        if (result.check != Check::Ok)
        {
            host.installTableHooks();
            Log("not raised: %s (GTAIV.exe+0x%X: 0x%08X, %u)", Describe(result.check), result.rva, result.value, result.count);
            return;
        }

        tables = PlaceTables(uint32_t(uintptr_t(storage)), uint32_t(uintptr_t(slotCopyBanks)));
        slotCopyBanks[0] = tables.address[SlotCopies];
        slotCopyBanks[1] = tables.address[SlotCopies] + SlotCount * SlotStride;
        CopyTables(tables, delta, [](uint32_t to, uint32_t from, uint32_t size)
        {
            std::memcpy((void*)uintptr_t(to), (const void*)uintptr_t(from), size);
        });
        ApplyChanges(tables, cacheCount, [](uint32_t rva, const uint8_t* bytes, int32_t length)
        {
            injector::WriteMemoryRaw((void*)(base + rva), (void*)bytes, size_t(length), true);
        });
        active = true;

        host.installTableHooks();
        auto at = [](int32_t hook) { return (void*)(base + HookSites[hook].rva); };
        hooks.emplace_back(safetyhook::create_mid(at(HookCandidate), OnCandidate));
        hooks.emplace_back(safetyhook::create_mid(at(HookCommit), OnCommit));
        hooks.emplace_back(safetyhook::create_mid(at(HookSlotsReset), OnSlotsReset));
        hooks.emplace_back(safetyhook::create_mid(at(HookPassBuild), OnPassBuild));
        hooks.emplace_back(safetyhook::create_mid(at(HookScanReset), OnScanReset));
        hooks.emplace_back(safetyhook::create_mid(at(HookTileCopy), OnTileCopy));
        hooks.emplace_back(safetyhook::create_mid(at(HookNextCacheRow), OnNextCacheRow));
        shAddOnce = safetyhook::create_inline(at(HookAddOnce), AddOnce);
        host.tablesMoved();

        Log("raised: %d per-frame shadows (was 7), %d cached shadows (was 16); GTAIV.exe at 0x%08X, tables at 0x%08X",
            perFrameLights, cacheCount, uint32_t(base), uint32_t(uintptr_t(storage)));
    }

    // In place of the game's call of its shadow set-up, which is the first thing to use the tables
    void __cdecl ShadowSetUp()
    {
        static bool tried = false;
        if (!tried)
        {
            tried = true;
            MoveTables();
        }
        ((void(__cdecl*)())(base + ShadowInitRva))();
    }

    export bool IsActive()
    {
        return active;
    }

    export int32_t ShadowSlots()
    {
        return SlotCount;
    }

    export int32_t CachedShadows()
    {
        return cacheCount;
    }

    export uintptr_t SlotTable()
    {
        return tables.address[Slots];
    }

    export uintptr_t RegionTable()
    {
        return tables.address[Regions];
    }

    export uintptr_t SlotCopyTable()
    {
        return tables.address[SlotCopies];
    }

    export uintptr_t CacheTable()
    {
        return tables.address[Cache];
    }

    // The side of the atlas for the game's tile size and the per-frame tiles' size
    export int32_t AtlasSize(int32_t tileSize, int32_t slotTileSize)
    {
        return AtlasTiles(tileSize, slotTileSize, cacheCount) * tileSize;
    }

    // Whether the device can make the atlas for these tile sizes; a largest texture of 0 is a device not asked yet
    export bool AtlasFits(int32_t tileSize, int32_t slotTileSize, int32_t maxTextureSize)
    {
        return maxTextureSize <= 0 || AtlasSize(tileSize, slotTileSize) <= maxTextureSize;
    }

    // Lays the atlas out; the places of the tiles are read with the functions below
    export void SetUpLayout(int32_t tileSize, int32_t slotTileSize)
    {
        if (layout.tile != tileSize || layout.slotTile != slotTileSize)
        {
            Log("atlas: %d x %d (%d MB) for tiles of %d (cached) and %d (per frame)", AtlasSize(tileSize, slotTileSize), AtlasSize(tileSize, slotTileSize),
                AtlasSize(tileSize, slotTileSize) / 1024 * AtlasSize(tileSize, slotTileSize) / 1024 * 4, tileSize, slotTileSize);
        }
        layout = MakeLayout(tileSize, slotTileSize, cacheCount);
    }

    export int32_t SlotTileX(int32_t slot)
    {
        return layout.slotX[slot];
    }

    export int32_t SlotTileY(int32_t slot)
    {
        return layout.slotY[slot];
    }

    export int32_t CacheTileX(int32_t index)
    {
        return layout.cacheX[index];
    }

    export int32_t CacheTileY(int32_t index)
    {
        return layout.cacheY[index];
    }

    // Around the game's choice of the lights that get shadows (CWarpShadow::Update)
    export void BeginUpdate()
    {
        candidateCount = 0;
    }

    export void EndUpdate()
    {
        // Without night shadow support the game clears its eight slots and returns
        if (active && GameVar<uint8_t>(NightShadowsOn) && !CallGame(NightShadowsSupportedRva))
        {
            GameMemory memory;
            ClearExtraSlots(memory, tables);
        }
    }

    // A shadow pass has taken its render list
    export void NoteShadowScan()
    {
        if (active)
            budget.NoteShadow(GameVar<int32_t>(ScanCounter));
    }

    // Once Fusion Fix's own night shadow hooks are in place
    export void Install(const Host& callbacks)
    {
        base = uintptr_t(GetModuleHandleW(nullptr));
        delta = uint32_t(base - ImageBase);
        auto dos = (const IMAGE_DOS_HEADER*)base;
        auto nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
        if (nt->FileHeader.TimeDateStamp != ImageTimeDateStamp || nt->OptionalHeader.SizeOfImage != ImageSize)
            return; // not 1.2.0.59

        // A file of this name next to the plugin turns the limits off without a rebuild (to compare, or if they misbehave)
        std::error_code error;
        if (std::filesystem::exists(GetThisModulePath() / L"GTAIV.EFLC.FusionFix.NightShadows.off", error))
        {
            Log("not raised: switched off by GTAIV.EFLC.FusionFix.NightShadows.off");
            return;
        }

        SettingsReader reader;
        perFrameLights = std::clamp(reader.ReadInteger("SHADOWS", "NightShadowLights", SlotCount - 1), PickerSlots - 1, SlotCount - 1);
        cacheCount = ClampCacheCount(reader.ReadInteger("SHADOWS", "NightShadowCache", DefaultCacheCount));
        listMargin = std::clamp(reader.ReadInteger("SHADOWS", "NightShadowListMargin", 0), 0, 8);
        if (perFrameLights == PickerSlots - 1 && cacheCount == OldCacheRows)
        {
            Log("not raised: the settings ask for the game's own numbers");
            return;
        }

        ImageMemory image{ base };
        if (!CheckHookSite(image, HookInitCall))
        {
            Log("not raised: the call of the game's shadow set-up was changed by something else");
            return;
        }
        if (GameVar<int32_t>(SlotsSetUpMarker) == 7)
        {
            Log("not raised: the game's shadows were set up before this could run");
            return;
        }
        host = callbacks;
        injector::MakeCALL((void*)(base + HookSites[HookInitCall].rva), ShadowSetUp, true);
        Log("ready: %d per-frame and %d cached shadows are asked for; the limits are raised when the game sets its shadows up", perFrameLights, cacheCount);
    }
}
