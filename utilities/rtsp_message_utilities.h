#pragma once

#include "player.h"
#include "rtsp.h"

rtsp_message *msg_init(void);
int msg_handle_line(rtsp_message **pmsg, char *line);
int msg_add_header(rtsp_message *msg, char *name, char *value);
char *msg_get_header(rtsp_message *msg, char *name);

// a description of the connection, for use in debug() messages. Do not free it.
const char *get_connection_description(rtsp_conn_info *conn);

#ifdef CONFIG_AIRPLAY_2
// Replace the client's name, taking ownership of name (which may be NULL). The old one is freed.
// Call only from the connection's own RTSP thread.
void set_ap2_client_name(rtsp_conn_info *conn, char *name);
// Copy the client's name into buf, safely from any thread. Returns buf, or NULL if there's no name.
char *copy_ap2_client_name(rtsp_conn_info *conn, char *buf, size_t buf_size);
#endif

// debug() with the connection's description in front of the message, e.g.
//   debug_conn(2, conn, "RTSP closed by client.");
// gives
//   Connection 3 (AP2, non-stream setup complete, "Kitchen iPhone"): RTSP closed by client.
// The description is only generated if the level is high enough for the message to be output.
// conn may be NULL (it is described as "Connection (none)").
void _debug_conn(const char *filename, const int linenumber, int level, rtsp_conn_info *conn,
                 const char *format, ...) PRINTF_LIKE(5, 6);

#define debug_conn(level, conn, ...) _debug_conn(__FILE__, __LINE__, level, conn, __VA_ARGS__)

void _debug_log_rtsp_message(rtsp_conn_info *conn, const char *filename, const int linenumber,
                             int level, char *prompt, rtsp_message *message);

#define debug_log_rtsp_message_conn(conn, level, prompt, message)                                  \
  _debug_log_rtsp_message(conn, __FILE__, __LINE__, level, prompt, message)

#define debug_log_rtsp_message(level, prompt, message)                                             \
  _debug_log_rtsp_message(NULL, __FILE__, __LINE__, level, prompt, message)

void _debug_print_msg_headers(rtsp_conn_info *conn, const char *filename, const int linenumber,
                              int level, rtsp_message *msg);
#define debug_print_msg_headers(level, message)                                                    \
  _debug_print_msg_headers(NULL, __FILE__, __LINE__, level, message)

#define debug_print_msg_headers_conn(level, message)                                               \
  _debug_print_msg_headers(conn, __FILE__, __LINE__, level, message)

#ifdef CONFIG_AIRPLAY_2
int rtsp_message_contains_plist(rtsp_message *message);
plist_t plist_from_rtsp_content(rtsp_message *message);
// Make a binary plist the content of a message, with the matching Content-Type header.
// Returns 0 on success, or -1 (leaving the message unchanged) if the plist couldn't be encoded.
int msg_set_plist_content(rtsp_conn_info *conn, rtsp_message *message, plist_t plist);
void decodeAndLogPlist(int level, plist_t plist_to_log);
#include <plist/plist.h>
#ifdef HAVE_LIBPLIST_GE_2_3_0
#define plist_from_memory(plist_data, length, plist)                                               \
  plist_from_memory((plist_data), (length), (plist), NULL)
#endif
#endif