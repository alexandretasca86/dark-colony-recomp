// Full dc.exe translator: discovers the reachable code and generates C++ for every routine.
//
// Usage: lift-program.exe <dc.exe> <output folder> [extra-roots.txt]
//
// Discovery roots:
//   - the PE entry point;
//   - direct CALL targets;
//   - relocated immediates that point into code (function pointers passed as arguments);
//   - relocated pointers in data sections that point into code (callback tables, vtables);
//   - addresses listed in the extra roots file (one hexadecimal address per line).
// Table-driven indirect jumps become a switch over local labels. A jump to another routine's
// entry becomes a tail call. Instructions that fail to decode become traps in the generated code.

#include "pe32-image.h"
#include "x86-decoder.h"

#include <cstdio>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>
#include <unordered_map>

using namespace x86;

namespace {

std::string Hex(uint32_t v)
{
    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "%08X", v);
    return buffer;
}
std::string Lit(uint32_t v)
{
    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "0x%Xu", v);
    return buffer;
}

struct Image {
    explicit Image(const std::filesystem::path& path) : pe(path)
    {
        base = pe.Header().ImageBase;
        entry = base + pe.Header().AddressOfEntryPoint;
        for (const auto& s : pe.Sections()) {
            const uint32_t begin = base + s.VirtualAddress;
            const uint32_t size = std::max<uint32_t>(s.Misc.VirtualSize, s.SizeOfRawData);
            const uint32_t fileSize = s.PointerToRawData ? s.SizeOfRawData : 0;
            if (entry >= begin && entry < begin + size) {
                codeBegin = begin;
                codeEnd = begin + fileSize;
            }
            if (fileSize) fileRanges.push_back({begin, begin + fileSize});
        }
        if (!codeBegin) throw std::runtime_error("Code section not found");
        code = pe.FileData(codeBegin - base, codeEnd - codeBegin);
        for (const auto rva : pe.Relocations()) {
            const uint32_t site = base + rva;
            if (!Initialized(site, 4)) continue;
            uint32_t target;
            std::memcpy(&target, pe.FileData(rva, 4), 4);
            relocTarget[site] = target;
        }
    }

    bool InCode(uint32_t a) const { return a >= codeBegin && a < codeEnd; }
    bool Initialized(uint32_t a, uint32_t n) const
    {
        for (const auto& r : fileRanges) if (a >= r.first && a + n <= r.second) return true;
        return false;
    }
    uint32_t Dword(uint32_t a) const
    {
        uint32_t v;
        std::memcpy(&v, pe.FileData(a - base, 4), 4);
        return v;
    }
    Insn Decode(uint32_t a) const
    {
        if (!InCode(a)) {
            Insn i;
            i.address = a;
            i.error = "outside the code section";
            i.length = 1;
            return i;
        }
        return Decoder::Decode(code + (a - codeBegin), codeEnd - a, a);
    }

    Pe32Image pe;
    uint32_t base = 0, entry = 0, codeBegin = 0, codeEnd = 0;
    const BYTE* code = nullptr;
    std::vector<std::pair<uint32_t, uint32_t>> fileRanges;
    std::map<uint32_t, uint32_t> relocTarget; // relocation site -> stored value (address)
};

struct JumpTable {
    uint32_t address = 0;
    std::vector<uint32_t> targets;
    bool bounded = false;
};

class Program {
public:
    explicit Program(const Image& image) : img(image) {}

    const Image& img;
    std::map<uint32_t, Insn> insns;                    // decode cache
    std::set<uint32_t> entries;                        // routine entry points
    std::map<uint32_t, JumpTable> tables;              // jump instruction address -> table
    std::set<uint32_t> tableBytes;                     // table dwords (not code)
    std::set<uint32_t> unresolvedIndirectJumps;
    std::map<uint32_t, std::string> entryOrigins;
    std::vector<std::string> notes;

    const Insn& At(uint32_t a)
    {
        auto it = insns.find(a);
        if (it != insns.end()) return it->second;
        return insns.emplace(a, img.Decode(a)).first->second;
    }

    void AddEntry(uint32_t a, const std::string& why)
    {
        if (!img.InCode(a)) return;
        if (tableBytes.count(a & ~3u)) return;
        if (entries.insert(a).second) {
            entryOrigins[a] = why;
            pending.push_back(a);
        }
    }

    // Relocation in the instruction's immediate field that points into code.
    std::optional<uint32_t> CodePointerImmediate(const Insn& i, const Operand& o) const
    {
        if (o.kind != Kind::Imm || !o.immOffset) return std::nullopt;
        auto it = img.relocTarget.find(i.address + o.immOffset);
        if (it == img.relocTarget.end() || !img.InCode(it->second)) return std::nullopt;
        return it->second;
    }

    std::optional<uint32_t> RelocatedDisp(const Insn& i, const Operand& o) const
    {
        if (o.kind != Kind::Mem || !o.dispOffset) return std::nullopt;
        auto it = img.relocTarget.find(i.address + o.dispOffset);
        if (it == img.relocTarget.end()) return std::nullopt;
        return it->second;
    }

    // Searches the preceding instructions of the linear sequence for a "cmp idx, N" followed by ja/jae.
    std::optional<size_t> SwitchBound(const std::vector<uint32_t>& trail, int indexReg)
    {
        for (size_t k = trail.size(); k-- > 0 && trail.size() - k <= 6;) {
            const auto& i = At(trail[k]);
            if (i.op == Op::Cmp && i.o[0].kind == Kind::Reg && i.o[0].size == 4 && i.o[0].reg == indexReg &&
                i.o[1].kind == Kind::Imm) {
                // look for the branch that follows the cmp
                for (size_t j = k + 1; j < trail.size(); ++j) {
                    const auto& b = At(trail[j]);
                    if (b.op == Op::Jcc && b.cond == 7) return static_cast<size_t>(i.o[1].imm) + 1; // ja
                    if (b.op == Op::Jcc && b.cond == 3) return static_cast<size_t>(i.o[1].imm);     // jae
                }
                return std::nullopt;
            }
            if (i.op == Op::Jmp || i.op == Op::Ret || i.op == Op::JmpIndirect) return std::nullopt;
        }
        return std::nullopt;
    }

