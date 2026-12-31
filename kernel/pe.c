/**
 * Novus OS - PE32+ image loader (M9).
 *
 * The parser reads every field by file offset instead of casting packed
 * structs, and it validates before it maps: a truncated or hand-edited .exe
 * is a load failure, never a kernel fault.
 *
 * The image is always mapped at WIN32_IMAGE_BASE (0x50000000), which is not
 * a sane preferred base, so the base relocation table is mandatory; an
 * image linked without one cannot run here and is refused. A module TLS
 * directory is honoured (its raw template is copied into TEB slot 0), which
 * is what statically linked C++ runtimes need; delay imports remain refused
 * rather than silently ignored.
 */

#include "kernel.h"
#include "pe.h"
#include "pe_exports.h"
#include "win32.h"
#include "sched.h"
#include "prog.h"
#include "pmm.h"
#include "mm.h"
#include "vm.h"
#include "heap.h"
#include "pe32.h"
#include "../fs/vfs.h"

#define PE_DOS_SIG       0x5A4Du
#define PE_NT_SIG        0x00004550u
#define PE_MACHINE_I386  0x14Cu
#define PE_MACHINE_AMD64 0x8664u
#define PE_MACHINE_ARM64 0xAA64u
#define PE_MAGIC_32      0x010Bu
#define PE_MAGIC_PLUS    0x020Bu

#define PE_DIR_IMPORT 1u
#define PE_DIR_RELOC  5u
#define PE_DIR_TLS    9u
#define PE_DIR_DELAY  13u
#define PE_DIR_COUNT  16u

#define PE_SCN_EXEC     0x20000000u
#define PE_FILE_RELOCS_STRIPPED 0x0001u
#define PE_FILE_DLL     0x2000u
#define PE_RELOC_DIR64  10u

#define PE_MAX_SECTIONS 32u
/* A statically linked C++ runtime pulls in far more imports and base
 * relocations than the small C samples do. The limits are generous but still
 * bounded so a malformed image cannot drive an unbounded loop. */
#define PE_MAX_IMPORTS  2048u
#define PE_MAX_RELOCS   65536u

/* IMAGE_TLS_DIRECTORY64 is 40 bytes; a module's raw TLS template is capped
 * so one image cannot monopolize the fixed TLS data window. */
#define PE_TLS_DIR_SIZE    40u
#define PE_TLS_MAX_PAGES   64u

typedef struct {
  UINT32 va;       /* RVA */
  UINT32 map_size; /* bytes covered by the mapping, page rounded */
  UINT32 raw_ptr;
  UINT32 raw_size;
  UINT32 virt_size;
  UINT32 chars;
} pe_sec_t;

typedef struct {
  UINT32   num_sections;
  UINT32   sec_table; /* file offset of the section table */
  UINT32   entry_rva;
  UINT64   image_base;
  UINT32   size_of_image;
  UINT32   size_of_headers;
  UINT32   characteristics;
  UINT32   dir_rva[PE_DIR_COUNT];
  UINT32   dir_size[PE_DIR_COUNT];
  pe_sec_t sec[PE_MAX_SECTIONS];
} pe_info_t;

#define PE_DIR_EXPORT 0u

/* On-disk DLL modules. A module is identified by its load base (the Windows
 * HMODULE value) and owned by the process that loaded it; the mapping itself
 * lives in that process's address space and dies with it. */
#define PE_DLL_MAX_MODULES 24u
/* PE_DLL_ARENA_BASE/END live in pe.h so win32.c can classify addresses. */
#define PE_DLL_NAME_MAX    64u
#define PE_DLL_PATH_MAX    256u
#define PE_DLL_MAX_DEPTH   8u
#define PE_DLL_MAX_DELAY   32u
#define PE_MAX_FILE_SIZE   (64u * 1024u * 1024u)
#define PE_IMPORT_NAME_MAX 128u

typedef struct {
  UINT8  used;
  UINT8  ready;
  UINT64 owner;
  UINT64 base;
  UINT32 size;
  UINT32 refcount;
  UINT32 export_rva;
  UINT32 export_size;
  char   name[PE_DLL_NAME_MAX];
  char   path[PE_DLL_PATH_MAX];
} pe_mod_t;

static pe_mod_t g_mods[PE_DLL_MAX_MODULES];

/* ---- header probe ------------------------------------------------------- */

/* The byte readers live below with the validator; the probe is above them so
 * the log and the report can describe an image before any mapping happens. */
static UINT16 rd16(const UINT8 *p);
static UINT32 rd32(const UINT8 *p);
static UINT64 rd64(const UINT8 *p);

/* Reads the DOS/NT headers of any PE image, 32 or 64 bit, and says what it
 * is. `pe_validate` below keeps to the subset this loader can execute; this
 * function is the honest "what am I looking at" answer that a compatibility
 * report and the rejection log both use. */
int pe_probe(const UINT8 *img, UINT32 size, pe_probe_t *out) {
  UINT32 e_lfanew;
  UINT32 opt;
  UINT32 opt_size;

  if (img == 0 || out == 0 || size < 0x40u || rd16(img) != PE_DOS_SIG) {
    return PE_ENOTPE;
  }
  e_lfanew = rd32(img + 0x3C);
  if (e_lfanew < 0x40u || e_lfanew > size - 24u ||
      rd32(img + e_lfanew) != PE_NT_SIG) {
    return PE_ENOTPE;
  }
  memset(out, 0, sizeof(*out));
  out->machine = rd16(img + e_lfanew + 4);
  opt = e_lfanew + 24u;
  opt_size = rd16(img + e_lfanew + 20);
  if (opt_size < 64u || opt > size || opt_size > size - opt) {
    return PE_EFORMAT;
  }
  out->magic = rd16(img + opt);
  if (out->magic == PE_MAGIC_32) {
    out->bits = 32;
  } else if (out->magic == PE_MAGIC_PLUS) {
    out->bits = 64;
  } else {
    return PE_EFORMAT;
  }
  out->subsystem = rd16(img + opt + 68);
  out->os_major = rd16(img + opt + 40);
  out->os_minor = rd16(img + opt + 42);
  out->sub_major = rd16(img + opt + 48);
  out->sub_minor = rd16(img + opt + 50);
  out->is_dll = (UINT8)((rd16(img + e_lfanew + 22) & PE_FILE_DLL) != 0u);
  out->entry_rva = rd32(img + opt + 16);
  if (out->magic == PE_MAGIC_32) {
    out->image_base = rd32(img + opt + 28);
  } else {
    out->image_base = rd64(img + opt + 24);
  }
  return 0;
}

static void cat_text(char *out, UINT32 cap, const char *s) {
  UINT32 n = 0;
  UINT32 i = 0;

  while (n + 1u < cap && out[n] != '\0') {
    n++;
  }
  while (n + 1u < cap && s[i] != '\0') {
    out[n++] = s[i++];
  }
  out[n] = '\0';
}

static void cat_num(char *out, UINT32 cap, UINT32 v) {
  char   tmp[12];
  UINT32 n = 0;

  if (v == 0u) {
    cat_text(out, cap, "0");
    return;
  }
  while (v != 0u && n < sizeof(tmp)) {
    tmp[n++] = (char)('0' + (v % 10u));
    v /= 10u;
  }
  while (n > 0u) {
    char one[2];

    one[0] = tmp[--n];
    one[1] = '\0';
    cat_text(out, cap, one);
  }
}

/* The subsystem version is how a build declares the Windows generation it
 * expects: 3.51 / 4.0 NT, 5.1 XP, 5.2 XP x64, 6.0 Vista, 6.1 Windows 7,
 * 6.2 Windows 8, 6.3 Windows 8.1, 10.0 Windows 10 and 11. */
static const char *subsystem_generation(UINT16 major, UINT16 minor) {
  if (major <= 3u) {
    return "NT 3.51";
  }
  if (major == 4u) {
    return "Windows NT 4.0";
  }
  if (major == 5u && minor == 0u) {
    return "Windows 2000";
  }
  if (major == 5u && minor == 1u) {
    return "Windows XP";
  }
  if (major == 5u && minor == 2u) {
    return "Windows XP x64 / Server 2003";
  }
  if (major == 6u && minor == 0u) {
    return "Windows Vista";
  }
  if (major == 6u && minor == 1u) {
    return "Windows 7";
  }
  if (major == 6u && minor == 2u) {
    return "Windows 8";
  }
  if (major == 6u && minor == 3u) {
    return "Windows 8.1";
  }
  if (major >= 10u) {
    return "Windows 10/11";
  }
  return "an unknown Windows generation";
}

