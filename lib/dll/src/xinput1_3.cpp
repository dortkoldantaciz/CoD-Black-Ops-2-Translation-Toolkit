#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cwctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#pragma comment(lib, "d3d11.lib")

#if defined(_WIN64)
#error This DLL must be built as Win32/x86 for t6sp.exe.
#endif

namespace
{
    struct LocalizeRecord
    {
        std::string name;
        std::string original;
        std::string translated;
    };

    struct StringTableRecord
    {
        std::string tableName;
        uint32_t row = 0;
        uint32_t column = 0;
        std::string original;
        std::string translated;
    };

    struct Glyph32
    {
        uint16_t letter = 0;
        int8_t x0 = 0;
        int8_t y0 = 0;
        int8_t dx = 0;
        int8_t pixelWidth = 0;
        int8_t pixelHeight = 0;
        uint8_t padding = 0;
        float s0 = 0.0f;
        float t0 = 0.0f;
        float s1 = 0.0f;
        float t1 = 0.0f;
    };

    struct FontOverride
    {
        std::string name;
        std::string atlasKey = "gamefonts_pc_720";
        int pixelHeight = 0;
        int isScalingAllowed = 0;
        std::vector<Glyph32> glyphs;
    };

    struct FontAtlasOverride
    {
        std::string key;
        std::vector<uint8_t> rgba;
        uint32_t width = 0;
        uint32_t height = 0;
        ID3D11ShaderResourceView* view = nullptr;
    };

    struct Payload
    {
        std::vector<LocalizeRecord> localize;
        std::vector<StringTableRecord> stringTables;
        std::unordered_map<std::string, std::vector<size_t>> localizeByName;
        std::unordered_map<std::string, std::vector<size_t>> stringTablesByName;
    };

    struct Region
    {
        uintptr_t begin = 0;
        uintptr_t end = 0;
        bool writable = false;
    };

    struct StringTableCell32
    {
        uint32_t stringPtr;
        int32_t hash;
    };

    struct StringTable32
    {
        uint32_t name;
        int32_t columnCount;
        int32_t rowCount;
        uint32_t values;
        uint32_t cellIndex;
    };

    struct ReturnStack
    {
        uintptr_t values[64] = {};
        int depth = 0;
    };

    HMODULE g_module = nullptr;
    std::filesystem::path g_logPath;
    Payload g_payload;
    bool g_payloadLoaded = false;
    bool g_textPayloadLoaded = false;
    bool g_fontPayloadLoaded = false;
    bool g_fileLoggingEnabled = true;
    std::vector<FontOverride> g_fontOverrides;
    std::vector<FontAtlasOverride> g_fontAtlases;
    int g_scanPass = 0;
    DWORD g_returnStackTls = TLS_OUT_OF_INDEXES;
    uintptr_t g_dbFindContinue = 0;
    bool g_dbFindHookInstalled = false;
    volatile LONG g_lookupCalls = 0;
    volatile LONG g_lookupLocalizeCalls = 0;
    volatile LONG g_hookLocalizeCandidates = 0;
    volatile LONG g_hookLocalizePatched = 0;
    volatile LONG g_hookStringTablePatched = 0;
    volatile LONG g_hookFontPatched = 0;
    bool g_startLogged = false;

    constexpr uintptr_t T6_IMAGE_BASE = 0x00400000;
    constexpr int T6_ASSET_TYPE_COUNT = 60;
    constexpr uintptr_t T6_POOL_CAPS_TO_PTRS_OFFSET = 0x3C0;

    constexpr uintptr_t T6_STEAM2026_ASSET_NAMES_VA = 0x00B3E700;
    constexpr uintptr_t T6_STEAM2026_POOL_CAPS_VA = 0x00B3EDC8;
    constexpr uintptr_t T6_STEAM2026_POOL_PTRS_VA = 0x00B3F188;
    constexpr uintptr_t T6_STEAM2026_XASSET_ENTRIES_VA = 0x010E92C8;
    constexpr uintptr_t T6_STEAM2026_ASSET34_PTR_VA = 0x010E92A4;
    constexpr uintptr_t T6_STEAM2026_ASSET50_PTR_VA = 0x0115E5C8;
    constexpr uintptr_t T6_STEAM2026_08_DB_FIND_VA = 0x00589CD0;

    constexpr uintptr_t T6_OLD_POOL_CAPS_VA = 0x00BD42F8;
    constexpr uintptr_t T6_OLD_POOL_PTRS_VA = 0x00BD46B8;
    constexpr uintptr_t T6_OLD_XASSET_ENTRIES_VA = 0x01178C50;
    constexpr uintptr_t T6_OLD_DB_FIND_VA = 0x00778730;

    constexpr uint32_t T6_TS_STEAM_2026_08 = 0x6A83330Cu;
    constexpr uint32_t T6_TS_STEAM_2026_10 = 0x6ADF0AE4u;

    constexpr uint32_t T6_POOL_CAPACITIES_PREFIX[16] = {
        64, 65, 64, 64, 6400, 1400, 4096, 2048, 4096, 32, 16, 1, 1, 1, 1, 1,
    };

    constexpr uint8_t T6_DB_FIND_MOD_PATTERN[18] = {
        0xB8, 0x73, 0xB2, 0xE7, 0x45, 0xF7, 0xE1, 0xC1, 0xEA, 0x0D, 0x69, 0xD2, 0x30, 0x75, 0x00, 0x00, 0x2B, 0xCA,
    };

    struct T6RuntimeProfile
    {
        const char* name = nullptr;
        uintptr_t poolPointersVa = 0;
        uintptr_t poolCapacitiesVa = 0;
        uintptr_t xassetEntriesVa = 0;
        uintptr_t dbFindXAssetEntryVa = 0;
        uint32_t timeDateStamp = 0;
    };

    struct PeSectionInfo
    {
        uintptr_t va = 0;
        size_t size = 0;
        DWORD characteristics = 0;
    };

    struct PeImageInfo
    {
        uintptr_t base = 0;
        uintptr_t end = 0;
        uint32_t timeDateStamp = 0;
        uint32_t sizeOfImage = 0;
        std::vector<PeSectionInfo> sections;
    };

    // The 2026 Steam updates (August and October) kept BO2 x86 and its .data/BSS
    // asset table layout intact, while shifting .text addresses and keeping .text
    // encrypted on disk under SteamStub. Validate .data signatures first so one
    // proxy DLL supports old-pre-update, steam-2026-08, steam-2026-10, and future
    // shifted x86 updates via dynamic discovery.
    T6RuntimeProfile g_resolvedProfile = {};
    const T6RuntimeProfile* g_runtimeProfile = nullptr;
    constexpr uint32_t T6_XASSET_ENTRY_COUNT = 0x752F;
    constexpr uint32_t T6_XASSET_ENTRY_SIZE = 0x10;
    constexpr int T6_ASSET_LOCALIZE = 24;
    constexpr int T6_ASSET_FONT = 20;
    constexpr int T6_ASSET_STRINGTABLE = 42;
    constexpr uint8_t DB_FIND_PROLOGUE[5] = {0x53, 0x8B, 0x5C, 0x24, 0x08};

    std::string NormalizeKey(std::string value)
    {
        std::transform(value.begin(),
                       value.end(),
                       value.begin(),
                       [](unsigned char c)
                       {
                           if (c >= 'a' && c <= 'z')
                               return static_cast<char>(c - ('a' - 'A'));
                           return static_cast<char>(c);
                       });
        return value;
    }

    bool IsReadableProtect(DWORD protect)
    {
        if (protect & PAGE_GUARD)
            return false;
        if (protect == PAGE_NOACCESS)
            return false;

        const DWORD baseProtect = protect & 0xff;
        return baseProtect == PAGE_READONLY || baseProtect == PAGE_READWRITE || baseProtect == PAGE_WRITECOPY || baseProtect == PAGE_EXECUTE_READ
            || baseProtect == PAGE_EXECUTE_READWRITE || baseProtect == PAGE_EXECUTE_WRITECOPY;
    }

    bool IsWritableProtect(DWORD protect)
    {
        if (protect & PAGE_GUARD)
            return false;

        const DWORD baseProtect = protect & 0xff;
        return baseProtect == PAGE_READWRITE || baseProtect == PAGE_WRITECOPY || baseProtect == PAGE_EXECUTE_READWRITE
            || baseProtect == PAGE_EXECUTE_WRITECOPY;
    }

    void Log(const std::string& line)
    {
        OutputDebugStringA(("[T6TR] " + line + "\n").c_str());
        if (g_fileLoggingEnabled && !g_logPath.empty())
        {
            std::ofstream log(g_logPath, std::ios::app | std::ios::binary);
            log << line << "\n";
        }
    }

    std::wstring GetEnvW(const wchar_t* name)
    {
        wchar_t buffer[32768] = {};
        const DWORD count = GetEnvironmentVariableW(name, buffer, static_cast<DWORD>(std::size(buffer)));
        if (!count || count >= std::size(buffer))
            return {};
        return std::wstring(buffer, count);
    }

    std::filesystem::path ModuleDirectory()
    {
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(g_module, path, static_cast<DWORD>(std::size(path)));
        return std::filesystem::path(path).parent_path();
    }

    bool IsT6SpProcess()
    {
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
        auto exe = std::filesystem::path(path).filename().wstring();
        std::transform(exe.begin(), exe.end(), exe.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
        return exe == L"t6sp.exe";
    }

    uintptr_t RebaseT6Va(uintptr_t va)
    {
        const auto moduleBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        return moduleBase + (va - T6_IMAGE_BASE);
    }

    std::vector<uint8_t> ReadAllBytes(const std::filesystem::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file)
            return {};
        file.seekg(0, std::ios::end);
        const auto size = file.tellg();
        if (size <= 0)
            return {};
        file.seekg(0, std::ios::beg);
        std::vector<uint8_t> data(static_cast<size_t>(size));
        file.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
        if (!file)
            return {};
        return data;
    }

    bool ReadU16(const std::vector<uint8_t>& data, size_t& offset, uint16_t& value)
    {
        if (offset + sizeof(value) > data.size())
            return false;
        value = static_cast<uint16_t>(data[offset] | (data[offset + 1] << 8));
        offset += sizeof(value);
        return true;
    }

    bool ReadU32(const std::vector<uint8_t>& data, size_t& offset, uint32_t& value)
    {
        if (offset + sizeof(value) > data.size())
            return false;
        value = static_cast<uint32_t>(data[offset]) | (static_cast<uint32_t>(data[offset + 1]) << 8) | (static_cast<uint32_t>(data[offset + 2]) << 16)
            | (static_cast<uint32_t>(data[offset + 3]) << 24);
        offset += sizeof(value);
        return true;
    }

    bool ReadU64(const std::vector<uint8_t>& data, size_t& offset, uint64_t& value)
    {
        if (offset + sizeof(value) > data.size())
            return false;
        memcpy(&value, data.data() + offset, sizeof(value));
        offset += sizeof(value);
        return true;
    }

    bool ReadString16(const std::vector<uint8_t>& data, size_t& offset, std::string& value)
    {
        uint16_t length = 0;
        if (!ReadU16(data, offset, length) || offset + length > data.size())
            return false;
        value.assign(reinterpret_cast<const char*>(data.data() + offset), length);
        offset += length;
        return true;
    }

    bool ReadString32(const std::vector<uint8_t>& data, size_t& offset, std::string& value)
    {
        uint32_t length = 0;
        if (!ReadU32(data, offset, length) || offset + length > data.size())
            return false;
        value.assign(reinterpret_cast<const char*>(data.data() + offset), length);
        offset += length;
        return true;
    }

    size_t FindMagic(const std::vector<uint8_t>& data, const char* magic)
    {
        if (data.size() < 8)
            return std::string::npos;
        for (size_t i = 0; i + 8 <= data.size(); ++i)
        {
            if (memcmp(data.data() + i, magic, 8) == 0)
                return i;
        }
        return std::string::npos;
    }

    size_t FindLastMagic(const std::vector<uint8_t>& data, const char* magic)
    {
        if (data.size() < 8)
            return std::string::npos;
        for (size_t i = data.size() - 8;; --i)
        {
            if (memcmp(data.data() + i, magic, 8) == 0)
                return i;
            if (i == 0)
                break;
        }
        return std::string::npos;
    }

    bool ParseRuntimeConfig(const std::vector<uint8_t>& data)
    {
        // The config trailer is appended at the end of every package. Search
        // backwards so translated text containing the same bytes cannot be
        // mistaken for the runtime flags.
        const size_t configOffset = FindLastMagic(data, "T6TRCFG1");
        if (configOffset == std::string::npos || configOffset + 12 != data.size())
            return false;
        size_t offset = configOffset + 8;
        uint32_t flags = 0;
        if (!ReadU32(data, offset, flags))
            return false;
        g_fileLoggingEnabled = (flags & 1u) != 0;
        return true;
    }