    void ResolveTable(const Insn& jmp, const std::vector<uint32_t>& trail)
    {
        if (tables.count(jmp.address)) return;
        // Forms: jmp [disp + idx*4]  or  mov r, [disp + idx*4] ; jmp r
        const Operand* mem = nullptr;
        if (jmp.o[0].kind == Kind::Mem) mem = &jmp.o[0];
        const Insn* load = nullptr;
        if (!mem && jmp.o[0].kind == Kind::Reg) {
            for (size_t k = trail.size(); k-- > 0 && trail.size() - k <= 4;) {
                const auto& i = At(trail[k]);
                if (i.op == Op::Mov && i.o[0].kind == Kind::Reg && i.o[0].reg == jmp.o[0].reg && i.o[0].size == 4) {
                    if (i.o[1].kind == Kind::Mem) { mem = &i.o[1]; load = &i; }
                    break;
                }
            }
        }
        int indexReg = -1;
        if (mem && mem->index >= 0 && mem->scale == 4 && mem->base < 0) {
            indexReg = mem->index;
        } else if (mem && mem->index < 0 && mem->base >= 0) {
            // Form "shl r, 2 ; jmp [r + table]": the index has already been multiplied by 4.
            for (size_t k = trail.size(); k-- > 0 && trail.size() - k <= 4;) {
                const auto& i = At(trail[k]);
                if (i.op == Op::Shl && i.o[0].kind == Kind::Reg && i.o[0].size == 4 && i.o[0].reg == mem->base &&
                    i.o[1].kind == Kind::Imm && i.o[1].imm == 2) {
                    indexReg = mem->base;
                    break;
                }
            }
        }
        if (indexReg < 0) {
            unresolvedIndirectJumps.insert(jmp.address);
            return;
        }
        const auto disp = RelocatedDisp(load ? *load : jmp, *mem);
        if (!disp) {
            unresolvedIndirectJumps.insert(jmp.address);
            return;
        }
        JumpTable t;
        t.address = *disp;
        const auto bound = SwitchBound(trail, indexReg);
        const size_t limit = bound ? *bound : 512;
        t.bounded = bound.has_value();
        for (size_t k = 0; k < limit; ++k) {
            const uint32_t slot = *disp + static_cast<uint32_t>(k * 4);
            auto it = img.relocTarget.find(slot);
            if (it == img.relocTarget.end() || !img.InCode(it->second)) {
                if (bound) notes.push_back("table at " + Hex(slot) + " shorter than the cmp bound at " + Hex(jmp.address));
                break;
            }
            t.targets.push_back(it->second);
            tableBytes.insert(slot);
        }
        if (t.targets.empty()) {
            unresolvedIndirectJumps.insert(jmp.address);
            return;
        }
        tables[jmp.address] = t;
    }

    // Global discovery: follows jumps and calls from the roots.
    void Discover()
    {
        std::set<uint32_t> visited;
        while (!pending.empty()) {
            const uint32_t start = pending.front();
            pending.pop_front();
            std::deque<std::pair<uint32_t, std::vector<uint32_t>>> work;
            work.push_back({start, {}});
            while (!work.empty()) {
                auto [a, trail] = std::move(work.front());
                work.pop_front();
                while (true) {
                    if (!img.InCode(a) || !visited.insert(a).second) break;
                    const auto& i = At(a);
                    if (i.op == Op::Invalid) break;
                    trail.push_back(a);
                    if (trail.size() > 8) trail.erase(trail.begin());
                    for (unsigned k = 0; k < i.nops; ++k) {
                        if (auto p = CodePointerImmediate(i, i.o[k])) AddEntry(*p, "immediate at " + Hex(a));
                    }
                    const uint32_t next = a + i.length;
                    switch (i.op) {
                    case Op::Jcc: case Op::Loop: case Op::Loope: case Op::Loopne: case Op::Jecxz:
                        work.push_back({i.target, trail});
                        a = next;
                        continue;
                    case Op::Jmp:
                        a = i.target;
                        continue;
                    case Op::Call:
                        AddEntry(i.target, "call at " + Hex(a));
                        a = next;
                        continue;
                    case Op::JmpIndirect: {
                        ResolveTable(i, trail);
                        auto t = tables.find(a);
                        if (t != tables.end()) for (auto x : t->second.targets) work.push_back({x, trail});
                        break;
                    }
                    case Op::Ret: case Op::Int3: case Op::Hlt:
                        break;
                    default:
                        a = next;
                        continue;
                    }
                    break;
                }
            }
        }
    }

    // Instructions of a routine: reachable from its entry without crossing other entries.
    std::map<uint32_t, const Insn*> Region(uint32_t entry, std::set<uint32_t>& labels)
    {
        std::map<uint32_t, const Insn*> body;
        std::deque<uint32_t> work{entry};
        labels.insert(entry);
        auto follow = [&](uint32_t t) {
            if (t != entry && entries.count(t)) return; // tail call
            labels.insert(t);
            work.push_back(t);
        };
        while (!work.empty()) {
            uint32_t a = work.front();
            work.pop_front();
            while (true) {
                if (body.count(a)) break;
                if (a != entry && entries.count(a)) break;
                const auto& i = At(a);
                body[a] = &i;
                if (i.op == Op::Invalid) break;
                const uint32_t next = a + i.length;
                bool fall = true;
                switch (i.op) {
                case Op::Jcc: case Op::Loop: case Op::Loope: case Op::Loopne: case Op::Jecxz:
                    follow(i.target);
                    break;
                case Op::Jmp:
                    follow(i.target);
                    fall = false;
                    break;
                case Op::JmpIndirect: {
                    auto t = tables.find(a);
                    if (t != tables.end()) for (auto x : t->second.targets) follow(x);
                    fall = false;
                    break;
                }
                case Op::Ret: case Op::Int3: case Op::Hlt:
                    fall = false;
                    break;
                default:
                    break;
                }
                if (!fall) break;
                if (next != entry && entries.count(next)) break; // falls into another routine's entry
                a = next;
            }
        }
        return body;
    }

private:
    std::deque<uint32_t> pending;
};

// ---------------- emission ----------------

const char* Ty(unsigned size)
{
    switch (size) {
    case 1: return "uint8_t";
    case 2: return "uint16_t";
    default: return "uint32_t";
    }
}
const char* STy(unsigned size)
{
    switch (size) {
    case 1: return "int8_t";
    case 2: return "int16_t";
    default: return "int32_t";
    }
}

