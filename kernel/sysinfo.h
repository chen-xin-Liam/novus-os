/**
 * Novus OS - sysinfo service (M8).
 *
 * One port that answers questions about the machine: the scheduler's task
 * table, the built-in file tree, memory and IPC counters, the desktop
 * accent. The three M8 applications are pure ring-3 clients; keeping the
 * answers behind IPC means they need no special syscall and no header
 * from the kernel - only this protocol.
 *
 * Transport is the M6 IPC format (kernel/ipc.h): requests carry the
 * structs below as payload, replies come back on the caller's inbox with
 * one of the RSP_* types. Lists are paged (three records per reply) so
 * every answer fits in IPC_PAYLOAD_MAX without a second message format.
 */

#ifndef NOVUS_SYSINFO_H
#define NOVUS_SYSINFO_H

#include "uefi.h"
#include "tune.h"

#define SYSINFO_PORT_NAME "sys"

/* Requests: client -> service. */
#define SYSINFO_REQ_TASKS  0x0301u
#define SYSINFO_REQ_FILES  0x0302u
#define SYSINFO_REQ_STATS  0x0303u
#define SYSINFO_REQ_ACCENT 0x0304u
#define SYSINFO_REQ_SPAWN  0x0305u
#define SYSINFO_REQ_THEME  0x0306u /* accent / wallpaper, query or set */
#define SYSINFO_REQ_KILL   0x0307u
#define SYSINFO_REQ_NET    0x0308u
#define SYSINFO_REQ_PING   0x0309u
#define SYSINFO_REQ_TCP    0x030Au
#define SYSINFO_REQ_TASKS2 0x030Bu
#define SYSINFO_REQ_TACT   0x030Cu
#define SYSINFO_REQ_NETDEVS 0x030Du /* end a task by pid */
#define SYSINFO_REQ_SPAWN_NAME 0x030Eu /* start a built-in app by name */
#define SYSINFO_REQ_LANG      0x030Fu /* get / set the UI language */
#define SYSINFO_REQ_DISPLAY   0x0318u /* the graphics outputs of the machine */
#define SYSINFO_REQ_DISPLAY_CFG   0x032Fu /* multi-monitor topology/mode control */
#define SYSINFO_RSP_DISPLAY_CFG   0x0330u
#define SYSINFO_REQ_DISPLAY_MODES 0x0331u /* paged mode list of one output */
#define SYSINFO_RSP_DISPLAY_MODES 0x0332u
#define SYSINFO_REQ_NCSI      0x031Au /* start an NCSI connectivity probe */
#define SYSINFO_REQ_DEVLIST   0x031Bu /* the device manager's device tree */
#define SYSINFO_REQ_DEVFIELD  0x031Du /* one page of a device's properties */
#define SYSINFO_REQ_INSTALL   0x031Fu /* are the installer payloads staged? */
#define SYSINFO_REQ_TERMS     0x0321u /* get / accept the Terms of Use */
#define SYSINFO_REQ_COMPONENT 0x0323u /* one component's version by index */
#define SYSINFO_REQ_TUNE      0x0329u /* low-level scheduler tuning */
#define SYSINFO_RSP_TUNE      0x032Au /* tuning snapshot (40 bytes) */
#define SYSINFO_REQ_DOCK      0x0327u /* dock shell config, query or set */
#define SYSINFO_REQ_MONITOR   0x0325u /* live CPU/memory/disk/network counters */
#define SYSINFO_REQ_HOTKEYS   0x032Bu /* global hotkey table, query or modify */
#define SYSINFO_REQ_NOTIFY    0x032Du /* notification center: post/history/perms */
#define SYSINFO_RSP_NOTIFY    0x032Eu /* notification status/history/perms (128 B) */

typedef struct {
  UINT32 lang;    /* 0 zh, 1 en */
  UINT32 version; /* increments on every change */
} sysinfo_lang_rsp_t;

