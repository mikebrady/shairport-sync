/*
 * RTSP Message Utilities. This file is part of Shairport Sync.
 * Copyright (c) Mike Brady 2026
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

#include "rtsp_message_utilities.h"
#include "../common.h"
#include "../rtsp.h"
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef CONFIG_AIRPLAY_2
#include <plist/plist.h>
#endif

// every time we want to retain or release a reference count, lock it with this
// if a reference count is read as zero, it means the it's being deallocated.
static pthread_mutex_t reference_counter_lock = PTHREAD_MUTEX_INITIALIZER;
static int msg_indexes = 1;

void msg_retain(rtsp_message *msg) {
  int rc = pthread_mutex_lock(&reference_counter_lock);
  if (rc)
    debug(1, "Error %d locking reference counter lock", rc);
  if (msg > (rtsp_message *)0x00010000) {
    msg->referenceCount++;
    debug(4, "msg_free increment reference counter message %d to %d.", msg->index_number,
          msg->referenceCount);
    // debug(1,"msg_retain -- item %d reference count %d.", msg->index_number, msg->referenceCount);
    rc = pthread_mutex_unlock(&reference_counter_lock);
    if (rc)
      debug(1, "Error %d unlocking reference counter lock", rc);
  } else {
    debug(1, "invalid rtsp_message pointer 0x%" PRIxPTR " passed to retain", (uintptr_t)msg);
  }
}

rtsp_message *msg_init(void) {
  // no thread cancellation points here
  int rc = pthread_mutex_lock(&reference_counter_lock);
  if (rc)
    debug(1, "Error %d locking reference counter lock", rc);

  rtsp_message *msg = malloc(sizeof(rtsp_message));
  if (msg) {
    memset(msg, 0, sizeof(rtsp_message));
    msg->referenceCount = 1; // from now on, any access to this must be protected with the lock
    msg->index_number = msg_indexes++;
    debug(4, "msg_init message %d", msg->index_number);
  } else {
    die("msg_init -- can not allocate memory for rtsp_message %d.", msg_indexes);
  }
  // debug(1,"msg_init -- create item %d.", msg->index_number);

  rc = pthread_mutex_unlock(&reference_counter_lock);
  if (rc)
    debug(1, "Error %d unlocking reference counter lock", rc);

  return msg;
}

int msg_add_header(rtsp_message *msg, char *name, char *value) {
  if (msg->nheaders >= sizeof(msg->name) / sizeof(char *)) {
    warn("too many headers?!");
    return 1;
  }

  msg->name[msg->nheaders] = xstrdup(name);
  msg->value[msg->nheaders] = xstrdup(value);
  msg->nheaders++;

  return 0;
}

char *msg_get_header(rtsp_message *msg, char *name) {
  unsigned int i;
  for (i = 0; i < msg->nheaders; i++)
    if (!strcasecmp(msg->name[i], name))
      return msg->value[i];
  return NULL;
}

void _debug_print_msg_headers(rtsp_conn_info *conn, const char *filename, const int linenumber,
                              int level, rtsp_message *msg) {
  unsigned int i;
  if (conn != NULL) {
    if (msg->respcode != 0)
      _debug(filename, linenumber, level, "Connection: %d,  Response Code: %d.",
             conn->connection_number, msg->respcode);
    for (i = 0; i < msg->nheaders; i++) {
      _debug(filename, linenumber, level, "Connection: %d,  Type: \"%s\", content: \"%s\"",
             conn->connection_number, msg->name[i], msg->value[i]);
    }
  } else {
    if (msg->respcode != 0)
      _debug(filename, linenumber, level, "  Response Code: %d.", msg->respcode);
    for (i = 0; i < msg->nheaders; i++) {
      _debug(filename, linenumber, level, "  Type: \"%s\", content: \"%s\"", msg->name[i],
             msg->value[i]);
    }
  }
}

void msg_free(rtsp_message **msgh) {
  pthread_mutex_lock(&reference_counter_lock);
  if (*msgh > (rtsp_message *)0x00010000) {
    rtsp_message *msg = *msgh;
    msg->referenceCount--;
    if (msg->referenceCount)
      debug(4, "msg_free decrement reference counter message %d to %d", msg->index_number,
            msg->referenceCount);
    if (msg->referenceCount == 0) {
      unsigned int i;
      for (i = 0; i < msg->nheaders; i++) {
        free(msg->name[i]);
        free(msg->value[i]);
      }
      if (msg->content)
        free(msg->content);
      // debug(1,"msg_free item %d -- free.",msg->index_number);
      uintptr_t index = (msg->index_number) & 0xFFFF;
      if (index == 0)
        index = 0x10000; // ensure it doesn't fold to zero.
      *msgh =
          (rtsp_message *)(index); // put a version of the index number of the freed message in here
      debug(4, "msg_free freed message %d", msg->index_number);
      free(msg);
    } else {
      // debug(1,"msg_free item %d -- decrement reference to
      // %d.",msg->index_number,msg->referenceCount);
    }
  } else if (*msgh != NULL) {
    debug(1,
          "msg_free: error attempting to free an allocated but already-freed rtsp_message, number "
          "%" PRIxPTR ".",
          (uintptr_t)*msgh);
  }
  pthread_mutex_unlock(&reference_counter_lock);
}

// The largest RTSP request content that will be accepted. This is a local limit, not one set by
// the protocol; it's well above the largest content seen (e.g. cover art).
#define RTSP_REQUEST_CONTENT_LIMIT (32L * 1024L * 1024L)

int msg_handle_line(rtsp_message **pmsg, char *line) {
  rtsp_message *msg = *pmsg;

  if (!msg) {
    msg = msg_init();
    *pmsg = msg;
    char *sp, *p;
    sp = NULL; // this is to quieten a compiler warning

    debug(4, "RTSP/HTTP Message Received: \"%s\".", line);

    p = strtok_r(line, " ", &sp);
    if (!p)
      goto fail;
    strncpy(msg->method, p, sizeof(msg->method) - 1);

    p = strtok_r(NULL, " ", &sp);
    if (!p)
      goto fail;
    strncpy(msg->path, p, sizeof(msg->path) - 1);

    p = strtok_r(NULL, " ", &sp);
    if (!p)
      goto fail;
    if ((strcmp(p, "RTSP/1.0") != 0) && (strcmp(p, "HTTP/1.1") != 0)) {
      debug(1, "Problem with Message: \"%s\"", p);
      goto fail;
    }

    return -1;
  }

  if (strlen(line)) {
    char *p;
    p = strstr(line, ": ");
    if (!p) {
      warn("bad header: >>%s<<", line);
      goto fail;
    }
    *p = 0;
    p += 2;
    msg_add_header(msg, line, p);
    debug(4, "    %s: %s.", line, p);
    return -1;
  } else {
    char *cl = msg_get_header(msg, "Content-Length");
    if (cl) {
      // the length comes from the client: accept only a plain, non-negative number of sensible
      // size, so a bad one is answered with "400 Bad Request" instead of waiting for content
      // that will never arrive
      char *end = NULL;
      errno = 0;
      long length = strtol(cl, &end, 10);
      while ((end != NULL) && ((*end == ' ') || (*end == '\t')))
        end++;
      if ((errno != 0) || (end == cl) || (end == NULL) || (*end != '\0') || (*cl == '-') ||
          (*cl == '+') || (length < 0) || (length > RTSP_REQUEST_CONTENT_LIMIT)) {
        debug(1, "invalid Content-Length: \"%s\".", cl);
        goto fail;
      }
      return (int)length;
    } else
      return 0;
  }

fail:
  debug(1, "msg_handle_line fail");
  msg_free(pmsg);
  *pmsg = NULL;
  return 0;
}

#ifdef CONFIG_AIRPLAY_2

int rtsp_message_contains_plist(rtsp_message *message) {
  int reply = 0; // assume there is no plist in the message
  if ((message->contentlength >= strlen("bplist00")) &&
      (strstr(message->content, "bplist00") == message->content))
    reply = 1;
  return reply;
}

int msg_set_plist_content(rtsp_conn_info *conn, rtsp_message *message, plist_t plist) {
  char *bplist = NULL;
  uint32_t bplist_length = 0;
  // older versions of libplist return nothing from plist_to_bin, so check what it produced
  plist_to_bin(plist, &bplist, &bplist_length);
  if ((bplist == NULL) || (bplist_length == 0)) {
    debug_conn(1, conn, "could not encode a binary plist for an RTSP message.");
    free(bplist);
    return -1;
  }
  free(message->content); // there shouldn't be any, but don't leak it if there is
  message->content = bplist;
  message->contentlength = bplist_length;
  msg_add_header(message, "Content-Type", "application/x-apple-binary-plist");
  return 0;
}

plist_t plist_from_rtsp_content(rtsp_message *message) {
  plist_t the_plist = NULL;
  if (rtsp_message_contains_plist(message)) {
    plist_from_memory(message->content, message->contentlength, &the_plist);
  }
  return the_plist;
}

char *plist_as_xml_text(plist_t the_plist) {
  // caller must free the returned character buffer
  // convert it to xml format
  uint32_t size;
  char *plist_out = NULL;
  plist_to_xml(the_plist, &plist_out, &size);

  // put it into a NUL-terminated string
  char *reply = malloc(size + 1);
  if (reply) {
    memcpy(reply, plist_out, size);
    reply[size] = '\0';
  }
  if (plist_out)
    free(plist_out);
  return reply;
}

// caller must free the returned character buffer
char *rtsp_plist_content(rtsp_message *message) {
  char *reply = NULL;
  // first, check if it has binary plist content
  if (rtsp_message_contains_plist(message))
    reply = plist_as_xml_text(plist_from_rtsp_content(message));
  return reply;
}

#endif

void _debug_log_rtsp_message(rtsp_conn_info *conn, const char *filename, const int linenumber,
                             int level, char *prompt, rtsp_message *message) {
  if (level > debug_level())
    return;
  if ((prompt) && (*prompt != '\0')) { // okay to pass NULL or an empty list...
    if (conn != NULL)
      _debug(filename, linenumber, level, "%s: %s", get_connection_description(conn), prompt);
    else
      _debug(filename, linenumber, level, "%s", prompt);
  }
  _debug_print_msg_headers(conn, filename, linenumber, level, message);
#ifdef CONFIG_AIRPLAY_2
  char *plist_content = rtsp_plist_content(message);
  if (plist_content) {
    _debug(filename, linenumber, level, "  Content length: %u. Content Plist (as XML):\n--\n%s--",
           message->contentlength, plist_content);
    free(plist_content);
  } else
#endif
  {
    _debug(filename, linenumber, level, "  Content length: %u.", message->contentlength);
    if (message->contentlength > 0) {
      _debug_print_buffer(filename, linenumber, level, message->content, message->contentlength);
    }
  }
}

#ifdef CONFIG_AIRPLAY_2
void decodeAndLogPlist(int level, plist_t plist_to_log) {
  if (plist_to_log != NULL) {
    char *plist_as_string = plist_as_xml_text(plist_to_log);
    if (plist_as_string != NULL) {
      debug(level, "--\n%s\n--\n", plist_as_string);
      free(plist_as_string);
    }
  }
}
#endif

// Returns a short description of a connection for use in debug() messages, e.g.
//   Connection 12 (PTP, non-stream setup complete, "Mike's iPhone")
// It gives the connection number, the type of the connection (PTP, NTP, RC, Classic or Unknown),
// the connection's setup state and, if they are known, the name of the client or, failing that,
// the client's IP address.
// The returned string must not be free'd. It lives in storage that belongs to the calling thread
// (POSIX thread-specific data), so it is safe to use from any thread, and it can be used up to
// CONN_DESCRIPTION_SLOTS times in a single call before an earlier result is overwritten,
// e.g. debug(1, "%s preempts %s.", ...(a), ...(b)).
// Thread cancellation is disabled while the description is being made, so the function can not be
// cancelled part-way through, whether or not any of the library calls it makes is a cancellation
// point in the C library in use.
// The client name is read from the connection without locking, so a thread should describe its
// own connection, or one that it knows will not be torn down while it does so.
#define CONN_DESCRIPTION_SLOTS 4
#define CONN_DESCRIPTION_LENGTH 256
#define CONN_DESCRIPTION_MAX_NAME_LENGTH 100

typedef struct {
  char descriptions[CONN_DESCRIPTION_SLOTS][CONN_DESCRIPTION_LENGTH];
  unsigned int next_slot;
} conn_description_buffers;

static pthread_key_t conn_description_key;
static pthread_once_t conn_description_key_once = PTHREAD_ONCE_INIT;

static void conn_description_make_key(void) {
  pthread_key_create(&conn_description_key, free); // each thread's buffers are free'd when it exits
}

#ifdef CONFIG_AIRPLAY_2
// ap2_client_name can be replaced by the connection's own thread while other threads describe the
// connection, so every change, and every read from another thread, holds ap2_client_name_lock.
// Nothing else is locked while it's held. No cancellation points are reached while it's held.
void set_ap2_client_name(rtsp_conn_info *conn, char *name) {
  pthread_mutex_lock(&conn->ap2_client_name_lock);
  char *old_name = conn->ap2_client_name;
  conn->ap2_client_name = name;
  pthread_mutex_unlock(&conn->ap2_client_name_lock);
  free(old_name);
}

char *copy_ap2_client_name(rtsp_conn_info *conn, char *buf, size_t buf_size) {
  char *response = NULL;
  if ((buf != NULL) && (buf_size > 0)) {
    pthread_mutex_lock(&conn->ap2_client_name_lock);
    if (conn->ap2_client_name != NULL) {
      snprintf(buf, buf_size, "%s", conn->ap2_client_name);
      response = buf;
    }
    pthread_mutex_unlock(&conn->ap2_client_name_lock);
  }
  return response;
}

#endif
static const char *build_connection_description(rtsp_conn_info *conn) {
  pthread_once(&conn_description_key_once, conn_description_make_key);
  conn_description_buffers *buffers = pthread_getspecific(conn_description_key);
  if (buffers == NULL) {
    buffers = calloc(1, sizeof(conn_description_buffers));
    if (buffers == NULL)
      return "Connection (no memory for the description)";
    if (pthread_setspecific(conn_description_key, buffers) != 0) {
      free(buffers);
      return "Connection (could not store the description)";
    }
  }
  char *description = buffers->descriptions[buffers->next_slot];
  buffers->next_slot = (buffers->next_slot + 1) % CONN_DESCRIPTION_SLOTS;

  if (conn == NULL) {
    snprintf(description, CONN_DESCRIPTION_LENGTH, "Connection (none)");
    return description;
  }

  const char *type;
  switch (conn->airplay_stream_category) {
  case ptp_stream:
    type = "PTP";
    break;
  case ntp_stream:
    type = "NTP";
    break;
  case remote_control_stream:
    type = "RC";
    break;
  case classic_airplay_stream:
    type = "Classic";
    break;
  default:
    type = "Unknown";
    break;
  }

  const char *state;
  switch (conn->connection_state) {
  case connection_setup_awaiting_initialisation:
    state = "awaiting initialisation";
    break;
  case connection_setup_awaiting_stream_setup:
    state = "non-stream setup complete";
    break;
  case connection_setup_awaiting_stream_teardown:
    state = "stream setup complete";
    break;
  case connection_classic_setup_done:
    state = "classic setup done";
    break;
  default:
    state = "unknown state";
    break;
  }

  // the client's name, if we have it, truncated if need be at a UTF-8 character boundary
  const char *name = NULL;
#ifdef CONFIG_AIRPLAY_2
  // hold the lock until the name has been copied into the description
  pthread_mutex_lock(&conn->ap2_client_name_lock);
  if ((conn->ap2_client_name != NULL) && (conn->ap2_client_name[0] != '\0'))
    name = conn->ap2_client_name;
#endif
  size_t name_length = 0;
  if (name != NULL) {
    name_length = strnlen(name, CONN_DESCRIPTION_MAX_NAME_LENGTH);
    if (name_length == CONN_DESCRIPTION_MAX_NAME_LENGTH)
      while ((name_length > 0) && ((((unsigned char)name[name_length]) & 0xC0) == 0x80))
        name_length--;
  }

  if (name != NULL)
    snprintf(description, CONN_DESCRIPTION_LENGTH, "Connection %d (%s, %s, \"%.*s\")",
             conn->connection_number, type, state, (int)name_length, name);
  else if (conn->client_ip_string[0] != '\0')
    snprintf(description, CONN_DESCRIPTION_LENGTH, "Connection %d (%s, %s, from %s)",
             conn->connection_number, type, state, conn->client_ip_string);
  else
    snprintf(description, CONN_DESCRIPTION_LENGTH, "Connection %d (%s, %s)",
             conn->connection_number, type, state);
#ifdef CONFIG_AIRPLAY_2
  pthread_mutex_unlock(&conn->ap2_client_name_lock);
#endif
  return description;
}

const char *get_connection_description(rtsp_conn_info *conn) {
  int previous_cancel_state;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &previous_cancel_state);
  const char *description = build_connection_description(conn);
  pthread_setcancelstate(previous_cancel_state, NULL);
  return description;
}

void _debug_conn(const char *filename, const int linenumber, int level, rtsp_conn_info *conn,
                 const char *format, ...) {
  if (level > debug_level())
    return; // the message won't be output, so don't build anything
  // don't let the thread be cancelled while the message is in the heap
  int previous_cancel_state;
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &previous_cancel_state);
  va_list args;
  va_start(args, format);
  va_list args_copy;
  va_copy(args_copy, args);
  int message_length = vsnprintf(NULL, 0, format, args_copy);
  va_end(args_copy);
  char *message = NULL;
  if (message_length >= 0) {
    message = malloc((size_t)message_length + 1);
    if (message != NULL)
      vsnprintf(message, (size_t)message_length + 1, format, args);
  }
  va_end(args);
  if (message != NULL) {
    _debug(filename, linenumber, level, "%s: %s", get_connection_description(conn), message);
    free(message);
  } else {
    _debug(filename, linenumber, level, "%s: (the debug message could not be formatted)",
           get_connection_description(conn));
  }
  pthread_setcancelstate(previous_cancel_state, NULL);
}
