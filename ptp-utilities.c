/*
 * This file is part of Shairport Sync.
 * Copyright (c) Mike Brady 2020--2025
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

#include "definitions.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#ifdef COMPILE_FOR_FREEBSD
#include <netinet/in.h>
#endif
#include <netdb.h>
#include <sys/socket.h>
#include <sys/types.h>
#define __STDC_FORMAT_MACROS
#include "common.h"
#include "ptp-utilities.h"
#include "utilities/network_utilities.h"
#include <inttypes.h>
#include <poll.h>
#include <sys/un.h>
#include <unistd.h>

int shm_fd;
void *mapped_addr = NULL;

// ---------------------------------------------------------------------------------------------
// The control connection to NQPTP.
//
// NQPTP accepts connections at a Unix-domain socket (see nqptp-shm-structures.h).
// The messages are the ones that were once sent as datagrams to the UDP control port. The
// connection is made when it's first needed and closed by ptp_shm_interface_close(). NQPTP sees
// the connection close however it happens, including if this process dies, and removes the
// shared memory interface. The descriptor is close-on-exec, so it is not passed to programs
// started from here. There is no other way to control NQPTP: if the connection can't be made,
// NQPTP is not running, or an obsolete NQPTP that doesn't offer the socket is running.
//
// Callers may be cancelled, so cancellation is disabled while this code holds control_mutex.

typedef enum {
  control_ok,            // connected
  control_unavailable,   // no socket, or no usable reply
  control_in_use         // NQPTP says another process already has this interface name
} control_result;

static pthread_mutex_t control_mutex = PTHREAD_MUTEX_INITIALIZER;
static int control_fd = -1;       // the connection, or -1
static int already_reported = 0;  // 1 once a failure to connect has been reported

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

// wait for a descriptor, up to a number of milliseconds. Returns 1 if ready, 0 if not.
static int control_wait(int fd, short events, int timeout_ms) {
  uint64_t deadline = get_absolute_time_in_ns() + (uint64_t)timeout_ms * 1000000;
  for (;;) {
    uint64_t now = get_absolute_time_in_ns();
    int remaining = (now < deadline) ? (int)((deadline - now) / 1000000) + 1 : 0;
    struct pollfd p = {.fd = fd, .events = events, .revents = 0};
    int r = poll(&p, 1, remaining);
    if (r > 0)
      return 1;
    if ((r == 0) || (errno != EINTR))
      return 0;
  }
}

// send a whole line without ever blocking
static int control_send_line(int fd, const char *line) {
  size_t length = strlen(line);
  ssize_t n = send(fd, line, length, MSG_NOSIGNAL | MSG_DONTWAIT);
  return ((n >= 0) && ((size_t)n == length)) ? 0 : -1;
}

static void control_drop_connection_locked(void) {
  if (control_fd != -1) {
    close(control_fd);
    control_fd = -1;
  }
}

// Make a connection and say HELLO. The descriptor is non-blocking and close-on-exec.
static control_result control_open_connection_locked(void) {
  const char *name = config.nqptp_shared_memory_interface_name;
  if ((name == NULL) || (name[0] == '\0'))
    return control_unavailable;
  struct sockaddr_un address;
  memset(&address, 0, sizeof(address));
  address.sun_family = AF_UNIX;
  if (strlen(NQPTP_CONTROL_SOCKET_PATH) >= sizeof(address.sun_path))
    return control_unavailable;
  strcpy(address.sun_path, NQPTP_CONTROL_SOCKET_PATH);

  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd == -1)
    return control_unavailable;
  int flags = fcntl(fd, F_GETFD);
  if ((flags == -1) || (fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == -1)) {
    close(fd);
    return control_unavailable;
  }
  flags = fcntl(fd, F_GETFL);
  if ((flags == -1) || (fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1)) {
    close(fd);
    return control_unavailable;
  }
#ifdef SO_NOSIGPIPE
  int yes = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
  if (connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
    // ENOENT or ECONNREFUSED: not offered or not running. EAGAIN: NQPTP's queue is full.
    // This can be called repeatedly, so say it at the normal level only the first time.
    debug(already_reported ? 3 : 1,
          "Can't connect to the NQPTP control socket \"%s\": %s. Either the NQPTP service is not "
          "running, or an obsolete version of NQPTP, which does not offer this socket, is running.",
          NQPTP_CONTROL_SOCKET_PATH, strerror(errno));
    already_reported = 1;
    close(fd);
    return control_unavailable;
  }

  char hello[NQPTP_CONTROL_LINE_MAX];
  snprintf(hello, sizeof(hello), "HELLO %d %s\n", NQPTP_CONTROL_PROTOCOL_VERSION, name);
  if (control_send_line(fd, hello) != 0) {
    close(fd);
    return control_unavailable;
  }

  // wait up to a second for the one-line reply
  char reply[128];
  size_t used = 0;
  char *eol = NULL;
  uint64_t deadline = get_absolute_time_in_ns() + 1000000000L;
  while ((eol == NULL) && (used < sizeof(reply) - 1)) {
    uint64_t now = get_absolute_time_in_ns();
    if ((now >= deadline) || (control_wait(fd, POLLIN, (int)((deadline - now) / 1000000) + 1) == 0))
      break;
    ssize_t n = recv(fd, reply + used, sizeof(reply) - 1 - used, 0);
    if (n == 0)
      break;
    if (n < 0) {
      if ((errno == EAGAIN) || (errno == EINTR))
        continue;
      break;
    }
    used += (size_t)n;
    eol = memchr(reply, '\n', used);
  }
  if (eol == NULL) {
    debug(1, "NQPTP did not reply to HELLO.");
    close(fd);
    return control_unavailable;
  }
  *eol = '\0';
  if (strncmp(reply, "OK ", 3) == 0) {
    int protocol_version = 0;
    int smi_version = 0;
    if ((sscanf(reply, "OK %d smi%d", &protocol_version, &smi_version) != 2) ||
        (smi_version != NQPTP_SHM_STRUCTURES_VERSION)) {
      debug(1,
            "NQPTP's interface version (\"%s\") does not match this program's (smi%d). One of "
            "them is out of date.",
            reply, NQPTP_SHM_STRUCTURES_VERSION);
      close(fd);
      return control_unavailable;
    }
    debug(3, "NQPTP says: \"%s\".", reply);
    already_reported = 0;
    control_fd = fd;
    return control_ok;
  }
  close(fd);
  if (strcmp(reply, "ERR in-use") == 0) {
    debug(1, "NQPTP says that the shared memory interface name \"%s\" is already in use.", name);
    return control_in_use;
  }
  debug(1, "NQPTP replied to HELLO with \"%s\".", reply);
  return control_unavailable;
}

// make sure there's a connection if one can be had
static control_result control_ensure_connection_locked(void) {
  if (control_fd != -1)
    return control_ok;
  return control_open_connection_locked();
}

// ---------------------------------------------------------------------------------------------

// returns a copy of the shared memory data from the nqptp
// shared memory interface, so long as it's open.
int get_nqptp_data(struct shm_structure *nqptp_data) {
  // uint64_t tn = get_absolute_time_in_ns(); // if interested in timing the function...
  struct shm_structure local_nqptp_data;
  int response = -1; // presume the worst. Fix it on success

  // We need to ensure that when we read the record, we are not reading it while it is partly
  // updated and therefore inconsistent. To achieve this, we do the following:

  // We ensure that the secondary record is written by NQPTP _strictly after_
  // all writes to the main record are complete.

  // Here we read two copies of the entire record, the second
  // _strictly after_ all reads from the first are complete.

  // (Strict write and read ordering is ensured using the __sync_synchronize() construct.)

  // We then compare the main record in the first read to the
  // secondary record in the second read.

  // If they are equal, we can be sure we have not read a record that has been
  // made inconsistent by an interrupted update.

  if ((mapped_addr != MAP_FAILED) && (mapped_addr != NULL)) {
    int loop_count = 1;
    do {
      __sync_synchronize();
      memcpy(nqptp_data, (char *)mapped_addr, sizeof(struct shm_structure));
      __sync_synchronize();
      // read again strictly after a full read -- this is to read the secondary strictly after the
      // primary
      memcpy(&local_nqptp_data, (char *)mapped_addr, sizeof(struct shm_structure));
      // check that the main and secondary data sets match
      if (memcmp(&nqptp_data->main, &local_nqptp_data.secondary, sizeof(shm_structure_set)) != 0) {
        usleep(2); // microseconds
        loop_count++;
      }
    } while (
        (memcmp(&nqptp_data->main, &local_nqptp_data.secondary, sizeof(shm_structure_set)) != 0) &&
        (loop_count < 10));
    if (loop_count == 10) {
      debug(1, "get_nqptp_data -- main and secondary records don't match after %d attempts!",
            loop_count);
      response = -1;
    } else {
      response = 0;
    }
  } else {
    if (mapped_addr == NULL)
      debug(1, "get_nqptp_data failed because the mapped_addr is NULL");
    else if (mapped_addr == MAP_FAILED)
      debug(1, "get_nqptp_data failed because the mapped_addr is MAP_FAILED");
    else
      debug(1, "get_nqptp_data failed");
  }
  // int64_t et = get_absolute_time_in_ns() - tn;
  // debug(1, "get_nqptp_data time: %.3f microseconds.", 0.001 * et);
  return response;
}

int ptp_get_clock_version() {
  int response = 0; // no version number information available
  struct shm_structure nqptp_data;
  if (get_nqptp_data(&nqptp_data) == 0) {
    response = nqptp_data.version;
  }
  return response;
}

int ptp_get_clock_info(uint64_t *actual_clock_id, uint64_t *time_of_sample,
                      uint64_t *raw_offset,
                      int64_t *clock_change_offset,
                      uint64_t *mastership_start_time) {
  int response = clock_ok;
  if (actual_clock_id != NULL)
    *actual_clock_id = 0;
  if (raw_offset != NULL)
    *raw_offset = 0;
  if (time_of_sample != NULL)
    *time_of_sample = 0;
  if (mastership_start_time != NULL)
    *mastership_start_time = 0;
  //  if (ptp_shm_interface_open() == 0) {
  struct shm_structure nqptp_data;
  if (get_nqptp_data(&nqptp_data) == 0) {
    if (nqptp_data.version == NQPTP_SHM_STRUCTURES_VERSION) {
      // assuming a clock id can not be zero
      if (nqptp_data.main.master_clock_id != 0) {
        if (actual_clock_id != NULL)
          *actual_clock_id = nqptp_data.main.master_clock_id;
        if (time_of_sample != NULL)
          *time_of_sample = nqptp_data.main.local_time;
        if (raw_offset != NULL)
          *raw_offset = nqptp_data.main.local_to_master_time_offset;
        if (clock_change_offset != NULL)
          *clock_change_offset = nqptp_data.main.clock_change_offset;
        if (mastership_start_time != NULL)
          *mastership_start_time = nqptp_data.main.master_clock_start_time;
      } else {
        response = clock_no_master;
      }
    } else {
      // the version can not be zero. If zero is returned here, it means that the shared memory is
      // not yet initialised, so not availalbe
      if (nqptp_data.version == 0)
        response = clock_service_unavailable;
      else
        response = clock_version_mismatch;
    }
  } else {
    response = clock_data_unavailable;
  }
  return response;
}

static int ptp_shm_interface_map() {
  int response = 0;
  debug(3, "ptp_shm_interface_open with mapped_addr = %" PRIuPTR "", (uintptr_t)mapped_addr);
  if ((mapped_addr == NULL) || (mapped_addr == MAP_FAILED)) {
    response = -1;
    if (mapped_addr == NULL)
      debug(3, "ptp_shm_interface_open is NULL");
    if (mapped_addr == MAP_FAILED)
      debug(3, "ptp_shm_interface_open is MAP_FAILED");

    if (strcmp(config.nqptp_shared_memory_interface_name, "") != 0) {
      response = 0;
      int shared_memory_file_descriptor =
          shm_open(config.nqptp_shared_memory_interface_name, O_RDONLY, 0);
      if (shared_memory_file_descriptor >= 0) {
        mapped_addr =
            // needs to be PROT_READ | PROT_WRITE to allow the mapped memory to be writable for the
            // mutex to lock and unlock
            mmap(NULL, sizeof(struct shm_structure), PROT_READ, MAP_SHARED,
                 shared_memory_file_descriptor, 0);
        if (mapped_addr == MAP_FAILED) {
          response = -1;
        }
        if (close(shared_memory_file_descriptor) == -1) {
          response = -1;
        }
      } else {
        response = -1;
      }
    } else {
      debug(1, "No config.nqptp_shared_memory_interface_name");
    }
    if (response == 0)
      debug(3, "ptp_shm_interface_open -- success!");
    else
      debug(3, "ptp_shm_interface_open -- fail!");
  } else {
    debug(3, "ptp_shm_interface_open -- already open!");
  }
  return response;
}

// Open the NQPTP shared memory interface. If NQPTP is offering the control socket, the
// connection is made first, which asks NQPTP to create the interface.
int ptp_shm_interface_open() {
  int old_state;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_state);
  if ((mapped_addr == NULL) || (mapped_addr == MAP_FAILED)) {
    pthread_mutex_lock(&control_mutex);
    control_result result = control_ensure_connection_locked();
    pthread_mutex_unlock(&control_mutex);
    if (result == control_unavailable) {
      // NQPTP is not there, so whatever shared memory is left over is not to be trusted
      pthread_setcancelstate(old_state, NULL);
      errno = ENOENT;
      return -1;
    }
  }
  int response = ptp_shm_interface_map();
  int saved_errno = errno;
  pthread_setcancelstate(old_state, NULL);
  errno = saved_errno;
  return response;
}

int ptp_shm_interface_close() {
  // end the control connection, if there is one. NQPTP sees it close and removes the interface.
  int old_state;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_state);
  pthread_mutex_lock(&control_mutex);
  control_drop_connection_locked();
  pthread_mutex_unlock(&control_mutex);
  pthread_setcancelstate(old_state, NULL);

  int response = -1;
  if ((mapped_addr != MAP_FAILED) && (mapped_addr != NULL)) {
    debug(2, "ptp_shm_interface_close");
    response = munmap(mapped_addr, sizeof(struct shm_structure));
    if (response != 0)
      debug(1, "error unmapping shared memory.");
  }
  mapped_addr = NULL;
  return response;
}

// Send a message to NQPTP: "T [ip ...]", "B", "E" or "P".
// It goes down the control connection, which is made if necessary. If the connection has broken,
// e.g. because NQPTP restarted, one new connection is tried. If that fails, the message is dropped.
void ptp_send_control_message_string(const char *msg) {
  if ((msg == NULL) || (msg[0] == '\0'))
    return;
  int old_state;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old_state);
  debug(4, "Send control message to NQPTP: \"%s\"", msg);

  // A "T" message that is too long is cut down to its first address,
  // which is preceded by the clock identity, if there is one.
  char line[NQPTP_CONTROL_LINE_MAX];
  int line_length = snprintf(line, sizeof(line), "%s\n", msg);
  if ((msg[0] == 'T') && (strlen(msg) >= sizeof(line) - 1) && (msg[1] == ' ')) {
    const char *end_of_clock_id = strchr(msg + 2, ' ');
    const char *end_of_first_address = (end_of_clock_id != NULL) ? strchr(end_of_clock_id + 1, ' ') : NULL;
    if (end_of_first_address != NULL)
      line_length = snprintf(line, sizeof(line), "%.*s\n", (int)(end_of_first_address - msg), msg);
  }
  int sent_or_not_wanted = 0;
  if ((line_length > 0) && ((size_t)line_length < sizeof(line)) && (strchr(msg, '\n') == NULL)) {
    pthread_mutex_lock(&control_mutex);
    int attempts;
    for (attempts = 0; attempts < 2; attempts++) {
      control_result result = control_ensure_connection_locked();
      if (result == control_in_use) {
        sent_or_not_wanted = 1; // another process has this name, so the message isn't for NQPTP
        break;
      }
      if (result != control_ok)
        break;
      if (control_send_line(control_fd, line) == 0) {
        sent_or_not_wanted = 1;
        break;
      }
      if ((errno == EAGAIN) || (errno == EWOULDBLOCK) || (errno == EINTR)) {
        // NQPTP is not keeping up. The connection is fine, so keep it and drop this message.
        debug(1, "NQPTP is not reading its control connection. A message has been dropped.");
        sent_or_not_wanted = 1;
        break;
      }
      debug(2, "Can not send to NQPTP on the control connection: %s. Closing it.", strerror(errno));
      control_drop_connection_locked(); // and try once more with a new one
    }
    pthread_mutex_unlock(&control_mutex);
  }
  if (sent_or_not_wanted == 0)
    debug(1, "The message \"%s\" could not be sent to NQPTP.", msg);
  pthread_setcancelstate(old_state, NULL);
}
