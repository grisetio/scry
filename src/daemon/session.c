#include "daemon.h"

#include <ctype.h>
#include <sys/stat.h>

static Session *sessions;

Session *session_first(void) {
    return sessions;
}

Session *session_find(const char *name) {
    for (Session *s = sessions; s; s = s->next) {
        if (eq(s->name, name)) return s;
    }
    return NULL;
}

Session *session_new(const char *name) {
    Session *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->name = strdup(name);
    s->probe = -1;
    s->history = calloc(1, sizeof(*s->history));
    if (!s->history || !s->name || pthread_mutex_init(&s->history->lock, NULL)) {
        free(s->name);
        free(s->history);
        free(s);
        return NULL;
    }
    s->ledger.time_source = SCRY_TIME_WALL;
    s->journal = json_array();
    s->films = json_object();
    s->values = json_object();
    s->reported_static = json_object();
    s->samples = json_array();
    return s;
}

void session_stop(Session *s, State state) {
    bool was_running = s->state == RUNNING;
    s->state = state;
    if (was_running && state != CRASHED) probe_quit(s);
    probe_disconnect(s);
    terminate_target(s);
    s->glass_host_owned = false;
    s->host_probe_socket[0] = 0;
    if (*s->socket) {
        scry_ipc_cleanup_socket(s->socket, s->link);
        s->socket[0] = s->link[0] = 0;
    }
    if (s->world) {
        scry_world_stop(s->world);
        scry_world_destroy(s->world);
        s->world = NULL;
    }
    if (*s->home) {
        if (scry_ipc_rm_rf(s->home)) perror("scryd: remove session home");
        else s->home[0] = 0;
    }
    tree_clear(&s->bound);
    tree_clear(&s->live);
    s->pointer.active = false;
}

void session_free(Session *s) {
    if (!s) return;
    session_stop(s, CLOSED);
    if (s->isolated && *s->dir && scry_ipc_rm_rf(s->dir)) perror("scryd: remove replay directory");
    pthread_mutex_destroy(&s->history->lock);
    free(s->history);
    free(s->name);
    json_decref(s->hello);
    json_decref(s->host_info);
    json_decref(s->options);
    json_decref(s->exit_info);
    json_decref(s->initial);
    json_decref(s->journal);
    json_decref(s->films);
    json_decref(s->values);
    json_decref(s->reported_static);
    json_decref(s->samples);
    free(s);
}

void session_shutdown(void) {
    while (sessions) {
        Session *s = sessions;
        sessions = s->next;
        session_free(s);
    }
}

void session_prune(void) {
    Session **link = &sessions;
    while (*link) {
        Session *s = *link;
        if (s->state == CLOSED && !s->executing) {
            *link = s->next;
            session_free(s);
        } else link = &s->next;
    }
}

void check_crash(Session *s) {
    if (s->state != RUNNING) return;
    bool exited = child_exited(s);
    if (!exited && s->probe >= 0) return;
    if (!exited && s->glass_host_owned) probe_lost(s);
    if (!exited && !s->glass_host_owned) {
        uint64_t deadline = scry_monotonic_ns() + 20 * NS_PER_MS;
        while (!child_exited(s) && scry_monotonic_ns() < deadline) poll(NULL, 0, 1);
    }
    session_stop(s, CRASHED);
    ScryFinding f = {.severity = SCRY_SEVERITY_FAIL, .action_id = s->active};
    const char *host_code = host_stop_code(s);
    if (host_code) {
        snprintf(f.summary, sizeof(f.summary), "%s %s", host_code, s->host_termination_msg);
        add_finding(s, &f, host_code);
        return;
    }
    snprintf(f.summary, sizeof(f.summary), "TARGET_CRASH %s exit=%lld %s",
             str(s->exit_info, "signal_name", ""), (long long)integer(s->exit_info, "exit_code", -1),
             str(s->exit_info, "stderr_tail", ""));
    COPY(f.evidence_path, s->log);
    add_finding(s, &f, "TARGET_CRASH");
}

void session_tick(Session *busy) {
    for (Session *s = sessions; s; s = s->next) {
        if (s == busy || s->executing || s->state != RUNNING) continue;
        probe_drain(s);
        check_crash(s);
        uint64_t ttl = (uint64_t)integer(s->options, "ttl_ms", (json_int_t)ttl_ms);
        if (s->state == RUNNING && scry_monotonic_ns() - s->last_activity >= ttl * NS_PER_MS)
            session_stop(s, REAPED);
    }
}

