/* Host-side check for "rename over an existing file".
 *
 * Replacing a file the POSIX way - write the new copy under a temporary
 * name, then rename it over the real one - is how every updater commits a
 * file. The old backend removed the destination's directory entry and
 * stopped there: the victim inode kept its data blocks marked "in use" with
 * no name left pointing at them, so the allocator could never hand them out
 * again. On an 8 MiB system volume that means every update eats the size of
 * the file it replaced, and a few dozen updates leave the volume full of
 * blocks nothing can name.
 *
 * The same run also checks the two failure paths that used to burn an inode
 * (and, for mkdir, the new directory's first block) when the volume was full:
 * an aborted transaction rolls back staged block images, not bitmap bits.
 */
#include <stdio.h>
#include <stdlib.h>
#include "novusfs.h"

#define BLOCKS 4096u
#define BIG_BYTES (128u * 1024u) /* 32 blocks: past the direct-only ceiling */
#define SRC_BYTES (40u * 1024u)  /* 10 blocks */
#define CHUNK NOVUSFS_BLOCK_SIZE /* what novu's replace_file hands the FS */
#define DIR_SLOTS_PER_BLOCK (NOVUSFS_BLOCK_SIZE / NOVUSFS_DIRENT_SIZE)

static UINT8 medium[BLOCKS][NOVUSFS_BLOCK_SIZE];
static UINT8 big[BIG_BYTES];
static UINT8 src[SRC_BYTES];
static novusfs_fs_t fs;
static UINT32 g_root_blocks0; /* root directory blocks right after format */
static UINT32 checks, failures;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { (void)s; }
void kputs_hex(UINT64 v) { (void)v; }
void *kmalloc(UINT64 size) { return malloc((size_t)size); }
void kfree(void *p) { free(p); }

/* `count` is a SECTOR count, `sector` a sector offset: the block span is
 * ceil(count / sectors_per_block). Adding `count` to a block index (the old
 * form) rejected every access to the last sectors_per_block-1 blocks, so no
 * host run could ever reach the end of the fake disk - which is exactly where
 * a full volume spends its time. */
static int stub_range_ok(UINT64 sector, UINTN count) {
  UINT64 first, span;

  if (count == 0u || sector % NOVUSFS_SECTORS_PER_BLOCK != 0) {
    return 0;
  }
  first = sector / NOVUSFS_SECTORS_PER_BLOCK;
  span = ((UINT64)count + NOVUSFS_SECTORS_PER_BLOCK - 1u) /
         NOVUSFS_SECTORS_PER_BLOCK;
  return first + span <= BLOCKS;
}

int blkdev_read(blkdev_t *d, UINT64 sector, UINTN count, void *buf) {
  UINT64 block = sector / NOVUSFS_SECTORS_PER_BLOCK;

  (void)d;
  if (!stub_range_ok(sector, count)) {
    return -1;
  }
  memcpy(buf, medium[block], NOVUSFS_BLOCK_SIZE);
  return 0;
}

int blkdev_write(blkdev_t *d, UINT64 sector, UINTN count, const void *buf) {
  UINT64 block = sector / NOVUSFS_SECTORS_PER_BLOCK;

  (void)d;
  if (!stub_range_ok(sector, count)) {
    return -1;
  }
  memcpy(medium[block], buf, NOVUSFS_BLOCK_SIZE);
  return 0;
}

