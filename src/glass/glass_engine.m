#import <AppKit/AppKit.h>

#include "glass_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define GUARD_INTERVAL_NS (250ULL * 1000000ULL)
#define END_SESSION_WAIT_NS (2ULL * 1000000000ULL)
#define PARTIAL_LINE_BACKOFF_NS (5ULL * 1000000ULL)

struct ScryGlassEngine {
    ScryGlassDaemon d;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool serving;
    bool session_active;
    bool attached;
    bool probe_dir_owned;
    char self_path[SCRY_MAX_PATH];
    char self_bundle_id[SCRY_MAX_ID];
};

static pthread_mutex_t g_process_session_mu = PTHREAD_MUTEX_INITIALIZER;
static ScryGlassEngine *g_process_session_owner;

static void copy_text(char *dst, size_t cap, const char *src) {
    if (dst && cap) snprintf(dst, cap, "%s", src ? src : "");
}

static ScryGlassAttachMode attach_mode(ScryGlassDaemon *d) {
    return scry_glass_bridge_connected(&d->bridge) ? SCRY_GLASS_ATTACH_GREYBOX : SCRY_GLASS_ATTACH_BLACKBOX;
}

static ScryFidelityLedger current_ledger(ScryGlassDaemon *d) {
    ScryGlassFidelityInput in = d->evidence;
    in.mode = d->mode;
    in.attach_mode = attach_mode(d);
    in.tcc = d->tcc;
    in.time_source = d->virtual_time ? SCRY_TIME_VIRTUAL : SCRY_TIME_WALL;
    in.backing_scale = d->backing_scale;
    in.nominal_hz = d->nominal_hz;
    in.probe_connected = scry_glass_bridge_connected(&d->bridge);
    in.probe_ca_commits_observed = d->bridge.ca_commits_observed;
    in.probe_schedule_observed = d->bridge.schedule_observed;
    if (d->bridge.modals_observed && in.probe_connected) in.modals_observed = true;
    return scry_glass_compute_fidelity(&in);
}

static json_t *tcc_json(const ScryGlassTccState *t) {
    return json_pack("{s:b,s:b,s:b,s:b,s:b}", "accessibility", t->accessibility, "post_event", t->post_event, "listen_event",
                     t->listen_event, "screen_recording", t->screen_recording, "probed", t->probed);
}

static json_t *lease_json(ScryGlassDaemon *d) {
    pthread_mutex_lock(&d->lease_mutex);
    ScryGlassLease l = d->lease;
    pthread_mutex_unlock(&d->lease_mutex);
    uint64_t now = scry_glass_now_monotonic_ns();
    bool held = l.state == SCRY_LEASE_ACTIVE || l.state == SCRY_LEASE_PAUSED_HUMAN_INPUT;
    bool demonstrated = scry_glass_tap_demonstrated(d);
    json_t *out = json_pack("{s:s,s:s,s:s,s:s,s:b,s:b,s:b,s:b,s:I,s:I,s:I,s:I,s:I,s:I}", "state", scry_glass_lease_state_name(l.state),
                            "pause_reason", scry_glass_pause_reason_name(l.pause_reason), "owner", l.owner_id, "lock_path",
                            l.lock_path, "opt_in", d->opt_in_host_lease, "tap_active", l.tap_active, "tap_keyboard_covered",
                            l.tap_keyboard_covered, "tap_running", d->tap_running, "ttl_ms", (json_int_t)(l.ttl_ns / 1000000ULL),
                            "expires_in_ms", (json_int_t)(held && l.expires_ns > now ? (l.expires_ns - now) / 1000000ULL : 0),
                            "human_event_count", (json_int_t)l.human_event_count, "synthetic_event_count",
                            (json_int_t)l.synthetic_event_count, "held_buttons_mask", (json_int_t)l.held_buttons_mask,
                            "held_modifiers_mask", (json_int_t)l.held_modifiers_mask);
    if (!out) return NULL;
    if (d->tap_error[0]) json_object_set_new(out, "tap_error", json_string(d->tap_error));
    json_object_set_new(out, "applicable", json_boolean(d->mode == SCRY_GLASS_MODE_HOST_LEASE));
    json_object_set_new(out, "tap_demonstrated", json_boolean(demonstrated));
    json_object_set_new(out, "tap_events_of_interest", json_integer((json_int_t)d->tap_events_of_interest));
    json_object_set_new(out, "lock_held", json_boolean(l.lock_fd >= 0));
    uint64_t grant = atomic_load(&d->grant_expires_ns);
    if (d->embedded_host) {
        json_object_set_new(out, "grant_expires_in_ms", json_integer((json_int_t)(grant > now ? (grant - now) / 1000000ULL : 0)));
    }
    return out;
}

static json_t *gaps_json(ScryGlassDaemon *d, const ScryFidelityLedger *ledger) {
    json_t *gaps = json_array();
    const ScryGlassTccState *t = &d->tcc;
    if (!t->accessibility) json_array_append_new(gaps, json_string("accessibility denied: black-box see, resize and modal are unavailable"));
    if (!t->screen_recording) json_array_append_new(gaps, json_string("screen_recording denied: look and film are unavailable"));
    if (!t->post_event) json_array_append_new(gaps, json_string("post_event denied: HID actuation is unavailable"));
    if (!t->listen_event) {
        json_array_append_new(gaps, json_string(d->mode == SCRY_GLASS_MODE_HOST_LEASE ?
            "listen_event denied: no human-input tap, host-lease actuation fails closed" :
            "listen_event denied: HID routing cannot be confirmed by the session tap"));
    }
    if (d->mode == SCRY_GLASS_MODE_VM_GUEST && !d->hv_vmm_present) {
        json_array_append_new(gaps, json_string("kern.hv_vmm_present=0: not a VM guest, vm-guest mode refuses to serve"));
    }
    if (d->nominal_hz < 120u) json_array_append_new(gaps, json_string("display nominal refresh < 120 Hz: promotion_120hz cannot be verified"));
    if (attach_mode(d) == SCRY_GLASS_ATTACH_BLACKBOX) {
        json_array_append_new(gaps, json_string("black-box: ca_commits and schedule require an attached libscry_probe"));
    }
    if (ledger->verified_mask == 0) {
        json_array_append_new(gaps, json_string("no capability observed yet: every capability stays unverified until exercised"));
    }
    if (!scry_glass_tap_demonstrated(d)) {
        json_array_append_new(gaps, json_string("tap_demonstrated=false: no live listen-only tap with a verified keyboard mask is installed"));
    }
    return gaps;
}

static uint32_t serve_required_mask(ScryGlassDaemon *d) {
    return d->mode == SCRY_GLASS_MODE_HOST_LEASE
               ? (SCRY_TCC_ACCESSIBILITY | SCRY_TCC_POST_EVENT | SCRY_TCC_SCREEN_RECORDING | SCRY_TCC_LISTEN_EVENT)
               : (SCRY_TCC_ACCESSIBILITY | SCRY_TCC_POST_EVENT | SCRY_TCC_SCREEN_RECORDING);
}

json_t *scry_glass_engine_doctor_json(ScryGlassEngine *eng) {
    ScryGlassDaemon *d = &eng->d;
    scry_glass_tcc_preflight(&d->tcc);
    scry_glass_display_query(d);
    ScryFidelityLedger ledger = current_ledger(d);
    uint32_t advertised = scry_glass_advertised_caps(d->mode, attach_mode(d), &d->tcc, d->nominal_hz);
    uint32_t missing = scry_glass_tcc_missing(&d->tcc, serve_required_mask(d));
    bool context = d->mode == SCRY_GLASS_MODE_HOST_LEASE || scry_glass_validate_guest_context(d->hv_vmm_present, d->vsock_transport);
    char tcc_text[SCRY_MAX_TEXT] = "";
    scry_glass_format_tcc_error(missing, tcc_text, sizeof(tcc_text));
    json_t *ops = json_object();
    const char *names[] = {"see", "look", "film", "click", "type", "resize", "modal", "ping"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        uint32_t req = scry_glass_required_tcc_for_op(d->mode, attach_mode(d), names[i]);
        json_object_set_new(ops, names[i], json_pack("{s:I,s:b}", "required_mask", (json_int_t)req, "granted",
                                                     scry_glass_tcc_missing(&d->tcc, req) == 0));
    }
    ScryGlassHostReadiness readiness;
    scry_glass_readiness_query(&readiness, d->display_id);
    json_t *doc = json_pack("{s:i,s:s,s:s,s:b,s:s,s:s,s:i,s:o,s:b,s:b,s:o,s:I,s:f,s:o,s:o,s:o,s:o,s:o,s:o,s:s,s:o}", "v", SCRY_IPC_VERSION,
                            "type", "doctor", "tool", "scry-glassd", "ok", missing == 0 && context, "mode", scry_glass_mode_name(d->mode),
                            "attach_mode", scry_glass_attach_mode_name(attach_mode(d)), "glass_pid", (int)getpid(), "tcc", tcc_json(&d->tcc),
                            "hv_vmm_present", d->hv_vmm_present, "guest_context_valid",
                            scry_glass_validate_guest_context(d->hv_vmm_present, d->vsock_transport), "display", scry_glass_display_json(d),
                            "nominal_hz", (json_int_t)d->nominal_hz, "backing_scale", d->backing_scale, "advertised",
                            scry_glass_cap_names_json(advertised), "fidelity", scry_glass_ledger_json(&ledger), "unverified_gaps",
                            gaps_json(d, &ledger), "lease", lease_json(d), "probe", scry_glass_bridge_status_json(&d->bridge), "ops", ops,
                            "missing_tcc", tcc_text, "missing_tcc_mask", json_integer(missing));
    if (doc) json_object_set_new(doc, "readiness", scry_glass_readiness_json(&readiness));
    return doc;
}

