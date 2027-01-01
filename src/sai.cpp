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

namespace {

uint16_t read_u16(const unsigned char* p) {
    uint16_t v = 0;
    memcpy(&v, p, sizeof v);
    return v;
}

uint32_t read_u32(const unsigned char* p) {
    uint32_t v = 0;
    memcpy(&v, p, sizeof v);
    return v;
}

int32_t read_i32(const unsigned char* p) {
    int32_t v = 0;
    memcpy(&v, p, sizeof v);
    return v;
}

struct MappedFile {
    const unsigned char* data = nullptr;
    size_t size = 0;

    explicit MappedFile(const wchar_t* path) {
        if (!path || !path[0]) return;
        HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) return;
        LARGE_INTEGER sz{};
        const bool sized = GetFileSizeEx(f, &sz) && sz.QuadPart > 0;
        HANDLE map = sized ? CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr) : nullptr;
        CloseHandle(f);
        if (!map) return;
        data = static_cast<const unsigned char*>(MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0));
        CloseHandle(map);
        if (data) size = size_t(sz.QuadPart);
    }

    ~MappedFile() {
        if (data) UnmapViewOfFile(data);
    }

    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;
};

struct CanonicalSpec {
    const Host* host;
    uintptr_t current_tool_off;
    uintptr_t edit_mode_site;
};

// The 4 canonical supported 64-bit SAI2 layouts (matching HOSTS[] RVAs).
static const CanonicalSpec CANONICAL_SPECS[] = {
    {&HOSTS[5], 0x69, 0x1fa530},  // 2026.07.29
    {&HOSTS[2], 0x6e, 0x1fd280},  // 2026.09.25
    {&HOSTS[0], 0x6e, 0x1fe6c0},  // 2026.10.11
    {&HOSTS[3], 0x6e, 0x1fe3b0},  // 2026.10.19
};

