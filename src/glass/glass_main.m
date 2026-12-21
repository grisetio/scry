#import <AppKit/AppKit.h>

#include "glass_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <sys/vsock.h>
#include <unistd.h>

typedef struct {
    const char *socket_path;
    const char *connect_path;
    uint32_t vsock_port;
    bool has_vsock;
    bool mode_set;
    bool doctor;
    bool json;
    const char *lease_lock;
} ScryGlassArgs;

static ScryGlassDaemon g;
static volatile sig_atomic_t g_stop;
static bool g_virtual_time;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static bool hv_vmm_present(void) {
    int value = 0;
    size_t len = sizeof(value);
    return sysctlbyname("kern.hv_vmm_present", &value, &len, NULL, 0) == 0 && value != 0;
}

static ScryGlassAttachMode attach_mode(void) {
    return scry_glass_bridge_connected(&g.bridge) ? SCRY_GLASS_ATTACH_GREYBOX : SCRY_GLASS_ATTACH_BLACKBOX;
}

static ScryFidelityLedger current_ledger(void) {
    ScryGlassFidelityInput in = g.evidence;
    in.mode = g.mode;
    in.attach_mode = attach_mode();
    in.tcc = g.tcc;
    in.time_source = g_virtual_time ? SCRY_TIME_VIRTUAL : SCRY_TIME_WALL;
    in.backing_scale = g.backing_scale;
    in.nominal_hz = g.nominal_hz;
    in.probe_connected = scry_glass_bridge_connected(&g.bridge);
    in.probe_ca_commits_observed = g.bridge.ca_commits_observed;
    in.probe_schedule_observed = g.bridge.schedule_observed;
    if (g.bridge.modals_observed && in.probe_connected) in.modals_observed = true;
    return scry_glass_compute_fidelity(&in);
}

static json_t *tcc_json(const ScryGlassTccState *t) {
    return json_pack("{s:b,s:b,s:b,s:b,s:b}", "accessibility", t->accessibility, "post_event", t->post_event, "listen_event",
                     t->listen_event, "screen_recording", t->screen_recording, "probed", t->probed);
}

static json_t *lease_json(void) {
    pthread_mutex_lock(&g.lease_mutex);
    ScryGlassLease l = g.lease;
    pthread_mutex_unlock(&g.lease_mutex);
    uint64_t now = scry_glass_now_monotonic_ns();
    bool held = l.state == SCRY_LEASE_ACTIVE || l.state == SCRY_LEASE_PAUSED_HUMAN_INPUT;
    json_t *out = json_pack("{s:s,s:s,s:s,s:s,s:b,s:b,s:b,s:b,s:I,s:I,s:I,s:I,s:I,s:I}", "state", scry_glass_lease_state_name(l.state),
                            "pause_reason", scry_glass_pause_reason_name(l.pause_reason), "owner", l.owner_id, "lock_path",
                            l.lock_path, "opt_in", g.opt_in_host_lease, "tap_active", l.tap_active, "tap_keyboard_covered",
                            l.tap_keyboard_covered, "tap_running", g.tap_running, "ttl_ms", (json_int_t)(l.ttl_ns / 1000000ULL),
                            "expires_in_ms", (json_int_t)(held && l.expires_ns > now ? (l.expires_ns - now) / 1000000ULL : 0),
                            "human_event_count", (json_int_t)l.human_event_count, "synthetic_event_count",
                            (json_int_t)l.synthetic_event_count, "held_buttons_mask", (json_int_t)l.held_buttons_mask,
                            "held_modifiers_mask", (json_int_t)l.held_modifiers_mask);
    if (g.tap_error[0]) json_object_set_new(out, "tap_error", json_string(g.tap_error));
    json_object_set_new(out, "applicable", json_boolean(g.mode == SCRY_GLASS_MODE_HOST_LEASE));
    return out;
}

static json_t *gaps_json(const ScryFidelityLedger *ledger) {
    json_t *gaps = json_array();
    const ScryGlassTccState *t = &g.tcc;
    if (!t->accessibility) json_array_append_new(gaps, json_string("accessibility denied: black-box see, resize and modal are unavailable"));
    if (!t->screen_recording) json_array_append_new(gaps, json_string("screen_recording denied: look and film are unavailable"));
    if (!t->post_event) json_array_append_new(gaps, json_string("post_event denied: HID actuation is unavailable"));
    if (!t->listen_event) {
        json_array_append_new(gaps, json_string(g.mode == SCRY_GLASS_MODE_HOST_LEASE ?
            "listen_event denied: no human-input tap, host-lease actuation fails closed" :
            "listen_event denied: HID routing cannot be confirmed by the session tap"));
    }
    if (g.mode == SCRY_GLASS_MODE_VM_GUEST && !g.hv_vmm_present) {
        json_array_append_new(gaps, json_string("kern.hv_vmm_present=0: not a VM guest, vm-guest mode refuses to serve"));
    }
    if (g.nominal_hz < 120u) json_array_append_new(gaps, json_string("display nominal refresh < 120 Hz: promotion_120hz cannot be verified"));
    if (attach_mode() == SCRY_GLASS_ATTACH_BLACKBOX) {
        json_array_append_new(gaps, json_string("black-box: ca_commits and schedule require an attached libscry_probe"));
    }
    if (ledger->verified_mask == 0) {
        json_array_append_new(gaps, json_string("no capability observed yet: every capability stays unverified until exercised"));
    }
    return gaps;
}

static uint32_t serve_required_mask(void) {
    return g.mode == SCRY_GLASS_MODE_HOST_LEASE
               ? (SCRY_TCC_ACCESSIBILITY | SCRY_TCC_POST_EVENT | SCRY_TCC_SCREEN_RECORDING | SCRY_TCC_LISTEN_EVENT)
               : (SCRY_TCC_ACCESSIBILITY | SCRY_TCC_POST_EVENT | SCRY_TCC_SCREEN_RECORDING);
}

