#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdarg>
#include <vector>

#ifndef HOI4_OPTIMIZER_TEST
// Forward all 17 exports of version.dll to System32 version.dll
#pragma comment(linker, "/export:GetFileVersionInfoA=C:\\Windows\\System32\\version.GetFileVersionInfoA")
#pragma comment(linker, "/export:GetFileVersionInfoByHandle=C:\\Windows\\System32\\version.GetFileVersionInfoByHandle")
#pragma comment(linker, "/export:GetFileVersionInfoExA=C:\\Windows\\System32\\version.GetFileVersionInfoExA")
#pragma comment(linker, "/export:GetFileVersionInfoExW=C:\\Windows\\System32\\version.GetFileVersionInfoExW")
#pragma comment(linker, "/export:GetFileVersionInfoSizeA=C:\\Windows\\System32\\version.GetFileVersionInfoSizeA")
#pragma comment(linker, "/export:GetFileVersionInfoSizeExA=C:\\Windows\\System32\\version.GetFileVersionInfoSizeExA")
#pragma comment(linker, "/export:GetFileVersionInfoSizeExW=C:\\Windows\\System32\\version.GetFileVersionInfoSizeExW")
#pragma comment(linker, "/export:GetFileVersionInfoSizeW=C:\\Windows\\System32\\version.GetFileVersionInfoSizeW")
#pragma comment(linker, "/export:GetFileVersionInfoW=C:\\Windows\\System32\\version.GetFileVersionInfoW")
#pragma comment(linker, "/export:VerFindFileA=C:\\Windows\\System32\\version.VerFindFileA")
#pragma comment(linker, "/export:VerFindFileW=C:\\Windows\\System32\\version.VerFindFileW")
#pragma comment(linker, "/export:VerInstallFileA=C:\\Windows\\System32\\version.VerInstallFileA")
#pragma comment(linker, "/export:VerInstallFileW=C:\\Windows\\System32\\version.VerInstallFileW")
#pragma comment(linker, "/export:VerLanguageNameA=C:\\Windows\\System32\\version.VerLanguageNameA")
#pragma comment(linker, "/export:VerLanguageNameW=C:\\Windows\\System32\\version.VerLanguageNameW")
#pragma comment(linker, "/export:VerQueryValueA=C:\\Windows\\System32\\version.VerQueryValueA")
#pragma comment(linker, "/export:VerQueryValueW=C:\\Windows\\System32\\version.VerQueryValueW")
#endif

static constexpr const char* kOptimizerVersion = "2.0.0";
static constexpr LONG kMaxAffinityLogEntries = 32;

// Global Configuration
struct Config {
    bool enabled = true;
    bool bypassAffinity = true;
    int workerThreadCount = 0; // 0 = Auto (P-cores / max 8), <0 = Disabled, >0 = Manual [4..64]
    bool enableLog = true;
} g_Config;

static CRITICAL_SECTION g_LogLock;
static bool g_LogLockInitialized = false;
static HANDLE g_LogHandle = INVALID_HANDLE_VALUE;
static volatile LONG g_AffinityLogCount = 0;
static volatile LONG g_Initialized = 0;