    bool ParseFontPayload(const std::vector<uint8_t>& data, const std::filesystem::path& path)
    {
        const size_t fontOffset = FindMagic(data, "T6TRFNT1");
        if (fontOffset == std::string::npos)
            return false;

        size_t offset = fontOffset + 8;
        uint32_t version = 0;
        uint64_t manifestLength = 0;
        uint32_t fileCount = 0;
        if (!ReadU32(data, offset, version) || !ReadU64(data, offset, manifestLength) || manifestLength > data.size() - offset)
            return false;
        offset += static_cast<size_t>(manifestLength);
        if (!ReadU32(data, offset, fileCount) || fileCount > 128)
            return false;

        std::vector<FontOverride> overrides;
        std::vector<FontAtlasOverride> atlases;
        for (uint32_t fileIndex = 0; fileIndex < fileCount; ++fileIndex)
        {
            uint16_t pathLength = 0;
            uint64_t fileLength = 0;
            if (!ReadU16(data, offset, pathLength) || !ReadU64(data, offset, fileLength)
                || pathLength > data.size() - offset || fileLength > data.size() - offset - pathLength)
            {
                return false;
            }
            const std::string filePath(reinterpret_cast<const char*>(data.data() + offset), pathLength);
            offset += pathLength;
            const size_t fileEnd = offset + static_cast<size_t>(fileLength);

            if (fileLength >= 16 && memcmp(data.data() + offset, "T6RGBA1\0", 8) == 0)
            {
                FontAtlasOverride atlas;
                atlas.key = "gamefonts_pc_720";
                size_t imageOffset = offset + 8;
                if (!ReadU32(data, imageOffset, atlas.width) || !ReadU32(data, imageOffset, atlas.height))
                    return false;
                const uint64_t required = static_cast<uint64_t>(atlas.width) * atlas.height * 4;
                if (!atlas.width || !atlas.height || required != fileEnd - imageOffset)
                    return false;
                atlas.rgba.assign(data.begin() + imageOffset, data.begin() + fileEnd);
                atlases.push_back(std::move(atlas));
            }
            else if (fileLength >= 18 && memcmp(data.data() + offset, "T6RGBA2\0", 8) == 0)
            {
                FontAtlasOverride atlas;
                size_t imageOffset = offset + 8;
                if (!ReadString16(data, imageOffset, atlas.key)
                    || !ReadU32(data, imageOffset, atlas.width) || !ReadU32(data, imageOffset, atlas.height))
                    return false;
                const uint64_t required = static_cast<uint64_t>(atlas.width) * atlas.height * 4;
                if (atlas.key.empty() || !atlas.width || !atlas.height || required != fileEnd - imageOffset)
                    return false;
                atlas.rgba.assign(data.begin() + imageOffset, data.begin() + fileEnd);
                atlases.push_back(std::move(atlas));
            }
            else if (fileLength >= 8 && (memcmp(data.data() + offset, "T6FMETR1", 8) == 0
                || memcmp(data.data() + offset, "T6FMETR2", 8) == 0))
            {
                const bool version2 = memcmp(data.data() + offset, "T6FMETR2", 8) == 0;
                size_t metricOffset = offset + 8;
                FontOverride font;
                uint32_t glyphCount = 0;
                uint32_t pixelHeight = 0;
                uint32_t isScalingAllowed = 0;
                if (!ReadString16(data, metricOffset, font.name)
                    || (version2 && !ReadString16(data, metricOffset, font.atlasKey))
                    || !ReadU32(data, metricOffset, pixelHeight)
                    || !ReadU32(data, metricOffset, isScalingAllowed)
                    || !ReadU32(data, metricOffset, glyphCount) || glyphCount > 4096)
                {
                    return false;
                }
                font.pixelHeight = static_cast<int>(pixelHeight);
                font.isScalingAllowed = static_cast<int>(isScalingAllowed);
                font.glyphs.reserve(glyphCount);
                for (uint32_t glyphIndex = 0; glyphIndex < glyphCount; ++glyphIndex)
                {
                    if (metricOffset + 23 > fileEnd)
                        return false;
                    Glyph32 glyph;
                    memcpy(&glyph.letter, data.data() + metricOffset, 2);
                    memcpy(&glyph.x0, data.data() + metricOffset + 2, 5);
                    memcpy(&glyph.s0, data.data() + metricOffset + 7, 16);
                    metricOffset += 23;
                    font.glyphs.push_back(glyph);
                }
                overrides.push_back(std::move(font));
            }
            offset = fileEnd;
        }

        if (overrides.empty() || atlases.empty())
        {
            Log("font payload is incomplete: metrics=" + std::to_string(overrides.size()) + " atlases=" + std::to_string(atlases.size()));
            return false;
        }
        g_fontOverrides = std::move(overrides);
        g_fontAtlases = std::move(atlases);
        g_fontPayloadLoaded = true;
        g_payloadLoaded = true;
        if (g_logPath.empty())
            g_logPath = path.parent_path() / "t6_translation.log";
        Log("font payload parsed from " + path.string() + " fonts=" + std::to_string(g_fontOverrides.size())
            + " atlases=" + std::to_string(g_fontAtlases.size()));
        return true;
    }

    bool LoadTextPayloadFromPath(const std::filesystem::path& path)
    {
        const auto data = ReadAllBytes(path);
        if (data.size() < 16 || memcmp(data.data(), "T6TRTXT1", 8) != 0)
            return false;
        Payload payload;
        size_t offset = 8;
        uint32_t localizeCount = 0;
        uint32_t stringTableCount = 0;
        if (!ReadU32(data, offset, localizeCount) || !ReadU32(data, offset, stringTableCount))
            return false;

        payload.localize.reserve(localizeCount);
        for (uint32_t i = 0; i < localizeCount; ++i)
        {
            LocalizeRecord record;
            if (!ReadString16(data, offset, record.name) || !ReadString32(data, offset, record.original) || !ReadString32(data, offset, record.translated))
                return false;
            payload.localize.push_back(std::move(record));
        }

        payload.stringTables.reserve(stringTableCount);
        for (uint32_t i = 0; i < stringTableCount; ++i)
        {
            StringTableRecord record;
            if (!ReadString16(data, offset, record.tableName) || !ReadU32(data, offset, record.row) || !ReadU32(data, offset, record.column)
                || !ReadString32(data, offset, record.original) || !ReadString32(data, offset, record.translated))
            {
                return false;
            }
            payload.stringTables.push_back(std::move(record));
        }

        for (size_t i = 0; i < payload.localize.size(); ++i)
            payload.localizeByName[NormalizeKey(payload.localize[i].name)].push_back(i);
        for (size_t i = 0; i < payload.stringTables.size(); ++i)
            payload.stringTablesByName[payload.stringTables[i].tableName].push_back(i);

        g_payload = std::move(payload);
        g_payloadLoaded = true;
        g_textPayloadLoaded = true;
        // A text-only repack is authoritative for runtime options. An older
        // font.bin may still be present and must not turn logging back on.
        ParseRuntimeConfig(data);
        g_logPath = path.parent_path() / "t6_translation.log";
        Log("text payload loaded: " + path.string());
        Log("localize records: " + std::to_string(g_payload.localize.size()) + ", stringtable records: " + std::to_string(g_payload.stringTables.size()));
        ParseFontPayload(data, path);
        return true;
    }

    bool LoadFontPayloadFromPath(const std::filesystem::path& path)
    {
        const auto data = ReadAllBytes(path);
        if (data.size() < 8)
            return false;
        if (!g_textPayloadLoaded && FindMagic(data, "T6TRFNT1") != std::string::npos)
            ParseRuntimeConfig(data);
        return ParseFontPayload(data, path);
    }

    bool LoadPayload()
    {
        const auto envPath = GetEnvW(L"T6TR_PAYLOAD");
        if (!envPath.empty())
        {
            const auto path = std::filesystem::path(envPath);
            LoadTextPayloadFromPath(path);
            LoadFontPayloadFromPath(path);
        }

        const auto moduleDir = ModuleDirectory();

        const auto allPath = moduleDir / "all.bin";
        if (!g_textPayloadLoaded)
            LoadTextPayloadFromPath(allPath);
        if (!g_fontPayloadLoaded)
            LoadFontPayloadFromPath(allPath);

        if (!g_textPayloadLoaded)
            LoadTextPayloadFromPath(moduleDir / "text.bin");
        if (!g_textPayloadLoaded)
            LoadTextPayloadFromPath(moduleDir / "dll.bin");
        if (!g_fontPayloadLoaded)
            LoadFontPayloadFromPath(moduleDir / "font.bin");

        // Payload loaders parse T6TRCFG1 before logging. Do not emit the
        // startup message earlier: a disabled-log package would otherwise
        // create t6_translation.log before its flag could take effect.
        if (g_logPath.empty())
            g_logPath = moduleDir / "t6_translation.log";
        if (!g_startLogged)
        {
            g_startLogged = true;
            Log("runtime started: font patch mode=entry-only");
        }

        if (g_payloadLoaded)
        {
            Log("payload status text=" + std::to_string(g_textPayloadLoaded ? 1 : 0) + " font=" + std::to_string(g_fontPayloadLoaded ? 1 : 0));
            return true;
        }

        Log("payload not found");
        return false;
    }

    HMODULE g_realXInput = nullptr;

    FARPROC LoadRealXInputProc(LPCSTR name)
    {
        if (!g_realXInput)
        {
            wchar_t systemDir[MAX_PATH] = {};
            GetSystemDirectoryW(systemDir, MAX_PATH);
            lstrcatW(systemDir, L"\\xinput1_3.dll");
            g_realXInput = LoadLibraryW(systemDir);
        }
        return g_realXInput ? GetProcAddress(g_realXInput, name) : nullptr;
    }

    FARPROC LoadRealXInputOrdinal(WORD ordinal)
    {
        if (!g_realXInput)
        {
            wchar_t systemDir[MAX_PATH] = {};
            GetSystemDirectoryW(systemDir, MAX_PATH);
            lstrcatW(systemDir, L"\\xinput1_3.dll");
            g_realXInput = LoadLibraryW(systemDir);
        }
        return g_realXInput ? GetProcAddress(g_realXInput, reinterpret_cast<LPCSTR>(ordinal)) : nullptr;
    }

    std::vector<Region> BuildRegions()
    {
        SYSTEM_INFO info = {};
        GetSystemInfo(&info);

        std::vector<Region> regions;
        uintptr_t current = reinterpret_cast<uintptr_t>(info.lpMinimumApplicationAddress);
        const uintptr_t maxAddress = reinterpret_cast<uintptr_t>(info.lpMaximumApplicationAddress);

        while (current < maxAddress)
        {
            MEMORY_BASIC_INFORMATION mbi = {};
            if (!VirtualQuery(reinterpret_cast<void*>(current), &mbi, sizeof(mbi)))
                break;

            const uintptr_t begin = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
            const uintptr_t end = begin + mbi.RegionSize;
            if (mbi.State == MEM_COMMIT && IsReadableProtect(mbi.Protect))
                regions.push_back({begin, end, IsWritableProtect(mbi.Protect)});

            current = end;
        }

        std::sort(regions.begin(), regions.end(), [](const Region& a, const Region& b) { return a.begin < b.begin; });
        return regions;
    }

    const Region* FindRegion(const std::vector<Region>& regions, uintptr_t address)
    {
        size_t lo = 0;
        size_t hi = regions.size();
        while (lo < hi)
        {
            const size_t mid = (lo + hi) / 2;
            if (regions[mid].end <= address)
                lo = mid + 1;
            else
                hi = mid;
        }

        if (lo < regions.size() && regions[lo].begin <= address && address < regions[lo].end)
            return &regions[lo];
        return nullptr;
    }

    bool IsReadableRange(const std::vector<Region>& regions, uintptr_t address, size_t size)
    {
        if (!address || !size)
            return false;
        const auto* region = FindRegion(regions, address);
        return region && address + size <= region->end;
    }

