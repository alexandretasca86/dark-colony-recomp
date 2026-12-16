#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

inline std::vector<BYTE> ReadBinaryFile(const std::filesystem::path& path)
{
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    if (!stream) throw std::runtime_error("Could not open input file");
    const auto length = static_cast<std::streamoff>(stream.tellg());
    if (length < 0 || static_cast<uint64_t>(length) > std::numeric_limits<size_t>::max()) {
        throw std::runtime_error("Could not measure input file");
    }
    std::vector<BYTE> result(static_cast<size_t>(length));
    stream.seekg(0);
    if (length && !stream.read(reinterpret_cast<char*>(result.data()), length)) {
        throw std::runtime_error("Could not read input file");
    }
    return result;
}

struct Pe32Import {
    std::string dll;
    std::string name;
    uint32_t iatRva;
    uint16_t ordinal;
};

class Pe32Image {
public:
    explicit Pe32Image(const std::filesystem::path& file) : bytes(ReadBinaryFile(file))
    {
        const auto dos = Read<IMAGE_DOS_HEADER>(0);
        if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0) {
            throw std::runtime_error("Invalid DOS header");
        }
        const auto nt = static_cast<size_t>(dos.e_lfanew);
        if (Read<DWORD>(nt) != IMAGE_NT_SIGNATURE) throw std::runtime_error("Invalid PE signature");
        const size_t coffOffset = nt + sizeof(DWORD);
        const auto coff = Read<IMAGE_FILE_HEADER>(coffOffset);
        const size_t optionalOffset = coffOffset + sizeof(coff);
        if (coff.Machine != IMAGE_FILE_MACHINE_I386 || coff.SizeOfOptionalHeader < sizeof(optional)) {
            throw std::runtime_error("Expected an x86 PE32 image");
        }
        optional = Read<IMAGE_OPTIONAL_HEADER32>(optionalOffset);
        if (optional.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC || optional.SizeOfImage == 0 ||
            optional.SizeOfHeaders > bytes.size() || optional.SizeOfHeaders > optional.SizeOfImage ||
            optional.AddressOfEntryPoint >= optional.SizeOfImage ||
            optional.ImageBase > UINT32_MAX - (optional.SizeOfImage - 1)) {
            throw std::runtime_error("Invalid PE32 optional header");
        }
        const size_t sectionOffset = optionalOffset + coff.SizeOfOptionalHeader;
        for (unsigned i = 0; i < coff.NumberOfSections; ++i) {
            const auto section = Read<IMAGE_SECTION_HEADER>(sectionOffset + i * sizeof(IMAGE_SECTION_HEADER));
            const auto extent = std::max(section.Misc.VirtualSize, section.SizeOfRawData);
            if (section.VirtualAddress > optional.SizeOfImage || extent > optional.SizeOfImage - section.VirtualAddress) {
                throw std::runtime_error("Section outside PE32 image");
            }
            if (section.PointerToRawData &&
                (section.PointerToRawData > bytes.size() || section.SizeOfRawData > bytes.size() - section.PointerToRawData)) {
                throw std::runtime_error("Truncated file-backed section");
            }
            sections.push_back(section);
        }
        ReadRelocations();
    }

    const IMAGE_OPTIONAL_HEADER32& Header() const { return optional; }
    const std::vector<IMAGE_SECTION_HEADER>& Sections() const { return sections; }
    const std::vector<uint32_t>& Relocations() const { return relocations; }

    const BYTE* FileData(uint32_t rva, size_t length) const
    {
        return bytes.data() + FileOffset(rva, length);
    }

    std::vector<Pe32Import> ReadImports() const
    {
        std::vector<Pe32Import> imports;
        const auto directory = Directory(IMAGE_DIRECTORY_ENTRY_IMPORT);
        if (!directory.Size) return imports;
        const auto start = FileOffset(directory.VirtualAddress, directory.Size);
        for (size_t offset = 0; directory.Size - offset >= sizeof(IMAGE_IMPORT_DESCRIPTOR);
            offset += sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
            const auto descriptor = Read<IMAGE_IMPORT_DESCRIPTOR>(start + offset);
            if (!descriptor.Name && !descriptor.FirstThunk && !descriptor.OriginalFirstThunk &&
                !descriptor.TimeDateStamp && !descriptor.ForwarderChain) return imports;
            if (!descriptor.Name || !descriptor.FirstThunk) throw std::runtime_error("Invalid import descriptor");

            const auto dll = ReadString(descriptor.Name);
            const auto lookup = descriptor.OriginalFirstThunk ? descriptor.OriginalFirstThunk : descriptor.FirstThunk;
            for (uint64_t index = 0;; index += sizeof(uint32_t)) {
                const auto lookupRva = CheckedRva(lookup + index);
                const auto thunk = Read<uint32_t>(FileOffset(lookupRva, sizeof(uint32_t)));
                if (!thunk) break;
                const auto iatRva = CheckedRva(descriptor.FirstThunk + index);
                FileOffset(iatRva, sizeof(uint32_t));
                if (IMAGE_SNAP_BY_ORDINAL32(thunk)) {
                    imports.push_back({dll, {}, iatRva, static_cast<uint16_t>(IMAGE_ORDINAL32(thunk))});
                } else {
                    constexpr size_t nameOffset = offsetof(IMAGE_IMPORT_BY_NAME, Name);
                    FileOffset(thunk, nameOffset + 1);
                    imports.push_back({dll, ReadString(CheckedRva(uint64_t{thunk} + nameOffset)), iatRva, 0});
                }
            }
        }
        throw std::runtime_error("Unterminated PE32 import descriptors");
    }

