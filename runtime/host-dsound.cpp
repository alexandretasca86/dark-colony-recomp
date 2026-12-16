// Emulated DirectSound for the translated code: buffers in guest memory, a custom mixer
// and 16-bit stereo output at 44.1 kHz through Windows waveOut.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmsystem.h>

#include "host-com.h"
#include "host-window.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <cmath>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#pragma comment(lib, "winmm.lib")

using namespace guest;

namespace {

constexpr uint32_t DS_OK = 0;
constexpr uint32_t DSERR_INVALIDPARAM = 0x80070057u;
constexpr uint32_t DSBCAPS_PRIMARYBUFFER = 0x1;
constexpr uint32_t DSBPLAY_LOOPING = 0x1;
constexpr uint32_t DSBSTATUS_PLAYING = 0x1, DSBSTATUS_LOOPING = 0x4;
constexpr uint32_t DSBLOCK_FROMWRITECURSOR = 0x1, DSBLOCK_ENTIREBUFFER = 0x2;

constexpr int kOutputRate = 44100;
constexpr int kBlockFrames = 1024; // ~23 ms per block
constexpr int kBlocks = 4;

struct SoundData {
    uint32_t address = 0; // samples in guest memory
    uint32_t bytes = 0;
};

struct Buffer : HostObject {
    std::shared_ptr<SoundData> data;
    bool primary = false;
    uint16_t channels = 1, bits = 8, blockAlign = 1;
    uint32_t baseRate = 22050, rate = 22050;
    int32_t volume = 0, pan = 0;
    bool playing = false, looping = false;
    double position = 0; // in sample frames
    uint32_t Frames() const { return blockAlign ? data->bytes / blockAlign : 0; }
    uint32_t PositionBytes() const { return static_cast<uint32_t>(position) * blockAlign; }
};

std::recursive_mutex g_lock;
std::vector<Buffer*> g_buffers;
uint32_t g_dsVtable = 0, g_bufferVtable = 0;
std::once_flag g_started;

float Gain(int32_t hundredthsOfDb) { return hundredthsOfDb >= 0 ? 1.0f : std::pow(10.0f, hundredthsOfDb / 2000.0f); }

float Sample(const Buffer& b, uint32_t frame, int channel)
{
    const uint32_t a = b.data->address + frame * b.blockAlign + (b.channels > 1 ? channel : 0) * (b.bits / 8);
    if (b.bits == 16) return static_cast<int16_t>(Rd16(a)) / 32768.0f;
    return (static_cast<int>(Rd8(a)) - 128) / 128.0f;
}

} // namespace

namespace guest {
// Additional audio source (emulated CD audio): adds 44.1 kHz stereo frames into acc.
void (*g_extraAudioSource)(float* acc, int frames) = nullptr;
void EnsureAudioOutput();
} // namespace guest