int pe_describe(const UINT8 *img, UINT32 size, char *out, UINT32 cap) {
  pe_probe_t p;
  int        rc;

  if (out == 0 || cap == 0u) {
    return PE_EFORMAT;
  }
  out[0] = '\0';
  rc = pe_probe(img, size, &p);
  if (rc == PE_ENOTPE) {
    /* An MZ header without a PE signature is a 16-bit DOS image, which is
     * the only thing a .com-style refusal can be about. */
    if (size >= 2u && rd16(img) == PE_DOS_SIG) {
      cat_text(out, cap, "DOS MZ executable (16-bit real mode)");
      return PE_ENOTPE;
    }
    cat_text(out, cap, "not a PE image");
    return PE_ENOTPE;
  }
  if (rc != 0) {
    cat_text(out, cap, "PE headers damaged");
    return rc;
  }
  cat_text(out, cap, (p.magic == PE_MAGIC_32) ? "PE32 " : "PE32+ ");
  if (p.machine == PE_MACHINE_AMD64) {
    cat_text(out, cap, "x86-64 ");
  } else if (p.machine == PE_MACHINE_I386) {
    cat_text(out, cap, "i386 ");
  } else if (p.machine == PE_MACHINE_ARM64) {
    cat_text(out, cap, "arm64 ");
  } else {
    cat_text(out, cap, "machine 0x");
    cat_num(out, cap, p.machine);
    cat_text(out, cap, " ");
  }
  cat_text(out, cap, (p.subsystem == 3u) ? "console " : "GUI ");
  cat_text(out, cap, (p.is_dll != 0u) ? "DLL, " : "EXE, ");
  cat_text(out, cap, "subsystem ");
  cat_num(out, cap, p.sub_major);
  cat_text(out, cap, ".");
  cat_num(out, cap, p.sub_minor);
  cat_text(out, cap, " (");
  cat_text(out, cap, subsystem_generation(p.sub_major, p.sub_minor));
  cat_text(out, cap, ")");
  return 0;
}

/* ---- validation --------------------------------------------------------- */


static UINT16 rd16(const UINT8 *p) {
  return (UINT16)((UINT16)p[0] | ((UINT16)p[1] << 8));
}

static UINT32 rd32(const UINT8 *p) {
  return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
         ((UINT32)p[3] << 24);
}

static UINT64 rd64(const UINT8 *p) {
  return (UINT64)rd32(p) | ((UINT64)rd32(p + 4) << 32);
}

static UINT32 align_up(UINT32 v, UINT32 a) {
  return (v + a - 1u) & ~(a - 1u);
}

/* ---- image memory access ----------------------------------------------- */

/* Copy between the loaded image and a kernel buffer through the new space's
 * page table. Page by page, so a bad RVA fails instead of faulting. */
static int pe_read(vm_space_t *sp, UINT64 va, void *buf, UINT32 len) {
  UINT8 *p = (UINT8 *)buf;
  UINT32 done = 0;

  while (done < len) {
    UINT64 page = (va + done) & ~0xFFFULL;
    UINT64 off = (va + done) & 0xFFFULL;
    UINT32 chunk = (UINT32)(4096u - off);
    UINT64 phys;

    if (chunk > len - done) {
      chunk = len - done;
    }
    phys = vm_translate(sp, page);
    if (phys == 0) {
      return -1;
    }
    memcpy(p + done, (const UINT8 *)phys_to_virt(phys + off), chunk);
    done += chunk;
  }
  return 0;
}

static int pe_write(vm_space_t *sp, UINT64 va, const void *buf, UINT32 len) {
  const UINT8 *p = (const UINT8 *)buf;
  UINT32 done = 0;

  while (done < len) {
    UINT64 page = (va + done) & ~0xFFFULL;
    UINT64 off = (va + done) & 0xFFFULL;
    UINT32 chunk = (UINT32)(4096u - off);
    UINT64 phys;

    if (chunk > len - done) {
      chunk = len - done;
    }
    phys = vm_translate(sp, page);
    if (phys == 0) {
      return -1;
    }
    memcpy((UINT8 *)phys_to_virt(phys + off), p + done, chunk);
    done += chunk;
  }
  return 0;
}

/* Read a NUL-terminated string out of the image, one byte at a time so the
 * last byte of a mapped page is safe. */