std::string Ea(const Operand& o)
{
    std::string s;
    if (o.base >= 0) s = "c.r[" + std::to_string(o.base) + "]";
    if (o.index >= 0) {
        if (!s.empty()) s += " + ";
        s += "c.r[" + std::to_string(o.index) + "]";
        if (o.scale != 1) s += " * " + std::to_string(o.scale) + "u";
    }
    if (o.disp || s.empty()) {
        if (!s.empty()) s += " + ";
        s += Lit(o.disp);
    }
    if (o.seg == SegFS) s += " + c.fsBase";
    return "static_cast<uint32_t>(" + s + ")";
}

// Host hooks: game routines that call a runtime function on entry. Each hook is emitted only
// if the routine's bytes match the signature, so it never acts on a different dc.exe revision.
struct HostHook {
    uint32_t address;
    const char* function;
    const char* signature; // expected bytes at the entry, in hexadecimal
};
const HostHook kHostHooks[] = {
    // UI text field (commander name, save name): receives every keyboard event.
    {0x421874u, "HostHook_TextFieldEvent", "5156575589e583ec0c89c6895dfc8b8818430000"},
};

bool HookMatches(const Image& image, const HostHook& hook)
{
    const std::string sig = hook.signature;
    const uint32_t n = static_cast<uint32_t>(sig.size() / 2);
    if (!image.InCode(hook.address) || !image.InCode(hook.address + n - 1)) return false;
    const auto* bytes = static_cast<const uint8_t*>(image.pe.FileData(hook.address - image.base, n));
    for (uint32_t k = 0; k < n; ++k) {
        if (bytes[k] != static_cast<uint8_t>(std::stoul(sig.substr(k * 2, 2), nullptr, 16))) return false;
    }
    return true;
}

class Emitter {
public:
    Emitter(Program& p, std::ostream& out) : prog(p), out(out) {}

    void Function(uint32_t entry)
    {
        std::set<uint32_t> labels;
        auto body = prog.Region(entry, labels);
        // Overlapping instructions: an instruction's fall-through may land on an address that is not the
        // next one emitted; that address gets a label for the corresponding goto.
        for (auto it = body.begin(); it != body.end(); ++it) {
            const auto& i = *it->second;
            const bool falls = !(i.op == Op::Jmp || i.op == Op::JmpIndirect || i.op == Op::Ret || i.op == Op::Int3 ||
                i.op == Op::Hlt || i.op == Op::Invalid);
            if (!falls) continue;
            const uint32_t next = i.address + i.length;
            auto after = std::next(it);
            if ((after == body.end() || after->first != next) && body.count(next)) labels.insert(next);
        }
        current = entry;
        currentLabels = &labels;
        out << "void F_" << Hex(entry) << "(Cpu& c)\n{\n    GUEST_FRAME_ENTER();\n";
        for (const auto& hook : kHostHooks) {
            if (hook.address == entry && HookMatches(prog.img, hook)) out << "    " << hook.function << "(c);\n";
        }
        // Code reached by jumps may lie before the entry (shared epilogues).
        if (!body.empty() && body.begin()->first != entry) out << "    goto L_" << Hex(entry) << ";\n";
        std::optional<uint32_t> expected; // address expected by fall-through
        for (auto it = body.begin(); it != body.end(); ++it) {
            const auto& i = *it->second;
            if (expected && *expected != i.address) {
                EmitGoto(*expected, "    ");
            }
            if (labels.count(i.address)) out << "L_" << Hex(i.address) << ":\n";
            const bool fall = Instruction(i);
            static const bool everyInstruction = _wgetenv(L"LIFT_CHECK_ALL") != nullptr;
            if (fall && (everyInstruction || WritesEsp(i))) out << "    GUEST_ESP_CHECK(" << Lit(i.address) << ");\n";
            expected.reset();
            if (fall) expected = i.address + i.length;
        }
        if (expected) EmitGoto(*expected, "    ");
        out << "}\n\n";
        ++functionCount;
        instructionCount += body.size();
    }

    size_t functionCount = 0;
    size_t instructionCount = 0;
    size_t trapCount = 0;

private:
    Program& prog;
    std::ostream& out;
    uint32_t current = 0;
    std::set<uint32_t>* currentLabels = nullptr;

    void EmitGoto(uint32_t target, const char* indent)
    {
        if (target != current && prog.entries.count(target)) {
            out << indent << "F_" << Hex(target) << "(c); return;\n";
        } else if (currentLabels->count(target)) {
            out << indent << "goto L_" << Hex(target) << ";\n";
        } else {
            // fall-through to an address that was not included (should not happen)
            out << indent << "Trap(c, " << Lit(target) << ", \"fall-through outside the routine\");\n";
            ++trapCount;
        }
    }

    std::string Read(const Operand& o, unsigned size, const char* addrVar = nullptr)
    {
        switch (o.kind) {
        case Kind::Reg:
            if (size == 4) return "c.r[" + std::to_string(o.reg) + "]";
            if (size == 2) return "R16(c, " + std::to_string(o.reg) + ")";
            return "R8(c, " + std::to_string(o.reg) + ")";
        case Kind::Mem:
            return std::string("Rd<") + Ty(size) + ">(" + (addrVar ? addrVar : Ea(o)) + ")";
        case Kind::Imm:
            return std::string("static_cast<") + Ty(size) + ">(" + Lit(o.imm) + ")";
        default:
            return "0";
        }
    }

    std::string Write(const Operand& o, unsigned size, const std::string& value, const char* addrVar = nullptr)
    {
        switch (o.kind) {
        case Kind::Reg:
            if (size == 4) return "c.r[" + std::to_string(o.reg) + "] = " + value + ";";
            if (size == 2) return "SetR16(c, " + std::to_string(o.reg) + ", " + value + ");";
            return "SetR8(c, " + std::to_string(o.reg) + ", " + value + ");";
        case Kind::Mem:
            return std::string("Wr<") + Ty(size) + ">(" + (addrVar ? addrVar : Ea(o)) + ", " + value + ");";
        default:
            return "/* invalid write */";
        }
    }