typedef struct {
  UINT32 set;   /* 0 = query only */
  UINT32 value; /* ND_LANG_* */
} sysinfo_lang_t;

typedef struct {
  UINT32 set; /* 0 = query only, 1 = accept current terms version */
} sysinfo_terms_t;

typedef struct {
  UINT32 accepted; /* 0/1 for the current terms version */
  UINT32 count;    /* NOVUS_COMPONENT_COUNT */
  char   version[16];
} sysinfo_terms_rsp_t;

typedef struct {
  UINT32 index; /* 0 .. NOVUS_COMPONENT_COUNT-1 */
} sysinfo_component_t;

typedef struct {
  UINT32 count;
  UINT32 enabled;
  char   id[24];
  char   kind[8];
  char   version[16];
  char   custom[64];
} sysinfo_component_rsp_t;

/* Replies. Distinct types per query so a client can match its answer
 * without a correlation id. */
#define SYSINFO_RSP_OK     0x0310u
#define SYSINFO_RSP_TASKS  0x0311u
#define SYSINFO_RSP_FILES  0x0312u
#define SYSINFO_RSP_STATS  0x0313u
#define SYSINFO_RSP_ACCENT 0x0314u
#define SYSINFO_RSP_THEME  0x0315u
#define SYSINFO_RSP_NET    0x0316u
#define SYSINFO_RSP_TASKS2 0x0317u
#define SYSINFO_RSP_DISPLAY 0x0319u
#define SYSINFO_RSP_MONITOR 0x0326u
#define SYSINFO_RSP_DEVLIST  0x031Cu
#define SYSINFO_RSP_DEVFIELD 0x031Eu
#define SYSINFO_RSP_INSTALL  0x0320u
#define SYSINFO_RSP_TERMS    0x0322u
#define SYSINFO_RSP_COMPONENT 0x0324u
#define SYSINFO_RSP_DOCK    0x0328u
#define SYSINFO_RSP_HOTKEYS 0x032Cu
#define SYSINFO_RSP_ERR    0x03FFu

/* Directories the file manager can browse. */
#define SYSINFO_DIR_APPS 0u
#define SYSINFO_DIR_DEV  1u
#define SYSINFO_DIR_PROC 2u
#define SYSINFO_DIR_EXE  3u

/* Entry kinds. */
#define SYSINFO_KIND_APP  1u
#define SYSINFO_KIND_DEV  2u
#define SYSINFO_KIND_VIRT 3u
#define SYSINFO_KIND_EXE  4u

#define SYSINFO_RECS 3u

typedef struct {
  UINT16 total; /* entries in this directory */
  UINT8  n;     /* records in this reply */
  UINT8  pad;
} sysinfo_list_t;

typedef struct {
  UINT64 pid;
  UINT32 ticks;
  INT32  exit_code;
  UINT8  state;
  UINT8  slice;
  char   name[14];
} sysinfo_task_t;

typedef struct {
  sysinfo_list_t h;
  sysinfo_task_t rec[SYSINFO_RECS];
} sysinfo_tasks_rsp_t;

typedef struct {
  UINT32 size;
  UINT8  kind;
  UINT8  pad[3];
  char   name[24];
} sysinfo_file_t;

typedef struct {
  sysinfo_list_t h;
  sysinfo_file_t rec[SYSINFO_RECS];
} sysinfo_files_rsp_t;

typedef struct {
  UINT64 uptime;   /* ticks since boot */
  UINT64 free_kb;
  UINT64 total_kb; /* usable RAM, for the settings memory bar */
  UINT32 tasks;    /* live tasks */
  UINT32 windows;  /* windows the WM holds */
  UINT32 ipc_sent;
  UINT32 ipc_drop;
  UINT32 accent;
  UINT32 wallpaper;
} sysinfo_stats_t;

/* Theme query/set. id 0 = accent (rgb), 1 = wallpaper index (0..6, one per
 * embedded photo wallpaper). A query ignores `value`. */
