/*
 * Shairport, an Apple Airplay receiver
 * Copyright (c) James Laird 2013
 * All rights reserved.
 * Modifications and additions (c) Mike Brady 2014--2026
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

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <libconfig.h>
#include <libgen.h>
#include <memory.h>
#include <net/if.h>
#include <popt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>


#ifdef CONFIG_FFMPEG
#include <libavutil/log.h>
#endif

#ifdef CONFIG_AIRPLAY_2
#include "ptp-utilities.h"
#include "utilities/generate_device_uuid.h"
#include "utilities/generate_random_uuid.h"
#include <gcrypt.h>
#include <libavcodec/avcodec.h>
#include <sodium.h>
#include <uuid/uuid.h>

#endif

#ifdef CONFIG_MBEDTLS
#include <mbedtls/version.h>
#if MBEDTLS_VERSION_MAJOR >= 4
#include <psa/crypto.h>
#else
#include <mbedtls/md5.h>
#endif
#endif

#ifdef CONFIG_POLARSSL
#include <polarssl/md5.h>
#endif

#ifdef CONFIG_OPENSSL
#include <openssl/evp.h>
#include <openssl/md5.h>
#endif

#if defined(CONFIG_DBUS_INTERFACE)
#include <glib.h>
#endif

#include "activity_monitor.h"
#include "audio.h"
#include "common.h"
#include "rtp.h"
#include "rtsp.h"
#include "mdns/mdns.h"
#include "utilities/exit.h"
#include "utilities/string_utilities.h"

#if defined(CONFIG_DACP_CLIENT)
#include "dacp.h"
#endif

#if defined(CONFIG_METADATA)
#include "metadata/core.h"
#endif

#if defined(CONFIG_METADATA_HUB)
#include "metadata/hub.h"
#endif

#ifdef CONFIG_DBUS_INTERFACE
#include "dbus/dbus-service.h"
#endif

#ifdef CONFIG_MQTT
#include "mqtt.h"
#endif

#ifdef CONFIG_MPRIS_INTERFACE
#include "dbus/mpris-service.h"
#endif

#ifdef CONFIG_LIBDAEMON
#include <libdaemon/dexec.h>
#include <libdaemon/dfork.h>
#include <libdaemon/dlog.h>
#include <libdaemon/dpid.h>
#include <libdaemon/dsignal.h>
#else
#include <syslog.h>
#endif

#ifdef CONFIG_SOXR
#include <math.h>
#include <soxr.h>
#endif

#ifdef CONFIG_CONVOLUTION
#include "FFTConvolver/convolver.h"
#include <sndfile.h>
#endif

pid_t pid;
#ifdef CONFIG_LIBDAEMON
int this_is_the_daemon_process = 0;
#endif

#ifndef UUID_STR_LEN
#define UUID_STR_LEN 36
#endif

#define strnull(s) ((s) ? (s) : "(null)")

pthread_t rtsp_listener_thread;

#if defined(CONFIG_DBUS_INTERFACE) || defined(CONFIG_MPRIS_INTERFACE)
GMainLoop *glib_worker_loop = NULL;
#endif

int killOption = 0;
int daemonisewith = 0;
int daemonisewithout = 0;
int log_to_syslog_selected = 0;
#ifdef CONFIG_LIBDAEMON
int log_to_default = 1; // needed if libdaemon used
#endif
int display_config_selected = 0;
int log_to_syslog_select_is_first_command_line_argument = 0;

char configuration_file_path[4096 + 1];
char *config_file_real_path = NULL;

char first_backend_name[256];

void print_version(void) {
  char *version_string = get_version_string();
  if (version_string) {
    printf("%s\n", version_string);
    free(version_string);
  } else {
    debug(1, "Can't print version string!");
  }
}

#ifdef CONFIG_AIRPLAY_2
int has_fltp_capable_aac_decoder(void) {
  // return 1 if the AAC decoder advertises fltp decoding capability, which
  // is needed for decoding Buffered Audio streams
  debug(3, "checking availability of an  fltp-capable aac decoder");
  int has_capability = 0;
  const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_AAC);
  if (codec != NULL) {
    const enum AVSampleFormat *formats = NULL;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
    // New API (FFmpeg 7.1+) for getting formats
    debug(3, "getting sample formats the new way");
    int format_count = 0;
    if ((avcodec_get_supported_config(NULL, codec, AV_CODEC_CONFIG_SAMPLE_FORMAT, 0,
                                      (const void **)&formats, &format_count) < 0) ||
        (format_count == 0))
      formats = NULL; // not clear if the returned pointer is nulled on error or on zero items
#else
    debug(3, "getting sample formats the old way");
    // older API
    formats = codec->sample_fmts;
#endif
    if (formats != NULL) {
      while ((has_capability == 0) && (*formats != AV_SAMPLE_FMT_NONE)) {
        if (*formats == AV_SAMPLE_FMT_FLTP) {
          has_capability = 1;
        }
        formats++;
      }
    }
  } else {
    debug(3, "no AAC codec found.");
  }
  return has_capability;
}
#endif

#ifdef CONFIG_SOXR
// libsoxr keeps a process-wide FFT cache and, the first time it is used,
// registers an atexit() handler that frees it. If that happens after
// exit_function() has been registered, the cache is freed before
// exit_function() (and exit_rtsp_listener()) have stopped the threads that
// use libsoxr, so a thread still inside soxr_oneshot() reads freed memory and
// the program crashes on exit. Do the same conversions that soxr_time_check()
// and the player do here, before registering our own exit handlers, so that
// libsoxr's handler is registered first and therefore runs last. (Only the
// downsampling conversion goes through the FFT stage, but do both anyway.)
static void soxr_register_exit_handler_early(void) {
  const int buffer_length = 352;
  int32_t inbuffer[buffer_length * 2];
  int32_t outbuffer[(buffer_length + 1) * 2];
  memset(inbuffer, 0, sizeof(inbuffer));

  soxr_io_spec_t io_spec = soxr_io_spec(SOXR_INT32_I, SOXR_INT32_I);
  size_t odone;
  for (int stuff = -1; stuff <= 1; stuff += 2)
    soxr_oneshot(buffer_length, buffer_length + stuff, 2, inbuffer, buffer_length, NULL,
                 outbuffer, buffer_length + stuff, &odone, &io_spec, NULL, NULL);
}

pthread_t *soxr_time_check_thread = NULL;
void *soxr_time_check(__attribute__((unused)) void *arg) {
  // this just checks how long it takes to process adding and subtracing a frame
  // from a buffer at 44100
  // #include <syscall.h>
  // debug(1, "soxr_time_check PID %ld", syscall(SYS_gettid));

  const int buffer_length = 352;
  int32_t inbuffer[buffer_length * 2];
  int32_t outbuffer[(buffer_length + 1) * 2];

  // int32_t *outbuffer = (int32_t*)malloc((buffer_length+1)*2*sizeof(int32_t));
  // int32_t *inbuffer = (int32_t*)malloc((buffer_length)*2*sizeof(int32_t));

  // generate a sample signal
  const double frequency = 440; //

  int i;

  int number_of_iterations = 0;
  uint64_t soxr_start_time = get_absolute_time_in_ns();
  uint64_t loop_until_time =
      (uint64_t)1500000000 + soxr_start_time; // loop for a second and a half, max -- no need to be
                                              // able to cancel it, do _don't even try_!
  while (get_absolute_time_in_ns() < loop_until_time) {
    pthread_testcancel();
    number_of_iterations++;
    for (i = 0; i < buffer_length; i++) {
      double w = sin(i * (frequency + number_of_iterations * 2) * 2 * M_PI / 44100);
      int32_t wint = (int32_t)(w * INT32_MAX);
      inbuffer[i * 2] = wint;
      inbuffer[i * 2 + 1] = wint;
    }

    int oldState;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &oldState); // make this un-cancellable

    soxr_io_spec_t io_spec;
    io_spec.itype = SOXR_INT32_I;
    io_spec.otype = SOXR_INT32_I;
    io_spec.scale = 1.0; // this seems to crash if not = 1.0
    io_spec.e = NULL;
    io_spec.flags = 0;

    size_t odone;

    soxr_oneshot(buffer_length, buffer_length + 1, 2,  // Rates and # of chans.
                 inbuffer, buffer_length, NULL,        // Input.
                 outbuffer, buffer_length + 1, &odone, // Output.
                 &io_spec,                             // Input, output and transfer spec.
                 NULL, NULL);                          // Default configuration.

    io_spec.itype = SOXR_INT32_I;
    io_spec.otype = SOXR_INT32_I;
    io_spec.scale = 1.0; // this seems to crash if not = 1.0
    io_spec.e = NULL;
    io_spec.flags = 0;

    soxr_oneshot(buffer_length, buffer_length - 1, 2,  // Rates and # of chans.
                 inbuffer, buffer_length, NULL,        // Input.
                 outbuffer, buffer_length - 1, &odone, // Output.
                 &io_spec,                             // Input, output and transfer spec.
                 NULL, NULL);                          // Default configuration.

    pthread_setcancelstate(oldState, NULL);
  }

  int64_t soxr_execution_time =
      get_absolute_time_in_ns() - soxr_start_time;   // this must be zero or positive
  int soxr_execution_time_int = soxr_execution_time; // must be in or around 1500000000

  // free(outbuffer);
  // free(inbuffer);

  if (number_of_iterations != 0) {
    config.soxr_delay_index = soxr_execution_time_int / number_of_iterations;
  } else {
    debug(1, "No soxr-timing iterations performed, so \"vernier\" iteration will be used.");
    config.soxr_delay_index = 0; // used as a flag
  }
  debug(2, "soxr_delay maximum permissible: %d milliseconds, actual: %f milliseconds.",
        config.soxr_delay_threshold / 1000000, 1E-6 * config.soxr_delay_index);
  if ((config.packet_stuffing == ST_soxr) &&
      (config.soxr_delay_index > config.soxr_delay_threshold))
    inform("Note: this device may be too slow for \"soxr\" interpolation. Consider choosing the "
           "\"auto\", \"vernier\" or \"basic\" interpolation setting.");
  if (config.packet_stuffing == ST_auto)
    debug(
        1, "\"%s\" interpolation has been chosen.",
        ((config.soxr_delay_index != 0) && (config.soxr_delay_index <= config.soxr_delay_threshold))
            ? "soxr"
            : "vernier");
  pthread_exit(NULL);
}
#endif

void usage(char *progname) {

#ifdef CONFIG_AIRPLAY_2
  if (has_fltp_capable_aac_decoder() == 0) {
    printf("\nIMPORTANT NOTE: Shairport Sync can not run on this system.\n");
    printf("A Floating Planar (\"fltp\") AAC decoder is required, ");
    printf("but the system's ffmpeg library does not seem to include one.\n");
    printf("See: "
           "https://github.com/mikebrady/shairport-sync/blob/development/"
           "TROUBLESHOOTING.md#aac-decoder-issues-airplay-2-only\n\n");

  } else {
#endif
    // clang-format off
    printf("Please use the configuration file for settings where possible.\n");
    printf("Many more settings are available in the configuration file.\n");
    printf("\n");
    printf("Usage: %s [options...]\n", progname);
    printf("  or:  %s [options...] -- [audio output-specific options]\n", progname);
    printf("\n");
    printf("Options:\n");
    printf("    -h, --help              Show this help.\n");
    printf("    -V, --version           Show version information -- the version string.\n");
    printf("    --service-type          Select the type of AirPlay service: \"auto\", \"airplay2\" or \"classic\". (You can use \"airplay1\" in place of \"classic\".)\n");
    printf("    -X, --displayConfig     Output OS information, version string, command line, configuration file and active settings to the log.\n");
    printf("    --statistics            Print some interesting statistics. More will be printed if -v / -vv / -vvv are also chosen.\n");
    printf("    -v, --verbose           Print debug information; -v some; -vv more; -vvv lots -- generally too much.\n");
    printf("    -c, --configfile=FILE   Read configuration settings from FILE. Default is %s.\n", configuration_file_path);
    printf("    -a, --name=NAME         Set service name. Default is the hostname with first letter capitalised.\n");
    printf("    --password=PASSWORD     Require PASSWORD to connect. Default is no password.\n");
    printf("    -p, --port=PORT         Set RTSP listening port. Default 5000; 7000 for AirPlay 2.\n");
    printf("    -L, --latency=FRAMES    [Deprecated] Set the latency for audio sent from an unknown device.\n");
    printf("                            The default is to set it automatically.\n");
    printf("    -S, --stuffing=MODE     Set how to adjust current latency to match desired latency, where:\n");
    printf("                            \"vernier\" recodes a packet of frames to a new packet containing more or fewer frames. Recommended for low powered devices;\n");
    printf("                            \"basic\" inserts or deletes audio frames from packet frames with low processor overhead; and\n");
    printf("                            \"soxr\" uses libsoxr to minimally resample packet frames -- moderate floating point processor overhead.\n");
    printf("                            The default \"auto\" setting chooses vernier or soxr depending on processor capability.\n");
    printf("                            The \"soxr\" option is only available if built with soxr support.\n");
    printf("    -B, --on-start=PROGRAM  Run PROGRAM when playback is about to begin.\n");
    printf("    -E, --on-stop=PROGRAM   Run PROGRAM when playback has ended.\n");
    printf("                            For -B and -E options, specify the full path to the program and arguments, e.g. \"/usr/bin/logger\".\n");
    printf("                            Executable scripts work, but the file must be marked executable have the appropriate shebang (#!/bin/sh) on the first line.\n");
    printf("    -w, --wait-cmd          Wait until the -B or -E programs finish before continuing.\n");
    printf("    -o, --output=BACKEND    Select audio backend. They are listed at the end of this text. The first one is the default.\n");
    printf("    -m, --mdns=BACKEND      Use the mDNS backend named BACKEND to advertise the AirPlay service through Bonjour/ZeroConf.\n");
    printf("                            They are listed at the end of this text.\n");
    printf("                            If no mdns backend is specified, they are tried in order until one works.\n");
    printf("    -r, --resync=THRESHOLD  [Deprecated] resync if error exceeds this number of frames. Set to 0 to stop resyncing.\n");
    printf("    -t, --timeout=SECONDS   Go back to idle mode from play mode after a break in communications of this many seconds (default 60). Set to 0 never to exit play mode.\n");
    printf("    --tolerance=TOLERANCE   [Deprecated] Allow a synchronization error of TOLERANCE frames (default 88) before trying to correct it.\n");
    printf("    --logOutputLevel        Log the output level setting -- a debugging option, useful for determining the optimum maximum volume.\n");
#ifdef CONFIG_AIRPLAY_2
    printf("    --nqptp-shared-memory-interface-name=NAME\n");
    printf("                            Use the nqptp shared memory interface called NAME. Default is \"%s\".\n", NQPTP_INTERFACE_NAME);
    printf("                            An advanced setting, needed only when running more than one AirPlay 2 instance on this machine:\n");
    printf("                            give each instance its own name so that they do not share a clock.\n");
#endif

#ifdef CONFIG_LIBDAEMON
    printf("    -d, --daemon            Daemonise.\n");
    printf("    -j, --justDaemoniseNoPIDFile            Daemonise without a PID file.\n");
    printf("    -k, --kill              Kill the existing shairport daemon.\n");
#endif
#ifdef CONFIG_METADATA
    printf("    -M, --metadata-enable   Ask for metadata from the source and process it. Much more flexibility with configuration file settings.\n");
    printf("    --metadata-pipename=PIPE send metadata to PIPE, e.g. --metadata-pipename=/tmp/%s-metadata.\n", config.appName);
    printf("                            The default is /tmp/%s-metadata.\n", config.appName);
    printf("    -g, --get-coverart      Include cover art in the metadata to be gathered and sent.\n");
#endif
#if defined(CONFIG_DBUS_INTERFACE) || defined(CONFIG_MPRIS_INTERFACE)
    printf("    --dbus-default-message-bus=BUS Use the BUS specified for the native D-Bus and MPRIS interfaces.\n");
    printf("                            BUS must be \"system\" (default) or \"session\".\n");
    printf("    --dbus-nametag=TAG      Append TAG to the native D-Bus and MPRIS bus names, e.g. org.gnome.ShairportSync.TAG.\n");
#endif
    printf("    --log-to-syslog         Send debug and statistics information through syslog\n");
    printf("                            If used, this should be the first command line argument.\n");
    printf("    -u, --use-stderr        [Deprecated] This setting is not needed -- stderr is now used by default and syslog is selected using --log-to-syslog.\n");
    printf("\n");
    mdns_ls_backends();
    printf("\n");
    audio_ls_outputs();
    // clang-format on

#ifdef CONFIG_AIRPLAY_2
  }
#endif
}

#ifdef CONFIG_AIRPLAY_2
// The nqptp shared memory interface name is passed to shm_open(3) and is stored
// by nqptp in a 64-byte field, so it must be a "/" followed by between one and
// 62 characters, with no further "/". "source" names where the value came from,
// for the error message.
void check_nqptp_shared_memory_interface_name(const char *name, const char *source) {
  if ((name[0] != '/') || (strlen(name) < 2) || (strlen(name) > 63) ||
      (strchr(name + 1, '/') != NULL))
    die("Invalid %s \"%s\" -- it must begin with a \"/\", contain no other \"/\", and be between "
        "2 and 63 characters long.",
        source, name);
}
#endif

int parse_options(int argc, char **argv) {
  // there are potential memory leaks here -- it's called a second time, previously allocated
  // strings will dangle.
  char *cli_service_type_string = NULL;
  char *raw_service_name = NULL; /* Used to pick up the service name before possibly expanding it */
  char *stuffing = NULL;         /* used for picking up the stuffing option */
#ifdef CONFIG_AIRPLAY_2
  char *cli_nqptp_shared_memory_interface_name =
      NULL; /* used for picking up the nqptp shared memory interface name */
#endif
#if defined(CONFIG_DBUS_INTERFACE) || defined(CONFIG_MPRIS_INTERFACE)
  char *dbus_default_message_bus =
      NULL; /* used for picking the "system" or "session" bus as the default */
  char *cli_dbus_nametag = NULL; /* used for picking up the D-Bus bus name tag */