static json_t *doctor_json(void) {
    scry_glass_tcc_preflight(&g.tcc);
    g.hv_vmm_present = hv_vmm_present();
    scry_glass_display_query(&g);
    ScryFidelityLedger ledger = current_ledger();
    uint32_t advertised = scry_glass_advertised_caps(g.mode, attach_mode(), &g.tcc, g.nominal_hz);
    uint32_t missing = scry_glass_tcc_missing(&g.tcc, serve_required_mask());
    bool context = g.mode == SCRY_GLASS_MODE_HOST_LEASE || scry_glass_validate_guest_context(g.hv_vmm_present, g.vsock_transport);
    char tcc_text[SCRY_MAX_TEXT] = "";
    scry_glass_format_tcc_error(missing, tcc_text, sizeof(tcc_text));
    json_t *ops = json_object();
    const char *names[] = {"see", "look", "film", "click", "type", "resize", "ping"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        uint32_t req = scry_glass_required_tcc_for_op(g.mode, attach_mode(), names[i]);
        json_object_set_new(ops, names[i], json_pack("{s:I,s:b}", "required_mask", (json_int_t)req, "granted",
                                                     scry_glass_tcc_missing(&g.tcc, req) == 0));
    }
    return json_pack("{s:i,s:s,s:s,s:b,s:s,s:s,s:i,s:o,s:b,s:b,s:o,s:I,s:f,s:o,s:o,s:o,s:o,s:o,s:o,s:s,s:o}", "v", SCRY_IPC_VERSION,
                     "type", "doctor", "tool", "scry-glassd", "ok", missing == 0 && context, "mode", scry_glass_mode_name(g.mode),
                     "attach_mode", scry_glass_attach_mode_name(attach_mode()), "glass_pid", (int)getpid(), "tcc", tcc_json(&g.tcc),
                     "hv_vmm_present", g.hv_vmm_present, "guest_context_valid",
                     scry_glass_validate_guest_context(g.hv_vmm_present, g.vsock_transport), "display", scry_glass_display_json(&g),
                     "nominal_hz", (json_int_t)g.nominal_hz, "backing_scale", g.backing_scale, "advertised",
                     scry_glass_cap_names_json(advertised), "fidelity", scry_glass_ledger_json(&ledger), "unverified_gaps",
                     gaps_json(&ledger), "lease", lease_json(), "probe", scry_glass_bridge_status_json(&g.bridge), "ops", ops,
                     "missing_tcc", tcc_text, "missing_tcc_mask", json_integer(missing));
}

static void print_doctor_text(json_t *doc) {
    json_t *t = json_object_get(doc, "tcc"), *disp = json_object_get(doc, "display");
    printf("scry-glassd doctor: %s (mode=%s)\n", json_is_true(json_object_get(doc, "ok")) ? "READY" : "NOT READY",
           json_string_value(json_object_get(doc, "mode")));
    printf("tcc: accessibility=%s post_event=%s listen_event=%s screen_recording=%s\n",
           json_is_true(json_object_get(t, "accessibility")) ? "granted" : "denied",
           json_is_true(json_object_get(t, "post_event")) ? "granted" : "denied",
           json_is_true(json_object_get(t, "listen_event")) ? "granted" : "denied",
           json_is_true(json_object_get(t, "screen_recording")) ? "granted" : "denied");
    printf("vm: hv_vmm_present=%d\n", json_is_true(json_object_get(doc, "hv_vmm_present")));
    printf("display: id=%lld nominal=%lldHz refresh=%.1fHz scale=%.2f asleep=%d\n", json_integer_value(json_object_get(disp, "display_id")),
           json_integer_value(json_object_get(doc, "nominal_hz")), json_number_value(json_object_get(disp, "refresh_hz")),
           json_number_value(json_object_get(doc, "backing_scale")), json_is_true(json_object_get(disp, "asleep")));
    char *adv = json_dumps(json_object_get(doc, "advertised"), JSON_COMPACT);
    char *ver = json_dumps(json_object_get(json_object_get(doc, "fidelity"), "verified"), JSON_COMPACT);
    printf("advertised: %s\nverified: %s\n", adv ? adv : "[]", ver ? ver : "[]");
    free(adv);
    free(ver);
    size_t i;
    json_t *gap;
    json_array_foreach(json_object_get(doc, "unverified_gaps"), i, gap) printf("gap: %s\n", json_string_value(gap));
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

static void emit_event(const char *kind, const char *detail) {
    send_json(g.client_fd, json_pack("{s:i,s:s,s:I,s:I,s:{s:s,s:s,s:I,s:s}}", "v", SCRY_IPC_VERSION, "type", "event", "action_id",
                                      (json_int_t)g.active_action_id, "generation", (json_int_t)g.generation, "event", "kind", kind,
                                      "detail", detail ? detail : "", "monotonic_ns", (json_int_t)scry_glass_now_uptime_ns(),
                                      "source_loc", "scry-glassd"));
}

static void bridge_sink(void *ctx, const char *line, size_t len) {
    (void)ctx;
    if (g.client_fd < 0 || scry_glass_write_all(g.client_fd, line, len, SCRY_GLASS_IO_TIMEOUT_MS) != 0) g.bridge.sink_dropped_frames++;
}

static const char *bundle_for_target(void) {
    static char buf[SCRY_MAX_ID];
    if (g.target_pid > 0) {
        NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:g.target_pid];
        if (app.bundleIdentifier.length) {
            snprintf(buf, sizeof(buf), "%s", app.bundleIdentifier.UTF8String);
            return buf;
        }
    }
    return g.bundle_id;
}