typedef struct {
  UINT8  id;
  UINT8  pad[3];
  UINT32 value;
} sysinfo_theme_t;

/* mode: ND_THEME_*; resolved: 0 light / 1 dark; version increments on
 * every change so a client can poll cheaply. Appended to the M8 reply, so
 * an old client still finds accent and wallpaper at the same offsets. */
typedef struct {
  UINT32 accent;
  UINT32 wallpaper;
  UINT32 mode;
  UINT32 resolved;
  UINT32 version;
} sysinfo_theme_rsp_t;

/* Dock shell configuration. id is ND_DOCK_SET_*; the reply carries the
 * full record so clients can redraw their controls in one round trip. */
typedef struct {
  UINT8  id;
  UINT8  pad[3];
  UINT32 value;
} sysinfo_dock_t;

typedef struct {
  UINT32 version;
  UINT8  align;
  UINT8  size;
  UINT8  opacity;
  UINT8  auto_hide;
  UINT8  show_search;
  UINT8  show_tray;
  UINT8  show_clock;
  UINT8  show_dots;
  UINT8  pad[4];
} sysinfo_dock_rsp_t;

/* Global hotkeys. op = SYSINFO_HOTKEY_OP_*; the reply always carries the
 * full table (up to SYSINFO_HOTKEY_SLOTS actions) so a client can redraw
 * in one round trip. status mirrors ND_HOTKEY_* and conflict is the
 * conflicting action index or 0xFFFFFFFF when none. */
#define SYSINFO_HOTKEY_OP_QUERY        0u
#define SYSINFO_HOTKEY_OP_SET          1u
#define SYSINFO_HOTKEY_OP_RESET_ACTION 2u
#define SYSINFO_HOTKEY_OP_RESET_ALL    3u
#define SYSINFO_HOTKEY_OP_CAPTURE      4u
#define SYSINFO_HOTKEY_SLOTS           8u
#define SYSINFO_HOTKEY_NO_CONFLICT     0xFFFFFFFFu

typedef struct {
  UINT32 op;
  UINT32 action;
  UINT32 key;
  UINT32 mods;
  UINT32 enabled;
} sysinfo_hotkey_req_t;

typedef struct {
  UINT32 status;
  UINT32 conflict;
  UINT32 version;
  UINT32 capture;
  UINT32 count;
  UINT32 key[SYSINFO_HOTKEY_SLOTS];
  UINT32 mods[SYSINFO_HOTKEY_SLOTS];
  UINT32 enabled[SYSINFO_HOTKEY_SLOTS];
} sysinfo_hotkey_rsp_t;

/* The graphics outputs the firmware offered: one entry per display, with
 * the mode in use, the mode the display would prefer, and whether the
 * link is digital (DP/eDP/HDMI) or analog (VGA). */
#define SYSINFO_DISPLAY_MAX 4u

typedef struct {
  UINT32 width;
  UINT32 height;
  UINT32 pref_width;
  UINT32 pref_height;
  UINT32 flags; /* bit 0: digital link, bit 1: the primary output */
} sysinfo_display_out_t;

typedef struct {
  UINT32                  count;
  sysinfo_display_out_t   out[SYSINFO_DISPLAY_MAX];
  /* The display controller behind those outputs, one short line:
   * "Intel UHD Graphics 630". Empty when there is none. The field sits
   * after count+out, so a client that only reads the old prefix keeps
   * working. It has to keep the whole reply inside IPC_PAYLOAD_MAX (128
   * bytes): 4 + 4 * 20 + 24 = 108. */
  char                    gpu[24];
} sysinfo_display_rsp_t;

