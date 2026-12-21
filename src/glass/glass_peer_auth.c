#include "scry/glass_host.h"

#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <bsm/libbsm.h>
#include <errno.h>
#include <libproc.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/proc_info.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/ucred.h>
#include <sys/un.h>
#include <unistd.h>

static void put_reason(char *reason, size_t cap, const char *fmt, const char *a, const char *b) {
    if (reason && cap) snprintf(reason, cap, fmt, a ? a : "", b ? b : "");
}

static void cf_copy_string(CFTypeRef value, char *out, size_t cap) {
    out[0] = '\0';
    if (!value || CFGetTypeID(value) != CFStringGetTypeID()) return;
    if (!CFStringGetCString((CFStringRef)value, out, (CFIndex)cap, kCFStringEncodingUTF8)) out[0] = '\0';
}

static bool canonical(const char *path, char *out, size_t cap) {
    char buf[PATH_MAX];
    if (!path || !realpath(path, buf) || strlen(buf) >= cap) return false;
    memcpy(out, buf, strlen(buf) + 1);
    return true;
}

static int start_time(pid_t pid, uint64_t *sec, uint64_t *usec) {
    struct proc_bsdinfo info;
    memset(&info, 0, sizeof(info));
    int n = proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, (int)sizeof(info));
    if (n != (int)sizeof(info)) return errno ? -errno : -ESRCH;
    if (sec) *sec = info.pbi_start_tvsec;
    if (usec) *usec = info.pbi_start_tvusec;
    return 0;
}

int scry_proc_identity(pid_t pid, char *canon_path, size_t path_cap, uint64_t *start_sec_out, uint64_t *start_usec_out) {
    if (pid <= 0) return -EINVAL;
    char raw[PROC_PIDPATHINFO_MAXSIZE];
    if (proc_pidpath(pid, raw, sizeof(raw)) <= 0) return errno ? -errno : -ESRCH;
    uint64_t s0 = 0, u0 = 0;
    int rc = start_time(pid, &s0, &u0);
    if (rc) return rc;
    if (canon_path && path_cap) {
        if (!canonical(raw, canon_path, path_cap)) {
            if (strlen(raw) >= path_cap) return -ENAMETOOLONG;
            memcpy(canon_path, raw, strlen(raw) + 1);
        }
    }
    uint64_t s1 = 0, u1 = 0;
    rc = start_time(pid, &s1, &u1);
    if (rc) return rc;
    if (s0 != s1 || u0 != u1) return -ESRCH;
    if (start_sec_out) *start_sec_out = s0;
    if (start_usec_out) *start_usec_out = u0;
    return 0;
}

static void signing_from_code(SecStaticCodeRef code, ScryPeerIdentity *out) {
    CFDictionaryRef info = NULL;
    if (SecCodeCopySigningInformation(code, kSecCSSigningInformation, &info) != errSecSuccess || !info) return;
    cf_copy_string(CFDictionaryGetValue(info, kSecCodeInfoIdentifier), out->signing_id, sizeof(out->signing_id));
    cf_copy_string(CFDictionaryGetValue(info, kSecCodeInfoTeamIdentifier), out->team_id, sizeof(out->team_id));
    uint32_t flags = 0;
    CFTypeRef f = CFDictionaryGetValue(info, kSecCodeInfoFlags);
    if (f && CFGetTypeID(f) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)f, kCFNumberSInt32Type, &flags);
    out->is_adhoc = (flags & kSecCodeSignatureAdhoc) != 0 || out->team_id[0] == '\0';
    out->hardened_runtime = (flags & kSecCodeSignatureRuntime) != 0;
    CFRelease(info);
}

static bool requirement_ok_dynamic(SecCodeRef code, const char *text) {
    CFStringRef s = CFStringCreateWithCString(kCFAllocatorDefault, text, kCFStringEncodingUTF8);
    SecRequirementRef req = NULL;
    bool ok = s && SecRequirementCreateWithString(s, kSecCSDefaultFlags, &req) == errSecSuccess && req &&
              SecCodeCheckValidity(code, kSecCSDefaultFlags, req) == errSecSuccess;
    if (req) CFRelease(req);
    if (s) CFRelease(s);
    return ok;
}