    static std::string Cond(unsigned cc)
    {
        static const char* table[16] = {
            "c.of", "!c.of", "c.cf", "!c.cf", "c.zf", "!c.zf", "(c.cf | c.zf)", "!(c.cf | c.zf)",
            "c.sf", "!c.sf", "c.pf", "!c.pf", "(c.sf != c.of)", "(c.sf == c.of)", "(c.zf || c.sf != c.of)",
            "(!c.zf && c.sf == c.of)"};
        return table[cc & 15];
    }

    // Read-modify-write operation on the first operand.
    void Rmw(const Insn& i, const std::string& prefix, const std::function<std::string(const std::string&)>& f)
    {
        const auto& d = i.o[0];
        const unsigned s = i.opsize;
        if (d.kind == Kind::Mem) {
            out << prefix << "{ const uint32_t a = " << Ea(d) << "; " << Write(d, s, f(Read(d, s, "a")), "a") << " }\n";
        } else {
            out << prefix << Write(d, s, f(Read(d, s))) << "\n";
        }
    }

    void Trap(const Insn& i, const std::string& reason)
    {
        std::string r;
        for (char ch : reason) r += (ch == '"' || ch == '\\') ? '\'' : ch;
        out << "    Trap(c, " << Lit(i.address) << ", \"" << r << "\");\n";
        ++trapCount;
    }

    void Branch(uint32_t target, const std::string& cond)
    {
        out << "    if (" << cond << ") { ";
        if (target != current && prog.entries.count(target)) out << "F_" << Hex(target) << "(c); return; }\n";
        else out << "goto L_" << Hex(target) << "; }\n";
    }

    static bool WritesEsp(const Insn& i)
    {
        switch (i.op) {
        case Op::Leave: case Op::Popad: case Op::Enter: return true;
        case Op::Push: case Op::Pop: case Op::Call: case Op::CallIndirect: case Op::Ret: case Op::Cmp: case Op::Test:
            return false;
        default:
            return i.nops > 0 && i.o[0].kind == Kind::Reg && i.o[0].size == 4 && i.o[0].reg == 4;
        }
    }

