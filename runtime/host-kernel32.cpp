// KERNEL32 for the translated code. Pointers arrive as 32-bit guest addresses.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "guest-runtime.h"
#include "host-settings.h"

#include <cctype>
#include <cstdio>
#include <filesystem>
#include <map>
#include <mutex>
#include <unordered_map>

using namespace guest;

namespace {

// Kernel handles fit in 32 bits with sign extension.
HANDLE H(uint32_t v) { return reinterpret_cast<HANDLE>(static_cast<intptr_t>(static_cast<int32_t>(v))); }
uint32_t G(HANDLE h) { return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(h)); }
template <class T> T* P(uint32_t a) { return a ? reinterpret_cast<T*>(Ptr(a)) : nullptr; }
const char* S(uint32_t a) { return a ? reinterpret_cast<const char*>(Ptr(a)) : nullptr; }

std::string Narrow(const std::wstring& w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_ACP, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_ACP, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

// Emulated modules: the game image and the system DLLs it queries.
constexpr uint32_t kFakeModuleBase = 0x7E000000u;
std::mutex g_moduleLock;
std::vector<std::string> g_modules; // index -> lowercase name

std::string LowerName(std::string s)
{
    for (auto& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (s.find('.') == std::string::npos) s += ".dll";
    return s;
}

uint32_t ModuleHandle(const std::string& name)
{
    std::lock_guard lock(g_moduleLock);
    const auto lower = LowerName(name);
    for (size_t i = 0; i < g_modules.size(); ++i) if (g_modules[i] == lower) return kFakeModuleBase + static_cast<uint32_t>(i) * 0x10000;
    g_modules.push_back(lower);
    return kFakeModuleBase + static_cast<uint32_t>(g_modules.size() - 1) * 0x10000;
}

std::string ModuleName(uint32_t handle)
{
    std::lock_guard lock(g_moduleLock);
    if (handle < kFakeModuleBase) return {};
    const size_t i = (handle - kFakeModuleBase) / 0x10000;
    return i < g_modules.size() ? g_modules[i] : std::string{};
}

// Critical sections: the guest reserves 24 bytes; the host keeps the real structure.
std::mutex g_csLock;
std::unordered_map<uint32_t, CRITICAL_SECTION*> g_sections;

CRITICAL_SECTION* Section(uint32_t address)
{
    std::lock_guard lock(g_csLock);
    auto& cs = g_sections[address];
    if (!cs) {
        cs = new CRITICAL_SECTION;
        InitializeCriticalSection(cs);
    }
    return cs;
}

uint32_t g_commandLineA = 0;
uint32_t g_commandLineW = 0;
uint32_t g_environment = 0;

std::string CommandLine()
{
    return "\"" + Narrow(ExecutablePath()) + "\"";
}

} // namespace

// ---------------------------------------------------------------- process and modules

HOST_IMPORT("KERNEL32.dll", GetModuleHandleA)
{
    const uint32_t name = Arg(c, 0);
    Return(c, name ? ModuleHandle(ReadString(name)) : kImageBase, 1);
}

HOST_IMPORT("KERNEL32.dll", LoadLibraryA)
{
    Return(c, ModuleHandle(ReadString(Arg(c, 0))), 1);
}

HOST_IMPORT("KERNEL32.dll", GetProcAddress)
{
    const uint32_t module = Arg(c, 0);
    const uint32_t name = Arg(c, 1);
    std::string dll = module == kImageBase ? std::string("dc.exe") : ModuleName(module);
    std::string symbol = name < 0x10000 ? "#" + std::to_string(name) : ReadString(name);
    Log("GetProcAddress(%s, %s)\n", dll.c_str(), symbol.c_str());
    Return(c, dll.empty() ? 0 : ImportAddress(dll, symbol), 2);
}

HOST_IMPORT("KERNEL32.dll", GetModuleFileNameA)
{
    const std::string path = Narrow(ExecutablePath());
    const uint32_t size = Arg(c, 2);
    WriteString(Arg(c, 1), path, size);
    Return(c, static_cast<uint32_t>(std::min<size_t>(path.size(), size ? size - 1 : 0)), 3);
}

HOST_IMPORT("KERNEL32.dll", GetModuleFileNameW)
{
    const std::wstring& path = ExecutablePath();
    const uint32_t buffer = Arg(c, 1), size = Arg(c, 2);
    const uint32_t n = std::min<uint32_t>(static_cast<uint32_t>(path.size()), size ? size - 1 : 0);
    std::memcpy(Ptr(buffer), path.c_str(), n * 2);
    Wr16(buffer + n * 2, 0);
    Return(c, n, 3);
}

HOST_IMPORT("KERNEL32.dll", GetCommandLineA)
{
    if (!g_commandLineA) g_commandLineA = GuestString(CommandLine());
    Return(c, g_commandLineA, 0);
}

HOST_IMPORT("KERNEL32.dll", GetCommandLineW)
{
    if (!g_commandLineW) {
        const std::wstring w = L"\"" + ExecutablePath() + L"\"";
        g_commandLineW = GuestAlloc(static_cast<uint32_t>((w.size() + 1) * 2), 4);
        std::memcpy(Ptr(g_commandLineW), w.c_str(), (w.size() + 1) * 2);
    }
    Return(c, g_commandLineW, 0);
}

HOST_IMPORT("KERNEL32.dll", GetEnvironmentStrings)
{
    if (!g_environment) {
        char* env = GetEnvironmentStringsA();
        size_t n = 0;
        while (env[n] || env[n + 1]) ++n;
        n += 2;
        g_environment = GuestAlloc(static_cast<uint32_t>(n), 4);
        std::memcpy(Ptr(g_environment), env, n);
        FreeEnvironmentStringsA(env);
    }
    Return(c, g_environment, 0);
}

HOST_IMPORT("KERNEL32.dll", SetEnvironmentVariableA)
{
    Return(c, SetEnvironmentVariableA(S(Arg(c, 0)), S(Arg(c, 1))), 2);
}

HOST_IMPORT("KERNEL32.dll", SetEnvironmentVariableW)
{
    Return(c, SetEnvironmentVariableW(P<wchar_t>(Arg(c, 0)), P<wchar_t>(Arg(c, 1))), 2);
}

HOST_IMPORT("KERNEL32.dll", GetVersion)
{
    Return(c, 0x0A280105u, 0); // Windows XP 5.1.2600
}

HOST_IMPORT("KERNEL32.dll", GetVersionExA)
{
    const uint32_t info = Arg(c, 0);
    Wr32(info + 4, 5);
    Wr32(info + 8, 1);
    Wr32(info + 12, 2600);
    Wr32(info + 16, VER_PLATFORM_WIN32_NT);
    WriteString(info + 20, "Service Pack 3", 128);
    Return(c, 1, 1);
}

HOST_IMPORT("KERNEL32.dll", GetCurrentProcessId) { Return(c, GetCurrentProcessId(), 0); }
HOST_IMPORT("KERNEL32.dll", GetCurrentThreadId) { Return(c, GetCurrentThreadId(), 0); }
HOST_IMPORT("KERNEL32.dll", GetCurrentThread) { Return(c, 0xFFFFFFFEu, 0); }

HOST_IMPORT("KERNEL32.dll", ExitProcess)
{
    Log("ExitProcess(%u)\n", Arg(c, 0));
    std::fflush(nullptr);
    ExitProcess(Arg(c, 0));
}

HOST_IMPORT("KERNEL32.dll", ExitThread)
{
    ExitThread(Arg(c, 0));
}

HOST_IMPORT("KERNEL32.dll", SetUnhandledExceptionFilter) { Return(c, 0, 1); }
HOST_IMPORT("KERNEL32.dll", UnhandledExceptionFilter) { Return(c, 1, 1); }
HOST_IMPORT("KERNEL32.dll", SetConsoleCtrlHandler) { Return(c, 1, 2); }

HOST_IMPORT("KERNEL32.dll", OutputDebugStringA)
{
    Log("[debug] %s\n", ReadString(Arg(c, 0)).c_str());
    Return(c, 0, 1);
}

HOST_IMPORT("KERNEL32.dll", GetLastError) { Return(c, GetLastError(), 0); }
HOST_IMPORT("KERNEL32.dll", SetLastError) { SetLastError(Arg(c, 0)); Return(c, 0, 1); }

// ---------------------------------------------------------------- text

HOST_IMPORT("KERNEL32.dll", GetACP) { Return(c, GetACP(), 0); }
HOST_IMPORT("KERNEL32.dll", GetOEMCP) { Return(c, GetOEMCP(), 0); }
HOST_IMPORT("KERNEL32.dll", GetCPInfo) { Return(c, GetCPInfo(Arg(c, 0), P<CPINFO>(Arg(c, 1))), 2); }

HOST_IMPORT("KERNEL32.dll", MultiByteToWideChar)
{
    Return(c, static_cast<uint32_t>(MultiByteToWideChar(Arg(c, 0), Arg(c, 1), S(Arg(c, 2)), static_cast<int>(Arg(c, 3)),
                  P<wchar_t>(Arg(c, 4)), static_cast<int>(Arg(c, 5)))), 6);
}

HOST_IMPORT("KERNEL32.dll", WideCharToMultiByte)
{
    Return(c, static_cast<uint32_t>(WideCharToMultiByte(Arg(c, 0), Arg(c, 1), P<wchar_t>(Arg(c, 2)), static_cast<int>(Arg(c, 3)),
                  P<char>(Arg(c, 4)), static_cast<int>(Arg(c, 5)), S(Arg(c, 6)), P<BOOL>(Arg(c, 7)))), 8);
}

// ---------------------------------------------------------------- memory

HOST_IMPORT("KERNEL32.dll", GlobalAlloc)
{
    const uint32_t flags = Arg(c, 0), size = Arg(c, 1);
    const uint32_t a = GuestAlloc(size ? size : 1, 16);
    if (a && (flags & GMEM_ZEROINIT)) std::memset(Ptr(a), 0, size);
    Return(c, a, 2);
}
HOST_IMPORT("KERNEL32.dll", GlobalFree) { GuestFree(Arg(c, 0)); Return(c, 0, 1); }
HOST_IMPORT("KERNEL32.dll", GlobalLock) { Return(c, Arg(c, 0), 1); }
HOST_IMPORT("KERNEL32.dll", GlobalHandle) { Return(c, Arg(c, 0), 1); }
HOST_IMPORT("KERNEL32.dll", GlobalSize) { Return(c, GuestBlockSize(Arg(c, 0)), 1); }

HOST_IMPORT("KERNEL32.dll", VirtualAlloc)
{
    Return(c, GuestVirtualAlloc(Arg(c, 0), Arg(c, 1), Arg(c, 2), Arg(c, 3)), 4);
}
HOST_IMPORT("KERNEL32.dll", VirtualFree)
{
    Return(c, GuestVirtualFree(Arg(c, 0), Arg(c, 1), Arg(c, 2)) ? 1 : 0, 3);
}
HOST_IMPORT("KERNEL32.dll", VirtualQuery)
{
    const uint32_t address = Arg(c, 0), info = Arg(c, 1);
    MEMORY_BASIC_INFORMATION m{};
    VirtualQuery(Ptr(address), &m, sizeof(m));
    const auto rel = [](void* p) { return static_cast<uint32_t>(static_cast<uint8_t*>(p) - g_memory); };
    Wr32(info + 0, rel(m.BaseAddress));
    Wr32(info + 4, m.AllocationBase ? rel(m.AllocationBase) : 0);
    Wr32(info + 8, m.AllocationProtect);
    Wr32(info + 12, static_cast<uint32_t>(m.RegionSize));
    Wr32(info + 16, m.State);
    Wr32(info + 20, m.Protect);
    Wr32(info + 24, m.Type);
    Return(c, 28, 3);
}

// ---------------------------------------------------------------- files and console

HOST_IMPORT("KERNEL32.dll", GetStdHandle) { Return(c, G(GetStdHandle(Arg(c, 0))), 1); }
HOST_IMPORT("KERNEL32.dll", SetStdHandle) { Return(c, SetStdHandle(Arg(c, 0), H(Arg(c, 1))), 2); }
HOST_IMPORT("KERNEL32.dll", GetFileType) { Return(c, GetFileType(H(Arg(c, 0))), 1); }
HOST_IMPORT("KERNEL32.dll", GetConsoleMode) { Return(c, GetConsoleMode(H(Arg(c, 0)), P<DWORD>(Arg(c, 1))), 2); }
HOST_IMPORT("KERNEL32.dll", SetConsoleMode) { Return(c, SetConsoleMode(H(Arg(c, 0)), Arg(c, 1)), 2); }

HOST_IMPORT("KERNEL32.dll", WriteConsoleA)
{
    Return(c, WriteConsoleA(H(Arg(c, 0)), S(Arg(c, 1)), Arg(c, 2), P<DWORD>(Arg(c, 3)), nullptr), 5);
}

HOST_IMPORT("KERNEL32.dll", ReadConsoleInputA)
{
    Return(c, ReadConsoleInputA(H(Arg(c, 0)), P<INPUT_RECORD>(Arg(c, 1)), Arg(c, 2), P<DWORD>(Arg(c, 3))), 4);
}

namespace {

// Virtual CD. The game finds its CD from the drive letter that the installer wrote to hbnfufl.a01
// and reads "<letter>:\dc\..." (videos, encyclopedia, briefing voices). With [Media] CdFolder set,
// those paths lead into that folder instead, which behaves as read-only media. The game's media
// check (0x4059C0) opens <CD>\dc\anim.dat for writing and creates <CD>\dc\a<number>, and only
// accepts the CD when both fail; on a writable folder the first open would empty anim.dat.
char CdLetter()
{
    static const char letter = [] {
        char ch = 0;
        if (FILE* f = std::fopen("hbnfufl.a01", "rb")) {
            const int v = std::fgetc(f);
            std::fclose(f);
            if (std::isalpha(v)) ch = static_cast<char>(std::tolower(v));
        }
        return ch;
    }();
    return letter;
}

bool IsSeparator(char ch) { return ch == '\\' || ch == '/'; }

} // namespace

namespace guest {

std::string HostFilePath(const std::string& path, bool* onCd)
{
    if (onCd) *onCd = false;
    const std::wstring& folder = CurrentSettings().cdFolder;
    if (folder.empty() || path.size() < 5 || path[1] != ':' || !IsSeparator(path[2])) return path;
    if (std::tolower(static_cast<unsigned char>(path[0])) != CdLetter() || CdLetter() == 0) return path;
    if (std::tolower(static_cast<unsigned char>(path[3])) != 'd' || std::tolower(static_cast<unsigned char>(path[4])) != 'c') return path;
    if (path.size() > 5 && !IsSeparator(path[5])) return path;
    const int n = WideCharToMultiByte(CP_ACP, 0, folder.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string mapped(static_cast<size_t>(n > 0 ? n - 1 : 0), '\0');
    if (n > 1) WideCharToMultiByte(CP_ACP, 0, folder.c_str(), -1, mapped.data(), n, nullptr, nullptr);
    mapped += path.size() > 5 ? path.substr(5) : "\\";
    if (onCd) *onCd = true;
    return mapped;
}

} // namespace guest

namespace {

// Opening for writing on the virtual CD fails as on a CD-ROM.
bool WriteOnCd(bool onCd, bool writes)
{
    if (!onCd || !writes) return false;
    SetLastError(ERROR_WRITE_PROTECT);
    return true;
}

} // namespace

HOST_IMPORT("KERNEL32.dll", CreateFileA)
{
    const std::string name = ReadString(Arg(c, 0));
    bool onCd = false;
    const std::string path = HostFilePath(name, &onCd);
    const DWORD access = Arg(c, 1), disposition = Arg(c, 4);
    const bool writes = (access & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA)) || disposition == CREATE_NEW ||
        disposition == CREATE_ALWAYS || disposition == TRUNCATE_EXISTING;
    HANDLE h = WriteOnCd(onCd, writes) ? INVALID_HANDLE_VALUE
                                       : CreateFileA(path.c_str(), access, Arg(c, 2), nullptr, disposition, Arg(c, 5), nullptr);
    if (g_traceImports) Log("  CreateFileA(%08X \"%s\"%s, access %08X, disposition %u) -> %p\n", Arg(c, 0), name.c_str(),
        onCd ? " on the virtual CD" : "", access, disposition, h);
    Return(c, G(h), 7);
}

HOST_IMPORT("KERNEL32.dll", ReadFile)
{
    Return(c, ReadFile(H(Arg(c, 0)), P<void>(Arg(c, 1)), Arg(c, 2), P<DWORD>(Arg(c, 3)), nullptr), 5);
}

HOST_IMPORT("KERNEL32.dll", WriteFile)
{
    Return(c, WriteFile(H(Arg(c, 0)), P<void>(Arg(c, 1)), Arg(c, 2), P<DWORD>(Arg(c, 3)), nullptr), 5);
}

HOST_IMPORT("KERNEL32.dll", SetFilePointer)
{
    Return(c, SetFilePointer(H(Arg(c, 0)), static_cast<LONG>(Arg(c, 1)), P<LONG>(Arg(c, 2)), Arg(c, 3)), 4);
}

HOST_IMPORT("KERNEL32.dll", FlushFileBuffers) { Return(c, FlushFileBuffers(H(Arg(c, 0))), 1); }
HOST_IMPORT("KERNEL32.dll", CloseHandle) { Return(c, CloseHandle(H(Arg(c, 0))), 1); }
HOST_IMPORT("KERNEL32.dll", DeleteFileA)
{
    bool onCd = false;
    const std::string path = HostFilePath(ReadString(Arg(c, 0)), &onCd);
    Return(c, WriteOnCd(onCd, true) ? FALSE : DeleteFileA(path.c_str()), 1);
}
HOST_IMPORT("KERNEL32.dll", MoveFileA)
{
    bool fromCd = false, toCd = false;
    const std::string from = HostFilePath(ReadString(Arg(c, 0)), &fromCd), to = HostFilePath(ReadString(Arg(c, 1)), &toCd);
    Return(c, WriteOnCd(fromCd || toCd, true) ? FALSE : MoveFileA(from.c_str(), to.c_str()), 2);
}
HOST_IMPORT("KERNEL32.dll", GetFileAttributesA)
{
    bool onCd = false;
    const std::string path = HostFilePath(ReadString(Arg(c, 0)), &onCd);
    DWORD attributes = GetFileAttributesA(path.c_str());
    if (onCd && attributes != INVALID_FILE_ATTRIBUTES) attributes |= FILE_ATTRIBUTE_READONLY;
    Return(c, attributes, 1);
}

// Find handles are 64-bit pointers on Windows x64: the guest receives an id instead.
namespace {
std::mutex g_findLock;
std::unordered_map<uint32_t, HANDLE> g_finds;
uint32_t g_nextFind = 0x46000001u;
HANDLE FindHandle(uint32_t id)
{
    std::lock_guard lock(g_findLock);
    auto it = g_finds.find(id);
    return it == g_finds.end() ? INVALID_HANDLE_VALUE : it->second;
}
} // namespace

HOST_IMPORT("KERNEL32.dll", FindFirstFileA)
{
    HANDLE h = FindFirstFileA(HostFilePath(ReadString(Arg(c, 0))).c_str(), P<WIN32_FIND_DATAA>(Arg(c, 1)));
    uint32_t id = 0xFFFFFFFFu;
    if (h != INVALID_HANDLE_VALUE) {
        std::lock_guard lock(g_findLock);
        id = g_nextFind++;
        g_finds[id] = h;
    }
    if (g_traceImports) Log("  FindFirstFileA(\"%s\") -> %08X\n", ReadString(Arg(c, 0)).c_str(), id);
    Return(c, id, 2);
}
HOST_IMPORT("KERNEL32.dll", FindNextFileA)
{
    HANDLE h = FindHandle(Arg(c, 0));
    Return(c, h == INVALID_HANDLE_VALUE ? 0 : FindNextFileA(h, P<WIN32_FIND_DATAA>(Arg(c, 1))), 2);
}
HOST_IMPORT("KERNEL32.dll", FindClose)
{
    HANDLE h = INVALID_HANDLE_VALUE;
    {
        std::lock_guard lock(g_findLock);
        auto it = g_finds.find(Arg(c, 0));
        if (it != g_finds.end()) {
            h = it->second;
            g_finds.erase(it);
        }
    }
    Return(c, h == INVALID_HANDLE_VALUE ? 0 : FindClose(h), 1);
}

HOST_IMPORT("KERNEL32.dll", GetCurrentDirectoryA)
{
    Return(c, GetCurrentDirectoryA(Arg(c, 0), P<char>(Arg(c, 1))), 2);
}
HOST_IMPORT("KERNEL32.dll", SetCurrentDirectoryA) { Return(c, SetCurrentDirectoryA(S(Arg(c, 0))), 1); }

HOST_IMPORT("KERNEL32.dll", GetFullPathNameA)
{
    const uint32_t buffer = Arg(c, 2), filePart = Arg(c, 3);
    char* part = nullptr;
    const DWORD n = GetFullPathNameA(S(Arg(c, 0)), Arg(c, 1), P<char>(buffer), &part);
    if (filePart) Wr32(filePart, part ? static_cast<uint32_t>(reinterpret_cast<uint8_t*>(part) - g_memory) : 0);
    Return(c, n, 4);
}

HOST_IMPORT("KERNEL32.dll", OpenFile)
{
    bool onCd = false;
    const std::string path = HostFilePath(ReadString(Arg(c, 0)), &onCd);
    const UINT style = Arg(c, 2);
    const bool writes = (style & (OF_WRITE | OF_READWRITE | OF_CREATE | OF_DELETE)) != 0;
    Return(c, WriteOnCd(onCd, writes) ? static_cast<uint32_t>(HFILE_ERROR)
                                      : static_cast<uint32_t>(OpenFile(path.c_str(), P<OFSTRUCT>(Arg(c, 1)), style)), 3);
}
HOST_IMPORT("KERNEL32.dll", _lopen)
{
    bool onCd = false;
    const std::string path = HostFilePath(ReadString(Arg(c, 0)), &onCd);
    const int mode = static_cast<int>(Arg(c, 1));
    Return(c, WriteOnCd(onCd, (mode & (OF_WRITE | OF_READWRITE)) != 0) ? static_cast<uint32_t>(HFILE_ERROR)
                                                                     : static_cast<uint32_t>(_lopen(path.c_str(), mode)), 2);
}
HOST_IMPORT("KERNEL32.dll", _lread) { Return(c, _lread(static_cast<HFILE>(Arg(c, 0)), P<void>(Arg(c, 1)), Arg(c, 2)), 3); }
HOST_IMPORT("KERNEL32.dll", _llseek) { Return(c, static_cast<uint32_t>(_llseek(static_cast<HFILE>(Arg(c, 0)), static_cast<LONG>(Arg(c, 1)), static_cast<int>(Arg(c, 2)))), 3); }
HOST_IMPORT("KERNEL32.dll", _lclose) { Return(c, static_cast<uint32_t>(_lclose(static_cast<HFILE>(Arg(c, 0)))), 1); }

HOST_IMPORT("KERNEL32.dll", FileTimeToDosDateTime)
{
    Return(c, FileTimeToDosDateTime(P<FILETIME>(Arg(c, 0)), P<WORD>(Arg(c, 1)), P<WORD>(Arg(c, 2))), 3);
}
HOST_IMPORT("KERNEL32.dll", DosDateTimeToFileTime)
{
    Return(c, DosDateTimeToFileTime(static_cast<WORD>(Arg(c, 0)), static_cast<WORD>(Arg(c, 1)), P<FILETIME>(Arg(c, 2))), 3);
}
HOST_IMPORT("KERNEL32.dll", FileTimeToLocalFileTime)
{
    Return(c, FileTimeToLocalFileTime(P<FILETIME>(Arg(c, 0)), P<FILETIME>(Arg(c, 1))), 2);
}
HOST_IMPORT("KERNEL32.dll", LocalFileTimeToFileTime)
{
    Return(c, LocalFileTimeToFileTime(P<FILETIME>(Arg(c, 0)), P<FILETIME>(Arg(c, 1))), 2);
}
HOST_IMPORT("KERNEL32.dll", GetTimeZoneInformation)
{
    Return(c, GetTimeZoneInformation(P<TIME_ZONE_INFORMATION>(Arg(c, 0))), 1);
}

// ---------------------------------------------------------------- synchronization and threads

HOST_IMPORT("KERNEL32.dll", InitializeCriticalSection) { Section(Arg(c, 0)); Return(c, 0, 1); }
HOST_IMPORT("KERNEL32.dll", EnterCriticalSection) { EnterCriticalSection(Section(Arg(c, 0))); Return(c, 0, 1); }
HOST_IMPORT("KERNEL32.dll", LeaveCriticalSection) { LeaveCriticalSection(Section(Arg(c, 0))); Return(c, 0, 1); }
HOST_IMPORT("KERNEL32.dll", DeleteCriticalSection)
{
    const uint32_t a = Arg(c, 0);
    {
        std::lock_guard lock(g_csLock);
        auto it = g_sections.find(a);
        if (it != g_sections.end()) {
            DeleteCriticalSection(it->second);
            delete it->second;
            g_sections.erase(it);
        }
    }
    Return(c, 0, 1);
}

HOST_IMPORT("KERNEL32.dll", CreateEventA)
{
    Return(c, G(CreateEventA(nullptr, Arg(c, 1), Arg(c, 2), S(Arg(c, 3)))), 4);
}
HOST_IMPORT("KERNEL32.dll", SetEvent) { Return(c, SetEvent(H(Arg(c, 0))), 1); }
HOST_IMPORT("KERNEL32.dll", WaitForSingleObject) { Return(c, WaitForSingleObject(H(Arg(c, 0)), Arg(c, 1)), 2); }
HOST_IMPORT("KERNEL32.dll", Sleep) { Sleep(Arg(c, 0)); Return(c, 0, 1); }

HOST_IMPORT("KERNEL32.dll", CreateThread)
{
    const uint32_t stackSize = Arg(c, 1), start = Arg(c, 2), parameter = Arg(c, 3), flags = Arg(c, 4), idOut = Arg(c, 5);
    uint32_t id = 0;
    const uint32_t h = StartGuestThread(start, parameter, stackSize, (flags & CREATE_SUSPENDED) != 0, &id);
    if (idOut) Wr32(idOut, id);
    Log("CreateThread(start %08X, parameter %08X, suspended %u) -> %u\n", start, parameter, (flags & CREATE_SUSPENDED) != 0, id);
    Return(c, h, 6);
}
HOST_IMPORT("KERNEL32.dll", ResumeThread) { Return(c, ResumeThread(H(Arg(c, 0))), 1); }
HOST_IMPORT("KERNEL32.dll", SuspendThread) { Return(c, SuspendThread(H(Arg(c, 0))), 1); }
HOST_IMPORT("KERNEL32.dll", SetThreadPriority) { Return(c, SetThreadPriority(H(Arg(c, 0)), static_cast<int>(Arg(c, 1))), 2); }

HOST_IMPORT("KERNEL32.dll", TlsAlloc) { Return(c, TlsAlloc(), 0); }
HOST_IMPORT("KERNEL32.dll", TlsFree) { Return(c, TlsFree(Arg(c, 0)), 1); }
HOST_IMPORT("KERNEL32.dll", TlsGetValue)
{
    Return(c, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(TlsGetValue(Arg(c, 0)))), 1);
}
HOST_IMPORT("KERNEL32.dll", TlsSetValue)
{
    Return(c, TlsSetValue(Arg(c, 0), reinterpret_cast<void*>(static_cast<uintptr_t>(Arg(c, 1)))), 2);
}