static json_t *hello_json(void) {
    scry_glass_tcc_preflight(&g.tcc);
    scry_glass_resolve_capture_rect(&g);
    if (!g.capture_rect_valid) scry_glass_display_query(&g);
    uint32_t caps = scry_glass_advertised_caps(g.mode, attach_mode(), &g.tcc, g.nominal_hz);
    ScryFidelityLedger ledger = current_ledger();
    return json_pack("{s:i,s:s,s:s,s:i,s:s,s:s,s:s,s:f,s:I,s:I,s:[s],s:i,s:s,s:s,s:i,s:o,s:o,s:o}", "v", SCRY_IPC_VERSION, "type",
                     "hello", "protocol", SCRY_GLASS_PROTOCOL_NAME, "pid", (int)(g.target_pid > 0 ? g.target_pid : 0), "bundle_id",
                     bundle_for_target(), "stage", "glass", "host", g.mode == SCRY_GLASS_MODE_VM_GUEST ? "vm" : "local",
                     "backing_scale", g.backing_scale, "nominal_hz", (json_int_t)g.nominal_hz, "capabilities", (json_int_t)caps,
                     "stages", "glass", "abi_version", (int)SCRY_GLASS_ABI_VERSION, "mode", scry_glass_mode_name(g.mode),
                     "attach_mode", scry_glass_attach_mode_name(attach_mode()), "glass_pid", (int)getpid(), "tcc", tcc_json(&g.tcc),
                     "fidelity", scry_glass_ledger_json(&ledger), "lease", lease_json());
}

static json_t *with_fidelity(json_t *data) {
    if (!data) return NULL;
    ScryFidelityLedger ledger = current_ledger();
    json_object_set_new(data, "fidelity", scry_glass_ledger_json(&ledger));
    return data;
}

static const char *owner_param(json_t *params) {
    const char *owner = json_string_value(json_object_get(params, "owner"));
    return owner ? owner : g.lease_owner;
}

static json_t *op_lease(const char *op, json_t *params, char *code, size_t cc, char *msg, size_t mc) {
    if (!strcmp(op, "lease.status")) return lease_json();
    if (g.mode != SCRY_GLASS_MODE_HOST_LEASE) {
        scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_UNSUPPORTED, "lease operations apply to --mode host-lease only");
        return NULL;
    }
    uint64_t now = scry_glass_now_monotonic_ns();
    int rc;
    if (!strcmp(op, "lease.acquire")) {
        const char *owner = owner_param(params);
        if (strcmp(owner, g.lease_owner)) {
            scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_HOST_LEASE_OWNER, "owner must match --lease-owner");
            return NULL;
        }
        json_int_t ttl = json_integer_value(json_object_get(params, "ttl_ms"));
        scry_glass_tap_refresh(&g);
        pthread_mutex_lock(&g.lease_mutex);
        rc = scry_glass_lease_acquire(&g.lease, owner, g.opt_in_host_lease, now, ttl > 0 ? (uint64_t)ttl : g.lease_ttl_ms, code, cc, msg, mc);
        pthread_mutex_unlock(&g.lease_mutex);
        if (!rc) {
            atomic_store(&g.cancel_gesture, false);
            scry_glass_tap_refresh(&g);
        }
    } else if (!strcmp(op, "lease.resume")) {
        json_int_t extend = json_integer_value(json_object_get(params, "extend_ttl_ms"));
        scry_glass_tap_refresh(&g);
        pthread_mutex_lock(&g.lease_mutex);
        rc = scry_glass_lease_resume(&g.lease, owner_param(params), now, extend > 0 ? (uint64_t)extend : 0, code, cc, msg, mc);
        pthread_mutex_unlock(&g.lease_mutex);
        if (!rc) atomic_store(&g.cancel_gesture, false);
    } else if (!strcmp(op, "lease.release")) {
        scry_glass_hid_release_held(&g);
        pthread_mutex_lock(&g.lease_mutex);
        rc = scry_glass_lease_release(&g.lease, owner_param(params), code, cc, msg, mc);
        pthread_mutex_unlock(&g.lease_mutex);
    } else {
        scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_UNSUPPORTED, "unknown lease op %s", op);
        return NULL;
    }
    if (rc) return NULL;
    emit_event(op, scry_glass_lease_state_name(g.lease.state));
    return lease_json();
}

static int wait_probe(int timeout_ms, char *err, size_t err_cap) {
    uint64_t deadline = scry_glass_now_monotonic_ns() + (uint64_t)timeout_ms * 1000000ULL;
    for (;;) {
        pid_t expect = scry_glass_resolve_target(&g);
        int rc = scry_glass_bridge_service(&g.bridge, expect > 0 ? expect : 0, 50, err, err_cap);
        if (rc == 1) {
            json_t *pid = json_object_get(g.bridge.hello, "pid");
            if (g.target_pid <= 0 && json_is_integer(pid) && json_integer_value(pid) > 0) {
                g.target_pid = (pid_t)json_integer_value(pid);
                g.bound_pid = g.target_pid;
            }
            return 1;
        }
        if (rc < 0 || scry_glass_now_monotonic_ns() >= deadline || g_stop) return rc < 0 ? rc : 0;
    }
}