/* ---- multi-monitor configuration (0x032F/0x0330) --------------------- */
#define SYSINFO_DISPLAY_FLAG_DIGITAL   0x0001u
#define SYSINFO_DISPLAY_FLAG_PRIMARY   0x0002u
#define SYSINFO_DISPLAY_FLAG_ENABLED   0x0004u
#define SYSINFO_DISPLAY_FLAG_AVAILABLE 0x0008u

#define SYSINFO_DCFG_QUERY          0u
#define SYSINFO_DCFG_SET_TOPOLOGY   1u /* a = 0 clone / 1 extend */
#define SYSINFO_DCFG_ENABLE         2u /* index, a = 0/1 */
#define SYSINFO_DCFG_SET_PRIMARY    3u /* index */
#define SYSINFO_DCFG_SET_RESOLUTION 4u /* index, a=w, b=h, c=refresh_mhz (0=best) */
#define SYSINFO_DCFG_SET_POSITION   5u /* index, a=x (INT32), b=y (INT32) */
#define SYSINFO_DCFG_PLACE          6u /* index, a=rel (0 right,1 left,2 above,3 below) */
#define SYSINFO_DCFG_AUTO_LAYOUT    7u
#define SYSINFO_DCFG_RESET          8u

typedef struct {
  UINT32 op;
  UINT32 index;
  UINT32 a;
  UINT32 b;
  UINT32 c;
} sysinfo_display_cfg_req_t; /* 20 bytes */

typedef struct {
  UINT32 width;
  UINT32 height;
  UINT32 refresh_mhz;
  UINT32 mode_count;
  INT16  x;
  INT16  y;
  UINT16 flags; /* SYSINFO_DISPLAY_FLAG_* */
  UINT16 pad;
} sysinfo_display_cfg_out_t; /* 24 bytes */

typedef struct {
  UINT32                     status; /* 0 = ok, 1 rejected, 2 no display, 3 apply failed */
  UINT32                     topology; /* 0 clone, 1 extend */
  UINT32                     count;
  UINT32                     desktop_width;
  UINT32                     desktop_height;
  sysinfo_display_cfg_out_t  out[SYSINFO_DISPLAY_MAX];
} sysinfo_display_cfg_rsp_t; /* 20 + 4*24 = 116 bytes */

#define SYSINFO_DISPLAY_MODE_PAGE 8u
typedef struct {
  UINT32 index;
  UINT32 offset;
} sysinfo_display_modes_req_t; /* 8 bytes */

typedef struct {
  UINT32 width;
  UINT32 height;
  UINT32 refresh_mhz;
} sysinfo_display_mode_t; /* 12 bytes */

typedef struct {
  UINT32 status;
  UINT32 index;
  UINT32 total;
  UINT32 selected_width;
  UINT32 selected_height;
  UINT32 selected_refresh_mhz;
  sysinfo_display_mode_t modes[SYSINFO_DISPLAY_MODE_PAGE];
} sysinfo_display_modes_rsp_t; /* 24 + 8*12 = 120 bytes */

/* ---- system information detail page (0x0337/0x0338) ------------------- */
#define SYSINFO_REQ_SYSDETAIL       0x0337u
#define SYSINFO_RSP_SYSDETAIL       0x0338u
#define SYSINFO_SYSDETAIL_PAGES     6u
#define SYSINFO_SYSDETAIL_DATA      112u
#define SYSINFO_SYSDETAIL_STATUS_OK       0u
#define SYSINFO_SYSDETAIL_STATUS_BAD_PAGE 1u

#define SYSINFO_SYSDETAIL_PAGE_CPU      0u
#define SYSINFO_SYSDETAIL_PAGE_BOARD    1u
#define SYSINFO_SYSDETAIL_PAGE_GPU      2u
#define SYSINFO_SYSDETAIL_PAGE_MEMORY   3u
#define SYSINFO_SYSDETAIL_PAGE_FIRMWARE 4u
#define SYSINFO_SYSDETAIL_PAGE_OS       5u