private:
    template <typename T>
    T Read(size_t offset) const
    {
        if (offset > bytes.size() || sizeof(T) > bytes.size() - offset) {
            throw std::runtime_error("Truncated PE data");
        }
        T value;
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
        return value;
    }

    IMAGE_DATA_DIRECTORY Directory(unsigned index) const
    {
        return index < optional.NumberOfRvaAndSizes ? optional.DataDirectory[index] : IMAGE_DATA_DIRECTORY{};
    }

    uint32_t CheckedRva(uint64_t rva) const
    {
        if (rva >= optional.SizeOfImage) throw std::runtime_error("RVA outside image");
        return static_cast<uint32_t>(rva);
    }

    struct FileRange { size_t offset; size_t length; };

    FileRange FileRangeAt(uint32_t rva) const
    {
        if (rva < optional.SizeOfHeaders) return {rva, optional.SizeOfHeaders - rva};
        for (const auto& section : sections) {
            if (rva < section.VirtualAddress || !section.PointerToRawData) continue;
            const auto offset = rva - section.VirtualAddress;
            if (offset >= section.SizeOfRawData) continue;
            return {static_cast<size_t>(section.PointerToRawData) + offset, section.SizeOfRawData - offset};
        }
        throw std::runtime_error("RVA has no file-backed bytes");
    }

    size_t FileOffset(uint32_t rva, size_t length) const
    {
        const auto range = FileRangeAt(rva);
        if (length > range.length) throw std::runtime_error("Read crosses file-backed PE data");
        return range.offset;
    }

    std::string ReadString(uint32_t rva) const
    {
        const auto range = FileRangeAt(rva);
        const auto* begin = reinterpret_cast<const char*>(bytes.data() + range.offset);
        const auto* end = static_cast<const char*>(std::memchr(begin, 0, range.length));
        if (!end || end == begin) throw std::runtime_error("Invalid PE32 import name");
        return std::string(begin, end);
    }

    void ReadRelocations()
    {
        const auto directory = Directory(IMAGE_DIRECTORY_ENTRY_BASERELOC);
        if (!directory.Size) return;
        const size_t start = FileOffset(directory.VirtualAddress, directory.Size);
        const size_t end = start + directory.Size;
        for (size_t cursor = start; cursor < end;) {
            if (end - cursor < sizeof(IMAGE_BASE_RELOCATION)) {
                throw std::runtime_error("Truncated base relocation block");
            }
            const auto block = Read<IMAGE_BASE_RELOCATION>(cursor);
            if (block.SizeOfBlock < sizeof(block) || block.SizeOfBlock > end - cursor ||
                block.SizeOfBlock % sizeof(WORD)) {
                throw std::runtime_error("Invalid base relocation block");
            }
            const size_t next = cursor + block.SizeOfBlock;
            for (size_t item = cursor + sizeof(block); item < next; item += sizeof(WORD)) {
                const auto entry = Read<WORD>(item);
                if ((entry >> 12) == IMAGE_REL_BASED_ABSOLUTE) continue;
                if ((entry >> 12) != IMAGE_REL_BASED_HIGHLOW) {
                    throw std::runtime_error("Unsupported PE32 relocation type");
                }
                const unsigned offset = entry & 0x0FFF;
                if (block.VirtualAddress >= optional.SizeOfImage ||
                    offset + sizeof(uint32_t) > optional.SizeOfImage - block.VirtualAddress) {
                    throw std::runtime_error("Base relocation outside image");
                }
                relocations.push_back(block.VirtualAddress + offset);
            }
            cursor = next;
        }
    }

    std::vector<BYTE> bytes;
    IMAGE_OPTIONAL_HEADER32 optional{};
    std::vector<IMAGE_SECTION_HEADER> sections;
    std::vector<uint32_t> relocations;
};

