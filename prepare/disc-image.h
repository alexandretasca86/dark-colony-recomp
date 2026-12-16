// Reads files from a CD image without mounting it: ISO 9660 over .iso, .bin/.cue and .mdf/.mds images.
#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace prepare {

inline std::string LowerAscii(std::string s)
{
    for (auto& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

class DiscImage {
public:
    struct File {
        uint32_t sector = 0; // first logical sector
        uint32_t size = 0;
    };

    explicit DiscImage(const std::filesystem::path& path) : path_(path)
    {
        const std::string ext = LowerAscii(path.extension().string());
        std::filesystem::path data = path;
        if (ext == ".cue") {
            data = ParseCue(path);
        } else if (ext == ".mds") {
            data = path;
            data.replace_extension(".mdf");
            if (!std::filesystem::exists(data)) throw std::runtime_error("the .mdf file next to the .mds was not found");
        }
        dataFile_ = data;
        in_.open(data, std::ios::binary);
        if (!in_) throw std::runtime_error("cannot open " + data.string());
        DetectLayout();
        ReadTree();
    }

    const std::filesystem::path& Path() const { return path_; }
    const std::filesystem::path& DataFile() const { return dataFile_; }
    // Audio tracks described by the .cue (music); false for other formats.
    bool HasAudioTracks() const { return audioTracks_ > 0; }
    int AudioTrackCount() const { return audioTracks_; }
    std::string Layout() const
    {
        return std::to_string(sectorSize_) + "-byte sectors, data at offset " + std::to_string(dataOffset_);
    }

    // Files by lower-case path with backslashes, e.g. "dc\\avi\\intro.avi".
    const std::map<std::string, File>& Files() const { return files_; }
    const File* Find(const std::string& path) const
    {
        auto it = files_.find(LowerAscii(path));
        return it == files_.end() ? nullptr : &it->second;
    }

    std::vector<uint8_t> Read(const File& f)
    {
        std::vector<uint8_t> out(f.size);
        uint32_t done = 0, sector = f.sector;
        std::array<uint8_t, 2048> buf{};
        while (done < f.size) {
            ReadSector(sector++, buf.data());
            const uint32_t n = std::min<uint32_t>(2048, f.size - done);
            std::memcpy(out.data() + done, buf.data(), n);
            done += n;
        }
        return out;
    }

private:
    std::filesystem::path ParseCue(const std::filesystem::path& cue)
    {
        std::ifstream in(cue);
        if (!in) throw std::runtime_error("cannot open " + cue.string());
        std::string line, currentFile;
        std::filesystem::path dataFile;
        while (std::getline(in, line)) {
            std::istringstream ls(line);
            std::string word;
            ls >> word;
            word = LowerAscii(word);
            if (word == "file") {
                const auto q1 = line.find('"'), q2 = line.rfind('"');
                currentFile = q1 != std::string::npos && q2 > q1 ? line.substr(q1 + 1, q2 - q1 - 1) : std::string();
                if (currentFile.empty()) ls >> currentFile;
            } else if (word == "track") {
                std::string number, mode;
                ls >> number >> mode;
                mode = LowerAscii(mode);
                if (mode == "audio") {
                    ++audioTracks_;
                } else if (dataFile.empty()) {
                    if (mode != "mode1/2048" && mode != "mode1/2352" && mode != "mode2/2352" && mode != "mode2/2336")
                        throw std::runtime_error("unsupported data track mode in the .cue: " + mode);
                    dataFile = cue.parent_path() / std::filesystem::u8path(currentFile);
                }
            }
        }
        if (dataFile.empty()) throw std::runtime_error("the .cue has no data track");
        return dataFile;
    }

    // Finds the sector layout from where the ISO 9660 volume descriptor ("CD001" in sector 16) lies.
    void DetectLayout()
    {
        static const std::pair<uint32_t, uint32_t> layouts[] = {{2048, 0}, {2352, 16}, {2352, 24}, {2336, 8}};
        for (const auto& [size, offset] : layouts) {
            char id[6] = {};
            in_.clear();
            in_.seekg(static_cast<std::streamoff>(16) * size + offset);
            in_.read(id, 6);
            if (in_ && id[0] == 1 && std::memcmp(id + 1, "CD001", 5) == 0) {
                sectorSize_ = size;
                dataOffset_ = offset;
                return;
            }
        }
        throw std::runtime_error("no ISO 9660 file system found in " + dataFile_.string());
    }

    void ReadSector(uint32_t sector, uint8_t* out)
    {
        in_.clear();
        in_.seekg(static_cast<std::streamoff>(sector) * sectorSize_ + dataOffset_);
        in_.read(reinterpret_cast<char*>(out), 2048);
        if (!in_) throw std::runtime_error("read past the end of the image (sector " + std::to_string(sector) + ")");
    }

    static uint32_t U32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | static_cast<uint32_t>(p[3]) << 24; }

    void ReadTree()
    {
        std::array<uint8_t, 2048> pvd{};
        ReadSector(16, pvd.data());
        const uint8_t* root = pvd.data() + 156;
        ReadDirectory(U32(root + 2), U32(root + 10), "", 0);
    }

    void ReadDirectory(uint32_t sector, uint32_t size, const std::string& prefix, int depth)
    {
        if (depth > 16) return;
        std::vector<uint8_t> data = Read(File{sector, size});
        size_t pos = 0;
        while (pos < data.size()) {
            const uint8_t length = data[pos];
            if (length == 0) { // records do not cross sector boundaries
                pos = (pos / 2048 + 1) * 2048;
                continue;
            }
            if (pos + length > data.size() || length < 34) break;
            const uint8_t* r = data.data() + pos;
            const uint8_t nameLength = r[32];
            const bool directory = (r[25] & 2) != 0;
            if (!(nameLength == 1 && (r[33] == 0 || r[33] == 1))) { // skip "." and ".."
                std::string name(reinterpret_cast<const char*>(r + 33), nameLength);
                if (const auto semi = name.find(';'); semi != std::string::npos) name.resize(semi);
                if (!name.empty() && name.back() == '.') name.pop_back();
                const std::string path = prefix + LowerAscii(name);
                if (directory) ReadDirectory(U32(r + 2), U32(r + 10), path + "\\", depth + 1);
                else files_[path] = File{U32(r + 2), U32(r + 10)};
            }
            pos += length;
        }
    }

    std::filesystem::path path_, dataFile_;
    std::ifstream in_;
    uint32_t sectorSize_ = 2048, dataOffset_ = 0;
    int audioTracks_ = 0;
    std::map<std::string, File> files_;
};

} // namespace prepare
