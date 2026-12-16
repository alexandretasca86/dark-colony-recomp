// AVIFIL32 and MSVFW32 for the translated code, without relying on the codecs installed in Windows:
// a custom RIFF/AVI reader and Cinepak decoder (cinepak.h).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "cinepak.h"
#include "guest-runtime.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

using namespace guest;

namespace {

constexpr uint32_t FourCC(const char* s)
{
    return uint32_t(uint8_t(s[0])) | (uint32_t(uint8_t(s[1])) << 8) | (uint32_t(uint8_t(s[2])) << 16) | (uint32_t(uint8_t(s[3])) << 24);
}

struct AviStream {
    uint32_t type = 0;
    uint8_t header[56] = {}; // AVIStreamHeader
    std::vector<uint8_t> format;
    std::vector<std::pair<uint64_t, uint32_t>> chunks; // offset and size in the file
    uint64_t totalBytes = 0;
};

struct AviFile {
    std::vector<uint8_t> data;
    std::vector<AviStream> streams;
};

uint32_t U32(const std::vector<uint8_t>& d, uint64_t p) { uint32_t v; std::memcpy(&v, d.data() + p, 4); return v; }

void ParseList(AviFile& f, uint64_t begin, uint64_t end, int currentStream)
{
    uint64_t p = begin;
    while (p + 8 <= end) {
        const uint32_t id = U32(f.data, p), size = U32(f.data, p + 4);
        const uint64_t body = p + 8;
        if (body + size > f.data.size()) break;
        if (id == FourCC("LIST") || id == FourCC("RIFF")) {
            const uint32_t kind = U32(f.data, body);
            if (kind == FourCC("strl")) {
                f.streams.emplace_back();
                ParseList(f, body + 4, body + size, static_cast<int>(f.streams.size()) - 1);
            } else {
                ParseList(f, body + 4, body + size, currentStream);
            }
        } else if (id == FourCC("strh") && currentStream >= 0) {
            std::memcpy(f.streams[currentStream].header, f.data.data() + body, std::min<uint32_t>(size, 56));
            f.streams[currentStream].type = U32(f.data, body);
        } else if (id == FourCC("strf") && currentStream >= 0) {
            f.streams[currentStream].format.assign(f.data.begin() + body, f.data.begin() + body + size);
        } else if (id != FourCC("idx1") && id != FourCC("JUNK")) {
            // "NNxx" data chunk: NN is the stream index in decimal.
            const char a = static_cast<char>(id & 0xFF), b = static_cast<char>((id >> 8) & 0xFF);
            if (a >= '0' && a <= '9' && b >= '0' && b <= '9') {
                const size_t index = static_cast<size_t>((a - '0') * 10 + (b - '0'));
                if (index < f.streams.size()) {
                    f.streams[index].chunks.push_back({body, size});
                    f.streams[index].totalBytes += size;
                }
            }
        }
        p = body + size + (size & 1);
    }
}

struct OpenStream {
    std::shared_ptr<AviFile> file;
    size_t index;
    AviStream& Stream() { return file->streams[index]; }
};

std::mutex g_aviLock;
std::map<uint32_t, OpenStream> g_streams;
uint32_t g_nextStream = 0x5A000001u;

struct Decompressor {
    std::unique_ptr<CinepakDecoder> decoder;
};
std::map<uint32_t, Decompressor> g_decompressors;
uint32_t g_nextDecompressor = 0x5B000001u;

uint32_t ReadU32(uint32_t a) { return Rd32(a); }

} // namespace

HOST_IMPORT("AVIFIL32.dll", AVIFileInit) { Return(c, 0, 0); }
HOST_IMPORT("AVIFIL32.dll", AVIFileExit) { Return(c, 0, 0); }

