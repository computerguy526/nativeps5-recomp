// SPDX-License-Identifier: GPL-2.0-or-later
//
// NPS5_AUDIO_STATS=1 (diagnostic, default off): cross-module snapshots for the AudioOut stats thread
// (libSceAudioOut/ps4_audioout.c), which prints one "[audiostats]" block per window (NPS5_AUDIO_STATS_MS, default 10000).
// Each module defines its snapshot function; ps4_audioout.c carries weak fallbacks (all zero) for builds and unit tests that do
// not link the module. Counters are cumulative; the stats thread takes the differences per window. With the switch off no
// module counts anything and no thread is started.
#ifndef NPS5_AVSTATS_H
#define NPS5_AVSTATS_H

#include <stdint.h>

// Host VP9 (libSceAnyPS5/nps5_vp9host.c, NPS5_RY_VP9_HOST): the busiest live decoder (most packets) = the movie playing.
typedef struct {
  uint64_t decoders;            // live host decoders
  uint64_t movie_id;            // guest private block of the busiest one, 0 = none
  uint64_t movie_first_mono_us; // CLOCK_MONOTONIC us of its first packet
  uint64_t movie_packets;       // packets decoded (vpx_codec_decode calls with data)
  uint64_t movie_shown;         // frames handed to the guest (get_frame returned a picture)
  uint64_t movie_last_shown_mono_us;
  uint64_t movie_user_priv;     // user_priv of its last packet (what the player tagged it with: a pts or a pointer)
  uint32_t w, h;
} Nps5VideoSnap;
int nps5_vp9host_av_snapshot(Nps5VideoSnap *out); // 1 when a decoder is live

// libSceAjm/ps4_ajm.c: decode jobs on the AJM worker threads, and the guest's sceAjmBatchWait.
typedef struct {
  uint64_t batches, jobs, frames;
  uint64_t job_ns_total, job_ns_max;     // per job, on the worker thread (max: since the last snapshot)
  uint64_t wait_calls, wait_ns_total, wait_ns_max; // sceAjmBatchWait in the guest (max: since the last snapshot)
  uint32_t workers;                      // live AJM contexts = worker threads
} Nps5AjmSnap;
void nps5_ajm_stats_snapshot(Nps5AjmSnap *out);

// libSceAudioOut/nps5_audioout2.c: per AudioOut2 context.
#define NPS5_AO2_SNAP_MAX 8
typedef struct {
  int used;
  int out_port;                 // its legacy AudioOut handle
  uint32_t grain, queue_depth;
  uint64_t pushes, blocking_pushes, advances, adv_dropped;
  uint64_t qlevel_polls, qlevel_avail0; // GetQueueLevel calls / those that answered "no room"
  uint64_t starved_port_grains; // a port had no PCM for a mixed grain (no queued data, no repeat buffer): silence
  uint64_t mix_clips;           // samples clamped at +-1 after the master gain
  uint64_t push_ns, push_ns_max;   // time inside a push (max: since the last snapshot)
  uint64_t room_ns;             // of it, waiting for room for the next grain (NPS5_AO2_PUSH_ROOM=1)
  uint32_t nadv, nadv_max;      // advanced grains not yet pushed: now / max since the last snapshot
} Nps5Ao2CtxSnap;
void nps5_ao2_stats_snapshot(Nps5Ao2CtxSnap out[NPS5_AO2_SNAP_MAX]);

#endif