json_t *session_status(Session *s) {
    static const char *names[] = {"closed", "running", "crashed", "reaped"};
    json_t *info = json_pack("{s:s,s:s,s:b,s:b,s:b,s:i,s:s,s:s,s:s,s:s,s:I,s:I}",
        "session", s->name, "state", names[s->state], "running", s->state == RUNNING,
        "crashed", s->state == CRASHED, "reaped", s->state == REAPED,
        "pid", (int)s->pid, "binary", str(s->options, "binary", ""), "home", s->home,
        "probe_socket", s->socket, "log", s->log, "ttl_ms", integer(s->options, "ttl_ms", (json_int_t)ttl_ms),
        "journal_length", (json_int_t)json_array_size(s->journal));
    PUT(info, "name", json_string(s->name));
    PUT(info, "generation", json_integer(s->generation));
    PUT(info, "actions", json_integer((json_int_t)s->last_action));
    PUT(info, "findings", json_integer((json_int_t)s->history->finding_count));
    pthread_mutex_lock(&s->history->lock);
    PUT(info, "events", json_integer((json_int_t)s->history->event_count));
    pthread_mutex_unlock(&s->history->lock);
    if (s->hello) {
        json_object_set(info, "probe", s->hello);
        PUT(info, "bundle_id", json_string(str(s->hello, "bundle_id", "")));
        PUT(info, "stage", json_string(scry_ipc_stage_name(s->ledger.stage)));
    }
    if (s->exit_info) {
        json_object_set(info, "exit", s->exit_info);
        json_object_update_missing(info, s->exit_info);
    }
    if (s->world) PUT(info, "world_map", scry_world_build_map_json(s->world));
    if (s->host_info) {
        json_t *host = json_deep_copy(s->host_info);
        PUT(host, "connected", json_boolean(s->glass_host_owned && s->probe >= 0));
        PUT(host, "sandbox", host_sandbox_json(s));
        if (*s->host_termination_code) {
            PUT(host, "termination_code", json_string(s->host_termination_code));
            PUT(host, "termination_message", json_string(s->host_termination_msg));
        }
        PUT(info, "glass_host", host);
    }
    return info;
}

static bool session_dirs(Session *s) {
    char safe[SCRY_MAX_ID];
    size_t n = strlen(s->name);
    bool simple = n > 0 && n < sizeof(safe) && s->name[0] != '.';
    for (size_t i = 0; simple && i < n; i++) {
        unsigned char ch = (unsigned char)s->name[i];
        if (!isalnum(ch) && ch != '-' && ch != '_' && ch != '.') simple = false;
    }
    if (simple) COPY(safe, s->name);
    else snprintf(safe, sizeof(safe), ".%016llx", (unsigned long long)scry_fnv1a_64(s->name, n));
    struct stat st;
    if (s->isolated && !*s->dir) {
        char tmp[SCRY_MAX_PATH];
        if (snprintf(tmp, sizeof(tmp), "%s/sessions/.replay-XXXXXX", state_dir) >= (int)sizeof(tmp) ||
            !ensure_parent(tmp) || !mkdtemp(tmp)) return false;
        COPY(s->dir, tmp);
    } else if (!s->isolated && snprintf(s->dir, sizeof(s->dir), "%s/sessions/%s", state_dir, safe) >= (int)sizeof(s->dir))
        return false;
    if (snprintf(s->log, sizeof(s->log), "%s/target.log", s->dir) >= (int)sizeof(s->log) ||
        scry_ipc_mkdir_p(s->dir, 0700) || lstat(s->dir, &st) || !S_ISDIR(st.st_mode)) return false;
    return snprintf(s->evidence, sizeof(s->evidence), "%s/evidence", s->dir) < (int)sizeof(s->evidence) &&
           !scry_ipc_mkdir_p(s->evidence, 0700) && !chmod(s->evidence, 0700);
}

static bool paths(Session *s) {
    char home[SCRY_MAX_PATH];
    if (!session_dirs(s) || snprintf(home, sizeof(home), "%s/home-XXXXXX", s->dir) >= (int)sizeof(home) ||
        !mkdtemp(home)) return false;
    COPY(s->home, home);
    return true;
}

static int listen_probe(Session *s) {
    char path[SCRY_MAX_PATH], link[SCRY_MAX_PATH];
    if (scry_ipc_resolve_socket_path(s->dir, "probe.sock", path, sizeof(path), link, sizeof(link)))
        return -1;
    int fd = listen_owned(path, link);
    if (fd >= 0) {
        COPY(s->socket, path);
        COPY(s->link, link);
    }
    return fd;
}

