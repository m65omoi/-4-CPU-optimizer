import ctypes
from ctypes import wintypes
import re
import struct
import sys

kernel32 = ctypes.windll.kernel32

PROCESS_VM_READ = 0x0010
PROCESS_VM_WRITE = 0x0020
PROCESS_VM_OPERATION = 0x0008
PROCESS_QUERY_INFORMATION = 0x0400
PROCESS_ACCESS = PROCESS_VM_READ | PROCESS_VM_WRITE | PROCESS_VM_OPERATION | PROCESS_QUERY_INFORMATION

# Signature for HOI4 Core Count Evaluator:
#   48 83 EC 28           sub rsp, 28h
#   E8 ?? ?? ?? ??        call GetLogicalProcessorCount
#   B9 04 00 00 00        mov ecx, 4
#   3B C1                 cmp eax, ecx
#   0F 42 C1              cmovb eax, ecx
#   48 83 C4 28           add rsp, 28h
#   C3                    ret
CORE_CLAMP_REGEX = re.compile(
    rb"\x48\x83\xec\x28\xe8.{4}\xb9\x04\x00\x00\x00\x3b\xc1\x0f\x42\xc1\x48\x83\xc4\x28\xc3",
    re.DOTALL,
)
ANCHOR_STRING = b"Spawning %d worker threads"
IMAGE_SCN_MEM_EXECUTE = 0x20000000
IMAGE_SCN_MEM_READ = 0x40000000


def get_hoi4_pid_and_base():
    TH32CS_SNAPPROCESS = 0x00000002
    TH32CS_SNAPMODULE = 0x00000008
    TH32CS_SNAPMODULE32 = 0x00000010

    class PROCESSENTRY32W(ctypes.Structure):
        _fields_ = [
            ("dwSize", wintypes.DWORD),
            ("cntUsage", wintypes.DWORD),
            ("th32ProcessID", wintypes.DWORD),
            ("th32DefaultHeapID", ctypes.c_size_t),
            ("th32ModuleID", wintypes.DWORD),
            ("cntThreads", wintypes.DWORD),
            ("th32ParentProcessID", wintypes.DWORD),
            ("pcPriClassBase", wintypes.LONG),
            ("dwFlags", wintypes.DWORD),
            ("szExeFile", wintypes.WCHAR * wintypes.MAX_PATH),
        ]

    class MODULEENTRY32W(ctypes.Structure):
        _fields_ = [
            ("dwSize", wintypes.DWORD),
            ("th32ModuleID", wintypes.DWORD),
            ("th32ProcessID", wintypes.DWORD),
            ("GlblcntUsage", wintypes.DWORD),
            ("ProccntUsage", wintypes.DWORD),
            ("modBaseAddr", ctypes.c_void_p),
            ("modBaseSize", wintypes.DWORD),
            ("hModule", wintypes.HMODULE),
            ("szModule", wintypes.WCHAR * 256),
            ("szExePath", wintypes.WCHAR * wintypes.MAX_PATH),
        ]

    snap = kernel32.CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)
    pe = PROCESSENTRY32W()
    pe.dwSize = ctypes.sizeof(PROCESSENTRY32W)

    target_pid = None
    if kernel32.Process32FirstW(snap, ctypes.byref(pe)):
        while True:
            if pe.szExeFile.lower() == "hoi4.exe":
                target_pid = pe.th32ProcessID
                break
            if not kernel32.Process32NextW(snap, ctypes.byref(pe)):
                break
    kernel32.CloseHandle(snap)

    if not target_pid:
        return None, None

    mod_snap = kernel32.CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, target_pid)
    me = MODULEENTRY32W()
    me.dwSize = ctypes.sizeof(MODULEENTRY32W)
    base_addr = None
    if kernel32.Module32FirstW(mod_snap, ctypes.byref(me)):
        while True:
            if me.szModule.lower() == "hoi4.exe":
                base_addr = me.modBaseAddr
                break
            if not kernel32.Module32NextW(mod_snap, ctypes.byref(me)):
                break
    kernel32.CloseHandle(mod_snap)
    return target_pid, base_addr