static int send_json(int fd, json_t *frame) {
    if (fd < 0 || !frame) {
        json_decref(frame);
        return -1;
    }
    char *text = json_dumps(frame, JSON_COMPACT);
    json_decref(frame);
    if (!text) return -1;
    size_t len = strlen(text);
    char *line = realloc(text, len + 2);
    if (!line) {
        free(text);
        return -1;
    }
    line[len] = '\n';
    int rc = scry_glass_write_all(fd, line, len + 1, SCRY_GLASS_IO_TIMEOUT_MS);
    free(line);
    return rc;
}

static void emit_event(ScryGlassDaemon *d, const char *kind, const char *detail) {
    send_json(d->client_fd, json_pack("{s:i,s:s,s:I,s:I,s:{s:s,s:s,s:I,s:s}}", "v", SCRY_IPC_VERSION, "type", "event", "action_id",
                                      (json_int_t)d->active_action_id, "generation", (json_int_t)d->generation, "event", "kind", kind,
                                      "detail", detail ? detail : "", "monotonic_ns", (json_int_t)scry_glass_now_uptime_ns(),
                                      "source_loc", d->embedded_host ? "Scry.app" : "scry-glassd"));
}

static void bridge_sink(void *ctx, const char *line, size_t len) {
    ScryGlassDaemon *d = ctx;
    if (d->client_fd < 0 || scry_glass_write_all(d->client_fd, line, len, SCRY_GLASS_IO_TIMEOUT_MS) != 0) d->bridge.sink_dropped_frames++;
}

static void attach_sink(ScryGlassDaemon *d) {
    d->bridge.sink = bridge_sink;
    d->bridge.sink_ctx = d;
}

static const char *bundle_for_target(ScryGlassDaemon *d) {
    if (d->target_pid > 0) {
        NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:d->target_pid];
        if (app.bundleIdentifier.length) {
            snprintf(d->bundle_buf, sizeof(d->bundle_buf), "%s", app.bundleIdentifier.UTF8String);
            return d->bundle_buf;
        }
    }
    return d->bundle_id;
}

static json_t *hello_json(ScryGlassEngine *eng) {
    ScryGlassDaemon *d = &eng->d;
    scry_glass_tcc_preflight(&d->tcc);
    scry_glass_resolve_capture_rect(d);
    if (!d->capture_rect_valid) scry_glass_display_query(d);
    uint32_t caps = scry_glass_advertised_caps(d->mode, attach_mode(d), &d->tcc, d->nominal_hz);
    ScryFidelityLedger ledger = current_ledger(d);
    pid_t pid = d->embedded_host ? d->bound_pid : d->target_pid;
    json_t *hello = json_pack("{s:i,s:s,s:s,s:i,s:s,s:s,s:s,s:f,s:I,s:I,s:[s],s:i,s:s,s:s,s:i,s:o,s:o,s:o}", "v", SCRY_IPC_VERSION, "type",
                              "hello", "protocol", SCRY_GLASS_PROTOCOL_NAME, "pid", (int)(pid > 0 ? pid : 0), "bundle_id",
                              bundle_for_target(d), "stage", "glass", "host", d->mode == SCRY_GLASS_MODE_VM_GUEST ? "vm" : "local",
                              "backing_scale", d->backing_scale, "nominal_hz", (json_int_t)d->nominal_hz, "capabilities", (json_int_t)caps,
                              "stages", "glass", "abi_version", (int)SCRY_GLASS_ABI_VERSION, "mode", scry_glass_mode_name(d->mode),
                              "attach_mode", scry_glass_attach_mode_name(attach_mode(d)), "glass_pid", (int)getpid(), "tcc",
                              tcc_json(&d->tcc), "fidelity", scry_glass_ledger_json(&ledger), "lease", lease_json(d));
    if (!hello) return NULL;
    bool connected = scry_glass_bridge_connected(&d->bridge);
    json_object_set_new(hello, "host_owner", json_string(d->embedded_host ? "Scry.app" : "scry-glassd"));
    json_object_set_new(hello, "sandbox_mode", json_string(d->sandbox_mode[0] ? d->sandbox_mode : "none"));
    json_object_set_new(hello, "sandbox_enforced", json_boolean(connected && d->bridge.sandbox_enforced));
    json_object_set_new(hello, "posix_interpose", json_boolean(connected && d->bridge.posix_interpose));
    json_object_set_new(hello, "offscreen", json_false());
    if (d->embedded_host) json_object_set_new(hello, "host_protocol_version", json_integer(SCRY_GLASS_HOST_PROTOCOL_VERSION));
    return hello;
}

static json_t *with_fidelity(ScryGlassDaemon *d, json_t *data) {
    if (!data) return NULL;
    ScryFidelityLedger ledger = current_ledger(d);
    json_object_set_new(data, "fidelity", scry_glass_ledger_json(&ledger));
    return data;
}

static const char *owner_param(ScryGlassDaemon *d, json_t *params) {
    const char *owner = json_string_value(json_object_get(params, "owner"));
    return owner ? owner : d->lease_owner;
}

static json_t *op_lease(ScryGlassDaemon *d, const char *op, json_t *params, char *code, size_t cc, char *msg, size_t mc) {
    if (!strcmp(op, "lease.status")) return lease_json(d);
    if (d->mode != SCRY_GLASS_MODE_HOST_LEASE) {
        scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_UNSUPPORTED, "lease operations apply to --mode host-lease only");
        return NULL;
    }
    uint64_t now = scry_glass_now_monotonic_ns();
    int rc;
    if (!strcmp(op, "lease.acquire")) {
        const char *owner = owner_param(d, params);
        if (strcmp(owner, d->lease_owner)) {
            scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_HOST_LEASE_OWNER, "owner must match --lease-owner");
            return NULL;
        }
        json_int_t ttl = json_integer_value(json_object_get(params, "ttl_ms"));
        scry_glass_tap_refresh(d);
        pthread_mutex_lock(&d->lease_mutex);
        rc = scry_glass_lease_acquire(&d->lease, owner, d->opt_in_host_lease, now, ttl > 0 ? (uint64_t)ttl : d->lease_ttl_ms, code, cc, msg, mc);
        pthread_mutex_unlock(&d->lease_mutex);
        if (!rc) {
            atomic_store(&d->cancel_gesture, false);
            scry_glass_tap_refresh(d);
        }
    } else if (!strcmp(op, "lease.resume")) {
        json_int_t extend = json_integer_value(json_object_get(params, "extend_ttl_ms"));
        scry_glass_tap_refresh(d);
        uint64_t grant = atomic_load(&d->grant_expires_ns);
        pthread_mutex_lock(&d->lease_mutex);
        rc = scry_glass_lease_resume(&d->lease, owner_param(d, params), now, extend > 0 ? (uint64_t)extend : 0, code, cc, msg, mc);
        if (!rc && grant) scry_glass_lease_clamp_expiry(&d->lease, grant);
        pthread_mutex_unlock(&d->lease_mutex);
        if (!rc) atomic_store(&d->cancel_gesture, false);
    } else if (!strcmp(op, "lease.release")) {
        scry_glass_hid_release_held(d);
        pthread_mutex_lock(&d->lease_mutex);
        rc = scry_glass_lease_release(&d->lease, owner_param(d, params), code, cc, msg, mc);
        pthread_mutex_unlock(&d->lease_mutex);
    } else {
        scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_UNSUPPORTED, "unknown lease op %s", op);
        return NULL;
    }
    if (rc) return NULL;
    emit_event(d, op, scry_glass_lease_state_name(d->lease.state));
    return lease_json(d);
}

static bool fd_readable(int fd) {
    if (fd < 0) return false;
    struct pollfd p = {fd, POLLIN, 0};
    return poll(&p, 1, 0) > 0 && (p.revents & (POLLIN | POLLHUP | POLLERR));
}

static void internal_cancel(ScryGlassDaemon *d, const char *code, const char *msg) {
    pthread_mutex_lock(&d->term_mutex);
    if (!d->termination_code[0]) {
        copy_text(d->termination_code, sizeof(d->termination_code), code && code[0] ? code : SCRY_GLASS_ERR_CANCELLED);
        copy_text(d->termination_msg, sizeof(d->termination_msg), msg && msg[0] ? msg : "session cancelled by the host");
    }
    pthread_mutex_unlock(&d->term_mutex);
    atomic_store(&d->cancelled, true);
    atomic_store(&d->cancel_gesture, true);
    if (d->wake_fds[1] >= 0) {
        ssize_t n = write(d->wake_fds[1], "x", 1);
        (void)n;
    }
}

static void drain_wake(ScryGlassDaemon *d) {
    char buf[64];
    while (d->wake_fds[0] >= 0 && read(d->wake_fds[0], buf, sizeof(buf)) > 0) {
    }
}

bool scry_glass_session_gate(ScryGlassDaemon *d, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    if (atomic_load(&d->cancelled)) {
        pthread_mutex_lock(&d->term_mutex);
        scry_glass_set_error(code, code_cap, msg, msg_cap, d->termination_code[0] ? d->termination_code : SCRY_GLASS_ERR_CANCELLED, "%s",
                             d->termination_msg[0] ? d->termination_msg : "session cancelled");
        pthread_mutex_unlock(&d->term_mutex);
        return false;
    }
    if (atomic_load(&d->stop)) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_CANCELLED, "scry-glassd is stopping");
        return false;
    }
    uint64_t grant = atomic_load(&d->grant_expires_ns);
    if (grant && scry_glass_now_monotonic_ns() >= grant) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_HOST_AUTH_EXPIRED, "host authorization grant expired");
        return false;
    }
    return true;
}