static void attach_status(Action *a) {
    json_t *info = session_status(a->s);
    json_object_update(a->data, info);
    json_decref(info);
}

bool session_start(Action *a, json_t *options, json_t *initial) {
    Session *s = a->s;
    json_t *opts = json_deep_copy(options);
    if (!launch_options(a, opts)) {
        json_decref(opts);
        return false;
    }
    json_object_del(opts, "auth_token");
    bool host = host_glass_options(opts);
    bool reuse = host && eq(a->cmd, "reload") && s->state == RUNNING && s->glass_host_owned && s->probe >= 0;
    int host_fd = -1;
    Line host_line = {0};
    json_t *ready = NULL;
    if (host) {
        bool ok;
        if (reuse) {
            ok = host_begin_reload(a, opts, &ready);
            if (ok) {
                host_fd = s->probe;
                host_line = s->line;
                s->probe = -1;
                s->line = (Line){0};
            }
        } else if (!session_dirs(s)) {
            reject(a, "SESSION_DIRECTORY", "Cannot create session evidence directory: %s", strerror(errno));
            ok = false;
        } else ok = host_prelaunch(a, opts, &host_fd, &host_line, &ready);
        if (!ok) {
            json_decref(opts);
            attach_status(a);
            return false;
        }
    }
    json_incref(initial);
    session_stop(s, CLOSED);
    s->host_termination_code[0] = 0;
    s->host_termination_msg[0] = 0;
    if (!reuse) {
        json_decref(s->host_info);
        s->host_info = NULL;
    }
    pthread_mutex_lock(&s->history->lock);
    s->history->event_count = 0;
    s->history->finding_count = 0;
    s->history->reported = 0;
    pthread_mutex_unlock(&s->history->lock);
    a->finding_start = 0;
    json_decref(s->options);
    s->options = opts;
    json_decref(s->hello);
    json_decref(s->exit_info);
    s->hello = s->exit_info = NULL;
    s->ledger = (ScryFidelityLedger){.time_source = SCRY_TIME_WALL};
    s->advertised = 0;
    s->image_rev = s->generation = 0;
    s->look = s->metrics = SUPPORT_UNKNOWN;
    json_object_clear(s->values);
    json_object_clear(s->reported_static);
    json_array_clear(s->samples);
    if (!paths(s)) reject(a, "SESSION_DIRECTORY", "Cannot create isolated home: %s", strerror(errno));
    if (!a->error) start_world(a, initial);
    json_decref(initial);
    if (host) host_adopt(s, host_fd, &host_line, ready, opts);
    int listener = -1;
    if (!a->error && !host) {
        listener = listen_probe(s);
        if (listener < 0) reject(a, "PROBE_SOCKET", "Cannot listen for probe: %s", strerror(errno));
    }
    if (!a->error && spawn_target(a) && (host ? host_attach(a) : probe_hello(a, listener))) {
        json_t *clock = GET(s->initial, "clock");
        if (flag(clock, "frozen")) {
            json_t *params = json_pack("{s:s,s:s,s:O}", "action", "freeze", "op", "freeze", "clock", clock);
            json_t *reply = probe_call(a, SCRY_PROBE_OP_CLOCK, params);
            if (reply) {
                set_time_source(s, SCRY_TIME_VIRTUAL);
                observe(s, SCRY_CAP_SCHEDULE);
            }
            json_decref(reply);
            json_decref(params);
        }
        if (!a->error) refresh(a, true);
        if (!a->error) {
            Image image = {0};
            json_t *meta = snapshot_frame(a, &image, "open");
            analyze_frame(a, meta ? &image.view : NULL, integer(meta, "window_number", 0), false);
            if (meta) PUT(a->data, "initial_frame", meta);
            image_release(&image);
        }
        if (!a->error && child_exited(s)) reject(a, "TARGET_EXITED", "Target exited after hello");
    }
    if (listener >= 0) close(listener);
    if (a->error) {
        State fail_state = (eq(a->cmd, "open") || s->isolated) ? CLOSED : CRASHED;
        session_stop(s, fail_state);
        attach_status(a);
        return false;
    }
    s->state = RUNNING;
    s->last_activity = scry_monotonic_ns();
    attach_status(a);
    return true;
}

