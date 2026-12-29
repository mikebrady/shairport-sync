#pragma once

/* Match the player's bounded packet window. No allocation on packet arrival. */
#define AUDIO_BITRATE_HISTORY_SIZE 1024
#define AUDIO_BITRATE_REPORT 1
#define AUDIO_BITRATE_RESET 2

typedef struct {
  uint64_t bytes, samples, next_report;
  uint32_t rate;
  int have_packet;
  struct {
    uint32_t sequence, timestamp;
    int valid;
  } packets[AUDIO_BITRATE_HISTORY_SIZE];
} audio_bitrate_meter;

/* Used only by the player thread. The totals are for the play session. Everything else is for the
 * present reporting interval. */
typedef struct {
  int64_t sync_error_sum; // nanoseconds
  uint64_t sync_error_count;
  uint64_t frames_played, frames_corrected;
  uint64_t minimum_dac_queue_size; // frames at the output rate
  uint64_t minimum_buffer_size;    // frames at the input rate
  int have_dac_queue_size, have_buffer_size;
  uint64_t underruns, resyncs; // totals
  int dac_queue_was_empty, was_out_of_sync;
  uint64_t generation; // the input_bitrate_generation of the present interval
} audio_player_meter;
