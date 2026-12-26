/*
 * Audio bitrate calculator.
 * This file is part of Shairport Sync.
 * Copyright Leon Roy (c) 2026
 * All rights reserved.
 *
 * Permission is hereby granted, free of charge, to any person
 * obtaining a copy of this software and associated documentation
 * files (the "Software"), to deal in the Software without
 * restriction, including without limitation the rights to use,
 * copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES
 * OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
 * HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */

#include "audio_bitrate.h"
#include "audio_bitrate_structs.h"
#include "common.h"
#include "core.h"
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

int audio_bitrate_reset(audio_bitrate_meter *meter) {
  int had_data = meter->have_packet;
  *meter = (audio_bitrate_meter){0};
  return had_data;
}

int audio_bitrate_is_duplicate(const audio_bitrate_meter *meter, uint32_t sequence,
                               uint32_t timestamp) {
  unsigned slot = sequence % AUDIO_BITRATE_HISTORY_SIZE;
  return meter->packets[slot].valid && meter->packets[slot].sequence == sequence &&
         meter->packets[slot].timestamp == timestamp;
}

/* Payload excludes transport/encryption headers and the synthetic ADTS header.
 * Samples are input sample frames, independent of channels and resampling. */
int audio_bitrate_add(audio_bitrate_meter *meter, uint64_t bytes, uint32_t samples, uint32_t rate,
                      uint32_t sequence, uint32_t timestamp) {
  if (!bytes || !samples || (rate != 44100 && rate != 48000))
    return 0;
  int result = 0;
  /* A retransmission must not trigger overflow or restart a reporting window. */
  if (meter->rate == rate && audio_bitrate_is_duplicate(meter, sequence, timestamp))
    return 0;
  if (meter->rate != rate || UINT64_MAX - meter->bytes < bytes ||
      UINT64_MAX - meter->samples < samples || UINT64_MAX - meter->samples - samples < rate) {
    if (audio_bitrate_reset(meter))
      result |= AUDIO_BITRATE_RESET;
  }
  meter->rate = rate;
  meter->bytes += bytes;
  meter->samples += samples;
  unsigned slot = sequence % AUDIO_BITRATE_HISTORY_SIZE;
  meter->packets[slot].sequence = sequence;
  meter->packets[slot].timestamp = timestamp;
  meter->packets[slot].valid = 1;
  meter->have_packet = 1;
  if (!meter->next_report) {
    if (config.bitrate_stats_interval > 0.0) {
      meter->next_report = (uint64_t)(config.bitrate_stats_interval * rate);
    } else {
      meter->next_report = 5 * (uint64_t)rate;
    }
  }
  if (meter->samples < meter->next_report)
    return result;
  meter->next_report = meter->samples + (uint64_t)(config.bitrate_stats_interval * rate);
  return result | AUDIO_BITRATE_REPORT;
}

/* Queue submission may take its mutex, but never waits for queue capacity. */
static void publish_audio_bitrate(const audio_bitrate_meter *meter) {
  char text[96];
  int length = snprintf(text, sizeof(text), "%" PRIu64 "/%" PRIu64 "/%u", meter ? meter->bytes : 0,
                        meter ? meter->samples : 0, meter ? meter->rate : 0);
  if (config.bitrate_stats_interval != 0.0) {
    if (length > 0 && (size_t)length < sizeof(text))
      send_ssnc_metadata('abrt', text, length, 0);
  }
}

void reset_input_bitrate(rtsp_conn_info *conn) {
  /* Caller holds flush_mutex. This also invalidates packets being decoded. */
  conn->input_bitrate_generation++;
  conn->input_bitrate_ssrc = SSRC_NONE;
  if (audio_bitrate_reset(&conn->input_bitrate))
    publish_audio_bitrate(NULL);
}

static int input_bitrate_is_playing(const rtsp_conn_info *conn) {
#ifdef CONFIG_AIRPLAY_2
  if (conn->airplay_type == ap_2 && conn->airplay_stream_type == buffered_stream)
    return conn->ap2_play_enabled;
#endif
  return !conn->flush_requested;
}

uint64_t input_bitrate_packet_generation(rtsp_conn_info *conn, uint32_t ssrc, uint32_t sequence,
                                         uint32_t timestamp, int32_t timestamp_gap) {
  uint64_t generation = 0;
  pthread_mutex_lock_and_cleanup_push(&conn->flush_mutex);
  if (input_bitrate_is_playing(conn)) {
    if (conn->input_bitrate_ssrc != ssrc ||
        (timestamp_gap && !audio_bitrate_is_duplicate(&conn->input_bitrate, sequence, timestamp))) {
      reset_input_bitrate(conn);
      conn->input_bitrate_ssrc = ssrc;
    }
  }
  generation = conn->input_bitrate_generation;
  pthread_cleanup_pop(1);
  return generation;
}

void account_input_bitrate(rtsp_conn_info *conn, uint32_t ssrc, uint64_t bytes, uint32_t samples,
                           uint32_t sequence, uint32_t timestamp, uint64_t generation) {
  pthread_mutex_lock_and_cleanup_push(&conn->flush_mutex);
  if (generation == conn->input_bitrate_generation && input_bitrate_is_playing(conn)) {
    audio_bitrate_meter *meter = &conn->input_bitrate;
    uint32_t rate = get_ssrc_rate(ssrc);
    /* Native Classic ALAC uses an artificial 44.1-kHz SSRC even when ANNOUNCE
     * negotiates 48 kHz. Buffered/FFmpeg formats retain their SSRC-derived rate. */
    if (ssrc == ALAC_44100_S16_2 &&
#ifdef CONFIG_AIRPLAY_2
        conn->airplay_type == ap_1 &&
#endif
        (config.decoder_in_use == 1 << decoder_hammerton ||
         config.decoder_in_use == 1 << decoder_apple_alac))
      rate = conn->input_rate;
    int result = audio_bitrate_add(meter, bytes, samples, rate, sequence, timestamp);
    if (result & AUDIO_BITRATE_RESET) {
      conn->input_bitrate_generation++;
      publish_audio_bitrate(NULL);
    }
    if (result & AUDIO_BITRATE_REPORT)
      publish_audio_bitrate(meter);
  }
  pthread_cleanup_pop(1);
}

