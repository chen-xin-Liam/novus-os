#include <stdio.h>
#include <stdlib.h>
#include "novusfs.h"

#define BLOCKS 192u
#define WAL_START 2u
#define HOME 80u
#define RING_BYTES (NOVUSFS_WAL_BLOCKS * NOVUSFS_BLOCK_SIZE)
static UINT8 medium[BLOCKS][NOVUSFS_BLOCK_SIZE];
static UINT8 scratch[NOVUSFS_BLOCK_SIZE], blkbuf[NOVUSFS_BLOCK_SIZE];
static UINT8 walbuf[WAL_HDR_SIZE + WAL_MAX_PAYLOAD];
static UINT8 crcbuf[WAL_CRC_PREFIX + WAL_MAX_PAYLOAD];
static novusfs_fs_t fs;
static blkdev_t dev;
static UINT32 reads, writes, home_writes, checks, failures, cases;
static int fail_block;

#define CHECK(c) do { \
  checks++; \
  if (!(c)) { \
    fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); \
    failures++; \
  } \
} while (0)

void kputs(const char *s) { (void)s; }
/* wal.c prints recovery diagnostics with kputs_hex(); without this stub the
 * script did not even link ("undefined reference to kputs_hex"), so this
 * recovery case had never actually run. */
void kputs_hex(UINT64 v) { (void)v; }

/* novusfs_wal_commit() stages the allocation bitmap through these; this case only
 * replays hand-built rings, so they are no-ops here. */
int novusfs_bmap_commit(novusfs_fs_t *fs, UINT64 txid) { (void)fs; (void)txid; return 0; }
int novusfs_bmap_sync(novusfs_fs_t *fs) { (void)fs; return 0; }
void novusfs_bmap_invalidate(novusfs_fs_t *fs) { (void)fs; }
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

int novusfs_read_block(novusfs_fs_t *f, UINT64 block, void *buf) {
  reads++;
  if (f != &fs || block >= BLOCKS) {
    return -1;
  }
  memcpy(buf, medium[block], NOVUSFS_BLOCK_SIZE);
  return 0;
}

int novusfs_write_block(novusfs_fs_t *f, UINT64 block, const void *buf) {
  writes++;
  if (f != &fs || block >= BLOCKS ||
      (fail_block >= 0 && block == (UINT64)fail_block)) {
    return -1;
  }
  if (block >= HOME) {
    home_writes++;
  }
  memcpy(medium[block], buf, NOVUSFS_BLOCK_SIZE);
  return 0;
}

static int fail_checkpoint;
static UINT64 persisted_tail;
int novusfs_super_flush(novusfs_fs_t *f) {
  if (f != &fs || fail_checkpoint) return -1;
  persisted_tail = f->sb.wal_tail_ptr;
  return 0;
}
void novusfs_merkle_invalidate(novusfs_fs_t *f) { f->sb.merkle_valid = 0; }

static void fixture(UINT64 start) {
  memset(medium, 0, sizeof(medium));
  memset(&fs, 0, sizeof(fs));
  fs.dev = &dev;
  fs.mounted = 1;
  fs.sb.total_blocks = BLOCKS;
  fs.sb.wal_start = WAL_START;
  fs.sb.wal_blocks = NOVUSFS_WAL_BLOCKS;
  fs.sb.free_bmap_start = HOME;
  fs.sb.wal_write_ptr = fs.sb.wal_tail_ptr = start;
  fs.wal_bytes = RING_BYTES;
  fs.next_txid = 1u;
  fs.scratch = scratch;
  fs.blkbuf = blkbuf;
  fs.walbuf = walbuf;
  fs.crcbuf = crcbuf;
  reads = writes = home_writes = 0;
  fail_block = -1;
  fail_checkpoint = 0;
  persisted_tail = start;
  cases++;
}

/* Build raw on-disk fixtures independently of the public writer. */
static void ring_byte(UINT64 off, UINT8 byte) {
  off %= RING_BYTES;
  medium[WAL_START + off / NOVUSFS_BLOCK_SIZE][off % NOVUSFS_BLOCK_SIZE] = byte;
}

