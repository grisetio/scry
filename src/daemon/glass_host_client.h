#ifndef SCRY_GLASS_HOST_CLIENT_H
#define SCRY_GLASS_HOST_CLIENT_H

#include <jansson.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "scry/glass_host.h"
#include "scry/ipc.h"

#define SCRY_HOST_CODE_CAP 64u
#define SCRY_HOST_MSG_CAP 1024u
#define SCRY_HOST_TOKEN_CAP 512u
#define SCRY_HOST_CONNECT_TIMEOUT_MS 1500
#define SCRY_HOST_CONTROL_TIMEOUT_MS 5000

typedef struct {
    bool selected;
    bool installed;
    char source[24];
    char app_path[SCRY_MAX_PATH];
    char exec_path[SCRY_MAX_PATH];
    char bundle_id[SCRY_MAX_ID];
    char version[64];
    char reason[SCRY_HOST_MSG_CAP];
} ScryAppInstall;

typedef struct {
    int fd;
    uint64_t next_id;
    char socket_path[SCRY_MAX_PATH];
    bool reachable;
    int connect_errno;
    bool self_inspected;
    bool peer_inspected;
    ScryPeerIdentity self;
    ScryPeerIdentity peer;
    bool mock_host;
    bool same_user;
    bool signature_ok;
    bool installation_checked;
    bool installation_match;
    bool trusted;
    char trust_code[SCRY_HOST_CODE_CAP];
    char trust_reason[SCRY_HOST_MSG_CAP];
} ScryHostConn;

bool scry_test_build(void);
bool scry_mock_glass_host_enabled(void);
bool scry_direct_glass_mock_enabled(void);

int scry_app_discover(const char *override_path, ScryAppInstall *out);

void scry_host_conn_init(ScryHostConn *c);
bool scry_host_connect(ScryHostConn *c, const ScryAppInstall *app, int timeout_ms);
int scry_host_take_fd(ScryHostConn *c);
void scry_host_close(ScryHostConn *c);
bool scry_host_require_trusted(const ScryHostConn *c, const ScryAppInstall *app, char *code, size_t cc, char *msg, size_t mc);
json_t *scry_host_base_params(const char *role);
json_t *scry_host_call(
    ScryHostConn *c,
    const char *op,
    json_t *params,
    const char *secret_key,
    const char *secret,
    int timeout_ms,
    char *code,
    size_t cc,
    char *msg,
    size_t mc);
bool scry_host_version_compatible(json_t *status, char *code, size_t cc, char *msg, size_t mc);
bool scry_host_verify_status(ScryHostConn *c, const ScryAppInstall *app, const char *role, json_t **status_out,
                             char *code, size_t cc, char *msg, size_t mc);

char *scry_json_splice_secret(const char *compact, const char *key, const char *secret);
bool scry_secret_valid(const char *secret);
void scry_secret_zero(void *ptr, size_t len);
void scry_secret_zero_json(json_t *obj, const char *key);
bool scry_bundle_prefix(const ScryPeerIdentity *self, const char *suffix, char *out, size_t cap);
bool scry_peer_same_session(const ScryPeerIdentity *a, const ScryPeerIdentity *b, char *reason, size_t cap);

#endif