/* CPU page flags. */
#define SYSINFO_SYSDETAIL_CPU_F_CPUID 0x0001u
#define SYSINFO_SYSDETAIL_CPU_F_BRAND 0x0002u
/* GPU page flags. */
#define SYSINFO_SYSDETAIL_GPU_F_MODE    0x0001u
#define SYSINFO_SYSDETAIL_GPU_F_PRESENT 0x0002u
/* Memory page flags. */
#define SYSINFO_SYSDETAIL_MEM_F_MODULE  0x0001u
#define SYSINFO_SYSDETAIL_MEM_F_USABLE  0x0002u
#define SYSINFO_SYSDETAIL_MEM_F_RAM_TOP 0x0004u
/* Firmware page flags. */
#define SYSINFO_SYSDETAIL_FW_F_SMBIOS 0x0001u
#define SYSINFO_SYSDETAIL_FW_F_BIOS   0x0002u
#define SYSINFO_SYSDETAIL_FW_F_ACPI   0x0004u
#define SYSINFO_SYSDETAIL_FW_F_UEFI   0x0008u

typedef struct {
  UINT32 page;
  UINT32 flags;
} sysinfo_sysdetail_req_t; /* 8 bytes */

typedef struct {
  UINT32 status;
  UINT32 page;
  UINT32 page_count;
  UINT32 flags;
  UINT8  data[SYSINFO_SYSDETAIL_DATA];
} sysinfo_sysdetail_rsp_t; /* 128 bytes */

typedef struct {
  char   brand[64];
  char   vendor[16];
  UINT32 logical_cpus;
  UINT32 online_cpus;
  UINT32 family_model_stepping; /* family << 16 | model << 8 | stepping */
  UINT32 base_mhz;
  UINT32 max_mhz;
  UINT32 flags;
  UINT32 reserved[2];
} sysinfo_sysdetail_cpu_t; /* 112 bytes */

typedef struct {
  char board_vendor[24];
  char board_product[32];
  char board_version[16];
  char system_vendor[20];
  char system_product[20];
} sysinfo_sysdetail_board_t; /* 112 bytes */

typedef struct {
  char   name[40];
  char   vendor[24];
  UINT16 vendor_id;
  UINT16 device_id;
  UINT16 pci_count;
  UINT16 display_count;
  UINT32 width;
  UINT32 height;
  UINT32 refresh_mhz;
  UINT32 flags;
  UINT32 reserved[6];
} sysinfo_sysdetail_gpu_t; /* 112 bytes */

typedef struct {
  UINT64 total_kb;
  UINT64 free_kb;
  UINT64 usable_bytes;
  UINT64 ram_top_bytes;
  UINT32 module_size_mb;
  UINT16 module_speed_mts;
  UINT8  module_type;
  UINT8  module_count;
  UINT8  slot_count;
  UINT8  smbios_source;
  UINT16 flags;
  char   module_vendor[24];
  char   module_part[24];
  UINT32 reserved[5];
} sysinfo_sysdetail_mem_t; /* 112 bytes */

typedef struct {
  char   bios_vendor[24];
  char   bios_version[24];
  char   bios_date[16];
  char   acpi_oem[16];
  UINT32 acpi_rev;
  UINT32 reserved0;
  UINT8  smbios_major;
  UINT8  smbios_minor;
  UINT8  smbios_source;
  UINT8  flags;
  UINT32 reserved[5];
} sysinfo_sysdetail_fw_t; /* 112 bytes */

typedef struct {
  char   product[24];
  char   version[16];
  char   version_name[16];
  char   arch[16];
  char   kernel_name[16];
  UINT32 kernel_version;
  UINT32 reserved[5];
} sysinfo_sysdetail_os_t; /* 112 bytes */

_Static_assert(sizeof(sysinfo_sysdetail_req_t) == 8u,
               "sysinfo_sysdetail_req_t must be 8 bytes");
_Static_assert(sizeof(sysinfo_sysdetail_rsp_t) == 128u,
               "sysinfo_sysdetail_rsp_t must fit one IPC payload");
