/**
 * Novus OS - unified application permission prompts (file/network/camera).
 *
 * Every application UID has three runtime permission bits. A permission is
 * either still undecided (the first request raises the unified modal dialog),
 * granted for the current process (once), granted forever, denied once or
 * denied forever. "Always" decisions are persisted in
 * /ProgramData/Security/policy/permissions.cfg; session decisions disappear
 * when the UID is released.
 *
 * The kernel owns the policy so no application can approve its own request:
 * only a task holding UID_CAP_PERM (the built-in `permdlg` dialog and the
 * shell's `perm` administration command) may poll, decide, list or revoke.
 */

#ifndef NOVUS_PERM_H
#define NOVUS_PERM_H

#include "uefi.h"
#include "uid.h"

/* Permission kinds: one bit per category, always indexed in this order. */
#define PERM_FILE   0x01u
#define PERM_NET    0x02u
#define PERM_CAMERA 0x04u
#define PERM_ALL    0x07u
#define PERM_KIND_COUNT 3u

/* Per-UID permission states. */
#define PERM_STATE_ASK           0u
#define PERM_STATE_GRANTED_ONCE  1u
#define PERM_STATE_GRANTED_ALWAYS 2u
#define PERM_STATE_DENIED_ONCE   3u
#define PERM_STATE_DENIED_ALWAYS 4u

/* Dialog decisions (user_perm ... PERM_OP_DECIDE). */
#define PERM_DECISION_ALLOW_ONCE   0u
#define PERM_DECISION_ALLOW_ALWAYS 1u
#define PERM_DECISION_DENY_ONCE    2u
#define PERM_DECISION_DENY_ALWAYS  3u

/* Prompt record states. */
#define PERM_PROMPT_PENDING   0u
#define PERM_PROMPT_ALLOWED   1u
#define PERM_PROMPT_DENIED    2u
#define PERM_PROMPT_CANCELLED 3u

/* SYS_PERM sub-operations (first service argument). */
#define PERM_OP_STATUS       0u /* b=user_perm_status_t*, c=len              */
#define PERM_OP_REQUEST      1u /* b=mask, c=reason*, d=reason_len           */
#define PERM_OP_WAIT         2u /* b=prompt id, c=timeout_ms                 */
#define PERM_OP_POLL         3u /* b=user_perm_prompt_t*, c=len              */
#define PERM_OP_DECIDE       4u /* b=prompt id, c=decision (CAP_PERM)        */
#define PERM_OP_LIST         5u /* b=index, c=user_perm_entry_t*, d=len      */
#define PERM_OP_REVOKE       6u /* b=app name*, c=len (CAP_PERM)             */
#define PERM_OP_PROMPT_STATE 7u /* b=prompt id (CAP_PERM)                    */

/* Result of perm_request(). */
#define PERM_REQ_OK          0
#define PERM_REQ_PENDING     1 /* a new prompt was queued, *prompt_id valid  */
#define PERM_REQ_PENDING_OLD 2 /* an existing pending prompt was reused      */
#define PERM_REQ_DENIED     (-1)
#define PERM_REQ_INVALID    (-2)

#define PERM_APP_MAX      16u
#define PERM_REASON_MAX   64u
#define PERM_PROMPT_MAX   8u
#define PERM_POLICY_MAX_APPS 64u
#define PERM_POLICY_MAGIC 0x4E56504Du
#define PERM_POLICY_VERSION 1u

/* Bounded wait while the modal dialog is up (10 ms tick, 30 s). */
#define PERM_GATE_WAIT_TICKS 3000u

/* Structures shared with the SYS_PERM service and the Rust client. */
typedef struct {
  UINT32 id;
  UINT32 uid;
  UINT32 perm;
  UINT32 state;
  char   app[PERM_APP_MAX];
  char   reason[PERM_REASON_MAX];
} user_perm_prompt_t;

typedef struct {
  UINT32 allowed;   /* granted runtime permissions (once or always) */
  UINT32 trusted;   /* 1 for a trusted system component            */
  UINT8  state[8];  /* PERM_STATE_* in bit order, zero padded      */
} user_perm_status_t;

typedef struct {
  char  app[PERM_APP_MAX];
  UINT8 state[PERM_KIND_COUNT];
  UINT8 pad;
} user_perm_entry_t;

typedef struct {
  char  app[PERM_APP_MAX];
  UINT8 state[PERM_KIND_COUNT];
  UINT8 pad;
} perm_policy_entry_t;

typedef struct {
  UINT32 magic;
  UINT16 version;
  UINT16 count;
  perm_policy_entry_t entries[PERM_POLICY_MAX_APPS];
} perm_policy_file_t;

/* Initialise the table and load remembered decisions from the policy file. */
void perm_init(void);
/* Forget session-only state when a UID is released. */
void perm_uid_released(UINT32 uid);

/* True for the small set of system components that must never be blocked
 * behind a dialog (compositor, session, installer, shell, updater, dialog). */
int perm_trusted_name(const char *name);

/* Name for diagnostics / listing: "file", "network" or "camera". */
const char *perm_kind_name(UINT32 bit);
/* Permission bit enforced by a service operation, or 0. */
UINT32 perm_bit_for_op(UINT32 op);

/* Status of the current UID. Returns 0 on success. */
int perm_status(uid_t uid, const char *app, user_perm_status_t *out);

/* Explicitly request `mask` for `uid`. Returns PERM_REQ_*; prompt_id is set
 * when the result is PERM_REQ_PENDING / PERM_REQ_PENDING_OLD. */
int perm_request(uid_t uid, const char *app, UINT32 mask, const char *reason,
                 UINT32 *prompt_id);

/* Oldest pending prompt (for the dialog). Returns 1 and fills `out`, or 0. */
int perm_prompt_poll(user_perm_prompt_t *out);
/* PERM_PROMPT_* for `id`, or -1 when the prompt does not exist. */
int perm_prompt_state(UINT32 id);
/* Decide a pending prompt. Returns 0, -1 unknown/not pending, -2 bad choice. */
int perm_decide(UINT32 id, UINT32 decision);
int perm_prompt_cancel(UINT32 id);

/* Enumerate remembered (always) policy entries. 1=entry, 0=end, -1=bad. */
int perm_list_policy(UINT32 index, user_perm_entry_t *out);
/* Remove remembered and live-session decisions for `app` ("" or "*" clears
 * all). Returns number of policy entries removed, or -1 on bad argument. */
int perm_revoke(const char *app);

/* Automatic gate used by the service layer: checks the current state and,
 * when needed, raises the dialog and waits for the user's answer.
 * Returns 0 when the operation may proceed, -1 when refused. */
int perm_gate(uid_t uid, const char *app, UINT32 bit);
/* Ask the kernel to launch/raise the built-in permission dialog. */
void perm_kick_dialog(void);

#endif /* NOVUS_PERM_H */