#endif
  signed char c; /* used for argument parsing */
  // int i = 0;                     /* used for tracking options */
  int resync_threshold_in_frames = 0;
  int tolerance_in_frames = 0;
  poptContext optCon; /* context for parsing command-line options */
  struct poptOption optionsTable[] = {
      {"verbose", 'v', POPT_ARG_NONE, NULL, 'v', NULL, NULL},
      {"kill", 'k', POPT_ARG_NONE, &killOption, 0, NULL, NULL},
      {"daemon", 'd', POPT_ARG_NONE, &daemonisewith, 0, NULL, NULL},
      {"justDaemoniseNoPIDFile", 'j', POPT_ARG_NONE, &daemonisewithout, 0, NULL, NULL},
      {"configfile", 'c', POPT_ARG_STRING, &config.configfile, 0, NULL, NULL},
      {"statistics", 0, POPT_ARG_NONE, &config.statistics_requested, 0, NULL, NULL},
      {"logOutputLevel", 0, POPT_ARG_NONE, &config.logOutputLevel, 0, NULL, NULL},
      {"version", 'V', POPT_ARG_NONE, NULL, 0, NULL, NULL},
      {"displayConfig", 'X', POPT_ARG_NONE, &display_config_selected, 0, NULL, NULL},
      {"port", 'p', POPT_ARG_INT, &config.port, 0, NULL, NULL},
      {"address", 0, POPT_ARG_STRING, &config.address, 0, NULL, NULL},
      {"name", 'a', POPT_ARG_STRING, &raw_service_name, 0, NULL, NULL},
      {"output", 'o', POPT_ARG_STRING, &config.output_name, 0, NULL, NULL},
      {"on-start", 'B', POPT_ARG_STRING, &config.cmd_start, 0, NULL, NULL},
      {"on-stop", 'E', POPT_ARG_STRING, &config.cmd_stop, 0, NULL, NULL},
      {"wait-cmd", 'w', POPT_ARG_NONE, &config.cmd_blocking, 0, NULL, NULL},
      {"mdns", 'm', POPT_ARG_STRING, &config.mdns_name, 0, NULL, NULL},
      {"latency", 'L', POPT_ARG_INT, &config.userSuppliedLatency, 0, NULL, NULL},
      {"stuffing", 'S', POPT_ARG_STRING, &stuffing, 'S', NULL, NULL},
      {"resync", 'r', POPT_ARG_INT, &resync_threshold_in_frames, 'r', NULL, NULL},
      {"timeout", 't', POPT_ARG_INT, &config.timeout, 't', NULL, NULL},
      {"password", 0, POPT_ARG_STRING, &config.password, 0, NULL, NULL},
      {"service-type", 0, POPT_ARG_STRING, &cli_service_type_string, 0, NULL, NULL},
#ifdef CONFIG_AIRPLAY_2
      {"nqptp-shared-memory-interface-name", 0, POPT_ARG_STRING,
       &cli_nqptp_shared_memory_interface_name, 0, NULL, NULL},
#endif
#if defined(CONFIG_DBUS_INTERFACE) || defined(CONFIG_MPRIS_INTERFACE)
      {"dbus-default-message-bus", 0, POPT_ARG_STRING, &dbus_default_message_bus, 0, NULL, NULL},
      {"dbus-nametag", 0, POPT_ARG_STRING, &cli_dbus_nametag, 0, NULL, NULL},
#endif
      {"tolerance", 'z', POPT_ARG_INT, &tolerance_in_frames, 'z', NULL, NULL},
      {"use-stderr", 'u', POPT_ARG_NONE, NULL, 'u', NULL, NULL},
      {"log-to-syslog", 0, POPT_ARG_NONE, &log_to_syslog_selected, 0, NULL, NULL},
#ifdef CONFIG_METADATA
      {"metadata-enable", 'M', POPT_ARG_NONE, &config.metadata_enabled, 'M', NULL, NULL},
      {"metadata-pipename", 0, POPT_ARG_STRING, &config.metadata_pipename, 0, NULL, NULL},
      {"get-coverart", 'g', POPT_ARG_NONE, &config.get_coverart, 'g', NULL, NULL},
#endif
      POPT_AUTOHELP{NULL, 0, 0, NULL, 0, NULL, NULL}};

  // we have to parse the command line arguments to look for a config file
  int optind;
  optind = argc;
  int j;
  for (j = 0; j < argc; j++)
    if (strcmp(argv[j], "--") == 0)
      optind = j;

  optCon = poptGetContext(NULL, optind, (const char **)argv, optionsTable, 0);
  if (optCon == NULL)
    die("Can not get a secondary popt context.");
  poptSetOtherOptionHelp(optCon, "[OPTIONS]* ");

  /* Now do options processing just to get a debug log destination and level */
  while ((c = poptGetNextOpt(optCon)) >= 0) {
    switch (c) {
    case 'v':
      increase_debug_level();
      break;
    case 'u':
      inform("Warning: the option -u is no longer needed and is deprecated. Debug and statistics "
             "output to STDERR is now the default.");
      break;
    case 'D':
      inform("Warning: the option -D or --disconnectFromOutput is deprecated.");
      break;
    case 'R':
      inform("Warning: the option -R or --reconnectToOutput is deprecated.");
      break;
    case 'A':
      inform("Warning: the option -A or --AirPlayLatency is deprecated and ignored. This setting "
             "is now "
             "automatically received from the AirPlay device.");
      break;
    case 'i':
      inform("Warning: the option -i or --iTunesLatency is deprecated and ignored. This setting is "
             "now "
             "automatically received from iTunes");
      break;
    case 'f':
      inform(
          "Warning: the option --forkedDaapdLatency is deprecated and ignored. This setting is now "
          "automatically received from forkedDaapd");
      break;
    case 'r':
      config.resync_threshold = (resync_threshold_in_frames * 1.0) / 44100;
      inform("Warning: the option -r or --resync is deprecated and ignored!\nPlease use the "
             "\"resync_threshold_in_seconds\" setting in the config file instead.");
      break;
    case 'z':
      config.tolerance = (tolerance_in_frames * 1.0) / 44100;
      inform("Warning: the option --tolerance is deprecated and ignored\nPlease use the "
             "\"drift_tolerance_in_seconds\" setting in the config file instead.");
      break;
    }
  }
  if (c < -1) {
    debug(1, "Oops");
    die("%s: %s", poptBadOption(optCon, POPT_BADOPTION_NOALIAS), poptStrerror(c));
  }

  poptFreeContext(optCon);

  if (config.timeout != 0) {
    if (config.timeout < 60) {
      inform("Note: the timeout value if invalid -- it must be 0 (i.e. no timeout) or at least 60. "
             "Set to the default value of 60 seconds instead.");
      config.timeout = 60;
    }
  }

  if (log_to_syslog_selected) {
    inform("the diagnostic \"log-to-syslog\" command_line_option is obsolete and is ignored. All "
           "logging is to STDERR, which is directed to the system log when Shairport Sync is "
           "running as a service.");
    /*
    #ifdef CONFIG_LIBDAEMON
        log_to_default = 0; // a specific log output modality has been selected.
    #endif
        log_to_syslog();
    */
  }

#ifdef CONFIG_LIBDAEMON
  if ((daemonisewith) && (daemonisewithout))
    die("Select either daemonize_with_pid_file or daemonize_without_pid_file -- you have selected "
        "both!");
  if ((daemonisewith) || (daemonisewithout)) {
    config.daemonise = 1;
    if (daemonisewith)
      config.daemonise_store_pid = 1;
  };
#endif

  config.audio_backend_silent_lead_in_time_auto =
      1; // start outputting silence as soon as packets start arriving
  config.default_airplay_volume = -24.0;
  config.fixedLatencyOffset = 11025; // this sounds like it works properly.
  config.diagnostic_drop_packet_fraction = 0.0;
  config.active_state_timeout = 10.0;
  config.soxr_delay_threshold = 30 * 1000000; // the soxr measurement time (nanoseconds) of two
                                              // oneshots must not exceed this if soxr interpolation
                                              // is to be chosen automatically.
  config.volume_range_hw_priority =
      0; // if combining software and hardware volume control, give the software priority
         // i.e. when reducing volume, reduce the sw first before reducing the software.
         // this is because some hw mixers mute at the bottom of their range, and they don't always
  // advertise this fact
  config.resend_control_first_check_time =
      0.10; // wait this many seconds before requesting the resending of a missing packet
  config.resend_control_check_interval_time =
      0.25; // wait this many seconds before again requesting the resending of a missing packet
  config.resend_control_last_check_time =
      0.10; // give up if the packet is still missing this close to when it's needed
  config.missing_port_dacp_scan_interval_seconds =
      2.0; // check at this interval if no DACP port number is known

  config.minimum_free_buffer_headroom = 125; // leave approximately one second's worth of buffers
                                             // free after calculating the effective latency.
  // e.g. if we have 1024 buffers or 352 frames = 8.17 seconds and we have a nominal latency of 2.0
  // seconds then we can add an offset of 5.17 seconds and still leave a second's worth of buffers
  // for unexpected circumstances

  config.model = xstrdup("ShairportSync");
  // config.model = strdup("AirPort10,115");
  //  config.model = strdup("AudioAccessory5,1");

  // config.srcvers = strdup(PACKAGE_VERSION);
  // config.srcvers = strdup("760.13.1");
  // config.srcvers = strdup("940.23.1");
  // config.srcvers = strdup("366.0");
  // config.srcvers = strdup("950.7.1");
  config.srcvers = xstrdup("366.0");

  // config.osvers = strdup(VERSION);
  config.osvers = xstrdup("15.0");

#ifdef CONFIG_AIRPLAY_2
  config.volumeControlType = 3; // 0 in AP2 seems to mean don't show the volume controls on the
                                // player. 0 -- 4. 3 seems normal.
#endif

  config.vv = 1;

  // make up a firmware version
#ifdef CONFIG_USE_GIT_VERSION_STRING
  if (git_version_string[0] != '\0')
    config.firmware_version = xstrdup(git_version_string);
  else
#endif
    config.firmware_version = xstrdup(PACKAGE_VERSION);

#ifdef CONFIG_METADATA
  /* Get the metadata setting. */
  config.metadata_enabled = 1; // if metadata support is included, then enable it by default
  config.get_coverart = 1;     // if metadata support is included, then enable it by default
#endif

#ifdef CONFIG_CONVOLUTION
  config.convolution_max_length_in_seconds = 1.0;
  config.convolution_gain = -4.0;
  config.convolution_threads = 1; // This is to merely to minimise potential power supply noise some
                                  // CPUs make switching cores on and off. E.g. Pi 3.
#endif
  config.loudness_reference_volume_db = -16;

#ifdef CONFIG_METADATA_HUB
  config.cover_art_cache_dir = "/tmp/shairport-sync/.cache/coverart";
  config.scan_interval_when_active =
      1; // number of seconds between DACP server scans when playing something
  config.scan_interval_when_inactive =
      1; // number of seconds between DACP server scans when playing nothing
  config.scan_max_bad_response_count =
      5; // number of successive bad results to ignore before giving up
  // config.scan_max_inactive_count =
  //    (365 * 24 * 60 * 60) / config.scan_interval_when_inactive; // number of scans to do before
  //    stopping if
  // not made active again (not used)