static bool requirement_ok_static(SecStaticCodeRef code, const char *text) {
    CFStringRef s = CFStringCreateWithCString(kCFAllocatorDefault, text, kCFStringEncodingUTF8);
    SecRequirementRef req = NULL;
    bool ok = s && SecRequirementCreateWithString(s, kSecCSDefaultFlags, &req) == errSecSuccess && req &&
              SecStaticCodeCheckValidity(code, kSecCSCheckAllArchitectures | kSecCSStrictValidate, req) == errSecSuccess;
    if (req) CFRelease(req);
    if (s) CFRelease(s);
    return ok;
}

static bool team_requirement_text(const ScryPeerIdentity *id, char *out, size_t cap) {
    if (id->is_adhoc || !id->signing_id[0] || !id->team_id[0]) return false;
    for (const char *p = id->signing_id; *p; p++) {
        if (*p == '"' || *p == '\\') return false;
    }
    for (const char *p = id->team_id; *p; p++) {
        if (*p == '"' || *p == '\\') return false;
    }
    int n = snprintf(out, cap, "anchor apple generic and identifier \"%s\" and certificate leaf[subject.OU] = \"%s\"", id->signing_id,
                     id->team_id);
    return n > 0 && (size_t)n < cap;
}

static void inspect_dynamic(SecCodeRef code, ScryPeerIdentity *out) {
    SecStaticCodeRef stat_code = NULL;
    if (SecCodeCopyStaticCode(code, kSecCSDefaultFlags, &stat_code) == errSecSuccess && stat_code) {
        signing_from_code(stat_code, out);
        CFRelease(stat_code);
    }
    out->signature_valid = SecCodeCheckValidity(code, kSecCSDefaultFlags, NULL) == errSecSuccess;
    char req[SCRY_MAX_ID * 2 + 160];
    out->anchor_apple_generic = out->signature_valid && team_requirement_text(out, req, sizeof(req)) && requirement_ok_dynamic(code, req);
}

static SecCodeRef copy_guest_for_token(const audit_token_t *token) {
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, (const UInt8 *)token, (CFIndex)sizeof(*token));
    if (!data) return NULL;
    const void *keys[] = {kSecGuestAttributeAudit};
    const void *vals[] = {data};
    CFDictionaryRef attrs = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    SecCodeRef code = NULL;
    if (attrs && SecCodeCopyGuestWithAttributes(NULL, attrs, kSecCSDefaultFlags, &code) != errSecSuccess) code = NULL;
    if (attrs) CFRelease(attrs);
    CFRelease(data);
    return code;
}

static int peer_token(int fd, audit_token_t *token) {
    socklen_t len = sizeof(*token);
    memset(token, 0, sizeof(*token));
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERTOKEN, token, &len) != 0) return -errno;
    return len == sizeof(*token) ? 0 : -EPROTO;
}

int scry_peer_inspect_fd(int fd, ScryPeerIdentity *out) {
    if (!out) return -EINVAL;
    memset(out, 0, sizeof(*out));
    struct xucred cred;
    memset(&cred, 0, sizeof(cred));
    socklen_t clen = sizeof(cred);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &cred, &clen) != 0) return -errno;
    if (cred.cr_version != XUCRED_VERSION) return -EPROTO;
    pid_t pid = 0;
    socklen_t plen = sizeof(pid);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &plen) != 0) return -errno;
    if (pid <= 0) return -ESRCH;
    audit_token_t token;
    int rc = peer_token(fd, &token);
    if (rc) return rc;
    out->has_audit_token = true;
    out->pid = audit_token_to_pid(token);
    out->euid = audit_token_to_euid(token);
    out->asid = (int32_t)audit_token_to_asid(token);
    if (out->pid != pid || out->euid != cred.cr_uid) return -EPROTO;
    char raw[PROC_PIDPATHINFO_MAXSIZE];
    if (proc_pidpath_audittoken(&token, raw, sizeof(raw)) <= 0) return errno ? -errno : -ESRCH;
    if (!canonical(raw, out->path, sizeof(out->path))) {
        if (strlen(raw) >= sizeof(out->path)) return -ENAMETOOLONG;
        memcpy(out->path, raw, strlen(raw) + 1);
    }
    rc = start_time(out->pid, &out->start_tvsec, &out->start_tvusec);
    if (rc) return rc;
    SecCodeRef code = copy_guest_for_token(&token);
    if (code) {
        inspect_dynamic(code, out);
        CFRelease(code);
    }
    audit_token_t again;
    if (peer_token(fd, &again) != 0 || memcmp(&again, &token, sizeof(token)) != 0) return -ESRCH;
    return 0;
}