static void reset_target_state(bool preserve_listener, pid_t keep_matching_pid) {
    bool keep_peer = preserve_listener && keep_matching_pid > 0 && scry_glass_bridge_connected(&g.bridge) &&
                     g.bridge.peer_pid == keep_matching_pid &&
                     json_integer_value(json_object_get(g.bridge.hello, "pid")) == (json_int_t)keep_matching_pid;
    if (keep_peer) {
        g.bridge.ca_commits_observed = false;
        g.bridge.schedule_observed = false;
        g.bridge.modals_observed = false;
        g.bridge.generation = 0;
        g.bridge.active_action_id = 0;
        g.bridge.frames_forwarded = 0;
        g.bridge.frames_rejected = 0;
        g.bridge.stale_replies = 0;
        g.bridge.sink_dropped_frames = 0;
        g.bridge.probe_dropped_frames = 0;
    } else if (preserve_listener && g.bridge.listen_mode && g.bridge.listen_fd >= 0) {
        scry_glass_bridge_disconnect(&g.bridge);
        g.bridge.ca_commits_observed = false;
        g.bridge.schedule_observed = false;
        g.bridge.modals_observed = false;
        g.bridge.generation = 0;
        g.bridge.active_action_id = 0;
        g.bridge.frames_forwarded = 0;
        g.bridge.frames_rejected = 0;
        g.bridge.stale_replies = 0;
        g.bridge.sink_dropped_frames = 0;
        g.bridge.probe_dropped_frames = 0;
    } else {
        scry_glass_bridge_close(&g.bridge);
        scry_glass_bridge_init(&g.bridge);
    }
    scry_glass_refs_clear(&g);
    g.capture_rect_valid = false;
    g.see_popover = false;
    g.see_statusbar = false;
    g.see_modal = false;
    g_virtual_time = false;
    ScryGlassFidelityInput keep = g.evidence;
    memset(&g.evidence, 0, sizeof(g.evidence));
    g.evidence.mode = keep.mode;
    g.evidence.attach_mode = keep.attach_mode;
    g.evidence.tcc = keep.tcc;
    g.evidence.backing_scale = keep.backing_scale;
    g.evidence.nominal_hz = keep.nominal_hz;
    g.evidence.time_source = SCRY_TIME_WALL;
    g.generation++;
}

void scry_glass_on_target_pid_change(ScryGlassDaemon *d, pid_t next_pid) {
    (void)d;
    reset_target_state(true, next_pid);
    g.bound_pid = next_pid > 0 ? next_pid : 0;
    emit_event("target.changed", bundle_for_target());
    if (g.probe_socket[0] && g.bridge.listen_fd < 0 && g.bridge.fd < 0) {
        char err[SCRY_MAX_TEXT] = "";
        if (scry_glass_bridge_listen(&g.bridge, g.probe_socket, err, sizeof(err)) == 0) {
            g.bridge.sink = bridge_sink;
        }
    }
}

static json_t *op_attach(json_t *params, char *code, size_t cc, char *msg, size_t mc) {
    json_t *pid = json_object_get(params, "pid");
    json_t *bundle = json_object_get(params, "bundle_id");
    pid_t prev_target = g.bound_pid > 0 ? g.bound_pid : g.target_pid;
    uint32_t prev_gen = g.generation;
    char prev_bundle[SCRY_MAX_ID];
    snprintf(prev_bundle, sizeof(prev_bundle), "%s", g.bundle_id);
    if (json_is_integer(pid) && json_integer_value(pid) > 0 && json_integer_value(pid) <= INT_MAX) {
        g.target_pid = (pid_t)json_integer_value(pid);
    }
    if (json_is_string(bundle) && json_string_length(bundle) < sizeof(g.bundle_id)) {
        snprintf(g.bundle_id, sizeof(g.bundle_id), "%s", json_string_value(bundle));
        if (!json_is_integer(pid)) g.target_pid = 0;
    }
    pid_t next_target = scry_glass_resolve_target(&g);
    bool already_reset = g.generation != prev_gen;
    bool retargeted = already_reset || next_target != prev_target || (strcmp(prev_bundle, g.bundle_id) && next_target <= 0);
    const char *sock = json_string_value(json_object_get(params, "probe_socket"));
    const char *mode = json_string_value(json_object_get(params, "probe_mode"));
    json_int_t timeout = json_integer_value(json_object_get(params, "timeout_ms"));
    char err[SCRY_MAX_TEXT] = "";
    if (retargeted && !already_reset) {
        reset_target_state(sock == NULL, sock == NULL ? next_target : 0);
        g.bound_pid = next_target > 0 ? next_target : 0;
        emit_event("target.changed", bundle_for_target());
        if (!sock && g.probe_socket[0] && g.bridge.listen_fd < 0 && g.bridge.fd < 0) {
            if (scry_glass_bridge_listen(&g.bridge, g.probe_socket, err, sizeof(err)) < 0) {
                scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_PROBE_BRIDGE, "%s", err[0] ? err : "probe re-listen failed");
                return NULL;
            }
            g.bridge.sink = bridge_sink;
        }
    }
    if (sock) {
        int rc = (mode && !strcmp(mode, "connect"))
                     ? scry_glass_bridge_connect(&g.bridge, sock, next_target > 0 ? next_target : 0,
                                                 (int)(timeout > 0 ? timeout : SCRY_GLASS_PROBE_TIMEOUT_MS), err, sizeof(err))
                     : scry_glass_bridge_listen(&g.bridge, sock, err, sizeof(err));
        if (rc < 0) {
            scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_PROBE_BRIDGE, "%s", err[0] ? err : "probe attach failed");
            return NULL;
        }
        g.bridge.sink = bridge_sink;
    }
    if (timeout > 0 && !scry_glass_bridge_connected(&g.bridge)) {
        int rc = wait_probe((int)(timeout > 60000 ? 60000 : timeout), err, sizeof(err));
        if (rc < 0) {
            scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_PROBE_BRIDGE, "%s", err);
            return NULL;
        }
    }
    pid_t target = scry_glass_resolve_target(&g);
    return json_pack("{s:i,s:s,s:s,s:b,s:I,s:o}", "pid", (int)(target > 0 ? target : 0), "bundle_id", bundle_for_target(), "attach_mode",
                     scry_glass_attach_mode_name(attach_mode()), "retargeted", retargeted, "generation", (json_int_t)g.generation,
                     "probe", scry_glass_bridge_status_json(&g.bridge));
}