#endif

  // config_setting_t *setting;
  const char *str = NULL;
  int value = 0;
  double dvalue = 0.0;

  // debug(1, "Looking for the configuration file \"%s\".", config.configfile);

  // use the MAC address placed in config.hw_addr to generate the default airplay_device_id
  uint64_t temporary_airplay_id = nctoh64(config.hw_addr);
  temporary_airplay_id =
      temporary_airplay_id >> 16; // we only use the first 6 bytes but have imported 8.

  config_init(&config_file_stuff);

  config_file_real_path = realpath(config.configfile, NULL);
  if (config_file_real_path == NULL) {
    debug(2, "can't resolve the configuration file \"%s\".", config.configfile);
  } else {
    debug(1, "looking for configuration file at full path \"%s\"", config_file_real_path);
    /* Read the file into memory and expand ${NAME} environment-variable
       references before parsing it, so that one shared configuration file can
       serve many instances and so that secrets can live in the environment.
       See expand_environment_variables() for the syntax. A file containing no
       "${" is unchanged by this, so it is parsed exactly as before. */
    char *config_text = read_file_to_string(config_file_real_path);
    if (config_text == NULL)
      die("Error reading configuration file \"%s\": \"%s\".", config_file_real_path,
          strerror(errno));
    char *comment_free_config_text = strip_comments(config_text);
    free(config_text);
    if (comment_free_config_text == NULL)
      die("Error removing comments from the configuration file \"%s\": \"%s\".", config_file_real_path,
          strerror(errno));   
    char *expanded_config_text = expand_environment_variables(comment_free_config_text, config_file_real_path);
    free(comment_free_config_text);
    /* Parse the expanded text. If there is an error, report it and exit. */
    if (config_read_string(&config_file_stuff, expanded_config_text)) {
      free(expanded_config_text);
      config_set_auto_convert(&config_file_stuff,
                              1); // allow autoconversion from int/float to int/float
      // make config.cfg point to it
      config.cfg = &config_file_stuff;

      /* See if a specific service type has been requested */
      if (config_lookup_non_empty_string(config.cfg, "general.service_type", &str)) {
        config.service_type = string_to_service_type(str, "general service_type");
      }
      /* Get the Service Name. */
      if (config_lookup_non_empty_string(config.cfg, "general.name", &str)) {
        raw_service_name = (char *)str;
      }
#ifdef CONFIG_LIBDAEMON
      /* Get the Daemonize setting. */
      config_set_lookup_bool(config.cfg, "sessioncontrol.daemonize_with_pid_file", &daemonisewith);

      /* Get the Just_Daemonize setting. */
      config_set_lookup_bool(config.cfg, "sessioncontrol.daemonize_without_pid_file",
                             &daemonisewithout);

      /* Get the directory path for the pid file created when the program is daemonised. */
      if (config_lookup_non_empty_string(config.cfg, "sessioncontrol.daemon_pid_dir", &str))
        config.piddir = (char *)str;
#endif

      /* Get the mdns_backend setting. */
      if (config_lookup_non_empty_string(config.cfg, "general.mdns_backend", &str))
        config.mdns_name = (char *)str;

      /* Get the output_backend setting. */
      if (config_lookup_non_empty_string(config.cfg, "general.output_backend", &str))
        config.output_name = (char *)str;

      /* Get the port setting. */
      if (config_lookup_int(config.cfg, "general.port", &value)) {
        if ((value < 0) || (value > 65535))
#ifdef CONFIG_AIRPLAY_2
          die("Invalid port number  \"%d\". It should be between 0 and 65535, default is 7000",
              value);
#else
          die("Invalid port number  \"%d\". It should be between 0 and 65535, default is 5000",
              value);
#endif
        else
          config.port = value;
      }

      /* Get the local address to bind the listening socket to. NULL = all
         addresses. The CLI --address (applied in the second popt pass below)
         overrides this, mirroring general.port / -p. */
      if (config_lookup_string(config.cfg, "general.address", &str))
        config.address = xstrdup(str);

      /* Get the udp port base setting. */
      if (config_lookup_int(config.cfg, "general.udp_port_base", &value)) {
        if ((value < 0) || (value > 65535))
          die("Invalid port number  \"%d\". It should be between 0 and 65535, default is 6001",
              value);
        else
          config.udp_port_base = value;
      }

      /* Get the udp port range setting. This is number of ports that will be tried for free ports ,
       * starting at the port base. Only three ports are needed. */
      if (config_lookup_int(config.cfg, "general.udp_port_range", &value)) {
        if ((value < 3) || (value > 65535))
          die("Invalid port range  \"%d\". It should be between 3 and 65535, default is 10", value);
        else
          config.udp_port_range = value;
      }

      /* Get the password setting. */
      if (config_lookup_non_empty_string(config.cfg, "general.password", &str))
        config.password = (char *)str;

      if (config_lookup_string(config.cfg, "general.interpolation", &str)) {
        if (strcasecmp(str, "basic") == 0)
          config.packet_stuffing = ST_basic;
        else if (strcasecmp(str, "vernier") == 0)
          config.packet_stuffing = ST_vernier;
        else if (strcasecmp(str, "auto") == 0)
          config.packet_stuffing = ST_auto;
        else if (strcasecmp(str, "soxr") == 0)
#ifdef CONFIG_SOXR
          config.packet_stuffing = ST_soxr;
#else
          warn("The soxr option not available because this version of shairport-sync was built "
               "without libsoxr "
               "support. Change the \"general/interpolation\" setting in the configuration file.");
#endif
        else
          die("Invalid interpolation option choice \"%s\". It should be \"auto\", \"basic\", "
              "\"vernier\" or "
              "\"soxr\"",
              str);
      }

#ifdef CONFIG_SOXR

      /* Get the soxr_delay_threshold setting. */
      /* Convert between the input, given in milliseconds, and the stored values in nanoseconds. */
      if (config_lookup_int(config.cfg, "general.soxr_delay_threshold", &value)) {
        if ((value >= 1) && (value <= 100))
          config.soxr_delay_threshold = value * 1000000;
        else
          warn("Invalid general soxr_delay_threshold setting option choice \"%d\". It should be "
               "between 1 and 100, "
               "inclusive. Default is %d (milliseconds).",
               value, config.soxr_delay_threshold / 1000000);
      }
#endif

      /* Get the statistics setting. */
      if (config_set_lookup_bool(config.cfg, "general.statistics",
                                 &(config.statistics_requested))) {
        warn("The \"general\" \"statistics\" setting is deprecated. Please use the \"diagnostics\" "
             "\"statistics\" setting instead.");
      }

      /* The old drift tolerance setting. */
      if (config_lookup_int(config.cfg, "general.drift", &value)) {
        inform("The drift setting  is deprecated and ignored. Please use "
               "drift_tolerance_in_seconds instead");
      }

      /* The old resync setting. */
      if (config_lookup_int(config.cfg, "general.resync_threshold", &value)) {
        inform("The resync_threshold setting is deprecated and ignored. Please use "
               "resync_threshold_in_seconds instead");
      }

      /* Get the drift tolerance setting. */
      if (config_lookup_float(config.cfg, "general.drift_tolerance_in_seconds", &dvalue))
        config.tolerance = dvalue;

      /* Get the resync setting. */
      if (config_lookup_float(config.cfg, "general.resync_threshold_in_seconds", &dvalue))
        config.resync_threshold = dvalue;

      /* Get the verbosity setting. */
      if (config_lookup_int(config.cfg, "general.log_verbosity", &value)) {
        warn("The \"general\" \"log_verbosity\" setting is deprecated. Please use the "
             "\"diagnostics\" \"log_verbosity\" setting instead.");
        if ((value >= 0) && (value <= 3))
          set_debug_level(value);
        else
          die("Invalid log verbosity setting option choice \"%d\". It should be between 0 and 3, "
              "inclusive.",
              value);
      }

      if (config_lookup_string(config.cfg, "diagnostics.get_plist_metadata", &str)) {
        if (strcasecmp(str, "no") == 0)
          config.get_plist_metadata = 0;
        else if (strcasecmp(str, "yes") == 0)
          config.get_plist_metadata = 1;
        else
          die("Invalid \"get_plist_metadata\" option choice \"%s\". It should be \"yes\" or "
              "\"no\". It is currently set to \"%s\".",
              str, config.get_plist_metadata == 0 ? "no" : "yes");
      }

      /* Get the verbosity setting. */
      if (config_lookup_int(config.cfg, "diagnostics.log_verbosity", &value)) {
        if ((value >= 0) && (value <= 3))
          set_debug_level(value);
        else
          die("Invalid diagnostics log_verbosity setting option choice \"%d\". It should be "
              "between 0 and 3, "
              "inclusive.",
              value);
      }

      /* Get the config.debugger_show_file_and_line in debug messages setting. */
      if (config_lookup_string(config.cfg, "diagnostics.log_show_file_and_line", &str)) {
        if (strcasecmp(str, "no") == 0)
          config.debugger_show_file_and_line = 0;
        else if (strcasecmp(str, "yes") == 0)
          config.debugger_show_file_and_line = 1;
        else
          die("Invalid diagnostics log_show_file_and_line option choice \"%s\". It should be "
              "\"yes\" or \"no\"",
              str);
      }

      /* Get the show elapsed time in debug messages setting. */
      if (config_lookup_string(config.cfg, "diagnostics.log_show_time_since_startup", &str)) {
        if (strcasecmp(str, "no") == 0)
          config.debugger_show_elapsed_time = 0;
        else if (strcasecmp(str, "yes") == 0)
          config.debugger_show_elapsed_time = 1;
        else
          die("Invalid diagnostics log_show_time_since_startup option choice \"%s\". It should be "
              "\"yes\" or \"no\"",
              str);
      }

      /* Get the show relative time in debug messages setting. */
      if (config_lookup_string(config.cfg, "diagnostics.log_show_time_since_last_message", &str)) {
        if (strcasecmp(str, "no") == 0)
          config.debugger_show_relative_time = 0;
        else if (strcasecmp(str, "yes") == 0)
          config.debugger_show_relative_time = 1;
        else
          die("Invalid diagnostics log_show_time_since_last_message option choice \"%s\". It "
              "should be \"yes\" or \"no\"",
              str);
      }

      /* Get the statistics setting. */
      if (config_lookup_string(config.cfg, "diagnostics.statistics", &str)) {
        if (strcasecmp(str, "no") == 0)
          config.statistics_requested = 0;
        else if (strcasecmp(str, "yes") == 0)
          config.statistics_requested = 1;
        else
          die("Invalid diagnostics statistics option choice \"%s\". It should be \"yes\" or "
              "\"no\"",
              str);
      }

      /* Get the disable_resend_requests setting. */
      if (config_lookup_string(config.cfg, "diagnostics.disable_resend_requests", &str)) {
        config.disable_resend_requests = 0; // this is for legacy -- only set by -t 0
        if (strcasecmp(str, "no") == 0)
          config.disable_resend_requests = 0;
        else if (strcasecmp(str, "yes") == 0)
          config.disable_resend_requests = 1;
        else
          die("Invalid diagnostic disable_resend_requests option choice \"%s\". It should be "
              "\"yes\" "
              "or \"no\"",
              str);
      }

      /* Get the drop packets setting. */
      if (config_lookup_float(config.cfg, "diagnostics.drop_this_fraction_of_audio_packets",
                              &dvalue)) {
        if ((dvalue >= 0.0) && (dvalue <= 3.0))
          config.diagnostic_drop_packet_fraction = dvalue;
        else
          die("Invalid diagnostics drop_this_fraction_of_audio_packets setting \"%f\". It should "
              "be "
              "between 0.0 and 1.0, "
              "inclusive.",
              dvalue);
      }

      /* Get the diagnostics output default. */
      if (config_lookup_string(config.cfg, "diagnostics.log_output_to", &str)) {
        /*
  #ifdef CONFIG_LIBDAEMON
          log_to_default = 0; // a specific log output modality has been selected.
  #endif
          if (strcasecmp(str, "syslog") == 0)
            log_to_syslog();
          else if (strcasecmp(str, "stdout") == 0) {
            log_to_stdout();
          } else if (strcasecmp(str, "stderr") == 0) {
            log_to_stderr();
          } else {
            config.log_file_path = (char *)str;
            config.log_fd = -1;
            log_to_file();
          }
        */
        warn("the diagnostic \"log_output_to\" setting is obsolete and is ignored. All logging is "
             "to STDERR, which is directed to the system log when Shairport Sync is running as a "
             "service.");
      }

      /* Get the ignore_volume_control setting. */
      if (config_lookup_string(config.cfg, "general.ignore_volume_control", &str)) {
        if (strcasecmp(str, "no") == 0)
          config.ignore_volume_control = 0;
        else if (strcasecmp(str, "yes") == 0)
          config.ignore_volume_control = 1;
        else
          die("Invalid ignore_volume_control option choice \"%s\". It should be \"yes\" or \"no\"",
              str);
      }

      /* Get the optional volume_max_db setting. */
      if (config_lookup_float(config.cfg, "general.volume_max_db", &dvalue)) {
        // debug(1, "Max volume setting of %f dB", dvalue);
        config.volume_max_db = dvalue;
        config.volume_max_db_set = 1;
      }

      /* Get the optional default_volume setting. */
      if (config_lookup_float(config.cfg, "general.default_airplay_volume", &dvalue)) {
        // debug(1, "Default airplay volume setting of %f on the -30.0 to 0 scale", dvalue);
        if ((dvalue >= -30.0) && (dvalue <= 0.0)) {
          config.default_airplay_volume = dvalue;
        } else {
          warn("The default airplay volume setting must be between -30.0 and 0.0.");
        }
      }
      
#ifdef CONFIG_AIRPLAY_2
      /* Get the 44.1k-only mode. */
      if (config_lookup_string(config.cfg, "general.airplay_2_44100_only_mode", &str)) {
        if (strcasecmp(str, "on") == 0)
          config.airplay_2_44100_only_mode = 1;
        else if (strcasecmp(str, "off") == 0)
          config.airplay_2_44100_only_mode = 0;
        else
          die("Invalid \"airplay_2_44100_only_mode\" option choice \"%s\". It should be \"on\" or \"off\"",
              str);
      }

      /* Get the 48k lossless mode. */
      if (config_lookup_string(config.cfg, "general.lossless_mode", &str)) {
        if (strcasecmp(str, "off") == 0)
          config.lossless_mode = 0;
        else if (strcasecmp(str, "on") == 0)
          config.lossless_mode = 1;
        else
          die("Invalid \"lossless\" option choice \"%s\". It should be \"on\" or \"off\"",
              str);
      }

      /* Get the optional volume_control_type setting. */
      if (config_lookup_int(config.cfg, "general.volume_control_type", &value)) {
        // debug(1, "Max volume setting of %f dB", dvalue);
        config.volumeControlType = value;
      }
#endif

      if (config_lookup_non_empty_string(config.cfg, "general.run_this_when_volume_is_set", &str)) {
        config.cmd_set_volume = (char *)str;
      }

      /* Get the playback_mode setting */
      if (config_lookup_string(config.cfg, "general.playback_mode", &str)) {
        if (strcasecmp(str, "stereo") == 0)
          config.playback_mode = ST_stereo;
        else if (strcasecmp(str, "mono") == 0)
          config.playback_mode = ST_mono;
        else if (strcasecmp(str, "reverse stereo") == 0)
          config.playback_mode = ST_reverse_stereo;
        else if (strcasecmp(str, "both left") == 0)
          config.playback_mode = ST_left_only;
        else if (strcasecmp(str, "both right") == 0)
          config.playback_mode = ST_right_only;
        else
          die("Invalid playback_mode choice \"%s\". It should be \"stereo\" (default), \"mono\", "
              "\"reverse stereo\", \"both left\", \"both right\"",
              str);
      }

      /* Get the volume control profile setting -- "standard" or "flat" */
      if (config_lookup_string(config.cfg, "general.volume_control_profile", &str)) {
        if (strcasecmp(str, "standard") == 0)
          config.volume_control_profile = VCP_standard;
        else if (strcasecmp(str, "flat") == 0)
          config.volume_control_profile = VCP_flat;
        else if (strcasecmp(str, "dasl_tapered") == 0)
          config.volume_control_profile = VCP_dasl_tapered;
        else
          die("Invalid volume_control_profile choice \"%s\". It should be \"standard\" (default), "
              "\"dasl_tapered\", or \"flat\"",
              str);
      }

      config_set_lookup_bool(config.cfg, "general.volume_control_combined_hardware_priority",
                             &config.volume_range_hw_priority);

      /* Get the interface to listen on, if specified Default is all interfaces */
      /* we keep the interface name and the index */

      if (config_lookup_string(config.cfg, "general.interface", &str)) {

        config.interface = strdup(str);
        config.interface_index = if_nametoindex(config.interface);

        if (config.interface_index == 0) {
          inform(
              "The mdns service interface \"%s\" was not found, so the setting has been ignored.",
              config.interface);
          free(config.interface);
          config.interface = NULL;
        }
      }

      /* Get the regtype -- the service type and protocol, separated by a dot. Default is
       * "_raop._tcp" */
      if (config_lookup_non_empty_string(config.cfg, "general.regtype", &str))
        config.regtype = xstrdup(str);

      /* Get the volume range, in dB, that should be used If not set, it means you just use the
       * range set by the mixer. */
      if (config_lookup_int(config.cfg, "general.volume_range_db", &value)) {
        if ((value < 30) || (value > 150))
          die("Invalid volume range  %d dB. It should be between 30 and 150 dB. Zero means use "
              "the mixer's native range. The setting reamins at %d.",
              value, config.volume_range_db);
        else
          config.volume_range_db = value;
      }

      /* Get the alac_decoder setting. */
      if (config_lookup_string(config.cfg, "general.alac_decoder", &str)) {
        if (strcasecmp(str, "hammerton") == 0) {
          if ((config.decoders_supported & 1 << decoder_hammerton) != 0)
            config.decoder_in_use = 1 << decoder_hammerton; // use David Hammerton's ALAC decoder
          else
            inform(
                "Support for the Hammerton ALAC decoder has not been compiled into this version of "
                "Shairport Sync. The default decoder will be used.");
        } else if (strcasecmp(str, "apple") == 0) {
          if ((config.decoders_supported & 1 << decoder_apple_alac) != 0)
            config.decoder_in_use = 1 << decoder_apple_alac; // use the Apple ALAC decoder
          else
            inform("Support for the Apple ALAC decoder has not been compiled into this version of "
                   "Shairport Sync. The default decoder will be used.");
        } else if (strcasecmp(str, "ffmpeg") == 0) {
          if ((config.decoders_supported & 1 << decoder_ffmpeg_alac) != 0)
            config.decoder_in_use = 1 << decoder_ffmpeg_alac; // use the FFMPEG ALAC decoder
          else
            inform("Support for the FFMPEG ALAC decoder has not been compiled into this version of "
                   "Shairport Sync. The default decoder will be used.");
        } else
          die("Invalid alac_decoder option choice \"%s\". It should be \"ffmpeg\", \"hammerton\" "
              "or \"apple\"",
              str);
      }

      /* Get the resend control settings. */
      if (config_lookup_float(config.cfg, "general.resend_control_first_check_time", &dvalue)) {
        if ((dvalue >= 0.0) && (dvalue <= 3.0))
          config.resend_control_first_check_time = dvalue;
        else
          warn("Invalid general resend_control_first_check_time setting \"%f\". It should "
               "be "
               "between 0.0 and 3.0, "
               "inclusive. The setting remains at %f seconds.",
               dvalue, config.resend_control_first_check_time);
      }

      if (config_lookup_float(config.cfg, "general.resend_control_check_interval_time", &dvalue)) {
        if ((dvalue >= 0.0) && (dvalue <= 3.0))
          config.resend_control_check_interval_time = dvalue;
        else
          warn("Invalid general resend_control_check_interval_time setting \"%f\". It should "
               "be "
               "between 0.0 and 3.0, "
               "inclusive. The setting remains at %f seconds.",
               dvalue, config.resend_control_check_interval_time);
      }

      if (config_lookup_float(config.cfg, "general.resend_control_last_check_time", &dvalue)) {
        if ((dvalue >= 0.0) && (dvalue <= 3.0))
          config.resend_control_last_check_time = dvalue;
        else
          warn("Invalid general resend_control_last_check_time setting \"%f\". It should "
               "be "
               "between 0.0 and 3.0, "
               "inclusive. The setting remains at %f seconds.",
               dvalue, config.resend_control_last_check_time);
      }

      if (config_lookup_float(config.cfg, "general.missing_port_dacp_scan_interval_seconds",
                              &dvalue)) {
        if ((dvalue >= 0.0) && (dvalue <= 300.0))
          config.missing_port_dacp_scan_interval_seconds = dvalue;
        else
          warn("Invalid general missing_port_dacp_scan_interval_seconds setting \"%f\". It should "
               "be "
               "between 0.0 and 300.0, "
               "inclusive. The setting remains at %f seconds.",
               dvalue, config.missing_port_dacp_scan_interval_seconds);
      }

      /* Get the default latency. Deprecated! */
      if (config_lookup_int(config.cfg, "latencies.default", &value))
        config.userSuppliedLatency = value;

#ifdef CONFIG_METADATA
      /* Get the metadata setting. */
      if (config_lookup_string(config.cfg, "metadata.enabled", &str)) {
        if (strcasecmp(str, "no") == 0)
          config.metadata_enabled = 0;
        else if (strcasecmp(str, "yes") == 0)
          config.metadata_enabled = 1;
        else
          die("Invalid metadata enabled option choice \"%s\". It should be \"yes\" or \"no\"", str);
      }

      if (config_lookup_string(config.cfg, "metadata.include_cover_art", &str)) {
        if (strcasecmp(str, "no") == 0)
          config.get_coverart = 0;
        else if (strcasecmp(str, "yes") == 0)
          config.get_coverart = 1;
        else
          die("Invalid metadata include_cover_art option choice \"%s\". It should be \"yes\" or "
              "\"no\"",
              str);
      }

      if (config_lookup_non_empty_string(config.cfg, "metadata.pipe_name", &str)) {
        config.metadata_pipename = (char *)str;
      }

      if (config_lookup_float(config.cfg, "metadata.progress_interval", &dvalue)) {
        config.metadata_progress_interval = dvalue;
      }
      
      if (config_lookup_float(config.cfg, "metadata.bitrate_stats_interval", &dvalue)) {
        config.bitrate_stats_interval = dvalue;
      }
            

      if (config_lookup_non_empty_string(config.cfg, "metadata.socket_address", &str)) {
        config.metadata_sockaddr = (char *)str;
      }
      if (config_lookup_int(config.cfg, "metadata.socket_port", &value)) {
        config.metadata_sockport = value;
      }
      config.metadata_sockmsglength = 500;
      if (config_lookup_int(config.cfg, "metadata.socket_msglength", &value)) {
        config.metadata_sockmsglength = value < 500 ? 500 : value > 65000 ? 65000 : value;
      }

#endif

#ifdef CONFIG_METADATA_HUB
      if (config_lookup_non_empty_string(config.cfg, "metadata.cover_art_cache_directory", &str)) {
        config.cover_art_cache_dir = (char *)str;
      }

      if (config_lookup_string(config.cfg, "diagnostics.retain_cover_art", &str)) {
        if (strcasecmp(str, "no") == 0)
          config.retain_coverart = 0;
        else if (strcasecmp(str, "yes") == 0)
          config.retain_coverart = 1;
        else
          die("Invalid metadata \"retain_cover_art\" option choice \"%s\". It should be \"yes\" or "
              "\"no\"",
              str);
      }
#endif

      if (config_lookup_non_empty_string(config.cfg, "sessioncontrol.run_this_before_play_begins",
                                         &str)) {
        config.cmd_start = (char *)str;
      }

      if (config_lookup_non_empty_string(config.cfg, "sessioncontrol.run_this_after_play_ends",
                                         &str)) {
        config.cmd_stop = (char *)str;
      }

      if (config_lookup_non_empty_string(
              config.cfg, "sessioncontrol.run_this_before_entering_active_state", &str)) {
        config.cmd_active_start = (char *)str;
      }

      if (config_lookup_non_empty_string(
              config.cfg, "sessioncontrol.run_this_after_exiting_active_state", &str)) {
        config.cmd_active_stop = (char *)str;
      }

      if (config_lookup_float(config.cfg, "sessioncontrol.active_state_timeout", &dvalue)) {
        if (dvalue < 0.0)
          warn("Invalid value \"%f\" for \"active_state_timeout\". It must be positive. "
               "The default of %f will be used instead.",
               dvalue, config.active_state_timeout);
        else
          config.active_state_timeout = dvalue;
      }

      if (config_lookup_non_empty_string(
              config.cfg, "sessioncontrol.run_this_if_an_unfixable_error_is_detected", &str)) {
        config.cmd_unfixable = (char *)str;
      }

      if (config_lookup_string(config.cfg, "sessioncontrol.wait_for_completion", &str)) {
        if (strcasecmp(str, "no") == 0)
          config.cmd_blocking = 0;
        else if (strcasecmp(str, "yes") == 0)
          config.cmd_blocking = 1;
        else
          warn("Invalid \"wait_for_completion\" option choice \"%s\". It should be "
               "\"yes\" or \"no\". It is set to \"no\".",
               str);
      }

      if (config_lookup_string(config.cfg, "sessioncontrol.before_play_begins_returns_output",
                               &str)) {
        if (strcasecmp(str, "no") == 0)
          config.cmd_start_returns_output = 0;
        else if (strcasecmp(str, "yes") == 0)
          config.cmd_start_returns_output = 1;
        else
          die("Invalid \"before_play_begins_returns_output\" option choice \"%s\". It "
              "should be "
              "\"yes\" or \"no\"",
              str);
      }

      if (config_lookup_string(config.cfg, "sessioncontrol.allow_session_interruption", &str)) {
        config.dont_check_timeout = 0; // this is for legacy -- only set by -t 0
        if (strcasecmp(str, "no") == 0)
          config.allow_session_interruption = 0;
        else if (strcasecmp(str, "yes") == 0)
          config.allow_session_interruption = 1;
        else
          die("Invalid \"allow_interruption\" option choice \"%s\". It should be "
              "\"yes\" "
              "or \"no\"",
              str);
      }

      if (config_lookup_int(config.cfg, "sessioncontrol.session_timeout", &value)) {
        if (value == 0) {
          config.dont_check_timeout = 1;
        } else if (value < 60) {
          warn("Invalid value \"%d\" for \"session_timeout\". It must be 0 (i.e. no timeout) or at "
               "least 60. "
               "The default of %d will be used instead.",
               value, config.timeout);
          config.dont_check_timeout = 0;
        } else {
          config.timeout = value;
          config.dont_check_timeout = 0;
        }
      }

#ifdef CONFIG_CONVOLUTION

      if (config_lookup_string(config.cfg, "dsp.convolution", &str)) {
        if (strcasecmp(str, "no") == 0)
          config.convolution_enabled = 0;
        else if (strcasecmp(str, "yes") == 0) {
          config.convolution_enabled = 1;
        }
        warn("the \"dsp\" \"convolution\" setting is deprecated and will be removed due to its "
             "potential ambiguity. Please use \"convolution_enabled\" instead.");
      }

      if (config_lookup_string(config.cfg, "dsp.convolution_enabled", &str)) {
        if (strcasecmp(str, "no") == 0)
          config.convolution_enabled = 0;
        else if (strcasecmp(str, "yes") == 0) {
          config.convolution_enabled = 1;
        } else
          die("Invalid dsp.convolution_enabled setting \"%s\". It should be \"yes\" or \"no\"",
              str);
      }

      if (config_lookup_int(config.cfg, "dsp.convolution_thread_pool_size", &value)) {
        if ((value >= 1) && (value <= 64)) {
          config.convolution_threads = value;
        } else {
          warn("Invalid value \"%u\" for \"convolution_thread_pool_size\". It must be between 1 "
               "and 64."
               "The default of %u will be used instead.",
               value, config.convolution_threads);
        }
      }

      if (config_lookup_float(config.cfg, "dsp.convolution_gain", &dvalue)) {
        config.convolution_gain = dvalue;
        if (dvalue > 18 || dvalue < -60)
          die("Invalid value \"%f\" for dsp.convolution_gain. It should be between -60 and +18 dB",
              dvalue);
      }

      if (config_lookup_int(config.cfg, "dsp.convolution_max_length", &value)) {
        config.convolution_max_length_in_seconds = (double)value / 44100;
        warn("the \"dsp\" \"convolution_max_length\" setting is deprecated, as it assumes a fixed "
             "sample rate of 44,100. It will be removed. "
             "Please use convolution_max_length_in_seconds instead.");
        if (value < 1 || value > 200000)
          die("dsp.convolution_max_length must be within 1 and 200000");
      }

      if (config_lookup_float(config.cfg, "dsp.convolution_max_length_in_seconds", &dvalue)) {

        if (dvalue > 20 || dvalue < 0) {
          warn("Invalid value \"%f\" for dsp.convolution_max_length_in_seconds -- ignored. It "
               "should be between 0 and 20. It is set to %f.1.",
               dvalue, config.convolution_max_length_in_seconds);
        } else {
          config.convolution_max_length_in_seconds = dvalue;
        }
      }

      if (config_lookup_non_empty_string(config.cfg, "dsp.convolution_ir_file", &str)) {
        warn(
            "the \"dsp\" \"convolution_ir_file\" setting is deprecated and will be removed. Please "
            "use \"convolution_ir_files\" instead, which allows multiple comma-separated files.");
        config.convolution_ir_files = parse_ir_filenames(str, &config.convolution_ir_file_count);
      }

      if (config_lookup_non_empty_string(config.cfg, "dsp.convolution_ir_files", &str)) {
        config.convolution_ir_files = parse_ir_filenames(str, &config.convolution_ir_file_count);
      }
#endif

      if (config_lookup_string(config.cfg, "dsp.loudness", &str)) {
        if (strcasecmp(str, "no") == 0)
          config.loudness_enabled = 0;
        else if (strcasecmp(str, "yes") == 0) {
          config.loudness_enabled = 1;
        }
        warn("the \"dsp\" \"loudness\" setting is deprecated and will be removed due to its "
             "potential ambiguity. Please use \"loudness_enabled\" instead.");
      }

      if (config_lookup_string(config.cfg, "dsp.loudness_enabled", &str)) {
        if (strcasecmp(str, "no") == 0)
          config.loudness_enabled = 0;
        else if (strcasecmp(str, "yes") == 0) {
          config.loudness_enabled = 1;
        } else
          die("Invalid dsp.loudness_enabled \"%s\". It should be \"yes\" or \"no\"", str);
      }

      if (config_lookup_float(config.cfg, "dsp.loudness_reference_volume_db", &dvalue)) {
        config.loudness_reference_volume_db = dvalue;
        if (dvalue > 0 || dvalue < -100)
          die("Invalid value \"%f\" for dsp.loudness_reference_volume_db. It should be between "
              "-100 and 0",
              dvalue);
      }

      if (config.loudness_enabled == 1 &&
          config_lookup_non_empty_string(config.cfg, "alsa.mixer_control_name", &str))
        die("The loudness filter is activated but cannot be used because the volume is being "
            "controlled by a hardware mixer. "
            "You must not use a hardware mixer when using the loudness filter.");

#if defined(CONFIG_DBUS_INTERFACE)
      /* Get the dbus service sbus setting. */
      if (config_lookup_string(config.cfg, "general.dbus_service_bus", &str)) {
        if (strcasecmp(str, "system") == 0)
          config.dbus_service_bus_type = DBT_system;
        else if (strcasecmp(str, "session") == 0)
          config.dbus_service_bus_type = DBT_session;
        else
          die("Invalid dbus_service_bus option choice \"%s\". It should be \"system\" (default) or "
              "\"session\"",
              str);
      }
#endif

#if defined(CONFIG_DBUS_INTERFACE) || defined(CONFIG_MPRIS_INTERFACE)
      /* Get the D-Bus bus name tag, if any. */
      if (config_lookup_string(config.cfg, "general.dbus_nametag", &str))
        config.dbus_nametag = (char *)str;
#endif

#if defined(CONFIG_MPRIS_INTERFACE)
      /* Get the mpris service sbus setting. */
      if (config_lookup_string(config.cfg, "general.mpris_service_bus", &str)) {
        if (strcasecmp(str, "system") == 0)
          config.mpris_service_bus_type = DBT_system;
        else if (strcasecmp(str, "session") == 0)
          config.mpris_service_bus_type = DBT_session;
        else
          die("Invalid mpris_service_bus option choice \"%s\". It should be \"system\" (default) "
              "or "
              "\"session\"",
              str);
      }
#endif

#ifdef CONFIG_MQTT
      config_set_lookup_bool(config.cfg, "mqtt.enabled", &config.mqtt_enabled);
      if (config.mqtt_enabled && !config.metadata_enabled) {
        die("You need to have metadata enabled in order to use mqtt");
      }
      if (config_lookup_non_empty_string(config.cfg, "mqtt.hostname", &str)) {
        config.mqtt_hostname = (char *)str;
        // TODO: Document that, if this is false, whole mqtt func is disabled
      }
      config.mqtt_port = 1883;
      if (config_lookup_int(config.cfg, "mqtt.port", &value)) {
        if ((value < 0) || (value > 65535))
          die("Invalid mqtt port number  \"%d\". It should be between 0 and 65535, default is 1883",
              value);
        else
          config.mqtt_port = value;
      }

      if (config_lookup_non_empty_string(config.cfg, "mqtt.username", &str)) {
        config.mqtt_username = (char *)str;
      }
      if (config_lookup_non_empty_string(config.cfg, "mqtt.password", &str)) {
        config.mqtt_password = (char *)str;
      }
      int capath = 0;
      if (config_lookup_non_empty_string(config.cfg, "mqtt.capath", &str)) {
        config.mqtt_capath = (char *)str;
        capath = 1;
      }
      if (config_lookup_non_empty_string(config.cfg, "mqtt.cafile", &str)) {
        if (capath)
          die("Supply either mqtt cafile or mqtt capath -- you have supplied both!");
        config.mqtt_cafile = (char *)str;
      }
      int certkeynum = 0;
      if (config_lookup_non_empty_string(config.cfg, "mqtt.certfile", &str)) {
        config.mqtt_certfile = (char *)str;
        certkeynum++;
      }
      if (config_lookup_non_empty_string(config.cfg, "mqtt.keyfile", &str)) {
        config.mqtt_keyfile = (char *)str;
        certkeynum++;
      }
      if (certkeynum != 0 && certkeynum != 2) {
        die("If you want to use TLS Client Authentication, you have to specify "
            "mqtt.certfile AND mqtt.keyfile.\nYou have supplied only one of them.\n"
            "If you do not want to use TLS Client Authentication, leave both empty.");
      }

      if (config_lookup_non_empty_string(config.cfg, "mqtt.topic", &str)) {
        config.mqtt_topic = (char *)str;
      }
      config_set_lookup_bool(config.cfg, "mqtt.publish_raw", &config.mqtt_publish_raw);
      config_set_lookup_bool(config.cfg, "mqtt.publish_parsed", &config.mqtt_publish_parsed);
      config_set_lookup_bool(config.cfg, "mqtt.publish_cover", &config.mqtt_publish_cover);
      config_set_lookup_bool(config.cfg, "mqtt.publish_retain", &config.mqtt_publish_retain);
      if (config.mqtt_publish_cover && !config.get_coverart) {
        die("You need to have metadata.include_cover_art enabled in order to use "
            "mqtt.publish_cover");
      }
      config_set_lookup_bool(config.cfg, "mqtt.enable_autodiscovery",
                             &config.mqtt_enable_autodiscovery);
      if (config_lookup_non_empty_string(config.cfg, "mqtt.autodiscovery_prefix", &str)) {
        config.mqtt_autodiscovery_prefix = (char *)str;
      }
      config_set_lookup_bool(config.cfg, "mqtt.enable_remote", &config.mqtt_enable_remote);
      if (config_lookup_non_empty_string(config.cfg, "mqtt.empty_payload_substitute", &str)) {
        if (strlen(str) == 0)
          config.mqtt_empty_payload_substitute = NULL;
        else
          config.mqtt_empty_payload_substitute = xstrdup(str);
      } else {
        config.mqtt_empty_payload_substitute = xstrdup("--");
      }
#ifndef CONFIG_AVAHI
      if (config.mqtt_enable_remote) {
        die("You have enabled MQTT remote control which requires shairport-sync to be built with "
            "Avahi, but your installation is not using avahi. Please reinstall/recompile with "
            "avahi enabled, or disable remote control.");
      }
#endif
#endif
#ifdef CONFIG_AIRPLAY_2
      long long aid;

      // replace the airplay_device_id with this, if provided
      if (config_lookup_int64(config.cfg, "general.airplay_device_id", &aid)) {
        temporary_airplay_id = aid;
      }

      // add the airplay_device_id_offset if provided
      if (config_lookup_int64(config.cfg, "general.airplay_device_id_offset", &aid)) {
        temporary_airplay_id += aid;
      }

#endif

    } else {
      // The file was read successfully above, so any error here is a parse
      // error in the (environment-expanded) text. config_read_string() does not
      // record a filename, so fall back to config_file_real_path.
      const char *error_file = config_error_file(&config_file_stuff);
      die("Line %d of the configuration file \"%s\":\n%s", config_error_line(&config_file_stuff),
          error_file ? error_file : config_file_real_path, config_error_text(&config_file_stuff));
    }

#if defined(CONFIG_DBUS_INTERFACE)
    /* Get the dbus service sbus setting. */
    if (config_lookup_string(config.cfg, "general.dbus_service_bus", &str)) {
      if (strcasecmp(str, "system") == 0)
        config.dbus_service_bus_type = DBT_system;
      else if (strcasecmp(str, "session") == 0)
        config.dbus_service_bus_type = DBT_session;
      else
        die("Invalid dbus_service_bus option choice \"%s\". It should be \"system\" (default) or "
            "\"session\"",
            str);
    }
#endif

#if defined(CONFIG_MPRIS_INTERFACE)
    /* Get the mpris service sbus setting. */
    if (config_lookup_string(config.cfg, "general.mpris_service_bus", &str)) {
      if (strcasecmp(str, "system") == 0)
        config.mpris_service_bus_type = DBT_system;
      else if (strcasecmp(str, "session") == 0)
        config.mpris_service_bus_type = DBT_session;
      else
        die("Invalid mpris_service_bus option choice \"%s\". It should be \"system\" (default) or "
            "\"session\"",
            str);
    }
#endif

#ifdef CONFIG_MQTT
    config_set_lookup_bool(config.cfg, "mqtt.enabled", &config.mqtt_enabled);
    if (config.mqtt_enabled && !config.metadata_enabled) {
      die("You need to have metadata enabled in order to use mqtt");
    }
    if (config_lookup_non_empty_string(config.cfg, "mqtt.hostname", &str)) {
      config.mqtt_hostname = (char *)str;
      // TODO: Document that, if this is false, whole mqtt func is disabled
    }
    config.mqtt_port = 1883;
    if (config_lookup_int(config.cfg, "mqtt.port", &value)) {
      if ((value < 0) || (value > 65535))
        die("Invalid mqtt port number  \"%d\". It should be between 0 and 65535, default is 1883",
            value);
      else
        config.mqtt_port = value;
    }

    if (config_lookup_non_empty_string(config.cfg, "mqtt.username", &str)) {
      config.mqtt_username = (char *)str;
    }
    if (config_lookup_non_empty_string(config.cfg, "mqtt.password", &str)) {
      config.mqtt_password = (char *)str;
    }
    int capath = 0;
    if (config_lookup_non_empty_string(config.cfg, "mqtt.capath", &str)) {
      config.mqtt_capath = (char *)str;
      capath = 1;
    }
    if (config_lookup_non_empty_string(config.cfg, "mqtt.cafile", &str)) {
      if (capath)
        die("Supply either mqtt cafile or mqtt capath -- you have supplied both!");
      config.mqtt_cafile = (char *)str;
    }
    int certkeynum = 0;
    if (config_lookup_non_empty_string(config.cfg, "mqtt.certfile", &str)) {
      config.mqtt_certfile = (char *)str;
      certkeynum++;
    }
    if (config_lookup_non_empty_string(config.cfg, "mqtt.keyfile", &str)) {
      config.mqtt_keyfile = (char *)str;
      certkeynum++;
    }
    if (certkeynum != 0 && certkeynum != 2) {
      die("If you want to use TLS Client Authentication, you have to specify "
          "mqtt.certfile AND mqtt.keyfile.\nYou have supplied only one of them.\n"
          "If you do not want to use TLS Client Authentication, leave both empty.");
    }

    if (config_lookup_non_empty_string(config.cfg, "mqtt.topic", &str)) {
      config.mqtt_topic = (char *)str;
    }
    config_set_lookup_bool(config.cfg, "mqtt.publish_raw", &config.mqtt_publish_raw);
    config_set_lookup_bool(config.cfg, "mqtt.publish_parsed", &config.mqtt_publish_parsed);
    config_set_lookup_bool(config.cfg, "mqtt.publish_cover", &config.mqtt_publish_cover);
    config_set_lookup_bool(config.cfg, "mqtt.publish_retain", &config.mqtt_publish_retain);
    if (config.mqtt_publish_cover && !config.get_coverart) {
      die("You need to have metadata.include_cover_art enabled in order to use mqtt.publish_cover");
    }
    config_set_lookup_bool(config.cfg, "mqtt.enable_autodiscovery",
                           &config.mqtt_enable_autodiscovery);
    if (config_lookup_non_empty_string(config.cfg, "mqtt.autodiscovery_prefix", &str)) {
      config.mqtt_autodiscovery_prefix = (char *)str;
    }
    config_set_lookup_bool(config.cfg, "mqtt.enable_remote", &config.mqtt_enable_remote);
    if (config_lookup_non_empty_string(config.cfg, "mqtt.empty_payload_substitute", &str)) {
      if (strlen(str) == 0)
        config.mqtt_empty_payload_substitute = NULL;
      else
        config.mqtt_empty_payload_substitute = xstrdup(str);
    } else {
      config.mqtt_empty_payload_substitute = xstrdup("--");
    }
#ifndef CONFIG_AVAHI
    if (config.mqtt_enable_remote) {
      die("You have enabled MQTT remote control which requires shairport-sync to be built with "
          "Avahi, but your installation is not using avahi. Please reinstall/recompile with "
          "avahi enabled, or disable remote control.");
    }
#endif

#ifdef CONFIG_AIRPLAY_2
    long long aid;

    // replace the airplay_device_id with this, if provided
    if (config_lookup_int64(config.cfg, "general.airplay_device_id", &aid)) {
      temporary_airplay_id = aid;
    }

    // add the airplay_device_id_offset if provided
    if (config_lookup_int64(config.cfg, "general.airplay_device_id_offset", &aid)) {
      temporary_airplay_id += aid;
    }

#endif
#endif
  }

  // now, do the command line options again, but this time do them fully -- it's a unix convention
  // that command line
  // arguments have precedence over configuration file settings.
  optind = argc;
  for (j = 0; j < argc; j++)
    if (strcmp(argv[j], "--") == 0)
      optind = j;

  optCon = poptGetContext(NULL, optind, (const char **)argv, optionsTable, 0);
  if (optCon == NULL)
    die("Can not get a popt context.");
  poptSetOtherOptionHelp(optCon, "[OPTIONS]* ");

  /* Now do options processing, get portname */
  int tdebuglev = 0;
  while ((c = poptGetNextOpt(optCon)) >= 0) {
    switch (c) {
    case 'v':
      tdebuglev++;
      break;
    case 't':
      if (config.timeout == 0) {
        config.dont_check_timeout = 1;
        config.allow_session_interruption = 1;
      } else {
        config.dont_check_timeout = 0;
        config.allow_session_interruption = 0;
      }
      break;
#ifdef CONFIG_METADATA
    case 'M':
      config.metadata_enabled = 1;
      break;
    case 'g':
      if (config.metadata_enabled == 0)
        die("If you want to get cover art, ensure metadata_enabled is true.");
      break;
#endif
    case 'S':
      if (strcmp(stuffing, "basic") == 0)
        config.packet_stuffing = ST_basic;
      else if (strcmp(stuffing, "vernier") == 0)
        config.packet_stuffing = ST_vernier;
      else if (strcmp(stuffing, "auto") == 0)
        config.packet_stuffing = ST_auto;
      else if (strcmp(stuffing, "soxr") == 0)
#ifdef CONFIG_SOXR
        config.packet_stuffing = ST_soxr;
#else
        die("The soxr option not available because this version of shairport-sync was built "
            "without libsoxr "
            "support. Change the -S option setting.");
#endif
      else
        die("Illegal stuffing option \"%s\" -- must be \"auto\", \"vernier\", \"basic\" or "
            "\"soxr\"",
            stuffing);
      break;
    }
  }
  if (c < -1) {
    die("%s: %s", poptBadOption(optCon, POPT_BADOPTION_NOALIAS), poptStrerror(c));
  }

  if (cli_service_type_string != NULL)
    config.service_type = string_to_service_type(cli_service_type_string,
                                                 "command line option \"--service-type\" argument");

  poptFreeContext(optCon);

