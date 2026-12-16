// dc-prepare: builds a ready-to-run Dark Colony folder from images of the game CD, without
// installing the game or mounting the images.
//
// Usage:
//   dc-prepare.exe <output folder> <image or folder> [<image or folder> ...]
//   dc-prepare.exe --list <image>          prints size and SHA-256 of the CD-only files
//
// Images: .iso, .cue (with .bin or .iso), .mds/.mdf, or a raw .bin/.mdf. A folder stands for the
// images inside it. When several images are given (copies of the same CD), each file is taken from
// a copy that passes verification.
//
// The output folder receives:
//   game\           the full installation (the contents of third.z, as the "large" install), plus
//                   the files the game reads from the CD: videos (avi), encyclopedia (encyclo) and
//                   briefing voices (mission\*.wav)
//   dc-native.ini   [Media] CdFolder=game (the runtime serves the CD from that folder), and CdAudio
//                   when an image has audio tracks (music)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>

#include "cd-files.h"
#include "disc-image.h"
#include "installshield3.h"
#include "../runtime/settings-file.h"

#include <cstdio>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#pragma comment(lib, "bcrypt.lib")

namespace fs = std::filesystem;
using namespace prepare;

namespace {

constexpr char kSupportedSha256[] = "61f2c76f038a6927defde80a3b848eaed80cb6ac9e596837c25d4840da89646d";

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
    static const char* hex = "0123456789abcdef";
    std::string s;
    for (uint8_t b : digest) {
        s += hex[b >> 4];
        s += hex[b & 15];
    }
    return s;
}

void WriteFile(const fs::path& path, const std::vector<uint8_t>& data)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    if (!out) throw std::runtime_error("cannot write " + path.string());
}