    bool TryReadU32(uintptr_t address, uint32_t& value)
    {
        __try
        {
            value = *reinterpret_cast<const uint32_t*>(address);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    bool SafeGetShaderResource(ID3D11ShaderResourceView* view, ID3D11Resource** resource)
    {
        if (!view || !resource)
            return false;
        __try
        {
            view->GetResource(resource);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    bool TryReadS32(uintptr_t address, int32_t& value)
    {
        __try
        {
            value = *reinterpret_cast<const int32_t*>(address);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    bool TryReadCString(const std::vector<Region>& regions, uint32_t pointer, size_t maxLength, std::string& value)
    {
        value.clear();
        if (!pointer || maxLength > 65536 || !IsReadableRange(regions, pointer, 1))
            return false;

        for (size_t i = 0; i < maxLength; ++i)
        {
            const uintptr_t address = static_cast<uintptr_t>(pointer) + i;
            if (!IsReadableRange(regions, address, 1))
                return false;

            char c = 0;
            __try
            {
                c = *reinterpret_cast<const char*>(address);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }

            if (c == '\0')
                return true;
            value.push_back(c);
        }

        return false;
    }

    bool WriteU32(uintptr_t address, uint32_t value)
    {
        uint32_t current = 0;
        if (TryReadU32(address, current) && current == value)
            return false;

        DWORD oldProtect = 0;
        if (!VirtualProtect(reinterpret_cast<void*>(address), sizeof(value), PAGE_READWRITE, &oldProtect))
            return false;

        __try
        {
            *reinterpret_cast<uint32_t*>(address) = value;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            DWORD ignored = 0;
            VirtualProtect(reinterpret_cast<void*>(address), sizeof(value), oldProtect, &ignored);
            return false;
        }

        DWORD ignored = 0;
        VirtualProtect(reinterpret_cast<void*>(address), sizeof(value), oldProtect, &ignored);
        return true;
    }

    bool WriteU16(uintptr_t address, uint16_t value)
    {
        uint16_t current = 0;
        __try
        {
            current = *reinterpret_cast<const uint16_t*>(address);
            if (current == value)
                return false;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }

        DWORD oldProtect = 0;
        if (!VirtualProtect(reinterpret_cast<void*>(address), sizeof(value), PAGE_READWRITE, &oldProtect))
            return false;
        __try
        {
            *reinterpret_cast<uint16_t*>(address) = value;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            DWORD ignored = 0;
            VirtualProtect(reinterpret_cast<void*>(address), sizeof(value), oldProtect, &ignored);
            return false;
        }
        DWORD ignored = 0;
        VirtualProtect(reinterpret_cast<void*>(address), sizeof(value), oldProtect, &ignored);
        return true;
    }

    bool WriteS32(uintptr_t address, int32_t value)
    {
        return WriteU32(address, static_cast<uint32_t>(value));
    }

    ReturnStack* GetReturnStack()
    {
        if (g_returnStackTls == TLS_OUT_OF_INDEXES)
            return nullptr;

        auto* stack = static_cast<ReturnStack*>(TlsGetValue(g_returnStackTls));
        if (!stack)
        {
            stack = static_cast<ReturnStack*>(HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(ReturnStack)));
            if (stack)
                TlsSetValue(g_returnStackTls, stack);
        }
        return stack;
    }

    extern "C" void __stdcall PushOriginalReturn(uintptr_t value)
    {
        auto* stack = GetReturnStack();
        if (!stack || stack->depth >= static_cast<int>(std::size(stack->values)))
            return;
        stack->values[stack->depth++] = value;
    }

    extern "C" uintptr_t __stdcall PopOriginalReturn()
    {
        auto* stack = GetReturnStack();
        if (!stack || stack->depth <= 0)
            return 0;
        return stack->values[--stack->depth];
    }

    bool IsReadableAddress(uintptr_t address, size_t size)
    {
        if (!address || !size)
            return false;

        MEMORY_BASIC_INFORMATION mbi = {};
        if (!VirtualQuery(reinterpret_cast<void*>(address), &mbi, sizeof(mbi)))
            return false;
        if (mbi.State != MEM_COMMIT || !IsReadableProtect(mbi.Protect))
            return false;

        const uintptr_t begin = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t end = begin + mbi.RegionSize;
        return address >= begin && address + size <= end;
    }

    bool TryReadU16(uintptr_t address, uint16_t& value)
    {
        __try
        {
            value = *reinterpret_cast<const uint16_t*>(address);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    bool TryReadU8(uintptr_t address, uint8_t& value)
    {
        __try
        {
            value = *reinterpret_cast<const uint8_t*>(address);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    bool TryReadBytesSafe(uintptr_t address, void* outBuffer, size_t size)
    {
        __try
        {
            memcpy(outBuffer, reinterpret_cast<const void*>(address), size);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    bool TryMemCmpSafe(uintptr_t address, const void* expected, size_t size)
    {
        __try
        {
            return memcmp(reinterpret_cast<const void*>(address), expected, size) == 0;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    bool TryReadCStringRaw(uint32_t pointer, size_t maxLength, std::string& value);

    std::string FormatHex(uintptr_t value)
    {
        char buffer[32] = {};
        std::snprintf(buffer, sizeof(buffer), "0x%08X", static_cast<unsigned int>(value));
        return buffer;
    }

    uintptr_t RebaseVaForBase(uintptr_t moduleBase, uintptr_t va)
    {
        return moduleBase + (va - T6_IMAGE_BASE);
    }

    bool IsInImage(const PeImageInfo& img, uintptr_t addr)
    {
        return addr >= img.base && addr < img.end;
    }

    uintptr_t ResolveImagePointer(const PeImageInfo& img, uint32_t rawPtr)
    {
        if (!rawPtr)
            return 0;
        if (rawPtr >= img.base && rawPtr < img.end)
            return static_cast<uintptr_t>(rawPtr);
        const size_t imageSpan = img.end - img.base;
        if (rawPtr >= T6_IMAGE_BASE && static_cast<size_t>(rawPtr - T6_IMAGE_BASE) < imageSpan)
            return img.base + static_cast<uintptr_t>(rawPtr - T6_IMAGE_BASE);
        return 0;
    }

    uintptr_t NormalizeToT6Va(const PeImageInfo& img, uintptr_t addr)
    {
        if (!addr)
            return 0;
        return (addr - img.base) + T6_IMAGE_BASE;
    }

    bool ReadPeImageInfo(uintptr_t moduleBase, PeImageInfo& out)
    {
        out = {};
        if (!moduleBase || !IsReadableAddress(moduleBase, sizeof(IMAGE_DOS_HEADER)))
            return false;

        uint16_t mz = 0;
        if (!TryReadU16(moduleBase, mz) || mz != IMAGE_DOS_SIGNATURE)
            return false;

        uint32_t lfanew = 0;
        if (!TryReadU32(moduleBase + offsetof(IMAGE_DOS_HEADER, e_lfanew), lfanew) || lfanew < sizeof(IMAGE_DOS_HEADER) || lfanew > 0x1000)
            return false;

        const uintptr_t ntAddr = moduleBase + lfanew;
        if (!IsReadableAddress(ntAddr, sizeof(IMAGE_NT_HEADERS32)))
            return false;

        uint32_t ntSig = 0;
        if (!TryReadU32(ntAddr, ntSig) || ntSig != IMAGE_NT_SIGNATURE)
            return false;

        const uintptr_t fileHeaderAddr = ntAddr + 4;
        uint16_t numSections = 0;
        uint16_t optHeaderSize = 0;
        uint32_t timeDateStamp = 0;
        if (!TryReadU16(fileHeaderAddr + offsetof(IMAGE_FILE_HEADER, NumberOfSections), numSections)
            || !TryReadU16(fileHeaderAddr + offsetof(IMAGE_FILE_HEADER, SizeOfOptionalHeader), optHeaderSize)
            || !TryReadU32(fileHeaderAddr + offsetof(IMAGE_FILE_HEADER, TimeDateStamp), timeDateStamp))
        {
            return false;
        }
        if (numSections == 0 || numSections > 64 || optHeaderSize < sizeof(IMAGE_OPTIONAL_HEADER32))
            return false;

        const uintptr_t optAddr = fileHeaderAddr + sizeof(IMAGE_FILE_HEADER);
        uint16_t optMagic = 0;
        uint32_t sizeOfImage = 0;
        if (!TryReadU16(optAddr, optMagic) || optMagic != IMAGE_NT_OPTIONAL_HDR32_MAGIC
            || !TryReadU32(optAddr + offsetof(IMAGE_OPTIONAL_HEADER32, SizeOfImage), sizeOfImage)
            || sizeOfImage < 0x10000)
        {
            return false;
        }

        const uintptr_t sectionsAddr = optAddr + optHeaderSize;
        if (!IsReadableAddress(sectionsAddr, static_cast<size_t>(numSections) * sizeof(IMAGE_SECTION_HEADER)))
            return false;

        out.base = moduleBase;
        out.end = moduleBase + sizeOfImage;
        out.timeDateStamp = timeDateStamp;
        out.sizeOfImage = sizeOfImage;
        out.sections.reserve(numSections);

        for (uint16_t i = 0; i < numSections; ++i)
        {
            const uintptr_t secAddr = sectionsAddr + static_cast<size_t>(i) * sizeof(IMAGE_SECTION_HEADER);
            uint32_t virtualSize = 0;
            uint32_t virtualAddress = 0;
            uint32_t rawSize = 0;
            uint32_t chars = 0;
            if (!TryReadU32(secAddr + offsetof(IMAGE_SECTION_HEADER, Misc.VirtualSize), virtualSize)
                || !TryReadU32(secAddr + offsetof(IMAGE_SECTION_HEADER, VirtualAddress), virtualAddress)
                || !TryReadU32(secAddr + offsetof(IMAGE_SECTION_HEADER, SizeOfRawData), rawSize)
                || !TryReadU32(secAddr + offsetof(IMAGE_SECTION_HEADER, Characteristics), chars))
            {
                return false;
            }
            if (virtualAddress >= sizeOfImage)
                continue;
            size_t span = virtualSize ? virtualSize : rawSize;
            const size_t maxSpan = sizeOfImage - virtualAddress;
            if (span > maxSpan)
                span = maxSpan;
            if (span == 0)
                continue;
            out.sections.push_back({moduleBase + virtualAddress, span, chars});
        }
        return !out.sections.empty();
    }

    bool ValidatePoolTablesBasic(const PeImageInfo& img, uintptr_t capsAddr, uintptr_t ptrsAddr)
    {
        const size_t tableBytes = static_cast<size_t>(T6_ASSET_TYPE_COUNT) * 4;
        if (!IsInImage(img, capsAddr) || !IsInImage(img, ptrsAddr))
            return false;
        if (img.end - capsAddr < tableBytes || img.end - ptrsAddr < tableBytes)
            return false;
        if (!IsReadableAddress(capsAddr, tableBytes) || !IsReadableAddress(ptrsAddr, tableBytes))
            return false;

        uint32_t capFont = 0, capLocalize = 0, capStringTable = 0;
        uint32_t rawPtrFont = 0, rawPtrLocalize = 0, rawPtrStringTable = 0;
        if (!TryReadU32(capsAddr + T6_ASSET_FONT * 4, capFont)
            || !TryReadU32(capsAddr + T6_ASSET_LOCALIZE * 4, capLocalize)
            || !TryReadU32(capsAddr + T6_ASSET_STRINGTABLE * 4, capStringTable)
            || !TryReadU32(ptrsAddr + T6_ASSET_FONT * 4, rawPtrFont)
            || !TryReadU32(ptrsAddr + T6_ASSET_LOCALIZE * 4, rawPtrLocalize)
            || !TryReadU32(ptrsAddr + T6_ASSET_STRINGTABLE * 4, rawPtrStringTable))
        {
            return false;
        }

        if (capFont < 1 || capFont > 256 || capLocalize < 1024 || capLocalize > 65536 || capStringTable < 8 || capStringTable > 2048)
            return false;

        const uintptr_t ptrFont = ResolveImagePointer(img, rawPtrFont);
        const uintptr_t ptrLocalize = ResolveImagePointer(img, rawPtrLocalize);
        const uintptr_t ptrStringTable = ResolveImagePointer(img, rawPtrStringTable);
        if (!ptrFont || !ptrLocalize || !ptrStringTable)
            return false;
        if (ptrFont == ptrLocalize || ptrFont == ptrStringTable || ptrLocalize == ptrStringTable)
            return false;
        return true;
    }

    bool ValidatePoolTablesStrict(const PeImageInfo& img, uintptr_t capsAddr, uintptr_t ptrsAddr)
    {
        if (!ValidatePoolTablesBasic(img, capsAddr, ptrsAddr))
            return false;

        for (size_t i = 0; i < std::size(T6_POOL_CAPACITIES_PREFIX); ++i)
        {
            uint32_t value = 0;
            if (!TryReadU32(capsAddr + i * 4, value) || value != T6_POOL_CAPACITIES_PREFIX[i])
                return false;
        }

        uint32_t capFont = 0, capLocalize = 0, capStringTable = 0;
        uint32_t rawPtr34 = 0, rawPtr50 = 0;
        if (!TryReadU32(capsAddr + T6_ASSET_FONT * 4, capFont)
            || !TryReadU32(capsAddr + T6_ASSET_LOCALIZE * 4, capLocalize)
            || !TryReadU32(capsAddr + T6_ASSET_STRINGTABLE * 4, capStringTable)
            || !TryReadU32(ptrsAddr + 34 * 4, rawPtr34)
            || !TryReadU32(ptrsAddr + 50 * 4, rawPtr50))
        {
            return false;
        }

        if (capFont != 16 || capLocalize != 11264 || capStringTable != 96)
            return false;

        return ResolveImagePointer(img, rawPtr34) != 0 && ResolveImagePointer(img, rawPtr50) != 0;
    }

    bool ValidateAssetNamesAt(const PeImageInfo& img, uintptr_t namesAddr)
    {
        const size_t tableBytes = static_cast<size_t>(T6_ASSET_TYPE_COUNT) * 4;
        if (!IsInImage(img, namesAddr) || img.end - namesAddr < tableBytes || !IsReadableAddress(namesAddr, tableBytes))
            return false;

        struct ExpectedName
        {
            int index;
            const char* text;
        };
        const ExpectedName expected[] = {
            {0, "xmodelpieces"},
            {T6_ASSET_FONT, "font"},
            {T6_ASSET_LOCALIZE, "localize"},
            {T6_ASSET_STRINGTABLE, "stringtable"},
            {59, "zbarrier"},
        };

        std::string actual;
        for (const auto& entry : expected)
        {
            uint32_t rawPtr = 0;
            if (!TryReadU32(namesAddr + static_cast<uintptr_t>(entry.index) * 4, rawPtr))
                return false;
            const uintptr_t strAddr = ResolveImagePointer(img, rawPtr);
            if (!strAddr || strAddr > UINT32_MAX)
                return false;
            if (!TryReadCStringRaw(static_cast<uint32_t>(strAddr), 64, actual) || actual != entry.text)
                return false;
        }
        return true;
    }

    bool TryFindPoolsFromData(const PeImageInfo& img, uintptr_t& outCapsAddr, uintptr_t& outPtrsAddr)
    {
        outCapsAddr = 0;
        outPtrsAddr = 0;
        constexpr size_t kMaxDataScanBytes = 0x00800000;
        constexpr size_t kPageSize = 0x1000;
        const size_t prefixBytes = sizeof(T6_POOL_CAPACITIES_PREFIX);

        for (const auto& sec : img.sections)
        {
            if (sec.characteristics & IMAGE_SCN_MEM_EXECUTE)
                continue;
            if (!(sec.characteristics & IMAGE_SCN_MEM_READ))
                continue;

            const size_t scanLen = (std::min)(sec.size, kMaxDataScanBytes);
            if (scanLen < T6_POOL_CAPS_TO_PTRS_OFFSET + static_cast<size_t>(T6_ASSET_TYPE_COUNT) * 4)
                continue;

            for (size_t offset = 0; offset + prefixBytes <= scanLen;)
            {
                const uintptr_t addr = sec.va + offset;
                MEMORY_BASIC_INFORMATION mbi = {};
                if (!VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi))
                    || mbi.State != MEM_COMMIT || !IsReadableProtect(mbi.Protect))
                {
                    const uintptr_t regionEnd = mbi.RegionSize
                        ? (reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize)
                        : (addr + kPageSize);
                    const uintptr_t next = (regionEnd > addr) ? regionEnd : (addr + kPageSize);
                    offset = (next > sec.va) ? static_cast<size_t>(next - sec.va) : scanLen;
                    continue;
                }

                const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
                const size_t maxOffset = (regionEnd > sec.va)
                    ? (std::min)(scanLen, static_cast<size_t>(regionEnd - sec.va))
                    : scanLen;
                if (maxOffset < offset + prefixBytes)
                {
                    offset = (maxOffset > offset) ? maxOffset : (offset + kPageSize);
                    continue;
                }

                while (offset + prefixBytes <= maxOffset)
                {
                    const uintptr_t cur = sec.va + offset;
                    uint32_t first = 0;
                    if (TryReadU32(cur, first) && first == T6_POOL_CAPACITIES_PREFIX[0]
                        && TryMemCmpSafe(cur, T6_POOL_CAPACITIES_PREFIX, prefixBytes))
                    {
                        const uintptr_t ptrsAddr = cur + T6_POOL_CAPS_TO_PTRS_OFFSET;
                        if (ValidatePoolTablesStrict(img, cur, ptrsAddr))
                        {
                            outCapsAddr = cur;
                            outPtrsAddr = ptrsAddr;
                            return true;
                        }
                    }
                    offset += 4;
                }
            }
        }
        return false;
    }

    bool TryFindXAssetEntriesFromText(const PeImageInfo& img, uintptr_t& outEntriesAddr)
    {
        outEntriesAddr = 0;
        constexpr size_t kPageSize = 0x1000;
        constexpr size_t kFollowWindow = 80;
        const size_t patSize = sizeof(T6_DB_FIND_MOD_PATTERN);
        const size_t minTableBytes = static_cast<size_t>(T6_XASSET_ENTRY_COUNT) * T6_XASSET_ENTRY_SIZE;

        std::unordered_map<uintptr_t, int> votes;

        for (const auto& sec : img.sections)
        {
            if (!(sec.characteristics & IMAGE_SCN_MEM_EXECUTE))
                continue;
            if (sec.size < patSize)
                continue;

            for (size_t offset = 0; offset + patSize <= sec.size;)
            {
                const uintptr_t addr = sec.va + offset;
                MEMORY_BASIC_INFORMATION mbi = {};
                if (!VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi))
                    || mbi.State != MEM_COMMIT || !IsReadableProtect(mbi.Protect))
                {
                    const uintptr_t regionEnd = mbi.RegionSize
                        ? (reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize)
                        : (addr + kPageSize);
                    const uintptr_t next = (regionEnd > addr) ? regionEnd : (addr + kPageSize);
                    offset = (next > sec.va) ? static_cast<size_t>(next - sec.va) : sec.size;
                    continue;
                }

                const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
                const size_t maxOffset = (regionEnd > sec.va)
                    ? (std::min)(sec.size, static_cast<size_t>(regionEnd - sec.va))
                    : sec.size;
                if (maxOffset < offset + patSize)
                {
                    offset = (maxOffset > offset) ? maxOffset : (offset + kPageSize);
                    continue;
                }

                while (offset + patSize <= maxOffset)
                {
                    const uintptr_t cur = sec.va + offset;
                    uint8_t firstByte = 0;
                    if (!TryReadU8(cur, firstByte))
                    {
                        offset = maxOffset;
                        break;
                    }

                    if (firstByte == T6_DB_FIND_MOD_PATTERN[0] && TryMemCmpSafe(cur, T6_DB_FIND_MOD_PATTERN, patSize))
                    {
                        const size_t winStart = offset + patSize;
                        const size_t winEnd = (std::min)(sec.size, winStart + kFollowWindow);
                        for (size_t w = winStart; w + 7 <= winEnd; ++w)
                        {
                            const uintptr_t wa = sec.va + w;
                            if (!IsReadableAddress(wa, 8))
                                break;
                            uint8_t b[8] = {};
                            if (!TryReadBytesSafe(wa, b, 8))
                                break;

                            uint32_t rawImm = 0;
                            bool foundImm = false;
                            // shl eax, 4; add eax, imm32
                            if (b[0] == 0xC1 && b[1] == 0xE0 && b[2] == 0x04 && b[3] == 0x05)
                            {
                                memcpy(&rawImm, b + 4, 4);
                                foundImm = true;
                            }
                            // shl r32, 4; add r32, imm32 (ecx/edx/ebx/esi/edi)
                            else if (b[0] == 0xC1 && b[2] == 0x04 && b[3] == 0x81
                                && ((b[1] == 0xE1 && b[4] == 0xC1) || (b[1] == 0xE2 && b[4] == 0xC2)
                                    || (b[1] == 0xE3 && b[4] == 0xC3) || (b[1] == 0xE6 && b[4] == 0xC6)
                                    || (b[1] == 0xE7 && b[4] == 0xC7)))
                            {
                                if (w + 9 <= winEnd && IsReadableAddress(wa + 5, 4) && TryReadBytesSafe(wa + 5, &rawImm, 4))
                                    foundImm = true;
                            }
                            // sub ecx, imm32; sar ecx, 4
                            else if (b[0] == 0x81 && b[1] == 0xE9 && w + 9 <= winEnd && IsReadableAddress(wa + 6, 3))
                            {
                                uint8_t tail[3] = {};
                                if (!TryReadBytesSafe(wa + 6, tail, 3))
                                    break;
                                if (tail[0] == 0xC1 && tail[1] == 0xF9 && tail[2] == 0x04)
                                {
                                    memcpy(&rawImm, b + 2, 4);
                                    foundImm = true;
                                }
                            }

                            if (foundImm)
                            {
                                const uintptr_t resolved = ResolveImagePointer(img, rawImm);
                                if (resolved && img.end - resolved >= minTableBytes)
                                {
                                    votes[resolved] += 1;
                                    break;
                                }
                            }
                        }
                        offset += patSize;
                        continue;
                    }
                    ++offset;
                }
            }
        }

        int bestVotes = 0;
        uintptr_t bestAddr = 0;
        for (const auto& kv : votes)
        {
            if (kv.second > bestVotes)
            {
                bestVotes = kv.second;
                bestAddr = kv.first;
            }
        }
        if (bestAddr)
        {
            outEntriesAddr = bestAddr;
            return true;
        }
        return false;
    }

    bool ResolveRuntimeProfileForBase(uintptr_t moduleBase, int scanPass, T6RuntimeProfile& outProfile)
    {
        outProfile = {};
        PeImageInfo img;
        if (!ReadPeImageInfo(moduleBase, img))
            return false;

        // Tier 1: Known 2026 Steam layout (Aug 2026, Oct 2026, and any future
        // patch whose .data/BSS asset table layout matches).
        {
            const uintptr_t capsAddr = RebaseVaForBase(moduleBase, T6_STEAM2026_POOL_CAPS_VA);
            const uintptr_t ptrsAddr = RebaseVaForBase(moduleBase, T6_STEAM2026_POOL_PTRS_VA);
            const uintptr_t namesAddr = RebaseVaForBase(moduleBase, T6_STEAM2026_ASSET_NAMES_VA);
            if (ValidatePoolTablesStrict(img, capsAddr, ptrsAddr) && ValidateAssetNamesAt(img, namesAddr))
            {
                uint32_t rawPtr34 = 0;
                uint32_t rawPtr50 = 0;
                TryReadU32(ptrsAddr + 34 * 4, rawPtr34);
                TryReadU32(ptrsAddr + 50 * 4, rawPtr50);
                const uintptr_t ptr34Va = NormalizeToT6Va(img, ResolveImagePointer(img, rawPtr34));
                const uintptr_t ptr50Va = NormalizeToT6Va(img, ResolveImagePointer(img, rawPtr50));
                if (ptr34Va == T6_STEAM2026_ASSET34_PTR_VA && ptr50Va == T6_STEAM2026_ASSET50_PTR_VA)
                {
                    if (img.timeDateStamp == T6_TS_STEAM_2026_08)
                        outProfile.name = "steam-2026-08";
                    else if (img.timeDateStamp == T6_TS_STEAM_2026_10)
                        outProfile.name = "steam-2026-10";
                    else
                        outProfile.name = "steam-2026-compat";
                    outProfile.poolPointersVa = T6_STEAM2026_POOL_PTRS_VA;
                    outProfile.poolCapacitiesVa = T6_STEAM2026_POOL_CAPS_VA;
                    outProfile.xassetEntriesVa = T6_STEAM2026_XASSET_ENTRIES_VA;
                    outProfile.dbFindXAssetEntryVa = (img.timeDateStamp == T6_TS_STEAM_2026_08) ? T6_STEAM2026_08_DB_FIND_VA : 0;
                    outProfile.timeDateStamp = img.timeDateStamp;
                    return true;
                }
            }
        }

        // Tier 2: Known pre-update layout.
        {
            const uintptr_t capsAddr = RebaseVaForBase(moduleBase, T6_OLD_POOL_CAPS_VA);
            const uintptr_t ptrsAddr = RebaseVaForBase(moduleBase, T6_OLD_POOL_PTRS_VA);
            const uintptr_t dbFindAddr = RebaseVaForBase(moduleBase, T6_OLD_DB_FIND_VA);
            const bool prologueMatch = IsReadableAddress(dbFindAddr, sizeof(DB_FIND_PROLOGUE))
                && TryMemCmpSafe(dbFindAddr, DB_FIND_PROLOGUE, sizeof(DB_FIND_PROLOGUE));
            if ((prologueMatch && ValidatePoolTablesBasic(img, capsAddr, ptrsAddr))
                || ValidatePoolTablesStrict(img, capsAddr, ptrsAddr))
            {
                outProfile.name = "old-pre-update";
                outProfile.poolPointersVa = T6_OLD_POOL_PTRS_VA;
                outProfile.poolCapacitiesVa = T6_OLD_POOL_CAPS_VA;
                outProfile.xassetEntriesVa = T6_OLD_XASSET_ENTRIES_VA;
                outProfile.dbFindXAssetEntryVa = T6_OLD_DB_FIND_VA;
                outProfile.timeDateStamp = img.timeDateStamp;
                return true;
            }
        }

        // Tier 3: Dynamic discovery for future shifted x86 BO2 updates.
        {
            uintptr_t dynCapsAddr = 0;
            uintptr_t dynPtrsAddr = 0;
            if (TryFindPoolsFromData(img, dynCapsAddr, dynPtrsAddr))
            {
                uintptr_t dynEntriesAddr = 0;
                if (TryFindXAssetEntriesFromText(img, dynEntriesAddr))
                {
                    outProfile.name = "dynamic-scan";
                    outProfile.poolPointersVa = NormalizeToT6Va(img, dynPtrsAddr);
                    outProfile.poolCapacitiesVa = NormalizeToT6Va(img, dynCapsAddr);
                    outProfile.xassetEntriesVa = NormalizeToT6Va(img, dynEntriesAddr);
                    outProfile.dbFindXAssetEntryVa = 0;
                    outProfile.timeDateStamp = img.timeDateStamp;
                    return true;
                }
                if (scanPass >= 20)
                {
                    uint32_t rawPtr34 = 0;
                    uint32_t rawPtr50 = 0;
                    TryReadU32(dynPtrsAddr + 34 * 4, rawPtr34);
                    TryReadU32(dynPtrsAddr + 50 * 4, rawPtr50);
                    const uintptr_t p34 = ResolveImagePointer(img, rawPtr34);
                    const uintptr_t p50 = ResolveImagePointer(img, rawPtr50);
                    const size_t minTableBytes = static_cast<size_t>(T6_XASSET_ENTRY_COUNT) * T6_XASSET_ENTRY_SIZE;
                    if (p34 && p50 && p50 > p34 && (p50 - p34) >= minTableBytes && (p50 - p34) <= 0x80000)
                        dynEntriesAddr = p34 + 0x24;
                    outProfile.name = "dynamic-data-fallback";
                    outProfile.poolPointersVa = NormalizeToT6Va(img, dynPtrsAddr);
                    outProfile.poolCapacitiesVa = NormalizeToT6Va(img, dynCapsAddr);
                    outProfile.xassetEntriesVa = dynEntriesAddr ? NormalizeToT6Va(img, dynEntriesAddr) : 0;
                    outProfile.dbFindXAssetEntryVa = 0;
                    outProfile.timeDateStamp = img.timeDateStamp;
                    return true;
                }
            }
        }

        return false;
    }

    const T6RuntimeProfile* ResolveRuntimeProfile()
    {
        if (g_runtimeProfile)
            return g_runtimeProfile;

        const auto moduleBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        T6RuntimeProfile resolved;
        if (ResolveRuntimeProfileForBase(moduleBase, g_scanPass, resolved))
        {
            g_resolvedProfile = resolved;
            g_runtimeProfile = &g_resolvedProfile;
            Log(std::string("runtime profile selected: ") + g_runtimeProfile->name
                + " ts=" + FormatHex(g_runtimeProfile->timeDateStamp)
                + " pools=" + FormatHex(g_runtimeProfile->poolPointersVa)
                + " caps=" + FormatHex(g_runtimeProfile->poolCapacitiesVa)
                + " entries=" + FormatHex(g_runtimeProfile->xassetEntriesVa));
            return g_runtimeProfile;
        }

        if (g_scanPass <= 1 || g_scanPass == 20)
            Log("runtime profile not recognized (pass=" + std::to_string(g_scanPass) + ")");
        return nullptr;
    }

    bool TryReadCStringRaw(uint32_t pointer, size_t maxLength, std::string& value)
    {
        value.clear();
        if (!pointer || maxLength > 65536)
            return false;

        for (size_t i = 0; i < maxLength; ++i)
        {
            const uintptr_t address = static_cast<uintptr_t>(pointer) + i;
            if (!IsReadableAddress(address, 1))
                return false;

            char c = 0;
            __try
            {
                c = *reinterpret_cast<const char*>(address);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }

            if (c == '\0')
                return true;
            value.push_back(c);
        }

        return false;
    }

    int32_t ComHashString(const char* text)
    {
        if (!text)
            return 0;

        uint32_t hash = 5381;
        for (const auto* p = reinterpret_cast<const unsigned char*>(text); *p; ++p)
            hash = ((hash << 5) + hash) + static_cast<unsigned char>(tolower(*p));
        return static_cast<int32_t>(hash);
    }

    bool MatchesCurrentValue(const std::string& current, const std::string& original, const std::string& translated)
    {
        return current == original || current == translated;
    }

    bool TryPatchLocalizeAt(const std::vector<Region>& regions,
                            uintptr_t address,
                            uint32_t valuePtr,
                            uint32_t namePtr,
                            int& candidates,
                            int& matched,
                            int& patched)
    {
        std::string name;
        std::string current;

        if (!TryReadCString(regions, namePtr, 256, name))
            return false;

        const auto found = g_payload.localizeByName.find(NormalizeKey(name));
        if (found == g_payload.localizeByName.end())
            return false;

        ++candidates;
        for (const size_t recordIndex : found->second)
        {
            const auto& record = g_payload.localize[recordIndex];
            const size_t maxLength = (std::max)(record.original.size(), record.translated.size()) + 1;
            if (!TryReadCString(regions, valuePtr, maxLength, current))
                continue;

            if (!MatchesCurrentValue(current, record.original, record.translated))
                continue;

            ++matched;
            const auto translatedPtr = reinterpret_cast<uint32_t>(record.translated.c_str());
            if (valuePtr != translatedPtr && WriteU32(address, translatedPtr))
                ++patched;
            return true;
        }

        return false;
    }

    int ApplyLocalize(const std::vector<Region>& regions, int& candidates, int& matched)
    {
        int patched = 0;
        candidates = 0;
        matched = 0;

        for (const auto& region : regions)
        {
            for (uintptr_t address = region.begin; address + 8 <= region.end; address += 4)
            {
                uint32_t firstPtr = 0;
                uint32_t secondPtr = 0;
                if (!TryReadU32(address, firstPtr) || !TryReadU32(address + 4, secondPtr))
                    continue;

                if (TryPatchLocalizeAt(regions, address, firstPtr, secondPtr, candidates, matched, patched))
                    continue;

                TryPatchLocalizeAt(regions, address + 4, secondPtr, firstPtr, candidates, matched, patched);
            }
        }

        return patched;
    }

    void RebuildCellIndex(const StringTable32& table, uint32_t cellCount)
    {
        if (!table.cellIndex || cellCount > 65535)
            return;

        std::vector<uint16_t> indices(cellCount);
        for (uint32_t i = 0; i < cellCount; ++i)
            indices[i] = static_cast<uint16_t>(i);

        const auto* cells = reinterpret_cast<const StringTableCell32*>(table.values);
        std::sort(indices.begin(),
                  indices.end(),
                  [&](uint16_t a, uint16_t b)
                  {
                      const auto& cellA = cells[a];
                      const auto& cellB = cells[b];
                      if (cellA.hash != cellB.hash)
                          return cellA.hash < cellB.hash;
                      return (a % table.columnCount) < (b % table.columnCount);
                  });

        DWORD oldProtect = 0;
        const size_t byteCount = indices.size() * sizeof(uint16_t);
        if (!VirtualProtect(reinterpret_cast<void*>(table.cellIndex), byteCount, PAGE_READWRITE, &oldProtect))
            return;

        memcpy(reinterpret_cast<void*>(table.cellIndex), indices.data(), byteCount);

        DWORD ignored = 0;
        VirtualProtect(reinterpret_cast<void*>(table.cellIndex), byteCount, oldProtect, &ignored);
    }

    int ApplyStringTables(const std::vector<Region>& regions, int& tableCandidates, int& cellMatched)
    {
        int patched = 0;
        tableCandidates = 0;
        cellMatched = 0;
        std::string tableName;
        std::string current;

        for (const auto& region : regions)
        {
            for (uintptr_t address = region.begin; address + sizeof(StringTable32) <= region.end; address += 4)
            {
                StringTable32 table = {};
                if (!TryReadU32(address, table.name) || !TryReadS32(address + 4, table.columnCount) || !TryReadS32(address + 8, table.rowCount)
                    || !TryReadU32(address + 12, table.values) || !TryReadU32(address + 16, table.cellIndex))
                {
                    continue;
                }

                if (table.columnCount <= 0 || table.columnCount > 64 || table.rowCount <= 0 || table.rowCount > 10000 || !table.values)
                    continue;

                if (!TryReadCString(regions, table.name, 260, tableName))
                    continue;

                const auto found = g_payload.stringTablesByName.find(tableName);
                if (found == g_payload.stringTablesByName.end())
                    continue;
                ++tableCandidates;

                const uint32_t cellCount = static_cast<uint32_t>(table.columnCount) * static_cast<uint32_t>(table.rowCount);
                if (!IsReadableRange(regions, table.values, sizeof(StringTableCell32)))
                    continue;

                bool tableChanged = false;
                for (const size_t recordIndex : found->second)
                {
                    const auto& record = g_payload.stringTables[recordIndex];
                    if (record.column >= static_cast<uint32_t>(table.columnCount) || record.row >= static_cast<uint32_t>(table.rowCount))
                        continue;

                    const uint32_t cellIndex = record.row * static_cast<uint32_t>(table.columnCount) + record.column;
                    if (cellIndex >= cellCount)
                        continue;

                    const uintptr_t cellAddress = table.values + static_cast<uintptr_t>(cellIndex) * sizeof(StringTableCell32);
                    if (!IsReadableRange(regions, cellAddress, sizeof(StringTableCell32)))
                        continue;

                    uint32_t stringPtr = 0;
                    if (!TryReadU32(cellAddress, stringPtr))
                        continue;

                    const size_t maxLength = std::max(record.original.size(), record.translated.size()) + 1;
                    if (!TryReadCString(regions, stringPtr, maxLength, current))
                        continue;

                    if (!MatchesCurrentValue(current, record.original, record.translated))
                        continue;

                    ++cellMatched;
                    const auto translatedPtr = reinterpret_cast<uint32_t>(record.translated.c_str());
                    const int32_t translatedHash = ComHashString(record.translated.c_str());
                    if (stringPtr != translatedPtr)
                    {
                        if (WriteU32(cellAddress, translatedPtr))
                        {
                            WriteS32(cellAddress + 4, translatedHash);
                            ++patched;
                            tableChanged = true;
                        }
                    }
                }

                if (tableChanged)
                    RebuildCellIndex(table, cellCount);
            }
        }

        return patched;
    }

    bool ReadPoolInfo(const std::vector<Region>& regions, int assetType, uint32_t& pool, uint32_t& capacity)
    {
        const auto* profile = ResolveRuntimeProfile();
        if (!profile)
            return false;
        const uintptr_t poolPointers = RebaseT6Va(profile->poolPointersVa);
        const uintptr_t poolCapacities = RebaseT6Va(profile->poolCapacitiesVa);
        if (!IsReadableRange(regions, poolPointers + static_cast<uintptr_t>(assetType) * 4, 4)
            || !IsReadableRange(regions, poolCapacities + static_cast<uintptr_t>(assetType) * 4, 4))
        {
            return false;
        }

        return TryReadU32(poolPointers + static_cast<uintptr_t>(assetType) * 4, pool)
            && TryReadU32(poolCapacities + static_cast<uintptr_t>(assetType) * 4, capacity) && pool != 0 && capacity != 0;
    }

    int ApplyLocalizePool(const std::vector<Region>& regions, uint32_t pool, uint32_t capacity, int& candidates, int& matched)
    {
        int patched = 0;
        candidates = 0;
        matched = 0;

        const uint32_t maxCapacity = (std::min)(capacity, 0x40000u);
        for (uint32_t i = 0; i < maxCapacity; ++i)
        {
            const uintptr_t address = static_cast<uintptr_t>(pool) + static_cast<uintptr_t>(i) * 8;
            if (!IsReadableRange(regions, address, 8))
                break;

            uint32_t firstPtr = 0;
            uint32_t secondPtr = 0;
            if (!TryReadU32(address, firstPtr) || !TryReadU32(address + 4, secondPtr))
                continue;

            if (TryPatchLocalizeAt(regions, address, firstPtr, secondPtr, candidates, matched, patched))
                continue;

            TryPatchLocalizeAt(regions, address + 4, secondPtr, firstPtr, candidates, matched, patched);
        }

        return patched;
    }

    int ApplyLocalizePoolLoose(const std::vector<Region>& regions, uint32_t pool, uint32_t capacity, int& keyPointers, int& matched)
    {
        int patched = 0;
        keyPointers = 0;
        matched = 0;

        const uintptr_t begin = pool;
        const uintptr_t byteCount = static_cast<uintptr_t>((std::min)(capacity, 0x40000u)) * 64u;
        const uintptr_t end = begin + byteCount;
        std::string possibleKey;
        std::string possibleValue;
        int loggedSamples = 0;

        for (uintptr_t address = begin; address + 4 <= end; address += 4)
        {
            if (!IsReadableRange(regions, address, 4))
                break;

            uint32_t keyPtr = 0;
            if (!TryReadU32(address, keyPtr))
                continue;

            if (!TryReadCString(regions, keyPtr, 256, possibleKey))
                continue;

            const auto found = g_payload.localizeByName.find(NormalizeKey(possibleKey));
            if (found == g_payload.localizeByName.end())
                continue;

            ++keyPointers;
            if (loggedSamples < 8)
            {
                Log("localize key sample offset=" + std::to_string(address - begin) + " key=" + possibleKey);
                ++loggedSamples;
            }

            for (int neighbor = -4; neighbor <= 4; ++neighbor)
            {
                if (neighbor == 0)
                    continue;

                const auto signedValueAddress = static_cast<int64_t>(address) + static_cast<int64_t>(neighbor) * 4;
                if (signedValueAddress < static_cast<int64_t>(begin))
                    continue;

                const uintptr_t valueAddress = static_cast<uintptr_t>(signedValueAddress);
                if (!IsReadableRange(regions, valueAddress, 4))
                    continue;

                uint32_t valuePtr = 0;
                if (!TryReadU32(valueAddress, valuePtr))
                    continue;

                for (const size_t recordIndex : found->second)
                {
                    const auto& record = g_payload.localize[recordIndex];
                    const size_t maxLength = (std::max)(record.original.size(), record.translated.size()) + 1;
                    if (!TryReadCString(regions, valuePtr, maxLength, possibleValue))
                        continue;

                    if (!MatchesCurrentValue(possibleValue, record.original, record.translated))
                        continue;

                    ++matched;
                    const auto translatedPtr = reinterpret_cast<uint32_t>(record.translated.c_str());
                    if (valuePtr != translatedPtr && WriteU32(valueAddress, translatedPtr))
                        ++patched;
                    break;
                }
            }
        }

        return patched;
    }

    bool TryPatchLocalizeHeader(const std::vector<Region>& regions,
                                uint32_t header,
                                int& candidates,
                                int& matched,
                                int& patched,
                                int& samplesLogged);
    bool TryPatchStringTableHeader(const std::vector<Region>& regions, uint32_t header, int& tableCandidates, int& cellMatched, int& patched);

    int ApplyLocalizePointerPool(const std::vector<Region>& regions, uint32_t pool, uint32_t capacity, int& candidates, int& matched)
    {
        int patched = 0;
        int samplesLogged = 0;
        candidates = 0;
        matched = 0;
        std::unordered_set<uint32_t> seen;

        const uint32_t maxCapacity = (std::min)(capacity, 0x40000u);
        for (uint32_t i = 0; i < maxCapacity; ++i)
        {
            const uintptr_t pointerAddress = static_cast<uintptr_t>(pool) + static_cast<uintptr_t>(i) * 4u;
            if (!IsReadableRange(regions, pointerAddress, 4))
                break;

            uint32_t header = 0;
            if (!TryReadU32(pointerAddress, header) || !header || !seen.insert(header).second)
                continue;

            TryPatchLocalizeHeader(regions, header, candidates, matched, patched, samplesLogged);
        }

        if (g_scanPass <= 2)
            Log("localize pointer pool patched=" + std::to_string(patched) + " candidates=" + std::to_string(candidates)
                + " matched=" + std::to_string(matched));
        return patched;
    }

    int ApplyStringTablePool(const std::vector<Region>& regions, uint32_t pool, uint32_t capacity, int& tableCandidates, int& cellMatched)
    {
        int patched = 0;
        tableCandidates = 0;
        cellMatched = 0;
        std::string tableName;
        std::string current;

        const uint32_t maxCapacity = (std::min)(capacity, 4096u);
        for (uint32_t i = 0; i < maxCapacity; ++i)
        {
            const uintptr_t address = static_cast<uintptr_t>(pool) + static_cast<uintptr_t>(i) * sizeof(StringTable32);
            if (!IsReadableRange(regions, address, sizeof(StringTable32)))
                break;

            StringTable32 table = {};
            if (!TryReadU32(address, table.name) || !TryReadS32(address + 4, table.columnCount) || !TryReadS32(address + 8, table.rowCount)
                || !TryReadU32(address + 12, table.values) || !TryReadU32(address + 16, table.cellIndex))
            {
                continue;
            }

            if (table.columnCount <= 0 || table.columnCount > 64 || table.rowCount <= 0 || table.rowCount > 10000 || !table.values)
                continue;

            if (!TryReadCString(regions, table.name, 260, tableName))
                continue;

            const auto found = g_payload.stringTablesByName.find(tableName);
            if (found == g_payload.stringTablesByName.end())
                continue;

            ++tableCandidates;
            const uint32_t cellCount = static_cast<uint32_t>(table.columnCount) * static_cast<uint32_t>(table.rowCount);
            bool tableChanged = false;

            for (const size_t recordIndex : found->second)
            {
                const auto& record = g_payload.stringTables[recordIndex];
                if (record.column >= static_cast<uint32_t>(table.columnCount) || record.row >= static_cast<uint32_t>(table.rowCount))
                    continue;

                const uint32_t cellIndex = record.row * static_cast<uint32_t>(table.columnCount) + record.column;
                if (cellIndex >= cellCount)
                    continue;

                const uintptr_t cellAddress = table.values + static_cast<uintptr_t>(cellIndex) * sizeof(StringTableCell32);
                if (!IsReadableRange(regions, cellAddress, sizeof(StringTableCell32)))
                    continue;

                uint32_t stringPtr = 0;
                if (!TryReadU32(cellAddress, stringPtr))
                    continue;

                const size_t maxLength = (std::max)(record.original.size(), record.translated.size()) + 1;
                if (!TryReadCString(regions, stringPtr, maxLength, current))
                    continue;

                if (!MatchesCurrentValue(current, record.original, record.translated))
                    continue;

                ++cellMatched;
                const auto translatedPtr = reinterpret_cast<uint32_t>(record.translated.c_str());
                const int32_t translatedHash = ComHashString(record.translated.c_str());
                if (stringPtr != translatedPtr && WriteU32(cellAddress, translatedPtr))
                {
                    WriteS32(cellAddress + 4, translatedHash);
                    ++patched;
                    tableChanged = true;
                }
            }

            if (tableChanged)
                RebuildCellIndex(table, cellCount);
        }

        return patched;
    }

    int ApplyStringTablePointerPool(const std::vector<Region>& regions, uint32_t pool, uint32_t capacity, int& tableCandidates, int& cellMatched)
    {
        int patched = 0;
        tableCandidates = 0;
        cellMatched = 0;
        std::unordered_set<uint32_t> seen;

        const uint32_t maxCapacity = (std::min)(capacity, 4096u);
        for (uint32_t i = 0; i < maxCapacity; ++i)
        {
            const uintptr_t pointerAddress = static_cast<uintptr_t>(pool) + static_cast<uintptr_t>(i) * 4u;
            if (!IsReadableRange(regions, pointerAddress, 4))
                break;

            uint32_t header = 0;
            if (!TryReadU32(pointerAddress, header) || !header || !seen.insert(header).second)
                continue;

            TryPatchStringTableHeader(regions, header, tableCandidates, cellMatched, patched);
        }

        if (g_scanPass <= 2)
            Log("stringtable pointer pool patched=" + std::to_string(patched) + " candidates=" + std::to_string(tableCandidates)
                + " matched=" + std::to_string(cellMatched));
        return patched;
    }

    bool TryPatchLocalizeHeader(const std::vector<Region>& regions,
                                uint32_t header,
                                int& candidates,
                                int& matched,
                                int& patched,
                                int& samplesLogged)
    {
        if (!IsReadableRange(regions, header, 8))
            return false;

        uint32_t firstPtr = 0;
        uint32_t secondPtr = 0;
        if (!TryReadU32(header, firstPtr) || !TryReadU32(static_cast<uintptr_t>(header) + 4, secondPtr))
            return false;

        std::string first;
        std::string second;
        const bool firstReadable = TryReadCString(regions, firstPtr, 512, first);
        const bool secondReadable = TryReadCString(regions, secondPtr, 512, second);

        struct Candidate
        {
            uint32_t namePtr;
            uint32_t valuePtr;
            uintptr_t valueField;
            std::string name;
        };

        Candidate candidatesToTry[2] = {
            {secondPtr, firstPtr, header, second},
            {firstPtr, secondPtr, static_cast<uintptr_t>(header) + 4, first},
        };

        if (!firstReadable && !secondReadable)
            return false;

        for (const auto& candidate : candidatesToTry)
        {
            if (candidate.name.empty())
                continue;

            const auto found = g_payload.localizeByName.find(NormalizeKey(candidate.name));
            if (found == g_payload.localizeByName.end())
                continue;

            ++candidates;
            if (samplesLogged < 12)
            {
                Log("xasset localize sample key=" + candidate.name + " header=" + std::to_string(header));
                ++samplesLogged;
            }

            std::string current;
            for (const size_t recordIndex : found->second)
            {
                const auto& record = g_payload.localize[recordIndex];
                const size_t maxLength = (std::max)(record.original.size(), record.translated.size()) + 1;
                if (!TryReadCString(regions, candidate.valuePtr, maxLength, current))
                    continue;

                if (!MatchesCurrentValue(current, record.original, record.translated))
                    continue;

                ++matched;
                const auto translatedPtr = reinterpret_cast<uint32_t>(record.translated.c_str());
                if (candidate.valuePtr != translatedPtr && WriteU32(candidate.valueField, translatedPtr))
                    ++patched;
                return true;
            }
        }

        return false;
    }

    bool TryPatchStringTableHeader(const std::vector<Region>& regions, uint32_t header, int& tableCandidates, int& cellMatched, int& patched)
    {
        if (!IsReadableRange(regions, header, sizeof(StringTable32)))
            return false;

        StringTable32 table = {};
        if (!TryReadU32(header, table.name) || !TryReadS32(static_cast<uintptr_t>(header) + 4, table.columnCount)
            || !TryReadS32(static_cast<uintptr_t>(header) + 8, table.rowCount) || !TryReadU32(static_cast<uintptr_t>(header) + 12, table.values)
            || !TryReadU32(static_cast<uintptr_t>(header) + 16, table.cellIndex))
        {
            return false;
        }

        if (table.columnCount <= 0 || table.columnCount > 64 || table.rowCount <= 0 || table.rowCount > 10000 || !table.values)
            return false;

        std::string tableName;
        TryReadCString(regions, table.name, 260, tableName);

        const auto found = g_payload.stringTablesByName.find(tableName);
        bool tableChanged = false;
        const uint32_t cellCount = static_cast<uint32_t>(table.columnCount) * static_cast<uint32_t>(table.rowCount);

        if (found != g_payload.stringTablesByName.end())
        {
            ++tableCandidates;
            for (const size_t recordIndex : found->second)
            {
                const auto& record = g_payload.stringTables[recordIndex];
                if (record.column >= static_cast<uint32_t>(table.columnCount) || record.row >= static_cast<uint32_t>(table.rowCount))
                    continue;

                const uint32_t cellIndex = record.row * static_cast<uint32_t>(table.columnCount) + record.column;
                if (cellIndex >= cellCount)
                    continue;

                const uintptr_t cellAddress = table.values + static_cast<uintptr_t>(cellIndex) * sizeof(StringTableCell32);
                if (!IsReadableRange(regions, cellAddress, sizeof(StringTableCell32)))
                    continue;

                uint32_t stringPtr = 0;
                if (!TryReadU32(cellAddress, stringPtr))
                    continue;

                std::string current;
                const size_t maxLength = (std::max)(record.original.size(), record.translated.size()) + 1;
                if (!TryReadCString(regions, stringPtr, maxLength, current))
                    continue;

                if (!MatchesCurrentValue(current, record.original, record.translated))
                    continue;

                ++cellMatched;
                const auto translatedPtr = reinterpret_cast<uint32_t>(record.translated.c_str());
                if (stringPtr != translatedPtr && WriteU32(cellAddress, translatedPtr))
                {
                    WriteS32(cellAddress + 4, ComHashString(record.translated.c_str()));
                    ++patched;
                    tableChanged = true;
                }
            }
        }

        if (tableChanged)
            RebuildCellIndex(table, cellCount);
        return true;
    }

    bool TryPatchLocalizeHeaderRaw(uint32_t header, bool& patchedValue, std::string& patchedKey)
    {
        patchedValue = false;
        patchedKey.clear();

        if (!IsReadableAddress(header, 8))
            return false;

        uint32_t firstPtr = 0;
        uint32_t secondPtr = 0;
        if (!TryReadU32(header, firstPtr) || !TryReadU32(static_cast<uintptr_t>(header) + 4, secondPtr))
            return false;

        std::string first;
        std::string second;
        TryReadCStringRaw(firstPtr, 512, first);
        TryReadCStringRaw(secondPtr, 512, second);

        struct Candidate
        {
            uint32_t namePtr;
            uint32_t valuePtr;
            uintptr_t valueField;
            const std::string* name;
        };

        const Candidate candidatesToTry[2] = {
            {secondPtr, firstPtr, header, &second},
            {firstPtr, secondPtr, static_cast<uintptr_t>(header) + 4, &first},
        };

        for (const auto& candidate : candidatesToTry)
        {
            if (!candidate.name || candidate.name->empty())
                continue;

            const auto found = g_payload.localizeByName.find(NormalizeKey(*candidate.name));
            if (found == g_payload.localizeByName.end())
                continue;

            patchedKey = *candidate.name;
            InterlockedIncrement(&g_hookLocalizeCandidates);

            std::string current;
            for (const size_t recordIndex : found->second)
            {
                const auto& record = g_payload.localize[recordIndex];
                const size_t maxLength = (std::max)(record.original.size(), record.translated.size()) + 1;
                if (!TryReadCStringRaw(candidate.valuePtr, maxLength, current))
                    continue;

                if (!MatchesCurrentValue(current, record.original, record.translated))
                    continue;

                const auto translatedPtr = reinterpret_cast<uint32_t>(record.translated.c_str());
                if (candidate.valuePtr != translatedPtr && WriteU32(candidate.valueField, translatedPtr))
                {
                    patchedValue = true;
                    InterlockedIncrement(&g_hookLocalizePatched);
                }
                return true;
            }
            return true;
        }

        return false;
    }

    bool PatchFontHeader(uintptr_t header, const char* sourceTag, bool logPatch);

    extern "C" void __stdcall OnDBFindXAssetEntryReturn(uint32_t assetType, uint32_t entry)
    {
        const LONG callIndex = InterlockedIncrement(&g_lookupCalls);
        if (callIndex <= 24)
            Log("lookup call type=" + std::to_string(assetType) + " entry=" + std::to_string(entry));

        if (!entry || !g_payloadLoaded)
            return;

        uint32_t header = 0;
        if (!TryReadU32(static_cast<uintptr_t>(entry) + 4, header) || !header)
            return;

        if (assetType == T6_ASSET_LOCALIZE)
        {
            const LONG localizeIndex = InterlockedIncrement(&g_lookupLocalizeCalls);
            bool patchedValue = false;
            std::string key;
            const bool candidate = TryPatchLocalizeHeaderRaw(header, patchedValue, key);
            if (localizeIndex <= 40 || patchedValue)
            {
                Log("lookup localize entry=" + std::to_string(entry) + " header=" + std::to_string(header) + " candidate="
                    + std::to_string(candidate ? 1 : 0) + " patched=" + std::to_string(patchedValue ? 1 : 0)
                    + (key.empty() ? std::string() : (" key=" + key)));
            }
        }
        else if (assetType == T6_ASSET_STRINGTABLE)
        {
            const auto regions = BuildRegions();
            int tableCandidates = 0;
            int cellMatched = 0;
            int patched = 0;
            TryPatchStringTableHeader(regions, header, tableCandidates, cellMatched, patched);
            if (patched)
            {
                InterlockedExchangeAdd(&g_hookStringTablePatched, patched);
                Log("lookup stringtable header=" + std::to_string(header) + " patched=" + std::to_string(patched));
            }
        }
        else if (assetType == T6_ASSET_FONT)
        {
            if (PatchFontHeader(header, "lookup", callIndex <= 40))
                Log("lookup font header=" + std::to_string(header));
        }
    }

    __declspec(naked) void DBFindXAssetEntryPost()
    {
        __asm
        {
            push eax
            pushfd
            pushad
            mov eax, [esp + 36]
            push eax
            push edi
            call OnDBFindXAssetEntryReturn
            add esp, 8
            popad
            popfd
            call PopOriginalReturn
            mov edx, eax
            pop eax
            test edx, edx
            jz original_return_missing
            jmp edx
original_return_missing:
            ret 4
        }
    }

    __declspec(naked) void DBFindXAssetEntryHook()
    {
        __asm
        {
            pushfd
            pushad
            mov eax, [esp + 36]
            push eax
            call PushOriginalReturn
            add esp, 4
            popad
            popfd
            push ebx
            mov ebx, [esp + 8]
            mov dword ptr [esp + 4], offset DBFindXAssetEntryPost
            jmp dword ptr [g_dbFindContinue]
        }
    }

    bool WriteJump(uintptr_t source, uintptr_t destination)
    {
        DWORD oldProtect = 0;
        if (!VirtualProtect(reinterpret_cast<void*>(source), 5, PAGE_EXECUTE_READWRITE, &oldProtect))
            return false;

        const int32_t relative = static_cast<int32_t>(destination - source - 5);
        auto* bytes = reinterpret_cast<uint8_t*>(source);
        bytes[0] = 0xE9;
        memcpy(bytes + 1, &relative, sizeof(relative));
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(source), 5);

        DWORD ignored = 0;
        VirtualProtect(reinterpret_cast<void*>(source), 5, oldProtect, &ignored);
        return true;
    }

    bool InstallDBFindHook()
    {
        if (g_dbFindHookInstalled)
            return true;

        if (g_returnStackTls == TLS_OUT_OF_INDEXES)
        {
            g_returnStackTls = TlsAlloc();
            if (g_returnStackTls == TLS_OUT_OF_INDEXES)
            {
                Log("db_find hook failed: TlsAlloc");
                return false;
            }
        }

        const auto* profile = ResolveRuntimeProfile();
        if (!profile || !profile->dbFindXAssetEntryVa)
            return false;
        const uintptr_t target = RebaseT6Va(profile->dbFindXAssetEntryVa);
        if (!IsReadableAddress(target, sizeof(DB_FIND_PROLOGUE)) || memcmp(reinterpret_cast<const void*>(target), DB_FIND_PROLOGUE, sizeof(DB_FIND_PROLOGUE)) != 0)
        {
            Log("db_find hook failed: unexpected prologue at " + std::to_string(target));
            return false;
        }

        g_dbFindContinue = target + sizeof(DB_FIND_PROLOGUE);
        if (!WriteJump(target, reinterpret_cast<uintptr_t>(&DBFindXAssetEntryHook)))
        {
            Log("db_find hook failed: WriteJump");
            return false;
        }

        g_dbFindHookInstalled = true;
        Log("db_find hook installed target=" + std::to_string(target) + " continue=" + std::to_string(g_dbFindContinue));
        return true;
    }

    int ApplyXAssetEntries(const std::vector<Region>& regions,
                           int& localizeCandidates,
                           int& localizeMatched,
                           int& stringTableCandidates,
                           int& stringTableMatched)
    {
        int patched = 0;
        int samplesLogged = 0;
        localizeCandidates = 0;
        localizeMatched = 0;
        stringTableCandidates = 0;
        stringTableMatched = 0;

        const auto* profile = ResolveRuntimeProfile();
        if (!profile || !profile->xassetEntriesVa)
            return 0;
        const uintptr_t entries = RebaseT6Va(profile->xassetEntriesVa);
        if (!IsReadableRange(regions, entries, T6_XASSET_ENTRY_SIZE))
        {
            Log("xasset entries not readable");
            return 0;
        }

        uint32_t localizeEntriesSeen = 0;
        uint32_t stringTableEntriesSeen = 0;
        uint32_t nonZeroEntriesSeen = 0;
        int layoutSamplesLogged = 0;
        for (uint32_t i = 0; i < T6_XASSET_ENTRY_COUNT; ++i)
        {
            const uintptr_t entry = entries + static_cast<uintptr_t>(i) * T6_XASSET_ENTRY_SIZE;
            if (!IsReadableRange(regions, entry, T6_XASSET_ENTRY_SIZE))
                break;

            uint32_t type = 0;
            uint32_t header = 0;
            uint32_t dword2 = 0;
            uint32_t dword3 = 0;
            if (!TryReadU32(entry, type) || !TryReadU32(entry + 4, header) || !TryReadU32(entry + 8, dword2) || !TryReadU32(entry + 12, dword3))
                continue;

            if (type || header || dword2 || dword3)
            {
                ++nonZeroEntriesSeen;
                if (g_scanPass <= 2 && layoutSamplesLogged < 10)
                {
                    Log("xasset sample i=" + std::to_string(i) + " d0=" + std::to_string(type) + " d1=" + std::to_string(header)
                        + " d2=" + std::to_string(dword2) + " d3=" + std::to_string(dword3));
                    ++layoutSamplesLogged;
                }
            }

            if (!header)
                continue;

            if (type == T6_ASSET_LOCALIZE)
            {
                ++localizeEntriesSeen;
                TryPatchLocalizeHeader(regions, header, localizeCandidates, localizeMatched, patched, samplesLogged);
            }
            else if (type == T6_ASSET_STRINGTABLE)
            {
                ++stringTableEntriesSeen;
                TryPatchStringTableHeader(regions, header, stringTableCandidates, stringTableMatched, patched);
            }
        }

        if (g_scanPass <= 2)
        {
            Log("xasset entries seen localize=" + std::to_string(localizeEntriesSeen) + " stringtable=" + std::to_string(stringTableEntriesSeen));
            Log("xasset entries nonzero=" + std::to_string(nonZeroEntriesSeen));
        }

        return patched;
    }

    int ApplyKnownPools(const std::vector<Region>& regions,
                        int& localizeCandidates,
                        int& localizeMatched,
                        int& stringTableCandidates,
                        int& stringTableMatched)
    {
        uint32_t localizePool = 0;
        uint32_t localizeCapacity = 0;
        uint32_t stringTablePool = 0;
        uint32_t stringTableCapacity = 0;

        localizeCandidates = 0;
        localizeMatched = 0;
        stringTableCandidates = 0;
        stringTableMatched = 0;

        const bool hasLocalize = ReadPoolInfo(regions, T6_ASSET_LOCALIZE, localizePool, localizeCapacity);
        const bool hasStringTable = ReadPoolInfo(regions, T6_ASSET_STRINGTABLE, stringTablePool, stringTableCapacity);

        if (g_scanPass <= 2)
        {
            Log("pool info localize=" + std::to_string(hasLocalize ? localizePool : 0) + "/" + std::to_string(localizeCapacity)
                + " stringtable=" + std::to_string(hasStringTable ? stringTablePool : 0) + "/" + std::to_string(stringTableCapacity));
        }

        int patched = 0;
        if (hasLocalize)
        {
            patched += ApplyLocalizePool(regions, localizePool, localizeCapacity, localizeCandidates, localizeMatched);
            if (localizeCandidates == 0 && localizeMatched == 0)
                patched += ApplyLocalizePoolLoose(regions, localizePool, localizeCapacity, localizeCandidates, localizeMatched);
            if (localizeCandidates == 0 && localizeMatched == 0)
                patched += ApplyLocalizePointerPool(regions, localizePool, localizeCapacity, localizeCandidates, localizeMatched);
        }
        if (hasStringTable)
        {
            patched += ApplyStringTablePool(regions, stringTablePool, stringTableCapacity, stringTableCandidates, stringTableMatched);
            if (stringTableCandidates == 0 && stringTableMatched == 0)
                patched += ApplyStringTablePointerPool(regions, stringTablePool, stringTableCapacity, stringTableCandidates, stringTableMatched);
        }

        return patched;
    }

    std::string NormalizeAssetName(std::string value)
    {
        std::replace(value.begin(), value.end(), '\\', '/');
        std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return value;
    }

    FontOverride* FindFontOverride(const std::string& name)
    {
        const std::string normalized = NormalizeAssetName(name);
        for (auto& font : g_fontOverrides)
        {
            if (NormalizeAssetName(font.name) == normalized)
                return &font;
        }
        return nullptr;
    }

    FontAtlasOverride* FindFontAtlas(const std::string& key)
    {
        const std::string normalized = NormalizeAssetName(key);
        for (auto& atlas : g_fontAtlases)
        {
            if (NormalizeAssetName(atlas.key) == normalized)
                return &atlas;
        }
        return nullptr;
    }

    bool EnsureFontAtlasView(uintptr_t imageAddress, const std::string& atlasKey)
    {
        FontAtlasOverride* atlas = FindFontAtlas(atlasKey);
        if (!imageAddress || !atlas || atlas->rgba.empty())
            return false;
        if (atlas->view)
        {
            const uint32_t viewAddress = reinterpret_cast<uint32_t>(atlas->view);
            uint32_t currentView = 0;
            if (!TryReadU32(imageAddress, currentView))
                return false;
            if (currentView != viewAddress && !WriteU32(imageAddress, viewAddress))
                return false;
            WriteU16(imageAddress + 20, static_cast<uint16_t>(atlas->width));
            WriteU16(imageAddress + 22, static_cast<uint16_t>(atlas->height));
            return true;
        }

        uint32_t oldViewAddress = 0;
        if (!TryReadU32(imageAddress, oldViewAddress) || !oldViewAddress)
            return false;
        auto* oldView = reinterpret_cast<ID3D11ShaderResourceView*>(oldViewAddress);
        ID3D11Resource* oldResource = nullptr;
        if (!SafeGetShaderResource(oldView, &oldResource))
            return false;
        if (!oldResource)
            return false;
        ID3D11Device* device = nullptr;
        oldResource->GetDevice(&device);
        oldResource->Release();
        if (!device)
            return false;

        D3D11_TEXTURE2D_DESC description = {};
        description.Width = atlas->width;
        description.Height = atlas->height;
        description.MipLevels = 1;
        description.ArraySize = 1;
        description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        description.SampleDesc.Count = 1;
        description.Usage = D3D11_USAGE_IMMUTABLE;
        description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA initialData = {};
        initialData.pSysMem = atlas->rgba.data();
        initialData.SysMemPitch = atlas->width * 4;

        ID3D11Texture2D* texture = nullptr;
        HRESULT result = device->CreateTexture2D(&description, &initialData, &texture);
        if (SUCCEEDED(result) && texture)
        {
            result = device->CreateShaderResourceView(texture, nullptr, &atlas->view);
            texture->Release();
        }
        device->Release();
        if (FAILED(result) || !atlas->view)
        {
            Log("font atlas texture creation failed hr=" + std::to_string(static_cast<uint32_t>(result)));
            return false;
        }

        WriteU16(imageAddress + 20, static_cast<uint16_t>(atlas->width));
        WriteU16(imageAddress + 22, static_cast<uint16_t>(atlas->height));
        Log("font atlas texture created key=" + atlas->key + " " + std::to_string(atlas->width) + "x" + std::to_string(atlas->height));
        const uint32_t viewAddress = reinterpret_cast<uint32_t>(atlas->view);
        uint32_t currentView = 0;
        return (TryReadU32(imageAddress, currentView) && currentView == viewAddress)
            || WriteU32(imageAddress, viewAddress);
    }

    bool PatchFontMaterialAtlas(uintptr_t materialAddress, const std::string& atlasKey)
    {
        if (!materialAddress)
            return false;
        uint32_t textureTable = 0;
        uint32_t image = 0;
        if (!TryReadU32(materialAddress + 96, textureTable) || !textureTable || !TryReadU32(textureTable + 12, image) || !image)
            return false;
        return EnsureFontAtlasView(image, atlasKey);
    }

    bool PatchFontHeader(uintptr_t header, const char* sourceTag, bool logPatch)
    {
        if (!g_fontPayloadLoaded || !header || !IsReadableAddress(header, 36))
            return false;

        uint32_t nameAddress = 0;
        std::string name;
        if (!TryReadU32(header, nameAddress) || !nameAddress || !TryReadCStringRaw(nameAddress, 128, name))
            return false;

        FontOverride* font = FindFontOverride(name);
        if (!font || font->glyphs.empty())
            return false;

        uint32_t oldGlyphCount = 0;
        uint32_t material = 0;
        uint32_t glowMaterial = 0;
        TryReadU32(header + 12, oldGlyphCount);
        TryReadU32(header + 20, material);
        TryReadU32(header + 24, glowMaterial);

        // A font's glyph coordinates belong to its replacement atlas. Do not
        // publish those coordinates before the D3D texture is ready; retry on
        // the next scan instead of briefly rendering corrupt glyphs.
        const bool materialReady = PatchFontMaterialAtlas(material, font->atlasKey);
        const bool glowReady = PatchFontMaterialAtlas(glowMaterial, font->atlasKey);
        if (!materialReady && !glowReady)
            return false;

        bool changed = false;
        changed |= WriteU32(header + 4, static_cast<uint32_t>(font->pixelHeight));
        changed |= WriteU32(header + 8, static_cast<uint32_t>(font->isScalingAllowed));
        changed |= WriteU32(header + 12, static_cast<uint32_t>(font->glyphs.size()));
        changed |= WriteU32(header + 28, reinterpret_cast<uint32_t>(font->glyphs.data()));

        if (changed)
        {
            InterlockedIncrement(&g_hookFontPatched);
            if (logPatch)
            {
                Log(std::string("font patched source=") + sourceTag + " name=" + name + " oldGlyphs="
                    + std::to_string(oldGlyphCount) + " newGlyphs=" + std::to_string(font->glyphs.size()));
            }
        }
        return changed;
    }

    int ApplyFontEntryTable(const std::vector<Region>& regions)
    {
        if (!g_fontPayloadLoaded)
            return 0;
        const auto* profile = ResolveRuntimeProfile();
        if (!profile || !profile->xassetEntriesVa)
            return 0;
        const uintptr_t entries = RebaseT6Va(profile->xassetEntriesVa);
        if (!IsReadableRange(regions, entries, T6_XASSET_ENTRY_SIZE))
            return 0;

        int patched = 0;
        for (uint32_t i = 0; i < T6_XASSET_ENTRY_COUNT; ++i)
        {
            const uintptr_t entry = entries + static_cast<uintptr_t>(i) * T6_XASSET_ENTRY_SIZE;
            uint32_t type = 0;
            uint32_t header = 0;
            if (!TryReadU32(entry, type) || type != T6_ASSET_FONT || !TryReadU32(entry + 4, header) || !header)
                continue;
            if (PatchFontHeader(header, "entry", g_scanPass <= 2))
                ++patched;
        }
        return patched;
    }

    int ApplyFontPool(const std::vector<Region>& regions)
    {
        if (!g_fontPayloadLoaded)
            return 0;

        uint32_t fontPool = 0;
        uint32_t fontCapacity = 0;
        if (!ReadPoolInfo(regions, T6_ASSET_FONT, fontPool, fontCapacity))
            return 0;

        int patched = 0;
        const uint32_t maxCapacity = (std::min)(fontCapacity, 4096u);
        for (uint32_t i = 0; i < maxCapacity; ++i)
        {
            const uintptr_t header = static_cast<uintptr_t>(fontPool) + static_cast<uintptr_t>(i) * 36u;
            if (IsReadableRange(regions, header, 36) && PatchFontHeader(header, "pool-direct", g_scanPass <= 2))
                ++patched;
        }

        if (g_scanPass <= 2)
            Log("font pool info=" + std::to_string(fontPool) + "/" + std::to_string(fontCapacity) + " patched=" + std::to_string(patched));
        return patched;
    }

    int ApplyFontOverrides(const std::vector<Region>& regions)
    {
        return ApplyFontEntryTable(regions);
    }

    int ApplyAll()
    {
        if (!g_payloadLoaded)
            return 0;

        const auto regions = BuildRegions();
        int entryLocalizeCandidates = 0;
        int entryLocalizeMatched = 0;
        int entryStringTableCandidates = 0;
        int entryStringTableMatched = 0;
        int poolLocalizeCandidates = 0;
        int poolLocalizeMatched = 0;
        int poolStringTableCandidates = 0;
        int poolStringTableMatched = 0;

        const int entryPatched = g_textPayloadLoaded
            ? ApplyXAssetEntries(regions, entryLocalizeCandidates, entryLocalizeMatched, entryStringTableCandidates, entryStringTableMatched)
            : 0;
        const int poolPatched = g_textPayloadLoaded
            ? ApplyKnownPools(regions, poolLocalizeCandidates, poolLocalizeMatched, poolStringTableCandidates, poolStringTableMatched)
            : 0;
        const int fontPatched = ApplyFontOverrides(regions);
        const int totalPatched = entryPatched + poolPatched + fontPatched;
        ++g_scanPass;
        if (totalPatched && (g_scanPass <= 10 || g_scanPass % 60 == 0))
        {
            Log("patched total=" + std::to_string(totalPatched) + " entries=" + std::to_string(entryPatched) + " pools="
                + std::to_string(poolPatched) + " fonts=" + std::to_string(fontPatched));
        }
        else if (g_scanPass <= 5 || g_scanPass % 10 == 0)
        {
            Log("scan pass=" + std::to_string(g_scanPass)
                + " entryLocalizeCandidates=" + std::to_string(entryLocalizeCandidates)
                + " entryLocalizeMatched=" + std::to_string(entryLocalizeMatched)
                + " entryStringTableCandidates=" + std::to_string(entryStringTableCandidates)
                + " entryStringTableMatched=" + std::to_string(entryStringTableMatched)
                + " poolLocalizeCandidates=" + std::to_string(poolLocalizeCandidates)
                + " poolLocalizeMatched=" + std::to_string(poolLocalizeMatched)
                + " poolStringTableCandidates=" + std::to_string(poolStringTableCandidates)
                + " poolStringTableMatched=" + std::to_string(poolStringTableMatched));
        }
        return totalPatched;
    }

    DWORD WINAPI WorkerThread(LPVOID)
    {
        if (!IsT6SpProcess())
        {
            Log("not t6sp.exe, worker stopped");
            return 0;
        }

        if (!LoadPayload())
            return 0;

        Log("db_find inline hook disabled; using safe scans");

        Log("worker scan loop active");
        const DWORD startedAt = GetTickCount();
        for (;;)
        {
            // The legal/start screens can appear before the old six-second
            // startup delay expired. Scan immediately, then poll the early
            // asset loading period closely without an unsafe inline hook.
            ApplyAll();
            Sleep(GetTickCount() - startedAt < 15000 ? 150 : 500);
        }
    }
}

extern "C" __declspec(dllexport) int T6TR_ApplyNow()
{
    if (!g_payloadLoaded && !LoadPayload())
        return 0;
    return ApplyAll();
}

extern "C" __declspec(dllexport) DWORD WINAPI XInputGetState(DWORD userIndex, void* state)
{
    using Fn = DWORD(WINAPI*)(DWORD, void*);
    auto fn = reinterpret_cast<Fn>(LoadRealXInputProc("XInputGetState"));
    return fn ? fn(userIndex, state) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" __declspec(dllexport) DWORD WINAPI XInputSetState(DWORD userIndex, void* vibration)
{
    using Fn = DWORD(WINAPI*)(DWORD, void*);
    auto fn = reinterpret_cast<Fn>(LoadRealXInputProc("XInputSetState"));
    return fn ? fn(userIndex, vibration) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" __declspec(dllexport) DWORD WINAPI XInputGetCapabilities(DWORD userIndex, DWORD flags, void* capabilities)
{
    using Fn = DWORD(WINAPI*)(DWORD, DWORD, void*);
    auto fn = reinterpret_cast<Fn>(LoadRealXInputProc("XInputGetCapabilities"));
    return fn ? fn(userIndex, flags, capabilities) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" __declspec(dllexport) void WINAPI XInputEnable(BOOL enable)
{
    using Fn = void(WINAPI*)(BOOL);
    auto fn = reinterpret_cast<Fn>(LoadRealXInputProc("XInputEnable"));
    if (fn)
        fn(enable);
}

extern "C" __declspec(dllexport) DWORD WINAPI XInputGetDSoundAudioDeviceGuids(DWORD userIndex, GUID* renderGuid, GUID* captureGuid)
{
    using Fn = DWORD(WINAPI*)(DWORD, GUID*, GUID*);
    auto fn = reinterpret_cast<Fn>(LoadRealXInputProc("XInputGetDSoundAudioDeviceGuids"));
    return fn ? fn(userIndex, renderGuid, captureGuid) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" __declspec(dllexport) DWORD WINAPI XInputGetBatteryInformation(DWORD userIndex, BYTE devType, void* batteryInformation)
{
    using Fn = DWORD(WINAPI*)(DWORD, BYTE, void*);
    auto fn = reinterpret_cast<Fn>(LoadRealXInputProc("XInputGetBatteryInformation"));
    return fn ? fn(userIndex, devType, batteryInformation) : ERROR_DEVICE_NOT_CONNECTED;
}

extern "C" __declspec(dllexport) DWORD WINAPI XInputGetKeystroke(DWORD userIndex, DWORD reserved, void* keystroke)
{
    using Fn = DWORD(WINAPI*)(DWORD, DWORD, void*);
    auto fn = reinterpret_cast<Fn>(LoadRealXInputProc("XInputGetKeystroke"));
    return fn ? fn(userIndex, reserved, keystroke) : ERROR_EMPTY;
}

extern "C" __declspec(dllexport) DWORD WINAPI XInputOrd2(DWORD a, void* b)
{
    using Fn = DWORD(WINAPI*)(DWORD, void*);
    auto fn = reinterpret_cast<Fn>(LoadRealXInputOrdinal(2));
    return fn ? fn(a, b) : XInputGetState(a, b);
}

extern "C" __declspec(dllexport) DWORD WINAPI XInputOrd3(DWORD a, void* b)
{
    using Fn = DWORD(WINAPI*)(DWORD, void*);
    auto fn = reinterpret_cast<Fn>(LoadRealXInputOrdinal(3));
    return fn ? fn(a, b) : XInputSetState(a, b);
}

extern "C" __declspec(dllexport) DWORD WINAPI XInputOrd4(DWORD a, DWORD b, void* c)
{
    using Fn = DWORD(WINAPI*)(DWORD, DWORD, void*);
    auto fn = reinterpret_cast<Fn>(LoadRealXInputOrdinal(4));
    return fn ? fn(a, b, c) : XInputGetCapabilities(a, b, c);
}

#ifndef T6TR_TEST_HARNESS
BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_module = instance;
        DisableThreadLibraryCalls(instance);
        const HANDLE thread = CreateThread(nullptr, 0, WorkerThread, nullptr, 0, nullptr);
        if (thread)
            CloseHandle(thread);
    }
    return TRUE;
}
#endif