static json_t *op_modal(json_t *params, char *code, size_t cc, char *msg, size_t mc) {
    const char *action = json_string_value(json_object_get(params, "action"));
    if (!action) {
        scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_INVALID_ARG, "modal requires action accept|dismiss|click");
        return NULL;
    }
    if (!scry_glass_hid_gate(&g, code, cc, msg, mc)) return NULL;
    ScryRect button = {0};
    bool has_button = false;
    if (scry_glass_ax_modal_button(&g, action, json_string_value(json_object_get(params, "ref")), &button, &has_button, code, cc, msg, mc)) return NULL;
    bool ok = has_button ? scry_glass_hid_click_global(&g, button.x + button.w / 2, button.y + button.h / 2, code, cc, msg, mc)
                         : scry_glass_hid_key_named(&g, strcmp(action, "accept") ? "escape" : "return", code, cc, msg, mc);
    if (!ok) {
        scry_glass_hid_release_held(&g);
        return NULL;
    }
    char kind[32];
    snprintf(kind, sizeof(kind), "modal.%s", action);
    emit_event(kind, has_button ? "button" : "key");
    return json_pack("{s:s,s:s,s:s,s:b}", "op", "modal", "action", action, "via", has_button ? "button" : "key", "modal_observed", 1);
}

static json_t *op_probe_forward(const char *op, json_t *params, char *code, size_t cc, char *msg, size_t mc) {
    if (!scry_glass_bridge_connected(&g.bridge)) {
        if (!strcmp(op, "metrics")) {
            json_t *axis = json_object_get(params, "axis");
            return json_pack("{s:O,s:b,s:s,s:o}", "axis", axis ? axis : json_null(), "checked", 0, "reason",
                             "metrics require an attached libscry_probe (grey-box)", "probe", scry_glass_bridge_status_json(&g.bridge));
        }
        scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_UNSUPPORTED, "%s requires an attached libscry_probe (grey-box)", op);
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
    json_t *data = scry_glass_bridge_call(&g.bridge, op, forward, g.active_action_id, SCRY_GLASS_PROBE_TIMEOUT_MS, code, cc, msg, mc);
    json_decref(forward);
    if (data && !strcmp(op, "clock")) {
        const char *action = json_string_value(json_object_get(params, "action"));
        if (action && !strcmp(action, "freeze")) g_virtual_time = true;
        if (action && !strcmp(action, "resume")) g_virtual_time = false;
        g.bridge.schedule_observed = true;
    }
    if (data) json_object_set_new(data, "probe", scry_glass_bridge_status_json(&g.bridge));
    return data;
}

static bool is_hid_op(const char *op) {
    static const char *const ops[] = {"click", "down", "up", "hover", "press", "type", "drag", "scroll"};
    for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        if (!strcmp(op, ops[i])) return true;
    }
    return false;
}

static json_t *dispatch(const char *op, json_t *params, bool *quit, char *code, size_t cc, char *msg, size_t mc) {
    scry_glass_tcc_preflight(&g.tcc);
    uint32_t missing = scry_glass_tcc_missing(&g.tcc, scry_glass_required_tcc_for_op(g.mode, attach_mode(), op));
    if (missing) {
        char text[SCRY_MAX_TEXT];
        scry_glass_format_tcc_error(missing, text, sizeof(text));
        scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_TCC_DENIED, "%s", text);
        return NULL;
    }
    if (!strcmp(op, "ping")) {
        return json_pack("{s:s,s:i,s:i,s:I,s:s,s:s}", "status", "pong", "pid", (int)(g.target_pid > 0 ? g.target_pid : 0), "glass_pid",
                         (int)getpid(), "monotonic_ns", (json_int_t)scry_glass_now_uptime_ns(), "mode", scry_glass_mode_name(g.mode),
                         "attach_mode", scry_glass_attach_mode_name(attach_mode()));
    }
    if (!strcmp(op, "doctor")) return doctor_json();
    if (!strcmp(op, "see")) return with_fidelity(scry_glass_ax_see(&g, params, code, cc, msg, mc));
    if (!strcmp(op, "look")) return with_fidelity(scry_glass_look(&g, params, code, cc, msg, mc));
    if (!strcmp(op, "film")) return with_fidelity(scry_glass_film(&g, params, code, cc, msg, mc));
    if (is_hid_op(op)) {
        json_t *data = scry_glass_hid_perform(&g, op, params, code, cc, msg, mc);
        if (data) {
            char kind[32];
            snprintf(kind, sizeof(kind), "hid.%s", op);
            emit_event(kind, json_is_true(json_object_get(data, "routing_observed")) ? "routed" : "posted");
        }
        return with_fidelity(data);
    }
    if (!strcmp(op, "resize")) {
        if (!scry_glass_hid_gate(&g, code, cc, msg, mc)) return NULL;
        return with_fidelity(scry_glass_ax_resize(&g, params, code, cc, msg, mc));
    }
    if (!strcmp(op, "modal")) return with_fidelity(op_modal(params, code, cc, msg, mc));
    if (!strcmp(op, "clock") || !strcmp(op, "metrics")) return op_probe_forward(op, params, code, cc, msg, mc);
    if (!strncmp(op, "lease.", 6)) return op_lease(op, params, code, cc, msg, mc);
    if (!strcmp(op, "attach")) return op_attach(params, code, cc, msg, mc);
    if (!strcmp(op, "quit")) {
        *quit = true;
        return json_pack("{s:s}", "status", "bye");
    }
    scry_glass_set_error(code, cc, msg, mc, SCRY_GLASS_ERR_UNSUPPORTED, "unsupported op %s", op);
    return NULL;
}