fs::path InGame(const fs::path& game, const std::string& relative)
{
    fs::path p = game;
    size_t start = 0;
    while (start <= relative.size()) {
        const size_t end = relative.find('\\', start);
        p /= relative.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return p;
}

bool IsCdOnly(const std::string& path) // relative to the CD's "dc" folder
{
    if (path.rfind("avi\\", 0) == 0 || path.rfind("encyclo\\", 0) == 0) return path.find('\\', path.find('\\') + 1) == std::string::npos;
    return path.rfind("mission\\", 0) == 0 && path.size() > 4 && path.compare(path.size() - 4, 4, ".wav") == 0 &&
        path.find('\\', 8) == std::string::npos;
}

const KnownFile* Known(const std::string& path)
{
    for (const auto& k : kCdFiles) {
        if (path == k.path) return &k;
    }
    return nullptr;
}

int List(const fs::path& imagePath)
{
    DiscImage image(imagePath);
    for (const auto& [path, file] : image.Files()) {
        if (path.rfind("dc\\", 0) != 0 || !IsCdOnly(path.substr(3))) continue;
        std::printf("%s\t%u\t%s\n", path.substr(3).c_str(), file.size, Sha256(image.Read(file)).c_str());
    }
    return 0;
}

int Prepare(const fs::path& output, const std::vector<fs::path>& imagePaths)
{
    std::vector<std::unique_ptr<DiscImage>> images;
    for (const auto& p : imagePaths) {
        images.push_back(std::make_unique<DiscImage>(p));
        const auto& img = *images.back();
        std::printf("Image %s: %zu files, %s%s\n", p.filename().string().c_str(), img.Files().size(), img.Layout().c_str(),
            img.HasAudioTracks() ? (", " + std::to_string(img.AudioTrackCount()) + " audio tracks").c_str() : "");
    }
    const fs::path game = output / "game";
    fs::create_directories(game);
    int problems = 0;

    // 1. The installation: every entry of third.z, taken from the first copy that decompresses it.
    struct Archive {
        std::vector<uint8_t> data;
        std::map<std::string, Is3Entry> entries;
    };
    std::vector<Archive> archives;
    std::vector<std::string> order; // installation order, from the first readable index
    for (auto& img : images) {
        const auto* f = img->Find("third.z");
        if (!f) continue;
        Archive a;
        a.data = img->Read(*f);
        try {
            for (auto& e : Is3Index(a.data)) {
                if (archives.empty()) order.push_back(e.path);
                a.entries[e.path] = std::move(e);
            }
        } catch (const std::exception& ex) {
            std::printf("  %s: third.z index unreadable (%s)\n", img->Path().filename().string().c_str(), ex.what());
            continue;
        }
        archives.push_back(std::move(a));
    }
    if (archives.empty()) throw std::runtime_error("no image has a readable third.z: this does not look like a Dark Colony CD");
    size_t installed = 0, kept = 0;
    for (const auto& path : order) {
        const fs::path target = InGame(game, path);
        if (path.rfind("save\\", 0) == 0 && fs::exists(target)) { // keep the player's saves
            ++kept;
            continue;
        }
        bool done = false;
        std::string lastError = "not in the archive";
        for (const auto& a : archives) {
            auto it = a.entries.find(path);
            if (it == a.entries.end()) continue;
            const Is3Entry& e = it->second;
            try {
                if (static_cast<size_t>(e.offset) + e.packed > a.data.size()) throw std::runtime_error("entry past the end of the archive");
                WriteFile(target, Explode(a.data.data() + e.offset, e.packed, e.size));
                done = true;
                break;
            } catch (const std::exception& ex) {
                lastError = ex.what();
            }
        }
        if (done) {
            ++installed;
        } else {
            std::printf("  damaged in every copy: %s (%s)\n", path.c_str(), lastError.c_str());
            ++problems;
        }
    }
    std::printf("Installation: %zu files from third.z%s\n", installed,
        kept ? (", " + std::to_string(kept) + " existing saves kept").c_str() : "");

    {
        std::ifstream in(game / "dc.exe", std::ios::binary);
        std::vector<uint8_t> exe((std::istreambuf_iterator<char>(in)), {});
        if (Sha256(exe) != kSupportedSha256) throw std::runtime_error("the dc.exe extracted from the CD is not the supported revision");
        std::printf("dc.exe: supported revision (SHA-256 %.16s...)\n", kSupportedSha256);
    }

    // 2. Files the game reads from the CD. Each comes from a copy whose SHA-256 matches the known
    // good file; if no copy matches, the first one found is used and reported.
    std::set<std::string> cdPaths;
    for (const auto& img : images) {
        for (const auto& [path, file] : img->Files()) {
            if (path.rfind("dc\\", 0) == 0 && IsCdOnly(path.substr(3))) cdPaths.insert(path.substr(3));
        }
    }
    for (const auto& k : kCdFiles) cdPaths.insert(k.path);
    size_t verified = 0, unverified = 0, damaged = 0, missing = 0;
    std::map<std::string, std::vector<std::string>> missingByFolder;
    for (const auto& path : cdPaths) {
        const KnownFile* known = Known(path);
        std::vector<uint8_t> chosen;
        bool found = false, good = false;
        for (auto& img : images) {
            const auto* f = img->Find("dc\\" + path);
            if (!f) continue;
            std::vector<uint8_t> data;
            try {
                data = img->Read(*f);
            } catch (const std::exception&) {
                continue;
            }
            if (known && data.size() == known->size && Sha256(data) == known->sha256) {
                chosen = std::move(data);
                found = good = true;
                break;
            }
            if (!found) {
                chosen = std::move(data);
                found = true;
            }
        }
        if (!found) {
            missingByFolder[path.substr(0, path.find('\\'))].push_back(path);
            ++missing;
            continue;
        }
        WriteFile(InGame(game, path), chosen);
        if (good) {
            ++verified;
        } else if (known) {
            std::printf("  damaged (differs from the known good file): %s\n", path.c_str());
            ++damaged;
        } else {
            ++unverified;
        }
    }
    for (const auto& [folder, paths] : missingByFolder) {
        if (paths.size() <= 5) {
            for (const auto& path : paths) std::printf("  missing from every image: %s\n", path.c_str());
        } else {
            std::printf("  missing from every image: %zu files of the %s folder\n", paths.size(), folder.c_str());
        }
    }
    std::printf("CD files: %zu verified%s%s%s\n", verified, unverified ? (", " + std::to_string(unverified) + " not in the list of known files").c_str() : "",
        damaged ? (", " + std::to_string(damaged) + " damaged").c_str() : "", missing ? (", " + std::to_string(missing) + " missing").c_str() : "");

    // 3. dc-native.ini: the runtime serves the CD from game\ (read-only), and plays the music from
    // the first image with audio tracks.
    const fs::path ini = output / "dc-native.ini";
    std::vector<std::string> lines;
    {
        std::ifstream in(ini);
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(line);
        }
    }
    if (lines.empty()) lines = settings_file::DefaultLines();
    settings_file::SetValue(lines, "Media", "CdFolder", "game");
    for (const auto& img : images) {
        if (img->HasAudioTracks()) {
            settings_file::SetValue(lines, "Media", "CdAudio", fs::absolute(img->Path()).u8string());
            std::printf("Music: %s\n", img->Path().filename().string().c_str());
            break;
        }
    }
    {
        std::ofstream out(ini, std::ios::trunc);
        for (const auto& line : lines) out << line << "\n";
    }
    if (damaged || missing) {
        std::printf("\nSome CD files are damaged or missing. The game runs, but the affected videos or encyclopedia\n"
                    "entries may fail. Another copy of the CD, given as an extra image, can supply them.\n");
    }
    return problems ? 1 : 0;
}

} // namespace