_Static_assert(sizeof(sysinfo_sysdetail_cpu_t) == 112u, "cpu page size");
_Static_assert(sizeof(sysinfo_sysdetail_board_t) == 112u, "board page size");
_Static_assert(sizeof(sysinfo_sysdetail_gpu_t) == 112u, "gpu page size");
_Static_assert(sizeof(sysinfo_sysdetail_mem_t) == 112u, "memory page size");
_Static_assert(sizeof(sysinfo_sysdetail_fw_t) == 112u, "firmware page size");
_Static_assert(sizeof(sysinfo_sysdetail_os_t) == 112u, "os page size");

/* Kill: the pid to end. Reply is an INT32 status through RSP_OK. */
typedef struct {
  UINT64 pid;
} sysinfo_kill_t;

typedef struct {
  UINT16 index;
  UINT8  max;
  UINT8  dir;
  UINT32 pad;
} sysinfo_list_req_t;

typedef struct {
  UINT32 rgb;
  UINT8  set; /* 0 = query, 1 = apply */
  UINT8  pad[3];
} sysinfo_accent_t;

/* Network snapshot: link, addresses, DHCP state and counters. */
typedef struct {
  UINT8  ndev;
  UINT8  dhcp;      /* NET_DHCP_* */
  UINT8  ping_state;/* 0 idle, 1 ARP, 2 sent, 3 ok, 4 timeout */
  UINT8  tcp_state; /* 0 idle 1 connecting 2 ok 3 failed */
  UINT32 ip;
  UINT32 mask;
  UINT32 gw;
  UINT32 rtt_ms;
  UINT32 tcp_bytes;
  UINT64 rx_pkts;
  UINT64 tx_pkts;
  UINT64 rx_err;
  UINT64 tx_err;
  UINT8  link;
  UINT8  state;
  UINT8  mac[6];
  UINT16 speed_mbps;
  UINT16 pad;
  UINT8  ncsi;      /* NET_NCSI_* stage or verdict */
  UINT8  ncsi_pad;
  UINT16 http_code; /* status code of the last NCSI response, 0 = none */
  UINT32 ncsi_ms;   /* probe duration so far / total */
  /* Controller name of the active device, e.g. "Intel Wi-Fi 6E AX211";
   * empty when there is no active device or the ID is unknown. */
  char   model[32];
} sysinfo_net_t;

typedef struct {
  char  name[10];
  UINT8 link;
  UINT8 state;
  UINT8 mac[6];
} sysinfo_netdev_t;

typedef struct {
  UINT8            n;
  UINT8            pad[3];
  sysinfo_netdev_t dev[2];
} sysinfo_netdevs_t;

typedef struct {
  UINT16 total;
  UINT8  n;
  UINT8  pad;
  /* sched_info2_t rec[3] follows; declared as raw bytes so this header
   * does not depend on sched.h. Each record is 40 bytes.
   *
   * There is deliberately no padding word between the header and the
   * records: the client (apps/src/sinfo.rs Tasks2Rsp) is `u16 total, u8 n,
   * u8 pad, Task2 rec[3]`, so its first record starts at byte 4. A `UINT32
   * pad0` here used to move the kernel's records to byte 8 while the client
   * kept reading from byte 4 - every field came back one field late, which
   * is why the task manager showed an empty name column and "idle" for the
   * state of every process. Keep the two layouts identical. */
  UINT8  rec[3 * 40];
} sysinfo_tasks2_t;

typedef struct {
  UINT64 pid;
  UINT8  action; /* 0 kill, 1 suspend, 2 resume */
  UINT8  pad[3];
} sysinfo_tact_t;

/* ---- device manager (M12) --------------------------------------------- */

/* A flat device list: `parent` links a node to its category, so the client
 * builds the tree without a second query. DEVTAB_NONE means "root". The
 * ids of class/kind/status/flags are the devtab.h ABI; the words are the
 * client's. */