static bool handle_line(int fd, const char *line, size_t len) {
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
        g.active_action_id = action;
        code[0] = msg[0] = '\0';
        json_t *data = dispatch(op, params, &quit, code, sizeof(code), msg, sizeof(msg));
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

static void tick(void) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0, true);
    if (g.mode == SCRY_GLASS_MODE_HOST_LEASE) {
        uint64_t now = scry_glass_now_monotonic_ns();
        bool expired = false;
        pthread_mutex_lock(&g.lease_mutex);
        if ((g.lease.state == SCRY_LEASE_ACTIVE || g.lease.state == SCRY_LEASE_PAUSED_HUMAN_INPUT) && now >= g.lease.expires_ns) {
            g.lease.state = SCRY_LEASE_EXPIRED;
            expired = true;
        }
        pthread_mutex_unlock(&g.lease_mutex);
        if (expired) {
            atomic_store(&g.cancel_gesture, true);
            scry_glass_hid_release_held(&g);
            emit_event("lease.expired", "ttl elapsed");
        }
    }
    if (atomic_exchange(&g.pause_pending, false)) {
        emit_event("lease.paused", scry_glass_pause_reason_name(g.lease.pause_reason));
    }
}

static int serve_client(int fd) {
    g.client_fd = fd;
    if (send_json(fd, hello_json()) != 0) {
        g.client_fd = -1;
        return -1;
    }
    ScryGlassLineBuf lb = {0};
    int rc = 0;
    while (!g_stop) {
        struct pollfd fds[3];
        nfds_t n = 0;
        int bl = -1, bf = -1;
        fds[n++] = (struct pollfd){fd, POLLIN, 0};
        if (g.bridge.listen_fd >= 0 && g.bridge.fd < 0) {
            bl = (int)n;
            fds[n++] = (struct pollfd){g.bridge.listen_fd, POLLIN, 0};
        }
        if (g.bridge.fd >= 0) {
            bf = (int)n;
            fds[n++] = (struct pollfd){g.bridge.fd, POLLIN, 0};
        }
        int pr = poll(fds, n, 50);
        if (pr < 0 && errno != EINTR) break;
        tick();
        char err[SCRY_MAX_TEXT];
        if ((bl >= 0 && fds[bl].revents) || (bf >= 0 && fds[bf].revents && !g.bridge.hello)) {
            pid_t expect = scry_glass_resolve_target(&g);
            if (scry_glass_bridge_service(&g.bridge, expect > 0 ? expect : 0, 0, err, sizeof(err)) < 0) emit_event("probe.rejected", err);
            else if (scry_glass_bridge_connected(&g.bridge)) emit_event("probe.attached", "libscry_probe hello verified");
        } else if (bf >= 0 && fds[bf].revents) {
            if (scry_glass_bridge_drain(&g.bridge) < 0) emit_event("probe.detached", "libscry_probe disconnected");
        }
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
            quit = handle_line(fd, line, len);
            free(line);
        }
        if (quit) {
            g_stop = 1;
            break;
        }
    }
    scry_glass_linebuf_free(&lb);
    g.client_fd = -1;
    return rc;
}

static int set_client_flags(int fd) {
    int one = 1;
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    return 0;
}

static int connect_unix(const char *path) {
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    if (strlen(path) >= sizeof(addr.sun_path)) return -ENAMETOOLONG;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -errno;
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, strlen(path) + 1);
    addr.sun_len = (unsigned char)SUN_LEN(&addr);
    if (connect(fd, (struct sockaddr *)&addr, (socklen_t)SUN_LEN(&addr)) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    int rc = scry_glass_peer_check(fd, NULL);
    if (rc || set_client_flags(fd)) {
        close(fd);
        return rc ? rc : -EIO;
    }
    return fd;
}

static int listen_vsock(uint32_t port) {
    int fd = socket(AF_VSOCK, SOCK_STREAM, 0);
    if (fd < 0) return -errno;
    struct sockaddr_vm addr;
    memset(&addr, 0, sizeof(addr));
    addr.svm_len = sizeof(addr);
    addr.svm_family = AF_VSOCK;
    addr.svm_port = port;
    addr.svm_cid = VMADDR_CID_ANY;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 4) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    return fd;
}

static int accept_loop(int listener, bool unix_peer) {
    while (!g_stop) {
        struct pollfd p = {listener, POLLIN, 0};
        int pr = poll(&p, 1, 100);
        tick();
        if (pr <= 0) continue;
        int fd = accept(listener, NULL, NULL);
        if (fd < 0) continue;
        if ((unix_peer && scry_glass_peer_check(fd, NULL) != 0) || set_client_flags(fd) != 0) {
            close(fd);
            continue;
        }
        serve_client(fd);
        close(fd);
    }
    return 0;
}

static void startup_error(bool json, const char *code, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

static void startup_error(bool json, const char *code, const char *fmt, ...) {
    char msg[SCRY_MAX_TEXT];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (json) {
        json_t *e = json_pack("{s:i,s:s,s:b,s:{s:s,s:s}}", "v", SCRY_IPC_VERSION, "type", "error", "ok", 0, "error", "code", code, "message", msg);
        char *text = e ? json_dumps(e, JSON_COMPACT) : NULL;
        fprintf(stderr, "%s\n", text ? text : msg);
        free(text);
        json_decref(e);
    } else {
        fprintf(stderr, "scry-glassd: %s: %s\n", code, msg);
    }
}

static void usage(FILE *out) {
    fprintf(out,
            "usage: scry-glassd --mode vm-guest|host-lease (--socket PATH | --connect-socket PATH | --vsock-port PORT)\n"
            "                   [--opt-in-host-lease] [--lease-ttl-ms MS] [--lease-owner ID] [--lease-lock PATH]\n"
            "                   [--target-pid PID | --bundle-id ID] [--probe-socket PATH] [--evidence-dir PATH]\n"
            "       scry-glassd --doctor [--json] [--mode vm-guest|host-lease]\n");
}

static bool parse_u64(const char *s, uint64_t max, uint64_t *out) {
    if (!s || !*s || *s == '-') return false;
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno || !end || *end || v > max) return false;
    *out = v;
    return true;
}

