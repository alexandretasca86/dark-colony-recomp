// Guest CPU state and the operations used by the C++ code generated from dc.exe.
// Guest memory is a 4 GiB range reserved in the x64 process: x86 address A
// maps to GuestMemory() + A. The PE sections sit at their original addresses.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <type_traits>

namespace guest {

enum : unsigned { EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI };

struct Fpu {
    double st[8] = {};
    unsigned top = 0;
    uint16_t cw = 0x037F;
    uint16_t sw = 0;
    uint8_t tag = 0xFF; // bit i = physical register i empty (diagnostics only)
};

struct Cpu {
    uint32_t r[8] = {};
    uint8_t cf = 0, zf = 0, sf = 0, of = 0, pf = 0, af = 0, df = 0;
    uint32_t fsBase = 0;
    Fpu fpu;
    uint32_t threadIndex = 0;
    uint32_t lastReturn = 0; // diagnostics: address popped by the last RET
};

extern uint8_t* g_memory;

[[noreturn]] void Trap(Cpu& c, uint32_t address, const char* reason);
void Dispatch(Cpu& c, uint32_t target);
void CheckReturn(Cpu& c, uint32_t expected, uint32_t site);

// Optional stack check after instructions that write ESP directly.
#ifdef GUEST_DEBUG_ESP
void EspCheckFailed(Cpu& c, uint32_t site);
#define GUEST_ESP_CHECK(site) do { if (c.r[4] - 0x00100000u > 0x00200000u && c.r[4] < 0x01000000u) ::guest::EspCheckFailed(c, site); } while (0)
void ReturnCheckFailed(Cpu& c, uint32_t expected, uint32_t site);
#define GUEST_RET_RECORD() (c.lastReturn = ::guest::Rd32(c.r[4]))
#define GUEST_RET_CHECK(expected, site) do { if (c.lastReturn != (expected)) ::guest::ReturnCheckFailed(c, expected, site); } while (0)
void FrameCheckFailed(Cpu& c, uint32_t entryEsp, uint32_t site);
#define GUEST_FRAME_ENTER() const uint32_t guestEntryEsp = c.r[4]
#define GUEST_FRAME_CHECK(site) do { if (c.r[4] != guestEntryEsp) ::guest::FrameCheckFailed(c, guestEntryEsp, site); } while (0)
#else
#define GUEST_FRAME_ENTER() ((void)0)
#define GUEST_FRAME_CHECK(site) do {} while (0)
#define GUEST_ESP_CHECK(site) do {} while (0)
#define GUEST_RET_RECORD() ((void)0)
#define GUEST_RET_CHECK(expected, site) do {} while (0)
#endif

// ---- memory ----
inline uint8_t* Ptr(uint32_t a) { return g_memory + a; }
inline uint8_t Rd8(uint32_t a) { return g_memory[a]; }
inline uint16_t Rd16(uint32_t a) { uint16_t v; std::memcpy(&v, g_memory + a, 2); return v; }
inline uint32_t Rd32(uint32_t a) { uint32_t v; std::memcpy(&v, g_memory + a, 4); return v; }
inline uint64_t Rd64(uint32_t a) { uint64_t v; std::memcpy(&v, g_memory + a, 8); return v; }
inline void Wr8(uint32_t a, uint8_t v) { g_memory[a] = v; }
inline void Wr16(uint32_t a, uint16_t v) { std::memcpy(g_memory + a, &v, 2); }
inline void Wr32(uint32_t a, uint32_t v) { std::memcpy(g_memory + a, &v, 4); }
inline void Wr64(uint32_t a, uint64_t v) { std::memcpy(g_memory + a, &v, 8); }

template <class T> inline T Rd(uint32_t a) { T v; std::memcpy(&v, g_memory + a, sizeof(T)); return v; }
template <class T> inline void Wr(uint32_t a, T v) { std::memcpy(g_memory + a, &v, sizeof(T)); }

// ---- partial registers ----
inline uint8_t R8(const Cpu& c, unsigned i) { return static_cast<uint8_t>(c.r[i & 3] >> (i < 4 ? 0 : 8)); }
inline void SetR8(Cpu& c, unsigned i, uint8_t v)
{
    if (i < 4) c.r[i] = (c.r[i] & 0xFFFFFF00u) | v;
    else c.r[i & 3] = (c.r[i & 3] & 0xFFFF00FFu) | (uint32_t{v} << 8);
}
inline uint16_t R16(const Cpu& c, unsigned i) { return static_cast<uint16_t>(c.r[i]); }
inline void SetR16(Cpu& c, unsigned i, uint16_t v) { c.r[i] = (c.r[i] & 0xFFFF0000u) | v; }

// ---- stack ----
inline void Push32(Cpu& c, uint32_t v) { c.r[ESP] -= 4; Wr32(c.r[ESP], v); }
inline uint32_t Pop32(Cpu& c) { const uint32_t v = Rd32(c.r[ESP]); c.r[ESP] += 4; return v; }
inline void Push16(Cpu& c, uint16_t v) { c.r[ESP] -= 2; Wr16(c.r[ESP], v); }
inline uint16_t Pop16(Cpu& c) { const uint16_t v = Rd16(c.r[ESP]); c.r[ESP] += 2; return v; }

// ---- flags ----
template <class T> constexpr unsigned Bits = sizeof(T) * 8;
template <class T> inline uint8_t Msb(T v) { return static_cast<uint8_t>((v >> (Bits<T> - 1)) & 1); }
inline uint8_t Parity(uint32_t v)
{
    uint8_t b = static_cast<uint8_t>(v);
    b ^= b >> 4; b ^= b >> 2; b ^= b >> 1;
    return static_cast<uint8_t>(~b & 1);
}
template <class T> inline void SetZS(Cpu& c, T r) { c.zf = r == 0; c.sf = Msb(r); c.pf = Parity(r); }

template <class T> inline T Add(Cpu& c, T a, T b)
{
    const T r = static_cast<T>(a + b);
    c.cf = r < a; c.of = Msb(static_cast<T>(~(a ^ b) & (a ^ r))); c.af = ((a ^ b ^ r) >> 4) & 1;
    SetZS(c, r);
    return r;
}
template <class T> inline T Adc(Cpu& c, T a, T b)
{
    const T carry = c.cf;
    const T r = static_cast<T>(a + b + carry);
    c.cf = carry ? r <= a : r < a; c.of = Msb(static_cast<T>(~(a ^ b) & (a ^ r))); c.af = ((a ^ b ^ r) >> 4) & 1;
    SetZS(c, r);
    return r;
}
template <class T> inline T Sub(Cpu& c, T a, T b)
{
    const T r = static_cast<T>(a - b);
    c.cf = a < b; c.of = Msb(static_cast<T>((a ^ b) & (a ^ r))); c.af = ((a ^ b ^ r) >> 4) & 1;
    SetZS(c, r);
    return r;
}
template <class T> inline T Sbb(Cpu& c, T a, T b)
{
    const T borrow = c.cf;
    const T r = static_cast<T>(a - b - borrow);
    c.cf = borrow ? a <= b : a < b; c.of = Msb(static_cast<T>((a ^ b) & (a ^ r))); c.af = ((a ^ b ^ r) >> 4) & 1;
    SetZS(c, r);
    return r;
}
template <class T> inline T Logic(Cpu& c, T r) { c.cf = 0; c.of = 0; c.af = 0; SetZS(c, r); return r; }
template <class T> inline T Inc(Cpu& c, T a)
{
    const T r = static_cast<T>(a + 1);
    c.of = r == static_cast<T>(T{1} << (Bits<T> - 1)); c.af = (r & 15) == 0;
    SetZS(c, r);
    return r;
}
template <class T> inline T Dec(Cpu& c, T a)
{
    const T r = static_cast<T>(a - 1);
    c.of = a == static_cast<T>(T{1} << (Bits<T> - 1)); c.af = (a & 15) == 0;
    SetZS(c, r);
    return r;
}
template <class T> inline T Neg(Cpu& c, T a)
{
    const T r = static_cast<T>(T{0} - a);
    c.cf = a != 0; c.of = a == static_cast<T>(T{1} << (Bits<T> - 1)); c.af = (a & 15) != 0;
    SetZS(c, r);
    return r;
}

template <class T> inline T Shl(Cpu& c, T a, uint8_t count)
{
    const unsigned n = count & 31;
    if (!n) return a;
    const uint64_t wide = static_cast<uint64_t>(a) << n;
    const T r = static_cast<T>(wide);
    c.cf = n <= Bits<T> ? static_cast<uint8_t>((wide >> Bits<T>) & 1) : 0;
    c.of = static_cast<uint8_t>(Msb(r) ^ c.cf);
    SetZS(c, r);
    return r;
}
template <class T> inline T Shr(Cpu& c, T a, uint8_t count)
{
    const unsigned n = count & 31;
    if (!n) return a;
    const T r = n >= Bits<T> ? T{0} : static_cast<T>(a >> n);
    c.cf = n <= Bits<T> ? static_cast<uint8_t>((static_cast<uint64_t>(a) >> (n - 1)) & 1) : 0;
    c.of = Msb(a);
    SetZS(c, r);
    return r;
}
template <class T> inline T Sar(Cpu& c, T a, uint8_t count)
{
    using S = std::make_signed_t<T>;
    const unsigned n = count & 31;
    if (!n) return a;
    const int64_t s = static_cast<S>(a);
    const unsigned m = n >= Bits<T> ? Bits<T> - 1 : n;
    const T r = static_cast<T>(s >> m);
    c.cf = static_cast<uint8_t>((s >> (n >= Bits<T> ? Bits<T> - 1 : n - 1)) & 1);
    c.of = 0;
    SetZS(c, r);
    return r;
}
template <class T> inline T Rol(Cpu& c, T a, uint8_t count)
{
    const unsigned n = (count & 31) % Bits<T>;
    if (!(count & 31)) return a;
    const T r = n ? static_cast<T>((a << n) | (a >> (Bits<T> - n))) : a;
    c.cf = r & 1;
    c.of = static_cast<uint8_t>(Msb(r) ^ c.cf);
    return r;
}
template <class T> inline T Ror(Cpu& c, T a, uint8_t count)
{
    const unsigned n = (count & 31) % Bits<T>;
    if (!(count & 31)) return a;
    const T r = n ? static_cast<T>((a >> n) | (a << (Bits<T> - n))) : a;
    c.cf = Msb(r);
    c.of = static_cast<uint8_t>(Msb(r) ^ ((r >> (Bits<T> - 2)) & 1));
    return r;
}
template <class T> inline T Rcl(Cpu& c, T a, uint8_t count)
{
    unsigned n = (count & 31) % (Bits<T> + 1);
    T r = a;
    while (n--) {
        const uint8_t out = Msb(r);
        r = static_cast<T>((r << 1) | c.cf);
        c.cf = out;
    }
    c.of = static_cast<uint8_t>(Msb(r) ^ c.cf);
    return r;
}
template <class T> inline T Rcr(Cpu& c, T a, uint8_t count)
{
    unsigned n = (count & 31) % (Bits<T> + 1);
    T r = a;
    if (n) c.of = static_cast<uint8_t>(Msb(r) ^ c.cf);
    while (n--) {
        const uint8_t out = r & 1;
        r = static_cast<T>((r >> 1) | (static_cast<T>(c.cf) << (Bits<T> - 1)));
        c.cf = out;
    }
    return r;
}

// Multiplication and division using the accumulator
inline void Mul32(Cpu& c, uint32_t v)
{
    const uint64_t p = static_cast<uint64_t>(c.r[EAX]) * v;
    c.r[EAX] = static_cast<uint32_t>(p); c.r[EDX] = static_cast<uint32_t>(p >> 32);
    c.cf = c.of = c.r[EDX] != 0;
}
inline void Imul1_32(Cpu& c, uint32_t v)
{
    const int64_t p = static_cast<int64_t>(static_cast<int32_t>(c.r[EAX])) * static_cast<int32_t>(v);
    c.r[EAX] = static_cast<uint32_t>(p); c.r[EDX] = static_cast<uint32_t>(static_cast<uint64_t>(p) >> 32);
    c.cf = c.of = p != static_cast<int32_t>(p);
}
inline void Mul8(Cpu& c, uint8_t v)
{
    const uint16_t p = static_cast<uint16_t>(R8(c, 0) * v);
    SetR16(c, EAX, p);
    c.cf = c.of = (p >> 8) != 0;
}
inline void Imul1_8(Cpu& c, uint8_t v)
{
    const int16_t p = static_cast<int16_t>(static_cast<int8_t>(R8(c, 0)) * static_cast<int8_t>(v));
    SetR16(c, EAX, static_cast<uint16_t>(p));
    c.cf = c.of = p != static_cast<int8_t>(p);
}
inline void Mul16(Cpu& c, uint16_t v)
{
    const uint32_t p = static_cast<uint32_t>(R16(c, EAX)) * v;
    SetR16(c, EAX, static_cast<uint16_t>(p)); SetR16(c, EDX, static_cast<uint16_t>(p >> 16));
    c.cf = c.of = (p >> 16) != 0;
}
inline void Imul1_16(Cpu& c, uint16_t v)
{
    const int32_t p = static_cast<int16_t>(R16(c, EAX)) * static_cast<int16_t>(v);
    SetR16(c, EAX, static_cast<uint16_t>(p)); SetR16(c, EDX, static_cast<uint16_t>(static_cast<uint32_t>(p) >> 16));
    c.cf = c.of = p != static_cast<int16_t>(p);
}
template <class T> inline T Imul(Cpu& c, T a, T b)
{
    using S = std::make_signed_t<T>;
    const int64_t p = static_cast<int64_t>(static_cast<S>(a)) * static_cast<S>(b);
    c.cf = c.of = p != static_cast<S>(p);
    return static_cast<T>(p);
}
inline void Div32(Cpu& c, uint32_t v, uint32_t site)
{
    if (!v) Trap(c, site, "division by zero");
    const uint64_t n = (static_cast<uint64_t>(c.r[EDX]) << 32) | c.r[EAX];
    const uint64_t q = n / v;
    if (q > 0xFFFFFFFFull) Trap(c, site, "division overflow");
    c.r[EAX] = static_cast<uint32_t>(q); c.r[EDX] = static_cast<uint32_t>(n % v);
}
inline void Idiv32(Cpu& c, uint32_t v, uint32_t site)
{
    if (!v) Trap(c, site, "division by zero");
    const int64_t n = static_cast<int64_t>((static_cast<uint64_t>(c.r[EDX]) << 32) | c.r[EAX]);
    const int64_t d = static_cast<int32_t>(v);
    if (n == INT64_MIN && d == -1) Trap(c, site, "division overflow");
    const int64_t q = n / d;
    if (q != static_cast<int32_t>(q)) Trap(c, site, "division overflow");
    c.r[EAX] = static_cast<uint32_t>(q); c.r[EDX] = static_cast<uint32_t>(n % d);
}
inline void Div8(Cpu& c, uint8_t v, uint32_t site)
{
    if (!v) Trap(c, site, "division by zero");
    const uint16_t n = R16(c, EAX);
    const unsigned q = n / v;
    if (q > 0xFF) Trap(c, site, "division overflow");
    SetR8(c, 0, static_cast<uint8_t>(q)); SetR8(c, 4, static_cast<uint8_t>(n % v));
}
inline void Idiv8(Cpu& c, uint8_t v, uint32_t site)
{
    if (!v) Trap(c, site, "division by zero");
    const int n = static_cast<int16_t>(R16(c, EAX));
    const int d = static_cast<int8_t>(v);
    const int q = n / d;
    if (q != static_cast<int8_t>(q)) Trap(c, site, "division overflow");
    SetR8(c, 0, static_cast<uint8_t>(q)); SetR8(c, 4, static_cast<uint8_t>(n % d));
}
inline void Div16(Cpu& c, uint16_t v, uint32_t site)
{
    if (!v) Trap(c, site, "division by zero");
    const uint32_t n = (static_cast<uint32_t>(R16(c, EDX)) << 16) | R16(c, EAX);
    const uint32_t q = n / v;
    if (q > 0xFFFF) Trap(c, site, "division overflow");
    SetR16(c, EAX, static_cast<uint16_t>(q)); SetR16(c, EDX, static_cast<uint16_t>(n % v));
}
inline void Idiv16(Cpu& c, uint16_t v, uint32_t site)
{
    if (!v) Trap(c, site, "division by zero");
    const int32_t n = static_cast<int32_t>((static_cast<uint32_t>(R16(c, EDX)) << 16) | R16(c, EAX));
    const int32_t d = static_cast<int16_t>(v);
    const int32_t q = n / d;
    if (q != static_cast<int16_t>(q)) Trap(c, site, "division overflow");
    SetR16(c, EAX, static_cast<uint16_t>(q)); SetR16(c, EDX, static_cast<uint16_t>(n % d));
}

// ---- integer flags as a packed word (SAHF/LAHF/PUSHFD) ----
inline uint32_t PackFlags(const Cpu& c)
{
    return 0x202u | c.cf | (c.pf << 2) | (c.af << 4) | (c.zf << 6) | (c.sf << 7) | (c.df << 10) | (c.of << 11);
}
inline void UnpackFlags(Cpu& c, uint32_t f, bool all)
{
    c.cf = f & 1; c.pf = (f >> 2) & 1; c.af = (f >> 4) & 1; c.zf = (f >> 6) & 1; c.sf = (f >> 7) & 1;
    if (all) { c.df = (f >> 10) & 1; c.of = (f >> 11) & 1; }
}

// ---- string instructions ----
template <class T> inline void Movs(Cpu& c)
{
    Wr<T>(c.r[EDI], Rd<T>(c.r[ESI]));
    const uint32_t d = c.df ? static_cast<uint32_t>(-static_cast<int32_t>(sizeof(T))) : sizeof(T);
    c.r[ESI] += d; c.r[EDI] += d;
}
template <class T> inline void RepMovs(Cpu& c)
{
    uint32_t n = c.r[ECX];
    if (!n) return;
    if (!c.df) {
        // Copying element by element preserves x86 overlap semantics.
        const uint32_t dst = c.r[EDI], src = c.r[ESI];
        const uint32_t bytes = n * static_cast<uint32_t>(sizeof(T));
        if (dst + bytes <= src || src + bytes <= dst) {
            std::memcpy(Ptr(dst), Ptr(src), bytes);
        } else {
            for (uint32_t i = 0; i < bytes; i += sizeof(T)) Wr<T>(dst + i, Rd<T>(src + i));
        }
        c.r[ESI] += bytes; c.r[EDI] += bytes;
    } else {
        while (n--) Movs<T>(c);
    }
    c.r[ECX] = 0;
}
template <class T> inline void Stos(Cpu& c)
{
    Wr<T>(c.r[EDI], static_cast<T>(c.r[EAX]));
    c.r[EDI] += c.df ? static_cast<uint32_t>(-static_cast<int32_t>(sizeof(T))) : sizeof(T);
}
template <class T> inline void RepStos(Cpu& c)
{
    while (c.r[ECX]) { Stos<T>(c); --c.r[ECX]; }
}
template <class T> inline void Lods(Cpu& c)
{
    const T v = Rd<T>(c.r[ESI]);
    if constexpr (sizeof(T) == 1) SetR8(c, 0, v);
    else if constexpr (sizeof(T) == 2) SetR16(c, EAX, v);
    else c.r[EAX] = v;
    c.r[ESI] += c.df ? static_cast<uint32_t>(-static_cast<int32_t>(sizeof(T))) : sizeof(T);
}
template <class T> inline void Scas(Cpu& c)
{
    Sub<T>(c, static_cast<T>(c.r[EAX]), Rd<T>(c.r[EDI]));
    c.r[EDI] += c.df ? static_cast<uint32_t>(-static_cast<int32_t>(sizeof(T))) : sizeof(T);
}
template <class T> inline void Cmps(Cpu& c)
{
    Sub<T>(c, Rd<T>(c.r[ESI]), Rd<T>(c.r[EDI]));
    const uint32_t d = c.df ? static_cast<uint32_t>(-static_cast<int32_t>(sizeof(T))) : sizeof(T);
    c.r[ESI] += d; c.r[EDI] += d;
}
// REPE (wantZero = true) or REPNE (wantZero = false)
template <class T> inline void RepScas(Cpu& c, bool wantZero)
{
    while (c.r[ECX]) {
        Scas<T>(c);
        --c.r[ECX];
        if (c.zf != static_cast<uint8_t>(wantZero)) break;
    }
}
template <class T> inline void RepCmps(Cpu& c, bool wantZero)
{
    while (c.r[ECX]) {
        Cmps<T>(c);
        --c.r[ECX];
        if (c.zf != static_cast<uint8_t>(wantZero)) break;
    }
}

// ---- x87 ----
inline double& St(Cpu& c, unsigned i) { return c.fpu.st[(c.fpu.top + i) & 7]; }
inline void FPush(Cpu& c, double v) { c.fpu.top = (c.fpu.top - 1) & 7; c.fpu.st[c.fpu.top] = v; }
inline double FPop(Cpu& c) { const double v = c.fpu.st[c.fpu.top]; c.fpu.top = (c.fpu.top + 1) & 7; return v; }
inline float RdF32(uint32_t a) { return Rd<float>(a); }
inline double RdF64(uint32_t a) { return Rd<double>(a); }
inline void WrF32(uint32_t a, double v) { Wr<float>(a, static_cast<float>(v)); }
inline void WrF64(uint32_t a, double v) { Wr<double>(a, v); }
double RdF80(uint32_t a);
void WrF80(uint32_t a, double v);

inline double FRound(const Cpu& c, double v)
{
    switch ((c.fpu.cw >> 10) & 3) {
    case 0: return std::nearbyint(v); // the process default mode is round-to-nearest-even
    case 1: return std::floor(v);
    case 2: return std::ceil(v);
    default: return std::trunc(v);
    }
}
template <class T> inline T FToInt(const Cpu& c, double v)
{
    const double r = FRound(c, v);
    using S = std::make_signed_t<T>;
    constexpr double lo = static_cast<double>(std::numeric_limits<S>::min());
    constexpr double hi = static_cast<double>(std::numeric_limits<S>::max());
    if (!(r >= lo && r <= hi)) return static_cast<T>(std::numeric_limits<S>::min());
    return static_cast<T>(static_cast<S>(r));
}
inline void FCompare(Cpu& c, double a, double b)
{
    c.fpu.sw &= static_cast<uint16_t>(~0x4500u);
    if (std::isnan(a) || std::isnan(b)) c.fpu.sw |= 0x4500;
    else if (a < b) c.fpu.sw |= 0x0100;
    else if (a == b) c.fpu.sw |= 0x4000;
}
inline uint16_t FStatus(const Cpu& c) { return static_cast<uint16_t>((c.fpu.sw & ~0x3800u) | ((c.fpu.top & 7) << 11)); }

} // namespace guest