#if defined(CONFIG_DBUS_INTERFACE) || (CONFIG_MPRIS_INTERFACE)
  // now check to see if a dbus service bus was given
  if (dbus_default_message_bus != NULL) {
    if (strcasecmp(dbus_default_message_bus, "system") == 0)
      config.dbus_default_message_bus = DBT_system;
    else if (strcasecmp(dbus_default_message_bus, "session") == 0)
      config.dbus_default_message_bus = DBT_session;
    else
      die("Invalid dbus_default_message_bus option choice \"%s\". It should be \"system\" "
          "(default) or "
          "\"session\".",
          str);
  }

  if (cli_dbus_nametag != NULL)
    config.dbus_nametag = cli_dbus_nametag;
  if (config.dbus_nametag != NULL) {
    // It must be a valid bus name element and leave room for the longest name it goes into,
    // the MPRIS name with a process ID added, e.g.
    // "org.mpris.MediaPlayer2.ShairportSync.Kitchen.i4294967295", within D-Bus's 255 characters.
    if (!dbus_bus_name_element_is_valid(config.dbus_nametag))
      die("Invalid dbus_nametag \"%s\". It may contain only the ASCII letters \"A\" to \"Z\" "
          "and \"a\" to \"z\", the digits \"0\" to \"9\", \"_\" and \"-\", and must not begin "
          "with a digit.",
          config.dbus_nametag);
    if (strlen("org.mpris.MediaPlayer2.ShairportSync.") + strlen(config.dbus_nametag) +
            strlen(".i4294967295") >
        255)
      die("The dbus_nametag \"%s\" is too long.", config.dbus_nametag);
  }
#endif
  config.airplay_statusflags |= 1 << 2; // Audio cable is attached
  if (config.password != NULL) {
    config.airplay_statusflags |= 1 << 7; // Password required
  }

  // config.airplay_statusflags |= 1 << 11; // DeviceSupportsRelay

  // here, we are finally finished reading the options

  // now look at some of the status flags, though an initial value has been given further back

  // Advertised with mDNS and returned with GET /info, see
  // https://openairplay.github.io/airplay-spec/status_flags.html

  // config.airplay_statusflags |= 1 << 17; // ReceiverSessionIsActive
  // config.airplay_statusflags |= 1 << 10; // DeviceWasSetupForHKAccessControl
  // config.airplay_statusflags |= 1 << 11; // DeviceSupportsRelay
  // config.airplay_statusflags |= 1 << 19; // Unknown. Seems to control whether individual volume
  // controls are shown and whether the SPS devices shows when its active.

  // finish the Airplay 2 options

