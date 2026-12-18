/* Persistent rollback on the installed NovusFS root. The second backup
 * bank preserves the last completed update while its successor applies. */
#include "novu_apply.h"
#include "novu_manifest.h"
#include "novu_verify.h"
#include "heap.h"
#include "vfs.h"
#include "vfs_mount.h"
#include <stddef.h>

#define NOVU_BACKUP_MAX (1024u * 1024u)
#define STATE_MAGIC 0x3153524eu /* NRS1 */
#define BANK_MAGIC  0x3142524eu /* NRB1 */
#define NO_BANK 0u
#define ABSENT_FILE 0xffffffffu
#define STATE_PATH "/.novusfs/update-state"

static const char *const g_banks[] = {
    NULL, "/.novusfs/update-0", "/.novusfs/update-1"
};

typedef struct {
    UINT32 magic;
    UINT8 active;
    UINT8 pending;
    UINT8 reserved[2];
} rollback_state_t;

typedef struct {
    UINT32 offset;
    UINT32 size;
    char path[128];
} backup_record_t;

typedef struct {
    UINT32 magic;
    UINT32 crc;
    UINT32 bytes;
    UINT32 count;
    UINT8 uuid[8];
    backup_record_t files[NOVU_QUEUE_MAX];
    UINT8 data[];
} backup_t;

static int writable_root(const vfs_fs_t *fs) {
    return fs != NULL && fs->kind == VFS_KIND_NOVUSFS &&
           fs->ctx != NULL && fs->persistent && !fs->readonly;
}

static int valid_path(const char *path, UINT32 len) {
    static const char reserved[] = "/.novusfs/update-";
    UINT32 begin = 1;
    if (len < 2u || path[0] != '/' ||
        (len >= sizeof(reserved) - 1u &&
         memcmp(path, reserved, sizeof(reserved) - 1u) == 0)) return 0;
    for (UINT32 i = 1; i <= len; i++) {
        if (i == len || path[i] == '/') {
            UINT32 n = i - begin;
            if (n == 0u || n > VFS_NAME_MAX ||
                (path[begin] == '.' &&
                 (n == 1u || (n == 2u && path[begin + 1u] == '.')))) return 0;
            begin = i + 1u;
        } else if ((UINT8)path[i] < 32u || path[i] == '\\') {
            return 0;
        }
    }
    return 1;
}

static int read_state(vfs_fs_t *fs, rollback_state_t *state) {
    UINT32 ino = vfs_lookup_path(fs, STATE_PATH);
    UINT64 size;
    UINT16 mode;

    *state = (rollback_state_t){.magic = STATE_MAGIC};
    if (!ino) return 0;
    if (fs->stat(fs, ino, &size, &mode) != 0 || mode != VFS_MODE_FILE)
        return -1;
    if (size == 0u) return 0; /* First creation can precede its WAL write. */
    if (size != sizeof(*state) ||
        fs->read(fs, ino, 0, state, sizeof(*state)) != sizeof(*state) ||
        state->magic != STATE_MAGIC || state->active > 2 || state->pending > 2 ||
        (state->pending != NO_BANK && state->pending == state->active))
        return -1;
    return 0;
}

static int store_state(vfs_fs_t *fs, const rollback_state_t *state) {
    return vfs_write_file(fs, STATE_PATH, state, sizeof(*state));
}

static UINT32 file_for_write(vfs_fs_t *fs, const char *path) {
    char name[VFS_NAME_MAX + 1u];
    UINT32 dir = fs->root;
    const char *p = path + 1;

    while (*p) {
        UINT32 n = 0;
        UINT32 ino;
        UINT16 mode = 0;

        while (*p && *p != '/' && n < VFS_NAME_MAX) name[n++] = *p++;
        if (*p && *p != '/') return 0;
        name[n] = 0;
        ino = fs->lookup(fs, dir, name);
        if (*p == 0) {
            if (!ino) return fs->creat(fs, dir, name);
            return fs->stat(fs, ino, NULL, &mode) == 0 && mode == VFS_MODE_FILE
                       ? ino : 0;
        }
        if (!ino) ino = fs->mkdir(fs, dir, name);
        if (!ino || fs->stat(fs, ino, NULL, &mode) != 0 || mode != VFS_MODE_DIR)
            return 0;
        dir = ino;
        p++;
    }
    return 0;
}

