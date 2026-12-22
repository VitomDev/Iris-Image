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

// True when the file is an MPEG transport stream (MTS, M2TS, TS) with audio.
bool TransportStreamHasAudio(const std::wstring& path);

}  // namespace iris
