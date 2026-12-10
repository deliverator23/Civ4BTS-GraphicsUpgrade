#include "asset_overrides.h"
#include "common.h"

namespace
{
int CountFiles(const std::wstring& dir)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    int files = 0;
    do
    {
        const std::wstring name = fd.cFileName;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            ++files;
        else if (name != L"." && name != L"..")
            files += CountFiles(dir + L"\\" + name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return files;
}
}  // namespace

void ApplyAssetOverrides()
{
    if (!g_config.assetOverrides)
    {
        Log::Write("asset overrides: off ([general] AssetOverrides=0)");
        return;
    }
    if (!EffectsAllowed())  // [general] Games
        return;
    const std::wstring folder = ProxyDir() + L"\\GraphicsUpgrade\\Assets";
    const int files = CountFiles(folder);
    if (!files)
    {
        Log::Write("asset overrides: no files in %ls", folder.c_str());
        return;
    }
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring name = exe;
    name = name.substr(name.find_last_of(L"\\/") + 1);
    if (_wcsicmp(name.c_str(), L"Civ4BeyondSword.exe") != 0)
    {
        Log::Write("asset overrides: not applied: %ls isn't Civ4BeyondSword.exe", name.c_str());
        return;
    }
    uint8_t* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    const unsigned long stamp = static_cast<unsigned long>(nt->FileHeader.TimeDateStamp);
    const IMAGE_SECTION_HEADER* text = IMAGE_FIRST_SECTION(nt);  // .text, the code
    AssetOverrides::Sites s;
    const std::string why = AssetOverrides::Locate(base, text->VirtualAddress,
                                                   text->VirtualAddress + text->Misc.VirtualSize, s);
    if (!why.empty())
    {
        Log::Write("asset overrides: not applied: %s (exe timestamp 0x%08lx)", why.c_str(), stamp);
        return;
    }
    // The game sets its catalogues up before its window, so before Direct3D. How a catalogue names its files is set
    // then too, so ours can't be made earlier.
    if (!*reinterpret_cast<void**>(s.list))
    {
        Log::Write("asset overrides: not applied: the game hasn't set up its file catalogues yet");
        return;
    }
    // As the game does it for its own folders: a path from the folder it runs in ("Assets\"), which is ours too.
    using Allocate = void*(__cdecl*)(size_t);
    using Construct = void*(__stdcall*)(void*, const char*, const char*, int, int, int);
    static const char kFolder[] = "GraphicsUpgrade\\Assets\\";
    if (GetFileAttributesA(kFolder) == INVALID_FILE_ATTRIBUTES)
    {
        Log::Write("asset overrides: not applied: the game isn't running in %ls", ProxyDir().c_str());
        return;
    }
    void* memory = reinterpret_cast<Allocate>(base + s.allocate)(AssetOverrides::kCatalogueSize);
    void* catalogue =
        memory ? reinterpret_cast<Construct>(base + s.construct)(memory, kFolder, kFolder, 0, 0, 0) : nullptr;
    void* code = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);  // for the game's lifetime
    if (!catalogue || !code)
    {
        Log::Write("asset overrides: not applied: out of memory");
        return;
    }
    auto va = [](const void* p) { return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p)); };
    const std::vector<uint8_t> first =
        AssetOverrides::FirstLook(va(code), va(base + s.lookup), va(base + s.find), va(catalogue));
    memcpy(code, first.data(), first.size());
    DWORD old = 0;
    const std::vector<uint8_t> jump = AssetOverrides::Jump(va(base + s.lookup), va(code));
    if (!VirtualProtect(code, 4096, PAGE_EXECUTE_READ, &old) ||
        !VirtualProtect(base + s.lookup, jump.size(), PAGE_EXECUTE_READWRITE, &old))
    {
        Log::Write("asset overrides: not applied: the game's code can't be written (error %lu)", GetLastError());
        return;
    }
    FlushInstructionCache(GetCurrentProcess(), code, first.size());
    memcpy(base + s.lookup, jump.data(), jump.size());
    VirtualProtect(base + s.lookup, jump.size(), old, &old);
    FlushInstructionCache(GetCurrentProcess(), base + s.lookup, jump.size());
    Log::Write("asset overrides: %d files in %ls used before the game's, mods' and CustomAssets' (file lookup at +0x%x, "
               "exe timestamp 0x%08lx)", files, folder.c_str(), s.lookup, stamp);
}