int scry_peer_inspect_self(ScryPeerIdentity *out) {
    if (!out) return -EINVAL;
    memset(out, 0, sizeof(*out));
    pid_t pid = getpid();
    out->pid = pid;
    out->euid = geteuid();
    auditinfo_addr_t ai;
    memset(&ai, 0, sizeof(ai));
    if (getaudit_addr(&ai, sizeof(ai)) == 0) out->asid = (int32_t)ai.ai_asid;
    int rc = scry_proc_identity(pid, out->path, sizeof(out->path), &out->start_tvsec, &out->start_tvusec);
    if (rc) return rc;
    SecCodeRef code = NULL;
    if (SecCodeCopySelf(kSecCSDefaultFlags, &code) == errSecSuccess && code) {
        inspect_dynamic(code, out);
        CFRelease(code);
    }
    return 0;
}

static int inspect_static_url(CFURLRef url, ScryPeerIdentity *out) {
    SecStaticCodeRef code = NULL;
    if (SecStaticCodeCreateWithPath(url, kSecCSDefaultFlags, &code) != errSecSuccess || !code) return -ENOENT;
    signing_from_code(code, out);
    out->signature_valid = SecStaticCodeCheckValidity(code, kSecCSCheckAllArchitectures | kSecCSStrictValidate, NULL) == errSecSuccess;
    char req[SCRY_MAX_ID * 2 + 160];
    out->anchor_apple_generic = out->signature_valid && team_requirement_text(out, req, sizeof(req)) && requirement_ok_static(code, req);
    CFDictionaryRef info = NULL;
    if (SecCodeCopySigningInformation(code, kSecCSDefaultFlags, &info) == errSecSuccess && info) {
        CFTypeRef main = CFDictionaryGetValue(info, kSecCodeInfoMainExecutable);
        char raw[SCRY_MAX_PATH];
        if (main && CFGetTypeID(main) == CFURLGetTypeID() &&
            CFURLGetFileSystemRepresentation((CFURLRef)main, true, (UInt8 *)raw, (CFIndex)sizeof(raw))) {
            if (!canonical(raw, out->path, sizeof(out->path))) snprintf(out->path, sizeof(out->path), "%s", raw);
        }
        CFRelease(info);
    }
    CFRelease(code);
    return 0;
}

int scry_peer_inspect_path(const char *path, ScryPeerIdentity *out) {
    if (!out || !path || !path[0]) return -EINVAL;
    memset(out, 0, sizeof(*out));
    struct stat st;
    if (stat(path, &st) != 0) return -errno;
    char canon[SCRY_MAX_PATH];
    if (!canonical(path, canon, sizeof(canon))) return -ENAMETOOLONG;
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(kCFAllocatorDefault, (const UInt8 *)canon, (CFIndex)strlen(canon), S_ISDIR(st.st_mode));
    if (!url) return -ENOMEM;
    int rc = inspect_static_url(url, out);
    CFRelease(url);
    if (!out->path[0]) snprintf(out->path, sizeof(out->path), "%s", canon);
    return rc;
}