#ifdef CONFIG_AIRPLAY_2

  char shared_memory_interface_name[256] = "";
  snprintf(shared_memory_interface_name, sizeof(shared_memory_interface_name), "/%s-%" PRIx64 "",
           config.appName, temporary_airplay_id);
  // debug(1, "smi name: \"%s\"", shared_memory_interface_name);

  // Every AirPlay 2 instance on a host needs its own nqptp shared memory
  // interface if more than one of them can be playing at once. nqptp keys its
  // clock table, its "clock is active" state and its master clock on the
  // interface name the client sends at the front of every control message, so
  // instances sharing one name share one clock: the "T" (stop timing) that an
  // instance sends when its room leaves an AirPlay 2 group then clears the
  // clock that every other instance on the host is still using, and they stop
  // playing without any error. Give each instance a distinct name to keep them
  // independent. The default is unchanged, so a single instance -- and any
  // existing configuration -- behaves exactly as before.
  config.nqptp_shared_memory_interface_name = NULL;
  if (config.cfg != NULL) {
    const char *smi_str;
    if (config_lookup_string(config.cfg, "general.nqptp_shared_memory_interface_name", &smi_str)) {
      check_nqptp_shared_memory_interface_name(smi_str,
                                               "general.nqptp_shared_memory_interface_name");
      config.nqptp_shared_memory_interface_name = xstrdup(smi_str);
    }
  }
  // the command line takes precedence over the configuration file, as it does
  // for the other settings that must differ between instances on one host
  if (cli_nqptp_shared_memory_interface_name != NULL) {
    check_nqptp_shared_memory_interface_name(cli_nqptp_shared_memory_interface_name,
                                             "--nqptp-shared-memory-interface-name");
    if (config.nqptp_shared_memory_interface_name != NULL)
      free(config.nqptp_shared_memory_interface_name);
    config.nqptp_shared_memory_interface_name = xstrdup(cli_nqptp_shared_memory_interface_name);
  }
  // When this looks like one of several instances on a host -- a specific address
  // or a port has been configured -- derive a per-instance identity from the
  // instance's name, unless it was set explicitly. Keying on the name rather than
  // the address or port keeps the identity stable if the address or port later
  // changes. A single default instance configures neither, so it is unchanged.
  {
    int looks_multi_instance = ((config.address != NULL) && (config.address[0] != '\0')) ||
                               (config.port != 0);
    long long aid_probe;
    int device_id_is_explicit =
        (config.cfg != NULL) &&
        (config_lookup_int64(config.cfg, "general.airplay_device_id", &aid_probe) ||
         config_lookup_int64(config.cfg, "general.airplay_device_id_offset", &aid_probe));
    if (looks_multi_instance && (raw_service_name != NULL) && (raw_service_name[0] != '\0')) {
      const char *p;
      // nqptp shared-memory name: "/nqptp-<name>" unless one was set explicitly.
      // The name is reduced to the shm-name character set and kept within the
      // 63-character limit.
      if (config.nqptp_shared_memory_interface_name == NULL) {
        char nm[64];
        int k = snprintf(nm, sizeof(nm), "/nqptp-");
        for (p = raw_service_name; (*p != '\0') && (k < (int)sizeof(nm) - 1); p++) {
          char ch = *p;
          if (!(((ch >= 'A') && (ch <= 'Z')) || ((ch >= 'a') && (ch <= 'z')) ||
                ((ch >= '0') && (ch <= '9')) || (ch == '-') || (ch == '.') || (ch == '_')))
            ch = '-';
          nm[k++] = ch;
        }
        nm[k] = '\0';
        config.nqptp_shared_memory_interface_name = xstrdup(nm);
        debug(1, "nqptp shared memory interface name derived from name: \"%s\".",
              config.nqptp_shared_memory_interface_name);
      }
      // device id: a locally-administered, unicast MAC-shaped value hashed from the
      // name, unless airplay_device_id / airplay_device_id_offset was set.
      if (device_id_is_explicit == 0) {
        uint64_t h = 1469598103934665603ULL; // FNV-1a 64-bit offset basis
        for (p = raw_service_name; *p != '\0'; p++) {
          h ^= (uint64_t)(unsigned char)*p;
          h *= 1099511628211ULL; // FNV-1a prime
        }
        uint64_t id48 = h & 0xFFFFFFFFFFFFULL;
        uint8_t top = (uint8_t)((id48 >> 40) & 0xFF);
        top = (uint8_t)((top & 0xFE) | 0x02); // clear multicast bit, set locally-administered
        temporary_airplay_id = (id48 & 0x000000FFFFFFFFFFULL) | ((uint64_t)top << 40);
        debug(1, "airplay device id derived from the instance name.");
      }
    }
  }
  if (config.nqptp_shared_memory_interface_name == NULL)
    config.nqptp_shared_memory_interface_name = xstrdup(NQPTP_INTERFACE_NAME);
  debug(1, "nqptp shared memory interface name: \"%s\".",
        config.nqptp_shared_memory_interface_name);

  // create the config.ap1_prefix[i]
  char apids[6 * 2 + 5 + 1]; // six pairs of digits, 5 colons and a NUL
  apids[6 * 2 + 5] = 0;      // NUL termination
  int i;
  char hexchar[] = "0123456789abcdef";
  for (i = 5; i >= 0; i--) {
    // In AirPlay 2 mode, the AP1 name prefix must be
    // the same as the AirPlay 2 device id less the colons.
    config.ap1_prefix[i] = temporary_airplay_id & 0xFF;
    apids[i * 3 + 1] = hexchar[temporary_airplay_id & 0xF];
    temporary_airplay_id = temporary_airplay_id >> 4;
    apids[i * 3] = hexchar[temporary_airplay_id & 0xF];
    temporary_airplay_id = temporary_airplay_id >> 4;
    if (i != 0)
      apids[i * 3 - 1] = ':';
  }

  config.airplay_device_id = xstrdup(apids);

  // Create an airplay psi UUID based on the ap1_prefix.

  // a uuid_t and an md5 hash are both 128 bits, 16 bytes
  uuid_t result;
  memset(result, 0, sizeof(result));
  if (sizeof(config.ap1_prefix) < sizeof(result))
    memcpy(result, config.ap1_prefix, sizeof(config.ap1_prefix));
  else
    memcpy(result, config.ap1_prefix, sizeof(result));

  // OpenSSL is mandatory for AirPlay 2
  EVP_MD_CTX *mdctx = EVP_MD_CTX_new();
  EVP_DigestInit_ex(mdctx, EVP_md5(), NULL);
  EVP_DigestUpdate(mdctx, config.ap1_prefix, sizeof(config.ap1_prefix));
  unsigned int md5_digest_len = EVP_MD_size(EVP_md5());
  EVP_DigestFinal_ex(mdctx, result, &md5_digest_len);
  EVP_MD_CTX_free(mdctx);

  // now, convert it into a type 4 UUID
  // see https://stackoverflow.com/questions/10867405/generating-v5-uuid-what-is-name-and-namespace
  // //set high-nibble to 5 to indicate type 5

  result[6] &= 0x0F;
  result[6] |= 0x40;

  // set upper two bits to "10"
  result[8] &= 0x3F;
  result[8] |= 0x80;

  char *psi_uuid = xmalloc(UUID_STR_LEN + 1); // leave space for the NUL at the end
  // Produces a UUID string at uuid consisting of upper-case letters, as Apple devices do
  uuid_unparse_upper(result, psi_uuid);
  config.airplay_psi = psi_uuid;

  debug(3, "size of pk is %zu.", sizeof(config.airplay_pk));
  pair_public_key_get(PAIR_SERVER_HOMEKIT, config.airplay_pk, config.airplay_device_id);
  char buf[128];
  char *ptr = buf;
  size_t pk_index;
  for (pk_index = 0; pk_index < sizeof(config.airplay_pk); pk_index++)
    ptr += sprintf(ptr, "%02x", config.airplay_pk[pk_index]);
  *ptr = '\0';
  config.pk_string = xstrdup(buf);

  // the features code is a 64-bit number, but in the mDNS advertisement, the least significant 32
  // bit are given first for example, if the features number is 0x1C340405F4A00, it will be given as
  // features=0x405F4A00,0x1C340 in the mDNS string, and in a signed decimal number in the plist:
  // 496155702020608 this setting here is the source of both the plist features response and the
  // mDNS string.

  config.airplay_features = 0x00010340401C4A00; // base: no AP2 metadata (b50), no AP1 text (b17),
                                                // no AP1 progress (b16), no AP1 artwork (b15);
                                                // bits 46 and 47 (HomeKit pairing) are added below
                                                
  // These are important for allowing Shairport Sync to be added to Apple home.
  config.airplay_features |= (((uint64_t)1 << 46) | ((uint64_t)1 << 47));
  // Bit 46 seems to mean	SupportsHKPairingAndAccessControl	HomeKit-based pairing and
  // access control support Bit 47 seems necessary too, but is undocumented.

  // This is undocumented, but is set on the APX.
  config.airplay_features |= (uint64_t)1 << 22 ;
  // config.airplay_features |= (uint64_t)1 << 26; // HasUnifiedAdvertiserInfo
  
  // This enables the reception of SETPEERSX messages.
  // config.airplay_features |= (uint64_t)1 << 52;

  // debug(1, "Features: 0x%" PRIx64 ", unmask: 0x%" PRIx64 ", mask: 0x%" PRIx64 ".",
  // config.airplay_features, unmask, mask);

  // features=0x0001C340445D0A00 -- AirPort Express
  

#ifdef CONFIG_METADATA
  // If we are asking for metadata, turn on the relevant bits

  // If bit 50 is set, metadata is sent via plists in POST /command payloads.
  // The data consists of textual information about what is playing and cover art
  // It does not seem possible to turn off the cover art.

  // While bit 50 is set, no data comes through the "classic" way. That is
  // no progress, text or picture data comes through in the way that
  // it comes through in Classic AirPlay (aka AirPlay 1).

  // Although it is less flexible about what metadata is sent, bit 50 being set
  // provides much more information, so should be the default for AirPlay 2

  if (config.metadata_enabled != 0) {
    if (config.get_plist_metadata != 0) {
      config.airplay_features |=
          (uint64_t)1 << 50; // richer metadata in a binary plist, including more state information

    } else {
      // older metadata flags artwork, progress and text respectively
      config.airplay_features |= (((uint64_t)1 << 16) | ((uint64_t)1 << 17));
      if (config.get_coverart != 0)
        config.airplay_features |= ((uint64_t)1 << 15);
    }
  }
#endif

  // now generate the fex field
  uint8_t fexbytes[8];
  uint64_t temp = config.airplay_features;
  debug(4, "airplay_features are %" PRIx64 ".", temp);
  for (i = 0; i < 8; i++) {
    fexbytes[i] = temp & 0xff;
    temp = temp >> 8;
  }

  config.airplay_fex = base64_enc(fexbytes, 8);
  if (config.airplay_fex == NULL)
    die("could not allocate memory for \"airplay_fex\"");
  // strip the padding.
  char *padding = strchr(config.airplay_fex, '=');
  if (padding)
    *padding = 0;
  debug(2, "airplay_fex is \"%s\"", config.airplay_fex);

  config.airplay_pi = generate_device_uuid(config.airplay_device_id);
  config.airplay_pgid = generate_random_uuid();
#endif

#ifdef CONFIG_LIBDAEMON
  if ((daemonisewith) && (daemonisewithout))
    die("Select either daemonize_with_pid_file or daemonize_without_pid_file -- you have selected "
        "both!");
  if ((daemonisewith) || (daemonisewithout)) {
    config.daemonise = 1;
    if (daemonisewith)
      config.daemonise_store_pid = 1;
  };
#else
  /* Check if we are called with -d or --daemon or -j or justDaemoniseNoPIDFile options*/
  if ((daemonisewith != 0) || (daemonisewithout != 0)) {
    fprintf(stderr,
            "%s was built without libdaemon, so does not support daemonisation using the "
            "-d, --daemon, -j or --justDaemoniseNoPIDFile options\n",
            config.appName);
    exit(EXIT_FAILURE);
  }

#endif

#ifdef CONFIG_METADATA_PIPE
  if (config.metadata_pipename == NULL) {
    char temp_metadata_pipe_name[4096];
    strcpy(temp_metadata_pipe_name, "/tmp/");
    strcat(temp_metadata_pipe_name, config.appName);
    strcat(temp_metadata_pipe_name, "-metadata");
    config.metadata_pipename = xstrdup(temp_metadata_pipe_name);
    debug(2, "default metadata_pipename is \"%s\".", temp_metadata_pipe_name);
  }
#endif

  /* if the regtype hasn't been set, do it now */
  if (config.regtype == NULL)
    config.regtype = xstrdup("_raop._tcp");
#ifdef CONFIG_AIRPLAY_2
  if (config.regtype2 == NULL)
    config.regtype2 = xstrdup("_airplay._tcp");
#endif

  if (tdebuglev != 0)
    set_debug_level(tdebuglev);

  // now set the initial volume to the default volume
  config.airplay_volume =
      config.default_airplay_volume; // if no volume is ever set or requested, default to initial
                                     // default value if nothing else comes in first.

  // let's see if we have AirPlay 2 and NQPTP is installed or not and set service_type accordingly
  // or exit. the outcome will be APST_airplay2, APST_classic or APST_forced_classic, and APST_auto
  // will be gone.

  char service_type_string[32];
  service_type_to_string(config.service_type, service_type_string);
  debug(1, "config.service_type is: \"%s\".", service_type_string);

#ifdef CONFIG_AIRPLAY_2
  // don't bother checking for NQPTP if we are providing a classic service
  if (config.service_type != APST_classic) {
    int response = 0;
    // Look for the NQPTP service -- it may be there already, e.g.
    // if Shairport Sync is already running and this is a --displayConfig.
    response = ptp_shm_interface_open();
    if (response != 0) {
      ptp_send_control_message_string(
          "T"); // send this message to get nqptp to create the named shm interface

      // nqptp creates the named shared-memory interface only on receiving the "T"
      // message sent just above, so with a brand-new interface name (for example a
      // per-instance general.nqptp_shared_memory_interface_name) there is a brief
      // window in which it does not exist yet. Retry the probe for a short time
      // rather than giving up on the first miss -- otherwise a first start with a
      // fresh name reports "NQPTP service not found" and, under "auto", silently
      // falls back to classic AirPlay on port 5000. Only ENOENT ("not created yet")
      // is retried; any other result falls through immediately.
      uint64_t nqptp_probe_deadline = get_absolute_time_in_ns() + 500000000L; // 0.5 s
      do {
        response = ptp_shm_interface_open(); // look for the NQPTP service
        if ((response == -1) && (errno == ENOENT) &&
            (get_absolute_time_in_ns() < nqptp_probe_deadline))
          usleep(50000); // 50 ms, then retry
        else
          break;
      } while (1);
    }

    if ((response == -1) && (errno == ENOENT)) {
      debug(1, "NQPTP service not found.");
      // change auto to forced classic
      if (config.service_type == APST_auto) {
        config.service_type = APST_forced_classic;
      } else if (config.service_type == APST_airplay2) {
        die("The NQPTP service can not be found. NQPTP must be installed and running to provide "
            "AirPlay 2 service.");
      }
    } else if ((response == -1) && (errno == EACCES)) {
      die("Shairport Sync must have read access to the NQPTP shared memory file in /dev/shm/.");
    } else if (response != 0) {
      die("an error occurred accessing the NQPTP service.");
    }

    if (response == 0) {
      // change "auto" to "airplay2"
      if (config.service_type == APST_auto) {
        config.service_type = APST_airplay2;
      }
      // check that the version of Shairport Sync and NQPTP match...
      debug(1, "NQPTP service found.");
      if (config.service_type == APST_airplay2) {
        // now that we are using AirPlay 2, check NQPTP and SPS match...
        int ptp_clock_version = ptp_get_clock_version();
        if (ptp_clock_version == 0) {
          die("The NQPTP service on this system, which is required for Shairport Sync to operate, "
              "does "
              "not seem to be initialised.");
        } else if (ptp_clock_version < NQPTP_SHM_STRUCTURES_VERSION) {
          die("The NQPTP service (SMI Version %d) on this system is too old for this version of "
              "Shairport Sync, which requires SMI Version %d. Please update.",
              ptp_clock_version, NQPTP_SHM_STRUCTURES_VERSION);
        } else if (ptp_clock_version > NQPTP_SHM_STRUCTURES_VERSION) {
          die("This version of Shairport Sync (SMI Version %d) is too old for the version of NQPTP "
              "(SMI "
              "Version %d) on this system. Please update.",
              NQPTP_SHM_STRUCTURES_VERSION, ptp_clock_version);
        }
      }
    }
  }
#else
  // if we don't have AirPlay 2, the service type must be classic
  config.service_type = APST_classic;
#endif

  config.service_name = service_name(raw_service_name);

#ifdef CONFIG_MQTT
  // mqtt topic was not set. As we have the service name just now, set it
  if (config.mqtt_topic == NULL) {
    int topic_length = 1 + strlen(config.service_name) + 1;
    char *topic = xmalloc(topic_length + 1);
    snprintf(topic, topic_length, "/%s/", config.service_name);
    config.mqtt_topic = topic;
  }
#endif

#ifdef CONFIG_LIBDAEMON

// now, check and calculate the pid directory
#ifdef DEFINED_CUSTOM_PID_DIR
  char *use_this_pid_dir = PIDDIR;
#else
  char temp_pid_dir[4096];
  strcpy(temp_pid_dir, "/var/run/");
  strcat(temp_pid_dir, config.appName);
  debug(3, "Default PID directory is \"%s\".", temp_pid_dir);
  char *use_this_pid_dir = temp_pid_dir;
#endif
  // debug(1,"config.piddir \"%s\".",config.piddir);
  if (config.piddir)
    use_this_pid_dir = config.piddir;
  if (use_this_pid_dir)
    config.computed_piddir = xstrdup(use_this_pid_dir);
#endif
  return optind + 1;
}

#if defined(CONFIG_DBUS_INTERFACE) || defined(CONFIG_MPRIS_INTERFACE)

GThread *glib_worker_thread = NULL;

gpointer glib_worker_thread_function(__attribute__((unused)) gpointer data) {

  // use the default global-default main context
  glib_worker_loop = g_main_loop_new(NULL, FALSE);

  // debug(1, "glib worker thread started.");

#ifdef CONFIG_DBUS_INTERFACE
  debug(2, "starting up D-Bus services");
  start_dbus_service();
#endif
#ifdef CONFIG_MPRIS_INTERFACE
  debug(2, "starting up MPRIS services");
  start_mpris_service();
#endif

  // debug(1, "g_main_loop_run start.");

  g_main_loop_run(glib_worker_loop);

  // debug(1, "g_main_loop_run exit.");

#ifdef CONFIG_MPRIS_INTERFACE
  debug(2, "stopping MPRIS service");
  stop_mpris_service();
  // debug(1, "stopped MPRIS service");
#endif

#ifdef CONFIG_DBUS_INTERFACE
  debug(2, "stopping D-Bus service");
  stop_dbus_service();
  // debug(1, "stopped D-Bus service");
#endif

  g_main_loop_unref(glib_worker_loop);
  return NULL;
}

#endif

#ifdef CONFIG_LIBDAEMON
char pid_file_path_string[4096] = "\0";

const char *pid_file_proc(void) {
  snprintf(pid_file_path_string, sizeof(pid_file_path_string), "%s/%s.pid", config.computed_piddir,
           daemon_pid_file_ident ? daemon_pid_file_ident : "unknown");
  debug(1, "PID file: \"%s\".", pid_file_path_string);
  return pid_file_path_string;
}
#endif

void exit_rtsp_listener() {
  debug(3, "exit_rtsp_listener begins");
  pthread_cancel(rtsp_listener_thread);
  pthread_join(rtsp_listener_thread, NULL); // not sure you need this
  debug(2, "exit_rtsp_listener ends");
}