int scry_glass_daemon_cancel_fd(const ScryGlassDaemon *d) {
    return d->wake_fds[0];
}

static int wait_probe(ScryGlassDaemon *d, int timeout_ms, int extra_cancel_fd, char *err, size_t err_cap) {
    uint64_t deadline = scry_glass_now_monotonic_ns() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0) * 1000000ULL;
    for (;;) {
        if (fd_readable(extra_cancel_fd)) {
            internal_cancel(d, SCRY_GLASS_ERR_CANCELLED, "attach cancelled by the host");
            copy_text(err, err_cap, "probe attach cancelled");
            return -ECANCELED;
        }
        if (atomic_load(&d->cancelled)) {
            copy_text(err, err_cap, "probe attach cancelled");
            return -ECANCELED;
        }
        pid_t expect = scry_glass_resolve_target(d);
        if (d->embedded_host && expect <= 0) {
            copy_text(err, err_cap, "bound target exited or changed identity before the probe hello");
            return -ESRCH;
        }
        int rc = scry_glass_bridge_service(&d->bridge, expect > 0 ? expect : 0, 50, d->wake_fds[0], err, err_cap);
        if (rc == 1) {
            json_t *pid = json_object_get(d->bridge.hello, "pid");
            if (!d->embedded_host && d->target_pid <= 0 && json_is_integer(pid) && json_integer_value(pid) > 0) {
                d->target_pid = (pid_t)json_integer_value(pid);
                d->bound_pid = d->target_pid;
            }
            return 1;
        }
        if (rc < 0 || scry_glass_now_monotonic_ns() >= deadline || atomic_load(&d->stop)) return rc < 0 ? rc : 0;
    }
}

int scry_glass_engine_wait_probe(ScryGlassEngine *eng, int timeout_ms, char *err, size_t err_cap) {
    return wait_probe(&eng->d, timeout_ms, -1, err, err_cap);
}

static void reset_bridge_counters(ScryGlassProbeBridge *b) {
    b->ca_commits_observed = false;
    b->schedule_observed = false;
    b->modals_observed = false;
    b->generation = 0;
    b->active_action_id = 0;
    b->frames_forwarded = 0;
    b->frames_rejected = 0;
    b->stale_replies = 0;
    b->sink_dropped_frames = 0;
    b->probe_dropped_frames = 0;
}

static void reset_evidence(ScryGlassDaemon *d) {
    scry_glass_refs_clear(d);
    d->capture_rect_valid = false;
    d->see_popover = false;
    d->see_statusbar = false;
    d->see_modal = false;
    d->virtual_time = false;
    ScryGlassFidelityInput keep = d->evidence;
    memset(&d->evidence, 0, sizeof(d->evidence));
    d->evidence.mode = keep.mode;
    d->evidence.attach_mode = keep.attach_mode;
    d->evidence.tcc = keep.tcc;
    d->evidence.backing_scale = keep.backing_scale;
    d->evidence.nominal_hz = keep.nominal_hz;
    d->evidence.time_source = SCRY_TIME_WALL;
    d->generation++;
}

static void reset_target_state(ScryGlassDaemon *d, bool preserve_listener, pid_t keep_matching_pid) {
    char expect[SCRY_GLASS_MODE_TEXT_CAP];
    copy_text(expect, sizeof(expect), d->bridge.expect_sandbox);
    bool keep_peer = preserve_listener && keep_matching_pid > 0 && scry_glass_bridge_connected(&d->bridge) &&
                     d->bridge.peer_pid == keep_matching_pid &&
                     json_integer_value(json_object_get(d->bridge.hello, "pid")) == (json_int_t)keep_matching_pid;
    if (keep_peer) {
        reset_bridge_counters(&d->bridge);
    } else if (preserve_listener && d->bridge.listen_mode && d->bridge.listen_fd >= 0) {
        scry_glass_bridge_disconnect(&d->bridge);
        reset_bridge_counters(&d->bridge);
    } else {
        scry_glass_bridge_close(&d->bridge);
        scry_glass_bridge_init(&d->bridge);
        scry_glass_bridge_expect_sandbox(&d->bridge, expect);
    }
    reset_evidence(d);
}

void scry_glass_on_target_pid_change(ScryGlassDaemon *d, pid_t next_pid) {
    if (d->embedded_host) return;
    reset_target_state(d, true, next_pid);
    d->bound_pid = next_pid > 0 ? next_pid : 0;
    emit_event(d, "target.changed", bundle_for_target(d));
    if (d->probe_socket[0] && d->bridge.listen_fd < 0 && d->bridge.fd < 0) {
        char err[SCRY_MAX_TEXT] = "";
        if (scry_glass_bridge_listen(&d->bridge, d->probe_socket, err, sizeof(err)) == 0) attach_sink(d);
    }
}

static json_t *op_attach(ScryGlassDaemon *d, json_t *params, char *code, size_t cc, char *msg, size_t mc) {
    json_t *pid = json_object_get(params, "pid");
    json_t *bundle = json_object_get(params, "bundle_id");
    pid_t prev_target = d->bound_pid > 0 ? d->bound_pid : d->target_pid;
    uint32_t prev_gen = d->generation;
    char prev_bundle[SCRY_MAX_ID];
    snprintf(prev_bundle, sizeof(prev_bundle), "%s", d->bundle_id);
    if (json_is_integer(pid) && json_integer_value(pid) > 0 && json_integer_value(pid) <= INT_MAX) {
        d->target_pid = (pid_t)json_integer_value(pid);
    }
    if (json_is_string(bundle) && json_string_length(bundle) < sizeof(d->bundle_id)) {
        snprintf(d->bundle_id, sizeof(d->bundle_id), "%s", json_string_value(bundle));
        if (!json_is_integer(pid)) d->target_pid = 0;
    }
    pid_t next_target = scry_glass_resolve_target(d);
    bool already_reset = d->generation != prev_gen;
    bool retargeted = already_reset || next_target != prev_target || (strcmp(prev_bundle, d->bundle_id) && next_target <= 0);
    const char *sock = json_string_value(json_object_get(params, "probe_socket"));
    const char *mode = json_string_value(json_object_get(params, "probe_mode"));
    json_int_t timeout = json_integer_value(json_object_get(params, "timeout_ms"));
    char err[SCRY_MAX_TEXT] = "";
    if (retargeted && !already_reset) {
        reset_target_state(d, sock == NULL, sock == NULL ? next_target : 0);
        d->bound_pid = next_target > 0 ? next_target : 0;
        emit_event(d, "target.changed", bundle_for_target(d));
        if (!sock && d->probe_socket[0] && d->bridge.listen_fd < 0 && d->bridge.fd < 0) {
            if (scry_glass_bridge_listen(&d->bridge, d->probe_socket, err, sizeof(err)) < 0) {
                scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_PROBE_BRIDGE, "%s", err[0] ? err : "probe re-listen failed");
                return NULL;
            }
            attach_sink(d);
        }
    }
    if (sock) {
        int rc = (mode && !strcmp(mode, "connect"))
                     ? scry_glass_bridge_connect(&d->bridge, sock, next_target > 0 ? next_target : 0,
                                                 (int)(timeout > 0 ? timeout : SCRY_GLASS_PROBE_TIMEOUT_MS), err, sizeof(err))
                     : scry_glass_bridge_listen(&d->bridge, sock, err, sizeof(err));
        if (rc < 0) {
            scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_PROBE_BRIDGE, "%s", err[0] ? err : "probe attach failed");
            return NULL;
        }
        attach_sink(d);
    }
    if (timeout > 0 && !scry_glass_bridge_connected(&d->bridge)) {
        int rc = wait_probe(d, (int)(timeout > 60000 ? 60000 : timeout), -1, err, sizeof(err));
        if (rc < 0) {
            scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_PROBE_BRIDGE, "%s", err);
            return NULL;
        }
    }
    pid_t target = scry_glass_resolve_target(d);
    return json_pack("{s:i,s:s,s:s,s:b,s:I,s:o}", "pid", (int)(target > 0 ? target : 0), "bundle_id", bundle_for_target(d), "attach_mode",
                     scry_glass_attach_mode_name(attach_mode(d)), "retargeted", retargeted, "generation", (json_int_t)d->generation,
                     "probe", scry_glass_bridge_status_json(&d->bridge));
}

static json_t *op_modal(ScryGlassDaemon *d, json_t *params, char *code, size_t cc, char *msg, size_t mc) {
    const char *action = json_string_value(json_object_get(params, "action"));
    if (!action) {
        scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_INVALID_ARG, "modal requires action accept|dismiss|click");
        return NULL;
    }
    if (!scry_glass_hid_gate(d, code, cc, msg, mc)) return NULL;
    ScryRect button = {0};
    bool has_button = false;
    if (scry_glass_ax_modal_button(d, action, json_string_value(json_object_get(params, "ref")), &button, &has_button, code, cc, msg, mc)) return NULL;
    bool ok = has_button ? scry_glass_hid_click_global(d, button.x + button.w / 2, button.y + button.h / 2, code, cc, msg, mc)
                         : scry_glass_hid_key_named(d, strcmp(action, "accept") ? "escape" : "return", code, cc, msg, mc);
    if (!ok) {
        scry_glass_hid_release_held(d);
        return NULL;
    }
    char kind[32];
    snprintf(kind, sizeof(kind), "modal.%s", action);
    emit_event(d, kind, has_button ? "button" : "key");
    return json_pack("{s:s,s:s,s:s,s:b}", "op", "modal", "action", action, "via", has_button ? "button" : "key", "modal_observed", 1);
}