    // Returns true if execution continues at the next instruction.
    bool Instruction(const Insn& i)
    {
        const std::string P = "    ";
        const unsigned s = i.opsize;
        const std::string T = Ty(s);
        const auto& o0 = i.o[0];
        const auto& o1 = i.o[1];
        out << "    // " << Hex(i.address) << "\n";
        switch (i.op) {
        case Op::Invalid:
            Trap(i, "undecoded instruction: " + i.error);
            return false;
        case Op::Add: Rmw(i, P, [&](const std::string& d) { return "Add<" + T + ">(c, " + d + ", " + Read(o1, s) + ")"; }); return true;
        case Op::Adc: Rmw(i, P, [&](const std::string& d) { return "Adc<" + T + ">(c, " + d + ", " + Read(o1, s) + ")"; }); return true;
        case Op::Sub:
            if (o0.kind == Kind::Reg && o1.kind == Kind::Reg && o0.reg == o1.reg && s == 4) {
                out << P << "c.r[" << int(o0.reg) << "] = Sub<uint32_t>(c, 0u, 0u);\n";
                return true;
            }
            Rmw(i, P, [&](const std::string& d) { return "Sub<" + T + ">(c, " + d + ", " + Read(o1, s) + ")"; });
            return true;
        case Op::Sbb: Rmw(i, P, [&](const std::string& d) { return "Sbb<" + T + ">(c, " + d + ", " + Read(o1, s) + ")"; }); return true;
        case Op::And: Rmw(i, P, [&](const std::string& d) { return "Logic<" + T + ">(c, static_cast<" + T + ">(" + d + " & " + Read(o1, s) + "))"; }); return true;
        case Op::Or: Rmw(i, P, [&](const std::string& d) { return "Logic<" + T + ">(c, static_cast<" + T + ">(" + d + " | " + Read(o1, s) + "))"; }); return true;
        case Op::Xor:
            if (o0.kind == Kind::Reg && o1.kind == Kind::Reg && o0.reg == o1.reg && s == 4) {
                out << P << "c.r[" << int(o0.reg) << "] = Logic<uint32_t>(c, 0u);\n";
                return true;
            }
            Rmw(i, P, [&](const std::string& d) { return "Logic<" + T + ">(c, static_cast<" + T + ">(" + d + " ^ " + Read(o1, s) + "))"; });
            return true;
        case Op::Cmp: out << P << "Sub<" << T << ">(c, " << Read(o0, s) << ", " << Read(o1, s) << ");\n"; return true;
        case Op::Test: out << P << "Logic<" << T << ">(c, static_cast<" << T << ">(" << Read(o0, s) << " & " << Read(o1, s) << "));\n"; return true;
        case Op::Inc: Rmw(i, P, [&](const std::string& d) { return "Inc<" + T + ">(c, " + d + ")"; }); return true;
        case Op::Dec: Rmw(i, P, [&](const std::string& d) { return "Dec<" + T + ">(c, " + d + ")"; }); return true;
        case Op::Not: Rmw(i, P, [&](const std::string& d) { return "static_cast<" + T + ">(~" + d + ")"; }); return true;
        case Op::Neg: Rmw(i, P, [&](const std::string& d) { return "Neg<" + T + ">(c, " + d + ")"; }); return true;
        case Op::Rol: case Op::Ror: case Op::Rcl: case Op::Rcr: case Op::Shl: case Op::Shr: case Op::Sar: {
            const char* name = i.op == Op::Rol ? "Rol" : i.op == Op::Ror ? "Ror" : i.op == Op::Rcl ? "Rcl" : i.op == Op::Rcr ? "Rcr"
                : i.op == Op::Shl ? "Shl" : i.op == Op::Shr ? "Shr" : "Sar";
            const std::string count = o1.kind == Kind::Imm ? std::to_string(o1.imm & 0xFF) : "R8(c, 1)";
            Rmw(i, P, [&](const std::string& d) { return std::string(name) + "<" + T + ">(c, " + d + ", static_cast<uint8_t>(" + count + "))"; });
            return true;
        }
        case Op::Mul1:
            out << P << (s == 4 ? "Mul32" : s == 2 ? "Mul16" : "Mul8") << "(c, " << Read(o0, s) << ");\n";
            return true;
        case Op::Imul1:
            out << P << (s == 4 ? "Imul1_32" : s == 2 ? "Imul1_16" : "Imul1_8") << "(c, " << Read(o0, s) << ");\n";
            return true;
        case Op::Div:
            out << P << (s == 4 ? "Div32" : s == 2 ? "Div16" : "Div8") << "(c, " << Read(o0, s) << ", " << Lit(i.address) << ");\n";
            return true;
        case Op::Idiv:
            out << P << (s == 4 ? "Idiv32" : s == 2 ? "Idiv16" : "Idiv8") << "(c, " << Read(o0, s) << ", " << Lit(i.address) << ");\n";
            return true;
        case Op::Imul2:
            out << P << Write(o0, s, "Imul<" + T + ">(c, " + Read(o0, s) + ", " + Read(o1, s) + ")") << "\n";
            return true;
        case Op::Imul3:
            out << P << Write(o0, s, "Imul<" + T + ">(c, " + Read(o1, s) + ", " + Read(i.o[2], s) + ")") << "\n";
            return true;
        case Op::Mov:
            out << P << Write(o0, s, Read(o1, s)) << "\n";
            return true;
        case Op::Movzx:
            out << P << Write(o0, s, "static_cast<" + T + ">(" + Read(o1, o1.size) + ")") << "\n";
            return true;
        case Op::Movsx:
            out << P << Write(o0, s, "static_cast<" + T + ">(static_cast<" + STy(o1.size) + ">(" + Read(o1, o1.size) + "))") << "\n";
            return true;
        case Op::Lea:
            out << P << Write(o0, s, "static_cast<" + T + ">(" + Ea(o1) + ")") << "\n";
            return true;
        case Op::Les: case Op::Lds:
            // Flat model: the segment selector is ignored.
            out << P << Write(o0, 4, "Rd<uint32_t>(" + Ea(o1) + ")") << "\n";
            return true;
        case Op::Xchg:
            if (o0.kind == Kind::Mem) {
                out << P << "{ const uint32_t a = " << Ea(o0) << "; const " << T << " t = " << Read(o0, s, "a") << "; "
                    << Write(o0, s, Read(o1, s), "a") << " " << Write(o1, s, "t") << " }\n";
            } else {
                out << P << "{ const " << T << " t = " << Read(o0, s) << "; " << Write(o0, s, Read(o1, s)) << " "
                    << Write(o1, s, "t") << " }\n";
            }
            return true;
        case Op::Setcc:
            out << P << Write(o0, 1, "static_cast<uint8_t>(" + Cond(i.cond) + " ? 1 : 0)") << "\n";
            return true;
        case Op::Cwde: out << P << "c.r[0] = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(R16(c, 0))));\n"; return true;
        case Op::Cbw: out << P << "SetR16(c, 0, static_cast<uint16_t>(static_cast<int16_t>(static_cast<int8_t>(R8(c, 0)))));\n"; return true;
        case Op::Cdq: out << P << "c.r[2] = static_cast<uint32_t>(static_cast<int32_t>(c.r[0]) >> 31);\n"; return true;
        case Op::Cwd: out << P << "SetR16(c, 2, static_cast<uint16_t>(static_cast<int16_t>(R16(c, 0)) >> 15));\n"; return true;
        case Op::Push:
            if (s == 2) out << P << "{ const uint16_t v = " << Read(o0, 2) << "; Push16(c, v); }\n";
            else out << P << "{ const uint32_t v = " << Read(o0, 4) << "; Push32(c, v); }\n";
            return true;
        case Op::Pop:
            if (s == 2) out << P << "{ const uint16_t v = Pop16(c); " << Write(o0, 2, "v") << " }\n";
            else out << P << "{ const uint32_t v = Pop32(c); " << Write(o0, 4, "v") << " }\n";
            return true;
        case Op::Pushad:
            out << P << "{ const uint32_t t = c.r[4]; Push32(c, c.r[0]); Push32(c, c.r[1]); Push32(c, c.r[2]); Push32(c, c.r[3]); "
                   "Push32(c, t); Push32(c, c.r[5]); Push32(c, c.r[6]); Push32(c, c.r[7]); }\n";
            return true;
        case Op::Popad:
            out << P << "c.r[7] = Pop32(c); c.r[6] = Pop32(c); c.r[5] = Pop32(c); c.r[4] += 4; c.r[3] = Pop32(c); "
                   "c.r[2] = Pop32(c); c.r[1] = Pop32(c); c.r[0] = Pop32(c);\n";
            return true;
        case Op::PopDiscard: out << P << "c.r[4] += 4;\n"; return true;
        case Op::Pushfd: out << P << "Push32(c, PackFlags(c));\n"; return true;
        case Op::Popfd: out << P << "UnpackFlags(c, Pop32(c), true);\n"; return true;
        case Op::Enter:
            if (i.o[1].imm != 0) { Trap(i, "ENTER with nesting level"); return false; }
            out << P << "Push32(c, c.r[5]); c.r[5] = c.r[4]; c.r[4] -= " << Lit(i.o[0].imm) << ";\n";
            return true;
        case Op::Leave: out << P << "c.r[4] = c.r[5]; c.r[5] = Pop32(c);\n"; return true;
        case Op::Jcc: Branch(i.target, Cond(i.cond)); return true;
        case Op::Loop: out << P << "--c.r[1];\n"; Branch(i.target, "c.r[1] != 0"); return true;
        case Op::Loope: out << P << "--c.r[1];\n"; Branch(i.target, "c.r[1] != 0 && c.zf"); return true;
        case Op::Loopne: out << P << "--c.r[1];\n"; Branch(i.target, "c.r[1] != 0 && !c.zf"); return true;
        case Op::Jecxz: Branch(i.target, "c.r[1] == 0"); return true;
        case Op::Jmp: EmitGoto(i.target, "    "); return false;
        case Op::JmpIndirect: {
            out << P << "{ const uint32_t t = " << Read(o0, 4) << ";\n";
            auto t = prog.tables.find(i.address);
            if (t != prog.tables.end()) {
                out << P << "  switch (t) {\n";
                std::set<uint32_t> seen;
                for (auto x : t->second.targets) {
                    if (!seen.insert(x).second) continue;
                    out << P << "  case " << Lit(x) << ": ";
                    EmitGoto(x, "");
                }
                out << P << "  default: break;\n" << P << "  }\n";
            }
            out << P << "  Dispatch(c, t); return; }\n";
            return false;
        }
        case Op::Call:
            out << P << "Push32(c, " << Lit(i.address + i.length) << "); ";
            if (prog.entries.count(i.target)) out << "F_" << Hex(i.target) << "(c);";
            else out << "Dispatch(c, " << Lit(i.target) << ");";
            out << " GUEST_RET_CHECK(" << Lit(i.address + i.length) << ", " << Lit(i.address) << ");\n";
            return true;
        case Op::CallIndirect:
            out << P << "{ const uint32_t t = " << Read(o0, 4) << "; Push32(c, " << Lit(i.address + i.length)
                << "); Dispatch(c, t); }";
            out << " GUEST_RET_CHECK(" << Lit(i.address + i.length) << ", " << Lit(i.address) << ");\n";
            return true;
        case Op::Ret:
            out << P << "GUEST_FRAME_CHECK(" << Lit(i.address) << "); GUEST_RET_RECORD(); c.r[4] += " << (4 + (i.nops ? i.o[0].imm : 0)) << "u; return;\n";
            return false;
        case Op::Movs: case Op::Stos: case Op::Lods: case Op::Scas: case Op::Cmps: {
            const char* name = i.op == Op::Movs ? "Movs" : i.op == Op::Stos ? "Stos" : i.op == Op::Lods ? "Lods"
                : i.op == Op::Scas ? "Scas" : "Cmps";
            if (!i.rep) {
                out << P << name << "<" << T << ">(c);\n";
            } else if (i.op == Op::Scas || i.op == Op::Cmps) {
                out << P << "Rep" << name << "<" << T << ">(c, " << (i.rep == 0xF3 ? "true" : "false") << ");\n";
            } else if (i.op == Op::Lods) {
                out << P << "while (c.r[1]) { Lods<" << T << ">(c); --c.r[1]; }\n";
            } else {
                out << P << "Rep" << name << "<" << T << ">(c);\n";
            }
            return true;
        }
        case Op::Clc: out << P << "c.cf = 0;\n"; return true;
        case Op::Stc: out << P << "c.cf = 1;\n"; return true;
        case Op::Cmc: out << P << "c.cf ^= 1;\n"; return true;
        case Op::Cld: out << P << "c.df = 0;\n"; return true;
        case Op::Std: out << P << "c.df = 1;\n"; return true;
        case Op::Sahf: out << P << "UnpackFlags(c, R8(c, 4), false);\n"; return true;
        case Op::Lahf: out << P << "SetR8(c, 4, static_cast<uint8_t>(PackFlags(c)));\n"; return true;
        case Op::Nop: case Op::Wait: return true;
        case Op::Int3: Trap(i, "INT3"); return false;
        case Op::Hlt: Trap(i, "HLT"); return false;
        default:
            return Fpu(i);
        }
    }

