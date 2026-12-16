// Runtime core: guest memory, PE loading, call dispatch, thunks and threads.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>

#include "guest-runtime.h"
#include "lifted.h"
#include "host-settings.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <cstdarg>
#include <share.h>
#include <fstream>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "bcrypt.lib")

namespace guest {

uint8_t* g_memory = nullptr;
bool g_traceImports = false;

namespace {

constexpr char kSupportedSha256[] = "61f2c76f038a6927defde80a3b848eaed80cb6ac9e596837c25d4840da89646d";

// Guest memory map
constexpr uint32_t kMainStackBase = 0x00100000u; // main stack: 0x00100000 - 0x002FFFFF
constexpr uint32_t kMainStackSize = 0x00200000u;
constexpr uint32_t kHostArenaBase = 0x00300000u; // small host blocks: up to the image
constexpr uint32_t kHostArenaEnd = 0x00400000u;
constexpr uint32_t kVirtualBase = 0x01000000u;   // VirtualAlloc and large blocks
constexpr uint32_t kVirtualEnd = 0xF0000000u;

std::recursive_mutex g_memoryLock;
uint32_t g_arenaNext = kHostArenaBase;
uint32_t g_virtualNext = kVirtualBase;
std::map<uint32_t, uint32_t> g_regions;      // start -> size (VirtualAlloc reservations and large blocks)
std::map<uint32_t, uint32_t> g_freeRegions;  // start -> size
std::map<uint32_t, uint32_t> g_blockSizes;   // GuestAlloc blocks

FILE* g_log = nullptr;
std::wstring g_gameDirectory;
std::wstring g_executablePath;

struct HostEntry {
    std::string name;
    HostFn fn;
};
std::vector<HostEntry>& HostTable()
{
    static std::vector<HostEntry> table;
    return table;
}
std::mutex g_hostLock;

std::unordered_map<std::string, HostFn>& Implementations()
{
    static std::unordered_map<std::string, HostFn> map;
    return map;
}

std::string Lower(std::string s)
{
    for (auto& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

thread_local Cpu* t_cpu = nullptr;

uint32_t RoundUp(uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); }

void Commit(uint32_t address, uint32_t size)
{
    if (!size) return;
    if (!VirtualAlloc(g_memory + address, size, MEM_COMMIT, PAGE_READWRITE)) {
        Log("Failed to commit guest memory at %08X (%u bytes)\n", address, size);
        std::exit(4);
    }
}

std::string Sha256(const std::vector<uint8_t>& data)
{
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    uint8_t digest[32] = {};
    BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
    BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0);
    BCryptHashData(hash, const_cast<PUCHAR>(data.data()), static_cast<ULONG>(data.size()), 0);
    BCryptFinishHash(hash, digest, sizeof(digest), 0);
    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);
    std::string text;
    char buffer[3];
    for (auto b : digest) {
        std::snprintf(buffer, sizeof(buffer), "%02x", b);
        text += buffer;
    }
    return text;
}

void UnimplementedImport(Cpu& c);

LONG CALLBACK AccessViolation(EXCEPTION_POINTERS* info)
{
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    const auto address = static_cast<uintptr_t>(info->ExceptionRecord->ExceptionInformation[1]);
    const auto base = reinterpret_cast<uintptr_t>(g_memory);
    if (g_memory && address >= base && address - base < (uint64_t{1} << 32)) {
        const uint32_t guestAddress = static_cast<uint32_t>(address - base);
        if (t_cpu) Trap(*t_cpu, 0, (std::string("invalid guest memory access at ") + [&] {
            char b[16]; std::snprintf(b, sizeof(b), "%08X", guestAddress); return std::string(b); }()).c_str());
        Log("Invalid guest memory access at %08X outside a guest thread\n", guestAddress);
        std::exit(5);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

// ------------------------------------------------------------------ diagnostics

void Log(const char* format, ...)
{
    va_list args;
    va_start(args, format);
    char buffer[4096];
    std::vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    std::fputs(buffer, stderr);
    if (g_log) {
        std::fputs(buffer, g_log);
        std::fflush(g_log);
    }
}

[[noreturn]] void Trap(Cpu& c, uint32_t address, const char* reason)
{
    Log("\n*** Trap in thread %u at %08X: %s\n", c.threadIndex, address, reason);
    Log("EAX=%08X ECX=%08X EDX=%08X EBX=%08X ESP=%08X EBP=%08X ESI=%08X EDI=%08X\n", c.r[EAX], c.r[ECX], c.r[EDX],
        c.r[EBX], c.r[ESP], c.r[EBP], c.r[ESI], c.r[EDI]);
    Log("CF=%u ZF=%u SF=%u OF=%u DF=%u\n", c.cf, c.zf, c.sf, c.of, c.df);
    Log("Possible return addresses on the stack:");
    if (GuestCommitted(c.r[ESP] & ~3u, 4)) {
        unsigned shown = 0;
        for (uint32_t k = 0; k < 512 && shown < 24; ++k) {
            const uint32_t slot = c.r[ESP] + 4 * k;
            if (!GuestCommitted(slot, 4)) break;
            const uint32_t v = Rd32(slot);
            if (v >= 0x00401000u && v < 0x0046B000u) {
                Log(" %08X", v);
                ++shown;
            }
        }
    }
    Log("\n");
    std::fflush(nullptr);
    std::_Exit(3);
}

// ------------------------------------------------------------------ dispatch

void Dispatch(Cpu& c, uint32_t target)
{
    if (target >= kHostThunkBase) {
        const uint32_t index = target - kHostThunkBase;
        HostFn fn = nullptr;
        std::string name;
        {
            std::lock_guard lock(g_hostLock);
            if (index < HostTable().size()) {
                fn = HostTable()[index].fn;
                name = HostTable()[index].name;
            }
        }
        if (!fn) Trap(c, target, "nonexistent host thunk");
        if (fn == UnimplementedImport) {
            Trap(c, Rd32(c.r[ESP]), ("unimplemented import: " + name).c_str());
        }
        if (g_traceImports) {
            std::lock_guard lock(g_hostLock);
            Log("[%u] %s (return %08X, ESP %08X)\n", c.threadIndex, HostTable()[index].name.c_str(), Rd32(c.r[ESP]), c.r[ESP]);
        }
        const uint32_t returnAddress = Rd32(c.r[ESP]);
        fn(c);
        c.lastReturn = returnAddress; // nested callbacks do not count as this call's return
        return;
    }
    const auto* begin = g_lifted;
    const auto* end = g_lifted + g_liftedCount;
    const auto* it = std::lower_bound(begin, end, target, [](const LiftedEntry& e, uint32_t a) { return e.address < a; });
    if (it == end || it->address != target) {
        char reason[96];
        std::snprintf(reason, sizeof(reason), "untranslated indirect target: %08X", target);
        Trap(c, target, reason);
    }
    it->function(c);
}

void EspCheckFailed(Cpu& c, uint32_t site)
{
    char reason[80];
    std::snprintf(reason, sizeof(reason), "ESP outside the main stack: %08X", c.r[ESP]);
    Trap(c, site, reason);
}

void FrameCheckFailed(Cpu& c, uint32_t entryEsp, uint32_t site)
{
    char reason[120];
    std::snprintf(reason, sizeof(reason), "RET with unbalanced stack: ESP at entry %08X, at RET %08X", entryEsp, c.r[ESP]);
    Trap(c, site, reason);
}

void ReturnCheckFailed(Cpu& c, uint32_t expected, uint32_t site)
{
    char reason[120];
    std::snprintf(reason, sizeof(reason), "return mismatch: expected %08X, popped %08X", expected, c.lastReturn);
    Trap(c, site, reason);
}

void CheckReturn(Cpu& c, uint32_t expected, uint32_t site)
{
    if (Rd32(c.r[ESP] - 4) != expected) Trap(c, site, "return address modified");
}

uint32_t HostAddress(const std::string& name, HostFn fn)
{
    std::lock_guard lock(g_hostLock);
    HostTable().push_back({name, fn});
    return kHostThunkBase + static_cast<uint32_t>(HostTable().size() - 1);
}

HostRegistrar::HostRegistrar(const char* dll, const char* name, HostFn fn)
{
    Implementations()[Lower(dll) + "!" + name] = fn;
}

uint32_t ImportAddress(const std::string& dll, const std::string& name)
{
    static std::unordered_map<std::string, uint32_t> cache;
    const std::string key = Lower(dll) + "!" + name;
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    auto impl = Implementations().find(key);
    const uint32_t address = HostAddress(dll + "!" + name, impl != Implementations().end() ? impl->second : UnimplementedImport);
    cache[key] = address;
    return address;
}

namespace {
void UnimplementedImport(Cpu& c)
{
    Trap(c, Rd32(c.r[ESP]), "unimplemented import");
}
} // namespace

Cpu& CurrentCpu()
{
    return *t_cpu;
}

// Call from the host into a guest function (callbacks such as the window procedure).
uint32_t CallGuest(Cpu& c, uint32_t function, std::initializer_list<uint32_t> stdcallArgs)
{
    uint32_t saved[8];
    std::memcpy(saved, c.r, sizeof(saved));
    const uint8_t savedDf = c.df;
    c.df = 0;
    std::vector<uint32_t> args(stdcallArgs);
    for (auto it = args.rbegin(); it != args.rend(); ++it) Push32(c, *it);
    Push32(c, 0xFFFFFFFFu); // sentinel return: the translated function comes back through the C++ return
    Dispatch(c, function);
    if (c.lastReturn != 0xFFFFFFFFu || c.r[ESP] != saved[ESP]) {
        Log("Warning: callback %08X (arguments", function);
        for (auto a : args) Log(" %08X", a);
        Log(") returned via %08X; ESP before %08X, after %08X\n", c.lastReturn, saved[ESP], c.r[ESP]);
    }
    const uint32_t result = c.r[EAX];
    // stdcall functions have already popped the arguments; for cdecl the stack is restored here.
    std::memcpy(c.r, saved, sizeof(saved));
    c.df = savedDf;
    return result;
}

// ------------------------------------------------------------------ memory

uint32_t GuestAlloc(uint32_t size, uint32_t align)
{
    std::lock_guard lock(g_memoryLock);
    if (!size) size = 1;
    if (size <= 0x10000 && RoundUp(g_arenaNext, align) + size <= kHostArenaEnd) {
        const uint32_t address = RoundUp(g_arenaNext, align);
        g_arenaNext = address + size;
        g_blockSizes[address] = size;
        return address;
    }
    const uint32_t address = GuestVirtualAlloc(0, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (address) g_blockSizes[address] = size;
    return address;
}

void GuestFree(uint32_t address)
{
    std::lock_guard lock(g_memoryLock);
    auto it = g_blockSizes.find(address);
    if (it == g_blockSizes.end()) return;
    g_blockSizes.erase(it);
    if (address >= kVirtualBase) GuestVirtualFree(address, 0, MEM_RELEASE);
}

uint32_t GuestBlockSize(uint32_t address)
{
    std::lock_guard lock(g_memoryLock);
    auto it = g_blockSizes.find(address);
    return it == g_blockSizes.end() ? 0 : it->second;
}

uint32_t GuestVirtualAlloc(uint32_t address, uint32_t size, uint32_t type, uint32_t)
{
    std::lock_guard lock(g_memoryLock);
    if (!size) return 0;
    if (address && !(type & MEM_RESERVE)) {
        // Committing pages inside an existing reservation.
        const uint32_t begin = address & ~0xFFFu;
        Commit(begin, RoundUp(address + size, 0x1000) - begin);
        return address;
    }
    const uint32_t length = RoundUp(size, 0x10000);
    uint32_t chosen = 0;
    for (auto it = g_freeRegions.begin(); it != g_freeRegions.end(); ++it) {
        if (it->second >= length) {
            chosen = it->first;
            const uint32_t rest = it->second - length;
            g_freeRegions.erase(it);
            if (rest) g_freeRegions[chosen + length] = rest;
            break;
        }
    }
    if (!chosen) {
        if (g_virtualNext + length > kVirtualEnd || g_virtualNext + length < g_virtualNext) return 0;
        chosen = g_virtualNext;
        g_virtualNext += length;
    }
    g_regions[chosen] = length;
    if (type & MEM_COMMIT) Commit(chosen, RoundUp(size, 0x1000));
    return chosen;
}

bool GuestVirtualFree(uint32_t address, uint32_t size, uint32_t type)
{
    std::lock_guard lock(g_memoryLock);
    if (type & MEM_RELEASE) {
        auto it = g_regions.find(address);
        if (it == g_regions.end()) return false;
        VirtualFree(g_memory + address, it->second, MEM_DECOMMIT);
        g_freeRegions[address] = it->second;
        g_regions.erase(it);
        return true;
    }
    if (type & MEM_DECOMMIT) {
        const uint32_t begin = address & ~0xFFFu;
        VirtualFree(g_memory + begin, RoundUp(address + size, 0x1000) - begin, MEM_DECOMMIT);
        return true;
    }
    return false;
}

bool GuestCommitted(uint32_t address, uint32_t size)
{
    MEMORY_BASIC_INFORMATION info{};
    uint32_t a = address;
    const uint64_t end = uint64_t{address} + size;
    while (a < end) {
        if (!VirtualQuery(g_memory + a, &info, sizeof(info)) || info.State != MEM_COMMIT) return false;
        const uint64_t regionEnd = reinterpret_cast<uintptr_t>(info.BaseAddress) - reinterpret_cast<uintptr_t>(g_memory) + info.RegionSize;
        if (regionEnd >= end) return true;
        a = static_cast<uint32_t>(regionEnd);
    }
    return true;
}

uint32_t GuestString(const std::string& text)
{
    const uint32_t address = GuestAlloc(static_cast<uint32_t>(text.size() + 1), 4);
    std::memcpy(Ptr(address), text.c_str(), text.size() + 1);
    return address;
}

std::string ReadString(uint32_t address, size_t limit)
{
    if (!address) return {};
    std::string s;
    for (size_t i = 0; i < limit; ++i) {
        const char ch = static_cast<char>(Rd8(address + static_cast<uint32_t>(i)));
        if (!ch) break;
        s += ch;
    }
    return s;
}

void WriteString(uint32_t address, const std::string& text, uint32_t capacity)
{
    if (!capacity) return;
    const uint32_t n = std::min<uint32_t>(static_cast<uint32_t>(text.size()), capacity - 1);
    std::memcpy(Ptr(address), text.data(), n);
    Wr8(address + n, 0);
}

double RdF80(uint32_t a)
{
    uint64_t mantissa;
    uint16_t se;
    std::memcpy(&mantissa, Ptr(a), 8);
    std::memcpy(&se, Ptr(a + 8), 2);
    const bool negative = se & 0x8000;
    const int exponent = se & 0x7FFF;
    double v;
    if (exponent == 0 && mantissa == 0) v = 0.0;
    else if (exponent == 0x7FFF) v = (mantissa << 1) ? std::nan("") : HUGE_VAL;
    else v = std::ldexp(static_cast<double>(mantissa), exponent - 16383 - 63);
    return negative ? -v : v;
}

void WrF80(uint32_t a, double v)
{
    uint64_t mantissa = 0;
    uint16_t se = 0;
    if (std::signbit(v)) se = 0x8000;
    const double m = std::fabs(v);
    if (std::isnan(v)) { se |= 0x7FFF; mantissa = 0xC000000000000000ull; }
    else if (std::isinf(v)) { se |= 0x7FFF; mantissa = 0x8000000000000000ull; }
    else if (m != 0.0) {
        int e;
        const double f = std::frexp(m, &e); // m = f * 2^e, 0.5 <= f < 1
        mantissa = static_cast<uint64_t>(std::ldexp(f, 64));
        se |= static_cast<uint16_t>(e - 1 + 16383);
    }
    std::memcpy(Ptr(a), &mantissa, 8);
    std::memcpy(Ptr(a + 8), &se, 2);
}

// ------------------------------------------------------------------ threads

namespace {
std::atomic<uint32_t> g_threadCount{0};

uint32_t CreateTib(uint32_t stackTop, uint32_t stackBottom)
{
    const uint32_t tib = GuestAlloc(0x1000, 0x1000);
    std::memset(Ptr(tib), 0, 0x1000);
    Wr32(tib + 0x00, 0xFFFFFFFFu); // end of the SEH chain
    Wr32(tib + 0x04, stackTop);
    Wr32(tib + 0x08, stackBottom);
    Wr32(tib + 0x18, tib);
    Wr32(tib + 0x2C, GuestAlloc(0x100, 16)); // pointer to the TLS array
    return tib;
}

struct ThreadStart {
    uint32_t start;
    uint32_t parameter;
    uint32_t stackSize;
};

DWORD WINAPI GuestThreadMain(void* raw)
{
    const ThreadStart info = *static_cast<ThreadStart*>(raw);
    delete static_cast<ThreadStart*>(raw);
    Cpu cpu;
    cpu.threadIndex = ++g_threadCount;
    t_cpu = &cpu;
    const uint32_t size = std::max<uint32_t>(RoundUp(info.stackSize, 0x10000), 0x40000);
    const uint32_t stack = GuestVirtualAlloc(0, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    cpu.r[ESP] = stack + size - 16;
    cpu.fsBase = CreateTib(stack + size, stack);
    Push32(cpu, info.parameter);
    Push32(cpu, 0xFFFFFFFFu);
    Dispatch(cpu, info.start);
    return cpu.r[EAX];
}
} // namespace

uint32_t StartGuestThread(uint32_t start, uint32_t parameter, uint32_t stackSize, bool suspended, uint32_t* threadId)
{
    DWORD id = 0;
    HANDLE h = CreateThread(nullptr, 0, GuestThreadMain, new ThreadStart{start, parameter, stackSize},
        suspended ? CREATE_SUSPENDED : 0, &id);
    if (threadId) *threadId = id;
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(h));
}

const std::wstring& GameDirectory() { return g_gameDirectory; }
const std::wstring& ExecutablePath() { return g_executablePath; }

} // namespace guest

// ------------------------------------------------------------------ startup

using namespace guest;

namespace {

std::vector<uint8_t> ReadFileBytes(const std::wstring& path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), {});
}

bool LoadImage(const std::vector<uint8_t>& file)
{
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(file.data());
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(file.data() + dos->e_lfanew);
    const auto& opt = nt->OptionalHeader;
    if (opt.ImageBase != kImageBase) return false;
    const uint32_t imageSize = (opt.SizeOfImage + 0xFFF) & ~0xFFFu;
    if (!VirtualAlloc(g_memory + kImageBase, imageSize, MEM_COMMIT, PAGE_READWRITE)) return false;
    std::memcpy(Ptr(kImageBase), file.data(), std::min<size_t>(opt.SizeOfHeaders, file.size()));
    const auto* section = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section) {
        if (!section->PointerToRawData || !section->SizeOfRawData) continue;
        const size_t n = std::min<size_t>(section->SizeOfRawData, file.size() - section->PointerToRawData);
        std::memcpy(Ptr(kImageBase + section->VirtualAddress), file.data() + section->PointerToRawData, n);
    }
    // Thunks for the imports.
    for (size_t i = 0; i < g_importCount; ++i) {
        const auto& imp = g_imports[i];
        const std::string name = *imp.name ? std::string(imp.name) : "#" + std::to_string(imp.ordinal);
        Wr32(imp.slot, ImportAddress(imp.dll, name));
    }
    return true;
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    // Without an argument: the game prepared by dc-prepare in "game" next to this executable, or dc.exe
    // in the current folder.
    std::wstring exe = L"dc.exe";
    if (argc > 1) {
        exe = argv[1];
    } else {
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        const auto prepared = std::filesystem::path(self).parent_path() / L"game" / L"dc.exe";
        std::error_code ec;
        if (std::filesystem::exists(prepared, ec)) exe = prepared.wstring();
    }
    wchar_t full[MAX_PATH];
    GetFullPathNameW(exe.c_str(), MAX_PATH, full, nullptr);
    g_executablePath = full;
    g_gameDirectory = std::filesystem::path(g_executablePath).parent_path().wstring();

    wchar_t logPath[MAX_PATH];
    GetModuleFileNameW(nullptr, logPath, MAX_PATH);
    const auto logFile = std::filesystem::path(logPath).replace_filename(L"dc-native.log");
    // Each concurrent run uses its own log: the second one gets the process id in its name.
    g_log = _wfsopen(logFile.c_str(), L"w", _SH_DENYWR);
    if (!g_log) {
        auto alternative = logFile;
        alternative.replace_filename(L"dc-native-" + std::to_wstring(GetCurrentProcessId()) + L".log");
        g_log = _wfsopen(alternative.c_str(), L"w", _SH_DENYWR);
    }

    char trace[8] = {};
    if (GetEnvironmentVariableA("DC_TRACE_IMPORTS", trace, sizeof(trace)) && trace[0] == '1') g_traceImports = true;

    const auto file = ReadFileBytes(g_executablePath);
    if (file.empty()) {
        Log("Could not read %ls\n", g_executablePath.c_str());
        const std::wstring text = L"The game's dc.exe was not found at:\n" + g_executablePath +
            L"\n\nPrepare the game from the CD image with build-from-cd.cmd, which puts it in the \"game\" "
            L"folder next to dc-native.exe, or pass the path of an installed dc.exe as an argument:\n\n"
            L"dc-native.exe \"C:\\Games\\Dark Colony\\dc.exe\"";
        MessageBoxW(nullptr, text.c_str(), L"Dark Colony (translated)", MB_ICONWARNING);
        return 2;
    }
    const auto hash = Sha256(file);
    if (hash != kSupportedSha256) {
        Log("Unsupported dc.exe revision (SHA-256 %s).\n", hash.c_str());
        MessageBoxW(nullptr, (L"This dc.exe is not the supported revision:\n" + g_executablePath).c_str(),
            L"Dark Colony (translated)", MB_ICONWARNING);
        return 2;
    }

    g_memory = static_cast<uint8_t*>(VirtualAlloc(nullptr, uint64_t{1} << 32, MEM_RESERVE, PAGE_NOACCESS));
    if (!g_memory) {
        Log("Could not reserve 4 GiB for guest memory.\n");
        return 4;
    }
    AddVectoredExceptionHandler(1, AccessViolation);
    VirtualAlloc(g_memory + kMainStackBase, kMainStackSize, MEM_COMMIT, PAGE_READWRITE);
    VirtualAlloc(g_memory + kHostArenaBase, kHostArenaEnd - kHostArenaBase, MEM_COMMIT, PAGE_READWRITE);
    if (!LoadImage(file)) {
        Log("Failed to load the dc.exe image.\n");
        return 4;
    }
    SetCurrentDirectoryW(g_gameDirectory.c_str());
    LoadSettings();

    static Cpu cpu;
    cpu.threadIndex = 0;
    t_cpu = &cpu;
    cpu.r[ESP] = kMainStackBase + kMainStackSize - 16;
    cpu.fsBase = CreateTib(kMainStackBase + kMainStackSize, kMainStackBase);
    Push32(cpu, 0xFFFFFFFFu);
    Log("Starting translated dc.exe (%zu routines) at %08X.\n", g_liftedCount, kImageEntry);
    Dispatch(cpu, kImageEntry);
    Log("The entry routine returned with EAX=%08X.\n", cpu.r[EAX]);
    return static_cast<int>(cpu.r[EAX]);
}

// ------------------------------------------------------------------ emulated COM objects

#include "host-com.h"

namespace guest {

uint32_t UnimplementedAddress(const std::string& name)
{
    return HostAddress(name, UnimplementedImport);
}

uint32_t BuildVtable(const char* iface, std::initializer_list<Method> methods)
{
    const uint32_t table = GuestAlloc(static_cast<uint32_t>(methods.size() * 4), 4);
    uint32_t slot = table;
    for (const auto& m : methods) {
        const std::string name = std::string(iface) + "::" + m.name;
        Wr32(slot, m.fn ? HostAddress(name, m.fn) : UnimplementedAddress(name));
        slot += 4;
    }
    return table;
}

namespace {
std::mutex g_objectLock;
std::vector<HostObject*> g_objects;
} // namespace

uint32_t WrapObject(HostObject* object, uint32_t vtable)
{
    std::lock_guard lock(g_objectLock);
    g_objects.push_back(object);
    const uint32_t guestThis = GuestAlloc(8, 4);
    Wr32(guestThis, vtable);
    Wr32(guestThis + 4, static_cast<uint32_t>(g_objects.size()));
    object->guestThis = guestThis;
    return guestThis;
}

HostObject* LookupObject(uint32_t guestThis)
{
    if (!guestThis) return nullptr;
    std::lock_guard lock(g_objectLock);
    const uint32_t id = Rd32(guestThis + 4);
    return id && id <= g_objects.size() ? g_objects[id - 1] : nullptr;
}

void ComAddRef(Cpu& c)
{
    HostObject* o = LookupObject(Arg(c, 0));
    Return(c, o ? ++o->refs : 0, 1);
}

void ComRelease(Cpu& c)
{
    HostObject* o = LookupObject(Arg(c, 0));
    // Objects stay alive: the guest-side handle remains valid for late uses.
    Return(c, o && o->refs ? --o->refs : 0, 1);
}

} // namespace guest