static json_t *op_probe_forward(ScryGlassDaemon *d, const char *op, json_t *params, char *code, size_t cc, char *msg, size_t mc) {
    if (!scry_glass_bridge_connected(&d->bridge)) {
        if (!strcmp(op, "metrics") && !d->session_greybox) {
            json_t *axis = json_object_get(params, "axis");
            return json_pack("{s:O,s:b,s:s,s:o}", "axis", axis ? axis : json_null(), "checked", 0, "reason",
                             "metrics require an attached libscry_probe (grey-box)", "probe", scry_glass_bridge_status_json(&d->bridge));
        }
        scry_glass_set_error(code, cc, msg, mc, d->session_greybox ? SCRY_GLASS_ERR_PROBE_BRIDGE : SCRY_GLASS_ERR_UNSUPPORTED,
                             "%s requires an attached libscry_probe (grey-box)", op);
        return NULL;
    }
    json_t *forward = json_deep_copy(params);
    if (!strcmp(op, "clock")) {
        const char *action = json_string_value(json_object_get(params, "action"));
        if (!action) action = json_string_value(json_object_get(params, "op"));
        char mapped[32];
        if (!action || scry_glass_translate_clock_action(action, mapped, sizeof(mapped))) {
            json_decref(forward);
            scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_INVALID_ARG, "unknown clock action");
            return NULL;
        }
        json_object_set_new(forward, "action", json_string(mapped));
        json_object_set_new(forward, "op", json_string(mapped));
    }
    json_t *data = scry_glass_bridge_call(&d->bridge, op, forward, d->active_action_id, SCRY_GLASS_PROBE_TIMEOUT_MS, d->wake_fds[0], code, cc, msg,
                                          mc);
    json_decref(forward);
    if (data && !strcmp(op, "clock")) {
        const char *action = json_string_value(json_object_get(params, "action"));
        if (action && !strcmp(action, "freeze")) d->virtual_time = true;
        if (action && !strcmp(action, "resume")) d->virtual_time = false;
        d->bridge.schedule_observed = true;
    }
    if (data) json_object_set_new(data, "probe", scry_glass_bridge_status_json(&d->bridge));
    return data;
}

static bool is_hid_op(const char *op) {
    static const char *const ops[] = {"click", "down", "up", "hover", "press", "type", "drag", "scroll"};
    for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        if (!strcmp(op, ops[i])) return true;
    }
    return false;
}

static bool greybox_required_for(const char *op) {
    return strcmp(op, "quit") && strncmp(op, "lease.", 6) && strcmp(op, "ping");
}

static json_t *dispatch(ScryGlassEngine *eng, const char *op, json_t *params, bool *quit, char *code, size_t cc, char *msg, size_t mc) {
    ScryGlassDaemon *d = &eng->d;
    if (d->embedded_host && !scry_glass_embedded_op_allowed(op)) {
        scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_UNSUPPORTED, "op %s is not available in an embedded Scry.app host session", op);
        return NULL;
    }
    if (!scry_glass_session_gate(d, code, cc, msg, mc)) return NULL;
    if (d->embedded_host && d->session_greybox && !scry_glass_bridge_connected(&d->bridge) && greybox_required_for(op)) {
        scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_PROBE_BRIDGE,
                             "grey-box probe is disconnected; refusing a silent downgrade to black-box");
        return NULL;
    }
    scry_glass_tcc_preflight(&d->tcc);
    uint32_t missing = scry_glass_tcc_missing(&d->tcc, scry_glass_required_tcc_for_op(d->mode, attach_mode(d), op));
    if (missing) {
        char text[SCRY_MAX_TEXT];
        scry_glass_format_tcc_error(missing, text, sizeof(text));
        scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_TCC_DENIED, "%s", text);
        return NULL;
    }
    if (!strcmp(op, "ping")) {
        pid_t pid = d->embedded_host ? scry_glass_resolve_target(d) : d->target_pid;
        return json_pack("{s:s,s:i,s:i,s:I,s:s,s:s}", "status", "pong", "pid", (int)(pid > 0 ? pid : 0), "glass_pid", (int)getpid(),
                         "monotonic_ns", (json_int_t)scry_glass_now_uptime_ns(), "mode", scry_glass_mode_name(d->mode), "attach_mode",
                         scry_glass_attach_mode_name(attach_mode(d)));
    }
    if (!strcmp(op, "doctor")) return scry_glass_engine_doctor_json(eng);
    if (!strcmp(op, "see")) return with_fidelity(d, scry_glass_ax_see(d, params, code, cc, msg, mc));
    if (!strcmp(op, "look")) return with_fidelity(d, scry_glass_look(d, params, code, cc, msg, mc));
    if (!strcmp(op, "film")) return with_fidelity(d, scry_glass_film(d, params, code, cc, msg, mc));
    if (is_hid_op(op)) {
        json_t *data = scry_glass_hid_perform(d, op, params, code, cc, msg, mc);
        if (data) {
            char kind[32];
            snprintf(kind, sizeof(kind), "hid.%s", op);
            emit_event(d, kind, json_is_true(json_object_get(data, "routing_observed")) ? "routed" : "posted");
        }
        return with_fidelity(d, data);
    }
    if (!strcmp(op, "resize")) {
        if (!scry_glass_hid_gate(d, code, cc, msg, mc)) return NULL;
        return with_fidelity(d, scry_glass_ax_resize(d, params, code, cc, msg, mc));
    }
    if (!strcmp(op, "modal")) return with_fidelity(d, op_modal(d, params, code, cc, msg, mc));
    if (!strcmp(op, "clock") || !strcmp(op, "metrics")) return with_fidelity(d, op_probe_forward(d, op, params, code, cc, msg, mc));
    if (!strncmp(op, "lease.", 6)) return op_lease(d, op, params, code, cc, msg, mc);
    if (!strcmp(op, "attach")) return op_attach(d, params, code, cc, msg, mc);
    if (!strcmp(op, "quit")) {
        *quit = true;
        return json_pack("{s:s}", "status", "bye");
    }
    scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_UNSUPPORTED, "unsupported op %s", op);
    return NULL;
}

static bool handle_line(ScryGlassEngine *eng, int fd, const char *line, size_t len) {
    ScryGlassDaemon *d = &eng->d;
    int64_t id = -1;
    uint64_t action = 0;
    char op[64], code[64], msg[SCRY_MAX_TEXT];
    char *params_text = NULL;
    char *reply = NULL;
    bool quit = false;
    if (scry_glass_parse_request_line(line, len, &id, &action, op, sizeof(op), &params_text, code, sizeof(code), msg, sizeof(msg))) {
        reply = scry_glass_encode_reply_err(id, 0, code, msg);
    } else {
        json_t *params = json_loads(params_text, 0, NULL);
        d->active_action_id = action;
        code[0] = msg[0] = '\0';
        json_t *data = dispatch(eng, op, params, &quit, code, sizeof(code), msg, sizeof(msg));
        json_decref(params);
        if (data) {
            char *text = json_dumps(data, JSON_COMPACT);
            reply = text ? scry_glass_encode_reply_ok(id, action, text) : NULL;
            free(text);
            json_decref(data);
        }
        if (!reply) reply = scry_glass_encode_reply_err(id, action, code[0] ? code : SCRY_GLASS_ERR_HID_FAILED, msg[0] ? msg : "operation failed");
    }
    free(params_text);
    if (reply) scry_glass_write_all(fd, reply, strlen(reply), SCRY_GLASS_IO_TIMEOUT_MS);
    free(reply);
    return quit;
}

void scry_glass_engine_tick(ScryGlassEngine *eng) {
    ScryGlassDaemon *d = &eng->d;
    if (d->tick_hook) d->tick_hook();
    uint64_t now = scry_glass_now_monotonic_ns();
    if (d->mode == SCRY_GLASS_MODE_HOST_LEASE) {
        pthread_mutex_lock(&d->lease_mutex);
        bool expired = scry_glass_lease_expire_if_due(&d->lease, now);
        pthread_mutex_unlock(&d->lease_mutex);
        if (expired) {
            atomic_store(&d->cancel_gesture, true);
            scry_glass_hid_release_held(d);
            emit_event(d, "lease.expired", "ttl elapsed");
            if (d->embedded_host) internal_cancel(d, SCRY_GLASS_ERR_HOST_LEASE_EXPIRED, "host lease expired");
        }
    }
    uint64_t grant = atomic_load(&d->grant_expires_ns);
    if (d->embedded_host && grant && now >= grant) internal_cancel(d, SCRY_GLASS_ERR_HOST_AUTH_EXPIRED, "host authorization grant expired");
    if (atomic_exchange(&d->pause_pending, false)) emit_event(d, "lease.paused", scry_glass_pause_reason_name(d->lease.pause_reason));
}

static void service_bridge(ScryGlassDaemon *d, bool listen_ready, bool fd_ready) {
    char err[SCRY_MAX_TEXT] = "";
    if (listen_ready || (fd_ready && !d->bridge.hello)) {
        pid_t expect = scry_glass_resolve_target(d);
        int rc = scry_glass_bridge_service(&d->bridge, expect > 0 ? expect : 0, 0, d->wake_fds[0], err, sizeof(err));
        if (rc < 0) emit_event(d, "probe.rejected", err);
        else if (scry_glass_bridge_connected(&d->bridge)) emit_event(d, "probe.attached", "libscry_probe hello verified");
    } else if (fd_ready) {
        if (scry_glass_bridge_drain(&d->bridge) < 0) {
            emit_event(d, "probe.detached", "libscry_probe disconnected");
            if (d->embedded_host && d->session_greybox) {
                internal_cancel(d, SCRY_GLASS_ERR_PROBE_BRIDGE, "libscry_probe disconnected; a grey-box session never downgrades to black-box");
            }
        }
    }
}