// Expands folders into the images they contain. A .cue or .mds stands for the data files it
// refers to (.bin, .iso, .mdf), which are then not taken again as images of their own.
std::vector<fs::path> ExpandImages(const std::vector<fs::path>& arguments)
{
    std::vector<fs::path> result;
    for (const auto& arg : arguments) {
        if (!fs::is_directory(arg)) {
            result.push_back(arg);
            continue;
        }
        std::vector<fs::path> descriptors, data;
        for (const auto& entry : fs::recursive_directory_iterator(arg)) {
            if (!entry.is_regular_file()) continue;
            const std::string ext = LowerAscii(entry.path().extension().string());
            if (ext == ".cue" || ext == ".mds") descriptors.push_back(entry.path());
            else if (ext == ".iso" || ext == ".bin" || ext == ".mdf" || ext == ".img") data.push_back(entry.path());
        }
        std::set<std::string> referenced;
        for (const auto& d : descriptors) {
            if (LowerAscii(d.extension().string()) == ".mds") {
                referenced.insert(LowerAscii(fs::path(d).replace_extension(".mdf").string()));
                continue;
            }
            std::ifstream in(d);
            std::string line;
            while (std::getline(in, line)) {
                const auto q1 = line.find('"'), q2 = line.rfind('"');
                if (LowerAscii(line).find("file") == std::string::npos || q1 == std::string::npos || q2 <= q1) continue;
                referenced.insert(LowerAscii((d.parent_path() / fs::u8path(line.substr(q1 + 1, q2 - q1 - 1))).string()));
            }
        }
        std::sort(descriptors.begin(), descriptors.end());
        std::sort(data.begin(), data.end());
        result.insert(result.end(), descriptors.begin(), descriptors.end());
        for (const auto& f : data) {
            if (!referenced.count(LowerAscii(f.string()))) result.push_back(f);
        }
    }
    return result;
}

int wmain(int argc, wchar_t** argv)
{
    try {
        if (argc == 3 && std::wstring(argv[1]) == L"--list") return List(argv[2]);
        if (argc < 3) {
            std::fputs("Usage: dc-prepare.exe <output folder> <CD image or folder> [<CD image or folder> ...]\n"
                       "       dc-prepare.exe --list <CD image>\n"
                       "Images: .iso, .cue (BIN/CUE), .mds/.mdf\n", stderr);
            return 2;
        }
        const std::vector<fs::path> images = ExpandImages(std::vector<fs::path>(argv + 2, argv + argc));
        if (images.empty()) {
            std::fprintf(stderr, "No CD image found. Put an image of the Dark Colony CD (.iso, .cue/.bin or .mds/.mdf)\n"
                                 "in the folder given, then run again.\n");
            return 1;
        }
        return Prepare(argv[1], images);
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "Error: %s\n", ex.what());
        return 1;
    }
}