static void LogRawLine(const char* line) {
    if (!g_Config.enableLog || g_LogHandle == INVALID_HANDLE_VALUE || !g_LogLockInitialized) return;
    EnterCriticalSection(&g_LogLock);
    if (g_LogHandle != INVALID_HANDLE_VALUE) {
        SYSTEMTIME st;
        GetLocalTime(&st);
        char prefix[32];
        int pLen = _snprintf_s(prefix, sizeof(prefix), _TRUNCATE,
            "[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        DWORD written = 0;
        if (pLen > 0) WriteFile(g_LogHandle, prefix, (DWORD)pLen, &written, nullptr);
        DWORD len = (DWORD)strlen(line);
        if (len > 0) WriteFile(g_LogHandle, line, len, &written, nullptr);
        WriteFile(g_LogHandle, "\r\n", 2, &written, nullptr);
    }
    LeaveCriticalSection(&g_LogLock);
}

static void Log(const char* format, ...) {
    if (!g_Config.enableLog || g_LogHandle == INVALID_HANDLE_VALUE || !g_LogLockInitialized) return;
    char buffer[1024];
    va_list args;
    va_start(args, format);
    int n = _vsnprintf_s(buffer, sizeof(buffer), _TRUNCATE, format, args);
    va_end(args);
    if (n >= 0) {
        LogRawLine(buffer);
    }
}

static void OpenLogFile(const wchar_t* logPath) {
    if (!g_Config.enableLog) return;
    g_LogHandle = CreateFileW(
        logPath,
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
}

static void CloseLogFile() {
    if (!g_LogLockInitialized) return;
    EnterCriticalSection(&g_LogLock);
    if (g_LogHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(g_LogHandle);
        g_LogHandle = INVALID_HANDLE_VALUE;
    }
    LeaveCriticalSection(&g_LogLock);
}

static bool IsHostHoi4() {
    wchar_t exePath[MAX_PATH] = {};
    DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;
    const wchar_t* basename = exePath;
    for (DWORD i = 0; i < len; ++i) {
        if (exePath[i] == L'\\' || exePath[i] == L'/') {
            basename = exePath + i + 1;
        }
    }
    return _wcsicmp(basename, L"hoi4.exe") == 0;
}

static bool GetHostDirectory(wchar_t* outDir, size_t outDirCount, wchar_t* outExePath, size_t outExeCount) {
    DWORD len = GetModuleFileNameW(nullptr, outExePath, (DWORD)outExeCount);
    if (len == 0 || len >= outExeCount) return false;
    wcscpy_s(outDir, outDirCount, outExePath);
    wchar_t* lastSlash = wcsrchr(outDir, L'\\');
    wchar_t* lastFwd = wcsrchr(outDir, L'/');
    if (lastFwd && (!lastSlash || lastFwd > lastSlash)) lastSlash = lastFwd;
    if (lastSlash) {
        *(lastSlash + 1) = L'\0';
    } else {
        outDir[0] = L'\0';
    }
    return true;
}

static char* TrimInPlace(char* s) {
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') ++s;
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' || s[len - 1] == '\r' || s[len - 1] == '\n')) {
        s[--len] = '\0';
    }
    return s;
}

static const char* kDefaultIniContent =
    "[Hoi4Optimizer]\r\n"
    "; 1 = Enable optimizer, 0 = Disable all hooks\r\n"
    "Enabled = 1\r\n"
    "\r\n"
    "; 1 = Bypass hardcoded per-core SetThreadAffinityMask pinning\r\n"
    "; Prevents E-Core / cross-CCD straggler stalls on hybrid Intel & AMD dual-CCD CPUs\r\n"
    "BypassAffinityPinning = 1\r\n"
    "\r\n"
    "; Target total task-scheduler threads (1 Main + N-1 Workers):\r\n"
    ";  0 = Auto (P-Cores on hybrid CPUs, clamped [4..16]; up to 8 on uniform CPUs)\r\n"
    ";  8 = Force 8 threads (Recommended for 8 P-Core CPUs & heavy mods like TFR/KR/MD)\r\n"
    "; -1 = Disabled (use game default)\r\n"
    "WorkerThreadCount = 0\r\n"
    "\r\n"
    "; 1 = Write diagnostic log to hoi4_optimizer.log, 0 = Disable logging\r\n"
    "EnableLog = 1\r\n";

// UTF-8-safe INI parser using Win32 CreateFileW/ReadFile (safe under loader lock)
static void LoadConfig(const wchar_t* iniPath) {
    HANDLE hFile = CreateFileW(iniPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        // Create default INI file if absent
        HANDLE hOut = CreateFileW(iniPath, GENERIC_WRITE, FILE_SHARE_READ,
            nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hOut != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(hOut, kDefaultIniContent, (DWORD)strlen(kDefaultIniContent), &written, nullptr);
            CloseHandle(hOut);
        }
        return;
    }

    LARGE_INTEGER fileSize = {};
    if (!GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart <= 0 || fileSize.QuadPart > 65536) {
        CloseHandle(hFile);
        return;
    }

    std::vector<char> data((size_t)fileSize.QuadPart + 1, '\0');
    DWORD bytesRead = 0;
    BOOL ok = ReadFile(hFile, data.data(), (DWORD)fileSize.QuadPart, &bytesRead, nullptr);
    CloseHandle(hFile);
    if (!ok || bytesRead == 0) return;
    data[bytesRead] = '\0';

    char* cursor = data.data();
    // Skip UTF-8 BOM if present
    if (bytesRead >= 3 &&
        (unsigned char)cursor[0] == 0xEF &&
        (unsigned char)cursor[1] == 0xBB &&
        (unsigned char)cursor[2] == 0xBF) {
        cursor += 3;
    }

    bool inTargetSection = true; // Allow keys before any section header as well
    while (*cursor) {
        char* lineStart = cursor;
        while (*cursor && *cursor != '\n') ++cursor;
        if (*cursor == '\n') {
            *cursor = '\0';
            ++cursor;
        }
        char* line = TrimInPlace(lineStart);
        if (*line == '\0' || *line == ';' || *line == '#') continue;

        if (*line == '[') {
            char* endBracket = strchr(line, ']');
            if (endBracket) {
                *endBracket = '\0';
                char* secName = TrimInPlace(line + 1);
                inTargetSection = (_stricmp(secName, "Hoi4Optimizer") == 0);
            }
            continue;
        }
        if (!inTargetSection) continue;

        char* eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char* key = TrimInPlace(line);
        char* val = TrimInPlace(eq + 1);
        // Strip inline comments after value
        for (char* p = val; *p; ++p) {
            if (*p == ';' || *p == '#') {
                *p = '\0';
                break;
            }
        }
        val = TrimInPlace(val);
        if (*val == '\0') continue;

        char* endPtr = nullptr;
        long parsed = strtol(val, &endPtr, 10);
        if (endPtr == val) continue;

        if (_stricmp(key, "Enabled") == 0) {
            g_Config.enabled = (parsed != 0);
        } else if (_stricmp(key, "BypassAffinityPinning") == 0) {
            g_Config.bypassAffinity = (parsed != 0);
        } else if (_stricmp(key, "WorkerThreadCount") == 0) {
            g_Config.workerThreadCount = (int)parsed;
        } else if (_stricmp(key, "EnableLog") == 0) {
            g_Config.enableLog = (parsed != 0);
        }
    }
}

// Topology Detection: Count physical cores & P-cores
struct CpuTopology {
    int logicalProcessors = 0;
    int physicalCores = 0;
    int performanceCores = 0;
    int efficiencyCores = 0;
    bool isHybrid = false;
};

static CpuTopology DetectCpuTopology() {
    CpuTopology topo = {};
    SYSTEM_INFO si = {};
    GetNativeSystemInfo(&si);
    topo.logicalProcessors = (int)si.dwNumberOfProcessors;

    DWORD length = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &length);
    if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && length > 0) {
        std::vector<uint8_t> buffer(length);
        if (GetLogicalProcessorInformationEx(
                RelationProcessorCore,
                reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()),
                &length)) {
            uint8_t* ptr = buffer.data();
            uint8_t* end = buffer.data() + length;
            while (ptr < end) {
                auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(ptr);
                if (info->Size == 0) break;
                if (info->Relationship == RelationProcessorCore) {
                    topo.physicalCores++;
                    if (info->Processor.EfficiencyClass > 0) {
                        topo.performanceCores++;
                    } else {
                        topo.efficiencyCores++;
                    }
                }
                ptr += info->Size;
            }
        }
    }

    if (topo.physicalCores <= 0) {
        topo.physicalCores = topo.logicalProcessors > 0 ? topo.logicalProcessors : 4;
    }

    if (topo.performanceCores > 0 && topo.efficiencyCores > 0) {
        topo.isHybrid = true;
    } else {
        topo.performanceCores = topo.physicalCores;
        topo.efficiencyCores = 0;
    }

    return topo;
}