def read_memory(h_proc, addr, size):
    buf = ctypes.create_string_buffer(size)
    bytes_read = ctypes.c_size_t(0)
    ok = kernel32.ReadProcessMemory(h_proc, ctypes.c_void_p(addr), buf, size, ctypes.byref(bytes_read))
    if not ok or bytes_read.value == 0:
        return b""
    return buf.raw[: bytes_read.value]


def parse_pe_sections(h_proc, base):
    hdr = read_memory(h_proc, base, 0x1000)
    if len(hdr) < 0x100 or hdr[:2] != b"MZ":
        raise RuntimeError("Invalid DOS header in hoi4.exe")

    e_lfanew = struct.unpack_from("<I", hdr, 0x3C)[0]
    if e_lfanew + 0x18 >= len(hdr) or hdr[e_lfanew : e_lfanew + 4] != b"PE\x00\x00":
        raise RuntimeError("Invalid PE signature in hoi4.exe")

    num_sections = struct.unpack_from("<H", hdr, e_lfanew + 6)[0]
    opt_hdr_size = struct.unpack_from("<H", hdr, e_lfanew + 20)[0]
    opt_magic = struct.unpack_from("<H", hdr, e_lfanew + 24)[0]
    if opt_magic != 0x20B:
        raise RuntimeError("Expected PE32+ (64-bit) hoi4.exe")

    sec_off = e_lfanew + 24 + opt_hdr_size
    sections = []
    for i in range(num_sections):
        off = sec_off + i * 40
        if off + 40 > len(hdr):
            break
        raw_name, vsize, vrva, raw_size, _, _, _, _, _, chars = struct.unpack_from("<8sIIIIIIHHI", hdr, off)
        name = raw_name.rstrip(b"\x00").decode("latin-1", errors="ignore")
        size = vsize if vsize else raw_size
        sections.append((name, vrva, size, chars))
    return sections


def scan_section_regex(h_proc, base, vrva, vsize, regex, chunk_size=1024 * 1024, overlap=32):
    matches = []
    offset = 0
    while offset < vsize:
        to_read = min(chunk_size, vsize - offset)
        data = read_memory(h_proc, base + vrva + offset, to_read)
        if not data:
            offset += to_read
            continue
        for m in regex.finditer(data):
            rva = vrva + offset + m.start()
            if not matches or matches[-1] != rva:
                matches.append(rva)
        if offset + to_read >= vsize:
            break
        offset += max(1, to_read - overlap)
    return sorted(set(matches))


def find_core_clamp_rva(h_proc, base):
    sections = parse_pe_sections(h_proc, base)
    candidates = []
    for name, vrva, vsize, chars in sections:
        if chars & IMAGE_SCN_MEM_EXECUTE:
            candidates.extend(scan_section_regex(h_proc, base, vrva, vsize, CORE_CLAMP_REGEX))
    candidates = sorted(set(candidates))
    if len(candidates) == 1:
        return candidates[0], len(candidates)
    if not candidates:
        return None, 0

    # Disambiguate using "Spawning %d worker threads" string reference
    anchor_rvas = []
    anchor_re = re.compile(re.escape(ANCHOR_STRING))
    for name, vrva, vsize, chars in sections:
        if (chars & IMAGE_SCN_MEM_READ) and not (chars & IMAGE_SCN_MEM_EXECUTE):
            anchor_rvas.extend(scan_section_regex(h_proc, base, vrva, vsize, anchor_re, overlap=64))
    if not anchor_rvas:
        return None, len(candidates)

    anchor_set = set(anchor_rvas)
    cand_set = set(candidates)
    confirmed = set()
    chunk_size = 1024 * 1024
    overlap = 256
    for name, vrva, vsize, chars in sections:
        if not (chars & IMAGE_SCN_MEM_EXECUTE):
            continue
        offset = 0
        while offset < vsize:
            to_read = min(chunk_size, vsize - offset)
            data = read_memory(h_proc, base + vrva + offset, to_read)
            if not data:
                offset += to_read
                continue
            for i in range(len(data) - 7):
                if data[i] in (0x48, 0x4C) and data[i + 1] == 0x8D and (data[i + 2] & 0xC7) == 0x05:
                    disp = struct.unpack_from("<i", data, i + 3)[0]
                    lea_rva = vrva + offset + i
                    if lea_rva + 7 + disp in anchor_set:
                        scan_start = max(0, i - 128)
                        for j in range(scan_start, i - 4):
                            if data[j] == 0xE8:
                                rel = struct.unpack_from("<i", data, j + 1)[0]
                                callee_rva = vrva + offset + j + 5 + rel
                                if callee_rva in cand_set:
                                    confirmed.add(callee_rva)
            if offset + to_read >= vsize:
                break
            offset += max(1, to_read - overlap)

    if len(confirmed) == 1:
        return next(iter(confirmed)), len(candidates)
    return None, len(candidates)


