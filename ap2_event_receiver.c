/*
 * Apple AirPlay 2 Event Receiver. This file is part of Shairport Sync.
 * Copyright (c) Mike Brady 2014--2026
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

#include "ap2_event_receiver.h"
#include "common.h"
#include "player.h"
#include "utilities/network_utilities.h"
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include "utilities/rtsp_message_utilities.h"
#include "utilities/structured_buffer.h"

#ifdef CONFIG_METADATA
#include "metadata/core.h"
#endif

#ifdef CONFIG_MRP_RELAY
#include "mrp/mrp_relay.h"
// how long to wait after the RECORD before asking the source for a session, in tenths of a second
#define SESSION_CREATE_DELAY_AFTER_RECORD_DS 40
#endif

// will return -1 if there is an error, the port is not open or the response is not a valid
// successful RTSP response, 0 if the port was closed and a positive number if okay
ssize_t ap2_event_port_send_message(rtsp_conn_info *conn, char *data, size_t data_length) {
  ssize_t result = -1; // assume a problem
  pthread_mutex_lock(&conn->event_sender_mutex);
  pthread_cleanup_push(mutex_unlock, &conn->event_sender_mutex);
  // the descriptor is zero before the channel is opened and -1 after it has been closed
  if (conn->event_channel_fd > 0) {
    result = write_encrypted(conn->event_channel_fd, &conn->ap2_pairing_context.event_cipher_bundle,
                             data, data_length);
    if ((result != -1) && ((size_t)result == data_length)) {
      debug(3, "Connection %d: Packet of %zu bytes successfully written on the Event Port.",
            conn->connection_number, result);
      uint8_t packet[4096 + 1];
      result =
          read_encrypted(conn, conn->event_channel_fd, &conn->ap2_pairing_context.event_cipher_bundle,
                         packet, sizeof(packet) - 1);
      debug(3, "Connection %d: Packet of %zu bytes successfully read on the Event Port.",
            conn->connection_number, result);
      if (result > 0) {
        packet[result] = '\0';
        debug(3, "Connection %d: Packet Received on Event Port with contents: \n--\n%s\n--\n",
              conn->connection_number, packet);

        if ((result < 12) ||
            (((strncmp((char *)packet, "RTSP/1.0 ", 9) != 0) &&
              (strncmp((char *)packet, "RTSP/1.1 ", 9) != 0))) ||
            (packet[9] < '0') || (packet[9] > '9') || (packet[10] < '0') || (packet[10] > '9') ||
            (packet[11] < '0') || (packet[11] > '9') ||
            ((packet[12] != ' ') && (packet[12] != '\r') && (packet[12] != '\n') &&
             (packet[12] != '\0'))) {
          debug(1, "Connection %d: invalid RTSP response from the Event Port.",
                conn->connection_number);
          result = -1;
        } else {
          unsigned int response_code = ((unsigned int)(packet[9] - '0') * 100) +
                                       ((unsigned int)(packet[10] - '0') * 10) +
                                       (unsigned int)(packet[11] - '0');

          if ((response_code < 200) || (response_code >= 300)) {
            debug(1, "Connection %d: Event Port returned RTSP status %u.", conn->connection_number,
                  response_code);
            // show what the controller said, to help find out why it refused the message
            char reply_text[301];
            size_t reply_length = (size_t)result < sizeof(reply_text) - 1 ? (size_t)result
                                                                          : sizeof(reply_text) - 1;
            memcpy(reply_text, packet, reply_length);
            reply_text[reply_length] = '\0';
            for (size_t k = 0; k < reply_length; k++)
              if (reply_text[k] == '\r' || reply_text[k] == '\n')
                reply_text[k] = '|';
            debug(1, "Connection %d: the reply was \"%s\".", conn->connection_number, reply_text);
            result = -1;
          }
        }
      } else {
        debug(2, "Connection %d: Event Port connection closed by client", conn->connection_number);
      }
    } else {
      result = -1; // this covers a situation where the result is positive but not the same as the
                   // data_length
    }
  } else {
    debug(1, "Connection %d: attempt to send a command to the event port over a closed socket",
          conn->connection_number);
  }
  pthread_cleanup_pop(1); // unlock the mutex
  return result;
}

ssize_t ap2_event_port_post_command(rtsp_conn_info *conn, plist_t command) {
  return ap2_event_port_post_command_stream(conn, command, 0);
}

ssize_t ap2_event_port_post_command_stream(rtsp_conn_info *conn, plist_t command, int stream_id) {
  ssize_t result = 0;
  decodeAndLogPlist(3, command);
  char *plistString = NULL;
  uint32_t plistStringLength = 0;
  plist_to_bin(command, &plistString, &plistStringLength);
  if (plistString != NULL) {
    // size the buffer to suit the message: a fixed-size buffer silently drops a large plist
    // (e.g. one carrying artwork), leaving a header that promises a body that never arrives
    structured_buffer *sbuf = sbuf_new((size_t)plistStringLength + 1024);
    if (sbuf != NULL) {
      pthread_cleanup_push(sbuf_cleanup, sbuf);
      sbuf_printf(sbuf, "POST /command RTSP/1.0\r\nContent-Length: %u\r\n", plistStringLength);
      if (stream_id != 0)
        sbuf_printf(sbuf, "X-Apple-StreamID: %d\r\n", stream_id);
      sbuf_printf(sbuf, "Content-Type: application/x-apple-binary-plist\r\n\r\n");
      if (sbuf_append(sbuf, plistString, plistStringLength) == 0) {
        char *b = 0;
        size_t l = 0;
        sbuf_buf_and_length(sbuf, &b, &l);
        result = ap2_event_port_send_message(conn, b, l);
        debug(3, "Connection %d: POST /command sent on the event port. Result is %zd.",
              conn->connection_number, result);
      } else {
        result = -1; // never send a header without its body
      }
      pthread_cleanup_pop(1); // delete the structured buffer
    } else {
      result = -1;
    }
    free(plistString); // should be plist_to_bin_free, but it's not defined in older libraries
  }
  return result;
}

ssize_t ap2_event_send_update_info(rtsp_conn_info *conn) {
  // sends the updateInfo plist on the event port
  ssize_t result = -1;
  plist_t value_plist = generateInfoPlist(conn);
  if (value_plist != NULL) {
    void *txtData = NULL;
    size_t txtDataLength = 0;
    generateTxtDataValueInfo(conn, &txtData, &txtDataLength);
    plist_dict_set_item(value_plist, "txtAirPlay", plist_new_data(txtData, txtDataLength));
    free(txtData);
    plist_t update_info_plist = plist_new_dict();
    if (update_info_plist != NULL) {
      plist_dict_set_item(update_info_plist, "type", plist_new_string("updateInfo"));
      plist_dict_set_item(update_info_plist, "value", value_plist);

      char *plist_as_string = plist_as_xml_text(update_info_plist);
      if (plist_as_string != NULL) {
        debug(3, "update_info_plist is:\n--\n\"%s\"\n--\n", plist_as_string);
        free(plist_as_string);
      }

      result = ap2_event_port_post_command(conn, update_info_plist);
      plist_free(update_info_plist);
    } else {
      debug(1, "Could not build an updateInfo plist");
    }
  } else {
    debug(1, "Could not build an updateInfo value plist");
  }
  return result;
}

void ap2_event_receiver_cleanup_handler(void *arg) {
  rtsp_conn_info *conn = (rtsp_conn_info *)arg;
  // debug(1, "Connection %d: AP2 Event Receiver Cleanup start.", conn->connection_number);
#ifdef CONFIG_METADATA
  // this is here to ensure it's only performed once during a teardown of a ptp stream
  send_ssnc_metadata('disc', conn->client_ip_string, strlen(conn->client_ip_string), 1);
#endif
  pthread_mutex_lock(&conn->event_sender_mutex);
  pthread_cleanup_push(mutex_unlock, &conn->event_sender_mutex);
  safe_socket_close(&conn->event_channel_fd);
  pthread_cleanup_pop(1); // unlock the mutex

  if (conn->airplay_gid != NULL) {
    free(conn->airplay_gid);
    conn->airplay_gid = NULL;
  }
  conn->groupContainsGroupLeader = 0;
  if (conn->dacp_active_remote != NULL) {
    free(conn->dacp_active_remote);
    conn->dacp_active_remote = NULL;
  }
  debug(2, "Connection %d: AP2 Event Receiver Cleanup is complete.", conn->connection_number);
}

void *ap2_event_receiver(void *arg) {
  rtsp_conn_info *conn = (rtsp_conn_info *)arg;
  debug(3, "Connection %d: AP2 Event Receiver started", conn->connection_number);
  SOCKADDR remote_addr;
  memset(&remote_addr, 0, sizeof(remote_addr));
  socklen_t addr_size = sizeof(remote_addr);

  pthread_mutex_lock(&conn->event_sender_mutex);
  pthread_cleanup_push(mutex_unlock, &conn->event_sender_mutex);
  conn->event_channel_fd =
      eintr_checked_accept(conn->event_socket, (struct sockaddr *)&remote_addr, &addr_size);
  pthread_cleanup_pop(1); // unlock the mutex
  if (conn->event_channel_fd > 0) {
    debug(3,
          "Connection %d: ap2_event_receiver accepted a connection on socket %d and moved to a new "
          "socket %d.",
          conn->connection_number, conn->event_socket, conn->event_channel_fd);
    pthread_cleanup_push(ap2_event_receiver_cleanup_handler, arg);

    // A sender that has gone away without closing the connection (an iPhone that has moved out of
    // Wi-Fi range, say) must not block whoever is sending on this channel: every send waits for the
    // reply, and that thread may be the source's, so give up after a while.
    {
      struct timeval tv;
      tv.tv_sec = 10;
      tv.tv_usec = 0;
      if (setsockopt(conn->event_channel_fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv,
                     sizeof(tv)) != 0)
        debug(1, "Connection %d: could not set a receive timeout on the event channel.",
              conn->connection_number);
      if (setsockopt(conn->event_channel_fd, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tv,
                     sizeof(tv)) != 0)
        debug(1, "Connection %d: could not set a send timeout on the event channel.",
              conn->connection_number);
      int on = 1;
      setsockopt(conn->event_channel_fd, SOL_SOCKET, SO_KEEPALIVE, (const char *)&on, sizeof(on));
#if defined(TCP_KEEPIDLE) && defined(TCP_KEEPINTVL) && defined(TCP_KEEPCNT)
      int idle = 15, interval = 5, count = 3;
      setsockopt(conn->event_channel_fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
      setsockopt(conn->event_channel_fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
      setsockopt(conn->event_channel_fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
#endif
#ifdef TCP_USER_TIMEOUT
      unsigned int user_timeout = 20000; // milliseconds that sent data may stay unacknowledged
      setsockopt(conn->event_channel_fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &user_timeout,
                 sizeof(user_timeout));
#endif
    }

    // Instead of an updateInfo, ask the source to open a MediaRemote session, as an AirPort Express
    // does. Only a PTP source that has said it supports relays is asked; a remote-control-only
    // connection is a controller's, not a source's.
    // A source refuses (400) a session request that arrives before its RECORD, so wait for the
    // RECORD, and then a little longer: an AirPort Express asked about 4 seconds after it.
#ifdef CONFIG_MRP_RELAY
    if ((conn->airplay_stream_category == ptp_stream) && conn->sender_supports_relay) {
      while (conn->ap2_record_received == 0)
        usleep(100000); // a cancellation point
      for (int i = 0; i < SESSION_CREATE_DELAY_AFTER_RECORD_DS; i++)
        usleep(100000);
      mrp_relay_send_session_create(conn);
    }
#endif

    while (1) {
      usleep(100000);
    };

    debug(3, "Connection %d: AP2 Event Receiver RTP thread starting \"normal\" exit.",
          conn->connection_number);
    pthread_cleanup_pop(1); // do the cleanup
  } else {
    debug(1, "Connection %d: could not accept an event socket", conn->connection_number);
    conn->event_channel_fd = -1;
  }
  debug(2, "Connection %d: AP2 Event Receiver RTP thread \"normal\" exit.",
        conn->connection_number);
  conn->ap2_event_receiver_exited = 1;
  pthread_exit(NULL);
}