// ---------------------------------------------------------------- resources of the loaded PE

namespace {

uint32_t ResourceRoot()
{
    const uint32_t nt = kImageBase + Rd32(kImageBase + 0x3C);
    const uint32_t rva = Rd32(nt + 24 + 96 + 8 * IMAGE_DIRECTORY_ENTRY_RESOURCE);
    return rva ? kImageBase + rva : 0;
}

std::wstring ResourceString(uint32_t root, uint32_t offset)
{
    const uint32_t a = root + (offset & 0x7FFFFFFFu);
    const uint16_t n = Rd16(a);
    std::wstring s(n, L'\0');
    std::memcpy(s.data(), Ptr(a + 2), n * 2u);
    return s;
}

// Looks up an entry by number (< 0x10000) or by name in the given directory.
uint32_t FindEntry(uint32_t root, uint32_t dir, uint32_t key)
{
    const uint16_t named = Rd16(dir + 12), ids = Rd16(dir + 14);
    std::wstring name;
    if (key >= 0x10000) {
        std::string ansi = ReadString(key);
        if (!ansi.empty() && ansi[0] == '#') {
            key = static_cast<uint32_t>(std::stoul(ansi.substr(1)));
        } else {
            for (char ch : ansi) name += static_cast<wchar_t>(std::toupper(static_cast<unsigned char>(ch)));
        }
    }
    for (uint32_t i = 0; i < static_cast<uint32_t>(named) + ids; ++i) {
        const uint32_t e = dir + 16 + i * 8;
        const uint32_t id = Rd32(e), target = Rd32(e + 4);
        const bool match = (id & 0x80000000u) ? (!name.empty() && ResourceString(root, id) == name) : (name.empty() && id == key);
        if (match) return target;
    }
    return 0xFFFFFFFFu;
}

} // namespace