static constexpr unsigned char SIG_SAMPLE[47] = {
    0x40, 0x53, 0x48, 0x83, 0xec, 0x30, 0x4c, 0x8b, 0x51, 0x60, 0x48, 0x8b, 0x51, 0x68,
    0xb8, 0x00, 0x01, 0x00, 0x00, 0x48, 0x8b, 0xd9, 0x66, 0x85, 0x41, 0x72, 0x74, 0x09,
    0x48, 0x8b, 0x89, 0xc0, 0x00, 0x00, 0x00, 0xeb, 0x07, 0x48, 0x8b, 0x89, 0xc8, 0x00,
    0x00, 0x00, 0x48, 0x85, 0xc9,
};
static constexpr unsigned char SIG_APPLY_PICK[32] = {
    0x48, 0x83, 0xec, 0x28, 0x48, 0x8b, 0x51, 0x68, 0x4c, 0x8b, 0xc1, 0x48, 0x8b, 0x4a, 0x08, 0x48,
    0x8b, 0xc1, 0x48, 0x89, 0x4c, 0x24, 0x30, 0x48, 0xc1, 0xe8, 0x30, 0x3d, 0x00, 0x40, 0x00, 0x00,
};
static constexpr unsigned char SIG_POST[24] = {
    0x41, 0xb8, 0x20, 0x00, 0x00, 0x00, 0xe9, 0xf5, 0xfe, 0xff, 0xff, 0xcc,
    0xcc, 0xcc, 0xcc, 0xcc, 0x45, 0x33, 0xc0, 0xe9, 0xe8, 0xfe, 0xff, 0xff,
};
static constexpr unsigned char SIG_RUN_OP_HEAD[20] = {
    0x48, 0x83, 0xec, 0x38, 0x4c, 0x8b, 0xc9, 0xc7, 0x44, 0x24,
    0x28, 0x00, 0x00, 0x00, 0x00, 0x48, 0x89, 0x54, 0x24, 0x20,
};
static constexpr unsigned char SIG_RUN_OP_TAIL[5] = {0x48, 0x83, 0xc4, 0x38, 0xc3};
static constexpr unsigned char SIG_WORKER_PROLOG[24] = {
    0x48, 0x89, 0x5c, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48, 0x89,
    0x7c, 0x24, 0x20, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
};
static constexpr unsigned char SIG_MODAL_PROLOG[15] = {
    0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89, 0x7c, 0x24, 0x18,
};
static constexpr unsigned char SIG_SEL_BOUNDS[44] = {
    0x48, 0x89, 0x54, 0x24, 0x10, 0x53, 0x48, 0x81, 0xec, 0x90, 0x00, 0x00, 0x00, 0x4c, 0x8d, 0x44,
    0x24, 0x20, 0xba, 0x03, 0x00, 0x00, 0x00, 0x48, 0x8b, 0xd9, 0xe8, 0x81, 0xfd, 0xff, 0xff, 0x84,
    0xc0, 0x75, 0x09, 0x48, 0x81, 0xc4, 0x90, 0x00, 0x00, 0x00, 0x5b, 0xc3,
};
static constexpr unsigned char SIG_SET_FG_00[8] = {0x48, 0x83, 0xec, 0x38, 0xf3, 0x0f, 0x10, 0x15};
static constexpr unsigned char SIG_SET_FG_0C[4] = {0xf3, 0x0f, 0x10, 0x05};
static constexpr unsigned char SIG_SET_FG_14[9] = {0x8b, 0xc1, 0xc1, 0xe8, 0x10, 0x8b, 0xd1, 0x88, 0x0d};
static constexpr unsigned char SIG_SET_FG_27[12] = {
    0x0f, 0xb6, 0xc0, 0xc1, 0xea, 0x08, 0xf3, 0x0f, 0x11, 0x44, 0x24, 0x2c,
};
static constexpr unsigned char SIG_HAND_00[33] = {
    0x40, 0x56, 0x48, 0x83, 0xec, 0x20, 0x83, 0xb9, 0x0c, 0x07, 0x00, 0x00, 0x05, 0x48, 0x8b, 0xf1,
    0x0f, 0x85, 0x94, 0x00, 0x00, 0x00, 0xf2, 0x0f, 0x2c, 0x81, 0xc8, 0x00, 0x00, 0x00, 0x44, 0x8b,
    0x05,
};
static constexpr unsigned char SIG_HAND_25[25] = {
    0x48, 0x89, 0x5c, 0x24, 0x30, 0x41, 0xb1, 0x01, 0x33, 0xd2, 0x48, 0x89, 0x7c, 0x24, 0x38, 0xf2,
    0x0f, 0x2c, 0x99, 0xd0, 0x00, 0x00, 0x00, 0x2b, 0x05,
};
static constexpr unsigned char SIG_HAND_42[6] = {0x48, 0x8b, 0x49, 0x48, 0x2b, 0x1d};
static constexpr unsigned char SIG_PAN_VIEW[38] = {
    0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89, 0x7c, 0x24, 0x18, 0x41,
    0x54, 0x48, 0x83, 0xec, 0x40, 0x41, 0x8b, 0xf0, 0x44, 0x8b, 0xe2, 0x48, 0x8b, 0xd9, 0x48, 0x81,
    0xc1, 0x50, 0x03, 0x00, 0x00, 0xe8,
};
static constexpr unsigned char SIG_SET_ROT[52] = {
    0x48, 0x83, 0xec, 0x48, 0x0f, 0x10, 0x41, 0x28, 0x44, 0x0f, 0xb6, 0x49, 0x10, 0x48, 0x8d, 0x44,
    0x24, 0x30, 0x48, 0x89, 0x44, 0x24, 0x28, 0x0f, 0xb6, 0x41, 0x11, 0x44, 0x8b, 0xc2, 0x0f, 0x29,
    0x44, 0x24, 0x30, 0x8b, 0x51, 0x08, 0x88, 0x44, 0x24, 0x20, 0xe8, 0x21, 0xfa, 0xff, 0xff, 0x48,
    0x83, 0xc4, 0x48, 0xc3,
};
static constexpr unsigned char SIG_EDIT_MODE_TAIL[9] = {0xff, 0xc8, 0x83, 0xf8, 0x01, 0x77, 0x18, 0x80, 0x3d};

struct Pe64View {
    const unsigned char* file = nullptr;
    uint64_t len = 0;
    uint32_t entry_rva = 0;
    uint32_t size_of_image = 0;
    uint16_t num_sections = 0;
    uint64_t table_off = 0;
    uint32_t text_raw_ptr = 0;
    uint32_t text_raw_size = 0;

    const unsigned char* text_slice(uint64_t rva, size_t n) const {
        if (rva < 0x1000) return nullptr;
        const uint64_t off = rva - 0x1000;
        if (off > text_raw_size || n > text_raw_size - off) return nullptr;
        return file + text_raw_ptr + off;
    }