    std::string FMem(const Operand& o)
    {
        switch (o.size) {
        case 4: return "static_cast<double>(RdF32(" + Ea(o) + "))";
        case 8: return "RdF64(" + Ea(o) + ")";
        case 10: return "RdF80(" + Ea(o) + ")";
        }
        return "0.0";
    }
    std::string FInt(const Operand& o)
    {
        switch (o.size) {
        case 2: return "static_cast<double>(static_cast<int16_t>(Rd<uint16_t>(" + Ea(o) + ")))";
        case 4: return "static_cast<double>(static_cast<int32_t>(Rd<uint32_t>(" + Ea(o) + ")))";
        case 8: return "static_cast<double>(static_cast<int64_t>(Rd<uint64_t>(" + Ea(o) + ")))";
        }
        return "0.0";
    }
    static std::string Sti(const Operand& o) { return "St(c, " + std::to_string(o.reg) + ")"; }

    bool Fpu(const Insn& i)
    {
        const std::string P = "    ";
        const auto& o0 = i.o[0];
        const auto& o1 = i.o[1];
        auto arith = [&](const char* opr, bool reverse, bool pop) {
            if (i.nops == 1 && o0.kind == Kind::Mem) {
                const std::string m = FMem(o0);
                out << P << "St(c, 0) = " << (reverse ? m + " " + opr + " St(c, 0)" : "St(c, 0) " + std::string(opr) + " " + m) << ";\n";
            } else {
                const std::string d = Sti(o0), s = Sti(o1);
                out << P << d << " = " << (reverse ? s + " " + opr + " " + d : d + " " + opr + " " + s) << ";\n";
            }
            if (pop) out << P << "FPop(c);\n";
            return true;
        };
        auto iarith = [&](const char* opr, bool reverse) {
            const std::string m = FInt(o0);
            out << P << "St(c, 0) = " << (reverse ? m + " " + opr + " St(c, 0)" : "St(c, 0) " + std::string(opr) + " " + m) << ";\n";
            return true;
        };
        switch (i.op) {
        case Op::Fld:
            if (o0.kind == Kind::St) out << P << "{ const double v = " << Sti(o0) << "; FPush(c, v); }\n";
            else out << P << "FPush(c, " << FMem(o0) << ");\n";
            return true;
        case Op::Fild: out << P << "FPush(c, " << FInt(o0) << ");\n"; return true;
        case Op::Fst: case Op::Fstp:
            if (o0.kind == Kind::St) out << P << Sti(o0) << " = St(c, 0);\n";
            else if (o0.size == 4) out << P << "WrF32(" << Ea(o0) << ", St(c, 0));\n";
            else if (o0.size == 8) out << P << "WrF64(" << Ea(o0) << ", St(c, 0));\n";
            else out << P << "WrF80(" << Ea(o0) << ", St(c, 0));\n";
            if (i.op == Op::Fstp) out << P << "FPop(c);\n";
            return true;
        case Op::Fist: case Op::Fistp: {
            const char* t = o0.size == 2 ? "uint16_t" : o0.size == 4 ? "uint32_t" : "uint64_t";
            out << P << "Wr<" << t << ">(" << Ea(o0) << ", FToInt<" << t << ">(c, St(c, 0)));\n";
            if (i.op == Op::Fistp) out << P << "FPop(c);\n";
            return true;
        }
        case Op::Fld1: out << P << "FPush(c, 1.0);\n"; return true;
        case Op::Fldz: out << P << "FPush(c, 0.0);\n"; return true;
        case Op::Fxch: out << P << "std::swap(St(c, 0), " << Sti(o0) << ");\n"; return true;
        case Op::Fchs: out << P << "St(c, 0) = -St(c, 0);\n"; return true;
        case Op::Fabs: out << P << "St(c, 0) = std::fabs(St(c, 0));\n"; return true;
        case Op::Fsqrt: out << P << "St(c, 0) = std::sqrt(St(c, 0));\n"; return true;
        case Op::Frndint: out << P << "St(c, 0) = FRound(c, St(c, 0));\n"; return true;
        case Op::Fadd: return arith("+", false, false);
        case Op::Fmul: return arith("*", false, false);
        case Op::Fsub: return arith("-", false, false);
        case Op::Fsubr: return arith("-", true, false);
        case Op::Fdiv: return arith("/", false, false);
        case Op::Fdivr: return arith("/", true, false);
        case Op::Faddp: return arith("+", false, true);
        case Op::Fmulp: return arith("*", false, true);
        case Op::Fsubp: return arith("-", false, true);
        case Op::Fsubrp: return arith("-", true, true);
        case Op::Fdivp: return arith("/", false, true);
        case Op::Fdivrp: return arith("/", true, true);
        case Op::Fiadd: return iarith("+", false);
        case Op::Fimul: return iarith("*", false);
        case Op::Fisub: return iarith("-", false);
        case Op::Fisubr: return iarith("-", true);
        case Op::Fidiv: return iarith("/", false);
        case Op::Fidivr: return iarith("/", true);
        case Op::Fcom: case Op::Fcomp: case Op::Fucom: case Op::Fucomp: {
            const std::string other = o0.kind == Kind::Mem ? FMem(o0) : o0.kind == Kind::St ? Sti(o0) : "St(c, 1)";
            out << P << "FCompare(c, St(c, 0), " << other << ");\n";
            if (i.op == Op::Fcomp || i.op == Op::Fucomp) out << P << "FPop(c);\n";
            return true;
        }
        case Op::Fcompp: case Op::Fucompp:
            out << P << "FCompare(c, St(c, 0), St(c, 1)); FPop(c); FPop(c);\n";
            return true;
        case Op::Ftst: out << P << "FCompare(c, St(c, 0), 0.0);\n"; return true;
        case Op::Fnstsw:
            if (o0.kind == Kind::Reg) out << P << "SetR16(c, 0, FStatus(c));\n";
            else out << P << "Wr<uint16_t>(" << Ea(o0) << ", FStatus(c));\n";
            return true;
        case Op::Fnstcw: out << P << "Wr<uint16_t>(" << Ea(o0) << ", c.fpu.cw);\n"; return true;
        case Op::Fldcw: out << P << "c.fpu.cw = Rd<uint16_t>(" << Ea(o0) << ");\n"; return true;
        case Op::Fnclex: out << P << "c.fpu.sw &= 0x7F00u;\n"; return true;
        case Op::Fninit: out << P << "c.fpu = Fpu{};\n"; return true;
        case Op::Ffree: return true;
        default:
            Trap(i, "operation without translation");
            return false;
        }
    }
};

} // namespace

