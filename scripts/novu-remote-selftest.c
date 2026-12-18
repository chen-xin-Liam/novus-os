/* Real index, verifier and transaction with a mocked HTTPS response. */
#define NOVU_REMOTE_TEST
#include "novu-bank-selftest.c"
#include "../security/novu/novu_service.c"
#include <openssl/evp.h>

static const char *index_path, *package_path;
static int damage, failure_status;
static UINT32 pkg_fetches;

void novus_rs_sha256(const UINT8 *buf, UINT64 len, UINT8 *out) {
  if (EVP_Digest(buf, (size_t)len, out, NULL, EVP_sha256(), NULL) != 1) abort();
}

UINT32 novus_rs_ed25519_verify(const UINT8 *sig, const UINT8 *msg, UINT64 len, const UINT8 *pub) {
  EVP_PKEY *key = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, NULL, pub, 32);
  EVP_MD_CTX *ctx = EVP_MD_CTX_new();
  int ok = key && ctx && EVP_DigestVerifyInit(ctx, NULL, NULL, NULL, key) == 1 &&
           EVP_DigestVerify(ctx, sig, 64, msg, len) == 1;
  EVP_MD_CTX_free(ctx);
  EVP_PKEY_free(key);
  return ok;
}

int net_http_ready(void) { return 1; }
int net_tcp_phase(void) { return NET_TCP_IDLE; }
int net_ncsi_status(void) { return NET_NCSI_OK; }
int net_dns_status(void) { return 2; }
int net_dns_resolve(const char *s) { return strcmp(s, NOVU_REPO_HOST); }
UINT32 net_dns_addr(void) { return 1; }
int net_dns_kick(void) { return 0; }
void net_tick(void) {}
UINT64 cpu_uptime_us(void) { return 1; }
int net_host_addr(const char *s, UINT32 *ip) { (void)s; (void)ip; return 0; }
const net_cfg_t *net_cfg(void) { static const net_cfg_t cfg = {.ip = 1}; return &cfg; }

int https_get(UINT32 ip, UINT16 port, const char *host, const char *path,
              UINT64 time, UINT8 *buf, UINT32 cap) {
  (void)time;
  CHECK(ip == 1 && port == 443 && !strcmp(host, NOVU_REPO_HOST));
  int index = !strcmp(path, NOVU_REPO_DIR "/latest.json");
  if (!index) {
    CHECK(!strncmp(path, NOVU_REPO_DIR "/pkg/", sizeof(NOVU_REPO_DIR "/pkg/") - 1));
    CHECK(!strcmp(strrchr(path, 47), strrchr(package_path, 47)));
    pkg_fetches++;
  }
  FILE *f = fopen(index ? index_path : package_path, "rb");
  if (!f) return -1;
  if (fseek(f, 0, SEEK_END) != 0) abort();
  long len = ftell(f);
  rewind(f);
  int h = snprintf((char *)buf, cap, "HTTP/1.1 %s\r\nContent-Length: %ld\r\n\r\n",
                   failure_status ? "404 Not Found" : "200 OK", len);
  if (h < 0 || len < 0 || (UINT64)h + (UINT64)len > cap) abort();
  if (fread(buf + h, 1, len, f) != (size_t)len) abort();
  fclose(f);
  if (!index && (damage == 1 || damage == 3)) {
    buf[h + len - 1] ^= 1;
    if (damage == 3) novus_rs_sha256(buf + h, len, g_remote[0].sha256);
  }
  return h + (int)len - (damage == 2);
}

int main(int argc, char **argv) {
  if (argc != 3) return 2;
  index_path = argv[1];
  package_path = argv[2];
  setup_fs();
  reset(0, 0, 0);
  UINT32 count;
  remote_pkg_t out[NOVU_REMOTE_MAX];
  const char *empty = "{\"updates\":[], \"generated_at\":0, \"version\":1}";
  const char *duplicate = "{\"version\":1,\"version\":1,\"generated_at\":0,\"updates\":[]}";
  CHECK(remote_table((const UINT8 *)empty, strlen(empty), out, &count) == 0 && count == 0);
  CHECK(remote_table((const UINT8 *)duplicate, strlen(duplicate), out, &count) < 0);
  CHECK(remote_table((const UINT8 *)empty, strlen(empty) - 1, out, &count) < 0);
  novu_service_init(0);
  novu_index_init();
  CHECK(novu_release_key_ready());
  failure_status = 1;
  CHECK(svc_fetch_index() < 0 && novu_index_count() == 0);
  failure_status = 0;
  CHECK(svc_fetch_index() == 1 && novu_index_count() == 1 && pkg_fetches == 0);
  UINT8 uuid[8];
  memcpy(uuid, g_remote[0].rec.uuid, sizeof(uuid));
  fs.readonly = 1;
  CHECK(novu_service_install_remote(uuid) == NOVU_APPLY_EDENY && pkg_fetches == 0);
  fs.readonly = 0;
  damage = 2;
  CHECK(novu_service_install_remote(uuid) == NOVU_APPLY_EIO && !find("/release-note.txt"));
  damage = 1;
  CHECK(novu_service_install_remote(uuid) == NOVU_APPLY_EVERIFY && !find("/release-note.txt"));
  damage = 3;
  CHECK(novu_service_install_remote(uuid) == NOVU_APPLY_EVERIFY && !find("/release-note.txt"));
  damage = 0;
  CHECK(svc_fetch_index() == 1);
  CHECK(novu_service_install_remote(uuid) == NOVU_APPLY_OK);
  fake_file_t *note = find("/release-note.txt");
  CHECK(note && note->bytes == 14 && !memcmp(note->data, "signed update\n", 14));
  CHECK(novu_apply_active_uuid(uuid));
  CHECK(svc_fetch_index() == 1 && novu_index_get(0)->state == 3);
  UINT32 requests = pkg_fetches;
  CHECK(novu_service_install_remote(uuid) == 0 && pkg_fetches == requests);
  CHECK(novu_apply_undo_last(uuid) == 0 && !find("/release-note.txt"));
  for (UINT32 i = 0; i < MAX_FILES; i++) free(files[i].data);
  printf("novu-remote-selftest: %u checks, %u failures\n", checks, failures);
  return failures != 0;
}