def patch_hoi4(target_threads=8):
    target_threads = max(4, min(64, int(target_threads)))
    print("=" * 64)
    print("  HOI4 REA-Guided Memory Patcher v2.0.0 (Dynamic AOB, Zero Disk)")
    print("=" * 64)
    print("Searching for running hoi4.exe process...")
    pid, base = get_hoi4_pid_and_base()
    if not pid:
        print("[!] hoi4.exe is not currently running. Launch the game first, then run this script.")
        return 1

    print(f"[+] Found hoi4.exe (PID: {pid}) Base Address: {hex(base)}")
    h_proc = kernel32.OpenProcess(PROCESS_ACCESS, False, pid)
    if not h_proc:
        print(f"[-] Failed to open process (error code: {kernel32.GetLastError()}). Try running as Administrator.")
        return 1

    try:
        rva, match_count = find_core_clamp_rva(h_proc, base)
        if rva is None:
            print(f"[!] Could not uniquely locate Core Count Evaluator (raw AOB matches: {match_count}). Aborting safely.")
            return 1

        target_fn = base + rva
        print(f"[+] Located Core Count Evaluator dynamically at RVA {hex(rva)} (VA {hex(target_fn)}, matches: {match_count})")

        # Patch: mov eax, target_threads; ret (B8 <imm32> C3)
        patch = bytearray([0xB8, 0, 0, 0, 0, 0xC3])
        patch[1:5] = target_threads.to_bytes(4, "little")

        old_protect = wintypes.DWORD(0)
        PAGE_EXECUTE_READWRITE = 0x40
        if kernel32.VirtualProtectEx(h_proc, ctypes.c_void_p(target_fn), len(patch), PAGE_EXECUTE_READWRITE, ctypes.byref(old_protect)):
            bytes_written = ctypes.c_size_t(0)
            ok = kernel32.WriteProcessMemory(
                h_proc,
                ctypes.c_void_p(target_fn),
                (ctypes.c_uint8 * len(patch))(*patch),
                len(patch),
                ctypes.byref(bytes_written),
            )
            dummy = wintypes.DWORD(0)
            kernel32.VirtualProtectEx(h_proc, ctypes.c_void_p(target_fn), len(patch), old_protect, ctypes.byref(dummy))
            kernel32.FlushInstructionCache(h_proc, ctypes.c_void_p(target_fn), len(patch))
            if ok and bytes_written.value == len(patch):
                print(f"[SUCCESS] Patched Core Count Evaluator -> {target_threads} Threads (1 Main + {target_threads - 1} Workers).")
                return 0
            print(f"[-] WriteProcessMemory failed (err={kernel32.GetLastError()}).")
            return 1

        print(f"[-] VirtualProtectEx failed (err={kernel32.GetLastError()}).")
        return 1
    finally:
        kernel32.CloseHandle(h_proc)


if __name__ == "__main__":
    threads = 8
    if len(sys.argv) > 1:
        try:
            threads = int(sys.argv[1])
        except ValueError:
            print(f"[!] Invalid thread count '{sys.argv[1]}', using default 8.")
    sys.exit(patch_hoi4(threads))