UINT32 novus_rs_crc32(UINT32 seed, const UINT8 *buf, UINT64 len) {
  UINT32 crc = ~seed;
  while (len-- != 0) {
    UINT32 bit;
    crc ^= *buf++;
    for (bit = 0; bit < 8u; bit++) {
      crc = (crc >> 1u) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
  }
  return ~crc;
}

VOID novus_rs_bitmap_set(UINT8 *bitmap, UINT64 idx) {
  bitmap[idx / 8u] |= (UINT8)(1u << (idx % 8u));
}

INT64 novus_rs_bitmap_find_first_clear_run(const UINT8 *bitmap, UINT64 bits,
                                           UINT64 run_len) {
  for (UINT64 i = 0; i + run_len <= bits; i++) {
    UINT64 j = 0;
    while (j < run_len &&
           ((bitmap[(i + j) / 8u] >> ((i + j) % 8u)) & 1u) == 0u) {
      j++;
    }
    if (j == run_len) {
      return (INT64)i;
    }
  }
  return -1;
}

VOID novus_rs_sha256(const UINT8 *data, UINT64 len, UINT8 *out) {
  (void)data;
  (void)len;
  memset(out, 0, NOVUS_SHA256_LEN);
}

blkdev_t *blkdev_ramdisk_init(UINT64 bytes) {
  (void)bytes;
  return NULL;
}

static void fill(UINT8 *buf, UINT32 len, UINT32 seed) {
  for (UINT32 i = 0; i < len; i++) {
    buf[i] = (UINT8)((i * 7u + seed) & 0xFFu);
  }
}

static UINT64 blocks_of(UINT32 bytes) {
  return ((UINT64)bytes + NOVUSFS_BLOCK_SIZE - 1u) / NOVUSFS_BLOCK_SIZE;
}

static int put_at(UINT32 ino, UINT32 at, const UINT8 *buf, UINT32 len) {
  UINT32 off = 0;

  while (off < len) {
    UINT32 n = len - off > CHUNK ? CHUNK : len - off;

    if (novusfs_write(&fs, ino, at + off, buf + off, n) != (INT64)n) {
      return -1;
    }
    off += n;
  }
  return 0;
}

/* The bitmap has to hold exactly what the named files use; anything else is
 * a leak (free too small) or a double free (free too large). */
static void expect_free(UINT64 free0, const UINT32 *inos, UINT32 n, int line) {
  UINT64 used = 0;
  novusfs_inode_t root;

  for (UINT32 i = 0; i < n; i++) {
    novusfs_inode_t in;

    if (inos[i] != 0u && novusfs_inode_read(&fs, inos[i], &in) == 0) {
      used += in.blocks;
    }
  }
  /* The root directory array was already allocated when free0 was taken:
   * only the blocks it gained since then count against free0. */
  if (novusfs_inode_read(&fs, NOVUSFS_ROOT_INO, &root) == 0) {
    used += (UINT64)root.blocks - g_root_blocks0;
  }
  checks++;
  if (novusfs_balloc_free_count(&fs) != free0 - used) {
    fprintf(stderr, "FAIL line %d: free=%llu, free0-used=%llu (used=%llu)\n",
            line, (unsigned long long)novusfs_balloc_free_count(&fs),
            (unsigned long long)(free0 - used), (unsigned long long)used);
    failures++;
  }
}

static void expect_content(UINT32 ino, const UINT8 *want, UINT32 len,
                           int line) {
  UINT8 *got = malloc(len != 0u ? len : 1u);
  novusfs_inode_t in;

  checks++;
  if (got == NULL || novusfs_inode_read(&fs, ino, &in) != 0 || in.size != len ||
      novusfs_read(&fs, ino, 0, got, len) != (INT64)len ||
      memcmp(got, want, len) != 0) {
    fprintf(stderr, "FAIL line %d: content/size mismatch\n", line);
    failures++;
  }
  free(got);
}

static UINT32 count_free_inodes(void) {
  novusfs_inode_t in;
  UINT32 n = 0;

  for (UINT32 i = 1; i < fs.sb.inode_count; i++) {
    if (novusfs_inode_read(&fs, i, &in) != 0) {
      return 0xFFFFFFFFu;
    }
    if (in.mode == NOVUSFS_IFREE) {
      n++;
    }
  }
  return n;
}

/* Make a fresh file of `len` bytes at the root, seeded so two files of the
 * same size still differ. */
static UINT32 make_file(const char *name, UINT32 len, UINT32 seed,
                        UINT8 *payload) {
  UINT32 ino = novusfs_creat(&fs, NOVUSFS_ROOT_INO, name);

  if (ino == 0u) {
    return 0u;
  }
  if (len != 0u && put_at(ino, 0u, payload, len) != 0) {
    return 0u;
  }
  (void)seed;
  return ino;
}

/* Iteration payload for the drift loop: 1 block, different every round. */
static UINT8 loopbuf[NOVUSFS_BLOCK_SIZE];

static int check_loop_content(UINT32 ino, UINT32 seed, int line) {
  UINT8 got[NOVUSFS_BLOCK_SIZE];

  fill(loopbuf, NOVUSFS_BLOCK_SIZE, seed);
  checks++;
  if (novusfs_read(&fs, ino, 0, got, NOVUSFS_BLOCK_SIZE) !=
          (INT64)NOVUSFS_BLOCK_SIZE ||
      memcmp(got, loopbuf, NOVUSFS_BLOCK_SIZE) != 0) {
    fprintf(stderr, "FAIL line %d: drift loop content, round seed %u\n", line,
            seed);
    failures++;
  }
  return 0;
}

int main(void) {
  blkdev_t dev = {
    .name = "rename-test", .sector_count = BLOCKS * NOVUSFS_SECTORS_PER_BLOCK,
    .block_size = BLKDEV_SECTOR_SIZE,
  };
  UINT32 victim_ino, src_ino, dir_ino, hog_ino;
  UINT64 free0, free_name, free_after_rename;
  UINT32 new_ino;
  novusfs_inode_t in;

  fill(big, BIG_BYTES, 3u);
  fill(src, SRC_BYTES, 11u);
  CHECK(novusfs_format(&fs, &dev) == 0);
  /* format() leaves the volume mounted; mount() refuses a live session so
   * the scratch buffers of the first one cannot be dropped on the floor. */
  novusfs_unmount(&fs);
  CHECK(novusfs_mount(&fs, &dev) == 0);
  free0 = novusfs_balloc_free_count(&fs);
  CHECK(free0 != 0u);
  {
    novusfs_inode_t root;

    CHECK(novusfs_inode_read(&fs, NOVUSFS_ROOT_INO, &root) == 0);
    g_root_blocks0 = root.blocks;
  }

  /* --- 1. rename over an existing file returns its blocks --------------- */
  victim_ino = make_file("old.bin", BIG_BYTES, 0u, big);
  src_ino = make_file("src.bin", SRC_BYTES, 0u, src);
  hog_ino = novusfs_creat(&fs, NOVUSFS_ROOT_INO, "hog.bin"); /* filled later */
  CHECK(victim_ino != 0u && src_ino != 0u && victim_ino != src_ino);
  CHECK(hog_ino != 0u);
  expect_content(victim_ino, big, BIG_BYTES, __LINE__);
  expect_content(src_ino, src, SRC_BYTES, __LINE__);

  free_name = novusfs_balloc_free_count(&fs);
  CHECK(free_name < free0);
  CHECK(novusfs_rename(&fs, NOVUSFS_ROOT_INO, "src.bin", NOVUSFS_ROOT_INO,
                       "old.bin") == 0);
  free_after_rename = novusfs_balloc_free_count(&fs);

  /* The name now resolves to the source inode, with the source's contents. */
  CHECK(novusfs_dir_lookup(&fs, NOVUSFS_ROOT_INO, "old.bin") == src_ino);
  CHECK(novusfs_dir_lookup(&fs, NOVUSFS_ROOT_INO, "src.bin") == 0u);
  expect_content(src_ino, src, SRC_BYTES, __LINE__);

  /* The victim inode is free and every block it held came back. */
  CHECK(novusfs_inode_read(&fs, victim_ino, &in) == 0);
  CHECK(in.mode == NOVUSFS_IFREE);
  {
    UINT32 live[2] = {src_ino, hog_ino};

    expect_free(free0, live, 2u, __LINE__);
  }
  CHECK(free_after_rename > free_name);
  CHECK(free_after_rename - free_name >= blocks_of(BIG_BYTES) - 1u);

  /* --- 2. renaming a name onto itself is a no-op ------------------------ */
  {
    UINT64 before = novusfs_balloc_free_count(&fs);

    CHECK(novusfs_rename(&fs, NOVUSFS_ROOT_INO, "old.bin", NOVUSFS_ROOT_INO,
                         "old.bin") == 0);
    CHECK(novusfs_balloc_free_count(&fs) == before);
    CHECK(novusfs_dir_lookup(&fs, NOVUSFS_ROOT_INO, "old.bin") == src_ino);
    expect_content(src_ino, src, SRC_BYTES, __LINE__);
  }

  /* --- 3. a directory is never overwritten ------------------------------ */
  dir_ino = novusfs_mkdir(&fs, NOVUSFS_ROOT_INO, "sub");
  CHECK(dir_ino != 0u);
  {
    UINT32 keep = novusfs_dir_lookup(&fs, NOVUSFS_ROOT_INO, "sub");

    CHECK(novusfs_rename(&fs, NOVUSFS_ROOT_INO, "old.bin", NOVUSFS_ROOT_INO,
                         "sub") != 0);
    CHECK(novusfs_dir_lookup(&fs, NOVUSFS_ROOT_INO, "sub") == keep);
    CHECK(novusfs_dir_lookup(&fs, NOVUSFS_ROOT_INO, "old.bin") == src_ino);
    expect_content(src_ino, src, SRC_BYTES, __LINE__);
    CHECK(novusfs_inode_read(&fs, dir_ino, &in) == 0);
    CHECK(in.mode == NOVUSFS_IDIR && in.nlinks == 2u);
  }

  /* --- 4. atomic replace in a loop must not drift ----------------------- */
  /* One fixed name, created once: the root directory array must not grow in
   * the middle of the loop, or the extra block would look like a leak. */
  {
    UINT8 payload[NOVUSFS_BLOCK_SIZE];

    fill(payload, sizeof(payload), 100u);
    new_ino = make_file("tmp00", sizeof(payload), 0u, payload);
    CHECK(new_ino != 0u);
    CHECK(novusfs_rename(&fs, NOVUSFS_ROOT_INO, "tmp00", NOVUSFS_ROOT_INO,
                         "old.bin") == 0);
    src_ino = new_ino;
  }
  for (UINT32 round = 1u; round < 30u; round++) {
    UINT8 payload[NOVUSFS_BLOCK_SIZE];

    fill(payload, sizeof(payload), 100u + round);
    new_ino = make_file("tmp00", sizeof(payload), 0u, payload);
    CHECK(new_ino != 0u);
    CHECK(novusfs_rename(&fs, NOVUSFS_ROOT_INO, "tmp00", NOVUSFS_ROOT_INO,
                         "old.bin") == 0);
    /* One 1-block file in "old.bin": exactly one block may be taken. */
    {
      UINT32 live[3] = {new_ino, hog_ino, dir_ino};

      src_ino = new_ino;
      expect_free(free0, live, 3u, __LINE__);
    }
    CHECK(novusfs_dir_lookup(&fs, NOVUSFS_ROOT_INO, "tmp00") == 0u);
    check_loop_content(src_ino, 100u + round, __LINE__);
  }
  /* The highest inode the loop ever used did not grow without bound. */
  CHECK(count_free_inodes() > fs.sb.inode_count / 2u);

  /* --- 4b. moving a directory ------------------------------------------- */
  /* rename() used to move the entry and stop there: the moved directory kept
   * ".." pointing at the parent it left, and both parents kept the link count
   * they had before the move. Nothing visible until someone moves a directory
   * - then ".." from inside it walks into the other tree. A directory moved
   * into its own subtree was accepted too, which makes ".." point at itself. */
  {
    UINT32 inner, sub2, moved;
    novusfs_inode_t root_before, root_after, sub2_after, moved_in;
    UINT32 sub_links_before;

    inner = novusfs_mkdir(&fs, dir_ino, "inner");      /* /sub/inner */
    sub2 = novusfs_mkdir(&fs, NOVUSFS_ROOT_INO, "sub2");
    CHECK(inner != 0u && sub2 != 0u);
    CHECK(novusfs_dir_lookup(&fs, inner, "..") == dir_ino);
    /* Both counts as they stand before the move: the root counts /sub2 as
     * well, and /sub counts the child that was just made inside it. */
    CHECK(novusfs_inode_read(&fs, NOVUSFS_ROOT_INO, &root_before) == 0);
    CHECK(novusfs_inode_read(&fs, dir_ino, &moved_in) == 0);
    sub_links_before = moved_in.nlinks;

    /* Into itself, and into its own descendant: both refused, nothing moved. */
    CHECK(novusfs_rename(&fs, NOVUSFS_ROOT_INO, "sub", dir_ino, "self") != 0);
    CHECK(novusfs_rename(&fs, NOVUSFS_ROOT_INO, "sub", inner, "sub") != 0);
    CHECK(novusfs_rename(&fs, NOVUSFS_ROOT_INO, "sub", inner, "deeper") != 0);
    CHECK(novusfs_dir_lookup(&fs, NOVUSFS_ROOT_INO, "sub") == dir_ino);
    CHECK(novusfs_dir_lookup(&fs, dir_ino, "self") == 0u);
    CHECK(novusfs_dir_lookup(&fs, inner, "deeper") == 0u);
    CHECK(novusfs_dir_lookup(&fs, inner, "..") == dir_ino);

    /* Across parents: the entry moves, ".." follows it, both counts move. */
    CHECK(novusfs_rename(&fs, NOVUSFS_ROOT_INO, "sub", sub2, "moved") == 0);
    moved = novusfs_dir_lookup(&fs, sub2, "moved");
    CHECK(moved == dir_ino);
    CHECK(novusfs_dir_lookup(&fs, NOVUSFS_ROOT_INO, "sub") == 0u);
    CHECK(novusfs_dir_lookup(&fs, moved, "..") == sub2);
    CHECK(novusfs_dir_lookup(&fs, moved, ".") == moved);
    CHECK(novusfs_dir_lookup(&fs, sub2, "..") == NOVUSFS_ROOT_INO);
    /* The child travelled with it and still climbs to its own parent. */
    CHECK(novusfs_dir_lookup(&fs, moved, "inner") == inner);
    CHECK(novusfs_dir_lookup(&fs, inner, "..") == moved);
    CHECK(novusfs_inode_read(&fs, NOVUSFS_ROOT_INO, &root_after) == 0);
    CHECK(novusfs_inode_read(&fs, sub2, &sub2_after) == 0);
    CHECK(root_after.nlinks + 1u == root_before.nlinks);
    CHECK(sub2_after.nlinks == 3u); /* "." plus the directory that arrived */
    CHECK(novusfs_inode_read(&fs, moved, &moved_in) == 0);
    CHECK(moved_in.nlinks == sub_links_before);
  }

  /* --- 5. remount: the bitmap on disk is the one that was in memory ------ */
  {
    UINT64 free_before_remount = novusfs_balloc_free_count(&fs);

    novusfs_unmount(&fs);
    CHECK(novusfs_mount(&fs, &dev) == 0);
    CHECK(novusfs_balloc_free_count(&fs) == free_before_remount);
  }
  /* The replaced file survived the remount with the last round's bytes. */
  CHECK(novusfs_dir_lookup(&fs, NOVUSFS_ROOT_INO, "old.bin") == src_ino);
  check_loop_content(src_ino, 100u + 29u, __LINE__);
  /* So did the moved directory's "..": it was written as a normal WAL record,
   * so a reload must find the new parent, not the one it left. */
  {
    UINT32 sub2 = novusfs_dir_lookup(&fs, NOVUSFS_ROOT_INO, "sub2");
    UINT32 moved = sub2 != 0u ? novusfs_dir_lookup(&fs, sub2, "moved") : 0u;

    CHECK(sub2 != 0u && moved != 0u);
    CHECK(novusfs_dir_lookup(&fs, moved, "..") == sub2);
    CHECK(novusfs_dir_lookup(&fs, NOVUSFS_ROOT_INO, "sub") == 0u);
  }

  /* --- 6. a full volume must not burn an inode -------------------------- */
  {
    UINT32 fill_ino2 = novusfs_mkdir(&fs, NOVUSFS_ROOT_INO, "d");
    UINT32 free_ino_before, free_ino_after, free_blocks_before;
    UINT32 off = 0;

    CHECK(fill_ino2 != 0u);
    /* Fill /d's entry array to exactly one block: the next add in it needs a
     * new block, which is what a full volume cannot give. */
    for (UINT32 i = 0u; i < DIR_SLOTS_PER_BLOCK - 2u; i++) {
      char name[8];

      name[0] = 'f';
      name[1] = (char)('0' + (i / 10u));
      name[2] = (char)('0' + (i % 10u));
      name[3] = '\0';
      CHECK(novusfs_creat(&fs, fill_ino2, name) != 0u);
    }
    /* Drain the data area through the file created earlier. Each call is one
     * block, so the loop stops exactly when the allocator runs dry. */
    while (novusfs_write(&fs, hog_ino, off, big, NOVUSFS_BLOCK_SIZE) ==
           (INT64)NOVUSFS_BLOCK_SIZE) {
      off += NOVUSFS_BLOCK_SIZE;
      if (off > BLOCKS * NOVUSFS_BLOCK_SIZE) {
        break;
      }
    }
    free_blocks_before = (UINT32)novusfs_balloc_free_count(&fs);
    CHECK(free_blocks_before == 0u);

    free_ino_before = count_free_inodes();
    CHECK(free_ino_before != 0xFFFFFFFFu);
    /* mkdir needs a block for "." and ".."; creat in /d needs a block to
     * grow the array. Both must fail and give their inode back. */
    CHECK(novusfs_mkdir(&fs, NOVUSFS_ROOT_INO, "nope") == 0u);
    CHECK(novusfs_creat(&fs, fill_ino2, "nope2") == 0u);
    free_ino_after = count_free_inodes();
    CHECK(free_ino_after == free_ino_before);
    CHECK(novusfs_balloc_free_count(&fs) == free_blocks_before);
    /* Nothing half-created is visible either. */
    CHECK(novusfs_dir_lookup(&fs, NOVUSFS_ROOT_INO, "nope") == 0u);
    CHECK(novusfs_dir_lookup(&fs, fill_ino2, "nope2") == 0u);

    /* Free the drain, recover the space, and the freed area must be usable
     * again: the aborted attempts left no bitmap bits behind. */
    CHECK(novusfs_unlink(&fs, NOVUSFS_ROOT_INO, "hog.bin") == 0);
    {
      UINT64 free_after_unlink = novusfs_balloc_free_count(&fs);
      UINT64 back_to;
      UINT8 *chunk = malloc(SRC_BYTES);
      UINT32 again;

      CHECK(free_after_unlink > 0u);
      CHECK(chunk != NULL);
      fill(chunk, SRC_BYTES, 77u);
      again = novusfs_creat(&fs, NOVUSFS_ROOT_INO, "after.bin");
      CHECK(again != 0u);
      CHECK(put_at(again, 0u, chunk, SRC_BYTES) == 0);
      expect_content(again, chunk, SRC_BYTES, __LINE__);
      CHECK(novusfs_unlink(&fs, NOVUSFS_ROOT_INO, "after.bin") == 0);
      back_to = novusfs_balloc_free_count(&fs);
      CHECK(back_to == free_after_unlink);
      free(chunk);
    }
  }

  novusfs_unmount(&fs);

  printf("[RENAME-TEST] %u checks, %u failures, rename freed %llu blocks, "
         "free0=%llu of %u\n",
         checks, failures,
         (unsigned long long)(free_after_rename - free_name),
         (unsigned long long)free0, (unsigned)BLOCKS);
  return failures != 0;
}