HOST_IMPORT("KERNEL32.dll", FindResourceA)
{
    const uint32_t name = Arg(c, 1), type = Arg(c, 2);
    const uint32_t root = ResourceRoot();
    uint32_t result = 0;
    if (root) {
        const uint32_t t = FindEntry(root, root, type);
        if (t != 0xFFFFFFFFu && (t & 0x80000000u)) {
            const uint32_t n = FindEntry(root, root + (t & 0x7FFFFFFFu), name);
            if (n != 0xFFFFFFFFu && (n & 0x80000000u)) {
                const uint32_t langDir = root + (n & 0x7FFFFFFFu);
                if (Rd16(langDir + 12) + Rd16(langDir + 14)) {
                    const uint32_t leaf = Rd32(langDir + 16 + 4);
                    if (!(leaf & 0x80000000u)) result = root + leaf;
                }
            }
        }
    }
    Log("FindResourceA(%s, type %s) -> %08X\n", name < 0x10000 ? ("#" + std::to_string(name)).c_str() : ReadString(name).c_str(),
        type < 0x10000 ? ("#" + std::to_string(type)).c_str() : ReadString(type).c_str(), result);
    Return(c, result, 3);
}

HOST_IMPORT("KERNEL32.dll", LoadResource)
{
    const uint32_t entry = Arg(c, 1);
    Return(c, entry ? kImageBase + Rd32(entry) : 0, 2);
}
HOST_IMPORT("KERNEL32.dll", LockResource) { Return(c, Arg(c, 0), 1); }
HOST_IMPORT("KERNEL32.dll", FreeResource) { Return(c, 0, 1); }