static int pe_cstr(vm_space_t *sp, UINT64 va, char *out, UINT32 cap) {
  UINT32 i;

  for (i = 0; i + 1u < cap; i++) {
    if (pe_read(sp, va + i, &out[i], 1u) != 0) {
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

/* Map `pages` fresh physical pages at `va`; copy `copy_len` bytes of `src`
 * into the start when src is not NULL. Returns 0 on success. */
static int pe_map(vm_space_t *sp, UINT64 va, UINT32 pages, const UINT8 *src,
                  UINT32 copy_len, UINT32 prot) {
  UINT32 i;

  for (i = 0; i < pages; i++) {
    UINT64 phys = (UINT64)(UINTN)pmm_alloc_page();
    UINT8 *dst;

    if (phys == 0) {
      return -1;
    }
    dst = (UINT8 *)phys_to_virt(phys);
    memset(dst, 0, 4096);
    if (src != NULL) {
      UINT32 off = i * 4096u;
      UINT32 n = (copy_len > off) ? copy_len - off : 0u;

      if (n > 4096u) {
        n = 4096u;
      }
      if (n != 0u) {
        memcpy(dst, src + off, n);
      }
    }
    if (vm_user_map(sp, va + (UINT64)i * 4096u, phys, prot) != 0) {
      pmm_free_page((void *)(UINTN)phys);
      return -1;
    }
  }
  return 0;
}

/* ---- header validation -------------------------------------------------- */

static int pe_validate_ex(const UINT8 *img, UINT32 size, pe_info_t *out,
                          int dll_mode) {
  UINT32 e_lfanew;
  UINT32 opt;
  UINT32 opt_size;
  UINT32 ndirs;
  UINT32 i;
  UINT32 j;
  UINT32 header_end;

  if (img == NULL || size < 0x40u || rd16(img) != PE_DOS_SIG) {
    return PE_ENOTPE;
  }
  e_lfanew = rd32(img + 0x3C);
  if (e_lfanew < 0x40u || e_lfanew > size - 24u ||
      rd32(img + e_lfanew) != PE_NT_SIG) {
    return PE_ENOTPE;
  }
  if (rd16(img + e_lfanew + 4) != PE_MACHINE_AMD64) {
    if (rd16(img + e_lfanew + 4) == PE_MACHINE_I386) {
      return PE_E32;
    }
    return PE_EMACHINE;
  }

  memset(out, 0, sizeof(*out));
  out->num_sections = rd16(img + e_lfanew + 6);
  opt_size = rd16(img + e_lfanew + 20);
  out->characteristics = rd16(img + e_lfanew + 22);
  opt = e_lfanew + 24u;

  if (out->num_sections == 0u || out->num_sections > PE_MAX_SECTIONS ||
      opt_size < 160u || opt_size > size - opt) {
    return PE_EFORMAT;
  }
  if (rd16(img + opt) != PE_MAGIC_PLUS) {
    return PE_EFORMAT;
  }
  /* An .exe is refused when it is marked as a DLL; a DLL load accepts both
   * DLLs and resource-only images, matching Windows LoadLibrary. */
  if (!dll_mode && (out->characteristics & PE_FILE_DLL) != 0u) {
    return PE_EFORMAT;
  }
  if (rd32(img + opt + 32) < 0x1000u ||
      (rd32(img + opt + 32) & 0xFFFu) != 0u) {
    return PE_EFORMAT;
  }

  out->image_base = rd64(img + opt + 24);
  out->size_of_image = rd32(img + opt + 56);
  out->size_of_headers = rd32(img + opt + 60);
  out->entry_rva = rd32(img + opt + 16);
  if (out->size_of_headers == 0u || out->size_of_headers > size ||
      out->size_of_image < out->size_of_headers) {
    return PE_EFORMAT;
  }
  if (!dll_mode &&
      WIN32_IMAGE_BASE + (UINT64)out->size_of_image > WIN32_THUNK_VA) {
    return PE_EFORMAT;
  }
  if (dll_mode && out->size_of_image >= PE_DLL_ARENA_END) {
    return PE_EFORMAT;
  }

  ndirs = rd32(img + opt + 108);
  if (ndirs < 6u) {
    return PE_EFORMAT;
  }
  if (ndirs > PE_DIR_COUNT) {
    ndirs = PE_DIR_COUNT;
  }
  if (112u + ndirs * 8u > opt_size) {
    return PE_EFORMAT;
  }
  for (i = 0; i < ndirs; i++) {
    out->dir_rva[i] = rd32(img + opt + 112u + i * 8u);
    out->dir_size[i] = rd32(img + opt + 112u + i * 8u + 4u);
  }
  /* Delay imports are resolved eagerly by pe_delay_imports(); TLS stays
   * supported by pe_tls(). */

  out->sec_table = opt + opt_size;
  if (out->sec_table > size ||
      out->num_sections * 40u > size - out->sec_table) {
    return PE_EFORMAT;
  }

  header_end = align_up(out->size_of_headers, 4096u);
  for (i = 0; i < out->num_sections; i++) {
    const UINT8 *s = img + out->sec_table + i * 40u;
    pe_sec_t *sec = &out->sec[i];
    UINT32 extent;

    sec->virt_size = rd32(s + 8);
    sec->va = rd32(s + 12);
    sec->raw_size = rd32(s + 16);
    sec->raw_ptr = rd32(s + 20);
    sec->chars = rd32(s + 36);

    if ((sec->va & 0xFFFu) != 0u) {
      return PE_EFORMAT;
    }
    if (sec->raw_size != 0u &&
        (sec->raw_ptr > size || sec->raw_size > size - sec->raw_ptr)) {
      return PE_EFORMAT;
    }
    extent = (sec->virt_size > sec->raw_size) ? sec->virt_size : sec->raw_size;
    sec->map_size = align_up(extent, 4096u);
    if (sec->map_size == 0u) {
      continue;
    }
    if (sec->va < header_end ||
        sec->va > out->size_of_image ||
        sec->map_size > out->size_of_image - sec->va) {
      return PE_EFORMAT;
    }
    for (j = 0; j < i; j++) {
      const pe_sec_t *p = &out->sec[j];

      if (p->map_size == 0u) {
        continue;
      }
      if (sec->va < p->va + p->map_size && p->va < sec->va + sec->map_size) {
        return PE_EFORMAT;
      }
    }
  }

  if (out->entry_rva == 0u) {
    return dll_mode ? 0 : PE_EFORMAT;
  }
  for (i = 0; i < out->num_sections; i++) {
    const pe_sec_t *sec = &out->sec[i];

    if ((sec->chars & PE_SCN_EXEC) != 0u && sec->map_size != 0u &&
        out->entry_rva >= sec->va &&
        out->entry_rva < sec->va + sec->map_size) {
      return 0;
    }
  }
  return dll_mode ? 0 : PE_EFORMAT;
}

static int pe_validate(const UINT8 *img, UINT32 size, pe_info_t *out) {
  return pe_validate_ex(img, size, out, 0);
}

/* ---- relocation --------------------------------------------------------- */

/* Apply every IMAGE_REL_BASED_DIR64 entry. The image base and the load base
 * always differ here, so a missing table is a refusal, not a no-op. */
static int pe_relocate(vm_space_t *sp, const pe_info_t *info, UINT64 base) {
  UINT64 delta = base - info->image_base;
  UINT32 rva = info->dir_rva[PE_DIR_RELOC];
  UINT32 size = info->dir_size[PE_DIR_RELOC];
  UINT32 off = 0;
  UINT32 applied = 0;

  if (rva == 0u || size < 8u) {
    /* Nothing to relocate. That is only safe when the image did not move,
     * which is exactly the case pe_load() arranged by mapping it at the
     * base it was linked for. */
    return (delta == 0u) ? 0 : PE_ERELOC;
  }
  while (off + 8u <= size) {
    UINT8 hdr[8];
    UINT32 page_rva;
    UINT32 block_size;
    UINT32 n;
    UINT32 i;

    if (pe_read(sp, base + rva + off, hdr, 8u) != 0) {
      return PE_ERELOC;
    }
    page_rva = rd32(hdr);
    block_size = rd32(hdr + 4);
    if (block_size < 8u || (block_size & 1u) != 0u ||
        block_size > size - off) {
      return PE_ERELOC;
    }
    n = (block_size - 8u) / 2u;
    for (i = 0; i < n; i++) {
      UINT8 raw[2];
      UINT32 type;
      UINT32 ofs;
      UINT64 value;

      if (pe_read(sp, base + rva + off + 8u + i * 2u,
                  raw, 2u) != 0) {
        return PE_ERELOC;
      }
      type = (UINT32)rd16(raw) >> 12;
      ofs = (UINT32)rd16(raw) & 0xFFFu;
      if (type == 0u) {
        continue; /* IMAGE_REL_BASED_ABSOLUTE: padding */
      }
      if (type != PE_RELOC_DIR64 || applied >= PE_MAX_RELOCS) {
        return PE_ERELOC;
      }
      if (pe_read(sp, base + page_rva + ofs, &value, 8u) != 0) {
        return PE_ERELOC;
      }
      value += delta;
      if (pe_write(sp, base + page_rva + ofs, &value, 8u) != 0) {
        return PE_ERELOC;
      }
      applied++;
    }
    off += block_size;
  }
  return 0;
}

/* ---- imports ------------------------------------------------------------ */

/* Fill the IAT with thunk addresses and write each distinct thunk once.
 * Returns the number of imported functions, or a PE_EIMPORT code. */
static int pe_imports(vm_space_t *sp, const pe_info_t *info, UINT64 base) {
  UINT32 rva = info->dir_rva[PE_DIR_IMPORT];
  UINT32 size = info->dir_size[PE_DIR_IMPORT];
  UINT32 off = 0;
  UINT32 total = 0;
  UINT8 used[WIN32_API_COUNT];

  if (rva == 0u || size < 20u) {
    return 0;
  }
  memset(used, 0, sizeof(used));
  while (off + 20u <= size) {
    UINT8 d[20];
    UINT32 ilt;
    UINT32 name_rva;
    UINT32 iat;
    char dll[PE_IMPORT_NAME_MAX];
    UINT32 i;
    int from_disk;

    if (pe_read(sp, base + rva + off, d, 20u) != 0) {
      return PE_EIMPORT;
    }
    ilt = rd32(d);
    name_rva = rd32(d + 12);
    iat = rd32(d + 16);
    if (ilt == 0u && name_rva == 0u && iat == 0u) {
      return (int)total; /* terminator descriptor */
    }
    if (name_rva == 0u || iat == 0u ||
        pe_cstr(sp, base + name_rva, dll, sizeof(dll)) != 0) {
      return PE_EIMPORT;
    }
    /* Imports from a DLL that is not built in can only be bound once the
     * process exists; pe_load() repeats this pass through pe_imports_dll()
     * after the task is created. Here they are only walked for their
     * terminator so the image itself is still validated up front. */
    from_disk = !win32_builtin_dll(dll);

    for (i = 0; i < PE_MAX_IMPORTS; i++) {
      UINT64 entry = 0;
      UINT32 fn_rva;
      char func[PE_IMPORT_NAME_MAX];
      int api;
      UINT64 thunk_va;
      UINT8 code[WIN32_THUNK_LEN];

      if (pe_read(sp, base + (ilt != 0u ? ilt : iat) + i * 8u,
                  &entry, 8u) != 0) {
        return PE_EIMPORT;
      }
      if (entry == 0u) {
        break; /* end of this DLL's list */
      }
      if (from_disk) {
        continue;
      }
      /* The prototype supports import by name only. */
      if ((entry & 0x8000000000000000ULL) != 0u || total >= PE_MAX_IMPORTS) {
        return PE_EIMPORT;
      }
      fn_rva = (UINT32)(entry & 0x7FFFFFFFULL);
      if (pe_cstr(sp, base + fn_rva + 2u, func, sizeof(func)) != 0) {
        return PE_EIMPORT;
      }
      {
        UINT64 data_va = win32_data_symbol(dll, func);

        if (data_va != 0u) {
          if (pe_write(sp, base + iat + i * 8u, &data_va, 8u) != 0) {
            return PE_EIMPORT;
          }
          total++;
          continue;
        }
      }
      api = win32_api_lookup(dll, func);
      if (api < 0) {
        kputs("[PE] unknown import ");
        kputs(dll);
        kputs("!");
        kputs(func);
        kputs("\n");
        return PE_EIMPORT;
      }
      thunk_va = win32_api_entry((UINT32)api);
      /* Only thunk slots need their code written; an entry that points at
       * the dispatch stub page uses the code that page already holds. */
      if (thunk_va == WIN32_THUNK_VA + (UINT64)(UINT32)api * WIN32_THUNK_LEN &&
          !used[api]) {
        win32_thunk_bytes((UINT32)api, code);
        if (pe_write(sp, thunk_va, code, WIN32_THUNK_LEN) != 0) {
          return PE_EIMPORT;
        }
        used[api] = 1;
      }
      if (pe_write(sp, base + iat + i * 8u, &thunk_va, 8u) != 0) {
        return PE_EIMPORT;
      }
      total++;
    }
    off += 20u;
  }
  return (int)total;
}

/* ---- on-disk DLL loader ------------------------------------------------ */

static char pe_lower(char c) {
  return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static int pe_text_eq_ci(const char *a, const char *b) {
  while (*a != '\0' && *b != '\0') {
    if (pe_lower(*a) != pe_lower(*b)) {
      return 0;
    }
    a++;
    b++;
  }
  return *a == *b;
}

static void pe_copy_text(char *dst, UINT32 cap, const char *src) {
  UINT32 i = 0u;

  if (cap == 0u) {
    return;
  }
  while (src[i] != '\0' && i + 1u < cap) {
    dst[i] = src[i];
    i++;
  }
  dst[i] = '\0';
}

static void pe_dll_basename(const char *path, char *out, UINT32 cap) {
  UINT32 i = 0u;
  UINT32 start = 0u;
  UINT32 n = 0u;

  if (cap == 0u) {
    return;
  }
  while (path[i] != '\0') {
    if (path[i] == '/' || path[i] == '\\' || path[i] == ':') {
      start = i + 1u;
    }
    i++;
  }
  while (path[start + n] != '\0' && n + 1u < cap) {
    out[n] = pe_lower(path[start + n]);
    n++;
  }
  out[n] = '\0';
}

static pe_mod_t *pe_mod_find_name(UINT64 pid, const char *name) {
  UINT32 i;

  for (i = 0u; i < PE_DLL_MAX_MODULES; i++) {
    if (g_mods[i].used && g_mods[i].owner == pid &&
        pe_text_eq_ci(g_mods[i].name, name)) {
      return &g_mods[i];
    }
  }
  return NULL;
}

static pe_mod_t *pe_mod_find_base(UINT64 pid, UINT64 base) {
  UINT32 i;

  for (i = 0u; i < PE_DLL_MAX_MODULES; i++) {
    if (g_mods[i].used && g_mods[i].owner == pid && g_mods[i].base == base) {
      return &g_mods[i];
    }
  }
  return NULL;
}

static void pe_dir_of(const char *path, char *out, UINT32 cap) {
  UINT32 i;
  UINT32 last = 0u;
  UINT32 found = 0u;

  if (cap == 0u) {
    return;
  }
  for (i = 0u; path[i] != '\0'; i++) {
    if (path[i] == '/') {
      last = i;
      found = 1u;
    }
  }
  i = 0u;
  if (found) {
    while (i < last && i + 1u < cap) {
      out[i] = path[i];
      i++;
    }
  }
  out[i] = '\0';
}

static int pe_has_path_sep(const char *s) {
  while (*s != '\0') {
    if (*s == '/' || *s == '\\' || *s == ':') {
      return 1;
    }
    s++;
  }
  return 0;
}

static int pe_try_path(const char *candidate, char *resolved, UINT32 cap) {
  UINT32 ino = 0u;

  if (candidate == NULL || candidate[0] == '\0') {
    return -1;
  }
  if (win32_resolve_vfs_path(candidate, resolved, cap, &ino) != 0 ||
      ino == 0u) {
    return -1;
  }
  return 0;
}

/* Resolve a LoadLibrary/import name to an existing VFS path. Explicit paths
 * are honoured first; a bare name is searched beside the importing module,
 * at the root, and in the two system32 directories the rootfs seeds. */
static int pe_dll_resolve_path(const char *requested, const char *parent_dir,
                               char *resolved, UINT32 rcap,
                               char *logical, UINT32 lcap) {
  char candidate[PE_DLL_PATH_MAX];
  char base[PE_DLL_NAME_MAX];
  UINT32 n;
  UINT32 i;

  pe_dll_basename(requested, base, sizeof(base));
  if (base[0] == '\0') {
    return -1;
  }
  if (logical != NULL && lcap != 0u) {
    pe_copy_text(logical, lcap, base);
  }
  if (pe_has_path_sep(requested)) {
    if (pe_try_path(requested, resolved, rcap) == 0) {
      return 0;
    }
  }
  if (parent_dir != NULL && parent_dir[0] != '\0') {
    n = 0u;
    pe_copy_text(candidate, sizeof(candidate), parent_dir);
    while (candidate[n] != '\0') {
      n++;
    }
    if (n + 1u + 1u < sizeof(candidate)) {
      candidate[n++] = '/';
      i = 0u;
      while (base[i] != '\0' && n + 1u < sizeof(candidate)) {
        candidate[n++] = base[i++];
      }
      candidate[n] = '\0';
      if (pe_try_path(candidate, resolved, rcap) == 0) {
        return 0;
      }
    }
  }
  {
    static const char *dirs[] = {
      "/",
      "/Users/alice/.winprefix/Windows/system32",
      "/Novus/wincompat/system32",
      "/Users/alice/.winprefix",
      "/Windows/System32",
    };

    for (i = 0u; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
      n = 0u;
      pe_copy_text(candidate, sizeof(candidate), dirs[i]);
      while (candidate[n] != '\0') {
        n++;
      }
      if (n > 1u && n + 1u < sizeof(candidate)) {
        candidate[n++] = '/';
      }
      {
        UINT32 j = 0u;

        while (base[j] != '\0' && n + 1u < sizeof(candidate)) {
          candidate[n++] = base[j++];
        }
      }
      candidate[n] = '\0';
      if (pe_try_path(candidate, resolved, rcap) == 0) {
        return 0;
      }
    }
  }
  return -1;
}

static UINT8 *pe_vfs_read_file(const char *path, UINT32 *out_size,
                               char *resolved, UINT32 cap) {
  vfs_fs_t *fs = vfs_root();
  UINT32    ino = 0u;
  UINT64    size = 0u;
  UINT16    mode = 0u;
  UINT64    off = 0u;
  UINT8    *buf;

  if (fs == NULL || fs->read == NULL || fs->stat == NULL) {
    return NULL;
  }
  if (win32_resolve_vfs_path(path, resolved, cap, &ino) != 0 || ino == 0u) {
    return NULL;
  }
  if (fs->stat(fs, ino, &size, &mode) != 0 || (mode & VFS_MODE_FILE) == 0u ||
      size == 0u || size > PE_MAX_FILE_SIZE) {
    return NULL;
  }
  buf = (UINT8 *)kmalloc(size);
  if (buf == NULL) {
    return NULL;
  }
  while (off < size) {
    UINT32 chunk = (size - off > 1048576ULL) ? 1048576u
                                             : (UINT32)(size - off);
    INT64 got = fs->read(fs, ino, off, buf + off, chunk);

    if (got <= 0) {
      kfree(buf);
      return NULL;
    }
    off += (UINT64)got;
  }
  *out_size = (UINT32)size;
  return buf;
}

/* Read callback for the shared export-directory parser. */
typedef struct {
  vm_space_t *sp;
} pe_space_ctx_t;

static int pe_space_fetch(void *ctx, UINT64 va, void *buf, UINT32 len) {
  pe_space_ctx_t *c = (pe_space_ctx_t *)ctx;

  return pe_read(c->sp, va, buf, len);
}

static int pe_dll_range_free(UINT64 pid, UINT64 base, UINT64 size) {
  UINT32 i;

  if (base < PE_DLL_ARENA_BASE || base >= PE_DLL_ARENA_END ||
      size == 0u || size > PE_DLL_ARENA_END - base) {
    return 0;
  }
  for (i = 0u; i < PE_DLL_MAX_MODULES; i++) {
    UINT64 b;
    UINT64 e;

    if (!g_mods[i].used || g_mods[i].owner != pid) {
      continue;
    }
    b = g_mods[i].base;
    e = b + g_mods[i].size;
    if (base < e && b < base + size) {
      return 0;
    }
  }
  return 1;
}

static UINT64 pe_dll_pick_base(UINT64 pid, const pe_info_t *info) {
  UINT64 size = (UINT64)info->size_of_image;
  UINT64 cur;

  if (info->dir_rva[PE_DIR_RELOC] == 0u || info->dir_size[PE_DIR_RELOC] < 8u) {
    UINT64 pref = info->image_base;

    if ((pref & 0xFFFu) != 0u || pref < 0x10000ULL ||
        pref >= PE_DLL_ARENA_BASE) {
      return 0u;
    }
    if (!pe_dll_range_free(pid, pref, size)) {
      return 0u;
    }
    return pref;
  }
  if (size == 0u || (size & 0xFFFu) != 0u) {
    size = align_up((UINT32)size, 4096u);
  }
  cur = PE_DLL_ARENA_BASE;
  while (cur + size <= PE_DLL_ARENA_END) {
    UINT32 i;
    UINT64 moved = 0u;

    for (i = 0u; i < PE_DLL_MAX_MODULES; i++) {
      UINT64 b;
      UINT64 e;

      if (!g_mods[i].used || g_mods[i].owner != pid) {
        continue;
      }
      b = g_mods[i].base;
      e = b + g_mods[i].size;
      if (cur < e && b < cur + size) {
        cur = align_up((UINT32)e, 4096u);
        moved = 1u;
        break;
      }
    }
    if (!moved) {
      return cur;
    }
  }
  return 0u;
}

static int pe_dll_map_image(task_t *t, const pe_info_t *info, UINT64 base,
                            const UINT8 *img) {
  vm_space_t *sp = &t->space;
  UINT32 pages = align_up(info->size_of_headers, 4096u) / 4096u;
  UINT32 i;

  if (pe_map(sp, base, pages, img, info->size_of_headers,
             VM_PROT_WRITE | VM_PROT_USER) != 0) {
    return PE_ENOMEM;
  }
  for (i = 0u; i < info->num_sections; i++) {
    const pe_sec_t *sec = &info->sec[i];
    UINT32 prot = VM_PROT_WRITE | VM_PROT_USER;

    if (sec->map_size == 0u) {
      continue;
    }
    if ((sec->chars & PE_SCN_EXEC) != 0u) {
      prot |= VM_PROT_EXEC;
    }
    if (pe_map(sp, base + (UINT64)sec->va, sec->map_size / 4096u,
               img + sec->raw_ptr, sec->raw_size, prot) != 0) {
      return PE_ENOMEM;
    }
  }
  return 0;
}

/* Make sure a thunk slot exists in this process and return its address. */
static UINT64 pe_thunk_for(task_t *t, UINT32 api, int *ok) {
  UINT64 va = win32_api_entry(api);

  *ok = 1;
  if (api < WIN32_API_COUNT &&
      va == WIN32_THUNK_VA + (UINT64)api * WIN32_THUNK_LEN) {
    UINT8 code[WIN32_THUNK_LEN];

    win32_thunk_bytes(api, code);
    if (pe_write(&t->space, va, code, WIN32_THUNK_LEN) != 0) {
      *ok = 0;
      return 0u;
    }
  }
  return va;
}

static UINT64 pe_dll_get_proc_internal(task_t *t, UINT64 base,
                                       const char *name, UINT32 ordinal,
                                       int by_ordinal, int depth);

static UINT64 pe_dll_load_internal(task_t *t, const char *requested,
                                   const char *logical_hint,
                                   const char *parent_dir, int depth);

static UINT64 pe_resolve_import_va(task_t *t, const char *dll,
                                   const char *func, UINT32 ordinal,
                                   int by_ordinal, const char *parent_dir,
                                   int depth) {
  UINT64 data_va;
  int    api;
  int    ok = 1;
  UINT64 va;

  if ((UINT32)depth > PE_DLL_MAX_DEPTH) {
    return 0u;
  }
  if (!by_ordinal) {
    data_va = win32_data_symbol(dll, func);
    if (data_va != 0u) {
      return data_va;
    }
  }
  if (win32_builtin_dll(dll)) {
    if (by_ordinal) {
      return 0u; /* builtin ordinal imports are not part of the table */
    }
    api = win32_api_lookup(dll, func);
    if (api < 0) {
      return 0u;
    }
    va = pe_thunk_for(t, (UINT32)api, &ok);
    return ok ? va : 0u;
  }
  {
    UINT64 h = pe_dll_load_internal(t, dll, NULL, parent_dir, depth + 1);

    if (h == 0u) {
      return 0u;
    }
    return pe_dll_get_proc_internal(t, h, func, ordinal, by_ordinal,
                                    depth + 1);
  }
}

static int pe_write_iat(vm_space_t *sp, UINT64 va, UINT64 value) {
  return pe_write(sp, va, &value, 8u);
}

static int pe_imports_dll(task_t *t, const pe_info_t *info, UINT64 base,
                          const char *self_path, int depth) {
  UINT32 rva = info->dir_rva[PE_DIR_IMPORT];
  UINT32 size = info->dir_size[PE_DIR_IMPORT];
  UINT32 off = 0u;
  UINT32 total = 0u;
  char   parent_dir[PE_DLL_PATH_MAX];
  UINT32 desc_count = 0u;

  if (rva == 0u || size < 20u) {
    return 0;
  }
  pe_dir_of(self_path, parent_dir, sizeof(parent_dir));
  while (off + 20u <= size && desc_count < 256u) {
    UINT8  d[20];
    UINT32 ilt;
    UINT32 name_rva;
    UINT32 iat;
    char   dll[PE_IMPORT_NAME_MAX];
    UINT32 i;

    if (pe_read(&t->space, base + rva + off, d, 20u) != 0) {
      return PE_EIMPORT;
    }
    ilt = rd32(d);
    name_rva = rd32(d + 12);
    iat = rd32(d + 16);
    if (ilt == 0u && name_rva == 0u && iat == 0u) {
      return (int)total;
    }
    if (name_rva == 0u || iat == 0u ||
        pe_cstr(&t->space, base + name_rva, dll, sizeof(dll)) != 0) {
      return PE_EIMPORT;
    }
    for (i = 0u; i < PE_MAX_IMPORTS; i++) {
      UINT64 entry = 0u;
      char   func[PE_IMPORT_NAME_MAX];
      UINT64 addr;

      if (pe_read(&t->space, base + (ilt != 0u ? ilt : iat) + i * 8u,
                  &entry, 8u) != 0) {
        return PE_EIMPORT;
      }
      if (entry == 0u) {
        break;
      }
      if (total >= PE_MAX_IMPORTS) {
        return PE_EIMPORT;
      }
      if ((entry & 0x8000000000000000ULL) != 0u) {
        UINT32 ord = (UINT32)(entry & 0xFFFFULL);

        addr = pe_resolve_import_va(t, dll, NULL, ord, 1, parent_dir, depth);
        if (addr == 0u) {
          kputs("[DLL] unresolved ordinal import ");
          kputs(dll);
          kputs(" #");
          kputs_dec(ord);
          kputs("\n");
          return PE_EIMPORT;
        }
      } else {
        UINT32 fn_rva = (UINT32)(entry & 0x7FFFFFFFULL);

        if (pe_cstr(&t->space, base + fn_rva + 2u, func, sizeof(func)) != 0) {
          return PE_EIMPORT;
        }
        addr = pe_resolve_import_va(t, dll, func, 0u, 0, parent_dir, depth);
        if (addr == 0u) {
          kputs("[DLL] unresolved import ");
          kputs(dll);
          kputs("!");
          kputs(func);
          kputs("\n");
          return PE_EIMPORT;
        }
      }
      if (pe_write_iat(&t->space, base + iat + i * 8u, addr) != 0) {
        return PE_EIMPORT;
      }
      total++;
    }
    off += 20u;
    desc_count++;
  }
  return (int)total;
}

/* Delay import descriptors are 32 bytes. Old-style descriptors store VAs;
 * modern linkers set bit 0 of Attributes and store RVAs. Both forms resolve
 * eagerly here, writing the IAT and the module-handle field. */
static int pe_delay_imports_dll(task_t *t, const pe_info_t *info, UINT64 base,
                                const char *self_path, int depth) {
  UINT32 rva = info->dir_rva[PE_DIR_DELAY];
  UINT32 size = info->dir_size[PE_DIR_DELAY];
  UINT32 off = 0u;
  UINT32 total = 0u;
  UINT32 n = 0u;
  vm_space_t *sp = &t->space;
  char   parent_dir[PE_DLL_PATH_MAX];

  if (rva == 0u || size < 32u) {
    return 0;
  }
  pe_dir_of(self_path, parent_dir, sizeof(parent_dir));
  while (off + 32u <= size && n < PE_DLL_MAX_DELAY) {
    UINT8  d[32];
    UINT32 attrs;
    UINT32 name_rva;
    UINT32 iat;
    UINT32 int_rva;
    UINT32 mh_rva;
    char   dll[PE_IMPORT_NAME_MAX];
    UINT32 i;

    if (pe_read(sp, base + rva + off, d, 32u) != 0) {
      return PE_EIMPORT;
    }
    attrs = rd32(d);
    name_rva = rd32(d + 4);
    mh_rva = rd32(d + 8);
    iat = rd32(d + 12);
    int_rva = rd32(d + 16);
    if (attrs == 0u && name_rva == 0u && iat == 0u && int_rva == 0u) {
      return (int)total;
    }
    if ((attrs & 1u) == 0u) {
      /* VA based: subtract the image's preferred base to get RVAs. */
      if (info->image_base == 0u || name_rva < (UINT32)info->image_base ||
          iat < (UINT32)info->image_base || int_rva < (UINT32)info->image_base) {
        return PE_EIMPORT;
      }
      name_rva -= (UINT32)info->image_base;
      iat -= (UINT32)info->image_base;
      int_rva -= (UINT32)info->image_base;
      if (mh_rva >= (UINT32)info->image_base) {
        mh_rva -= (UINT32)info->image_base;
      }
    }
    if (name_rva == 0u || iat == 0u ||
        pe_cstr(sp, base + name_rva, dll, sizeof(dll)) != 0) {
      return PE_EIMPORT;
    }
    if (mh_rva != 0u) {
      UINT64 h = win32_builtin_dll(dll)
                   ? 0x5E000001ULL
                   : pe_dll_load_internal(t, dll, NULL, parent_dir, depth + 1);
      if (h != 0u) {
        (void)pe_write_iat(sp, base + mh_rva, h);
      }
    }
    for (i = 0u; i < PE_MAX_IMPORTS; i++) {
      UINT64 entry = 0u;
      char   func[PE_IMPORT_NAME_MAX];
      UINT64 addr;

      if (pe_read(sp, base + int_rva + i * 8u, &entry, 8u) != 0) {
        return PE_EIMPORT;
      }
      if (entry == 0u) {
        break;
      }
      if (total >= PE_MAX_IMPORTS) {
        return PE_EIMPORT;
      }
      if ((entry & 0x8000000000000000ULL) != 0u) {
        UINT32 ord = (UINT32)(entry & 0xFFFFULL);

        addr = pe_resolve_import_va(t, dll, NULL, ord, 1, parent_dir, depth);
      } else {
        UINT32 fn_rva = (UINT32)(entry & 0x7FFFFFFFULL);

        if (pe_cstr(sp, base + fn_rva + 2u, func, sizeof(func)) != 0) {
          return PE_EIMPORT;
        }
        addr = pe_resolve_import_va(t, dll, func, 0u, 0, parent_dir, depth);
      }
      if (addr == 0u) {
        kputs("[DLL] unresolved delay import in ");
        kputs(dll);
        kputs("\n");
        return PE_EIMPORT;
      }
      if (pe_write_iat(sp, base + iat + i * 8u, addr) != 0) {
        return PE_EIMPORT;
      }
      total++;
    }
    off += 32u;
    n++;
  }
  return (int)total;
}

static UINT64 pe_dll_get_proc_internal(task_t *t, UINT64 base,
                                       const char *name, UINT32 ordinal,
                                       int by_ordinal, int depth) {
  pe_mod_t *m;
  pe_fetch_t fetch;
  pe_space_ctx_t ctx;
  pe_export_result_t res;
  int rc;

  if (t == NULL || depth > 16) {
    return 0u;
  }
  m = pe_mod_find_base(t->pid, base);
  if (m == NULL || m->export_rva == 0u) {
    return 0u;
  }
  ctx.sp = &t->space;
  fetch.ctx = &ctx;
  fetch.read = pe_space_fetch;
  fetch.base = m->base;
  rc = pe_export_find(&fetch, m->export_rva, m->export_size, name, ordinal,
                      by_ordinal, &res);
  if (rc == PE_EXPORT_OK) {
    return m->base + (UINT64)res.rva;
  }
  if (rc == PE_EXPORT_FORWARDED) {
    char   fwd[PE_EXPORT_FORWARD_MAX];
    char   dll[PE_DLL_NAME_MAX];
    char   func[PE_IMPORT_NAME_MAX];
    UINT32 i = 0u;
    UINT32 j = 0u;
    UINT32 dot = 0u;
    char   parent_dir[PE_DLL_PATH_MAX];
    UINT64 h;

    pe_copy_text(fwd, sizeof(fwd), res.forwarder);
    while (fwd[i] != '\0' && fwd[i] != '.') {
      i++;
    }
    if (fwd[i] != '.') {
      return 0u;
    }
    dot = i;
    for (j = 0u; j < dot && j + 1u < sizeof(dll); j++) {
      dll[j] = fwd[j];
    }
    dll[j] = '\0';
    i = dot + 1u;
    j = 0u;
    while (fwd[i] != '\0' && j + 1u < sizeof(func)) {
      func[j++] = fwd[i++];
    }
    func[j] = '\0';
    pe_dir_of(m->path, parent_dir, sizeof(parent_dir));
    if (win32_builtin_dll(dll)) {
      int api;

      if (func[0] == '#') {
        return 0u;
      }
      api = win32_api_lookup(dll, func);
      if (api < 0) {
        return 0u;
      }
      {
        int ok = 1;
        UINT64 va = pe_thunk_for(t, (UINT32)api, &ok);

        return ok ? va : 0u;
      }
    }
    h = pe_dll_load_internal(t, dll, NULL, parent_dir, depth + 1);
    if (h == 0u) {
      return 0u;
    }
    if (func[0] == '#') {
      UINT32 ord = 0u;
      UINT32 k = 1u;

      while (func[k] >= '0' && func[k] <= '9') {
        ord = ord * 10u + (UINT32)(func[k] - '0');
        k++;
      }
      return pe_dll_get_proc_internal(t, h, NULL, ord, 1, depth + 1);
    }
    return pe_dll_get_proc_internal(t, h, func, 0u, 0, depth + 1);
  }
  return 0u;
}

static UINT64 pe_dll_load_internal(task_t *t, const char *requested,
                                   const char *logical_hint,
                                   const char *parent_dir, int depth) {
  char   resolved[PE_DLL_PATH_MAX];
  char   logical[PE_DLL_NAME_MAX];
  char   name[PE_DLL_NAME_MAX];
  UINT8 *img = NULL;
  UINT32 img_size = 0u;
  pe_info_t info;
  UINT64 base;
  pe_mod_t *m;
  UINT32 i;
  int rc;

  if (t == NULL || requested == NULL || requested[0] == '\0' ||
      (UINT32)depth > PE_DLL_MAX_DEPTH || t->abi != TASK_ABI_WIN32) {
    return 0u;
  }
  pe_dll_basename(requested, name, sizeof(name));
  if (logical_hint != NULL && logical_hint[0] != '\0') {
    pe_dll_basename(logical_hint, name, sizeof(name));
  }
  if (name[0] == '\0' || win32_builtin_dll(name)) {
    return 0u;
  }
  m = pe_mod_find_name(t->pid, name);
  if (m != NULL) {
    m->refcount++;
    return m->base;
  }
  if (pe_dll_resolve_path(requested, parent_dir, resolved, sizeof(resolved),
                          logical, sizeof(logical)) != 0) {
    kputs("[DLL] not found: ");
    kputs(requested);
    kputs("\n");
    return 0u;
  }
  img = pe_vfs_read_file(resolved, &img_size, resolved, sizeof(resolved));
  if (img == NULL) {
    kputs("[DLL] cannot read: ");
    kputs(resolved);
    kputs("\n");
    return 0u;
  }
  rc = pe_validate_ex(img, img_size, &info, 1);
  if (rc != 0) {
    char d[96];

    d[0] = '\0';
    (void)pe_describe(img, img_size, d, sizeof(d));
    kputs("[DLL] rejected ");
    kputs(logical);
    kputs(": ");
    kputs(d);
    kputs("\n");
    kfree(img);
    return 0u;
  }
  base = pe_dll_pick_base(t->pid, &info);
  if (base == 0u) {
    kputs("[DLL] no load address for ");
    kputs(logical);
    kputs("\n");
    kfree(img);
    return 0u;
  }
  for (i = 0u; i < PE_DLL_MAX_MODULES; i++) {
    if (!g_mods[i].used) {
      m = &g_mods[i];
      break;
    }
    m = NULL;
  }
  if (m == NULL) {
    kputs("[DLL] module table full\n");
    kfree(img);
    return 0u;
  }
  memset(m, 0, sizeof(*m));
  rc = pe_dll_map_image(t, &info, base, img);
  if (rc != 0) {
    kputs("[DLL] mapping failed for ");
    kputs(logical);
    kputs("\n");
    kfree(img);
    return 0u;
  }
  kfree(img);
  img = NULL;
  if (base != info.image_base) {
    if (info.dir_rva[PE_DIR_RELOC] == 0u ||
        info.dir_size[PE_DIR_RELOC] < 8u) {
      kputs("[DLL] no relocations in ");
      kputs(logical);
      kputs("\n");
      return 0u;
    }
    rc = pe_relocate(&t->space, &info, base);
    if (rc != 0) {
      kputs("[DLL] relocation failed for ");
      kputs(logical);
      kputs("\n");
      return 0u;
    }
  }
  m->used = 1u;
  m->ready = 0u;
  m->owner = t->pid;
  m->base = base;
  m->size = info.size_of_image;
  m->refcount = 1u;
  m->export_rva = info.dir_rva[PE_DIR_EXPORT];
  m->export_size = info.dir_size[PE_DIR_EXPORT];
  pe_copy_text(m->name, sizeof(m->name), logical);
  pe_copy_text(m->path, sizeof(m->path), resolved);

  rc = pe_imports_dll(t, &info, base, resolved, depth);
  if (rc >= 0) {
    rc = pe_delay_imports_dll(t, &info, base, resolved, depth);
  }
  if (rc < 0) {
    kputs("[DLL] import resolution failed for ");
    kputs(logical);
    kputs("\n");
    memset(m, 0, sizeof(*m));
    return 0u;
  }
  m->ready = 1u;
  kputs("[DLL] ");
  kputs(logical);
  kputs(": base ");
  kputs_hex(base);
  kputs(", size ");
  kputs_hex(info.size_of_image);
  kputs(", imports ");
  kputs_hex((UINT64)(UINT32)rc);
  kputs("\n");
  return base;
}

UINT64 pe_dll_load(struct task *t, const char *path, const char *logical_name) {
  if (t == NULL || path == NULL) {
    return 0u;
  }
  return pe_dll_load_internal((task_t *)t, path, logical_name, NULL, 0);
}

UINT64 pe_dll_get_proc(struct task *t, UINT64 base, const char *name,
                       UINT32 ordinal, int by_ordinal) {
  return pe_dll_get_proc_internal((task_t *)t, base, name, ordinal,
                                  by_ordinal, 0);
}

int pe_dll_release(struct task *t, UINT64 base) {
  pe_mod_t *m;

  if (t == NULL) {
    return 0;
  }
  m = pe_mod_find_base(t->pid, base);
  if (m == NULL) {
    return 0;
  }
  if (m->refcount > 0u) {
    m->refcount--;
  }
  return 1;
}

UINT64 pe_dll_get_module(struct task *t, const char *name) {
  char base_name[PE_DLL_NAME_MAX];
  pe_mod_t *m;

  if (t == NULL || name == NULL) {
    return 0u;
  }
  pe_dll_basename(name, base_name, sizeof(base_name));
  m = pe_mod_find_name(t->pid, base_name);
  return m != NULL ? m->base : 0u;
}

int pe_dll_get_path(struct task *t, UINT64 base, char *out, UINT32 cap) {
  pe_mod_t *m;

  if (t == NULL || out == NULL || cap == 0u) {
    return -1;
  }
  m = pe_mod_find_base(t->pid, base);
  if (m == NULL) {
    return -1;
  }
  pe_copy_text(out, cap, m->path);
  return 0;
}

void pe_dll_owner_exit(UINT64 pid) {
  UINT32 i;

  for (i = 0u; i < PE_DLL_MAX_MODULES; i++) {
    if (g_mods[i].used && g_mods[i].owner == pid) {
      memset(&g_mods[i], 0, sizeof(g_mods[i]));
    }
  }
}

int pe_dll_is_module(UINT64 base) {
  UINT32 i;

  for (i = 0u; i < PE_DLL_MAX_MODULES; i++) {
    if (g_mods[i].used && g_mods[i].base == base) {
      return 1;
    }
  }
  return 0;
}


/* ---- entry point -------------------------------------------------------- */

/* The trampoline a returning novus_win32_main lands on: take RAX as the exit
 * code and end the process through SYS_EXIT, which the Win32 ABI allows. */
static const UINT8 g_trampoline[] = {
    0x48, 0x89, 0xC7,             /* mov %rax, %rdi */
    0xB8, 0x3C, 0x00, 0x00, 0x00, /* mov $60, %eax  (SYS_EXIT) */
    0x0F, 0x05,                   /* syscall */
    0xF4,                         /* hlt, if syscall ever returns */
};

/* Two pages of thread information at WIN32_TEB_VA, filled the way a Win32
 * program expects to find it: %fs:0x30 points at itself, the client id
 * lives at %fs:0x40, the stack bounds at %fs:0x08/0x10, and the 64 inline
 * TLS slots at %fs:0x1480 - the array TlsAlloc() hands out and that a
 * compiler's thread-local storage reads directly. Without it any program
 * that touches %fs reads a null page; the TEB is also what makes the
 * scheduler's MSR_FS_BASE switch meaningful. */
static int pe_teb(vm_space_t *sp, UINT32 pid, UINT32 tid) {
  UINT64 self = WIN32_TEB_VA;
  UINT64 stack_base = WIN32_STACK_TOP;
  UINT64 stack_limit = WIN32_STACK_TOP - WIN32_STACK_MIN;
  UINT64 id64 = pid;

  if (pe_map(sp, WIN32_TEB_VA, WIN32_TEB_PAGES, NULL, 0u,
             VM_PROT_WRITE | VM_PROT_USER) != 0) {
    return -1;
  }
  if (pe_write(sp, WIN32_TEB_VA + WIN32_TEB_SELF_OFF, &self, 8u) != 0 ||
      pe_write(sp, WIN32_TEB_VA + 0x08u, &stack_base, 8u) != 0 ||
      pe_write(sp, WIN32_TEB_VA + 0x10u, &stack_limit, 8u) != 0 ||
      pe_write(sp, WIN32_TEB_VA + WIN32_TEB_PID_OFF, &id64, 8u) != 0) {
    return -1;
  }
  id64 = tid;
  return pe_write(sp, WIN32_TEB_VA + WIN32_TEB_TID_OFF, &id64, 8u);
}

/* ---- module TLS (IMAGE_TLS_DIRECTORY64) -------------------------------- */

/* A statically linked C++ runtime keeps per-thread state (unwind globals,
 * errno-like variables) in module TLS. Windows describes it with a 40-byte
 * directory whose fields are VAs. pe_relocate() already added the load delta
 * to them (the linker puts the directory's own pointers in the .reloc table),
 * so the values read here are addresses in the loaded image.
 *
 *   +0  start of raw template     +8  end of raw template
 *   +16 VA of DWORD TLS index     +24 VA of callback array (0 = none)
 *   +32 zero-fill byte count      +36 characteristics
 *
 * The Win32 layer reserves TEB TLS slot 0 for the image (its TlsAlloc never
 * returns 0), and compiler-emitted thread-local accesses read
 * %fs:[WIN32_TEB_TLS_OFF + index*8]. We copy the raw template to a fresh
 * page, point slot 0 at it, and publish index 0 through the module's index
 * variable. Callbacks are accepted but not invoked: no sample registers one,
 * and driving ring-3 callbacks from the loader is a separate mechanism. */
static int pe_tls(vm_space_t *sp, const pe_info_t *info, UINT64 base) {
  UINT8 d[PE_TLS_DIR_SIZE];
  UINT64 start, end, index_va, callbacks;
  UINT32 zero_fill;
  UINT64 raw_size, total, off;
  UINT32 pages;
  UINT64 tls_va = WIN32_TLS_DATA_VA;
  UINT32 index = 0u;

  if (info->dir_rva[PE_DIR_TLS] == 0u) {
    return 0; /* no module TLS: the legacy path is unchanged */
  }
  if (info->dir_size[PE_DIR_TLS] < PE_TLS_DIR_SIZE ||
      pe_read(sp, base + info->dir_rva[PE_DIR_TLS], d, PE_TLS_DIR_SIZE) != 0) {
    return PE_ETLS;
  }
  start = rd64(d);
  end = rd64(d + 8);
  index_va = rd64(d + 16);
  callbacks = rd64(d + 24);
  zero_fill = rd32(d + 32);

  /* The template must lie inside the mapped image in ascending order. */
  if (end < start || start < base ||
      end > base + info->size_of_image) {
    return PE_ETLS;
  }
  /* The index variable must be a writable DWORD inside the image. */
  if (index_va < base || index_va + 4u > base + info->size_of_image) {
    return PE_ETLS;
  }
  /* A callback array, when present, must at least hold its terminator. */
  if (callbacks != 0u &&
      (callbacks < base || callbacks + 8u > base + info->size_of_image)) {
    return PE_ETLS;
  }

  raw_size = end - start;
  total = raw_size + (UINT64)zero_fill;
  if (total < raw_size) {
    return PE_ETLS; /* overflow */
  }
  if (total == 0u) {
    total = 8u; /* keep slot 0 a valid, non-null pointer */
  }
  pages = (UINT32)((total + 4095u) / 4096u);
  if (pages > PE_TLS_MAX_PAGES) {
    return PE_ETLS;
  }
  if (pe_map(sp, tls_va, pages, NULL, 0u,
             VM_PROT_WRITE | VM_PROT_USER) != 0) {
    return PE_ENOMEM;
  }
  /* Copy the raw template page-safe through the loaded image. Zero fill is
   * already present: pe_map() handed us cleared pages. */
  for (off = 0u; off < raw_size; ) {
    UINT8 chunk[256];
    UINT64 n = raw_size - off;

    if (n > sizeof(chunk)) {
      n = sizeof(chunk);
    }
    if (pe_read(sp, start + off, chunk, (UINT32)n) != 0 ||
        pe_write(sp, tls_va + off, chunk, (UINT32)n) != 0) {
      return PE_ETLS;
    }
    off += n;
  }
  /* Publish the reserved index and point TEB slot 0 at the template. */
  if (pe_write(sp, index_va, &index, 4u) != 0 ||
      pe_write(sp, WIN32_TEB_VA + WIN32_TEB_TLS_OFF, &tls_va, 8u) != 0) {
    return PE_ETLS;
  }
  return 0;
}

int pe_load(const char *name, const UINT8 *img, UINT32 size) {
  pe_info_t info;
  vm_space_t sp;
  UINT64 base;
  UINT32 entry;
  UINT32 pages;
  int imports;
  int rc;
  task_t *t;
  char argv[240];
  UINT32 n;

  rc = pe_validate(img, size, &info);
  if (rc != 0) {
    char d[96];

    /* The rejection line names what the image actually is, so "PE32 i386
     * console EXE, subsystem 5.1 (Windows XP)" is distinguishable from a
     * truncated file at a glance. */
    d[0] = '\0';
    (void)pe_describe(img, size, d, sizeof(d));
    kputs("[PE] ");
    kputs(name);
    kputs(": rejected (");
    kputs_hex((UINT64)(INT64)rc);
    kputs(") ");
    kputs(d);
    kputs(rc == PE_E32 ? " - 32-bit needs the WOW executor, not built\n"
                       : "\n");
    return rc;
  }
  /* An image with no relocation data can only run where it was linked, so
   * it is mapped there instead - the same rule Windows applies, and the
   * reason such an image fails there when its preferred base is taken. The
   * base has to stay clear of the TEB and everything above it. */
  base = WIN32_IMAGE_BASE;
  if (info.dir_rva[PE_DIR_RELOC] == 0u || info.dir_size[PE_DIR_RELOC] < 8u) {
    if ((info.image_base & 0xFFFu) != 0u || info.image_base >= WIN32_TEB_VA ||
        info.image_base + (UINT64)info.size_of_image > WIN32_TEB_VA) {
      kputs("[PE] ");
      kputs(name);
      kputs(": no relocations and no room at its preferred base\n");
      return PE_ERELOC;
    }
    base = info.image_base;
  }
  if (vm_space_create(&sp) != 0) {
    return PE_ENOMEM;
  }

  /* Headers, one page at a time. */
  pages = align_up(info.size_of_headers, 4096u) / 4096u;
  if (pe_map(&sp, base, pages, img, info.size_of_headers,
             VM_PROT_WRITE | VM_PROT_USER) != 0) {
    vm_space_free(&sp);
    return PE_ENOMEM;
  }
  /* Sections: raw bytes, zero fill beyond them, NX except for code. */
  {
    UINT32 i;

    for (i = 0; i < info.num_sections; i++) {
      const pe_sec_t *sec = &info.sec[i];
      UINT32 prot = VM_PROT_WRITE | VM_PROT_USER;

      if (sec->map_size == 0u) {
        continue;
      }
      if ((sec->chars & PE_SCN_EXEC) != 0u) {
        prot |= VM_PROT_EXEC;
      }
      if (pe_map(&sp, base + (UINT64)sec->va,
                 sec->map_size / 4096u, img + sec->raw_ptr,
                 sec->raw_size, prot) != 0) {
        vm_space_free(&sp);
        return PE_ENOMEM;
      }
    }
  }

  /* Eight pages of thunks, one dispatch-stub page, one CRT data page, one
   * page of command line, two pages of TEB. */
  if (pe_map(&sp, WIN32_THUNK_VA, WIN32_THUNK_PAGES, NULL, 0u,
             VM_PROT_WRITE | VM_PROT_USER | VM_PROT_EXEC) != 0 ||
      pe_map(&sp, WIN32_DATA_VA, 1u, NULL, 0u,
             VM_PROT_WRITE | VM_PROT_USER) != 0 ||
      pe_map(&sp, WIN32_ARGV_VA, 1u, NULL, 0u,
             VM_PROT_WRITE | VM_PROT_USER) != 0) {
    vm_space_free(&sp);
    return PE_ENOMEM;
  }
  n = 0;
  argv[n++] = '"';
  while (n < sizeof(argv) - 3u && name[n - 1u] != '\0' &&
         n - 1u < 200u) {
    argv[n] = name[n - 1u];
    n++;
  }
  argv[n++] = '"';
  argv[n] = '\0';
  if (pe_write(&sp, WIN32_ARGV_VA, argv, n + 1u) != 0) {
    vm_space_free(&sp);
    return PE_EFORMAT;
  }
  {
    UINT64 cmd_va = WIN32_ARGV_VA;
    UINT64 argv_arr = WIN32_ARGV_VA + 0x100ULL;
    UINT64 env_arr = WIN32_ARGV_VA + 0x200ULL;
    UINT64 zero = 0u;
    UINT32 one = 1u;

    if (pe_write(&sp, argv_arr, &cmd_va, 8u) != 0 ||
        pe_write(&sp, argv_arr + 8u, &zero, 8u) != 0 ||
        pe_write(&sp, env_arr, &zero, 8u) != 0 ||
        pe_write(&sp, WIN32_DATA_VA + WIN32_DATA_INITENV_OFF, &env_arr,
                 8u) != 0 ||
        pe_write(&sp, WIN32_DATA_VA + WIN32_DATA_ARGV_OFF, &argv_arr,
                 8u) != 0 ||
        pe_write(&sp, WIN32_DATA_VA + WIN32_DATA_ARGC_OFF, &one, 4u) != 0) {
      vm_space_free(&sp);
      return PE_EFORMAT;
    }
  }

  /* 64 KiB user stack and the return slot at its top. */
  pages = WIN32_STACK_MIN / 4096u;
  if (pe_map(&sp, WIN32_STACK_TOP - WIN32_STACK_MIN, pages, NULL, 0u,
             VM_PROT_WRITE | VM_PROT_USER) != 0 ||
      pe_map(&sp, WIN32_TRAMPOLINE, 1u, g_trampoline, sizeof(g_trampoline),
             VM_PROT_WRITE | VM_PROT_USER | VM_PROT_EXEC) != 0) {
    vm_space_free(&sp);
    return PE_ENOMEM;
  }
  {
    UINT64 top_phys = vm_translate(&sp, WIN32_STACK_TOP - 8u);

    if (top_phys == 0) {
      vm_space_free(&sp);
      return PE_ENOMEM;
    }
    /* Not `top - 8` by arithmetic: the stack pages need not be physically
     * contiguous with the trampoline page. */
    *(UINT64 *)phys_to_virt(top_phys) = WIN32_TRAMPOLINE;
  }

  rc = pe_relocate(&sp, &info, base);
  if (rc != 0) {
    vm_space_free(&sp);
    kputs("[PE] ");
    kputs(name);
    kputs(": relocation failed\n");
    return rc;
  }
  imports = pe_imports(&sp, &info, base);
  if (imports < 0) {
    vm_space_free(&sp);
    return imports;
  }

  entry = base + info.entry_rva;
  t = prog_spawn_user(name, &sp, entry, WIN32_STACK_TOP - 8u,
                      TASK_ABI_WIN32, 0u, 0u);
  if (t == NULL) {
    vm_space_free(&sp);
    return PE_ENOMEM;
  }
  t->win32_image_base = base;
  /* Disk-DLL imports are bound now that the task (and its address space
   * owner) exists. Builtin imports are harmless to resolve a second time;
   * on-disk DLLs are mapped into this task on first reference. */
  rc = pe_imports_dll(t, &info, base, name, 0);
  if (rc >= 0) {
    rc = pe_delay_imports_dll(t, &info, base, name, 0);
  }
  if (rc < 0) {
    (void)sched_kill(t->pid);
    kputs("[PE] ");
    kputs(name);
    kputs(": import resolution failed\n");
    return rc;
  }
  imports = rc;
  /* Process id is known only now (the scheduler assigns it), so the TEB is
   * filled here rather than before the task exists. */
  if (pe_teb(&t->space, (UINT32)t->pid, (UINT32)t->pid) == 0) {
    t->teb_va = WIN32_TEB_VA;
  } else {
    kputs("[PE] ");
    kputs(name);
    kputs(": TEB not mapped, TlsAlloc will fail\n");
  }

  /* Module TLS goes after the TEB: it writes slot 0 of that same page. A
   * malformed TLS directory must not leave a half-started task behind. */
  rc = pe_tls(&t->space, &info, base);
  if (rc != 0) {
    /* The space now belongs to the task; sched_kill leaves reaping to the
     * scheduler sweep, so it frees the page tables exactly once. */
    (void)sched_kill(t->pid);
    kputs("[PE] ");
    kputs(name);
    kputs(": TLS setup failed\n");
    return rc;
  }

  kputs("[PE] ");
  kputs(name);
  kputs(": ");
  kputs_hex(info.num_sections);
  kputs(" sections, base ");
  kputs_hex(base);
  kputs(", entry ");
  kputs_hex(entry);
  kputs(", imports ");
  kputs_hex((UINT64)(UINT32)imports);
  kputs("\n");
  return 0;
}

int pe_exec_path(const char *name, const char *path) {
  UINT8 *img;
  UINT32 size = 0u;
  char   resolved[PE_DLL_PATH_MAX];
  pe_probe_t probe;
  int    rc;

  if (path == NULL || name == NULL) {
    return PE_ENOTPE;
  }
  img = pe_vfs_read_file(path, &size, resolved, sizeof(resolved));
  if (img == NULL) {
    kputs("[PE] no such image: ");
    kputs(path);
    kputs("\n");
    return PE_ENOTPE;
  }
  rc = pe_probe(img, size, &probe);
  if (rc != 0) {
    kfree(img);
    return rc;
  }
  if (probe.bits == 32 && probe.machine == PE_MACHINE_I386) {
    kfree(img);
    return pe32_load_path(name, resolved);
  }
  if (probe.bits != 64 || probe.machine != PE_MACHINE_AMD64) {
    kfree(img);
    return PE_EMACHINE;
  }
  rc = pe_load(name, img, size);
  kfree(img);
  return rc;
}

int pe_selftest(void) {
  static UINT8 bad_sig[0x100];
  static UINT8 bad_machine[0x100];
  int rc = 0;

  memset(bad_sig, 0, sizeof(bad_sig));
  bad_sig[0] = 0x4D; /* M */
  bad_sig[1] = 0x5A; /* Z */
  *(UINT32 *)(void *)(bad_sig + 0x3C) = 0x40u; /* e_lfanew, signature absent */

  memcpy(bad_machine, bad_sig, sizeof(bad_sig));
  *(UINT32 *)(void *)(bad_machine + 0x40) = PE_NT_SIG;
  *(UINT16 *)(void *)(bad_machine + 0x44) = 0x014Cu; /* i386 */

  if (pe_load("selftest-nope.exe", bad_sig, sizeof(bad_sig)) >= 0) {
    rc = -1;
  }
  if (pe_load("selftest-i386.exe", bad_machine, sizeof(bad_machine)) >= 0) {
    rc = -1;
  }
  if (rc == 0) {
    kputs("[PE] selftest PASS\n");
  } else {
    kputs("[PE] selftest FAIL\n");
  }
  return rc;
}