    bool rip_target(uint64_t base_rva, uint64_t disp_off, uint64_t instr_end, uint64_t* out) const {
        if (base_rva > ~uint64_t(0) - disp_off) return false;
        const unsigned char* p = text_slice(base_rva + disp_off, 4);
        if (!p) return false;
        const int64_t target = int64_t(base_rva) + int64_t(instr_end) + int64_t(read_i32(p));
        if (target < 0) return false;
        *out = uint64_t(target);
        return true;
    }

    bool writable_rva(uint64_t rva) const {
        if (rva > uint64_t(size_of_image) || uint64_t(size_of_image) - rva < 8) return false;
        for (uint16_t i = 0; i < num_sections; ++i) {
            const unsigned char* sec = file + table_off + uint64_t(i) * 40;
            const uint32_t chars = read_u32(sec + 36);
            if ((chars & 0x80000000u) == 0) continue;
            const uint64_t va = read_u32(sec + 12);
            const uint64_t span = std::max(uint64_t(read_u32(sec + 8)), uint64_t(read_u32(sec + 16)));
            if (rva >= va && rva - va <= span && span - (rva - va) >= 8) return true;
        }
        return false;
    }
};

bool parse_pe64_text(const unsigned char* file, size_t bytes, Pe64View* out) {
    if (!file || bytes < 0x40 || file[0] != 'M' || file[1] != 'Z') return false;
    const uint64_t len = uint64_t(bytes);
    const uint32_t lfanew = read_u32(file + 0x3c);
    if (lfanew == 0 || uint64_t(lfanew) + 264 > len) return false;
    const uint64_t nt_off = uint64_t(lfanew);
    if (memcmp(file + nt_off, "PE\0\0", 4) != 0) return false;
    const uint16_t machine = read_u16(file + nt_off + 4);
    const uint16_t num_sections = read_u16(file + nt_off + 6);
    const uint16_t opt_size = read_u16(file + nt_off + 20);
    const uint16_t magic = read_u16(file + nt_off + 24);
    if (machine != 0x8664 || num_sections < 1 || opt_size < 240 || magic != 0x020b) return false;
    const uint64_t table_off = nt_off + 24 + uint64_t(opt_size);
    if (table_off + uint64_t(num_sections) * 40 > len) return false;
    const unsigned char* sec0 = file + table_off;
    const uint32_t sec0_va = read_u32(sec0 + 12);
    const uint32_t sec0_raw_size = read_u32(sec0 + 16);
    const uint32_t sec0_raw_ptr = read_u32(sec0 + 20);
    const uint32_t sec0_chars = read_u32(sec0 + 36);
    if (memcmp(sec0, ".text\0\0\0", 8) != 0 || sec0_va != 0x1000 || (sec0_chars & 0x20000000u) == 0) return false;
    if (uint64_t(sec0_raw_ptr) + uint64_t(sec0_raw_size) > len) return false;
    out->file = file;
    out->len = len;
    out->entry_rva = read_u32(file + nt_off + 24 + 16);
    out->size_of_image = read_u32(file + nt_off + 24 + 56);
    out->num_sections = num_sections;
    out->table_off = table_off;
    out->text_raw_ptr = sec0_raw_ptr;
    out->text_raw_size = sec0_raw_size;
    return true;
}