static int replace_file(vfs_fs_t *fs, const char *path, const UINT8 *data,
                        UINT32 len) {
    UINT32 ino = file_for_write(fs, path);
    UINT32 off = 0;

    if (!ino) return -1;
    while (len - off > NOVUSFS_BLOCK_SIZE) {
        if (fs->write(fs, ino, off, data + off, NOVUSFS_BLOCK_SIZE) !=
            NOVUSFS_BLOCK_SIZE) return -1;
        off += NOVUSFS_BLOCK_SIZE;
    }
    return novusfs_replace_tail(fs->ctx, ino, off, data + off, len - off) ==
           (INT64)(len - off) ? 0 : -1;
}

static int remove_file(vfs_fs_t *fs, const char *path) {
    UINT32 ino = vfs_lookup_path(fs, path);
    UINT16 mode = 0;
    if (!ino) return 0;
    if (fs->stat(fs, ino, NULL, &mode) != 0 || mode != VFS_MODE_FILE) return -1;
    return vfs_unlink_path(fs, path);
}

/* One-level undo can only reach the bank named by state.active or
 * state.pending; the third possibility is a copy from two updates ago that
 * nothing reads back. On the 8 MiB system volume a resident backup costs a
 * full megabyte, so an unreachable bank is deleted as soon as the state says
 * so instead of waiting to be overwritten some update later. Returns how
 * many banks were removed, or a negative NOVU_APPLY_* code. */
INT32 novu_apply_release_stale_bank(vfs_fs_t *fs) {
    rollback_state_t state;
    INT32 freed = 0;

    if (!writable_root(fs)) return NOVU_APPLY_EDENY;
    if (read_state(fs, &state) != 0) return NOVU_APPLY_EIO;
    for (UINT8 slot = 1u; slot <= 2u; slot++) {
        if (slot == state.active || slot == state.pending) continue;
        if (vfs_lookup_path(fs, g_banks[slot]) == 0u) continue;
        if (remove_file(fs, g_banks[slot]) != 0) return NOVU_APPLY_EIO;
        freed++;
    }
    return freed;
}

static UINT32 bank_crc(backup_t *backup) {
    UINT32 old = backup->crc;
    UINT32 crc;
    backup->crc = 0;
    crc = novus_rs_crc32(0, (const UINT8 *)backup, sizeof(*backup) + backup->bytes);
    backup->crc = old;
    return crc;
}

static int read_bank(vfs_fs_t *fs, UINT8 slot, backup_t *backup) {
    UINT32 ino = vfs_lookup_path(fs, g_banks[slot]);

    if (!ino || fs->read(fs, ino, 0, backup, sizeof(*backup)) != sizeof(*backup) ||
        backup->magic != BANK_MAGIC || backup->bytes > NOVU_BACKUP_MAX ||
        backup->count == 0u || backup->count > NOVU_QUEUE_MAX) return -1;
    if (backup->bytes != 0u &&
        fs->read(fs, ino, sizeof(*backup), backup->data, backup->bytes) !=
        (INT64)backup->bytes) return -1;
    if (bank_crc(backup) != backup->crc) return -1;
    for (UINT32 i = 0; i < backup->count; i++) {
        backup_record_t *r = &backup->files[i];
        UINT32 len = 0;
        while (len < sizeof(r->path) && r->path[len] != 0) len++;
        if (len == sizeof(r->path) || !valid_path(r->path, len) ||
            (r->size != ABSENT_FILE &&
             (r->offset > backup->bytes || r->size > backup->bytes - r->offset)))
            return -1;
    }
    return 0;
}

static int restore_files(vfs_fs_t *fs, const backup_t *backup) {
    for (UINT32 i = backup->count; i > 0u; i--) {
        const backup_record_t *r = &backup->files[i - 1u];
        int rc = r->size == ABSENT_FILE ? remove_file(fs, r->path) :
                 replace_file(fs, r->path, backup->data + r->offset, r->size);
        if (rc != 0) return -1;
    }
    return 0;
}