HOST_IMPORT("AVIFIL32.dll", AVIStreamOpenFromFileA)
{
    const uint32_t out = Arg(c, 0);
    const std::string name = ReadString(Arg(c, 1));
    const uint32_t type = Arg(c, 2), which = Arg(c, 3);
    auto file = std::make_shared<AviFile>();
    {
        std::ifstream in(HostFilePath(name), std::ios::binary);
        if (in) file->data.assign(std::istreambuf_iterator<char>(in), {});
    }
    if (file->data.size() < 12 || U32(file->data, 0) != FourCC("RIFF") || U32(file->data, 8) != FourCC("AVI ")) {
        Log("AVIStreamOpenFromFileA(\"%s\"): invalid file\n", name.c_str());
        if (out) Wr32(out, 0);
        Return(c, 0x80044065u /* AVIERR_FILEOPEN */, 6);
        return;
    }
    ParseList(*file, 12, file->data.size(), -1);
    uint32_t seen = 0;
    for (size_t i = 0; i < file->streams.size(); ++i) {
        if (type && file->streams[i].type != type) continue;
        if (seen++ != which) continue;
        std::lock_guard lock(g_aviLock);
        const uint32_t handle = g_nextStream++;
        g_streams[handle] = OpenStream{file, i};
        Wr32(out, handle);
        Log("AVIStreamOpenFromFileA(\"%s\", type %.4s, %u) -> stream %zu with %zu chunks\n", name.c_str(),
            reinterpret_cast<const char*>(&file->streams[i].type), which, i, file->streams[i].chunks.size());
        Return(c, 0, 6);
        return;
    }
    Log("AVIStreamOpenFromFileA(\"%s\", type %08X, %u): stream not found\n", name.c_str(), type, which);
    if (out) Wr32(out, 0);
    Return(c, 0x80044066u /* AVIERR_NODATA */, 6);
}

HOST_IMPORT("AVIFIL32.dll", AVIStreamRelease)
{
    std::lock_guard lock(g_aviLock);
    g_streams.erase(Arg(c, 0));
    Return(c, 0, 1);
}

HOST_IMPORT("AVIFIL32.dll", AVIStreamInfoA)
{
    std::lock_guard lock(g_aviLock);
    auto it = g_streams.find(Arg(c, 0));
    const uint32_t info = Arg(c, 1), size = Arg(c, 2);
    if (it == g_streams.end()) { Return(c, 0x80004005u, 3); return; }
    AviStream& s = it->second.Stream();
    uint8_t out[140] = {};
    const uint8_t* h = s.header;
    std::memcpy(out + 0, h + 0, 8);    // fccType, fccHandler
    std::memcpy(out + 8, h + 8, 4);    // dwFlags
    std::memcpy(out + 16, h + 12, 4);  // wPriority, wLanguage
    std::memcpy(out + 20, h + 20, 20); // dwScale, dwRate, dwStart, dwLength, dwSuggestedBufferSize
    std::memcpy(out + 40, h + 36, 4);  // dwSuggestedBufferSize
    std::memcpy(out + 44, h + 40, 8);  // dwQuality, dwSampleSize
    int16_t rc[4];
    std::memcpy(rc, h + 48, 8);
    const int32_t frame[4] = {rc[0], rc[1], rc[2], rc[3]};
    std::memcpy(out + 52, frame, 16);
    std::memcpy(out + 36, h + 16, 4);  // dwInitialFrames
    std::memcpy(Ptr(info), out, std::min<uint32_t>(size, sizeof(out)));
    Return(c, 0, 3);
}

HOST_IMPORT("AVIFIL32.dll", AVIStreamLength)
{
    std::lock_guard lock(g_aviLock);
    auto it = g_streams.find(Arg(c, 0));
    uint32_t length = 0;
    if (it != g_streams.end()) {
        AviStream& s = it->second.Stream();
        uint32_t declared;
        std::memcpy(&declared, s.header + 32, 4);
        length = declared;
        if (s.type == FourCC("vids")) length = static_cast<uint32_t>(s.chunks.size());
    }
    Return(c, length, 1);
}