#define SYSINFO_DEV_RECS 3u
#define SYSINFO_DEV_NAME_MAX 32u

typedef struct {
  UINT16 parent;
  UINT8  class_id; /* DEV_CAT_* */
  UINT8  status;   /* DEV_STATUS_* */
  UINT8  kind;     /* DEV_KIND_* */
  UINT8  idx;      /* index in the backing subsystem table */
  UINT8  flags;    /* DEV_FLAG_* */
  UINT8  pad;
  char   name[SYSINFO_DEV_NAME_MAX];
} sysinfo_dev_t;

typedef struct {
  sysinfo_list_t h;
  sysinfo_dev_t  rec[SYSINFO_DEV_RECS];
} sysinfo_devs_rsp_t;

/* Property fields: key is DEV_F_*, and `group` is the event row or BAR
 * index. Values are longer than a whole reply would allow, hence paging. */
#define SYSINFO_DEVF_RECS 2u
#define SYSINFO_DEVF_VALUE_MAX 56u

typedef struct {
  UINT16 dev;
  UINT8  tab;   /* DEV_TAB_* */
  UINT8  index; /* first field to return */
  UINT32 pad;
} sysinfo_devfield_req_t;

typedef struct {
  UINT8  key;
  UINT8  group;
  UINT16 pad;
  char   value[SYSINFO_DEVF_VALUE_MAX];
} sysinfo_devfield_t;

typedef struct {
  sysinfo_list_t     h; /* total = fields in this tab */
  sysinfo_devfield_t rec[SYSINFO_DEVF_RECS];
} sysinfo_devfields_rsp_t;

/* ---- low-level tuning (TUNE) ----------------------------------------- */

/* pid = target task (0 with id TUNE_ID_MODE for the global scheduler mode).
 * set = 0 queries, 1 applies value. Reset sets the task back to NORMAL /
 * auto slice. The reply carries the post-change snapshot so a client can
 * verify the setting in one round trip. */
typedef struct {
  UINT64 pid;
  UINT8  id;    /* TUNE_ID_* */
  UINT8  set;   /* 0 query, 1 apply */
  UINT16 value; /* class, slice ticks, mode or reset mask */
  UINT32 pad;
} sysinfo_tune_t;

typedef struct {
  UINT64 pid;
  UINT32 supported;  /* TUNE_SUPPORTED_MASK */
  UINT32 mode;       /* TUNE_MODE_* */
  UINT8  prio;       /* TUNE_PRIO_* */
  UINT8  pad[3];
  UINT32 slice;      /* configured task override, 0 = auto */
  UINT32 effective;  /* current effective slice in ticks */
  UINT32 dispatches; /* times the task was scheduled */
  UINT32 ticks;      /* total CPU ticks charged to the task */
  UINT32 base_slice; /* global base slice in ticks */
} sysinfo_tune_rsp_t;
/* Live device/resource snapshot for the task manager's line graphs.
 * Everything is cumulative since boot except the mostly-static device
 * fields; the client turns consecutive samples into percentages and
 * per-second rates using `uptime` as the clock. 120 bytes including tail
 * padding, one IPC payload. */
#define SYSINFO_MONITOR_CPUS 4u

typedef struct {
  UINT64 uptime;             /* scheduler ticks (100 Hz) */
  UINT64 cpu_total_ticks;    /* all ticks since boot */
  UINT64 cpu_busy_ticks;     /* ticks charged to non-idle tasks */
  UINT64 core_busy[SYSINFO_MONITOR_CPUS]; /* per-core busy ticks */
  UINT64 mem_total_kb;       /* usable RAM */
  UINT64 mem_free_kb;
  UINT64 disk_read_bytes;    /* successful whole-disk reads */
  UINT64 disk_write_bytes;   /* successful whole-disk writes */
  UINT64 net_rx_bytes;       /* received Ethernet frame bytes, all NICs */
  UINT64 net_tx_bytes;       /* transmitted Ethernet frame bytes, all NICs */
  UINT32 cpu_count;          /* logical CPUs from firmware/shared memory */
  UINT32 net_speed_mbps;     /* active link speed, 0 when unknown */
  UINT8  net_link;           /* NET_LINK_* */
  UINT8  net_state;          /* NET_STATE_* */
  UINT8  pad[2];
} sysinfo_monitor_t;