bool match_structural(const Pe64View& pe, const CanonicalSpec& spec) {
    const Host& h = *spec.host;
    // 0. All 5 referenced globals lie inside writable sections within SizeOfImage.
    if (!pe.writable_rva(h.fg_argb) || !pe.writable_rva(h.current_tool) || !pe.writable_rva(h.edit_mode) ||
        !pe.writable_rva(h.press_x) || !pe.writable_rva(h.press_y))
        return false;

    // 1. sample
    const unsigned char* p = pe.text_slice(h.sample, sizeof SIG_SAMPLE);
    if (!p || memcmp(p, SIG_SAMPLE, sizeof SIG_SAMPLE) != 0) return false;

    // 2. apply_pick + current_tool reference
    p = pe.text_slice(h.apply_pick, sizeof SIG_APPLY_PICK);
    if (!p || memcmp(p, SIG_APPLY_PICK, sizeof SIG_APPLY_PICK) != 0) return false;
    const uint64_t ct = uint64_t(h.apply_pick) + uint64_t(spec.current_tool_off);
    const unsigned char* cts = pe.text_slice(ct, 10);
    uint64_t target = 0;
    if (!cts || cts[0] != 0x48 || cts[1] != 0x8b || cts[2] != 0x1d || cts[7] != 0x39 || cts[8] != 0x53 ||
        cts[9] != 0x1c || !pe.rip_target(ct, 3, 7, &target) || target != uint64_t(h.current_tool))
        return false;

    // 3. post
    p = pe.text_slice(h.post, sizeof SIG_POST);
    if (!p || memcmp(p, SIG_POST, sizeof SIG_POST) != 0) return false;

    // 4. run_operation + decoded worker & modal_run prologues
    const unsigned char* ro = pe.text_slice(h.run_operation, 51);
    if (!ro || memcmp(ro, SIG_RUN_OP_HEAD, sizeof SIG_RUN_OP_HEAD) != 0 || ro[20] != 0x48 || ro[21] != 0x8d ||
        ro[22] != 0x15 || ro[27] != 0x4c || ro[28] != 0x8d || ro[29] != 0x05 || ro[34] != 0x48 || ro[35] != 0x8d ||
        ro[36] != 0x0d || ro[41] != 0xe8 || memcmp(ro + 46, SIG_RUN_OP_TAIL, sizeof SIG_RUN_OP_TAIL) != 0)
        return false;
    uint64_t worker_rva = 0, modal_rva = 0;
    if (!pe.rip_target(h.run_operation, 37, 41, &worker_rva) || !pe.rip_target(h.run_operation, 42, 46, &modal_rva))
        return false;
    p = pe.text_slice(worker_rva, sizeof SIG_WORKER_PROLOG);
    if (!p || memcmp(p, SIG_WORKER_PROLOG, sizeof SIG_WORKER_PROLOG) != 0) return false;
    p = pe.text_slice(modal_rva, sizeof SIG_MODAL_PROLOG);
    if (!p || memcmp(p, SIG_MODAL_PROLOG, sizeof SIG_MODAL_PROLOG) != 0) return false;

    // 5. selection_bounds
    p = pe.text_slice(h.selection_bounds, sizeof SIG_SEL_BOUNDS);
    if (!p || memcmp(p, SIG_SEL_BOUNDS, sizeof SIG_SEL_BOUNDS) != 0) return false;

    // 6. set_fg_rgb + fg_argb byte stores (+0, +2, +1, +3)
    const unsigned char* sfg = pe.text_slice(h.set_fg_rgb, 0x40);
    if (!sfg || memcmp(sfg, SIG_SET_FG_00, sizeof SIG_SET_FG_00) != 0 ||
        memcmp(sfg + 0x0c, SIG_SET_FG_0C, sizeof SIG_SET_FG_0C) != 0 ||
        memcmp(sfg + 0x14, SIG_SET_FG_14, sizeof SIG_SET_FG_14) != 0 || sfg[0x21] != 0x88 || sfg[0x22] != 0x05 ||
        memcmp(sfg + 0x27, SIG_SET_FG_27, sizeof SIG_SET_FG_27) != 0 || sfg[0x33] != 0x88 || sfg[0x34] != 0x15 ||
        sfg[0x39] != 0xc6 || sfg[0x3a] != 0x05 || sfg[0x3f] != 0xff)
        return false;
    if (!pe.rip_target(h.set_fg_rgb, 0x1d, 0x21, &target) || target != uint64_t(h.fg_argb) ||
        !pe.rip_target(h.set_fg_rgb, 0x23, 0x27, &target) || target != uint64_t(h.fg_argb) + 2 ||
        !pe.rip_target(h.set_fg_rgb, 0x35, 0x39, &target) || target != uint64_t(h.fg_argb) + 1 ||
        !pe.rip_target(h.set_fg_rgb, 0x3b, 0x40, &target) || target != uint64_t(h.fg_argb) + 3)
        return false;

    // 7. hand_drag + press_x + press_y
    const unsigned char* hd = pe.text_slice(h.hand_drag, 0x4c);
    if (!hd || memcmp(hd, SIG_HAND_00, sizeof SIG_HAND_00) != 0 ||
        memcmp(hd + 0x25, SIG_HAND_25, sizeof SIG_HAND_25) != 0 ||
        memcmp(hd + 0x42, SIG_HAND_42, sizeof SIG_HAND_42) != 0)
        return false;
    if (!pe.rip_target(h.hand_drag, 0x3e, 0x42, &target) || target != uint64_t(h.press_x) ||
        !pe.rip_target(h.hand_drag, 0x48, 0x4c, &target) || target != uint64_t(h.press_y))
        return false;

    // 8. pan_view
    p = pe.text_slice(h.pan_view, sizeof SIG_PAN_VIEW);
    if (!p || memcmp(p, SIG_PAN_VIEW, sizeof SIG_PAN_VIEW) != 0) return false;

    // 9. set_rotation
    p = pe.text_slice(h.set_rotation, sizeof SIG_SET_ROT);
    if (!p || memcmp(p, SIG_SET_ROT, sizeof SIG_SET_ROT) != 0) return false;

    // 10. edit_mode reference site
    const unsigned char* em = pe.text_slice(spec.edit_mode_site, 15);
    if (!em || em[0] != 0x8b || em[1] != 0x05 ||
        memcmp(em + 6, SIG_EDIT_MODE_TAIL, sizeof SIG_EDIT_MODE_TAIL) != 0 ||
        !pe.rip_target(spec.edit_mode_site, 2, 6, &target) || target != uint64_t(h.edit_mode))
        return false;

    return true;
}

}  // namespace