HOST_IMPORT("AVIFIL32.dll", AVIStreamReadFormat)
{
    std::lock_guard lock(g_aviLock);
    auto it = g_streams.find(Arg(c, 0));
    const uint32_t buffer = Arg(c, 2), sizePtr = Arg(c, 3);
    if (it == g_streams.end()) { Return(c, 0x80004005u, 4); return; }
    const auto& f = it->second.Stream().format;
    if (buffer) std::memcpy(Ptr(buffer), f.data(), std::min<size_t>(f.size(), Rd32(sizePtr)));
    Wr32(sizePtr, static_cast<uint32_t>(f.size()));
    Return(c, 0, 4);
}

HOST_IMPORT("AVIFIL32.dll", AVIStreamRead)
{
    std::lock_guard lock(g_aviLock);
    auto it = g_streams.find(Arg(c, 0));
    const int32_t start = static_cast<int32_t>(Arg(c, 1));
    int32_t samples = static_cast<int32_t>(Arg(c, 2));
    const uint32_t buffer = Arg(c, 3), capacity = Arg(c, 4), bytesOut = Arg(c, 5), samplesOut = Arg(c, 6);
    if (it == g_streams.end()) { Return(c, 0x80004005u, 7); return; }
    AviStream& s = it->second.Stream();
    const auto& data = it->second.file->data;
    uint32_t written = 0, count = 0;
    if (s.type == FourCC("vids")) {
        // One frame per sample.
        if (start >= 0 && static_cast<size_t>(start) < s.chunks.size()) {
            const auto [pos, size] = s.chunks[static_cast<size_t>(start)];
            if (buffer && size > capacity) {
                Return(c, 0x80044074u /* AVIERR_BUFFERTOOSMALL */, 7);
                return;
            }
            if (buffer) std::memcpy(Ptr(buffer), data.data() + pos, size);
            written = size;
            count = 1;
        }
    } else {
        // PCM audio: samples of nBlockAlign bytes, contiguous across chunks.
        const uint32_t align = s.format.size() >= 14 ? std::max<uint16_t>(1, *reinterpret_cast<const uint16_t*>(&s.format[12])) : 1;
        const uint64_t total = s.totalBytes / align;
        if (samples < 0) samples = static_cast<int32_t>(capacity / align);
        uint64_t first = static_cast<uint64_t>(std::max(start, 0));
        uint64_t want = std::min<uint64_t>(static_cast<uint64_t>(samples), total > first ? total - first : 0);
        if (buffer) want = std::min<uint64_t>(want, capacity / align);
        uint64_t skip = first * align, need = want * align;
        for (const auto& [pos, size] : s.chunks) {
            if (!need) break;
            if (skip >= size) { skip -= size; continue; }
            const uint64_t n = std::min<uint64_t>(size - skip, need);
            if (buffer) std::memcpy(Ptr(buffer + written), data.data() + pos + skip, static_cast<size_t>(n));
            written += static_cast<uint32_t>(n);
            need -= n;
            skip = 0;
        }
        count = written / align;
    }
    if (bytesOut) Wr32(bytesOut, written);
    if (samplesOut) Wr32(samplesOut, count);
    Return(c, 0, 7);
}

// ---------------------------------------------------------------- MSVFW32 (Cinepak decoder)

HOST_IMPORT("MSVFW32.dll", ICLocate)
{
    const uint32_t type = Arg(c, 0), handler = Arg(c, 1), in = Arg(c, 2), out = Arg(c, 3), flags = Arg(c, 4);
    const uint32_t compression = in ? Rd32(in + 16) : 0;
    Log("ICLocate(type %.4s, handler %08X, input %.4s %ux%u %u bits, output %ux%u %u bits compression %08X, flags %X)\n",
        reinterpret_cast<const char*>(&type), handler, reinterpret_cast<const char*>(&compression),
        in ? Rd32(in + 4) : 0, in ? Rd32(in + 8) : 0, in ? Rd16(in + 14) : 0, out ? Rd32(out + 4) : 0,
        out ? Rd32(out + 8) : 0, out ? Rd16(out + 14) : 0, out ? Rd32(out + 16) : 0, flags);
    const uint32_t lower = compression | 0x20202020u;
    if (lower != FourCC("cvid")) {
        Return(c, 0, 5);
        return;
    }
    std::lock_guard lock(g_aviLock);
    const uint32_t handle = g_nextDecompressor++;
    g_decompressors[handle].decoder = std::make_unique<CinepakDecoder>();
    Return(c, handle, 5);
}

