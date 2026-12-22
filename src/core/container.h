#pragma once

#include <windows.h>

#include <string>
#include <vector>

namespace iris {

// What Media Foundation does not tell about a video file: it follows only some
// of the edit lists of MOV and MP4 files (and not well), and says nothing about
// audio tracks it cannot read. All times are in 100 ns units.

// One stretch of a track that is played: its frames and samples from "from" up
// to (not including) "to" are shown at their own time plus "shift".
struct Edit {
    LONGLONG from = 0;
    LONGLONG to = 0;
    LONGLONG shift = 0;

    bool operator==(const Edit&) const = default;
};

struct MovTrack {
    bool video = false;  // Otherwise audio.
    // Empty when the track is played as it is stored.
    std::vector<Edit> edits;
    // Repeats, reorders, pauses or changes the speed: more than cuts and delays.
    bool complexEdits = false;
    // Last video track only: when each frame is shown, before the edits, in the
    // order they are stored. Empty when the file does not say it in one place.
    std::vector<LONGLONG> frameTimes;
};

struct MovIndex {
    std::vector<MovTrack> tracks;            // Video and audio only, in file order.
    std::vector<ULONGLONG> editListOffsets;  // Where the type of each "edts" box is.
};

// Reads the index of a MOV or MP4 file. False when the file is something else or
// its index cannot be understood.
bool ReadMovIndex(const std::wstring& path, MovIndex& index);

// What an MPEG transport stream (MTS, M2TS, TS) says about its audio.
struct TransportStream {
    bool audio = false;
    // Some programs (ffmpeg in M2TS files) list AAC as private data, and Media
    // Foundation passes over it. This is where such a track is; -1: there is none,
    // or some other audio is listed as it should be.
    int hiddenAacPid = -1;
    int mapPid = -1;           // Of the packets with the list of tracks.
    ULONGLONG packetStart = 0;  // Of the first packet in the file.
    DWORD packetStep = 0;       // From one packet to the next.
};
constexpr size_t kTransportPacketSize = 188;

// Reads the beginning of the file. False when it is something else.
bool ReadTransportStream(const std::wstring& path, TransportStream& stream);

// Lists the hidden AAC track as AAC if this packet has the list of tracks.
void ShowHiddenAac(const TransportStream& stream, BYTE (&packet)[kTransportPacketSize]);

}  // namespace iris