void exit_function() {
  // the following is to ensure that if libdaemon has been included
  // that most of this code will be skipped when the parent process is exiting
  // exec
#ifdef CONFIG_LIBDAEMON
  if ((this_is_the_daemon_process) ||
      (config.daemonise == 0)) { // if this is the daemon process that is exiting or it's not
                                 // actually daemonised at all
#endif
    /*
    Actually, there is no terminate_mqtt() function.
    #ifdef CONFIG_MQTT
            if (config.mqtt_enabled) {
                    terminate_mqtt();
            }
    #endif
    */

    debug(2, "Stopping the activity monitor.");
    activity_monitor_stop();
    debug(2, "Stopping the activity monitor done.");

#ifdef CONFIG_DACP_CLIENT
    debug(2, "Stopping DACP Monitor");
    dacp_monitor_stop();
    debug(2, "Stopping DACP Monitor Done");
#endif

#if defined(CONFIG_DBUS_INTERFACE) || defined(CONFIG_MPRIS_INTERFACE)
    if (glib_worker_loop != NULL) { // may not have been initialised
      g_main_loop_quit(glib_worker_loop);
      debug(3, "GMainLoop stop requested");
    }
    if (glib_worker_thread != NULL) {
      g_thread_join(glib_worker_thread);
      debug(3, "GLib worker thread joined");
    }

#endif

#ifdef CONFIG_METADATA_HUB
    debug(2, "Stopping metadata hub");
    metadata_hub_stop();
    debug(2, "Stopping metadata done");
#endif

#ifdef CONFIG_METADATA
    debug(2, "Stopping metadata");
    metadata_stop(); // close down the metadata pipe
    debug(2, "Stopping metadata done");
#endif

    if ((config.output) && (config.output->deinit)) {
      debug(2, "Deinitialise the audio backend.");
      config.output->deinit();
      debug(2, "Deinitialise the audio backend done.");
    }

#ifdef CONFIG_SOXR
    {
      int oldState;
      pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &oldState); // make this un-cancellable
      if (soxr_time_check_thread != NULL) {
        pthread_cancel(*soxr_time_check_thread);
        pthread_join(*soxr_time_check_thread, NULL);
        free(soxr_time_check_thread);
        soxr_time_check_thread = NULL;
      }
      pthread_setcancelstate(oldState, NULL);
    }

#endif

    if (config.service_name)
      free(config.service_name);

#ifdef CONFIG_MQTT
    if (config.mqtt_empty_payload_substitute)
      free(config.mqtt_empty_payload_substitute);
#endif

#ifdef CONFIG_CONVOLUTION
    if (config.convolution_ir_files) {
      free_ir_filenames(config.convolution_ir_files, config.convolution_ir_file_count);
      config.convolution_ir_files = NULL;
      config.convolution_ir_file_count = 0;
    }
    convolver_pool_closedown();
#endif

    if (config.regtype)
      free(config.regtype);
    if (config.model)
      free(config.model);
    if (config.srcvers)
      free(config.srcvers);
    if (config.osvers)
      free(config.osvers);

#ifdef CONFIG_AIRPLAY_2
    if (config.regtype2)
      free(config.regtype2);
    if (config.nqptp_shared_memory_interface_name)
      free(config.nqptp_shared_memory_interface_name);
    if (config.airplay_device_id)
      free(config.airplay_device_id);
    if (config.airplay_pi)
      free(config.airplay_pi);
    if (config.airplay_pgid)
      free(config.airplay_pgid);
    if (config.airplay_psi)
      free(config.airplay_psi);
    if (config.pk_string)
      free(config.pk_string);
    if (config.firmware_version)
      free(config.firmware_version);
    ptp_shm_interface_close(); // close it if it's open
#endif

#ifdef CONFIG_LIBDAEMON
    if (this_is_the_daemon_process) {
      daemon_retval_send(0);
      daemon_pid_file_remove();
      daemon_signal_done();
      if (config.computed_piddir)
        free(config.computed_piddir);
    }
  }
#endif
  if (config.cfg)
    config_destroy(config.cfg);
  if (config_file_real_path)
    free(config_file_real_path);
  if (config.appName)
    free(config.appName);

  // probably should be freeing malloc'ed memory here, including strdup-created strings...

#ifdef CONFIG_LIBDAEMON
  if (this_is_the_daemon_process) { // this is the daemon that is exiting
    mdns_unregister(); // once the dacp handler is done and all player threrads are done it should
                       // be safe
    debug(1, "libdaemon daemon process exit");
  } else {
    if (config.daemonise)
      debug(1, "libdaemon parent process exit");
    else
      debug(1, "normal exit");
  }
#else
  mdns_unregister(); // once the dacp handler is done and all player threads are done it should
                     // be safe
  debug(2, "normal exit");
#endif
}

// for removing zombie script processes
// see: http://www.microhowto.info/howto/reap_zombie_processes_using_a_sigchld_handler.html
// used with thanks.

void handle_sigchld(__attribute__((unused)) int sig) {
  int saved_errno = errno;
  while (waitpid((pid_t)(-1), 0, WNOHANG) > 0) {
  }
  errno = saved_errno;
}

// for clean exits
void intHandler(__attribute__((unused)) int k) {
  debug(2, "exit on SIGINT");
  exit_request(EXIT_SUCCESS);
}

void termHandler(__attribute__((unused)) int k) {
  debug(2, "exit on SIGTERM");
  exit_request(EXIT_SUCCESS);
}

void _display_config(const char *filename, const int linenumber, __attribute__((unused)) int argc,
                     __attribute__((unused)) char **argv) {

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-zero-length"
#endif

  _inform(filename, linenumber, ">> Display Config Start.");

  // see the man entry on popen
  FILE *fp;
  int status;
  char result[1024];

  fp = popen("uname -a 2>/dev/null", "r");
  if (fp != NULL) {
    if (fgets(result, 1024, fp) != NULL) {
      _inform(filename, linenumber, "");
      _inform(filename, linenumber, "From \"uname -a\":");
      if (result[strlen(result) - 1] <= ' ')
        result[strlen(result) - 1] = '\0'; // remove the last character if it's not printable
      _inform(filename, linenumber, " %s", result);
    }
    status = pclose(fp);
    if (status == -1) {
      debug(1, "Error on pclose");
    }
  }

  fp = popen("(cat /etc/os-release | grep PRETTY_NAME | sed 's/PRETTY_NAME=//' | sed 's/\"//g') "
             "2>/dev/null",
             "r");
  if (fp != NULL) {
    if (fgets(result, 1024, fp) != NULL) {
      _inform(filename, linenumber, "");
      _inform(filename, linenumber, "From /etc/os-release:");
      if (result[strlen(result) - 1] <= ' ')
        result[strlen(result) - 1] = '\0'; // remove the last character if it's not printable
      _inform(filename, linenumber, " %s", result);
    }
    status = pclose(fp);
    if (status == -1) {
      debug(1, "Error on pclose");
    }
  }

  fp = popen("cat /sys/firmware/devicetree/base/model 2>/dev/null", "r");
  if (fp != NULL) {
    if (fgets(result, 1024, fp) != NULL) {
      _inform(filename, linenumber, "");
      _inform(filename, linenumber, "From /sys/firmware/devicetree/base/model:");
      _inform(filename, linenumber, " %s", result);
    }
    status = pclose(fp);
    if (status == -1) {
      debug(1, "Error on pclose");
    }
  }

  char *version_string = get_version_string();
  if (version_string) {
    _inform(filename, linenumber, "");
    _inform(filename, linenumber, "Shairport Sync Version String:");
    _inform(filename, linenumber, " %s", version_string);
    free(version_string);
  } else {
    debug(1, "Can't print version string!\n");
  }

  if (argc != 0) {
    char *obfp = result;
    int i;
    for (i = 0; i < argc - 1; i++) {
      snprintf(obfp, strlen(argv[i]) + 2, "%s ", argv[i]);
      obfp += strlen(argv[i]) + 1;
    }
    snprintf(obfp, strlen(argv[i]) + 1, "%s", argv[i]);
    obfp += strlen(argv[i]);
    *obfp = 0;

    _inform(filename, linenumber, "");
    _inform(filename, linenumber, "Command Line:");
    _inform(filename, linenumber, " %s", result);
  }

  if (config.cfg == NULL)
    _inform(filename, linenumber, "No configuration file.");
  else {
    // write the configuration into a memory buffer, with no pipe and no fixed-size buffer
    char *config_text = NULL;
    size_t config_text_size = 0;
    FILE *cw = open_memstream(&config_text, &config_text_size);
    if (cw != NULL) {
      _inform(filename, linenumber, "");
      _inform(filename, linenumber, "Configuration File:");
      _inform(filename, linenumber, " %s", config_file_real_path);
      _inform(filename, linenumber, "");
      config_write(config.cfg, cw);
      fclose(cw); // config_text is valid and NUL-terminated only after this
      // remove empty stanzas
      char *i0 = str_replace(config_text, "general : \n{\n};\n", "");
      char *i1 = str_replace(i0, "sessioncontrol : \n{\n};\n", "");
      char *i2 = str_replace(i1, "alsa : \n{\n};\n", "");
      char *i3 = str_replace(i2, "sndio : \n{\n};\n", "");
      char *i4 = str_replace(i3, "pulseaudio : \n{\n};\n", "");
      char *i5 = str_replace(i4, "pipe : \n{\n};\n", "");
      char *i6 = str_replace(i5, "dsp : \n{\n};\n", "");
      char *i7 = str_replace(i6, "metadata : \n{\n};\n", "");
      char *i8 = str_replace(i7, "mqtt : \n{\n};\n", "");
      char *i9 = str_replace(i8, "diagnostics : \n{\n};\n", "");
      char *i10 = str_replace(i9, "pipewire : \n{\n};\n", "");
      char *i11 = str_replace(i10, "stdout : \n{\n};\n", "");
      char *i12 = str_replace(i11, "pipe : \n{\n};\n", "");
      char *i13 = str_replace(i12, "ao : \n{\n};\n", "");
      // debug(1,"i10 is \"%s\".",i10);

      // free intermediate strings
      free(config_text);
      free(i12);
      free(i11);
      free(i10);
      free(i9);
      free(i8);
      free(i7);
      free(i6);
      free(i5);
      free(i4);
      free(i3);
      free(i2);
      free(i1);
      free(i0);

      // print it out
      if (strlen(i13) == 0)
        _inform(filename, linenumber, "The Configuration file contains no active settings.");
      else {
        _inform(filename, linenumber, "Configuration File Settings:");
        char *p = i13;
        while (*p != '\0') {
          char *eol = strchr(p, '\n');
          size_t len = (eol != NULL) ? (size_t)(eol - p) : strlen(p);
          if (len != 0)
            _inform(filename, linenumber, " %.*s", (int)len, p);
          p = (eol != NULL) ? eol + 1 : p + len;
        }
      }

      free(i13); // free the cleaned-up configuration string

    } else {
      debug(1, "Error creating a memory stream for the configuration.");
    }
  }
  _inform(filename, linenumber, "");
  _inform(filename, linenumber, ">> Display Config End.");

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
}

#define display_config(argc, argv) _display_config(__FILE__, __LINE__, argc, argv)

#ifdef CONFIG_FFMPEG

/*
typedef struct {           // channel layout names and equates -- see
                           // https://www.ffmpeg.org/doxygen/2.4/group__channel__mask__c.html
  const char *name;        // e.g. "AV_CH_LAYOUT_5POINT1"
  uint64_t channel_layout; // e.g. AV_CH_LAYOUT_5POINT1
} channel_layout_t;
channel_layout_t channel_layouts[] = {
    {"AV_CH_LAYOUT_MONO", AV_CH_LAYOUT_MONO},
    {"AV_CH_LAYOUT_STEREO", AV_CH_LAYOUT_STEREO},
    {"AV_CH_LAYOUT_2POINT1", AV_CH_LAYOUT_2POINT1},
    {"AV_CH_LAYOUT_2_1", AV_CH_LAYOUT_2_1},
    {"AV_CH_LAYOUT_SURROUND", AV_CH_LAYOUT_SURROUND},
    {"AV_CH_LAYOUT_3POINT1", AV_CH_LAYOUT_3POINT1},
    {"AV_CH_LAYOUT_4POINT0", AV_CH_LAYOUT_4POINT0},
    {"AV_CH_LAYOUT_4POINT1", AV_CH_LAYOUT_4POINT1},
    {"AV_CH_LAYOUT_2_2", AV_CH_LAYOUT_2_2},
    {"AV_CH_LAYOUT_QUAD", AV_CH_LAYOUT_QUAD},
    {"AV_CH_LAYOUT_5POINT0", AV_CH_LAYOUT_5POINT0},
    {"AV_CH_LAYOUT_5POINT1", AV_CH_LAYOUT_5POINT1},
    {"AV_CH_LAYOUT_5POINT0_BACK", AV_CH_LAYOUT_5POINT0_BACK},
    {"AV_CH_LAYOUT_5POINT1_BACK", AV_CH_LAYOUT_5POINT1_BACK},
    {"AV_CH_LAYOUT_6POINT0", AV_CH_LAYOUT_6POINT0},
    {"AV_CH_LAYOUT_6POINT0_FRONT", AV_CH_LAYOUT_6POINT0_FRONT},
    {"AV_CH_LAYOUT_HEXAGONAL", AV_CH_LAYOUT_HEXAGONAL},
    {"AV_CH_LAYOUT_6POINT1", AV_CH_LAYOUT_6POINT1},
    {"AV_CH_LAYOUT_6POINT1_BACK", AV_CH_LAYOUT_6POINT1_BACK},
    {"AV_CH_LAYOUT_6POINT1_FRONT", AV_CH_LAYOUT_6POINT1_FRONT},
    {"AV_CH_LAYOUT_7POINT0", AV_CH_LAYOUT_7POINT0},
    {"AV_CH_LAYOUT_7POINT0_FRONT", AV_CH_LAYOUT_7POINT0_FRONT},
    {"AV_CH_LAYOUT_7POINT1", AV_CH_LAYOUT_7POINT1},
    {"AV_CH_LAYOUT_7POINT1_WIDE", AV_CH_LAYOUT_7POINT1_WIDE},
    {"AV_CH_LAYOUT_7POINT1_WIDE_BACK", AV_CH_LAYOUT_7POINT1_WIDE_BACK},
    {"AV_CH_LAYOUT_OCTAGONAL", AV_CH_LAYOUT_OCTAGONAL},
    //        {"AV_CH_LAYOUT_STEREO_DOWNMIX",	AV_CH_LAYOUT_STEREO_DOWNMIX},
};

uint64_t av_channel_layout_lookup(const char *str) {
  unsigned int m;
  uint64_t response = 0;
  for (m = 0; (m < sizeof(channel_layouts) / sizeof(channel_layout_t)) && (response == 0); m++) {
    if (strcasecmp(str, channel_layouts[m].name) == 0) {
      response = channel_layouts[m].channel_layout;
    }
  }
  return response;
}

const char *av_channel_layout_name(uint64_t channel_layout) {
  const char *response = NULL;
  unsigned int m;
  for (m = 0; (m < sizeof(channel_layouts) / sizeof(channel_layout_t)) && (response == NULL); m++) {
    if (channel_layouts[m].channel_layout == channel_layout) {
      response = channel_layouts[m].name;
    }
  }
  return response;
}
*/

#endif

