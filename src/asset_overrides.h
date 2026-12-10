// The GraphicsUpgrade\Assets folder, laid out like the game's Assets: a file there is used in place of the game's, a
// mod's or CustomAssets' file of the same path, loose or packed, whatever kind it is (textures, models).
//
// BtS finds every file through one function, the lookup: it has a list of file catalogues (one for each Assets folder,
// with the FPK archives in it) and looks a path up in each, the last one added first (a mod's, then BtS's...). We have
// the game make one more catalogue, for our folder, which isn't put in that list (loading a mod empties and refills
// it), and the lookup's first instructions jump to a few of our own that look in it first.
//
// Steam's and GOG's builds have the two functions at different addresses, so they're found by their code: every byte
// but the addresses in it, in exactly one place each. Anything else is left alone. Pure logic (no Windows calls), so
// the test harness can run it on an exe file and run the code it writes.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace AssetOverrides
{
// Any byte: -1.
#define GU_ANY4 -1, -1, -1, -1

// The lookup (GOG's 0x687050): EDI the path, EAX where to put the archive it's in (or null); returns its entry or null.
const int kLookup[] = {
    0x53, 0x8b, 0xd8, 0x33, 0xc0,              // push ebx; mov ebx,eax; xor eax,eax       <- kLookupJump bytes
    0x85, 0xff, 0x56, 0x74, 0x70,              // test edi,edi; push esi; je none
    0x38, 0x07, 0x74, 0x6c,                    // cmp [edi],al; je none
    0x8b, 0x15, GU_ANY4, 0x85, 0xd2, 0x74, 0x4d,  // mov edx,[the list]; test edx,edx; je base
    0x8b, 0x72, 0x04, 0x85, 0xf6, 0x75, 0x04, 0x33, 0xc9, 0xeb, 0x08, 0x8b, 0x4a, 0x08, 0x2b, 0xce, 0xc1, 0xf9, 0x02,
    0x8d, 0x71, 0xff, 0x8b, 0xff,
    0x85, 0xf6, 0x7c, 0x31, 0x8b, 0x4a, 0x04, 0x85, 0xc9, 0x74, 0x25, 0x8b, 0x42, 0x08, 0x2b, 0xc1, 0xc1, 0xf8, 0x02,
    0x3b, 0xc6, 0x76, 0x19,
    0x8b, 0x0c, 0xb1, 0x8b, 0xc7, 0xe8, GU_ANY4,  // mov ecx,[ecx+esi*4]; mov eax,edi; call find
    0x83, 0xee, 0x01, 0x85, 0xc0, 0x75, 0x2c, 0x8b, 0x15, GU_ANY4, 0xeb, 0xd0, 0xe9, GU_ANY4,
    0x8b, 0x0d, GU_ANY4, 0x85, 0xc9, 0x74, 0x0b, 0x8b, 0xc7, 0xe8, GU_ANY4,  // the first catalogue; call find
    0x85, 0xc0, 0x75, 0x0a, 0x85, 0xdb, 0x74, 0x06, 0xc7, 0x03, 0x00, 0x00, 0x00, 0x00, 0x5e, 0x5b, 0xc3};
const size_t kLookupList = 0x10, kLookupList2 = 0x5a, kLookupFind = 0x4c, kLookupFind2 = 0x71;
const size_t kLookupJump = 5;

// Adding a catalogue to the list (GOG's 0x687810): cdecl (folder, folder).
const int kAdd[] = {
    0x51, 0x56, 0x57, 0x33, 0xff, 0x39, 0x3d, GU_ANY4, 0x75, 0x33,  // cmp [the list],0
    0x6a, 0x14, 0xe8, GU_ANY4, 0x8b, 0xf0, 0x83, 0xc4, 0x04, 0x3b, 0xf7, 0x74, 0x1d, 0x33, 0xd2, 0x8b, 0xce,
    0x89, 0x7e, 0x04, 0x89, 0x7e, 0x08, 0x89, 0x7e, 0x0c, 0xe8, GU_ANY4, 0x89, 0x7e, 0x10, 0x89, 0x35, GU_ANY4,
    0xeb, 0x06, 0x89, 0x3d, GU_ANY4,
    0x6a, 0x74, 0xe8, GU_ANY4, 0x83, 0xc4, 0x04, 0x3b, 0xc7, 0x74, 0x17,  // new(0x74)
    0x8b, 0x4c, 0x24, 0x14, 0x8b, 0x54, 0x24, 0x10, 0x57, 0x57, 0x57, 0x51, 0x52, 0x50, 0xe8, GU_ANY4,  // constructor
    0x8b, 0xf0, 0xeb, 0x02, 0x33, 0xf6, 0x8d, 0x44, 0x24, 0x08, 0x50, 0xa1, GU_ANY4, 0x89, 0x74, 0x24, 0x0c,
    0xe8, GU_ANY4, 0x5f, 0x8b, 0xc6, 0x5e, 0x59, 0xc3};
const size_t kAddList = 0x07, kAddNew = 0x42, kAddConstruct = 0x5c;
const uint32_t kCatalogueSize = 0x74;
#undef GU_ANY4

// Where things are, as RVAs (list: a VA, as the code has it).
struct Sites
{
    uint32_t lookup = 0;     // the lookup
    uint32_t find = 0;       // a path in one catalogue: ECX the catalogue, EAX the path, EBX as the lookup's EAX
    uint32_t allocate = 0;   // operator new: cdecl (size)
    uint32_t construct = 0;  // a catalogue's constructor: stdcall (memory, folder, folder, 0, 0, 0), returns the memory
    uint32_t list = 0;       // the pointer to the list of catalogues (null until the game has set them up)
};

template <size_t N>
bool Matches(const uint8_t* at, const int (&code)[N])
{
    for (size_t i = 0; i < N; ++i)
        if (code[i] >= 0 && at[i] != code[i])
            return false;
    return true;
}

// The one place code is in the image (RVA). count: how many there are.
template <size_t N>
uint32_t FindCode(const uint8_t* image, size_t begin, size_t end, const int (&code)[N], int& count)
{
    uint32_t found = 0;
    count = 0;
    for (size_t i = begin; i + N <= end; ++i)
        if (image[i] == code[0] && Matches(image + i, code))
        {
            found = static_cast<uint32_t>(i);
            ++count;
        }
    return found;
}

inline uint32_t Read32(const uint8_t* at)
{
    uint32_t v;
    memcpy(&v, at, 4);
    return v;
}

// The target (RVA) of the CALL at rva.
inline uint32_t CallTarget(const uint8_t* image, uint32_t rva)
{
    return rva + 5 + Read32(image + rva + 1);
}

// Finds the sites in the exe's code (image: laid out as loaded; its code from begin to end, as RVAs). Returns why not,
// or "".
inline std::string Locate(const uint8_t* image, size_t begin, size_t end, Sites& s)
{
    int lookups = 0, adds = 0;
    const uint32_t lookup = FindCode(image, begin, end, kLookup, lookups);
    const uint32_t add = FindCode(image, begin, end, kAdd, adds);
    if (lookups != 1 || adds != 1)
        return "the game's file lookup isn't the code it knows (found " + std::to_string(lookups) + " and " +
               std::to_string(adds) + " of 1 and 1)";
    s.lookup = lookup;
    s.find = CallTarget(image, lookup + static_cast<uint32_t>(kLookupFind));
    s.allocate = CallTarget(image, add + static_cast<uint32_t>(kAddNew));
    s.construct = CallTarget(image, add + static_cast<uint32_t>(kAddConstruct));
    s.list = Read32(image + lookup + kLookupList);
    if (s.find != CallTarget(image, lookup + static_cast<uint32_t>(kLookupFind2)) ||
        s.list != Read32(image + lookup + kLookupList2) || s.list != Read32(image + add + kAddList))
        return "the game's file lookup doesn't agree with itself";
    for (uint32_t target : {s.find, s.allocate, s.construct})
        if (target < begin || target >= end)
            return "the game's file lookup calls outside its code";
    return "";
}

// Our instructions, to run at address at (all VAs): look in catalogue first, then go on with the lookup.
inline std::vector<uint8_t> FirstLook(uint32_t at, uint32_t lookup, uint32_t find, uint32_t catalogue)
{
    std::vector<uint8_t> c = {
        0x53,                    //  0 push ebx
        0x8b, 0xd8,              //  1 mov  ebx,eax
        0x85, 0xff,              //  3 test edi,edi
        0x74, 0x17,              //  5 je   on
        0x80, 0x3f, 0x00,        //  7 cmp  byte ptr [edi],0
        0x74, 0x12,              // 10 je   on
        0xb9, 0, 0, 0, 0,        // 12 mov  ecx,catalogue
        0x8b, 0xc7,              // 17 mov  eax,edi
        0xe8, 0, 0, 0, 0,        // 19 call find
        0x85, 0xc0,              // 24 test eax,eax
        0x74, 0x02,              // 26 je   on
        0x5b,                    // 28 pop  ebx
        0xc3,                    // 29 ret
        0x33, 0xc0,              // 30 on: xor eax,eax
        0xe9, 0, 0, 0, 0,        // 32 jmp  the rest of the lookup
    };
    auto put = [&](size_t where, uint32_t v) { memcpy(&c[where], &v, 4); };
    put(13, catalogue);
    put(20, find - (at + 24));
    put(33, lookup + static_cast<uint32_t>(kLookupJump) - (at + 37));
    return c;
}

// The jump written over the lookup's first instructions (which FirstLook does in its place).
inline std::vector<uint8_t> Jump(uint32_t from, uint32_t to)
{
    std::vector<uint8_t> j = {0xe9, 0, 0, 0, 0};
    const uint32_t rel = to - (from + 5);
    memcpy(&j[1], &rel, 4);
    return j;
}
}  // namespace AssetOverrides