bool text_hash(const wchar_t* path, uint64_t* out) {
    if (!out) return false;
    MappedFile mapped(path);
    if (!mapped.data) return false;
    const unsigned char* file = mapped.data;
    const uint64_t bytes = uint64_t(mapped.size);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(file);
    if (bytes >= sizeof *dos && dos->e_magic == IMAGE_DOS_SIGNATURE && dos->e_lfanew > 0 &&
        uint64_t(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) <= bytes) {
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(file + dos->e_lfanew);
        // The section table's place comes from the file, so it is checked before it is looked at.
        const uint64_t table =
            uint64_t(dos->e_lfanew) + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) + nt->FileHeader.SizeOfOptionalHeader;
        if (nt->Signature == IMAGE_NT_SIGNATURE && nt->FileHeader.Machine == IMAGE_FILE_MACHINE_AMD64 &&
            nt->FileHeader.SizeOfOptionalHeader >= sizeof(IMAGE_OPTIONAL_HEADER64) &&
            nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC && nt->FileHeader.NumberOfSections >= 1 &&
            table + uint64_t(nt->FileHeader.NumberOfSections) * sizeof(IMAGE_SECTION_HEADER) <= bytes) {
            const auto* sec = reinterpret_cast<const IMAGE_SECTION_HEADER*>(file + table);
            // The program's code is the first section at the usual place, not any section of that name.
            if (!memcmp(sec->Name, ".text\0\0\0", 8) && sec->VirtualAddress == 0x1000 &&
                nt->OptionalHeader.AddressOfEntryPoint >= sec->VirtualAddress &&
                uint64_t(nt->OptionalHeader.AddressOfEntryPoint) < uint64_t(sec->VirtualAddress) + uint64_t(sec->SizeOfRawData) &&
                uint64_t(sec->PointerToRawData) + uint64_t(sec->SizeOfRawData) <= bytes) {
                uint64_t h = 0xcbf29ce484222325ull;
                for (DWORD j = 0; j < sec->SizeOfRawData; ++j) h = (h ^ file[sec->PointerToRawData + j]) * 0x100000001b3ull;
                *out = h;
                return true;
            }
        }
    }
    return false;
}

const Host* host_for_pe(const unsigned char* file, size_t bytes) {
    Pe64View pe;
    if (!parse_pe64_text(file, bytes, &pe)) return nullptr;
    // Fast path: exact .text FNV-1a when OEP lies inside .text.
    if (pe.entry_rva >= 0x1000 && uint64_t(pe.entry_rva) < 0x1000ull + uint64_t(pe.text_raw_size)) {
        uint64_t h = 0xcbf29ce484222325ull;
        for (uint32_t j = 0; j < pe.text_raw_size; ++j) h = (h ^ file[pe.text_raw_ptr + j]) * 0x100000001b3ull;
        if (const Host* exact = host_for_text(h)) return exact;
    }
    // Structural multi-site code-fingerprint fallback: require exactly 1 canonical match.
    const Host* matched = nullptr;
    int matches = 0;
    for (const CanonicalSpec& spec : CANONICAL_SPECS) {
        if (match_structural(pe, spec)) {
            matched = spec.host;
            ++matches;
        }
    }
    return matches == 1 ? matched : nullptr;
}

const Host* host_for_file(const wchar_t* path) {
    MappedFile mapped(path);
    return mapped.data ? host_for_pe(mapped.data, mapped.size) : nullptr;
}

bool build_supported() {
    wchar_t path[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH * 2);
    if (!n || n >= MAX_PATH * 2) return false;
    host = host_for_file(path);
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