int scry_glass_engine_serve_standalone(ScryGlassEngine *eng, int fd) {
    ScryGlassDaemon *d = &eng->d;
    d->client_fd = fd;
    if (send_json(fd, hello_json(eng)) != 0) {
        d->client_fd = -1;
        return -1;
    }
    ScryGlassLineBuf lb = {0};
    int rc = 0;
    while (!atomic_load(&d->stop)) {
        struct pollfd fds[4];
        nfds_t n = 0;
        int bl = -1, bf = -1;
        fds[n++] = (struct pollfd){fd, POLLIN, 0};
        fds[n++] = (struct pollfd){d->wake_fds[0], POLLIN, 0};
        if (d->bridge.listen_fd >= 0 && d->bridge.fd < 0) {
            bl = (int)n;
            fds[n++] = (struct pollfd){d->bridge.listen_fd, POLLIN, 0};
        }
        if (d->bridge.fd >= 0) {
            bf = (int)n;
            fds[n++] = (struct pollfd){d->bridge.fd, POLLIN, 0};
        }
        int pr = poll(fds, n, 50);
        if (pr < 0 && errno != EINTR) break;
        if (fds[1].revents) drain_wake(d);
        scry_glass_engine_tick(eng);
        service_bridge(d, bl >= 0 && fds[bl].revents, bf >= 0 && fds[bf].revents);
        if (pr <= 0 || !(fds[0].revents & (POLLIN | POLLHUP | POLLERR))) continue;
        int got = scry_glass_linebuf_fill(fd, &lb, SCRY_MAX_LINE_BYTES);
        if (got == 0 || (got < 0 && got != -EAGAIN)) {
            rc = got == 0 ? 0 : got;
            break;
        }
        char *line = NULL;
        size_t len = 0;
        bool quit = false;
        while (!quit && scry_glass_linebuf_take(&lb, &line, &len) == 1) {
            quit = handle_line(eng, fd, line, len);
            free(line);
        }
        if (quit) {
            atomic_store(&d->stop, true);
            break;
        }
    }
    scry_glass_linebuf_free(&lb);
    d->client_fd = -1;
    return rc;
}

void scry_glass_engine_request_stop(ScryGlassEngine *eng) {
    atomic_store(&eng->d.stop, true);
    if (eng->d.wake_fds[1] >= 0) {
        ssize_t n = write(eng->d.wake_fds[1], "s", 1);
        (void)n;
    }
}

bool scry_glass_engine_stopping(ScryGlassEngine *eng) {
    return atomic_load(&eng->d.stop);
}

ScryGlassDaemon *scry_glass_engine_daemon(ScryGlassEngine *eng) {
    return &eng->d;
}

static int make_wake_pipe(int fds[2]) {
    if (pipe(fds) != 0) return -errno;
    for (int i = 0; i < 2; i++) {
        int fl = fcntl(fds[i], F_GETFL);
        if (fl < 0 || fcntl(fds[i], F_SETFL, fl | O_NONBLOCK) < 0 || fcntl(fds[i], F_SETFD, FD_CLOEXEC) < 0) {
            int e = errno;
            close(fds[0]);
            close(fds[1]);
            fds[0] = fds[1] = -1;
            return -e;
        }
    }
    return 0;
}

ScryGlassEngine *scry_glass_engine_create(const ScryGlassEngineConfig *cfg, char *err, size_t err_cap) {
    if (!cfg) {
        copy_text(err, err_cap, "engine config is required");
        return NULL;
    }
    if (cfg->embedded_host && cfg->mode != SCRY_GLASS_MODE_HOST_LEASE) {
        copy_text(err, err_cap, "an embedded host engine must run in host-lease mode");
        return NULL;
    }
    ScryGlassEngine *eng = calloc(1, sizeof(*eng));
    if (!eng) {
        copy_text(err, err_cap, "out of memory");
        return NULL;
    }
    ScryGlassDaemon *d = &eng->d;
    d->client_fd = -1;
    d->evidence_dir_fd = -1;
    d->session_cancel_fd = -1;
    d->wake_fds[0] = d->wake_fds[1] = -1;
    d->mode = cfg->mode;
    d->embedded_host = cfg->embedded_host;
    d->opt_in_host_lease = cfg->opt_in_host_lease;
    d->lease_ttl_ms = cfg->default_ttl_ms ? cfg->default_ttl_ms : SCRY_GLASS_DEFAULT_LEASE_TTL_MS;
    pthread_mutex_init(&d->lease_mutex, NULL);
    pthread_mutex_init(&d->term_mutex, NULL);
    pthread_mutex_init(&d->hid_lock, NULL);
    pthread_mutex_init(&d->tap_lock, NULL);
    pthread_mutex_init(&d->tap_start_mu, NULL);
    pthread_cond_init(&d->tap_start_cv, NULL);
    pthread_mutex_init(&eng->mu, NULL);
    pthread_cond_init(&eng->cv, NULL);
    atomic_init(&d->tap_loop, NULL);
    scry_glass_bridge_init(&d->bridge);
    scry_glass_lease_init(&d->lease, cfg->lease_lock_path);
    int rc = make_wake_pipe(d->wake_fds);
    if (rc) {
        snprintf(err, err_cap, "wake pipe: %s", strerror(-rc));
        scry_glass_engine_destroy(eng);
        return NULL;
    }
    uint64_t sec = 0, usec = 0;
    if (scry_proc_identity(getpid(), eng->self_path, sizeof(eng->self_path), &sec, &usec) != 0) eng->self_path[0] = '\0';
    NSString *bundle = NSBundle.mainBundle.bundleIdentifier;
    if (bundle.length) copy_text(eng->self_bundle_id, sizeof(eng->self_bundle_id), bundle.UTF8String);
    scry_glass_tcc_preflight(&d->tcc);
    scry_glass_display_query(d);
    return eng;
}

static void teardown_session(ScryGlassEngine *eng) {
    ScryGlassDaemon *d = &eng->d;
    scry_glass_hid_release_held(d);
    scry_glass_tap_stop(d);
    pthread_mutex_lock(&d->lease_mutex);
    scry_glass_lease_force_release(&d->lease);
    pthread_mutex_unlock(&d->lease_mutex);
    scry_glass_bridge_close(&d->bridge);
    scry_glass_bridge_init(&d->bridge);
    if (eng->probe_dir_owned) scry_glass_host_cleanup_probe_dir(d->probe_dir, d->probe_socket);
    eng->probe_dir_owned = false;
    d->probe_dir[0] = '\0';
    d->probe_socket[0] = '\0';
    scry_glass_refs_clear(d);
    if (d->evidence_dir_fd >= 0) close(d->evidence_dir_fd);
    d->evidence_dir_fd = -1;
    d->evidence_dir[0] = '\0';
    d->bound_pid = 0;
    d->target_pid = 0;
    d->bound_start_sec = 0;
    d->bound_start_usec = 0;
    d->bound_binary[0] = '\0';
    d->bundle_id[0] = '\0';
    d->sandbox_mode[0] = '\0';
    d->session_greybox = false;
    d->target_lost = false;
    d->capture_rect_valid = false;
    atomic_store(&d->grant_expires_ns, 0);
    atomic_store(&d->cancelled, false);
    atomic_store(&d->cancel_gesture, false);
    pthread_mutex_lock(&d->term_mutex);
    d->termination_code[0] = '\0';
    d->termination_msg[0] = '\0';
    pthread_mutex_unlock(&d->term_mutex);
    drain_wake(d);
    eng->attached = false;
    if (eng->session_active) {
        pthread_mutex_lock(&g_process_session_mu);
        if (g_process_session_owner == eng) g_process_session_owner = NULL;
        pthread_mutex_unlock(&g_process_session_mu);
    }
    eng->session_active = false;
}

void scry_glass_engine_end_session(ScryGlassEngine *eng) {
    if (!eng) return;
    pthread_mutex_lock(&eng->mu);
    if (eng->serving) {
        internal_cancel(&eng->d, SCRY_GLASS_ERR_CANCELLED, "session ended by the host");
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        uint64_t ns = (uint64_t)until.tv_nsec + END_SESSION_WAIT_NS;
        until.tv_sec += (time_t)(ns / 1000000000ULL);
        until.tv_nsec = (long)(ns % 1000000000ULL);
        while (eng->serving) {
            if (pthread_cond_timedwait(&eng->cv, &eng->mu, &until) == ETIMEDOUT) break;
        }
    }
    bool still_serving = eng->serving;
    pthread_mutex_unlock(&eng->mu);
    if (still_serving) return;
    teardown_session(eng);
}

int scry_glass_engine_start_standalone(ScryGlassEngine *eng, char *code, size_t cc, char *msg, size_t mc) {
    ScryGlassDaemon *d = &eng->d;
    char err[SCRY_MAX_TEXT] = "";
    if (scry_glass_hid_init(d, err, sizeof(err))) {
        scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_HID_FAILED, "%s", err);
        return 4;
    }
    if (d->tcc.listen_event) scry_glass_tap_start(d, err, sizeof(err));
    else snprintf(d->tap_error, sizeof(d->tap_error), "Input Monitoring (ListenEvent) not granted; no human-input tap");
    if (d->mode == SCRY_GLASS_MODE_HOST_LEASE) {
        scry_glass_tap_refresh(d);
        pthread_mutex_lock(&d->lease_mutex);
        int rc = scry_glass_lease_acquire(&d->lease, d->lease_owner, d->opt_in_host_lease, scry_glass_now_monotonic_ns(), d->lease_ttl_ms, code, cc,
                                          msg, mc);
        pthread_mutex_unlock(&d->lease_mutex);
        if (rc) return 3;
        scry_glass_tap_refresh(d);
    }
    if (d->probe_socket[0]) {
        if (scry_glass_bridge_listen(&d->bridge, d->probe_socket, err, sizeof(err))) {
            scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_PROBE_BRIDGE, "%s", err);
            return 4;
        }
        attach_sink(d);
    }
    return 0;
}

