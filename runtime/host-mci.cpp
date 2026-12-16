// Emulated MCI "cdaudio": the game plays its music as CD audio tracks. The tracks come from
//   - a "music" folder (or "musica", the earlier name) next to the game data, with PCM WAVs numbered by track
//     (track02.wav, "Track 02.wav", 02.wav...), or
//   - a BIN/CUE image given in DC_CD_AUDIO, whose AUDIO tracks are 16-bit stereo PCM
//     at 44.1 kHz in 2,352-byte sectors.
// With no source, the device does not open and the game runs without music, as with a data-only CD.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmsystem.h>

#include "guest-runtime.h"
#include "host-settings.h"
#include "host-window.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <regex>
#include <sstream>
#include <vector>

using namespace guest;

namespace guest {
extern void (*g_extraAudioSource)(float* acc, int frames);
void EnsureAudioOutput();
} // namespace guest

namespace {

constexpr uint32_t kDeviceId = 1;
constexpr uint32_t kSectorFrames = 588; // stereo frames per CD sector (2,352 bytes)

struct Track {
    // Source: file and byte range holding 16-bit PCM; sample rate and channels of the file.
    std::filesystem::path file;
    uint64_t offset = 0, bytes = 0;
    uint32_t rate = 44100;
    uint16_t channels = 2;
    uint32_t Frames() const { return static_cast<uint32_t>(bytes / (2u * channels)); }
};

std::recursive_mutex g_lock;
std::map<int, Track> g_tracks; // track number -> source (track 1 is the data track)
bool g_scanned = false, g_open = false;
uint32_t g_timeFormat = 0; // MCI_FORMAT_MILLISECONDS
int g_current = 1;         // track the head is positioned on
bool g_playing = false, g_paused = false;
int g_endTrack = 0;        // last track to play
double g_position = 0;     // frames already played in the current track (at the track's rate)
uint32_t g_notifyWindow = 0;
std::vector<int16_t> g_buffer; // samples of the current track
int g_bufferTrack = 0;

std::string Lower(std::string s)
{
    for (auto& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

bool ReadWavInfo(const std::filesystem::path& path, Track& t)
{
    std::ifstream in(path, std::ios::binary);
    char riff[12];
    if (!in.read(riff, 12) || std::memcmp(riff, "RIFF", 4) || std::memcmp(riff + 8, "WAVE", 4)) return false;
    bool haveFormat = false;
    while (in) {
        char id[4];
        uint32_t size = 0;
        if (!in.read(id, 4) || !in.read(reinterpret_cast<char*>(&size), 4)) break;
        const auto here = static_cast<uint64_t>(in.tellg());
        if (!std::memcmp(id, "fmt ", 4)) {
            uint16_t tag = 0, channels = 0, bits = 0;
            uint32_t rate = 0;
            in.read(reinterpret_cast<char*>(&tag), 2);
            in.read(reinterpret_cast<char*>(&channels), 2);
            in.read(reinterpret_cast<char*>(&rate), 4);
            in.seekg(6, std::ios::cur);
            in.read(reinterpret_cast<char*>(&bits), 2);
            if (tag != 1 || bits != 16 || !channels || channels > 2) return false;
            t.channels = channels;
            t.rate = rate;
            haveFormat = true;
        } else if (!std::memcmp(id, "data", 4) && haveFormat) {
            t.file = path;
            t.offset = here;
            t.bytes = size;
            return true;
        }
        in.seekg(static_cast<std::streamoff>(here + size + (size & 1)));
    }
    return false;
}

void ScanFolder()
{
    std::error_code ec;
    auto dir = std::filesystem::path(GameDirectory()) / L"music";
    if (!std::filesystem::is_directory(dir, ec)) dir = std::filesystem::path(GameDirectory()) / L"musica";
    if (!std::filesystem::is_directory(dir, ec)) return;
    const std::regex number(R"((\d{1,2})\D*$)");
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (Lower(entry.path().extension().string()) != ".wav") continue;
        std::smatch m;
        const std::string stem = entry.path().stem().string();
        if (!std::regex_search(stem, m, number)) continue;
        const int n = std::stoi(m[1]);
        Track t;
        if (n >= 2 && n <= 99 && ReadWavInfo(entry.path(), t)) g_tracks[n] = t;
    }
}

// BIN/CUE image: each TRACK nn AUDIO with INDEX 01 mm:ss:ff inside the current FILE.
void ScanCue(const std::filesystem::path& cue)
{
    std::ifstream in(cue);
    if (!in) Log("CD audio: could not open %ls\n", cue.c_str());
    std::string line, file;
    int track = 0;
    bool audio = false;
    struct Start { int track; std::filesystem::path file; uint64_t sector; };
    std::vector<Start> starts;
    while (std::getline(in, line)) {
        std::istringstream words(line);
        std::string key;
        words >> key;
        key = Lower(key);
        if (key == "file") {
            const auto a = line.find('"'), b = line.rfind('"');
            file = a != std::string::npos && b > a ? line.substr(a + 1, b - a - 1) : std::string();
        } else if (key == "track") {
            std::string type;
            words >> track >> type;
            audio = Lower(type) == "audio";
        } else if (key == "index") {
            int index = 0;
            std::string msf;
            words >> index >> msf;
            if (index != 1) continue;
            int mm = 0, ss = 0, ff = 0;
            std::sscanf(msf.c_str(), "%d:%d:%d", &mm, &ss, &ff);
            const uint64_t sector = static_cast<uint64_t>((mm * 60 + ss) * 75 + ff);
            starts.push_back({audio ? track : -track, cue.parent_path() / file, sector});
        }
    }
    for (size_t i = 0; i < starts.size(); ++i) {
        if (starts[i].track <= 0) continue;
        std::error_code ec;
        const uint64_t fileSize = std::filesystem::file_size(starts[i].file, ec);
        if (ec) continue;
        uint64_t end = fileSize / 2352;
        if (i + 1 < starts.size() && starts[i + 1].file == starts[i].file) end = starts[i + 1].sector;
        Track t;
        t.file = starts[i].file;
        t.offset = starts[i].sector * 2352;
        t.bytes = (end - starts[i].sector) * 2352;
        g_tracks[starts[i].track] = t;
    }
}

void Scan()
{
    if (g_scanned) return;
    g_scanned = true;
    wchar_t cue[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"DC_CD_AUDIO", cue, MAX_PATH)) ScanCue(cue);
    else if (!CurrentSettings().cdAudio.empty()) ScanCue(CurrentSettings().cdAudio);
    if (g_tracks.empty()) ScanFolder();
    if (g_tracks.empty()) {
        Log("CD audio: no tracks found (\"music\" folder or DC_CD_AUDIO); the game will run without music\n");
        return;
    }
    for (const auto& [n, t] : g_tracks) {
        Log("CD audio: track %d, %.1f s, from %ls\n", n, static_cast<double>(t.Frames()) / t.rate, t.file.filename().c_str());
    }
}

int LastTrack() { return g_tracks.empty() ? 1 : g_tracks.rbegin()->first; }

bool LoadTrack(int n)
{
    auto it = g_tracks.find(n);
    if (it == g_tracks.end()) return false;
    if (g_bufferTrack == n) return true;
    const Track& t = it->second;
    std::ifstream in(t.file, std::ios::binary);
    in.seekg(static_cast<std::streamoff>(t.offset));
    g_buffer.assign(static_cast<size_t>(t.bytes / 2), 0);
    in.read(reinterpret_cast<char*>(g_buffer.data()), static_cast<std::streamsize>(t.bytes & ~1ull));
    g_bufferTrack = n;
    return true;
}

void NotifyFinished()
{
    if (!g_notifyWindow) return;
    PostMessageA(reinterpret_cast<HWND>(static_cast<intptr_t>(static_cast<int32_t>(g_notifyWindow))), MM_MCINOTIFY,
        MCI_NOTIFY_SUCCESSFUL, kDeviceId);
    g_notifyWindow = 0;
}

// Called from the mixer thread: adds the music to the mix (44.1 kHz stereo).
void MixCd(float* acc, int frames)
{
    std::lock_guard lock(g_lock);
    for (int i = 0; i < frames && g_playing && !g_paused;) {
        if (!LoadTrack(g_current)) {
            // Track without audio (data or missing): move on to the next one.
            if (++g_current > g_endTrack) {
                g_playing = false;
                NotifyFinished();
            }
            g_position = 0;
            continue;
        }
        const Track& t = g_tracks[g_current];
        const double step = static_cast<double>(t.rate) / 44100.0;
        const uint32_t total = t.Frames();
        for (; i < frames; ++i) {
            const uint32_t f = static_cast<uint32_t>(g_position);
            if (f >= total) break;
            const float l = g_buffer[static_cast<size_t>(f) * t.channels] / 32768.0f;
            const float r = t.channels > 1 ? g_buffer[static_cast<size_t>(f) * 2 + 1] / 32768.0f : l;
            acc[i * 2] += l;
            acc[i * 2 + 1] += r;
            g_position += step;
        }
        if (static_cast<uint32_t>(g_position) >= total) {
            g_position = 0;
            if (++g_current > g_endTrack) {
                g_playing = false;
                g_current = g_endTrack;
                NotifyFinished();
            }
        }
    }
}

int TrackFrom(uint32_t value)
{
    // TMSF: track in the low byte. In milliseconds format, the game does not use absolute positions.
    return g_timeFormat == MCI_FORMAT_TMSF ? static_cast<int>(value & 0xFF) : 1;
}

} // namespace