namespace {

std::atomic<bool> g_audioPaused{false};

void Mix(int16_t* out, int frames)
{
    std::vector<float> acc(static_cast<size_t>(frames) * 2, 0.0f);
    if (g_audioPaused) {
        std::memset(out, 0, static_cast<size_t>(frames) * 4);
        return;
    }
    if (g_extraAudioSource) g_extraAudioSource(acc.data(), frames);
    {
        std::lock_guard lock(g_lock);
        for (Buffer* b : g_buffers) {
            if (!b->playing || b->primary || !b->data || !b->Frames()) continue;
            const double step = static_cast<double>(b->rate) / kOutputRate;
            const float gain = Gain(b->volume);
            const float left = gain * (b->pan > 0 ? Gain(-b->pan) : 1.0f);
            const float right = gain * (b->pan < 0 ? Gain(b->pan) : 1.0f);
            const uint32_t total = b->Frames();
            for (int i = 0; i < frames; ++i) {
                uint32_t f = static_cast<uint32_t>(b->position);
                if (f >= total) {
                    if (!b->looping) {
                        b->playing = false;
                        b->position = 0;
                        break;
                    }
                    b->position = std::fmod(b->position, static_cast<double>(total));
                    f = static_cast<uint32_t>(b->position);
                }
                const float l = Sample(*b, f, 0), r = b->channels > 1 ? Sample(*b, f, 1) : l;
                acc[i * 2] += l * left;
                acc[i * 2 + 1] += r * right;
                b->position += step;
            }
        }
    }
    for (size_t i = 0; i < acc.size(); ++i) out[i] = static_cast<int16_t>(std::clamp(acc[i], -1.0f, 1.0f) * 32767.0f);
    // Diagnostics: DC_AUDIO_DUMP writes the mix as raw PCM (stereo, 16-bit, 44.1 kHz).
    static FILE* dump = [] {
        const char* path = std::getenv("DC_AUDIO_DUMP");
        return path ? std::fopen(path, "wb") : nullptr;
    }();
    if (dump) {
        std::fwrite(out, sizeof(int16_t), static_cast<size_t>(frames) * 2, dump);
        std::fflush(dump);
    }
}

void OutputThread()
{
    WAVEFORMATEX fmt{};
    fmt.wFormatTag = WAVE_FORMAT_PCM;
    fmt.nChannels = 2;
    fmt.nSamplesPerSec = kOutputRate;
    fmt.wBitsPerSample = 16;
    fmt.nBlockAlign = 4;
    fmt.nAvgBytesPerSec = kOutputRate * 4;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HWAVEOUT wave = nullptr;
    if (waveOutOpen(&wave, WAVE_MAPPER, &fmt, reinterpret_cast<DWORD_PTR>(event), 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
        Log("DirectSound: could not open the audio output; the game continues without sound\n");
        return;
    }
    std::vector<int16_t> memory(static_cast<size_t>(kBlocks) * kBlockFrames * 2);
    WAVEHDR headers[kBlocks]{};
    for (int i = 0; i < kBlocks; ++i) {
        headers[i].lpData = reinterpret_cast<char*>(&memory[static_cast<size_t>(i) * kBlockFrames * 2]);
        headers[i].dwBufferLength = kBlockFrames * 4;
        waveOutPrepareHeader(wave, &headers[i], sizeof(WAVEHDR));
        Mix(reinterpret_cast<int16_t*>(headers[i].lpData), kBlockFrames);
        waveOutWrite(wave, &headers[i], sizeof(WAVEHDR));
    }
    for (;;) {
        WaitForSingleObject(event, 50);
        for (auto& h : headers) {
            if (!(h.dwFlags & WHDR_DONE)) continue;
            Mix(reinterpret_cast<int16_t*>(h.lpData), kBlockFrames);
            waveOutWrite(wave, &h, sizeof(WAVEHDR));
        }
    }
}

void StartOutput()
{
    std::call_once(g_started, [] { std::thread(OutputThread).detach(); });
}
} // namespace

void guest::EnsureAudioOutput() { StartOutput(); }
void guest::PauseAudio(bool paused) { g_audioPaused = paused; }

namespace {

Buffer* Self(Cpu& c) { return Unwrap<Buffer>(Arg(c, 0)); }

void SetFormatFrom(Buffer& b, uint32_t wfx)
{
    if (!wfx) return;
    b.channels = std::max<uint16_t>(1, Rd16(wfx + 2));
    b.baseRate = b.rate = Rd32(wfx + 4);
    b.blockAlign = std::max<uint16_t>(1, Rd16(wfx + 12));
    b.bits = Rd16(wfx + 14);
}

// ---------------------------------------------------------------- IDirectSound

void DS_CreateSoundBuffer(Cpu& c)
{
    const uint32_t desc = Arg(c, 1), out = Arg(c, 2);
    const uint32_t flags = Rd32(desc + 4), bytes = Rd32(desc + 8), wfx = Rd32(desc + 16);
    auto* b = new Buffer;
    b->data = std::make_shared<SoundData>();
    b->primary = (flags & DSBCAPS_PRIMARYBUFFER) != 0;
    if (!b->primary) {
        if (!bytes || !wfx) {
            delete b;
            Return(c, DSERR_INVALIDPARAM, 4);
            return;
        }
        SetFormatFrom(*b, wfx);
        b->data->bytes = bytes;
        b->data->address = GuestAlloc(bytes, 16);
        std::memset(Ptr(b->data->address), b->bits == 8 ? 0x80 : 0, bytes);
    }
    WrapObject(b, g_bufferVtable);
    {
        std::lock_guard lock(g_lock);
        g_buffers.push_back(b);
    }
    Wr32(out, b->guestThis);
    Return(c, DS_OK, 4);
}

void DS_DuplicateSoundBuffer(Cpu& c)
{
    Buffer* src = Unwrap<Buffer>(Arg(c, 1));
    if (!src) {
        Return(c, DSERR_INVALIDPARAM, 3);
        return;
    }
    auto* b = new Buffer;
    {
        std::lock_guard lock(g_lock);
        b->data = src->data;
        b->channels = src->channels;
        b->bits = src->bits;
        b->blockAlign = src->blockAlign;
        b->baseRate = b->rate = src->baseRate;
        b->volume = src->volume;
        b->pan = src->pan;
    }
    WrapObject(b, g_bufferVtable);
    {
        std::lock_guard lock(g_lock);
        g_buffers.push_back(b);
    }
    Wr32(Arg(c, 2), b->guestThis);
    Return(c, DS_OK, 3);
}

void DS_GetCaps(Cpu& c)
{
    const uint32_t caps = Arg(c, 1);
    const uint32_t size = Rd32(caps);
    if (size > 4 && size < 0x200) std::memset(Ptr(caps + 4), 0, size - 4);
    Return(c, DS_OK, 2);
}

void DS_SetCooperativeLevel(Cpu& c) { Return(c, DS_OK, 3); }
void DS_Compact(Cpu& c) { Return(c, DS_OK, 1); }
void DS_GetSpeakerConfig(Cpu& c) { Wr32(Arg(c, 1), 4 /* DSSPEAKER_STEREO */); Return(c, DS_OK, 2); }
void DS_SetSpeakerConfig(Cpu& c) { Return(c, DS_OK, 2); }

// ---------------------------------------------------------------- IDirectSoundBuffer

void B_Release(Cpu& c)
{
    Buffer* b = Self(c);
    uint32_t refs = 0;
    if (b) {
        std::lock_guard lock(g_lock);
        if (b->refs) --b->refs;
        refs = b->refs;
        if (!refs) {
            b->playing = false;
            g_buffers.erase(std::remove(g_buffers.begin(), g_buffers.end(), b), g_buffers.end());
        }
    }
    Return(c, refs, 1);
}

void B_GetCaps(Cpu& c)
{
    Buffer* b = Self(c);
    const uint32_t caps = Arg(c, 1);
    Wr32(caps + 4, b->primary ? DSBCAPS_PRIMARYBUFFER : 0);
    Wr32(caps + 8, b->data ? b->data->bytes : 0);
    Wr32(caps + 12, 0);
    Wr32(caps + 16, 0);
    Return(c, DS_OK, 2);
}

void B_GetCurrentPosition(Cpu& c)
{
    Buffer* b = Self(c);
    const uint32_t play = Arg(c, 1), write = Arg(c, 2);
    uint32_t p = 0, w = 0;
    {
        std::lock_guard lock(g_lock);
        if (b->data && b->data->bytes) {
            p = b->PositionBytes() % b->data->bytes;
            // Write cursor about 10 ms ahead, as on a real device.
            const uint32_t ahead = ((b->rate / 100) * b->blockAlign);
            w = b->playing ? (p + ahead) % b->data->bytes : p;
        }
    }
    if (play) Wr32(play, p);
    if (write) Wr32(write, w);
    Return(c, DS_OK, 3);
}

void B_GetFormat(Cpu& c)
{
    Buffer* b = Self(c);
    const uint32_t wfx = Arg(c, 1), size = Arg(c, 2), written = Arg(c, 3);
    if (wfx && size >= 16) {
        Wr16(wfx, WAVE_FORMAT_PCM);
        Wr16(wfx + 2, b->channels);
        Wr32(wfx + 4, b->baseRate);
        Wr32(wfx + 8, b->baseRate * b->blockAlign);
        Wr16(wfx + 12, b->blockAlign);
        Wr16(wfx + 14, b->bits);
        if (size >= 18) Wr16(wfx + 16, 0);
    }
    if (written) Wr32(written, 18);
    Return(c, DS_OK, 4);
}

void B_GetVolume(Cpu& c) { Wr32(Arg(c, 1), static_cast<uint32_t>(Self(c)->volume)); Return(c, DS_OK, 2); }
void B_GetPan(Cpu& c) { Wr32(Arg(c, 1), static_cast<uint32_t>(Self(c)->pan)); Return(c, DS_OK, 2); }
void B_GetFrequency(Cpu& c) { Wr32(Arg(c, 1), Self(c)->rate); Return(c, DS_OK, 2); }

void B_GetStatus(Cpu& c)
{
    Buffer* b = Self(c);
    std::lock_guard lock(g_lock);
    Wr32(Arg(c, 1), (b->playing ? DSBSTATUS_PLAYING : 0) | (b->playing && b->looping ? DSBSTATUS_LOOPING : 0));
    Return(c, DS_OK, 2);
}

void B_Lock(Cpu& c)
{
    Buffer* b = Self(c);
    uint32_t offset = Arg(c, 1), bytes = Arg(c, 2);
    const uint32_t p1 = Arg(c, 3), n1 = Arg(c, 4), p2 = Arg(c, 5), n2 = Arg(c, 6), flags = Arg(c, 7);
    const uint32_t size = b->data ? b->data->bytes : 0;
    if (!size) {
        Return(c, DSERR_INVALIDPARAM, 8);
        return;
    }
    if (flags & DSBLOCK_FROMWRITECURSOR) {
        std::lock_guard lock(g_lock);
        offset = (b->PositionBytes() + (b->rate / 100) * b->blockAlign) % size;
    }
    if (flags & DSBLOCK_ENTIREBUFFER) bytes = size;
    offset %= size;
    bytes = std::min(bytes, size);
    const uint32_t first = std::min(bytes, size - offset);
    Wr32(p1, b->data->address + offset);
    Wr32(n1, first);
    if (p2) Wr32(p2, bytes > first ? b->data->address : 0);
    if (n2) Wr32(n2, bytes - first);
    Return(c, DS_OK, 8);
}

void B_Unlock(Cpu& c) { Return(c, DS_OK, 5); }

void B_Play(Cpu& c)
{
    Buffer* b = Self(c);
    StartOutput();
    {
        std::lock_guard lock(g_lock);
        b->looping = (Arg(c, 3) & DSBPLAY_LOOPING) != 0;
        b->playing = true;
        if (std::find(g_buffers.begin(), g_buffers.end(), b) == g_buffers.end()) g_buffers.push_back(b);
    }
    Return(c, DS_OK, 4);
}

void B_SetCurrentPosition(Cpu& c)
{
    Buffer* b = Self(c);
    std::lock_guard lock(g_lock);
    if (b->blockAlign) b->position = static_cast<double>(Arg(c, 1) / b->blockAlign);
    Return(c, DS_OK, 2);
}

void B_SetFormat(Cpu& c)
{
    // Primary buffer format: the mix is always converted to the host output format.
    Return(c, DS_OK, 2);
}

void B_SetVolume(Cpu& c)
{
    Buffer* b = Self(c);
    std::lock_guard lock(g_lock);
    b->volume = std::clamp(static_cast<int32_t>(Arg(c, 1)), -10000, 0);
    Return(c, DS_OK, 2);
}

void B_SetPan(Cpu& c)
{
    Buffer* b = Self(c);
    std::lock_guard lock(g_lock);
    b->pan = std::clamp(static_cast<int32_t>(Arg(c, 1)), -10000, 10000);
    Return(c, DS_OK, 2);
}

void B_SetFrequency(Cpu& c)
{
    Buffer* b = Self(c);
    std::lock_guard lock(g_lock);
    const uint32_t f = Arg(c, 1);
    b->rate = f ? f : b->baseRate;
    Return(c, DS_OK, 2);
}

void B_Stop(Cpu& c)
{
    Buffer* b = Self(c);
    std::lock_guard lock(g_lock);
    b->playing = false;
    Return(c, DS_OK, 1);
}

void B_Restore(Cpu& c) { Return(c, DS_OK, 1); }

void BuildTables()
{
    if (g_dsVtable) return;
    g_dsVtable = BuildVtable("IDirectSound", {
        {"QueryInterface", nullptr}, {"AddRef", ComAddRef}, {"Release", ComRelease},
        {"CreateSoundBuffer", DS_CreateSoundBuffer}, {"GetCaps", DS_GetCaps},
        {"DuplicateSoundBuffer", DS_DuplicateSoundBuffer}, {"SetCooperativeLevel", DS_SetCooperativeLevel},
        {"Compact", DS_Compact}, {"GetSpeakerConfig", DS_GetSpeakerConfig}, {"SetSpeakerConfig", DS_SetSpeakerConfig},
        {"Initialize", nullptr}});
    g_bufferVtable = BuildVtable("IDirectSoundBuffer", {
        {"QueryInterface", nullptr}, {"AddRef", ComAddRef}, {"Release", B_Release}, {"GetCaps", B_GetCaps},
        {"GetCurrentPosition", B_GetCurrentPosition}, {"GetFormat", B_GetFormat}, {"GetVolume", B_GetVolume},
        {"GetPan", B_GetPan}, {"GetFrequency", B_GetFrequency}, {"GetStatus", B_GetStatus}, {"Initialize", nullptr},
        {"Lock", B_Lock}, {"Play", B_Play}, {"SetCurrentPosition", B_SetCurrentPosition}, {"SetFormat", B_SetFormat},
        {"SetVolume", B_SetVolume}, {"SetPan", B_SetPan}, {"SetFrequency", B_SetFrequency}, {"Stop", B_Stop},
        {"Unlock", B_Unlock}, {"Restore", B_Restore}});
}

struct DirectSound : HostObject {};

} // namespace

HOST_IMPORT("DSOUND.dll", DirectSoundCreate)
{
    BuildTables();
    auto* ds = new DirectSound;
    WrapObject(ds, g_dsVtable);
    Wr32(Arg(c, 1), ds->guestThis);
    Log("DirectSoundCreate -> %08X\n", ds->guestThis);
    Return(c, DS_OK, 3);
}