void scry_glass_engine_shutdown_standalone(ScryGlassEngine *eng) {
    ScryGlassDaemon *d = &eng->d;
    scry_glass_hid_release_held(d);
    scry_glass_tap_stop(d);
    pthread_mutex_lock(&d->lease_mutex);
    scry_glass_lease_force_release(&d->lease);
    pthread_mutex_unlock(&d->lease_mutex);
    scry_glass_bridge_close(&d->bridge);
    scry_glass_refs_clear(d);
    if (d->evidence_dir_fd >= 0) close(d->evidence_dir_fd);
    d->evidence_dir_fd = -1;
}

void scry_glass_engine_destroy(ScryGlassEngine *eng) {
    if (!eng) return;
    ScryGlassDaemon *d = &eng->d;
    pthread_mutex_lock(&eng->mu);
    if (eng->serving) {
        internal_cancel(d, SCRY_GLASS_ERR_CANCELLED, "session ended by engine destroy");
        while (eng->serving) {
            pthread_cond_wait(&eng->cv, &eng->mu);
        }
    }
    pthread_mutex_unlock(&eng->mu);
    teardown_session(eng);
    scry_glass_engine_shutdown_standalone(eng);
    scry_glass_hid_destroy(d);
    for (int i = 0; i < 2; i++) {
        if (d->wake_fds[i] >= 0) close(d->wake_fds[i]);
        d->wake_fds[i] = -1;
    }
    pthread_cond_destroy(&eng->cv);
    pthread_mutex_destroy(&eng->mu);
    pthread_cond_destroy(&d->tap_start_cv);
    pthread_mutex_destroy(&d->tap_start_mu);
    pthread_mutex_destroy(&d->tap_lock);
    pthread_mutex_destroy(&d->hid_lock);
    pthread_mutex_destroy(&d->term_mutex);
    pthread_mutex_destroy(&d->lease_mutex);
    free(eng);
}

uint64_t scry_glass_engine_now_ns(void) {
    return scry_glass_now_monotonic_ns();
}

void scry_glass_engine_query_readiness(ScryGlassHostReadiness *out) {
    if (out) scry_glass_readiness_query(out, 0);
}

char *scry_glass_engine_readiness_json_alloc(void) {
    ScryGlassHostReadiness r;
    scry_glass_readiness_query(&r, 0);
    json_t *j = scry_glass_readiness_json(&r);
    char *text = j ? json_dumps(j, JSON_COMPACT) : NULL;
    json_decref(j);
    return text;
}

char *scry_glass_engine_lease_json_alloc(ScryGlassEngine *eng) {
    if (!eng) return NULL;
    json_t *j = lease_json(&eng->d);
    char *text = j ? json_dumps(j, JSON_COMPACT) : NULL;
    json_decref(j);
    return text;
}

static bool normalize_sandbox(const char *in, char *out, size_t cap) {
    if (!in || !in[0] || !strcmp(in, "none") || !strcmp(in, "off")) copy_text(out, cap, "none");
    else if (!strcmp(in, "deny-default") || !strcmp(in, "deny")) copy_text(out, cap, "deny-default");
    else if (!strcmp(in, "observe") || !strcmp(in, "record")) copy_text(out, cap, "observe");
    else return false;
    return true;
}

static int host_gate(ScryGlassDaemon *d, char *code, size_t cc, char *msg, size_t mc) {
    scry_glass_tcc_preflight(&d->tcc);
    uint32_t missing = scry_glass_tcc_missing(&d->tcc, serve_required_mask(d));
    if (missing) {
        char text[SCRY_MAX_TEXT];
        scry_glass_format_tcc_error(missing, text, sizeof(text));
        return scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_TCC_DENIED, "%s", text);
    }
    if (!scry_glass_availability_gate(d, code, cc, msg, mc)) return -1;
    return 0;
}

static int open_probe_listener(ScryGlassEngine *eng, const char *requested, char *code, size_t cc, char *msg, size_t mc) {
    ScryGlassDaemon *d = &eng->d;
    char err[SCRY_MAX_TEXT] = "";
    if (requested && requested[0]) {
        if (requested[0] != '/' || strlen(requested) >= SCRY_GLASS_HOST_SUN_PATH_CAP) {
            return scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_INVALID_ARG, "probe socket path must be absolute and < %u bytes",
                                        SCRY_GLASS_HOST_SUN_PATH_CAP);
        }
        copy_text(d->probe_socket, sizeof(d->probe_socket), requested);
        d->probe_dir[0] = '\0';
        eng->probe_dir_owned = false;
    } else {
        char runtime[SCRY_MAX_PATH];
        int rc = scry_glass_host_default_dir(runtime, sizeof(runtime));
        if (rc < 0) return scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_PROBE_BRIDGE, "no usable host runtime dir: %s", strerror(-rc));
        rc = scry_glass_host_create_probe_dir(runtime, d->probe_dir, sizeof(d->probe_dir), d->probe_socket, sizeof(d->probe_socket), err, sizeof(err));
        if (rc) return scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_PROBE_BRIDGE, "%s", err[0] ? err : "cannot create probe dir");
        eng->probe_dir_owned = true;
    }
    scry_glass_bridge_init(&d->bridge);
    scry_glass_bridge_expect_sandbox(&d->bridge, d->sandbox_mode);
    if (scry_glass_bridge_listen(&d->bridge, d->probe_socket, err, sizeof(err)) < 0) {
        if (eng->probe_dir_owned) scry_glass_host_cleanup_probe_dir(d->probe_dir, NULL);
        eng->probe_dir_owned = false;
        return scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_PROBE_BRIDGE, "%s", err[0] ? err : "probe listen failed");
    }
    attach_sink(d);
    return 0;
}

static int require_tap(ScryGlassDaemon *d, char *code, size_t cc, char *msg, size_t mc) {
    char err[SCRY_MAX_TEXT] = "";
    if (!scry_glass_tap_demonstrated(d) && scry_glass_tap_start(d, err, sizeof(err)) != 0) {
        return scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_HOST_LEASE_PAUSED, "human-input tap unavailable: %s", err);
    }
    scry_glass_tap_refresh(d);
    if (!scry_glass_tap_demonstrated(d)) {
        return scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_HOST_LEASE_PAUSED, "human-input tap lacks a verified keyboard mask: %s",
                                    d->tap_error[0] ? d->tap_error : "unverified");
    }
    return 0;
}

static int lease_ready(ScryGlassDaemon *d, char *code, size_t cc, char *msg, size_t mc) {
    pthread_mutex_lock(&d->lease_mutex);
    int rc = scry_glass_lease_check_actuation(&d->lease, d->lease_owner, scry_glass_now_monotonic_ns(), code, cc, msg, mc);
    pthread_mutex_unlock(&d->lease_mutex);
    return rc;
}