bool scry_peer_matches_signed(
    const ScryPeerIdentity *peer,
    const char *expected_signing_id,
    const char *expected_team_id,
    char *reason,
    size_t reason_cap
) {
    if (reason && reason_cap) reason[0] = '\0';
    if (!peer) {
        put_reason(reason, reason_cap, "no peer identity%s%s", NULL, NULL);
        return false;
    }
    if (!peer->signature_valid) {
        put_reason(reason, reason_cap, "peer %s has no valid code signature%s", peer->path, NULL);
        return false;
    }
    if (!expected_signing_id || !expected_signing_id[0] || strcmp(peer->signing_id, expected_signing_id)) {
        put_reason(reason, reason_cap, "peer signing identifier %s does not match expected %s", peer->signing_id[0] ? peer->signing_id : "(none)",
                   expected_signing_id ? expected_signing_id : "(none)");
        return false;
    }
    if (expected_team_id && expected_team_id[0]) {
        if (peer->is_adhoc || !peer->team_id[0]) {
            put_reason(reason, reason_cap, "peer %s is ad-hoc signed; Team ID %s is required", peer->signing_id, expected_team_id);
            return false;
        }
        if (strcmp(peer->team_id, expected_team_id)) {
            put_reason(reason, reason_cap, "peer Team ID %s does not match expected %s", peer->team_id, expected_team_id);
            return false;
        }
        if (!peer->anchor_apple_generic) {
            put_reason(reason, reason_cap, "peer %s does not satisfy anchor apple generic for Team ID %s", peer->signing_id, expected_team_id);
            return false;
        }
    }
    return true;
}

bool scry_peer_fd_satisfies_requirement(int fd, const char *requirement_text, char *reason, size_t reason_cap) {
    if (reason && reason_cap) reason[0] = '\0';
    if (!requirement_text || !requirement_text[0]) {
        put_reason(reason, reason_cap, "empty code requirement%s%s", NULL, NULL);
        return false;
    }
    audit_token_t token;
    if (peer_token(fd, &token) != 0) {
        put_reason(reason, reason_cap, "LOCAL_PEERTOKEN unavailable%s%s", NULL, NULL);
        return false;
    }
    SecCodeRef code = copy_guest_for_token(&token);
    if (!code) {
        put_reason(reason, reason_cap, "no SecCode for peer audit token%s%s", NULL, NULL);
        return false;
    }
    bool ok = requirement_ok_dynamic(code, requirement_text);
    CFRelease(code);
    if (!ok) put_reason(reason, reason_cap, "peer does not satisfy requirement: %s%s", requirement_text, NULL);
    return ok;
}

bool scry_peer_verify_app_bundle(
    const char *app_bundle_path,
    const char *expected_bundle_id,
    const char *expected_team_id,
    ScryPeerIdentity *out,
    char *reason,
    size_t reason_cap
) {
    ScryPeerIdentity local;
    ScryPeerIdentity *id = out ? out : &local;
    if (reason && reason_cap) reason[0] = '\0';
    struct stat st;
    if (!app_bundle_path || stat(app_bundle_path, &st) != 0 || !S_ISDIR(st.st_mode)) {
        memset(id, 0, sizeof(*id));
        put_reason(reason, reason_cap, "%s%s is not an installed app bundle", app_bundle_path, NULL);
        return false;
    }
    int rc = scry_peer_inspect_path(app_bundle_path, id);
    if (rc) {
        put_reason(reason, reason_cap, "cannot read the code signature of %s: %s", app_bundle_path, strerror(-rc));
        return false;
    }
    char want_exec[SCRY_MAX_PATH], canon_bundle[SCRY_MAX_PATH];
    if (!canonical(app_bundle_path, canon_bundle, sizeof(canon_bundle)) ||
        snprintf(want_exec, sizeof(want_exec), "%s/Contents/MacOS/%s", canon_bundle, SCRY_APP_EXECUTABLE_NAME) >= (int)sizeof(want_exec)) {
        put_reason(reason, reason_cap, "app bundle path %s%s is too long", app_bundle_path, NULL);
        return false;
    }
    if (strcmp(id->path, want_exec)) {
        put_reason(reason, reason_cap, "app main executable %s is not %s", id->path, want_exec);
        return false;
    }
    return scry_peer_matches_signed(id, expected_bundle_id ? expected_bundle_id : SCRY_DEFAULT_BUNDLE_ID, expected_team_id, reason, reason_cap);
}