int main(int argc, char **argv) {
  // initialise debug messages stuff -- level 0, no elapsed time, relative time, file and line
  // debug_init(int level, int show_elapsed_time, int show_relative_time, int show_file_and_line)
  debug_init(0, 0, 1, 1, exit_request);
  memset(&config, 0, sizeof(config)); // also clears all strings, BTW
#if defined(CONFIG_MBEDTLS) && MBEDTLS_VERSION_MAJOR >= 4
  // Mbed TLS 4 does all hashing, encryption and RSA through PSA
  if (psa_crypto_init() != PSA_SUCCESS)
    die("can not initialise PSA Crypto!");
#endif
  /* Check if we are called with -V or --version parameter */
  if (argc >= 2 && ((strcmp(argv[1], "-V") == 0) || (strcmp(argv[1], "--version") == 0))) {
    print_version();
    exit(EXIT_SUCCESS);
  }

  // this is a bit weird, but necessary -- basename() may modify the argument passed in
  char *basec = strdup(argv[0]);
  char *bname = basename(basec);
  config.appName = strdup(bname);
  if (config.appName == NULL)
    die("can not allocate memory for the app name!");
  free(basec);

  strcpy(configuration_file_path, SYSCONFDIR);
  // strcat(configuration_file_path, "/shairport-sync"); // thinking about adding a special
  // shairport-sync directory
  strcat(configuration_file_path, "/");
  strcat(configuration_file_path, config.appName);
  strcat(configuration_file_path, ".conf");
  config.configfile = configuration_file_path;

#ifdef CONFIG_AIRPLAY_2
  config.get_plist_metadata = 1; // default to using AirPlay-2-type plist information
  config.lossless_mode = 1;
#if LIBAVCODEC_VERSION_INT < AV_VERSION_INT(53, 10, 0)
  avcodec_init();
#endif
#if LIBAVCODEC_VERSION_INT < AV_VERSION_INT(58, 9, 100)
  avcodec_register_all();
#endif
  if (debug_level() == 0)
    av_log_set_level(AV_LOG_ERROR);
  else
    av_log_set_level(AV_LOG_VERBOSE);
#endif

  /* Check if we are called with -h or --help parameter */
  if (argc >= 2 && ((strcmp(argv[1], "-h") == 0) || (strcmp(argv[1], "--help") == 0))) {
    usage(argv[0]);
    exit(EXIT_SUCCESS);
  }

  /*
    // Check if we are called with -log-to-syslog
    if (argc >= 2 && (strcmp(argv[1], "--log-to-syslog") == 0)) {
      log_to_syslog_select_is_first_command_line_argument = 1;
      log_to_syslog();
    } else {
      log_to_stderr();
    }
  */

  pid = getpid();
  config.log_fd = -1;

#ifdef CONFIG_LIBDAEMON
  daemon_set_verbosity(LOG_DEBUG);
#else
  setlogmask(LOG_UPTO(LOG_DEBUG));
  openlog(NULL, 0, LOG_DAEMON);
#endif

  config.service_type = APST_auto; // this may be changed by the settings...

  // get a device id -- the first non-local MAC address
  get_device_id((uint8_t *)&config.hw_addr, 6);

  // get the endianness
  union {
    uint32_t u32;
    uint8_t arr[4];
  } xn;

  xn.arr[0] = 0x44; /* Lowest-address byte */
  xn.arr[1] = 0x33;
  xn.arr[2] = 0x22;
  xn.arr[3] = 0x11; /* Highest-address byte */

  if (xn.u32 == 0x11223344)
    config.endianness = SS_LITTLE_ENDIAN;
  else if (xn.u32 == 0x33441122)
    config.endianness = SS_PDP_ENDIAN;
  else if (xn.u32 == 0x44332211)
    config.endianness = SS_BIG_ENDIAN;
  else
    die("Can not recognise the endianness of the processor.");

  // set non-zero / non-NULL default values here
  // but note that audio back ends also have a chance to set defaults

  // get the first output backend in the list and make it the default
  audio_output *first_backend = audio_get_output(NULL);
  if (first_backend == NULL) {
    die("No audio backend found! Check your build of Shairport Sync.");
  } else {
    strncpy(first_backend_name, first_backend->name, sizeof(first_backend_name) - 1);
    config.output_name = first_backend_name;
  }

  // config.statistics_requested = 0; // don't print stats in the log
  // config.userSuppliedLatency = 0; // zero means none supplied

  config.debugger_show_file_and_line =
      1; // by default, log the file and line of the originating message
  config.debugger_show_relative_time =
      1;               // by default, log the  time back to the previous debug message
  config.timeout = 60; // wait this number of seconds to wait for a dropped RTSP connection to come
                       // back before declaring it lost.
  config.buffer_start_fill = 220;

  config.resync_threshold = 0.050; // default
  config.tolerance = 0.002;

#ifdef CONFIG_SOXR
  config.packet_stuffing = ST_auto; // use soxr interpolation by default if support has been
                                    // included and if the CPU is fast enough
#else
  config.packet_stuffing = ST_vernier; // you need to explicitly ask for "basic" (ST_basic)
#endif

  // set_requested_connection_state_to_output(
  //     1); // we expect to be able to connect to the output device
  config.audio_backend_buffer_desired_length = 0.15; // seconds
  config.audio_decoded_buffer_desired_length = 0.75; // seconds
  config.udp_port_base = 6001;
  config.udp_port_range = 10;

  config.current_output_configuration = 0; // no output configuration selected...

  // config.output_format = SPS_FORMAT_S16_LE; // default
  config.output_rate_auto_requested = 1;   // default auto select format
  config.output_format_auto_requested = 1; // default auto select format

#ifdef CONFIG_HAMMERTON
  config.decoders_supported |= 1 << decoder_hammerton; // David Hammerton's decoder (deprecated)
  config.decoder_in_use = 1 << decoder_hammerton;
#endif
#ifdef CONFIG_APPLE_ALAC
  config.decoders_supported |= 1 << decoder_apple_alac; // Apple ALAC decoder (deprecated)
  config.decoder_in_use = 1 << decoder_apple_alac;      // If present, use this in preference
#endif
#ifdef CONFIG_FFMPEG
  config.decoders_supported |= 1 << decoder_ffmpeg_alac;
  config.decoder_in_use = 1 << decoder_ffmpeg_alac; // If present, use this in preference
#endif

  config.output_channel_mapping_enable = 1; // enabled by default
  config.output_channel_map_size = 0;       // use the device's channel map if it has one
  config.mixdown_enable = 1;                // enabled by default
  config.mixdown_channel_layout =
      0; // 0 means pick a mixdown based on the number of output channels

  // initialise random number generator

  r64init(0);

#ifdef CONFIG_LIBDAEMON

  /* Reset signal handlers */
  if (daemon_reset_sigs(-1) < 0) {
    daemon_log(LOG_ERR, "Failed to reset all signal handlers: %s", strerror(errno));
    return 1;
  }

  /* Unblock signals */
  if (daemon_unblock_sigs(-1) < 0) {
    daemon_log(LOG_ERR, "Failed to unblock all signals: %s", strerror(errno));
    return 1;
  }

  /* Set identification string for the daemon for both syslog and PID file */
  daemon_pid_file_ident = daemon_log_ident = daemon_ident_from_argv0(argv[0]);

  daemon_pid_file_proc = pid_file_proc;

#endif

  // Note that parse_options has side effects,
  // e.g. it will send "T" to NQPTP if it can't find the NQPTP shm interface.
  
  int audio_arg = parse_options(argc, argv);

  if (display_config_selected != 0) {
    display_config(argc, argv);
    if (argc == 2) {
      inform(">> Goodbye!");
      exit(EXIT_SUCCESS);
    }
  }

  /* Check if we are called with -k or --kill option */
  if (killOption != 0) {
#ifdef CONFIG_LIBDAEMON
    int ret;

    /* Kill daemon with SIGTERM */
    /* Check if the new function daemon_pid_file_kill_wait() is available, if it is, use it. */
    if ((ret = daemon_pid_file_kill_wait(SIGTERM, 5)) < 0) {
      if (errno == ENOENT)
        warn("Failed to kill the %s daemon. The PID file was not found.", config.appName);
      // daemon_log(LOG_WARNING, "Failed to kill %s daemon: PID file not found.", config.appName);
      else
        warn("Failed to kill the %s daemon. Error: \"%s\", errno %u.", config.appName,
             strerror(errno), errno);
      // daemon_log(LOG_WARNING, "Failed to kill %s daemon: \"%s\", errno %u.", config.appName,
      //            strerror(errno), errno);
    }
    return ret < 0 ? 1 : 0;
#else
    warn("%s was built without libdaemon, so it does not support the -k or --kill option.",
         config.appName);
    return 1;
#endif
  }

#ifdef CONFIG_SOXR
  soxr_register_exit_handler_early(); // must come before atexit(exit_function)
#endif
  debug(1, "adding the exit function");
  atexit(exit_function);

#ifdef CONFIG_LIBDAEMON
  /* If we are going to daemonise, check that the daemon is not running already.*/
  if ((config.daemonise) && ((pid = daemon_pid_file_is_running()) >= 0)) {
    warn("The %s daemon is already running with process ID (PID) %u.", config.appName, pid);
    // daemon_log(LOG_ERR, "The %s daemon is already running as PID %u", config.appName, pid);
    return 1;
  }

  /* here, daemonise with libdaemon */

  if (config.daemonise) {
    /* Prepare for return value passing from the initialization procedure of the daemon process */
    if (daemon_retval_init() < 0) {
      die("Failed to create pipe.");
    }

    /* Do the fork */
    if ((pid = daemon_fork()) < 0) {

      /* Exit on error */
      daemon_retval_done();
      return 1;

    } else if (pid) { /* The parent */
      int ret;

      /* Wait for 20 seconds for the return value passed from the daemon process */
      if ((ret = daemon_retval_wait(20)) < 0) {
        die("Could not receive return value from daemon process: %s", strerror(errno));
      }

      switch (ret) {
      case 0:
        break;
      case 1:
        warn("The %s daemon failed to launch: could not close open file descriptors after forking.",
             config.appName);
        break;
      case 2:
        warn("The %s daemon failed to launch: could not create PID file.", config.appName);
        break;
      case 3:
        warn("The %s daemon failed to launch: could not create or access PID directory.",
             config.appName);
        break;
      default:
        warn("The %s daemon failed to launch, error %i.", config.appName, ret);
      }
      return ret;
    } else { /* pid == 0 means we are the daemon */

      this_is_the_daemon_process = 1;
      /*
            if (log_to_default != 0) // if a specific logging mode has not been selected
              log_to_syslog();       // automatically send logs to the daemon_log
      */

      /* Close FDs */
      if (daemon_close_all(-1) < 0) {
        warn("Failed to close all file descriptors while daemonising. Error: %s", strerror(errno));
        /* Send the error condition to the parent process */
        daemon_retval_send(1);
        daemon_signal_done();
        return 0;
      }

      /* Create the PID file if required */
      if (config.daemonise_store_pid) {
        /* Create the PID directory if required -- we don't really care about the result */
        debug(1, "PID directory is \"%s\".", config.computed_piddir);
        int result = mkpath(config.computed_piddir, 0700);
        if ((result != 0) && (result != -EEXIST)) {
          // error creating or accessing the PID file directory
          warn("Failed to create the directory \"%s\" for the PID file. Error: %s.",
               config.computed_piddir, strerror(errno));
          daemon_retval_send(3);
          daemon_signal_done();
          return 0;
        }

        if (daemon_pid_file_create() < 0) {
          // daemon_log(LOG_ERR, "Could not create PID file (%s).", strerror(errno));
          warn("Failed to create the PID file. Error: %s.", strerror(errno));
          daemon_retval_send(2);
          daemon_signal_done();
          return 0;
        }
      }

      /* Send OK to parent process */
      daemon_retval_send(0);
    }
    /* end libdaemon stuff */
  }

#endif

  // Default the RTSP port only if the user did not set one (-p / general.port);
  // config.port is 0 when unset. Honouring an explicit port -- and advertising it,
  // since mdns_register passes config.port -- lets several AirPlay 2 instances share
  // one IP on distinct ports. (AirPlay 2 clients follow the SRV-advertised port,
  // verified on iOS; a port set for AirPlay 2 was previously ignored.)
#ifdef CONFIG_AIRPLAY_2
  if (config.port == 0)
    config.port = (config.service_type == APST_airplay2) ? 7000 : 5000;
#else
  if (config.port == 0)
    config.port = 5000;
#endif

#ifdef CONFIG_AIRPLAY_2
  if (config.service_type == APST_airplay2) {
    if (has_fltp_capable_aac_decoder() == 0) {
      die("Shairport Sync can not run on this system. Run \"shairport-sync -h\" for more "
          "information.");
    }
  }
  uint64_t apf = config.airplay_features;
  uint64_t apfh = config.airplay_features;
  apfh = apfh >> 32;
  uint32_t apf32 = apf;
  uint32_t apfh32 = apfh;
  if (config.service_type == APST_airplay2) {
    debug(1,
          "Startup in AirPlay 2 mode, with features 0x%" PRIx32 ",0x%" PRIx32 " on device \"%s\".",
          apf32, apfh32, config.airplay_device_id);
  } else {
    debug(1, "Startup in Classic AirPlay (aka \"AirPlay 1\") mode. (AirPlay2 build.)");
  }
#else
  debug(1, "Startup in Classic AirPlay (aka \"AirPlay 1\") mode.");
#endif

  // exit_init() creates a thread from which to manage exiting,
  // therefore it has to be called after any fork, such
  // as would happen if the libdaemon library is being used
  exit_init(); // initialise the exit handler to give us a clean safe exit on request

  // control-c (SIGINT) cleanly
  struct sigaction act;
  memset(&act, 0, sizeof(struct sigaction));
  act.sa_handler = intHandler;
  sigaction(SIGINT, &act, NULL);

  // terminate (SIGTERM)
  struct sigaction act2;
  memset(&act2, 0, sizeof(struct sigaction));
  act2.sa_handler = termHandler;
  sigaction(SIGTERM, &act2, NULL);

  // stop a pipe signal from killing the program
  signal(SIGPIPE, SIG_IGN);

  // install a zombie process reaper
  // see: http://www.microhowto.info/howto/reap_zombie_processes_using_a_sigchld_handler.html
  struct sigaction sa;
  sa.sa_handler = &handle_sigchld;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
  if (sigaction(SIGCHLD, &sa, 0) == -1) {
    perror(0);
    exit(1);
  }

  // make sure the program can create files that group and world can read
  umask(S_IWGRP | S_IWOTH);

  /* print out version */

  char *version_dbs = get_version_string();
  if (version_dbs) {
    debug(1, "Version String: \"%s\"", version_dbs);
    free(version_dbs);
  } else {
    debug(1, "Can't print the version information!");
  }

  // print command line

  if (argc != 0) {
    char result[1024];
    char *obfp = result;
    int i;
    for (i = 0; i < argc - 1; i++) {
      snprintf(obfp, strlen(argv[i]) + 2, "%s ", argv[i]);
      obfp += strlen(argv[i]) + 1;
    }
    snprintf(obfp, strlen(argv[i]) + 1, "%s", argv[i]);
    obfp += strlen(argv[i]);
    *obfp = 0;
    debug(1, "Command Line: \"%s\".", result);
  }

#ifdef CONFIG_AIRPLAY_2
  if (sodium_init() < 0) {
    debug(1, "Can't initialise libsodium!");
  } else {
    debug(2, "libsodium initialised.");
  }

  // this code is based on
  // https://www.gnupg.org/documentation/manuals/gcrypt/Initializing-the-library.html

  /* Version check should be the very first call because it
    makes sure that important subsystems are initialized.
    #define NEED_LIBGCRYPT_VERSION to the minimum required version. */

#define NEED_LIBGCRYPT_VERSION "1.5.4"

  if (!gcry_check_version(NEED_LIBGCRYPT_VERSION)) {
    die("libgcrypt is too old (need %s, have %s).", NEED_LIBGCRYPT_VERSION,
        gcry_check_version(NULL));
  }

  /* Disable secure memory.  */
  gcry_control(GCRYCTL_DISABLE_SECMEM, 0);

  /* ... If required, other initialization goes here.  */

  /* Tell Libgcrypt that initialization has completed. */
  gcry_control(GCRYCTL_INITIALIZATION_FINISHED, 0);

  debug(2, "libgcrypt initialised.");

#endif

  debug(2, "Log Verbosity is %d.", debug_level());

  config.output = audio_get_output(config.output_name);
  if (!config.output) {
    die("the audio backend selected: \"%s\" is not supported. Either it is invalid, or support has "
        "not been included in this build of Shairport Sync.",
        config.output_name == NULL ? "<unspecified>" : config.output_name);
  }
  debug(1, "audio backend is \"%s\".", config.output_name);
  config.output->init(argc - audio_arg, argv + audio_arg);

#ifdef CONFIG_FFMPEG
  if (debug_level() <= 1) // keep FFmpeg stuff quiet unless verbosity is 2 or more
    av_log_set_level(AV_LOG_QUIET);

#if LIBAVUTIL_VERSION_MAJOR >= 57

  // default multichannel on
  {
    AVChannelLayout default_layout =
        AV_CHANNEL_LAYOUT_7POINT1; // big fat macro to initialise the default layout
    config.eight_channel_layout = default_layout.u.mask;
  }
  {
    AVChannelLayout default_layout =
        AV_CHANNEL_LAYOUT_5POINT1; // big fat macro to initialise the default layout
    config.six_channel_layout = default_layout.u.mask;
  }

  const char *str;

  if ((config.cfg != NULL) &&
      (config_lookup_string(config.cfg, "general.eight_channel_mode", &str))) {
    if ((strcasecmp(str, "off") == 0) || (strcasecmp(str, "no") == 0)) {
      config.eight_channel_layout = 0; // 0 on initialisation
    } else if ((strcasecmp(str, "on") == 0) || (strcasecmp(str, "yes") == 0)) {
      // AVChannelLayout default_layout =
      //     AV_CHANNEL_LAYOUT_7POINT1; // big fat macro to initialise the default layout
      // config.eight_channel_layout = default_layout.u.mask;
    } else {
      AVChannelLayout channel_layout;
      if (av_channel_layout_from_string(&channel_layout, str) == 0) {
        if (channel_layout.nb_channels == 8) {
          config.eight_channel_layout = channel_layout.u.mask;
        } else {
          warn("the eight_channel_mode setting \"%s\" is a %u-channel layout. If a channel layout "
               "is "
               "given, it must be an 8-channel layout. eight_channel_mode is set to \"off\".",
               str, channel_layout.nb_channels);
        }
        av_channel_layout_uninit(&channel_layout);
      } else {
        warn("the eight_channel_mode setting \"%s\" is not recognised -- it should be \"off\" or "
             "\"on\" or an eight-channel FFmpeg channel layout, e.g. \"7.1\". "
             "eight_channel_mode is set to \"off\".",
             str);
      }
    }
  }

  if ((config.cfg != NULL) &&
      (config_lookup_string(config.cfg, "general.six_channel_mode", &str))) {
    if ((strcasecmp(str, "off") == 0) || (strcasecmp(str, "no") == 0)) {
      config.six_channel_layout = 0; // 0 on initialisation
    } else if ((strcasecmp(str, "on") == 0) || (strcasecmp(str, "yes") == 0)) {
      // AVChannelLayout default_layout =
      //     AV_CHANNEL_LAYOUT_5POINT1; // big fat macro to initialise the default layout
      // config.six_channel_layout = default_layout.u.mask;
    } else {
      AVChannelLayout channel_layout;
      if (av_channel_layout_from_string(&channel_layout, str) == 0) {
        if (channel_layout.nb_channels == 6) {
          config.six_channel_layout = channel_layout.u.mask;
        } else {
          warn("the six_channel_mode setting \"%s\" is a %u-channel layout. If a channel layout is "
               "given, it must be a 6-channel layout. six_channel_mode is set to \"off\".",
               str, channel_layout.nb_channels);
        }
        av_channel_layout_uninit(&channel_layout);
      } else {
        warn("the six_channel_mode setting \"%s\" is not recognised -- it should be \"off\" or "
             "\"on\" or a six-channel FFmpeg channel layout, e.g. \"5.1\". "
             "six_channel_mode is set to \"off\".",
             str);
      }
    }
  }

  if ((config.cfg != NULL) &&
      (config_lookup_non_empty_string(config.cfg, "general.mixdown", &str))) {
    if ((strcasecmp(str, "off") == 0) || (strcasecmp(str, "no") == 0)) {
      config.mixdown_enable = 0; // 0 on initialisation
      debug(1, "mixdown disabled.");
    } else if (strcasecmp(str, "auto") == 0) {
      config.mixdown_enable = 1;
      config.mixdown_channel_layout = 0; // 0 means auto
      debug(1, "mixdown target: auto.");
    } else {
      AVChannelLayout channel_layout;
      if (av_channel_layout_from_string(&channel_layout, str) == 0) {
        config.mixdown_enable = 1;
        config.mixdown_channel_layout = channel_layout.u.mask;
        av_channel_layout_uninit(&channel_layout);
        debug(1, "mixdown target: \"%s\".", str);
      } else {
        warn("the mixdown setting \"%s\" is not recognised -- it should be \"off\" or \"auto\" or "
             "an "
             "FFmpeg channel layout, e.g. \"stereo\". the mixdown is set to \"auto\".",
             str);
        config.mixdown_enable = 1;
        config.mixdown_channel_layout = 0; // 0 means auto
      }
    }
  }
#else

  // default on
  config.eight_channel_layout = AV_CH_LAYOUT_7POINT1;
  config.six_channel_layout = AV_CH_LAYOUT_5POINT1;

  const char *str;

  if ((config.cfg != NULL) &&
      (config_lookup_non_empty_string(config.cfg, "general.eight_channel_mode", &str))) {
    if ((strcasecmp(str, "off") == 0) || (strcasecmp(str, "no") == 0)) {
      config.eight_channel_layout = 0; // 0 on initialisation
    } else if ((strcasecmp(str, "on") == 0) || (strcasecmp(str, "yes") == 0)) {
      // config.eight_channel_layout = AV_CH_LAYOUT_7POINT1;
    } else if (av_get_channel_layout(str) != 0) {
      if (av_get_channel_layout_nb_channels(av_get_channel_layout(str)) == 8) {
        config.eight_channel_layout = av_get_channel_layout(str);
      } else {
        warn("the eight_channel_mode setting \"%s\" is a %u channel layout. If a channel layout is "
             "given, it must be an 8-channel layout. eight_channel_mode is set to \"off\".",
             str, av_get_channel_layout_nb_channels(av_get_channel_layout(str)));
      }
    } else {
      warn("the eight_channel_mode setting \"%s\" is not recognised -- it should be \"off\" or "
           "\"on\" or an 8-channel FFmpeg channel layout, e.g. \"7.1\". "
           "eight_channel_mode is set to \"off\".",
           str);
    }
  }

  if ((config.cfg != NULL) &&
      (config_lookup_non_empty_string(config.cfg, "general.six_channel_mode", &str))) {
    if ((strcasecmp(str, "off") == 0) || (strcasecmp(str, "no") == 0)) {
      config.six_channel_layout = 0; // 0 on initialisation
    } else if ((strcasecmp(str, "on") == 0) || (strcasecmp(str, "yes") == 0)) {
      // config.six_channel_layout = AV_CH_LAYOUT_5POINT1;
    } else if (av_get_channel_layout(str) != 0) {
      if (av_get_channel_layout_nb_channels(av_get_channel_layout(str)) == 6) {
        config.six_channel_layout = av_get_channel_layout(str);
      } else {
        warn("the six_channel_mode setting \"%s\" is a %u channel layout. If a channel layout is "
             "given, it must be a 6-channel layout. six_channel_mode is set to \"off\".",
             str, av_get_channel_layout_nb_channels(av_get_channel_layout(str)));
      }
    } else {
      warn("the six_channel_mode setting \"%s\" is not recognised -- it should be \"off\" or "
           "\"on\" or a 6-channel FFmpeg channel layout, e.g. \"5.1\". "
           "six_channel_mode is set to \"off\".",
           str);
    }
  }

  if ((config.cfg != NULL) &&
      (config_lookup_non_empty_string(config.cfg, "general.mixdown", &str))) {
    if ((strcasecmp(str, "off") == 0) || (strcasecmp(str, "no") == 0)) {
      config.mixdown_enable = 0; // 0 on initialisation
    } else if (strcasecmp(str, "auto") == 0) {
      config.mixdown_enable = 1;
      config.mixdown_channel_layout = 0; // 0 means auto
    } else if (av_get_channel_layout(str) != 0) {
      config.mixdown_enable = 1;
      config.mixdown_channel_layout = av_get_channel_layout(str);
    } else {
      warn("the mixdown setting \"%s\" is not recognised -- it should be \"off\" or \"auto\" or an "
           "FFmpeg channel layout, e.g. \"stereo\". the mixdown is set to \"auto\".",
           str);
      config.mixdown_enable = 1;
      config.mixdown_channel_layout = 0; // 0 means auto
    }
  }
#endif

  if (config.cfg != NULL) {
    config_setting_t *output_channel_mapping_setting =
        config_lookup(config.cfg, "general.output_channel_mapping");
    if (output_channel_mapping_setting != NULL) {
      const char *sstr = config_setting_get_string(output_channel_mapping_setting);
      if (sstr != NULL) { // definitely a string
        if (strcasecmp(sstr, "auto") == 0) {
          config.output_channel_mapping_enable = 1; // this is the default anyway
          config.output_channel_map_size = 0;       // use the device's channel map
          debug(1, "device output channel map chosen");
        } else if ((strcasecmp(sstr, "off") == 0) || (strcasecmp(sstr, "no") == 0)) {
          config.output_channel_mapping_enable = 0; // no mapping
        } else {
          warn("the output_channel_mapping setting \"%s\" is not recognised -- it should be "
               "\"auto\", \"off\" or a "
               "bracketed comma-separated list of short channel names, e.g. (\"FL\", \"FR\", "
               "\"LFE\");",
               sstr);
        }
      } else {
        int i = 0;
        for (i = 0; i < config_setting_length(output_channel_mapping_setting); i++) {
          // is a list or array, so okay
          const char *channel_id =
              config_setting_get_string_elem(output_channel_mapping_setting, i);
          if (channel_id != NULL) { // definitely a string
            int found = 0;
            if (strcmp(channel_id, "--") == 0) {
              found = 1;
            } else {
#if LIBAVUTIL_VERSION_MAJOR >= 57
#define BUFFER_SIZE 32
              char buffer[BUFFER_SIZE];
              enum AVChannel channel_index;
              for (channel_index = AV_CHAN_NONE;
                   ((channel_index < AV_CHAN_BOTTOM_FRONT_RIGHT) && (found == 0));
                   channel_index++) {
                found = av_channel_name(buffer, BUFFER_SIZE, channel_index);
                if (found > 0) {
                  found = ((av_channel_name(buffer, BUFFER_SIZE, channel_index) > 0) &&
                           (strcmp(channel_id, buffer) == 0));
                } else {
                  found = 0;
                }
              }
#else
              uint64_t channel_index;
              for (channel_index = 0; ((channel_index < 64) && (found == 0)); channel_index++) {
                found =
                    ((av_get_channel_name((uint64_t)1 << channel_index) != NULL) &&
                     (strcmp(channel_id, av_get_channel_name((uint64_t)1 << channel_index)) == 0));
              }
#endif
            }
            if (found != 0) {
              config.output_channel_map[i] = xstrdup(channel_id);
              debug(2, "output channel %d is \"%s\".", i, config.output_channel_map[i]);
            } else {

              warn("during channel mapping, \"%s\" was not recognised as a channel name -- as a "
                   "result, output channel %d will be silent.",
                   channel_id, i);
              config.output_channel_map[i] = xstrdup("--");
            }
            config.output_channel_map_size++;
          }
        }
        if (config.output_channel_map_size == 0)
          warn("the output_channel_mapping setting was empty. No output channel mapping will be "
               "done.");
        else
          config.output_channel_mapping_enable = 1;
      }
    }
  }

#endif

  switch (config.endianness) {
  case SS_LITTLE_ENDIAN:
    debug(2, "The processor is running little-endian.");
    break;
  case SS_BIG_ENDIAN:
    debug(2, "The processor is running big-endian.");
    break;
  case SS_PDP_ENDIAN:
    debug(2, "The processor is running pdp-endian.");
    break;
  }

  /* Mess around with the latency options */
  // Basically, we expect the source to set the latency and add a fixed offset of 11025 frames to
  // it, which sounds right
  // If this latency is outside the max and min latensies that may be set by the source, clamp it to
  // fit.

  // If they specify a non-standard latency, we suggest the user to use the
  // audio_backend_latency_offset instead.

  if (config.userSuppliedLatency) {
    inform("The fixed latency setting is deprecated, as Shairport Sync gets the correct "
           "latency automatically from the source.");
    inform("Use the audio_backend_latency_offset_in_seconds setting "
           "instead to compensate for timing issues.");
    if ((config.userSuppliedLatency != 0) &&
        ((config.userSuppliedLatency < 4410) ||
         (config.userSuppliedLatency > BUFFER_FRAMES * 352 - 22050)))
      die("An out-of-range fixed latency has been specified. It must be between 4410 and %d (at "
          "44100 frames per second).",
          BUFFER_FRAMES * 352 - 22050);
  }
  const int option_print_level = 1;
  /* Print out options */
  debug(option_print_level, "disable_resend_requests is %s.",
        config.disable_resend_requests ? "on" : "off");
  debug(option_print_level,
        "diagnostic_drop_packet_fraction is %f. A value of 0.0 means no packets will be dropped "
        "deliberately.",
        config.diagnostic_drop_packet_fraction);
  debug(option_print_level, "statistics_requester status is %d.", config.statistics_requested);
#if CONFIG_LIBDAEMON
  debug(option_print_level, "daemon status is %d.", config.daemonise);
  debug(option_print_level, "daemon pid file path is \"%s\".", pid_file_proc());
#endif
  debug(option_print_level, "rtsp listening port is %d.", config.port);
  debug(option_print_level, "udp base port is %d.", config.udp_port_base);
  debug(option_print_level, "udp port range is %d.", config.udp_port_range);
  debug(option_print_level, "player name is \"%s\".", config.service_name);
  debug(option_print_level, "run_this_before_play_begins action is \"%s\".",
        strnull(config.cmd_start));
  debug(option_print_level, "run_this_after_play_ends action is \"%s\".", strnull(config.cmd_stop));
  debug(option_print_level, "wait-cmd status is %d.", config.cmd_blocking);
  debug(option_print_level, "run_this_before_play_begins may return output is %d.",
        config.cmd_start_returns_output);
  debug(option_print_level, "run_this_if_an_unfixable_error_is_detected action is \"%s\".",
        strnull(config.cmd_unfixable));
  debug(option_print_level, "run_this_before_entering_active_state action is  \"%s\".",
        strnull(config.cmd_active_start));
  debug(option_print_level, "run_this_after_exiting_active_state action is  \"%s\".",
        strnull(config.cmd_active_stop));
  debug(option_print_level, "active_state_timeout is  %f seconds.", config.active_state_timeout);
  debug(option_print_level, "mdns backend \"%s\".", strnull(config.mdns_name));
  debug(2, "userSuppliedLatency is %d.", config.userSuppliedLatency);
  debug(option_print_level, "interpolation setting is \"%s\".",
        config.packet_stuffing == ST_basic     ? "basic"
        : config.packet_stuffing == ST_vernier ? "vernier"
        : config.packet_stuffing == ST_soxr    ? "soxr"
                                               : "auto");
  debug(option_print_level, "interpolation soxr_delay_threshold is %d.",
        config.soxr_delay_threshold);
  debug(option_print_level, "resync time is %f seconds.", config.resync_threshold);
  debug(option_print_level, "allow a classic AirPlay session to be interrupted: \"%s\".",
        config.allow_session_interruption == 0 ? "no" : "yes");
  debug(option_print_level, "busy timeout time is %d.", config.timeout);
  debug(option_print_level, "drift tolerance is %f seconds.", config.tolerance);
  debug(option_print_level, "password is \"%s\".", strnull(config.password));
  debug(option_print_level, "default airplay volume is: %.6f.", config.default_airplay_volume);
  debug(option_print_level, "ignore_volume_control is %d.", config.ignore_volume_control);
  if (config.volume_max_db_set)
    debug(option_print_level, "volume_max_db is %d.", config.volume_max_db);
  else
    debug(option_print_level, "volume_max_db is not set");
  debug(option_print_level,
        "volume range in dB (zero means use the range specified by the mixer): %u.",
        config.volume_range_db);
  debug(option_print_level,
        "volume_range_combined_hardware_priority (1 means hardware mixer attenuation is used "
        "first) is %d.",
        config.volume_range_hw_priority);
  debug(option_print_level,
        "playback_mode is %d (0-stereo, 1-mono, 1-reverse_stereo, 2-both_left, 3-both_right).",
        config.playback_mode);
  debug(option_print_level, "disable_synchronization is %d.", config.no_sync);
  debug(option_print_level, "use_mmap_if_available is %d.", config.no_mmap ? 0 : 1);
  debug(option_print_level, "output_format automatic selection is %sabled.",
        config.output_format_auto_requested ? "en" : "dis");
  // if (config.output_format_auto_requested == 0)
  //   debug(option_print_level, "output_format is \"%s\".",
  //         sps_format_description_string(config.current_output_configuration->format));
  debug(option_print_level, "output_rate automatic selection is %sabled.",
        config.output_rate_auto_requested ? "en" : "dis");
  // if (config.output_rate_auto_requested == 0)
  //   debug(option_print_level, "output_rate is %d.", config.current_output_configuration->rate);
  debug(option_print_level, "audio backend desired buffer length is %f seconds.",
        config.audio_backend_buffer_desired_length);
  debug(option_print_level,
        "audio_backend_buffer_interpolation_threshold_in_seconds is %f seconds.",
        config.audio_backend_buffer_interpolation_threshold_in_seconds);
  debug(option_print_level, "audio backend latency offset is %f seconds.",
        config.audio_backend_latency_offset);
  if (config.audio_backend_silent_lead_in_time_auto == 1)
    debug(option_print_level, "audio backend silence lead-in time is \"auto\".");
  else
    debug(option_print_level, "audio backend silence lead-in time is %f seconds.",
          config.audio_backend_silent_lead_in_time);
  debug(option_print_level, "zeroconf regtype is \"%s\".", config.regtype);
  debug(option_print_level,
        "decoders_supported bit field is %d (1 == hammerton, 2 == apple, 4 == ffmpeg).",
        config.decoders_supported);
  debug(option_print_level, "decoder_in_use is %d.", config.decoder_in_use);
  debug(option_print_level, "alsa_use_hardware_mute is %d.", config.alsa_use_hardware_mute);
  if (config.interface)
    debug(option_print_level, "mdns service interface \"%s\" requested.", config.interface);
  else
    debug(option_print_level, "no special mdns service interface was requested.");
  char *realConfigPath = realpath(config.configfile, NULL);
  if (realConfigPath) {
    debug(option_print_level, "configuration file name \"%s\" resolves to \"%s\".",
          config.configfile, realConfigPath);
    free(realConfigPath);
  } else {
    debug(option_print_level, "configuration file name \"%s\" can not be resolved.",
          config.configfile);
  }
#ifdef CONFIG_METADATA
  debug(option_print_level, "metadata enabled is %d.", config.metadata_enabled);
  if (config.metadata_enabled != 0) {
    debug(option_print_level, "metadata pipename is \"%s\".", config.metadata_pipename);
    debug(option_print_level, "metadata socket address is \"%s\" port %d.", config.metadata_sockaddr,
          config.metadata_sockport);
    debug(option_print_level, "metadata socket packet size is \"%zd\".",
          config.metadata_sockmsglength);
    debug(option_print_level, "get-coverart is %d.", config.get_coverart);
  }
#endif
#ifdef CONFIG_MQTT
  debug(option_print_level, "mqtt is %sabled.", config.mqtt_enabled ? "en" : "dis");
  if (config.mqtt_enabled != 0) {  
    debug(option_print_level, "mqtt hostname is %s, port is %d.", config.mqtt_hostname,
          config.mqtt_port);
    debug(option_print_level, "mqtt topic is %s.", config.mqtt_topic);
    debug(option_print_level, "mqtt will%s publish raw metadata.",
          config.mqtt_publish_raw ? "" : " not");
    debug(option_print_level, "mqtt will%s publish parsed metadata.",
          config.mqtt_publish_parsed ? "" : " not");
    debug(option_print_level, "mqtt will%s publish cover Art.",
          config.mqtt_publish_cover ? "" : " not");
    debug(option_print_level, "mqtt will%s set retain flag.",
          config.mqtt_publish_retain ? "" : " not");
    debug(option_print_level, "mqtt remote control is %sabled.",
          config.mqtt_enable_remote ? "en" : "dis");
    debug(option_print_level, "mqtt autodiscovery is %sabled.",
          config.mqtt_enable_autodiscovery ? "en" : "dis");
  }
#endif

#ifdef CONFIG_CONVOLUTION
  debug(option_print_level, "convolution_enabled is %s.",
        config.convolution_enabled != 0 ? "true" : "false");
  if (config.convolution_enabled != 0) {    
    debug(option_print_level, "convolution maximum length is %f seconds.",
          config.convolution_max_length_in_seconds);
    debug(option_print_level, "convolution gain is %f", config.convolution_gain);
    int convolution_ir_files_status = sanity_check_ir_files(
        option_print_level, config.convolution_ir_files, config.convolution_ir_file_count);
    if (convolution_ir_files_status != 0) { // if non zero, it's the index of the errant file + 1
      debug(option_print_level, "convolution impulse response file \"%s\" %s",
            config.convolution_ir_files[convolution_ir_files_status - 1].filename, sf_strerror(NULL));
      warn("Error accessing the convolution impulse response file \"%s\". %s",
           config.convolution_ir_files[convolution_ir_files_status - 1].filename, sf_strerror(NULL));
    }
  }
#endif
  debug(option_print_level, "loudness_enabled is %s.",
        config.loudness_enabled != 0 ? "true" : "false");
  if (config.loudness_enabled != 0) {    
    debug(option_print_level, "loudness reference level is %f", config.loudness_reference_volume_db);
  }

#ifdef CONFIG_SOXR

  {
    int oldState;
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &oldState); // make this un-cancellable
    soxr_time_check_thread = malloc(sizeof(pthread_t));
    if (soxr_time_check_thread != NULL) {
      if (named_pthread_create(soxr_time_check_thread, NULL, &soxr_time_check, NULL,
                               "soxr_checker") != 0) {
        debug(1, "couldn't start the soxr_checker");
        free(soxr_time_check_thread); // so nothing tries to cancel or join it
        soxr_time_check_thread = NULL;
      }
    } else {
      debug(1, "couldn't get memory to start the soxr_checker");
    }
    pthread_setcancelstate(oldState, NULL); // make this un-cancellable
  }

