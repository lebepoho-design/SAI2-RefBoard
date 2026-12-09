#include "sai.h"
#include <stddef.h>
#include <string.h>
#include <algorithm>
#include <vector>

namespace sai {

uintptr_t base;
const Host* host;

bool safe_read(uintptr_t addr, void* out, size_t n) {
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(addr), out, n, &got) && got == n;
}

void* inline_hook(uintptr_t rva, const unsigned char* prologue, size_t len, void* hook) {
    return inline_hook_at(reinterpret_cast<void*>(base + rva), prologue, len, hook);
}

void* inline_hook_at(void* at, const unsigned char* prologue, size_t len, void* hook) {
    auto* target = static_cast<unsigned char*>(at);
    if (!target || len < 14 || memcmp(target, prologue, len)) return nullptr;
    // Trampoline: the relocated prologue, then jmp [rip+0] back to the rest of the original.
    auto* tramp = static_cast<unsigned char*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return nullptr;
    const unsigned char jmp[6] = {0xff, 0x25, 0, 0, 0, 0};
    memcpy(tramp, prologue, len);
    memcpy(tramp + len, jmp, 6);
    const uint64_t back = uint64_t(uintptr_t(target + len));
    memcpy(tramp + len + 6, &back, 8);

    DWORD old;
    if (!VirtualProtect(target, len, PAGE_EXECUTE_READWRITE, &old)) {
        VirtualFree(tramp, 0, MEM_RELEASE);
        return nullptr;
    }
    const uint64_t to = uint64_t(uintptr_t(hook));
    memcpy(target, jmp, 6);
    memcpy(target + 6, &to, 8);
    memset(target + 14, 0x90, len - 14);  // never executed; keeps the leftover bytes decodable
    VirtualProtect(target, len, old, &old);
    FlushInstructionCache(GetCurrentProcess(), target, len);
    return tramp;
}

static const Host HOSTS[] = {
    {"2026.10.11", 0x11b4d4a5990e89d1ull, 0x1fde80, 0x1f0180, 0xb8a0, 0xe000, 0x11b760, 0x195000, 0x47a818, 0x498ef0, 0x47a180, 0x42e000, 0, 0, 0, 0x1fef00, 0x1f9800, 0xe40a0, 0x480af8, 0x480afc},
    {"2026.10.11", 0x477cc306dfd12c79ull, 0x1fde80, 0x1f0180, 0xb8a0, 0xe000, 0x11b760, 0x195000, 0x47a818, 0x498ef0, 0x47a180, 0x42e000, 0, 0, 0, 0x1fef00, 0x1f9800, 0xe40a0, 0x480af8, 0x480afc},
    {"2026.09.25", 0xa0e6c8f094b4711aull, 0x1fca40, 0x1eef10, 0xb550, 0xdbe0, 0x11b580, 0x194870, 0x4786e8, 0x496d70, 0x478080, 0x42c000, 0x200ca, 0x201e6, -1, 0x1fdac0, 0x1f83d0, 0xe3f60, 0x47e978, 0x47e97c},
    {"2026.10.19", 0xcd14c8c56837c042ull, 0x1fdb70, 0x1efe50, 0xb890, 0xe020, 0x11b850, 0x195170, 0x47a818, 0x498ef0, 0x47a180, 0x42e000, 0, 0, 0, 0x1febf0, 0x1f9500, 0xe4130, 0x480af8, 0x480afc},
    {"2026.10.19", 0xf8c9aaab4c6ecae7ull, 0x1fdb70, 0x1efe50, 0xb890, 0xe020, 0x11b850, 0x195170, 0x47a818, 0x498ef0, 0x47a180, 0x42e000, 0, 0, 0, 0x1febf0, 0x1f9500, 0xe4130, 0x480af8, 0x480afc},
    {"2026.07.29", 0xafef3da362015e01ull, 0x1f9e10, 0x1ecf30, 0xb4c0, 0xd8a0, 0x119250, 0x1923a0, 0x4717d0, 0x48fe30, 0x471180, 0, 0, 0, 0, 0x1fad60, 0x1f5190, 0xe1d90, 0x477a28, 0x477a2c},
};

const Host* host_for_text(uint64_t text_fnv) {
    for (const Host& h : HOSTS)
        if (h.text_fnv == text_fnv) return &h;
    return nullptr;
}