static int ComputeTargetThreads(const CpuTopology& topo, int configured) {
    if (configured < 0) return -1; // Disabled
    if (configured > 0) {
        if (configured < 4) return 4;
        if (configured > 64) return 64;
        return configured;
    }
    // Auto mode (configured == 0)
    int target = 8;
    if (topo.isHybrid) {
        target = topo.performanceCores;
        if (target < 4) target = 4;
        if (target > 16) target = 16;
    } else {
        target = topo.physicalCores;
        if (target < 4) target = 4;
        if (target > 8) target = 8;
    }
    return target;
}

// Validate PE32+ header and return NT headers pointer
static IMAGE_NT_HEADERS64* GetNtHeaders64(uintptr_t baseAddress) {
    if (!baseAddress) return nullptr;
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(baseAddress);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(baseAddress + (uintptr_t)dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;
    if (nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return nullptr;
    return nt;
}

// Dynamic PE Import Address Table resolution
static uintptr_t* FindIATSlot(uintptr_t baseAddress, const char* targetDll, const char* targetFunc) {
    IMAGE_NT_HEADERS64* nt = GetNtHeaders64(baseAddress);
    if (!nt) return nullptr;

    const auto& importDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (importDir.VirtualAddress == 0 || importDir.Size < sizeof(IMAGE_IMPORT_DESCRIPTOR)) return nullptr;

    DWORD imageSize = nt->OptionalHeader.SizeOfImage;
    if (importDir.VirtualAddress >= imageSize) return nullptr;

    auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(baseAddress + importDir.VirtualAddress);
    while (desc->Name != 0 && desc->FirstThunk != 0) {
        if (desc->Name < imageSize) {
            const char* dllName = reinterpret_cast<const char*>(baseAddress + desc->Name);
            if (_stricmp(dllName, targetDll) == 0) {
                DWORD lookupRva = desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk;
                DWORD iatRva = desc->FirstThunk;
                if (lookupRva >= imageSize || iatRva >= imageSize) return nullptr;

                auto* lookupThunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(baseAddress + lookupRva);
                auto* iatThunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(baseAddress + iatRva);
                while (lookupThunk->u1.AddressOfData != 0) {
                    if (!IMAGE_SNAP_BY_ORDINAL64(lookupThunk->u1.Ordinal)) {
                        DWORD nameRva = (DWORD)(lookupThunk->u1.AddressOfData & 0xFFFFFFFFULL);
                        if (nameRva < imageSize) {
                            auto* byName = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(baseAddress + nameRva);
                            if (strcmp(reinterpret_cast<const char*>(byName->Name), targetFunc) == 0) {
                                return reinterpret_cast<uintptr_t*>(&iatThunk->u1.Function);
                            }
                        }
                    }
                    ++lookupThunk;
                    ++iatThunk;
                }
            }
        }
        ++desc;
    }
    return nullptr;
}

static bool MatchPattern(const uint8_t* data, const uint8_t* pattern, const char* mask, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        if (mask[i] != '?' && data[i] != pattern[i]) return false;
    }
    return true;
}

static bool FindBytesInSection(
    const uint8_t* start,
    size_t size,
    const uint8_t* needle,
    size_t needleLen,
    std::vector<size_t>& outOffsets) {
    if (size < needleLen || needleLen == 0) return false;
    size_t limit = size - needleLen;
    for (size_t i = 0; i <= limit; ++i) {
        if (start[i] == needle[0] && memcmp(start + i, needle, needleLen) == 0) {
            outOffsets.push_back(i);
        }
    }
    return !outOffsets.empty();
}

// Dynamic AOB scan for Core Count Evaluator:
//   sub rsp, 28h                  (48 83 EC 28)
//   call GetLogicalProcessorCount (E8 ?? ?? ?? ??)
//   mov ecx, 4                    (B9 04 00 00 00)
//   cmp eax, ecx                  (3B C1)
//   cmovb eax, ecx                (0F 42 C1)
//   add rsp, 28h                  (48 83 C4 28)
//   ret                           (C3)
static uintptr_t FindCoreCountEvaluator(uintptr_t baseAddress, size_t* outMatchCount = nullptr) {
    if (outMatchCount) *outMatchCount = 0;
    IMAGE_NT_HEADERS64* nt = GetNtHeaders64(baseAddress);
    if (!nt) return 0;

    static const uint8_t kPattern[] = {
        0x48, 0x83, 0xEC, 0x28,
        0xE8, 0x00, 0x00, 0x00, 0x00,
        0xB9, 0x04, 0x00, 0x00, 0x00,
        0x3B, 0xC1,
        0x0F, 0x42, 0xC1,
        0x48, 0x83, 0xC4, 0x28,
        0xC3
    };
    static const char kMask[] = "xxxxx????xxxxxxxxxxxxxxx";
    constexpr size_t kPatLen = sizeof(kPattern);

    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    WORD numSections = nt->FileHeader.NumberOfSections;

    std::vector<uintptr_t> matches;
    for (WORD s = 0; s < numSections; ++s) {
        if ((sec[s].Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) continue;
        DWORD secSize = sec[s].Misc.VirtualSize ? sec[s].Misc.VirtualSize : sec[s].SizeOfRawData;
        if (secSize < kPatLen) continue;
        const uint8_t* start = reinterpret_cast<const uint8_t*>(baseAddress + sec[s].VirtualAddress);
        size_t limit = secSize - kPatLen;
        for (size_t i = 0; i <= limit; ++i) {
            if (MatchPattern(start + i, kPattern, kMask, kPatLen)) {
                matches.push_back(reinterpret_cast<uintptr_t>(start + i));
            }
        }
    }

    if (outMatchCount) *outMatchCount = matches.size();
    if (matches.size() == 1) return matches[0];
    if (matches.empty()) return 0;

    // Disambiguate multiple matches via call-site proximity to "Spawning %d worker threads"
    static const char kAnchorStr[] = "Spawning %d worker threads";
    constexpr size_t kAnchorLen = sizeof(kAnchorStr) - 1;
    std::vector<uintptr_t> anchorVAs;

    for (WORD s = 0; s < numSections; ++s) {
        if ((sec[s].Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0) continue;
        if ((sec[s].Characteristics & IMAGE_SCN_MEM_READ) == 0) continue;
        DWORD secSize = sec[s].Misc.VirtualSize ? sec[s].Misc.VirtualSize : sec[s].SizeOfRawData;
        if (secSize < kAnchorLen) continue;
        const uint8_t* start = reinterpret_cast<const uint8_t*>(baseAddress + sec[s].VirtualAddress);
        std::vector<size_t> offs;
        if (FindBytesInSection(start, secSize, reinterpret_cast<const uint8_t*>(kAnchorStr), kAnchorLen, offs)) {
            for (size_t o : offs) {
                anchorVAs.push_back(reinterpret_cast<uintptr_t>(start + o));
            }
        }
    }

    if (anchorVAs.empty()) return 0;

    std::vector<uintptr_t> confirmed;
    for (WORD s = 0; s < numSections; ++s) {
        if ((sec[s].Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) continue;
        DWORD secSize = sec[s].Misc.VirtualSize ? sec[s].Misc.VirtualSize : sec[s].SizeOfRawData;
        if (secSize < 7) continue;
        const uint8_t* start = reinterpret_cast<const uint8_t*>(baseAddress + sec[s].VirtualAddress);
        for (size_t i = 0; i + 7 <= secSize; ++i) {
            // Match LEA reg, [rip + disp32] (48/4C 8D modrm disp32 where (modrm & 0xC7) == 0x05)
            if ((start[i] == 0x48 || start[i] == 0x4C) && start[i + 1] == 0x8D && (start[i + 2] & 0xC7) == 0x05) {
                int32_t disp = 0;
                memcpy(&disp, start + i + 3, sizeof(disp));
                uintptr_t instrVA = reinterpret_cast<uintptr_t>(start + i);
                uintptr_t targetVA = (uintptr_t)((intptr_t)(instrVA + 7) + (intptr_t)disp);
                bool isAnchorRef = false;
                for (uintptr_t a : anchorVAs) {
                    if (targetVA == a) {
                        isAnchorRef = true;
                        break;
                    }
                }
                if (!isAnchorRef) continue;

                // Search up to 128 bytes preceding this LEA for E8 rel32 calling one of our candidate matches
                size_t scanStart = (i > 128) ? (i - 128) : 0;
                for (size_t j = scanStart; j + 5 <= i; ++j) {
                    if (start[j] == 0xE8) {
                        int32_t rel = 0;
                        memcpy(&rel, start + j + 1, sizeof(rel));
                        uintptr_t callVA = reinterpret_cast<uintptr_t>(start + j);
                        uintptr_t calleeVA = (uintptr_t)((intptr_t)(callVA + 5) + (intptr_t)rel);
                        for (uintptr_t cand : matches) {
                            if (calleeVA == cand) {
                                bool seen = false;
                                for (uintptr_t c : confirmed) {
                                    if (c == cand) { seen = true; break; }
                                }
                                if (!seen) confirmed.push_back(cand);
                            }
                        }
                    }
                }
            }
        }
    }

    return (confirmed.size() == 1) ? confirmed[0] : 0;
}

// Original API pointer
typedef DWORD_PTR(WINAPI* PFN_SetThreadAffinityMask)(HANDLE hThread, DWORD_PTR dwThreadAffinityMask);
static PFN_SetThreadAffinityMask g_Original_SetThreadAffinityMask = nullptr;

// Hooked SetThreadAffinityMask
static DWORD_PTR WINAPI Hooked_SetThreadAffinityMask(HANDLE hThread, DWORD_PTR dwThreadAffinityMask) {
    if (g_Config.bypassAffinity) {
        LONG count = InterlockedIncrement(&g_AffinityLogCount);
        if (count <= kMaxAffinityLogEntries) {
            Log("[AffinityHook] Intercepted SetThreadAffinityMask (Thread: 0x%p, Mask: 0x%llX) -> BYPASSED.",
                hThread, (unsigned long long)dwThreadAffinityMask);
        } else if (count == kMaxAffinityLogEntries + 1) {
            Log("[AffinityHook] Reached %ld log entries; further affinity interceptions will be silenced.",
                kMaxAffinityLogEntries);
        }
        return dwThreadAffinityMask ? dwThreadAffinityMask : (DWORD_PTR)1;
    }
    if (g_Original_SetThreadAffinityMask) {
        return g_Original_SetThreadAffinityMask(hThread, dwThreadAffinityMask);
    }
    return SetThreadAffinityMask(hThread, dwThreadAffinityMask);
}

static bool PatchMemory(uintptr_t targetAddress, const uint8_t* patchBytes, size_t size) {
    DWORD oldProtect = 0;
    if (!VirtualProtect(reinterpret_cast<LPVOID>(targetAddress), size, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        return false;
    }
    memcpy(reinterpret_cast<LPVOID>(targetAddress), patchBytes, size);
    DWORD dummy = 0;
    VirtualProtect(reinterpret_cast<LPVOID>(targetAddress), size, oldProtect, &dummy);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(targetAddress), size);
    return true;
}

static void ApplyOptimizations() {
    if (InterlockedCompareExchange(&g_Initialized, 1, 0) != 0) return;

    wchar_t exePath[MAX_PATH] = {};
    wchar_t gameDir[MAX_PATH] = {};
    if (!GetHostDirectory(gameDir, MAX_PATH, exePath, MAX_PATH)) return;

    wchar_t iniPath[MAX_PATH] = {};
    wchar_t logPath[MAX_PATH] = {};
    _snwprintf_s(iniPath, MAX_PATH, _TRUNCATE, L"%shoi4_optimizer.ini", gameDir);
    _snwprintf_s(logPath, MAX_PATH, _TRUNCATE, L"%shoi4_optimizer.log", gameDir);

    LoadConfig(iniPath);
    if (g_Config.enableLog) {
        OpenLogFile(logPath);
    }

    Log("=== Hearts of Iron IV REA-Guided CPU & Thread Optimizer v%s ===", kOptimizerVersion);
    Log("Host Binary: %ls", exePath);

    if (!g_Config.enabled) {
        Log("[INFO] Optimizer disabled via hoi4_optimizer.ini. No hooks applied.");
        return;
    }

    uintptr_t baseAddress = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    Log("Image Base Address: 0x%p", reinterpret_cast<void*>(baseAddress));

    if (!GetNtHeaders64(baseAddress)) {
        Log("[ERROR] Host PE32+ header validation failed. Aborting safely.");
        return;
    }

    // 1. Detect CPU Topology
    CpuTopology topo = DetectCpuTopology();
    Log("CPU Topology Detected:");
    Log("  - Logical Processors : %d", topo.logicalProcessors);
    Log("  - Physical Cores     : %d", topo.physicalCores);
    if (topo.isHybrid) {
        Log("  - Hybrid Architecture: YES (P-Cores: %d, E-Cores: %d)", topo.performanceCores, topo.efficiencyCores);
    } else {
        Log("  - Uniform Architecture: %d Physical Cores", topo.physicalCores);
    }

    // 2. Dynamic IAT Hook: KERNEL32.dll!SetThreadAffinityMask
    if (g_Config.bypassAffinity) {
        uintptr_t* iatSlot = FindIATSlot(baseAddress, "KERNEL32.dll", "SetThreadAffinityMask");
        if (iatSlot) {
            DWORD oldProtect = 0;
            if (VirtualProtect(iatSlot, sizeof(uintptr_t), PAGE_READWRITE, &oldProtect)) {
                g_Original_SetThreadAffinityMask = reinterpret_cast<PFN_SetThreadAffinityMask>(*iatSlot);
                *iatSlot = reinterpret_cast<uintptr_t>(&Hooked_SetThreadAffinityMask);
                DWORD dummy = 0;
                VirtualProtect(iatSlot, sizeof(uintptr_t), oldProtect, &dummy);
                Log("[SUCCESS] Hooked KERNEL32.dll!SetThreadAffinityMask dynamically (IAT RVA: 0x%llX).",
                    (unsigned long long)(reinterpret_cast<uintptr_t>(iatSlot) - baseAddress));
            } else {
                Log("[ERROR] VirtualProtect failed on SetThreadAffinityMask IAT slot (err=%lu).", GetLastError());
            }
        } else {
            Log("[WARNING] SetThreadAffinityMask not found in KERNEL32.dll IAT; skipped affinity hook.");
        }
    } else {
        Log("[INFO] Affinity bypass disabled via configuration.");
    }

    // 3. Dynamic AOB Patch: Core Count Evaluator
    int targetThreads = ComputeTargetThreads(topo, g_Config.workerThreadCount);
    if (targetThreads > 0) {
        size_t matchCount = 0;
        uintptr_t coreClampFn = FindCoreCountEvaluator(baseAddress, &matchCount);
        if (coreClampFn != 0) {
            // mov eax, targetThreads; ret
            uint8_t patchCode[6];
            patchCode[0] = 0xB8;
            memcpy(&patchCode[1], &targetThreads, sizeof(uint32_t));
            patchCode[5] = 0xC3;

            if (PatchMemory(coreClampFn, patchCode, sizeof(patchCode))) {
                Log("[SUCCESS] Patched Core Count Evaluator dynamically (RVA: 0x%llX, matches: %zu) -> %d Threads (1 Main + %d Workers).",
                    (unsigned long long)(coreClampFn - baseAddress), matchCount, targetThreads, targetThreads - 1);
            } else {
                Log("[ERROR] Failed to patch Core Count Evaluator at RVA 0x%llX (err=%lu).",
                    (unsigned long long)(coreClampFn - baseAddress), GetLastError());
            }
        } else {
            Log("[WARNING] Core Count Evaluator AOB did not resolve uniquely (raw matches: %zu); skipped patch safely.",
                matchCount);
        }
    } else {
        Log("[INFO] Thread pool override disabled (using game default).");
    }

    Log("[INIT COMPLETE] Optimizer v%s active (synchronous DllMain attach).", kOptimizerVersion);
}

#ifndef HOI4_OPTIMIZER_TEST
BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID /*lpReserved*/) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        if (!IsHostHoi4()) {
            return TRUE;
        }
        InitializeCriticalSection(&g_LogLock);
        g_LogLockInitialized = true;
        ApplyOptimizations();
    } else if (ul_reason_for_call == DLL_PROCESS_DETACH) {
        if (g_LogLockInitialized) {
            CloseLogFile();
            DeleteCriticalSection(&g_LogLock);
            g_LogLockInitialized = false;
        }
    }
    return TRUE;
}
#endif