static bool copy_arg(char *dst, size_t cap, const char *src) {
    if (!src || !*src || strlen(src) >= cap) return false;
    memcpy(dst, src, strlen(src) + 1);
    return true;
}

static int parse_args(int argc, char **argv, ScryGlassArgs *a) {
    enum { O_SOCKET = 1, O_CONNECT, O_VSOCK, O_MODE, O_OPTIN, O_TTL, O_OWNER, O_PID, O_BUNDLE, O_PROBE, O_EVIDENCE, O_DOCTOR, O_JSON, O_LOCK, O_HELP };
    static struct option opts[] = {
        {"socket", required_argument, NULL, O_SOCKET},     {"connect-socket", required_argument, NULL, O_CONNECT},
        {"vsock-port", required_argument, NULL, O_VSOCK},  {"mode", required_argument, NULL, O_MODE},
        {"opt-in-host-lease", no_argument, NULL, O_OPTIN}, {"lease-ttl-ms", required_argument, NULL, O_TTL},
        {"lease-owner", required_argument, NULL, O_OWNER}, {"target-pid", required_argument, NULL, O_PID},
        {"bundle-id", required_argument, NULL, O_BUNDLE},  {"probe-socket", required_argument, NULL, O_PROBE},
        {"evidence-dir", required_argument, NULL, O_EVIDENCE}, {"doctor", no_argument, NULL, O_DOCTOR},
        {"json", no_argument, NULL, O_JSON},               {"lease-lock", required_argument, NULL, O_LOCK},
        {"help", no_argument, NULL, O_HELP},               {NULL, 0, NULL, 0},
    };
    int c;
    uint64_t v;
    while ((c = getopt_long(argc, argv, "", opts, NULL)) != -1) {
        switch (c) {
        case O_SOCKET: a->socket_path = optarg; break;
        case O_CONNECT: a->connect_path = optarg; break;
        case O_VSOCK:
            if (!parse_u64(optarg, UINT32_MAX - 1, &v) || v == 0) return -1;
            a->vsock_port = (uint32_t)v;
            a->has_vsock = true;
            break;
        case O_MODE:
            if (!strcmp(optarg, "vm-guest")) g.mode = SCRY_GLASS_MODE_VM_GUEST;
            else if (!strcmp(optarg, "host-lease")) g.mode = SCRY_GLASS_MODE_HOST_LEASE;
            else return -1;
            a->mode_set = true;
            break;
        case O_OPTIN: g.opt_in_host_lease = true; break;
        case O_TTL:
            if (!parse_u64(optarg, UINT64_MAX / 1000000ULL, &v) || v == 0) return -1;
            g.lease_ttl_ms = v;
            break;
        case O_OWNER:
            if (!copy_arg(g.lease_owner, sizeof(g.lease_owner), optarg)) return -1;
            break;
        case O_PID:
            if (!parse_u64(optarg, INT_MAX, &v) || v == 0) return -1;
            g.target_pid = (pid_t)v;
            break;
        case O_BUNDLE:
            if (!copy_arg(g.bundle_id, sizeof(g.bundle_id), optarg)) return -1;
            break;
        case O_PROBE:
            if (!copy_arg(g.probe_socket, sizeof(g.probe_socket), optarg)) return -1;
            break;
        case O_EVIDENCE:
            if (!copy_arg(g.evidence_dir, sizeof(g.evidence_dir), optarg) || optarg[0] != '/') return -1;
            break;
        case O_DOCTOR: a->doctor = true; break;
        case O_JSON: a->json = true; break;
        case O_LOCK: a->lease_lock = optarg; break;
        case O_HELP: return 1;
        default: return -1;
        }
    }
    return optind == argc ? 0 : -1;
}

static void default_evidence_dir(void) {
    if (g.evidence_dir[0]) return;
    const char *env = getenv(SCRY_ENV_GLASS_EVIDENCE_DIR);
    const char *state = getenv(SCRY_ENV_GLASS_STATE_DIR);
    const char *tmp = getenv("TMPDIR");
    if (env && env[0] == '/') snprintf(g.evidence_dir, sizeof(g.evidence_dir), "%s", env);
    else if (state && state[0] == '/') snprintf(g.evidence_dir, sizeof(g.evidence_dir), "%s/evidence", state);
    else snprintf(g.evidence_dir, sizeof(g.evidence_dir), "%s/scry-glass-%u/evidence", tmp && tmp[0] == '/' ? tmp : "/tmp", (unsigned)geteuid());
    size_t n = strlen(g.evidence_dir);
    while (n > 1 && g.evidence_dir[n - 1] == '/') g.evidence_dir[--n] = '\0';
}