int scry_glass_engine_begin_session(
    ScryGlassEngine *eng,
    const char *session_owner,
    const char *target_binary,
    const char *attach_mode_text,
    const char *sandbox_mode,
    const char *probe_socket_path,
    const char *evidence_dir,
    uint64_t lease_ttl_ms,
    uint64_t grant_expires_ns,
    char *code,
    size_t cc,
    char *msg,
    size_t mc
) {
    if (code && cc) code[0] = '\0';
    if (msg && mc) msg[0] = '\0';
    if (!eng || !eng->d.embedded_host) return scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_INVALID_ARG, "begin_session requires an embedded engine");
    ScryGlassDaemon *d = &eng->d;
    pthread_mutex_lock(&eng->mu);
    bool busy = eng->session_active || eng->serving;
    pthread_mutex_unlock(&eng->mu);
    if (busy) return scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_HOST_LEASE_BUSY, "a host session is already active");
    pthread_mutex_lock(&g_process_session_mu);
    bool taken = g_process_session_owner != NULL && g_process_session_owner != eng;
    if (!taken) g_process_session_owner = eng;
    pthread_mutex_unlock(&g_process_session_mu);
    if (taken) return scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_HOST_LEASE_BUSY, "another engine in this process owns the host session");
    eng->session_active = true;
    eng->attached = false;
    atomic_store(&d->cancelled, false);
    atomic_store(&d->cancel_gesture, false);
    atomic_store(&d->stop, false);
    drain_wake(d);
    pthread_mutex_lock(&d->term_mutex);
    d->termination_code[0] = '\0';
    d->termination_msg[0] = '\0';
    pthread_mutex_unlock(&d->term_mutex);
    int rc = -1;
    uint64_t now = scry_glass_now_monotonic_ns();
    if (!session_owner || !session_owner[0] || strlen(session_owner) >= sizeof(d->lease_owner)) {
        scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_INVALID_ARG, "session owner must be a non-empty id shorter than %zu bytes",
                             sizeof(d->lease_owner));
        goto fail;
    }
    if (!grant_expires_ns || grant_expires_ns <= now) {
        scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_HOST_AUTH_EXPIRED, "host authorization grant is expired or missing");
        goto fail;
    }
    atomic_store(&d->grant_expires_ns, grant_expires_ns);
    if (!attach_mode_text || (strcmp(attach_mode_text, "greybox") && strcmp(attach_mode_text, "blackbox"))) {
        scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_INVALID_ARG, "attach_mode must be greybox or blackbox");
        goto fail;
    }
    d->session_greybox = !strcmp(attach_mode_text, "greybox");
    if (!normalize_sandbox(sandbox_mode, d->sandbox_mode, sizeof(d->sandbox_mode))) {
        scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_INVALID_ARG, "sandbox_mode must be deny-default, observe or none");
        goto fail;
    }
    if (scry_glass_sandbox_mode_requires_probe(d->sandbox_mode) && !d->session_greybox) {
        scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_INVALID_ARG,
                             "sandbox_mode %s can only be verified through a grey-box probe hello", d->sandbox_mode);
        goto fail;
    }
    char canon[PATH_MAX];
    struct stat st;
    if (!target_binary || !realpath(target_binary, canon) || strlen(canon) >= sizeof(d->bound_binary) || stat(canon, &st) != 0 || !S_ISREG(st.st_mode)) {
        scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_INVALID_ARG, "target binary %s is not an existing regular file",
                             target_binary ? target_binary : "(null)");
        goto fail;
    }
    const char *why = scry_glass_target_path_forbidden_reason(canon, eng->self_path);
    if (why) {
        scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_HOST_TARGET_FORBIDDEN, "%s: %s", why, canon);
        goto fail;
    }
    copy_text(d->bound_binary, sizeof(d->bound_binary), canon);
    if (host_gate(d, code, cc, msg, mc)) goto fail;
    char err[SCRY_MAX_TEXT] = "";
    int fd = scry_glass_open_evidence_dir(evidence_dir, err, sizeof(err));
    if (fd < 0) {
        scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_INVALID_ARG, "%s", err);
        goto fail;
    }
    d->evidence_dir_fd = fd;
    copy_text(d->evidence_dir, sizeof(d->evidence_dir), evidence_dir);
    if (scry_glass_hid_init(d, err, sizeof(err))) {
        scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_HID_FAILED, "%s", err);
        goto fail;
    }
    uint64_t ttl = lease_ttl_ms ? lease_ttl_ms : d->lease_ttl_ms;
    if (ttl > SCRY_GLASS_HOST_MAX_TTL_MS) ttl = SCRY_GLASS_HOST_MAX_TTL_MS;
    uint64_t grant_ms = (grant_expires_ns - now) / 1000000ULL;
    if (ttl > grant_ms) ttl = grant_ms ? grant_ms : 1;
    copy_text(d->lease_owner, sizeof(d->lease_owner), session_owner);
    d->opt_in_host_lease = true;
    pthread_mutex_lock(&d->lease_mutex);
    rc = scry_glass_lease_acquire(&d->lease, session_owner, true, now, ttl, code, cc, msg, mc);
    if (!rc) scry_glass_lease_clamp_expiry(&d->lease, grant_expires_ns);
    pthread_mutex_unlock(&d->lease_mutex);
    if (rc) goto fail;
    rc = -1;
    if (require_tap(d, code, cc, msg, mc)) goto fail;
    if (lease_ready(d, code, cc, msg, mc)) goto fail;
    if (d->session_greybox && open_probe_listener(eng, probe_socket_path, code, cc, msg, mc)) goto fail;
    d->generation++;
    return 0;
fail:
    teardown_session(eng);
    return -1;
}

int scry_glass_engine_probe_socket_copy(ScryGlassEngine *eng, char *out, size_t out_cap) {
    if (!eng || !out || out_cap == 0) return -EINVAL;
    out[0] = '\0';
    if (!eng->session_active || !eng->d.session_greybox || !eng->d.probe_socket[0]) return -ENOENT;
    if (strlen(eng->d.probe_socket) >= out_cap) return -ENAMETOOLONG;
    copy_text(out, out_cap, eng->d.probe_socket);
    return 0;
}

int scry_glass_engine_begin_reload(
    ScryGlassEngine *eng,
    const char *new_probe_socket_path,
    uint64_t grant_expires_ns,
    char *code,
    size_t cc,
    char *msg,
    size_t mc
) {
    if (code && cc) code[0] = '\0';
    if (msg && mc) msg[0] = '\0';
    if (!eng) return scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_INVALID_ARG, "engine is null");
    ScryGlassDaemon *d = &eng->d;
    pthread_mutex_lock(&eng->mu);
    bool ok = eng->session_active && !eng->serving;
    pthread_mutex_unlock(&eng->mu);
    if (!ok) return scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_INVALID_ARG, "begin_reload requires an active, idle host session");
    if (!scry_glass_session_gate(d, code, cc, msg, mc)) return -1;
    uint64_t now = scry_glass_now_monotonic_ns();
    if (!grant_expires_ns || grant_expires_ns <= now) {
        return scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_HOST_AUTH_EXPIRED, "host authorization grant is expired or missing");
    }
    atomic_store(&d->grant_expires_ns, grant_expires_ns);
    if (host_gate(d, code, cc, msg, mc)) return -1;
    if (require_tap(d, code, cc, msg, mc)) return -1;
    pthread_mutex_lock(&d->lease_mutex);
    scry_glass_lease_clamp_expiry(&d->lease, grant_expires_ns);
    pthread_mutex_unlock(&d->lease_mutex);
    if (lease_ready(d, code, cc, msg, mc)) return -1;
    scry_glass_hid_release_held(d);
    scry_glass_bridge_close(&d->bridge);
    if (eng->probe_dir_owned) scry_glass_host_cleanup_probe_dir(d->probe_dir, d->probe_socket);
    eng->probe_dir_owned = false;
    d->probe_dir[0] = '\0';
    d->probe_socket[0] = '\0';
    scry_glass_bridge_init(&d->bridge);
    reset_evidence(d);
    d->bound_pid = 0;
    d->target_pid = 0;
    d->bound_start_sec = 0;
    d->bound_start_usec = 0;
    d->bundle_id[0] = '\0';
    d->target_lost = false;
    eng->attached = false;
    if (d->session_greybox && open_probe_listener(eng, new_probe_socket_path, code, cc, msg, mc)) return -1;
    return 0;
}

int scry_glass_engine_attach_target(
    ScryGlassEngine *eng,
    pid_t target_pid,
    const char *expected_binary,
    int timeout_ms,
    int cancel_wake_fd,
    char *code,
    size_t cc,
    char *msg,
    size_t mc
) {
    if (code && cc) code[0] = '\0';
    if (msg && mc) msg[0] = '\0';
    if (!eng) return scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_INVALID_ARG, "engine is null");
    ScryGlassDaemon *d = &eng->d;
    pthread_mutex_lock(&eng->mu);
    bool ok = eng->session_active && !eng->serving && !eng->attached;
    pthread_mutex_unlock(&eng->mu);
    if (!ok) return scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_INVALID_ARG, "attach_target requires an active, unattached host session");
    if (fd_readable(cancel_wake_fd)) internal_cancel(d, SCRY_GLASS_ERR_CANCELLED, "attach cancelled by the host");
    if (!scry_glass_session_gate(d, code, cc, msg, mc)) return -1;
    if (target_pid <= 1 || target_pid == getpid()) {
        return scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_HOST_TARGET_FORBIDDEN, "%s",
                                    scry_glass_target_forbidden_reason(target_pid, getpid(), d->bound_binary, eng->self_path, NULL, NULL));
    }
    char path[SCRY_MAX_PATH];
    uint64_t sec = 0, usec = 0;
    if (scry_proc_identity(target_pid, path, sizeof(path), &sec, &usec) != 0) {
        return scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_TARGET_MISSING, "target pid %d is not running", (int)target_pid);
    }
    if (expected_binary && expected_binary[0]) {
        char want[PATH_MAX];
        if (!realpath(expected_binary, want) || strcmp(want, d->bound_binary)) {
            return scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_HOST_AUTH_SCOPE_MISMATCH,
                                        "expected binary %s is outside the authorized target %s", expected_binary, d->bound_binary);
        }
    }
    if (strcmp(path, d->bound_binary)) {
        return scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_HOST_AUTH_SCOPE_MISMATCH, "pid %d executes %s, but the grant covers %s",
                                    (int)target_pid, path, d->bound_binary);
    }
    char bundle[SCRY_MAX_ID] = "";
    NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:target_pid];
    if (app.bundleIdentifier.length) copy_text(bundle, sizeof(bundle), app.bundleIdentifier.UTF8String);
    const char *why = scry_glass_target_forbidden_reason(target_pid, getpid(), path, eng->self_path, bundle, eng->self_bundle_id);
    if (why) return scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_HOST_TARGET_FORBIDDEN, "%s (pid %d, %s)", why, (int)target_pid, path);
    d->bound_pid = target_pid;
    d->target_pid = target_pid;
    d->bound_start_sec = sec;
    d->bound_start_usec = usec;
    d->target_lost = false;
    copy_text(d->bundle_id, sizeof(d->bundle_id), bundle);
    if (d->session_greybox) {
        char err[SCRY_MAX_TEXT] = "";
        int wait = timeout_ms > 0 ? (timeout_ms > 60000 ? 60000 : timeout_ms) : SCRY_GLASS_PROBE_TIMEOUT_MS;
        int rc = wait_probe(d, wait, cancel_wake_fd, err, sizeof(err));
        if (rc == -ECANCELED) {
            scry_glass_session_gate(d, code, cc, msg, mc);
            goto unbind;
        }
        if (rc != 1) {
            scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_PROBE_BRIDGE, "%s",
                                 err[0] ? err : "no verified libscry_probe hello from the bound target before the deadline");
            goto unbind;
        }
        if (!scry_glass_bound_identity_valid(d) || d->bridge.peer_pid != target_pid) {
            scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_TARGET_STALE, "target pid %d changed identity during probe attach", (int)target_pid);
            goto unbind;
        }
    }
    if (!scry_glass_session_gate(d, code, cc, msg, mc)) goto unbind;
    if (d->tcc.accessibility && scry_glass_ax_focus_target(d) == 0) {
        uint64_t deadline = scry_glass_now_monotonic_ns() + 150ULL * 1000000ULL;
        while (scry_glass_focused_pid() != target_pid && scry_glass_now_monotonic_ns() < deadline) {
            if (fd_readable(cancel_wake_fd)) {
                internal_cancel(d, SCRY_GLASS_ERR_CANCELLED, "attach cancelled by the host");
                break;
            }
            struct pollfd pfd = {.fd = cancel_wake_fd, .events = POLLIN};
            poll(cancel_wake_fd >= 0 ? &pfd : NULL, cancel_wake_fd >= 0 ? 1 : 0, 15);
        }
        if (!scry_glass_session_gate(d, code, cc, msg, mc)) goto unbind;
    }
    scry_glass_resolve_capture_rect(d);
    scry_glass_display_query(d);
    eng->attached = true;
    return 0;