HOST_IMPORT("WINMM.dll", mciSendCommandA)
{
    const uint32_t device = Arg(c, 0), message = Arg(c, 1), flags = Arg(c, 2), params = Arg(c, 3);
    std::lock_guard lock(g_lock);
    uint32_t result = 0;
    switch (message) {
    case MCI_OPEN: {
        Scan();
        const uint32_t type = Rd32(params + 8);
        const std::string name = (flags & MCI_OPEN_TYPE) && !(flags & MCI_OPEN_TYPE_ID) && type ? Lower(ReadString(type)) : "";
        const bool cd = name == "cdaudio" || ((flags & MCI_OPEN_TYPE_ID) && (type & 0xFFFF) == MCI_DEVTYPE_CD_AUDIO);
        if (!cd || g_tracks.empty()) {
            result = MCIERR_DEVICE_NOT_INSTALLED;
            break;
        }
        g_open = true;
        Wr32(params + 4, kDeviceId);
        break;
    }
    case MCI_CLOSE:
        g_playing = false;
        g_open = false;
        break;
    case MCI_SET:
        if (flags & MCI_SET_TIME_FORMAT) g_timeFormat = Rd32(params + 4);
        break;
    case MCI_SEEK:
        g_playing = false;
        if (flags & MCI_TO) g_current = std::clamp(TrackFrom(Rd32(params + 4)), 1, LastTrack());
        else if (flags & MCI_SEEK_TO_START) g_current = 1;
        g_position = 0;
        break;
    case MCI_PLAY: {
        if (flags & MCI_FROM) {
            g_current = std::clamp(TrackFrom(Rd32(params + 4)), 1, LastTrack());
            g_position = 0;
        }
        g_endTrack = (flags & MCI_TO) ? std::clamp(TrackFrom(Rd32(params + 8)) - 1, 1, LastTrack()) : LastTrack();
        if ((flags & MCI_TO) && g_timeFormat == MCI_FORMAT_TMSF && (Rd32(params + 8) & 0xFFFFFF00u)) {
            g_endTrack = std::clamp(TrackFrom(Rd32(params + 8)), 1, LastTrack());
        }
        g_notifyWindow = (flags & MCI_NOTIFY) ? Rd32(params) : 0;
        g_playing = true;
        g_paused = false;
        g_extraAudioSource = MixCd;
        EnsureAudioOutput();
        Log("CD audio: play from track %d through %d\n", g_current, g_endTrack);
        break;
    }
    case MCI_STOP:
        g_playing = false;
        break;
    case MCI_PAUSE:
        g_paused = true;
        break;
    case MCI_RESUME:
        g_paused = false;
        break;
    case MCI_STATUS: {
        const uint32_t item = Rd32(params + 8);
        uint32_t value = 0;
        switch (item) {
        case MCI_STATUS_NUMBER_OF_TRACKS: value = static_cast<uint32_t>(LastTrack()); break;
        case MCI_STATUS_MODE: value = g_playing ? (g_paused ? MCI_MODE_PAUSE : MCI_MODE_PLAY) : MCI_MODE_STOP; break;
        case MCI_STATUS_READY: case MCI_STATUS_MEDIA_PRESENT: value = TRUE; break;
        case MCI_STATUS_CURRENT_TRACK: value = static_cast<uint32_t>(g_current); break;
        case MCI_STATUS_TIME_FORMAT: value = g_timeFormat; break;
        case MCI_STATUS_POSITION: value = static_cast<uint32_t>(g_current); break;
        case MCI_STATUS_LENGTH: {
            auto it = g_tracks.find(static_cast<int>(Rd32(params + 12)));
            value = it == g_tracks.end() ? 0 : static_cast<uint32_t>(1000.0 * it->second.Frames() / it->second.rate);
            break;
        }
        case MCI_CDA_STATUS_TYPE_TRACK:
            value = g_tracks.count(static_cast<int>(Rd32(params + 12))) ? MCI_CDA_TRACK_AUDIO : MCI_CDA_TRACK_OTHER;
            break;
        default:
            result = MCIERR_UNSUPPORTED_FUNCTION;
            break;
        }
        Wr32(params + 4, value);
        break;
    }
    default:
        result = MCIERR_UNSUPPORTED_FUNCTION;
        break;
    }
    if (g_traceImports || message == MCI_OPEN) {
        Log("  mciSendCommandA(device %u, message %04X, flags %08X) -> %u\n", device, message, flags, result);
    }
    Return(c, result, 4);
}