int wmain(int argc, wchar_t** argv)
{
    if (argc < 3 || argc > 4) {
        std::fputws(L"Usage: lift-program.exe <dc.exe> <output folder> [extra-roots.txt]\n", stderr);
        return 2;
    }
    try {
        const Image image(argv[1]);
        const std::filesystem::path outDir = argv[2];
        std::filesystem::create_directories(outDir);
        Program program(image);

        program.AddEntry(image.entry, "PE entry point");
        size_t dataPointers = 0;
        for (const auto& [site, target] : image.relocTarget) {
            if (!image.InCode(site) && image.InCode(target)) {
                program.AddEntry(target, "pointer in data " + Hex(site));
                ++dataPointers;
            }
        }
        if (argc == 4) {
            std::ifstream extra(argv[3]);
            std::string line;
            while (std::getline(extra, line)) {
                if (line.empty() || line[0] == '#') continue;
                program.AddEntry(static_cast<uint32_t>(std::stoul(line, nullptr, 16)), "extra root");
            }
        }
        // Relocations in the code section that belong neither to decoded instructions nor to jump tables
        // are data embedded in the code (function pointer tables). Their code targets become roots,
        // and discovery repeats until no new routines appear.
        std::set<uint32_t> covered;
        size_t codeTablePointers = 0;
        for (unsigned round = 0;; ++round) {
            program.Discover();
            covered.clear();
            for (const auto& [a, i] : program.insns) {
                if (i.op == Op::Invalid) continue;
                for (uint32_t k = 0; k < i.length; ++k) covered.insert(a + k);
            }
            const size_t before = program.entries.size();
            for (const auto& [site, target] : image.relocTarget) {
                if (image.InCode(site) && image.InCode(target) && !covered.count(site) && !program.tableBytes.count(site) &&
                    !program.entries.count(target)) {
                    program.AddEntry(target, "pointer embedded in code " + Hex(site));
                    ++codeTablePointers;
                }
            }
            if (program.entries.size() == before || round > 50) break;
        }

        if (_wgetenv(L"LIFT_DUMP")) {
            // List of decoded instructions for external cross-checking (for example, against Ghidra).
            std::ofstream d(outDir / "decoded.tsv", std::ios::binary);
            static const char* regs32[8] = {"EAX", "ECX", "EDX", "EBX", "ESP", "EBP", "ESI", "EDI"};
            static const char* regs16[8] = {"AX", "CX", "DX", "BX", "SP", "BP", "SI", "DI"};
            static const char* regs8[8] = {"AL", "CL", "DL", "BL", "AH", "CH", "DH", "BH"};
            for (const auto& [a, i] : program.insns) {
                if (i.op == Op::Invalid) continue;
                d << Hex(a) << '\t' << int(i.length) << '\t' << int(i.op) << '\t' << int(i.opsize) << '\t' << int(i.cond) << '\t' << int(i.rep);
                for (unsigned k = 0; k < i.nops; ++k) {
                    const auto& o = i.o[k];
                    d << '\t';
                    switch (o.kind) {
                    case Kind::Reg: d << (o.size == 4 ? regs32[o.reg] : o.size == 2 ? regs16[o.reg] : regs8[o.reg]); break;
                    case Kind::Imm: d << "#" << Hex(o.imm); break;
                    case Kind::St: d << "ST" << int(o.reg); break;
                    case Kind::Mem:
                        d << "[" << int(o.size) << ":" << (o.base >= 0 ? regs32[o.base] : "-") << ":" << (o.index >= 0 ? regs32[o.index] : "-")
                          << "*" << int(o.scale) << ":" << Hex(o.disp) << "]";
                        break;
                    default: break;
                    }
                }
                if (i.target) d << "\t->" << Hex(i.target);
                d << '\n';
            }
        }

        const std::vector<uint32_t> entries(program.entries.begin(), program.entries.end());
        constexpr size_t perFile = 6000;
        size_t fileIndex = 0, inFile = 0;
        std::ofstream cpp;
        std::unique_ptr<Emitter> holder;
        size_t functions = 0, instructions = 0, traps = 0;
        auto openFile = [&]() {
            if (cpp.is_open()) cpp.close();
            std::ostringstream name;
            name << "lifted-" << std::setw(3) << std::setfill('0') << fileIndex++ << ".cpp";
            cpp.open(outDir / name.str(), std::ios::binary);
            cpp << "// Generated by lift-program.cpp from the user's dc.exe. Do not edit.\n"
                   "#include \"lifted.h\"\n#include <cmath>\n#include <utility>\n\n"
                   "#pragma warning(disable: 4102 4244 4146)\n\nnamespace guest {\n\n";
            inFile = 0;
        };
        auto closeFile = [&]() {
            if (cpp.is_open()) {
                cpp << "} // namespace guest\n";
                cpp.close();
            }
        };
        openFile();
        for (const auto e : entries) {
            if (inFile >= perFile) {
                functions += holder->functionCount; instructions += holder->instructionCount; traps += holder->trapCount;
                holder.reset();
                closeFile();
                openFile();
            }
            if (!holder) holder = std::make_unique<Emitter>(program, cpp);
            const size_t before = holder->instructionCount;
            holder->Function(e);
            inFile += holder->instructionCount - before;
        }
        functions += holder->functionCount; instructions += holder->instructionCount; traps += holder->trapCount;
        holder.reset();
        closeFile();

        {
            std::ofstream h(outDir / "lifted.h", std::ios::binary);
            h << "// Generated by lift-program.cpp. Do not edit.\n#pragma once\n#include \"guest-cpu.h\"\n\nnamespace guest {\n";
            for (const auto e : entries) h << "void F_" << Hex(e) << "(Cpu& c);\n";
            for (const auto& hook : kHostHooks) h << "void " << hook.function << "(Cpu& c); // host hook\n";
            h << "\nstruct LiftedEntry { uint32_t address; void (*function)(Cpu&); };\n"
                 "extern const LiftedEntry g_lifted[];\nextern const size_t g_liftedCount;\n"
                 "struct ImageImport { uint32_t slot; const char* dll; const char* name; uint16_t ordinal; };\n"
                 "extern const ImageImport g_imports[];\nextern const size_t g_importCount;\n"
                 "constexpr uint32_t kImageEntry = " << Lit(image.entry) << ";\n"
                 "}\n";
        }
        {
            std::ofstream t(outDir / "lifted-table.cpp", std::ios::binary);
            t << "// Generated by lift-program.cpp. Do not edit.\n#include \"lifted.h\"\n\nnamespace guest {\n"
                 "const LiftedEntry g_lifted[] = {\n";
            for (const auto e : entries) t << "    {" << Lit(e) << ", F_" << Hex(e) << "},\n";
            t << "};\nconst size_t g_liftedCount = sizeof(g_lifted) / sizeof(g_lifted[0]);\n\n"
                 "const ImageImport g_imports[] = {\n";
            for (const auto& imp : image.pe.ReadImports()) {
                t << "    {" << Lit(image.base + imp.iatRva) << ", \"" << imp.dll << "\", \"" << imp.name << "\", " << imp.ordinal << "},\n";
            }
            t << "};\nconst size_t g_importCount = sizeof(g_imports) / sizeof(g_imports[0]);\n}\n";
        }
        {
            std::ofstream r(outDir / "lift-report.txt", std::ios::binary);
            r << "routines\t" << functions << "\nemitted_instructions\t" << instructions << "\ncode_bytes_covered\t"
              << covered.size() << "\ntraps\t" << traps << "\njump_tables\t" << program.tables.size()
              << "\nindirect_jumps_without_table\t" << program.unresolvedIndirectJumps.size()
              << "\ndata_pointers_to_code\t" << dataPointers << "\npointers_embedded_in_code\t" << codeTablePointers << "\n";
            for (const auto a : program.unresolvedIndirectJumps) r << "indirect_jump\t" << Hex(a) << "\n";
            for (const auto& [a, t] : program.tables) {
                r << "table\t" << Hex(a) << "\t" << Hex(t.address) << "\t" << t.targets.size() << (t.bounded ? "\tbounded" : "\tscanned") << "\n";
            }
            size_t uncovered = 0;
            for (const auto& [site, target] : image.relocTarget) {
                if (image.InCode(site) && !covered.count(site) && !program.tableBytes.count(site)) {
                    r << "uncovered_code_relocation\t" << Hex(site) << "\t" << Hex(target) << "\n";
                    ++uncovered;
                }
            }
            for (const auto& [a, i] : program.insns) {
                if (i.op == Op::Invalid && covered.count(a) == 0) r << "invalid\t" << Hex(a) << "\t" << i.error << "\n";
            }
            for (const auto& n : program.notes) r << "note\t" << n << "\n";
            for (const auto e : entries) r << "entry\t" << Hex(e) << "\t" << program.entryOrigins[e] << "\n";
            std::printf("%zu routines, %zu instructions emitted, %zu traps, %zu tables, %zu indirect jumps without table, "
                        "%zu uncovered code relocations.\n",
                functions, instructions, traps, program.tables.size(), program.unresolvedIndirectJumps.size(), uncovered);
        }
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Error: %s\n", error.what());
        return 1;
    }
}