unbind:
    scry_glass_bridge_disconnect(&d->bridge);
    d->bound_pid = 0;
    d->target_pid = 0;
    d->bound_start_sec = 0;
    d->bound_start_usec = 0;
    return -1;
}

char *scry_glass_engine_hello_json_alloc(ScryGlassEngine *eng) {
    if (!eng || (eng->d.embedded_host && !eng->attached)) return NULL;
    json_t *hello = hello_json(eng);
    char *text = hello ? json_dumps(hello, JSON_COMPACT) : NULL;
    json_decref(hello);
    return text;
}

void scry_glass_engine_cancel(ScryGlassEngine *eng, const char *code, const char *msg) {
    if (eng) internal_cancel(&eng->d, code, msg);
}

bool scry_glass_engine_termination_copy(ScryGlassEngine *eng, char *code, size_t cc, char *msg, size_t mc) {
    if (!eng) return false;
    ScryGlassDaemon *d = &eng->d;
    pthread_mutex_lock(&d->term_mutex);
    bool has = d->termination_code[0] != '\0';
    copy_text(code, cc, d->termination_code);
    copy_text(msg, mc, d->termination_msg);
    pthread_mutex_unlock(&d->term_mutex);
    return has;
}

bool scry_glass_engine_session_active(ScryGlassEngine *eng) {
    if (!eng) return false;
    pthread_mutex_lock(&eng->mu);
    bool active = eng->session_active;
    pthread_mutex_unlock(&eng->mu);
    return active;
}

static bool is_control_frame(const char *line, size_t len, bool *reload) {
    json_t *frame = json_loadb(line, len, 0, NULL);
    const char *op = json_string_value(json_object_get(frame, "op"));
    const char *type = json_string_value(json_object_get(frame, "type"));
    const char *name = op && !strncmp(op, "session.", 8) ? op : type && !strncmp(type, "session.", 8) ? type : NULL;
    bool control = name != NULL;
    *reload = control && !strcmp(name, "session.begin_reload");
    json_decref(frame);
    return control;
}

static void terminate_now(ScryGlassDaemon *d, int fd) {
    char code[64], msg[SCRY_MAX_TEXT];
    pthread_mutex_lock(&d->term_mutex);
    copy_text(code, sizeof(code), d->termination_code[0] ? d->termination_code : SCRY_GLASS_ERR_CANCELLED);
    copy_text(msg, sizeof(msg), d->termination_msg[0] ? d->termination_msg : "session cancelled");
    pthread_mutex_unlock(&d->term_mutex);
    scry_glass_hid_release_held(d);
    scry_glass_tap_stop(d);
    pthread_mutex_lock(&d->lease_mutex);
    scry_glass_lease_force_release(&d->lease);
    pthread_mutex_unlock(&d->lease_mutex);
    send_json(fd, json_pack("{s:i,s:s,s:s,s:s}", "v", SCRY_IPC_VERSION, "type", "host_terminated", "reason_code", code, "message", msg));
}

static void run_guard(ScryGlassDaemon *d, ScryGlassSessionGuardFn guard_fn, void *guard_ctx) {
    if (!guard_fn) return;
    uint64_t grant = atomic_load(&d->grant_expires_ns);
    char code[64] = "", msg[SCRY_MAX_TEXT] = "";
    if (!guard_fn(guard_ctx, &grant, code, sizeof(code), msg, sizeof(msg))) {
        internal_cancel(d, code[0] ? code : SCRY_GLASS_ERR_HOST_AUTH_REVOKED, msg[0] ? msg : "host authorization is no longer valid");
        return;
    }
    if (grant) {
        atomic_store(&d->grant_expires_ns, grant);
        pthread_mutex_lock(&d->lease_mutex);
        scry_glass_lease_clamp_expiry(&d->lease, grant);
        pthread_mutex_unlock(&d->lease_mutex);
    }
}

int scry_glass_engine_serve_session_fd(
    ScryGlassEngine *eng,
    int client_fd,
    int cancel_wake_fd,
    ScryGlassSessionGuardFn guard_fn,
    void *guard_ctx,
    bool *reload_requested_out
) {
    if (reload_requested_out) *reload_requested_out = false;
    if (!eng || client_fd < 0) return SCRY_GLASS_SERVE_IO_ERROR;
    ScryGlassDaemon *d = &eng->d;
    pthread_mutex_lock(&eng->mu);
    bool ok = d->embedded_host && eng->session_active && eng->attached && !eng->serving;
    if (ok) eng->serving = true;
    pthread_mutex_unlock(&eng->mu);
    if (!ok) return SCRY_GLASS_SERVE_IO_ERROR;
    d->client_fd = client_fd;
    d->session_cancel_fd = cancel_wake_fd;
    int result = SCRY_GLASS_SERVE_CLOSED;
    uint64_t next_guard = 0, backoff_until = 0;
    for (;;) {
        uint64_t now = scry_glass_now_monotonic_ns();
        if (now >= next_guard) {
            run_guard(d, guard_fn, guard_ctx);
            next_guard = now + GUARD_INTERVAL_NS;
        }
        if (fd_readable(cancel_wake_fd)) internal_cancel(d, SCRY_GLASS_ERR_HOST_DISCONNECTED, "the host cancelled the session");
        scry_glass_engine_tick(eng);
        if (d->session_greybox && !scry_glass_bridge_connected(&d->bridge)) {
            internal_cancel(d, SCRY_GLASS_ERR_PROBE_BRIDGE, "libscry_probe disconnected; a grey-box session never downgrades to black-box");
        }
        if (atomic_load(&d->cancelled)) {
            result = SCRY_GLASS_SERVE_TERMINATED;
            break;
        }
        struct pollfd fds[4];
        nfds_t n = 0;
        int cf = -1, bf = -1, wf = -1, xf = -1;
        if (now >= backoff_until) {
            cf = (int)n;
            fds[n++] = (struct pollfd){client_fd, POLLIN, 0};
        }
        wf = (int)n;
        fds[n++] = (struct pollfd){d->wake_fds[0], POLLIN, 0};
        if (cancel_wake_fd >= 0) {
            xf = (int)n;
            fds[n++] = (struct pollfd){cancel_wake_fd, POLLIN, 0};
        }
        if (d->bridge.fd >= 0) {
            bf = (int)n;
            fds[n++] = (struct pollfd){d->bridge.fd, POLLIN, 0};
        }
        int pr = poll(fds, n, now < backoff_until ? 5 : 50);
        if (pr < 0 && errno != EINTR) {
            result = SCRY_GLASS_SERVE_IO_ERROR;
            break;
        }
        (void)wf;
        (void)xf;
        if (bf >= 0 && fds[bf].revents) service_bridge(d, false, true);
        if (atomic_load(&d->cancelled)) continue;
        if (pr <= 0 || cf < 0 || !(fds[cf].revents & (POLLIN | POLLHUP | POLLERR))) continue;
        char *line = NULL;
        size_t len = 0;
        int rc = scry_glass_peek_line(client_fd, SCRY_MAX_LINE_BYTES, &line, &len);
        if (rc == -EAGAIN) {
            backoff_until = scry_glass_now_monotonic_ns() + PARTIAL_LINE_BACKOFF_NS;
            continue;
        }
        if (rc <= 0) {
            result = rc == 0 ? SCRY_GLASS_SERVE_CLOSED : SCRY_GLASS_SERVE_IO_ERROR;
            break;
        }
        bool reload = false;
        if (is_control_frame(line, len, &reload)) {
            free(line);
            if (reload_requested_out) *reload_requested_out = reload;
            result = SCRY_GLASS_SERVE_CONTROL_PENDING;
            break;
        }
        if (scry_glass_consume_bytes(client_fd, len + 1) != 0) {
            free(line);
            result = SCRY_GLASS_SERVE_IO_ERROR;
            break;
        }
        run_guard(d, guard_fn, guard_ctx);
        next_guard = scry_glass_now_monotonic_ns() + GUARD_INTERVAL_NS;
        bool quit = handle_line(eng, client_fd, line, len);
        free(line);
        if (quit) {
            result = SCRY_GLASS_SERVE_CLOSED;
            break;
        }
    }
    if (result == SCRY_GLASS_SERVE_TERMINATED) terminate_now(d, client_fd);
    else scry_glass_hid_release_held(d);
    d->client_fd = -1;
    d->session_cancel_fd = -1;
    pthread_mutex_lock(&eng->mu);
    eng->serving = false;
    pthread_cond_broadcast(&eng->cv);
    pthread_mutex_unlock(&eng->mu);
    return result;
}