static void start_player_meter_interval(audio_player_meter *meter) {
  audio_player_meter new_meter = {0};
  new_meter.underruns = meter->underruns;
  new_meter.resyncs = meter->resyncs;
  new_meter.dac_queue_was_empty = meter->dac_queue_was_empty;
  new_meter.was_out_of_sync = meter->was_out_of_sync;
  new_meter.generation = meter->generation;
  *meter = new_meter;
}

void reset_player_meter(rtsp_conn_info *conn) {
  conn->player_meter = (audio_player_meter){0};
  conn->player_meter.dac_queue_was_empty = 1;
}

void account_buffer_size(rtsp_conn_info *conn, uint64_t frames) {
  audio_player_meter *meter = &conn->player_meter;
  uint64_t generation = 0;
  pthread_mutex_lock_and_cleanup_push(&conn->flush_mutex);
  generation = conn->input_bitrate_generation;
  pthread_cleanup_pop(1);
  if (meter->generation != generation) {
    /* Play was paused, flushed or restarted, so the buffers may have emptied as a matter of
     * course. Start again, and don't take an empty DAC queue to be an underrun until some audio
     * has been seen in it. */
    meter->generation = generation;
    start_player_meter_interval(meter);
    meter->dac_queue_was_empty = 1;
  }
  if (!meter->have_buffer_size || frames < meter->minimum_buffer_size)
    meter->minimum_buffer_size = frames;
  meter->have_buffer_size = 1;
}

void account_dac_queue_size(rtsp_conn_info *conn, uint64_t frames) {
  audio_player_meter *meter = &conn->player_meter;
  if (!meter->have_dac_queue_size || frames < meter->minimum_dac_queue_size)
    meter->minimum_dac_queue_size = frames;
  meter->have_dac_queue_size = 1;
  if (frames == 0 && !meter->dac_queue_was_empty)
    meter->underruns++;
  meter->dac_queue_was_empty = (frames == 0);
}

void account_sync_error(rtsp_conn_info *conn, int64_t sync_error_ns) {
  conn->player_meter.sync_error_sum += sync_error_ns;
  conn->player_meter.sync_error_count++;
}

void account_out_of_sync(rtsp_conn_info *conn, int out_of_sync) {
  /* Several packets in a row may be dropped to get back in sync. Count that as one resync. */
  if (out_of_sync && !conn->player_meter.was_out_of_sync)
    conn->player_meter.resyncs++;
  conn->player_meter.was_out_of_sync = out_of_sync;
}

void account_frames_played(rtsp_conn_info *conn, int frames_played, int correction) {
  if (frames_played > 0) {
    conn->player_meter.frames_played += frames_played;
    conn->player_meter.frames_corrected += abs(correction);
  }
}

static void report_player_meter(rtsp_conn_info *conn) {
  audio_player_meter *meter = &conn->player_meter;
  if (meter->frames_played && meter->have_buffer_size) {
    /* Without delay information from the output device, these can't be known. */
    char sync_error[32] = "n/a";
    char dac_queue_size[32] = "n/a";
    if (meter->sync_error_count)
      snprintf(sync_error, sizeof(sync_error), "%.2f",
               0.000001 * meter->sync_error_sum / meter->sync_error_count);
    if (meter->have_dac_queue_size)
      snprintf(dac_queue_size, sizeof(dac_queue_size), "%.1f",
               1000.0 * meter->minimum_dac_queue_size /
                   RATE_FROM_ENCODED_FORMAT(config.current_output_configuration));

    char stats[160];
    int length = snprintf(stats, sizeof(stats), "%s/%.1f/%s/%.1f/%" PRIu64 "/%" PRIu64, sync_error,
                          (1000000.0 * meter->frames_corrected) / meter->frames_played,
                          dac_queue_size, (1000.0 * meter->minimum_buffer_size) / conn->input_rate,
                          meter->underruns, meter->resyncs);
    if (length > 0 && (size_t)length < sizeof(stats))
      send_ssnc_metadata('apst', stats, length, 0);
  }
  start_player_meter_interval(meter);
}

void report_player_counters(rtsp_conn_info *conn) {
  if (config.bitrate_stats_interval != 0.0) {
    uint64_t stats_now = get_absolute_time_in_ns();
    if (!conn->last_receiver_stats || stats_now - conn->last_receiver_stats >= (config.bitrate_stats_interval * 1E9)) {
      uint64_t missing = 0, too_late = 0, retries = 0;
      pthread_mutex_lock_and_cleanup_push(&conn->ab_mutex);
      missing = conn->missing_packets;
      too_late = conn->too_late_packets;
      retries = conn->resend_requests;
      pthread_cleanup_pop(1);
  
      char stats[80];
      int length = snprintf(stats, sizeof(stats), "%" PRIu64 "/%" PRIu64 "/%" PRIu64, missing,
                            too_late, retries);
      
        if (length > 0 && (size_t)length < sizeof(stats))
          send_ssnc_metadata('arst', stats, length, 0);

      report_player_meter(conn);

      conn->last_receiver_stats = stats_now;
    }
  }
}