static int paths_overlap(const novus_manifest_entry_t *a,
                         const novus_manifest_entry_t *b) {
    UINT32 n = a->dst_len < b->dst_len ? a->dst_len : b->dst_len;
    if (memcmp(a->dst, b->dst, n) != 0) return 0;
    return a->dst_len == b->dst_len ||
           (a->dst_len > n ? a->dst[n] : b->dst[n]) == '/';
}

static INT32 capture(vfs_fs_t *fs, const novus_update_header_t *h,
                     const novus_manifest_entry_t *entries, UINT32 count,
                     backup_t *backup) {
    memset(backup, 0, sizeof(*backup));
    backup->magic = BANK_MAGIC;
    backup->count = count;
    memcpy(backup->uuid, h->patch_uuid_bin, sizeof(backup->uuid));

    for (UINT32 i = 0; i < count; i++) {
        const novus_manifest_entry_t *entry = &entries[i];
        backup_record_t *r = &backup->files[i];
        UINT32 ino;
        UINT64 size;
        UINT16 mode;

        if (!valid_path(entry->dst, entry->dst_len)) return NOVU_APPLY_EMANIFEST;
        for (UINT32 j = 0; j < i; j++)
            if (paths_overlap(entry, &entries[j])) return NOVU_APPLY_EMANIFEST;
        if (entry->op == NOVU_MANIFEST_PUT &&
            (UINT64)entry->off + entry->len > h->data_len) return NOVU_APPLY_EOOB;
        memcpy(r->path, entry->dst, entry->dst_len);
        ino = vfs_lookup_path(fs, r->path);
        if (!ino) {
            r->size = ABSENT_FILE;
            continue;
        }
        if (fs->stat(fs, ino, &size, &mode) != 0) return NOVU_APPLY_EIO;
        if (mode != VFS_MODE_FILE) return NOVU_APPLY_EMANIFEST;
        if (size > NOVU_BACKUP_MAX - backup->bytes) return NOVU_APPLY_EFULL;
        r->size = (UINT32)size;
        r->offset = backup->bytes;
        if (size != 0u && fs->read(fs, ino, 0, backup->data + r->offset, r->size) !=
            (INT64)r->size) return NOVU_APPLY_EIO;
        backup->bytes += r->size;
    }
    backup->crc = bank_crc(backup);
    return NOVU_APPLY_OK;
}

static UINT64 blocks_for(UINT64 bytes) {
    return (bytes + NOVUSFS_BLOCK_SIZE - 1u) / NOVUSFS_BLOCK_SIZE;
}

/* Blocks the manifest still needs on top of the backup bank.
 *
 * Writing the bank first and only then running out of room is the worst order
 * on the 8 MiB system volume: the payload stops half-applied, the undo bank
 * already owns a megabyte, and the restore itself has nowhere to put the old
 * bytes. The old check only asked whether the bank fit, so a payload of up to
 * the package limit went in unchecked.
 *
 * A file that is rewritten keeps the blocks its current copy already holds -
 * replace_file() overwrites in place - so only the growth counts; a path that
 * does not exist yet needs its whole size. Two blocks of slack per entry cover
 * the directory entry, the inode record and a possible extra tail block when
 * the new size is an exact multiple of the block size. */
static void payload_blocks(vfs_fs_t *fs, const novus_manifest_entry_t *entries,
                           UINT32 count, UINT64 *out) {
    UINT64 need = 0u;

    for (UINT32 i = 0u; i < count; i++) {
        UINT64 old = 0u, size, fresh, kept;
        UINT16 mode;
        UINT32 ino;

        if (entries[i].op != NOVU_MANIFEST_PUT) continue;
        ino = vfs_lookup_path(fs, entries[i].dst);
        if (ino != 0u && fs->stat(fs, ino, &size, &mode) == 0 && mode == VFS_MODE_FILE)
            old = size;
        fresh = blocks_for(entries[i].len);
        kept = blocks_for(old);
        need += (fresh > kept ? fresh - kept : 0u) + 2u;
    }
    *out = need;
}

