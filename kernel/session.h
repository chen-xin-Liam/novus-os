#ifndef NOVUS_SESSION_H
#define NOVUS_SESSION_H

#include "uefi.h"

#define SESSION_OP_STATUS 0u
#define SESSION_OP_SETUP  1u
#define SESSION_OP_LOGIN  2u
#define SESSION_OP_LOGOUT 3u
/* Read-only queries for the text console: STATE returns a bitmask
 * (1 live, 2 logged in / authenticated, 4 account database ready,
 * 8 locked, 16 switching user); WHOAMI copies the current account name
 * ("root" on a live medium) into username and returns its length. */
#define SESSION_OP_STATE  4u
#define SESSION_OP_WHOAMI 5u
#define SESSION_OP_ACCEPT_TERMS 6u
/* Session management operations. LOCK/UNLOCK/SWITCH/LOGOUT are only
 * accepted from the named session manager task (and server console shell
 * for LOGIN/LOGOUT/SETUP), matching the existing manager gate. */
#define SESSION_OP_LOCK   7u
#define SESSION_OP_UNLOCK 8u
#define SESSION_OP_SWITCH 9u
#define SESSION_OP_ADD_USER 10u
#define SESSION_OP_USER_COUNT 11u
#define SESSION_OP_USER_AT 12u

#define SESSION_NAME_MAX 31u
#define SESSION_PASS_MAX 63u
#define SESSION_MAX_USERS 4u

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

/* Lock and user-switch state helpers used by the kernel shell and the WM
 * input gate. session_locked() is true while the lock/account chooser screen
 * owns input; session_logged_in() already returns 0 in that state so no
 * ordinary application can be launched or touch protected syscalls. */
int session_locked(void);
int session_lock_request(void);
int session_switch_request(void);
int session_logout_request(void);
int session_active_name(char *out, UINTN cap);

#endif
