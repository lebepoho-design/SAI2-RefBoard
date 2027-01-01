// Version gate: which sai2.exe files select which table entry. No SAI runs, files are only read.
//   zig c++ -std=c++17 -target x86_64-windows-gnu -O1 -w -Isrc tools\unit\host_test.cpp src\sai.cpp -o build\host_test.exe -municode -luser32
//   build\host_test.exe 2026.10.11=<exe> 2026.09.25=<exe> 2026.10.19=<exe> none=<other file> ...
// none= expects the gate to refuse the file. With TAMPER=<writable copy of a supported exe> flips
// one non-hooked .text byte and verifies FNV exact hash refuses while structural fallback accepts.
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <string>
#include <vector>
#include "sai.h"

static int failed = 0;
static void check(const char* what, bool ok) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    failed += !ok;
}

static bool write_bytes(const std::wstring& path, const std::vector<unsigned char>& data) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD n = 0;
    const bool ok = data.empty() || (WriteFile(f, data.data(), DWORD(data.size()), &n, nullptr) && n == data.size());
    CloseHandle(f);
    return ok;
}

static bool read_bytes(const std::wstring& path, std::vector<unsigned char>* out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    const bool sized = GetFileSizeEx(f, &sz) && sz.QuadPart >= 0;
    bool ok = false;
    if (sized) {
        out->resize(size_t(sz.QuadPart));
        DWORD got = 0;
        ok = out->empty() || (ReadFile(f, out->data(), DWORD(out->size()), &got, nullptr) && got == out->size());
    }
    CloseHandle(f);
    return ok;
}

// A complete PE32+ of 2 KB: headers, then a .text of 0x200 bytes at 0x400.
static bool write_tiny(const std::wstring& path, WORD sections, WORD optional_size) {
    std::vector<unsigned char> file(0x800);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(file.data());
    dos->e_magic = IMAGE_DOS_SIGNATURE;
    dos->e_lfanew = 0x40;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(file.data() + 0x40);
    nt->Signature = IMAGE_NT_SIGNATURE;
    nt->FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64;
    nt->FileHeader.NumberOfSections = sections;
    nt->FileHeader.SizeOfOptionalHeader = optional_size;
    nt->OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
    nt->OptionalHeader.AddressOfEntryPoint = 0x1000;
    auto* sec = reinterpret_cast<IMAGE_SECTION_HEADER*>(file.data() + 0x40 + sizeof(IMAGE_NT_HEADERS64));
    memcpy(sec->Name, ".text", 5);
    sec->VirtualAddress = 0x1000;
    sec->SizeOfRawData = 0x200;
    sec->PointerToRawData = 0x400;
    return write_bytes(path, file);
}