static INT32 apply_manifest(vfs_fs_t *fs, const novus_update_header_t *h,
                            const UINT8 *pkg, backup_t *backup) {
    novus_manifest_entry_t entries[NOVU_QUEUE_MAX];
    rollback_state_t state;
    UINT8 slot;
    INT32 rc;
    INT32 count;

    if (read_state(fs, &state) != 0) return NOVU_APPLY_EIO;
    if (state.pending != NO_BANK) return NOVU_APPLY_EPENDING;
    count = novu_manifest_parse((const char *)(pkg + h->meta_offset), h->meta_len,
                                entries, NOVU_QUEUE_MAX);
    if (count <= 0) return NOVU_APPLY_EMANIFEST;
    rc = capture(fs, h, entries, (UINT32)count, backup);
    if (rc != 0) return rc;

    slot = state.active == 1u ? 2u : 1u;
    /* The slot being written holds the bank of two updates ago: neither undo
     * nor crash recovery can name it any more. Release it before allocating
     * the new one, otherwise the replacement has to fit in the space left
     * beside its own dead predecessor and a tight volume reports ENOSPC in
     * the middle of the write. */
    if (remove_file(fs, g_banks[slot]) != 0) return NOVU_APPLY_EIO;
    /* Both halves of the update have to fit before either is written: the
     * bank, then every byte the manifest still puts into the tree. Asking only
     * about the bank let a full-size payload start on a volume that could not
     * hold it and fail halfway, with the undo bank already resident. */
    UINT64 payload = 0u;
    payload_blocks(fs, entries, (UINT32)count, &payload);
    if (novusfs_balloc_free_count((novusfs_fs_t *)fs->ctx) <
        blocks_for(sizeof(*backup) + backup->bytes) + payload + 8u)
        return NOVU_APPLY_EFULL;
    if (replace_file(fs, g_banks[slot], (const UINT8 *)backup,
                     (UINT32)sizeof(*backup) + backup->bytes) != 0)
        return NOVU_APPLY_EIO;
    state.pending = slot;
    if (store_state(fs, &state) != 0) return NOVU_APPLY_EIO;

    for (INT32 i = 0; i < count; i++) {
        const char *path = backup->files[i].path;
        if (entries[i].op == NOVU_MANIFEST_PUT) {
            rc = replace_file(fs, path, pkg + h->data_offset + entries[i].off,
                              entries[i].len);
        } else {
            rc = remove_file(fs, path);
        }
        if (rc != 0) {
            if (restore_files(fs, backup) != 0) return NOVU_APPLY_EPENDING;
            state.pending = NO_BANK;
            if (store_state(fs, &state) != 0) return NOVU_APPLY_EPENDING;
            /* The cancelled bank is unreachable again: give its blocks back. */
            (void)novu_apply_release_stale_bank(fs);
            (void)novusfs_merkle_build(fs->ctx, NULL);
            return NOVU_APPLY_EIO;
        }
    }
    state.active = slot;
    state.pending = NO_BANK;
    if (store_state(fs, &state) != 0) return NOVU_APPLY_EPENDING;
    /* Undo now reads `slot`, so the previous generation is dead weight. */
    (void)novu_apply_release_stale_bank(fs);
    return novusfs_merkle_build(fs->ctx, NULL) == 0 ? NOVU_APPLY_OK : NOVU_APPLY_EIO;
}

int novu_apply_ready(void) { return writable_root(vfs_root()); }

int novu_apply_active_uuid(const UINT8 uuid[8]) {
    vfs_fs_t *fs = vfs_root();
    rollback_state_t state;
    UINT8 header[offsetof(backup_t, files)];
    UINT32 ino;
    if (!writable_root(fs) || read_state(fs, &state) != 0 || !state.active) return 0;
    ino = vfs_lookup_path(fs, g_banks[state.active]);
    return ino && fs->read(fs, ino, 0, header, sizeof(header)) == (INT64)sizeof(header) &&
           memcmp(header + offsetof(backup_t, uuid), uuid, sizeof(((backup_t *)0)->uuid)) == 0;
}

