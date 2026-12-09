// Version gate: which sai2.exe files select which table entry. No SAI runs, files are only read.
//   zig c++ -std=c++17 -target x86_64-windows-gnu -O1 -w -Isrc tools\unit\host_test.cpp src\sai.cpp -o build\host_test.exe -luser32
//   build\host_test.exe 2026.10.11=<exe> 2026.09.25=<exe> 2026.10.19=<exe> none=<other file> ...
// none= expects the gate to refuse the file. With TAMPER=<writable copy of a supported exe> also
// flips one .text byte of it and expects refusal.
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>
#include "sai.h"

static int failed = 0;
static void check(const char* what, bool ok) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    failed += !ok;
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
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD n = 0;
    const bool ok = WriteFile(f, file.data(), DWORD(file.size()), &n, nullptr) && n == file.size();
    CloseHandle(f);
    return ok;
}

int wmain(int argc, wchar_t** argv) {
    using namespace sai;
    check("unknown hash refused", host_for_text(0x1234567890abcdefull) == nullptr);
    check("zero hash refused", host_for_text(0) == nullptr);
    const Host* h = host_for_text(0x11b4d4a5990e89d1ull);
    check("2026.10.11 entry present", h && !strcmp(h->name, "2026.10.11"));
    check("2026.10.11 addresses unchanged", h && h->sample == 0x1fde80 && h->apply_pick == 0x1f0180 && h->post == 0xb8a0 && h->run_operation == 0xe000 && h->selection_bounds == 0x11b760 &&
                                                h->set_fg_rgb == 0x195000 && h->fg_argb == 0x47a818 && h->current_tool == 0x498ef0 && h->edit_mode == 0x47a180);
    check("2026.10.11 command ids unchanged", h && h->command_id(0x20188) == 0x20188);
    const Host* old = host_for_text(0xa0e6c8f094b4711aull);
    check("2026.09.25 fit command", old && old->command_id(0x20188) == 0x20187);
    check("2026.09.25 undo command", old && old->command_id(0x200d5) == 0x200d4);
    check("2026.09.25 outside the shifted range", old && old->command_id(0x20100 + 0x100) == 0x20200);
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        const size_t eq = a.find(L'=');
        const std::wstring want = a.substr(0, eq), path = a.substr(eq + 1);
        char label[200];
        snprintf(label, sizeof label, "%ls", want.c_str());
        if (want == L"MALFORMED") {  // <path> is a scratch file. Small, so one field can point past its end
            uint64_t hash = 0;
            check("well formed small file hashes", write_tiny(path, 1, sizeof(IMAGE_OPTIONAL_HEADER64)) && text_hash(path.c_str(), &hash));
            check("section table past the end refused", write_tiny(path, 0xffff, sizeof(IMAGE_OPTIONAL_HEADER64)) && !text_hash(path.c_str(), &hash));
            check("optional header past the end refused", write_tiny(path, 1, 0xfff0) && !text_hash(path.c_str(), &hash));
            DeleteFileW(path.c_str());
            continue;
        }
        if (want == L"TAMPER") {
            HANDLE f = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            check("tamper copy opened", f != INVALID_HANDLE_VALUE);
            unsigned char b;
            DWORD n;
            SetFilePointer(f, 0x2000, nullptr, FILE_BEGIN);  // in .text in every build
            ReadFile(f, &b, 1, &n, nullptr);
            b ^= 0x40;
            SetFilePointer(f, 0x2000, nullptr, FILE_BEGIN);
            WriteFile(f, &b, 1, &n, nullptr);
            CloseHandle(f);
            uint64_t hash = 0;
            check("one changed .text byte refused", text_hash(path.c_str(), &hash) && !host_for_text(hash));
            continue;
        }
        uint64_t hash = 0;
        const bool read = text_hash(path.c_str(), &hash);
        const Host* got = read ? host_for_text(hash) : nullptr;
        if (want == L"none") {
            check("other file refused", !got);
        } else {
            char what[260];
            snprintf(what, sizeof what, "file selects %s", label);
            check(what, got && !strcmp(got->name, label));
        }
    }
    printf(failed ? "%d failed\n" : "all passed\n", failed);
    return failed != 0;
}
