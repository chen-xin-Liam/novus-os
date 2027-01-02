#ifndef NOVUS_SESSION_H
#define NOVUS_SESSION_H

#include "uefi.h"

#define SESSION_OP_STATUS 0u
#define SESSION_OP_SETUP  1u
#define SESSION_OP_LOGIN  2u
#define SESSION_OP_LOGOUT 3u
/* Read-only queries for the text console: STATE returns a bitmask
 * (1 live, 2 logged in, 4 account record ready); WHOAMI copies the
 * current account name ("root" on a live medium) into username and
 * returns its length. */
#define SESSION_OP_STATE  4u
#define SESSION_OP_WHOAMI 5u
#define SESSION_OP_ACCEPT_TERMS 6u

#define SESSION_NAME_MAX 31u
#define SESSION_PASS_MAX 63u

typedef struct {
  UINT8 op;
  UINT8 name_len;
  UINT8 pass_len;
  UINT8 pad;
  char username[SESSION_NAME_MAX + 1u];
  char password[SESSION_PASS_MAX + 1u];
} session_req_t;

_Static_assert(sizeof(session_req_t) == 100u, "session request ABI drift");

void session_init(void);
int session_handle(session_req_t *req, UINT64 caller_pid);
int session_logged_in(void);
int session_power_allowed(UINT64 caller_pid);

/* Start the desktop environment. Called after session_init() (and after any
 * boot-menu choice) so the desktop can be skipped for a bare-shell boot. */
void session_start_desktop(void);

/* 1 when this boot runs from a live medium: there is no account to ask
 * for and the desktop starts already authenticated. */
int session_live(void);

/* 1 when a stored account record was loaded, so the machine is installed and
 * past first run. The first-run guide is only correct when this is 0. */
int session_ready(void);

#endif
