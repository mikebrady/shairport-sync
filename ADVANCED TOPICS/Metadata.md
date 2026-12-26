# Metadata

Shairport Sync can deliver metadata supplied by the source, such as Album Name, Artist Name, Cover Art, etc.
through a pipe or UDP socket to a recipient application program — see https://github.com/mikebrady/shairport-sync-metadata-reader for a sample recipient.
Sources that supply metadata include iTunes and the Music app in macOS and iOS.


## Metadata over UDP

As an alternative to sending metadata to a pipe, the `socket_address` and `socket_port` tags may be set in the metadata group to cause Shairport Sync
to broadcast UDP packets containing the track metadata.

The advantage of UDP is that packets can be sent to a single listener or, if a multicast address is used, to multiple listeners.
It also allows metadata to be routed to a different host. However UDP has a maximum packet size of about 65000 bytes; while large enough for most data, Cover Art will often exceed this value. Any metadata exceeding this limit will not be sent over the socket interface. The maximum packet size may be set with the `socket_msglength` tag to any value between 500 and 65000 to control this - lower values may be used to ensure that each UDP packet is sent in a single network frame. The default is 500. Other than this restriction, metadata sent over the socket interface is identical to metadata sent over the pipe interface.

The UDP metadata format is very simple - the first four bytes are the metadata *type*, and the next four bytes are the metadata *code*
(both are sent in network byte order - see https://github.com/mikebrady/shairport-sync-metadata-reader for a definition of those terms).
The remaining bytes of the packet, if any, make up the raw value of the metadata.

## Receiver measurements

With metadata enabled and `bitrate_stats_interval` in the `metadata` section of the
configuration file set to a non-zero number of seconds, Shairport Sync sends these `ssnc`
events. Each value is a list of decimal numbers separated by `/`.

### `abrt`: audio bitrate

The value is `payload_bytes/input_sample_frames/sample_rate`. It measures AAC or
ALAC compressed input in Classic AirPlay, AirPlay 2 realtime, and AirPlay 2 buffered
streams, wherever the codec is supported. Bytes exclude transport and encryption
overhead and the synthetic ADTS header used for AAC decoding.
Sample frames are counted before output resampling; each frame contains all channels.
The supported input sample rates are 44100 and 48000 Hz.

Calculate the average bitrate in bits per second as
`payload_bytes * 8 * sample_rate / input_sample_frames`.
For example, `64000/96000/48000` gives 256000 bits per second.

The counts accumulate since the last reset. The first report follows at least
two seconds of decoded input audio; later reports follow about one more second
of input audio. Buffered audio can arrive ahead of playback, so a report may
include audio that has not yet played. This is not a sliding average or a
guaranteed average for one track.

The meter resets on pause or stop, input format changes, Classic/realtime flush,
immediate buffered flush, activation of a deferred flush, buffered timestamp
discontinuities, deliberate resynchronisation, sample-rate changes,
and counter overflow. A reset sends `0/0/0` if the meter held data; consumers
should clear the previous measurement without dividing by zero. Repeated
duplicate sequence/timestamp pairs do not contribute to the counts. The bounded
packet history covers the player's 1024-block window, including nonconsecutive
duplicates. Recovered ALAC packets count once; ordinary UDP loss and reordering do
not reset the meter. Missing blocks and substituted silence do not contribute to
the measured duration. Uncompressed PCM is not measured.

### `arst`: audio receiver statistics

The value is `missing_audio_blocks/too_late_audio_blocks/retry_requests`.
These are the existing player counters, reported on the first available audio
frame and about once per elapsed second during playback, across codecs.
They are totals for the receiver session and are not reset for each report.
Unchanged totals are still emitted. Neither event introduces a reporting timer;
reports are produced while processing audio, with no periodic reports while idle.

The missing count records unavailable audio blocks that need silence substitution.
The late count records blocks arriving too late for playback. The retry count
records Shairport resend requests, not TCP retransmissions. These counters do
not measure all network loss, decoder failures, or audible interruptions.

### `apst`: audio player statistics

The value is `sync_error/corrections/dac_queue/input_buffer/underruns/resyncs`.
For example, `-0.41/22.7/195.7/1548.5/0/0`. It is sent just after `arst`, once some audio
has been played. The first four items show whether play is healthy. They cover the time
since the previous report:

| Item | Meaning | In normal operation |
| :--- | :--- | :--- |
| `sync_error` | Average sync error in milliseconds. Positive means late. | Within the drift tolerance, 2 ms by default. |
| `corrections` | Frames added or removed to stay in sync, in frames per million. | Low and steady. |
| `dac_queue` | Least audio in the output device's queue, in milliseconds. | Near the desired backend buffer length, 200 ms by default for ALSA. |
| `input_buffer` | Least audio waiting in the player's input buffer, in milliseconds. | Steady and well above zero. |

The last two items are totals for the play session and stay at zero if all is well:

* `underruns` counts the times the output device's queue was found to be empty during play.
* `resyncs` counts the times the sync error went beyond the resync threshold, so that audio
had to be dropped or play had to be restarted.

Some backends, e.g. `pipe` and `stdout`, can't tell how much audio is in the output device's
queue. With those, `sync_error` and `dac_queue` are `n/a`, and `underruns` and `resyncs` stay at
zero. With other backends, `underruns` relies on the backend reporting an empty queue.

For AirPlay 2 buffered streams, `input_buffer` is the decoded audio only. Audio that has been
received but not yet decoded is not included.

These events use the existing metadata queue without waiting for space. A full
queue can drop a report, so consumers should allow missing or delayed updates.
These queues are shared with other metadata and are bounded to 500 messages per
output. With no pipe reader, the metadata worker discards undeliverable messages.
An attached reader that stops reading can block the pipe worker and fill its queue;
new messages are then dropped, rather than growing the queue or waiting for space.
Queue submission still takes a mutex; it is not lock-free.