HOST_IMPORT("MSVFW32.dll", ICSendMessage)
{
    const uint32_t msg = Arg(c, 1);
    if (g_traceImports) Log("  ICSendMessage(%08X, message %04X, %08X, %08X)\n", Arg(c, 0), msg, Arg(c, 2), Arg(c, 3));
    Return(c, 0 /* ICERR_OK */, 4);
}

HOST_IMPORT("MSVFW32.dll", ICDecompress)
{
    const uint32_t handle = Arg(c, 0), in = Arg(c, 2), data = Arg(c, 3), out = Arg(c, 4), bits = Arg(c, 5);
    Decompressor* d = nullptr;
    {
        std::lock_guard lock(g_aviLock);
        auto it = g_decompressors.find(handle);
        if (it != g_decompressors.end()) d = &it->second;
    }
    // ICDecompress is cdecl (VFWAPIV): the caller pops the arguments.
    if (!d) { ReturnCdecl(c, static_cast<uint32_t>(-1)); return; }
    const uint32_t size = Rd32(in + 20);
    const int width = static_cast<int>(Rd32(out + 4));
    const int height = static_cast<int>(Rd32(out + 8));
    const int bpp = Rd16(out + 14);
    static bool logged = false;
    if (!logged) {
        logged = true;
        Log("ICDecompress: input %ux%u, output %dx%d %d bits, compression %08X, flags %08X, header size %u\n",
            Rd32(in + 4), Rd32(in + 8), width, height, bpp, Rd32(out + 16), Arg(c, 1), Rd32(out));
        if (Rd32(out + 16) == 3) Log("  masks %08X %08X %08X\n", Rd32(out + 40), Rd32(out + 44), Rd32(out + 48));
    }
    const bool ok = d->decoder->Decode(Ptr(data), size, Ptr(bits), width, height, bpp, out);
    // Diagnostics: DC_VIDEO_DUMP (a folder) saves one of every 50 decoded frames (24-bit BMP).
    if (g_traceImports) Log("  ICDecompress flags %08X size %u\n", Arg(c, 1), size);
    static int decoded = 0;
    if ((++decoded % 50) == 0 && bpp == 24) {
        if (const char* dir = std::getenv("DC_VIDEO_DUMP")) {
            char path[MAX_PATH];
            std::snprintf(path, sizeof(path), "%s\\video-%04d.bmp", dir, decoded);
            if (FILE* f = std::fopen(path, "wb")) {
                const uint32_t stride = (static_cast<uint32_t>(width) * 3 + 3) & ~3u;
                const uint32_t bytes = stride * static_cast<uint32_t>(std::abs(height));
                BITMAPFILEHEADER fh{0x4D42, static_cast<DWORD>(54 + bytes), 0, 0, 54};
                BITMAPINFOHEADER ih{sizeof(BITMAPINFOHEADER), width, height, 1, 24, BI_RGB, bytes};
                std::fwrite(&fh, sizeof(fh), 1, f);
                std::fwrite(&ih, sizeof(ih), 1, f);
                std::fwrite(Ptr(bits), 1, bytes, f);
                std::fclose(f);
            }
        }
    }
    ReturnCdecl(c, ok ? 0 : static_cast<uint32_t>(-1));
}

HOST_IMPORT("MSVFW32.dll", ICClose)
{
    std::lock_guard lock(g_aviLock);
    g_decompressors.erase(Arg(c, 0));
    Return(c, 0, 1);
}