namespace {

struct SynthVersion {
    const char* name;
    uint64_t known_fnv;
    uint32_t sample, apply_pick, post, run_op, sel_bounds, set_fg_rgb;
    uint32_t fg_argb, cur_tool, edit_mode;
    uint32_t hand_drag, pan_view, set_rot, press_x, press_y;
    uint32_t ct_off, edit_mode_site;
};

static const SynthVersion SYNTH_VERSIONS[4] = {
    {"2026.07.29", 0xafef3da362015e01ull, 0x1f9e10, 0x1ecf30, 0xb4c0, 0xd8a0, 0x119250, 0x1923a0, 0x4717d0, 0x48fe30,
     0x471180, 0x1fad60, 0x1f5190, 0xe1d90, 0x477a28, 0x477a2c, 0x69, 0x1fa530},
    {"2026.09.25", 0xa0e6c8f094b4711aull, 0x1fca40, 0x1eef10, 0xb550, 0xdbe0, 0x11b580, 0x194870, 0x4786e8, 0x496d70,
     0x478080, 0x1fdac0, 0x1f83d0, 0xe3f60, 0x47e978, 0x47e97c, 0x6e, 0x1fd280},
    {"2026.10.11", 0x11b4d4a5990e89d1ull, 0x1fde80, 0x1f0180, 0xb8a0, 0xe000, 0x11b760, 0x195000, 0x47a818, 0x498ef0,
     0x47a180, 0x1fef00, 0x1f9800, 0xe40a0, 0x480af8, 0x480afc, 0x6e, 0x1fe6c0},
    {"2026.10.19", 0xcd14c8c56837c042ull, 0x1fdb70, 0x1efe50, 0xb890, 0xe020, 0x11b850, 0x195170, 0x47a818, 0x498ef0,
     0x47a180, 0x1febf0, 0x1f9500, 0xe4130, 0x480af8, 0x480afc, 0x6e, 0x1fe3b0},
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

constexpr uint32_t SYNTH_LFANEW = 0x80;
constexpr uint32_t SYNTH_TEXT_VA = 0x1000;
constexpr uint32_t SYNTH_TEXT_RAW_PTR = 0x400;
constexpr uint32_t SYNTH_TEXT_RAW_SIZE = 0x200000;
constexpr uint32_t SYNTH_DATA_VA = 0x460000;
constexpr uint32_t SYNTH_DATA_VSIZE = 0x40000;
constexpr uint32_t SYNTH_IMAGE_SIZE = 0x4a0000;
constexpr uint32_t SYNTH_WORKER_RVA = 0x5000;
constexpr uint32_t SYNTH_MODAL_RVA = 0x5100;

static size_t rva_to_raw(uint32_t rva) { return size_t(SYNTH_TEXT_RAW_PTR) + size_t(rva - SYNTH_TEXT_VA); }

static void stamp_version(std::vector<unsigned char>& pe, const SynthVersion& v, std::vector<size_t>* checked_offsets,
                          uint32_t worker_rva = SYNTH_WORKER_RVA, uint32_t modal_rva = SYNTH_MODAL_RVA) {
    auto put_bytes = [&](uint32_t rva, const unsigned char* data, size_t n) {
        const size_t off = rva_to_raw(rva);
        memcpy(pe.data() + off, data, n);
        if (checked_offsets)
            for (size_t i = 0; i < n; ++i) checked_offsets->push_back(off + i);
    };
    auto put_byte = [&](uint32_t rva, unsigned char b) { put_bytes(rva, &b, 1); };
    auto put_disp = [&](uint32_t base_rva, uint32_t disp_off, uint32_t instr_end, uint32_t target) {
        const int32_t disp = int32_t(int64_t(target) - int64_t(base_rva + instr_end));
        unsigned char raw[4];
        memcpy(raw, &disp, 4);
        put_bytes(base_rva + disp_off, raw, 4);
    };

    // 1. sample
    put_bytes(v.sample, SIG_SAMPLE, sizeof SIG_SAMPLE);

    // 2. apply_pick + current_tool
    put_bytes(v.apply_pick, SIG_APPLY_PICK, sizeof SIG_APPLY_PICK);
    const uint32_t ct = v.apply_pick + v.ct_off;
    const unsigned char ct_op[3] = {0x48, 0x8b, 0x1d};
    const unsigned char ct_tail[3] = {0x39, 0x53, 0x1c};
    put_bytes(ct, ct_op, 3);
    put_disp(ct, 3, 7, v.cur_tool);
    put_bytes(ct + 7, ct_tail, 3);

    // 3. post
    put_bytes(v.post, SIG_POST, sizeof SIG_POST);

    // 4. run_operation + worker + modal_run
    put_bytes(v.run_op, SIG_RUN_OP_HEAD, sizeof SIG_RUN_OP_HEAD);
    const unsigned char lea_rdx[3] = {0x48, 0x8d, 0x15};
    const unsigned char lea_r8[3] = {0x4c, 0x8d, 0x05};
    const unsigned char lea_rcx[3] = {0x48, 0x8d, 0x0d};
    put_bytes(v.run_op + 20, lea_rdx, 3);
    put_bytes(v.run_op + 27, lea_r8, 3);
    put_bytes(v.run_op + 34, lea_rcx, 3);
    put_disp(v.run_op, 37, 41, worker_rva);
    put_byte(v.run_op + 41, 0xe8);
    put_disp(v.run_op, 42, 46, modal_rva);
    put_bytes(v.run_op + 46, SIG_RUN_OP_TAIL, sizeof SIG_RUN_OP_TAIL);
    put_bytes(worker_rva, SIG_WORKER_PROLOG, sizeof SIG_WORKER_PROLOG);
    put_bytes(modal_rva, SIG_MODAL_PROLOG, sizeof SIG_MODAL_PROLOG);

    // 5. selection_bounds
    put_bytes(v.sel_bounds, SIG_SEL_BOUNDS, sizeof SIG_SEL_BOUNDS);

    // 6. set_fg_rgb + fg_argb
    put_bytes(v.set_fg_rgb, SIG_SET_FG_00, sizeof SIG_SET_FG_00);
    put_bytes(v.set_fg_rgb + 0x0c, SIG_SET_FG_0C, sizeof SIG_SET_FG_0C);
    put_bytes(v.set_fg_rgb + 0x14, SIG_SET_FG_14, sizeof SIG_SET_FG_14);
    put_disp(v.set_fg_rgb, 0x1d, 0x21, v.fg_argb);
    const unsigned char mov_al[2] = {0x88, 0x05};
    put_bytes(v.set_fg_rgb + 0x21, mov_al, 2);
    put_disp(v.set_fg_rgb, 0x23, 0x27, v.fg_argb + 2);
    put_bytes(v.set_fg_rgb + 0x27, SIG_SET_FG_27, sizeof SIG_SET_FG_27);
    const unsigned char mov_dl[2] = {0x88, 0x15};
    put_bytes(v.set_fg_rgb + 0x33, mov_dl, 2);
    put_disp(v.set_fg_rgb, 0x35, 0x39, v.fg_argb + 1);
    const unsigned char mov_ff[2] = {0xc6, 0x05};
    put_bytes(v.set_fg_rgb + 0x39, mov_ff, 2);
    put_disp(v.set_fg_rgb, 0x3b, 0x40, v.fg_argb + 3);
    put_byte(v.set_fg_rgb + 0x3f, 0xff);

    // 7. hand_drag + press_x + press_y
    put_bytes(v.hand_drag, SIG_HAND_00, sizeof SIG_HAND_00);
    put_bytes(v.hand_drag + 0x25, SIG_HAND_25, sizeof SIG_HAND_25);
    put_disp(v.hand_drag, 0x3e, 0x42, v.press_x);
    put_bytes(v.hand_drag + 0x42, SIG_HAND_42, sizeof SIG_HAND_42);
    put_disp(v.hand_drag, 0x48, 0x4c, v.press_y);

    // 8. pan_view
    put_bytes(v.pan_view, SIG_PAN_VIEW, sizeof SIG_PAN_VIEW);

    // 9. set_rotation
    put_bytes(v.set_rot, SIG_SET_ROT, sizeof SIG_SET_ROT);

    // 10. edit_mode_site
    const unsigned char mov_eax[2] = {0x8b, 0x05};
    put_bytes(v.edit_mode_site, mov_eax, 2);
    put_disp(v.edit_mode_site, 2, 6, v.edit_mode);
    put_bytes(v.edit_mode_site + 6, SIG_EDIT_MODE_TAIL, sizeof SIG_EDIT_MODE_TAIL);
}

static std::vector<unsigned char> make_synthetic_pe(const SynthVersion& v, std::vector<size_t>* checked_offsets = nullptr) {
    std::vector<unsigned char> pe(SYNTH_TEXT_RAW_PTR + SYNTH_TEXT_RAW_SIZE, 0x90);
    memset(pe.data(), 0, SYNTH_TEXT_RAW_PTR);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(pe.data());
    dos->e_magic = IMAGE_DOS_SIGNATURE;
    dos->e_lfanew = LONG(SYNTH_LFANEW);

    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(pe.data() + SYNTH_LFANEW);
    nt->Signature = IMAGE_NT_SIGNATURE;
    nt->FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64;
    nt->FileHeader.NumberOfSections = 2;
    nt->FileHeader.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER64);
    nt->OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
    nt->OptionalHeader.AddressOfEntryPoint = SYNTH_TEXT_VA;
    nt->OptionalHeader.SizeOfImage = SYNTH_IMAGE_SIZE;

    auto* secs = reinterpret_cast<IMAGE_SECTION_HEADER*>(pe.data() + SYNTH_LFANEW + sizeof(IMAGE_NT_HEADERS64));
    memcpy(secs[0].Name, ".text\0\0\0", 8);
    secs[0].Misc.VirtualSize = SYNTH_TEXT_RAW_SIZE;
    secs[0].VirtualAddress = SYNTH_TEXT_VA;
    secs[0].SizeOfRawData = SYNTH_TEXT_RAW_SIZE;
    secs[0].PointerToRawData = SYNTH_TEXT_RAW_PTR;
    secs[0].Characteristics = IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_READ;

    memcpy(secs[1].Name, ".data\0\0\0", 8);
    secs[1].Misc.VirtualSize = SYNTH_DATA_VSIZE;
    secs[1].VirtualAddress = SYNTH_DATA_VA;
    secs[1].SizeOfRawData = 0;
    secs[1].PointerToRawData = 0;
    secs[1].Characteristics = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE;

    stamp_version(pe, v, checked_offsets);
    return pe;
}

static uint64_t fnv1a_slice(const unsigned char* p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

static void run_structural_self_tests() {
    using namespace sai;

    // All 4 canonical versions match cleanly via structural fallback (with non-whitelisted FNV).
    for (const SynthVersion& v : SYNTH_VERSIONS) {
        std::vector<size_t> offsets;
        std::vector<unsigned char> pe = make_synthetic_pe(v, &offsets);
        const uint64_t synth_fnv = fnv1a_slice(pe.data() + SYNTH_TEXT_RAW_PTR, SYNTH_TEXT_RAW_SIZE);
        const Host* got = host_for_pe(pe.data(), pe.size());
        char label[128];
        snprintf(label, sizeof label, "synthetic %s matches via structural fallback (non-table FNV)", v.name);
        check(label, host_for_text(synth_fnv) == nullptr && got != nullptr && !strcmp(got->name, v.name) &&
                         got->sample == v.sample && got->apply_pick == v.apply_pick && got->post == v.post &&
                         got->run_operation == v.run_op && got->selection_bounds == v.sel_bounds &&
                         got->set_fg_rgb == v.set_fg_rgb && got->fg_argb == v.fg_argb &&
                         got->current_tool == v.cur_tool && got->edit_mode == v.edit_mode &&
                         got->hand_drag == v.hand_drag && got->pan_view == v.pan_view &&
                         got->set_rotation == v.set_rot && got->press_x == v.press_x && got->press_y == v.press_y);

        // Simulated localized/cracked patch: mutate unhooked .text code caves + redirect OEP outside .text.
        pe[rva_to_raw(0x1000)] ^= 0x55;
        pe[rva_to_raw(0x2000)] ^= 0xaa;
        pe[rva_to_raw(0x200f00)] ^= 0x33;
        reinterpret_cast<IMAGE_NT_HEADERS64*>(pe.data() + SYNTH_LFANEW)->OptionalHeader.AddressOfEntryPoint = 0x500000;
        got = host_for_pe(pe.data(), pe.size());
        snprintf(label, sizeof label, "synthetic %s with non-hooked .text patch + redirected OEP still matches", v.name);
        check(label, got != nullptr && !strcmp(got->name, v.name));
    }

    // Exhaustive single-byte mutation test across EVERY checked byte of 2026.10.19 (all 11 checks).
    std::vector<size_t> checked;
    std::vector<unsigned char> base_pe = make_synthetic_pe(SYNTH_VERSIONS[3], &checked);
    std::sort(checked.begin(), checked.end());
    checked.erase(std::unique(checked.begin(), checked.end()), checked.end());
    size_t rejected = 0;
    size_t first_bad = 0;
    for (size_t off : checked) {
        base_pe[off] ^= 0x01;
        if (host_for_pe(base_pe.data(), base_pe.size()) == nullptr) {
            ++rejected;
        } else if (!first_bad) {
            first_bad = off;
        }
        base_pe[off] ^= 0x01;
    }
    char mut_label[160];
    snprintf(mut_label, sizeof mut_label, "all %llu checked bytes reject on single-bit flip (first_bad=0x%llx)",
             static_cast<unsigned long long>(checked.size()), static_cast<unsigned long long>(first_bad));
    check(mut_label, !checked.empty() && rejected == checked.size());

    // Negative PE/structural cases.
    auto nt_of = [](std::vector<unsigned char>& pe) -> IMAGE_NT_HEADERS64* {
        return reinterpret_cast<IMAGE_NT_HEADERS64*>(pe.data() + SYNTH_LFANEW);
    };
    auto secs_of = [](std::vector<unsigned char>& pe) -> IMAGE_SECTION_HEADER* {
        return reinterpret_cast<IMAGE_SECTION_HEADER*>(pe.data() + SYNTH_LFANEW + sizeof(IMAGE_NT_HEADERS64));
    };

    // 32-bit PE (PE32).
    {
        auto pe = base_pe;
        nt_of(pe)->FileHeader.Machine = IMAGE_FILE_MACHINE_I386;
        nt_of(pe)->OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR32_MAGIC;
        check("32-bit PE rejected", host_for_pe(pe.data(), pe.size()) == nullptr);
    }
    // PE64 with non-AMD64 machine.
    {
        auto pe = base_pe;
        nt_of(pe)->FileHeader.Machine = IMAGE_FILE_MACHINE_I386;
        check("wrong Machine field rejected", host_for_pe(pe.data(), pe.size()) == nullptr);
    }
    // PE64 with 32-bit optional magic.
    {
        auto pe = base_pe;
        nt_of(pe)->OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR32_MAGIC;
        check("wrong OptionalHeader.Magic rejected", host_for_pe(pe.data(), pe.size()) == nullptr);
    }
    // Packed / UPX section 0 name.
    {
        auto pe = base_pe;
        memcpy(secs_of(pe)[0].Name, "UPX0\0\0\0\0", 8);
        check("UPX/renamed section 0 rejected", host_for_pe(pe.data(), pe.size()) == nullptr);
    }
    // Shifted .text VA.
    {
        auto pe = base_pe;
        secs_of(pe)[0].VirtualAddress = 0x2000;
        check("shifted .text VirtualAddress rejected", host_for_pe(pe.data(), pe.size()) == nullptr);
    }
    // Non-executable .text.
    {
        auto pe = base_pe;
        secs_of(pe)[0].Characteristics &= ~IMAGE_SCN_MEM_EXECUTE;
        check("non-executable .text rejected", host_for_pe(pe.data(), pe.size()) == nullptr);
    }
    // Non-writable .data.
    {
        auto pe = base_pe;
        secs_of(pe)[1].Characteristics &= ~IMAGE_SCN_MEM_WRITE;
        check("non-writable .data rejected", host_for_pe(pe.data(), pe.size()) == nullptr);
    }
    // Global RVA past .data bounds.
    {
        auto pe = base_pe;
        secs_of(pe)[1].Misc.VirtualSize = 0x20000;  // ends at 0x480000, below current_tool 0x498ef0
        check("global outside .data section rejected", host_for_pe(pe.data(), pe.size()) == nullptr);
    }
    // Global RVA past SizeOfImage.
    {
        auto pe = base_pe;
        nt_of(pe)->OptionalHeader.SizeOfImage = 0x498ef4;  // less than current_tool + 8
        check("global past SizeOfImage rejected", host_for_pe(pe.data(), pe.size()) == nullptr);
    }
    // Small SizeOfOptionalHeader.
    {
        auto pe = base_pe;
        nt_of(pe)->FileHeader.SizeOfOptionalHeader = 224;
        check("SizeOfOptionalHeader < 240 rejected", host_for_pe(pe.data(), pe.size()) == nullptr);
    }
    // Zero sections.
    {
        auto pe = base_pe;
        nt_of(pe)->FileHeader.NumberOfSections = 0;
        check("zero sections rejected", host_for_pe(pe.data(), pe.size()) == nullptr);
    }
    // Malformed DOS/NT/lfanew/truncation cases.
    check("null buffer rejected", host_for_pe(nullptr, 0) == nullptr);
    check("truncated < 0x40 buffer rejected", host_for_pe(base_pe.data(), 0x3f) == nullptr);
    check("truncated mid-header buffer rejected", host_for_pe(base_pe.data(), SYNTH_LFANEW + 100) == nullptr);
    check("truncated mid-text buffer rejected", host_for_pe(base_pe.data(), SYNTH_TEXT_RAW_PTR + 0x100000) == nullptr);
    check("truncated 1 byte short of SizeOfRawData rejected", host_for_pe(base_pe.data(), base_pe.size() - 1) == nullptr);
    {
        auto pe = base_pe;
        pe[0] = 'N';
        check("bad MZ magic rejected", host_for_pe(pe.data(), pe.size()) == nullptr);
    }
    {
        auto pe = base_pe;
        reinterpret_cast<IMAGE_DOS_HEADER*>(pe.data())->e_lfanew = 0;
        check("zero e_lfanew rejected", host_for_pe(pe.data(), pe.size()) == nullptr);
    }
    {
        auto pe = base_pe;
        uint32_t huge = 0xffffff00u;
        memcpy(pe.data() + 0x3c, &huge, 4);
        check("overflowing e_lfanew rejected", host_for_pe(pe.data(), pe.size()) == nullptr);
    }
    {
        auto pe = base_pe;
        nt_of(pe)->Signature = 0x00004551;
        check("bad PE signature rejected", host_for_pe(pe.data(), pe.size()) == nullptr);
    }
    // Negative RIP target in run_operation worker displacement.
    {
        auto pe = base_pe;
        int32_t neg = -0x20000;
        memcpy(pe.data() + rva_to_raw(SYNTH_VERSIONS[3].run_op + 37), &neg, 4);
        check("negative RIP target rejected", host_for_pe(pe.data(), pe.size()) == nullptr);
    }
    // Shifted code inside .text (+0x10).
    {
        auto pe = base_pe;
        memmove(pe.data() + SYNTH_TEXT_RAW_PTR + 0x10, pe.data() + SYNTH_TEXT_RAW_PTR, SYNTH_TEXT_RAW_SIZE - 0x10);
        check("code shifted by +0x10 rejected", host_for_pe(pe.data(), pe.size()) == nullptr);
    }
    // Ambiguous PE matching both 2026.07.29 and 2026.10.19 simultaneously -> rejected (requires unique match).
    {
        auto pe = base_pe;
        stamp_version(pe, SYNTH_VERSIONS[0], nullptr, 0x5200, 0x5300);
        check("ambiguous multi-version PE rejected", host_for_pe(pe.data(), pe.size()) == nullptr);
    }
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    using namespace sai;
    check("unknown hash refused", host_for_text(0x1234567890abcdefull) == nullptr);
    check("zero hash refused", host_for_text(0) == nullptr);
    const Host* h = host_for_text(0x11b4d4a5990e89d1ull);
    check("2026.10.11 entry present", h && !strcmp(h->name, "2026.10.11"));
    check("2026.10.11 addresses unchanged",
          h && h->sample == 0x1fde80 && h->apply_pick == 0x1f0180 && h->post == 0xb8a0 && h->run_operation == 0xe000 &&
              h->selection_bounds == 0x11b760 && h->set_fg_rgb == 0x195000 && h->fg_argb == 0x47a818 &&
              h->current_tool == 0x498ef0 && h->edit_mode == 0x47a180);
    check("2026.10.11 command ids unchanged", h && h->command_id(0x20188) == 0x20188);
    const Host* old = host_for_text(0xa0e6c8f094b4711aull);
    check("2026.09.25 fit command", old && old->command_id(0x20188) == 0x20187);
    check("2026.09.25 undo command", old && old->command_id(0x200d5) == 0x200d4);
    check("2026.09.25 outside the shifted range", old && old->command_id(0x20100 + 0x100) == 0x20200);
    check("all 6 known FNV entries resolve",
          host_for_text(0x11b4d4a5990e89d1ull) && host_for_text(0x477cc306dfd12c79ull) &&
              host_for_text(0xa0e6c8f094b4711aull) && host_for_text(0xcd14c8c56837c042ull) &&
              host_for_text(0xf8c9aaab4c6ecae7ull) && host_for_text(0xafef3da362015e01ull));

    run_structural_self_tests();

    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        const size_t eq = a.find(L'=');
        if (eq == std::wstring::npos) continue;
        const std::wstring want = a.substr(0, eq), path = a.substr(eq + 1);
        char label[200];
        snprintf(label, sizeof label, "%ls", want.c_str());
        if (want == L"MALFORMED") {  // <path> is a scratch file. Small, so one field can point past its end
            uint64_t hash = 0;
            check("well formed small file hashes",
                  write_tiny(path, 1, sizeof(IMAGE_OPTIONAL_HEADER64)) && text_hash(path.c_str(), &hash));
            check("section table past the end refused",
                  write_tiny(path, 0xffff, sizeof(IMAGE_OPTIONAL_HEADER64)) && !text_hash(path.c_str(), &hash));
            check("optional header past the end refused",
                  write_tiny(path, 1, 0xfff0) && !text_hash(path.c_str(), &hash));
            // Exercise host_for_file on disk for valid fallback, single-byte hook tamper, 32-bit PE, empty & missing.
            auto pe = make_synthetic_pe(SYNTH_VERSIONS[3]);
            const Host* fgot = write_bytes(path, pe) ? host_for_file(path.c_str()) : nullptr;
            check("host_for_file accepts synthetic patched 2026.10.19 on disk",
                  fgot && !strcmp(fgot->name, "2026.10.19"));
            pe[rva_to_raw(SYNTH_VERSIONS[3].sample)] ^= 0x01;
            check("host_for_file rejects hooked-site tamper on disk",
                  write_bytes(path, pe) && host_for_file(path.c_str()) == nullptr);
            pe[rva_to_raw(SYNTH_VERSIONS[3].sample)] ^= 0x01;
            reinterpret_cast<IMAGE_NT_HEADERS64*>(pe.data() + SYNTH_LFANEW)->FileHeader.Machine =
                IMAGE_FILE_MACHINE_I386;
            reinterpret_cast<IMAGE_NT_HEADERS64*>(pe.data() + SYNTH_LFANEW)->OptionalHeader.Magic =
                IMAGE_NT_OPTIONAL_HDR32_MAGIC;
            check("host_for_file rejects 32-bit PE on disk",
                  write_bytes(path, pe) && host_for_file(path.c_str()) == nullptr);
            check("host_for_file rejects empty 0-byte file",
                  write_bytes(path, {}) && host_for_file(path.c_str()) == nullptr);
            DeleteFileW(path.c_str());
            check("host_for_file rejects missing file", host_for_file(path.c_str()) == nullptr);
            continue;
        }
        if (want == L"TAMPER") {
            HANDLE f = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            check("tamper copy opened", f != INVALID_HANDLE_VALUE);
            if (f != INVALID_HANDLE_VALUE) {
                unsigned char b = 0;
                DWORD n = 0;
                SetFilePointer(f, 0x2000, nullptr, FILE_BEGIN);  // in .text in every build, outside hooked sites
                ReadFile(f, &b, 1, &n, nullptr);
                b ^= 0x40;
                SetFilePointer(f, 0x2000, nullptr, FILE_BEGIN);
                WriteFile(f, &b, 1, &n, nullptr);
                CloseHandle(f);
            }
            uint64_t hash = 0;
            check("one changed .text byte refused by FNV table", text_hash(path.c_str(), &hash) && !host_for_text(hash));
            check("non-hooked .text tamper accepted by structural fallback", host_for_file(path.c_str()) != nullptr);
            continue;
        }
        uint64_t hash = 0;
        const bool read = text_hash(path.c_str(), &hash);
        const Host* exact = read ? host_for_text(hash) : nullptr;
        const Host* got = host_for_file(path.c_str());
        if (want == L"none") {
            check("other file refused", !exact && !got);
        } else {
            char what[260];
            snprintf(what, sizeof what, "file selects %s", label);
            check(what, got && !strcmp(got->name, label) && (!exact || !strcmp(exact->name, label)));
            // Also verify in-memory simulated crack + hooked-site rejection on the real binary!
            std::vector<unsigned char> real_bytes;
            if (got && read_bytes(path, &real_bytes) && real_bytes.size() > 0x2000) {
                auto patched = real_bytes;
                patched[0x2000] ^= 0x40;  // non-hooked .text byte
                const Host* pgot = host_for_pe(patched.data(), patched.size());
                snprintf(what, sizeof what, "real %s with non-hooked .text mutation still matches", label);
                check(what, pgot && !strcmp(pgot->name, label));
                // Flip 1 byte at sample RVA -> must reject!
                const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(real_bytes.data());
                const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(real_bytes.data() + dos->e_lfanew);
                const size_t table = size_t(dos->e_lfanew) + offsetof(IMAGE_NT_HEADERS64, OptionalHeader) +
                                     nt->FileHeader.SizeOfOptionalHeader;
                const auto* sec0 = reinterpret_cast<const IMAGE_SECTION_HEADER*>(real_bytes.data() + table);
                const size_t sample_raw = size_t(sec0->PointerToRawData) + size_t(got->sample - 0x1000);
                if (sample_raw < real_bytes.size()) {
                    auto broken = real_bytes;
                    broken[sample_raw] ^= 0x01;
                    snprintf(what, sizeof what, "real %s with mutated sample prologue rejected", label);
                    check(what, host_for_pe(broken.data(), broken.size()) == nullptr);
                }
            }
        }
    }
    printf(failed ? "%d failed\n" : "all passed\n", failed);
    return failed != 0;
}
