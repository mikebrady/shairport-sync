/*
 * This file is part of the nqptp distribution (https://github.com/mikebrady/nqptp).
 * Copyright (c) 2021--2026 Mike Brady.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, version 2.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 *
 * Commercial licensing is also available.
 */

#ifndef NQPTP_SHM_STRUCTURES_H
#define NQPTP_SHM_STRUCTURES_H

#define NQPTP_INTERFACE_NAME "/nqptp"

// This number identifies the whole interface to NQPTP: the control connection described below
// and the layout of the shared memory structures. It changes when either changes incompatibly.
// Version 12 introduced the control connection and removed the UDP control port (9000).
#define NQPTP_SHM_STRUCTURES_VERSION 12

// The control connection.
// A client controls NQPTP by opening a connection to the Unix-domain socket (type SOCK_STREAM)
// with the pathname below. The connection has a lifetime, so each side finds out when the other
// side has gone away, however that happens.
//
// The conversation is in lines of text, each ending in a newline and no more than 4096 bytes long
// including the newline.
// The client starts with
//   HELLO <protocol version> <shared memory interface name>
// where the protocol version is NQPTP_CONTROL_PROTOCOL_VERSION.
// NQPTP creates the named shared memory interface, so it exists when the reply arrives, and replies
//   OK <protocol version> smi<shared memory interface version>
// or, if the name can not be used or the connection can not be accepted,
//   ERR <reason>
// and closes the connection. A name that is already owned by a live connection is refused.
// Following an OK, the client sends the commands described below, one to a line, without the
// name. NQPTP does not reply to them.
// The client owns the named interface for as long as the connection lasts. When the connection
// is closed by either side, NQPTP removes the interface and forgets everything about the client.
// A connection that does not complete the HELLO within a few seconds is closed.
#define NQPTP_CONTROL_SOCKET_DIRECTORY "/var/run/nqptp"
#define NQPTP_CONTROL_SOCKET_PATH NQPTP_CONTROL_SOCKET_DIRECTORY "/control"
#define NQPTP_CONTROL_PROTOCOL_VERSION 1
#define NQPTP_CONTROL_LINE_MAX 4096

// The control connection expects a command with the first character being a command letter
// and the rest being any arguments, the whole not to exceed 4096 characters.
// The "T" command must be followed by nothing or by
// a space and a space-delimited list of IPv4 or IPv6 numbers, which may be preceded by the
// identity of the clock, as 16 hexadecimal digits, or by "-" if it is not known:
//   T [<clock id> | -] <ip> [<ip> ...]
// The IPs, if provided, become the new list of timing peers, replacing the previous list.
// The first IP number is the clock that NQPTP will listen to. It should be the address that the
// source device is actually sending from, as far as the client can tell.
// The remaining IP addresses are the other addresses of the same device, and possibly of the
// other devices. They are not used for timing in this version of NQPTP, but NQPTP notes whether a
// Follow_Up arrives from them.
// The IPs may include those of other devices. A PTP message from one of the other addresses is
// accepted if the clock identity in its header is the given clock id or is that of the grandmaster
// named in the Announce messages from the first address, and is otherwise ignored.
// Messages from the first address are always accepted.
// Information held about an address that is in both the old list and the new list is kept.
// Information held about an address that is not in the new list is deleted.
// If no timing list is provided, everything is deleted.
// The "B" command is a message that the client -- which generates the clock --
// is about to start playing.
// NQPTP uses it to determine that the clock is active and will not sleep.
// The "E" command signifies that the client has stopped playing and that
// the clock may shortly sleep.
// The "P" command signifies that SPS has paused play (buffered audio only).
// The clock seems to stay running in this state.

// When the clock is active, it is assumed that any decreases in the offset
// between the local and remote clocks are due to delays in the network.
// NQPTP smooths the offset by clamping any decreases to a small value.
// In this way, it can follow clock drift but ignore network delays.

// When the clock is inactive, it can stop running. This causes the offset to decrease.
// NQPTP clock smoothing would treat this as a network delay, causing true sync to be lost.
// To avoid this, when the clock goes from inactive to active,
// NQPTP resets clock smoothing to the new offset.

#include <inttypes.h>
#include <pthread.h>

typedef struct {
  uint64_t master_clock_id;                 // the current master clock
  uint64_t local_time;                      // the time when the offset was calculated
  uint64_t local_to_master_time_offset;     // add this to the local time to get master clock time
  uint64_t clock_change_offset;             // when the clock changes while the clock is in use
                                            // this is the difference between the old and new offsets
  uint64_t master_clock_start_time;         // this is when the master clock became master
} shm_structure_set;

// The actual interface comprises a shared memory region of type struct shm_structure.
// This comprises two records of type shm_structure_set. 
// The secondary record is written strictly after all writes to the main record are
// complete. This is ensured using the __sync_synchronize() construct.
// The reader should ensure that both copies match for a read to be valid.
// For safety, the secondary record should be read strictly after the first.

struct shm_structure {
  uint16_t version; // check this is equal to NQPTP_SHM_STRUCTURES_VERSION
  shm_structure_set main;
  shm_structure_set secondary;
};

#endif
