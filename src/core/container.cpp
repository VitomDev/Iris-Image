// Reads the parts of video files that Media Foundation keeps to itself: the
// index of MOV and MP4 files (ISO/IEC 14496-12) and the program map of MPEG
// transport streams (ISO/IEC 13818-1). Every size and count in the file is
// checked, because files can be damaged or made to look valid.

#include "container.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>

#include "output_file.h"

namespace iris {
namespace {

constexpr LONGLONG kSecond = 10000000;
constexpr ULONGLONG kMaxIndexSize = 256ull << 20;
constexpr size_t kMaxFrames = 20000000;  // 90 hours at 60 frames per second.
constexpr LONGLONG kForever = std::numeric_limits<LONGLONG>::max() / 4;

class File {
public:
    explicit File(const std::wstring& path)
        : handle_(CreateFileW(ToApiPath(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)) {}
    ~File() {
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
    }
    File(const File&) = delete;
    File& operator=(const File&) = delete;

    // Reads up to size bytes and returns how many there were.
    size_t Read(ULONGLONG offset, void* data, size_t size) const {
        LARGE_INTEGER position;
        position.QuadPart = static_cast<LONGLONG>(offset);
        DWORD read = 0;
        if (handle_ == INVALID_HANDLE_VALUE || !SetFilePointerEx(handle_, position, nullptr, FILE_BEGIN) ||
            !ReadFile(handle_, data, static_cast<DWORD>(size), &read, nullptr)) {
            return 0;
        }
        return read;
    }
    ULONGLONG Size() const {
        LARGE_INTEGER size{};
        return handle_ != INVALID_HANDLE_VALUE && GetFileSizeEx(handle_, &size) ? size.QuadPart : 0;
    }

private:
    HANDLE handle_;
};

uint32_t Get32(const BYTE* p) {
    return static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 | static_cast<uint32_t>(p[2]) << 8 |
           p[3];
}
uint64_t Get64(const BYTE* p) { return static_cast<uint64_t>(Get32(p)) << 32 | Get32(p + 4); }

constexpr uint32_t Type(const char (&name)[5]) {
    return static_cast<uint32_t>(name[0]) << 24 | static_cast<uint32_t>(name[1]) << 16 |
           static_cast<uint32_t>(name[2]) << 8 | static_cast<uint32_t>(name[3]);
}

// The contents of a box, inside the index held in memory.
struct Box {
    const BYTE* data = nullptr;
    size_t size = 0;
};

// Calls visit(type, contents) for each box inside another one.
template <typename Visit>
void ForEachBox(Box parent, Visit visit) {
    while (parent.size >= 8) {
        uint64_t size = Get32(parent.data);
        size_t header = 8;
        if (size == 1 && parent.size >= 16) {
            size = Get64(parent.data + 8);
            header = 16;
        } else if (size == 0) {
            size = parent.size;
        }
        if (size < header || size > parent.size) return;
        visit(Get32(parent.data + 4), Box{parent.data + header, static_cast<size_t>(size) - header});
        parent.data += size;
        parent.size -= static_cast<size_t>(size);
    }
}

Box FindBox(Box parent, uint32_t type) {
    Box found;
    ForEachBox(parent, [&](uint32_t t, Box box) {
        if (t == type && !found.data) found = box;
    });
    return found;
}

// Time scale of an "mvhd" or "mdhd" box: units per second. 0 when missing.
uint32_t TimeScale(Box box) {
    const size_t at = box.size > 0 && box.data[0] == 1 ? 20 : 12;
    return box.size >= at + 4 ? Get32(box.data + at) : 0;
}

LONGLONG ToTime(int64_t units, uint32_t scale) {
    const int64_t whole = units / scale;
    if (whole > kForever / kSecond) return kForever;
    if (whole < -kForever / kSecond) return -kForever;
    return whole * kSecond + units % scale * kSecond / scale;
}

// A table is a version and flags, a count and that many entries.
size_t TableCount(Box box, size_t entrySize) {
    if (box.size < 8) return 0;
    return std::min<size_t>(Get32(box.data + 4), (box.size - 8) / entrySize);
}

void ReadEdits(Box list, uint32_t movieScale, uint32_t mediaScale, MovTrack& track) {
    const bool wide = list.size > 0 && list.data[0] == 1;
    const size_t entrySize = wide ? 20 : 12;
    const size_t count = TableCount(list, entrySize);
    LONGLONG shown = 0;  // Time already filled by the entries before.
    bool gap = false;
    for (size_t i = 0; i < count; ++i) {
        const BYTE* entry = list.data + 8 + i * entrySize;
        const uint64_t units = wide ? Get64(entry) : Get32(entry);
        const int64_t mediaTime =
            wide ? static_cast<int64_t>(Get64(entry + 8)) : static_cast<int32_t>(Get32(entry + 4));
        const uint32_t rate = Get32(entry + (wide ? 16 : 8));
        const LONGLONG duration = ToTime(static_cast<int64_t>(std::min<uint64_t>(units, INT64_MAX)), movieScale);
        if (mediaTime < 0) {  // Nothing is shown: a delay when it comes first.
            gap = gap || !track.edits.empty();
            shown = std::min(shown + duration, kForever);
            continue;
        }
        if (units == 0 && i + 1 < count) continue;
        const LONGLONG from = ToTime(mediaTime, mediaScale);
        // A duration of 0 stands for the rest of the track.
        const LONGLONG to = units == 0 ? kForever : std::min(from + duration, kForever);
        if (rate != 0x10000 || gap || (!track.edits.empty() && from + kSecond / 1000 < track.edits.back().to)) {
            track.complexEdits = true;
        }
        const bool continues =
            !track.edits.empty() && !gap && std::abs(from - track.edits.back().to) <= kSecond / 1000;
        if (continues) {
            track.edits.back().to = to;
        } else {
            track.edits.push_back({from, to, shown - from});
        }
        shown = std::min(shown + duration, kForever);
    }
}

void ReadFrameTimes(Box tables, uint32_t scale, MovTrack& track) {
    const Box durations = FindBox(tables, Type("stts"));
    const Box offsets = FindBox(tables, Type("ctts"));
    const size_t offsetRuns = TableCount(offsets, 8);
    size_t offsetRun = 0;
    uint32_t offsetsLeft = 0;
    int32_t offset = 0;
    int64_t time = 0;
    for (size_t run = 0; run < TableCount(durations, 8); ++run) {
        const uint32_t frames = Get32(durations.data + 8 + run * 8);
        const uint32_t duration = Get32(durations.data + 12 + run * 8);
        if (frames > kMaxFrames - track.frameTimes.size()) {
            track.frameTimes.clear();
            return;
        }
        for (uint32_t i = 0; i < frames; ++i) {
            while (offsetsLeft == 0 && offsetRun < offsetRuns) {
                offsetsLeft = Get32(offsets.data + 8 + offsetRun * 8);
                offset = static_cast<int32_t>(Get32(offsets.data + 12 + offsetRun * 8));
                ++offsetRun;
            }
            track.frameTimes.push_back(ToTime(time + (offsetsLeft > 0 ? offset : 0), scale));
            if (offsetsLeft > 0) --offsetsLeft;
            time += duration;
        }
    }
}

// --- MPEG transport streams --------------------------------------------------

constexpr BYTE kSync = 0x47;
constexpr BYTE kPrivateData = 0x06;

int PacketPid(const BYTE* packet) { return (packet[1] & 0x1F) << 8 | packet[2]; }

// Past the end of the packet when it carries nothing.
size_t PayloadStart(const BYTE* packet) {
    if ((packet[3] & 0x10) == 0) return kTransportPacketSize;
    return (packet[3] & 0x20) ? 5 + packet[4] : 4;
}

// Header (3 bytes) + length, which includes a 4-byte checksum.
size_t SectionSize(const BYTE* section) { return 3 + ((section[1] & 0x0F) << 8 | section[2]); }

size_t FirstTrack(const BYTE* map) { return 12 + ((map[10] & 0x0F) << 8 | map[11]); }

// CRC-32 of ISO/IEC 13818-1: 0 for a whole section, with its own at the end.
uint32_t Checksum(const BYTE* data, size_t size) {
    uint32_t crc = 0xFFFFFFFF;
    for (size_t i = 0; i < size; ++i) {
        crc ^= static_cast<uint32_t>(data[i]) << 24;
        for (int bit = 0; bit < 8; ++bit) crc = crc << 1 ^ (crc & 0x80000000 ? 0x04C11DB7 : 0);
    }
    return crc;
}

}  // namespace

bool ReadMovIndex(const std::wstring& path, MovIndex& index) {
    const File file(path);
    const ULONGLONG fileSize = file.Size();
    std::vector<BYTE> data;
    ULONGLONG dataOffset = 0;
    // Find the "moov" box among the ones that make up the file.
    ULONGLONG offset = 0;
    for (int boxes = 0; data.empty(); ++boxes) {
        BYTE header[16];
        const size_t read = file.Read(offset, header, sizeof(header));
        if (read < 8 || boxes == 1000) return false;
        const uint32_t type = Get32(header + 4);
        ULONGLONG size = Get32(header);
        size_t headerSize = 8;
        if (size == 1 && read == 16) {
            size = Get64(header + 8);
            headerSize = 16;
        } else if (size == 0) {
            size = fileSize - offset;
        }
        if (size < headerSize || size > fileSize - offset) return false;
        // Anything else at the beginning is not one of these files.
        if (boxes == 0 && type != Type("ftyp") && type != Type("moov") && type != Type("mdat") &&
            type != Type("wide") && type != Type("free") && type != Type("skip") && type != Type("pnot")) {
            return false;
        }
        if (type == Type("moov")) {
            if (size == headerSize || size - headerSize > kMaxIndexSize) return false;
            data.resize(static_cast<size_t>(size) - headerSize);
            dataOffset = offset + headerSize;
            if (file.Read(dataOffset, data.data(), data.size()) != data.size()) return false;
        }
        offset += size;
    }

    const Box movie{data.data(), data.size()};
    const uint32_t movieScale = TimeScale(FindBox(movie, Type("mvhd")));
    if (movieScale == 0) return false;
    // Fragmented files keep the times of the frames next to them.
    const bool fragmented = FindBox(movie, Type("mvex")).data != nullptr;
    Box videoTables;  // Of the last video track: a file can have many, and each be huge.
    uint32_t videoScale = 0;
    size_t videoTrack = 0;
    ForEachBox(movie, [&](uint32_t type, Box box) {
        if (type != Type("trak")) return;
        const Box edits = FindBox(box, Type("edts"));
        if (edits.data) index.editListOffsets.push_back(dataOffset + (edits.data - data.data()) - 4);

        const Box media = FindBox(box, Type("mdia"));
        const Box handler = FindBox(media, Type("hdlr"));
        const uint32_t scale = TimeScale(FindBox(media, Type("mdhd")));
        if (handler.size < 12 || scale == 0) return;
        const uint32_t kind = Get32(handler.data + 8);
        if (kind != Type("vide") && kind != Type("soun")) return;
        MovTrack track;
        track.video = kind == Type("vide");
        ReadEdits(FindBox(edits, Type("elst")), movieScale, scale, track);
        if (track.video) {
            videoTables = FindBox(FindBox(media, Type("minf")), Type("stbl"));
            videoScale = scale;
            videoTrack = index.tracks.size();
        }
        index.tracks.push_back(std::move(track));
    });
    if (videoScale != 0 && !fragmented) ReadFrameTimes(videoTables, videoScale, index.tracks[videoTrack]);
    return true;
}

bool ReadTransportStream(const std::wstring& path, TransportStream& stream) {
    constexpr size_t kPacket = kTransportPacketSize;
    const File file(path);
    std::vector<BYTE> data((kPacket + 4) * 5);
    data.resize(file.Read(0, data.data(), data.size()));

    // M2TS files put a 4-byte time before each packet.
    size_t start = 0;
    size_t step = 0;
    for (const size_t extra : {size_t{0}, size_t{4}}) {
        if (data.size() < (kPacket + extra) * 5) continue;
        bool matches = true;
        for (size_t i = 0; i < 5; ++i) matches = matches && data[extra + i * (kPacket + extra)] == kSync;
        if (matches) {
            start = extra;
            step = kPacket + extra;
            break;
        }
    }
    if (step == 0) return false;
    stream.packetStart = start;
    stream.packetStep = static_cast<DWORD>(step);
    data.resize(4 << 20);
    data.resize(file.Read(0, data.data(), data.size()));

    std::vector<BYTE> section;
    std::vector<int> privatePids;
    int aacPid = -1;
    bool listed = false;  // The list of tracks has been read.
    for (size_t at = start; at + kPacket <= data.size(); at += step) {
        const BYTE* packet = data.data() + at;
        if (packet[0] != kSync) break;
        const int pid = PacketPid(packet);
        const size_t payload = PayloadStart(packet);
        if (payload >= kPacket) continue;
        const bool first = (packet[1] & 0x40) != 0;

        // The audio itself, whatever the list calls it: MPEG audio and AAC have
        // stream numbers of their own.
        const BYTE* pes = packet + payload;
        const size_t left = kPacket - payload;
        if (first && left > 9 && pes[0] == 0 && pes[1] == 0 && pes[2] == 1 && pes[3] >= 0xC0 && pes[3] <= 0xDF) {
            stream.audio = true;
            const size_t frame = 9 + pes[8];
            // Each AAC frame starts with this mark.
            if (aacPid < 0 && frame + 2 <= left && pes[frame] == 0xFF && (pes[frame + 1] & 0xF6) == 0xF0) aacPid = pid;
        }
        if (listed) {
            if (aacPid >= 0 || (stream.audio && privatePids.empty())) break;
            continue;
        }

        if (pid != std::max(stream.mapPid, 0)) continue;
        size_t from = payload;
        if (first) {
            from += 1 + packet[payload];  // Pointer to the start of the section.
            section.clear();
        } else if (section.empty()) {
            continue;
        }
        if (from >= kPacket) continue;
        section.insert(section.end(), packet + from, packet + kPacket);
        if (section.size() < 12) continue;
        const size_t end = SectionSize(section.data());
        if (section.size() < end) continue;
        if (end < 16) break;

        if (stream.mapPid < 0) {  // Program association: take the first program.
            for (size_t i = 8; i + 4 <= end - 4 && stream.mapPid < 0; i += 4) {
                if (section[i] != 0 || section[i + 1] != 0) {
                    stream.mapPid = (section[i + 2] & 0x1F) << 8 | section[i + 3];
                }
            }
            if (stream.mapPid < 0) break;
            section.clear();
            continue;
        }
        listed = true;
        size_t i = FirstTrack(section.data());
        while (i + 5 <= end - 4) {
            const size_t next = i + 5 + ((section[i + 3] & 0x0F) << 8 | section[i + 4]);
            switch (section[i]) {
                case 0x03: case 0x04:             // MPEG audio.
                case 0x0F: case 0x11:             // AAC.
                case 0x80:                        // Blu-ray PCM.
                case 0x81: case 0x84: case 0x87:  // Dolby Digital and Digital Plus.
                case 0x82: case 0x85: case 0x86:  // DTS.
                case 0x83:                        // Dolby TrueHD.
                    stream.audio = true;
                    return true;
                case kPrivateData:  // The descriptors, if there are any, tell what it is.
                    privatePids.push_back((section[i + 1] & 0x1F) << 8 | section[i + 2]);
                    for (size_t d = i + 5; d + 2 <= std::min(next, end - 4); d += 2 + section[d + 1]) {
                        const BYTE tag = section[d];
                        if (tag == 0x6A || tag == 0x7A || tag == 0x7B || tag == 0x7C ||
                            (tag == 0x05 && d + 6 <= end - 4 && std::memcmp(&section[d + 2], "Opus", 4) == 0)) {
                            stream.audio = true;
                            return true;
                        }
                    }
                    break;
            }
            i = next;
        }
    }
    if (listed && std::ranges::find(privatePids, aacPid) != privatePids.end()) stream.hiddenAacPid = aacPid;
    return true;
}

void ShowHiddenAac(const TransportStream& stream, BYTE (&packet)[kTransportPacketSize]) {
    if (packet[0] != kSync || (packet[1] & 0x40) == 0 || PacketPid(packet) != stream.mapPid) return;
    size_t start = PayloadStart(packet);
    if (start < sizeof(packet)) start += 1 + packet[start];
    if (start + 12 > sizeof(packet)) return;
    BYTE* section = packet + start;
    const size_t end = SectionSize(section);
    // Only a whole, undamaged list is changed.
    if (section[0] != 2 || end < 16 || end > sizeof(packet) - start || Checksum(section, end) != 0) return;
    for (size_t i = FirstTrack(section); i + 5 <= end - 4;) {
        if (section[i] == kPrivateData && ((section[i + 1] & 0x1F) << 8 | section[i + 2]) == stream.hiddenAacPid) {
            section[i] = 0x0F;
        }
        i += 5 + ((section[i + 3] & 0x0F) << 8 | section[i + 4]);
    }
    const uint32_t checksum = Checksum(section, end - 4);
    for (size_t i = 0; i < 4; ++i) section[end - 4 + i] = static_cast<BYTE>(checksum >> (24 - 8 * i));
}

}  // namespace iris