bool text_hash(const wchar_t* path, uint64_t* out) {
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size;
    const bool sized = GetFileSizeEx(f, &size);
    HANDLE map = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
    CloseHandle(f);
    if (!map || !sized) { if (map) CloseHandle(map); return false; }
    auto* file = static_cast<const unsigned char*>(MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0));
    CloseHandle(map);
    if (!file) return false;
    bool ok = false;
    const uint64_t bytes = uint64_t(size.QuadPart);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(file);
    if (bytes >= sizeof *dos && dos->e_magic == IMAGE_DOS_SIGNATURE && dos->e_lfanew > 0 && uint64_t(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) <= bytes) {
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(file + dos->e_lfanew);
        // The section table's place comes from the file, so it is checked before it is looked at.
        const uint64_t table = uint64_t(dos->e_lfanew) + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt->FileHeader.SizeOfOptionalHeader;
        if (nt->Signature == IMAGE_NT_SIGNATURE && nt->FileHeader.Machine == IMAGE_FILE_MACHINE_AMD64 && nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC &&
            nt->FileHeader.NumberOfSections >= 1 && table + uint64_t(nt->FileHeader.NumberOfSections) * sizeof(IMAGE_SECTION_HEADER) <= bytes) {
            const auto* sec = reinterpret_cast<const IMAGE_SECTION_HEADER*>(file + table);
            // The program's code is the first section at the usual place, not any section of that name.
            if (!memcmp(sec->Name, ".text\0\0\0", 8) && sec->VirtualAddress == 0x1000 && nt->OptionalHeader.AddressOfEntryPoint >= sec->VirtualAddress &&
                nt->OptionalHeader.AddressOfEntryPoint < sec->VirtualAddress + sec->SizeOfRawData && uint64_t(sec->PointerToRawData) + sec->SizeOfRawData <= bytes) {
                uint64_t h = 0xcbf29ce484222325ull;
                for (DWORD j = 0; j < sec->SizeOfRawData; ++j) h = (h ^ file[sec->PointerToRawData + j]) * 0x100000001b3ull;
                *out = h;
                ok = true;
            }
        }
    }
    UnmapViewOfFile(file);
    return ok;
}

bool build_supported() {
    wchar_t path[MAX_PATH * 2];
    uint64_t hash;
    if (!GetModuleFileNameW(nullptr, path, MAX_PATH * 2) || !text_hash(path, &hash)) return false;
    host = host_for_text(hash);
    return host != nullptr;
}

bool View::operator==(const View& o) const { return !memcmp(this, &o, sizeof *this); }

bool read_view(uintptr_t obj, HWND hwnd, View* out) {
    uint64_t h = 0;
    if (!obj || !safe_read(obj + 0x48, &h, 8) || h != uint64_t(uintptr_t(hwnd))) return false;
    View v{};
    if (!safe_read(obj + 0x3e8, v.m, sizeof v.m) || !safe_read(obj + 0x388, v.center, sizeof v.center) ||
        !safe_read(obj + 0xa8, v.half, sizeof v.half) || !safe_read(obj + 0x350, &v.doc_w, 8))
        return false;
    if (v.m[0] * v.m[3] - v.m[1] * v.m[2] == 0) return false;
    *out = v;
    return true;
}

uintptr_t find_view(HWND hwnd) {
    // Through copies: SAI's other threads can free any of this memory while we look at it.
    constexpr size_t CHUNK = 1 << 20, OBJECT = 0x448;
    static thread_local std::vector<unsigned char> copy(CHUNK + OBJECT);
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = 0x10000; VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof mbi); a = uintptr_t(mbi.BaseAddress) + mbi.RegionSize) {
        if (mbi.State != MEM_COMMIT || mbi.Type != MEM_PRIVATE || mbi.Protect != PAGE_READWRITE) continue;
        const uintptr_t base_addr = uintptr_t(mbi.BaseAddress);
        for (size_t at = 0; at + OBJECT <= mbi.RegionSize; at += CHUNK) {
            const size_t n = std::min(CHUNK + OBJECT, mbi.RegionSize - at);
            if (!safe_read(base_addr + at, copy.data(), n)) continue;
            unsigned char* p = copy.data();
            for (size_t o = 0x48; o - 0x48 + OBJECT <= n && o - 0x48 < CHUNK; o += 8) {
                if (*reinterpret_cast<uint64_t*>(p + o) != uint64_t(uintptr_t(hwnd))) continue;
                unsigned char* v = p + o - 0x48;
                const int w = *reinterpret_cast<int*>(v + 0x350), h = *reinterpret_cast<int*>(v + 0x354);
                const double z = *reinterpret_cast<double*>(v + 0x3a8);
                if (w > 0 && h > 0 && w < 100000 && h < 100000 && z > 0.001 && z < 1000) return base_addr + at + o - 0x48;
            }
        }
    }
    return 0;
}

uintptr_t view_doc(uintptr_t view_obj) {
    uintptr_t doc = 0;
    return view_obj && safe_read(view_obj + 0x5d8, &doc, 8) ? doc : 0;
}

std::wstring doc_path(uintptr_t doc) {
    wchar_t buf[1024] = {};
    if (!doc || !safe_read(doc + 0xb00, buf, sizeof buf - sizeof(wchar_t))) return {};
    return buf;
}

bool doc_size(uintptr_t doc, int* w, int* h) {
    int s[2];
    if (!doc || !safe_read(doc + 0xd94, s, sizeof s) || s[0] <= 0 || s[1] <= 0) return false;
    *w = s[0];
    *h = s[1];
    return true;
}

int current_tool() {
    uintptr_t tool = 0;
    int type = 0;
    if (!safe_read(base + host->current_tool, &tool, 8) || !safe_read(tool + 0x1c, &type, 4)) return 0;
    return type;
}

int edit_mode() {
    int mode = 0;
    return host->edit_mode && safe_read(base + host->edit_mode, &mode, 4) ? mode : 0;
}

void set_fg(uint32_t argb) { reinterpret_cast<void (*)(uint32_t)>(base + host->set_fg_rgb)(argb); }

}  // namespace sai
