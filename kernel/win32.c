/**
 * Novus OS - Win32 compatibility layer: the API gate and the registry (M9).
 *
 * A compatibility process reaches this file only through SYS_WIN32. The
 * thunk that pe.c writes puts the API id in R10 and moves the Windows first
 * argument (RCX) to RDI, because `syscall` overwrites RCX with the return
 * address. Everything else is read from the trap frame exactly as Windows
 * x64 left it: RDX, R8, R9 for arguments 1..3 and the user stack for the
 * rest (return address + 32-byte shadow space, so the fifth argument is at
 * rsp + 0x28).
 *
 * The registry is a flat table persisted under /Novus/wincompat. It is not a real
 * key tree: keys are strings, values are strings or DWORDs, and the whole
 * table is rewritten after every set. That is enough for the milestone's
 * "simulated registry" and leaves the format documented in one struct.
 */

#include "kernel.h"
#include "win32.h"
#include "pe.h"
#include "sched.h"
#include "ipc.h"
#include "nvus_paths.h"
#include "pmm.h"
#include "rtc.h"
#include "net.h"
#include "../fs/vfs.h"
#include "../fs/vfs_mount.h"

#define WIN32_REG_MAX_ENTRIES 64u
#define WIN32_REG_KEY_LEN     96u
#define WIN32_REG_VALUE_LEN   64u
#define WIN32_REG_DATA_LEN    256u
#define WIN32_REG_MAGIC       0x4752564Eu /* 'NVRG' little-endian */
#define WIN32_REG_VERSION     2u
#define WIN32_REG_PATH        NVUS_REGISTRY_FILE

#define WIN32_REG_MAX_ENTRIES_V1 16u
#define WIN32_REG_KEY_LEN_V1     48u
#define WIN32_REG_VALUE_LEN_V1   40u
#define WIN32_REG_DATA_LEN_V1    72u

#define WIN32_KEY_MAX 32u
#define WIN32_KEY_BASE 0x1000ULL

#define WIN32_HKEY_CURRENT_USER  0x80000001ULL
#define WIN32_HKEY_LOCAL_MACHINE 0x80000002ULL

#define WIN32_REG_SZ    1u
#define WIN32_REG_DWORD 4u

#define WIN32_ERROR_SUCCESS        0u
#define WIN32_ERROR_FILE_NOT_FOUND 2u
#define WIN32_ERROR_INVALID_PARAM  87u

/* A Windows handle to a file is this layer's task fd table with a tag in the
 * high bits, so WriteFile and CloseHandle can tell a file from a console and
 * from a window without a second table. */
#define WIN32_FILE_HANDLE   0x22000000u
#define WIN32_FILE_SLOTS    16u
#define WIN32_DLL_HANDLE    0x5E000000u
#define WIN32_FIND_HANDLE   0x23000000u
#define WIN32_FIND_SLOTS    4u

typedef struct {
  char   key[WIN32_REG_KEY_LEN];
  char   value[WIN32_REG_VALUE_LEN];
  UINT32 type;
  UINT32 len;
  UINT8  data[WIN32_REG_DATA_LEN];
} win32_reg_entry_t;

typedef struct {
  UINT32 magic;
  UINT32 version;
  UINT32 count;
  UINT32 pad;
  win32_reg_entry_t e[WIN32_REG_MAX_ENTRIES];
} win32_reg_file_t;

typedef struct {
  UINT8  used;
  UINT64 owner;
  char   path[WIN32_REG_KEY_LEN + 16u];
} win32_key_t;

/* Version 1 of the on-disk registry (16 entries) stays laid out here so an
 * existing volume is migrated in place instead of silently discarded. */
typedef struct {
  char   key[WIN32_REG_KEY_LEN_V1];
  char   value[WIN32_REG_VALUE_LEN_V1];
  UINT32 type;
  UINT32 len;
  UINT8  data[WIN32_REG_DATA_LEN_V1];
} win32_reg_entry_v1_t;

typedef struct {
  UINT32 magic;
  UINT32 version;
  UINT32 count;
  UINT32 pad;
  win32_reg_entry_v1_t e[WIN32_REG_MAX_ENTRIES_V1];
} win32_reg_file_v1_t;

_Static_assert(sizeof(win32_reg_entry_t) == 424u, "registry ABI drift");
_Static_assert(sizeof(win32_reg_file_t) == 27152u, "registry file ABI drift");
_Static_assert(sizeof(win32_reg_entry_v1_t) == 168u, "registry v1 ABI drift");
_Static_assert(sizeof(win32_reg_file_v1_t) == 2704u, "registry v1 file ABI drift");

static win32_reg_file_v1_t g_reg_v1;

static void win32_mem_owner_exit(UINT64 pid);
static void win32_gui_owner_exit(UINT64 pid);
static void win32_cwd_owner_exit(UINT64 pid);
static void win32_sync_owner_exit(UINT64 pid);
static UINT64 win32_builtin_handle(const char *name);
static const char *win32_builtin_dll_name(UINT32 index);
static void win32_api_ext(task_t *t, trap_frame_t *f, UINT32 api);
static void api_get_module_handle_a(trap_frame_t *f);
static void win32_display_path(const char *vfs, char *out, UINT32 cap);
static int win32_path_wide(task_t *t, UINT64 va, char *out, UINT32 cap);
static UINT32 win32_utf8_to_wide(const char *s, UINT32 sn, UINT16 *out,
                                 UINT32 wcap);
static UINT32 win32_wide_to_utf8(const UINT16 *w, UINT32 wn, char *out,
                                 UINT32 cap);
static int win32_read_wide_utf8(task_t *t, UINT64 va, char *out, UINT32 cap);
static int win32_write_wide_utf8(task_t *t, UINT64 va, const char *s,
                                 UINT32 cap_wchars, UINT32 *out_chars);
static UINT64 win32_put_scratch(task_t *t, const char *s);
static UINT64 win32_put_scratch2(task_t *t, const char *s);

static win32_reg_file_t g_reg;
static win32_key_t      g_keys[WIN32_KEY_MAX];
static int              g_save_failed;

/* API ids, in the order the thunks encode them. */
enum {
  WIN32_API_EXIT_PROCESS = 0,
  WIN32_API_GET_STD_HANDLE,
  WIN32_API_WRITE_FILE,
  WIN32_API_WRITE_CONSOLE,
  WIN32_API_SLEEP,
  WIN32_API_GET_TICK_COUNT64,
  WIN32_API_GET_TICK_COUNT,
  WIN32_API_GET_LAST_ERROR,
  WIN32_API_SET_LAST_ERROR,
  WIN32_API_GET_COMMAND_LINE,
  WIN32_API_GET_MODULE_HANDLE,
  WIN32_API_REG_OPEN_KEY_EX,
  WIN32_API_REG_QUERY_VALUE_EX,
  WIN32_API_REG_SET_VALUE_EX,
  WIN32_API_REG_CLOSE_KEY,
  /* Second block: the calls a program makes before it draws anything.
   * Memory, its own path, the clock and the machine description. */
  WIN32_API_GET_MODULE_FILE_NAME,
  WIN32_API_VIRTUAL_ALLOC,
  WIN32_API_VIRTUAL_FREE,
  WIN32_API_GET_PROCESS_HEAP,
  WIN32_API_HEAP_ALLOC,
  WIN32_API_HEAP_FREE,
  WIN32_API_GET_SYSTEM_TIME,
  /* GetLocalTime used to share the id above because the layer had no time
   * zone to apply. The first-boot wizard now picks one and the kernel keeps
   * it, so the two calls answer different things and each needs its own
   * handler: a program that reads GetLocalTime to stamp a file must see the
   * user's wall clock, not UTC. */
  WIN32_API_GET_LOCAL_TIME,
  WIN32_API_QUERY_PERFORMANCE_COUNTER,
  WIN32_API_QUERY_PERFORMANCE_FREQUENCY,
  WIN32_API_GET_CURRENT_PROCESS_ID,
  WIN32_API_GET_CURRENT_THREAD_ID,
  WIN32_API_IS_DEBUGGER_PRESENT,
  WIN32_API_GET_SYSTEM_INFO,
  WIN32_API_SET_UNHANDLED_EXCEPTION_FILTER,
  /* Third block: a window and a message loop. */
  WIN32_API_REGISTER_CLASS,
  WIN32_API_CREATE_WINDOW,
  WIN32_API_DESTROY_WINDOW,
  WIN32_API_SHOW_WINDOW,
  WIN32_API_GET_MESSAGE,
  WIN32_API_PEEK_MESSAGE,
  WIN32_API_DISPATCH_MESSAGE,
  WIN32_API_DEF_WINDOW_PROC,
  WIN32_API_TRANSLATE_MESSAGE,
  WIN32_API_GET_CLIENT_RECT,
  WIN32_API_GET_DC,
  WIN32_API_RELEASE_DC,
  WIN32_API_BEGIN_PAINT,
  WIN32_API_END_PAINT,
  WIN32_API_FILL_RECT,
  WIN32_API_TEXT_OUT,
  WIN32_API_SET_TEXT_COLOR,
  WIN32_API_CREATE_SOLID_BRUSH,
  /* Fourth block: thread-local storage and the screen description. A
   * program allocates a TLS index before it does anything else with the
   * C runtime, and asks for the screen size before it sizes a window. */
  WIN32_API_TLS_ALLOC,
  WIN32_API_TLS_FREE,
  WIN32_API_TLS_GET_VALUE,
  WIN32_API_TLS_SET_VALUE,
  WIN32_API_GET_SYSTEM_METRICS,
  /* Fifth block: the rest of what a painting program asks for before it
   * draws text - the font metrics it measures against, the stock brushes it
   * would otherwise have to create, and the invalidation that makes the
   * compositor repaint its client area. */
  WIN32_API_INVALIDATE_RECT,
  WIN32_API_GET_STOCK_OBJECT,
  WIN32_API_GET_TEXT_METRICS,
  /* Sixth block: the pen and the shapes it draws. A program that only fills
   * rectangles covers a UI made of boxes; one line of ink, an outline and an
   * ellipse are what turn boxes into a drawing, so the pen lives beside the
   * brush and every shape goes out as one display-list entry. */
  WIN32_API_SET_BK_MODE,
  WIN32_API_SET_BK_COLOR,
  WIN32_API_GET_TEXT_COLOR,
  WIN32_API_MOVE_TO_EX,
  WIN32_API_LINE_TO,
  WIN32_API_RECTANGLE,
  WIN32_API_ELLIPSE,
  WIN32_API_SET_PIXEL,
  WIN32_API_PAT_BLT,
  WIN32_API_CREATE_PEN,
  WIN32_API_SELECT_OBJECT,
  WIN32_API_DELETE_OBJECT,
  /* ... and the window half of the same block: end the loop, repaint now,
   * and read or write the caption. */
  WIN32_API_POST_QUIT_MESSAGE,
  WIN32_API_UPDATE_WINDOW,
  WIN32_API_SET_WINDOW_TEXT,
  WIN32_API_GET_WINDOW_TEXT,
  /* Seventh block: the rest of the message loop. A program posts messages to
   * itself, arms a timer, converts between client and screen coordinates,
   * measures a string before it lays it out, and asks the window for the
   * pointer it stashed there. */
  WIN32_API_POST_MESSAGE,
  WIN32_API_SEND_MESSAGE,
  WIN32_API_SET_TIMER,
  WIN32_API_KILL_TIMER,
  WIN32_API_GET_WINDOW_RECT,
  WIN32_API_CLIENT_TO_SCREEN,
  WIN32_API_SCREEN_TO_CLIENT,
  WIN32_API_GET_CURSOR_POS,
  WIN32_API_GET_WINDOW_LONG,
  WIN32_API_SET_WINDOW_LONG,
  /* Eighth block: text layout. Measuring, alignment, DrawTextA and the font
   * face the metrics describe. */
  WIN32_API_GET_TEXT_EXTENT_POINT,
  WIN32_API_SET_TEXT_ALIGN,
  WIN32_API_GET_TEXT_ALIGN,
  WIN32_API_DRAW_TEXT,
  WIN32_API_GET_TEXT_FACE,
  WIN32_API_SET_TEXT_CHAR_EXTRA,
  /* Ninth block: files and libraries. A program that can open, read, write
   * and enumerate files on the volume, and resolve a name at run time, is a
   * program that can do work rather than only draw. */
  WIN32_API_CREATE_FILE,
  WIN32_API_READ_FILE,
  WIN32_API_CLOSE_HANDLE,
  WIN32_API_GET_FILE_SIZE,
  WIN32_API_GET_FILE_ATTRIBUTES,
  WIN32_API_DELETE_FILE,
  WIN32_API_CREATE_DIRECTORY,
  WIN32_API_FIND_FIRST,
  WIN32_API_FIND_NEXT,
  WIN32_API_FIND_CLOSE,
  WIN32_API_LOAD_LIBRARY,
  WIN32_API_GET_PROC_ADDRESS,
  WIN32_API_FREE_LIBRARY,
  /* Tenth block: the window-side semantics a program uses once it is
   * interactive - it moves and resizes its own frame, and it takes the
   * keyboard deliberately instead of waiting for a click. */
  WIN32_API_MOVE_WINDOW,
  WIN32_API_SET_FOCUS,
  WIN32_API_GET_FOCUS,
  /* Eleventh block: ws2_32, started honestly. This kernel has no TCP/IP
   * stack yet, so what exists is the part that does not need one - the
   * version handshake a program calls first, the address conversions, and
   * error reporting - while every call that would need a transport answers
   * WSAENETDOWN instead of inventing a connection. */
  WIN32_API_WSA_STARTUP,
  WIN32_API_WSA_CLEANUP,
  WIN32_API_WSA_GET_LAST_ERROR,
  WIN32_API_WSA_SET_LAST_ERROR,
  WIN32_API_SOCKET,
  WIN32_API_CONNECT,
  WIN32_API_SEND,
  WIN32_API_RECV,
  WIN32_API_BIND,
  WIN32_API_LISTEN,
  WIN32_API_ACCEPT,
  WIN32_API_CLOSESOCKET,
  WIN32_API_GETHOSTBYNAME,
  WIN32_API_GETADDRINFO,
  WIN32_API_FREEADDRINFO,
  WIN32_API_SELECT,
  WIN32_API_IOCTLSOCKET,
  WIN32_API_INET_ADDR,
  WIN32_API_INET_NTOA,
  /* Twelfth block: controls. A dialog is a window with STATIC, BUTTON and
   * EDIT children; these are the calls that reach them. */
  WIN32_API_GET_DLG_ITEM,
  /* Thirteenth block: the modal box. It is the layer's own window, so it
   * exercises the controls without needing a dialog template. */
  WIN32_API_MESSAGE_BOX,
  /* Fourteenth block: menus. The bar is the layer's furniture drawn over the
   * client's top strip, and a click in it becomes WM_COMMAND. */
  WIN32_API_CREATE_MENU,
  WIN32_API_CREATE_POPUP_MENU,
  WIN32_API_APPEND_MENU,
  WIN32_API_GET_MENU_ITEM_COUNT,
  WIN32_API_SET_MENU,
  WIN32_API_GET_MENU,
  WIN32_API_DESTROY_MENU,
  WIN32_API_DRAW_MENU_BAR,
  WIN32_API_TRACK_POPUP_MENU,
  /* Console text color, used by self-hosted C++ programs that port
   * SetConsoleTextAttribute/FOREGROUND_* style output. */
  WIN32_API_SET_CONSOLE_TEXT_ATTR,
  /* Fifteenth block: resources. The image is mapped, so the tree in .rsrc
   * can be walked from here. */
  WIN32_API_FIND_RESOURCE,
  WIN32_API_LOAD_RESOURCE,
  WIN32_API_LOCK_RESOURCE,
  WIN32_API_SIZE_OF_RESOURCE,
  WIN32_API_LOAD_STRING,
  /* Sixteenth block: the version the layer reports. Installers and old
   * programs branch on this, and "run as Windows 7 / XP" is a compatibility
   * mode a registry value switches. */
  WIN32_API_GET_VERSION,
  WIN32_API_GET_VERSION_EX,
  WIN32_API_IS_WOW64_PROCESS,
  /* The version calls pair with this one: IsWow64Process takes a process
   * handle, and the pseudo handle for "this process" is what programs pass. */
  WIN32_API_GET_CURRENT_PROCESS,
  /* Seventeenth block: on-disk DLLs, module handles and Unicode variants. */
  WIN32_API_GET_MODULE_HANDLE_W,
  WIN32_API_GET_MODULE_HANDLE_EX_A,
  WIN32_API_GET_MODULE_HANDLE_EX_W,
  WIN32_API_LOAD_LIBRARY_W,
  WIN32_API_LOAD_LIBRARY_EX_A,
  WIN32_API_LOAD_LIBRARY_EX_W,
  WIN32_API_GET_MODULE_FILE_NAME_W,
  WIN32_API_GET_COMMAND_LINE_W,
  /* Eighteenth block: memory protection and synchronization primitives. */
  WIN32_API_VIRTUAL_PROTECT,
  WIN32_API_VIRTUAL_QUERY,
  WIN32_API_HEAP_REALLOC,
  WIN32_API_HEAP_SIZE,
  WIN32_API_LOCAL_ALLOC,
  WIN32_API_LOCAL_FREE,
  WIN32_API_GLOBAL_ALLOC,
  WIN32_API_GLOBAL_FREE,
  WIN32_API_HEAP_CREATE,
  WIN32_API_HEAP_DESTROY,
  WIN32_API_INITIALIZE_CRITICAL_SECTION,
  WIN32_API_INITIALIZE_CRITICAL_SECTION_AND_SPIN_COUNT,
  WIN32_API_INITIALIZE_CRITICAL_SECTION_EX,
  WIN32_API_ENTER_CRITICAL_SECTION,
  WIN32_API_LEAVE_CRITICAL_SECTION,
  WIN32_API_DELETE_CRITICAL_SECTION,
  WIN32_API_TRY_ENTER_CRITICAL_SECTION,
  WIN32_API_INITIALIZE_SLIST_HEAD,
  WIN32_API_INTERLOCKED_INCREMENT,
  WIN32_API_INTERLOCKED_DECREMENT,
  WIN32_API_INTERLOCKED_EXCHANGE,
  WIN32_API_INTERLOCKED_COMPARE_EXCHANGE,
  WIN32_API_INTERLOCKED_EXCHANGE_ADD,
  WIN32_API_INTERLOCKED_INCREMENT64,
  WIN32_API_INTERLOCKED_DECREMENT64,
  WIN32_API_INTERLOCKED_EXCHANGE64,
  WIN32_API_INTERLOCKED_COMPARE_EXCHANGE64,
  /* Nineteenth block: character conversion and system strings. */
  WIN32_API_MULTI_BYTE_TO_WIDE_CHAR,
  WIN32_API_WIDE_CHAR_TO_MULTI_BYTE,
  WIN32_API_GET_ACP,
  WIN32_API_GET_OEMCP,
  WIN32_API_IS_DBCS_LEAD_BYTE_EX,
  WIN32_API_GET_ENVIRONMENT_VARIABLE_A,
  WIN32_API_GET_ENVIRONMENT_VARIABLE_W,
  WIN32_API_GET_TEMP_PATH_A,
  WIN32_API_GET_TEMP_PATH_W,
  WIN32_API_GET_WINDOWS_DIRECTORY_A,
  WIN32_API_GET_WINDOWS_DIRECTORY_W,
  WIN32_API_GET_SYSTEM_DIRECTORY_A,
  WIN32_API_GET_SYSTEM_DIRECTORY_W,
  WIN32_API_GET_CURRENT_DIRECTORY_A,
  WIN32_API_SET_CURRENT_DIRECTORY_A,
  WIN32_API_GET_FULL_PATH_NAME_A,
  WIN32_API_LSTR_LEN_A,
  WIN32_API_LSTR_LEN_W,
  WIN32_API_LSTR_CPY_A,
  WIN32_API_LSTR_CPY_W,
  WIN32_API_LSTR_CMP_A,
  WIN32_API_LSTR_CMPI_A,
  WIN32_API_LSTR_CAT_A,
  WIN32_API_WRITE_CONSOLE_W,
  WIN32_API_GET_SYSTEM_TIME_AS_FILE_TIME,
  WIN32_API_GET_PROCESS_TIMES,
  WIN32_API_GET_USER_NAME_A,
  WIN32_API_GET_COMPUTER_NAME_A,
  WIN32_API_GET_SYSTEM_DEFAULT_LCID,
  WIN32_API_GET_USER_DEFAULT_LCID,
  WIN32_API_GET_USER_DEFAULT_LANG_ID,
  WIN32_API_GET_LOGICAL_DRIVES,
  WIN32_API_GET_DRIVE_TYPE_A,
  /* Twentieth block: file APIs a normal Windows executable imports. */
  WIN32_API_CREATE_FILE_W,
  WIN32_API_GET_FILE_ATTRIBUTES_W,
  WIN32_API_GET_FILE_SIZE_EX,
  WIN32_API_SET_FILE_POINTER,
  WIN32_API_SET_FILE_POINTER_EX,
  WIN32_API_SET_END_OF_FILE,
  WIN32_API_FLUSH_FILE_BUFFERS,
  WIN32_API_GET_FILE_TYPE,
  WIN32_API_MOVE_FILE_A,
  WIN32_API_COPY_FILE_A,
  WIN32_API_REMOVE_DIRECTORY_A,
  WIN32_API_FIND_FIRST_FILE_W,
  /* Twenty-first block: minimal shell and COM entry points. */
  WIN32_API_CO_INITIALIZE,
  WIN32_API_CO_INITIALIZE_EX,
  WIN32_API_CO_UNINITIALIZE,
  WIN32_API_CO_TASK_MEM_ALLOC,
  WIN32_API_CO_TASK_MEM_FREE,
  WIN32_API_CO_TASK_MEM_REALLOC,
  WIN32_API_SHELL_EXECUTE_A,
  WIN32_API_SH_GET_FOLDER_PATH_A,
  WIN32_API_SH_GET_FOLDER_PATH_W,
  /* Twenty-second block: C runtime exports (msvcrt/ucrtbase). */
  WIN32_API_CRT_MALLOC,
  WIN32_API_CRT_CALLOC,
  WIN32_API_CRT_REALLOC,
  WIN32_API_CRT_FREE,
  WIN32_API_CRT_MEMCPY,
  WIN32_API_CRT_MEMMOVE,
  WIN32_API_CRT_MEMSET,
  WIN32_API_CRT_MEMCMP,
  WIN32_API_CRT_MEMCHR,
  WIN32_API_CRT_STRLEN,
  WIN32_API_CRT_STRNLEN,
  WIN32_API_CRT_STRCMP,
  WIN32_API_CRT_STRNCMP,
  WIN32_API_CRT_STRICMP,
  WIN32_API_CRT_STRNICMP,
  WIN32_API_CRT_STRCPY,
  WIN32_API_CRT_STRNCPY,
  WIN32_API_CRT_STRCAT,
  WIN32_API_CRT_STRCHR,
  WIN32_API_CRT_STRRCHR,
  WIN32_API_CRT_STRSTR,
  WIN32_API_CRT_WCSLEN,
  WIN32_API_CRT_WCSCPY,
  WIN32_API_CRT_WCSCMP,
  WIN32_API_CRT_WCSICMP,
  WIN32_API_CRT_ATOI,
  WIN32_API_CRT_ATOL,
  WIN32_API_CRT_STRTOL,
  WIN32_API_CRT_STRTOUL,
  WIN32_API_CRT_ABS,
  WIN32_API_CRT_LABS,
  WIN32_API_CRT_PRINTF,
  WIN32_API_CRT_FPRINTF,
  WIN32_API_CRT_VFPRINTF,
  WIN32_API_CRT_SPRINTF,
  WIN32_API_CRT_SNPRINTF,
  WIN32_API_CRT_VSNPRINTF,
  WIN32_API_CRT_STDIO_COMMON_VFPRINTF,
  WIN32_API_CRT_PUTS,
  WIN32_API_CRT_PUTCHAR,
  WIN32_API_CRT_FPUTC,
  WIN32_API_CRT_FPUTS,
  WIN32_API_CRT_FFLUSH,
  WIN32_API_CRT_SETVBUF,
  WIN32_API_CRT_EXIT,
  WIN32_API_CRT_ABORT,
  WIN32_API_CRT_ATEXIT,
  WIN32_API_CRT_INITTERM,
  WIN32_API_CRT_GETMAINARGS,
  WIN32_API_CRT_IOB_FUNC,
  WIN32_API_CRT_ERRNO,
  WIN32_API_CRT_LC_CODEPAGE,
  WIN32_API_CRT_MB_CUR_MAX,
  WIN32_API_CRT_LOCALECONV,
  WIN32_API_CRT_STRERROR,
  WIN32_API_CRT_TIME,
  WIN32_API_CRT_CLOCK,
  WIN32_API_CRT_RAND,
  WIN32_API_CRT_SRAND,
  WIN32_API_CRT_NOOP_ARG,
  WIN32_API_CRT_NOOP_VOID,
  WIN32_API_CRT_FPRESET,
  WIN32_API_CRT_INVALID_PARAMETER_HANDLER,
  WIN32_API_CRT_XCPT_FILTER,
  WIN32_API_CRT_SET_APP_TYPE,
  WIN32_API_CRT_SET_USERMATHERR,
  WIN32_API_CRT_AMSG_EXIT,
  /* Twenty-third block: registry v2. Wider limits, Unicode names, creation and
   * enumeration. Installers open and enumerate keys, not just read one seed
   * value, so the flat table grew from 16 to 64 entries and 256-byte data. */
  WIN32_API_REG_OPEN_KEY_EX_W,
  WIN32_API_REG_CREATE_KEY_EX_A,
  WIN32_API_REG_CREATE_KEY_EX_W,
  WIN32_API_REG_QUERY_VALUE_EX_W,
  WIN32_API_REG_SET_VALUE_EX_W,
  WIN32_API_REG_DELETE_KEY_A,
  WIN32_API_REG_DELETE_KEY_W,
  WIN32_API_REG_DELETE_VALUE_A,
  WIN32_API_REG_DELETE_VALUE_W,
  WIN32_API_REG_ENUM_KEY_EX_A,
  WIN32_API_REG_ENUM_KEY_EX_W,
  WIN32_API_REG_ENUM_VALUE_A,
  WIN32_API_REG_ENUM_VALUE_W,
  WIN32_API_REG_QUERY_INFO_KEY_A,
  WIN32_API_REG_QUERY_INFO_KEY_W,
  WIN32_API_REG_FLUSH_KEY,
  /* Twenty-fourth block: Unicode file-system surface. FindFirstFileW used to
   * be a deliberate stub; these calls complete the W half and the Ex/file
   * management entry points that installers and modern Win32 programs use. */
  WIN32_API_FIND_NEXT_FILE_W,
  WIN32_API_FIND_FIRST_FILE_EX_A,
  WIN32_API_FIND_FIRST_FILE_EX_W,
  WIN32_API_DELETE_FILE_W,
  WIN32_API_CREATE_DIRECTORY_W,
  WIN32_API_REMOVE_DIRECTORY_W,
  WIN32_API_MOVE_FILE_W,
  WIN32_API_COPY_FILE_W,
  WIN32_API_MOVE_FILE_EX_A,
  WIN32_API_MOVE_FILE_EX_W,
  WIN32_API_COPY_FILE_EX_W,
  WIN32_API_GET_CURRENT_DIRECTORY_W,
  WIN32_API_SET_CURRENT_DIRECTORY_W,
  WIN32_API_GET_FULL_PATH_NAME_W,
  WIN32_API_GET_FILE_ATTRIBUTES_EX_A,
  WIN32_API_GET_FILE_ATTRIBUTES_EX_W,
  WIN32_API_SET_FILE_ATTRIBUTES_A,
  WIN32_API_SET_FILE_ATTRIBUTES_W,
  WIN32_API_GET_TEMP_FILE_NAME_A,
  WIN32_API_GET_TEMP_FILE_NAME_W,
  WIN32_API_GET_DISK_FREE_SPACE_EX_W,
  /* Twenty-fifth block: synchronization primitives. The layer is still
   * single-threaded, so an unsignaled wait reports a timeout instead of
   * parking forever; signaled events, mutexes and semaphores work and let
   * serial initialization code run. */
  WIN32_API_CREATE_EVENT_A,
  WIN32_API_CREATE_EVENT_W,
  WIN32_API_SET_EVENT,
  WIN32_API_RESET_EVENT,
  WIN32_API_WAIT_FOR_SINGLE_OBJECT,
  WIN32_API_WAIT_FOR_SINGLE_OBJECT_EX,
  WIN32_API_CREATE_MUTEX_A,
  WIN32_API_CREATE_MUTEX_W,
  WIN32_API_RELEASE_MUTEX,
  WIN32_API_CREATE_SEMAPHORE_A,
  WIN32_API_CREATE_SEMAPHORE_W,
  WIN32_API_RELEASE_SEMAPHORE,
  WIN32_API_WAIT_FOR_MULTIPLE_OBJECTS,
  WIN32_API_GET_EXIT_CODE_PROCESS,
  /* Twenty-sixth block: system information and environment strings in the
   * Unicode forms programs actually link against. */
  WIN32_API_GET_VERSION_EX_W,
  WIN32_API_GET_NATIVE_SYSTEM_INFO,
  WIN32_API_IS_PROCESSOR_FEATURE_PRESENT,
  WIN32_API_GET_SYSTEM_TIME_PRECISE_AS_FILE_TIME,
  WIN32_API_GET_STARTUP_INFO_A,
  WIN32_API_GET_STARTUP_INFO_W,
  WIN32_API_GET_ENVIRONMENT_STRINGS_A,
  WIN32_API_GET_ENVIRONMENT_STRINGS_W,
  WIN32_API_FREE_ENVIRONMENT_STRINGS_A,
  WIN32_API_FREE_ENVIRONMENT_STRINGS_W,
  WIN32_API_EXPAND_ENVIRONMENT_STRINGS_A,
  WIN32_API_EXPAND_ENVIRONMENT_STRINGS_W,
  WIN32_API_GET_USER_NAME_W,
  WIN32_API_GET_COMPUTER_NAME_W,
  WIN32_API_GET_CP_INFO,
  /* Twenty-seventh block: shell and shlwapi path helpers plus the remaining
   * string helpers. Small but widely imported by GUI programs and setup
   * bootstraps. */
  WIN32_API_COMMAND_LINE_TO_ARGV_W,
  WIN32_API_SHELL_EXECUTE_W,
  WIN32_API_PATH_FILE_EXISTS_W,
  WIN32_API_PATH_IS_DIRECTORY_W,
  WIN32_API_PATH_REMOVE_FILE_SPEC_W,
  WIN32_API_PATH_FIND_FILE_NAME_W,
  WIN32_API_PATH_COMBINE_W,
  WIN32_API_PATH_STRIP_PATH_W,
  WIN32_API_PATH_APPEND_W,
  WIN32_API_PATH_ADD_EXTENSION_W,
  WIN32_API_LSTR_CMP_W,
  WIN32_API_LSTR_CMPI_W,
  WIN32_API_LSTR_CAT_W,
  WIN32_API_LSTR_CPY_N_A,
  WIN32_API_LSTR_CPY_N_W,
  /* Twenty-eighth block: WPS Office compatibility. Unicode window and
   * message entry points (A/W), GDI fonts and DCs, locale/codepage,
   * shell known folders, OLE activation stubs, IMM32 input methods,
   * visual themes, DWM composition and winmm timers/sounds. */
  WIN32_API_GET_USER_DEFAULT_UILANGUAGE,
  WIN32_API_GET_SYSTEM_DEFAULT_UILANGUAGE,
  WIN32_API_GET_SYSTEM_DEFAULT_LANG_ID,
  WIN32_API_GET_LOCALE_INFO_W,
  WIN32_API_GET_LOCALE_INFO_A,
  WIN32_API_GET_STRING_TYPE_W,
  WIN32_API_IS_VALID_LOCALE,
  WIN32_API_REGISTER_WINDOW_MESSAGE_W,
  WIN32_API_REGISTER_CLASS_EX_W,
  WIN32_API_CREATE_WINDOW_EX_W,
  WIN32_API_MESSAGE_BOX_W,
  WIN32_API_FIND_WINDOW_A,
  WIN32_API_FIND_WINDOW_W,
  WIN32_API_GET_CLASS_NAME_A,
  WIN32_API_GET_CLASS_NAME_W,
  WIN32_API_GET_WINDOW_THREAD_PROCESS_ID,
  WIN32_API_IS_WINDOW,
  WIN32_API_GET_ACTIVE_WINDOW,
  WIN32_API_GET_FOREGROUND_WINDOW,
  WIN32_API_GET_SYS_COLOR,
  WIN32_API_LOAD_CURSOR_W,
  WIN32_API_LOAD_ICON_W,
  WIN32_API_SET_WINDOW_TEXT_W,
  WIN32_API_GET_WINDOW_TEXT_W,
  WIN32_API_GET_WINDOW_TEXT_LENGTH_W,
  WIN32_API_DRAW_TEXT_W,
  WIN32_API_GET_MESSAGE_W,
  WIN32_API_PEEK_MESSAGE_W,
  WIN32_API_DISPATCH_MESSAGE_W,
  WIN32_API_DEF_WINDOW_PROC_W,
  WIN32_API_POST_MESSAGE_W,
  WIN32_API_SEND_MESSAGE_W,
  WIN32_API_CHAR_UPPER_W,
  WIN32_API_CHAR_LOWER_W,
  WIN32_API_CHAR_UPPER_BUFF_W,
  WIN32_API_CHAR_LOWER_BUFF_W,
  WIN32_API_CREATE_FONT_W,
  WIN32_API_CREATE_FONT_INDIRECT_W,
  WIN32_API_GET_OBJECT_W,
  WIN32_API_GET_DEVICE_CAPS,
  WIN32_API_CREATE_COMPATIBLE_DC,
  WIN32_API_CREATE_COMPATIBLE_BITMAP,
  WIN32_API_DELETE_DC,
  WIN32_API_BIT_BLT,
  WIN32_API_GET_TEXT_FACE_W,
  WIN32_API_TEXT_OUT_W,
  WIN32_API_GET_TEXT_EXTENT_POINT32_W,
  WIN32_API_SH_GET_KNOWN_FOLDER_PATH,
  WIN32_API_SH_GET_SPECIAL_FOLDER_PATH_W,
  WIN32_API_IS_USER_AN_ADMIN,
  WIN32_API_OLE_INITIALIZE,
  WIN32_API_OLE_UNINITIALIZE,
  WIN32_API_CO_CREATE_INSTANCE,
  WIN32_API_IMM_GET_CONTEXT,
  WIN32_API_IMM_RELEASE_CONTEXT,
  WIN32_API_IMM_GET_OPEN_STATUS,
  WIN32_API_IMM_SET_OPEN_STATUS,
  WIN32_API_IMM_GET_DEFAULT_IME_WND,
  WIN32_API_IMM_NOTIFY_IME,
  WIN32_API_IMM_ASSOCIATE_CONTEXT,
  WIN32_API_IMM_GET_CONVERSION_STATUS,
  WIN32_API_IMM_SET_CONVERSION_STATUS,
  WIN32_API_IS_APP_THEMED,
  WIN32_API_IS_THEME_ACTIVE,
  WIN32_API_OPEN_THEME_DATA,
  WIN32_API_CLOSE_THEME_DATA,
  WIN32_API_DWM_IS_COMPOSITION_ENABLED,
  WIN32_API_DWM_EXTEND_FRAME_INTO_CLIENT_AREA,
  WIN32_API_DWM_SET_WINDOW_ATTRIBUTE,
  WIN32_API_TIME_GET_TIME,
  WIN32_API_PLAY_SOUND_W,
};

typedef struct {
  const char *dll;
  const char *fn;
  UINT32      id;
} win32_api_t;

static const win32_api_t g_api[] = {
    {"kernel32.dll", "ExitProcess", WIN32_API_EXIT_PROCESS},
    {"kernel32.dll", "GetStdHandle", WIN32_API_GET_STD_HANDLE},
    {"kernel32.dll", "WriteFile", WIN32_API_WRITE_FILE},
    {"kernel32.dll", "WriteConsoleA", WIN32_API_WRITE_CONSOLE},
    {"kernel32.dll", "Sleep", WIN32_API_SLEEP},
    {"kernel32.dll", "GetTickCount64", WIN32_API_GET_TICK_COUNT64},
    {"kernel32.dll", "GetTickCount", WIN32_API_GET_TICK_COUNT},
    {"kernel32.dll", "GetLastError", WIN32_API_GET_LAST_ERROR},
    {"kernel32.dll", "SetLastError", WIN32_API_SET_LAST_ERROR},
    {"kernel32.dll", "GetCommandLineA", WIN32_API_GET_COMMAND_LINE},
    {"kernel32.dll", "GetModuleHandleA", WIN32_API_GET_MODULE_HANDLE},
    {"advapi32.dll", "RegOpenKeyExA", WIN32_API_REG_OPEN_KEY_EX},
    {"advapi32.dll", "RegQueryValueExA", WIN32_API_REG_QUERY_VALUE_EX},
    {"advapi32.dll", "RegSetValueExA", WIN32_API_REG_SET_VALUE_EX},
    {"advapi32.dll", "RegCloseKey", WIN32_API_REG_CLOSE_KEY},
    {"kernel32.dll", "GetModuleFileNameA", WIN32_API_GET_MODULE_FILE_NAME},
    {"kernel32.dll", "VirtualAlloc", WIN32_API_VIRTUAL_ALLOC},
    {"kernel32.dll", "VirtualFree", WIN32_API_VIRTUAL_FREE},
    {"kernel32.dll", "GetProcessHeap", WIN32_API_GET_PROCESS_HEAP},
    {"kernel32.dll", "HeapAlloc", WIN32_API_HEAP_ALLOC},
    {"kernel32.dll", "HeapFree", WIN32_API_HEAP_FREE},
    {"kernel32.dll", "GetSystemTime", WIN32_API_GET_SYSTEM_TIME},
    {"kernel32.dll", "GetLocalTime", WIN32_API_GET_LOCAL_TIME},
    {"kernel32.dll", "QueryPerformanceCounter", WIN32_API_QUERY_PERFORMANCE_COUNTER},
    {"kernel32.dll", "QueryPerformanceFrequency", WIN32_API_QUERY_PERFORMANCE_FREQUENCY},
    {"kernel32.dll", "GetCurrentProcessId", WIN32_API_GET_CURRENT_PROCESS_ID},
    {"kernel32.dll", "GetCurrentThreadId", WIN32_API_GET_CURRENT_THREAD_ID},
    {"kernel32.dll", "IsDebuggerPresent", WIN32_API_IS_DEBUGGER_PRESENT},
    {"kernel32.dll", "GetSystemInfo", WIN32_API_GET_SYSTEM_INFO},
    {"kernel32.dll", "SetUnhandledExceptionFilter", WIN32_API_SET_UNHANDLED_EXCEPTION_FILTER},
    /* Third block: the window. A program that draws registers a class,
     * opens a window, pumps messages and paints into it. user32 owns the
     * message and window half, gdi32 the pixels. */
    {"user32.dll", "RegisterClassExA", WIN32_API_REGISTER_CLASS},
    {"user32.dll", "CreateWindowExA", WIN32_API_CREATE_WINDOW},
    {"user32.dll", "DestroyWindow", WIN32_API_DESTROY_WINDOW},
    {"user32.dll", "ShowWindow", WIN32_API_SHOW_WINDOW},
    {"user32.dll", "GetMessageA", WIN32_API_GET_MESSAGE},
    {"user32.dll", "PeekMessageA", WIN32_API_PEEK_MESSAGE},
    {"user32.dll", "DispatchMessageA", WIN32_API_DISPATCH_MESSAGE},
    {"user32.dll", "DefWindowProcA", WIN32_API_DEF_WINDOW_PROC},
    {"user32.dll", "TranslateMessage", WIN32_API_TRANSLATE_MESSAGE},
    {"user32.dll", "GetClientRect", WIN32_API_GET_CLIENT_RECT},
    {"user32.dll", "GetDC", WIN32_API_GET_DC},
    {"user32.dll", "ReleaseDC", WIN32_API_RELEASE_DC},
    {"user32.dll", "BeginPaint", WIN32_API_BEGIN_PAINT},
    {"user32.dll", "EndPaint", WIN32_API_END_PAINT},
    {"gdi32.dll", "FillRect", WIN32_API_FILL_RECT},
    {"gdi32.dll", "TextOutA", WIN32_API_TEXT_OUT},
    {"gdi32.dll", "SetTextColor", WIN32_API_SET_TEXT_COLOR},
    {"gdi32.dll", "CreateSolidBrush", WIN32_API_CREATE_SOLID_BRUSH},
    {"kernel32.dll", "TlsAlloc", WIN32_API_TLS_ALLOC},
    {"kernel32.dll", "TlsFree", WIN32_API_TLS_FREE},
    {"kernel32.dll", "TlsGetValue", WIN32_API_TLS_GET_VALUE},
    {"kernel32.dll", "TlsSetValue", WIN32_API_TLS_SET_VALUE},
    {"user32.dll", "GetSystemMetrics", WIN32_API_GET_SYSTEM_METRICS},
    {"user32.dll", "InvalidateRect", WIN32_API_INVALIDATE_RECT},
    {"gdi32.dll", "GetStockObject", WIN32_API_GET_STOCK_OBJECT},
    {"gdi32.dll", "GetTextMetricsA", WIN32_API_GET_TEXT_METRICS},
    /* Sixth block: pen state and shapes. */
    {"gdi32.dll", "SetBkMode", WIN32_API_SET_BK_MODE},
    {"gdi32.dll", "SetBkColor", WIN32_API_SET_BK_COLOR},
    {"gdi32.dll", "GetTextColor", WIN32_API_GET_TEXT_COLOR},
    {"gdi32.dll", "MoveToEx", WIN32_API_MOVE_TO_EX},
    {"gdi32.dll", "LineTo", WIN32_API_LINE_TO},
    {"gdi32.dll", "Rectangle", WIN32_API_RECTANGLE},
    {"gdi32.dll", "Ellipse", WIN32_API_ELLIPSE},
    {"gdi32.dll", "SetPixel", WIN32_API_SET_PIXEL},
    {"gdi32.dll", "PatBlt", WIN32_API_PAT_BLT},
    {"gdi32.dll", "CreatePen", WIN32_API_CREATE_PEN},
    {"gdi32.dll", "SelectObject", WIN32_API_SELECT_OBJECT},
    {"gdi32.dll", "DeleteObject", WIN32_API_DELETE_OBJECT},
    {"user32.dll", "PostQuitMessage", WIN32_API_POST_QUIT_MESSAGE},
    {"user32.dll", "UpdateWindow", WIN32_API_UPDATE_WINDOW},
    {"user32.dll", "SetWindowTextA", WIN32_API_SET_WINDOW_TEXT},
    {"user32.dll", "GetWindowTextA", WIN32_API_GET_WINDOW_TEXT},
    /* Seventh block: the loop itself - posted messages, timers, coordinate
     * conversion, the pointer, and the per-window 64-bit value. */
    {"user32.dll", "PostMessageA", WIN32_API_POST_MESSAGE},
    {"user32.dll", "SendMessageA", WIN32_API_SEND_MESSAGE},
    {"user32.dll", "SetTimer", WIN32_API_SET_TIMER},
    {"user32.dll", "KillTimer", WIN32_API_KILL_TIMER},
    {"user32.dll", "GetWindowRect", WIN32_API_GET_WINDOW_RECT},
    {"user32.dll", "ClientToScreen", WIN32_API_CLIENT_TO_SCREEN},
    {"user32.dll", "ScreenToClient", WIN32_API_SCREEN_TO_CLIENT},
    {"user32.dll", "GetCursorPos", WIN32_API_GET_CURSOR_POS},
    {"user32.dll", "GetWindowLongPtrA", WIN32_API_GET_WINDOW_LONG},
    {"user32.dll", "SetWindowLongPtrA", WIN32_API_SET_WINDOW_LONG},
    {"gdi32.dll", "GetTextExtentPoint32A", WIN32_API_GET_TEXT_EXTENT_POINT},
    {"gdi32.dll", "SetTextAlign", WIN32_API_SET_TEXT_ALIGN},
    {"gdi32.dll", "GetTextAlign", WIN32_API_GET_TEXT_ALIGN},
    {"user32.dll", "DrawTextA", WIN32_API_DRAW_TEXT},
    {"gdi32.dll", "GetTextFaceA", WIN32_API_GET_TEXT_FACE},
    {"gdi32.dll", "SetTextCharacterExtra", WIN32_API_SET_TEXT_CHAR_EXTRA},
    /* Ninth block: the volume and the library table. */
    {"kernel32.dll", "CreateFileA", WIN32_API_CREATE_FILE},
    {"kernel32.dll", "ReadFile", WIN32_API_READ_FILE},
    {"kernel32.dll", "CloseHandle", WIN32_API_CLOSE_HANDLE},
    {"kernel32.dll", "GetFileSize", WIN32_API_GET_FILE_SIZE},
    {"kernel32.dll", "GetFileAttributesA", WIN32_API_GET_FILE_ATTRIBUTES},
    {"kernel32.dll", "DeleteFileA", WIN32_API_DELETE_FILE},
    {"kernel32.dll", "CreateDirectoryA", WIN32_API_CREATE_DIRECTORY},
    {"kernel32.dll", "FindFirstFileA", WIN32_API_FIND_FIRST},
    {"kernel32.dll", "FindNextFileA", WIN32_API_FIND_NEXT},
    {"kernel32.dll", "FindClose", WIN32_API_FIND_CLOSE},
    {"kernel32.dll", "LoadLibraryA", WIN32_API_LOAD_LIBRARY},
    {"kernel32.dll", "GetProcAddress", WIN32_API_GET_PROC_ADDRESS},
    {"kernel32.dll", "GetVersion", WIN32_API_GET_VERSION},
    {"kernel32.dll", "GetVersionExA", WIN32_API_GET_VERSION_EX},
    {"kernel32.dll", "IsWow64Process", WIN32_API_IS_WOW64_PROCESS},
    {"kernel32.dll", "GetCurrentProcess", WIN32_API_GET_CURRENT_PROCESS},
    {"kernel32.dll", "FreeLibrary", WIN32_API_FREE_LIBRARY},
    {"user32.dll", "MoveWindow", WIN32_API_MOVE_WINDOW},
    {"user32.dll", "SetFocus", WIN32_API_SET_FOCUS},
    {"user32.dll", "GetFocus", WIN32_API_GET_FOCUS},
    /* Eleventh block: ws2_32. The handshake and the conversions work; the
     * transport calls fail, because there is no transport. */
    {"ws2_32.dll", "WSAStartup", WIN32_API_WSA_STARTUP},
    {"ws2_32.dll", "WSACleanup", WIN32_API_WSA_CLEANUP},
    {"ws2_32.dll", "WSAGetLastError", WIN32_API_WSA_GET_LAST_ERROR},
    {"ws2_32.dll", "WSASetLastError", WIN32_API_WSA_SET_LAST_ERROR},
    {"ws2_32.dll", "socket", WIN32_API_SOCKET},
    {"ws2_32.dll", "connect", WIN32_API_CONNECT},
    {"ws2_32.dll", "send", WIN32_API_SEND},
    {"ws2_32.dll", "recv", WIN32_API_RECV},
    {"ws2_32.dll", "bind", WIN32_API_BIND},
    {"ws2_32.dll", "listen", WIN32_API_LISTEN},
    {"ws2_32.dll", "accept", WIN32_API_ACCEPT},
    {"ws2_32.dll", "closesocket", WIN32_API_CLOSESOCKET},
    {"ws2_32.dll", "gethostbyname", WIN32_API_GETHOSTBYNAME},
    {"ws2_32.dll", "getaddrinfo", WIN32_API_GETADDRINFO},
    {"ws2_32.dll", "freeaddrinfo", WIN32_API_FREEADDRINFO},
    {"ws2_32.dll", "select", WIN32_API_SELECT},
    {"ws2_32.dll", "ioctlsocket", WIN32_API_IOCTLSOCKET},
    {"ws2_32.dll", "inet_addr", WIN32_API_INET_ADDR},
    {"ws2_32.dll", "inet_ntoa", WIN32_API_INET_NTOA},
    {"user32.dll", "GetDlgItem", WIN32_API_GET_DLG_ITEM},
    {"user32.dll", "MessageBoxA", WIN32_API_MESSAGE_BOX},
    {"user32.dll", "CreateMenu", WIN32_API_CREATE_MENU},
    {"user32.dll", "CreatePopupMenu", WIN32_API_CREATE_POPUP_MENU},
    {"user32.dll", "AppendMenuA", WIN32_API_APPEND_MENU},
    {"user32.dll", "GetMenuItemCount", WIN32_API_GET_MENU_ITEM_COUNT},
    {"user32.dll", "SetMenu", WIN32_API_SET_MENU},
    {"user32.dll", "GetMenu", WIN32_API_GET_MENU},
    {"user32.dll", "DestroyMenu", WIN32_API_DESTROY_MENU},
    {"user32.dll", "DrawMenuBar", WIN32_API_DRAW_MENU_BAR},
    {"user32.dll", "TrackPopupMenu", WIN32_API_TRACK_POPUP_MENU},
    {"kernel32.dll", "SetConsoleTextAttribute", WIN32_API_SET_CONSOLE_TEXT_ATTR},
    {"kernel32.dll", "FindResourceA", WIN32_API_FIND_RESOURCE},
    {"kernel32.dll", "LoadResource", WIN32_API_LOAD_RESOURCE},
    {"kernel32.dll", "LockResource", WIN32_API_LOCK_RESOURCE},
    {"kernel32.dll", "SizeofResource", WIN32_API_SIZE_OF_RESOURCE},
    {"kernel32.dll", "LoadStringA", WIN32_API_LOAD_STRING},
    /* Seventeenth block: module handles and disk DLLs. */
    {"kernel32.dll", "GetModuleHandleW", WIN32_API_GET_MODULE_HANDLE_W},
    {"kernel32.dll", "GetModuleHandleExA", WIN32_API_GET_MODULE_HANDLE_EX_A},
    {"kernel32.dll", "GetModuleHandleExW", WIN32_API_GET_MODULE_HANDLE_EX_W},
    {"kernel32.dll", "LoadLibraryW", WIN32_API_LOAD_LIBRARY_W},
    {"kernel32.dll", "LoadLibraryExA", WIN32_API_LOAD_LIBRARY_EX_A},
    {"kernel32.dll", "LoadLibraryExW", WIN32_API_LOAD_LIBRARY_EX_W},
    {"kernel32.dll", "GetModuleFileNameW", WIN32_API_GET_MODULE_FILE_NAME_W},
    {"kernel32.dll", "GetCommandLineW", WIN32_API_GET_COMMAND_LINE_W},
    /* Eighteenth block: memory protection and synchronization. */
    {"kernel32.dll", "VirtualProtect", WIN32_API_VIRTUAL_PROTECT},
    {"kernel32.dll", "VirtualQuery", WIN32_API_VIRTUAL_QUERY},
    {"kernel32.dll", "HeapReAlloc", WIN32_API_HEAP_REALLOC},
    {"kernel32.dll", "HeapSize", WIN32_API_HEAP_SIZE},
    {"kernel32.dll", "HeapCreate", WIN32_API_HEAP_CREATE},
    {"kernel32.dll", "HeapDestroy", WIN32_API_HEAP_DESTROY},
    {"kernel32.dll", "LocalAlloc", WIN32_API_LOCAL_ALLOC},
    {"kernel32.dll", "LocalFree", WIN32_API_LOCAL_FREE},
    {"kernel32.dll", "GlobalAlloc", WIN32_API_GLOBAL_ALLOC},
    {"kernel32.dll", "GlobalFree", WIN32_API_GLOBAL_FREE},
    {"kernel32.dll", "InitializeCriticalSection", WIN32_API_INITIALIZE_CRITICAL_SECTION},
    {"kernel32.dll", "InitializeCriticalSectionAndSpinCount", WIN32_API_INITIALIZE_CRITICAL_SECTION_AND_SPIN_COUNT},
    {"kernel32.dll", "InitializeCriticalSectionEx", WIN32_API_INITIALIZE_CRITICAL_SECTION_EX},
    {"kernel32.dll", "EnterCriticalSection", WIN32_API_ENTER_CRITICAL_SECTION},
    {"kernel32.dll", "LeaveCriticalSection", WIN32_API_LEAVE_CRITICAL_SECTION},
    {"kernel32.dll", "DeleteCriticalSection", WIN32_API_DELETE_CRITICAL_SECTION},
    {"kernel32.dll", "TryEnterCriticalSection", WIN32_API_TRY_ENTER_CRITICAL_SECTION},
    {"kernel32.dll", "InitializeSListHead", WIN32_API_INITIALIZE_SLIST_HEAD},
    {"kernel32.dll", "InterlockedIncrement", WIN32_API_INTERLOCKED_INCREMENT},
    {"kernel32.dll", "InterlockedDecrement", WIN32_API_INTERLOCKED_DECREMENT},
    {"kernel32.dll", "InterlockedExchange", WIN32_API_INTERLOCKED_EXCHANGE},
    {"kernel32.dll", "InterlockedCompareExchange", WIN32_API_INTERLOCKED_COMPARE_EXCHANGE},
    {"kernel32.dll", "InterlockedExchangeAdd", WIN32_API_INTERLOCKED_EXCHANGE_ADD},
    {"kernel32.dll", "InterlockedIncrement64", WIN32_API_INTERLOCKED_INCREMENT64},
    {"kernel32.dll", "InterlockedDecrement64", WIN32_API_INTERLOCKED_DECREMENT64},
    {"kernel32.dll", "InterlockedExchange64", WIN32_API_INTERLOCKED_EXCHANGE64},
    {"kernel32.dll", "InterlockedCompareExchange64", WIN32_API_INTERLOCKED_COMPARE_EXCHANGE64},
    /* Nineteenth block: text conversion and system strings. */
    {"kernel32.dll", "MultiByteToWideChar", WIN32_API_MULTI_BYTE_TO_WIDE_CHAR},
    {"kernel32.dll", "WideCharToMultiByte", WIN32_API_WIDE_CHAR_TO_MULTI_BYTE},
    {"kernel32.dll", "GetACP", WIN32_API_GET_ACP},
    {"kernel32.dll", "GetOEMCP", WIN32_API_GET_OEMCP},
    {"kernel32.dll", "IsDBCSLeadByteEx", WIN32_API_IS_DBCS_LEAD_BYTE_EX},
    {"kernel32.dll", "GetEnvironmentVariableA", WIN32_API_GET_ENVIRONMENT_VARIABLE_A},
    {"kernel32.dll", "GetEnvironmentVariableW", WIN32_API_GET_ENVIRONMENT_VARIABLE_W},
    {"kernel32.dll", "GetTempPathA", WIN32_API_GET_TEMP_PATH_A},
    {"kernel32.dll", "GetTempPathW", WIN32_API_GET_TEMP_PATH_W},
    {"kernel32.dll", "GetWindowsDirectoryA", WIN32_API_GET_WINDOWS_DIRECTORY_A},
    {"kernel32.dll", "GetWindowsDirectoryW", WIN32_API_GET_WINDOWS_DIRECTORY_W},
    {"kernel32.dll", "GetSystemDirectoryA", WIN32_API_GET_SYSTEM_DIRECTORY_A},
    {"kernel32.dll", "GetSystemDirectoryW", WIN32_API_GET_SYSTEM_DIRECTORY_W},
    {"kernel32.dll", "GetCurrentDirectoryA", WIN32_API_GET_CURRENT_DIRECTORY_A},
    {"kernel32.dll", "SetCurrentDirectoryA", WIN32_API_SET_CURRENT_DIRECTORY_A},
    {"kernel32.dll", "GetFullPathNameA", WIN32_API_GET_FULL_PATH_NAME_A},
    {"kernel32.dll", "lstrlenA", WIN32_API_LSTR_LEN_A},
    {"kernel32.dll", "lstrlenW", WIN32_API_LSTR_LEN_W},
    {"kernel32.dll", "lstrcpyA", WIN32_API_LSTR_CPY_A},
    {"kernel32.dll", "lstrcpyW", WIN32_API_LSTR_CPY_W},
    {"kernel32.dll", "lstrcmpA", WIN32_API_LSTR_CMP_A},
    {"kernel32.dll", "lstrcmpiA", WIN32_API_LSTR_CMPI_A},
    {"kernel32.dll", "lstrcatA", WIN32_API_LSTR_CAT_A},
    {"kernel32.dll", "WriteConsoleW", WIN32_API_WRITE_CONSOLE_W},
    {"kernel32.dll", "GetSystemTimeAsFileTime", WIN32_API_GET_SYSTEM_TIME_AS_FILE_TIME},
    {"kernel32.dll", "GetProcessTimes", WIN32_API_GET_PROCESS_TIMES},
    {"kernel32.dll", "GetUserNameA", WIN32_API_GET_USER_NAME_A},
    {"kernel32.dll", "GetComputerNameA", WIN32_API_GET_COMPUTER_NAME_A},
    {"kernel32.dll", "GetSystemDefaultLCID", WIN32_API_GET_SYSTEM_DEFAULT_LCID},
    {"kernel32.dll", "GetUserDefaultLCID", WIN32_API_GET_USER_DEFAULT_LCID},
    {"kernel32.dll", "GetUserDefaultLangID", WIN32_API_GET_USER_DEFAULT_LANG_ID},
    {"kernel32.dll", "GetLogicalDrives", WIN32_API_GET_LOGICAL_DRIVES},
    {"kernel32.dll", "GetDriveTypeA", WIN32_API_GET_DRIVE_TYPE_A},
    /* Twentieth block: file APIs. */
    {"kernel32.dll", "CreateFileW", WIN32_API_CREATE_FILE_W},
    {"kernel32.dll", "GetFileAttributesW", WIN32_API_GET_FILE_ATTRIBUTES_W},
    {"kernel32.dll", "GetFileSizeEx", WIN32_API_GET_FILE_SIZE_EX},
    {"kernel32.dll", "SetFilePointer", WIN32_API_SET_FILE_POINTER},
    {"kernel32.dll", "SetFilePointerEx", WIN32_API_SET_FILE_POINTER_EX},
    {"kernel32.dll", "SetEndOfFile", WIN32_API_SET_END_OF_FILE},
    {"kernel32.dll", "FlushFileBuffers", WIN32_API_FLUSH_FILE_BUFFERS},
    {"kernel32.dll", "GetFileType", WIN32_API_GET_FILE_TYPE},
    {"kernel32.dll", "MoveFileA", WIN32_API_MOVE_FILE_A},
    {"kernel32.dll", "CopyFileA", WIN32_API_COPY_FILE_A},
    {"kernel32.dll", "RemoveDirectoryA", WIN32_API_REMOVE_DIRECTORY_A},
    {"kernel32.dll", "FindFirstFileW", WIN32_API_FIND_FIRST_FILE_W},
    /* Twenty-first block: shell and COM entry points. */
    {"ole32.dll", "CoInitialize", WIN32_API_CO_INITIALIZE},
    {"ole32.dll", "CoInitializeEx", WIN32_API_CO_INITIALIZE_EX},
    {"ole32.dll", "CoUninitialize", WIN32_API_CO_UNINITIALIZE},
    {"ole32.dll", "CoTaskMemAlloc", WIN32_API_CO_TASK_MEM_ALLOC},
    {"ole32.dll", "CoTaskMemFree", WIN32_API_CO_TASK_MEM_FREE},
    {"ole32.dll", "CoTaskMemRealloc", WIN32_API_CO_TASK_MEM_REALLOC},
    {"shell32.dll", "ShellExecuteA", WIN32_API_SHELL_EXECUTE_A},
    {"shell32.dll", "SHGetFolderPathA", WIN32_API_SH_GET_FOLDER_PATH_A},
    {"shell32.dll", "SHGetFolderPathW", WIN32_API_SH_GET_FOLDER_PATH_W},
    /* Twenty-second block: C runtime. */
    {"msvcrt.dll", "malloc", WIN32_API_CRT_MALLOC},
    {"msvcrt.dll", "calloc", WIN32_API_CRT_CALLOC},
    {"msvcrt.dll", "realloc", WIN32_API_CRT_REALLOC},
    {"msvcrt.dll", "free", WIN32_API_CRT_FREE},
    {"msvcrt.dll", "memcpy", WIN32_API_CRT_MEMCPY},
    {"msvcrt.dll", "memmove", WIN32_API_CRT_MEMMOVE},
    {"msvcrt.dll", "memset", WIN32_API_CRT_MEMSET},
    {"msvcrt.dll", "memcmp", WIN32_API_CRT_MEMCMP},
    {"msvcrt.dll", "memchr", WIN32_API_CRT_MEMCHR},
    {"msvcrt.dll", "strlen", WIN32_API_CRT_STRLEN},
    {"msvcrt.dll", "strnlen", WIN32_API_CRT_STRNLEN},
    {"msvcrt.dll", "strcmp", WIN32_API_CRT_STRCMP},
    {"msvcrt.dll", "strncmp", WIN32_API_CRT_STRNCMP},
    {"msvcrt.dll", "_stricmp", WIN32_API_CRT_STRICMP},
    {"msvcrt.dll", "_strnicmp", WIN32_API_CRT_STRNICMP},
    {"msvcrt.dll", "strcpy", WIN32_API_CRT_STRCPY},
    {"msvcrt.dll", "strncpy", WIN32_API_CRT_STRNCPY},
    {"msvcrt.dll", "strcat", WIN32_API_CRT_STRCAT},
    {"msvcrt.dll", "strchr", WIN32_API_CRT_STRCHR},
    {"msvcrt.dll", "strrchr", WIN32_API_CRT_STRRCHR},
    {"msvcrt.dll", "strstr", WIN32_API_CRT_STRSTR},
    {"msvcrt.dll", "wcslen", WIN32_API_CRT_WCSLEN},
    {"msvcrt.dll", "wcscpy", WIN32_API_CRT_WCSCPY},
    {"msvcrt.dll", "wcscmp", WIN32_API_CRT_WCSCMP},
    {"msvcrt.dll", "_wcsicmp", WIN32_API_CRT_WCSICMP},
    {"msvcrt.dll", "atoi", WIN32_API_CRT_ATOI},
    {"msvcrt.dll", "atol", WIN32_API_CRT_ATOL},
    {"msvcrt.dll", "strtol", WIN32_API_CRT_STRTOL},
    {"msvcrt.dll", "strtoul", WIN32_API_CRT_STRTOUL},
    {"msvcrt.dll", "abs", WIN32_API_CRT_ABS},
    {"msvcrt.dll", "labs", WIN32_API_CRT_LABS},
    {"msvcrt.dll", "printf", WIN32_API_CRT_PRINTF},
    {"msvcrt.dll", "fprintf", WIN32_API_CRT_FPRINTF},
    {"msvcrt.dll", "vfprintf", WIN32_API_CRT_VFPRINTF},
    {"msvcrt.dll", "sprintf", WIN32_API_CRT_SPRINTF},
    {"msvcrt.dll", "snprintf", WIN32_API_CRT_SNPRINTF},
    {"msvcrt.dll", "vsnprintf", WIN32_API_CRT_VSNPRINTF},
    {"ucrtbase.dll", "__stdio_common_vfprintf", WIN32_API_CRT_STDIO_COMMON_VFPRINTF},
    {"msvcrt.dll", "puts", WIN32_API_CRT_PUTS},
    {"msvcrt.dll", "putchar", WIN32_API_CRT_PUTCHAR},
    {"msvcrt.dll", "fputc", WIN32_API_CRT_FPUTC},
    {"msvcrt.dll", "fputs", WIN32_API_CRT_FPUTS},
    {"msvcrt.dll", "fflush", WIN32_API_CRT_FFLUSH},
    {"msvcrt.dll", "setvbuf", WIN32_API_CRT_SETVBUF},
    {"msvcrt.dll", "exit", WIN32_API_CRT_EXIT},
    {"msvcrt.dll", "_exit", WIN32_API_CRT_EXIT},
    {"msvcrt.dll", "abort", WIN32_API_CRT_ABORT},
    {"msvcrt.dll", "_amsg_exit", WIN32_API_CRT_AMSG_EXIT},
    {"msvcrt.dll", "atexit", WIN32_API_CRT_ATEXIT},
    {"msvcrt.dll", "_initterm", WIN32_API_CRT_INITTERM},
    {"msvcrt.dll", "_initterm_e", WIN32_API_CRT_INITTERM},
    {"msvcrt.dll", "__getmainargs", WIN32_API_CRT_GETMAINARGS},
    {"msvcrt.dll", "__iob_func", WIN32_API_CRT_IOB_FUNC},
    {"msvcrt.dll", "_errno", WIN32_API_CRT_ERRNO},
    {"msvcrt.dll", "___lc_codepage_func", WIN32_API_CRT_LC_CODEPAGE},
    {"msvcrt.dll", "___mb_cur_max_func", WIN32_API_CRT_MB_CUR_MAX},
    {"msvcrt.dll", "localeconv", WIN32_API_CRT_LOCALECONV},
    {"msvcrt.dll", "strerror", WIN32_API_CRT_STRERROR},
    {"msvcrt.dll", "time", WIN32_API_CRT_TIME},
    {"msvcrt.dll", "_time64", WIN32_API_CRT_TIME},
    {"msvcrt.dll", "clock", WIN32_API_CRT_CLOCK},
    {"msvcrt.dll", "rand", WIN32_API_CRT_RAND},
    {"msvcrt.dll", "srand", WIN32_API_CRT_SRAND},
    {"msvcrt.dll", "_lock", WIN32_API_CRT_NOOP_ARG},
    {"msvcrt.dll", "_unlock", WIN32_API_CRT_NOOP_ARG},
    {"msvcrt.dll", "_fpreset", WIN32_API_CRT_FPRESET},
    {"msvcrt.dll", "__set_app_type", WIN32_API_CRT_SET_APP_TYPE},
    {"msvcrt.dll", "__setusermatherr", WIN32_API_CRT_SET_USERMATHERR},
    {"msvcrt.dll", "_set_invalid_parameter_handler", WIN32_API_CRT_INVALID_PARAMETER_HANDLER},
    {"msvcrt.dll", "_set_se_translator", WIN32_API_CRT_INVALID_PARAMETER_HANDLER},
    {"msvcrt.dll", "_XcptFilter", WIN32_API_CRT_XCPT_FILTER},
    /* Twenty-third block: registry v2. */
    {"advapi32.dll", "RegOpenKeyExW", WIN32_API_REG_OPEN_KEY_EX_W},
    {"advapi32.dll", "RegCreateKeyExA", WIN32_API_REG_CREATE_KEY_EX_A},
    {"advapi32.dll", "RegCreateKeyExW", WIN32_API_REG_CREATE_KEY_EX_W},
    {"advapi32.dll", "RegQueryValueExW", WIN32_API_REG_QUERY_VALUE_EX_W},
    {"advapi32.dll", "RegSetValueExW", WIN32_API_REG_SET_VALUE_EX_W},
    {"advapi32.dll", "RegDeleteKeyA", WIN32_API_REG_DELETE_KEY_A},
    {"advapi32.dll", "RegDeleteKeyW", WIN32_API_REG_DELETE_KEY_W},
    {"advapi32.dll", "RegDeleteValueA", WIN32_API_REG_DELETE_VALUE_A},
    {"advapi32.dll", "RegDeleteValueW", WIN32_API_REG_DELETE_VALUE_W},
    {"advapi32.dll", "RegEnumKeyExA", WIN32_API_REG_ENUM_KEY_EX_A},
    {"advapi32.dll", "RegEnumKeyExW", WIN32_API_REG_ENUM_KEY_EX_W},
    {"advapi32.dll", "RegEnumValueA", WIN32_API_REG_ENUM_VALUE_A},
    {"advapi32.dll", "RegEnumValueW", WIN32_API_REG_ENUM_VALUE_W},
    {"advapi32.dll", "RegQueryInfoKeyA", WIN32_API_REG_QUERY_INFO_KEY_A},
    {"advapi32.dll", "RegQueryInfoKeyW", WIN32_API_REG_QUERY_INFO_KEY_W},
    {"advapi32.dll", "RegFlushKey", WIN32_API_REG_FLUSH_KEY},
    /* Twenty-fourth block: Unicode file system. */
    {"kernel32.dll", "FindNextFileW", WIN32_API_FIND_NEXT_FILE_W},
    {"kernel32.dll", "FindFirstFileExA", WIN32_API_FIND_FIRST_FILE_EX_A},
    {"kernel32.dll", "FindFirstFileExW", WIN32_API_FIND_FIRST_FILE_EX_W},
    {"kernel32.dll", "DeleteFileW", WIN32_API_DELETE_FILE_W},
    {"kernel32.dll", "CreateDirectoryW", WIN32_API_CREATE_DIRECTORY_W},
    {"kernel32.dll", "RemoveDirectoryW", WIN32_API_REMOVE_DIRECTORY_W},
    {"kernel32.dll", "MoveFileW", WIN32_API_MOVE_FILE_W},
    {"kernel32.dll", "CopyFileW", WIN32_API_COPY_FILE_W},
    {"kernel32.dll", "MoveFileExA", WIN32_API_MOVE_FILE_EX_A},
    {"kernel32.dll", "MoveFileExW", WIN32_API_MOVE_FILE_EX_W},
    {"kernel32.dll", "CopyFileExW", WIN32_API_COPY_FILE_EX_W},
    {"kernel32.dll", "GetCurrentDirectoryW", WIN32_API_GET_CURRENT_DIRECTORY_W},
    {"kernel32.dll", "SetCurrentDirectoryW", WIN32_API_SET_CURRENT_DIRECTORY_W},
    {"kernel32.dll", "GetFullPathNameW", WIN32_API_GET_FULL_PATH_NAME_W},
    {"kernel32.dll", "GetFileAttributesExA", WIN32_API_GET_FILE_ATTRIBUTES_EX_A},
    {"kernel32.dll", "GetFileAttributesExW", WIN32_API_GET_FILE_ATTRIBUTES_EX_W},
    {"kernel32.dll", "SetFileAttributesA", WIN32_API_SET_FILE_ATTRIBUTES_A},
    {"kernel32.dll", "SetFileAttributesW", WIN32_API_SET_FILE_ATTRIBUTES_W},
    {"kernel32.dll", "GetTempFileNameA", WIN32_API_GET_TEMP_FILE_NAME_A},
    {"kernel32.dll", "GetTempFileNameW", WIN32_API_GET_TEMP_FILE_NAME_W},
    {"kernel32.dll", "GetDiskFreeSpaceExW", WIN32_API_GET_DISK_FREE_SPACE_EX_W},
    /* Twenty-fifth block: synchronization. */
    {"kernel32.dll", "CreateEventA", WIN32_API_CREATE_EVENT_A},
    {"kernel32.dll", "CreateEventW", WIN32_API_CREATE_EVENT_W},
    {"kernel32.dll", "SetEvent", WIN32_API_SET_EVENT},
    {"kernel32.dll", "ResetEvent", WIN32_API_RESET_EVENT},
    {"kernel32.dll", "WaitForSingleObject", WIN32_API_WAIT_FOR_SINGLE_OBJECT},
    {"kernel32.dll", "WaitForSingleObjectEx", WIN32_API_WAIT_FOR_SINGLE_OBJECT_EX},
    {"kernel32.dll", "CreateMutexA", WIN32_API_CREATE_MUTEX_A},
    {"kernel32.dll", "CreateMutexW", WIN32_API_CREATE_MUTEX_W},
    {"kernel32.dll", "ReleaseMutex", WIN32_API_RELEASE_MUTEX},
    {"kernel32.dll", "CreateSemaphoreA", WIN32_API_CREATE_SEMAPHORE_A},
    {"kernel32.dll", "CreateSemaphoreW", WIN32_API_CREATE_SEMAPHORE_W},
    {"kernel32.dll", "ReleaseSemaphore", WIN32_API_RELEASE_SEMAPHORE},
    {"kernel32.dll", "WaitForMultipleObjects", WIN32_API_WAIT_FOR_MULTIPLE_OBJECTS},
    {"kernel32.dll", "GetExitCodeProcess", WIN32_API_GET_EXIT_CODE_PROCESS},
    /* Twenty-sixth block: system information and environment strings. */
    {"kernel32.dll", "GetVersionExW", WIN32_API_GET_VERSION_EX_W},
    {"kernel32.dll", "GetNativeSystemInfo", WIN32_API_GET_NATIVE_SYSTEM_INFO},
    {"kernel32.dll", "IsProcessorFeaturePresent", WIN32_API_IS_PROCESSOR_FEATURE_PRESENT},
    {"kernel32.dll", "GetSystemTimePreciseAsFileTime", WIN32_API_GET_SYSTEM_TIME_PRECISE_AS_FILE_TIME},
    {"kernel32.dll", "GetStartupInfoA", WIN32_API_GET_STARTUP_INFO_A},
    {"kernel32.dll", "GetStartupInfoW", WIN32_API_GET_STARTUP_INFO_W},
    {"kernel32.dll", "GetEnvironmentStringsA", WIN32_API_GET_ENVIRONMENT_STRINGS_A},
    {"kernel32.dll", "GetEnvironmentStringsW", WIN32_API_GET_ENVIRONMENT_STRINGS_W},
    {"kernel32.dll", "FreeEnvironmentStringsA", WIN32_API_FREE_ENVIRONMENT_STRINGS_A},
    {"kernel32.dll", "FreeEnvironmentStringsW", WIN32_API_FREE_ENVIRONMENT_STRINGS_W},
    {"kernel32.dll", "ExpandEnvironmentStringsA", WIN32_API_EXPAND_ENVIRONMENT_STRINGS_A},
    {"kernel32.dll", "ExpandEnvironmentStringsW", WIN32_API_EXPAND_ENVIRONMENT_STRINGS_W},
    {"kernel32.dll", "GetUserNameW", WIN32_API_GET_USER_NAME_W},
    {"kernel32.dll", "GetComputerNameW", WIN32_API_GET_COMPUTER_NAME_W},
    {"kernel32.dll", "GetCPInfo", WIN32_API_GET_CP_INFO},
    /* Twenty-seventh block: shell, shlwapi and wide string helpers. */
    {"shell32.dll", "CommandLineToArgvW", WIN32_API_COMMAND_LINE_TO_ARGV_W},
    {"shell32.dll", "ShellExecuteW", WIN32_API_SHELL_EXECUTE_W},
    {"shlwapi.dll", "PathFileExistsW", WIN32_API_PATH_FILE_EXISTS_W},
    {"shlwapi.dll", "PathIsDirectoryW", WIN32_API_PATH_IS_DIRECTORY_W},
    {"shlwapi.dll", "PathRemoveFileSpecW", WIN32_API_PATH_REMOVE_FILE_SPEC_W},
    {"shlwapi.dll", "PathFindFileNameW", WIN32_API_PATH_FIND_FILE_NAME_W},
    {"shlwapi.dll", "PathCombineW", WIN32_API_PATH_COMBINE_W},
    {"shlwapi.dll", "PathStripPathW", WIN32_API_PATH_STRIP_PATH_W},
    {"shlwapi.dll", "PathAppendW", WIN32_API_PATH_APPEND_W},
    {"shlwapi.dll", "PathAddExtensionW", WIN32_API_PATH_ADD_EXTENSION_W},
    {"kernel32.dll", "lstrcmpW", WIN32_API_LSTR_CMP_W},
    {"kernel32.dll", "lstrcmpiW", WIN32_API_LSTR_CMPI_W},
    {"kernel32.dll", "lstrcatW", WIN32_API_LSTR_CAT_W},
    {"kernel32.dll", "lstrcpynA", WIN32_API_LSTR_CPY_N_A},
    {"kernel32.dll", "lstrcpynW", WIN32_API_LSTR_CPY_N_W},
    /* Twenty-eighth block: WPS Office compatibility. */
    {"kernel32.dll", "GetUserDefaultUILanguage", WIN32_API_GET_USER_DEFAULT_UILANGUAGE},
    {"kernel32.dll", "GetSystemDefaultUILanguage", WIN32_API_GET_SYSTEM_DEFAULT_UILANGUAGE},
    {"kernel32.dll", "GetSystemDefaultLangID", WIN32_API_GET_SYSTEM_DEFAULT_LANG_ID},
    {"kernel32.dll", "GetLocaleInfoW", WIN32_API_GET_LOCALE_INFO_W},
    {"kernel32.dll", "GetLocaleInfoA", WIN32_API_GET_LOCALE_INFO_A},
    {"kernel32.dll", "GetStringTypeW", WIN32_API_GET_STRING_TYPE_W},
    {"kernel32.dll", "IsValidLocale", WIN32_API_IS_VALID_LOCALE},
    {"user32.dll", "RegisterWindowMessageW", WIN32_API_REGISTER_WINDOW_MESSAGE_W},
    {"user32.dll", "RegisterClassExW", WIN32_API_REGISTER_CLASS_EX_W},
    {"user32.dll", "CreateWindowExW", WIN32_API_CREATE_WINDOW_EX_W},
    {"user32.dll", "MessageBoxW", WIN32_API_MESSAGE_BOX_W},
    {"user32.dll", "FindWindowA", WIN32_API_FIND_WINDOW_A},
    {"user32.dll", "FindWindowW", WIN32_API_FIND_WINDOW_W},
    {"user32.dll", "GetClassNameA", WIN32_API_GET_CLASS_NAME_A},
    {"user32.dll", "GetClassNameW", WIN32_API_GET_CLASS_NAME_W},
    {"user32.dll", "GetWindowThreadProcessId", WIN32_API_GET_WINDOW_THREAD_PROCESS_ID},
    {"user32.dll", "IsWindow", WIN32_API_IS_WINDOW},
    {"user32.dll", "GetActiveWindow", WIN32_API_GET_ACTIVE_WINDOW},
    {"user32.dll", "GetForegroundWindow", WIN32_API_GET_FOREGROUND_WINDOW},
    {"user32.dll", "GetSysColor", WIN32_API_GET_SYS_COLOR},
    {"user32.dll", "LoadCursorW", WIN32_API_LOAD_CURSOR_W},
    {"user32.dll", "LoadIconW", WIN32_API_LOAD_ICON_W},
    {"user32.dll", "SetWindowTextW", WIN32_API_SET_WINDOW_TEXT_W},
    {"user32.dll", "GetWindowTextW", WIN32_API_GET_WINDOW_TEXT_W},
    {"user32.dll", "GetWindowTextLengthW", WIN32_API_GET_WINDOW_TEXT_LENGTH_W},
    {"user32.dll", "DrawTextW", WIN32_API_DRAW_TEXT_W},
    {"user32.dll", "GetMessageW", WIN32_API_GET_MESSAGE_W},
    {"user32.dll", "PeekMessageW", WIN32_API_PEEK_MESSAGE_W},
    {"user32.dll", "DispatchMessageW", WIN32_API_DISPATCH_MESSAGE_W},
    {"user32.dll", "DefWindowProcW", WIN32_API_DEF_WINDOW_PROC_W},
    {"user32.dll", "PostMessageW", WIN32_API_POST_MESSAGE_W},
    {"user32.dll", "SendMessageW", WIN32_API_SEND_MESSAGE_W},
    {"user32.dll", "CharUpperW", WIN32_API_CHAR_UPPER_W},
    {"user32.dll", "CharLowerW", WIN32_API_CHAR_LOWER_W},
    {"user32.dll", "CharUpperBuffW", WIN32_API_CHAR_UPPER_BUFF_W},
    {"user32.dll", "CharLowerBuffW", WIN32_API_CHAR_LOWER_BUFF_W},
    {"gdi32.dll", "CreateFontW", WIN32_API_CREATE_FONT_W},
    {"gdi32.dll", "CreateFontIndirectW", WIN32_API_CREATE_FONT_INDIRECT_W},
    {"gdi32.dll", "GetObjectW", WIN32_API_GET_OBJECT_W},
    {"gdi32.dll", "GetDeviceCaps", WIN32_API_GET_DEVICE_CAPS},
    {"gdi32.dll", "CreateCompatibleDC", WIN32_API_CREATE_COMPATIBLE_DC},
    {"gdi32.dll", "CreateCompatibleBitmap", WIN32_API_CREATE_COMPATIBLE_BITMAP},
    {"gdi32.dll", "DeleteDC", WIN32_API_DELETE_DC},
    {"gdi32.dll", "BitBlt", WIN32_API_BIT_BLT},
    {"gdi32.dll", "GetTextFaceW", WIN32_API_GET_TEXT_FACE_W},
    {"gdi32.dll", "TextOutW", WIN32_API_TEXT_OUT_W},
    {"gdi32.dll", "GetTextExtentPoint32W", WIN32_API_GET_TEXT_EXTENT_POINT32_W},
    {"shell32.dll", "SHGetKnownFolderPath", WIN32_API_SH_GET_KNOWN_FOLDER_PATH},
    {"shell32.dll", "SHGetSpecialFolderPathW", WIN32_API_SH_GET_SPECIAL_FOLDER_PATH_W},
    {"shell32.dll", "IsUserAnAdmin", WIN32_API_IS_USER_AN_ADMIN},
    {"ole32.dll", "OleInitialize", WIN32_API_OLE_INITIALIZE},
    {"ole32.dll", "OleUninitialize", WIN32_API_OLE_UNINITIALIZE},
    {"ole32.dll", "CoCreateInstance", WIN32_API_CO_CREATE_INSTANCE},
    {"imm32.dll", "ImmGetContext", WIN32_API_IMM_GET_CONTEXT},
    {"imm32.dll", "ImmReleaseContext", WIN32_API_IMM_RELEASE_CONTEXT},
    {"imm32.dll", "ImmGetOpenStatus", WIN32_API_IMM_GET_OPEN_STATUS},
    {"imm32.dll", "ImmSetOpenStatus", WIN32_API_IMM_SET_OPEN_STATUS},
    {"imm32.dll", "ImmGetDefaultIMEWnd", WIN32_API_IMM_GET_DEFAULT_IME_WND},
    {"imm32.dll", "ImmNotifyIME", WIN32_API_IMM_NOTIFY_IME},
    {"imm32.dll", "ImmAssociateContext", WIN32_API_IMM_ASSOCIATE_CONTEXT},
    {"imm32.dll", "ImmGetConversionStatus", WIN32_API_IMM_GET_CONVERSION_STATUS},
    {"imm32.dll", "ImmSetConversionStatus", WIN32_API_IMM_SET_CONVERSION_STATUS},
    {"uxtheme.dll", "IsAppThemed", WIN32_API_IS_APP_THEMED},
    {"uxtheme.dll", "IsThemeActive", WIN32_API_IS_THEME_ACTIVE},
    {"uxtheme.dll", "OpenThemeData", WIN32_API_OPEN_THEME_DATA},
    {"uxtheme.dll", "CloseThemeData", WIN32_API_CLOSE_THEME_DATA},
    {"dwmapi.dll", "DwmIsCompositionEnabled", WIN32_API_DWM_IS_COMPOSITION_ENABLED},
    {"dwmapi.dll", "DwmExtendFrameIntoClientArea", WIN32_API_DWM_EXTEND_FRAME_INTO_CLIENT_AREA},
    {"dwmapi.dll", "DwmSetWindowAttribute", WIN32_API_DWM_SET_WINDOW_ATTRIBUTE},
    {"winmm.dll", "timeGetTime", WIN32_API_TIME_GET_TIME},
    {"winmm.dll", "PlaySoundW", WIN32_API_PLAY_SOUND_W},
};

/* ---- small helpers ----------------------------------------------------- */

static char lower(char c) {
  return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static int ci_equal(const char *a, const char *b) {
  while (*a != '\0' && *b != '\0') {
    if (lower(*a) != lower(*b)) {
      return 0;
    }
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static int text_equal(const char *a, const char *b) {
  while (*a != '\0' && *a == *b) {
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static void copy_text(char *dst, UINT32 cap, const char *src) {
  UINT32 i;

  for (i = 0; i + 1u < cap && src[i] != '\0'; i++) {
    dst[i] = src[i];
  }
  dst[i] = '\0';
}

/* Append `src` to `dst`, keeping one byte for the terminator. */
static int append_text(char *dst, UINT32 cap, const char *src) {
  UINT32 n = 0;

  while (n + 1u < cap && dst[n] != '\0') {
    n++;
  }
  while (n + 1u < cap && *src != '\0') {
    dst[n++] = *src++;
  }
  dst[n] = '\0';
  return *src == '\0' ? 0 : -1;
}

/* Byte-at-a-time so a string that ends on the last byte of a mapped page is
 * read without touching the next, possibly unmapped, page. */
static int read_user_str(UINT64 cr3, UINT64 va, char *out, UINT32 cap) {
  UINT32 i;

  if (va == 0) {
    out[0] = '\0';
    return 0;
  }
  for (i = 0; i + 1u < cap; i++) {
    if (user_copy(cr3, va + i, &out[i], 1u, 0) != 0) {
      out[0] = '\0';
      return -1;
    }
    if (out[i] == '\0') {
      return 0;
    }
  }
  out[cap - 1u] = '\0';
  return 0;
}

/* Argument 4 and above lives on the caller's stack. */
/* The fifth and later Windows x64 arguments live above the shadow space:
 * the return address sits at rsp, the four register slots below it, and
 * argument 5 at rsp+0x28. n is the real argument number, so 5 is the first
 * one that ever reaches the stack. */
static int stack_arg(trap_frame_t *f, task_t *t, UINT32 n, UINT64 *out) {
  UINT64 va;
  UINT32 v32;

  if (t == NULL || n < 5u) {
    return -1;
  }
  if (t->abi == TASK_ABI_WOW32) {
    /* A WOW32 stdcall frame has no Win64 shadow space or 8-byte slots:
     * argument n (1-based) sits at user ESP + 4 + (n-1)*4. Reading it as a
     * Win64 stack slot picked up unrelated bytes for every forwarded import
     * with more than four arguments (CreateFileW, RegCreateKeyExW, ...). */
    va = (f->rsp & 0xFFFFFFFFULL) + 4u + (UINT64)(n - 1u) * 4u;
    if (user_copy(t->cr3, va, &v32, 4u, 0) != 0) {
      return -1;
    }
    *out = v32;
    return 0;
  }
  va = f->rsp + 0x28u + (UINT64)(n - 5u) * 8u;
  return user_copy(t->cr3, va, out, 8u, 0);
}

static UINT32 reg_key_len(const char *s) {
  UINT32 n = 0;

  while (n < WIN32_REG_KEY_LEN && s[n] != '\0') {
    n++;
  }
  return n;
}

/* ---- registry ---------------------------------------------------------- */

static win32_reg_entry_t *reg_find(const char *key, const char *value) {
  UINT32 i;

  for (i = 0; i < g_reg.count && i < WIN32_REG_MAX_ENTRIES; i++) {
    if (text_equal(g_reg.e[i].key, key) &&
        text_equal(g_reg.e[i].value, value)) {
      return &g_reg.e[i];
    }
  }
  return NULL;
}

/* A key created with RegCreateKeyExW but given no values yet is represented
 * by an entry with an empty value name, REG_NONE type and zero size.  It
 * keeps subkey enumeration and RegQueryInfoKey accurate for empty keys. */
static int reg_is_placeholder(const win32_reg_entry_t *e) {
  return e->type == 0u && e->value[0] == '\0' && e->len == 0u;
}

static win32_reg_entry_t *reg_alloc(const char *key, const char *value) {
  win32_reg_entry_t *e;

  e = reg_find(key, value);
  if (e != NULL) {
    return e;
  }
  if (g_reg.count >= WIN32_REG_MAX_ENTRIES) {
    return NULL;
  }
  e = &g_reg.e[g_reg.count++];
  memset(e, 0, sizeof(*e));
  copy_text(e->key, sizeof(e->key), key);
  copy_text(e->value, sizeof(e->value), value);
  return e;
}

/* Fewer than sixteen entries: a linear scan is the table. */
static int reg_save(void) {
  vfs_fs_t *fs = vfs_root();

  if (fs == NULL || !vfs_root_persistent()) {
    return -1;
  }
  g_reg.magic = WIN32_REG_MAGIC;
  g_reg.version = WIN32_REG_VERSION;
  if (vfs_write_file(fs, WIN32_REG_PATH, &g_reg, (UINT32)sizeof(g_reg)) != 0) {
    if (!g_save_failed) {
      g_save_failed = 1;
      kputs("[WIN32] registry write failed\n");
    }
    return -1;
  }
  return 0;
}

/* The file is accepted at the exact size this build writes. A version 1 file
 * (16 entries, shorter key/value/data fields) is migrated in memory and
 * written back as version 2 so an existing volume keeps its values. */
static int reg_load(void) {
  vfs_fs_t *fs = vfs_root();
  UINT32    ino;
  UINT64    size = 0;
  UINT16    mode = 0;

  if (fs == NULL) {
    return -1;
  }
  ino = vfs_lookup_path(fs, WIN32_REG_PATH);
  if (ino == 0 || fs->stat(fs, ino, &size, &mode) != 0) {
    return -1;
  }
  if (size == (UINT64)sizeof(win32_reg_file_v1_t)) {
    UINT32 i;
    UINT32 n;

    if (vfs_read_file(fs, WIN32_REG_PATH, &g_reg_v1,
                      (UINT32)sizeof(g_reg_v1)) != 0 ||
        g_reg_v1.magic != WIN32_REG_MAGIC || g_reg_v1.version != 1u ||
        g_reg_v1.count > WIN32_REG_MAX_ENTRIES_V1) {
      return -1;
    }
    memset(&g_reg, 0, sizeof(g_reg));
    g_reg.magic = WIN32_REG_MAGIC;
    g_reg.version = WIN32_REG_VERSION;
    n = g_reg_v1.count;
    for (i = 0; i < n; i++) {
      win32_reg_entry_t *d = &g_reg.e[g_reg.count++];
      const win32_reg_entry_v1_t *s = &g_reg_v1.e[i];
      UINT32 dl = s->len;

      if (dl > WIN32_REG_DATA_LEN_V1) {
        dl = WIN32_REG_DATA_LEN_V1;
      }
      copy_text(d->key, sizeof(d->key), s->key);
      copy_text(d->value, sizeof(d->value), s->value);
      d->type = s->type;
      d->len = dl;
      memcpy(d->data, s->data, dl);
    }
    (void)reg_save();
    kputs("[WIN32] registry: migrated v1 -> v2\n");
    return 0;
  }
  if (size != (UINT64)sizeof(g_reg)) {
    return -1;
  }
  if (vfs_read_file(fs, WIN32_REG_PATH, &g_reg, (UINT32)sizeof(g_reg)) != 0) {
    return -1;
  }
  if (g_reg.magic != WIN32_REG_MAGIC || g_reg.version != WIN32_REG_VERSION ||
      g_reg.count > WIN32_REG_MAX_ENTRIES) {
    return -1;
  }
  return 0;
}

static void reg_seed(void) {
  win32_reg_entry_t *e;

  memset(&g_reg, 0, sizeof(g_reg));
  g_reg.magic = WIN32_REG_MAGIC;
  g_reg.version = WIN32_REG_VERSION;
  {
    static const char greeting[] = "Hello from the Novus registry";

    e = reg_alloc("HKCU\\Software\\Novus", "Greeting");
    if (e != NULL) {
      e->type = WIN32_REG_SZ;
      e->len = (UINT32)sizeof(greeting);
      memcpy(e->data, greeting, sizeof(greeting));
    }
  }
}

static void win32_fill_time(UINT16 st[8], int local);

/* One line at boot for the pair of clock calls. They share a filler and differ
 * only in whether the kernel time zone is applied, so a regression here means
 * every Win32 program that stamps a local time silently shows UTC - nothing on
 * screen would reveal that until someone reads a timestamp. */
static void clock_selftest(void) {
  UINT16 sysst[8];
  UINT16 locst[8];
  int    delta;
  int    want;

  win32_fill_time(sysst, 0);
  win32_fill_time(locst, 1);
  if (sysst[0] < 1970u || locst[0] < 1970u) {
    kputs("[WIN32] clock: no RTC, both calls answer 1970-01-01\n");
    return;
  }
  want = ((rtc_tz_hours() % 24) + 24) % 24;
  delta = (((int)locst[4] - (int)sysst[4]) % 24 + 24) % 24;
  kputs("[WIN32] clock: system=");
  kputs_dec(sysst[4]);
  kputs("h local=");
  kputs_dec(locst[4]);
  kputs("h offset=+");
  kputs_dec((UINT32)want);
  kputs("h self-check ");
  kputs(delta == want ? "PASS\n" : "FAIL\n");
}

void win32_init(void) {
  clock_selftest();
  reg_seed();
  if (!vfs_root_persistent()) {
    kputs("[WIN32] registry: in-memory only (live root is read-only)\n");
    return;
  }
  if (reg_load() == 0) {
    kputs("[WIN32] registry: loaded ");
    kputs(WIN32_REG_PATH);
    kputs("\n");
    return;
  }
  (void)reg_save();
  kputs("[WIN32] registry: seeded ");
  kputs(WIN32_REG_PATH);
  kputs("\n");
}

void win32_owner_exit(UINT64 pid) {
  UINT32 i;

  for (i = 0; i < WIN32_KEY_MAX; i++) {
    if (g_keys[i].used && g_keys[i].owner == pid) {
      memset(&g_keys[i], 0, sizeof(g_keys[i]));
    }
  }
  win32_mem_owner_exit(pid);
  win32_gui_owner_exit(pid);
  pe_dll_owner_exit(pid);
  win32_cwd_owner_exit(pid);
  win32_sync_owner_exit(pid);
}

/* ---- key handles ------------------------------------------------------- */

/* Resolve hKey to a path prefix: a predefined hive or an open handle. */
static int key_base(UINT64 hkey, char *out, UINT32 cap) {
  UINT32 i;

  if (hkey == WIN32_HKEY_CURRENT_USER) {
    copy_text(out, cap, "HKCU");
    return 0;
  }
  if (hkey == WIN32_HKEY_LOCAL_MACHINE) {
    copy_text(out, cap, "HKLM");
    return 0;
  }
  if (hkey >= WIN32_KEY_BASE && hkey < WIN32_KEY_BASE + WIN32_KEY_MAX) {
    i = (UINT32)(hkey - WIN32_KEY_BASE);
    if (g_keys[i].used) {
      copy_text(out, cap, g_keys[i].path);
      return 0;
    }
  }
  return -1;
}

/* Compose "<base>\<sub>" into out. subkey_va == 0 appends nothing. */
static int key_path(UINT64 cr3, UINT64 hkey, UINT64 subkey_va, char *out,
                    UINT32 cap) {
  char sub[WIN32_REG_KEY_LEN];

  if (key_base(hkey, out, cap) != 0) {
    return -1;
  }
  if (subkey_va == 0 || read_user_str(cr3, subkey_va, sub, sizeof(sub)) != 0 ||
      sub[0] == '\0') {
    return 0;
  }
  if (append_text(out, cap, "\\") != 0 ||
      append_text(out, cap, sub) != 0 ||
      reg_key_len(out) >= WIN32_REG_KEY_LEN) {
    return -1;
  }
  return 0;
}

static int key_open(UINT64 pid, const char *path, UINT64 *out) {
  UINT32 i;

  for (i = 0; i < WIN32_KEY_MAX; i++) {
    if (!g_keys[i].used) {
      g_keys[i].used = 1;
      g_keys[i].owner = pid;
      copy_text(g_keys[i].path, sizeof(g_keys[i].path), path);
      *out = WIN32_KEY_BASE + i;
      return 0;
    }
  }
  return -1;
}

static void key_close(UINT64 pid, UINT64 hkey) {
  UINT32 i;

  if (hkey < WIN32_KEY_BASE || hkey >= WIN32_KEY_BASE + WIN32_KEY_MAX) {
    return;
  }
  i = (UINT32)(hkey - WIN32_KEY_BASE);
  if (g_keys[i].used && g_keys[i].owner == pid) {
    memset(&g_keys[i], 0, sizeof(g_keys[i]));
  }
}

/* ---- private memory ---------------------------------------------------- */

/* A compatibility process gets its own window of address space for
 * VirtualAlloc and the process heap. It sits clear of every fixed region
 * win32.h reserves (image 0x50000000, thunks 0x60000000, command line
 * 0x70000000, trampoline 0x90000000, stack 0xA0000000) and leaves room for
 * a 256 MiB working set, which is more than the 2.5 GiB test machine would
 * hand out anyway.
 *
 * The bookkeeping lives in the kernel, not in the process: a Win32
 * allocator would normally keep a header in front of every block, but the
 * kernel cannot write user memory without a copy, so the table is the
 * cheaper and the safer place. */
#define WIN32_HEAP_VA    0x0000000020000000ULL
#define WIN32_HEAP_END   0x0000000030000000ULL
#define WIN32_HEAP_SLOTS 256u
#define WIN32_PAGE       4096u
#define WIN32_HEAP_HANDLE 0x80000001ULL

typedef struct {
  UINT8  used;
  UINT64 owner;
  UINT64 va;
  UINT64 size;
} win32_alloc_t;

static win32_alloc_t g_alloc[WIN32_HEAP_SLOTS];

/* Released blocks keep their pages mapped, so the per-process arena cursor
 * must never move backwards into a range that is still mapped.  A small
 * high-water table remembers the next free VA for each live process. */
#define WIN32_ARENA_PIDS 32u
static UINT64 g_arena_pid[WIN32_ARENA_PIDS];
static UINT64 g_arena_hi[WIN32_ARENA_PIDS];

static void arena_note(UINT64 pid, UINT64 end) {
  UINT32 i;
  UINT32 free_slot = WIN32_ARENA_PIDS;

  for (i = 0u; i < WIN32_ARENA_PIDS; i++) {
    if (g_arena_pid[i] == pid) {
      if (end > g_arena_hi[i]) g_arena_hi[i] = end;
      return;
    }
    if (g_arena_pid[i] == 0u && free_slot == WIN32_ARENA_PIDS) free_slot = i;
  }
  if (free_slot < WIN32_ARENA_PIDS) {
    g_arena_pid[free_slot] = pid;
    g_arena_hi[free_slot] = end;
  }
}

static UINT64 arena_high(UINT64 pid) {
  UINT32 i;

  for (i = 0u; i < WIN32_ARENA_PIDS; i++) {
    if (g_arena_pid[i] == pid) return g_arena_hi[i];
  }
  return WIN32_HEAP_VA;
}

static void arena_forget(UINT64 pid) {
  UINT32 i;

  for (i = 0u; i < WIN32_ARENA_PIDS; i++) {
    if (g_arena_pid[i] == pid) {
      g_arena_pid[i] = 0u;
      g_arena_hi[i] = WIN32_HEAP_VA;
    }
  }
}

static void win32_mem_owner_exit(UINT64 pid) {
  UINT32 i;

  for (i = 0; i < WIN32_HEAP_SLOTS; i++) {
    if (g_alloc[i].used && g_alloc[i].owner == pid) {
      memset(&g_alloc[i], 0, sizeof(g_alloc[i]));
    }
  }
  arena_forget(pid);
}

static UINT64 round_page(UINT64 n) {
  return (n + WIN32_PAGE - 1u) & ~(UINT64)(WIN32_PAGE - 1u);
}

/* Where the next block for this process goes: after the highest block it
 * already owns, so the range stays contiguous without a per-task cursor
 * that a restart would have to reset. */
static UINT64 arena_next(UINT64 pid) {
  UINT64 next = arena_high(pid);
  UINT32 i;

  for (i = 0; i < WIN32_HEAP_SLOTS; i++) {
    if (g_alloc[i].used && g_alloc[i].owner == pid &&
        g_alloc[i].va + g_alloc[i].size > next) {
      next = g_alloc[i].va + g_alloc[i].size;
    }
  }
  return next;
}

static win32_alloc_t *alloc_find(UINT64 pid, UINT64 va) {
  UINT32 i;

  for (i = 0; i < WIN32_HEAP_SLOTS; i++) {
    if (g_alloc[i].used && g_alloc[i].owner == pid && g_alloc[i].va == va) {
      return &g_alloc[i];
    }
  }
  return NULL;
}

/* Reserve-and-commit `bytes` at the next free address of the process and
 * map a fresh physical page for every page of it. Pages come zeroed from
 * pmm_alloc_page(), which is what both VirtualAlloc and HEAP_ZERO_MEMORY
 * promise. */
static win32_alloc_t *arena_carve(task_t *t, UINT64 bytes) {
  win32_alloc_t *slot = NULL;
  UINT64 base = round_page(arena_next(t->pid));
  UINT64 size = round_page(bytes == 0u ? WIN32_PAGE : bytes);
  UINT64 va;

  if (base + size > WIN32_HEAP_END) {
    return NULL;
  }
  for (va = base; va < base + size; va += WIN32_PAGE) {
    void *page = pmm_alloc_page();

    if (page == NULL) {
      return NULL;
    }
    if (vm_user_map(&t->space, va, (UINT64)(UINTN)page,
                    VM_PROT_WRITE | VM_PROT_USER) != 0) {
      pmm_free_page(page);
      return NULL;
    }
  }
  arena_note(t->pid, base + size);
  for (va = 0; va < WIN32_HEAP_SLOTS; va++) {
    if (!g_alloc[va].used) {
      slot = &g_alloc[va];
      break;
    }
  }
  if (slot == NULL) {
    return NULL;
  }
  slot->used = 1u;
  slot->owner = t->pid;
  slot->va = base;
  slot->size = size;
  return slot;
}

/* A block is dropped from the bookkeeping but its pages stay mapped: this
 * layer has no unmap path yet, and handing pages back while a pointer to
 * them may still be live in the process would be worse than leaking them.
 * The space itself dies with the process. */
static int arena_release(UINT64 pid, UINT64 va) {
  win32_alloc_t *a = alloc_find(pid, va);

  if (a == NULL) {
    return 0;
  }
  memset(a, 0, sizeof(*a));
  return 1;
}

/* ---- API handlers ------------------------------------------------------ */

static void api_exit(trap_frame_t *f) {
  sched_exit_current((int)(UINT32)f->rdi);
  f->rax = 0;
}

static void api_get_std_handle(trap_frame_t *f) {
  switch ((UINT32)f->rdi) {
  case 0xFFFFFFF5u: /* STD_OUTPUT_HANDLE (-11) */
    f->rax = 1u;
    return;
  case 0xFFFFFFF4u: /* STD_ERROR_HANDLE (-12) */
    f->rax = 2u;
    return;
  default: /* STD_INPUT_HANDLE (-10) and anything else */
    f->rax = 0u;
    return;
  }
}

/* WriteFile/WriteConsoleA differ only in the last argument's meaning, which
 * this prototype ignores; both print through the kernel log. */
static int api_write_file_handle(trap_frame_t *f, task_t *t, UINT32 h);

static void api_write(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT64  len = f->r8;
  char    buf[65];
  UINT32  n;

  if (t == NULL) {
    f->rax = 0;
    return;
  }
  /* A handle at or above WIN32_FILE_HANDLE is a file: the payload belongs
   * on the volume, not in the log. */
  if ((UINT32)f->rdi >= WIN32_FILE_HANDLE &&
      (UINT32)f->rdi < WIN32_FILE_HANDLE + 0x100u) {
    (void)api_write_file_handle(f, t, (UINT32)f->rdi);
    return;
  }
  if (len > 64u) {
    len = 64u;
  }
  if (len != 0u) {
    if (user_copy(t->cr3, f->rdx, buf, len, 0) != 0) {
      t->win32_last_error = WIN32_ERROR_INVALID_PARAM;
      f->rax = 0;
      return;
    }
  }
  buf[len] = '\0';
  kputs("[WIN32] ");
  kputs(buf);
  if (len == 0u || buf[len - 1u] != '\n') {
    kputs("\n");
  }
  n = (UINT32)len;
  if (f->r9 != 0u) {
    (void)user_copy(t->cr3, f->r9, &n, 4u, 1);
  }
  f->rax = 1u;
}

/* SetConsoleTextAttribute: the self-hosted C++98 test colors PASS/FAIL via
 * FOREGROUND_* bits. The Win32 console prototype has no real color buffer, so
 * emit the corresponding ANSI SGR sequence to the serial log. The sequence is
 * written immediately before the text the program prints, giving the same
 * visual result in any ANSI-capable terminal. */
static void api_set_console_text_attr(trap_frame_t *f) {
  UINT32 attr = (UINT32)f->rdx; /* arg1(handle)->rdi, arg2(attr)->rdx */
  int fg;

  if ((attr & 0x0007u) == 0x0007u) {
    fg = 37;                       /* grey/white: reset to default */
  } else if ((attr & 0x0005u) == 0x0005u) {
    fg = 35;                       /* red+blue -> magenta */
  } else if ((attr & 0x0006u) == 0x0006u) {
    fg = 33;                       /* green+red -> yellow */
  } else if ((attr & 0x0003u) == 0x0003u) {
    fg = 36;                       /* blue+green -> cyan */
  } else if ((attr & 0x0004u) != 0u) {
    fg = 31;                       /* red */
  } else if ((attr & 0x0002u) != 0u) {
    fg = (attr & 0x0008u) ? 92 : 32; /* bright green / green */
  } else if ((attr & 0x0001u) != 0u) {
    fg = 34;                       /* blue */
  } else {
    fg = 37;
  }
  /* Emit a fixed SGR code so no integer formatter is needed in the gate. */
  switch (fg) {
    case 31: kputs("\x1b[31m"); break;
    case 32: kputs("\x1b[32m"); break;
    case 33: kputs("\x1b[33m"); break;
    case 34: kputs("\x1b[34m"); break;
    case 35: kputs("\x1b[35m"); break;
    case 36: kputs("\x1b[36m"); break;
    case 37: kputs("\x1b[37m"); break;
    case 92: kputs("\x1b[92m"); break;
    default: kputs("\x1b[0m"); break;
  }
  f->rax = 1u;
}

static void api_sleep(trap_frame_t *f) {
  UINT64 ms = f->rdi;
  UINT32 ticks = (UINT32)((ms + 9u) / 10u);

  if (ticks == 0u) {
    ticks = 1u;
  }
  /* Park with no waker: only the tick deadline retires the wait. Rewind to
   * the `syscall` so the thunk replays when the task runs again; the entry
   * check above then turns the timeout into success. */
  sched_park(WIN32_SLEEP_PORT, ticks);
  f->rip -= 2u;
}

static void api_ticks(trap_frame_t *f, int wide) {
  UINT64 ms = sched_ticks() * 10u; /* the LAPIC tick is 10 ms, lapic.c */

  f->rax = wide ? ms : (UINT64)(UINT32)ms;
}

static void api_reg_open(trap_frame_t *f) {
  task_t *t = sched_current();
  char    path[WIN32_REG_KEY_LEN + 16u];
  UINT64  out_va = 0;
  UINT64  handle = 0;

  if (t == NULL || key_path(t->cr3, f->rdi, f->rdx, path, sizeof(path)) != 0 ||
      stack_arg(f, t, 5u, &out_va) != 0 || out_va == 0u) {
    if (t != NULL) {
      t->win32_last_error = WIN32_ERROR_FILE_NOT_FOUND;
    }
    f->rax = WIN32_ERROR_FILE_NOT_FOUND;
    return;
  }
  /* The prototype does not require the key to exist yet: opening is what
   * creates the name, and a later set makes it appear in the table. */
  if (key_open(t->pid, path, &handle) != 0) {
    t->win32_last_error = WIN32_ERROR_INVALID_PARAM;
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  (void)user_copy(t->cr3, out_va, &handle, 8u, 1);
  t->win32_last_error = WIN32_ERROR_SUCCESS;
  f->rax = WIN32_ERROR_SUCCESS;
}

static void api_reg_query(trap_frame_t *f) {
  task_t *t = sched_current();
  char    path[WIN32_REG_KEY_LEN + 16u];
  char    name[WIN32_REG_VALUE_LEN];
  win32_reg_entry_t *e;
  UINT64  type_va = 0;
  UINT64  data_va = 0;
  UINT64  size_va = 0;
  UINT32  want;

  if (t == NULL || key_path(t->cr3, f->rdi, 0, path, sizeof(path)) != 0 ||
      read_user_str(t->cr3, f->rdx, name, sizeof(name)) != 0 ||
      stack_arg(f, t, 5u, &data_va) != 0 ||
      stack_arg(f, t, 6u, &size_va) != 0) {
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  type_va = f->r9;
  e = reg_find(path, name);
  if (e == NULL) {
    if (t != NULL) {
      t->win32_last_error = WIN32_ERROR_FILE_NOT_FOUND;
    }
    f->rax = WIN32_ERROR_FILE_NOT_FOUND;
    return;
  }
  if (type_va != 0u) {
    (void)user_copy(t->cr3, type_va, &e->type, 4u, 1);
  }
  if (data_va == 0u) {
    if (size_va != 0u) {
      (void)user_copy(t->cr3, size_va, &e->len, 4u, 1);
    }
    f->rax = WIN32_ERROR_SUCCESS;
    return;
  }
  want = e->len;
  if (size_va != 0u) {
    UINT32 cap = 0;

    if (user_copy(t->cr3, size_va, &cap, 4u, 0) != 0) {
      f->rax = WIN32_ERROR_INVALID_PARAM;
      return;
    }
    if (cap < want) {
      (void)user_copy(t->cr3, size_va, &e->len, 4u, 1);
      t->win32_last_error = 234u; /* ERROR_MORE_DATA */
      f->rax = 234u;
      return;
    }
  }
  if (want != 0u && user_copy(t->cr3, data_va, e->data, want, 1) != 0) {
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  if (size_va != 0u) {
    (void)user_copy(t->cr3, size_va, &e->len, 4u, 1);
  }
  t->win32_last_error = WIN32_ERROR_SUCCESS;
  f->rax = WIN32_ERROR_SUCCESS;
}

static void api_reg_set(trap_frame_t *f) {
  task_t *t = sched_current();
  char    path[WIN32_REG_KEY_LEN + 16u];
  char    name[WIN32_REG_VALUE_LEN];
  win32_reg_entry_t *e;
  UINT64  data_va = 0;
  UINT64  data_len = 0;

  /* RegSetValueExA(hkey, value name, reserved, type, data, size): the second
   * argument names the value, not a subkey - the key handle already carries
   * the path, which is why a program opens it with RegOpenKeyExA first.
   * Reserved (R8) is unused. */
  if (t == NULL || key_path(t->cr3, f->rdi, 0, path, sizeof(path)) != 0 ||
      read_user_str(t->cr3, f->rdx, name, sizeof(name)) != 0 ||
      stack_arg(f, t, 5u, &data_va) != 0 ||
      stack_arg(f, t, 6u, &data_len) != 0) {
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  if (data_len > WIN32_REG_DATA_LEN || (data_len != 0u && data_va == 0u)) {
    t->win32_last_error = WIN32_ERROR_INVALID_PARAM;
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  e = reg_alloc(path, name);
  if (e == NULL) {
    t->win32_last_error = WIN32_ERROR_INVALID_PARAM;
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  e->type = (UINT32)f->r9;
  e->len = (UINT32)data_len;
  if (data_len != 0u &&
      user_copy(t->cr3, data_va, e->data, data_len, 0) != 0) {
    t->win32_last_error = WIN32_ERROR_INVALID_PARAM;
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  (void)reg_save();
  t->win32_last_error = WIN32_ERROR_SUCCESS;
  f->rax = WIN32_ERROR_SUCCESS;
}

static void api_reg_close(trap_frame_t *f) {
  task_t *t = sched_current();

  if (t != NULL) {
    key_close(t->pid, f->rdi);
  }
  f->rax = WIN32_ERROR_SUCCESS;
}

/* ---- registry v2: Unicode, creation, deletion and enumeration -------- */

/* True when `key` names `prefix` itself or a descendant of it. */
static int reg_prefix_match(const char *key, const char *prefix) {
  UINT32 i = 0u;

  while (prefix[i] != '\0') {
    if (key[i] != prefix[i]) {
      return 0;
    }
    i++;
  }
  return key[i] == '\0' || key[i] == '\\';
}

static int reg_any_under(const char *path) {
  UINT32 i;

  for (i = 0u; i < g_reg.count && i < WIN32_REG_MAX_ENTRIES; i++) {
    if (reg_prefix_match(g_reg.e[i].key, path)) {
      return 1;
    }
  }
  return 0;
}

static int reg_delete_tree(const char *path) {
  UINT32 i;
  UINT32 w = 0u;
  int    removed = 0;

  for (i = 0u; i < g_reg.count && i < WIN32_REG_MAX_ENTRIES; i++) {
    if (reg_prefix_match(g_reg.e[i].key, path)) {
      removed = 1;
      continue;
    }
    if (w != i) {
      g_reg.e[w] = g_reg.e[i];
    }
    w++;
  }
  g_reg.count = w;
  if (removed) {
    (void)reg_save();
  }
  return removed;
}

/* Extract the next path component of entry `idx` under `path`. Returns 0
 * when the entry is not a descendant with another component. */
static int reg_subkey_component(const char *path, UINT32 idx, char *out,
                                UINT32 cap) {
  const char *k;
  UINT32 plen = 0u;
  UINT32 n = 0u;

  if (idx >= g_reg.count || idx >= WIN32_REG_MAX_ENTRIES) {
    return 0;
  }
  k = g_reg.e[idx].key;
  while (path[plen] != '\0') {
    if (k[plen] != path[plen]) {
      return 0;
    }
    plen++;
  }
  if (k[plen] != '\\' || k[plen + 1u] == '\0') {
    return 0;
  }
  k += plen + 1u;
  while (k[n] != '\0' && k[n] != '\\' && n + 1u < cap) {
    out[n] = k[n];
    n++;
  }
  out[n] = '\0';
  return n != 0u;
}

static void reg_enum_key_common(trap_frame_t *f, int wide) {
  task_t *t = sched_current();
  char    path[WIN32_REG_KEY_LEN + 16u];
  char    comp[WIN32_REG_KEY_LEN];
  char    prev[WIN32_REG_KEY_LEN];
  UINT32  want_index = (UINT32)f->rdx;
  UINT32  i, j;
  UINT32  distinct = 0u;
  int     found = 0;
  UINT32  required;
  UINT32  cap = 0u;
  UINT32  nlen = 0u;

  if (t == NULL || key_path(t->cr3, f->rdi, 0, path, sizeof(path)) != 0) {
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  for (i = 0u; i < g_reg.count && i < WIN32_REG_MAX_ENTRIES; i++) {
    if (!reg_subkey_component(path, i, comp, sizeof(comp))) {
      continue;
    }
    for (j = 0u; j < i; j++) {
      if (reg_subkey_component(path, j, prev, sizeof(prev)) &&
          text_equal(prev, comp)) {
        break;
      }
    }
    if (j != i) {
      continue;
    }
    if (distinct == want_index) {
      found = 1;
      break;
    }
    distinct++;
  }
  if (!found) {
    t->win32_last_error = 259u; /* ERROR_NO_MORE_ITEMS */
    f->rax = 259u;
    return;
  }
  nlen = 0u;
  while (comp[nlen] != '\0') {
    nlen++;
  }
  if (f->r9 != 0u) {
    (void)user_copy(t->cr3, f->r9, &cap, 4u, 0);
  }
  required = wide ? (nlen + 1u) : (nlen + 1u); /* same count in TCHARs */
  if (f->r8 == 0u || f->r9 == 0u || cap < required) {
    if (f->r9 != 0u) {
      (void)user_copy(t->cr3, f->r9, &required, 4u, 1);
    }
    t->win32_last_error = 234u;
    f->rax = 234u;
    return;
  }
  if (wide) {
    UINT16 w[WIN32_REG_KEY_LEN];
    UINT32 wn = win32_utf8_to_wide(comp, nlen, w,
                                   sizeof(w) / sizeof(w[0]) - 1u);
    UINT32 k;

    w[wn] = 0u;
    for (k = 0u; k <= wn; k++) {
      (void)user_copy(t->cr3, f->r8 + (UINT64)k * 2u, &w[k], 2u, 1);
    }
  } else {
    (void)user_copy(t->cr3, f->r8, comp, nlen + 1u, 1);
  }
  if (f->r9 != 0u) {
    (void)user_copy(t->cr3, f->r9, &nlen, 4u, 1);
  }
  t->win32_last_error = 0u;
  f->rax = WIN32_ERROR_SUCCESS;
}

static void reg_enum_value_common(trap_frame_t *f, int wide) {
  task_t *t = sched_current();
  char    path[WIN32_REG_KEY_LEN + 16u];
  UINT32  want_index = (UINT32)f->rdx;
  UINT32  seen = 0u;
  UINT32  i;
  win32_reg_entry_t *e = NULL;
  UINT32  name_cap = 0u;
  UINT32  nlen = 0u;
  UINT64  type_va = 0u;
  UINT64  data_va = 0u;
  UINT64  data_len_va = 0u;
  UINT32  data_cap = 0u;

  if (t == NULL || key_path(t->cr3, f->rdi, 0, path, sizeof(path)) != 0) {
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  for (i = 0u; i < g_reg.count && i < WIN32_REG_MAX_ENTRIES; i++) {
    if (text_equal(g_reg.e[i].key, path) && !reg_is_placeholder(&g_reg.e[i])) {
      if (seen == want_index) {
        e = &g_reg.e[i];
        break;
      }
      seen++;
    }
  }
  if (e == NULL) {
    t->win32_last_error = 259u;
    f->rax = 259u;
    return;
  }
  if (f->r9 != 0u) {
    (void)user_copy(t->cr3, f->r9, &name_cap, 4u, 0);
  }
  nlen = 0u;
  while (e->value[nlen] != '\0') {
    nlen++;
  }
  if (f->r8 == 0u || f->r9 == 0u || name_cap < nlen + 1u) {
    UINT32 req = nlen + 1u;

    if (f->r9 != 0u) {
      (void)user_copy(t->cr3, f->r9, &req, 4u, 1);
    }
    t->win32_last_error = 234u;
    f->rax = 234u;
    return;
  }
  if (wide) {
    UINT16 w[WIN32_REG_VALUE_LEN];
    UINT32 wn = win32_utf8_to_wide(e->value, nlen, w,
                                   sizeof(w) / sizeof(w[0]) - 1u);
    UINT32 k;

    w[wn] = 0u;
    for (k = 0u; k <= wn; k++) {
      (void)user_copy(t->cr3, f->r8 + (UINT64)k * 2u, &w[k], 2u, 1);
    }
  } else {
    (void)user_copy(t->cr3, f->r8, e->value, nlen + 1u, 1);
  }
  if (f->r9 != 0u) {
    (void)user_copy(t->cr3, f->r9, &nlen, 4u, 1);
  }
  if (stack_arg(f, t, 6u, &type_va) != 0 ||
      stack_arg(f, t, 7u, &data_va) != 0 ||
      stack_arg(f, t, 8u, &data_len_va) != 0) {
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  if (type_va != 0u) {
    (void)user_copy(t->cr3, type_va, &e->type, 4u, 1);
  }
  if (data_len_va != 0u) {
    (void)user_copy(t->cr3, data_len_va, &data_cap, 4u, 0);
  }
  if (data_va == 0u || data_len_va == 0u) {
    if (data_len_va != 0u) {
      (void)user_copy(t->cr3, data_len_va, &e->len, 4u, 1);
    }
    t->win32_last_error = 0u;
    f->rax = WIN32_ERROR_SUCCESS;
    return;
  }
  if (data_cap < e->len) {
    (void)user_copy(t->cr3, data_len_va, &e->len, 4u, 1);
    t->win32_last_error = 234u;
    f->rax = 234u;
    return;
  }
  if (e->len != 0u &&
      user_copy(t->cr3, data_va, e->data, e->len, 1) != 0) {
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  if (data_len_va != 0u) {
    (void)user_copy(t->cr3, data_len_va, &e->len, 4u, 1);
  }
  t->win32_last_error = 0u;
  f->rax = WIN32_ERROR_SUCCESS;
}

static void reg_query_info_common(trap_frame_t *f, int wide) {
  task_t *t = sched_current();
  char    path[WIN32_REG_KEY_LEN + 16u];
  UINT32  i, j;
  UINT32  subkeys = 0u;
  UINT32  values = 0u;
  UINT32  max_sub = 0u;
  UINT32  max_valname = 0u;
  UINT32  max_valdata = 0u;
  char    comp[WIN32_REG_KEY_LEN];
  char    prev[WIN32_REG_KEY_LEN];
  UINT64  arg = 0u;
  UINT32  zero = 0u;
  UINT32  n;

  (void)wide;
  if (t == NULL || key_path(t->cr3, f->rdi, 0, path, sizeof(path)) != 0) {
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  if (f->rdx != 0u && f->r8 != 0u) {
    (void)user_copy(t->cr3, f->r8, &zero, 4u, 1);
  }
  for (i = 0u; i < g_reg.count && i < WIN32_REG_MAX_ENTRIES; i++) {
    if (text_equal(g_reg.e[i].key, path) && !reg_is_placeholder(&g_reg.e[i])) {
      values++;
      for (j = 0u; g_reg.e[i].value[j] != '\0'; j++) {
      }
      if (j > max_valname) max_valname = j;
      if (g_reg.e[i].len > max_valdata) max_valdata = g_reg.e[i].len;
    }
    if (reg_subkey_component(path, i, comp, sizeof(comp))) {
      for (j = 0u; j < i; j++) {
        if (reg_subkey_component(path, j, prev, sizeof(prev)) &&
            text_equal(prev, comp)) {
          break;
        }
      }
      if (j == i) {
        subkeys++;
        for (j = 0u; comp[j] != '\0'; j++) {
        }
        if (j > max_sub) max_sub = j;
      }
    }
  }
  if (stack_arg(f, t, 5u, &arg) == 0 && arg != 0u) {
    (void)user_copy(t->cr3, arg, &subkeys, 4u, 1);
  }
  if (stack_arg(f, t, 6u, &arg) == 0 && arg != 0u) {
    (void)user_copy(t->cr3, arg, &max_sub, 4u, 1);
  }
  if (stack_arg(f, t, 7u, &arg) == 0 && arg != 0u) {
    (void)user_copy(t->cr3, arg, &zero, 4u, 1);
  }
  if (stack_arg(f, t, 8u, &arg) == 0 && arg != 0u) {
    (void)user_copy(t->cr3, arg, &values, 4u, 1);
  }
  if (stack_arg(f, t, 9u, &arg) == 0 && arg != 0u) {
    (void)user_copy(t->cr3, arg, &max_valname, 4u, 1);
  }
  if (stack_arg(f, t, 10u, &arg) == 0 && arg != 0u) {
    (void)user_copy(t->cr3, arg, &max_valdata, 4u, 1);
  }
  if (stack_arg(f, t, 11u, &arg) == 0 && arg != 0u) {
    (void)user_copy(t->cr3, arg, &zero, 4u, 1);
  }
  if (stack_arg(f, t, 12u, &arg) == 0 && arg != 0u) {
    (void)user_copy(t->cr3, arg, &zero, 8u, 1);
  }
  n = 0u;
  (void)n;
  t->win32_last_error = 0u;
  f->rax = WIN32_ERROR_SUCCESS;
}

static void api_reg_open_w(trap_frame_t *f) {
  task_t *t = sched_current();
  char    sub[WIN32_REG_KEY_LEN];
  UINT64  scratch;
  trap_frame_t g;

  if (t == NULL) {
    f->rax = WIN32_ERROR_FILE_NOT_FOUND;
    return;
  }
  if (f->rdx == 0u) {
    sub[0] = '\0';
  } else if (win32_read_wide_utf8(t, f->rdx, sub, sizeof(sub)) != 0) {
    f->rax = WIN32_ERROR_FILE_NOT_FOUND;
    return;
  }
  scratch = win32_put_scratch(t, sub);
  if (scratch == 0u) {
    f->rax = WIN32_ERROR_FILE_NOT_FOUND;
    return;
  }
  g = *f;
  g.rdx = scratch;
  api_reg_open(&g);
  *f = g;
}

static void api_reg_create(trap_frame_t *f, int wide) {
  task_t *t = sched_current();
  char    path[WIN32_REG_KEY_LEN + 16u];
  char    sub[WIN32_REG_KEY_LEN];
  UINT64  scratch = 0u;
  trap_frame_t g;
  UINT64  result_va = 0u;
  UINT64  disp_va = 0u;
  UINT64  handle = 0u;
  UINT32  disp = 0u;

  if (t == NULL) {
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  g = *f;
  if (wide) {
    if (f->rdx != 0u) {
      if (win32_read_wide_utf8(t, f->rdx, sub, sizeof(sub)) != 0) {
        f->rax = WIN32_ERROR_INVALID_PARAM;
        return;
      }
      scratch = win32_put_scratch(t, sub);
      if (scratch == 0u) {
        f->rax = WIN32_ERROR_INVALID_PARAM;
        return;
      }
      g.rdx = scratch;
    }
  }
  if (key_path(t->cr3, g.rdi, g.rdx, path, sizeof(path)) != 0 ||
      stack_arg(f, t, 8u, &result_va) != 0 || result_va == 0u) {
    t->win32_last_error = WIN32_ERROR_INVALID_PARAM;
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  disp = reg_any_under(path) ? 2u : 1u;
  if (disp == 1u) {
    win32_reg_entry_t *mk = reg_alloc(path, "");

    if (mk != NULL) {
      mk->type = 0u;
      mk->len = 0u;
      (void)reg_save();
    }
  }
  if (key_open(t->pid, path, &handle) != 0) {
    t->win32_last_error = WIN32_ERROR_INVALID_PARAM;
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  (void)user_copy(t->cr3, result_va, &handle, 8u, 1);
  if (stack_arg(f, t, 9u, &disp_va) == 0 && disp_va != 0u) {
    (void)user_copy(t->cr3, disp_va, &disp, 4u, 1);
  }
  t->win32_last_error = 0u;
  f->rax = WIN32_ERROR_SUCCESS;
}

static void api_reg_query_w(trap_frame_t *f) {
  task_t *t = sched_current();
  char    name[WIN32_REG_VALUE_LEN];
  UINT64  scratch;
  trap_frame_t g;

  if (t == NULL) {
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  if (f->rdx == 0u) {
    name[0] = '\0';
  } else if (win32_read_wide_utf8(t, f->rdx, name, sizeof(name)) != 0) {
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  scratch = win32_put_scratch(t, name);
  if (scratch == 0u) {
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  g = *f;
  g.rdx = scratch;
  api_reg_query(&g);
  *f = g;
}

static void api_reg_set_w(trap_frame_t *f) {
  task_t *t = sched_current();
  char    name[WIN32_REG_VALUE_LEN];
  UINT64  scratch;
  trap_frame_t g;

  if (t == NULL) {
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  if (f->rdx == 0u) {
    name[0] = '\0';
  } else if (win32_read_wide_utf8(t, f->rdx, name, sizeof(name)) != 0) {
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  scratch = win32_put_scratch(t, name);
  if (scratch == 0u) {
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  g = *f;
  g.rdx = scratch;
  api_reg_set(&g);
  *f = g;
}

static void api_reg_delete_key(trap_frame_t *f, int wide) {
  task_t *t = sched_current();
  char    path[WIN32_REG_KEY_LEN + 16u];
  char    sub[WIN32_REG_KEY_LEN];
  UINT64  scratch = 0u;
  trap_frame_t g;

  if (t == NULL) {
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  g = *f;
  if (wide && f->rdx != 0u) {
    if (win32_read_wide_utf8(t, f->rdx, sub, sizeof(sub)) != 0 ||
        (scratch = win32_put_scratch(t, sub)) == 0u) {
      f->rax = WIN32_ERROR_INVALID_PARAM;
      return;
    }
    g.rdx = scratch;
  }
  if (key_path(t->cr3, g.rdi, g.rdx, path, sizeof(path)) != 0) {
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  if (!reg_delete_tree(path)) {
    t->win32_last_error = WIN32_ERROR_FILE_NOT_FOUND;
    f->rax = WIN32_ERROR_FILE_NOT_FOUND;
    return;
  }
  t->win32_last_error = 0u;
  f->rax = WIN32_ERROR_SUCCESS;
}

static void api_reg_delete_value(trap_frame_t *f, int wide) {
  task_t *t = sched_current();
  char    path[WIN32_REG_KEY_LEN + 16u];
  char    name[WIN32_REG_VALUE_LEN];
  UINT32  i;
  UINT32  w = 0u;
  int     removed = 0;

  if (t == NULL || key_path(t->cr3, f->rdi, 0, path, sizeof(path)) != 0) {
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  if (f->rdx == 0u) {
    name[0] = '\0';
  } else if (wide) {
    if (win32_read_wide_utf8(t, f->rdx, name, sizeof(name)) != 0) {
      f->rax = WIN32_ERROR_INVALID_PARAM;
      return;
    }
  } else if (read_user_str(t->cr3, f->rdx, name, sizeof(name)) != 0) {
    f->rax = WIN32_ERROR_INVALID_PARAM;
    return;
  }
  for (i = 0u; i < g_reg.count && i < WIN32_REG_MAX_ENTRIES; i++) {
    if (text_equal(g_reg.e[i].key, path) &&
        text_equal(g_reg.e[i].value, name)) {
      removed = 1;
      continue;
    }
    if (w != i) {
      g_reg.e[w] = g_reg.e[i];
    }
    w++;
  }
  g_reg.count = w;
  if (!removed) {
    t->win32_last_error = WIN32_ERROR_FILE_NOT_FOUND;
    f->rax = WIN32_ERROR_FILE_NOT_FOUND;
    return;
  }
  (void)reg_save();
  t->win32_last_error = 0u;
  f->rax = WIN32_ERROR_SUCCESS;
}

/* ---- dispatcher -------------------------------------------------------- */

/* ---- second block ------------------------------------------------------ */

static void api_module_file_name(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32  cap = (UINT32)f->r8;
  UINT64  mod = f->rdi;
  char    tmp[256];
  char    vfs[256];
  UINT32  n;

  if (t == NULL || f->rdx == 0u || cap == 0u) {
    if (t != NULL) {
      t->win32_last_error = 6u; /* ERROR_INVALID_HANDLE */
    }
    f->rax = 0u;
    return;
  }
  tmp[0] = '\0';
  if (mod == 0u || mod == t->win32_image_base) {
    n = 0;
    while (t->name[n] != '\0' && n + 1u < sizeof(tmp)) {
      tmp[n] = t->name[n];
      n++;
    }
    tmp[n] = '\0';
  } else if (mod >= WIN32_DLL_HANDLE && mod < WIN32_DLL_HANDLE + 64u &&
             win32_builtin_dll_name((UINT32)(mod - WIN32_DLL_HANDLE)) != NULL) {
    const char *dn = win32_builtin_dll_name((UINT32)(mod - WIN32_DLL_HANDLE));
    const char *pre = "C:\\Windows\\System32\\";
    UINT32 p = 0, q = 0;

    while (pre[p] != '\0' && p + 1u < sizeof(tmp)) {
      tmp[p] = pre[p];
      p++;
    }
    while (dn[q] != '\0' && p + 1u < sizeof(tmp)) {
      tmp[p++] = dn[q++];
    }
    tmp[p] = '\0';
  } else if (t->abi == TASK_ABI_WIN32 &&
             pe_dll_get_path(t, mod, vfs, sizeof(vfs)) == 0) {
    win32_display_path(vfs, tmp, sizeof(tmp));
  } else {
    t->win32_last_error = 6u;
    f->rax = 0u;
    return;
  }
  n = 0;
  while (tmp[n] != '\0' && n + 1u < cap) {
    UINT8 c = (UINT8)tmp[n];

    if (user_copy(t->cr3, f->rdx + n, &c, 1u, 1) != 0) {
      f->rax = 0u;
      return;
    }
    n++;
  }
  {
    UINT8 zero = 0u;

    (void)user_copy(t->cr3, f->rdx + n, &zero, 1u, 1);
  }
  f->rax = n;
}

static void api_virtual_alloc(trap_frame_t *f) {
  task_t        *t = sched_current();
  win32_alloc_t *a;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  /* The requested address is ignored: the process has one window and no
   * way to ask for a slot inside it. Every caller in practice passes NULL. */
  a = arena_carve(t, f->rdx);
  if (a == NULL) {
    t->win32_last_error = 8u; /* ERROR_NOT_ENOUGH_MEMORY */
    f->rax = 0u;
    return;
  }
  f->rax = a->va;
}

static void api_virtual_free(trap_frame_t *f) {
  task_t *t = sched_current();

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  f->rax = arena_release(t->pid, f->rdi) ? 1u : 0u;
}

static void api_get_process_heap(trap_frame_t *f) {
  f->rax = WIN32_HEAP_HANDLE;
}

static void api_heap_alloc(trap_frame_t *f) {
  task_t        *t = sched_current();
  win32_alloc_t *a;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  a = arena_carve(t, f->r8);
  f->rax = a != NULL ? a->va : 0u;
}

static void api_heap_free(trap_frame_t *f) {
  task_t *t = sched_current();

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  f->rax = arena_release(t->pid, f->rdx) ? 1u : 0u;
}

/* SYSTEMTIME is eight WORDs: year, month, day of week, day, hour, minute,
 * second, millisecond - in that order, which is why the day of week sits
 * between the month and the day. GetSystemTime and GetLocalTime differ only
 * in whether the kernel's time zone is applied, so both go through this
 * filler. */
static void win32_fill_time(UINT16 st[8], int local) {
  rtc_calendar_t now = {.year = 1970u, .month = 1u, .day = 1u, .weekday = 4u};
  UINT64 ms;

  (void)rtc_calendar_read(local, &now);
  ms = (UINT64)sched_ticks() * 10u;
  st[0] = now.year;
  st[1] = now.month;
  st[2] = now.weekday;
  st[3] = now.day;
  st[4] = now.hour;
  st[5] = now.minute;
  st[6] = now.second;
  st[7] = (UINT16)(ms % 1000u);
}

static void win32_put_time(trap_frame_t *f, int local) {
  task_t *t = sched_current();
  UINT16 st[8];

  if (t == NULL || f->rdi == 0u) {
    f->rax = 0u;
    return;
  }
  win32_fill_time(st, local);
  if (user_copy(t->cr3, f->rdi, st, (UINT32)sizeof(st), 1) != 0) {
    f->rax = 0u;
    return;
  }
  f->rax = 0u; /* neither call returns anything */
}

static void api_system_time(trap_frame_t *f) { win32_put_time(f, 0); }

static void api_local_time(trap_frame_t *f) { win32_put_time(f, 1); }

static void api_qpc(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT64 count = (UINT64)sched_ticks() * 10u * 10000u; /* 100 ns units */

  if (t != NULL && f->rdi != 0u) {
    (void)user_copy(t->cr3, f->rdi, &count, 8u, 1);
  }
  f->rax = 1u;
}

static void api_qpf(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT64 freq = 10000000u;

  if (t != NULL && f->rdi != 0u) {
    (void)user_copy(t->cr3, f->rdi, &freq, 8u, 1);
  }
  f->rax = 1u;
}

static void api_ids(trap_frame_t *f) {
  task_t *t = sched_current();

  f->rax = t != NULL ? t->pid : 0u;
}

/* 48 bytes: architecture, page size, the application address window, the
 * processor mask and counts, the allocation granularity, then three level
 * and revision words. A program reads this once at start-up and sizes its
 * arenas from it; the numbers below describe exactly what this machine is. */
static void api_system_info(trap_frame_t *f) {
  task_t *t = sched_current();
  struct {
    UINT16 arch;
    UINT16 reserved;
    UINT32 page;
    UINT64 min_addr;
    UINT64 max_addr;
    UINT64 mask;
    UINT32 processors;
    UINT32 type;
    UINT32 granularity;
    UINT16 level;
    UINT16 revision;
  } si;
  UINT32 cpus = sched_task_count();

  if (t == NULL || f->rdi == 0u) {
    f->rax = 0u;
    return;
  }
  memset(&si, 0, sizeof(si));
  si.arch = 9u; /* PROCESSOR_ARCHITECTURE_AMD64 */
  si.page = WIN32_PAGE;
  si.min_addr = 0x10000ULL;
  si.max_addr = 0x7FFEFFFFULL;
  si.mask = cpus >= 64u ? 0xFFFFFFFFFFFFFFFFULL
                       : ((1ULL << (cpus == 0u ? 1u : cpus)) - 1ULL);
  si.processors = cpus == 0u ? 1u : cpus;
  si.type = 8664u;
  si.granularity = 65536u;
  si.level = 6u;
  si.revision = 0x3C03u;
  if (user_copy(t->cr3, f->rdi, &si, (UINT32)sizeof(si), 1) != 0) {
    f->rax = 0u;
    return;
  }
  f->rax = 0u;
}

/* The handler is accepted, never invoked: an exception in this layer ends
 * the process, and pretending otherwise would hide the failure. Returning
 * the previous filter is what the caller expects. */
static void api_set_filter(trap_frame_t *f) {
  f->rax = f->rdi;
}

/* ---- third block: user32 and gdi32 ------------------------------------- */

/* A Win32 program that draws does four things in order: register a window
 * class (which carries its window procedure), create a window, pump the
 * message queue, and paint. This block implements exactly those four, and
 * the state they need is per process because a class registration and a
 * window handle belong to the program that made them.
 *
 * Two structural choices are worth naming:
 *
 *   - The window itself is a Novus-WM window. The kernel drives the WM's
 *     request handlers with the process id as owner (nwm_owner_*), so the
 *     desktop's z-order, focus, drag and close button all work on a Win32
 *     window without a second geometry model to drift.
 *   - Painting is a display list, not a pixel buffer: FillRect and TextOut
 *     append items that BeginPaint cleared, and EndPaint commits them. That
 *     is the WM's existing protocol, so a Win32 window paints through the
 *     same path as a native app - and it is why the layer needs no shared
 *     memory yet.
 *
 * Message routing: the WM sends events to the owner's inbox (the process
 * id is the port), so the pump here drains that inbox and turns NWM events
 * into the WM_* messages a Windows program expects. Nothing is lost when
 * the program is busy: events queue in the inbox, and the pump runs at the
 * top of every GetMessage/PeekMessage.
 */

#include "../wm/novus-wm/nwm.h"
#include "../wm/novus-wm/nwm_proto.h"
#include "../graphics/nd_input.h"
#include "../graphics/nd.h"
#include "../graphics/nd_ttf.h"

#define WIN32_GUI_MAX_PROCS   4u
#define WIN32_GUI_MAX_CLASSES 6u
#define WIN32_GUI_MAX_WINDOWS 4u
#define WIN32_GUI_MSGQ        16u
#define WIN32_GUI_PENS        8u
#define WIN32_GUI_TIMERS      4u
/* How long a window waits on its inbox before the pump runs again, in
 * scheduler ticks. Short enough that a message feels immediate, long enough
 * that an idle window is not spinning. */
#define WIN32_MSG_POLL_TICKS 5u

#define WIN32_HWND_BASE       0x40000000u
/* Frame thickness this layer assumes when it converts between client and
 * screen space: Novus-WM draws a one-pixel border and a 32-pixel caption. */
#define WIN32_FRAME_BORDER    1
#define WIN32_FRAME_CAPTION   NWM_TITLE_H
#define WIN32_FIND_DATA_LEN 320u

#define WM_CREATE     0x0001u
#define WM_DESTROY    0x0002u
#define WM_SIZE       0x0005u
#define WM_SETFOCUS   0x0007u
#define WM_KILLFOCUS  0x0008u
#define WM_PAINT      0x000Fu
#define WM_CLOSE      0x0010u
#define WM_QUIT       0x0012u
#define WM_KEYDOWN    0x0100u
#define WM_KEYUP      0x0101u
#define WM_CHAR       0x0102u
#define WM_MOUSEMOVE  0x0200u
#define WM_LBUTTONDOWN 0x0201u
#define WM_LBUTTONUP  0x0202u
#define WM_RBUTTONDOWN 0x0204u
#define WM_RBUTTONUP  0x0205u
#define WM_CONTEXTMENU 0x007Bu
#define WM_TIMER      0x0113u
#define WM_ERASEBKGND 0x0014u
#define WM_COMMAND    0x0111u

/* Control notification codes, the ones a button posts to its parent. */
#define BN_CLICKED    0u

/* Child controls. They are not compositor windows: a control is a small
 * record the layer draws at the end of its parent's paint and hit-tests
 * during its parent's mouse messages, which is what Windows does behind
 * CreateWindowExA("BUTTON", ...) anyway. The handle carries its own base so
 * a program can tell a control from a top-level window by the high bits. */
#define WIN32_GUI_MAX_CHILDREN 8u
#define WIN32_CHILD_HWND_BASE  0x41000000u
#define WIN32_CHILD_STATIC     1u
#define WIN32_CHILD_BUTTON     2u
#define WIN32_CHILD_EDIT       3u
#define WIN32_CHILD_TEXT_MAX   96u

/* MessageBoxA. The ids it returns are the ones Windows uses, and the button
 * sets it knows are the three a message box is actually asked for. */
#define WIN32_MB_OK       0x00000000u
#define WIN32_MB_OKCANCEL 0x00000001u
#define WIN32_MB_YESNO    0x00000004u
#define WIN32_IDOK        1u
#define WIN32_IDCANCEL    2u
#define WIN32_IDYES       6u
#define WIN32_IDNO        7u
#define WIN32_MSGBOX_MAX_LINES 4u
#define WIN32_MSGBOX_LINE_H    16

/* Menus. A menu is a small table of items owned by the layer, attached to a
 * window and drawn as a strip along the top of its client area. Windows puts
 * the bar in the non-client area; this compositor has no menu strip of its
 * own yet, so the bar covers the top WIN32_MENU_BAR_H pixels of the client
 * and the layer takes the clicks in that band before the program sees them.
 * That is a visible difference, not a hidden one. */
#define WIN32_GUI_MAX_MENUS     4u
#define WIN32_GUI_MAX_MENU_ITEMS 8u
#define WIN32_MENU_HANDLE_BASE  0x24000000u
#define WIN32_MENU_TEXT_MAX     24u
#define WIN32_MENU_BAR_H        20
#define WIN32_MENU_ITEM_H       18
#define WIN32_MENU_POPUP_W      140
#define WIN32_MENU_POPUP_PAD    4
#define MF_SEPARATOR 0x00000800u
#define MF_CHECKED   0x00000008u
#define MF_DISABLED  0x00000002u
#define MF_GRAYED    0x00000001u

/* Resources. The loader does not parse the .rsrc section, but the image is
 * mapped at a known base, so the Win32 side can walk the resource directory
 * itself - the same tree Windows exposes through FindResource. */
#define WIN32_RES_HANDLE_BASE 0x25000000u
#define WIN32_RES_MAX         8u
#define RT_STRING             6u
#define RT_RCDATA             10u
/* TrackPopupMenu flags. Unsupported flags are ignored rather than causing a
 * fake failure, so a ported program can still display its context menu. */
#define TPM_CENTERALIGN  0x0004u
#define TPM_RIGHTALIGN   0x0008u
#define TPM_VCENTERALIGN 0x0010u
#define TPM_BOTTOMALIGN  0x0020u
#define TPM_RETURNCMD    0x0100u

#define WIN32_ERROR_INVALID_HANDLE 6u
#define WIN32_ERROR_INVALID_PARAM  87u

/* MSG as Windows lays it out for x64: 48 bytes, and the offsets matter
 * because the user-space dispatch stub reads them directly. */
typedef struct {
  UINT64 hwnd;
  UINT32 message;
  UINT32 pad;
  UINT64 wparam;
  UINT64 lparam;
  UINT32 time;
  INT32  x;
  INT32  y;
} win32_msg_t;

typedef struct {
  UINT8  used;
  char   name[32];
  UINT64 wndproc;
  UINT32 bg;      /* 0x00RRGGBB, already converted from COLORREF */
} win32_class_t;

typedef struct {
  UINT8  used;
  UINT32 hwnd;
  UINT32 win;     /* Novus-WM window id */
  INT32  w, h;    /* client size */
  INT32  x, y;    /* frame position the program asked for, in screen space */
  UINT32 bg;
  UINT8  painting;
  UINT8  dirty;   /* InvalidateRect asked for a repaint */
  char   title[NWM_TITLE_MAX];
  char   cls[32];   /* registered class name, for GetClassName */
  UINT64 userdata; /* SetWindowLongPtrA(GWLP_USERDATA) */
  /* The menu attached with SetMenu, and the popup the user has open. The
   * popup is a state the layer keeps, not a separate window. */
  UINT32 menu;
  UINT8  menu_open;
  UINT8  menu_open_idx;
  UINT8  ctx_open;    /* TrackPopupMenu popup is showing */
  UINT8  ctx_retcmd;  /* TPM_RETURNCMD: do not post WM_COMMAND */
  UINT32 ctx_menu;    /* menu handle for the context popup */
  INT32  ctx_x;       /* client-space origin of the popup */
  INT32  ctx_y;
  UINT32 ctx_result;  /* id chosen by the popup, 0 when dismissed */
} win32_wnd_t;

typedef struct {
  UINT8  used;
  UINT32 hwnd;
  UINT32 parent;   /* the top-level window this control belongs to */
  UINT8  kind;     /* WIN32_CHILD_STATIC / _BUTTON / _EDIT */
  UINT8  pressed;  /* button: the pointer is down inside it */
  UINT8  caret;    /* edit: draw the insertion bar */
  UINT8  pad0;
  UINT32 ins;      /* edit: insertion point, measured in bytes */
  INT32  x, y, w, h;
  char   text[WIN32_CHILD_TEXT_MAX];
} win32_child_t;

typedef struct {
  UINT8 used;
  UINT32 id;      /* the id WM_COMMAND carries, for a real item */
  UINT32 sub;     /* MF_POPUP: the menu this bar item drops down */
  UINT8 sep;      /* separator: a line, not a command */
  UINT8 checked;
  UINT8 disabled;
  char  text[WIN32_MENU_TEXT_MAX];
} win32_mitem_t;

typedef struct {
  UINT8         used;
  UINT8         n;    /* how many items have been appended */
  win32_mitem_t item[WIN32_GUI_MAX_MENU_ITEMS];
} win32_menu_t;

/* One resolved resource: the address the program may read and its size. A
 * Windows HRSRC is opaque, so the handle is an index into this table. */
typedef struct {
  UINT8  used;
  UINT32 h;
  UINT64 va;
  UINT32 size;
} win32_res_t;

typedef struct {
  UINT8       used;
  UINT64      pid;
  UINT8       stub_ready;
  UINT32      nclass;
  win32_class_t cls[WIN32_GUI_MAX_CLASSES];
  win32_wnd_t wnd[WIN32_GUI_MAX_WINDOWS];
  win32_child_t kid[WIN32_GUI_MAX_CHILDREN];
  win32_menu_t  menu[WIN32_GUI_MAX_MENUS];
  win32_res_t   res[WIN32_RES_MAX];
  UINT32      focus_child; /* the control that owns typing, 0 = the window */
  win32_msg_t q[WIN32_GUI_MSGQ];
  UINT32      qh, qn;
  UINT8       quit_pending;
  UINT32      quit_code;
  UINT32      paint_hwnd;
  /* imm32 input-method context state (one per process) */
  UINT32      imm_ctx;
  UINT32      imm_conv;
  UINT8       imm_open;
  UINT32      focus_hwnd; /* the window the WM is routing keys to */
  /* A message box: the layer's own modal window, no class and no procedure.
   * While it is up the program is parked inside MessageBoxA, so its events
   * are settled here rather than handed to a window procedure. */
  UINT32      msgbox_hwnd;
  UINT32      msgbox_result; /* 0 = still open, else the id to return */
  UINT32      msgbox_owner;  /* the window that asked, for centring */
  UINT32      msgbox_type;   /* MB_OK / MB_OKCANCEL / MB_YESNO */
  UINT32      text_rgb;
  UINT32      bk_ref;   /* SetBkColor, kept as COLORREF */
  UINT8       bk_mode;  /* 1 = TRANSPARENT, 2 = OPAQUE */
  UINT32      pen_rgb;  /* SelectObject pen, already in RRGGBB */
  UINT32      pen_width;
  UINT32      brush_rgb; /* SelectObject brush, already in RRGGBB */
  INT16       cur_x, cur_y; /* MoveToEx position */
  /* Pens are the one object here that is more than a colour: a width lives
   * with it, so they get a small table and a handle that indexes into it. */
  UINT32      pen_h[WIN32_GUI_PENS];
  UINT32      pen_c[WIN32_GUI_PENS];
  UINT32      pen_w[WIN32_GUI_PENS];
  UINT32      nshape;   /* diagnostics: what the last paint submitted */
  UINT32      ntext;
  /* Timers. A program arms a few of them before the loop starts, and the
   * layer turns the tick counter into WM_TIMER when one comes due. */
  UINT8       tmr_used[WIN32_GUI_TIMERS];
  UINT32      tmr_hwnd[WIN32_GUI_TIMERS];
  UINT32      tmr_id[WIN32_GUI_TIMERS];
  UINT32      tmr_period[WIN32_GUI_TIMERS];
  UINT64      tmr_next[WIN32_GUI_TIMERS];
  UINT32      next_timer_id;
  /* Text layout state: SetTextAlign's TA_* bits and the extra space a
   * program asks for between characters. */
  UINT32      text_align;
  INT32       char_extra;
} win32_gui_t;

static win32_gui_t g_gui[WIN32_GUI_MAX_PROCS];

/* The stub DispatchMessageA runs in the program's own ring. Forty bytes of
 * x86-64 that call the procedure the kernel stored for this window:
 *
 *   mov  rax,[rcx]        ; MSG->hwnd
 *   and  eax,0xF          ; window slot
 *   mov  r11,[table+rax*8]
 *   test r11,r11
 *   jz   .none
 *   mov  r8, [rcx+0x10]   ; MSG->wParam
 *   mov  r9, [rcx+0x18]   ; MSG->lParam
 *   mov  edx,[rcx+0x08]   ; MSG->message
 *   mov  rax,rcx
 *   mov  rcx,[rax]        ; hwnd goes in RCX, the first argument
 *   sub  rsp,8            ; realign for the call
 *   call r11
 *   add  rsp,8
 *   ret
 * .none:
 *   xor  eax,eax
 *   ret
 */
static const UINT8 g_dispatch_stub[] = {
    0x48, 0x8B, 0x01,             /* mov %rax,(%rcx) */
    0x83, 0xE0, 0x0F,             /* and $0xF,%eax */
    0x4C, 0x8B, 0x1C, 0xC5,
    0x00, 0x8F, 0x00, 0x60,       /* mov 0x60008F00(,%rax,8),%r11 */
    0x4D, 0x85, 0xDB,             /* test %r11,%r11 */
    0x74, 0x1D,                   /* jz .none */
    0x4C, 0x8B, 0x41, 0x10,       /* mov 0x10(%rcx),%r8 */
    0x4C, 0x8B, 0x49, 0x18,       /* mov 0x18(%rcx),%r9 */
    0x8B, 0x51, 0x08,             /* mov 0x8(%rcx),%edx */
    0x48, 0x89, 0xC8,             /* mov %rcx,%rax */
    0x48, 0x8B, 0x08,             /* mov (%rax),%rcx */
    0x48, 0x83, 0xEC, 0x08,       /* sub $8,%rsp */
    0x41, 0xFF, 0xD3,             /* call %r11 */
    0x48, 0x83, 0xC4, 0x08,       /* add $8,%rsp */
    0xC3,                         /* ret */
    0x31, 0xC0,                   /* xor %eax,%eax */
    0xC3,                         /* ret */
};

/* COLORREF is 0x00BBGGRR while the WM's display list takes 0x00RRGGBB, so
 * every colour crosses this one conversion - a channel swap that would
 * otherwise turn a red rectangle blue. */
static UINT32 colorref_rgb(UINT32 c) {
  return ((c & 0xFFu) << 16) | (c & 0xFF00u) | ((c >> 16) & 0xFFu);
}

/* A background brush is either one of ours (high byte set, a plain colour)
 * or a system colour index, which the layer flattens to the face colour
 * because it has no palette yet. */
static UINT32 brush_rgb(UINT32 brush) {
  if ((brush & 0xFF000000u) == 0xFF000000u) {
    return colorref_rgb(brush & 0xFFFFFFu);
  }
  return 0x00FFFFFFu;
}

static win32_gui_t *gui_state(UINT64 pid, int create) {
  UINT32 i;

  for (i = 0; i < WIN32_GUI_MAX_PROCS; i++) {
    if (g_gui[i].used && g_gui[i].pid == pid) {
      return &g_gui[i];
    }
  }
  if (!create) {
    return NULL;
  }
  for (i = 0; i < WIN32_GUI_MAX_PROCS; i++) {
    if (!g_gui[i].used) {
      memset(&g_gui[i], 0, sizeof(g_gui[i]));
      g_gui[i].used = 1u;
      g_gui[i].pid = pid;
      g_gui[i].text_rgb = 0x00000000u;
      /* A fresh DC on Windows starts with a black pen, a white brush and
       * transparent text background; the layer matches that so a program
       * that never selects an object still draws something sensible. */
      g_gui[i].bk_mode = 1u;
      g_gui[i].bk_ref = 0x00FFFFFFu;
      g_gui[i].pen_rgb = 0x00000000u;
      g_gui[i].pen_width = 1u;
      g_gui[i].brush_rgb = 0x00FFFFFFu;
      g_gui[i].text_align = 0u; /* TA_LEFT | TA_TOP */
      g_gui[i].next_timer_id = 1u;
      return &g_gui[i];
    }
  }
  return NULL;
}

static win32_wnd_t *gui_window(win32_gui_t *gu, UINT32 hwnd) {
  UINT32 i;

  if (gu == NULL) {
    return NULL;
  }
  for (i = 0; i < WIN32_GUI_MAX_WINDOWS; i++) {
    if (gu->wnd[i].used && gu->wnd[i].hwnd == hwnd) {
      return &gu->wnd[i];
    }
  }
  return NULL;
}

static void gui_push(win32_gui_t *gu, UINT32 hwnd, UINT32 msg, UINT64 wp,
                     UINT64 lp) {
  win32_msg_t *m;

  if (gu == NULL || gu->qn >= WIN32_GUI_MSGQ) {
    return; /* a program that never pumps loses messages, as on Windows */
  }
  m = &gu->q[(gu->qh + gu->qn) % WIN32_GUI_MSGQ];
  memset(m, 0, sizeof(*m));
  m->hwnd = hwnd;
  m->message = msg;
  m->wparam = wp;
  m->lparam = lp;
  m->time = (UINT32)(sched_ticks() * 10u);
  gu->qn++;
}

/* Map a window id from an event payload onto our HWND encoding, ignoring
 * events for windows this process did not open. */
static UINT32 gui_hwnd_for_win(win32_gui_t *gu, UINT32 win) {
  UINT32 i;

  for (i = 0; i < WIN32_GUI_MAX_WINDOWS; i++) {
    if (gu->wnd[i].used && gu->wnd[i].win == win) {
      return gu->wnd[i].hwnd;
    }
  }
  return 0;
}

/* The WM hands over ND_KEY_* for keys that are not text and a Unicode
 * codepoint for those that are (see nd_input.h). A Windows program wants a
 * virtual-key code in WM_KEYDOWN and the character in WM_CHAR, so this maps
 * the first onto VK_* and passes the second through unchanged. */
static UINT32 vk_for_special(UINT32 nd_key) {
  switch (nd_key) {
  case ND_KEY_ESC:    return 0x1Bu; /* VK_ESCAPE */
  case ND_KEY_UP:     return 0x26u; /* VK_UP */
  case ND_KEY_DOWN:   return 0x28u; /* VK_DOWN */
  case ND_KEY_LEFT:   return 0x25u; /* VK_LEFT */
  case ND_KEY_RIGHT:  return 0x27u; /* VK_RIGHT */
  case ND_KEY_DELETE: return 0x2Eu; /* VK_DELETE */
  case ND_KEY_HOME:   return 0x24u; /* VK_HOME */
  case ND_KEY_END:    return 0x23u; /* VK_END */
  case ND_KEY_TAB:    return 0x09u; /* VK_TAB */
  case ND_KEY_ENTER:  return 0x0Du; /* VK_RETURN */
  case ND_KEY_BACK:   return 0x08u; /* VK_BACK */
  case ND_KEY_F1:     return 0x70u; /* VK_F1 */
  case ND_KEY_F2:     return 0x71u; /* VK_F2 */
  case ND_KEY_F3:     return 0x72u; /* VK_F3 */
  case ND_KEY_F4:     return 0x73u; /* VK_F4 */
  case ND_KEY_F5:     return 0x74u; /* VK_F5 */
  case ND_KEY_F6:     return 0x75u; /* VK_F6 */
  case ND_KEY_F7:     return 0x76u; /* VK_F7 */
  case ND_KEY_F8:     return 0x77u; /* VK_F8 */
  case ND_KEY_F9:     return 0x78u; /* VK_F9 */
  case ND_KEY_F10:    return 0x79u; /* VK_F10 */
  case ND_KEY_F11:    return 0x7Au; /* VK_F11 */
  case ND_KEY_F12:    return 0x7Bu; /* VK_F12 */
  case ND_KEY_PGUP:   return 0x21u; /* VK_PRIOR */
  case ND_KEY_PGDN:   return 0x22u; /* VK_NEXT */
  default:            return 0u;
  }
}

/* A text key's virtual code. Letters answer as their uppercase ASCII, which
 * is the VK a Windows program compares against; everything else keeps its
 * codepoint, which is right for digits, space and punctuation. */
static UINT32 vk_for_char(UINT32 cp) {
  if (cp >= 'a' && cp <= 'z') {
    return cp - 0x20u;
  }
  return cp;
}

/* InvalidateRect sets a flag instead of queueing a message: Windows coalesces
 * repeated invalidations into one WM_PAINT at the next pump, and a program
 * that invalidates on every keystroke would otherwise fill its own queue. */
static void gui_flush_dirty(win32_gui_t *gu) {
  UINT32 i;

  for (i = 0; i < WIN32_GUI_MAX_WINDOWS; i++) {
    if (gu->wnd[i].used && gu->wnd[i].dirty) {
      gu->wnd[i].dirty = 0u;
      gui_push(gu, gu->wnd[i].hwnd, WM_PAINT, 0, 0);
    }
  }
}

/* Drain the owner's inbox and translate WM events into WM_* messages. */
static win32_child_t *gui_child(win32_gui_t *gu, UINT32 hwnd);
static win32_child_t *gui_child_new(win32_gui_t *gu, UINT32 parent,
                                    UINT8 kind, INT32 x, INT32 y, INT32 w,
                                    INT32 h);
static win32_child_t *gui_child_hit(win32_gui_t *gu, UINT32 parent, INT32 x,
                                    INT32 y);
static INT32 measure_text(const char *s, UINT32 len, INT32 extra);
/* A message box has no class and no procedure: its events are handled by the
 * layer, so the translator needs these before the drawing helpers exist. */
static void msgbox_paint(task_t *t, win32_gui_t *gu, win32_wnd_t *w);
static int  msgbox_event(task_t *t, win32_gui_t *gu, UINT32 hwnd,
                         const ipc_msg_t *m);
static int  gui_menu_click(task_t *t, win32_gui_t *gu, win32_wnd_t *w, INT32 x,
                           INT32 y, int down);
static win32_child_t *gui_focus_cycle(win32_gui_t *gu, UINT32 parent,
                                      UINT32 cur, INT32 dir);
static int  gui_ctx_click(win32_gui_t *gu, win32_wnd_t *w, INT32 x, INT32 y,
                          int down);
/* Translate one delivered message into a queued WM_* message. */
static void gui_translate(task_t *t, win32_gui_t *gu, const ipc_msg_t *msg) {
  ipc_msg_t m = *msg;
  UINT32    hwnd;
  UINT32    win;

  (void)t;
  if (m.hdr.type == NWM_RSP_OK || m.hdr.type == NWM_RSP_ERR) {
    return; /* a reply to a request we did not send through IPC */
  }
  win = 0;
  if (m.hdr.len >= 4u) {
    memcpy(&win, m.payload, 4);
  }
  hwnd = gui_hwnd_for_win(gu, win);
  if (hwnd == 0u) {
    /* A key that names a window this process does not own is the one
     * diagnostic worth printing: it separates "the WM routed the key here
     * and the layer dropped it" from "the WM routed it somewhere else". */
    if (m.hdr.type == NWM_EV_KEY) {
      kputs("[WIN32] key for an unknown window ");
      kputs_hex(win);
      kputs("\n");
    } else if (m.hdr.type == NWM_EV_MOUSE) {
      kputs("[WIN32] mouse for an unknown window ");
      kputs_hex(win);
      kputs("\n");
    }
    return;
  }
  /* The message box is the layer's own window, so it takes its events here:
   * a click on one of its buttons settles the result and there is no
   * procedure to call. */
  if (m.hdr.type == NWM_EV_MOUSE) {
    nwm_ev_mouse_t mm;

    if (m.hdr.len >= sizeof(mm)) {
      memcpy(&mm, m.payload, sizeof(mm));
      kputs("[WIN32] mouse win=");
      kputs_hex(win);
      kputs(" hwnd=");
      kputs_hex(hwnd);
      kputs(" type=");
      kputs_hex(mm.type);
      kputs(" at ");
      kputs_hex((UINT64)(UINT32)mm.x);
      kputs(",");
      kputs_hex((UINT64)(UINT32)mm.y);
      kputs("\n");
    }
  }
  if (gu->msgbox_hwnd != 0u && hwnd == gu->msgbox_hwnd) {
    (void)msgbox_event(t, gu, hwnd, &m);
    return;
  }
  switch (m.hdr.type) {
  case NWM_EV_CLOSE:
    /* The WM has already taken the window down: the close button is the
     * compositor's, not the client's. Hand the program WM_CLOSE so it can
     * react, then a WM_DESTROY, then end the loop - the same sequence a
     * Windows program sees when the user clicks its X. */
    gui_push(gu, hwnd, WM_CLOSE, 0, 0);
    gui_push(gu, hwnd, WM_DESTROY, 0, 0);
    gu->quit_pending = 1u;
    {
      win32_wnd_t *w = gui_window(gu, hwnd);

      if (w != NULL) {
        memset(w, 0, sizeof(*w)); /* the window no longer exists */
      }
    }
    break;
  case NWM_EV_KEY: {
    nwm_ev_key_t k;

    if (m.hdr.len >= sizeof(k)) {
      memcpy(&k, m.payload, sizeof(k));
      /* Key arrival is rare enough to log unconditionally: it is the only
       * way to tell "the WM routed the key elsewhere" apart from "the
       * program ignored it". */
      kputs("[WIN32] key event reached the layer\n");
      /* An edit control with the caret eats the text before the parent's
       * procedure sees it. Windows sends the key to the control and lets it
       * post its own WM_CHAR; this layer keeps one procedure per window, so
       * the buffer is edited here and the key messages still go to the
       * parent, which is where a program's accelerator handling lives. */
      {
        win32_child_t *ec = gui_child(gu, gu->focus_child);

        if (ec != NULL && ec->kind == WIN32_CHILD_EDIT && ec->parent == hwnd) {
          UINT32 n = 0;
          UINT8  handled = 1u;

          while (n + 1u < WIN32_CHILD_TEXT_MAX && ec->text[n] != '\0') {
            n++;
          }
          /* Keep the insertion point inside the string at all times: the
           * buffer can be replaced under it by SetWindowTextA. */
          if (ec->ins > n) {
            ec->ins = n;
          }
          if (k.key == ND_KEY_LEFT) {
            if (ec->ins > 0u) {
              ec->ins--;
            }
          } else if (k.key == ND_KEY_RIGHT) {
            if (ec->ins < n) {
              ec->ins++;
            }
          } else if (k.key == ND_KEY_HOME) {
            ec->ins = 0u;
          } else if (k.key == ND_KEY_END) {
            ec->ins = n;
          } else if (k.key == ND_KEY_DELETE) {
            if (ec->ins < n) {
              UINT32 j;

              for (j = ec->ins; j + 1u < WIN32_CHILD_TEXT_MAX; j++) {
                ec->text[j] = ec->text[j + 1u];
                if (ec->text[j] == '\0') {
                  break;
                }
              }
            }
          } else if (k.key == 8u || k.key == 0x7Fu || k.key == ND_KEY_BACK) {
            if (ec->ins > 0u) {
              UINT32 j;

              for (j = ec->ins - 1u; j + 1u < WIN32_CHILD_TEXT_MAX; j++) {
                ec->text[j] = ec->text[j + 1u];
                if (ec->text[j] == '\0') {
                  break;
                }
              }
              ec->ins--;
            }
          } else if (k.key >= 0x20u && k.key < 0x7Fu &&
                     n + 1u < WIN32_CHILD_TEXT_MAX) {
            UINT32 j;

            /* Insert at the caret, not at the end: the caret moved with the
             * arrow keys above and typing has to land where it points. */
            for (j = n; j > ec->ins; j--) {
              ec->text[j] = ec->text[j - 1u];
            }
            ec->text[ec->ins] = (char)k.key;
            ec->text[n + 1u] = '\0';
            ec->ins++;
          } else if (k.key == ND_KEY_TAB) {
            handled = 0u; /* focus moves outside this control */
          } else {
            handled = 0u;
          }
          {
            win32_wnd_t *pw = gui_window(gu, hwnd);

            if (pw != NULL) {
              pw->dirty = 1u;
            }
          }
          if (handled != 0u) {
            break; /* the control swallowed the key; the parent's proc does not see it */
          }
        }
      }
      /* Tab moves focus to the next control the way Windows does it: the
       * key is not text, the parent never sees it as a character, and Shift
       * walks the tab order backwards. */
      if (k.key == ND_KEY_TAB) {
        win32_child_t *old = gui_child(gu, gu->focus_child);
        win32_child_t *nw = gui_focus_cycle(gu, hwnd, gu->focus_child,
                                            (k.mods & ND_MOD_SHIFT) ? -1 : 1);

        if (nw != NULL) {
          UINT32 l = 0u;

          if (old != NULL && old != nw) {
            old->caret = 0u;
          }
          gu->focus_child = nw->hwnd;
          if (nw->kind == WIN32_CHILD_EDIT) {
            nw->caret = 1u;
            while (l + 1u < WIN32_CHILD_TEXT_MAX && nw->text[l] != '\0') {
              l++;
            }
            nw->ins = l;
          }
          {
            win32_wnd_t *pw = gui_window(gu, hwnd);

            if (pw != NULL) {
              pw->dirty = 1u;
            }
          }
        }
        break;
      }
      if (k.key >= ND_KEY_BASE) {
        UINT32 vk = vk_for_special(k.key - ND_KEY_BASE);

        if (vk != 0u) {
          gui_push(gu, hwnd, WM_KEYDOWN, vk, 0);
          /* The input source reports presses only, so the release is
           * synthesised right after the press. A program that watches
           * WM_KEYUP for a hotkey therefore sees a complete pair, one
           * message later than a real keyboard would give it. */
          gui_push(gu, hwnd, WM_KEYUP, vk, 0);
        }
      } else {
        UINT32 vk = vk_for_char(k.key);

        gui_push(gu, hwnd, WM_KEYDOWN, vk, 0);
        /* Queued here rather than by TranslateMessage: the layer has the
         * character already, and a program that pumps without calling
         * TranslateMessage would otherwise never see it. */
        gui_push(gu, hwnd, WM_CHAR, k.key, 0);
        gui_push(gu, hwnd, WM_KEYUP, vk, 0);
      }
    }
    break;
  }
  case NWM_EV_FOCUS: {
    /* The WM moved the keyboard somewhere - either because a program asked
     * with SetFocus, or because the user clicked. Keep the layer's idea of
     * focus in step and hand the program the pair of messages Windows would
     * send, so a program that draws a caret reacts to a click as well. */
    UINT32 old = gu->focus_hwnd;

    if (old != 0u && old != hwnd) {
      gui_push(gu, old, WM_KILLFOCUS, hwnd, 0);
    }
    gu->focus_hwnd = hwnd;
    if (old != hwnd) {
      gui_push(gu, hwnd, WM_SETFOCUS, old, 0);
    }
    break;
  }
  case NWM_EV_RESIZE: {
    nwm_ev_resize_t r;

    if (m.hdr.len >= sizeof(r)) {
      win32_wnd_t *w = gui_window(gu, hwnd);

      memcpy(&r, m.payload, sizeof(r));
      if (w != NULL && r.w > 0 && r.h > 0) {
        w->w = r.w;
        w->h = r.h;
      }
      gui_push(gu, hwnd, WM_SIZE, 0,
               (UINT64)(UINT32)r.w | ((UINT64)(UINT32)r.h << 16));
      /* A resized client has to repaint, and this compositor does not ask
       * on its own yet. */
      gui_push(gu, hwnd, WM_PAINT, 0, 0);
    }
    break;
  }
  case NWM_EV_MOUSE: {
    nwm_ev_mouse_t mm;

    if (m.hdr.len >= sizeof(mm)) {
      UINT32         msg = WM_MOUSEMOVE;
      UINT64         lp;
      win32_child_t *hit;

      memcpy(&mm, m.payload, sizeof(mm));
      if (mm.type == ND_EV_MOUSE_DOWN) {
        msg = WM_LBUTTONDOWN;
      } else if (mm.type == ND_EV_MOUSE_UP) {
        msg = WM_LBUTTONUP;
      }
      lp = (UINT64)(UINT32)mm.x | ((UINT64)(UINT32)mm.y << 16);
      if ((mm.button & 2u) != 0u) {
        win32_wnd_t *mw = gui_window(gu, hwnd);

        if (mw != NULL && mw->ctx_open &&
            gui_ctx_click(gu, mw, mm.x, mm.y,
                          mm.type == ND_EV_MOUSE_DOWN)) {
          break;
        }
        msg = (mm.type == ND_EV_MOUSE_DOWN) ? WM_RBUTTONDOWN
                                            : WM_RBUTTONUP;
        gui_push(gu, hwnd, msg, 0, lp);
        if (mm.type == ND_EV_MOUSE_UP) {
          gui_push(gu, hwnd, WM_CONTEXTMENU, (UINT64)hwnd, lp);
        }
        break;
      }
      /* The menu strip and its popup belong to the layer: a click there is
       * consumed here and either opens a menu or turns into WM_COMMAND, and
       * the program never sees the raw mouse message. */
      {
        win32_wnd_t *mw = gui_window(gu, hwnd);

        if (mw != NULL && mw->menu != 0u &&
            gui_menu_click(t, gu, mw, mm.x, mm.y,
                           (mm.type == ND_EV_MOUSE_DOWN) ? 1 : 0)) {
          break;
        }
      }
      /* Controls take the click the way Windows gives it to them: a press
       * inside a button puts it in and marks the parent dirty, a release
       * inside the same button takes it out and posts WM_COMMAND, and an
       * edit keeps the caret once it has been clicked. */
      hit = gui_child_hit(gu, hwnd, mm.x, mm.y);
      if (msg == WM_LBUTTONDOWN) {
        if (hit != NULL && hit->kind == WIN32_CHILD_BUTTON) {
          hit->pressed = 1u;
        }
        if (hit != NULL && hit->kind == WIN32_CHILD_EDIT) {
          UINT32 n = 0u;
          UINT32 i = 0u;
          INT32  rel;

          if (gu->focus_child != hit->hwnd) {
            win32_child_t *old = gui_child(gu, gu->focus_child);

            if (old != NULL) {
              old->caret = 0u;
            }
          }
          gu->focus_child = hit->hwnd;
          hit->caret = 1u;
          /* Put the insertion point where the pointer landed: walk the
           * prefix widths until the click x falls inside the next glyph. */
          while (n + 1u < WIN32_CHILD_TEXT_MAX && hit->text[n] != '\0') {
            n++;
          }
          rel = mm.x - (hit->x + 5);
          hit->ins = n;
          for (i = 0u; i <= n; i++) {
            if (measure_text(hit->text, i, 0) > rel) {
              hit->ins = i;
              break;
            }
          }
        } else if (hit == NULL && gu->focus_child != 0u) {
          win32_child_t *old = gui_child(gu, gu->focus_child);

          if (old != NULL) {
            old->caret = 0u;
          }
          gu->focus_child = 0u;
        }
      } else if (msg == WM_LBUTTONUP) {
        UINT32 i;

        for (i = 0; i < WIN32_GUI_MAX_CHILDREN; i++) {
          win32_child_t *c = &gu->kid[i];

          if (!c->used || !c->pressed) {
            continue;
          }
          c->pressed = 0u;
          if (c == hit) {
            /* wParam carries the notification the way Windows packs it:
             * control id in the high word, BN_CLICKED in the low one. */
            UINT64 wp = (UINT64)(((c->hwnd & 0xFFu) + 1u) << 16);

            gui_push(gu, hwnd, WM_COMMAND, wp, (UINT64)c->hwnd);
          }
        }
      }
      {
        win32_wnd_t *pw = gui_window(gu, hwnd);

        if (pw != NULL) {
          pw->dirty = 1u; /* pressed state or caret moved */
        }
      }
      gui_push(gu, hwnd, msg, 0, lp);
    }
    break;
  }
  default:
    break;
  }
}

/* Drain the owner's inbox. */
static void gui_pump(task_t *t, win32_gui_t *gu) {
  ipc_msg_t m;

  /* ipc_try_recv answers the payload length, not zero: a real event carries
   * 24..96 bytes, so testing for == 0 drained nothing at all and every
   * compositor event - a click, a key - sat in the inbox forever while the
   * pump kept saying there was nothing to do. Anything but IPC_EAGAIN (or
   * a bad port) means a message was taken off the queue. */
  while (ipc_try_recv(t->pid, &m) >= 0) {
    /* Anything that is not a reply is an event from the compositor, and
     * events are rare enough that naming each one in the log is the
     * cheapest way to see where a route drops a message. */
    if (m.hdr.type != NWM_RSP_OK && m.hdr.type != NWM_RSP_ERR) {
      kputs("[WIN32] ipc event type=");
      kputs_hex(m.hdr.type);
      kputs(" len=");
      kputs_hex(m.hdr.len);
      kputs("\n");
    }
    gui_translate(t, gu, &m);
  }
}

/* Map the dispatch stub's page and leave the procedure table zeroed. The
 * page is user-executable and not user-writable: the table is filled in by
 * the kernel through user_copy, so a program cannot point it at arbitrary
 * code after the fact. */
static int gui_stub_map(task_t *t, win32_gui_t *gu) {
  void  *page;
  UINT32 i;

  if (gu->stub_ready) {
    return 0;
  }
  page = pmm_alloc_page();
  if (page == NULL) {
    return -1;
  }
  memset(page, 0, 4096);
  memcpy(page, g_dispatch_stub, sizeof(g_dispatch_stub));
  /* The stub page also carries the dispatch table, and the kernel fills
   * that table through user_copy(), whose access check demands write
   * permission. Without VM_PROT_WRITE the table write failed and every
   * DispatchMessageA returned zero - the window existed but never painted. */
  if (vm_user_map(&t->space, WIN32_GUI_STUB_VA, (UINT64)(UINTN)page,
                  VM_PROT_USER | VM_PROT_EXEC | VM_PROT_WRITE) != 0) {
    pmm_free_page(page);
    return -1;
  }
  for (i = 0; i < WIN32_GUI_SLOTS; i++) {
    UINT64 zero = 0;

    (void)user_copy(t->cr3, WIN32_GUI_TABLE_VA + (UINT64)i * 8u, &zero, 8u, 1);
  }
  gu->stub_ready = 1u;
  return 0;
}

static void gui_set_wndproc(task_t *t, UINT32 hwnd, UINT64 proc) {
  UINT64 slot = WIN32_GUI_TABLE_VA +
                (UINT64)(hwnd & (WIN32_GUI_SLOTS - 1u)) * 8u;
  int    rc = user_copy(t->cr3, slot, &proc, 8u, 1);

  (void)rc;
}

static void api_register_class(trap_frame_t *f) {
  task_t       *t = sched_current();
  win32_gui_t  *gu;
  win32_class_t *c = NULL;
  UINT8         wc[80];
  char          name[32];
  UINT64        proc = 0;
  UINT64        name_va = 0;
  UINT32        bg = 0;
  UINT32        i;

  if (t == NULL || f->rdi == 0u ||
      user_copy(t->cr3, f->rdi, wc, sizeof(wc), 0) != 0) {
    f->rax = 0u;
    return;
  }
  gu = gui_state(t->pid, 1);
  if (gu == NULL) {
    f->rax = 0u;
    return;
  }
  /* WNDCLASSEXA for x64: cbSize 0, style 4, lpfnWndProc 8,
   * cbClsExtra 0x10, cbWndExtra 0x14, hInstance 0x18, hIcon 0x20,
   * hCursor 0x28, hbrBackground 0x30, lpszMenuName 0x38,
   * lpszClassName 0x40, hIconSm 0x48. */
  memcpy(&proc, wc + 0x08, 8);
  memcpy(&bg, wc + 0x30, 4);
  memcpy(&name_va, wc + 0x40, 8);
  if (proc == 0u || read_user_str(t->cr3, name_va, name, sizeof(name)) != 0) {
    t->win32_last_error = WIN32_ERROR_INVALID_PARAM;
    f->rax = 0u;
    return;
  }
  for (i = 0; i < WIN32_GUI_MAX_CLASSES; i++) {
    if (gu->cls[i].used && text_equal(gu->cls[i].name, name)) {
      c = &gu->cls[i];
      break;
    }
  }
  if (c == NULL) {
    for (i = 0; i < WIN32_GUI_MAX_CLASSES; i++) {
      if (!gu->cls[i].used) {
        c = &gu->cls[i];
        break;
      }
    }
  }
  if (c == NULL) {
    t->win32_last_error = WIN32_ERROR_INVALID_PARAM;
    f->rax = 0u;
    return;
  }
  memset(c, 0, sizeof(*c));
  c->used = 1u;
  copy_text(c->name, sizeof(c->name), name);
  c->wndproc = proc;
  c->bg = brush_rgb(bg);
  gu->nclass++;
  /* An ATOM is a nonzero small integer; the class name is the lookup key. */
  f->rax = 0xC000u + (UINT64)i;
}

static void api_create_window(trap_frame_t *f) {
  task_t       *t = sched_current();
  win32_gui_t  *gu;
  win32_class_t *c = NULL;
  char          cls[32];
  char          title[NWM_TITLE_MAX];
  UINT64        x = 0, y = 0, w = 0, h = 0;
  UINT32        win = 0;
  UINT32        hwnd;
  INT32         cw = 0, ch = 0;
  UINT32        i;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  gu = gui_state(t->pid, 1);
  if (gu == NULL || gui_stub_map(t, gu) != 0) {
    t->win32_last_error = WIN32_ERROR_INVALID_PARAM;
    f->rax = 0u;
    return;
  }
  if (read_user_str(t->cr3, f->rdx, cls, sizeof(cls)) != 0) {
    t->win32_last_error = WIN32_ERROR_INVALID_PARAM;
    f->rax = 0u;
    return;
  }
  (void)read_user_str(t->cr3, f->r8, title, sizeof(title));
  /* x, y, nWidth, nHeight are arguments 5..8 on the stack. */
  if (stack_arg(f, t, 5u, &x) != 0 || stack_arg(f, t, 6u, &y) != 0 ||
      stack_arg(f, t, 7u, &w) != 0 || stack_arg(f, t, 8u, &h) != 0) {
    t->win32_last_error = WIN32_ERROR_INVALID_PARAM;
    f->rax = 0u;
    return;
  }
  /* CreateWindowExA with a system class name makes a control, not a
   * compositor window. STATIC, BUTTON and EDIT are the three every dialog
   * is built out of, and the layer draws them into the parent's frame. */
  {
    UINT8  kind = 0;
    UINT64 parent = 0;

    if (ci_equal(cls, "STATIC")) {
      kind = WIN32_CHILD_STATIC;
    } else if (ci_equal(cls, "BUTTON")) {
      kind = WIN32_CHILD_BUTTON;
    } else if (ci_equal(cls, "EDIT")) {
      kind = WIN32_CHILD_EDIT;
    }
    if (kind != 0u) {
      char           ctext[WIN32_CHILD_TEXT_MAX];
      win32_child_t *k;
      win32_wnd_t   *pw;

      if (stack_arg(f, t, 9u, &parent) != 0 || parent == 0u ||
          gui_window(gu, (UINT32)parent) == NULL) {
        t->win32_last_error = WIN32_ERROR_INVALID_PARAM;
        f->rax = 0u;
        return;
      }
      k = gui_child_new(gu, (UINT32)parent, kind, (INT32)x, (INT32)y,
                        (INT32)w, (INT32)h);
      if (k == NULL) {
        t->win32_last_error = 0x00000417u; /* ERROR_TOO_MANY_CONTROLS */
        f->rax = 0u;
        return;
      }
      memset(ctext, 0, sizeof(ctext));
      (void)read_user_str(t->cr3, f->r8, ctext, sizeof(ctext));
      copy_text(k->text, sizeof(k->text), ctext);
      pw = gui_window(gu, (UINT32)parent);
      if (pw != NULL) {
        pw->dirty = 1u; /* the control has to appear */
      }
      f->rax = (UINT64)k->hwnd;
      return;
    }
  }

  for (i = 0; i < WIN32_GUI_MAX_CLASSES; i++) {
    if (gu->cls[i].used && text_equal(gu->cls[i].name, cls)) {
      c = &gu->cls[i];
      break;
    }
  }
  if (c == NULL) {
    t->win32_last_error = 1410u; /* ERROR_CLASS_NOT_FOUND */
    f->rax = 0u;
    return;
  }
  if (nwm_owner_create(t->pid, title, (INT32)x, (INT32)y, (INT32)w,
                       (INT32)h, &win) != NWM_OK) {
    t->win32_last_error = WIN32_ERROR_INVALID_PARAM;
    f->rax = 0u;
    return;
  }
  (void)nwm_owner_client(win, &cw, &ch);
  /* The WM may clamp the request to keep the window on screen, so the
   * origin a program converts coordinates with is the placed one. */
  {
    INT32 rx = (INT32)x;
    INT32 ry = (INT32)y;
    INT32 rw = 0;
    INT32 rh = 0;

    (void)nwm_owner_rect(win, &rx, &ry, &rw, &rh);
    x = (UINT64)(UINT32)rx;
    y = (UINT64)(UINT32)ry;
  }
  hwnd = WIN32_HWND_BASE | win;
  kputs("[WIN32] window hwnd=");
  kputs_hex(hwnd);
  kputs(" win=");
  kputs_hex(win);
  kputs(" pid=");
  kputs_hex(t->pid);
  kputs("\n");
  /* One window per slot, and the slot is the window id: the stub indexes
   * the table by that low nibble, so two windows must not share one. */
  for (i = 0; i < WIN32_GUI_MAX_WINDOWS; i++) {
    win32_wnd_t *me;

    if (gu->wnd[i].used) {
      continue;
    }
    me = &gu->wnd[i];
    memset(me, 0, sizeof(*me));
    me->used = 1u;
    me->hwnd = hwnd;
    me->win = win;
    me->w = cw > 0 ? cw : (INT32)w;
    me->h = ch > 0 ? ch : (INT32)h;
    me->x = (INT32)x;
    me->y = (INT32)y;
    me->bg = c->bg;
    copy_text(me->cls, sizeof(me->cls), c->name);
    break;
  }
  gui_set_wndproc(t, hwnd, c->wndproc);
  /* The order a Windows program sees: WM_CREATE first, then a paint. */
  gui_push(gu, hwnd, WM_CREATE, 0, 0);
  gui_push(gu, hwnd, WM_PAINT, 0, 0);
  f->rax = hwnd;
}

static void api_destroy_window(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);

  if (w != NULL) {
    UINT32 i;

    (void)nwm_owner_destroy(t->pid, w->win);
    gui_set_wndproc(t, w->hwnd, 0u);
    /* Controls live in the window, so they go with it. */
    for (i = 0; i < WIN32_GUI_MAX_CHILDREN; i++) {
      if (gu->kid[i].used && gu->kid[i].parent == w->hwnd) {
        if (gu->focus_child == gu->kid[i].hwnd) {
          gu->focus_child = 0u;
        }
        memset(&gu->kid[i], 0, sizeof(gu->kid[i]));
      }
    }
    memset(w, 0, sizeof(*w));
    f->rax = 1u;
    return;
  }
  f->rax = 0u; /* not ours: the Windows answer is FALSE */
}

static void api_show_window(trap_frame_t *f) {
  /* The window is visible from the moment the WM create request is
   * accepted - there is no separate mapping step in this compositor - so
   * ShowWindow only has to say so. */
  f->rax = 1u;
}

/* Turn the tick counter into WM_TIMER. Called before the queue is inspected,
 * so a program that sits in GetMessage still gets its timer: Windows posts
 * WM_TIMER from the input queue the same way. Periods are floored at 10 ms,
 * which is this kernel's tick. */
static void gui_timers(win32_gui_t *gu) {
  UINT32 i;
  UINT64 now = (UINT64)sched_ticks() * 10u;

  for (i = 0; i < WIN32_GUI_TIMERS; i++) {
    if (gu->tmr_used[i] == 0u) {
      continue;
    }
    if ((INT64)(now - gu->tmr_next[i]) < 0) {
      continue;
    }
    if (gu->qn >= WIN32_GUI_MSGQ) {
      /* Windows also coalesces: a full queue means the timer is late rather
       * than lost, and the next pump posts the one message that matters. */
      gu->tmr_next[i] = now + gu->tmr_period[i];
      continue;
    }
    gui_push(gu, gu->tmr_hwnd[i], WM_TIMER, gu->tmr_id[i], 0);
    gu->tmr_next[i] = now + gu->tmr_period[i];
  }
}

static int gui_pull(trap_frame_t *f, task_t *t, win32_gui_t *gu, int wait) {
  /* GetMessageA(HWND, LPMSG, UINT min, UINT max) - the Windows order: the
   * window goes in RCX and the MSG destination in RDX. */
  UINT32 min_msg = (UINT32)f->r8;
  UINT32 max_msg = (UINT32)f->r9;
  UINT32 only_hwnd = (UINT32)f->rdi;

  for (;;) {
    win32_msg_t m;
    UINT64      lp;

    gui_pump(t, gu);
    gui_timers(gu);
    if (gu->qn == 0u) {
      gui_flush_dirty(gu);
    }
    if (gu->qn == 0u) {
      if (gu->quit_pending) {
        /* GetMessage answers WM_QUIT rather than leaving the MSG untouched:
         * a loop that inspects msg.message instead of the return value then
         * still sees the end of the loop, and wParam carries the exit code
         * PostQuitMessage was given. */
        win32_msg_t quit;
        memset(&quit, 0, sizeof(quit));
        quit.message = WM_QUIT;
        quit.wparam = (UINT64)gu->quit_code;
        if (f->rdx != 0u &&
            user_copy(t->cr3, f->rdx, &quit, sizeof(quit), 1) != 0) {
          f->rax = 0u;
          return 0;
        }
        f->rax = 0u; /* WM_QUIT: the loop ends */
        return 0;
      }
      if (!wait) {
        f->rax = 0u;
        return 0;
      }
      /* Park on the inbox. A yield loop here does not work: this runs
       * inside the syscall, and yielding without ever leaving the syscall
       * starves the WM task that is supposed to produce the event, which
       * froze the machine the first time this was tried.
       *
       * The wait is bounded on purpose. An event normally wakes this task
       * through its inbox port, but a wake that is missed would leave the
       * window deaf for good - and that is exactly what a mis-routed key
       * looks like from the outside. Parking with a deadline makes a
       * missed wake cost one poll instead of a dead window. */
      {
        ipc_msg_t in;
        int       rc = ipc_try_recv(t->pid, &in);

        /* Same trap as gui_pump: the successful return is the payload
         * length, so >= 0 is "message taken", not 0. */
        if (rc >= 0) {
          gui_translate(t, gu, &in); /* take the message, do not discard */
          continue;
        }
        if (rc == IPC_EAGAIN) {
          sched_park(t->pid, WIN32_MSG_POLL_TICKS);
          /* Replay the syscall after the park: api_get_message rewinds the
           * instruction pointer and puts SYS_WIN32 back in RAX. */
          return -1;
        }
        f->rax = 0u;
        return 0;
      }
    }
    m = gu->q[gu->qh];
    gu->qh = (gu->qh + 1u) % WIN32_GUI_MSGQ;
    gu->qn--;
    if (only_hwnd != 0u && m.hwnd != (UINT64)only_hwnd) {
      continue; /* GetMessage(hwnd, ...) filters to that window */
    }
    if (min_msg != 0u || max_msg != 0u) {
      UINT32 lo = min_msg != 0u ? min_msg : 0u;
      UINT32 hi = max_msg != 0u ? max_msg : 0xFFFFu;

      if (m.message < lo || m.message > hi) {
        continue;
      }
    }
    if (f->rdx == 0u || user_copy(t->cr3, f->rdx, &m, sizeof(m), 1) != 0) {
      f->rax = 0u;
      return 0;
    }
    lp = 0;
    (void)lp;
    f->rax = 1u;
    return 1;
  }
}

static void api_get_message(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 1) : NULL;
  int          rc;

  if (gu == NULL) {
    f->rax = 0u;
    return;
  }
  rc = gui_pull(f, t, gu, 1);
  if (rc > 0) {

  }
  if (rc < 0) {
    /* The task is parked. Rewind to the `syscall` instruction and put the
     * call number back in RAX, so that when the message lands the same
     * syscall runs again and finds it in the queue - the same replay the
     * blocking ipc_recv syscall uses. */
    f->rax = (UINT64)SYS_WIN32;
    f->rip -= WIN32_SYSCALL_LEN;
  }
}

static void api_peek_message(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 1) : NULL;

  if (gu == NULL) {
    f->rax = 0u;
    return;
  }
  f->rax = (UINT64)gui_pull(f, t, gu, 0);
}

static void api_translate_message(trap_frame_t *f) {
  /* WM_CHAR is queued by gui_translate, not here: the layer already has the
   * character when the key arrives and does not need to remember a pending
   * WM_KEYDOWN. TranslateMessage therefore has nothing left to do, but it
   * exists so a program that calls it - every real one does - keeps working. */
  f->rax = 1u;
}

static void api_def_window_proc(trap_frame_t *f) {
  /* Reached only when DispatchMessageA arrives as a syscall instead of
   * through the user-space stub, which is the diagnostic that the stub
   * never ran. */

  f->rax = 0u;
}

static void api_get_client_rect(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);
  INT32        r[4];

  if (w == NULL || f->rdx == 0u) {
    f->rax = 0u;
    return;
  }
  r[0] = 0;
  r[1] = 0;
  r[2] = w->w;
  r[3] = w->h;
  (void)user_copy(t->cr3, f->rdx, r, sizeof(r), 1);
  f->rax = 1u;
}

/* Begin a frame: the display list is emptied, and every FillRect/TextOut
 * until the matching release fills it. End commits the list and the WM
 * repaints the client area from it in one go. */
static void api_begin_frame(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);

  if (w == NULL) {
    f->rax = 0u;
    return;
  }
  (void)nwm_owner_clear(t->pid, w->win);
  w->painting = 1u;
  gu->paint_hwnd = w->hwnd;
  gu->nshape = 0u;
  gu->ntext = 0u;
  kputs("[WIN32] paint: begin hwnd=");
  kputs_hex(w->hwnd);
  kputs("\n");
  f->rax = (UINT64)w->hwnd; /* the HDC is the window, for this layer */
}

/* ---- child controls: static, button, edit ------------------------------ */

static win32_child_t *gui_child(win32_gui_t *gu, UINT32 hwnd) {
  UINT32 i;

  if (gu == NULL || (hwnd & 0xFF000000u) != WIN32_CHILD_HWND_BASE) {
    return NULL;
  }
  i = hwnd & 0xFFu;
  if (i >= WIN32_GUI_MAX_CHILDREN || !gu->kid[i].used ||
      gu->kid[i].hwnd != hwnd) {
    return NULL;
  }
  return &gu->kid[i];
}

static win32_child_t *gui_child_new(win32_gui_t *gu, UINT32 parent,
                                    UINT8 kind, INT32 x, INT32 y, INT32 w,
                                    INT32 h) {
  UINT32 i;

  for (i = 0; i < WIN32_GUI_MAX_CHILDREN; i++) {
    win32_child_t *c;

    if (gu->kid[i].used) {
      continue;
    }
    c = &gu->kid[i];
    memset(c, 0, sizeof(*c));
    c->used = 1u;
    c->kind = kind;
    c->parent = parent;
    c->hwnd = WIN32_CHILD_HWND_BASE | i;
    c->x = x;
    c->y = y;
    c->w = w;
    c->h = h;
    return c;
  }
  return NULL;
}

/* One control, drawn into the parent's display list. Everything here is a
 * shape or a string, so a control costs the compositor nothing new: the
 * frame a program paints and the widgets on top of it are one list. */
static void gui_child_draw(task_t *t, win32_gui_t *gu, win32_wnd_t *w,
                           win32_child_t *c) {
  UINT32 len = 0;
  INT32  ty;

  while (len < WIN32_CHILD_TEXT_MAX - 1u && c->text[len] != '\0') {
    len++;
  }
  ty = c->y + (c->h - 10) / 2;
  if (ty < c->y) {
    ty = c->y;
  }
  switch (c->kind) {
  case WIN32_CHILD_STATIC:
    if (len > 0u) {
      (void)nwm_owner_text(t->pid, w->win, (INT16)(c->x + 4), (INT16)ty, 1u,
                           c->text, len, 0x202020u);
      gu->ntext++;
    }
    break;
  case WIN32_CHILD_BUTTON: {
    UINT32 bg = c->pressed ? 0xC6C6C6u : 0xE6E6E6u;
    INT32  tw;

    (void)nwm_owner_shape(t->pid, w->win, NWM_OP_ROUND_FILL, (INT16)c->x,
                          (INT16)c->y, (INT16)c->w, (INT16)c->h, bg);
    (void)nwm_owner_shape(t->pid, w->win, NWM_OP_ROUND_FRAME, (INT16)c->x,
                          (INT16)c->y, (INT16)c->w, (INT16)c->h, 0x707070u);
    gu->nshape += 2u;
    if (len > 0u) {
      tw = measure_text(c->text, len, 0);
      (void)nwm_owner_text(t->pid, w->win,
                           (INT16)(c->x + (c->w - tw) / 2), (INT16)ty, 1u,
                           c->text, len, 0x1A1A1Au);
      gu->ntext++;
    }
    break;
  }
  case WIN32_CHILD_EDIT: {
    INT32 tw;

    (void)nwm_owner_shape(t->pid, w->win, NWM_OP_FILL, (INT16)c->x,
                          (INT16)c->y, (INT16)c->w, (INT16)c->h, 0xFFFFFFu);
    (void)nwm_owner_shape(t->pid, w->win, NWM_OP_FRAME, (INT16)c->x,
                          (INT16)c->y, (INT16)c->w, (INT16)c->h, 0x909090u);
    gu->nshape += 2u;
    if (len > 0u) {
      (void)nwm_owner_text(t->pid, w->win, (INT16)(c->x + 5), (INT16)ty, 1u,
                           c->text, len, 0x101010u);
      gu->ntext++;
    }
    if (c->caret) {
      /* The insertion bar sits at the insertion point, not always after the
       * text: arrow keys and clicks move it, and typing inserts there. */
      UINT32 at = c->ins;

      if (at > len) {
        at = len;
      }
      tw = (at > 0u) ? measure_text(c->text, at, 0) : 0;
      (void)nwm_owner_shape(t->pid, w->win, NWM_OP_VLINE,
                            (INT16)(c->x + 5 + tw), (INT16)(c->y + 3), 1,
                            (INT16)(c->h - 6), 0x303030u);
      gu->nshape++;
    }
    break;
  }
  default:
    break;
  }
}

static void gui_children_draw(task_t *t, win32_gui_t *gu, win32_wnd_t *w) {
  UINT32 i;

  for (i = 0; i < WIN32_GUI_MAX_CHILDREN; i++) {
    if (gu->kid[i].used && gu->kid[i].parent == w->hwnd) {
      gui_child_draw(t, gu, w, &gu->kid[i]);
    }
  }
}

/* Tab order: the focusable controls of one window, in creation order, which
 * is the order Windows walks them. `cur` is the control that has focus now
 * (0 when the window itself does), `dir` is +1 forward and -1 backward. */
static win32_child_t *gui_focus_cycle(win32_gui_t *gu, UINT32 parent,
                                      UINT32 cur, INT32 dir) {
  UINT32 slot[WIN32_GUI_MAX_CHILDREN];
  UINT32 n = 0u;
  INT32  cur_idx = -1;
  UINT32 i;
  INT32  pick;

  for (i = 0; i < WIN32_GUI_MAX_CHILDREN; i++) {
    win32_child_t *c = &gu->kid[i];

    if (!c->used || c->parent != parent) {
      continue;
    }
    if (c->kind != WIN32_CHILD_BUTTON && c->kind != WIN32_CHILD_EDIT) {
      continue;
    }
    if (c->hwnd == cur) {
      cur_idx = (INT32)n;
    }
    slot[n++] = i;
  }
  if (n == 0u) {
    return NULL;
  }
  if (cur_idx < 0) {
    pick = (dir > 0) ? 0 : (INT32)n - 1;
  } else {
    pick = (INT32)(((UINT32)(cur_idx + dir) + n) % n);
  }
  return &gu->kid[slot[pick]];
}

/* The control under a client-area point, if any. Later controls win, which
 * matches the paint order: the list draws front to back is not the same
 * thing, so the search runs backwards over creation order. */
static win32_child_t *gui_child_hit(win32_gui_t *gu, UINT32 parent, INT32 x,
                                    INT32 y) {
  UINT32 i = WIN32_GUI_MAX_CHILDREN;

  while (i > 0u) {
    win32_child_t *c;

    i--;
    c = &gu->kid[i];
    if (!c->used || c->parent != parent || c->kind == WIN32_CHILD_STATIC) {
      continue;
    }
    if (x >= c->x && x < c->x + c->w && y >= c->y && y < c->y + c->h) {
      return c;
    }
  }
  return NULL;
}

/* ---- menus ------------------------------------------------------------ */

static UINT32 menu_text_len(const char *s) {
  UINT32 n = 0;

  while (s[n] != '\0' && n < WIN32_MENU_TEXT_MAX) {
    n++;
  }
  return n;
}

static win32_menu_t *win32_menu(win32_gui_t *gu, UINT32 h) {
  UINT32 i;

  if (gu == NULL || (h & 0xFF000000u) != WIN32_MENU_HANDLE_BASE) {
    return NULL;
  }
  i = h & 0xFFu;
  if (i >= WIN32_GUI_MAX_MENUS || !gu->menu[i].used) {
    return NULL;
  }
  return &gu->menu[i];
}

static UINT32 win32_menu_new(win32_gui_t *gu) {
  UINT32 i;

  for (i = 0; i < WIN32_GUI_MAX_MENUS; i++) {
    if (!gu->menu[i].used) {
      memset(&gu->menu[i], 0, sizeof(gu->menu[i]));
      gu->menu[i].used = 1u;
      return WIN32_MENU_HANDLE_BASE | i;
    }
  }
  return 0u;
}

/* Where the n-th bar item starts and how wide it is. The same layout has to
 * serve the drawing and the hit test, so it lives in one place. */
static int gui_menu_bar_slot(win32_menu_t *m, UINT32 idx, INT32 *x, INT32 *w) {
  INT32  px = 8;
  UINT32 i;

  if (m == NULL || idx >= m->n) {
    return 0;
  }
  for (i = 0; i < m->n; i++) {
    INT32 tw = measure_text(m->item[i].text,
                            menu_text_len(m->item[i].text), 0);

    if (i == idx) {
      *x = px;
      *w = tw + 20;
      return 1;
    }
    px += tw + 20;
  }
  return 0;
}

static INT32 gui_popup_height(win32_menu_t *m) {
  INT32 h = WIN32_MENU_POPUP_PAD * 2;
  UINT32 k;

  if (m == NULL) {
    return 0;
  }
  for (k = 0; k < m->n; k++) {
    h += m->item[k].sep ? 7 : WIN32_MENU_ITEM_H;
  }
  return h;
}

/* Draw the popup opened by TrackPopupMenu. The bar dropdown keeps its own
 * drawing code because its origin is tied to the bar item that opened it. */
static void gui_ctx_draw(task_t *t, win32_gui_t *gu, win32_wnd_t *w) {
  win32_menu_t *m = win32_menu(gu, w->ctx_menu);
  INT32         sx = w->ctx_x;
  INT32         sy = w->ctx_y;
  INT32         sh;
  UINT32        k;
  INT32         y;

  if (!w->ctx_open || m == NULL || m->n == 0u) {
    return;
  }
  if (sx < 0) {
    sx = 0;
  }
  if (sy < 0) {
    sy = 0;
  }
  if (sx + WIN32_MENU_POPUP_W > w->w) {
    sx = w->w - WIN32_MENU_POPUP_W;
  }
  if (sx < 0) {
    sx = 0;
  }
  sh = gui_popup_height(m);
  if (sy + sh > w->h) {
    sy = w->h - sh;
  }
  if (sy < 0) {
    sy = 0;
  }
  w->ctx_x = sx;
  w->ctx_y = sy;
  (void)nwm_owner_shape(t->pid, w->win, NWM_OP_FILL, (INT16)sx, (INT16)sy,
                        WIN32_MENU_POPUP_W, (INT16)sh, 0xFAFAFAu);
  (void)nwm_owner_shape(t->pid, w->win, NWM_OP_FRAME, (INT16)sx, (INT16)sy,
                        WIN32_MENU_POPUP_W, (INT16)sh, 0x707070u);
  gu->nshape += 2u;
  y = sy + WIN32_MENU_POPUP_PAD;
  for (k = 0; k < m->n; k++) {
    win32_mitem_t *it = &m->item[k];

    if (it->sep) {
      (void)nwm_owner_shape(t->pid, w->win, NWM_OP_HLINE, (INT16)(sx + 6),
                            (INT16)(y + 3), WIN32_MENU_POPUP_W - 12, 1,
                            0xC0C0C0u);
      gu->nshape++;
      y += 7;
      continue;
    }
    if (it->checked) {
      (void)nwm_owner_text(t->pid, w->win, (INT16)(sx + 5), (INT16)(y + 2),
                           1u, "*", 1u, 0x101010u);
      gu->ntext++;
    }
    (void)nwm_owner_text(t->pid, w->win, (INT16)(sx + 20), (INT16)(y + 2),
                         1u, it->text, menu_text_len(it->text),
                         it->disabled ? 0xA0A0A0u : 0x101010u);
    gu->ntext++;
    y += WIN32_MENU_ITEM_H;
  }
}

/* A click in the TrackPopupMenu popup. Returns 1 when the click was owned by
 * the popup, including a click outside that only dismisses it. */
static int gui_ctx_click(win32_gui_t *gu, win32_wnd_t *w, INT32 x, INT32 y,
                         int down) {
  win32_menu_t *m;
  INT32         sy;
  INT32         yy;
  UINT32        k;

  if (!w->ctx_open) {
    return 0;
  }
  m = win32_menu(gu, w->ctx_menu);
  if (m == NULL || m->n == 0u) {
    w->ctx_open = 0u;
    return 0;
  }
  sy = w->ctx_y;
  if (x < w->ctx_x || x >= w->ctx_x + WIN32_MENU_POPUP_W ||
      y < sy || y >= sy + gui_popup_height(m)) {
    if (down) {
      w->ctx_open = 0u;
      w->dirty = 1u;
    }
    return 1;
  }
  if (!down) {
    return 1;
  }
  yy = sy + WIN32_MENU_POPUP_PAD;
  for (k = 0; k < m->n; k++) {
    win32_mitem_t *it = &m->item[k];
    INT32          ih = it->sep ? 7 : WIN32_MENU_ITEM_H;

    if (y >= yy && y < yy + ih) {
      if (!it->sep && !it->disabled && it->id != 0u) {
        w->ctx_result = it->id;
        if (!w->ctx_retcmd) {
          gui_push(gu, w->hwnd, WM_COMMAND, (UINT64)it->id, 0u);
        }
      }
      w->ctx_open = 0u;
      w->dirty = 1u;
      return 1;
    }
    yy += ih;
  }
  w->ctx_open = 0u;
  w->dirty = 1u;
  return 1;
}

static void gui_menu_draw(task_t *t, win32_gui_t *gu, win32_wnd_t *w) {
  win32_menu_t *bar = win32_menu(gu, w->menu);
  UINT32        i;
  INT32         px = 8;

  if (bar == NULL || bar->n == 0u) {
    gui_ctx_draw(t, gu, w);
    return;
  }
  (void)nwm_owner_shape(t->pid, w->win, NWM_OP_FILL, 0, 0, (INT16)w->w,
                        WIN32_MENU_BAR_H, 0xEDEDEDu);
  (void)nwm_owner_shape(t->pid, w->win, NWM_OP_HLINE, 0, WIN32_MENU_BAR_H - 1,
                        (INT16)w->w, 1, 0xB0B0B0u);
  gu->nshape += 2u;
  for (i = 0; i < bar->n; i++) {
    win32_mitem_t *it = &bar->item[i];
    INT32          tw = measure_text(it->text,
                                     menu_text_len(it->text), 0);
    UINT32         bg = 0xEDEDEDu;

    if (it->sep) {
      continue;
    }
    if (w->menu_open && w->menu_open_idx == i) {
      bg = 0xD8D8D8u; /* the open bar item stays pressed, as Windows shows */
      (void)nwm_owner_shape(t->pid, w->win, NWM_OP_FILL, (INT16)(px - 4), 2,
                            (INT16)(tw + 16), WIN32_MENU_BAR_H - 4, bg);
      gu->nshape++;
    }
    (void)nwm_owner_text(t->pid, w->win, (INT16)(px + 2), 4, 1u, it->text,
                         menu_text_len(it->text),
                         it->disabled ? 0x909090u : 0x101010u);
    gu->ntext++;
    px += tw + 20;
  }
  if (w->menu_open && w->menu_open_idx < bar->n) {
    win32_menu_t *sub = win32_menu(gu, bar->item[w->menu_open_idx].sub);
    INT32         sx;
    INT32         sw;
    INT32         sh;
    UINT32        k;

    if (sub == NULL || sub->n == 0u) {
      return;
    }
    (void)gui_menu_bar_slot(bar, w->menu_open_idx, &sx, &sw);
    sh = WIN32_MENU_POPUP_PAD * 2;
    for (k = 0; k < sub->n; k++) {
      sh += sub->item[k].sep ? 7 : WIN32_MENU_ITEM_H;
    }
    if (sx + WIN32_MENU_POPUP_W > w->w) {
      sx = w->w - WIN32_MENU_POPUP_W;
    }
    if (sx < 0) {
      sx = 0;
    }
    (void)nwm_owner_shape(t->pid, w->win, NWM_OP_FILL, (INT16)sx,
                          (INT16)WIN32_MENU_BAR_H, WIN32_MENU_POPUP_W,
                          (INT16)sh, 0xFAFAFAu);
    (void)nwm_owner_shape(t->pid, w->win, NWM_OP_FRAME, (INT16)sx,
                          (INT16)WIN32_MENU_BAR_H, WIN32_MENU_POPUP_W,
                          (INT16)sh, 0x707070u);
    gu->nshape += 2u;
    {
      INT32 y = WIN32_MENU_BAR_H + WIN32_MENU_POPUP_PAD;

      for (k = 0; k < sub->n; k++) {
        win32_mitem_t *it = &sub->item[k];

        if (it->sep) {
          (void)nwm_owner_shape(t->pid, w->win, NWM_OP_HLINE,
                                (INT16)(sx + 6), (INT16)(y + 3),
                                WIN32_MENU_POPUP_W - 12, 1, 0xC0C0C0u);
          gu->nshape++;
          y += 7;
          continue;
        }
        if (it->checked) {
          (void)nwm_owner_text(t->pid, w->win, (INT16)(sx + 5),
                               (INT16)(y + 2), 1u, "*", 1u, 0x101010u);
          gu->ntext++;
        }
        (void)nwm_owner_text(t->pid, w->win, (INT16)(sx + 20),
                             (INT16)(y + 2), 1u, it->text,
                             menu_text_len(it->text),
                             it->disabled ? 0xA0A0A0u : 0x101010u);
        gu->ntext++;
        y += WIN32_MENU_ITEM_H;
      }
    }
  }
  gui_ctx_draw(t, gu, w);
}

/* A click inside the menu strip, or inside the open popup. Returns 1 when the
 * click belonged to the menu and the program must not see it. */
static int gui_menu_click(task_t *t, win32_gui_t *gu, win32_wnd_t *w, INT32 x,
                          INT32 y, int down) {
  win32_menu_t *bar = win32_menu(gu, w->menu);

  (void)t;
  if (bar == NULL || bar->n == 0u) {
    return 0;
  }
  if (y < WIN32_MENU_BAR_H) {
    UINT32 i;

    if (!down) {
      return 1;
    }
    for (i = 0; i < bar->n; i++) {
      INT32 sx;
      INT32 sw;

      if (!gui_menu_bar_slot(bar, i, &sx, &sw)) {
        continue;
      }
      if (x >= sx - 4 && x < sx - 4 + sw + 8) {
        win32_menu_t *sub = win32_menu(gu, bar->item[i].sub);

        if (sub != NULL && sub->n != 0u) {
          if (w->menu_open && w->menu_open_idx == (UINT8)i) {
            w->menu_open = 0u;
          } else {
            w->menu_open = 1u;
            w->menu_open_idx = (UINT8)i;
          }
          w->dirty = 1u;
        }
        return 1;
      }
    }
    if (w->menu_open) {
      w->menu_open = 0u;
      w->dirty = 1u;
    }
    return 1;
  }
  if (!w->menu_open) {
    return 0;
  }
  {
    win32_menu_t *sub = win32_menu(gu, bar->item[w->menu_open_idx].sub);
    INT32         sx;
    INT32         sw;
    INT32         sh;
    UINT32        k;
    INT32         yy;

    if (sub == NULL || sub->n == 0u) {
      w->menu_open = 0u;
      return 0;
    }
    (void)gui_menu_bar_slot(bar, w->menu_open_idx, &sx, &sw);
    sh = WIN32_MENU_POPUP_PAD * 2;
    for (k = 0; k < sub->n; k++) {
      sh += sub->item[k].sep ? 7 : WIN32_MENU_ITEM_H;
    }
    if (sx + WIN32_MENU_POPUP_W > w->w) {
      sx = w->w - WIN32_MENU_POPUP_W;
    }
    if (sx < 0) {
      sx = 0;
    }
    if (x < sx || x >= sx + WIN32_MENU_POPUP_W ||
        y < WIN32_MENU_BAR_H || y >= WIN32_MENU_BAR_H + sh) {
      /* A click outside the popup closes it, which is what Windows does. */
      if (down) {
        w->menu_open = 0u;
        w->dirty = 1u;
      }
      return 1;
    }
    if (!down) {
      return 1;
    }
    yy = WIN32_MENU_BAR_H + WIN32_MENU_POPUP_PAD;
    for (k = 0; k < sub->n; k++) {
      win32_mitem_t *it = &sub->item[k];
      INT32          ih = it->sep ? 7 : WIN32_MENU_ITEM_H;

      if (y >= yy && y < yy + ih) {
        if (!it->sep && !it->disabled && it->id != 0u) {
          gui_push(gu, w->hwnd, WM_COMMAND, (UINT64)it->id, 0u);
        }
        w->menu_open = 0u;
        w->dirty = 1u;
        return 1;
      }
      yy += ih;
    }
    w->menu_open = 0u;
    w->dirty = 1u;
    return 1;
  }
}

/* CreateMenu and CreatePopupMenu are the same object here: a menu is a list
 * of items, and whether it is a bar or a drop-down is decided by where it is
 * attached. Windows keeps two constructors for the two roles. */
static void api_create_menu(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 1) : NULL;

  if (gu == NULL) {
    f->rax = 0u;
    return;
  }
  f->rax = (UINT64)win32_menu_new(gu);
}

static void api_append_menu(trap_frame_t *f) {
  task_t       *t = sched_current();
  win32_gui_t  *gu = (t != NULL) ? gui_state(t->pid, 1) : NULL;
  win32_menu_t *m = win32_menu(gu, (UINT32)f->rdi);
  UINT32        flags = (UINT32)f->rdx;

  if (m == NULL) {
    f->rax = 0u;
    return;
  }
  if (m->n >= WIN32_GUI_MAX_MENU_ITEMS) {
    f->rax = 0u; /* the menu is full; Windows would grow it */
    return;
  }
  {
    win32_mitem_t *it = &m->item[m->n];

    memset(it, 0, sizeof(*it));
    it->id = (UINT32)f->r8;
    it->sep = ((flags & MF_SEPARATOR) != 0u) ? 1u : 0u;
    it->checked = ((flags & MF_CHECKED) != 0u) ? 1u : 0u;
    it->disabled = ((flags & (MF_DISABLED | MF_GRAYED)) != 0u) ? 1u : 0u;
    if ((flags & 0x00000010u) != 0u) { /* MF_POPUP: the item opens a menu */
      it->sub = (UINT32)f->r8;
      it->id = 0u;
    }
    if (it->sep == 0u && f->r9 != 0u) {
      char text[WIN32_MENU_TEXT_MAX];

      memset(text, 0, sizeof(text));
      (void)read_user_str(t->cr3, f->r9, text, sizeof(text));
      copy_text(it->text, sizeof(it->text), text);
    }
    m->n++;
  }
  f->rax = 1u;
}

static void api_get_menu_item_count(trap_frame_t *f) {
  task_t       *t = sched_current();
  win32_gui_t  *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_menu_t *m = win32_menu(gu, (UINT32)f->rdi);

  f->rax = (m != NULL) ? (UINT64)m->n : 0u;
}

static void api_set_menu(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);
  UINT32       h = (UINT32)f->rdx;

  if (w == NULL || (h != 0u && win32_menu(gu, h) == NULL)) {
    f->rax = 0u;
    return;
  }
  w->menu = h;
  w->menu_open = 0u;
  w->dirty = 1u;
  f->rax = 1u;
}

static void api_get_menu(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);

  f->rax = (w != NULL) ? (UINT64)w->menu : 0u;
}

static void api_destroy_menu(trap_frame_t *f) {
  task_t       *t = sched_current();
  win32_gui_t  *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_menu_t *m = win32_menu(gu, (UINT32)f->rdi);
  UINT32        i;

  if (m == NULL) {
    f->rax = 0u;
    return;
  }
  /* A window that still shows this menu loses it, which keeps a destroyed
   * handle from being drawn. Windows ties the menu's lifetime to the window;
   * here the program owns it, so this is the explicit cleanup. */
  for (i = 0; i < WIN32_GUI_MAX_WINDOWS; i++) {
    if (gu->wnd[i].used && gu->wnd[i].menu == (UINT32)f->rdi) {
      gu->wnd[i].menu = 0u;
      gu->wnd[i].menu_open = 0u;
      gu->wnd[i].dirty = 1u;
    }
  }
  memset(m, 0, sizeof(*m));
  f->rax = 1u;
}

/* UpdateWindow() and DrawMenuBar() both mean the same thing here: the
 * compositor owns the pixels, so a caller can only ask for a repaint, and
 * Win32 programs observe exactly that (the call returns and the next frame
 * is whole). One helper keeps the two entry points honest instead of two
 * copies that will drift apart. */
static void api_touch_window(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);

  if (w == NULL) {
    f->rax = 0u;
    return;
  }
  w->dirty = 1u;
  f->rax = 1u;
}

static void api_draw_menu_bar(trap_frame_t *f) {
  api_touch_window(f);
}

/* TrackPopupMenu(hMenu, flags, x, y, reserved, hwnd, reserved).
 * The popup is a layer-owned overlay on the target window. TPM_RETURNCMD
 * pumps compositor events until a command is chosen, so the call can return
 * the id the same way the Win32 API does; without it the choice is posted as
 * WM_COMMAND and the call returns immediately. */
static void api_track_popup_menu(trap_frame_t *f) {
  task_t       *t = sched_current();
  win32_gui_t  *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_menu_t *m;
  win32_wnd_t  *w;
  UINT64        reserved;
  UINT64        hwnd64;
  UINT32        flags;
  INT32         x;
  INT32         y;
  UINT32        spins = 0u;

  if (gu == NULL || stack_arg(f, t, 5u, &reserved) != 0 ||
      stack_arg(f, t, 6u, &hwnd64) != 0) {
    f->rax = 0u;
    return;
  }
  (void)reserved;
  w = gui_window(gu, (UINT32)hwnd64);
  m = win32_menu(gu, (UINT32)f->rdi);
  if (w == NULL || m == NULL || m->n == 0u) {
    f->rax = 0u;
    return;
  }
  flags = (UINT32)f->rdx;
  x = (INT32)f->r8;
  y = (INT32)f->r9;
  if ((flags & TPM_RIGHTALIGN) != 0u) {
    x -= WIN32_MENU_POPUP_W;
  } else if ((flags & TPM_CENTERALIGN) != 0u) {
    x -= WIN32_MENU_POPUP_W / 2;
  }
  if ((flags & TPM_BOTTOMALIGN) != 0u) {
    y -= gui_popup_height(m);
  } else if ((flags & TPM_VCENTERALIGN) != 0u) {
    y -= gui_popup_height(m) / 2;
  }
  w->ctx_menu = (UINT32)f->rdi;
  w->ctx_open = 1u;
  w->ctx_retcmd = (flags & TPM_RETURNCMD) != 0u ? 1u : 0u;
  w->ctx_result = 0u;
  w->ctx_x = x;
  w->ctx_y = y;
  w->dirty = 1u;
  gui_ctx_draw(t, gu, w);
  (void)nwm_owner_flush(t->pid, w->win);
  if (w->ctx_retcmd) {
    while (w->ctx_open && spins++ < 200000u) {
      gui_pump(t, gu);
      sched_yield();
    }
    f->rax = w->ctx_result;
  } else {
    f->rax = 1u;
  }
}

/* ---- resources in the loaded image ------------------------------------ */

static int res_u16(task_t *t, UINT64 va, UINT16 *v) {
  UINT16 x = 0;

  if (user_copy(t->cr3, va, &x, 2u, 0) != 0) {
    return -1;
  }
  *v = x;
  return 0;
}

static int res_u32(task_t *t, UINT64 va, UINT32 *v) {
  UINT32 x = 0;

  if (user_copy(t->cr3, va, &x, 4u, 0) != 0) {
    return -1;
  }
  *v = x;
  return 0;
}

/* One level of the resource tree: the offset of the first entry whose integer
 * id matches, or 0 when there is none. Every offset in the tree is measured
 * from the start of the resource directory itself, so this function keeps
 * working in offsets instead of addresses: adding the node's own RVA to a
 * child offset is what sent the second lookup into the middle of the string
 * table. Entries with the high bit set are named, and a program that asks by
 * MAKEINTRESOURCE cannot reach them anyway, so they are skipped. */
static UINT32 res_dir_find(task_t *t, UINT64 base, UINT32 res_rva,
                           UINT32 dir_off, UINT32 id) {
  UINT16 named = 0;
  UINT16 ids = 0;
  UINT32 total;
  UINT32 i;
  UINT64 dir = base + (UINT64)res_rva + (UINT64)dir_off;

  if (res_u16(t, dir + 12u, &named) != 0 || res_u16(t, dir + 14u, &ids) != 0) {
    return 0u;
  }
  total = (UINT32)named + (UINT32)ids;
  for (i = 0; i < total; i++) {
    UINT32 name = 0;
    UINT32 off = 0;

    if (res_u32(t, dir + 16u + (UINT64)i * 8u, &name) != 0 ||
        res_u32(t, dir + 20u + (UINT64)i * 8u, &off) != 0) {
      return 0u;
    }
    if ((name & 0x80000000u) != 0u) {
      continue; /* a named entry: not reachable by integer id */
    }
    if (name == id) {
      return off & 0x7FFFFFFFu;
    }
  }
  return 0u;
}

/* Walk type -> name -> first language and return the bytes. */
static int pe_find_resource(task_t *t, UINT64 base, UINT32 type, UINT32 name,
                            UINT64 *out_va, UINT32 *out_size) {
  UINT32 lfanew = 0;
  UINT32 res_rva = 0;
  UINT32 res_size = 0;
  UINT64 opt;
  UINT32 dir1;
  UINT32 dir2;
  UINT64 node;
  UINT32 off = 0;
  UINT32 data_rva = 0;
  UINT32 data_size = 0;

  if (base == 0u || res_u32(t, base + 0x3Cu, &lfanew) != 0) {
    return -1;
  }
  opt = base + (UINT64)lfanew + 24u;
  /* Optional header: data directory 2 is the resource table, and the
   * directory starts at +112 in a PE32+ optional header. */
  if (res_u32(t, opt + 112u + 2u * 8u, &res_rva) != 0 ||
      res_u32(t, opt + 112u + 2u * 8u + 4u, &res_size) != 0) {
    return -1;
  }
  if (res_rva == 0u || res_size == 0u) {
    kputs("[WIN32] res: no resource directory (lfanew=");
    kputs_hex((UINT64)lfanew);
    kputs(" rva=");
    kputs_hex((UINT64)res_rva);
    kputs(")\n");
    return -1; /* no resource section in this image */
  }
  dir1 = res_dir_find(t, base, res_rva, 0u, type);
  if (dir1 == 0u) {
    kputs("[WIN32] res: no type ");
    kputs_hex((UINT64)type);
    kputs(" under rva ");
    kputs_hex((UINT64)res_rva);
    kputs(" base ");
    kputs_hex(base);
    kputs("\n");
    return -1;
  }
  dir2 = res_dir_find(t, base, res_rva, dir1, name);
  if (dir2 == 0u) {
    kputs("[WIN32] res: no id ");
    kputs_hex((UINT64)name);
    kputs(" under ");
    kputs_hex((UINT64)dir1);
    kputs("\n");
    return -1;
  }
  /* Third level is the language; take the first one, which is what Windows
   * does when the program does not ask for one. */
  node = base + (UINT64)res_rva + (UINT64)dir2;
  {
    UINT16 langs = 0;

    if (res_u16(t, node + 14u, &langs) != 0 || langs == 0u ||
        res_u32(t, node + 20u, &off) != 0) {
      return -1;
    }
  }
  {
    UINT64 data_entry = base + (UINT64)res_rva + (UINT64)(off & 0x7FFFFFFFu);

    if (res_u32(t, data_entry, &data_rva) != 0 ||
        res_u32(t, data_entry + 4u, &data_size) != 0) {
      return -1;
    }
  }
  *out_va = base + (UINT64)data_rva;
  *out_size = data_size;
  return 0;
}

/* UTF-16LE to UTF-8, the encoding every string this layer draws uses. */
static UINT32 res_utf16_to_utf8(const UINT8 *src, UINT16 units, char *out,
                                UINT32 cap) {
  UINT32 n = 0;
  UINT16 i;

  for (i = 0; i < units && n + 4u < cap; i++) {
    UINT32 cp = (UINT32)src[i * 2u] | ((UINT32)src[i * 2u + 1u] << 8);

    if (cp == 0u) {
      break;
    }
    if (cp < 0x80u) {
      out[n++] = (char)cp;
    } else if (cp < 0x800u) {
      out[n++] = (char)(0xC0u | (cp >> 6));
      out[n++] = (char)(0x80u | (cp & 0x3Fu));
    } else {
      out[n++] = (char)(0xE0u | (cp >> 12));
      out[n++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
      out[n++] = (char)(0x80u | (cp & 0x3Fu));
    }
  }
  out[n] = '\0';
  return n;
}

static void api_find_resource(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 1) : NULL;
  UINT64       base = (t != NULL) ? t->win32_image_base : 0u;
  UINT64       va = 0u;
  UINT32       size = 0u;
  UINT32       i;

  /* MAKEINTRESOURCE(n) is the number itself, so anything above the id range
   * is a real string name; those are the named entries this layer does not
   * index yet, and the honest answer is "not found". */
  if (gu == NULL || f->rdx >= 0x10000u || f->r8 >= 0x10000u) {
    f->rax = 0u;
    return;
  }
  if (pe_find_resource(t, base, (UINT32)f->r8, (UINT32)f->rdx, &va, &size) !=
      0) {
    kputs("[WIN32] findresource: type=");
    kputs_hex((UINT64)(UINT32)f->r8);
    kputs(" id=");
    kputs_hex((UINT64)(UINT32)f->rdx);
    kputs(" not in the image\n");
    f->rax = 0u;
    return;
  }
  for (i = 0; i < WIN32_RES_MAX; i++) {
    if (gu->res[i].used && gu->res[i].va == va) {
      f->rax = (UINT64)gu->res[i].h;
      return;
    }
  }
  for (i = 0; i < WIN32_RES_MAX; i++) {
    if (!gu->res[i].used) {
      gu->res[i].used = 1u;
      gu->res[i].h = WIN32_RES_HANDLE_BASE | i;
      gu->res[i].va = va;
      gu->res[i].size = size;
      f->rax = (UINT64)gu->res[i].h;
      return;
    }
  }
  f->rax = 0u; /* the table is full */
}

static win32_res_t *win32_res(win32_gui_t *gu, UINT32 h) {
  UINT32 i;

  if (gu == NULL || (h & 0xFF000000u) != WIN32_RES_HANDLE_BASE) {
    return NULL;
  }
  i = h & 0xFFu;
  if (i >= WIN32_RES_MAX || !gu->res[i].used) {
    return NULL;
  }
  return &gu->res[i];
}

static void api_load_resource(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_res_t *r = win32_res(gu, (UINT32)f->rdx);

  /* LoadResource hands back a handle to the same bytes; the image is already
   * mapped, so there is nothing to load. */
  f->rax = (r != NULL) ? (UINT64)r->h : 0u;
}

static void api_lock_resource(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  /* LockResource takes the resource handle as its only argument, so it is in
   * RDI. Reading the second argument slot got whatever the caller happened to
   * leave there and handed the program a null pointer. */
  win32_res_t *r = win32_res(gu, (UINT32)f->rdi);

  f->rax = (r != NULL) ? r->va : 0u;
}

static void api_size_of_resource(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_res_t *r = win32_res(gu, (UINT32)f->rdx);

  f->rax = (r != NULL) ? (UINT64)r->size : 0u;
}

/* LoadStringA: a string table block holds 16 entries, each a WORD length
 * followed by that many UTF-16 code units. The block is named by its
 * 1-based number, which is id/16 + 1. */
static void api_load_string(trap_frame_t *f) {
  task_t      *t = sched_current();
  UINT64       base = (t != NULL) ? t->win32_image_base : 0u;
  UINT32       id = (UINT32)f->rdx;
  UINT64       va = 0u;
  UINT32       size = 0u;
  UINT32       block = id / 16u + 1u;
  UINT32       index = id % 16u;
  UINT32       i;
  UINT64       p;
  UINT32       end;
  UINT16       len = 0;
  UINT8        raw[2u * 255u];
  char        *dst = (char *)(UINTN)f->r8;
  UINT32       cap = (UINT32)f->r9;

  if (t == NULL || f->r8 == 0u || cap == 0u ||
      pe_find_resource(t, base, RT_STRING, block, &va, &size) != 0) {
    f->rax = 0u;
    return;
  }
  p = va;
  end = size;
  for (i = 0; i < index; i++) {
    if (res_u16(t, p, &len) != 0 || (UINT32)len * 2u + 2u > end) {
      f->rax = 0u;
      return;
    }
    p += 2u + (UINT64)len * 2u;
    end -= 2u + (UINT32)len * 2u;
  }
  if (res_u16(t, p, &len) != 0 || len == 0u) {
    f->rax = 0u;
    return;
  }
  if (len > 255u) {
    len = 255u;
  }
  if ((UINT32)len * 2u > end || user_copy(t->cr3, p + 2u, raw,
                                          (UINT64)len * 2u, 0) != 0) {
    f->rax = 0u;
    return;
  }
  {
    char tmp[2u * 255u + 4u];
    UINT32 n = res_utf16_to_utf8(raw, len, tmp, sizeof(tmp));

    if (n + 1u > cap) {
      n = cap - 1u;
    }
    if (user_copy(t->cr3, f->r8, tmp, n, 1) != 0) {
      f->rax = 0u;
      return;
    }
    (void)dst;
    f->rax = (UINT64)n;
  }
}

/* ---- MessageBoxA: a modal box the layer owns --------------------------- */

/* The box is not a program window: it has no class and no procedure, so the
 * frame it shows is built here instead of arriving from a WM_PAINT. That is
 * also why its buttons are settled in msgbox_event rather than through
 * WM_COMMAND - there is no procedure to command. */
static void msgbox_paint(task_t *t, win32_gui_t *gu, win32_wnd_t *w) {
  (void)nwm_owner_clear(t->pid, w->win);
  gu->nshape = 0u;
  gu->ntext = 0u;
  (void)nwm_owner_shape(t->pid, w->win, NWM_OP_FILL, 0, 0, (INT16)w->w,
                        (INT16)w->h, 0xF0F0F0u);
  gu->nshape++;
  gui_children_draw(t, gu, w);
  (void)nwm_owner_flush(t->pid, w->win);
}

/* Buttons in a box are numbered 1..n; the answer a click carries depends on
 * the button set the program asked for, exactly as Windows maps them. The
 * position is counted over the box's own buttons, because the child slots are
 * shared with the window's own controls and a global slot number says nothing
 * about which button it is. */
static UINT32 msgbox_button_id(win32_gui_t *gu, win32_child_t *c) {
  UINT32 pos = 0u;
  UINT32 i;

  for (i = 0; i < WIN32_GUI_MAX_CHILDREN; i++) {
    win32_child_t *k = &gu->kid[i];

    if (!k->used || k->parent != c->parent || k->kind != WIN32_CHILD_BUTTON) {
      continue;
    }
    if (k == c) {
      break;
    }
    pos++;
  }
  if (gu->msgbox_type == WIN32_MB_YESNO) {
    return (pos == 0u) ? WIN32_IDYES : WIN32_IDNO;
  }
  return (pos == 0u) ? WIN32_IDOK : WIN32_IDCANCEL;
}

static int msgbox_event(task_t *t, win32_gui_t *gu, UINT32 hwnd,
                        const ipc_msg_t *m) {
  win32_wnd_t *w = gui_window(gu, hwnd);

  if (w == NULL) {
    kputs("[WIN32] msgbox: event for a window it no longer knows\n");
    return 0;
  }
  if (m->hdr.type == NWM_EV_KEY) {
    /* Enter and Escape settle a message box the way they do on Windows: a
     * box is meant to be answerable without aiming at a button. */
    nwm_ev_key_t k;

    if (m->hdr.len < sizeof(k)) {
      return 0;
    }
    memcpy(&k, m->payload, sizeof(k));
    kputs("[WIN32] msgbox: key=");
    kputs_hex(k.key);
    kputs("\n");
    if (k.key == ND_KEY_ENTER || k.key == '\r' || k.key == '\n') {
      gu->msgbox_result = (gu->msgbox_type == WIN32_MB_YESNO) ? WIN32_IDYES
                                                             : WIN32_IDOK;
    } else if (k.key == ND_KEY_ESC || k.key == 0x1Bu) {
      gu->msgbox_result = WIN32_IDCANCEL;
    }
    if (gu->msgbox_result != 0u) {
      (void)t;
      msgbox_paint(t, gu, w);
    }
    return 0;
  }
  if (m->hdr.type == NWM_EV_CLOSE) {
    /* The close button is the way out that keeps the program running: the
     * box answers Cancel/No, the same as Windows does for a single-button
     * box closing with its X. */
    gu->msgbox_result = WIN32_IDCANCEL;
    return 0;
  }
  if (m->hdr.type != NWM_EV_MOUSE || m->hdr.len < sizeof(nwm_ev_mouse_t)) {
    return 0;
  }
  {
    nwm_ev_mouse_t mm;
    win32_child_t *hit;
    UINT32         i;
    UINT32         result = 0;

    memcpy(&mm, m->payload, sizeof(mm));
    hit = gui_child_hit(gu, hwnd, mm.x, mm.y);
    kputs("[WIN32] msgbox: mouse type=");
    kputs_hex(mm.type);
    kputs(" at ");
    kputs_hex((UINT64)(UINT32)mm.x);
    kputs(",");
    kputs_hex((UINT64)(UINT32)mm.y);
    kputs(" hit=");
    kputs_hex(hit != NULL ? hit->hwnd : 0u);
    kputs("\n");
    if (mm.type == ND_EV_MOUSE_DOWN) {
      if (hit != NULL && hit->kind == WIN32_CHILD_BUTTON) {
        hit->pressed = 1u;
        msgbox_paint(t, gu, w);
      }
      return 0;
    }
    if (mm.type != ND_EV_MOUSE_UP) {
      return 0;
    }
    for (i = 0; i < WIN32_GUI_MAX_CHILDREN; i++) {
      win32_child_t *c = &gu->kid[i];

      if (!c->used || !c->pressed || c->parent != hwnd) {
        continue;
      }
      c->pressed = 0u;
      if (c == hit) {
        result = msgbox_button_id(gu, c);
      }
    }
    msgbox_paint(t, gu, w);
    if (result != 0u) {
      gu->msgbox_result = result;
    }
  }
  return 0;
}

/* One line of box text per STATIC, wrapped to the box width. */
static void msgbox_split(task_t *t, const char *text, INT32 max_px,
                         char lines[WIN32_MSGBOX_MAX_LINES][WIN32_CHILD_TEXT_MAX],
                         UINT32 *nlines, INT32 *widest) {
  UINT32 n = 0;
  UINT32 len = 0;
  UINT32 i;
  INT32  widest_px = 0;

  (void)t;
  while (text[len] != '\0' && len + 1u < WIN32_CHILD_TEXT_MAX) {
    len++;
  }
  if (len == 0u) {
    lines[0][0] = '\0';
    *nlines = 1u;
    *widest = 0;
    return;
  }
  while (n < WIN32_MSGBOX_MAX_LINES && len > 0u) {
    UINT32 take = len < WIN32_CHILD_TEXT_MAX - 1u ? len : WIN32_CHILD_TEXT_MAX - 1u;
    INT32  w;

    /* Break at the last space that still fits, so a line does not end in
     * the middle of a word. A long run with no space just takes what fits. */
    if (n + 1u < WIN32_MSGBOX_MAX_LINES) {
      UINT32 fit = 0;

      while (fit < take) {
        UINT32 cut = fit + 1u;
        INT32  ww = measure_text(text + 0, cut, 0);

        if (ww > max_px) {
          break;
        }
        fit = cut;
      }
      if (fit > 0u) {
        take = fit;
      }
    }
    {
      UINT32 skip = 0u;

      /* A newline in the text is a hard break, the way a message box shows
       * one, and the break character itself is not part of either line. */
      for (i = 0; i < take; i++) {
        if (text[i] == '\n' || text[i] == '\r') {
          take = i;
          skip = 1u;
          break;
        }
      }
      while (take > 0u && text[take - 1u] == ' ') {
        take--;
      }
      for (i = 0; i < take; i++) {
        lines[n][i] = text[i];
      }
      lines[n][take] = '\0';
      w = measure_text(lines[n], take, 0);
      if (w > widest_px) {
        widest_px = w;
      }
      n++;
      text += take + skip;
      len -= take + skip;
      while (len > 0u && (*text == ' ' || *text == '\r' || *text == '\n')) {
        text++;
        len--;
      }
    }
  }
  if (n == 0u) {
    lines[0][0] = '\0';
    n = 1u;
  }
  *nlines = n;
  *widest = widest_px;
}

static void api_message_box(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 1) : NULL;

  if (gu == NULL) {
    f->rax = 0u;
    return;
  }
  /* A box is modal: the caller sits inside this call, so this is the only
   * place that can drain the compositor events the box needs. Without the
   * pump here a click on OK was delivered to the inbox and then sat there
   * until the box was gone, which looks exactly like "the mouse does not
   * work in a message box". */
  gui_pump(t, gu);
  gui_timers(gu);
  if (gu->msgbox_hwnd == 0u && gu->msgbox_result == 0u) {
    char     text[WIN32_MSGBOX_MAX_LINES * WIN32_CHILD_TEXT_MAX];
    char     caption[NWM_TITLE_MAX];
    char     lines[WIN32_MSGBOX_MAX_LINES][WIN32_CHILD_TEXT_MAX];
    UINT32   nlines = 1u;
    INT32    widest = 0;
    UINT32   type = (UINT32)f->r9 & 0xFu;
    UINT32   nbtn = (type == WIN32_MB_OKCANCEL || type == WIN32_MB_YESNO) ? 2u : 1u;
    INT32    cw;
    INT32    ch;
    INT32    bx;
    INT32    by;
    UINT32   win = 0;
    UINT32   i;

    memset(text, 0, sizeof(text));
    memset(caption, 0, sizeof(caption));
    (void)read_user_str(t->cr3, f->rdx, text, sizeof(text));
    (void)read_user_str(t->cr3, f->r8, caption, sizeof(caption));
    if (caption[0] == '\0') {
      copy_text(caption, sizeof(caption), "Novus");
    }
    /* The box wraps at 320 pixels, which is the width a message box gets in
     * Windows when the text is short. Newlines are kept as breaks. */
    msgbox_split(t, text, 320, lines, &nlines, &widest);
    cw = widest + 32;
    if (cw < 200) {
      cw = 200;
    }
    if (cw > 360) {
      cw = 360;
    }
    ch = 28 + (INT32)nlines * WIN32_MSGBOX_LINE_H + 44;
    {
      const nd_display_t *d = nd_display();
      INT32 sw = (d != NULL && d->available) ? (INT32)d->width : 1024;
      INT32 sh = (d != NULL && d->available) ? (INT32)d->height : 768;

      /* nwm_owner_create takes the frame size, which adds the caption and
       * the border the WM draws around the client. */
      bx = (sw - (cw + 2)) / 2;
      by = (sh - (ch + NWM_TITLE_H + 1)) / 2;
    }
    if (bx < 0) {
      bx = 0;
    }
    if (by < 0) {
      by = 0;
    }
    if (nwm_owner_create(t->pid, caption, bx, by, cw + 2,
                         ch + NWM_TITLE_H + 1, &win) != NWM_OK) {
      gu->msgbox_result = WIN32_IDCANCEL;
      f->rax = (UINT64)WIN32_IDCANCEL;
      return;
    }
    {
      win32_wnd_t *w = NULL;

      for (i = 0; i < WIN32_GUI_MAX_WINDOWS; i++) {
        if (!gu->wnd[i].used) {
          w = &gu->wnd[i];
          break;
        }
      }
      if (w == NULL) {
        (void)nwm_owner_destroy(t->pid, win);
        gu->msgbox_result = WIN32_IDCANCEL;
        f->rax = (UINT64)WIN32_IDCANCEL;
        return;
      }
      memset(w, 0, sizeof(*w));
      w->used = 1u;
      w->hwnd = WIN32_HWND_BASE | win;
      w->win = win;
      w->w = cw;
      w->h = ch;
      w->x = bx;
      w->y = by;
      w->bg = 0xF0F0F0u;
      gu->msgbox_hwnd = w->hwnd;
      gu->msgbox_owner = (UINT32)f->rdi;
      gu->msgbox_type = type;
    }
    /* One STATIC per line, then the button row. The ids are 1..n so the
     * click handler can turn a button straight into its answer. */
    for (i = 0; i < nlines; i++) {
      win32_child_t *k = gui_child_new(gu, gu->msgbox_hwnd, WIN32_CHILD_STATIC,
                                       16, 20 + (INT32)i * WIN32_MSGBOX_LINE_H,
                                       cw - 24, WIN32_MSGBOX_LINE_H);

      if (k != NULL) {
        copy_text(k->text, sizeof(k->text), lines[i]);
      }
    }
    {
      INT32 bw = 84;
      INT32 bh = 26;
      INT32 total = (INT32)nbtn * bw + ((INT32)nbtn - 1) * 12;
      INT32 rowy = ch - bh - 14;
      INT32 startx = (cw - total) / 2;

      for (i = 0; i < nbtn; i++) {
        win32_child_t *k = gui_child_new(gu, gu->msgbox_hwnd, WIN32_CHILD_BUTTON,
                                         startx + (INT32)i * (bw + 12), rowy, bw,
                                         bh);

        if (k == NULL) {
          continue;
        }
        if (type == WIN32_MB_YESNO) {
          copy_text(k->text, sizeof(k->text), (i == 0u) ? "Yes" : "No");
        } else {
          copy_text(k->text, sizeof(k->text), (i == 0u) ? "OK" : "Cancel");
        }
      }
    }
    kputs("[WIN32] msgbox: hwnd=");
    kputs_hex(gu->msgbox_hwnd);
    kputs(" buttons=");
    kputs_hex(nbtn);
    kputs(" rect=");
    kputs_hex((UINT64)(UINT32)bx);
    kputs(",");
    kputs_hex((UINT64)(UINT32)by);
    kputs(" size=");
    kputs_hex((UINT64)(UINT32)cw);
    kputs(",");
    kputs_hex((UINT64)(UINT32)ch);
    kputs(" win=");
    kputs_hex(win);
    kputs("\n");
    msgbox_paint(t, gu, gui_window(gu, gu->msgbox_hwnd));
  }
  if (gu->msgbox_result != 0u) {
    /* Settled: take the box down and hand the id back, which is the one
     * moment the program resumes. */
    UINT32 result = gu->msgbox_result;
    UINT32 hwnd = gu->msgbox_hwnd;
    win32_wnd_t *w = gui_window(gu, hwnd);
    UINT32 i;

    if (w != NULL) {
      (void)nwm_owner_destroy(t->pid, w->win);
      for (i = 0; i < WIN32_GUI_MAX_CHILDREN; i++) {
        if (gu->kid[i].used && gu->kid[i].parent == hwnd) {
          memset(&gu->kid[i], 0, sizeof(gu->kid[i]));
        }
      }
      memset(w, 0, sizeof(*w));
    }
    gu->msgbox_hwnd = 0u;
    gu->msgbox_result = 0u;
    gu->msgbox_owner = 0u;
    kputs("[WIN32] msgbox: result=");
    kputs_hex(result);
    kputs("\n");
    f->rax = (UINT64)result;
    return;
  }
  /* Still open: park the program and replay this call, so that the box keeps
   * the caller inside it the way a modal box does. */
  sched_park(t->pid, WIN32_MSG_POLL_TICKS);
  f->rax = (UINT64)SYS_WIN32;
  f->rip -= WIN32_SYSCALL_LEN;
}

static void api_end_frame(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);

  if (w == NULL) {
    f->rax = 0u;
    return;
  }
  {
    UINT64 rc;

    /* Controls belong to the window, so they go out in the same frame the
     * program just painted: a program that never draws its own button still
     * gets a drawn one, which is what CreateWindowExA("BUTTON") promises. */
    gui_children_draw(t, gu, w);
    /* The menu is the layer's furniture, so it is drawn over whatever the
     * program painted last, in the same frame. */
    gui_menu_draw(t, gu, w);
    rc = (UINT64)nwm_owner_flush(t->pid, w->win);

    w->painting = 0u;
    kputs("[WIN32] paint: submitted shapes=");
    kputs_hex(gu->nshape);
    kputs(" texts=");
    kputs_hex(gu->ntext);
    kputs(" flush->");
    kputs_hex(rc);
    kputs("\n");
  }
  f->rax = 1u;
}

static void api_fill_rect(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);
  INT32        r[4];
  UINT32       color;

  if (w == NULL || f->rdx == 0u ||
      user_copy(t->cr3, f->rdx, r, sizeof(r), 0) != 0) {
    f->rax = 0u;
    return;
  }
  /* HANDLE 0 is the hollow brush: an area left untouched, not painted
   * white. Windows programs pass it to erase nothing. */
  if ((UINT32)f->r8 == 0u) {
    f->rax = 1u;
    return;
  }
  color = brush_rgb((UINT32)f->r8);
  (void)nwm_owner_shape(t->pid, w->win, NWM_OP_FILL,
                        (INT16)r[0], (INT16)r[1],
                        (INT16)(r[2] - r[0]), (INT16)(r[3] - r[1]), color);
  gu->nshape++;
  f->rax = 1u;
}

static INT32 measure_text(const char *s, UINT32 len, INT32 extra);

static void api_text_out(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);
  char         text[NWM_TEXT_MAX];
  UINT64       count = 0;
  UINT32       i;

  if (w == NULL || gu == NULL || f->r9 == 0u ||
      stack_arg(f, t, 5u, &count) != 0) {
    kputs("[WIN32] textout: bad args hwnd=");
    kputs_hex(f->rdi);
    kputs(" str=");
    kputs_hex(f->r9);
    kputs(" count=");
    kputs_hex(count);
    kputs("\n");
    f->rax = 0u;
    return;
  }
  if (count >= NWM_TEXT_MAX) {
    count = NWM_TEXT_MAX - 1u;
  }
  if (count == 0u || user_copy(t->cr3, f->r9, text, count, 0) != 0) {
    kputs("[WIN32] textout: count=");
    kputs_hex(count);
    kputs(" copy failed at ");
    kputs_hex(f->r9);
    kputs("\n");
    f->rax = 0u;
    return;
  }
  text[count] = '\0';
  /* The display list carries byte strings; drop anything past the cap. */
  for (i = 0; i < count; i++) {
    if (text[i] == '\0') {
      break;
    }
  }
  {
    INT32 x = (INT32)f->rdx;
    INT32 y = (INT32)f->r8;

    /* SetTextAlign's horizontal bits move the origin from the left edge of
     * the string to its centre or right edge, which is how a program centres
     * text without measuring it first. */
    if ((gu->text_align & 0x0006u) == 0x0006u) {        /* TA_CENTER */
      x -= measure_text(text, i, gu->char_extra) / 2;
    } else if ((gu->text_align & 0x0002u) == 0x0002u) { /* TA_RIGHT */
      x -= measure_text(text, i, gu->char_extra);
    }
    (void)nwm_owner_text(t->pid, w->win, (INT16)x, (INT16)y, 1u,
                         text, (UINT32)i, gu->text_rgb);
  }
  gu->ntext++;
  f->rax = 1u;
}

static void api_set_text_color(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 1) : NULL;
  UINT32       old;

  if (gu == NULL) {
    f->rax = 0u;
    return;
  }
  old = gu->text_rgb;
  /* Answer in COLORREF (BGR) for the caller, keep RGB internally. */
  f->rax = ((old & 0xFFu) << 16) | (old & 0xFF00u) | ((old >> 16) & 0xFFu);
  gu->text_rgb = colorref_rgb((UINT32)f->rdx);
}

static void api_create_solid_brush(trap_frame_t *f) {
  /* A brush is a colour with the high byte set: no GDI object table, and a
   * program that never deletes one leaks nothing. */
  f->rax = 0xFF000000u | ((UINT32)f->rdi & 0xFFFFFFu);
}

/* ---- painting: pen, shapes, window text ------------------------------ */

/* Every drawing call answers the same question first: the HDC of this layer
 * is the window handle, so this resolves the window the call is aimed at,
 * and a call aimed nowhere reports failure instead of painting elsewhere. */
static win32_wnd_t *draw_target(trap_frame_t *f, task_t **tp, win32_gui_t **gp) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);

  if (t == NULL || gu == NULL || w == NULL) {
    return NULL;
  }
  *tp = t;
  *gp = gu;
  return w;
}

static void draw_shape(task_t *t, win32_gui_t *gu, win32_wnd_t *w, UINT8 op,
                       INT32 x, INT32 y, INT32 width, INT32 height,
                       UINT32 color) {
  (void)nwm_owner_shape(t->pid, w->win, op, (INT16)x, (INT16)y, (INT16)width,
                        (INT16)height, color);
  gu->nshape++;
}

static void api_set_bk_mode(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 1) : NULL;
  UINT32       old;

  if (gu == NULL) {
    f->rax = 0u;
    return;
  }
  old = gu->bk_mode;
  /* TRANSPARENT (1) and OPAQUE (2) are the only two modes; anything else
   * keeps the current one rather than storing a value nothing honours. */
  if ((UINT32)f->rdx == 1u || (UINT32)f->rdx == 2u) {
    gu->bk_mode = (UINT8)f->rdx;
  }
  f->rax = old;
}

static void api_set_bk_color(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 1) : NULL;
  UINT32       old;

  if (gu == NULL) {
    f->rax = 0u;
    return;
  }
  old = gu->bk_ref;
  gu->bk_ref = (UINT32)f->rdx & 0xFFFFFFu;
  f->rax = old;
}

static void api_get_text_color(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 1) : NULL;

  f->rax = (gu != NULL) ? colorref_rgb(gu->text_rgb) : 0u;
}

static void api_move_to_ex(trap_frame_t *f) {
  task_t      *t = NULL;
  win32_gui_t *gu = NULL;
  win32_wnd_t *w = draw_target(f, &t, &gu);
  UINT8        pt[8];

  if (w == NULL) {
    f->rax = 0u;
    return;
  }
  /* lppt is optional; when given it takes the previous position, as the
   * real call does. */
  if (f->r9 != 0u) {
    pt[0] = (UINT8)((UINT32)(INT32)gu->cur_x & 0xFFu);
    pt[1] = (UINT8)(((UINT32)(INT32)gu->cur_x >> 8) & 0xFFu);
    pt[2] = (UINT8)(((UINT32)(INT32)gu->cur_x >> 16) & 0xFFu);
    pt[3] = (UINT8)(((UINT32)(INT32)gu->cur_x >> 24) & 0xFFu);
    pt[4] = (UINT8)((UINT32)(INT32)gu->cur_y & 0xFFu);
    pt[5] = (UINT8)(((UINT32)(INT32)gu->cur_y >> 8) & 0xFFu);
    pt[6] = (UINT8)(((UINT32)(INT32)gu->cur_y >> 16) & 0xFFu);
    pt[7] = (UINT8)(((UINT32)(INT32)gu->cur_y >> 24) & 0xFFu);
    if (user_copy(t->cr3, f->r9, pt, sizeof(pt), 1) != 0) {
      f->rax = 0u;
      return;
    }
  }
  gu->cur_x = (INT16)f->rdx;
  gu->cur_y = (INT16)f->r8;
  f->rax = 1u;
}

static void api_line_to(trap_frame_t *f) {
  task_t      *t = NULL;
  win32_gui_t *gu = NULL;
  win32_wnd_t *w = draw_target(f, &t, &gu);
  INT32        x1 = (INT16)f->rdx;
  INT32        y1 = (INT16)f->r8;

  if (w == NULL) {
    f->rax = 0u;
    return;
  }
  draw_shape(t, gu, w, NWM_OP_LINE, gu->cur_x, gu->cur_y, x1 - gu->cur_x,
             y1 - gu->cur_y, gu->pen_rgb);
  gu->cur_x = (INT16)x1;
  gu->cur_y = (INT16)y1;
  f->rax = 1u;
}

/* Rectangle and Ellipse take a bounding box in the four argument slots:
 * left/top in RDX/R8, right/bottom in R9 and the fifth stack slot. */
static int shape_box(trap_frame_t *f, task_t *t, INT32 box[4]) {
  UINT64 bottom = 0;

  box[0] = (INT16)f->rdx;
  box[1] = (INT16)f->r8;
  box[2] = (INT16)f->r9;
  if (stack_arg(f, t, 5u, &bottom) != 0) {
    return -1;
  }
  box[3] = (INT16)(UINT16)(bottom & 0xFFFFu);
  return 0;
}

static void api_rectangle(trap_frame_t *f) {
  task_t      *t = NULL;
  win32_gui_t *gu = NULL;
  win32_wnd_t *w = draw_target(f, &t, &gu);
  INT32        box[4];

  if (w == NULL || shape_box(f, t, box) != 0) {
    f->rax = 0u;
    return;
  }
  if (box[2] > box[0] && box[3] > box[1]) {
    draw_shape(t, gu, w, NWM_OP_FILL, box[0], box[1], box[2] - box[0],
               box[3] - box[1], gu->brush_rgb);
    draw_shape(t, gu, w, NWM_OP_FRAME, box[0], box[1], box[2] - box[0],
               box[3] - box[1], gu->pen_rgb);
  }
  f->rax = 1u;
}

static void api_ellipse(trap_frame_t *f) {
  task_t      *t = NULL;
  win32_gui_t *gu = NULL;
  win32_wnd_t *w = draw_target(f, &t, &gu);
  INT32        box[4];
  INT32        cx, cy, rx, ry;

  if (w == NULL || shape_box(f, t, box) != 0) {
    f->rax = 0u;
    return;
  }
  if (box[2] <= box[0] || box[3] <= box[1]) {
    f->rax = 1u;
    return;
  }
  cx = (box[0] + box[2]) / 2;
  cy = (box[1] + box[3]) / 2;
  rx = (box[2] - box[0]) / 2;
  ry = (box[3] - box[1]) / 2;
  draw_shape(t, gu, w, NWM_OP_ELLIPSE_FILL, cx, cy, rx, ry, gu->brush_rgb);
  draw_shape(t, gu, w, NWM_OP_ELLIPSE, cx, cy, rx, ry, gu->pen_rgb);
  f->rax = 1u;
}

static void api_set_pixel(trap_frame_t *f) {
  task_t      *t = NULL;
  win32_gui_t *gu = NULL;
  win32_wnd_t *w = draw_target(f, &t, &gu);
  UINT32       rgb;

  if (w == NULL) {
    f->rax = 0u;
    return;
  }
  rgb = colorref_rgb(f->r8 & 0xFFFFFFu);
  draw_shape(t, gu, w, NWM_OP_FILL, (INT16)f->rdx, (INT16)(UINT16)(f->r9 & 0xFFFFu),
             1, 1, rgb);
  f->rax = f->r8 & 0xFFFFFFu;
}

static void api_pat_blt(trap_frame_t *f) {
  task_t      *t = NULL;
  win32_gui_t *gu = NULL;
  win32_wnd_t *w = draw_target(f, &t, &gu);
  INT32        x = (INT16)f->rdx;
  INT32        y = (INT16)f->r8;
  UINT64       rop = 0;

  if (w == NULL || stack_arg(f, t, 6u, &rop) != 0) {
    f->rax = 0u;
    return;
  }
  {
    UINT32 width = (UINT32)(f->r9 & 0xFFFFu);
    UINT64 height = 0;

    if (stack_arg(f, t, 5u, &height) != 0) {
      f->rax = 0u;
      return;
    }
    switch ((UINT32)rop) {
    case 0x00F00021u: /* PATCOPY: lay the selected brush down */
      if ((gu->brush_rgb & 0xFFFFFFFFu) != 0u) {
        draw_shape(t, gu, w, NWM_OP_FILL, x, y, (INT32)width,
                   (INT32)(UINT16)(height & 0xFFFFu), gu->brush_rgb);
      }
      break;
    case 0x00FF0062u: /* WHITENESS */
      draw_shape(t, gu, w, NWM_OP_FILL, x, y, (INT32)width,
                 (INT32)(UINT16)(height & 0xFFFFu), 0x00FFFFFFu);
      break;
    case 0x00000042u: /* BLACKNESS */
      draw_shape(t, gu, w, NWM_OP_FILL, x, y, (INT32)width,
                 (INT32)(UINT16)(height & 0xFFFFu), 0x00000000u);
      break;
    default:
      /* Any other raster op would silently paint the wrong pixels, so it is
       * refused instead of approximated. */
      t->win32_last_error = WIN32_ERROR_INVALID_PARAM;
      f->rax = 0u;
      return;
    }
  }
  f->rax = 1u;
}

/* A pen is the one GDI object with a width, so it gets a slot in a table
 * and an opaque handle that indexes it. */
static void api_create_pen(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 1) : NULL;
  UINT32       i;

  if (gu == NULL) {
    f->rax = 0u;
    return;
  }
  for (i = 0; i < WIN32_GUI_PENS; i++) {
    if (gu->pen_h[i] == 0u) {
      gu->pen_h[i] = 0xFD000000u | (i + 1u);
      gu->pen_c[i] = colorref_rgb(f->r8 & 0xFFFFFFu);
      gu->pen_w[i] = (UINT32)f->rdx & 0xFFu;
      f->rax = gu->pen_h[i];
      return;
    }
  }
  f->rax = 0u;
}

static void api_select_object(trap_frame_t *f) {
  task_t      *t = NULL;
  win32_gui_t *gu = NULL;
  win32_wnd_t *w = draw_target(f, &t, &gu);
  UINT32       obj = (UINT32)f->rdx;

  if (w == NULL) {
    f->rax = 0u;
    return;
  }
  if ((obj & 0xFF000000u) == 0xFD000000u) {
    UINT32 i = (obj & 0xFFu);
    if (i == 0u || i > WIN32_GUI_PENS || gu->pen_h[i - 1u] != obj) {
      f->rax = 0u;
      return;
    }
    gu->pen_rgb = gu->pen_c[i - 1u];
    gu->pen_width = (gu->pen_w[i - 1u] > 0u) ? gu->pen_w[i - 1u] : 1u;
    f->rax = (UINT64)obj;
    return;
  }
  if ((obj & 0xFF000000u) == 0xFF000000u) {
    gu->brush_rgb = colorref_rgb(obj & 0xFFFFFFu);
    f->rax = (UINT64)obj;
    return;
  }
  if (obj == 0u) {
    /* HANDLE 0 is the hollow brush: interior left untouched. */
    gu->brush_rgb = 0u;
    f->rax = 1u;
    return;
  }
  f->rax = 0u;
}

static void api_delete_object(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  UINT32       obj = (UINT32)f->rdi;

  if (gu == NULL) {
    f->rax = 0u;
    return;
  }
  if ((obj & 0xFF000000u) == 0xFD000000u) {
    UINT32 i = (obj & 0xFFu);
    if (i == 0u || i > WIN32_GUI_PENS || gu->pen_h[i - 1u] != obj) {
      f->rax = 0u;
      return;
    }
    gu->pen_h[i - 1u] = 0u;
    f->rax = 1u;
    return;
  }
  /* Brushes and stock objects carry no state, so deleting one is a
   * no-op that succeeds - which is what Windows does for stock handles. */
  f->rax = 1u;
}

static void api_post_quit_message(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 1) : NULL;

  if (gu == NULL) {
    return;
  }
  gu->quit_code = (UINT32)f->rdi;
  gu->quit_pending = 1u;
}

static void api_update_window(trap_frame_t *f) {
  api_touch_window(f);
}

static void api_set_window_text(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);
  char         text[NWM_TITLE_MAX];
  win32_child_t *k;

  /* A control's caption is its text, so SetWindowTextA on a BUTTON or a
   * STATIC lands in the control's own buffer and the parent repaints. */
  k = (w == NULL) ? gui_child(gu, (UINT32)f->rdi) : NULL;
  if (k != NULL) {
    char ctext[WIN32_CHILD_TEXT_MAX];

    if (read_user_str(t->cr3, f->rdx, ctext, sizeof(ctext)) != 0) {
      f->rax = 0u;
      return;
    }
    copy_text(k->text, sizeof(k->text), ctext);
    /* An edit keeps its insertion point inside the new string; Windows puts
     * the caret at the end when the text is replaced wholesale. */
    k->ins = 0u;
    while (k->ins + 1u < WIN32_CHILD_TEXT_MAX && k->text[k->ins] != '\0') {
      k->ins++;
    }
    {
      win32_wnd_t *pw = gui_window(gu, k->parent);

      if (pw != NULL) {
        pw->dirty = 1u;
      }
    }
    f->rax = 1u;
    return;
  }
  if (w == NULL || read_user_str(t->cr3, f->rdx, text, sizeof(text)) != 0) {
    f->rax = 0u;
    return;
  }
  copy_text(w->title, NWM_TITLE_MAX, text);
  (void)nwm_owner_title(t->pid, w->win, w->title);
  f->rax = 1u;
}

/* MoveWindow(hwnd, x, y, nWidth, nHeight, repaint). Windows sizes here are
 * the frame, title bar included, exactly what nwm_owner_create expects - so
 * the client area a program then sees shrinks by the frame, as it does on
 * Windows. The WM clamps a rectangle back onto the screen, which is why
 * GetWindowRect reports the placed rectangle rather than what was asked for. */
static void api_move_window(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);
  UINT64       h64 = 0;
  INT32        cx, cy, cw, ch;

  if (w == NULL || stack_arg(f, t, 5u, &h64) != 0) {
    f->rax = 0u;
    return;
  }
  cx = (INT32)f->rdx;
  cy = (INT32)f->r8;
  cw = (INT32)f->r9;
  ch = (INT32)h64;
  if (cw <= 0 || ch <= 0) {
    f->rax = 0u;
    return;
  }
  if (nwm_owner_move(t->pid, w->win, cx, cy) != NWM_OK ||
      nwm_owner_resize(t->pid, w->win, cw, ch) != NWM_OK) {
    f->rax = 0u;
    return;
  }
  w->x = cx;
  w->y = cy;
  w->w = cw - 2;
  w->h = ch - (INT32)NWM_TITLE_H - 1;
  if (w->w < 1) {
    w->w = 1;
  }
  if (w->h < 1) {
    w->h = 1;
  }
  w->dirty = 1u;
  f->rax = 1u;
}

/* SetFocus(hwnd) hands the keyboard to that window: the WM raises it and
 * routes key events to it, and the program gets WM_KILLFOCUS on the window
 * that had it before. */
static void api_set_focus(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);
  UINT32       old;

  if (w == NULL) {
    f->rax = 0u;
    return;
  }
  old = gu->focus_hwnd;
  if (nwm_owner_focus(t->pid, w->win) != 0) {
    f->rax = 0u;
    return;
  }
  gu->focus_hwnd = w->hwnd;
  if (old != 0u && old != w->hwnd) {
    gui_push(gu, old, WM_KILLFOCUS, w->hwnd, 0);
  }
  gui_push(gu, w->hwnd, WM_SETFOCUS, old, 0);
  f->rax = w->hwnd;
}

static void api_get_focus(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w;

  if (gu == NULL || gu->focus_hwnd == 0u) {
    f->rax = 0u;
    return;
  }
  w = gui_window(gu, gu->focus_hwnd);
  f->rax = (w != NULL) ? w->hwnd : 0u;
}

/* ---- ws2_32: the socket surface ---------------------------------------- */

/* The kernel owns a TCP engine (net_tcp.c) with a resolver (net_dns.c) and
 * DHCP behind it, but that engine is *one* connection with no descriptor
 * layer over it. This block adds the descriptor layer: a socket handle is a
 * slot in a small table, connect drives net_tcp_open and waits for the
 * handshake, send goes through net_tcp_send, recv drains the engine's
 * receive buffer, closesocket frees the engine.
 *
 * The honest boundary is the engine's, not the API's: only one socket can
 * be connected at a time, so a second live connect answers WSAENOBUFS
 * instead of pretending a connection exists. bind/listen/accept and
 * select/ioctlsocket need a listening path the engine does not have, so
 * they answer WSAEOPNOTSUPP; a program takes its error path, and the
 * document says so. */
#define WIN32_SOCK_BASE    0x26000000u
#define WIN32_MAX_SOCKETS  4u

#define WSAENETDOWN       10050u
#define WSAENOTSOCK       10038u
#define WSAHOST_NOT_FOUND 11001u
#define WSAEWOULDBLOCK    10035u
#define WSAENOTCONN       10057u
#define WSAETIMEDOUT      10060u
#define WSAEAFNOSUPPORT   10047u
#define WSAEPROTOTYPE     10041u
#define WSAEOPNOTSUPP     10045u
#define WSAENOBUFS        10055u
#define WSAEISCONN        10056u
#define WSAEINVAL         10022u

/* AF_INET is 2, SOCK_STREAM is 1 on Windows. */
#define WSA_AF_INET   2u
#define WSA_SOCK_STREAM 1u

typedef struct {
  UINT8  used;
  UINT8  connected;
  UINT64 owner; /* the pid the socket was handed to */
  UINT32 ip;    /* host order */
  UINT16 port;
} win32_sock_t;

static win32_sock_t g_sock[WIN32_MAX_SOCKETS];

/* WSADATA is 2 + 2 + 257 + 129 + 2 + 2 + 8 = 402 bytes; the padding to the
 * vendor pointer rounds the struct to 408 on x64. */
#define WSA_DATA_LEN 408u

/* inet_ntoa answers a pointer, so the text has to live somewhere the
 * program can read. The TEB pages already carry the layer's scratch space
 * (TLS slots end at +0x1680, the syscall scratch word sits there); the
 * tail of the second page, +0x1700, is reserved for this 16-byte buffer. */
#define WIN32_INET_NTOA_OFF 0x1700u

static void wsa_fail(task_t *t, UINT32 code) {
  if (t != NULL) {
    t->win32_last_error = code;
  }
}

static void api_wsa_startup(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT8   d[WSA_DATA_LEN];
  UINT16  want = (UINT16)f->rdi;
  UINT16  ver;
  UINT16  high = 0x0202u;

  if (t == NULL) {
    f->rax = WSAENETDOWN;
    return;
  }
  ver = (want >= 0x0202u) ? 0x0202u : want;
  if (ver < 0x0101u) {
    ver = 0x0101u;
  }
  memset(d, 0, sizeof(d));
  memcpy(d + 0, &ver, 2);   /* wVersion */
  memcpy(d + 2, &high, 2);  /* wHighVersion */
  copy_text((char *)d + 4, 257, "Novus ws2_32");
  copy_text((char *)d + 261, 129, "one TCP connection, no listening");
  /* iMaxSockets 1 is the truth: the engine behind the descriptor table is a
   * single connection, so a program that asks for more learns it here. */
  d[390] = 1;
  d[391] = 0;
  if (f->rdx != 0u && user_copy(t->cr3, f->rdx, d, sizeof(d), 1) != 0) {
    f->rax = WSAENETDOWN;
    return;
  }
  t->win32_last_error = 0u;
  f->rax = 0u;
}

static void api_wsa_cleanup(trap_frame_t *f) {
  wsa_fail(sched_current(), 0u);
  f->rax = 0u;
}

static void api_wsa_get_last_error(trap_frame_t *f) {
  task_t *t = sched_current();

  f->rax = (t != NULL) ? (UINT64)t->win32_last_error : 0u;
}

static void api_wsa_set_last_error(trap_frame_t *f) {
  wsa_fail(sched_current(), (UINT32)f->rdi);
  f->rax = 0u;
}

/* Every transport call lands here: the shape of the answer follows what
 * Windows returns on failure, so a caller's error handling still works. */
static void api_socket_fail(trap_frame_t *f, UINT32 code, UINT64 value) {
  wsa_fail(sched_current(), code);
  f->rax = value;
}

/* A socket handle is the base ORed with its slot, so a stale handle from a
 * neighbour process cannot name a live slot without passing the owner check. */
static win32_sock_t *sock_get(task_t *t, UINT64 h) {
  UINT32 i;

  if (t == NULL || (h & 0xFFFFFF00u) != WIN32_SOCK_BASE || h == (UINT64)-1) {
    return NULL;
  }
  i = (UINT32)(h & 0xFFu);
  if (i >= WIN32_MAX_SOCKETS || !g_sock[i].used ||
      g_sock[i].owner != t->pid) {
    return NULL;
  }
  return &g_sock[i];
}

static UINT16 be16(UINT16 v) { return (UINT16)((v >> 8) | (v << 8)); }

static UINT32 be32(UINT32 v) {
  return ((v & 0xFFu) << 24) | ((v & 0xFF00u) << 8) |
         ((v >> 8) & 0xFF00u) | ((v >> 24) & 0xFFu);
}

/* socket(af, type, proto). AF_INET + SOCK_STREAM is the one family the
 * engine speaks; anything else is refused with the code Windows uses, so a
 * program does not get a handle it cannot use. */
static void api_socket(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32  i;

  if (t == NULL) {
    api_socket_fail(f, WSAENETDOWN, (UINT64)-1);
    return;
  }
  if ((UINT32)f->rdi != WSA_AF_INET) {
    api_socket_fail(f, WSAEAFNOSUPPORT, (UINT64)-1);
    return;
  }
  if ((UINT32)f->rdx != WSA_SOCK_STREAM) {
    api_socket_fail(f, WSAEPROTOTYPE, (UINT64)-1);
    return;
  }
  for (i = 0; i < WIN32_MAX_SOCKETS; i++) {
    if (!g_sock[i].used) {
      g_sock[i].used = 1u;
      g_sock[i].connected = 0u;
      g_sock[i].owner = t->pid;
      g_sock[i].ip = 0u;
      g_sock[i].port = 0u;
      t->win32_last_error = 0u;
      f->rax = (UINT64)(WIN32_SOCK_BASE | i);
      return;
    }
  }
  api_socket_fail(f, WSAENOBUFS, (UINT64)-1);
}

/* connect(s, name, namelen): sockaddr_in is 16 bytes, port and address in
 * network order. The engine reports "no link" by refusing to open, which is
 * the only honest answer while no device is up; a handshake that never
 * completes is a timeout. */
static void api_connect(trap_frame_t *f) {
  task_t       *t = sched_current();
  win32_sock_t *s = sock_get(t, f->rdi);
  UINT8         sa[16];
  UINT32        i;
  int           rc;

  if (s == NULL) {
    api_socket_fail(f, WSAENOTSOCK, (UINT64)-1);
    return;
  }
  if (f->r8 < 16u || user_copy(t->cr3, f->rdx, sa, sizeof(sa), 0) != 0) {
    api_socket_fail(f, WSAEINVAL, (UINT64)-1);
    return;
  }
  {
    UINT16 fam;
    UINT16 port;
    UINT32 addr;

    memcpy(&fam, sa, 2);
    memcpy(&port, sa + 2, 2);
    memcpy(&addr, sa + 4, 4);
    if (fam != WSA_AF_INET) {
      api_socket_fail(f, WSAEAFNOSUPPORT, (UINT64)-1);
      return;
    }
    port = be16(port);
    addr = be32(addr);
    if (s->connected != 0u) {
      api_socket_fail(f, WSAEISCONN, (UINT64)-1);
      return;
    }
    /* One engine, one connection: a second live socket is refused rather
     * than handed a share of a connection it would corrupt. */
    for (i = 0; i < WIN32_MAX_SOCKETS; i++) {
      if (g_sock[i].used && g_sock[i].connected != 0u && &g_sock[i] != s) {
        api_socket_fail(f, WSAENOBUFS, (UINT64)-1);
        return;
      }
    }
    rc = net_tcp_open(addr, port, 0, 0);
    if (rc != 0) {
      api_socket_fail(f, WSAENETDOWN, (UINT64)-1);
      return;
    }
    s->ip = addr;
    s->port = port;
    /* Bounded wait: the engine ticks from the scheduler, so parking the
     * caller lets the handshake progress. 80 x 50 ms is the same budget the
     * engine gives its own retries. */
    for (i = 0; i < 80u; i++) {
      if (net_tcp_phase() == NET_TCP_OPEN) {
        break;
      }
      if (net_tcp_phase() == NET_TCP_FAIL || net_tcp_phase() == NET_TCP_IDLE) {
        break;
      }
      sched_park(WIN32_SLEEP_PORT, 5);
    }
    if (net_tcp_phase() == NET_TCP_OPEN) {
      s->connected = 1u;
      t->win32_last_error = 0u;
      f->rax = 0u;
      return;
    }
    net_tcp_close();
    s->connected = 0u;
    api_socket_fail(f, WSAETIMEDOUT, (UINT64)-1);
  }
}

/* send(s, buf, len, flags): the engine segments internally, but the user
 * buffer is copied in windows so a long write never needs a kernel buffer
 * of the caller's size. */
static void api_send(trap_frame_t *f) {
  task_t       *t = sched_current();
  win32_sock_t *s = sock_get(t, f->rdi);
  UINT8         chunk[256];
  UINT64        off = 0u;
  UINT32        len = (UINT32)f->r8;

  if (s == NULL) {
    api_socket_fail(f, WSAENOTSOCK, (UINT64)-1);
    return;
  }
  if (s->connected == 0u) {
    api_socket_fail(f, WSAENOTCONN, (UINT64)-1);
    return;
  }
  if ((UINT32)f->r9 != 0u) {
    api_socket_fail(f, WSAEOPNOTSUPP, (UINT64)-1);
    return;
  }
  while (off < (UINT64)len) {
    UINT32 take = len - (UINT32)off;

    if (take > sizeof(chunk)) {
      take = (UINT32)sizeof(chunk);
    }
    if (user_copy(t->cr3, f->rdx + off, chunk, take, 0) != 0) {
      api_socket_fail(f, WSAEINVAL, (UINT64)-1);
      return;
    }
    if (net_tcp_send(chunk, take) != 0) {
      s->connected = 0u;
      api_socket_fail(f, WSAENOTCONN, (UINT64)-1);
      return;
    }
    off += take;
  }
  t->win32_last_error = 0u;
  f->rax = (UINT64)len;
}

/* recv(s, buf, len, flags): blocking is reported the way a non-blocking
 * socket reports it, because the layer cannot sleep a task inside a syscall
 * that is already parked. A caller that wants to wait loops on WSAEWOULDBLOCK,
 * which is what a Winsock program with FIONBIO already does. */
static void api_recv(trap_frame_t *f) {
  task_t       *t = sched_current();
  win32_sock_t *s = sock_get(t, f->rdi);
  UINT32        avail;
  UINT32        n;

  if (s == NULL) {
    api_socket_fail(f, WSAENOTSOCK, (UINT64)-1);
    return;
  }
  if (s->connected == 0u) {
    api_socket_fail(f, WSAENOTCONN, (UINT64)-1);
    return;
  }
  avail = net_tcp_rx_len();
  if (avail == 0u) {
    if (net_tcp_phase() == NET_TCP_CLOSED || net_tcp_phase() == NET_TCP_FAIL) {
      t->win32_last_error = 0u;
      f->rax = 0u; /* orderly shutdown: zero bytes, like Windows */
      return;
    }
    api_socket_fail(f, WSAEWOULDBLOCK, (UINT64)-1);
    return;
  }
  n = (UINT32)f->r8;
  if (n > avail) {
    n = avail;
  }
  if (n > 256u) {
    n = 256u;
  }
  if (user_copy(t->cr3, f->rdx, (void *)net_tcp_rx_data(), n, 1) != 0) {
    api_socket_fail(f, WSAEINVAL, (UINT64)-1);
    return;
  }
  net_tcp_consume(n);
  t->win32_last_error = 0u;
  f->rax = (UINT64)n;
}

static void api_closesocket(trap_frame_t *f) {
  task_t       *t = sched_current();
  win32_sock_t *s = sock_get(t, f->rdi);

  if (s == NULL) {
    api_socket_fail(f, WSAENOTSOCK, (UINT64)-1);
    return;
  }
  if (s->connected != 0u) {
    net_tcp_close();
    s->connected = 0u;
  }
  s->used = 0u;
  s->owner = 0u;
  t->win32_last_error = 0u;
  f->rax = 0u;
}

/* The calls the engine cannot honestly serve yet. */
static void api_socket_unsupported(trap_frame_t *f) {
  api_socket_fail(f, WSAEOPNOTSUPP, (UINT64)-1);
}

static void api_gethostbyname(trap_frame_t *f) {
  api_socket_fail(f, WSAHOST_NOT_FOUND, 0u);
}

static void api_getaddrinfo(trap_frame_t *f) {
  /* EAI_FAIL is a negative int; returning it as x64 -4 keeps the caller's
   * "nonzero means failure" test working. */
  wsa_fail(sched_current(), 0u);
  f->rax = (UINT64)(INT64)-4;
}

static void api_freeaddrinfo(trap_frame_t *f) {
  f->rax = 0u;
}

/* ---- the version the layer reports ------------------------------------- */

/* Installers and older programs branch on the Windows version they are told
 * they are running on. The default is the generation this layer behaves
 * like; a compatibility mode is a pair of registry values under
 * HKLM\Software\Novus\Compat:
 *   WinVersion  SZ     "6.1"  (Windows 7), "5.1" (XP), "5.0" (2000), "4.0"
 *   WinBuild    DWORD  7601
 * Reading them here means a program sets the mode with RegSetValueExA, the
 * same way a user sets a compatibility tab on Windows. */
#define WIN32_COMPAT_KEY "HKLM\\Software\\Novus\\Compat"
#define WIN32_DEFAULT_MAJOR 10u
#define WIN32_DEFAULT_MINOR 0u
#define WIN32_DEFAULT_BUILD 22631u

static void compat_version(UINT32 *maj, UINT32 *min, UINT32 *build) {
  win32_reg_entry_t *e;

  *maj = WIN32_DEFAULT_MAJOR;
  *min = WIN32_DEFAULT_MINOR;
  *build = WIN32_DEFAULT_BUILD;
  e = reg_find(WIN32_COMPAT_KEY, "WinVersion");
  if (e != 0 && e->type == WIN32_REG_SZ && e->len >= 3u) {
    UINT32 m = 0u;
    UINT32 n = 0u;
    UINT32 i = 0u;

    while (i < e->len && e->data[i] >= '0' && e->data[i] <= '9') {
      m = m * 10u + (UINT32)(e->data[i] - '0');
      i++;
    }
    if (i < e->len && e->data[i] == '.') {
      i++;
      while (i < e->len && e->data[i] >= '0' && e->data[i] <= '9') {
        n = n * 10u + (UINT32)(e->data[i] - '0');
        i++;
      }
      *maj = m;
      *min = n;
    }
  }
  e = reg_find(WIN32_COMPAT_KEY, "WinBuild");
  if (e != 0 && e->type == WIN32_REG_DWORD && e->len >= 4u) {
    *build = (UINT32)e->data[0] | ((UINT32)e->data[1] << 8) |
             ((UINT32)e->data[2] << 16) | ((UINT32)e->data[3] << 24);
  }
}

/* OSVERSIONINFOA: 4 + 4 + 4 + 4 + 4 + 128 = 148 bytes. */
#define WIN32_OSVERSIONINFO_LEN 148u

/* GetVersion packs the Windows way for NT: major in the low word, minor in
 * the high word (the build number has its own call). Programs that compare
 * words rather than call GetVersionExA get the same answer. */
static void api_get_version(trap_frame_t *f) {
  UINT32 maj, min, build;

  compat_version(&maj, &min, &build);
  (void)build;
  f->rax = (UINT64)(UINT32)((maj & 0xFFFFu) | ((min & 0xFFFFu) << 16));
}

static void api_get_version_ex(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT8   vi[WIN32_OSVERSIONINFO_LEN];
  UINT32  want;
  UINT32  size;
  UINT32  maj, min, build;

  if (t == 0) {
    f->rax = 0u;
    return;
  }
  if (user_copy(t->cr3, f->rdi, vi, 4u, 0) != 0) {
    f->rax = 0u;
    return;
  }
  want = (UINT32)vi[0] | ((UINT32)vi[1] << 8) | ((UINT32)vi[2] << 16) |
         ((UINT32)vi[3] << 24);
  /* Windows refuses a struct smaller than the fields it has to fill, so a
   * caller that passed nothing useful gets zero and no garbage written. */
  if (want < 20u) {
    f->rax = 0u;
    return;
  }
  /* A program asking for more than plain OSVERSIONINFOA (the EX struct) gets
   * the same leading fields and its own size echoed back. Its destination
   * only ever has sizeof here, because everything past platform id is zero. */
  size = (want > WIN32_OSVERSIONINFO_LEN) ? WIN32_OSVERSIONINFO_LEN : want;
  memset(vi, 0, sizeof(vi));
  compat_version(&maj, &min, &build);
  vi[0] = (UINT8)(want & 0xFFu);
  vi[1] = (UINT8)((want >> 8) & 0xFFu);
  vi[2] = (UINT8)((want >> 16) & 0xFFu);
  vi[3] = (UINT8)((want >> 24) & 0xFFu);
  /* The four fields are DWORDs: major at 4, minor at 8, build at 12,
   * platform at 16, then the CSD string. Writing them as words put the build
   * number into the minor field and the platform id into the build field,
   * which every caller reads. */
  vi[4] = (UINT8)(maj & 0xFFu);
  vi[5] = (UINT8)((maj >> 8) & 0xFFu);
  vi[6] = (UINT8)((maj >> 16) & 0xFFu);
  vi[7] = (UINT8)((maj >> 24) & 0xFFu);
  vi[8] = (UINT8)(min & 0xFFu);
  vi[9] = (UINT8)((min >> 8) & 0xFFu);
  vi[10] = (UINT8)((min >> 16) & 0xFFu);
  vi[11] = (UINT8)((min >> 24) & 0xFFu);
  vi[12] = (UINT8)(build & 0xFFu);
  vi[13] = (UINT8)((build >> 8) & 0xFFu);
  vi[14] = (UINT8)((build >> 16) & 0xFFu);
  vi[15] = (UINT8)((build >> 24) & 0xFFu);
  vi[16] = 2u; /* VER_PLATFORM_WIN32_NT */
  if (user_copy(t->cr3, f->rdi, vi, size, 1) != 0) {
    f->rax = 0u;
    return;
  }
  f->rax = 1u;
}

/* IsWow64Process: false. The layer runs 64-bit images only, so a program is
 * not a 32-bit one under a 64-bit Windows - there is no WOW to report. */
static void api_is_wow64(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32  zero = 0u;

  /* Second argument, so RDX: the thunk moved RDI to RCX for arg one. */
  if (t == 0 || f->rdx == 0u) {
    f->rax = 0u;
    return;
  }
  if (user_copy(t->cr3, f->rdx, &zero, 4u, 1) != 0) {
    f->rax = 0u;
    return;
  }
  f->rax = 1u;
}

/* GetCurrentProcess: the pseudo handle Windows hands out for the process
 * itself, -1. It is not a real handle the layer owns, and no API here
 * dereferences it. */
static void api_get_current_process(trap_frame_t *f) {
  f->rax = ~(UINT64)0u;
}

/* GetDlgItem(parent, id): a program names its controls by the id it passed * to CreateWindowExA, and this layer hands out the index as the id, so the
 * lookup is the index. */
static void api_get_dlg_item(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  UINT32       i = ((UINT32)f->rdx & 0xFFFFu);

  if (gu == NULL || i == 0u || i > WIN32_GUI_MAX_CHILDREN) {
    f->rax = 0u;
    return;
  }
  i--;
  if (!gu->kid[i].used || gu->kid[i].parent != (UINT32)f->rdi) {
    f->rax = 0u;
    return;
  }
  f->rax = (UINT64)gu->kid[i].hwnd;
}

static void inet_ntoa_text(UINT32 v, char *out) {
  UINT32 i;
  UINT32 n = 0;

  for (i = 0; i < 4u; i++) {
    char   tmp[4];
    UINT32 k = 0;
    UINT32 b = (v >> (i * 8u)) & 0xFFu;

    if (b == 0u) {
      tmp[k++] = '0';
    }
    while (b > 0u) {
      tmp[k++] = (char)('0' + (b % 10u));
      b /= 10u;
    }
    while (k > 0u) {
      out[n++] = tmp[--k];
    }
    if (i < 3u) {
      out[n++] = '.';
    }
  }
  out[n] = '\0';
}

static UINT32 inet_addr_value(const char *s) {
  UINT32      parts[4];
  UINT32      i;
  const char *p = s;

  for (i = 0; i < 4u; i++) {
    UINT32 x = 0;
    UINT32 digits = 0;

    while (*p >= '0' && *p <= '9') {
      x = x * 10u + (UINT32)(*p - '0');
      if (x > 255u) {
        return 0xFFFFFFFFu;
      }
      p++;
      digits++;
    }
    if (digits == 0u || digits > 3u) {
      return 0xFFFFFFFFu;
    }
    parts[i] = x;
    if (i < 3u) {
      if (*p != '.') {
        return 0xFFFFFFFFu;
      }
      p++;
    }
  }
  if (*p != '\0') {
    return 0xFFFFFFFFu;
  }
  return parts[0] | (parts[1] << 8) | (parts[2] << 16) | (parts[3] << 24);
}

static void api_inet_addr(trap_frame_t *f) {
  task_t *t = sched_current();
  char    s[32];

  if (t == NULL || read_user_str(t->cr3, f->rdi, s, sizeof(s)) != 0) {
    f->rax = 0xFFFFFFFFu; /* INADDR_NONE */
    return;
  }
  f->rax = (UINT64)inet_addr_value(s);
}

static void api_inet_ntoa(trap_frame_t *f) {
  task_t *t = sched_current();
  char    s[16];
  UINT64  dst;

  if (t == NULL || t->teb_va == 0u) {
    f->rax = 0u;
    return;
  }
  inet_ntoa_text((UINT32)f->rdi, s);
  dst = t->teb_va + WIN32_INET_NTOA_OFF;
  if (user_copy(t->cr3, dst, s, sizeof(s), 1) != 0) {
    f->rax = 0u;
    return;
  }
  f->rax = dst;
}

static void api_get_window_text(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);
  win32_child_t *k = gui_child(gu, (UINT32)f->rdi);
  UINT32       i;
  UINT64       bytes;
  UINT32       cap;
  const char  *src;

  if ((w == NULL && k == NULL) || f->rdx == 0u) {
    f->rax = 0u;
    return;
  }
  if (k != NULL) {
    src = k->text;
    cap = WIN32_CHILD_TEXT_MAX;
  } else {
    src = w->title;
    cap = NWM_TITLE_MAX;
  }
  bytes = f->r8 & 0xFFFFu;
  for (i = 0; i < cap && i + 1u < bytes; i++) {
    if (src[i] == '\0') {
      break;
    }
  }
  if (i != 0u && user_copy(t->cr3, f->rdx, (void *)src, i, 1) != 0) {
    f->rax = 0u;
    return;
  }
  f->rax = i;
}

/* ---- seventh block: posting, timers, coordinates, the pointer --------- */

static void api_post_message(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);

  /* PostMessageA(hwnd, msg, wParam, lParam): the message joins this process'
   * queue and the call returns before it is handled, as on Windows. */
  if (w == NULL) {
    f->rax = 0u;
    return;
  }
  gui_push(gu, w->hwnd, (UINT32)f->rdx, f->r8, f->r9);
  f->rax = 1u;
}

static void api_send_message(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);

  /* A synchronous cross-window call needs the window procedure to run in the
   * caller's frame, and this layer dispatches procedures from the owning
   * program's own loop. The honest answer is therefore that SendMessageA is
   * delivered asynchronously and returns 0; a program that inspects a return
   * value from it has to be told so rather than quietly given a wrong one. */
  if (w == NULL) {
    f->rax = 0u;
    return;
  }
  gui_push(gu, w->hwnd, (UINT32)f->rdx, f->r8, f->r9);
  f->rax = 0u;
}

static void api_set_timer(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);
  UINT32       id = (UINT32)f->rdx;
  UINT32       ms;
  UINT32       i;

  if (gu == NULL || w == NULL) {
    f->rax = 0u;
    return;
  }
  /* SetTimer(hwnd, id, ms, proc). A TIMERPROC would have to be called back
   * into user mode from the tick path, which this layer cannot do yet; a
   * program asking for one gets 0 and ERROR_INVALID_PARAMETER instead of a
   * timer that never fires. */
  if (f->r9 != 0u) {
    t->win32_last_error = WIN32_ERROR_INVALID_PARAM;
    f->rax = 0u;
    return;
  }
  ms = (UINT32)f->r8;
  if (ms < 10u) {
    ms = 10u; /* one tick: a zero millisecond timer is a spin, not a timer */
  }
  for (i = 0; i < WIN32_GUI_TIMERS; i++) {
    if (gu->tmr_used[i] != 0u && gu->tmr_hwnd[i] == w->hwnd &&
        (id == 0u || gu->tmr_id[i] == id)) {
      gu->tmr_period[i] = ms;
      gu->tmr_next[i] = (UINT64)sched_ticks() * 10u + ms;
      f->rax = gu->tmr_id[i];
      return;
    }
  }
  for (i = 0; i < WIN32_GUI_TIMERS; i++) {
    if (gu->tmr_used[i] == 0u) {
      break;
    }
  }
  if (i == WIN32_GUI_TIMERS) {
    t->win32_last_error = WIN32_ERROR_INVALID_PARAM; /* table full */
    f->rax = 0u;
    return;
  }
  if (id == 0u) {
    if (gu->next_timer_id == 0u) {
      gu->next_timer_id = 1u;
    }
    id = gu->next_timer_id++;
  }
  gu->tmr_used[i] = 1u;
  gu->tmr_hwnd[i] = w->hwnd;
  gu->tmr_id[i] = id;
  gu->tmr_period[i] = ms;
  gu->tmr_next[i] = (UINT64)sched_ticks() * 10u + ms;
  f->rax = id;
}

static void api_kill_timer(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  UINT32       i;

  if (gu == NULL) {
    f->rax = 0u;
    return;
  }
  for (i = 0; i < WIN32_GUI_TIMERS; i++) {
    if (gu->tmr_used[i] != 0u && gu->tmr_hwnd[i] == (UINT32)f->rdi &&
        gu->tmr_id[i] == (UINT32)f->rdx) {
      gu->tmr_used[i] = 0u;
      f->rax = 1u;
      return;
    }
  }
  f->rax = 0u;
}

static void api_get_window_rect(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);
  INT32        r[4];
  INT32        rx;
  INT32        ry;
  INT32        rw;
  INT32        rh;

  if (w == NULL || f->rdx == 0u) {
    f->rax = 0u;
    return;
  }
  /* The frame the compositor draws around the client: one pixel of border,
   * then the caption. The rectangle itself is asked from the WM because a
   * window that was clamped to stay on screen does not sit where the caller
   * asked for, and reporting the request instead of the placement would
   * make ClientToScreen disagree with the pixels on screen. */
  rx = w->x;
  ry = w->y;
  rw = w->w + 2 * WIN32_FRAME_BORDER;
  rh = w->h + WIN32_FRAME_CAPTION + WIN32_FRAME_BORDER;
  if (nwm_owner_rect(w->win, &rx, &ry, &rw, &rh) != NWM_OK) {
    return; /* the window is gone; the caller gets no rect */
  }
  r[0] = rx;
  r[1] = ry;
  r[2] = rx + rw;
  r[3] = ry + rh;
  (void)user_copy(t->cr3, f->rdx, r, sizeof(r), 1);
  f->rax = 1u;
}

static void api_client_to_screen(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);
  INT32        pt[2];

  if (w == NULL || f->rdx == 0u ||
      user_copy(t->cr3, f->rdx, pt, sizeof(pt), 0) != 0) {
    f->rax = 0u;
    return;
  }
  /* client_rect() in the WM: one pixel of border on the left, the caption
   * above, nothing extra at the top edge. */
  pt[0] += w->x + WIN32_FRAME_BORDER;
  pt[1] += w->y + WIN32_FRAME_CAPTION;
  (void)user_copy(t->cr3, f->rdx, pt, sizeof(pt), 1);
  f->rax = 1u;
}

static void api_screen_to_client(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);
  INT32        pt[2];

  if (w == NULL || f->rdx == 0u ||
      user_copy(t->cr3, f->rdx, pt, sizeof(pt), 0) != 0) {
    f->rax = 0u;
    return;
  }
  pt[0] -= w->x + WIN32_FRAME_BORDER;
  pt[1] -= w->y + WIN32_FRAME_CAPTION;
  (void)user_copy(t->cr3, f->rdx, pt, sizeof(pt), 1);
  f->rax = 1u;
}

static void api_get_cursor_pos(trap_frame_t *f) {
  task_t *t = sched_current();
  INT32   x = 0, y = 0;
  INT32   pt[2];

  /* The software pointer the compositor keeps is the only pointer there is,
   * so this is the real position rather than a guessed one. */
  nd_cursor_get(&x, &y);
  pt[0] = x;
  pt[1] = y;
  if (f->rdi == 0u || user_copy(t->cr3, f->rdi, pt, sizeof(pt), 1) != 0) {
    f->rax = 0u;
    return;
  }
  f->rax = 1u;
}

static void api_get_window_long(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);

  if (w == NULL) {
    f->rax = 0u;
    return;
  }
  /* GWLP_USERDATA is -21; the handle itself is the other one programs
   * commonly read, and no other index has a meaning in this layer. */
  if ((INT32)f->rdx == -21) {
    f->rax = w->userdata;
    return;
  }
  f->rax = 0u;
}

static void api_set_window_long(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);
  UINT64       old;

  if (w == NULL) {
    f->rax = 0u;
    return;
  }
  if ((INT32)f->rdx != -21) {
    f->rax = 0u;
    return;
  }
  old = w->userdata;
  w->userdata = f->r8;
  f->rax = old;
}

/* ---- eighth block: text layout --------------------------------------- */

/* Advance width of one UTF-8 string, in pixels. It has to be the
 * compositor's own measurement, or the extent a program computes and the
 * pixels it later paints drift apart: nd_text_width_n walks the same
 * advance table nd_text draws with (TrueType when a face is loaded, the
 * bitmap cells otherwise). */
static INT32 measure_text(const char *s, UINT32 len, INT32 extra) {
  UINT32 i = 0;
  UINT32 cps = 0;
  INT32  w;

  w = (INT32)nd_text_width_n(s, len, 1u);
  if (extra == 0) {
    return w;
  }
  /* One extra pixel after each character, which is what the caller asked
   * SetTextCharacterExtra for; counting the code points is the cheapest way
   * to know how many times to add it. */
  while (i < len && s[i] != '\0') {
    if (((UINT8)s[i] & 0xC0u) != 0x80u) {
      cps++;
    }
    i++;
  }
  return w + extra * (INT32)cps;
}

static void api_get_text_extent_point(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 1) : NULL;
  char         text[64];
  UINT64       count = f->r8;
  INT32        size[2];

  /* GetTextExtentPoint32A(hdc, str, count, SIZE*). The HDC is not consulted:
   * there is one font in this layer and every window measures with it. */
  if (gu == NULL || f->rdx == 0u || f->r9 == 0u) {
    f->rax = 0u;
    return;
  }
  if (count >= sizeof(text)) {
    count = sizeof(text) - 1u;
  }
  if (user_copy(t->cr3, f->rdx, text, count, 0) != 0) {
    f->rax = 0u;
    return;
  }
  text[count] = '\0';
  size[0] = measure_text(text, (UINT32)count, gu->char_extra);
  size[1] = 16; /* one line of the 16 pixel face */
  (void)user_copy(t->cr3, f->r9, size, sizeof(size), 1);
  f->rax = 1u;
}

static void api_set_text_align(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 1) : NULL;
  UINT32       old;

  if (gu == NULL) {
    f->rax = 0u;
    return;
  }
  old = gu->text_align;
  gu->text_align = (UINT32)f->rdx & 0x1Fu; /* TA_ flags only */
  f->rax = old;
}

static void api_get_text_align(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 1) : NULL;

  f->rax = (gu != NULL) ? gu->text_align : 0u;
}

static void api_set_text_char_extra(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 1) : NULL;
  INT32        old;

  if (gu == NULL) {
    f->rax = 0u;
    return;
  }
  old = gu->char_extra;
  gu->char_extra = (INT32)f->rdx;
  f->rax = (UINT64)(UINT32)old;
}

static void api_get_text_face(trap_frame_t *f) {
  task_t *t = sched_current();
  char    face[32];
  UINT32  n;
  UINT32  room = (UINT32)f->rdx;

  /* GetTextFaceA(hdc, cch, buffer): the family the metrics came from. With
   * no TrueType face loaded the compositor draws from its built-in bitmap
   * cells, and the name it reports is that face, not a font that is not
   * there. */
  if (nd_ttf_active() != 0) {
    copy_text(face, sizeof(face), nd_ttf_family());
  } else {
    copy_text(face, sizeof(face), "Novus Bitmap");
  }
  n = 0;
  while (face[n] != '\0') {
    n++;
  }
  if (room == 0u || f->r8 == 0u ||
      n + 1u > room ||
      user_copy(t->cr3, f->r8, face, n + 1u, 1) != 0) {
    f->rax = 0u;
    return;
  }
  f->rax = n;
}

/* How many bytes of one text run fit into `avail` pixels: the length of the
 * first wrapped line. A break goes at an ASCII space when one is available
 * on that line, otherwise between characters - Chinese runs have no spaces,
 * and a line that stops mid-word is still better than one that runs over the
 * rectangle. */
static UINT32 wrap_len(const char *s, UINT32 len, INT32 avail, INT32 extra) {
  UINT32 i = 0;
  UINT32 last_space = 0;

  if (len == 0u || avail <= 0) {
    return len;
  }
  while (i < len) {
    UINT32 next = i + 1u;
    INT32  w;

    while (next < len && ((UINT8)s[next] & 0xC0u) == 0x80u) {
      next++; /* step to the next code point */
    }
    w = measure_text(s, next, extra);
    if (w > avail && i != 0u) {
      return (last_space != 0u) ? last_space : i;
    }
    if ((UINT8)s[i] == ' ') {
      last_space = next;
    }
    i = next;
  }
  return len;
}

/* DrawTextA(hdc, str, count, RECT*, format). One line per '\n', wrapped at
 * the rectangle's width when DT_WORDBREAK is set, aligned the way
 * DT_LEFT/CENTER/RIGHT and DT_VCENTER ask. */
static void api_draw_text(trap_frame_t *f) {
  task_t      *t = NULL;
  win32_gui_t *gu = NULL;
  win32_wnd_t *w = draw_target(f, &t, &gu);
  char         text[NWM_TEXT_MAX];
  UINT64       count = f->r8;
  INT32        rect[4];
  UINT32       format;
  UINT32       i = 0;
  UINT32       line = 0;
  UINT32       max_lines = NWM_TEXT_MAX / 2u;
  UINT64       format64 = 0;

  if (w == NULL || f->rdx == 0u || f->r9 == 0u ||
      stack_arg(f, t, 5u, &format64) != 0 ||
      user_copy(t->cr3, f->r9, rect, sizeof(rect), 0) != 0) {
    f->rax = 0u;
    return;
  }
  format = (UINT32)format64;
  if (count >= sizeof(text)) {
    count = sizeof(text) - 1u;
  }
  if (count != 0u && user_copy(t->cr3, f->rdx, text, count, 0) != 0) {
    f->rax = 0u;
    return;
  }
  text[count] = '\0';
  if (count == 0u) {
    f->rax = 0u;
    return;
  }
  {
    UINT32 len = (UINT32)count;
    INT32  y = rect[1];
    UINT32 nline = 0;

    for (i = 0; i < len; i++) {
      if (text[i] == '\n') {
        nline++;
      }
    }
    if ((format & 0x00000004u) != 0u && nline < max_lines) { /* DT_VCENTER */
      INT32 total = (INT32)(nline + 1u) * 20;

      y = rect[1] + (rect[3] - rect[1] - total) / 2;
      if (y < rect[1]) {
        y = rect[1];
      }
    }
    i = 0;
    while (i < len && line < max_lines) {
      UINT32 start = i;
      UINT32 n;
      INT32  x = rect[0];
      INT32  width;

      while (i < len && text[i] != '\n') {
        i++;
      }
      n = i - start;
      while (n != 0u && (text[start + n - 1u] == '\r')) {
        n--; /* CRLF: the CR is not part of the line */
      }
      if ((format & 0x00000010u) != 0u && n != 0u) { /* DT_WORDBREAK */
        UINT32 cut = wrap_len(text + start, n, rect[2] - rect[0], gu->char_extra);

        if (cut != 0u && cut < n) {
          n = cut;
          i = start + cut; /* the rest of the run becomes the next line */
        }
      }
      width = measure_text(text + start, n, gu->char_extra);
      if ((format & 0x00000001u) != 0u) {          /* DT_CENTER */
        x = rect[0] + (rect[2] - rect[0] - width) / 2;
      } else if ((format & 0x00000002u) != 0u) {   /* DT_RIGHT */
        x = rect[2] - width;
      }
      if (n != 0u) {
        (void)nwm_owner_text(t->pid, w->win, (INT16)x, (INT16)y, 1u,
                             text + start, n, gu->text_rgb);
        gu->ntext++;
      }
      y += 20;
      line++;
      if (i < len && text[i] == '\n') {
        i++; /* step over the '\n' */
      }
      /* A wrapped line usually breaks at a space; do not start the next
       * line with the space the break left behind. */
      while (i < len && text[i] == ' ') {
        i++;
      }
    }
  }
  f->rax = (UINT64)line;
}

/* ---- ninth block: files and libraries --------------------------------- */

#define WIN32_A_NORMAL 0x80u
#define WIN32_A_DIRECTORY 0x10u

typedef struct {
  UINT8    used;
  vfs_fs_t *fs;
  UINT32   dir;    /* directory inode being listed */
  UINT32   index;  /* how many entries have been handed out */
  char     pattern[256];
} win32_find_t;

static win32_find_t g_find[WIN32_FIND_SLOTS];
static UINT8        g_fio[4096];

/* ---- Windows path translation ------------------------------------------ */

#define WIN32_CWD_SLOTS 16u

typedef struct {
  UINT8  used;
  UINT64 pid;
  char   cwd[VFS_PATH_MAX];
} win32_cwd_t;

static win32_cwd_t g_cwd[WIN32_CWD_SLOTS];

static const char *win32_cwd_get(UINT64 pid) {
  UINT32 i;

  for (i = 0u; i < WIN32_CWD_SLOTS; i++) {
    if (g_cwd[i].used && g_cwd[i].pid == pid) {
      return g_cwd[i].cwd;
    }
  }
  return "/";
}

static int win32_cwd_set(UINT64 pid, const char *path) {
  UINT32 i;
  win32_cwd_t *slot = NULL;

  for (i = 0u; i < WIN32_CWD_SLOTS; i++) {
    if (g_cwd[i].used && g_cwd[i].pid == pid) {
      slot = &g_cwd[i];
      break;
    }
    if (!g_cwd[i].used && slot == NULL) {
      slot = &g_cwd[i];
    }
  }
  if (slot == NULL) {
    return -1;
  }
  slot->used = 1u;
  slot->pid = pid;
  copy_text(slot->cwd, sizeof(slot->cwd), path);
  return 0;
}

static void win32_cwd_owner_exit(UINT64 pid) {
  UINT32 i;

  for (i = 0u; i < WIN32_CWD_SLOTS; i++) {
    if (g_cwd[i].used && g_cwd[i].pid == pid) {
      memset(&g_cwd[i], 0, sizeof(g_cwd[i]));
    }
  }
}

/* Normalise a Windows-style path into a rooted VFS path: drive letters map
 * onto the C: prefix, backslashes become slashes, and "." / ".." components
 * are folded. `cwd` supplies the base for a relative path (NULL means "/"). */
static int win32_norm_path(const char *in, const char *cwd, char *out,
                           UINT32 cap) {
  char   work[VFS_PATH_MAX * 2u];
  UINT32 n = 0u;
  UINT32 i = 0u;

  if (in == NULL || cap < 2u) {
    return -1;
  }
  while (in[0] == ' ' || in[0] == '\t') {
    in++;
  }
  if (in[0] != '\0' && in[1] == ':' &&
      ((in[0] >= 'A' && in[0] <= 'Z') || (in[0] >= 'a' && in[0] <= 'z'))) {
    static const char prefix[] = "/Users/alice/.winprefix";
    UINT32 k = 0u;

    while (prefix[k] != '\0' && n + 1u < sizeof(work)) {
      work[n++] = prefix[k++];
    }
    i = 2u;
    if (in[i] == '/' || in[i] == '\\') {
      i++;
    }
    if (in[i] != '\0' && n + 1u < sizeof(work)) {
      work[n++] = '/';
    }
  } else if (in[0] == '/' || in[0] == '\\') {
    work[n++] = '/';
    i = 0u;
  } else {
    const char *base = (cwd != NULL && cwd[0] == '/') ? cwd : "/";
    UINT32 k = 0u;

    while (base[k] != '\0' && n + 1u < sizeof(work)) {
      work[n++] = base[k++];
    }
    if (n == 0u || work[n - 1u] != '/') {
      if (n + 2u < sizeof(work)) {
        work[n++] = '/';
      }
    }
  }
  while (in[i] != '\0') {
    char c = in[i++];

    if (c == '\\') {
      c = '/';
    }
    if (c == '/') {
      if (n > 0u && work[n - 1u] != '/') {
        work[n++] = '/';
      }
      continue;
    }
    if (n + 1u >= sizeof(work)) {
      return -1;
    }
    work[n++] = c;
  }
  if (n == 0u || work[0] != '/') {
    return -1;
  }
  work[n] = '\0';

  /* Fold components into `out`. */
  {
    UINT32 rn = 0u;
    UINT32 p = 0u;

    out[0] = '\0';
    while (p < n) {
      char comp[VFS_PATH_MAX];
      UINT32 cn = 0u;

      while (p < n && work[p] == '/') {
        p++;
      }
      while (p < n && work[p] != '/') {
        if (cn + 1u < sizeof(comp)) {
          comp[cn++] = work[p];
        }
        p++;
      }
      comp[cn] = '\0';
      if (cn == 0u || text_equal(comp, ".")) {
        continue;
      }
      if (text_equal(comp, "..")) {
        while (rn > 0u && out[rn - 1u] != '/') {
          rn--;
        }
        if (rn > 0u) {
          rn--;
        }
        out[rn] = '\0';
        continue;
      }
      if (rn + 1u + cn + 1u > cap) {
        return -1;
      }
      out[rn++] = '/';
      {
        UINT32 k = 0u;

        while (k < cn) {
          out[rn++] = comp[k++];
        }
      }
      out[rn] = '\0';
    }
    if (rn == 0u) {
      if (cap < 2u) {
        return -1;
      }
      out[0] = '/';
      out[1] = '\0';
    }
  }
  return 0;
}

typedef struct {
  const char *want;
  char        match[VFS_PATH_MAX];
  UINT8       found;
} win32_ci_ctx_t;

static void win32_ci_cb(void *arg, UINT32 ino, const char *name) {
  win32_ci_ctx_t *c = (win32_ci_ctx_t *)arg;

  (void)ino;
  if (c->found != 0u) {
    return;
  }
  if (ci_equal(c->want, name)) {
    copy_text(c->match, sizeof(c->match), name);
    c->found = 1u;
  }
}

/* Resolve an already-normalised absolute path, matching each component
 * case-insensitively. Returns 0 and the canonical spelling, or -1. */
static int win32_fs_resolve_ci(const char *abs, char *resolved, UINT32 cap,
                               UINT32 *ino_out) {
  vfs_fs_t *fs = vfs_root();
  UINT32    dir;
  UINT32    p = 0u;
  UINT32    rn = 0u;

  if (fs == NULL || fs->lookup == NULL || abs == NULL || abs[0] != '/') {
    return -1;
  }
  dir = fs->root;
  if (cap < 2u) {
    return -1;
  }
  resolved[0] = '\0';
  while (abs[p] != '\0') {
    char comp[VFS_PATH_MAX];
    UINT32 cn = 0u;
    UINT32 next;

    while (abs[p] == '/') {
      p++;
    }
    if (abs[p] == '\0') {
      break;
    }
    while (abs[p] != '\0' && abs[p] != '/') {
      if (cn + 1u < sizeof(comp)) {
        comp[cn++] = abs[p];
      }
      p++;
    }
    comp[cn] = '\0';
    if (cn == 0u) {
      continue;
    }
    next = fs->lookup(fs, dir, comp);
    if (next == 0u && fs->readdir != NULL) {
      win32_ci_ctx_t c;

      memset(&c, 0, sizeof(c));
      c.want = comp;
      (void)fs->readdir(fs, dir, win32_ci_cb, &c);
      if (c.found != 0u) {
        copy_text(comp, sizeof(comp), c.match);
        next = fs->lookup(fs, dir, comp);
      }
    }
    if (next == 0u) {
      return -1;
    }
    if (rn + 1u + cn + 1u > cap) {
      return -1;
    }
    resolved[rn++] = '/';
    {
      UINT32 k = 0u;

      while (k < cn) {
        resolved[rn++] = comp[k++];
      }
    }
    resolved[rn] = '\0';
    dir = next;
  }
  if (rn == 0u) {
    resolved[0] = '/';
    resolved[1] = '\0';
  }
  if (ino_out != NULL) {
    *ino_out = dir;
  }
  return 0;
}

int win32_resolve_vfs_path(const char *path, char *resolved, UINT32 cap,
                           UINT32 *ino_out) {
  char abs[VFS_PATH_MAX];
  UINT32 ino = 0u;

  if (path == NULL || resolved == NULL || cap == 0u) {
    return -1;
  }
  if (win32_norm_path(path, NULL, abs, sizeof(abs)) != 0) {
    return -1;
  }
  if (win32_fs_resolve_ci(abs, resolved, cap, &ino) != 0) {
    return -1;
  }
  if (ino_out != NULL) {
    *ino_out = ino;
  }
  return 0;
}

/* A Windows path is either rooted ("/data/x", "C:\x") or relative to the
 * process's current directory, which defaults to the volume root. */
static int win32_path(task_t *t, UINT64 va, char *out, UINT32 cap) {
  char tmp[VFS_PATH_MAX];
  char abs[VFS_PATH_MAX];
  char resolved[VFS_PATH_MAX];

  if (read_user_str(t->cr3, va, tmp, sizeof(tmp)) != 0) {
    return -1;
  }
  if (win32_norm_path(tmp, win32_cwd_get(t->pid), abs, sizeof(abs)) != 0) {
    return -1;
  }
  if (win32_fs_resolve_ci(abs, resolved, sizeof(resolved), NULL) == 0) {
    copy_text(out, cap, resolved);
  } else {
    copy_text(out, cap, abs);
  }
  return 0;
}

static int find_fd_slot(task_t *t, UINT32 *out) {
  UINT32 i;

  for (i = 0; i < WIN32_FILE_SLOTS; i++) {
    if (TASK_FD(t)->fd[i].used == 0) {
      *out = i;
      return 0;
    }
  }
  return -1;
}

static void api_create_file(trap_frame_t *f) {
  task_t   *t = sched_current();
  char      path[VFS_PATH_MAX];
  vfs_fs_t *fs = NULL;
  UINT32    ino;
  UINT32    slot = 0;
  UINT64    creation = 0;
  UINT64    len = 0;
  UINT16    mode = 0;

  /* CreateFileA(name, access, share, sec, creation, flags, template). */
  if (t == NULL || win32_path(t, f->rdi, path, sizeof(path)) != 0 ||
      stack_arg(f, t, 5u, &creation) != 0) {
    if (t != NULL) {
      t->win32_last_error = WIN32_ERROR_FILE_NOT_FOUND;
    }
    f->rax = 0u;
    return;
  }
  ino = vfs_resolve_path(path, &fs);
  if (ino != 0 && fs != NULL) {
    /* CREATE_NEW asked for a name that must not already exist, so opening
     * the existing file is the failure the caller asked to be told about. */
    if (creation == 1u) {
      t->win32_last_error = 80u; /* ERROR_FILE_EXISTS */
      f->rax = 0u;
      return;
    }
    /* CREATE_ALWAYS and TRUNCATE_EXISTING keep the file and drop its bytes;
     * the other open modes leave it alone. */
    if (creation == 2u || creation == 5u) {
      (void)fs->write(fs, ino, 0u, "", 0u);
    }
  } else if (creation == 3u /* OPEN_EXISTING */) {
    t->win32_last_error = WIN32_ERROR_FILE_NOT_FOUND;
    f->rax = 0u;
    return;
  } else {
    /* CREATE_ALWAYS or OPEN_ALWAYS: create at the root of the live volume. */
    char  copy[VFS_PATH_MAX];
    UINT32 parent = 0;
    char *leaf = NULL;

    copy_text(copy, sizeof(copy), path);
    if (vfs_resolve_parent(copy, &fs, &parent, &leaf) != 0 || fs == NULL ||
        fs->readonly != 0u || leaf == NULL) {
      t->win32_last_error = WIN32_ERROR_FILE_NOT_FOUND;
      f->rax = 0u;
      return;
    }
    ino = fs->creat(fs, parent, leaf);
    if (ino == 0) {
      t->win32_last_error = WIN32_ERROR_FILE_NOT_FOUND;
      f->rax = 0u;
      return;
    }
  }
  if (find_fd_slot(t, &slot) != 0) {
    t->win32_last_error = 4u; /* ERROR_TOO_MANY_OPEN_FILES */
    f->rax = 0u;
    return;
  }
  (void)len;
  (void)mode;
  TASK_FD(t)->fd[slot].ino = ino;
  TASK_FD(t)->fd[slot].offset = 0;
  TASK_FD(t)->fd[slot].dir_index = 0;
  TASK_FD(t)->fd[slot].is_dir = 0;
  TASK_FD(t)->fd[slot].fs = fs;
  TASK_FD(t)->fd[slot].used = 1;
  f->rax = (UINT64)(WIN32_FILE_HANDLE | slot);
}

static void api_read_file(trap_frame_t *f) {
  task_t   *t = sched_current();
  UINT32    h = (UINT32)f->rdi;
  UINT32    slot = h & 0xFFu;
  UINT64    len = f->r8;
  UINT64    got = 0;
  UINT32    written_va = (UINT32)0;
  INT64     n;
  vfs_fs_t *fs;

  /* ReadFile(handle, buf, len, written*, overlapped). */
  if (t == NULL || h < WIN32_FILE_HANDLE || slot >= WIN32_FILE_SLOTS ||
      TASK_FD(t)->fd[slot].used == 0) {
    if (t != NULL) {
      t->win32_last_error = WIN32_ERROR_INVALID_HANDLE;
    }
    f->rax = 0u;
    return;
  }
  if (len > sizeof(g_fio)) {
    len = sizeof(g_fio);
  }
  fs = TASK_FD(t)->fd[slot].fs;
  if (fs == NULL) {
    f->rax = 0u;
    return;
  }
  n = fs->read(fs, TASK_FD(t)->fd[slot].ino, TASK_FD(t)->fd[slot].offset, g_fio, len);
  if (n < 0) {
    f->rax = 0u;
    return;
  }
  if (n != 0 && user_copy(t->cr3, f->rdx, g_fio, (UINT64)n, 1) != 0) {
    f->rax = 0u;
    return;
  }
  TASK_FD(t)->fd[slot].offset += (UINT64)n;
  got = (UINT64)n;
  written_va = (UINT32)0;
  (void)written_va;
  if (f->r9 != 0u) {
    UINT32 w = (UINT32)got;

    (void)user_copy(t->cr3, f->r9, &w, 4u, 1);
  }
  f->rax = 1u;
}

/* A write to a file handle: same layout as the console call, but the payload
 * goes to the volume instead of the log. */
static int api_write_file_handle(trap_frame_t *f, task_t *t, UINT32 h) {
  UINT32    slot = h & 0xFFu;
  UINT64    len = f->r8;
  vfs_fs_t *fs;
  INT64     n;

  if (slot >= WIN32_FILE_SLOTS || TASK_FD(t)->fd[slot].used == 0) {
    t->win32_last_error = WIN32_ERROR_INVALID_HANDLE;
    f->rax = 0u;
    return 1;
  }
  if (len > sizeof(g_fio)) {
    len = sizeof(g_fio);
  }
  if (user_copy(t->cr3, f->rdx, g_fio, len, 0) != 0) {
    f->rax = 0u;
    return 1;
  }
  fs = TASK_FD(t)->fd[slot].fs;
  if (fs == NULL || fs->readonly != 0u) {
    t->win32_last_error = 5u; /* ERROR_ACCESS_DENIED */
    f->rax = 0u;
    return 1;
  }
  n = fs->write(fs, TASK_FD(t)->fd[slot].ino, TASK_FD(t)->fd[slot].offset, g_fio, len);
  if (n < 0) {
    f->rax = 0u;
    return 1;
  }
  TASK_FD(t)->fd[slot].offset += (UINT64)n;
  if (f->r9 != 0u) {
    UINT32 w = (UINT32)n;

    (void)user_copy(t->cr3, f->r9, &w, 4u, 1);
  }
  f->rax = 1u;
  return 1;
}

static void api_close_handle(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32  h = (UINT32)f->rdi;
  UINT32  slot = h & 0xFFu;
  UINT32  i;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  if (h >= WIN32_FILE_HANDLE && h < WIN32_FILE_HANDLE + 0x100u &&
      slot < WIN32_FILE_SLOTS && TASK_FD(t)->fd[slot].used != 0) {
    memset(&TASK_FD(t)->fd[slot], 0, sizeof(TASK_FD(t)->fd[slot]));
    f->rax = 1u;
    return;
  }
  if (h >= WIN32_FIND_HANDLE && h < WIN32_FIND_HANDLE + 0x100u) {
    slot = h & 0xFFu;
    if (slot < WIN32_FIND_SLOTS && g_find[slot].used != 0) {
      memset(&g_find[slot], 0, sizeof(g_find[slot]));
      f->rax = 1u;
      return;
    }
  }
  /* The console and the standard handles are not closable objects. */
  for (i = 0; i < 3u; i++) {
    if (h == i) {
      f->rax = 1u;
      return;
    }
  }
  t->win32_last_error = WIN32_ERROR_INVALID_HANDLE;
  f->rax = 0u;
}

static void api_get_file_size(trap_frame_t *f) {
  task_t   *t = sched_current();
  UINT32    slot = (UINT32)f->rdi & 0xFFu;
  vfs_fs_t *fs;
  UINT64    size = 0;
  UINT16    mode = 0;

  if (t == NULL || (UINT32)f->rdi < WIN32_FILE_HANDLE ||
      slot >= WIN32_FILE_SLOTS || TASK_FD(t)->fd[slot].used == 0) {
    f->rax = 0xFFFFFFFFu; /* INVALID_FILE_SIZE */
    return;
  }
  fs = TASK_FD(t)->fd[slot].fs;
  if (fs == NULL || fs->stat(fs, TASK_FD(t)->fd[slot].ino, &size, &mode) != 0) {
    f->rax = 0xFFFFFFFFu;
    return;
  }
  f->rax = size & 0xFFFFFFFFu;
}

static void api_get_file_attributes(trap_frame_t *f) {
  task_t   *t = sched_current();
  char      path[VFS_PATH_MAX];
  vfs_fs_t *fs = NULL;
  UINT32    ino;
  UINT64    size = 0;
  UINT16    mode = 0;

  if (t == NULL || win32_path(t, f->rdi, path, sizeof(path)) != 0 ||
      (ino = vfs_resolve_path(path, &fs)) == 0 || fs == NULL ||
      fs->stat(fs, ino, &size, &mode) != 0) {
    t->win32_last_error = WIN32_ERROR_FILE_NOT_FOUND;
    f->rax = 0xFFFFFFFFu;
    return;
  }
  f->rax = (mode == VFS_MODE_DIR) ? WIN32_A_DIRECTORY : WIN32_A_NORMAL;
}

static void api_delete_file(trap_frame_t *f) {
  task_t   *t = sched_current();
  char      path[VFS_PATH_MAX];
  char      copy[VFS_PATH_MAX];
  vfs_fs_t *fs = NULL;
  UINT32    parent = 0;
  char     *leaf = NULL;

  if (t == NULL || win32_path(t, f->rdi, path, sizeof(path)) != 0) {
    f->rax = 0u;
    return;
  }
  /* unlink wants the parent directory and the leaf, which is the same split
   * the creat path uses. */
  copy_text(copy, sizeof(copy), path);
  if (vfs_resolve_parent(copy, &fs, &parent, &leaf) != 0 || fs == NULL ||
      fs->readonly != 0u || fs->unlink == NULL || leaf == NULL ||
      fs->unlink(fs, parent, leaf) != 0) {
    t->win32_last_error = WIN32_ERROR_FILE_NOT_FOUND;
    f->rax = 0u;
    return;
  }
  f->rax = 1u;
}

static void api_create_directory(trap_frame_t *f) {
  task_t   *t = sched_current();
  char      path[VFS_PATH_MAX];
  char      copy[VFS_PATH_MAX];
  vfs_fs_t *fs = NULL;
  UINT32    parent = 0;
  char     *leaf = NULL;
  UINT32    ino;

  if (t == NULL || win32_path(t, f->rdi, path, sizeof(path)) != 0) {
    f->rax = 0u;
    return;
  }
  copy_text(copy, sizeof(copy), path);
  if (vfs_resolve_parent(copy, &fs, &parent, &leaf) != 0 || fs == NULL ||
      fs->readonly != 0u || leaf == NULL || fs->mkdir == NULL) {
    t->win32_last_error = WIN32_ERROR_FILE_NOT_FOUND;
    f->rax = 0u;
    return;
  }
  ino = fs->mkdir(fs, parent, leaf);
  f->rax = (ino != 0) ? 1u : 0u;
}

/* "*.txt" against a directory entry: '*' matches any run, '?' one
 * character, everything else compares by byte. */
static int find_match(const char *pat, const char *name) {
  while (*pat != '\0') {
    if (*pat == '*') {
      pat++;
      if (*pat == '\0') {
        return 1;
      }
      while (*name != '\0') {
        if (find_match(pat, name)) {
          return 1;
        }
        name++;
      }
      return 0;
    }
    if (*name == '\0') {
      return 0;
    }
    if (*pat != '?' && lower(*pat) != lower(*name)) {
      return 0;
    }
    pat++;
    name++;
  }
  return *name == '\0';
}

typedef struct {
  UINT32 index;   /* entry we are looking for */
  UINT32 seen;
  UINT32 ino;
  UINT64 size;
  UINT16 mode;
  int    hit;
  vfs_fs_t *fs;
  const char *pattern;
  char   name[256];
} find_ctx_t;

static void find_cb(void *arg, UINT32 ino, const char *name) {
  find_ctx_t *c = (find_ctx_t *)arg;
  UINT64 size = 0;
  UINT16 mode = 0;

  if (c->hit != 0) {
    return;
  }
  if (c->seen++ < c->index) {
    return;
  }
  if (!find_match(c->pattern, name)) {
    return;
  }
  if (c->fs->stat(c->fs, ino, &size, &mode) != 0) {
    return;
  }
  c->hit = 1;
  c->ino = ino;
  c->size = size;
  c->mode = mode;
  copy_text(c->name, sizeof(c->name), name);
}

static int find_step_ex(task_t *t, win32_find_t *s, UINT64 out_va, int wide) {
  UINT8      data[WIN32_FIND_DATA_LEN];
  UINT8      wdata[592];
  find_ctx_t c;
  UINT32     i;
  UINT32     nlen;
  int        rc;
  UINT32     seen;
  UINT32     attr;

  /* The back end keeps directory blocks in a write-back cache, so a file
   * the same process created a moment ago is not visible to a block-level
   * enumeration until the volume is flushed. Windows hides that from
   * programs; this layer has to ask. */
  if (s->fs->sync != NULL) {
    (void)s->fs->sync(s->fs);
  }
  memset(&c, 0, sizeof(c));
  c.index = s->index;
  c.fs = s->fs;
  c.pattern = s->pattern;
  rc = (s->fs->readdir != NULL)
           ? s->fs->readdir(s->fs, s->dir, find_cb, &c)
           : -1;
  seen = c.seen;
  /* A readdir error is a failure worth a line; running out of matching
   * entries is how an enumeration is supposed to end. */
  if (rc != 0) {
    kputs("[WIN32] find: dir=");
    kputs_hex(s->dir);
    kputs(" rc=");
    kputs_hex((UINT64)(UINT32)rc);
    kputs(" seen=");
    kputs_hex(seen);
    kputs(" index=");
    kputs_hex(s->index);
    kputs(" pattern=");
    kputs(s->pattern);
    kputs("\n");
    return -1;
  }
  if (c.hit == 0) {
    return -1;
  }
  attr = (c.mode == VFS_MODE_DIR) ? WIN32_A_DIRECTORY : WIN32_A_NORMAL;
  nlen = 0u;
  while (nlen < sizeof(c.name) && c.name[nlen] != '\0') {
    nlen++;
  }
  if (wide) {
    UINT16 wname[260];
    UINT32 wn;

    memset(wdata, 0, sizeof(wdata));
    /* WIN32_FIND_DATAW: attributes 0x00, times 0x04..0x1B, size high
     * 0x1C, size low 0x20, reserved 0x24/0x28, then WCHAR cFileName at
     * 0x2C (520 bytes), cAlternateFileName at 0x234 (28 bytes). */
    wdata[0] = (UINT8)(attr & 0xFFu);
    wdata[0x1C] = (UINT8)((c.size >> 32) & 0xFFu);
    wdata[0x1D] = (UINT8)((c.size >> 40) & 0xFFu);
    wdata[0x1E] = (UINT8)((c.size >> 48) & 0xFFu);
    wdata[0x1F] = (UINT8)((c.size >> 56) & 0xFFu);
    wdata[0x20] = (UINT8)(c.size & 0xFFu);
    wdata[0x21] = (UINT8)((c.size >> 8) & 0xFFu);
    wdata[0x22] = (UINT8)((c.size >> 16) & 0xFFu);
    wdata[0x23] = (UINT8)((c.size >> 24) & 0xFFu);
    memset(wname, 0, sizeof(wname));
    wn = win32_utf8_to_wide(c.name, nlen, wname, 259u);
    for (i = 0u; i < wn && i < 259u; i++) {
      wdata[0x2C + i * 2u] = (UINT8)(wname[i] & 0xFFu);
      wdata[0x2C + i * 2u + 1u] = (UINT8)((wname[i] >> 8) & 0xFFu);
    }
    if (user_copy(t->cr3, out_va, wdata, sizeof(wdata), 1) != 0) {
      return -1;
    }
  } else {
    memset(data, 0, sizeof(data));
    data[0] = (UINT8)(attr & 0xFFu);
    /* Correct sizes: nFileSizeHigh at 0x1C, nFileSizeLow at 0x20. */
    data[0x1C] = (UINT8)((c.size >> 32) & 0xFFu);
    data[0x1D] = (UINT8)((c.size >> 40) & 0xFFu);
    data[0x1E] = (UINT8)((c.size >> 48) & 0xFFu);
    data[0x1F] = (UINT8)((c.size >> 56) & 0xFFu);
    data[0x20] = (UINT8)(c.size & 0xFFu);
    data[0x21] = (UINT8)((c.size >> 8) & 0xFFu);
    data[0x22] = (UINT8)((c.size >> 16) & 0xFFu);
    data[0x23] = (UINT8)((c.size >> 24) & 0xFFu);
    for (i = 0u; i < nlen && i < 259u; i++) {
      data[0x2C + i] = (UINT8)c.name[i];
    }
    if (user_copy(t->cr3, out_va, data, sizeof(data), 1) != 0) {
      return -1;
    }
  }
  s->index++;
  return 0;
}

static void api_find_open(trap_frame_t *f, UINT64 path_va, UINT64 out_va,
                          int wide) {
  task_t   *t = sched_current();
  char      path[VFS_PATH_MAX];
  char      dir[VFS_PATH_MAX];
  vfs_fs_t *fs = NULL;
  UINT32    ino;
  UINT32    slot;
  char     *pat;
  UINT32    i;

  if (t == NULL ||
      (wide ? win32_path_wide(t, path_va, path, sizeof(path))
            : win32_path(t, path_va, path, sizeof(path))) != 0 ||
      out_va == 0u) {
    if (t != NULL) {
      t->win32_last_error = WIN32_ERROR_FILE_NOT_FOUND;
    }
    f->rax = (UINT64)-1;
    return;
  }
  /* Split "dir/pattern" into the directory and the leaf pattern. */
  copy_text(dir, sizeof(dir), path);
  pat = NULL;
  for (i = 0; dir[i] != '\0'; i++) {
    if (dir[i] == '*' || dir[i] == '?') {
      pat = &dir[i];
      break;
    }
  }
  if (pat == NULL) {
    t->win32_last_error = WIN32_ERROR_FILE_NOT_FOUND;
    f->rax = (UINT64)-1;
    return;
  }
  {
    UINT32 slash = 0;

    for (i = 0; dir[i] != '\0'; i++) {
      if (dir[i] == '/') {
        slash = i;
      }
    }
    dir[slash] = '\0';
    if (slash == 0u) {
      copy_text(dir, sizeof(dir), "/");
    }
    pat = path + (slash + 1u);
  }
  ino = vfs_resolve_path(dir, &fs);
  if (ino == 0 || fs == NULL) {
    t->win32_last_error = WIN32_ERROR_FILE_NOT_FOUND;
    f->rax = (UINT64)-1;
    return;
  }
  for (slot = 0; slot < WIN32_FIND_SLOTS; slot++) {
    if (g_find[slot].used == 0u) {
      break;
    }
  }
  if (slot == WIN32_FIND_SLOTS) {
    t->win32_last_error = 4u;
    f->rax = (UINT64)-1;
    return;
  }
  memset(&g_find[slot], 0, sizeof(g_find[slot]));
  g_find[slot].used = 1u;
  g_find[slot].fs = fs;
  g_find[slot].dir = ino;
  g_find[slot].index = 0u;
  copy_text(g_find[slot].pattern, sizeof(g_find[slot].pattern), pat);
  if (find_step_ex(t, &g_find[slot], out_va, wide) != 0) {
    memset(&g_find[slot], 0, sizeof(g_find[slot]));
    t->win32_last_error = WIN32_ERROR_FILE_NOT_FOUND;
    f->rax = (UINT64)-1;
    return;
  }
  f->rax = (UINT64)(WIN32_FIND_HANDLE | slot);
}

static void api_find_first(trap_frame_t *f) {
  api_find_open(f, f->rdi, f->rdx, 0);
}

static void api_find_first_w(trap_frame_t *f) {
  api_find_open(f, f->rdi, f->rdx, 1);
}

static void api_find_first_ex(trap_frame_t *f, int wide) {
  /* FindFirstFileEx(path, infoLevel, findData, searchOp, filter, flags):
   * the result buffer is argument 3 (R8), not argument 2. */
  api_find_open(f, f->rdi, f->r8, wide);
}

static void api_find_next_common(trap_frame_t *f, int wide) {
  task_t *t = sched_current();
  UINT32  h = (UINT32)f->rdi;
  UINT32  slot = h & 0xFFu;

  if (t == NULL || h < WIN32_FIND_HANDLE || slot >= WIN32_FIND_SLOTS ||
      g_find[slot].used == 0u || f->rdx == 0u) {
    if (t != NULL) {
      t->win32_last_error = WIN32_ERROR_INVALID_HANDLE;
    }
    f->rax = 0u;
    return;
  }
  if (find_step_ex(t, &g_find[slot], f->rdx, wide) != 0) {
    t->win32_last_error = 18u; /* ERROR_NO_MORE_FILES */
    f->rax = 0u;
    return;
  }
  f->rax = 1u;
}

static void api_find_next(trap_frame_t *f) {
  api_find_next_common(f, 0);
}

static void api_find_next_w(trap_frame_t *f) {
  api_find_next_common(f, 1);
}

static void api_find_close(trap_frame_t *f) {
  UINT32 h = (UINT32)f->rdi;
  UINT32 slot = h & 0xFFu;

  if (h >= WIN32_FIND_HANDLE && h < WIN32_FIND_HANDLE + 0x100u &&
      slot < WIN32_FIND_SLOTS && g_find[slot].used != 0u) {
    memset(&g_find[slot], 0, sizeof(g_find[slot]));
    f->rax = 1u;
    return;
  }
  f->rax = 0u;
}

/* LoadLibraryA: built-in DLL names return the stable pseudo-handle they always
 * had; any other name is resolved against the prefix/system32/root and mapped
 * into a WIN32 task by the PE32+ DLL loader. WOW32 tasks only have the
 * built-in table because the 32-bit address space has no loader yet. */
static UINT64 win32_load_library_impl(task_t *t, const char *name) {
  UINT64 h;

  if (t == NULL || name == NULL || name[0] == '\0') {
    if (t != NULL) {
      t->win32_last_error = 126u;
    }
    return 0u;
  }
  if (win32_builtin_dll(name)) {
    return win32_builtin_handle(name);
  }
  if (t->abi != TASK_ABI_WIN32) {
    kputs("[WIN32] LoadLibrary(");
    kputs(name);
    kputs("): on-disk DLLs need a 64-bit Win32 task\n");
    t->win32_last_error = 126u;
    return 0u;
  }
  h = pe_dll_load(t, name, NULL);
  if (h == 0u) {
    t->win32_last_error = 126u; /* ERROR_MOD_NOT_FOUND */
    return 0u;
  }
  t->win32_last_error = 0u;
  return h;
}

static void api_load_library(trap_frame_t *f) {
  task_t *t = sched_current();
  char    name[VFS_PATH_MAX];

  if (t == NULL || read_user_str(t->cr3, f->rdi, name, sizeof(name)) != 0) {
    f->rax = 0u;
    return;
  }
  f->rax = win32_load_library_impl(t, name);
}

static void api_get_proc_address(trap_frame_t *f) {
  task_t   *t = sched_current();
  char      name[160];
  char      dll[64];
  UINT64    handle = f->rdi;
  UINT32    h = (UINT32)handle;
  int       by_ordinal = 0;
  UINT32    ordinal = 0u;
  int       id;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  /* GetProcAddress takes either a name pointer or a small ordinal value. */
  if (f->rdx != 0u && (f->rdx & ~0xFFFFULL) == 0u) {
    by_ordinal = 1;
    ordinal = (UINT32)f->rdx;
  } else {
    if (read_user_str(t->cr3, f->rdx, name, sizeof(name)) != 0 ||
        name[0] == '\0') {
      t->win32_last_error = 127u;
      f->rax = 0u;
      return;
    }
  }
  if (h >= WIN32_DLL_HANDLE && h < WIN32_DLL_HANDLE + 32u) {
    const char *dn = win32_builtin_dll_name(h - WIN32_DLL_HANDLE);

    if (dn == NULL || by_ordinal) {
      t->win32_last_error = 127u;
      f->rax = 0u;
      return;
    }
    copy_text(dll, sizeof(dll), dn);
    id = win32_api_lookup(dll, name);
    if (id < 0) {
      t->win32_last_error = 127u;
      f->rax = 0u;
      return;
    }
    if ((UINT32)id < WIN32_API_COUNT &&
        (UINT32)id != (UINT32)WIN32_API_DISPATCH_MESSAGE &&
        (UINT32)id != (UINT32)WIN32_API_DISPATCH_MESSAGE_W) {
      UINT8 code[WIN32_THUNK_LEN];

      win32_thunk_bytes((UINT32)id, code);
      (void)user_copy(t->cr3, win32_api_entry((UINT32)id), code,
                      sizeof(code), 1);
    }
    t->win32_last_error = 0u;
    f->rax = win32_api_entry((UINT32)id);
    return;
  }
  if (t->abi == TASK_ABI_WIN32 && pe_dll_is_module(handle)) {
    UINT64 addr = by_ordinal
                    ? pe_dll_get_proc(t, handle, NULL, ordinal, 1)
                    : pe_dll_get_proc(t, handle, name, 0u, 0);

    if (addr == 0u) {
      t->win32_last_error = 127u; /* ERROR_PROC_NOT_FOUND */
      f->rax = 0u;
      return;
    }
    t->win32_last_error = 0u;
    f->rax = addr;
    return;
  }
  t->win32_last_error = 127u;
  f->rax = 0u;
}

static void api_free_library(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32  h = (UINT32)f->rdi;

  if (h >= WIN32_DLL_HANDLE && h < WIN32_DLL_HANDLE + 32u) {
    f->rax = 1u;
    return;
  }
  if (t != NULL && t->abi == TASK_ABI_WIN32 &&
      pe_dll_release(t, (UINT64)h)) {
    f->rax = 1u;
    return;
  }
  f->rax = 0u;
}

/* ---- painting: invalidation, stock brushes, metrics ------------------- */

/* Stock objects are the same colour-with-a-tag encoding CreateSolidBrush
 * produces, so a program can pass either to FillRect without the layer
 * having to tell them apart. HANDLE 0 is the hollow brush: no fill at all,
 * which FillRect honours by drawing nothing. */
static void api_get_stock_object(trap_frame_t *f) {
  switch ((UINT32)f->rdi) {
  case 0u:  f->rax = 0xFF000000u | 0xFFFFFFu; break; /* WHITE_BRUSH */
  case 1u:  f->rax = 0xFF000000u | 0xC0C0C0u; break; /* LTGRAY_BRUSH */
  case 2u:  f->rax = 0xFF000000u | 0x808080u; break; /* GRAY_BRUSH */
  case 3u:  f->rax = 0xFF000000u | 0x404040u; break; /* DKGRAY_BRUSH */
  case 4u:  f->rax = 0xFF000000u | 0x000000u; break; /* BLACK_BRUSH */
  case 5u:                                        /* NULL_BRUSH */
  case 7u:  f->rax = 0u; break;                   /* HOLLOW_BRUSH */
  case 6u:  f->rax = 0xFF000000u | 0xFFFFFFu; break; /* WHITE_PEN */
  case 8u:  f->rax = 0xFF000000u | 0x000000u; break; /* BLACK_PEN */
  case 9u:  f->rax = 0u; break;                     /* NULL_PEN */
  default:  f->rax = 0u; break;
  }
}

/* TEXTMETRICA for the 16-pixel cell this compositor draws text in: the
 * bitmap is one em tall, the face is fixed-pitch with an 8-pixel half-width
 * cell and a 16-pixel cell for CJK. A program that centres its text uses
 * tmHeight and tmAscent, so those two are the load-bearing numbers. */
static void api_get_text_metrics(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT8   tm[56];
  INT32  *l;
  UINT8  *b;

  if (t == NULL || f->rdx == 0u) {
    f->rax = 0u;
    return;
  }
  /* TEXTMETRICA for x64 is eleven LONGs (44 bytes) followed by nine BYTEs,
   * padded to 56; filling it as one blob keeps the two halves aligned with
   * what a program's compiler laid out. */
  memset(tm, 0, sizeof(tm));
  l = (INT32 *)(void *)tm;
  b = tm + 44;
  l[0] = 16;   /* tmHeight */
  l[1] = 13;   /* tmAscent */
  l[2] = 3;    /* tmDescent */
  l[3] = 0;    /* tmInternalLeading */
  l[4] = 0;    /* tmExternalLeading */
  l[5] = 8;    /* tmAveCharWidth */
  l[6] = 16;   /* tmMaxCharWidth */
  l[7] = 400;  /* tmWeight: FW_NORMAL */
  l[8] = 0;    /* tmOverhang */
  l[9] = 96;   /* tmDigitizedAspectX */
  l[10] = 96;  /* tmDigitizedAspectY */
  b[0] = 0x20; /* tmFirstChar */
  b[1] = 0x7E; /* tmLastChar */
  b[2] = '?';  /* tmDefaultChar */
  b[3] = ' ';  /* tmBreakChar */
  b[4] = 0;    /* tmItalic */
  b[5] = 0;    /* tmUnderlined */
  b[6] = 0;    /* tmStruckOut */
  b[7] = 0x30; /* tmPitchAndFamily: FF_MODERN, TMPF_FIXED_PITCH clear */
  b[8] = 134;  /* tmCharSet: GB2312 - the font carries the CJK block */

  if (user_copy(t->cr3, f->rdx, tm, sizeof(tm), 1) != 0) {
    f->rax = 0u;
    return;
  }
  f->rax = 1u;
}

static void api_invalidate_rect(trap_frame_t *f) {
  task_t      *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = gui_window(gu, (UINT32)f->rdi);

  if (w == NULL) {
    f->rax = 0u; /* not a window of ours: Windows answers FALSE */
    return;
  }
  /* The rectangle is ignored: the compositor repaints the whole client area,
   * which is what the one-frame display list can express anyway. */
  w->dirty = 1u;
  f->rax = 1u;
}

/* ---- thread-local storage --------------------------------------------- */

/* One bit per TEB TLS slot, process-wide because the layer runs one Win32
 * process. Bit 0 stays set: slot 0 belongs to the image's TLS directory,
 * which the loader fills from the PE TLS template (pe_tls); TlsAlloc must
 * not hand it out, so a compiler-emitted %fs-based module-TLS access reads
 * the template pointer instead of somebody else's value. */
static UINT64 g_tls_used = 1u;

static int win32_teb_read(task_t *t, UINT64 off, void *buf, UINT32 len) {
  if (t == NULL || t->teb_va == 0u) {
    return -1;
  }
  return user_copy(t->cr3, t->teb_va + off, buf, len, 0);
}

static int win32_teb_write(task_t *t, UINT64 off, const void *buf, UINT32 len) {
  if (t == NULL || t->teb_va == 0u) {
    return -1;
  }
  return user_copy(t->cr3, t->teb_va + off, (void *)buf, len, 1);
}

static int tls_slot_ptr(task_t *t, UINT32 index, UINT64 *out) {
  UINT64 v;
  UINT64 off = WIN32_TEB_TLS_OFF + (UINT64)index * 8u;

  if (index >= WIN32_TEB_TLS_SLOTS || win32_teb_read(t, off, &v, 8u) != 0) {
    return -1;
  }
  *out = v;
  return 0;
}

static void api_tls_alloc(trap_frame_t *f) {
  UINT32 i;

  /* TLS_OUT_OF_INDEXES (0xFFFFFFFF) is a failure the program is expected
   * to handle; a slot index is otherwise 0..63. */
  for (i = 1; i < WIN32_TEB_TLS_SLOTS; i++) {
    UINT64 bit = 1u << i;
    if ((g_tls_used & bit) == 0u) {
      g_tls_used |= bit;
      f->rax = i;
      return;
    }
  }
  f->rax = 0xFFFFFFFFu;
}

static void api_tls_free(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32  index = (UINT32)f->rdi;
  UINT64  zero = 0;

  if (index == 0u || index >= WIN32_TEB_TLS_SLOTS) {
    f->rax = 0;
    return;
  }
  /* Windows does not clear the slot, but leaving a stale pointer there
   * would be visible to the same index after it is reallocated. */
  (void)win32_teb_write(t, WIN32_TEB_TLS_OFF + (UINT64)index * 8u, &zero, 8u);
  g_tls_used &= ~(1u << index);
  f->rax = 1;
}

static void api_tls_get_value(trap_frame_t *f) {
  UINT64 v = 0;

  if ((g_tls_used & (1u << (UINT32)f->rdi)) == 0u) {
    f->rax = 0; /* a free index reads as null, as on Windows */
    return;
  }
  if (tls_slot_ptr(sched_current(), (UINT32)f->rdi, &v) != 0) {
    f->rax = 0;
    return;
  }
  f->rax = v;
}

static void api_tls_set_value(trap_frame_t *f) {
  UINT32 index = (UINT32)f->rdi;
  UINT64 value = f->rdx;

  if (index >= WIN32_TEB_TLS_SLOTS ||
      (g_tls_used & (1u << index)) == 0u) {
    f->rax = 0;
    return;
  }
  if (win32_teb_write(sched_current(), WIN32_TEB_TLS_OFF + (UINT64)index * 8u,
                      &value, 8u) != 0) {
    f->rax = 0;
    return;
  }
  f->rax = 1;
}

/* ---- screen metrics ---------------------------------------------------- */

static void api_get_system_metrics(trap_frame_t *f) {
  const nd_display_t *d = nd_display();
  UINT64              w = (d != NULL && d->available) ? d->width : 1024u;
  UINT64              h = (d != NULL && d->available) ? d->height : 768u;

  switch ((UINT32)f->rdi) {
  case 0u:  f->rax = w;  break; /* SM_CXSCREEN */
  case 1u:  f->rax = h;  break; /* SM_CYSCREEN */
  case 2u:  f->rax = 1;  break; /* SM_CXVSCROLL */
  case 3u:  f->rax = 1;  break; /* SM_CYHSCROLL */
  case 5u:  f->rax = 1;  break; /* SM_CXBORDER */
  case 6u:  f->rax = 1;  break; /* SM_CYBORDER */
  case 11u: f->rax = 72; break; /* SM_CXICON */
  case 12u: f->rax = 72; break; /* SM_CYICON */
  case 19u: f->rax = 32; break; /* SM_CXSMICON */
  case 20u: f->rax = 32; break; /* SM_CYSMICON */
  case 21u: f->rax = 32; break; /* SM_CYCAPTION */
  case 23u: f->rax = 24; break; /* SM_CXSIZE */
  case 24u: f->rax = 24; break; /* SM_CYSIZE */
  case 45u: f->rax = 32; break; /* SM_CXDRAG */
  case 46u: f->rax = 32; break; /* SM_CYDRAG */
  default:  f->rax = 0;  break;
  }
}

/* Drop every window and every class a dying process left behind. A window
 * outliving its client would keep a slot in the WM's table forever, and
 * the desktop would show a frame nobody can paint or close. */
static void win32_gui_owner_exit(UINT64 pid) {
  win32_gui_t *gu = gui_state(pid, 0);
  UINT32       i;

  if (gu == NULL) {
    return;
  }
  for (i = 0; i < WIN32_GUI_MAX_WINDOWS; i++) {
    if (gu->wnd[i].used) {
      (void)nwm_owner_destroy(pid, gu->wnd[i].win);
    }
  }
  memset(gu, 0, sizeof(*gu));
}

void win32_syscall(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32  api;


  /* A WOW32 task reaches this table through wow32_syscall(), which builds a
   * translated frame with the API id in R10. It uses the same handlers, so
   * accept both compatibility ABIs here. */
  if (t == NULL ||
      (t->abi != TASK_ABI_WIN32 && t->abi != TASK_ABI_WOW32)) {
    f->rax = (UINT64)-1;
    return;
  }
  api = (UINT32)f->r10;

  /* A replay after a park carries the timeout in wait_err. Sleep is the
   * only caller that parks, so a cleared wait_err here means the sleep is
   * over; success is what Windows returns (void, but RAX is defined). */
  if (t->wait_err != 0) {
    t->wait_err = 0;
    if (api == WIN32_API_SLEEP) {
      f->rax = 0;
      return;
    }
  }

  switch (api) {
  case WIN32_API_EXIT_PROCESS:
    api_exit(f);
    return;
  case WIN32_API_GET_STD_HANDLE:
    api_get_std_handle(f);
    return;
  case WIN32_API_WRITE_FILE:
  case WIN32_API_WRITE_CONSOLE:
    api_write(f);
    return;
  case WIN32_API_SLEEP:
    api_sleep(f);
    return;
  case WIN32_API_GET_TICK_COUNT64:
    api_ticks(f, 1);
    return;
  case WIN32_API_GET_TICK_COUNT:
    api_ticks(f, 0);
    return;
  case WIN32_API_GET_LAST_ERROR:
    f->rax = t->win32_last_error;
    return;
  case WIN32_API_SET_LAST_ERROR:
    t->win32_last_error = (UINT32)f->rdi;
    f->rax = 0;
    return;
  case WIN32_API_GET_COMMAND_LINE:
    f->rax = WIN32_ARGV_VA;
    return;
  case WIN32_API_GET_MODULE_HANDLE:
    api_get_module_handle_a(f);
    return;
  case WIN32_API_REG_OPEN_KEY_EX:
    api_reg_open(f);
    return;
  case WIN32_API_REG_QUERY_VALUE_EX:
    api_reg_query(f);
    return;
  case WIN32_API_REG_SET_VALUE_EX:
    api_reg_set(f);
    return;
  case WIN32_API_GET_MODULE_FILE_NAME:
    api_module_file_name(f);
    return;
  case WIN32_API_VIRTUAL_ALLOC:
    api_virtual_alloc(f);
    return;
  case WIN32_API_VIRTUAL_FREE:
    api_virtual_free(f);
    return;
  case WIN32_API_GET_PROCESS_HEAP:
    api_get_process_heap(f);
    return;
  case WIN32_API_HEAP_ALLOC:
    api_heap_alloc(f);
    return;
  case WIN32_API_HEAP_FREE:
    api_heap_free(f);
    return;
  case WIN32_API_GET_SYSTEM_TIME:
    api_system_time(f);
    return;
  case WIN32_API_GET_LOCAL_TIME:
    api_local_time(f);
    return;
  case WIN32_API_QUERY_PERFORMANCE_COUNTER:
    api_qpc(f);
    return;
  case WIN32_API_QUERY_PERFORMANCE_FREQUENCY:
    api_qpf(f);
    return;
  case WIN32_API_GET_CURRENT_PROCESS_ID:
  case WIN32_API_GET_CURRENT_THREAD_ID:
    api_ids(f);
    return;
  case WIN32_API_IS_DEBUGGER_PRESENT:
    f->rax = 0u;
    return;
  case WIN32_API_GET_SYSTEM_INFO:
    api_system_info(f);
    return;
  case WIN32_API_SET_UNHANDLED_EXCEPTION_FILTER:
    api_set_filter(f);
    return;
  case WIN32_API_REG_CLOSE_KEY:
    api_reg_close(f);
    return;
  case WIN32_API_REGISTER_CLASS:
    api_register_class(f);
    return;
  case WIN32_API_CREATE_WINDOW:
    api_create_window(f);
    return;
  case WIN32_API_DESTROY_WINDOW:
    api_destroy_window(f);
    return;
  case WIN32_API_SHOW_WINDOW:
    api_show_window(f);
    return;
  case WIN32_API_GET_MESSAGE:
    api_get_message(f);
    return;
  case WIN32_API_PEEK_MESSAGE:
    api_peek_message(f);
    return;
  case WIN32_API_DISPATCH_MESSAGE:
  case WIN32_API_DEF_WINDOW_PROC:
    api_def_window_proc(f);
    return;
  case WIN32_API_TRANSLATE_MESSAGE:
    api_translate_message(f);
    return;
  case WIN32_API_GET_CLIENT_RECT:
    api_get_client_rect(f);
    return;
  case WIN32_API_GET_DC:
  case WIN32_API_BEGIN_PAINT:
    api_begin_frame(f);
    return;
  case WIN32_API_RELEASE_DC:
  case WIN32_API_END_PAINT:
    api_end_frame(f);
    return;
  case WIN32_API_FILL_RECT:
    api_fill_rect(f);
    return;
  case WIN32_API_TEXT_OUT:
    api_text_out(f);
    return;
  case WIN32_API_SET_TEXT_COLOR:
    api_set_text_color(f);
    return;
  case WIN32_API_CREATE_SOLID_BRUSH:
    api_create_solid_brush(f);
    return;
  case WIN32_API_TLS_ALLOC:
    api_tls_alloc(f);
    return;
  case WIN32_API_TLS_FREE:
    api_tls_free(f);
    return;
  case WIN32_API_TLS_GET_VALUE:
    api_tls_get_value(f);
    return;
  case WIN32_API_TLS_SET_VALUE:
    api_tls_set_value(f);
    return;
  case WIN32_API_GET_SYSTEM_METRICS:
    api_get_system_metrics(f);
    return;
  case WIN32_API_INVALIDATE_RECT:
    api_invalidate_rect(f);
    return;
  case WIN32_API_GET_STOCK_OBJECT:
    api_get_stock_object(f);
    return;
  case WIN32_API_GET_TEXT_METRICS:
    api_get_text_metrics(f);
    return;
  case WIN32_API_SET_BK_MODE:
    api_set_bk_mode(f);
    return;
  case WIN32_API_SET_BK_COLOR:
    api_set_bk_color(f);
    return;
  case WIN32_API_GET_TEXT_COLOR:
    api_get_text_color(f);
    return;
  case WIN32_API_MOVE_TO_EX:
    api_move_to_ex(f);
    return;
  case WIN32_API_LINE_TO:
    api_line_to(f);
    return;
  case WIN32_API_RECTANGLE:
    api_rectangle(f);
    return;
  case WIN32_API_ELLIPSE:
    api_ellipse(f);
    return;
  case WIN32_API_SET_PIXEL:
    api_set_pixel(f);
    return;
  case WIN32_API_PAT_BLT:
    api_pat_blt(f);
    return;
  case WIN32_API_CREATE_PEN:
    api_create_pen(f);
    return;
  case WIN32_API_SELECT_OBJECT:
    api_select_object(f);
    return;
  case WIN32_API_DELETE_OBJECT:
    api_delete_object(f);
    return;
  case WIN32_API_POST_QUIT_MESSAGE:
    api_post_quit_message(f);
    return;
  case WIN32_API_UPDATE_WINDOW:
    api_update_window(f);
    return;
  case WIN32_API_SET_WINDOW_TEXT:
    api_set_window_text(f);
    return;
  case WIN32_API_GET_WINDOW_TEXT:
    api_get_window_text(f);
    return;
  case WIN32_API_POST_MESSAGE:
    api_post_message(f);
    return;
  case WIN32_API_SEND_MESSAGE:
    api_send_message(f);
    return;
  case WIN32_API_SET_TIMER:
    api_set_timer(f);
    return;
  case WIN32_API_KILL_TIMER:
    api_kill_timer(f);
    return;
  case WIN32_API_GET_WINDOW_RECT:
    api_get_window_rect(f);
    return;
  case WIN32_API_CLIENT_TO_SCREEN:
    api_client_to_screen(f);
    return;
  case WIN32_API_SCREEN_TO_CLIENT:
    api_screen_to_client(f);
    return;
  case WIN32_API_GET_CURSOR_POS:
    api_get_cursor_pos(f);
    return;
  case WIN32_API_GET_WINDOW_LONG:
    api_get_window_long(f);
    return;
  case WIN32_API_SET_WINDOW_LONG:
    api_set_window_long(f);
    return;
  case WIN32_API_GET_TEXT_EXTENT_POINT:
    api_get_text_extent_point(f);
    return;
  case WIN32_API_SET_TEXT_ALIGN:
    api_set_text_align(f);
    return;
  case WIN32_API_GET_TEXT_ALIGN:
    api_get_text_align(f);
    return;
  case WIN32_API_DRAW_TEXT:
    api_draw_text(f);
    return;
  case WIN32_API_GET_TEXT_FACE:
    api_get_text_face(f);
    return;
  case WIN32_API_SET_TEXT_CHAR_EXTRA:
    api_set_text_char_extra(f);
    return;
  case WIN32_API_CREATE_FILE:
    api_create_file(f);
    return;
  case WIN32_API_READ_FILE:
    api_read_file(f);
    return;
  case WIN32_API_CLOSE_HANDLE:
    api_close_handle(f);
    return;
  case WIN32_API_GET_FILE_SIZE:
    api_get_file_size(f);
    return;
  case WIN32_API_GET_FILE_ATTRIBUTES:
    api_get_file_attributes(f);
    return;
  case WIN32_API_DELETE_FILE:
    api_delete_file(f);
    return;
  case WIN32_API_CREATE_DIRECTORY:
    api_create_directory(f);
    return;
  case WIN32_API_FIND_FIRST:
    api_find_first(f);
    return;
  case WIN32_API_FIND_NEXT:
    api_find_next(f);
    return;
  case WIN32_API_FIND_CLOSE:
    api_find_close(f);
    return;
  case WIN32_API_LOAD_LIBRARY:
    api_load_library(f);
    return;
  case WIN32_API_GET_PROC_ADDRESS:
    api_get_proc_address(f);
    return;
  case WIN32_API_GET_VERSION:
    api_get_version(f);
    return;
  case WIN32_API_GET_VERSION_EX:
    api_get_version_ex(f);
    return;
  case WIN32_API_IS_WOW64_PROCESS:
    api_is_wow64(f);
    return;
  case WIN32_API_GET_CURRENT_PROCESS:
    api_get_current_process(f);
    return;
  case WIN32_API_FREE_LIBRARY:
    api_free_library(f);
    return;
  case WIN32_API_MOVE_WINDOW:
    api_move_window(f);
    return;
  case WIN32_API_SET_FOCUS:
    api_set_focus(f);
    return;
  case WIN32_API_GET_FOCUS:
    api_get_focus(f);
    return;
  case WIN32_API_WSA_STARTUP:
    api_wsa_startup(f);
    return;
  case WIN32_API_WSA_CLEANUP:
    api_wsa_cleanup(f);
    return;
  case WIN32_API_WSA_GET_LAST_ERROR:
    api_wsa_get_last_error(f);
    return;
  case WIN32_API_WSA_SET_LAST_ERROR:
    api_wsa_set_last_error(f);
    return;
  case WIN32_API_SOCKET:
    api_socket(f);
    return;
  case WIN32_API_CONNECT:
    api_connect(f);
    return;
  case WIN32_API_SEND:
    api_send(f);
    return;
  case WIN32_API_RECV:
    api_recv(f);
    return;
  case WIN32_API_BIND:
  case WIN32_API_LISTEN:
  case WIN32_API_ACCEPT:
  case WIN32_API_SELECT:
  case WIN32_API_IOCTLSOCKET:
    api_socket_unsupported(f);
    return;
  case WIN32_API_CLOSESOCKET:
    api_closesocket(f);
    return;
  case WIN32_API_GETHOSTBYNAME:
    api_gethostbyname(f);
    return;
  case WIN32_API_GETADDRINFO:
    api_getaddrinfo(f);
    return;
  case WIN32_API_FREEADDRINFO:
    api_freeaddrinfo(f);
    return;
  case WIN32_API_INET_ADDR:
    api_inet_addr(f);
    return;
  case WIN32_API_INET_NTOA:
    api_inet_ntoa(f);
    return;
  case WIN32_API_GET_DLG_ITEM:
    api_get_dlg_item(f);
    return;
  case WIN32_API_MESSAGE_BOX:
    api_message_box(f);
    return;
  case WIN32_API_CREATE_MENU:
  case WIN32_API_CREATE_POPUP_MENU:
    api_create_menu(f);
    return;
  case WIN32_API_APPEND_MENU:
    api_append_menu(f);
    return;
  case WIN32_API_GET_MENU_ITEM_COUNT:
    api_get_menu_item_count(f);
    return;
  case WIN32_API_SET_MENU:
    api_set_menu(f);
    return;
  case WIN32_API_GET_MENU:
    api_get_menu(f);
    return;
  case WIN32_API_DESTROY_MENU:
    api_destroy_menu(f);
    return;
  case WIN32_API_DRAW_MENU_BAR:
    api_draw_menu_bar(f);
    return;
  case WIN32_API_TRACK_POPUP_MENU:
    api_track_popup_menu(f);
    return;
  case WIN32_API_SET_CONSOLE_TEXT_ATTR:
    api_set_console_text_attr(f);
    return;
  case WIN32_API_FIND_RESOURCE:
    api_find_resource(f);
    return;
  case WIN32_API_LOAD_RESOURCE:
    api_load_resource(f);
    return;
  case WIN32_API_LOCK_RESOURCE:
    api_lock_resource(f);
    return;
  case WIN32_API_SIZE_OF_RESOURCE:
    api_size_of_resource(f);
    return;
  case WIN32_API_LOAD_STRING:
    api_load_string(f);
    return;
  default:
    if (api >= WIN32_API_GET_MODULE_HANDLE_W) {
      win32_api_ext(t, f, api);
      return;
    }
    t->win32_last_error = WIN32_ERROR_INVALID_PARAM;
    f->rax = (UINT64)-1;
    return;
  }
}

/* ---- import resolution ------------------------------------------------- */

int win32_api_lookup(const char *dll, const char *func) {
  UINT32 i;
  int fallback = -1;

  for (i = 0; i < sizeof(g_api) / sizeof(g_api[0]); i++) {
    if (ci_equal(g_api[i].dll, dll) && text_equal(g_api[i].fn, func)) {
      /* The id, not the row number: two names may share one entry point
       * (GetLocalTime / GetSystemTime), and the dispatcher switches on the
       * id. Returning the row index worked only while the table happened to
       * be one row per id, which stopped being true the moment a bad import
       * was dropped. */
      if (g_api[i].id >= WIN32_API_COUNT) {
        return -1;
      }
      return (int)g_api[i].id;
    }
  }

  /* The DLL column is bookkeeping, not a contract. Windows forwards
     several of these between modules - FillRect is a USER32 export that
     most compilers import from GDI32, and a program that links against
     either must work - so a name that exists under one DLL is accepted
     under another. An exact match above always wins. */
  for (i = 0; i < sizeof(g_api) / sizeof(g_api[0]); i++) {
    if (!text_equal(g_api[i].fn, func) || g_api[i].id >= WIN32_API_COUNT) {
      continue;
    }
    if (fallback < 0) {
      fallback = (int)g_api[i].id;
    }
  }
  return fallback;
}

/* ---- built-in DLL names, CRT data symbols and text helpers ------------- */

static const char *const g_builtin_dlls[] = {
  "kernel32.dll", "user32.dll", "gdi32.dll", "advapi32.dll", "ws2_32.dll",
  "shell32.dll", "ole32.dll", "msvcrt.dll", "ucrtbase.dll", "ntdll.dll",
  "oleaut32.dll", "comctl32.dll", "comdlg32.dll", "shlwapi.dll",
  "version.dll", "wininet.dll", "winhttp.dll", "vcruntime140.dll",
  "msvcp140.dll", "imm32.dll", "uxtheme.dll", "dwmapi.dll", "winmm.dll",
};

static const char *win32_builtin_dll_name(UINT32 index) {
  if (index == 0u || index > sizeof(g_builtin_dlls) / sizeof(g_builtin_dlls[0])) {
    return NULL;
  }
  return g_builtin_dlls[index - 1u];
}

static int win32_starts_ci(const char *s, const char *prefix) {
  while (*prefix != '\0') {
    if (lower(*s) != lower(*prefix)) {
      return 0;
    }
    s++;
    prefix++;
  }
  return 1;
}

/* Basename of a DLL name, lowercased and with a .dll suffix added when the
 * caller omitted it. */
static int win32_dll_base_name(const char *name, char *out, UINT32 cap) {
  const char *base = name;
  const char *p;
  UINT32 n = 0u;
  int dot = 0;

  if (name == NULL || cap < 8u) {
    return -1;
  }
  for (p = name; *p != '\0'; p++) {
    if (*p == '/' || *p == '\\' || *p == ':') {
      base = p + 1;
    }
  }
  while (base[n] != '\0' && base[n] != '/' && base[n] != '\\' &&
         n + 6u < cap) {
    char c = lower(base[n]);
    out[n++] = c;
    if (c == '.') {
      dot = 1;
    }
  }
  out[n] = '\0';
  if (!dot) {
    copy_text(out + n, cap - n, ".dll");
  }
  return 0;
}

int win32_builtin_dll(const char *name) {
  char base[64];
  UINT32 i;

  if (win32_dll_base_name(name, base, sizeof(base)) != 0) {
    return 0;
  }
  for (i = 0u; i < sizeof(g_builtin_dlls) / sizeof(g_builtin_dlls[0]); i++) {
    if (text_equal(base, g_builtin_dlls[i])) {
      return 1;
    }
  }
  if (win32_starts_ci(base, "api-ms-win-") ||
      win32_starts_ci(base, "ext-ms-win-") ||
      win32_starts_ci(base, "api-ms-onecore")) {
    return 1;
  }
  return 0;
}

static UINT64 win32_builtin_handle(const char *name) {
  char base[64];
  UINT32 i;

  if (win32_dll_base_name(name, base, sizeof(base)) != 0) {
    return 0u;
  }
  for (i = 0u; i < sizeof(g_builtin_dlls) / sizeof(g_builtin_dlls[0]); i++) {
    if (text_equal(base, g_builtin_dlls[i])) {
      return (UINT64)(WIN32_DLL_HANDLE | (i + 1u));
    }
  }
  if (win32_starts_ci(base, "api-ms-win-crt")) {
    for (i = 0u; i < sizeof(g_builtin_dlls) / sizeof(g_builtin_dlls[0]); i++) {
      if (text_equal(g_builtin_dlls[i], "msvcrt.dll")) {
        return (UINT64)(WIN32_DLL_HANDLE | (i + 1u));
      }
    }
  }
  if (win32_starts_ci(base, "api-ms-win-") ||
      win32_starts_ci(base, "ext-ms-win-") ||
      win32_starts_ci(base, "api-ms-onecore")) {
    return (UINT64)(WIN32_DLL_HANDLE | 1u); /* kernel32 */
  }
  return 0u;
}

UINT64 win32_data_symbol(const char *dll, const char *name) {
  (void)dll;
  if (name == NULL) {
    return 0u;
  }
  if (text_equal(name, "_commode")) {
    return WIN32_DATA_VA + WIN32_DATA_COMMODE_OFF;
  }
  if (text_equal(name, "_fmode")) {
    return WIN32_DATA_VA + WIN32_DATA_FMODE_OFF;
  }
  if (text_equal(name, "__initenv")) {
    return WIN32_DATA_VA + WIN32_DATA_INITENV_OFF;
  }
  if (text_equal(name, "__argc")) {
    return WIN32_DATA_VA + WIN32_DATA_ARGC_OFF;
  }
  if (text_equal(name, "__argv")) {
    return WIN32_DATA_VA + WIN32_DATA_ARGV_OFF;
  }
  return 0u;
}

/* Read a UTF-16 string from user space into `out`, up to cap-1 code units. */
static int win32_read_wide(task_t *t, UINT64 va, UINT16 *out, UINT32 cap) {
  UINT32 i;

  if (t == NULL || out == NULL || cap == 0u) {
    return -1;
  }
  if (va == 0u) {
    out[0] = 0u;
    return 0;
  }
  for (i = 0u; i + 1u < cap; i++) {
    UINT16 c = 0u;

    if (user_copy(t->cr3, va + (UINT64)i * 2u, &c, 2u, 0) != 0) {
      out[0] = 0u;
      return -1;
    }
    out[i] = c;
    if (c == 0u) {
      return (int)i;
    }
  }
  out[cap - 1u] = 0u;
  return (int)(cap - 1u);
}

/* UTF-16 (BMP; unpaired surrogates become '?') to UTF-8. Always terminates
 * when cap > 0. Returns the byte count excluding the terminator. */
static UINT32 win32_wide_to_utf8(const UINT16 *w, UINT32 wn, char *out,
                                 UINT32 cap) {
  UINT32 i;
  UINT32 n = 0u;

  if (cap == 0u) {
    return 0u;
  }
  for (i = 0u; i < wn; i++) {
    UINT32 cp = w[i];
    UINT8  bytes[4];
    UINT32 bn = 0u;
    UINT32 k;

    if (cp == 0u) {
      break;
    }
    if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1u < wn &&
        w[i + 1u] >= 0xDC00u && w[i + 1u] <= 0xDFFFu) {
      cp = 0x10000u + ((cp - 0xD800u) << 10) + (w[++i] - 0xDC00u);
    }
    if (cp < 0x80u) {
      bytes[0] = (UINT8)cp;
      bn = 1u;
    } else if (cp < 0x800u) {
      bytes[0] = (UINT8)(0xC0u | (cp >> 6));
      bytes[1] = (UINT8)(0x80u | (cp & 0x3Fu));
      bn = 2u;
    } else if (cp < 0x10000u) {
      bytes[0] = (UINT8)(0xE0u | (cp >> 12));
      bytes[1] = (UINT8)(0x80u | ((cp >> 6) & 0x3Fu));
      bytes[2] = (UINT8)(0x80u | (cp & 0x3Fu));
      bn = 3u;
    } else {
      bytes[0] = (UINT8)(0xF0u | (cp >> 18));
      bytes[1] = (UINT8)(0x80u | ((cp >> 12) & 0x3Fu));
      bytes[2] = (UINT8)(0x80u | ((cp >> 6) & 0x3Fu));
      bytes[3] = (UINT8)(0x80u | (cp & 0x3Fu));
      bn = 4u;
    }
    for (k = 0u; k < bn; k++) {
      if (n + 1u < cap) {
        out[n++] = (char)bytes[k];
      }
    }
  }
  out[n] = '\0';
  return n;
}

/* UTF-8 to UTF-16. Returns the number of code units written (excluding the
 * terminator if room), capped at wcap. */
static UINT32 win32_utf8_to_wide(const char *s, UINT32 sn, UINT16 *out,
                                 UINT32 wcap) {
  UINT32 i = 0u;
  UINT32 n = 0u;

  while (i < sn && s[i] != '\0') {
    UINT8  c = (UINT8)s[i];
    UINT32 cp = c;
    UINT32 extra = 0u;

    if (c >= 0xF0u) {
      cp = c & 0x07u;
      extra = 3u;
    } else if (c >= 0xE0u) {
      cp = c & 0x0Fu;
      extra = 2u;
    } else if (c >= 0xC0u) {
      cp = c & 0x1Fu;
      extra = 1u;
    }
    i++;
    while (extra > 0u && i < sn) {
      UINT8 d = (UINT8)s[i];

      if ((d & 0xC0u) != 0x80u) {
        break;
      }
      cp = (cp << 6) | (d & 0x3Fu);
      i++;
      extra--;
    }
    if (cp >= 0x10000u) {
      if (n + 2u <= wcap) {
        cp -= 0x10000u;
        out[n++] = (UINT16)(0xD800u + (cp >> 10));
        out[n++] = (UINT16)(0xDC00u + (cp & 0x3FFu));
      }
    } else if (n < wcap) {
      out[n++] = (UINT16)cp;
    }
  }
  return n;
}

static int win32_read_wide_utf8(task_t *t, UINT64 va, char *out, UINT32 cap) {
  UINT16 w[512];
  int    rn;
  UINT32 wn;

  if (out == NULL || cap == 0u) {
    return -1;
  }
  out[0] = '\0';
  if (va == 0u) {
    return 0;
  }
  rn = win32_read_wide(t, va, w, sizeof(w) / sizeof(w[0]));
  if (rn < 0) {
    return -1;
  }
  wn = win32_wide_to_utf8(w, (UINT32)rn, out, cap);
  (void)wn;
  return 0;
}

static int win32_write_wide_utf8(task_t *t, UINT64 va, const char *s,
                                 UINT32 cap_wchars, UINT32 *out_chars) {
  UINT16 w[512];
  UINT32 n;
  UINT32 i;
  UINT32 sn = 0u;

  if (t == NULL || va == 0u || cap_wchars == 0u) {
    return -1;
  }
  while (s[sn] != '\0') {
    sn++;
  }
  n = win32_utf8_to_wide(s, sn, w, sizeof(w) / sizeof(w[0]) - 1u);
  if (n >= cap_wchars) {
    n = cap_wchars - 1u;
  }
  w[n] = 0u;
  for (i = 0u; i <= n; i++) {
    if (user_copy(t->cr3, va + (UINT64)i * 2u, &w[i], 2u, 1) != 0) {
      return -1;
    }
  }
  if (out_chars != NULL) {
    *out_chars = n;
  }
  return 0;
}

static int win32_path_wide(task_t *t, UINT64 va, char *out, UINT32 cap) {
  char    tmp[VFS_PATH_MAX];
  char    abs[VFS_PATH_MAX];
  char    resolved[VFS_PATH_MAX];

  if (win32_read_wide_utf8(t, va, tmp, sizeof(tmp)) != 0) {
    return -1;
  }
  if (win32_norm_path(tmp, win32_cwd_get(t->pid), abs, sizeof(abs)) != 0) {
    return -1;
  }
  if (win32_fs_resolve_ci(abs, resolved, sizeof(resolved), NULL) == 0) {
    copy_text(out, cap, resolved);
  } else {
    copy_text(out, cap, abs);
  }
  return 0;
}

/* Convert a canonical VFS path under the Win10 prefix to the C:\ spelling
 * programs expect from GetModuleFileName/GetFullPathName. */
static void win32_display_path(const char *vfs, char *out, UINT32 cap) {
  static const char prefix[] = "/Users/alice/.winprefix";
  UINT32 plen = 0u;

  while (prefix[plen] != '\0') {
    plen++;
  }
  if (plen > 0u) {
    UINT32 i = 0u;

    while (i < plen && vfs[i] != '\0' && lower(vfs[i]) == lower(prefix[i])) {
      i++;
    }
    if (i == plen && (vfs[i] == '\0' || vfs[i] == '/')) {
      UINT32 n = 0u;

      if (cap < 4u) {
        return;
      }
      out[n++] = 'C';
      out[n++] = ':';
      out[n++] = '\\';
      {
        const char *p = vfs + i;
        int first = 1;

        while (*p != '\0' && n + 1u < cap) {
          if (*p == '/') {
            if (!first) {
              out[n++] = '\\';
            }
          } else {
            out[n++] = *p;
          }
          first = 0;
          p++;
        }
      }
      out[n] = '\0';
      return;
    }
  }
  if (vfs[0] == '/') {
    UINT32 n = 0u;

    if (cap < 4u) {
      return;
    }
    out[n++] = 'C';
    out[n++] = ':';
    while (*vfs != '\0' && n + 1u < cap) {
      out[n++] = (*vfs == '/') ? '\\' : *vfs;
      vfs++;
    }
    out[n] = '\0';
  } else {
    copy_text(out, cap, vfs);
  }
}

/* ---- UTC / FILETIME helpers -------------------------------------------- */

static int win32_is_leap(UINT32 y) {
  return (y % 4u == 0u && (y % 100u != 0u || y % 400u == 0u));
}

static UINT64 win32_days_since_1970(UINT32 y, UINT32 m, UINT32 d) {
  static const UINT16 before[12] = {0, 31, 59, 90, 120, 151,
                                    181, 212, 243, 273, 304, 334};
  UINT64 days = 0u;
  UINT32 yy;

  if (y < 1970u) {
    return 0u;
  }
  if (m < 1u || m > 12u || d < 1u || d > 31u) {
    return 0u;
  }
  for (yy = 1970u; yy < y; yy++) {
    days += win32_is_leap(yy) ? 366u : 365u;
  }
  days += before[m - 1u];
  if (m > 2u && win32_is_leap(y)) {
    days++;
  }
  days += (UINT64)(d - 1u);
  return days;
}

static UINT64 win32_filetime_from_st(const UINT16 st[8]) {
  UINT64 days = win32_days_since_1970(st[0], st[1], st[3]);
  UINT64 secs;

  /* 1601-01-01 to 1970-01-01 is 134774 days. */
  days += 134774ULL;
  secs = days * 86400ULL + (UINT64)st[4] * 3600ULL +
         (UINT64)st[5] * 60ULL + (UINT64)st[6];
  return secs * 10000000ULL + (UINT64)(st[7] % 1000u) * 10000ULL;
}

static UINT64 win32_unix_time(void) {
  UINT16 st[8];

  win32_fill_time(st, 0);
  return win32_days_since_1970(st[0], st[1], st[3]) * 86400ULL +
         (UINT64)st[4] * 3600ULL + (UINT64)st[5] * 60ULL + (UINT64)st[6];
}

/* ---- module helpers ----------------------------------------------------- */

static UINT64 win32_get_module_handle_impl(task_t *t, const char *name) {
  if (t == NULL) {
    return 0u;
  }
  if (name == NULL || name[0] == '\0') {
    return t->win32_image_base;
  }
  if (win32_builtin_dll(name)) {
    return win32_builtin_handle(name);
  }
  if (t->abi == TASK_ABI_WIN32) {
    return pe_dll_get_module(t, name);
  }
  return 0u;
}

/* Put a UTF-8 path into a fixed scratch slot of the argv page so an A-path
 * handler can be reused from a W entry point. */
static UINT64 win32_put_scratch(task_t *t, const char *s) {
  UINT64 va = WIN32_ARGV_VA + 0x800ULL;
  UINT32 n = 0u;

  if (t == NULL || s == NULL) {
    return 0u;
  }
  while (s[n] != '\0' && n < 0x700u) {
    n++;
  }
  if (n >= 0x700u || user_copy(t->cr3, va, (void *)s, n + 1u, 1) != 0) {
    return 0u;
  }
  return va;
}

/* Second scratch slot at 0x300, clear of the argv array (0x000..0x210) and
 * of the first slot at 0x800. Used by the two-path Unicode wrappers such as
 * MoveFileW/CopyFileW. */
static UINT64 win32_put_scratch2(task_t *t, const char *s) {
  UINT64 va = WIN32_ARGV_VA + 0x300ULL;
  UINT32 n = 0u;

  if (t == NULL || s == NULL) {
    return 0u;
  }
  while (s[n] != '\0' && n < 0x480u) {
    n++;
  }
  if (n >= 0x480u || user_copy(t->cr3, va, (void *)s, n + 1u, 1) != 0) {
    return 0u;
  }
  return va;
}

static UINT32 win32_copy_out_a(task_t *t, UINT64 buf, UINT64 cap,
                               const char *s) {
  UINT32 len = 0u;
  UINT32 n;

  while (s[len] != '\0') {
    len++;
  }
  if (buf == 0u || cap == 0u) {
    return len;
  }
  n = (len < cap - 1u) ? len : (UINT32)(cap - 1u);
  if (n != 0u) {
    (void)user_copy(t->cr3, buf, (void *)s, n, 1);
  }
  {
    UINT8 z = 0u;

    (void)user_copy(t->cr3, buf + n, &z, 1u, 1);
  }
  return len;
}

static UINT32 win32_copy_out_w(task_t *t, UINT64 buf, UINT64 cap,
                               const char *s) {
  UINT16 w[512];
  UINT32 sn = 0u;
  UINT32 n;
  UINT32 i;

  while (s[sn] != '\0') {
    sn++;
  }
  n = win32_utf8_to_wide(s, sn, w, sizeof(w) / sizeof(w[0]));
  if (buf == 0u || cap == 0u) {
    return n;
  }
  if (n > cap - 1u) {
    n = (UINT32)(cap - 1u);
  }
  for (i = 0u; i < n; i++) {
    (void)user_copy(t->cr3, buf + (UINT64)i * 2u, &w[i], 2u, 1);
  }
  {
    UINT16 z = 0u;

    (void)user_copy(t->cr3, buf + (UINT64)n * 2u, &z, 2u, 1);
  }
  return n;
}

static void win32_console_emit(const char *buf, UINT32 len) {
  char chunk[129];

  while (len > 0u) {
    UINT32 n = (len > 128u) ? 128u : len;
    UINT32 i;

    for (i = 0u; i < n; i++) {
      chunk[i] = buf[i];
    }
    chunk[n] = '\0';
    kputs(chunk);
    buf += n;
    len -= n;
  }
}

static const char *const g_env_keys[] = {
  "SYSTEMROOT", "WINDIR", "SYSTEMDRIVE", "HOMEDRIVE", "HOMEPATH",
  "USERPROFILE", "APPDATA", "LOCALAPPDATA", "TEMP", "TMP", "PATH",
  "USERNAME", "COMPUTERNAME", "OS", "NUMBER_OF_PROCESSORS",
  "PROGRAMFILES", "PROGRAMFILES(X86)", "PROGRAMDATA", "COMSPEC",
};

static const char *const g_env_vals[] = {
  "C:\\Windows", "C:\\Windows", "C:", "C:", "\\Users\\alice",
  "C:\\Users\\alice", "C:\\Users\\alice\\AppData\\Roaming",
  "C:\\Users\\alice\\AppData\\Local",
  "C:\\Users\\alice\\AppData\\Local\\Temp",
  "C:\\Users\\alice\\AppData\\Local\\Temp",
  "C:\\Windows\\System32;C:\\Windows", "alice", "NOVUS", "Windows_NT",
  "1", "C:\\Program Files", "C:\\Program Files (x86)",
  "C:\\ProgramData", "C:\\Windows\\System32\\cmd.exe",
};

#define WIN32_ENV_COUNT (sizeof(g_env_keys) / sizeof(g_env_keys[0]))

static const char *win32_env_lookup_n(const char *name, UINT32 nlen) {
  UINT32 i;

  for (i = 0u; i < WIN32_ENV_COUNT; i++) {
    UINT32 j = 0u;

    while (j < nlen && g_env_keys[i][j] != '\0' &&
           (g_env_keys[i][j] == name[j] ||
            (g_env_keys[i][j] >= 'a' && g_env_keys[i][j] <= 'z' &&
             g_env_keys[i][j] - 32 == name[j]) ||
            (g_env_keys[i][j] >= 'A' && g_env_keys[i][j] <= 'Z' &&
             g_env_keys[i][j] + 32 == name[j]))) {
      j++;
    }
    if (j == nlen && g_env_keys[i][j] == '\0') {
      return g_env_vals[i];
    }
  }
  return NULL;
}

static const char *win32_env_lookup(const char *name) {
  UINT32 n = 0u;

  while (name[n] != '\0') {
    n++;
  }
  return win32_env_lookup_n(name, n);
}

static int win32_handle_slot(trap_frame_t *f, task_t *t, UINT32 *slot_out) {
  UINT32 h = (UINT32)f->rdi;
  UINT32 slot = h & 0xFFu;

  if (t == NULL || h < WIN32_FILE_HANDLE || slot >= WIN32_FILE_SLOTS ||
      TASK_FD(t)->fd[slot].used == 0u) {
    if (t != NULL) {
      t->win32_last_error = WIN32_ERROR_INVALID_HANDLE;
    }
    return -1;
  }
  *slot_out = slot;
  return 0;
}

static void api_get_module_handle_a(trap_frame_t *f) {
  task_t *t = sched_current();
  char    name[VFS_PATH_MAX];

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  if (f->rdi == 0u) {
    f->rax = t->win32_image_base;
    return;
  }
  if (read_user_str(t->cr3, f->rdi, name, sizeof(name)) != 0) {
    f->rax = 0u;
    return;
  }
  f->rax = win32_get_module_handle_impl(t, name);
  if (f->rax == 0u) {
    t->win32_last_error = 126u;
  }
}

static void api_get_module_handle_w(trap_frame_t *f) {
  task_t *t = sched_current();
  char    name[VFS_PATH_MAX];

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  if (f->rdi == 0u) {
    f->rax = t->win32_image_base;
    return;
  }
  if (win32_read_wide_utf8(t, f->rdi, name, sizeof(name)) != 0) {
    f->rax = 0u;
    return;
  }
  f->rax = win32_get_module_handle_impl(t, name);
  if (f->rax == 0u) {
    t->win32_last_error = 126u;
  }
}

static void api_get_module_handle_ex(trap_frame_t *f, int wide) {
  task_t *t = sched_current();
  UINT32  flags = (UINT32)f->rdi;
  UINT64  h = 0u;
  char    name[VFS_PATH_MAX];

  if (t == NULL || f->r8 == 0u) {
    f->rax = 0u;
    return;
  }
  if (f->rdx == 0u) {
    h = t->win32_image_base;
  } else if ((flags & 4u) != 0u) { /* FROM_ADDRESS */
    if (f->rdx >= t->win32_image_base &&
        f->rdx < WIN32_THUNK_VA) {
      h = t->win32_image_base;
    }
  } else {
    if (wide) {
      if (win32_read_wide_utf8(t, f->rdx, name, sizeof(name)) != 0) {
        f->rax = 0u;
        return;
      }
    } else if (read_user_str(t->cr3, f->rdx, name, sizeof(name)) != 0) {
      f->rax = 0u;
      return;
    }
    h = win32_get_module_handle_impl(t, name);
  }
  if (h == 0u) {
    t->win32_last_error = 126u;
    f->rax = 0u;
    return;
  }
  (void)user_copy(t->cr3, f->r8, &h, 8u, 1);
  t->win32_last_error = 0u;
  f->rax = 1u;
}

static void api_load_library_w(trap_frame_t *f) {
  task_t *t = sched_current();
  char    name[VFS_PATH_MAX];

  if (t == NULL ||
      win32_read_wide_utf8(t, f->rdi, name, sizeof(name)) != 0) {
    f->rax = 0u;
    return;
  }
  f->rax = win32_load_library_impl(t, name);
}

static void api_load_library_ex(trap_frame_t *f, int wide) {
  task_t *t = sched_current();
  char    name[VFS_PATH_MAX];

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  if (wide) {
    if (win32_read_wide_utf8(t, f->rdi, name, sizeof(name)) != 0) {
      f->rax = 0u;
      return;
    }
  } else if (read_user_str(t->cr3, f->rdi, name, sizeof(name)) != 0) {
    f->rax = 0u;
    return;
  }
  f->rax = win32_load_library_impl(t, name);
}

static void api_get_module_file_name_w(trap_frame_t *f) {
  task_t *t = sched_current();
  char    path[VFS_PATH_MAX];
  char    disp[VFS_PATH_MAX];
  UINT64  handle = f->rdi;
  UINT32  cap = (UINT32)f->r8;
  UINT32  written = 0u;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  if (handle == 0u || handle == t->win32_image_base) {
    copy_text(path, sizeof(path), t->name);
  } else if ((UINT32)handle >= WIN32_DLL_HANDLE &&
             (UINT32)handle < WIN32_DLL_HANDLE + 32u) {
    const char *dn = win32_builtin_dll_name((UINT32)handle - WIN32_DLL_HANDLE);

    if (dn == NULL) {
      t->win32_last_error = 6u;
      f->rax = 0u;
      return;
    }
    copy_text(path, sizeof(path), "C:\\Windows\\System32\\");
    append_text(path, sizeof(path), dn);
  } else if (t->abi == TASK_ABI_WIN32 &&
             pe_dll_get_path(t, handle, path, sizeof(path)) == 0) {
    win32_display_path(path, disp, sizeof(disp));
    copy_text(path, sizeof(path), disp);
  } else {
    t->win32_last_error = 6u;
    f->rax = 0u;
    return;
  }
  if (f->rdx == 0u || cap == 0u) {
    f->rax = 0u;
    return;
  }
  if (win32_write_wide_utf8(t, f->rdx, path, cap, &written) != 0) {
    f->rax = 0u;
    return;
  }
  f->rax = written;
}

static void api_get_command_line_w(trap_frame_t *f) {
  task_t *t = sched_current();
  char    cmd[240];
  char    dummy[2];

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  if (user_copy(t->cr3, WIN32_ARGV_VA, cmd, sizeof(cmd) - 1u, 0) != 0) {
    copy_text(cmd, sizeof(cmd), "");
  }
  cmd[sizeof(cmd) - 1u] = '\0';
  (void)dummy;
  (void)win32_write_wide_utf8(t, WIN32_ARGV_VA + 0x400ULL, cmd, 256u, NULL);
  f->rax = WIN32_ARGV_VA + 0x400ULL;
}

static void api_virtual_protect(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32  old = 0x04u; /* PAGE_READWRITE */

  if (t != NULL && f->r9 != 0u) {
    (void)user_copy(t->cr3, f->r9, &old, 4u, 1);
  }
  if (t != NULL) {
    t->win32_last_error = 0u;
  }
  f->rax = 1u;
}

static void api_virtual_query(trap_frame_t *f) {
  task_t *t = sched_current();
  struct {
    UINT64 base;
    UINT64 alloc_base;
    UINT32 alloc_protect;
    UINT32 pad;
    UINT64 region_size;
    UINT32 state;
    UINT32 protect;
    UINT32 type;
    UINT32 pad2;
  } mbi;
  UINT64 addr = f->rdi;
  UINT64 base;
  UINT64 size;

  if (t == NULL || f->rdx == 0u || f->r8 < 48u) {
    f->rax = 0u;
    return;
  }
  if (addr >= t->win32_image_base && addr < WIN32_THUNK_VA) {
    base = t->win32_image_base;
    size = WIN32_THUNK_VA - base;
  } else if (addr >= WIN32_HEAP_VA && addr < WIN32_HEAP_END) {
    base = WIN32_HEAP_VA;
    size = WIN32_HEAP_END - base;
  } else if (addr >= WIN32_STACK_TOP - 0x1000000ULL &&
             addr < WIN32_STACK_TOP) {
    base = WIN32_STACK_TOP - 0x1000000ULL;
    size = 0x1000000ULL;
  } else if (addr >= PE_DLL_ARENA_BASE && addr < PE_DLL_ARENA_END) {
    base = PE_DLL_ARENA_BASE;
    size = PE_DLL_ARENA_END - base;
  } else {
    base = addr & ~0xFFFULL;
    size = 0x10000ULL;
  }
  memset(&mbi, 0, sizeof(mbi));
  mbi.base = base;
  mbi.alloc_base = base;
  mbi.alloc_protect = 0x40u; /* PAGE_EXECUTE_READWRITE */
  mbi.region_size = size;
  mbi.state = 0x1000u;  /* MEM_COMMIT */
  mbi.protect = 0x04u;  /* PAGE_READWRITE */
  mbi.type = 0x20000u;  /* MEM_PRIVATE */
  if (user_copy(t->cr3, f->rdx, &mbi, sizeof(mbi), 1) != 0) {
    f->rax = 0u;
    return;
  }
  f->rax = 48u;
}

static void api_heap_realloc_crt(trap_frame_t *f) {
  task_t *t = sched_current();
  win32_alloc_t *old_a;
  win32_alloc_t *new_a;
  UINT64 old_size;
  UINT64 new_size = f->r9;
  UINT8  buf[1024];
  UINT64 off = 0u;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  if (f->r8 == 0u) {
    new_a = arena_carve(t, new_size);
    f->rax = new_a != NULL ? new_a->va : 0u;
    return;
  }
  old_a = alloc_find(t->pid, f->r8);
  if (old_a == NULL) {
    t->win32_last_error = WIN32_ERROR_INVALID_HANDLE;
    f->rax = 0u;
    return;
  }
  old_size = old_a->size;
  new_a = arena_carve(t, new_size);
  if (new_a == NULL) {
    f->rax = 0u;
    return;
  }
  while (off < old_size) {
    UINT32 chunk = (old_size - off > sizeof(buf)) ? (UINT32)sizeof(buf)
                                                  : (UINT32)(old_size - off);

    if (user_copy(t->cr3, old_a->va + off, buf, chunk, 0) != 0) {
      break;
    }
    (void)user_copy(t->cr3, new_a->va + off, buf, chunk, 1);
    off += chunk;
  }
  (void)arena_release(t->pid, old_a->va);
  f->rax = new_a->va;
}

static void api_heap_size(trap_frame_t *f) {
  task_t *t = sched_current();
  win32_alloc_t *a;

  if (t == NULL || (a = alloc_find(t->pid, f->r8)) == NULL) {
    f->rax = (UINT64)-1;
    return;
  }
  f->rax = a->size;
}

static void api_local_alloc(trap_frame_t *f) {
  task_t *t = sched_current();
  win32_alloc_t *a;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  a = arena_carve(t, f->rdx);
  if (a == NULL) {
    t->win32_last_error = 8u;
    f->rax = 0u;
    return;
  }
  f->rax = a->va;
}

static void api_local_free(trap_frame_t *f) {
  task_t *t = sched_current();

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  if (f->rdi == 0u || arena_release(t->pid, f->rdi)) {
    f->rax = 0u;
  } else {
    f->rax = f->rdi;
  }
}

static void api_global_alloc(trap_frame_t *f) {
  api_local_alloc(f);
}

static void api_global_free(trap_frame_t *f) {
  api_local_free(f);
}

static void api_cs_noop(trap_frame_t *f) {
  f->rax = 0u;
}

static void api_cs_ok(trap_frame_t *f) {
  f->rax = 1u;
}

static void api_initialize_slist_head(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT64 zero[2] = {0u, 0u};

  if (t != NULL && f->rdi != 0u) {
    (void)user_copy(t->cr3, f->rdi, zero, 16u, 1);
  }
  f->rax = 0u;
}

static void api_interlocked_incdec(trap_frame_t *f, int is64, int delta) {
  task_t *t = sched_current();
  UINT64 v = 0u;

  if (t == NULL || f->rdi == 0u) {
    f->rax = 0u;
    return;
  }
  if (is64) {
    (void)user_copy(t->cr3, f->rdi, &v, 8u, 0);
    v = (UINT64)((INT64)v + (INT64)delta);
    (void)user_copy(t->cr3, f->rdi, &v, 8u, 1);
    f->rax = v;
  } else {
    UINT32 w = 0u;

    (void)user_copy(t->cr3, f->rdi, &w, 4u, 0);
    w = (UINT32)((INT32)w + (INT32)delta);
    (void)user_copy(t->cr3, f->rdi, &w, 4u, 1);
    f->rax = (UINT64)w;
  }
}

static void api_interlocked_exchange(trap_frame_t *f, int is64) {
  task_t *t = sched_current();

  if (t == NULL || f->rdi == 0u) {
    f->rax = 0u;
    return;
  }
  if (is64) {
    UINT64 old = 0u;

    (void)user_copy(t->cr3, f->rdi, &old, 8u, 0);
    (void)user_copy(t->cr3, f->rdi, &f->rdx, 8u, 1);
    f->rax = old;
  } else {
    UINT32 old = 0u;
    UINT32 nv = (UINT32)f->rdx;

    (void)user_copy(t->cr3, f->rdi, &old, 4u, 0);
    (void)user_copy(t->cr3, f->rdi, &nv, 4u, 1);
    f->rax = old;
  }
}

static void api_interlocked_cmpxchg(trap_frame_t *f, int is64) {
  task_t *t = sched_current();

  if (t == NULL || f->rdi == 0u) {
    f->rax = 0u;
    return;
  }
  if (is64) {
    UINT64 old = 0u;

    (void)user_copy(t->cr3, f->rdi, &old, 8u, 0);
    if (old == f->rdx) {
      (void)user_copy(t->cr3, f->rdi, &f->r8, 8u, 1);
    }
    f->rax = old;
  } else {
    UINT32 old = 0u;
    UINT32 cmp = (UINT32)f->rdx;
    UINT32 nv = (UINT32)f->r8;

    (void)user_copy(t->cr3, f->rdi, &old, 4u, 0);
    if (old == cmp) {
      (void)user_copy(t->cr3, f->rdi, &nv, 4u, 1);
    }
    f->rax = old;
  }
}

static void api_interlocked_exchange_add(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32 old = 0u;
  UINT32 nv;

  if (t == NULL || f->rdi == 0u) {
    f->rax = 0u;
    return;
  }
  (void)user_copy(t->cr3, f->rdi, &old, 4u, 0);
  nv = old + (UINT32)f->rdx;
  (void)user_copy(t->cr3, f->rdi, &nv, 4u, 1);
  f->rax = old;
}

static void api_multibyte_to_wide(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32  cp = (UINT32)f->rdi;
  UINT64  src = f->r8;
  INT64   cch = (INT64)(INT32)f->r9;
  UINT64  dst = 0u;
  UINT64  cch_dst = 0u;
  char    in[2048];
  UINT16  w[2048];
  UINT32  len = 0u;
  UINT32  i;
  UINT32  wn = 0u;

  if (t == NULL || src == 0u) {
    f->rax = 0u;
    return;
  }
  if (cch == 0) {
    f->rax = 0u;
    return;
  }
  if (cch == -1) {
    if (read_user_str(t->cr3, src, in, sizeof(in)) != 0) {
      f->rax = 0u;
      return;
    }
    len = 0u;
    while (in[len] != '\0') {
      len++;
    }
    len++; /* include terminator */
  } else {
    if ((UINT64)cch > sizeof(in)) {
      cch = sizeof(in);
    }
    len = (UINT32)cch;
    if (user_copy(t->cr3, src, in, len, 0) != 0) {
      f->rax = 0u;
      return;
    }
  }
  if (cp == 65001u) {
    wn = win32_utf8_to_wide(in, len, w, 2048u);
    if (cch == -1 && wn < 2048u) {
      w[wn++] = 0u;
    }
  } else {
    for (i = 0u; i < len && i < 2048u; i++) {
      w[wn++] = (UINT16)(UINT8)in[i];
    }
  }
  if (stack_arg(f, t, 5u, &dst) != 0 ||
      stack_arg(f, t, 6u, &cch_dst) != 0) {
    f->rax = 0u;
    return;
  }
  if (dst == 0u || cch_dst == 0u) {
    f->rax = wn;
    return;
  }
  if (cch_dst < wn) {
    t->win32_last_error = 122u;
    f->rax = 0u;
    return;
  }
  for (i = 0u; i < wn; i++) {
    (void)user_copy(t->cr3, dst + (UINT64)i * 2u, &w[i], 2u, 1);
  }
  f->rax = wn;
}

static void api_widechar_to_multibyte(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32  cp = (UINT32)f->rdi;
  UINT64  src = f->r8;
  INT64   cch = (INT64)(INT32)f->r9;
  UINT64  dst = 0u;
  UINT64  cb = 0u;
  UINT16  w[1024];
  char    out[4096];
  UINT32  wn = 0u;
  UINT32  on = 0u;
  UINT32  i;

  if (t == NULL || src == 0u) {
    f->rax = 0u;
    return;
  }
  if (cch == 0) {
    f->rax = 0u;
    return;
  }
  if (cch == -1) {
    int rn = win32_read_wide(t, src, w, 1023u);

    if (rn < 0) {
      f->rax = 0u;
      return;
    }
    wn = (UINT32)rn;
  } else {
    if ((UINT64)cch > 1023u) {
      cch = 1023;
    }
    wn = (UINT32)cch;
    for (i = 0u; i < wn; i++) {
      if (user_copy(t->cr3, src + (UINT64)i * 2u, &w[i], 2u, 0) != 0) {
        f->rax = 0u;
        return;
      }
    }
  }
  if (cp == 65001u) {
    on = win32_wide_to_utf8(w, wn, out, sizeof(out));
  } else {
    for (i = 0u; i < wn && i < sizeof(out); i++) {
      out[i] = (w[i] <= 0xFFu) ? (char)(UINT8)w[i] : '?';
    }
    on = (wn < sizeof(out)) ? wn : (UINT32)sizeof(out);
  }
  if (cch == -1) {
    if (on + 1u < sizeof(out)) {
      out[on++] = '\0';
    }
  }
  if (stack_arg(f, t, 5u, &dst) != 0 ||
      stack_arg(f, t, 6u, &cb) != 0) {
    f->rax = 0u;
    return;
  }
  if (dst == 0u || cb == 0u) {
    f->rax = on;
    return;
  }
  if (cb < on) {
    t->win32_last_error = 122u;
    f->rax = 0u;
    return;
  }
  (void)user_copy(t->cr3, dst, out, on, 1);
  f->rax = on;
}

static void api_get_env_var(trap_frame_t *f, int wide) {
  task_t *t = sched_current();
  char    name[64];
  char    val[256];
  const char *v;
  UINT64  buf = f->rdx;
  UINT32  cap = (UINT32)f->r8;
  UINT32  len;
  UINT32  req;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  if (wide) {
    if (win32_read_wide_utf8(t, f->rdi, name, sizeof(name)) != 0) {
      f->rax = 0u;
      return;
    }
  } else if (read_user_str(t->cr3, f->rdi, name, sizeof(name)) != 0) {
    f->rax = 0u;
    return;
  }
  v = win32_env_lookup(name);
  if (v == NULL) {
    t->win32_last_error = 203u; /* ERROR_ENVVAR_NOT_FOUND */
    f->rax = 0u;
    return;
  }
  copy_text(val, sizeof(val), v);
  len = 0u;
  while (val[len] != '\0') {
    len++;
  }
  if (wide) {
    UINT16 w[256];
    UINT32 wn = win32_utf8_to_wide(val, len, w, 256u);
    UINT32 i;

    req = wn + 1u;
    if (buf == 0u || cap == 0u) {
      f->rax = wn;
      return;
    }
    if (cap < req) {
      t->win32_last_error = 122u;
      f->rax = req;
      return;
    }
    for (i = 0u; i < wn; i++) {
      (void)user_copy(t->cr3, buf + (UINT64)i * 2u, &w[i], 2u, 1);
    }
    {
      UINT16 z = 0u;

      (void)user_copy(t->cr3, buf + (UINT64)wn * 2u, &z, 2u, 1);
    }
    f->rax = wn;
    return;
  }
  req = len + 1u;
  if (buf == 0u || cap == 0u) {
    f->rax = len;
    return;
  }
  if (cap < req) {
    t->win32_last_error = 122u;
    f->rax = req;
    return;
  }
  (void)win32_copy_out_a(t, buf, cap, val);
  f->rax = len;
}

static void api_get_special_dir(trap_frame_t *f, const char *val, int wide,
                                int trailing_slash) {
  task_t *t = sched_current();
  char    buf[256];
  UINT32  len;
  UINT32  cap = (UINT32)f->rdi;
  UINT64  dst = f->rdx;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  copy_text(buf, sizeof(buf), val);
  if (trailing_slash) {
    append_text(buf, sizeof(buf), "\\");
  }
  len = 0u;
  while (buf[len] != '\0') {
    len++;
  }
  if (wide) {
    UINT32 n = win32_copy_out_w(t, dst, cap, buf);

    if (cap != 0u && n + 1u > cap) {
      t->win32_last_error = 122u;
      f->rax = len + 1u;
      return;
    }
    f->rax = n;
    return;
  }
  if (cap == 0u || dst == 0u) {
    f->rax = 0u;
    return;
  }
  if (cap < len + 1u) {
    f->rax = len + 1u;
    return;
  }
  (void)win32_copy_out_a(t, dst, cap, buf);
  f->rax = len;
}

static void api_get_current_directory_a(trap_frame_t *f) {
  task_t *t = sched_current();
  char    disp[VFS_PATH_MAX];
  UINT32  len;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  win32_display_path(win32_cwd_get(t->pid), disp, sizeof(disp));
  len = 0u;
  while (disp[len] != '\0') {
    len++;
  }
  if (f->rdi == 0u) {
    f->rax = len + 1u;
    return;
  }
  if (f->rdi < len + 1u) {
    f->rax = len + 1u;
    return;
  }
  (void)win32_copy_out_a(t, f->rdx, f->rdi, disp);
  f->rax = len;
}

static void api_set_current_directory_a(trap_frame_t *f) {
  task_t   *t = sched_current();
  char      path[VFS_PATH_MAX];
  vfs_fs_t *fs = NULL;
  UINT32    ino;
  UINT64    size = 0u;
  UINT16    mode = 0u;

  if (t == NULL || win32_path(t, f->rdi, path, sizeof(path)) != 0) {
    t->win32_last_error = 3u;
    f->rax = 0u;
    return;
  }
  ino = vfs_resolve_path(path, &fs);
  if (ino == 0u || fs == NULL || fs->stat(fs, ino, &size, &mode) != 0 ||
      mode != VFS_MODE_DIR) {
    t->win32_last_error = 3u; /* ERROR_PATH_NOT_FOUND */
    f->rax = 0u;
    return;
  }
  (void)size;
  if (win32_cwd_set(t->pid, path) != 0) {
    f->rax = 0u;
    return;
  }
  t->win32_last_error = 0u;
  f->rax = 1u;
}

static void api_get_full_path_name_a(trap_frame_t *f) {
  task_t *t = sched_current();
  char    in[VFS_PATH_MAX];
  char    abs[VFS_PATH_MAX];
  char    resolved[VFS_PATH_MAX];
  char    disp[VFS_PATH_MAX];
  UINT32  len;
  UINT32  nbuf = (UINT32)f->rdx;
  UINT64  buf = f->r8;

  if (t == NULL || read_user_str(t->cr3, f->rdi, in, sizeof(in)) != 0) {
    f->rax = 0u;
    return;
  }
  if (win32_norm_path(in, win32_cwd_get(t->pid), abs, sizeof(abs)) != 0) {
    f->rax = 0u;
    return;
  }
  if (win32_fs_resolve_ci(abs, resolved, sizeof(resolved), NULL) == 0) {
    win32_display_path(resolved, disp, sizeof(disp));
  } else {
    win32_display_path(abs, disp, sizeof(disp));
  }
  len = 0u;
  while (disp[len] != '\0') {
    len++;
  }
  if (f->r9 != 0u) {
    UINT64 part = buf;
    UINT32 i;
    UINT32 last = 0xFFFFFFFFu;

    for (i = 0u; i < len; i++) {
      if (disp[i] == '\\' || disp[i] == '/') {
        last = i;
      }
    }
    part = buf + (UINT64)(last == 0xFFFFFFFFu ? 0u : last + 1u);
    (void)user_copy(t->cr3, f->r9, &part, 8u, 1);
  }
  if (buf == 0u || nbuf == 0u) {
    f->rax = len + 1u;
    return;
  }
  if (nbuf < len + 1u) {
    f->rax = len + 1u;
    return;
  }
  (void)win32_copy_out_a(t, buf, nbuf, disp);
  f->rax = len;
}

static UINT64 win32_strlen_va(task_t *t, UINT64 va, UINT32 max) {
  UINT32 i;

  if (va == 0u) {
    return 0u;
  }
  for (i = 0u; i < max; i++) {
    UINT8 c = 0u;

    if (user_copy(t->cr3, va + i, &c, 1u, 0) != 0 || c == 0u) {
      return i;
    }
  }
  return max;
}

static UINT64 win32_wstrlen_va(task_t *t, UINT64 va, UINT32 max) {
  UINT32 i;

  if (va == 0u) {
    return 0u;
  }
  for (i = 0u; i < max; i++) {
    UINT16 c = 0u;

    if (user_copy(t->cr3, va + (UINT64)i * 2u, &c, 2u, 0) != 0 || c == 0u) {
      return i;
    }
  }
  return max;
}

static void api_lstr_len(trap_frame_t *f, int wide) {
  task_t *t = sched_current();

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  f->rax = wide ? win32_wstrlen_va(t, f->rdi, 65536u)
                : win32_strlen_va(t, f->rdi, 65536u);
}

static void api_lstr_cpy(trap_frame_t *f, int wide) {
  task_t *t = sched_current();
  char    s[4096];

  if (t == NULL || f->rdi == 0u) {
    f->rax = 0u;
    return;
  }
  if (wide) {
    UINT16 w[2048];
    int rn = win32_read_wide(t, f->rdx, w, 2048u);
    UINT32 i = 0u;

    if (rn < 0) {
      f->rax = 0u;
      return;
    }
    for (i = 0u; i <= (UINT32)rn; i++) {
      (void)user_copy(t->cr3, f->rdi + (UINT64)i * 2u, &w[i], 2u, 1);
    }
  } else {
    if (read_user_str(t->cr3, f->rdx, s, sizeof(s)) != 0) {
      f->rax = 0u;
      return;
    }
    (void)win32_copy_out_a(t, f->rdi, 4096u, s);
  }
  f->rax = f->rdi;
}

static void api_lstr_cmp(trap_frame_t *f, int insensitive) {
  task_t *t = sched_current();
  char    a[2048];
  char    b[2048];
  UINT32  i;

  if (t == NULL ||
      read_user_str(t->cr3, f->rdi, a, sizeof(a)) != 0 ||
      read_user_str(t->cr3, f->rdx, b, sizeof(b)) != 0) {
    f->rax = 0u;
    return;
  }
  for (i = 0u; i < sizeof(a) && i < sizeof(b); i++) {
    char ca = insensitive ? lower(a[i]) : a[i];
    char cb = insensitive ? lower(b[i]) : b[i];

    if (ca != cb) {
      f->rax = (UINT64)(INT64)((INT32)(UINT8)ca - (INT32)(UINT8)cb);
      return;
    }
    if (ca == '\0') {
      break;
    }
  }
  f->rax = 0u;
}

static void api_lstr_cat_a(trap_frame_t *f) {
  task_t *t = sched_current();
  char    a[2048];
  char    b[2048];

  if (t == NULL || read_user_str(t->cr3, f->rdi, a, sizeof(a)) != 0 ||
      read_user_str(t->cr3, f->rdx, b, sizeof(b)) != 0) {
    f->rax = 0u;
    return;
  }
  (void)append_text(a, sizeof(a), b);
  (void)win32_copy_out_a(t, f->rdi, 4096u, a);
  f->rax = f->rdi;
}

static void api_write_console_w(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT16  w[512];
  char    out[2048];
  UINT32  n = (UINT32)f->r8;
  UINT32  i;
  UINT32  on;

  if (t == NULL || f->rdx == 0u) {
    f->rax = 0u;
    return;
  }
  if (n > 511u) {
    n = 511u;
  }
  for (i = 0u; i < n; i++) {
    if (user_copy(t->cr3, f->rdx + (UINT64)i * 2u, &w[i], 2u, 0) != 0) {
      n = i;
      break;
    }
  }
  w[n] = 0u;
  on = win32_wide_to_utf8(w, n, out, sizeof(out));
  win32_console_emit(out, on);
  if (f->r9 != 0u) {
    UINT32 wrote = (UINT32)f->r8;

    (void)user_copy(t->cr3, f->r9, &wrote, 4u, 1);
  }
  f->rax = 1u;
}

static void api_get_system_time_as_file_time(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT16  st[8];
  UINT64  ft;

  if (t == NULL || f->rdi == 0u) {
    f->rax = 0u;
    return;
  }
  win32_fill_time(st, 0);
  ft = win32_filetime_from_st(st);
  (void)user_copy(t->cr3, f->rdi, &ft, 8u, 1);
  f->rax = 0u;
}

static void api_get_process_times(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT16  st[8];
  UINT64  now;
  UINT64  zero = 0u;
  UINT64  arg;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  win32_fill_time(st, 0);
  now = win32_filetime_from_st(st);
  if (f->rdx != 0u) {
    (void)user_copy(t->cr3, f->rdx, &now, 8u, 1);
  }
  if (f->r8 != 0u) {
    (void)user_copy(t->cr3, f->r8, &zero, 8u, 1);
  }
  if (f->r9 != 0u) {
    (void)user_copy(t->cr3, f->r9, &zero, 8u, 1);
  }
  if (stack_arg(f, t, 5u, &arg) == 0 && arg != 0u) {
    (void)user_copy(t->cr3, arg, &zero, 8u, 1);
  }
  f->rax = 1u;
}

static void api_get_user_name_a(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32 size = 0u;
  const char *name = "alice";
  UINT32 req = 6u;

  if (t == NULL || f->rdx == 0u ||
      user_copy(t->cr3, f->rdx, &size, 4u, 0) != 0) {
    f->rax = 0u;
    return;
  }
  if (size < req || f->rdi == 0u) {
    size = req;
    (void)user_copy(t->cr3, f->rdx, &size, 4u, 1);
    t->win32_last_error = 122u;
    f->rax = 0u;
    return;
  }
  (void)win32_copy_out_a(t, f->rdi, req, name);
  size = req;
  (void)user_copy(t->cr3, f->rdx, &size, 4u, 1);
  f->rax = 1u;
}

static void api_get_computer_name_a(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32 size = 0u;
  const char *name = "NOVUS";
  UINT32 len = 5u;

  if (t == NULL || f->rdx == 0u ||
      user_copy(t->cr3, f->rdx, &size, 4u, 0) != 0) {
    f->rax = 0u;
    return;
  }
  if (size < len + 1u || f->rdi == 0u) {
    size = len + 1u;
    (void)user_copy(t->cr3, f->rdx, &size, 4u, 1);
    t->win32_last_error = 122u;
    f->rax = 0u;
    return;
  }
  (void)win32_copy_out_a(t, f->rdi, len + 1u, name);
  size = len;
  (void)user_copy(t->cr3, f->rdx, &size, 4u, 1);
  f->rax = 1u;
}

static void api_create_file_w(trap_frame_t *f) {
  task_t *t = sched_current();
  char    path[VFS_PATH_MAX];
  UINT64  scratch;
  trap_frame_t g;

  if (t == NULL || win32_path_wide(t, f->rdi, path, sizeof(path)) != 0) {
    f->rax = 0u;
    return;
  }
  scratch = win32_put_scratch(t, path);
  if (scratch == 0u) {
    f->rax = 0u;
    return;
  }
  g = *f;
  g.rdi = scratch;
  api_create_file(&g);
  if (g.rax != 0u) {
    t->win32_last_error = 0u;
  }
  f->rax = g.rax;
}

static void api_get_file_attributes_w(trap_frame_t *f) {
  task_t *t = sched_current();
  char    path[VFS_PATH_MAX];
  UINT64  scratch;
  trap_frame_t g;

  if (t == NULL || win32_path_wide(t, f->rdi, path, sizeof(path)) != 0) {
    f->rax = (UINT64)-1;
    return;
  }
  scratch = win32_put_scratch(t, path);
  if (scratch == 0u) {
    f->rax = (UINT64)-1;
    return;
  }
  g = *f;
  g.rdi = scratch;
  api_get_file_attributes(&g);
  f->rax = g.rax;
}

static void api_get_file_size_ex(trap_frame_t *f) {
  task_t   *t = sched_current();
  UINT32    slot = 0u;
  vfs_fs_t *fs;
  UINT64    size = 0u;
  UINT16    mode = 0u;

  if (win32_handle_slot(f, t, &slot) != 0 || f->rdx == 0u) {
    f->rax = 0u;
    return;
  }
  fs = TASK_FD(t)->fd[slot].fs;
  if (fs == NULL || fs->stat(fs, TASK_FD(t)->fd[slot].ino, &size, &mode) != 0) {
    t->win32_last_error = WIN32_ERROR_INVALID_HANDLE;
    f->rax = 0u;
    return;
  }
  (void)user_copy(t->cr3, f->rdx, &size, 8u, 1);
  f->rax = 1u;
}

static void api_set_file_pointer(trap_frame_t *f) {
  task_t   *t = sched_current();
  UINT32    slot = 0u;
  vfs_fs_t *fs;
  INT64     dist = (INT64)(INT32)(UINT32)f->rdx;
  UINT32    method = (UINT32)f->r9;
  UINT64    size = 0u;
  UINT16    mode = 0u;
  UINT64    off;
  UINT32    high = 0u;

  if (win32_handle_slot(f, t, &slot) != 0) {
    f->rax = 0xFFFFFFFFu;
    return;
  }
  fs = TASK_FD(t)->fd[slot].fs;
  if (fs == NULL) {
    f->rax = 0xFFFFFFFFu;
    return;
  }
  (void)fs->stat(fs, TASK_FD(t)->fd[slot].ino, &size, &mode);
  if (method == 0u) {
    off = (UINT64)dist;
  } else if (method == 1u) {
    off = TASK_FD(t)->fd[slot].offset + (UINT64)dist;
  } else if (method == 2u) {
    off = size + (UINT64)dist;
  } else {
    t->win32_last_error = 87u;
    f->rax = 0xFFFFFFFFu;
    return;
  }
  if ((INT64)off < 0) {
    t->win32_last_error = 87u;
    f->rax = 0xFFFFFFFFu;
    return;
  }
  TASK_FD(t)->fd[slot].offset = off;
  if (f->r8 != 0u) {
    high = (UINT32)(off >> 32);
    (void)user_copy(t->cr3, f->r8, &high, 4u, 1);
  }
  f->rax = (UINT32)(off & 0xFFFFFFFFu);
}

static void api_set_file_pointer_ex(trap_frame_t *f) {
  task_t   *t = sched_current();
  UINT32    slot = 0u;
  vfs_fs_t *fs;
  INT64     dist = (INT64)f->rdx;
  UINT64    newp = f->r8;
  UINT32    method = (UINT32)f->r9;
  UINT64    size = 0u;
  UINT16    mode = 0u;
  UINT64    off;

  if (win32_handle_slot(f, t, &slot) != 0) {
    f->rax = 0u;
    return;
  }
  fs = TASK_FD(t)->fd[slot].fs;
  if (fs == NULL) {
    f->rax = 0u;
    return;
  }
  (void)fs->stat(fs, TASK_FD(t)->fd[slot].ino, &size, &mode);
  if (method == 0u) {
    off = (UINT64)dist;
  } else if (method == 1u) {
    off = TASK_FD(t)->fd[slot].offset + (UINT64)dist;
  } else if (method == 2u) {
    off = size + (UINT64)dist;
  } else {
    t->win32_last_error = 87u;
    f->rax = 0u;
    return;
  }
  if ((INT64)off < 0) {
    t->win32_last_error = 87u;
    f->rax = 0u;
    return;
  }
  TASK_FD(t)->fd[slot].offset = off;
  if (newp != 0u) {
    (void)user_copy(t->cr3, newp, &off, 8u, 1);
  }
  f->rax = 1u;
}

static void api_set_end_of_file(trap_frame_t *f) {
  task_t   *t = sched_current();
  UINT32    slot = 0u;
  vfs_fs_t *fs;

  if (win32_handle_slot(f, t, &slot) != 0) {
    f->rax = 0u;
    return;
  }
  fs = TASK_FD(t)->fd[slot].fs;
  if (fs == NULL || fs->write == NULL || fs->readonly != 0u ||
      fs->write(fs, TASK_FD(t)->fd[slot].ino,
                TASK_FD(t)->fd[slot].offset, "", 0u) < 0) {
    f->rax = 0u;
    return;
  }
  f->rax = 1u;
}

static void api_flush_file_buffers(trap_frame_t *f) {
  task_t   *t = sched_current();
  UINT32    slot = 0u;
  vfs_fs_t *fs;

  if (win32_handle_slot(f, t, &slot) != 0) {
    f->rax = 0u;
    return;
  }
  fs = TASK_FD(t)->fd[slot].fs;
  if (fs != NULL && fs->sync != NULL) {
    (void)fs->sync(fs);
  }
  f->rax = 1u;
}

static void api_get_file_type(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32  h = (UINT32)f->rdi;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  if (h < 3u) {
    f->rax = 2u; /* FILE_TYPE_CHAR */
    return;
  }
  if (h >= WIN32_FILE_HANDLE && (h & 0xFFu) < WIN32_FILE_SLOTS &&
      TASK_FD(t)->fd[h & 0xFFu].used != 0u) {
    f->rax = 1u; /* FILE_TYPE_DISK */
    return;
  }
  f->rax = 0u; /* FILE_TYPE_UNKNOWN */
}

static void api_move_file_common(trap_frame_t *f, UINT32 flags) {
  task_t   *t = sched_current();
  char      oldp[VFS_PATH_MAX];
  char      newp[VFS_PATH_MAX];
  vfs_fs_t *fs = vfs_root();
  vfs_fs_t *dfs = NULL;

  if (t == NULL || fs == NULL ||
      win32_path(t, f->rdi, oldp, sizeof(oldp)) != 0 ||
      win32_path(t, f->rdx, newp, sizeof(newp)) != 0) {
    f->rax = 0u;
    return;
  }
  if ((flags & 1u) != 0u && vfs_resolve_path(newp, &dfs) != 0u &&
      dfs != NULL) {
    (void)vfs_unlink_path(dfs, newp);
  }
  if (vfs_rename_path(fs, oldp, newp) != 0) {
    t->win32_last_error = 3u;
    f->rax = 0u;
    return;
  }
  f->rax = 1u;
}

static void api_move_file_a(trap_frame_t *f) {
  api_move_file_common(f, 0u);
}

static void api_move_file_ex_a(trap_frame_t *f) {
  api_move_file_common(f, (UINT32)f->r8);
}

static void api_copy_file_a(trap_frame_t *f) {
  task_t   *t = sched_current();
  char      oldp[VFS_PATH_MAX];
  char      newp[VFS_PATH_MAX];
  vfs_fs_t *fs = vfs_root();
  UINT32    src_ino;
  UINT32    dst_ino;
  UINT64    size = 0u;
  UINT64    off = 0u;
  UINT16    mode = 0u;
  char      parent[VFS_PATH_MAX];
  char     *leaf = NULL;
  vfs_fs_t *dfs = NULL;
  UINT32    dparent = 0u;

  if (t == NULL || fs == NULL ||
      win32_path(t, f->rdi, oldp, sizeof(oldp)) != 0 ||
      win32_path(t, f->rdx, newp, sizeof(newp)) != 0) {
    if (t != NULL) t->win32_last_error = 3u; /* ERROR_PATH_NOT_FOUND */
    f->rax = 0u;
    return;
  }
  src_ino = vfs_resolve_path(oldp, &fs);
  if (src_ino == 0u || fs == NULL ||
      fs->stat(fs, src_ino, &size, &mode) != 0) {
    t->win32_last_error = 2u; /* ERROR_FILE_NOT_FOUND */
    f->rax = 0u;
    return;
  }
  copy_text(parent, sizeof(parent), newp);
  if (vfs_resolve_parent(parent, &dfs, &dparent, &leaf) != 0 ||
      dfs == NULL || leaf == NULL || dfs->readonly != 0u) {
    t->win32_last_error = (dfs != NULL && dfs->readonly != 0u) ? 5u : 3u;
    f->rax = 0u;
    return;
  }
  dst_ino = dfs->lookup(dfs, dparent, leaf);
  if (dst_ino != 0u && f->r8 != 0u) {
    t->win32_last_error = 80u; /* ERROR_FILE_EXISTS */
    f->rax = 0u;
    return;
  }
  {
    UINT32 existed = (dst_ino != 0u) ? 1u : 0u;
    if (dst_ino == 0u) {
      dst_ino = dfs->creat(dfs, dparent, leaf);
    }
    if (dst_ino == 0u || dfs->write == NULL) {
      t->win32_last_error = 5u; /* ERROR_ACCESS_DENIED */
      f->rax = 0u;
      return;
    }
    while (off < size) {
      UINT32 chunk = (size - off > 4096ULL) ? 4096u : (UINT32)(size - off);
      INT64 got = fs->read(fs, src_ino, off, g_fio, chunk);
      INT64 wr;

      if (got <= 0) {
        if (!existed && dfs->unlink != NULL) {
          (void)dfs->unlink(dfs, dparent, leaf);
        }
        t->win32_last_error = 30u; /* ERROR_READ_FAULT */
        f->rax = 0u;
        return;
      }
      wr = dfs->write(dfs, dst_ino, off, g_fio, (UINT32)got);
      if (wr < 0 || wr != got) {
        UINT32 err = 5u;
        if (wr == -8) {
          err = 112u; /* ERROR_DISK_FULL */
        } else if (wr == -16) {
          err = 223u; /* ERROR_FILE_TOO_LARGE */
        } else if (wr == -29 || wr >= 0) {
          err = 29u; /* ERROR_WRITE_FAULT */
        }
        if (!existed && dfs->unlink != NULL) {
          (void)dfs->unlink(dfs, dparent, leaf);
        }
        t->win32_last_error = err;
        f->rax = 0u;
        return;
      }
      off += (UINT64)got;
    }
  }
  f->rax = 1u;
}

static void api_remove_directory_a(trap_frame_t *f) {
  task_t   *t = sched_current();
  char      path[VFS_PATH_MAX];
  vfs_fs_t *fs = vfs_root();

  if (t == NULL || fs == NULL ||
      win32_path(t, f->rdi, path, sizeof(path)) != 0 ||
      vfs_unlink_path(fs, path) != 0) {
    if (t != NULL) {
      t->win32_last_error = 3u;
    }
    f->rax = 0u;
    return;
  }
  f->rax = 1u;
}

/* ---- Unicode file-system surface --------------------------------------- */

/* Convert a UTF-16 path argument into UTF-8 and park it in one of the two
 * scratch slots. `second` picks the 0x800 slot; otherwise 0x300 is used so
 * two-path calls (MoveFileW/CopyFileW) do not overwrite each other. */
static UINT64 wide_arg_scratch(task_t *t, UINT64 va, int second) {
  char buf[VFS_PATH_MAX];

  if (t == NULL || win32_read_wide_utf8(t, va, buf, sizeof(buf)) != 0) {
    return 0u;
  }
  return second ? win32_put_scratch(t, buf) : win32_put_scratch2(t, buf);
}

static void api_delete_file_w(trap_frame_t *f) {
  task_t *t = sched_current();
  trap_frame_t g;
  UINT64 s;

  if (t == NULL || (s = wide_arg_scratch(t, f->rdi, 0)) == 0u) {
    f->rax = 0u;
    return;
  }
  g = *f;
  g.rdi = s;
  api_delete_file(&g);
  *f = g;
}

static void api_create_directory_w(trap_frame_t *f) {
  task_t *t = sched_current();
  trap_frame_t g;
  UINT64 s;

  if (t == NULL || (s = wide_arg_scratch(t, f->rdi, 0)) == 0u) {
    f->rax = 0u;
    return;
  }
  g = *f;
  g.rdi = s;
  api_create_directory(&g);
  *f = g;
}

static void api_remove_directory_w(trap_frame_t *f) {
  task_t *t = sched_current();
  trap_frame_t g;
  UINT64 s;

  if (t == NULL || (s = wide_arg_scratch(t, f->rdi, 0)) == 0u) {
    f->rax = 0u;
    return;
  }
  g = *f;
  g.rdi = s;
  api_remove_directory_a(&g);
  *f = g;
}

static void api_move_file_w(trap_frame_t *f) {
  task_t *t = sched_current();
  trap_frame_t g;
  UINT64 s1, s2;

  if (t == NULL || (s1 = wide_arg_scratch(t, f->rdi, 0)) == 0u ||
      (s2 = wide_arg_scratch(t, f->rdx, 1)) == 0u) {
    f->rax = 0u;
    return;
  }
  g = *f;
  g.rdi = s1;
  g.rdx = s2;
  api_move_file_common(&g, 0u);
  *f = g;
}

static void api_move_file_ex_w(trap_frame_t *f) {
  task_t *t = sched_current();
  trap_frame_t g;
  UINT32 flags = (UINT32)f->r8;
  UINT64 s1, s2;

  if (t == NULL || (s1 = wide_arg_scratch(t, f->rdi, 0)) == 0u ||
      (s2 = wide_arg_scratch(t, f->rdx, 1)) == 0u) {
    f->rax = 0u;
    return;
  }
  g = *f;
  g.rdi = s1;
  g.rdx = s2;
  api_move_file_common(&g, flags);
  *f = g;
}

static void api_copy_file_w(trap_frame_t *f) {
  task_t *t = sched_current();
  trap_frame_t g;
  UINT64 s1, s2;

  if (t == NULL || (s1 = wide_arg_scratch(t, f->rdi, 0)) == 0u ||
      (s2 = wide_arg_scratch(t, f->rdx, 1)) == 0u) {
    f->rax = 0u;
    return;
  }
  g = *f;
  g.rdi = s1;
  g.rdx = s2;
  api_copy_file_a(&g);
  *f = g;
}

static void api_copy_file_ex_w(trap_frame_t *f) {
  task_t *t = sched_current();
  trap_frame_t g;
  UINT64 s1, s2;

  if (t == NULL || (s1 = wide_arg_scratch(t, f->rdi, 0)) == 0u ||
      (s2 = wide_arg_scratch(t, f->rdx, 1)) == 0u) {
    f->rax = 0u;
    return;
  }
  g = *f;
  g.rdi = s1;
  g.rdx = s2;
  g.r8 = 0u; /* progress callback pointer is not a bFailIfExists flag */
  api_copy_file_a(&g);
  *f = g;
}

static void api_get_current_directory_w(trap_frame_t *f) {
  task_t *t = sched_current();
  char    disp[VFS_PATH_MAX];
  UINT16  w[512];
  UINT32  sn = 0u;
  UINT32  wn;
  UINT32  cap = (UINT32)f->rdi;
  UINT64  buf = f->rdx;
  UINT32  i;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  win32_display_path(win32_cwd_get(t->pid), disp, sizeof(disp));
  while (disp[sn] != '\0') {
    sn++;
  }
  wn = win32_utf8_to_wide(disp, sn, w, 511u);
  w[wn] = 0u;
  if (buf == 0u || cap == 0u) {
    f->rax = wn + 1u;
    return;
  }
  if (cap < wn + 1u) {
    t->win32_last_error = 122u;
    f->rax = wn + 1u;
    return;
  }
  for (i = 0u; i <= wn; i++) {
    (void)user_copy(t->cr3, buf + (UINT64)i * 2u, &w[i], 2u, 1);
  }
  f->rax = wn;
}

static void api_set_current_directory_w(trap_frame_t *f) {
  task_t *t = sched_current();
  trap_frame_t g;
  UINT64 s;

  if (t == NULL || (s = wide_arg_scratch(t, f->rdi, 0)) == 0u) {
    f->rax = 0u;
    return;
  }
  g = *f;
  g.rdi = s;
  api_set_current_directory_a(&g);
  *f = g;
}

static void api_get_full_path_name_w(trap_frame_t *f) {
  task_t *t = sched_current();
  char    in[VFS_PATH_MAX];
  char    abs[VFS_PATH_MAX];
  char    resolved[VFS_PATH_MAX];
  char    disp[VFS_PATH_MAX];
  UINT16  w[512];
  UINT32  sn = 0u;
  UINT32  wn;
  UINT32  nbuf = (UINT32)f->rdx;
  UINT64  buf = f->r8;
  UINT32  i;
  UINT32  last = 0xFFFFFFFFu;

  if (t == NULL || win32_read_wide_utf8(t, f->rdi, in, sizeof(in)) != 0) {
    f->rax = 0u;
    return;
  }
  if (win32_norm_path(in, win32_cwd_get(t->pid), abs, sizeof(abs)) != 0) {
    f->rax = 0u;
    return;
  }
  if (win32_fs_resolve_ci(abs, resolved, sizeof(resolved), NULL) == 0) {
    win32_display_path(resolved, disp, sizeof(disp));
  } else {
    win32_display_path(abs, disp, sizeof(disp));
  }
  while (disp[sn] != '\0') {
    sn++;
  }
  wn = win32_utf8_to_wide(disp, sn, w, 511u);
  w[wn] = 0u;
  for (i = 0u; i < wn; i++) {
    if (w[i] == '\\' || w[i] == '/') {
      last = i;
    }
  }
  if (f->r9 != 0u) {
    UINT64 part = buf + (UINT64)(last == 0xFFFFFFFFu ? 0u : last + 1u) * 2u;

    (void)user_copy(t->cr3, f->r9, &part, 8u, 1);
  }
  if (buf == 0u || nbuf == 0u) {
    f->rax = wn + 1u;
    return;
  }
  if (nbuf < wn + 1u) {
    f->rax = wn + 1u;
    return;
  }
  for (i = 0u; i <= wn; i++) {
    (void)user_copy(t->cr3, buf + (UINT64)i * 2u, &w[i], 2u, 1);
  }
  f->rax = wn;
}

static void api_get_file_attributes_ex(trap_frame_t *f, int wide) {
  task_t   *t = sched_current();
  char      path[VFS_PATH_MAX];
  vfs_fs_t *fs = NULL;
  UINT32    ino;
  UINT64    size = 0u;
  UINT16    mode = 0u;
  UINT8     data[36];
  UINT64    out_va = f->r8;

  if (t == NULL || out_va == 0u ||
      (wide ? win32_path_wide(t, f->rdi, path, sizeof(path))
            : win32_path(t, f->rdi, path, sizeof(path))) != 0) {
    if (t != NULL) t->win32_last_error = WIN32_ERROR_FILE_NOT_FOUND;
    f->rax = 0u;
    return;
  }
  ino = vfs_resolve_path(path, &fs);
  if (ino == 0u || fs == NULL || fs->stat(fs, ino, &size, &mode) != 0) {
    t->win32_last_error = WIN32_ERROR_FILE_NOT_FOUND;
    f->rax = 0u;
    return;
  }
  memset(data, 0, sizeof(data));
  data[0] = (UINT8)((mode == VFS_MODE_DIR) ? WIN32_A_DIRECTORY : WIN32_A_NORMAL);
  data[0x1C] = (UINT8)((size >> 32) & 0xFFu);
  data[0x1D] = (UINT8)((size >> 40) & 0xFFu);
  data[0x1E] = (UINT8)((size >> 48) & 0xFFu);
  data[0x1F] = (UINT8)((size >> 56) & 0xFFu);
  data[0x20] = (UINT8)(size & 0xFFu);
  data[0x21] = (UINT8)((size >> 8) & 0xFFu);
  data[0x22] = (UINT8)((size >> 16) & 0xFFu);
  data[0x23] = (UINT8)((size >> 24) & 0xFFu);
  if (user_copy(t->cr3, out_va, data, sizeof(data), 1) != 0) {
    f->rax = 0u;
    return;
  }
  t->win32_last_error = 0u;
  f->rax = 1u;
}

static void api_get_file_attributes_ex_a(trap_frame_t *f) {
  api_get_file_attributes_ex(f, 0);
}

static void api_get_file_attributes_ex_w(trap_frame_t *f) {
  api_get_file_attributes_ex(f, 1);
}

static void api_set_file_attributes(trap_frame_t *f, int wide) {
  task_t   *t = sched_current();
  char      path[VFS_PATH_MAX];
  vfs_fs_t *fs = NULL;

  if (t == NULL ||
      (wide ? win32_path_wide(t, f->rdi, path, sizeof(path))
            : win32_path(t, f->rdi, path, sizeof(path))) != 0 ||
      vfs_resolve_path(path, &fs) == 0u || fs == NULL) {
    if (t != NULL) t->win32_last_error = WIN32_ERROR_FILE_NOT_FOUND;
    f->rax = 0u;
    return;
  }
  t->win32_last_error = 0u;
  f->rax = 1u;
}

static void api_set_file_attributes_a(trap_frame_t *f) {
  api_set_file_attributes(f, 0);
}

static void api_set_file_attributes_w(trap_frame_t *f) {
  api_set_file_attributes(f, 1);
}

static UINT32 win32_temp_counter;

static void api_get_temp_file_name(trap_frame_t *f, int wide) {
  task_t   *t = sched_current();
  char      dir[VFS_PATH_MAX];
  char      prefix[32];
  char      disp[VFS_PATH_MAX];
  char      vfs[VFS_PATH_MAX];
  char      leaf[64];
  char      copy[VFS_PATH_MAX];
  char     *leafp = NULL;
  vfs_fs_t *fs = NULL;
  UINT32    parent = 0u;
  UINT32    ino;
  UINT32    n;
  UINT32    num;

  if (t == NULL || f->r9 == 0u) {
    f->rax = 0u;
    return;
  }
  if (wide) {
    if (f->rdi != 0u) {
      if (win32_read_wide_utf8(t, f->rdi, dir, sizeof(dir)) != 0) {
        f->rax = 0u;
        return;
      }
    } else {
      dir[0] = '\0';
    }
    if (f->rdx != 0u) {
      if (win32_read_wide_utf8(t, f->rdx, prefix, sizeof(prefix)) != 0) {
        f->rax = 0u;
        return;
      }
    } else {
      prefix[0] = '\0';
    }
  } else {
    dir[0] = '\0';
    prefix[0] = '\0';
    if (f->rdi != 0u) {
      (void)read_user_str(t->cr3, f->rdi, dir, sizeof(dir));
    }
    if (f->rdx != 0u) {
      (void)read_user_str(t->cr3, f->rdx, prefix, sizeof(prefix));
    }
  }
  if (dir[0] == '\0') {
    copy_text(dir, sizeof(dir), "C:\\Users\\alice\\AppData\\Local\\Temp");
  }
  n = 0u;
  while (dir[n] != '\0') n++;
  if (n > 0u && dir[n - 1u] != '\\' && dir[n - 1u] != '/' && n + 1u < sizeof(dir)) {
    dir[n++] = '\\';
    dir[n] = '\0';
  }
  if (prefix[0] == '\0') {
    copy_text(prefix, sizeof(prefix), "tmp");
  }
  win32_temp_counter++;
  num = win32_temp_counter & 0xFFFFu;
  copy_text(leaf, sizeof(leaf), prefix);
  n = 0u;
  while (leaf[n] != '\0' && n + 5u < sizeof(leaf)) n++;
  leaf[n++] = (char)('0' + ((num >> 12) & 0xFu));
  leaf[n++] = (char)('0' + ((num >> 8) & 0xFu));
  leaf[n++] = (char)('0' + ((num >> 4) & 0xFu));
  leaf[n++] = (char)('0' + (num & 0xFu));
  leaf[n++] = 'T';
  leaf[n++] = 'M';
  leaf[n++] = 'P';
  leaf[n] = '\0';
  /* Compose the display path without relying on libc snprintf. */
  {
    UINT32 p = 0u, q = 0u;

    while (dir[p] != '\0' && p + 1u < sizeof(disp)) {
      disp[p] = dir[p];
      p++;
    }
    disp[p] = '\0';
    while (leaf[q] != '\0' && p + 1u < sizeof(disp)) {
      disp[p++] = leaf[q++];
    }
    disp[p] = '\0';
  }
  if (win32_norm_path(disp, "/", vfs, sizeof(vfs)) != 0) {
    f->rax = 0u;
    return;
  }
  copy_text(copy, sizeof(copy), vfs);
  if (vfs_resolve_parent(copy, &fs, &parent, &leafp) != 0 ||
      fs == NULL || leafp == NULL || fs->readonly != 0u) {
    f->rax = 0u;
    return;
  }
  ino = fs->lookup(fs, parent, leafp);
  if (ino == 0u) {
    ino = fs->creat(fs, parent, leafp);
  }
  if (ino == 0u) {
    f->rax = 0u;
    return;
  }
  if (wide) {
    (void)win32_copy_out_w(t, f->r9, 260u, disp);
  } else {
    (void)win32_copy_out_a(t, f->r9, 260u, disp);
  }
  t->win32_last_error = 0u;
  f->rax = num == 0u ? 1u : num;
}

static void api_get_temp_file_name_a(trap_frame_t *f) {
  api_get_temp_file_name(f, 0);
}

static void api_get_temp_file_name_w(trap_frame_t *f) {
  api_get_temp_file_name(f, 1);
}

static void api_get_disk_free_space_ex_w(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT64 total = 0x0000000040000000ULL; /* 1 GiB reported volume */
  UINT64 avail = 0x0000000010000000ULL; /* 256 MiB free */

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  if (f->rdx != 0u) (void)user_copy(t->cr3, f->rdx, &avail, 8u, 1);
  if (f->r8 != 0u) (void)user_copy(t->cr3, f->r8, &total, 8u, 1);
  if (f->r9 != 0u) (void)user_copy(t->cr3, f->r9, &avail, 8u, 1);
  f->rax = 1u;
}

static void api_co_init(trap_frame_t *f) {
  f->rax = 0u; /* S_OK */
}

static void api_co_task_alloc(trap_frame_t *f) {
  api_local_alloc(f);
}

static void api_co_task_free(trap_frame_t *f) {
  api_local_free(f);
}

static void api_co_task_realloc(trap_frame_t *f) {
  f->r9 = f->rdx;
  f->r8 = f->rdi;
  /* CoTaskMemRealloc(pv, cb): rdi = pv, rdx = cb. */
  {
    task_t *t = sched_current();
    win32_alloc_t *old_a;
    win32_alloc_t *new_a;
    UINT64 old_size;
    UINT8  buf[1024];
    UINT64 off = 0u;

    if (t == NULL) {
      f->rax = 0u;
      return;
    }
    if (f->rdi == 0u) {
      new_a = arena_carve(t, f->rdx);
      f->rax = new_a != NULL ? new_a->va : 0u;
      return;
    }
    old_a = alloc_find(t->pid, f->rdi);
    if (old_a == NULL) {
      f->rax = 0u;
      return;
    }
    old_size = old_a->size;
    new_a = arena_carve(t, f->rdx);
    if (new_a == NULL) {
      f->rax = 0u;
      return;
    }
    while (off < old_size) {
      UINT32 chunk = (old_size - off > sizeof(buf)) ? (UINT32)sizeof(buf)
                                                    : (UINT32)(old_size - off);

      if (user_copy(t->cr3, old_a->va + off, buf, chunk, 0) != 0) {
        break;
      }
      (void)user_copy(t->cr3, new_a->va + off, buf, chunk, 1);
      off += chunk;
    }
    (void)arena_release(t->pid, old_a->va);
    f->rax = new_a->va;
  }
}

static const char *win32_shell_folder(UINT32 csidl) {
  switch (csidl & 0xFFu) {
  case 0x1au: return "C:\\Users\\alice\\AppData\\Roaming";
  case 0x1cu: return "C:\\Users\\alice\\AppData\\Local";
  case 0x28u: return "C:\\Users\\alice";
  case 0x05u: return "C:\\Users\\alice\\Documents";
  case 0x10u: return "C:\\Users\\alice\\Desktop";
  case 0x26u: return "C:\\Program Files";
  case 0x24u: return "C:\\Windows";
  case 0x25u: return "C:\\Windows\\System32";
  case 0x23u: return "C:\\ProgramData";
  case 0x2au: return "C:\\Program Files (x86)";
  case 0x1bu: return "C:\\ProgramData";
  case 0x14u: return "C:\\Windows\\Fonts";
  case 0x0du: return "C:\\Users\\alice\\Music";
  case 0x0eu: return "C:\\Users\\alice\\Videos";
  case 0x27u: return "C:\\Users\\alice\\Pictures";
  case 0x2eu: return "C:\\Users\\Public\\Documents";
  default:    return "C:\\Users\\alice";
  }
}

static void api_sh_get_folder_path(trap_frame_t *f, int wide) {
  task_t *t = sched_current();
  const char *path;
  UINT64 dst = 0u;

  if (t == NULL || stack_arg(f, t, 5u, &dst) != 0 || dst == 0u) {
    f->rax = 0x80070057u;
    return;
  }
  path = win32_shell_folder((UINT32)f->rdx);
  if (wide) {
    (void)win32_copy_out_w(t, dst, 260u, path);
  } else {
    (void)win32_copy_out_a(t, dst, 260u, path);
  }
  f->rax = 0u;
}

static void api_shell_execute_a(trap_frame_t *f) {
  task_t *t = sched_current();

  if (t != NULL) {
    t->win32_last_error = 1155u; /* ERROR_NO_ASSOCIATION */
  }
  f->rax = 0u;
}

/* ---- C runtime (msvcrt / ucrtbase) ------------------------------------- */

static UINT8 crt_get8(task_t *t, UINT64 va) {
  UINT8 c = 0u;

  (void)user_copy(t->cr3, va, &c, 1u, 0);
  return c;
}

static UINT16 crt_get16(task_t *t, UINT64 va) {
  UINT16 c = 0u;

  (void)user_copy(t->cr3, va, &c, 2u, 0);
  return c;
}

static void crt_put8(task_t *t, UINT64 va, UINT8 c) {
  (void)user_copy(t->cr3, va, &c, 1u, 1);
}

static void crt_put16(task_t *t, UINT64 va, UINT16 c) {
  (void)user_copy(t->cr3, va, &c, 2u, 1);
}

static UINT64 crt_strlen_va(task_t *t, UINT64 va, UINT64 max) {
  UINT64 i;

  if (va == 0u) {
    return 0u;
  }
  for (i = 0u; i < max; i++) {
    if (crt_get8(t, va + i) == 0u) {
      return i;
    }
  }
  return max;
}

static UINT64 crt_wstrlen_va(task_t *t, UINT64 va, UINT64 max) {
  UINT64 i;

  if (va == 0u) {
    return 0u;
  }
  for (i = 0u; i < max; i++) {
    if (crt_get16(t, va + i * 2u) == 0u) {
      return i;
    }
  }
  return max;
}

static int crt_read_str(task_t *t, UINT64 va, char *out, UINT32 cap) {
  UINT32 i;

  if (out == NULL || cap == 0u) {
    return -1;
  }
  out[0] = '\0';
  if (va == 0u) {
    return -1;
  }
  for (i = 0u; i + 1u < cap; i++) {
    UINT8 c = crt_get8(t, va + i);

    out[i] = (char)c;
    if (c == 0u) {
      return 0;
    }
  }
  out[cap - 1u] = '\0';
  return 0;
}

static void crt_write_str(task_t *t, UINT64 va, const char *s) {
  UINT32 i = 0u;

  if (va == 0u) {
    return;
  }
  do {
    crt_put8(t, va + i, (UINT8)s[i]);
  } while (s[i++] != '\0');
}

static UINT64 crt_strlen_va8(task_t *t, UINT64 va) {
  return crt_strlen_va(t, va, 1u << 20);
}

static void api_crt_memcpy_common(trap_frame_t *f, int move) {
  task_t *t = sched_current();
  UINT64  dst = f->rdi;
  UINT64  src = f->rdx;
  UINT64  len = f->r8;
  UINT8   buf[1024];

  if (t == NULL || len > 256ULL * 1024ULL * 1024ULL) {
    f->rax = 0u;
    return;
  }
  if (!move || dst <= src || dst >= src + len) {
    UINT64 off = 0u;

    while (off < len) {
      UINT32 chunk = (len - off > sizeof(buf)) ? (UINT32)sizeof(buf)
                                              : (UINT32)(len - off);

      if (user_copy(t->cr3, src + off, buf, chunk, 0) != 0) {
        break;
      }
      if (user_copy(t->cr3, dst + off, buf, chunk, 1) != 0) {
        break;
      }
      off += chunk;
    }
  } else {
    UINT64 rem = len;

    while (rem > 0u) {
      UINT32 chunk = (rem > sizeof(buf)) ? (UINT32)sizeof(buf) : (UINT32)rem;
      UINT64 start = rem - chunk;

      if (user_copy(t->cr3, src + start, buf, chunk, 0) != 0) {
        break;
      }
      if (user_copy(t->cr3, dst + start, buf, chunk, 1) != 0) {
        break;
      }
      rem = start;
    }
  }
  f->rax = dst;
}

static void api_crt_memset(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT64  dst = f->rdi;
  UINT32  val = (UINT32)f->rdx & 0xFFu;
  UINT64  len = f->r8;
  UINT8   buf[256];
  UINT64  off = 0u;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  memset(buf, (int)val, sizeof(buf));
  while (off < len) {
    UINT32 chunk = (len - off > sizeof(buf)) ? (UINT32)sizeof(buf)
                                            : (UINT32)(len - off);

    if (user_copy(t->cr3, dst + off, buf, chunk, 1) != 0) {
      break;
    }
    off += chunk;
  }
  f->rax = dst;
}

static void api_crt_memcmp(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT64  a = f->rdi;
  UINT64  b = f->rdx;
  UINT64  len = f->r8;
  UINT64  i;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  for (i = 0u; i < len; i++) {
    UINT8 x = crt_get8(t, a + i);
    UINT8 y = crt_get8(t, b + i);

    if (x != y) {
      f->rax = (UINT64)(INT64)((INT32)x - (INT32)y);
      return;
    }
  }
  f->rax = 0u;
}

static void api_crt_memchr(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT64  va = f->rdi;
  UINT8   want = (UINT8)((UINT32)f->rdx & 0xFFu);
  UINT64  len = f->r8;
  UINT64  i;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  for (i = 0u; i < len; i++) {
    if (crt_get8(t, va + i) == want) {
      f->rax = va + i;
      return;
    }
  }
  f->rax = 0u;
}

static void api_crt_strlen(trap_frame_t *f) {
  task_t *t = sched_current();

  f->rax = (t != NULL) ? crt_strlen_va8(t, f->rdi) : 0u;
}

static void api_crt_strnlen(trap_frame_t *f) {
  task_t *t = sched_current();

  f->rax = (t != NULL) ? crt_strlen_va(t, f->rdi, f->rdx) : 0u;
}

static int crt_strcmp_common(task_t *t, UINT64 a, UINT64 b, UINT64 n,
                             int limit, int ci) {
  UINT64 i;

  for (i = 0u; i < n; i++) {
    UINT8 x = crt_get8(t, a + i);
    UINT8 y = crt_get8(t, b + i);

    if (ci) {
      x = (UINT8)lower((char)x);
      y = (UINT8)lower((char)y);
    }
    if (x != y) {
      return (INT32)x - (INT32)y;
    }
    if (x == 0u) {
      return 0;
    }
  }
  (void)limit;
  return 0;
}

static void api_crt_strcmp(trap_frame_t *f, int ci) {
  task_t *t = sched_current();

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  f->rax = (UINT64)(INT64)crt_strcmp_common(t, f->rdi, f->rdx, 65536u, 0, ci);
}

static void api_crt_strncmp(trap_frame_t *f, int ci, int wide) {
  task_t *t = sched_current();
  UINT64  i;
  UINT64  n = f->r8;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  if (n > 65536u) {
    n = 65536u;
  }
  for (i = 0u; i < n; i++) {
    UINT16 x = wide ? crt_get16(t, f->rdi + i * 2u)
                    : (UINT16)crt_get8(t, f->rdi + i);
    UINT16 y = wide ? crt_get16(t, f->rdx + i * 2u)
                    : (UINT16)crt_get8(t, f->rdx + i);

    if (ci) {
      x = (UINT16)lower((char)x);
      y = (UINT16)lower((char)y);
    }
    if (x != y) {
      f->rax = (UINT64)(INT64)((INT32)x - (INT32)y);
      return;
    }
    if (x == 0u) {
      break;
    }
  }
  f->rax = 0u;
}

static void api_crt_strcpy(trap_frame_t *f) {
  task_t *t = sched_current();
  char    buf[4096];

  if (t == NULL || crt_read_str(t, f->rdx, buf, sizeof(buf)) != 0) {
    f->rax = 0u;
    return;
  }
  crt_write_str(t, f->rdi, buf);
  f->rax = f->rdi;
}

static void api_crt_strncpy(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT64  n = f->r8;
  UINT64  i;
  int     ended = 0;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  if (n > 1u << 20) {
    n = 1u << 20;
  }
  for (i = 0u; i < n; i++) {
    UINT8 c = 0u;

    if (!ended) {
      c = crt_get8(t, f->rdx + i);
      if (c == 0u) {
        ended = 1;
      }
    }
    crt_put8(t, f->rdi + i, c);
  }
  f->rax = f->rdi;
}

static void api_crt_strcat(trap_frame_t *f) {
  task_t *t = sched_current();
  char    a[4096];
  char    b[4096];

  if (t == NULL || crt_read_str(t, f->rdi, a, sizeof(a)) != 0 ||
      crt_read_str(t, f->rdx, b, sizeof(b)) != 0) {
    f->rax = 0u;
    return;
  }
  (void)append_text(a, sizeof(a), b);
  crt_write_str(t, f->rdi, a);
  f->rax = f->rdi;
}

static void api_crt_strchr(trap_frame_t *f, int reverse) {
  task_t *t = sched_current();
  char    s[4096];
  UINT32  len;
  UINT32  i;
  UINT8   want = (UINT8)((UINT32)f->rdx & 0xFFu);
  UINT64  hit = 0u;

  if (t == NULL || crt_read_str(t, f->rdi, s, sizeof(s)) != 0) {
    f->rax = 0u;
    return;
  }
  len = 0u;
  while (s[len] != '\0') {
    len++;
  }
  if (want == 0u) {
    f->rax = f->rdi + len;
    return;
  }
  for (i = 0u; i < len; i++) {
    if ((UINT8)s[i] == want) {
      hit = f->rdi + i;
      if (!reverse) {
        break;
      }
    }
  }
  f->rax = hit;
}

static void api_crt_strstr(trap_frame_t *f) {
  task_t *t = sched_current();
  char    hay[4096];
  char    needle[512];
  UINT32  hl;
  UINT32  nl;
  UINT32  i;
  UINT32  j;

  if (t == NULL || crt_read_str(t, f->rdi, hay, sizeof(hay)) != 0 ||
      crt_read_str(t, f->rdx, needle, sizeof(needle)) != 0) {
    f->rax = 0u;
    return;
  }
  hl = 0u;
  nl = 0u;
  while (hay[hl] != '\0') {
    hl++;
  }
  while (needle[nl] != '\0') {
    nl++;
  }
  if (nl == 0u) {
    f->rax = f->rdi;
    return;
  }
  for (i = 0u; i + nl <= hl; i++) {
    for (j = 0u; j < nl; j++) {
      if (hay[i + j] != needle[j]) {
        break;
      }
    }
    if (j == nl) {
      f->rax = f->rdi + i;
      return;
    }
  }
  f->rax = 0u;
}

static void api_crt_wcslen(trap_frame_t *f) {
  task_t *t = sched_current();

  f->rax = (t != NULL) ? crt_wstrlen_va(t, f->rdi, 1u << 20) : 0u;
}

static void api_crt_wcscpy(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT64  i;

  if (t == NULL || f->rdi == 0u) {
    f->rax = 0u;
    return;
  }
  for (i = 0u; i < 65536u; i++) {
    UINT16 c = crt_get16(t, f->rdx + i * 2u);

    crt_put16(t, f->rdi + i * 2u, c);
    if (c == 0u) {
      break;
    }
  }
  f->rax = f->rdi;
}

static void api_crt_wcscmp(trap_frame_t *f, int ci) {
  task_t *t = sched_current();
  UINT64  i;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  for (i = 0u; i < 65536u; i++) {
    UINT16 x = crt_get16(t, f->rdi + i * 2u);
    UINT16 y = crt_get16(t, f->rdx + i * 2u);

    if (ci) {
      if (x < 128u) {
        x = (UINT16)lower((char)x);
      }
      if (y < 128u) {
        y = (UINT16)lower((char)y);
      }
    }
    if (x != y) {
      f->rax = (UINT64)(INT64)((INT32)x - (INT32)y);
      return;
    }
    if (x == 0u) {
      break;
    }
  }
  f->rax = 0u;
}

static void api_crt_atoi(trap_frame_t *f, int is_long) {
  task_t *t = sched_current();
  char    s[128];
  UINT32  i = 0u;
  int     neg = 0;
  INT64   v = 0;

  if (t == NULL || crt_read_str(t, f->rdi, s, sizeof(s)) != 0) {
    f->rax = 0u;
    return;
  }
  while (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r') {
    i++;
  }
  if (s[i] == '-' || s[i] == '+') {
    neg = (s[i] == '-');
    i++;
  }
  while (s[i] >= '0' && s[i] <= '9') {
    v = v * 10 + (s[i] - '0');
    i++;
  }
  if (neg) {
    v = -v;
  }
  if (is_long) {
    f->rax = (UINT64)(INT64)(INT32)v;
  } else {
    f->rax = (UINT64)(INT64)(INT32)v;
  }
}

static void api_crt_strtol(trap_frame_t *f, int uns) {
  task_t *t = sched_current();
  char    s[256];
  UINT32  i = 0u;
  int     neg = 0;
  UINT32  base = (UINT32)f->r8;
  UINT64  v = 0u;

  if (t == NULL || crt_read_str(t, f->rdi, s, sizeof(s)) != 0) {
    f->rax = 0u;
    return;
  }
  while (s[i] == ' ' || s[i] == '\t') {
    i++;
  }
  if (s[i] == '-' || s[i] == '+') {
    neg = (s[i] == '-');
    i++;
  }
  if (base == 0u) {
    if (s[i] == '0' && (s[i + 1u] == 'x' || s[i + 1u] == 'X')) {
      base = 16u;
      i += 2u;
    } else if (s[i] == '0') {
      base = 8u;
      i++;
    } else {
      base = 10u;
    }
  } else if (base == 16u && s[i] == '0' &&
             (s[i + 1u] == 'x' || s[i + 1u] == 'X')) {
    i += 2u;
  }
  if (base < 2u || base > 36u) {
    base = 10u;
  }
  while (s[i] != '\0') {
    char c = s[i];
    UINT32 d;

    if (c >= '0' && c <= '9') {
      d = (UINT32)(c - '0');
    } else if (c >= 'a' && c <= 'z') {
      d = (UINT32)(c - 'a' + 10);
    } else if (c >= 'A' && c <= 'Z') {
      d = (UINT32)(c - 'A' + 10);
    } else {
      break;
    }
    if (d >= base) {
      break;
    }
    v = v * base + d;
    i++;
  }
  if (neg && !uns) {
    v = (UINT64)(-(INT64)v);
  }
  if (f->rdx != 0u) {
    UINT64 endp;

    if (neg && i == 0u) {
      endp = f->rdi;
    } else {
      endp = f->rdi + i;
    }
    (void)user_copy(t->cr3, f->rdx, &endp, 8u, 1);
  }
  f->rax = uns ? (UINT64)(UINT32)v : (UINT64)(INT64)(INT32)v;
}

static void api_crt_malloc(trap_frame_t *f) {
  task_t *t = sched_current();
  win32_alloc_t *a;

  if (t == NULL || f->rdi > 128ULL * 1024ULL * 1024ULL) {
    f->rax = 0u;
    return;
  }
  a = arena_carve(t, f->rdi == 0u ? 1u : f->rdi);
  f->rax = a != NULL ? a->va : 0u;
}

static void api_crt_calloc(trap_frame_t *f) {
  task_t *t = sched_current();
  win32_alloc_t *a;
  UINT64 total;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  if (f->rdi != 0u && f->rdx > (128ULL * 1024ULL * 1024ULL) / f->rdi) {
    f->rax = 0u;
    return;
  }
  total = f->rdi * f->rdx;
  a = arena_carve(t, total == 0u ? 1u : total);
  f->rax = a != NULL ? a->va : 0u;
}

static void api_crt_realloc(trap_frame_t *f) {
  task_t *t = sched_current();
  win32_alloc_t *old_a;
  win32_alloc_t *new_a;
  UINT64 old_size;
  UINT8  buf[1024];
  UINT64 off = 0u;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  if (f->rdi == 0u) {
    if (f->rdx > 128ULL * 1024ULL * 1024ULL) {
      f->rax = 0u;
      return;
    }
    new_a = arena_carve(t, f->rdx == 0u ? 1u : f->rdx);
    f->rax = new_a != NULL ? new_a->va : 0u;
    return;
  }
  old_a = alloc_find(t->pid, f->rdi);
  if (old_a == NULL) {
    f->rax = 0u;
    return;
  }
  if (f->rdx > 128ULL * 1024ULL * 1024ULL) {
    f->rax = 0u;
    return;
  }
  old_size = old_a->size;
  new_a = arena_carve(t, f->rdx == 0u ? 1u : f->rdx);
  if (new_a == NULL) {
    f->rax = 0u;
    return;
  }
  while (off < old_size) {
    UINT32 chunk = (old_size - off > sizeof(buf)) ? (UINT32)sizeof(buf)
                                                  : (UINT32)(old_size - off);

    if (user_copy(t->cr3, old_a->va + off, buf, chunk, 0) != 0) {
      break;
    }
    (void)user_copy(t->cr3, new_a->va + off, buf, chunk, 1);
    off += chunk;
  }
  (void)arena_release(t->pid, old_a->va);
  f->rax = new_a->va;
}

static void api_crt_free(trap_frame_t *f) {
  task_t *t = sched_current();

  if (t != NULL && f->rdi != 0u) {
    (void)arena_release(t->pid, f->rdi);
  }
  f->rax = 0u;
}

/* ---- printf family ----------------------------------------------------- */

typedef struct {
  task_t *t;
  int     user;
  UINT64  dst;
  UINT32  cap;
  UINT32  total;
  UINT32  n;
  char    buf[128];
} crt_sink_t;

typedef struct {
  task_t       *t;
  trap_frame_t *f;
  int           mode;     /* 0 call args, 1 va_list pointer */
  UINT32        next_arg;
  UINT64        va_ptr;
} crt_args_t;

static UINT64 crt_arg_next(crt_args_t *a) {
  UINT64 v = 0u;

  if (a->mode == 1) {
    if (user_copy(a->t->cr3, a->va_ptr, &v, 8u, 0) != 0) {
      return 0u;
    }
    a->va_ptr += 8u;
    return v;
  }
  if (a->next_arg == 1u) {
    a->next_arg++;
    return a->f->rdi;
  }
  if (a->next_arg == 2u) {
    a->next_arg++;
    return a->f->rdx;
  }
  if (a->next_arg == 3u) {
    a->next_arg++;
    return a->f->r8;
  }
  if (a->next_arg == 4u) {
    a->next_arg++;
    return a->f->r9;
  }
  {
    UINT64 va = a->f->rsp + 0x28u + (UINT64)(a->next_arg - 5u) * 8u;

    a->next_arg++;
    (void)user_copy(a->t->cr3, va, &v, 8u, 0);
    return v;
  }
}

static void crt_sink_flush(crt_sink_t *s) {
  if (s->n == 0u) {
    return;
  }
  if (s->user) {
    UINT32 start = s->total - s->n;
    UINT32 i;

    for (i = 0u; i < s->n; i++) {
      UINT32 pos = start + i;

      if (pos < s->cap) {
        crt_put8(s->t, s->dst + pos, (UINT8)s->buf[i]);
      }
    }
  } else {
    s->buf[s->n] = '\0';
    kputs(s->buf);
  }
  s->n = 0u;
}

static void crt_sink_putc(crt_sink_t *s, char c) {
  s->buf[s->n++] = c;
  s->total++;
  if (s->n == sizeof(s->buf)) {
    crt_sink_flush(s);
  }
}

static void crt_sink_puts(crt_sink_t *s, const char *p, UINT32 len) {
  UINT32 i;

  for (i = 0u; i < len; i++) {
    crt_sink_putc(s, p[i]);
  }
}

static void crt_format_int(crt_sink_t *s, const char *body, UINT32 blen,
                           const char *prefix, UINT32 plen, int left,
                           int zero, int width) {
  UINT32 pad = (width > (int)(blen + plen)) ? (UINT32)width - blen - plen : 0u;
  UINT32 i;

  if (!left && !zero) {
    for (i = 0u; i < pad; i++) {
      crt_sink_putc(s, ' ');
    }
  }
  crt_sink_puts(s, prefix, plen);
  if (!left && zero) {
    for (i = 0u; i < pad; i++) {
      crt_sink_putc(s, '0');
    }
  }
  crt_sink_puts(s, body, blen);
  if (left) {
    for (i = 0u; i < pad; i++) {
      crt_sink_putc(s, ' ');
    }
  }
}

static UINT32 crt_utoa(UINT64 v, UINT32 base, int upper, char *out) {
  const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
  char tmp[64];
  UINT32 n = 0u;
  UINT32 i;

  if (v == 0u) {
    out[0] = '0';
    return 1u;
  }
  while (v != 0u && n < sizeof(tmp)) {
    tmp[n++] = digits[v % base];
    v /= base;
  }
  for (i = 0u; i < n; i++) {
    out[i] = tmp[n - 1u - i];
  }
  return n;
}

static void crt_format_run(crt_sink_t *s, task_t *t, const char *fmt,
                           crt_args_t *args) {
  const char *p = fmt;

  while (*p != '\0') {
    int left = 0;
    int zero = 0;
    int plus = 0;
    int space = 0;
    int alt = 0;
    int width = 0;
    int prec = -1;
    int long64 = 0;
    int wide = 0;
    char spec;
    char num[96];
    char prefix[4];
    UINT32 plen = 0u;

    if (*p != '%') {
      crt_sink_putc(s, *p++);
      continue;
    }
    p++;
    if (*p == '%') {
      crt_sink_putc(s, '%');
      p++;
      continue;
    }
    for (;;) {
      if (*p == '-') {
        left = 1;
        p++;
      } else if (*p == '0') {
        zero = 1;
        p++;
      } else if (*p == '+') {
        plus = 1;
        p++;
      } else if (*p == ' ') {
        space = 1;
        p++;
      } else if (*p == '#') {
        alt = 1;
        p++;
      } else {
        break;
      }
    }
    if (*p == '*') {
      width = (int)(INT32)crt_arg_next(args);
      if (width < 0) {
        left = 1;
        width = -width;
      }
      p++;
    } else {
      while (*p >= '0' && *p <= '9') {
        width = width * 10 + (*p - '0');
        p++;
      }
    }
    if (*p == '.') {
      p++;
      prec = 0;
      if (*p == '*') {
        prec = (int)(INT32)crt_arg_next(args);
        p++;
      } else {
        while (*p >= '0' && *p <= '9') {
          prec = prec * 10 + (*p - '0');
          p++;
        }
      }
    }
    if (p[0] == 'I' && p[1] == '6' && p[2] == '4') {
      long64 = 1;
      p += 3;
    } else if (p[0] == 'l' && p[1] == 'l') {
      long64 = 1;
      p += 2;
    } else if (p[0] == 'z' || p[0] == 'j' || p[0] == 't') {
      long64 = 1;
      p++;
    } else if (p[0] == 'h') {
      p++;
      if (*p == 'h') {
        p++;
      }
    } else if (p[0] == 'l') {
      p++;
      if (*p == 's' || *p == 'c') {
        wide = 1;
      }
    } else if (p[0] == 'L') {
      p++;
    }
    spec = *p;
    if (spec == '\0') {
      break;
    }
    p++;
    if (spec == 'd' || spec == 'i') {
      UINT64 raw = crt_arg_next(args);
      INT64 v = long64 ? (INT64)raw : (INT64)(INT32)raw;
      UINT64 mag;
      UINT32 n;

      prefix[0] = '\0';
      plen = 0u;
      if (v < 0) {
        prefix[plen++] = '-';
        mag = (UINT64)(-(v + 1)) + 1u;
      } else {
        if (plus) {
          prefix[plen++] = '+';
        } else if (space) {
          prefix[plen++] = ' ';
        }
        mag = (UINT64)v;
      }
      n = crt_utoa(mag, 10u, 0, num);
      if (prec > 0 && (UINT32)prec > n) {
        UINT32 z = (UINT32)prec - n;
        UINT32 i;

        for (i = n; i > 0u; i--) {
          num[i + z - 1u] = num[i - 1u];
        }
        for (i = 0u; i < z; i++) {
          num[i] = '0';
        }
        n += z;
      }
      crt_format_int(s, num, n, prefix, plen, left, zero, width);
    } else if (spec == 'u' || spec == 'x' || spec == 'X' || spec == 'o') {
      UINT64 raw = crt_arg_next(args);
      UINT64 v = long64 ? raw : (UINT64)(UINT32)raw;
      UINT32 base = (spec == 'o') ? 8u : ((spec == 'u') ? 10u : 16u);
      UINT32 n;

      prefix[0] = '\0';
      plen = 0u;
      if (alt && spec != 'u') {
        if (spec == 'x') {
          prefix[plen++] = '0';
          prefix[plen++] = 'x';
        } else if (spec == 'X') {
          prefix[plen++] = '0';
          prefix[plen++] = 'X';
        }
      }
      n = crt_utoa(v, base, spec == 'X', num);
      if (prec > 0 && (UINT32)prec > n) {
        UINT32 z = (UINT32)prec - n;
        UINT32 i;

        for (i = n; i > 0u; i--) {
          num[i + z - 1u] = num[i - 1u];
        }
        for (i = 0u; i < z; i++) {
          num[i] = '0';
        }
        n += z;
      }
      crt_format_int(s, num, n, prefix, plen, left, zero, width);
    } else if (spec == 'p') {
      UINT64 v = crt_arg_next(args);
      UINT32 n = crt_utoa(v, 16u, 1, num);

      prefix[0] = '0';
      prefix[1] = 'x';
      plen = 2u;
      crt_format_int(s, num, n, prefix, plen, left, zero, width);
    } else if (spec == 'c') {
      UINT32 ch = (UINT32)crt_arg_next(args);
      char c = (char)(ch & 0xFFu);
      UINT32 pad = (width > 1) ? (UINT32)width - 1u : 0u;
      UINT32 i;

      if (!left) {
        for (i = 0u; i < pad; i++) {
          crt_sink_putc(s, ' ');
        }
      }
      crt_sink_putc(s, c);
      if (left) {
        for (i = 0u; i < pad; i++) {
          crt_sink_putc(s, ' ');
        }
      }
    } else if (spec == 's') {
      UINT64 ptr = crt_arg_next(args);
      char   buf[1024];
      UINT32 len = 0u;
      UINT32 limit;
      UINT32 pad;
      UINT32 i;

      if (ptr == 0u) {
        copy_text(buf, sizeof(buf), "(null)");
      } else if (wide) {
        UINT16 w[512];
        int rn = win32_read_wide(t, ptr, w, 512u);
        UINT32 wn = rn > 0 ? (UINT32)rn : 0u;

        (void)win32_wide_to_utf8(w, wn, buf, sizeof(buf));
      } else if (read_user_str(t->cr3, ptr, buf, sizeof(buf)) != 0) {
        buf[0] = '\0';
      }
      while (buf[len] != '\0') {
        len++;
      }
      limit = (prec >= 0 && (UINT32)prec < len) ? (UINT32)prec : len;
      pad = (width > (int)limit) ? (UINT32)width - limit : 0u;
      if (!left) {
        for (i = 0u; i < pad; i++) {
          crt_sink_putc(s, ' ');
        }
      }
      crt_sink_puts(s, buf, limit);
      if (left) {
        for (i = 0u; i < pad; i++) {
          crt_sink_putc(s, ' ');
        }
      }
    } else if (spec == 'f' || spec == 'F' || spec == 'g' || spec == 'G' ||
               spec == 'e' || spec == 'E') {
      /* Floating point lives in XMM registers under the Win64 ABI; the
       * compatibility gate does not capture them yet. Consume the GP shadow
       * slot so later integer arguments keep their positions, and print a
       * clearly bounded placeholder. */
      char tmp[32];
      UINT32 n = 0u;
      UINT32 i;

      (void)crt_arg_next(args);
      copy_text(tmp, sizeof(tmp), "0.000000");
      if (prec >= 0 && prec < 6) {
        tmp[2u + (UINT32)prec] = '\0';
      }
      if (prec > 6) {
        append_text(tmp, sizeof(tmp), "000000000000000000000000");
        if (prec < 30) {
          tmp[2u + (UINT32)prec] = '\0';
        }
      }
      n = 0u;
      while (tmp[n] != '\0') {
        n++;
      }
      for (i = 0u; i < n; i++) {
        crt_sink_putc(s, tmp[i]);
      }
    } else {
      crt_sink_putc(s, '%');
      crt_sink_putc(s, spec);
    }
  }
}

static void crt_run_console(trap_frame_t *f, task_t *t, UINT64 fmt_va,
                            UINT32 next_arg, int va_mode, UINT64 va_ptr) {
  char fmt[2048];
  crt_sink_t sink;
  crt_args_t args;

  if (read_user_str(t->cr3, fmt_va, fmt, sizeof(fmt)) != 0) {
    f->rax = 0u;
    return;
  }
  memset(&sink, 0, sizeof(sink));
  sink.t = t;
  sink.user = 0;
  args.t = t;
  args.f = f;
  args.mode = va_mode;
  args.next_arg = next_arg;
  args.va_ptr = va_ptr;
  crt_format_run(&sink, t, fmt, &args);
  crt_sink_flush(&sink);
  f->rax = sink.total;
}

static void crt_run_buffer(trap_frame_t *f, task_t *t, UINT64 dst, UINT64 cap,
                           UINT64 fmt_va, UINT32 next_arg, int va_mode,
                           UINT64 va_ptr, UINT64 size_in) {
  char fmt[2048];
  crt_sink_t sink;
  crt_args_t args;

  if (read_user_str(t->cr3, fmt_va, fmt, sizeof(fmt)) != 0) {
    f->rax = (UINT64)-1;
    return;
  }
  memset(&sink, 0, sizeof(sink));
  sink.t = t;
  sink.user = 1;
  sink.dst = dst;
  sink.cap = (UINT32)cap;
  args.t = t;
  args.f = f;
  args.mode = va_mode;
  args.next_arg = next_arg;
  args.va_ptr = va_ptr;
  crt_format_run(&sink, t, fmt, &args);
  crt_sink_flush(&sink);
  if (dst != 0u && size_in > 0u) {
    crt_put8(t, dst + ((UINT64)sink.total < size_in ? sink.total : size_in - 1u),
             0u);
  }
  f->rax = sink.total;
}

static void api_crt_printf(trap_frame_t *f) {
  task_t *t = sched_current();

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  crt_run_console(f, t, f->rdi, 2u, 0, 0u);
}

static void api_crt_fprintf(trap_frame_t *f) {
  task_t *t = sched_current();

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  crt_run_console(f, t, f->rdx, 3u, 0, 0u);
}

static void api_crt_vfprintf(trap_frame_t *f) {
  task_t *t = sched_current();

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  crt_run_console(f, t, f->rdx, 0u, 1, f->r8);
}

static void api_crt_sprintf(trap_frame_t *f) {
  task_t *t = sched_current();

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  crt_run_buffer(f, t, f->rdi, 1u << 20, f->rdx, 3u, 0, 0u, 1u << 20);
}

static void api_crt_snprintf(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT64  size = f->rdx;
  UINT64  cap = size > 0u ? size - 1u : 0u;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  crt_run_buffer(f, t, f->rdi, cap, f->r8, 4u, 0, 0u, size);
}

static void api_crt_vsnprintf(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT64  size = f->rdx;
  UINT64  cap = size > 0u ? size - 1u : 0u;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  crt_run_buffer(f, t, f->rdi, cap, f->r8, 0u, 1, f->r9, size);
}

static void api_crt_stdio_common_vfprintf(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT64  arglist = 0u;

  if (t == NULL || stack_arg(f, t, 5u, &arglist) != 0) {
    f->rax = 0u;
    return;
  }
  crt_run_console(f, t, f->r8, 0u, 1, arglist);
}

static void api_crt_puts(trap_frame_t *f) {
  task_t *t = sched_current();
  char    s[2048];

  if (t == NULL || read_user_str(t->cr3, f->rdi, s, sizeof(s)) != 0) {
    f->rax = 0u;
    return;
  }
  win32_console_emit(s, (UINT32)win32_strlen_va(t, f->rdi, sizeof(s)));
  win32_console_emit("\n", 1u);
  f->rax = 0u;
}

static void api_crt_putc(trap_frame_t *f) {
  char c = (char)((UINT32)f->rdi & 0xFFu);

  win32_console_emit(&c, 1u);
  f->rax = (UINT32)f->rdi & 0xFFu;
}

static void api_crt_fputs(trap_frame_t *f) {
  task_t *t = sched_current();
  char    s[2048];
  UINT32  len;

  if (t == NULL || read_user_str(t->cr3, f->rdi, s, sizeof(s)) != 0) {
    f->rax = 0u;
    return;
  }
  len = 0u;
  while (s[len] != '\0') {
    len++;
  }
  win32_console_emit(s, len);
  f->rax = 0u;
}

static void api_crt_exit(trap_frame_t *f) {
  sched_exit_current((int)(UINT32)f->rdi);
  f->rax = 0u;
}

static void api_crt_abort(trap_frame_t *f) {
  (void)f;
  sched_exit_current(3);
}

static void api_crt_ok(trap_frame_t *f) {
  f->rax = 0u;
}

static void api_crt_getmainargs(trap_frame_t *f) {
  task_t *t = sched_current();
  char    cmd[240];
  char    args[12][64];
  UINT32  argc = 0u;
  UINT32  i = 0u;
  UINT32  sn = 0u;
  win32_alloc_t *blk;
  UINT64  base;
  UINT64  strp;
  UINT64  envp;
  UINT64  zero = 0u;

  if (t == NULL || f->rdi == 0u || f->rdx == 0u || f->r8 == 0u) {
    f->rax = (UINT64)-1;
    return;
  }
  if (user_copy(t->cr3, WIN32_ARGV_VA, cmd, sizeof(cmd) - 1u, 0) != 0) {
    cmd[0] = '\0';
  }
  cmd[sizeof(cmd) - 1u] = '\0';
  /* Split the command line into argv tokens, honouring double quotes. */
  while (cmd[i] != '\0' && argc < 12u) {
    while (cmd[i] == ' ' || cmd[i] == '\t') {
      i++;
    }
    if (cmd[i] == '\0') {
      break;
    }
    sn = 0u;
    if (cmd[i] == '"') {
      i++;
      while (cmd[i] != '\0' && cmd[i] != '"' && sn + 1u < sizeof(args[0])) {
        args[argc][sn++] = cmd[i++];
      }
      if (cmd[i] == '"') {
        i++;
      }
    } else {
      while (cmd[i] != '\0' && cmd[i] != ' ' && cmd[i] != '\t' &&
             sn + 1u < sizeof(args[0])) {
        args[argc][sn++] = cmd[i++];
      }
    }
    args[argc][sn] = '\0';
    argc++;
  }
  if (argc == 0u) {
    copy_text(args[0], sizeof(args[0]), t->name);
    argc = 1u;
  }
  blk = arena_carve(t, 4096u);
  if (blk == NULL) {
    f->rax = (UINT64)-1;
    return;
  }
  base = blk->va;
  strp = base + 256u;
  envp = base + 3072u;
  for (i = 0u; i < argc; i++) {
    UINT64 len = 0u;
    UINT64 ptr = strp;
    UINT64 entry;

    while (args[i][len] != '\0') {
      len++;
    }
    if (strp + len + 1u >= envp) {
      argc = i;
      break;
    }
    (void)user_copy(t->cr3, strp, args[i], (UINT32)len + 1u, 1);
    entry = ptr;
    (void)user_copy(t->cr3, base + (UINT64)i * 8u, &entry, 8u, 1);
    strp += len + 1u;
  }
  (void)user_copy(t->cr3, base + (UINT64)argc * 8u, &zero, 8u, 1);
  (void)user_copy(t->cr3, envp, &zero, 8u, 1);
  {
    UINT32 ac = argc;
    UINT64 ap = base;
    UINT64 ep = envp;

    (void)user_copy(t->cr3, f->rdi, &ac, 4u, 1);
    (void)user_copy(t->cr3, f->rdx, &ap, 8u, 1);
    (void)user_copy(t->cr3, f->r8, &ep, 8u, 1);
  }
  (void)stack_arg(f, t, 5u, &zero);
  f->rax = 0u;
}

static void api_crt_iob_func(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT8  z[64];

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  memset(z, 0, sizeof(z));
  (void)user_copy(t->cr3, WIN32_ARGV_VA + 0x300ULL, z, sizeof(z), 1);
  (void)user_copy(t->cr3, WIN32_ARGV_VA + 0x340ULL, z, sizeof(z), 1);
  (void)user_copy(t->cr3, WIN32_ARGV_VA + 0x380ULL, z, sizeof(z), 1);
  f->rax = WIN32_ARGV_VA + 0x300ULL;
}

static void api_crt_errno(trap_frame_t *f) {
  f->rax = WIN32_DATA_VA + WIN32_DATA_ERRNO_OFF;
}

static void api_crt_localeconv(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT8  z[128];

  if (t != NULL) {
    memset(z, 0, sizeof(z));
    (void)user_copy(t->cr3, WIN32_DATA_VA + 0x100ULL, z, sizeof(z), 1);
  }
  f->rax = WIN32_DATA_VA + 0x100ULL;
}

static void api_crt_strerror(trap_frame_t *f) {
  task_t *t = sched_current();

  if (t != NULL) {
    (void)user_copy(t->cr3, WIN32_DATA_VA + 0x300ULL, "error", 6u, 1);
  }
  f->rax = WIN32_DATA_VA + 0x300ULL;
}

static void api_crt_time(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT64  now;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  now = win32_unix_time();
  if (f->rdi != 0u) {
    (void)user_copy(t->cr3, f->rdi, &now, 8u, 1);
  }
  f->rax = now;
}

static void api_crt_clock(trap_frame_t *f) {
  f->rax = (UINT32)(sched_ticks() * 10ULL);
}

static void api_crt_rand(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32  state = 0u;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  (void)user_copy(t->cr3, WIN32_DATA_VA + WIN32_DATA_RAND_OFF, &state, 4u, 0);
  if (state == 0u) {
    state = 1u;
  }
  state = state * 1103515245u + 12345u;
  (void)user_copy(t->cr3, WIN32_DATA_VA + WIN32_DATA_RAND_OFF, &state, 4u, 1);
  f->rax = (state >> 16) & 0x7FFFu;
}

static void api_crt_srand(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32  seed = (UINT32)f->rdi;

  if (t != NULL) {
    (void)user_copy(t->cr3, WIN32_DATA_VA + WIN32_DATA_RAND_OFF, &seed, 4u, 1);
  }
  f->rax = 0u;
}

static void api_crt_abs(trap_frame_t *f, int is64) {
  if (is64) {
    INT64 v = (INT64)f->rdi;

    f->rax = (UINT64)(v < 0 ? -v : v);
  } else {
    INT32 v = (INT32)f->rdi;

    f->rax = (UINT64)(INT64)(v < 0 ? -v : v);
  }
}

/* One switch for the whole extension block. Keeping it in one place makes
 * the ids contiguous with the enum tail and leaves the historical dispatch
 * untouched. */
/* ---- synchronization objects (single-threaded semantics) ---------------- */

#define WIN32_SYNC_BASE 0x27000000u
#define WIN32_SYNC_MAX  32u

typedef struct {
  UINT8  used;
  UINT64 owner;
  UINT8  type;       /* 0 event, 1 mutex, 2 semaphore */
  UINT8  manual;
  UINT8  signaled;
  UINT32 count;
  UINT32 max_count;
} win32_sync_t;

static win32_sync_t g_sync[WIN32_SYNC_MAX];

static void win32_sync_owner_exit(UINT64 pid) {
  UINT32 i;

  for (i = 0u; i < WIN32_SYNC_MAX; i++) {
    if (g_sync[i].used && g_sync[i].owner == pid) {
      memset(&g_sync[i], 0, sizeof(g_sync[i]));
    }
  }
}

static win32_sync_t *sync_from_handle(UINT32 h) {
  UINT32 slot;

  if ((h & 0xFFFF0000u) != WIN32_SYNC_BASE) {
    return NULL;
  }
  slot = h & 0xFFFFu;
  if (slot >= WIN32_SYNC_MAX || !g_sync[slot].used) {
    return NULL;
  }
  return &g_sync[slot];
}

static win32_sync_t *sync_alloc(task_t *t, UINT8 type) {
  UINT32 i;

  if (t == NULL) {
    return NULL;
  }
  for (i = 0u; i < WIN32_SYNC_MAX; i++) {
    if (!g_sync[i].used) {
      memset(&g_sync[i], 0, sizeof(g_sync[i]));
      g_sync[i].used = 1u;
      g_sync[i].owner = t->pid;
      g_sync[i].type = type;
      return &g_sync[i];
    }
  }
  return NULL;
}

static void api_create_event(trap_frame_t *f, int wide) {
  task_t *t = sched_current();
  win32_sync_t *s = sync_alloc(t, 0u);

  (void)wide;
  if (s == NULL) {
    f->rax = 0u;
    return;
  }
  s->manual = (UINT8)(f->rdx != 0u);
  s->signaled = (UINT8)(f->r8 != 0u);
  f->rax = (UINT64)(WIN32_SYNC_BASE | (UINT32)(s - g_sync));
}

static void api_set_event(trap_frame_t *f) {
  win32_sync_t *s = sync_from_handle((UINT32)f->rdi);

  if (s == NULL || s->type != 0u) {
    f->rax = 0u;
    return;
  }
  s->signaled = 1u;
  f->rax = 1u;
}

static void api_reset_event(trap_frame_t *f) {
  win32_sync_t *s = sync_from_handle((UINT32)f->rdi);

  if (s == NULL || s->type != 0u) {
    f->rax = 0u;
    return;
  }
  s->signaled = 0u;
  f->rax = 1u;
}

static int sync_try_acquire(win32_sync_t *s) {
  if (!s->signaled) {
    return 0;
  }
  if (s->type == 1u) {
    s->signaled = 0u;
  } else if (s->type == 2u) {
    if (s->count > 0u) {
      s->count--;
    }
    if (s->count == 0u) {
      s->signaled = 0u;
    }
  } else if (!s->manual) {
    s->signaled = 0u;
  }
  return 1;
}

static void api_wait_single(trap_frame_t *f, int ex) {
  task_t *t = sched_current();
  win32_sync_t *s = sync_from_handle((UINT32)f->rdi);

  (void)ex;
  if (s == NULL) {
    if (t != NULL) t->win32_last_error = WIN32_ERROR_INVALID_HANDLE;
    f->rax = 0xFFFFFFFFu; /* WAIT_FAILED */
    return;
  }
  if (sync_try_acquire(s)) {
    f->rax = 0u; /* WAIT_OBJECT_0 */
    return;
  }
  /* No second thread exists in this layer yet, so an unsignaled object can
   * never become signaled while we sit here. Report a timeout instead of
   * parking forever. */
  f->rax = 258u; /* WAIT_TIMEOUT */
}

static void api_create_mutex(trap_frame_t *f, int wide) {
  task_t *t = sched_current();
  win32_sync_t *s = sync_alloc(t, 1u);

  (void)wide;
  if (s == NULL) {
    f->rax = 0u;
    return;
  }
  s->signaled = (UINT8)(f->rdx == 0u);
  f->rax = (UINT64)(WIN32_SYNC_BASE | (UINT32)(s - g_sync));
}

static void api_release_mutex(trap_frame_t *f) {
  win32_sync_t *s = sync_from_handle((UINT32)f->rdi);

  if (s == NULL || s->type != 1u) {
    f->rax = 0u;
    return;
  }
  s->signaled = 1u;
  f->rax = 1u;
}

static void api_create_semaphore(trap_frame_t *f, int wide) {
  task_t *t = sched_current();
  win32_sync_t *s = sync_alloc(t, 2u);

  (void)wide;
  if (s == NULL) {
    f->rax = 0u;
    return;
  }
  s->count = (UINT32)f->rdx;
  s->max_count = (UINT32)f->r8;
  if (s->max_count == 0u) {
    s->max_count = s->count == 0u ? 1u : s->count;
  }
  if (s->count > s->max_count) {
    s->count = s->max_count;
  }
  s->signaled = (UINT8)(s->count > 0u);
  f->rax = (UINT64)(WIN32_SYNC_BASE | (UINT32)(s - g_sync));
}

static void api_release_semaphore(trap_frame_t *f) {
  task_t *t = sched_current();
  win32_sync_t *s = sync_from_handle((UINT32)f->rdi);
  UINT32 prev;

  if (s == NULL || s->type != 2u) {
    f->rax = 0u;
    return;
  }
  prev = s->count;
  s->count += (UINT32)f->rdx;
  if (s->count > s->max_count) {
    s->count = s->max_count;
  }
  s->signaled = (UINT8)(s->count > 0u);
  if (f->r8 != 0u) {
    (void)user_copy(t->cr3, f->r8, &prev, 4u, 1);
  }
  f->rax = 1u;
}

static void api_wait_multiple(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32 count = (UINT32)f->rdi;
  UINT64 arr = f->rdx;
  UINT32 all = (UINT32)f->r8;
  UINT32 handles[64];
  UINT32 i;

  if (t == NULL || count == 0u || count > 64u || arr == 0u) {
    f->rax = 0xFFFFFFFFu;
    return;
  }
  for (i = 0u; i < count; i++) {
    if (user_copy(t->cr3, arr + (UINT64)i * 8u, &handles[i], 4u, 0) != 0) {
      f->rax = 0xFFFFFFFFu;
      return;
    }
  }
  if (all != 0u) {
    for (i = 0u; i < count; i++) {
      win32_sync_t *s = sync_from_handle(handles[i]);

      if (s == NULL || !s->signaled) {
        f->rax = 258u;
        return;
      }
    }
    for (i = 0u; i < count; i++) {
      win32_sync_t *s = sync_from_handle(handles[i]);

      if (s != NULL) {
        (void)sync_try_acquire(s);
      }
    }
    f->rax = 0u;
    return;
  }
  for (i = 0u; i < count; i++) {
    win32_sync_t *s = sync_from_handle(handles[i]);

    if (s != NULL && s->signaled) {
      (void)sync_try_acquire(s);
      f->rax = (UINT64)i;
      return;
    }
  }
  f->rax = 258u;
}

static void api_get_exit_code_process(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32 code = 0u;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  if (f->rdx != 0u) {
    (void)user_copy(t->cr3, f->rdx, &code, 4u, 1);
  }
  f->rax = 1u;
}

/* ---- system information and Unicode environment strings ----------------- */

static void api_get_version_ex_w(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT8 vi[276];
  UINT32 want;
  UINT32 size;
  UINT32 maj, min, build;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  if (user_copy(t->cr3, f->rdi, vi, 4u, 0) != 0) {
    f->rax = 0u;
    return;
  }
  want = (UINT32)vi[0] | ((UINT32)vi[1] << 8) | ((UINT32)vi[2] << 16) |
         ((UINT32)vi[3] << 24);
  if (want < 20u) {
    f->rax = 0u;
    return;
  }
  memset(vi, 0, sizeof(vi));
  compat_version(&maj, &min, &build);
  vi[0] = (UINT8)(want & 0xFFu);
  vi[1] = (UINT8)((want >> 8) & 0xFFu);
  vi[2] = (UINT8)((want >> 16) & 0xFFu);
  vi[3] = (UINT8)((want >> 24) & 0xFFu);
  vi[4] = (UINT8)(maj & 0xFFu);
  vi[5] = (UINT8)((maj >> 8) & 0xFFu);
  vi[6] = (UINT8)((maj >> 16) & 0xFFu);
  vi[7] = (UINT8)((maj >> 24) & 0xFFu);
  vi[8] = (UINT8)(min & 0xFFu);
  vi[9] = (UINT8)((min >> 8) & 0xFFu);
  vi[10] = (UINT8)((min >> 16) & 0xFFu);
  vi[11] = (UINT8)((min >> 24) & 0xFFu);
  vi[12] = (UINT8)(build & 0xFFu);
  vi[13] = (UINT8)((build >> 8) & 0xFFu);
  vi[14] = (UINT8)((build >> 16) & 0xFFu);
  vi[15] = (UINT8)((build >> 24) & 0xFFu);
  vi[16] = 2u;
  size = want > sizeof(vi) ? sizeof(vi) : want;
  if (user_copy(t->cr3, f->rdi, vi, size, 1) != 0) {
    f->rax = 0u;
    return;
  }
  f->rax = 1u;
}

static void api_get_native_system_info(trap_frame_t *f) {
  api_system_info(f);
}

static void api_is_processor_feature_present(trap_frame_t *f) {
  UINT32 feat = (UINT32)f->rdi;

  switch (feat) {
  case 3u:
  case 4u:
  case 6u:
  case 8u:
  case 10u:
  case 12u:
  case 13u:
  case 17u:
  case 23u:
  case 36u:
  case 37u:
  case 40u:
    f->rax = 1u;
    return;
  default:
    f->rax = 0u;
    return;
  }
}

static void api_get_system_time_precise(trap_frame_t *f) {
  api_get_system_time_as_file_time(f);
}

static void api_get_startup_info(trap_frame_t *f, int wide) {
  task_t *t = sched_current();
  UINT8 si[104];

  (void)wide;
  if (t == NULL || f->rdi == 0u) {
    f->rax = 0u;
    return;
  }
  memset(si, 0, sizeof(si));
  si[0] = 104u;
  (void)user_copy(t->cr3, f->rdi, si, sizeof(si), 1);
  f->rax = 0u;
}

static void api_get_env_strings(trap_frame_t *f, int wide) {
  task_t *t = sched_current();
  static UINT16 wblock[2048];
  static char ablock[2048];
  UINT32 i, j, pos = 0u;
  win32_alloc_t *a;
  UINT64 bytes;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  if (wide) {
    memset(wblock, 0, sizeof(wblock));
    for (i = 0u; i < WIN32_ENV_COUNT; i++) {
      const char *parts[3];
      UINT32 p;

      parts[0] = g_env_keys[i];
      parts[1] = "=";
      parts[2] = g_env_vals[i];
      for (p = 0u; p < 3u; p++) {
        const char *s = parts[p];
        UINT32 n = 0u;
        UINT16 tmp[256];
        UINT32 wn;

        while (s[n] != '\0') n++;
        wn = win32_utf8_to_wide(s, n, tmp, 255u);
        for (j = 0u; j < wn && pos + 1u < 2047u; j++) {
          wblock[pos++] = tmp[j];
        }
      }
      if (pos + 1u < 2048u) {
        wblock[pos++] = 0u;
      }
    }
    wblock[pos++] = 0u;
    bytes = (UINT64)pos * 2u;
    a = arena_carve(t, bytes);
    if (a == NULL) {
      f->rax = 0u;
      return;
    }
    if (user_copy(t->cr3, a->va, wblock, (UINT32)bytes, 1) != 0) {
      f->rax = 0u;
      return;
    }
    f->rax = a->va;
  } else {
    memset(ablock, 0, sizeof(ablock));
    for (i = 0u; i < WIN32_ENV_COUNT; i++) {
      const char *parts[4];

      parts[0] = g_env_keys[i];
      parts[1] = "=";
      parts[2] = g_env_vals[i];
      for (j = 0u; j < 3u; j++) {
        const char *s = parts[j];
        UINT32 k;

        for (k = 0u; s[k] != '\0' && pos + 1u < 2047u; k++) {
          ablock[pos++] = s[k];
        }
      }
      if (pos + 1u < 2048u) {
        ablock[pos++] = '\0';
      }
    }
    ablock[pos++] = '\0';
    a = arena_carve(t, pos);
    if (a == NULL) {
      f->rax = 0u;
      return;
    }
    if (user_copy(t->cr3, a->va, ablock, pos, 1) != 0) {
      f->rax = 0u;
      return;
    }
    f->rax = a->va;
  }
}

static void api_free_env_strings(trap_frame_t *f, int wide) {
  task_t *t = sched_current();

  (void)wide;
  if (t == NULL || f->rdi == 0u) {
    f->rax = 0u;
    return;
  }
  f->rax = (UINT64)arena_release(t->pid, f->rdi);
}

static UINT32 env_expand_utf8(const char *in, char *out, UINT32 cap) {
  UINT32 i = 0u, p = 0u;

  while (in[i] != '\0') {
    if (in[i] == '%') {
      UINT32 end = i + 1u;
      const char *val = NULL;

      while (in[end] != '\0' && in[end] != '%' && end < i + 64u) {
        end++;
      }
      if (in[end] == '%' && end > i) {
        val = win32_env_lookup_n(in + i + 1u, end - i - 1u);
      }
      if (val != NULL) {
        UINT32 v = 0u;

        while (val[v] != '\0' && p + 1u < cap) {
          out[p++] = val[v++];
        }
        i = end + 1u;
        continue;
      }
      if (in[end] == '%' && end > i + 1u) {
        UINT32 k = i;
        while (k <= end && p + 1u < cap) {
          out[p++] = in[k++];
        }
        i = end + 1u;
        continue;
      }
    }
    if (p + 1u < cap) {
      out[p++] = in[i];
    }
    i++;
  }
  out[p] = '\0';
  return p;
}

static void api_expand_environment_strings(trap_frame_t *f, int wide) {
  task_t *t = sched_current();
  char in[1024];
  char out[2048];
  UINT32 n;
  UINT64 src = f->rdi;
  UINT64 dst = f->rdx;
  UINT32 cap = (UINT32)f->r8;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  if (wide) {
    if (win32_read_wide_utf8(t, src, in, sizeof(in)) != 0) {
      f->rax = 0u;
      return;
    }
  } else if (read_user_str(t->cr3, src, in, sizeof(in)) != 0) {
    f->rax = 0u;
    return;
  }
  n = env_expand_utf8(in, out, sizeof(out));
  if (wide) {
    UINT16 w[1024];
    UINT32 wn = win32_utf8_to_wide(out, n, w, 1023u);
    UINT32 i;

    w[wn] = 0u;
    if (dst != 0u && cap > 0u) {
      UINT32 k = (wn < cap - 1u) ? wn : (cap - 1u);

      for (i = 0u; i <= k; i++) {
        (void)user_copy(t->cr3, dst + (UINT64)i * 2u, &w[i], 2u, 1);
      }
    }
    f->rax = wn + 1u;
  } else {
    UINT32 i;
    UINT32 k = 0u;

    if (dst != 0u && cap > 0u) {
      k = (n < cap - 1u) ? n : (cap - 1u);
      for (i = 0u; i <= k; i++) {
        UINT8 z = (i < k) ? (UINT8)out[i] : 0u;
        (void)user_copy(t->cr3, dst + i, &z, 1u, 1);
      }
    }
    f->rax = n + 1u;
  }
}

static void api_get_user_name_w(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32 size = 0u;
  const char *name = "alice";
  UINT32 req = 6u;
  UINT16 w[8];
  UINT32 i;

  if (t == NULL || f->rdx == 0u ||
      user_copy(t->cr3, f->rdx, &size, 4u, 0) != 0) {
    f->rax = 0u;
    return;
  }
  if (size < req || f->rdi == 0u) {
    (void)user_copy(t->cr3, f->rdx, &req, 4u, 1);
    t->win32_last_error = 122u;
    f->rax = 0u;
    return;
  }
  for (i = 0u; i < 6u; i++) {
    w[i] = (UINT16)(unsigned char)name[i];
  }
  for (i = 0u; i < 6u; i++) {
    (void)user_copy(t->cr3, f->rdi + (UINT64)i * 2u, &w[i], 2u, 1);
  }
  (void)user_copy(t->cr3, f->rdx, &req, 4u, 1);
  f->rax = 1u;
}

static void api_get_computer_name_w(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32 size = 0u;
  const char *name = "NOVUS";
  UINT32 len = 5u;
  UINT16 w[8];
  UINT32 i;

  if (t == NULL || f->rdx == 0u ||
      user_copy(t->cr3, f->rdx, &size, 4u, 0) != 0) {
    f->rax = 0u;
    return;
  }
  if (size < len + 1u || f->rdi == 0u) {
    UINT32 req = len + 1u;

    (void)user_copy(t->cr3, f->rdx, &req, 4u, 1);
    t->win32_last_error = 122u;
    f->rax = 0u;
    return;
  }
  for (i = 0u; i <= len; i++) {
    w[i] = (UINT16)(unsigned char)name[i];
  }
  for (i = 0u; i <= len; i++) {
    (void)user_copy(t->cr3, f->rdi + (UINT64)i * 2u, &w[i], 2u, 1);
  }
  (void)user_copy(t->cr3, f->rdx, &len, 4u, 1);
  f->rax = 1u;
}

static void api_get_cp_info(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT8 info[20];

  if (t == NULL || f->rdx == 0u) {
    f->rax = 0u;
    return;
  }
  memset(info, 0, sizeof(info));
  info[0] = 1u;
  info[2] = '?';
  (void)user_copy(t->cr3, f->rdx, info, sizeof(info), 1);
  f->rax = 1u;
}

/* ---- shell, shlwapi and wide string helpers ----------------------------- */

static UINT32 wide_u16_len(const UINT16 *w) {
  UINT32 n = 0u;

  while (w[n] != 0u) n++;
  return n;
}

static void wide_u16_copy(UINT16 *dst, UINT32 cap, const UINT16 *src) {
  UINT32 i = 0u;

  if (cap == 0u) return;
  while (src[i] != 0u && i + 1u < cap) {
    dst[i] = src[i];
    i++;
  }
  dst[i] = 0u;
}

static UINT32 wide_read_user(task_t *t, UINT64 va, UINT16 *out, UINT32 cap) {
  UINT32 i;

  if (t == NULL || va == 0u || out == NULL || cap == 0u) {
    if (out != NULL && cap > 0u) out[0] = 0u;
    return 0u;
  }
  for (i = 0u; i + 1u < cap; i++) {
    UINT16 c = 0u;

    if (user_copy(t->cr3, va + (UINT64)i * 2u, &c, 2u, 0) != 0) {
      break;
    }
    out[i] = c;
    if (c == 0u) {
      return i;
    }
  }
  out[i] = 0u;
  return i;
}

static void wide_write_user(task_t *t, UINT64 va, const UINT16 *w) {
  UINT32 i = 0u;

  if (t == NULL || va == 0u || w == NULL) return;
  while (i < 512u) {
    (void)user_copy(t->cr3, va + (UINT64)i * 2u, (void *)&w[i], 2u, 1);
    if (w[i] == 0u) break;
    i++;
  }
}

static void api_command_line_to_argv_w(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT16 cmd[512];
  UINT16 args[32][260];
  UINT32 argc = 0u;
  UINT32 i = 0u, n;
  UINT32 total = 0u;
  UINT32 header;
  win32_alloc_t *a;
  UINT64 ptrs[33];
  UINT64 cursor;

  if (t == NULL || f->rdi == 0u) {
    if (t != NULL) t->win32_last_error = 87u;
    f->rax = 0u;
    return;
  }
  n = wide_read_user(t, f->rdi, cmd, 512u);
  while (i < n) {
    UINT32 len = 0u;
    int quote = 0;

    while (i < n && (cmd[i] == ' ' || cmd[i] == '\t')) i++;
    if (i >= n) break;
    if (argc >= 32u) break;
    while (i < n) {
      UINT16 c = cmd[i];

      if (!quote && (c == ' ' || c == '\t')) {
        break;
      }
      if (c == '"') {
        quote = !quote;
        i++;
        continue;
      }
      if (c == '\\' && i + 1u < n && cmd[i + 1u] == '"') {
        cmd[i] = '\\';
        if (len + 1u < 259u) args[argc][len++] = '"';
        i += 2u;
        continue;
      }
      if (len + 1u < 259u) {
        args[argc][len++] = c;
      }
      i++;
    }
    args[argc][len] = 0u;
    total += len + 1u;
    argc++;
  }
  header = (argc + 1u) * 8u;
  a = arena_carve(t, header + (UINT64)total * 2u);
  if (a == NULL) {
    t->win32_last_error = 8u;
    f->rax = 0u;
    return;
  }
  if (argc == 0u) {
    t->win32_last_error = 9202u;
  } else {
    t->win32_last_error = 0u;
  }
  cursor = a->va + header;
  for (i = 0u; i < argc; i++) {
    UINT32 alen = wide_u16_len(args[i]);

    ptrs[i] = cursor;
    (void)user_copy(t->cr3, cursor, args[i], (alen + 1u) * 2u, 1);
    cursor += (UINT64)(alen + 1u) * 2u;
  }
  ptrs[argc] = 0u;
  for (i = 0u; i <= argc; i++) {
    (void)user_copy(t->cr3, a->va + (UINT64)i * 8u, &ptrs[i], 8u, 1);
  }
  if (f->rdx != 0u) {
    (void)user_copy(t->cr3, f->rdx, &argc, 4u, 1);
  }
  f->rax = a->va;
}

static void api_shell_execute_w(trap_frame_t *f) {
  task_t *t = sched_current();

  if (t != NULL) {
    t->win32_last_error = 1155u;
  }
  f->rax = 0u;
}

static int path_exists_wide(task_t *t, UINT64 va, UINT16 *mode_out) {
  char path[VFS_PATH_MAX];
  vfs_fs_t *fs = NULL;
  UINT32 ino;
  UINT64 size = 0u;
  UINT16 mode = 0u;

  if (win32_path_wide(t, va, path, sizeof(path)) != 0) {
    return 0;
  }
  ino = vfs_resolve_path(path, &fs);
  if (ino == 0u || fs == NULL) {
    return 0;
  }
  if (fs->stat != NULL && fs->stat(fs, ino, &size, &mode) == 0) {
    if (mode_out != NULL) *mode_out = mode;
  } else if (mode_out != NULL) {
    *mode_out = 0u;
  }
  return 1;
}

static void api_path_file_exists_w(trap_frame_t *f) {
  task_t *t = sched_current();

  f->rax = (t != NULL && path_exists_wide(t, f->rdi, NULL)) ? 1u : 0u;
}

static void api_path_is_directory_w(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT16 mode = 0u;

  f->rax = (t != NULL && path_exists_wide(t, f->rdi, &mode) &&
           mode == VFS_MODE_DIR) ? 1u : 0u;
}

static void api_path_remove_file_spec_w(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT16 w[520];
  UINT32 n, i;
  UINT32 last = 0xFFFFFFFFu;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  n = wide_read_user(t, f->rdi, w, 520u);
  for (i = 0u; i < n; i++) {
    if (w[i] == '\\' || w[i] == '/') last = i;
  }
  if (last == 0xFFFFFFFFu) {
    f->rax = 0u;
    return;
  }
  if (last == 0u) {
    w[0] = '\\';
    w[1] = 0u;
  } else {
    w[last] = 0u;
  }
  wide_write_user(t, f->rdi, w);
  f->rax = 1u;
}

static void api_path_find_file_name_w(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT16 w[520];
  UINT32 n, i;
  UINT32 last = 0xFFFFFFFFu;

  if (t == NULL || f->rdi == 0u) {
    f->rax = f->rdi;
    return;
  }
  n = wide_read_user(t, f->rdi, w, 520u);
  for (i = 0u; i < n; i++) {
    if (w[i] == '\\' || w[i] == '/') last = i;
  }
  f->rax = f->rdi + (UINT64)(last == 0xFFFFFFFFu ? 0u : last + 1u) * 2u;
}

static void api_path_strip_path_w(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT16 w[520];
  UINT32 n, i;
  UINT32 last = 0xFFFFFFFFu;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  n = wide_read_user(t, f->rdi, w, 520u);
  for (i = 0u; i < n; i++) {
    if (w[i] == '\\' || w[i] == '/') last = i;
  }
  if (last != 0xFFFFFFFFu) {
    UINT16 tmp[520];

    wide_u16_copy(tmp, 520u, w + last + 1u);
    wide_write_user(t, f->rdi, tmp);
  }
  f->rax = 0u;
}

static void api_path_combine_w(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT16 dir[520], file[520], out[520];
  UINT32 dn, fn, i;
  int absolute = 0;

  if (t == NULL || f->rdi == 0u) {
    f->rax = 0u;
    return;
  }
  dn = wide_read_user(t, f->rdx, dir, 520u);
  fn = wide_read_user(t, f->r8, file, 520u);
  (void)fn;
  if (wide_u16_len(file) >= 2u && file[1] == ':') absolute = 1;
  if (file[0] == '\\' || file[0] == '/') absolute = 1;
  if (absolute || dn == 0u) {
    wide_u16_copy(out, 520u, file);
  } else {
    i = 0u;
    while (i < dn && i + 1u < 520u) {
      out[i] = dir[i];
      i++;
    }
    if (i > 0u && out[i - 1u] != '\\' && out[i - 1u] != '/' && i + 1u < 520u) {
      out[i++] = '\\';
    }
    dn = 0u;
    while (file[dn] != 0u && i + 1u < 520u) {
      out[i++] = file[dn++];
    }
    out[i] = 0u;
  }
  wide_write_user(t, f->rdi, out);
  f->rax = f->rdi;
}

static void api_path_append_w(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT16 path[520], more[520], out[520];
  UINT32 pn, mn, i;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  pn = wide_read_user(t, f->rdi, path, 520u);
  (void)wide_read_user(t, f->rdx, more, 520u);
  for (i = 0u; i < pn && i + 1u < 520u; i++) out[i] = path[i];
  if (i > 0u && more[0] != 0u && out[i - 1u] != '\\' && out[i - 1u] != '/' &&
      i + 1u < 520u) {
    out[i++] = '\\';
  }
  mn = 0u;
  while (more[mn] != 0u && i + 1u < 520u) out[i++] = more[mn++];
  out[i] = 0u;
  wide_write_user(t, f->rdi, out);
  f->rax = 1u;
}

static void api_path_add_extension_w(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT16 path[520], ext[520], out[520];
  UINT32 pn, en, i, base = 0u;
  int has_dot = 0;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  pn = wide_read_user(t, f->rdi, path, 520u);
  (void)wide_read_user(t, f->rdx, ext, 520u);
  for (i = 0u; i < pn; i++) {
    if (path[i] == '\\' || path[i] == '/') base = i + 1u;
  }
  for (i = base; i < pn; i++) {
    if (path[i] == '.') { has_dot = 1; break; }
  }
  if (has_dot || ext[0] == 0u) {
    f->rax = 1u;
    return;
  }
  for (i = 0u; i < pn && i + 1u < 520u; i++) out[i] = path[i];
  en = 0u;
  while (ext[en] != 0u && i + 1u < 520u) out[i++] = ext[en++];
  out[i] = 0u;
  wide_write_user(t, f->rdi, out);
  f->rax = 1u;
}

static void api_lstr_cmp_w(trap_frame_t *f, int insensitive) {
  task_t *t = sched_current();
  UINT16 a[520], b[520];
  UINT32 i;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  (void)wide_read_user(t, f->rdi, a, 520u);
  (void)wide_read_user(t, f->rdx, b, 520u);
  for (i = 0u; ; i++) {
    UINT16 ca = a[i], cb = b[i];

    if (insensitive) {
      if (ca >= 'A' && ca <= 'Z') ca = (UINT16)(ca + 32u);
      if (cb >= 'A' && cb <= 'Z') cb = (UINT16)(cb + 32u);
    }
    if (ca != cb) {
      f->rax = ca < cb ? (UINT64)-1 : 1u;
      return;
    }
    if (ca == 0u) {
      f->rax = 0u;
      return;
    }
  }
}

static void api_lstr_cat_w(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT16 a[520], b[520], out[520];
  UINT32 an, i;

  if (t == NULL || f->rdi == 0u) {
    f->rax = f->rdi;
    return;
  }
  an = wide_read_user(t, f->rdi, a, 520u);
  (void)wide_read_user(t, f->rdx, b, 520u);
  for (i = 0u; i < an && i + 1u < 520u; i++) out[i] = a[i];
  an = 0u;
  while (b[an] != 0u && i + 1u < 520u) out[i++] = b[an++];
  out[i] = 0u;
  wide_write_user(t, f->rdi, out);
  f->rax = f->rdi;
}

static void api_lstr_cpyn_a(trap_frame_t *f) {
  task_t *t = sched_current();
  char src[520];
  UINT32 n = (UINT32)f->r8;
  UINT32 i;

  if (t == NULL || f->rdi == 0u || n == 0u) {
    f->rax = f->rdi;
    return;
  }
  if (f->rdx == 0u) {
    src[0] = '\0';
  } else {
    (void)read_user_str(t->cr3, f->rdx, src, sizeof(src));
  }
  for (i = 0u; i + 1u < n; i++) {
    UINT8 c = (UINT8)src[i];

    (void)user_copy(t->cr3, f->rdi + i, &c, 1u, 1);
    if (c == 0u) break;
  }
  if (i >= n - 1u) {
    UINT8 z = 0u;
    (void)user_copy(t->cr3, f->rdi + n - 1u, &z, 1u, 1);
  }
  f->rax = f->rdi;
}

static void api_lstr_cpyn_w(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT16 src[520], out[520];
  UINT32 n = (UINT32)f->r8;
  UINT32 i;

  if (t == NULL || f->rdi == 0u || n == 0u) {
    f->rax = f->rdi;
    return;
  }
  if (f->rdx == 0u) {
    src[0] = 0u;
  } else {
    (void)wide_read_user(t, f->rdx, src, 520u);
  }
  for (i = 0u; i + 1u < n && i < 519u; i++) {
    out[i] = src[i];
    if (src[i] == 0u) break;
  }
  if (i >= 519u) i = 519u;
  if (i + 1u < n) {
    out[i] = 0u;
  } else {
    out[n - 1u] = 0u;
  }
  wide_write_user(t, f->rdi, out);
  f->rax = f->rdi;
}


/* ---- twenty-eighth block: WPS Office compatibility --------------------- */

static int win32_ci_eq(const char *a, const char *b) {
  while (*a != '\0' && *b != '\0') {
    if (lower(*a) != lower(*b)) {
      return 0;
    }
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static int win32_str_len(const char *s) {
  int n = 0;

  while (s != NULL && s[n] != '\0') {
    n++;
  }
  return n;
}

static const char *const g_zh_day_names[7] = {
  "星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六",
};
static const char *const g_en_day_names[7] = {
  "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday",
};
static const char *const g_zh_day_abbr[7] = {
  "周日", "周一", "周二", "周三", "周四", "周五", "周六",
};
static const char *const g_en_day_abbr[7] = {
  "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat",
};
static const char *const g_zh_month_names[12] = {
  "一月", "二月", "三月", "四月", "五月", "六月",
  "七月", "八月", "九月", "十月", "十一月", "十二月",
};
static const char *const g_en_month_names[12] = {
  "January", "February", "March", "April", "May", "June",
  "July", "August", "September", "October", "November", "December",
};
static const char *const g_en_month_abbr[12] = {
  "Jan", "Feb", "Mar", "Apr", "May", "Jun",
  "Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
};

/* A compact GetLocaleInfo table good enough for WPS' UI language probe and
 * for the formatting helpers it initialises at startup.  Chinese (zh-CN) and
 * English (en-US) are both modelled; anything else falls back to en-US. */
static const char *win32_locale_value(UINT32 lcid, UINT32 type) {
  UINT32 t = type & 0xFFFFu;
  int zh = (lcid == 0x0804u || lcid == 0x0404u || lcid == 0x0C04u ||
            lcid == 0x1004u);
  UINT32 i;

  if (t >= 0x002Au && t <= 0x0030u) {
    i = t - 0x002Au;
    return zh ? g_zh_day_names[i] : g_en_day_names[i];
  }
  if (t >= 0x0031u && t <= 0x0037u) {
    i = t - 0x0031u;
    return zh ? g_zh_day_abbr[i] : g_en_day_abbr[i];
  }
  if (t >= 0x0038u && t <= 0x0043u) {
    i = t - 0x0038u;
    return zh ? g_zh_month_names[i] : g_en_month_names[i];
  }
  if (t >= 0x0044u && t <= 0x004Fu) {
    i = t - 0x0044u;
    return g_en_month_abbr[i];
  }
  switch (t) {
  case 0x0001u: return zh ? "0804" : "0409";
  case 0x0002u: return zh ? "中文(中国)" : "English (United States)";
  case 0x0003u: return zh ? "CHS" : "ENU";
  case 0x0004u: return zh ? "中文" : "English";
  case 0x0005u: return zh ? "86" : "1";
  case 0x0006u: return zh ? "中国" : "United States";
  case 0x0007u: return zh ? "CHN" : "USA";
  case 0x0008u: return zh ? "中国" : "United States";
  case 0x0009u: return zh ? "0804" : "0409";
  case 0x000Au: return zh ? "86" : "1";
  case 0x000Bu: return zh ? "936" : "1252";
  case 0x000Cu: return ",";
  case 0x000Du: return zh ? "1" : "0";
  case 0x000Eu: return ".";
  case 0x000Fu: return ",";
  case 0x0010u: return "3;0";
  case 0x0011u: return "2";
  case 0x0012u: return "1";
  case 0x0013u: return "0";
  case 0x0014u: return zh ? "¥" : "$";
  case 0x0015u: return zh ? "CNY" : "USD";
  case 0x0016u: return ",";
  case 0x0017u: return ".";
  case 0x0018u: return zh ? "1" : "0";
  case 0x0019u: return "2";
  case 0x001Au: return "0";
  case 0x001Bu: return "0";
  case 0x001Cu: return "0";
  case 0x001Du: return zh ? "yyyy-MM-dd" : "M/d/yyyy";
  case 0x001Eu: return zh ? "HH:mm:ss" : "H:mm:ss";
  case 0x001Fu: return zh ? "yyyy/M/d" : "M/d/yyyy";
  case 0x0020u: return zh ? "yyyy'年'M'月'd'日'" : "dddd, MMMM d, yyyy";
  case 0x0021u: return "1";
  case 0x0022u: return "1";
  case 0x0023u: return "1";
  case 0x0024u: return "1";
  case 0x0025u: return "1";
  case 0x0028u: return zh ? "上午" : "AM";
  case 0x0029u: return zh ? "下午" : "PM";
  case 0x0050u: return "";
  case 0x0051u: return "-";
  case 0x0052u: return "1";
  case 0x0053u: return "1";
  case 0x0054u: return "0";
  case 0x0055u: return "0";
  case 0x0056u: return "0";
  case 0x0057u: return "0";
  case 0x0059u: return zh ? "zh" : "en";
  case 0x005Au: return zh ? "CN" : "US";
  case 0x005Bu: return zh ? "CHN" : "USA";
  case 0x005Cu: return zh ? "156" : "840";
  case 0x005Du: return "0";
  case 0x005Eu: return "0";
  case 0x005Fu: return "0";
  case 0x0060u: return "0";
  case 0x0061u: return "0";
  case 0x0062u: return "0";
  case 0x0063u: return "0";
  case 0x0064u: return "0";
  case 0x0065u: return "0";
  case 0x0066u: return "0";
  case 0x0067u: return "0";
  case 0x0068u: return "0";
  case 0x0069u: return "0";
  case 0x006Au: return "0";
  case 0x006Bu: return "0";
  case 0x006Cu: return "0";
  case 0x006Du: return "0";
  case 0x006Eu: return "0";
  case 0x006Fu: return "0";
  case 0x0070u: return "0";
  case 0x0071u: return "0";
  case 0x1001u: return zh ? "Chinese (Simplified)" : "English";
  case 0x1002u: return zh ? "China" : "United States";
  case 0x1004u: return zh ? "936" : "1252";
  case 0x1010u: return "1";
  case 0x1011u: return zh ? "10008" : "10000";
  default: return "";
  }
}

static UINT32 win32_locale_number(const char *s, UINT32 type) {
  UINT32 v = 0;
  UINT32 base = ((type & 0xFFFFu) == 0x0001u) ? 16u : 10u;

  while (*s == ' ') s++;
  if (base == 16u && *s != '\0') {
    while (*s != '\0') {
      char c = *s++;
      UINT32 d;
      if (c >= '0' && c <= '9') d = (UINT32)(c - '0');
      else if (c >= 'a' && c <= 'f') d = (UINT32)(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') d = (UINT32)(c - 'A' + 10);
      else break;
      v = (v << 4) | d;
    }
    return v;
  }
  while (*s >= '0' && *s <= '9') {
    v = v * 10u + (UINT32)(*s - '0');
    s++;
  }
  return v;
}

static void api_get_locale_info(trap_frame_t *f, int wide) {
  task_t *t = sched_current();
  const char *val;
  UINT64 buf = f->r8;
  UINT32 cap = (UINT32)f->r9;
  UINT32 type = (UINT32)f->rdx;
  UINT32 n;

  if (t == NULL) {
    f->rax = 0u;
    return;
  }
  val = win32_locale_value((UINT32)f->rdi, type);
  if ((type & 0x20000000u) != 0u) {
    UINT32 v = win32_locale_number(val, type);

    if (buf == 0u || cap == 0u) {
      f->rax = wide ? 2u : 4u;
      return;
    }
    if (cap < (wide ? 2u : 4u)) {
      t->win32_last_error = 122u;
      f->rax = 0u;
      return;
    }
    if (wide) {
      UINT16 w[2];
      w[0] = (UINT16)(v & 0xFFFFu);
      w[1] = (UINT16)((v >> 16) & 0xFFFFu);
      (void)user_copy(t->cr3, buf, w, 4u, 1);
      f->rax = 2u;
    } else {
      (void)user_copy(t->cr3, buf, &v, 4u, 1);
      f->rax = 4u;
    }
    return;
  }
  if (wide) {
    n = win32_copy_out_w(t, 0u, 0u, val) + 1u;
  } else {
    n = (UINT32)win32_str_len(val) + 1u;
  }
  if (buf == 0u || cap == 0u) {
    f->rax = n;
    return;
  }
  if (cap < n) {
    t->win32_last_error = 122u;
    f->rax = 0u;
    return;
  }
  if (wide) {
    (void)win32_copy_out_w(t, buf, cap, val);
  } else {
    (void)win32_copy_out_a(t, buf, cap, val);
  }
  f->rax = n;
}

static UINT16 win32_string_type_one(UINT32 info, UINT16 ch) {
  UINT16 out = 0u;

  if (info == 0x0001u) {
    if (ch < 0x80u) {
      UINT8 c = (UINT8)ch;

      if (c >= 'A' && c <= 'Z') out = 0x0001u | 0x0080u | 0x0100u;
      else if (c >= 'a' && c <= 'z') out = 0x0002u | 0x0080u | 0x0100u;
      else if (c >= '0' && c <= '9') out = 0x0004u | 0x0080u;
      else if (c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
               c == '\v' || c == '\f') out = 0x0008u;
      else if (c < 0x20u || c == 0x7Fu) out = 0x0020u;
      else out = 0x0010u;
      if (c == ' ' || c == '\t') out |= 0x0040u;
    } else {
      out = 0x0100u;
    }
  } else if (info == 0x0002u) {
    out = 0x0001u; /* C2_LEFTTORIGHT */
  } else if (info == 0x0004u) {
    out = (ch < 0x80u) ? 0u : 0x8100u; /* C3_IDEOGRAPH | C3_ALPHA */
  }
  return out;
}

static void api_get_string_type_w(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT16 w[520];
  UINT32 info = (UINT32)f->rdi;
  UINT32 i;
  UINT32 count;
  UINT32 rn;

  if (t == NULL || f->r9 == 0u) {
    f->rax = 0u;
    return;
  }
  if ((INT32)f->r8 < 0) {
    rn = wide_read_user(t, f->rdx, w, 512u);
    count = rn;
  } else {
    count = (UINT32)f->r8;
    if (count > 512u) count = 512u;
    rn = wide_read_user(t, f->rdx, w, count + 1u);
    if (rn > count) rn = count;
  }
  for (i = 0u; i < count; i++) {
    UINT16 ch = (i < rn) ? w[i] : 0u;
    UINT16 out = win32_string_type_one(info, ch);

    (void)user_copy(t->cr3, f->r9 + (UINT64)i * 2u, &out, 2u, 1);
  }
  f->rax = 1u;
}

static const char *win32_child_class_name(UINT8 kind) {
  if (kind == 1u) return "Static";
  if (kind == 2u) return "Button";
  if (kind == 3u) return "Edit";
  return "Control";
}

static const char *win32_window_class_src(win32_gui_t *gu, UINT32 hwnd,
                                          win32_wnd_t **out_w,
                                          win32_child_t **out_k) {
  win32_wnd_t *w = gui_window(gu, hwnd);
  win32_child_t *k = (w == NULL) ? gui_child(gu, hwnd) : NULL;

  if (out_w != NULL) *out_w = w;
  if (out_k != NULL) *out_k = k;
  if (w != NULL) return (w->cls[0] != '\0') ? w->cls : "NovusWindow";
  if (k != NULL) return win32_child_class_name(k->kind);
  return NULL;
}

static void api_get_class_name(trap_frame_t *f, int wide) {
  task_t *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  const char *src;
  UINT32 cap = (UINT32)f->r8;
  UINT32 len;

  if (gu == NULL || f->rdx == 0u || cap == 0u ||
      (src = win32_window_class_src(gu, (UINT32)f->rdi, NULL, NULL)) == NULL) {
    f->rax = 0u;
    return;
  }
  len = (UINT32)win32_str_len(src);
  if (wide) {
    f->rax = (UINT64)win32_copy_out_w(t, f->rdx, cap, src);
  } else {
    (void)win32_copy_out_a(t, f->rdx, cap, src);
    f->rax = (len < cap - 1u) ? len : (cap - 1u);
  }
}

static void api_find_window(trap_frame_t *f, int wide) {
  task_t *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  char cls[64];
  char title[NWM_TITLE_MAX];
  UINT32 i;

  cls[0] = '\0';
  title[0] = '\0';
  if (t == NULL || gu == NULL) {
    f->rax = 0u;
    return;
  }
  if (f->rdi != 0u) {
    if (wide) (void)win32_read_wide_utf8(t, f->rdi, cls, sizeof(cls));
    else (void)read_user_str(t->cr3, f->rdi, cls, sizeof(cls));
  }
  if (f->rdx != 0u) {
    if (wide) (void)win32_read_wide_utf8(t, f->rdx, title, sizeof(title));
    else (void)read_user_str(t->cr3, f->rdx, title, sizeof(title));
  }
  for (i = 0u; i < WIN32_GUI_MAX_WINDOWS; i++) {
    win32_wnd_t *w = &gu->wnd[i];

    if (!w->used) continue;
    if (cls[0] != '\0' && !win32_ci_eq(w->cls, cls)) continue;
    if (title[0] != '\0' && !win32_ci_eq(w->title, title)) continue;
    f->rax = w->hwnd;
    return;
  }
  f->rax = 0u;
}

static void api_register_window_message_w(trap_frame_t *f) {
  task_t *t = sched_current();
  char s[128];
  UINT32 h = 0x811C9DC5u;
  UINT32 i = 0;

  if (t == NULL || f->rdi == 0u ||
      win32_read_wide_utf8(t, f->rdi, s, sizeof(s)) != 0) {
    f->rax = 0u;
    return;
  }
  while (s[i] != '\0') {
    h = (h ^ (UINT8)s[i]) * 16777619u;
    i++;
  }
  f->rax = 0xC000u | (h & 0x3FFFu);
}

static void api_register_class_ex_w(trap_frame_t *f) {
  task_t *t = sched_current();
  trap_frame_t g;
  UINT8 wc[80];
  char name[64];
  UINT64 name_va = 0;
  UINT64 scratch;
  UINT64 dst = WIN32_ARGV_VA + 0x900ULL;

  if (t == NULL || f->rdi == 0u ||
      user_copy(t->cr3, f->rdi, wc, sizeof(wc), 0) != 0) {
    f->rax = 0u;
    return;
  }
  memcpy(&name_va, wc + 0x40, 8);
  if (name_va == 0u ||
      win32_read_wide_utf8(t, name_va, name, sizeof(name)) != 0 ||
      name[0] == '\0') {
    t->win32_last_error = WIN32_ERROR_INVALID_PARAM;
    f->rax = 0u;
    return;
  }
  scratch = win32_put_scratch(t, name);
  if (scratch == 0u) {
    f->rax = 0u;
    return;
  }
  memcpy(wc + 0x40, &scratch, 8);
  if (user_copy(t->cr3, dst, wc, sizeof(wc), 1) != 0) {
    f->rax = 0u;
    return;
  }
  g = *f;
  g.rdi = dst;
  api_register_class(&g);
  *f = g;
}

static void api_create_window_ex_w(trap_frame_t *f) {
  task_t *t = sched_current();
  trap_frame_t g;
  UINT64 s1, s2;

  if (t == NULL || (s1 = wide_arg_scratch(t, f->rdx, 1)) == 0u ||
      (s2 = wide_arg_scratch(t, f->r8, 0)) == 0u) {
    f->rax = 0u;
    return;
  }
  g = *f;
  g.rdx = s1;
  g.r8 = s2;
  api_create_window(&g);
  *f = g;
}

static void api_message_box_w(trap_frame_t *f) {
  task_t *t = sched_current();
  trap_frame_t g;
  UINT64 s1, s2;

  if (t == NULL || (s1 = wide_arg_scratch(t, f->rdx, 0)) == 0u ||
      (s2 = wide_arg_scratch(t, f->r8, 1)) == 0u) {
    f->rax = 0u;
    return;
  }
  g = *f;
  g.rdx = s1;
  g.r8 = s2;
  api_message_box(&g);
  *f = g;
}

static void api_get_window_thread_process_id(trap_frame_t *f) {
  task_t *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = NULL;
  win32_child_t *k = NULL;

  if (t == NULL || gu == NULL ||
      win32_window_class_src(gu, (UINT32)f->rdi, &w, &k) == NULL) {
    f->rax = 0u;
    return;
  }
  if (f->rdx != 0u && (w != NULL || k != NULL)) {
    UINT32 pid = (UINT32)t->pid;
    (void)user_copy(t->cr3, f->rdx, &pid, 4u, 1);
  }
  f->rax = (t->tid != 0u) ? t->tid : 1u;
}

static void api_get_window_text_w(trap_frame_t *f) {
  task_t *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = NULL;
  win32_child_t *k = NULL;
  const char *src;
  UINT32 cap = (UINT32)f->r8;

  if (t == NULL || gu == NULL || f->rdx == 0u || cap == 0u ||
      (src = win32_window_class_src(gu, (UINT32)f->rdi, &w, &k)) == NULL ||
      (w == NULL && k == NULL)) {
    f->rax = 0u;
    return;
  }
  src = (k != NULL) ? k->text : w->title;
  f->rax = (UINT64)win32_copy_out_w(t, f->rdx, cap, src);
}

static void api_get_window_text_length_w(trap_frame_t *f) {
  task_t *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
  win32_wnd_t *w = NULL;
  win32_child_t *k = NULL;
  const char *src;

  if (t == NULL || gu == NULL ||
      (src = win32_window_class_src(gu, (UINT32)f->rdi, &w, &k)) == NULL ||
      (w == NULL && k == NULL)) {
    f->rax = 0u;
    return;
  }
  src = (k != NULL) ? k->text : w->title;
  f->rax = (UINT64)win32_copy_out_w(t, 0u, 0u, src);
}

static void api_set_window_text_w(trap_frame_t *f) {
  task_t *t = sched_current();
  trap_frame_t g;
  UINT64 s;

  if (t == NULL || (s = wide_arg_scratch(t, f->rdx, 0)) == 0u) {
    f->rax = 0u;
    return;
  }
  g = *f;
  g.rdx = s;
  api_set_window_text(&g);
  *f = g;
}

static void api_get_sys_color(trap_frame_t *f) {
  switch ((UINT32)f->rdi) {
  case 0u:  f->rax = 0x00F0F0F0u; return; /* SCROLLBAR */
  case 1u:  f->rax = 0x00D77800u; return; /* BACKGROUND (desktop blue) */
  case 2u:  f->rax = 0x00FFFFFFu; return; /* ACTIVECAPTION */
  case 4u:  f->rax = 0x00F0F0F0u; return; /* MENU */
  case 5u:  f->rax = 0x00FFFFFFu; return; /* WINDOW */
  case 7u:  f->rax = 0x00000000u; return; /* MENUTEXT */
  case 8u:  f->rax = 0x00000000u; return; /* WINDOWTEXT */
  case 12u: f->rax = 0x00E6E6E6u; return; /* CAPTION */
  case 13u: f->rax = 0x00D77800u; return; /* HIGHLIGHT */
  case 14u: f->rax = 0x00FFFFFFu; return; /* HIGHLIGHTTEXT */
  case 15u: f->rax = 0x00F0F0F0u; return; /* BTNFACE */
  case 16u: f->rax = 0x00A0A0A0u; return; /* 3DSHADOW */
  case 17u: f->rax = 0x00808080u; return; /* GRAYTEXT */
  case 18u: f->rax = 0x00000000u; return; /* BTNTEXT */
  case 20u: f->rax = 0x00FFFFFFu; return; /* 3DHILIGHT */
  case 23u: f->rax = 0x00000000u; return; /* INFOTEXT */
  case 24u: f->rax = 0x00E1FFFFu; return; /* INFOBK */
  default:  f->rax = 0x00F0F0F0u; return;
  }
}

static void api_load_cursor_icon_w(trap_frame_t *f, int icon) {
  task_t *t = sched_current();
  UINT32 id = (UINT32)f->rdx;
  UINT64 base = icon ? 0x7E000000ULL : 0x7F000000ULL;

  if (t == NULL || f->rdx == 0u) {
    f->rax = 0u;
    return;
  }
  if (id > 0xFFFFu) {
    char s[80];
    UINT32 h = 0x811C9DC5u;
    UINT32 i = 0;

    if (win32_read_wide_utf8(t, f->rdx, s, sizeof(s)) != 0) {
      f->rax = 0u;
      return;
    }
    while (s[i] != '\0') {
      h = (h ^ (UINT8)s[i]) * 16777619u;
      i++;
    }
    id = 0x10000u + (h & 0xFFFFu);
  }
  f->rax = base | (UINT64)(id & 0xFFFFu) | ((id & 0xFFFF0000u) ? 0x100000ULL : 0ULL);
}

static void api_text_out_w(trap_frame_t *f) {
  task_t *t = sched_current();
  trap_frame_t g;
  char text[NWM_TEXT_MAX];
  UINT64 scratch;
  UINT64 len;

  if (t == NULL || f->r9 == 0u ||
      win32_read_wide_utf8(t, f->r9, text, sizeof(text)) != 0) {
    f->rax = 0u;
    return;
  }
  len = (UINT64)win32_str_len(text);
  scratch = win32_put_scratch(t, text);
  if (scratch == 0u) {
    f->rax = 0u;
    return;
  }
  g = *f;
  g.r9 = scratch;
  if (user_copy(t->cr3, f->rsp + 0x28ULL, &len, 8u, 1) != 0) {
    f->rax = 0u;
    return;
  }
  api_text_out(&g);
  *f = g;
}

static void api_get_text_extent_point32_w(trap_frame_t *f) {
  task_t *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 1) : NULL;
  UINT16 w[129];
  char utf8[512];
  UINT32 cap;
  UINT32 wn;
  UINT32 un;
  INT32 size[2];

  if (gu == NULL || f->rdx == 0u || f->r9 == 0u) {
    f->rax = 0u;
    return;
  }
  if ((INT32)f->r8 < 0) {
    cap = 128u;
  } else {
    cap = (UINT32)f->r8;
    if (cap > 128u) cap = 128u;
  }
  wn = wide_read_user(t, f->rdx, w, cap + 1u);
  if (wn > cap) wn = cap;
  un = win32_wide_to_utf8(w, wn, utf8, sizeof(utf8));
  size[0] = measure_text(utf8, un, gu->char_extra);
  size[1] = 16;
  (void)user_copy(t->cr3, f->r9, size, sizeof(size), 1);
  f->rax = 1u;
}

static void api_draw_text_w(trap_frame_t *f) {
  task_t *t = sched_current();
  trap_frame_t g;
  char text[NWM_TEXT_MAX];
  UINT64 scratch;
  UINT64 len;

  if (t == NULL || f->rdx == 0u || f->r9 == 0u ||
      win32_read_wide_utf8(t, f->rdx, text, sizeof(text)) != 0) {
    f->rax = 0u;
    return;
  }
  len = (UINT64)win32_str_len(text);
  scratch = win32_put_scratch(t, text);
  if (scratch == 0u) {
    f->rax = 0u;
    return;
  }
  g = *f;
  g.rdx = scratch;
  g.r8 = len;
  api_draw_text(&g);
  *f = g;
}

static void api_get_text_face_w(trap_frame_t *f) {
  task_t *t = sched_current();
  char face[64] = "Microsoft YaHei";

  if (t == NULL || f->r8 == 0u || f->rdx == 0u) {
    f->rax = 0u;
    return;
  }
  f->rax = (UINT64)win32_copy_out_w(t, f->r8, (UINT32)f->rdx, face);
}

static void api_get_object_w(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT8 lf[92];
  UINT16 face[32];
  INT32 h = -16;
  UINT32 weight = 400u;
  UINT32 sn = 0u;
  UINT32 wn;

  if (t == NULL || f->rdi == 0u || f->r8 == 0u || f->rdx < 92u) {
    f->rax = 0u;
    return;
  }
  memset(lf, 0, sizeof(lf));
  memcpy(lf + 0, &h, 4);
  memcpy(lf + 16, &weight, 4);
  lf[23] = 1u; /* DEFAULT_CHARSET */
  sn = 0u;
  {
    const char *s = "Microsoft YaHei";
    while (s[sn] != '\0' && sn + 1u < 32u) sn++;
  }
  wn = win32_utf8_to_wide("Microsoft YaHei", sn, face, 31u);
  face[wn] = 0u;
  if (user_copy(t->cr3, f->r8, lf, sizeof(lf), 1) != 0) {
    f->rax = 0u;
    return;
  }
  /* put the face name after the 28-byte LOGFONTW header */
  {
    UINT32 i;
    for (i = 0u; i <= wn && i < 32u; i++) {
      (void)user_copy(t->cr3, f->r8 + 28u + (UINT64)i * 2u, &face[i], 2u, 1);
    }
  }
  f->rax = 92u;
}

static void api_get_device_caps(trap_frame_t *f) {
  switch ((UINT32)f->rdx) {
  case 8u:   f->rax = 1024u; return; /* HORZRES */
  case 10u:  f->rax = 768u;  return; /* VERTRES */
  case 12u:  f->rax = 32u;   return; /* BITSPIXEL */
  case 14u:  f->rax = 1u;    return; /* PLANES */
  case 88u:  f->rax = 96u;   return; /* LOGPIXELSX */
  case 90u:  f->rax = 96u;   return; /* LOGPIXELSY */
  case 108u: f->rax = 24u;   return; /* COLORRES */
  default:   f->rax = 0u;    return;
  }
}

static void api_char_case_w(trap_frame_t *f, int upper, int buff) {
  task_t *t = sched_current();
  UINT16 w[520];
  UINT32 cap;
  UINT32 n;
  UINT32 i;

  if (t == NULL || f->rdi == 0u) {
    f->rax = 0u;
    return;
  }
  if (!buff && f->rdi <= 0xFFFFu) {
    f->rax = f->rdi; /* atom: MAKEINTRESOURCE, returned unchanged */
    return;
  }
  if (buff) {
    cap = (UINT32)f->rdx;
    if (cap > 511u) cap = 511u;
    if (cap == 0u) {
      f->rax = 0u;
      return;
    }
    n = 0u;
    for (i = 0u; i < cap; i++) {
      UINT16 c = 0u;

      if (user_copy(t->cr3, f->rdi + (UINT64)i * 2u, &c, 2u, 0) != 0) {
        break;
      }
      w[i] = c;
      n++;
    }
    for (i = 0u; i < n; i++) {
      if (upper && w[i] >= 'a' && w[i] <= 'z') w[i] = (UINT16)(w[i] - 32u);
      if (!upper && w[i] >= 'A' && w[i] <= 'Z') w[i] = (UINT16)(w[i] + 32u);
      (void)user_copy(t->cr3, f->rdi + (UINT64)i * 2u, &w[i], 2u, 1);
    }
    f->rax = (UINT64)n;
    return;
  }
  n = wide_read_user(t, f->rdi, w, 512u);
  for (i = 0u; i < n; i++) {
    if (upper && w[i] >= 'a' && w[i] <= 'z') w[i] = (UINT16)(w[i] - 32u);
    if (!upper && w[i] >= 'A' && w[i] <= 'Z') w[i] = (UINT16)(w[i] + 32u);
  }
  w[n] = 0u;
  wide_write_user(t, f->rdi, w);
  f->rax = f->rdi;
}

static const UINT8 g_known_folder_local[16] = {
  0x85, 0x27, 0xB3, 0xF1, 0xBA, 0x6F, 0xCF, 0x4F,
  0x9D, 0x55, 0x7B, 0x8E, 0x7F, 0x15, 0x70, 0x91
};
static const UINT8 g_known_folder_roaming[16] = {
  0xDB, 0x85, 0xB6, 0x3E, 0xF9, 0x65, 0xF6, 0x4C,
  0xA0, 0x3A, 0xE3, 0xEF, 0x65, 0x72, 0x9F, 0x3D
};
static const UINT8 g_known_folder_docs[16] = {
  0xD0, 0x9A, 0xD3, 0xFD, 0x8F, 0x23, 0xAF, 0x46,
  0xAD, 0xB4, 0x6C, 0x85, 0x48, 0x03, 0x69, 0xC7
};
static const UINT8 g_known_folder_desktop[16] = {
  0x3A, 0xCC, 0xBF, 0xB4, 0x2C, 0xDB, 0x4C, 0x42,
  0xB0, 0x29, 0x7F, 0xE9, 0x9A, 0x87, 0xC6, 0x41
};
static const UINT8 g_known_folder_profile[16] = {
  0x8F, 0x85, 0x6C, 0x5E, 0x22, 0x0E, 0x60, 0x47,
  0x9A, 0xFE, 0xEA, 0x33, 0x17, 0xB6, 0x71, 0x73
};
static const UINT8 g_known_folder_pfiles[16] = {
  0xB6, 0x63, 0x5E, 0x90, 0xBF, 0xC1, 0x4E, 0x49,
  0xB2, 0x9C, 0x65, 0xB7, 0x32, 0xD3, 0xD2, 0x1A
};
static const UINT8 g_known_folder_pfiles86[16] = {
  0xEF, 0x40, 0x5A, 0x7C, 0xFB, 0xA0, 0xFC, 0x4B,
  0x87, 0x4A, 0xC0, 0xF2, 0xE0, 0xB9, 0xFA, 0x8E
};
static const UINT8 g_known_folder_windows[16] = {
  0x04, 0xF4, 0x8B, 0xF3, 0x43, 0x1D, 0xF2, 0x42,
  0x93, 0x05, 0x67, 0xDE, 0x0B, 0x28, 0xFC, 0x23
};
static const UINT8 g_known_folder_fonts[16] = {
  0xB7, 0x8C, 0x22, 0xFD, 0x11, 0xAE, 0xE3, 0x4A,
  0x86, 0x4C, 0x16, 0xF3, 0x91, 0x0A, 0xB8, 0xFE
};

static int win32_guid_eq(const UINT8 *a, const UINT8 *b) {
  UINT32 i;

  for (i = 0u; i < 16u; i++) {
    if (a[i] != b[i]) return 0;
  }
  return 1;
}

static const char *win32_known_folder_path(const UINT8 *guid) {
  if (win32_guid_eq(guid, g_known_folder_roaming)) return "C:\\Users\\alice\\AppData\\Roaming";
  if (win32_guid_eq(guid, g_known_folder_docs)) return "C:\\Users\\alice\\Documents";
  if (win32_guid_eq(guid, g_known_folder_desktop)) return "C:\\Users\\alice\\Desktop";
  if (win32_guid_eq(guid, g_known_folder_profile)) return "C:\\Users\\alice";
  if (win32_guid_eq(guid, g_known_folder_pfiles)) return "C:\\Program Files";
  if (win32_guid_eq(guid, g_known_folder_pfiles86)) return "C:\\Program Files (x86)";
  if (win32_guid_eq(guid, g_known_folder_windows)) return "C:\\Windows";
  if (win32_guid_eq(guid, g_known_folder_fonts)) return "C:\\Windows\\Fonts";
  (void)g_known_folder_local;
  return "C:\\Users\\alice\\AppData\\Local";
}

static void api_sh_get_known_folder_path(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT8 guid[16];
  const char *path;
  UINT16 w[260];
  UINT32 sn = 0u;
  UINT32 wn;
  win32_alloc_t *a;

  if (t == NULL || f->r9 == 0u || f->rdi == 0u ||
      user_copy(t->cr3, f->rdi, guid, sizeof(guid), 0) != 0) {
    f->rax = 0x80070057u; /* E_INVALIDARG */
    return;
  }
  path = win32_known_folder_path(guid);
  while (path[sn] != '\0') sn++;
  wn = win32_utf8_to_wide(path, sn, w, 259u);
  w[wn] = 0u;
  a = arena_carve(t, (wn + 1u) * 2u + 16u);
  if (a == NULL) {
    f->rax = 0x8007000Eu; /* E_OUTOFMEMORY */
    return;
  }
  (void)user_copy(t->cr3, a->va, w, (wn + 1u) * 2u, 1);
  {
    UINT64 out = a->va;
    (void)user_copy(t->cr3, f->r9, &out, 8u, 1);
  }
  f->rax = 0u; /* S_OK */
}

static void api_sh_get_special_folder_path_w(trap_frame_t *f) {
  task_t *t = sched_current();
  const char *path;

  if (t == NULL || f->rdx == 0u) {
    f->rax = 0u;
    return;
  }
  path = win32_shell_folder((UINT32)f->r8);
  (void)win32_copy_out_w(t, f->rdx, 260u, path);
  f->rax = 1u;
}

static void api_co_create_instance(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT64 ppv = 0u;
  UINT64 zero = 0u;

  if (t != NULL && stack_arg(f, t, 5u, &ppv) == 0 && ppv != 0u) {
    (void)user_copy(t->cr3, ppv, &zero, 8u, 1);
  }
  /* No COM class factory is registered yet: return the documented
   * REGDB_E_CLASSNOTREG so callers can fall back to their built-in path. */
  f->rax = 0x80040154u;
}

static void api_imm_simple(trap_frame_t *f, UINT32 which) {
  task_t *t = sched_current();
  win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 1) : NULL;

  if (which == 1u) { /* ImmGetContext */
    if (gu == NULL) {
      f->rax = 0u;
      return;
    }
    if (gu->imm_ctx == 0u) {
      gu->imm_ctx = 0x45000001u;
      gu->imm_open = 1u;
    }
    f->rax = gu->imm_ctx;
  } else if (which == 2u) { /* ImmGetOpenStatus */
    f->rax = (gu != NULL) ? gu->imm_open : 0u;
  } else if (which == 3u) { /* ImmSetOpenStatus */
    if (gu != NULL) gu->imm_open = (f->rdx != 0u) ? 1u : 0u;
    f->rax = 1u;
  } else if (which == 4u) { /* ImmGetDefaultIMEWnd */
    if (gu != NULL && gui_window(gu, (UINT32)f->rdi) != NULL) {
      f->rax = f->rdi;
    } else {
      f->rax = 0u;
    }
  } else if (which == 5u) { /* ImmAssociateContext */
    UINT64 old = (gu != NULL) ? gu->imm_ctx : 0u;
    if (gu != NULL && f->rdx != 0u) gu->imm_ctx = (UINT32)f->rdx;
    f->rax = old;
  } else if (which == 6u) { /* ImmGetConversionStatus */
    UINT32 conv = (gu != NULL) ? gu->imm_conv : 0u;
    UINT32 sentence = 0u;
    if (f->rdx != 0u) (void)user_copy(t->cr3, f->rdx, &conv, 4u, 1);
    if (f->r8 != 0u) (void)user_copy(t->cr3, f->r8, &sentence, 4u, 1);
    f->rax = 1u;
  } else if (which == 7u) { /* ImmSetConversionStatus */
    if (gu != NULL) gu->imm_conv = (UINT32)f->rdx;
    f->rax = 1u;
  } else {
    f->rax = 1u; /* ReleaseContext / NotifyIME */
  }
}

static void api_dwm_is_composition_enabled(trap_frame_t *f) {
  task_t *t = sched_current();
  UINT32 on = 1u;

  if (t == NULL || f->rdi == 0u) {
    f->rax = 0x80070057u;
    return;
  }
  (void)user_copy(t->cr3, f->rdi, &on, 4u, 1);
  f->rax = 0u;
}

static int win32_api_wps(trap_frame_t *f, UINT32 api) {
  task_t *t = sched_current();

  switch (api) {
  case WIN32_API_GET_USER_DEFAULT_UILANGUAGE:
  case WIN32_API_GET_SYSTEM_DEFAULT_UILANGUAGE:
  case WIN32_API_GET_SYSTEM_DEFAULT_LANG_ID:
    f->rax = 0x0409u; /* en-US, consistent with the existing LCID calls */
    return 1;
  case WIN32_API_GET_LOCALE_INFO_W:
    api_get_locale_info(f, 1);
    return 1;
  case WIN32_API_GET_LOCALE_INFO_A:
    api_get_locale_info(f, 0);
    return 1;
  case WIN32_API_GET_STRING_TYPE_W:
    api_get_string_type_w(f);
    return 1;
  case WIN32_API_IS_VALID_LOCALE: {
    UINT32 lcid = (UINT32)f->rdi;
    f->rax = (lcid == 0x0409u || lcid == 0x0804u || lcid == 0x0404u ||
             lcid == 0x0C04u || lcid == 0x1004u) ? 1u : 0u;
    return 1;
  }
  case WIN32_API_REGISTER_WINDOW_MESSAGE_W:
    api_register_window_message_w(f);
    return 1;
  case WIN32_API_REGISTER_CLASS_EX_W:
    api_register_class_ex_w(f);
    return 1;
  case WIN32_API_CREATE_WINDOW_EX_W:
    api_create_window_ex_w(f);
    return 1;
  case WIN32_API_MESSAGE_BOX_W:
    api_message_box_w(f);
    return 1;
  case WIN32_API_FIND_WINDOW_A:
    api_find_window(f, 0);
    return 1;
  case WIN32_API_FIND_WINDOW_W:
    api_find_window(f, 1);
    return 1;
  case WIN32_API_GET_CLASS_NAME_A:
    api_get_class_name(f, 0);
    return 1;
  case WIN32_API_GET_CLASS_NAME_W:
    api_get_class_name(f, 1);
    return 1;
  case WIN32_API_GET_WINDOW_THREAD_PROCESS_ID:
    api_get_window_thread_process_id(f);
    return 1;
  case WIN32_API_IS_WINDOW: {
    win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
    f->rax = (gu != NULL &&
              (gui_window(gu, (UINT32)f->rdi) != NULL ||
               gui_child(gu, (UINT32)f->rdi) != NULL)) ? 1u : 0u;
    return 1;
  }
  case WIN32_API_GET_ACTIVE_WINDOW:
  case WIN32_API_GET_FOREGROUND_WINDOW: {
    win32_gui_t *gu = (t != NULL) ? gui_state(t->pid, 0) : NULL;
    f->rax = (gu != NULL && gui_window(gu, gu->focus_hwnd) != NULL)
              ? gu->focus_hwnd : 0u;
    return 1;
  }
  case WIN32_API_GET_SYS_COLOR:
    api_get_sys_color(f);
    return 1;
  case WIN32_API_LOAD_CURSOR_W:
    api_load_cursor_icon_w(f, 0);
    return 1;
  case WIN32_API_LOAD_ICON_W:
    api_load_cursor_icon_w(f, 1);
    return 1;
  case WIN32_API_SET_WINDOW_TEXT_W:
    api_set_window_text_w(f);
    return 1;
  case WIN32_API_GET_WINDOW_TEXT_W:
    api_get_window_text_w(f);
    return 1;
  case WIN32_API_GET_WINDOW_TEXT_LENGTH_W:
    api_get_window_text_length_w(f);
    return 1;
  case WIN32_API_DRAW_TEXT_W:
    api_draw_text_w(f);
    return 1;
  case WIN32_API_GET_MESSAGE_W:
    api_get_message(f);
    return 1;
  case WIN32_API_PEEK_MESSAGE_W: {
    /* PeekMessageW(LPMSG, HWND, min, max, remove) puts the MSG pointer in
     * RCX, unlike the layer's historic PeekMessageA import order (HWND in
     * RCX). Swap them into gui_pull's GetMessage-shaped frame. */
    trap_frame_t g = *f;

    g.rdi = f->rdx;
    g.rdx = f->rdi;
    api_peek_message(&g);
    *f = g;
    return 1;
  }
  case WIN32_API_DISPATCH_MESSAGE_W:
  case WIN32_API_DEF_WINDOW_PROC_W:
    api_def_window_proc(f);
    return 1;
  case WIN32_API_POST_MESSAGE_W:
    api_post_message(f);
    return 1;
  case WIN32_API_SEND_MESSAGE_W:
    api_send_message(f);
    return 1;
  case WIN32_API_CHAR_UPPER_W:
    api_char_case_w(f, 1, 0);
    return 1;
  case WIN32_API_CHAR_LOWER_W:
    api_char_case_w(f, 0, 0);
    return 1;
  case WIN32_API_CHAR_UPPER_BUFF_W:
    api_char_case_w(f, 1, 1);
    return 1;
  case WIN32_API_CHAR_LOWER_BUFF_W:
    api_char_case_w(f, 0, 1);
    return 1;
  case WIN32_API_CREATE_FONT_W:
  case WIN32_API_CREATE_FONT_INDIRECT_W:
    f->rax = (f->rdi != 0u) ? 0x43000001u : 0u;
    return 1;
  case WIN32_API_GET_OBJECT_W:
    api_get_object_w(f);
    return 1;
  case WIN32_API_GET_DEVICE_CAPS:
    api_get_device_caps(f);
    return 1;
  case WIN32_API_CREATE_COMPATIBLE_DC:
    f->rax = 0x50000001u;
    return 1;
  case WIN32_API_CREATE_COMPATIBLE_BITMAP:
    f->rax = 0x43000002u;
    return 1;
  case WIN32_API_DELETE_DC:
    f->rax = 1u;
    return 1;
  case WIN32_API_BIT_BLT:
    f->rax = 1u;
    return 1;
  case WIN32_API_GET_TEXT_FACE_W:
    api_get_text_face_w(f);
    return 1;
  case WIN32_API_TEXT_OUT_W:
    api_text_out_w(f);
    return 1;
  case WIN32_API_GET_TEXT_EXTENT_POINT32_W:
    api_get_text_extent_point32_w(f);
    return 1;
  case WIN32_API_SH_GET_KNOWN_FOLDER_PATH:
    api_sh_get_known_folder_path(f);
    return 1;
  case WIN32_API_SH_GET_SPECIAL_FOLDER_PATH_W:
    api_sh_get_special_folder_path_w(f);
    return 1;
  case WIN32_API_IS_USER_AN_ADMIN:
    f->rax = 1u;
    return 1;
  case WIN32_API_OLE_INITIALIZE:
  case WIN32_API_OLE_UNINITIALIZE:
    f->rax = 0u;
    return 1;
  case WIN32_API_CO_CREATE_INSTANCE:
    api_co_create_instance(f);
    return 1;
  case WIN32_API_IMM_GET_CONTEXT:
    api_imm_simple(f, 1);
    return 1;
  case WIN32_API_IMM_RELEASE_CONTEXT:
    api_imm_simple(f, 0);
    return 1;
  case WIN32_API_IMM_GET_OPEN_STATUS:
    api_imm_simple(f, 2);
    return 1;
  case WIN32_API_IMM_SET_OPEN_STATUS:
    api_imm_simple(f, 3);
    return 1;
  case WIN32_API_IMM_GET_DEFAULT_IME_WND:
    api_imm_simple(f, 4);
    return 1;
  case WIN32_API_IMM_NOTIFY_IME:
    api_imm_simple(f, 0);
    return 1;
  case WIN32_API_IMM_ASSOCIATE_CONTEXT:
    api_imm_simple(f, 5);
    return 1;
  case WIN32_API_IMM_GET_CONVERSION_STATUS:
    api_imm_simple(f, 6);
    return 1;
  case WIN32_API_IMM_SET_CONVERSION_STATUS:
    api_imm_simple(f, 7);
    return 1;
  case WIN32_API_IS_APP_THEMED:
  case WIN32_API_IS_THEME_ACTIVE:
    f->rax = 1u;
    return 1;
  case WIN32_API_OPEN_THEME_DATA:
    f->rax = 0x46000001u;
    return 1;
  case WIN32_API_CLOSE_THEME_DATA:
    f->rax = 0u;
    return 1;
  case WIN32_API_DWM_IS_COMPOSITION_ENABLED:
    api_dwm_is_composition_enabled(f);
    return 1;
  case WIN32_API_DWM_EXTEND_FRAME_INTO_CLIENT_AREA:
    f->rax = 0u; /* S_OK */
    return 1;
  case WIN32_API_DWM_SET_WINDOW_ATTRIBUTE:
    f->rax = 0u; /* S_OK */
    return 1;
  case WIN32_API_TIME_GET_TIME:
    f->rax = (UINT64)(UINT32)(sched_ticks() * 10u);
    return 1;
  case WIN32_API_PLAY_SOUND_W:
    f->rax = 1u;
    return 1;
  default:
    return 0;
  }
}

static void win32_api_ext(task_t *t, trap_frame_t *f, UINT32 api) {
  if (win32_api_wps(f, api)) {
    return;
  }
  switch (api) {
  case WIN32_API_GET_MODULE_HANDLE_W:
    api_get_module_handle_w(f);
    return;
  case WIN32_API_GET_MODULE_HANDLE_EX_A:
    api_get_module_handle_ex(f, 0);
    return;
  case WIN32_API_GET_MODULE_HANDLE_EX_W:
    api_get_module_handle_ex(f, 1);
    return;
  case WIN32_API_LOAD_LIBRARY_W:
    api_load_library_w(f);
    return;
  case WIN32_API_LOAD_LIBRARY_EX_A:
    api_load_library_ex(f, 0);
    return;
  case WIN32_API_LOAD_LIBRARY_EX_W:
    api_load_library_ex(f, 1);
    return;
  case WIN32_API_GET_MODULE_FILE_NAME_W:
    api_get_module_file_name_w(f);
    return;
  case WIN32_API_GET_COMMAND_LINE_W:
    api_get_command_line_w(f);
    return;
  case WIN32_API_VIRTUAL_PROTECT:
    api_virtual_protect(f);
    return;
  case WIN32_API_VIRTUAL_QUERY:
    api_virtual_query(f);
    return;
  case WIN32_API_HEAP_REALLOC:
    api_heap_realloc_crt(f);
    return;
  case WIN32_API_HEAP_SIZE:
    api_heap_size(f);
    return;
  case WIN32_API_LOCAL_ALLOC:
    api_local_alloc(f);
    return;
  case WIN32_API_LOCAL_FREE:
    api_local_free(f);
    return;
  case WIN32_API_GLOBAL_ALLOC:
    api_global_alloc(f);
    return;
  case WIN32_API_GLOBAL_FREE:
    api_global_free(f);
    return;
  case WIN32_API_HEAP_CREATE:
    f->rax = WIN32_HEAP_HANDLE;
    return;
  case WIN32_API_HEAP_DESTROY:
    f->rax = 1u;
    return;
  case WIN32_API_INITIALIZE_CRITICAL_SECTION:
  case WIN32_API_ENTER_CRITICAL_SECTION:
  case WIN32_API_LEAVE_CRITICAL_SECTION:
  case WIN32_API_DELETE_CRITICAL_SECTION:
    api_cs_noop(f);
    return;
  case WIN32_API_INITIALIZE_CRITICAL_SECTION_AND_SPIN_COUNT:
  case WIN32_API_INITIALIZE_CRITICAL_SECTION_EX:
  case WIN32_API_TRY_ENTER_CRITICAL_SECTION:
    api_cs_ok(f);
    return;
  case WIN32_API_INITIALIZE_SLIST_HEAD:
    api_initialize_slist_head(f);
    return;
  case WIN32_API_INTERLOCKED_INCREMENT:
    api_interlocked_incdec(f, 0, 1);
    return;
  case WIN32_API_INTERLOCKED_DECREMENT:
    api_interlocked_incdec(f, 0, -1);
    return;
  case WIN32_API_INTERLOCKED_EXCHANGE:
    api_interlocked_exchange(f, 0);
    return;
  case WIN32_API_INTERLOCKED_COMPARE_EXCHANGE:
    api_interlocked_cmpxchg(f, 0);
    return;
  case WIN32_API_INTERLOCKED_EXCHANGE_ADD:
    api_interlocked_exchange_add(f);
    return;
  case WIN32_API_INTERLOCKED_INCREMENT64:
    api_interlocked_incdec(f, 1, 1);
    return;
  case WIN32_API_INTERLOCKED_DECREMENT64:
    api_interlocked_incdec(f, 1, -1);
    return;
  case WIN32_API_INTERLOCKED_EXCHANGE64:
    api_interlocked_exchange(f, 1);
    return;
  case WIN32_API_INTERLOCKED_COMPARE_EXCHANGE64:
    api_interlocked_cmpxchg(f, 1);
    return;
  case WIN32_API_MULTI_BYTE_TO_WIDE_CHAR:
    api_multibyte_to_wide(f);
    return;
  case WIN32_API_WIDE_CHAR_TO_MULTI_BYTE:
    api_widechar_to_multibyte(f);
    return;
  case WIN32_API_GET_ACP:
    f->rax = 1252u;
    return;
  case WIN32_API_GET_OEMCP:
    f->rax = 437u;
    return;
  case WIN32_API_IS_DBCS_LEAD_BYTE_EX:
    f->rax = 0u;
    return;
  case WIN32_API_GET_ENVIRONMENT_VARIABLE_A:
    api_get_env_var(f, 0);
    return;
  case WIN32_API_GET_ENVIRONMENT_VARIABLE_W:
    api_get_env_var(f, 1);
    return;
  case WIN32_API_GET_TEMP_PATH_A:
    api_get_special_dir(f, "C:\\Users\\alice\\AppData\\Local\\Temp", 0, 1);
    return;
  case WIN32_API_GET_TEMP_PATH_W:
    api_get_special_dir(f, "C:\\Users\\alice\\AppData\\Local\\Temp", 1, 1);
    return;
  case WIN32_API_GET_WINDOWS_DIRECTORY_A:
    api_get_special_dir(f, "C:\\Windows", 0, 0);
    return;
  case WIN32_API_GET_WINDOWS_DIRECTORY_W:
    api_get_special_dir(f, "C:\\Windows", 1, 0);
    return;
  case WIN32_API_GET_SYSTEM_DIRECTORY_A:
    api_get_special_dir(f, "C:\\Windows\\System32", 0, 0);
    return;
  case WIN32_API_GET_SYSTEM_DIRECTORY_W:
    api_get_special_dir(f, "C:\\Windows\\System32", 1, 0);
    return;
  case WIN32_API_GET_CURRENT_DIRECTORY_A:
    api_get_current_directory_a(f);
    return;
  case WIN32_API_SET_CURRENT_DIRECTORY_A:
    api_set_current_directory_a(f);
    return;
  case WIN32_API_GET_FULL_PATH_NAME_A:
    api_get_full_path_name_a(f);
    return;
  case WIN32_API_LSTR_LEN_A:
    api_lstr_len(f, 0);
    return;
  case WIN32_API_LSTR_LEN_W:
    api_lstr_len(f, 1);
    return;
  case WIN32_API_LSTR_CPY_A:
    api_lstr_cpy(f, 0);
    return;
  case WIN32_API_LSTR_CPY_W:
    api_lstr_cpy(f, 1);
    return;
  case WIN32_API_LSTR_CMP_A:
    api_lstr_cmp(f, 0);
    return;
  case WIN32_API_LSTR_CMPI_A:
    api_lstr_cmp(f, 1);
    return;
  case WIN32_API_LSTR_CAT_A:
    api_lstr_cat_a(f);
    return;
  case WIN32_API_WRITE_CONSOLE_W:
    api_write_console_w(f);
    return;
  case WIN32_API_GET_SYSTEM_TIME_AS_FILE_TIME:
    api_get_system_time_as_file_time(f);
    return;
  case WIN32_API_GET_PROCESS_TIMES:
    api_get_process_times(f);
    return;
  case WIN32_API_GET_USER_NAME_A:
    api_get_user_name_a(f);
    return;
  case WIN32_API_GET_COMPUTER_NAME_A:
    api_get_computer_name_a(f);
    return;
  case WIN32_API_GET_SYSTEM_DEFAULT_LCID:
  case WIN32_API_GET_USER_DEFAULT_LCID:
  case WIN32_API_GET_USER_DEFAULT_LANG_ID:
    f->rax = 0x409u;
    return;
  case WIN32_API_GET_LOGICAL_DRIVES:
    f->rax = 1u;
    return;
  case WIN32_API_GET_DRIVE_TYPE_A:
    f->rax = 3u; /* DRIVE_FIXED */
    return;
  case WIN32_API_CREATE_FILE_W:
    api_create_file_w(f);
    return;
  case WIN32_API_GET_FILE_ATTRIBUTES_W:
    api_get_file_attributes_w(f);
    return;
  case WIN32_API_GET_FILE_SIZE_EX:
    api_get_file_size_ex(f);
    return;
  case WIN32_API_SET_FILE_POINTER:
    api_set_file_pointer(f);
    return;
  case WIN32_API_SET_FILE_POINTER_EX:
    api_set_file_pointer_ex(f);
    return;
  case WIN32_API_SET_END_OF_FILE:
    api_set_end_of_file(f);
    return;
  case WIN32_API_FLUSH_FILE_BUFFERS:
    api_flush_file_buffers(f);
    return;
  case WIN32_API_GET_FILE_TYPE:
    api_get_file_type(f);
    return;
  case WIN32_API_MOVE_FILE_A:
    api_move_file_a(f);
    return;
  case WIN32_API_COPY_FILE_A:
    api_copy_file_a(f);
    return;
  case WIN32_API_REMOVE_DIRECTORY_A:
    api_remove_directory_a(f);
    return;
  case WIN32_API_FIND_FIRST_FILE_W:
    api_find_first_w(f);
    return;
  case WIN32_API_CO_INITIALIZE:
  case WIN32_API_CO_INITIALIZE_EX:
  case WIN32_API_CO_UNINITIALIZE:
    api_co_init(f);
    return;
  case WIN32_API_CO_TASK_MEM_ALLOC:
    api_co_task_alloc(f);
    return;
  case WIN32_API_CO_TASK_MEM_FREE:
    api_co_task_free(f);
    return;
  case WIN32_API_CO_TASK_MEM_REALLOC:
    api_co_task_realloc(f);
    return;
  case WIN32_API_SHELL_EXECUTE_A:
    api_shell_execute_a(f);
    return;
  case WIN32_API_SH_GET_FOLDER_PATH_A:
    api_sh_get_folder_path(f, 0);
    return;
  case WIN32_API_SH_GET_FOLDER_PATH_W:
    api_sh_get_folder_path(f, 1);
    return;
  /* CRT */
  case WIN32_API_CRT_MALLOC:
    api_crt_malloc(f);
    return;
  case WIN32_API_CRT_CALLOC:
    api_crt_calloc(f);
    return;
  case WIN32_API_CRT_REALLOC:
    api_crt_realloc(f);
    return;
  case WIN32_API_CRT_FREE:
    api_crt_free(f);
    return;
  case WIN32_API_CRT_MEMCPY:
    api_crt_memcpy_common(f, 0);
    return;
  case WIN32_API_CRT_MEMMOVE:
    api_crt_memcpy_common(f, 1);
    return;
  case WIN32_API_CRT_MEMSET:
    api_crt_memset(f);
    return;
  case WIN32_API_CRT_MEMCMP:
    api_crt_memcmp(f);
    return;
  case WIN32_API_CRT_MEMCHR:
    api_crt_memchr(f);
    return;
  case WIN32_API_CRT_STRLEN:
    api_crt_strlen(f);
    return;
  case WIN32_API_CRT_STRNLEN:
    api_crt_strnlen(f);
    return;
  case WIN32_API_CRT_STRCMP:
    api_crt_strcmp(f, 0);
    return;
  case WIN32_API_CRT_STRNCMP:
    api_crt_strncmp(f, 0, 0);
    return;
  case WIN32_API_CRT_STRICMP:
    api_crt_strcmp(f, 1);
    return;
  case WIN32_API_CRT_STRNICMP:
    api_crt_strncmp(f, 1, 0);
    return;
  case WIN32_API_CRT_STRCPY:
    api_crt_strcpy(f);
    return;
  case WIN32_API_CRT_STRNCPY:
    api_crt_strncpy(f);
    return;
  case WIN32_API_CRT_STRCAT:
    api_crt_strcat(f);
    return;
  case WIN32_API_CRT_STRCHR:
    api_crt_strchr(f, 0);
    return;
  case WIN32_API_CRT_STRRCHR:
    api_crt_strchr(f, 1);
    return;
  case WIN32_API_CRT_STRSTR:
    api_crt_strstr(f);
    return;
  case WIN32_API_CRT_WCSLEN:
    api_crt_wcslen(f);
    return;
  case WIN32_API_CRT_WCSCPY:
    api_crt_wcscpy(f);
    return;
  case WIN32_API_CRT_WCSCMP:
    api_crt_wcscmp(f, 0);
    return;
  case WIN32_API_CRT_WCSICMP:
    api_crt_wcscmp(f, 1);
    return;
  case WIN32_API_CRT_ATOI:
    api_crt_atoi(f, 0);
    return;
  case WIN32_API_CRT_ATOL:
    api_crt_atoi(f, 1);
    return;
  case WIN32_API_CRT_STRTOL:
    api_crt_strtol(f, 0);
    return;
  case WIN32_API_CRT_STRTOUL:
    api_crt_strtol(f, 1);
    return;
  case WIN32_API_CRT_ABS:
    api_crt_abs(f, 0);
    return;
  case WIN32_API_CRT_LABS:
    api_crt_abs(f, 1);
    return;
  case WIN32_API_CRT_PRINTF:
    api_crt_printf(f);
    return;
  case WIN32_API_CRT_FPRINTF:
    api_crt_fprintf(f);
    return;
  case WIN32_API_CRT_VFPRINTF:
    api_crt_vfprintf(f);
    return;
  case WIN32_API_CRT_SPRINTF:
    api_crt_sprintf(f);
    return;
  case WIN32_API_CRT_SNPRINTF:
    api_crt_snprintf(f);
    return;
  case WIN32_API_CRT_VSNPRINTF:
    api_crt_vsnprintf(f);
    return;
  case WIN32_API_CRT_STDIO_COMMON_VFPRINTF:
    api_crt_stdio_common_vfprintf(f);
    return;
  case WIN32_API_CRT_PUTS:
    api_crt_puts(f);
    return;
  case WIN32_API_CRT_PUTCHAR:
  case WIN32_API_CRT_FPUTC:
    api_crt_putc(f);
    return;
  case WIN32_API_CRT_FPUTS:
    api_crt_fputs(f);
    return;
  case WIN32_API_CRT_FFLUSH:
  case WIN32_API_CRT_SETVBUF:
  case WIN32_API_CRT_ATEXIT:
  case WIN32_API_CRT_INITTERM:
  case WIN32_API_CRT_NOOP_ARG:
  case WIN32_API_CRT_NOOP_VOID:
  case WIN32_API_CRT_FPRESET:
  case WIN32_API_CRT_INVALID_PARAMETER_HANDLER:
  case WIN32_API_CRT_SET_APP_TYPE:
  case WIN32_API_CRT_SET_USERMATHERR:
  case WIN32_API_CRT_XCPT_FILTER:
    api_crt_ok(f);
    return;
  case WIN32_API_CRT_LC_CODEPAGE:
    f->rax = 1252u; /* Windows-1252: the single-byte ANSI code page */
    return;
  case WIN32_API_CRT_MB_CUR_MAX:
    f->rax = 1u;    /* one byte per multibyte character */
    return;
  case WIN32_API_CRT_EXIT:
    api_crt_exit(f);
    return;
  case WIN32_API_CRT_ABORT:
  case WIN32_API_CRT_AMSG_EXIT:
    api_crt_abort(f);
    return;
  case WIN32_API_CRT_GETMAINARGS:
    api_crt_getmainargs(f);
    return;
  case WIN32_API_CRT_IOB_FUNC:
    api_crt_iob_func(f);
    return;
  case WIN32_API_CRT_ERRNO:
    api_crt_errno(f);
    return;
  case WIN32_API_CRT_LOCALECONV:
    api_crt_localeconv(f);
    return;
  case WIN32_API_CRT_STRERROR:
    api_crt_strerror(f);
    return;
  case WIN32_API_CRT_TIME:
    api_crt_time(f);
    return;
  case WIN32_API_CRT_CLOCK:
    api_crt_clock(f);
    return;
  case WIN32_API_CRT_RAND:
    api_crt_rand(f);
    return;
  case WIN32_API_CRT_SRAND:
    api_crt_srand(f);
    return;
  case WIN32_API_REG_OPEN_KEY_EX_W:
    api_reg_open_w(f);
    return;
  case WIN32_API_REG_CREATE_KEY_EX_A:
    api_reg_create(f, 0);
    return;
  case WIN32_API_REG_CREATE_KEY_EX_W:
    api_reg_create(f, 1);
    return;
  case WIN32_API_REG_QUERY_VALUE_EX_W:
    api_reg_query_w(f);
    return;
  case WIN32_API_REG_SET_VALUE_EX_W:
    api_reg_set_w(f);
    return;
  case WIN32_API_REG_DELETE_KEY_A:
    api_reg_delete_key(f, 0);
    return;
  case WIN32_API_REG_DELETE_KEY_W:
    api_reg_delete_key(f, 1);
    return;
  case WIN32_API_REG_DELETE_VALUE_A:
    api_reg_delete_value(f, 0);
    return;
  case WIN32_API_REG_DELETE_VALUE_W:
    api_reg_delete_value(f, 1);
    return;
  case WIN32_API_REG_ENUM_KEY_EX_A:
    reg_enum_key_common(f, 0);
    return;
  case WIN32_API_REG_ENUM_KEY_EX_W:
    reg_enum_key_common(f, 1);
    return;
  case WIN32_API_REG_ENUM_VALUE_A:
    reg_enum_value_common(f, 0);
    return;
  case WIN32_API_REG_ENUM_VALUE_W:
    reg_enum_value_common(f, 1);
    return;
  case WIN32_API_REG_QUERY_INFO_KEY_A:
    reg_query_info_common(f, 0);
    return;
  case WIN32_API_REG_QUERY_INFO_KEY_W:
    reg_query_info_common(f, 1);
    return;
  case WIN32_API_REG_FLUSH_KEY:
    f->rax = reg_save() == 0 ? WIN32_ERROR_SUCCESS : WIN32_ERROR_INVALID_PARAM;
    return;
  case WIN32_API_FIND_NEXT_FILE_W:
    api_find_next_w(f);
    return;
  case WIN32_API_FIND_FIRST_FILE_EX_A:
    api_find_first_ex(f, 0);
    return;
  case WIN32_API_FIND_FIRST_FILE_EX_W:
    api_find_first_ex(f, 1);
    return;
  case WIN32_API_DELETE_FILE_W:
    api_delete_file_w(f);
    return;
  case WIN32_API_CREATE_DIRECTORY_W:
    api_create_directory_w(f);
    return;
  case WIN32_API_REMOVE_DIRECTORY_W:
    api_remove_directory_w(f);
    return;
  case WIN32_API_MOVE_FILE_W:
    api_move_file_w(f);
    return;
  case WIN32_API_COPY_FILE_W:
    api_copy_file_w(f);
    return;
  case WIN32_API_MOVE_FILE_EX_A:
    api_move_file_ex_a(f);
    return;
  case WIN32_API_MOVE_FILE_EX_W:
    api_move_file_ex_w(f);
    return;
  case WIN32_API_COPY_FILE_EX_W:
    api_copy_file_ex_w(f);
    return;
  case WIN32_API_GET_CURRENT_DIRECTORY_W:
    api_get_current_directory_w(f);
    return;
  case WIN32_API_SET_CURRENT_DIRECTORY_W:
    api_set_current_directory_w(f);
    return;
  case WIN32_API_GET_FULL_PATH_NAME_W:
    api_get_full_path_name_w(f);
    return;
  case WIN32_API_GET_FILE_ATTRIBUTES_EX_A:
    api_get_file_attributes_ex_a(f);
    return;
  case WIN32_API_GET_FILE_ATTRIBUTES_EX_W:
    api_get_file_attributes_ex_w(f);
    return;
  case WIN32_API_SET_FILE_ATTRIBUTES_A:
    api_set_file_attributes_a(f);
    return;
  case WIN32_API_SET_FILE_ATTRIBUTES_W:
    api_set_file_attributes_w(f);
    return;
  case WIN32_API_GET_TEMP_FILE_NAME_A:
    api_get_temp_file_name_a(f);
    return;
  case WIN32_API_GET_TEMP_FILE_NAME_W:
    api_get_temp_file_name_w(f);
    return;
  case WIN32_API_GET_DISK_FREE_SPACE_EX_W:
    api_get_disk_free_space_ex_w(f);
    return;
  case WIN32_API_CREATE_EVENT_A:
    api_create_event(f, 0);
    return;
  case WIN32_API_CREATE_EVENT_W:
    api_create_event(f, 1);
    return;
  case WIN32_API_SET_EVENT:
    api_set_event(f);
    return;
  case WIN32_API_RESET_EVENT:
    api_reset_event(f);
    return;
  case WIN32_API_WAIT_FOR_SINGLE_OBJECT:
    api_wait_single(f, 0);
    return;
  case WIN32_API_WAIT_FOR_SINGLE_OBJECT_EX:
    api_wait_single(f, 1);
    return;
  case WIN32_API_CREATE_MUTEX_A:
    api_create_mutex(f, 0);
    return;
  case WIN32_API_CREATE_MUTEX_W:
    api_create_mutex(f, 1);
    return;
  case WIN32_API_RELEASE_MUTEX:
    api_release_mutex(f);
    return;
  case WIN32_API_CREATE_SEMAPHORE_A:
    api_create_semaphore(f, 0);
    return;
  case WIN32_API_CREATE_SEMAPHORE_W:
    api_create_semaphore(f, 1);
    return;
  case WIN32_API_RELEASE_SEMAPHORE:
    api_release_semaphore(f);
    return;
  case WIN32_API_WAIT_FOR_MULTIPLE_OBJECTS:
    api_wait_multiple(f);
    return;
  case WIN32_API_GET_EXIT_CODE_PROCESS:
    api_get_exit_code_process(f);
    return;
  case WIN32_API_GET_VERSION_EX_W:
    api_get_version_ex_w(f);
    return;
  case WIN32_API_GET_NATIVE_SYSTEM_INFO:
    api_get_native_system_info(f);
    return;
  case WIN32_API_IS_PROCESSOR_FEATURE_PRESENT:
    api_is_processor_feature_present(f);
    return;
  case WIN32_API_GET_SYSTEM_TIME_PRECISE_AS_FILE_TIME:
    api_get_system_time_precise(f);
    return;
  case WIN32_API_GET_STARTUP_INFO_A:
    api_get_startup_info(f, 0);
    return;
  case WIN32_API_GET_STARTUP_INFO_W:
    api_get_startup_info(f, 1);
    return;
  case WIN32_API_GET_ENVIRONMENT_STRINGS_A:
    api_get_env_strings(f, 0);
    return;
  case WIN32_API_GET_ENVIRONMENT_STRINGS_W:
    api_get_env_strings(f, 1);
    return;
  case WIN32_API_FREE_ENVIRONMENT_STRINGS_A:
    api_free_env_strings(f, 0);
    return;
  case WIN32_API_FREE_ENVIRONMENT_STRINGS_W:
    api_free_env_strings(f, 1);
    return;
  case WIN32_API_EXPAND_ENVIRONMENT_STRINGS_A:
    api_expand_environment_strings(f, 0);
    return;
  case WIN32_API_EXPAND_ENVIRONMENT_STRINGS_W:
    api_expand_environment_strings(f, 1);
    return;
  case WIN32_API_GET_USER_NAME_W:
    api_get_user_name_w(f);
    return;
  case WIN32_API_GET_COMPUTER_NAME_W:
    api_get_computer_name_w(f);
    return;
  case WIN32_API_GET_CP_INFO:
    api_get_cp_info(f);
    return;
  case WIN32_API_COMMAND_LINE_TO_ARGV_W:
    api_command_line_to_argv_w(f);
    return;
  case WIN32_API_SHELL_EXECUTE_W:
    api_shell_execute_w(f);
    return;
  case WIN32_API_PATH_FILE_EXISTS_W:
    api_path_file_exists_w(f);
    return;
  case WIN32_API_PATH_IS_DIRECTORY_W:
    api_path_is_directory_w(f);
    return;
  case WIN32_API_PATH_REMOVE_FILE_SPEC_W:
    api_path_remove_file_spec_w(f);
    return;
  case WIN32_API_PATH_FIND_FILE_NAME_W:
    api_path_find_file_name_w(f);
    return;
  case WIN32_API_PATH_COMBINE_W:
    api_path_combine_w(f);
    return;
  case WIN32_API_PATH_STRIP_PATH_W:
    api_path_strip_path_w(f);
    return;
  case WIN32_API_PATH_APPEND_W:
    api_path_append_w(f);
    return;
  case WIN32_API_PATH_ADD_EXTENSION_W:
    api_path_add_extension_w(f);
    return;
  case WIN32_API_LSTR_CMP_W:
    api_lstr_cmp_w(f, 0);
    return;
  case WIN32_API_LSTR_CMPI_W:
    api_lstr_cmp_w(f, 1);
    return;
  case WIN32_API_LSTR_CAT_W:
    api_lstr_cat_w(f);
    return;
  case WIN32_API_LSTR_CPY_N_A:
    api_lstr_cpyn_a(f);
    return;
  case WIN32_API_LSTR_CPY_N_W:
    api_lstr_cpyn_w(f);
    return;
  default:
    t->win32_last_error = WIN32_ERROR_INVALID_PARAM;
    f->rax = (UINT64)-1;
    return;
  }
}

/* mov %rdi,%fs:scratch ; mov %rcx,%rdi ; mov $id,%r10d ; mov $40,%eax ;
 * syscall ; mov %fs:scratch,%rdi ; ret
 *
 * RDI is callee-saved in the Windows x64 ABI, so the thunk has to give it
 * back exactly as it found it, and RCX (the real first argument) is gone by
 * the time the kernel looks: `syscall` overwrites both RCX and R11 with the
 * return address and the flags. So the caller's RDI is parked in the TEB,
 * which needs no register of its own and is always mapped - the shadow space
 * above the return address is not: a program that calls from its first frame
 * has its stack pointer at the very top of the stack, and a write there
 * lands on a page that is mapped but read-only. */
void win32_thunk_bytes(UINT32 api_id, UINT8 out[WIN32_THUNK_LEN]) {
  UINT32 i;

  out[0] = 0x64; /* mov %rdi,%fs:WIN32_TEB_SCRATCH_OFF */
  out[1] = 0x48;
  out[2] = 0x89;
  out[3] = 0x3C;
  out[4] = 0x25;
  out[5] = (UINT8)(WIN32_TEB_SCRATCH_OFF & 0xFFu);
  out[6] = (UINT8)((WIN32_TEB_SCRATCH_OFF >> 8) & 0xFFu);
  out[7] = (UINT8)((WIN32_TEB_SCRATCH_OFF >> 16) & 0xFFu);
  out[8] = (UINT8)((WIN32_TEB_SCRATCH_OFF >> 24) & 0xFFu);
  out[9] = 0x48; /* mov %rcx,%rdi */
  out[10] = 0x89;
  out[11] = 0xCF;
  out[12] = 0x41; /* mov $api_id,%r10d */
  out[13] = 0xBA;
  out[14] = (UINT8)(api_id & 0xFFu);
  out[15] = (UINT8)((api_id >> 8) & 0xFFu);
  out[16] = (UINT8)((api_id >> 16) & 0xFFu);
  out[17] = (UINT8)((api_id >> 24) & 0xFFu);
  out[18] = 0xB8; /* mov $SYS_WIN32,%eax */
  out[19] = (UINT8)(SYS_WIN32 & 0xFFu);
  out[20] = (UINT8)((SYS_WIN32 >> 8) & 0xFFu);
  out[21] = (UINT8)((SYS_WIN32 >> 16) & 0xFFu);
  out[22] = (UINT8)((SYS_WIN32 >> 24) & 0xFFu);
  out[23] = 0x0F; /* syscall */
  out[24] = 0x05;
  out[25] = 0x64; /* mov %fs:WIN32_TEB_SCRATCH_OFF,%rdi */
  out[26] = 0x48;
  out[27] = 0x8B;
  out[28] = 0x3C;
  out[29] = 0x25;
  out[30] = (UINT8)(WIN32_TEB_SCRATCH_OFF & 0xFFu);
  out[31] = (UINT8)((WIN32_TEB_SCRATCH_OFF >> 8) & 0xFFu);
  out[32] = (UINT8)((WIN32_TEB_SCRATCH_OFF >> 16) & 0xFFu);
  out[33] = (UINT8)((WIN32_TEB_SCRATCH_OFF >> 24) & 0xFFu);
  out[34] = 0xC3; /* ret */
  /* The stride is wider than the code so every thunk starts on a fresh
   * address; the rest is padding that a `ret` never reaches. */
  for (i = 35u; i < WIN32_THUNK_LEN; i++) {
    out[i] = 0x90;
  }
}

/* One import, one address. DispatchMessageA is the exception: it has to
 * call the program's own window procedure, and that call can only happen
 * in the program's own ring, so its IAT entry points at the stub page
 * instead of a thunk. */
UINT64 win32_api_entry(UINT32 api_id) {
  if (api_id == (UINT32)WIN32_API_DISPATCH_MESSAGE ||
      api_id == (UINT32)WIN32_API_DISPATCH_MESSAGE_W) {
    return WIN32_GUI_STUB_VA;
  }
  return WIN32_THUNK_VA + (UINT64)api_id * WIN32_THUNK_LEN;
}
