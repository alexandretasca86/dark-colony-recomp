// Runtime services used by the Windows API implementations for the translated code.
#pragma once

#include "guest-cpu.h"

#include <cstdio>
#include <string>

namespace guest {

using HostFn = void (*)(Cpu&);

// Thunks to host functions start at this address; the translated code never executes them.
constexpr uint32_t kHostThunkBase = 0xFFF00000u;
constexpr uint32_t kImageBase = 0x00400000u;

// Arguments of a stdcall/cdecl call: [ESP] is the return address.
inline uint32_t Arg(const Cpu& c, unsigned i) { return Rd32(c.r[ESP] + 4 + 4 * i); }
// stdcall return: the callee pops the arguments.
inline void Return(Cpu& c, uint32_t eax, unsigned argumentCount)
{
    c.r[EAX] = eax;
    c.r[ESP] += 4 + 4 * argumentCount;
}
// cdecl return: the caller pops the arguments.
inline void ReturnCdecl(Cpu& c, uint32_t eax)
{
    c.r[EAX] = eax;
    c.r[ESP] += 4;
}

// Registers a host function and returns the address of its thunk in guest space.
uint32_t HostAddress(const std::string& name, HostFn fn);
// Thunk address for an import DLL!name (or DLL!#ordinal); creates a stub if there is no implementation.
uint32_t ImportAddress(const std::string& dll, const std::string& name);

// Guest memory.
uint32_t GuestAlloc(uint32_t size, uint32_t align = 16);         // host block in guest space
void GuestFree(uint32_t address);
uint32_t GuestBlockSize(uint32_t address);
uint32_t GuestVirtualAlloc(uint32_t address, uint32_t size, uint32_t type, uint32_t protect);
bool GuestVirtualFree(uint32_t address, uint32_t size, uint32_t type);
bool GuestCommitted(uint32_t address, uint32_t size);
uint32_t GuestString(const std::string& text); // permanent zero-terminated copy
std::string ReadString(uint32_t address, size_t limit = 4096);
void WriteString(uint32_t address, const std::string& text, uint32_t capacity);

// Execution.
Cpu& CurrentCpu();
uint32_t CallGuest(Cpu& c, uint32_t function, std::initializer_list<uint32_t> stdcallArgs);
uint32_t StartGuestThread(uint32_t start, uint32_t parameter, uint32_t stackSize, bool suspended, uint32_t* threadId);

// Diagnostics.
void Log(const char* format, ...);
extern bool g_traceImports;

// Environment.
const std::wstring& GameDirectory();
// Host path for a path the game passes to a file function: paths on the game CD lead into the
// virtual CD folder ([Media] CdFolder). onCd tells whether the path is on the (read-only) CD.
std::string HostFilePath(const std::string& path, bool* onCd = nullptr);
const std::wstring& ExecutablePath();

} // namespace guest

#define GUEST_CONCAT2(a, b) a##b
#define GUEST_CONCAT(a, b) GUEST_CONCAT2(a, b)
namespace guest {
struct HostRegistrar {
    HostRegistrar(const char* dll, const char* name, HostFn fn);
};
}
// Implementation of an import: HOST_IMPORT("KERNEL32.dll", GetVersion) { ... }
#define HOST_IMPORT(dll, name)                                                                     \
    static void GUEST_CONCAT(Host_, name)(::guest::Cpu & c);                                       \
    static ::guest::HostRegistrar GUEST_CONCAT(HostReg_, name)(dll, #name, GUEST_CONCAT(Host_, name)); \
    static void GUEST_CONCAT(Host_, name)(::guest::Cpu & c)
#define HOST_IMPORT_ORDINAL(dll, ordinal, ident)                                                    \
    static void GUEST_CONCAT(Host_, ident)(::guest::Cpu & c);                                       \
    static ::guest::HostRegistrar GUEST_CONCAT(HostReg_, ident)(dll, "#" #ordinal, GUEST_CONCAT(Host_, ident)); \
    static void GUEST_CONCAT(Host_, ident)(::guest::Cpu & c)
