"""Read SAI2's System ID (what 其他 → 系统 ID shows) from running sai2.exe processes, read-only.

The 2026.10.11 build keeps it as a uint32 at exe+0x4a0ce8 and shows it as %08X
(dialog 0x7f050). Nothing is written to or sent to the processes.
"""
import ctypes
import ctypes.wintypes as wt

RVA_SYSTEM_ID = 0x4a0ce8
k32 = ctypes.WinDLL('kernel32', use_last_error=True)
psapi = ctypes.WinDLL('psapi')
k32.OpenProcess.restype = wt.HANDLE


def processes():
    pids = (wt.DWORD * 4096)()
    got = wt.DWORD()
    psapi.EnumProcesses(pids, ctypes.sizeof(pids), ctypes.byref(got))
    for pid in pids[:got.value // 4]:
        h = k32.OpenProcess(0x0410, False, pid)  # QUERY_INFORMATION | VM_READ
        if not h:
            continue
        buf = ctypes.create_unicode_buffer(32768)
        size = wt.DWORD(len(buf))
        if k32.QueryFullProcessImageNameW(h, 0, buf, ctypes.byref(size)) and buf.value.lower().endswith('\\sai2.exe'):
            mod = (wt.HMODULE * 1)()
            need = wt.DWORD()
            psapi.EnumProcessModules(h, mod, ctypes.sizeof(mod), ctypes.byref(need))  # first module = the exe
            value = wt.DWORD()
            read = ctypes.c_size_t()
            ok = k32.ReadProcessMemory(h, ctypes.c_void_p((mod[0] or 0) + RVA_SYSTEM_ID), ctypes.byref(value), 4, ctypes.byref(read))
            yield pid, buf.value, hex(mod[0] or 0), (f'{value.value:08X}' if ok and read.value == 4 else 'unreadable')
        k32.CloseHandle(h)


for pid, path, base, sysid in processes():
    print(f'pid={pid} base={base} id={sysid} path={path}')