INT32 novu_apply_buffer(UINT8 *pkg, UINT64 size) {
    vfs_fs_t *root = vfs_root();
    novus_update_header_t h;
    backup_t *backup;
    INT32 rc;

    if (!writable_root(root)) return NOVU_APPLY_EDENY;
    if (pkg == NULL || size < sizeof(h) || size > NOVU_PACKAGE_MAX) return NOVU_APPLY_EOOB;
    if (novu_verify(pkg, size, novu_update_root_pubkey(), NOVU_OS_VERSION, &h) != 0)
        return NOVU_APPLY_EVERIFY;
    backup = kmalloc(sizeof(*backup) + NOVU_BACKUP_MAX);
    if (backup == NULL) return NOVU_APPLY_EFULL;
    rc = apply_manifest(root, &h, pkg, backup);
    kfree(backup);
    return rc;
}

INT32 novu_apply_path(const char *path) {
    vfs_fs_t *root = vfs_root(), *source = NULL;
    novus_update_header_t h;
    UINT64 size;
    UINT16 mode;
    UINT32 ino;
    UINT8 *pkg;
    INT32 rc = NOVU_APPLY_EIO;

    if (!writable_root(root)) return NOVU_APPLY_EDENY;
    ino = vfs_resolve_path(path, &source);
    if (!ino || !source || source->stat(source, ino, &size, &mode) != 0 ||
        mode != VFS_MODE_FILE) return NOVU_APPLY_EIO;
    if (size < sizeof(h) || size > NOVU_PACKAGE_MAX) return NOVU_APPLY_EOOB;
    pkg = kmalloc(size);
    if (pkg == NULL) return NOVU_APPLY_EFULL;
    if (source->read(source, ino, 0, pkg, (UINT32)size) == (INT64)size)
        rc = novu_apply_buffer(pkg, size);
    kfree(pkg);
    /* The carrier has done its work once the manifest is in the tree: every
     * byte it holds is either applied or captured in the backup bank, and the
     * next CHECK would only re-verify the same file. On the 8 MiB system
     * volume a 1 MiB package is an eighth of the disk - leaving it behind is
     * what made a successful update report a volume with no room for the next
     * one. A failed apply keeps the file so the user can retry without
     * downloading it again. */
    if (rc == NOVU_APPLY_OK && source == root) {
        (void)novu_apply_discard_package(root, path);
    }
    return rc;
}

/* Release a carrier that has been applied (or is otherwise dead). Only the
 * system volume is touched: a package staged on removable media belongs to
 * whoever put it there. */
INT32 novu_apply_discard_package(vfs_fs_t *fs, const char *path) {
    if (fs == NULL || path == NULL || !writable_root(fs)) {
        return NOVU_APPLY_EDENY;
    }
    return remove_file(fs, path) == 0 ? NOVU_APPLY_OK : NOVU_APPLY_EIO;
}

INT32 novu_apply_undo_last(const UINT8 uuid[8]) {
    static const UINT8 any_uuid[8] = {0};
    vfs_fs_t *fs = vfs_root();
    rollback_state_t state;
    UINT8 slot;
    backup_t *backup;
    INT32 rc = NOVU_APPLY_EIO;

    if (fs == NULL) return NOVU_APPLY_ENOBACKUP;
    if (read_state(fs, &state) != 0) return NOVU_APPLY_EIO;
    slot = state.pending != NO_BANK ? state.pending : state.active;
    if (slot == NO_BANK) return NOVU_APPLY_ENOBACKUP;
    if (!writable_root(fs)) return NOVU_APPLY_EDENY;
    backup = kmalloc(sizeof(*backup) + NOVU_BACKUP_MAX);
    if (backup == NULL) return NOVU_APPLY_EFULL;
    if (read_bank(fs, slot, backup) == 0) {
        if (memcmp(uuid, any_uuid, sizeof(any_uuid)) != 0 &&
            memcmp(uuid, backup->uuid, sizeof(backup->uuid)) != 0) {
            rc = NOVU_APPLY_EMISMATCH;
        } else if (restore_files(fs, backup) == 0) {
            if (state.pending != NO_BANK) state.pending = NO_BANK;
            else state.active = NO_BANK;
            if (store_state(fs, &state) == 0) {
                /* Nothing is undoable now: both banks are stale. */
                (void)novu_apply_release_stale_bank(fs);
                if (novusfs_merkle_build(fs->ctx, NULL) == 0) rc = NOVU_APPLY_OK;
            }
        }
    }
    kfree(backup);
    return rc;
}