static void cleanup(void) {
    scry_glass_hid_release_held(&g);
    scry_glass_tap_stop(&g);
    pthread_mutex_lock(&g.lease_mutex);
    scry_glass_lease_force_release(&g.lease);
    pthread_mutex_unlock(&g.lease_mutex);
    scry_glass_bridge_close(&g.bridge);
    scry_glass_refs_clear(&g);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        g.client_fd = -1;
        g.mode = SCRY_GLASS_MODE_VM_GUEST;
        g.lease_ttl_ms = SCRY_GLASS_DEFAULT_LEASE_TTL_MS;
        pthread_mutex_init(&g.lease_mutex, NULL);
        scry_glass_bridge_init(&g.bridge);
        ScryGlassArgs args = {0};
        int prc = parse_args(argc, argv, &args);
        if (prc) {
            usage(prc > 0 ? stdout : stderr);
            return prc > 0 ? 0 : 2;
        }
        g.vsock_transport = args.has_vsock;
        if (!g.lease_owner[0]) snprintf(g.lease_owner, sizeof(g.lease_owner), "scry-glassd-%d", (int)getpid());
        const char *lock = NULL;
        if (args.lease_lock) {
            const char *allow = getenv(SCRY_ENV_GLASS_ALLOW_TEST_LOCK);
            if (!allow || strcmp(allow, "1")) {
                startup_error(args.json, SCRY_GLASS_ERR_INVALID_ARG, "--lease-lock requires %s=1 (test-only)", SCRY_ENV_GLASS_ALLOW_TEST_LOCK);
                return 2;
            }
            lock = args.lease_lock;
        }
        scry_glass_lease_init(&g.lease, lock);
        scry_glass_tcc_preflight(&g.tcc);
        g.hv_vmm_present = hv_vmm_present();
        scry_glass_display_query(&g);
        if (args.doctor) {
            json_t *doc = doctor_json();
            bool ok = json_is_true(json_object_get(doc, "ok"));
            if (args.json) {
                char *text = json_dumps(doc, JSON_INDENT(2) | JSON_SORT_KEYS);
                printf("%s\n", text ? text : "{}");
                free(text);
            } else {
                print_doctor_text(doc);
            }
            json_decref(doc);
            return ok ? 0 : 1;
        }
        int transports = (args.socket_path != NULL) + (args.connect_path != NULL) + args.has_vsock;
        if (transports != 1) {
            usage(stderr);
            return 2;
        }
        if (g.mode == SCRY_GLASS_MODE_VM_GUEST) {
            if (!scry_glass_validate_guest_context(g.hv_vmm_present, g.vsock_transport)) {
                startup_error(args.json, SCRY_GLASS_ERR_HOST_LEASE_REQUIRED,
                              "vm-guest mode requires kern.hv_vmm_present=1; on a bare-metal host use --mode host-lease --opt-in-host-lease");
                return 3;
            }
            g.include_base64 = true;
        } else if (!g.opt_in_host_lease) {
            startup_error(args.json, SCRY_GLASS_ERR_HOST_LEASE_REQUIRED, "host-lease mode requires --opt-in-host-lease");
            return 3;
        }
        default_evidence_dir();
        signal(SIGPIPE, SIG_IGN);
        signal(SIGINT, on_signal);
        signal(SIGTERM, on_signal);
        char err[SCRY_MAX_TEXT] = "";
        if (scry_glass_hid_init(&g, err, sizeof(err))) {
            startup_error(args.json, SCRY_GLASS_ERR_HID_FAILED, "%s", err);
            return 4;
        }
        if (g.tcc.listen_event) scry_glass_tap_start(&g, err, sizeof(err));
        else snprintf(g.tap_error, sizeof(g.tap_error), "Input Monitoring (ListenEvent) not granted; no human-input tap");
        if (g.mode == SCRY_GLASS_MODE_HOST_LEASE) {
            char code[64] = "", msg[SCRY_MAX_TEXT] = "";
            scry_glass_tap_refresh(&g);
            pthread_mutex_lock(&g.lease_mutex);
            int rc = scry_glass_lease_acquire(&g.lease, g.lease_owner, g.opt_in_host_lease, scry_glass_now_monotonic_ns(), g.lease_ttl_ms,
                                              code, sizeof(code), msg, sizeof(msg));
            pthread_mutex_unlock(&g.lease_mutex);
            if (rc) {
                startup_error(args.json, code, "%s", msg);
                cleanup();
                return 3;
            }
            scry_glass_tap_refresh(&g);
        }
        if (g.probe_socket[0]) {
            if (scry_glass_bridge_listen(&g.bridge, g.probe_socket, err, sizeof(err))) {
                startup_error(args.json, SCRY_GLASS_ERR_PROBE_BRIDGE, "%s", err);
                cleanup();
                return 4;
            }
            g.bridge.sink = bridge_sink;
        }
        uint64_t deadline = scry_glass_now_monotonic_ns() + (uint64_t)SCRY_DEFAULT_HANDSHAKE_TIMEOUT_MS * 1000000ULL;
        while (!g_stop && scry_glass_resolve_target(&g) <= 0 && g.bundle_id[0] && scry_glass_now_monotonic_ns() < deadline) {
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, true);
        }
        if (g.probe_socket[0]) {
            int prc = wait_probe(SCRY_DEFAULT_HANDSHAKE_TIMEOUT_MS, err, sizeof(err));
            if (prc < 0) {
                snprintf(g.probe_startup_error, sizeof(g.probe_startup_error), "%s",
                         err[0] ? err : "probe handshake rejected");
                startup_error(args.json, SCRY_GLASS_ERR_PROBE_BRIDGE, "%s", g.probe_startup_error);
                cleanup();
                return 4;
            }
        }
        int rc = 0;
        if (args.connect_path) {
            int fd = connect_unix(args.connect_path);
            if (fd < 0) {
                startup_error(args.json, SCRY_GLASS_ERR_PROBE_BRIDGE, "connect %s: %s", args.connect_path, strerror(-fd));
                rc = 4;
            } else {
                serve_client(fd);
                close(fd);
            }
        } else {
            int listener = args.socket_path ? scry_glass_listen_unix(args.socket_path, err, sizeof(err)) : listen_vsock(args.vsock_port);
            if (listener < 0) {
                startup_error(args.json, SCRY_GLASS_ERR_PROBE_BRIDGE, "listen failed: %s", err[0] ? err : strerror(-listener));
                rc = 4;
            } else {
                accept_loop(listener, args.socket_path != NULL);
                close(listener);
                if (args.socket_path) unlink(args.socket_path);
            }
        }
        cleanup();
        return rc;
    }
}