static void start_command(Action *a) {
    Session *s = a->s;
    bool opening = eq(a->cmd, "open"), switching = eq(a->cmd, "stage");
    if (opening && s->state == RUNNING) {
        reject(a, "SESSION_EXISTS", "Session %s is already running", s->name);
        return;
    }
    if (!opening && !s->options) {
        reject(a, "NO_SESSION", "No launch configuration for %s", s->name);
        return;
    }
    const char *old_stage = scry_ipc_stage_name(s->ledger.stage);
    const char *stage = str(a->args, "stage", opening ? "layout" : old_stage);
    const char *host = str(a->args, "host", eq(stage, "layout") ? "local" :
                           eq(stage, old_stage) ? scry_stage_host_name(s->ledger.stage) : "vm");
    if ((switching && !GET(a->args, "stage")) ||
        (GET(a->args, "stage") && !json_is_string(GET(a->args, "stage"))) ||
        (GET(a->args, "host") && !json_is_string(GET(a->args, "host"))) ||
        (!eq(stage, "layout") && !eq(stage, "glass")) || (!eq(host, "local") && !eq(host, "vm"))) {
        reject(a, "INVALID_STAGE", "Expected layout or glass and local or vm");
        return;
    }
    if (switching && s->state == RUNNING && eq(stage, old_stage) && eq(host, scry_stage_host_name(s->ledger.stage))) {
        attach_status(a);
        return;
    }
    json_t *options = json_deep_copy(opening ? a->args : s->options);
    if (!opening) {
        json_t *ni = GET(a->args, "non_interactive");
        json_t *aw = GET(a->args, "auth_wait_ms");
        if (ni) PUT(options, "non_interactive", json_incref(ni));
        else json_object_del(options, "non_interactive");
        if (aw) PUT(options, "auth_wait_ms", json_incref(aw));
        else json_object_del(options, "auth_wait_ms");
    }
    PUT(options, "stage", json_string(stage));
    PUT(options, "host", json_string(host));
    if (!validate_stage_backend(a, options)) {
        json_decref(options);
        return;
    }
    if (eq(a->cmd, "reload") && !build_target(a, str(a->args, "build", NULL))) {
        json_decref(options);
        return;
    }
    bool restore = switching || (!opening && flag(a->args, "replay"));
    if (restore && !journal_valid(s->journal)) {
        json_decref(options);
        reject(a, "INVALID_CHECK", "Replay needs mutations with stable locators and valid expectations");
        return;
    }
    json_t *initial = opening ? NULL : restore || !s->world ? json_incref(s->initial) :
                      scry_world_export_frozen(s->world);
    bool started = session_start(a, options, initial);
    json_decref(options);
    json_decref(initial);
    if (!started) return;
    if (!eq(stage, scry_ipc_stage_name(s->ledger.stage)) || !eq(host, scry_stage_host_name(s->ledger.stage))) {
        defect(a, SCRY_DEFECT_STAGE_DIVERGENCE, SCRY_SEVERITY_FAIL, NULL, "Probe reported a different stage or host");
        reject(a, "STAGE_UNAVAILABLE", "Requested %s/%s, probe reported %s/%s", stage, host,
               scry_ipc_stage_name(s->ledger.stage), scry_stage_host_name(s->ledger.stage));
        session_stop(s, opening ? CLOSED : CRASHED);
        attach_status(a);
        return;
    }
    if (opening && !session_find(s->name)) {
        s->next = sessions;
        sessions = s;
    }
    if (restore) replay(a, s->journal, switching);
    else {
        s->baseline_stage = s->ledger.stage;
        json_array_clear(s->journal);
        json_object_clear(s->films);
        s->last_action = 0;
    }
    attach_status(a);
    snprintf(a->summary, sizeof(a->summary), "%s %s pid=%d", a->cmd, s->name, s->pid);
}

void lifecycle(Action *a) {
    Session *s = a->s;
    if (eq(a->cmd, "status")) {
        attach_status(a);
        json_t *all = json_array();
        for (Session *entry = sessions; entry; entry = entry->next) {
            if (entry->state != CLOSED) json_array_append_new(all, session_status(entry));
        }
        PUT(a->data, "sessions", all);
        snprintf(a->summary, sizeof(a->summary), "%s: %s", s->name, str(a->data, "state", ""));
    } else if (eq(a->cmd, "close")) {
        int count = 0;
        for (Session *entry = sessions; entry; entry = entry->next) {
            if ((flag(a->args, "all") || entry == s) && entry->state != CLOSED) {
                session_stop(entry, CLOSED);
                count++;
            }
        }
        PUT(a->data, "closed", json_integer(count));
        snprintf(a->summary, sizeof(a->summary), "Closed %d session(s)", count);
    } else start_command(a);
}