static void raw(UINT64 txid, UINT32 type, UINT64 block, UINT32 len, UINT8 byte) {
  wal_entry_t e;
  UINT8 data[WAL_HDR_SIZE + WAL_MAX_PAYLOAD];
  UINT8 crc[WAL_CRC_PREFIX + WAL_MAX_PAYLOAD];
  UINT64 i, size = novusfs_wal_entry_size(len);
  CHECK(len <= WAL_MAX_PAYLOAD && novusfs_wal_used_bytes(&fs) + size < RING_BYTES);
  memset(&e, 0, sizeof(e));
  e.magic = WAL_ENTRY_MAGIC;
  e.txid = txid;
  e.type = type;
  e.block_no = block;
  e.data_len = len;
  memcpy(crc, &e, WAL_CRC_PREFIX);
  memset(crc + WAL_CRC_PREFIX, byte, len);
  e.checksum = novus_rs_crc32(0, crc, WAL_CRC_PREFIX + len);
  memset(data, 0, size);
  memcpy(data, &e, WAL_HDR_SIZE);
  memset(data + WAL_HDR_SIZE, byte, len);
  for (i = 0; i < size; i++) {
    ring_byte(fs.sb.wal_write_ptr + i, data[i]);
  }
  fs.sb.wal_write_ptr = (fs.sb.wal_write_ptr + size) % RING_BYTES;
}

static void data(UINT64 txid, UINT64 block, UINT32 len, UINT8 byte) {
  raw(txid, NOVUSFS_TX_DATA, block, len, byte);
}
static void commit(UINT64 txid) { raw(txid, NOVUSFS_TX_COMMIT, 0, 0, 0); }
static void corrupt_expect(void) {
  CHECK(novusfs_wal_recover(&fs) == 0u);
  CHECK(fs.wal_corrupt && home_writes == 0u);
  CHECK(novusfs_wal_begin(&fs) == 0u);
}