#endif

#ifdef CONFIG_FFMPEG
  debug(2, "LIBAVUTIL_VERSION_MAJOR is %d", LIBAVUTIL_VERSION_MAJOR);

#if LIBAVUTIL_VERSION_MAJOR >= 57
  unsigned int cc;
  for (cc = 1; cc <= 8; cc++) {
    AVChannelLayout output_channel_layout;
    av_channel_layout_default(&output_channel_layout, cc);
    char chLayoutDescription[1024];
    int sts = av_channel_layout_describe(&output_channel_layout, chLayoutDescription,
                                         sizeof(chLayoutDescription));
    if (sts >= 0) {
      int idx;
      char channel_map[1024];
      channel_map[0] = '\0';
      for (idx = 0; idx < output_channel_layout.nb_channels; idx++) {
        enum AVChannel av = av_channel_layout_channel_from_index(&output_channel_layout, idx);
        char chName[64];
        int cts = av_channel_name(chName, sizeof(chName), av);
        if (cts >= 0) {
          if (idx != 0)
            strncat(channel_map, " ", sizeof(channel_map) - 1);
          strncat(channel_map, chName, sizeof(channel_map) - 1 - strlen(channel_map));
          debug(4, "Channel %d: \"%s\"", idx, chName);
        } else {
          debug(1, "Insufficient space for the name of channel %d.", idx);
        }
      }
      if (cc == 1) {
        debug(2, "Default layout for one channel: \"%s\", channel map: \"%s\".",
              chLayoutDescription, channel_map);
      } else {
        debug(2, "Default layout for %u channels: \"%s\", channel map: \"%s\".", cc,
              chLayoutDescription, channel_map);
      }
    } else {
      debug(1, "Insufficient space for the description of the default layout for %u channels.", cc);
    }
    av_channel_layout_uninit(&output_channel_layout);
  }
#endif

#endif

  // In AirPlay 2 mode, the AP1 prefix is the same as the device ID less the colons
  // and has already been calculated.

  // In AirPlay 1 mode, the AP1 prefix is calculated by hashing the service name.

#ifdef CONFIG_AIRPLAY_2
  if (config.service_type != APST_airplay2) {
#endif
    uint8_t ap_md5[16];
    // debug(1, "size of hw_addr is %u.", sizeof(config.hw_addr));
#ifdef CONFIG_OPENSSL
    EVP_MD_CTX *mdctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(mdctx, EVP_md5(), NULL);
    EVP_DigestUpdate(mdctx, config.service_name, strlen(config.service_name));
    EVP_DigestUpdate(mdctx, config.hw_addr, sizeof(config.hw_addr));
    unsigned int md5_digest_len = EVP_MD_size(EVP_md5());
    EVP_DigestFinal_ex(mdctx, ap_md5, &md5_digest_len);
    EVP_MD_CTX_free(mdctx);
#endif

#ifdef CONFIG_MBEDTLS
#if MBEDTLS_VERSION_MAJOR >= 4
    psa_hash_operation_t tctx = PSA_HASH_OPERATION_INIT;
    size_t ap_md5_len;
    psa_hash_setup(&tctx, PSA_ALG_MD5);
    psa_hash_update(&tctx, (const uint8_t *)config.service_name, strlen(config.service_name));
    psa_hash_update(&tctx, (const uint8_t *)config.hw_addr, sizeof(config.hw_addr));
    psa_hash_finish(&tctx, ap_md5, sizeof(ap_md5), &ap_md5_len);
#elif MBEDTLS_VERSION_MINOR >= 7
    mbedtls_md5_context tctx;
    mbedtls_md5_init(&tctx);
    mbedtls_md5_starts_ret(&tctx);
    mbedtls_md5_update_ret(&tctx, (unsigned char *)config.service_name,
                           strlen(config.service_name));
    mbedtls_md5_update_ret(&tctx, (unsigned char *)config.hw_addr, sizeof(config.hw_addr));
    mbedtls_md5_finish_ret(&tctx, ap_md5);
    mbedtls_md5_free(&tctx);
#else
    mbedtls_md5_context tctx;
    mbedtls_md5_init(&tctx);
    mbedtls_md5_starts(&tctx);
    mbedtls_md5_update(&tctx, (unsigned char *)config.service_name, strlen(config.service_name));
    mbedtls_md5_update(&tctx, (unsigned char *)config.hw_addr, sizeof(config.hw_addr));
    mbedtls_md5_finish(&tctx, ap_md5);
    mbedtls_md5_free(&tctx);
#endif
#endif

#ifdef CONFIG_POLARSSL
    md5_context tctx;
    md5_starts(&tctx);
    md5_update(&tctx, (unsigned char *)config.service_name, strlen(config.service_name));
    md5_update(&tctx, (unsigned char *)config.hw_addr, sizeof(config.hw_addr));
    md5_finish(&tctx, ap_md5);
#endif
    memcpy(config.ap1_prefix, ap_md5, sizeof(config.ap1_prefix));

#ifdef CONFIG_AIRPLAY_2
  }
#endif

#ifdef CONFIG_METADATA
  metadata_init(); // create the metadata pipe if necessary
#endif

#ifdef CONFIG_METADATA_HUB
  // debug(1, "Initialising metadata hub");
  metadata_hub_init();
#endif

#ifdef CONFIG_DACP_CLIENT
  // debug(1, "Requesting DACP Monitor");
  dacp_monitor_start();
#endif

#ifdef CONFIG_MQTT
  if (config.mqtt_enabled) {
    initialise_mqtt();
  }
#endif

#if defined(CONFIG_DBUS_INTERFACE) || defined(CONFIG_MPRIS_INTERFACE)
  glib_worker_thread = g_thread_new("glib worker", glib_worker_thread_function, NULL);
#endif

#ifdef CONFIG_METADATA
  send_ssnc_metadata('svna', config.service_name, strlen(config.service_name), 1);
#endif

#ifdef CONFIG_CONVOLUTION
  convolver_pool_init(config.convolution_threads, 8); // 8 channels
#endif

  mdns_init(); // initialise the mdns registry
  activity_monitor_start();
  debug(4, "create an RTSP listener");
  // note: the Avahi Threaded Poll thread will be named after whatever name you use here too, so
  // you'll see two threads named "listener" or whatever...
  if (named_pthread_create(&rtsp_listener_thread, NULL, &rtsp_listen_loop, NULL, "listener") != 0)
    die("could not create the rtsp_listen_loop thread.");
  atexit(exit_rtsp_listener);

  // wait forever...
  while (1) {
    usleep(1000000);
  }
  return 0;
}
