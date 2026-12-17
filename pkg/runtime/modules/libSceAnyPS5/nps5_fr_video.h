// SPDX-License-Identifier: GPL-2.0-or-later
//
// NPS5_FRAMERATE_VIDEO=scene (nps5_framerate_logic.h): which playing video freezes the real-time-speed block. Shared by the
// block logic's tests and the player shim (libSceAvPlayer/ps4_avplayer.cpp, nps5_avplayer_freezing_count); plain C, no
// atomics, so the C++ shim can include it.
#pragma once
// A full-screen video (logo, cutscene) has not looped and plays for a bounded time; a video that loops or plays for longer
// than max_ms (0 = no cap) is scenery inside a running level and does not freeze the block.
static inline int nps5_fr_video_player_freezes(int looped, unsigned long long played_ms, unsigned long long max_ms) {
    return !looped && (max_ms == 0 || played_ms < max_ms);
}