int main(void) {
  UINT32 i;
  UINT64 txid, off;
  UINT8 payload[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  fixture(0u);
  for (i = 1u; i <= 65u; i++) {
    commit(i);
  }
  data(999u, HOME, NOVUSFS_BLOCK_SIZE, 0xCC);
  CHECK(novusfs_wal_recover(&fs) == 0u);
  CHECK(home_writes == 0u && medium[HOME][0] == 0u);
  CHECK(fs.next_txid == 1000u && !fs.wal_corrupt);

  fixture(0u);
  for (i = 1u; i <= 70u; i++) {
    data(i, HOME, 8u, (UINT8)i);
    commit(i);
  }
  data(71u, HOME, 8u, 0xCC);
  CHECK(novusfs_wal_recover(&fs) == 70u && home_writes == 70u);
  CHECK(medium[HOME][0] == 70u && medium[HOME][8] == 0u);
  CHECK(fs.next_txid == 72u && !fs.wal_corrupt);

  CHECK(novusfs_wal_used_bytes(&fs) == 0u);
  CHECK(novusfs_wal_recover(&fs) == 0u && home_writes == 70u);

  fixture(0);
  data(5, HOME, 8, 0x5a); commit(5);
  fail_checkpoint = 1;
  CHECK(novusfs_wal_recover(&fs) == 1 && fs.wal_corrupt);
  CHECK(persisted_tail == 0 && fs.sb.wal_tail_ptr == 0);
  fail_checkpoint = 0;
  fs.wal_corrupt = 0;
  fs.sb.wal_tail_ptr = persisted_tail;
  CHECK(novusfs_wal_recover(&fs) == 1 && home_writes == 2);
  CHECK(persisted_tail == fs.sb.wal_write_ptr);
  fs.sb.wal_tail_ptr = persisted_tail;
  CHECK(novusfs_wal_recover(&fs) == 0 && home_writes == 2);

  fixture(RING_BYTES - 16u);
  data(10u, HOME, NOVUSFS_BLOCK_SIZE, 0x31);
  data(10u, HOME + 1u, 9u, 0x32);
  commit(10u);
  data(11u, HOME, 8u, 0x33);
  data(12u, HOME + 2u, 16u, 0x34);
  commit(12u);
  CHECK(novusfs_wal_verify(&fs) == 6u);
  CHECK(novusfs_wal_recover(&fs) == 3u && home_writes == 3u);
  CHECK(medium[HOME][0] == 0x31 && medium[HOME][4095] == 0x31);
  CHECK(medium[HOME + 1u][8] == 0x32 && medium[HOME + 1u][9] == 0u);
  CHECK(medium[HOME + 2u][15] == 0x34 && medium[HOME + 2u][16] == 0u);
  CHECK(fs.next_txid == 13u);

  fixture(0u);
  data(1u, HOME, 8u, 0x11); commit(1u);
  data(2u, HOME, 8u, 0x22); commit(2u);
  data(1u, HOME, 8u, 0x99); /* legacy reused ID without a new commit */
  CHECK(novusfs_wal_recover(&fs) == 2u && medium[HOME][0] == 0x22);
  CHECK(fs.next_txid == 3u);

  fixture(0u);
  data(3u, HOME, 8u, 0xAA); commit(3u);
  off = fs.sb.wal_write_ptr;
  data(4u, HOME + 1u, 8u, 0xBB);
  ring_byte(off + WAL_HDR_SIZE, 0u); /* checksum mismatch */
  corrupt_expect();
  CHECK(medium[HOME][0] == 0u);

  fixture(0u); data(1u, WAL_START, 8u, 1u); commit(1u); corrupt_expect();
  fixture(0u); data(1u, BLOCKS, 8u, 1u); commit(1u); corrupt_expect();
  fixture(0u); raw(1u, 99u, HOME, 8u, 1u); corrupt_expect();
  fixture(0u); raw(1u, NOVUSFS_TX_COMMIT, 0, 8u, 1u); corrupt_expect();
  fixture(0u); raw(1u, NOVUSFS_TX_COMMIT, HOME, 0, 0); corrupt_expect();
  fixture(0u); commit(0u); corrupt_expect();
  fixture(0u); commit(~0ull); corrupt_expect();
  fixture(0u); data(1u, HOME, 8u, 1u); fs.sb.wal_write_ptr -= 8u; corrupt_expect();

  fixture(0u); data(1u, HOME, 8u, 1u); commit(1u);
  fail_block = HOME; corrupt_expect();

  fixture(0u);
  data(7u, HOME, 8u, 1u); commit(7u);
  data(8u, HOME, 8u, 2u);
  CHECK(novusfs_wal_recover(&fs) == 1u);
  txid = novusfs_wal_begin(&fs);
  CHECK(txid == 9u && novusfs_wal_begin(&fs) == 0u);
  CHECK(novusfs_wal_log_block(&fs, txid + 1u, HOME, payload, sizeof(payload)) != 0);
  CHECK(novusfs_wal_log_block(&fs, txid, WAL_START, payload, sizeof(payload)) != 0);
  CHECK(novusfs_wal_commit(&fs, txid + 1u) != 0);
  CHECK(novusfs_wal_log_block(&fs, txid, HOME, payload, sizeof(payload)) == 0);
  CHECK(novusfs_wal_commit(&fs, txid) == 0);
  CHECK(memcmp(medium[HOME], payload, sizeof(payload)) == 0);
  CHECK(novusfs_wal_begin(&fs) == 10u);
  novusfs_wal_abort(&fs, 10u);
  CHECK(novusfs_wal_begin(&fs) == 11u);

  /* A straight-through write lands on a home block that a committed
   * transaction had already redone.  A commit now checkpoints the ring - the
   * tail moves up to the write pointer in the same superblock flush that
   * persists the redo - so once it returns there is nothing left for a mount
   * to replay, and the direct write below survives even though the writer
   * never retired anything. */
  fixture(0u);
  {
    UINT64 tx = novusfs_wal_begin(&fs);
    UINT32 before;

    CHECK(tx == 1u);
    memset(payload, 0xA5, sizeof(payload));
    CHECK(novusfs_wal_log_block(&fs, tx, HOME, payload, sizeof(payload)) == 0);
    CHECK(novusfs_wal_commit(&fs, tx) == 0);
    CHECK(medium[HOME][0] == 0xA5);
    CHECK(novusfs_wal_used_bytes(&fs) == 0u);   /* the commit retired its records */

    /* A writer that still calls novusfs_wal_retire() keeps working. */
    CHECK(novusfs_wal_retire(&fs) == 0);
    CHECK(novusfs_wal_used_bytes(&fs) == 0u);
    CHECK(novusfs_wal_retire(&fs) == 0); /* already empty: harmless */

    memset(medium[HOME], 0x5A, NOVUSFS_BLOCK_SIZE); /* the direct write */
    before = home_writes;
    fs.wal_corrupt = 0;
    CHECK(novusfs_wal_recover(&fs) == 0u && home_writes == before);
    CHECK(medium[HOME][0] == 0x5A);
    CHECK(novusfs_wal_begin(&fs) == 2u);
  }

  /* Retiring under an open transaction would drop its redo; the writer has
   * to fail instead of retiring. */
  fixture(0u);
  {
    UINT64 tx = novusfs_wal_begin(&fs);

    CHECK(tx == 1u);
    CHECK(novusfs_wal_log_block(&fs, tx, HOME, payload, sizeof(payload)) == 0);
    CHECK(novusfs_wal_retire(&fs) != 0);
    CHECK(novusfs_wal_commit(&fs, tx) == 0);
    CHECK(medium[HOME][0] == 0xA5);
  }

  printf("[WAL-RECOVERY-TEST] %u cases, %u checks, %u failures\n",
         cases, checks, failures);
  return failures != 0;
}