/* ---- notification center --------------------------------------------- */

#define SYSINFO_NOTIFY_APP_MAX  10u
#define SYSINFO_NOTIFY_TITLE    44u
#define SYSINFO_NOTIFY_BODY     64u
#define SYSINFO_NOTIFY_REC_BYTES 116u

#define SYSINFO_NOTIFY_OP_POST        0u
#define SYSINFO_NOTIFY_OP_HISTORY     1u
#define SYSINFO_NOTIFY_OP_APPS        2u
#define SYSINFO_NOTIFY_OP_SET_PERM    3u
#define SYSINFO_NOTIFY_OP_MARK_READ   4u
#define SYSINFO_NOTIFY_OP_MARK_ALL    5u
#define SYSINFO_NOTIFY_OP_CLEAR       6u
#define SYSINFO_NOTIFY_OP_RESET_PERMS 7u
#define SYSINFO_NOTIFY_OP_STATUS      8u

#define SYSINFO_NOTIFY_KIND_STATUS 0u
#define SYSINFO_NOTIFY_KIND_HIST   1u
#define SYSINFO_NOTIFY_KIND_APPS   2u

/* POST results mirror ND_NOTIFY_*; the other ops use 0 ok / 1 not found or
 * invalid. */
typedef struct {
  UINT8  op;
  UINT8  app;
  UINT8  mode;
  UINT8  pad;
  UINT16 index;   /* history page start, or permission page start */
  UINT16 id;      /* notification id for MARK_READ */
  UINT16 time_hm; /* hours * 60 + minutes, 0xFFFF unknown */
  UINT16 pad2;
  char   title[40];
  char   body[60];
} sysinfo_notify_req_t;

typedef struct {
  UINT16 id;
  UINT8  app;
  UINT8  flags; /* bit 0 = read */
  UINT16 time_hm;
  UINT16 pad;
  char   title[SYSINFO_NOTIFY_TITLE];
  char   body[SYSINFO_NOTIFY_BODY];
} sysinfo_notify_rec_t;

typedef struct {
  UINT8  app;
  UINT8  mode;
  UINT16 unread;
  char   key[12];
  char   zh[20];
  char   en[20];
} sysinfo_notify_perm_t;

typedef struct {
  UINT8  kind;    /* SYSINFO_NOTIFY_KIND_* */
  UINT8  status;  /* op-specific result */
  UINT8  total;   /* total history entries, or total apps for APPS */
  UINT8  n;       /* records in `data` (0/1 history, 0..2 permissions) */
  UINT32 version;
  UINT32 unread;
  UINT8  data[SYSINFO_NOTIFY_REC_BYTES];
} sysinfo_notify_rsp_t;

_Static_assert(sizeof(sysinfo_notify_req_t) == 112u, "notify request layout");
_Static_assert(sizeof(sysinfo_notify_rec_t) == SYSINFO_NOTIFY_REC_BYTES,
               "notify record layout");
_Static_assert(sizeof(sysinfo_notify_perm_t) == 56u, "notify perm layout");
_Static_assert(sizeof(sysinfo_notify_rsp_t) == 128u, "notify reply layout");

/* Create the port. Call once, after the scheduler owns a task table. */
void sysinfo_init(void);

/* Timer tick: answer queued requests (bounded work per tick). */
void sysinfo_tick(void);

#endif /* NOVUS_SYSINFO_H */
