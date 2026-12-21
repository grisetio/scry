#include "daemon.h"

#include <math.h>
#include <sys/stat.h>

#define FILM_MAX 64

void tree_clear(Tree *tree) {
    json_decref(tree->data);
    json_decref(tree->index);
    free(tree->items);
    *tree = (Tree){0};
}

const ScryElementSnapshot *by_ref(const Tree *tree, const char *ref) {
    if (!ref) return NULL;
    json_int_t i = integer(tree->index, ref, -1);
    return i < 0 ? NULL : &tree->items[i];
}

const ScryElementSnapshot *by_locator(const Tree *tree, const char *locator) {
    const ScryElementSnapshot *match = NULL;
    if (!locator || !*locator) return NULL;
    for (size_t i = 0; i < tree->count; i++) {
        if (!eq(tree->items[i].semantic_locator, locator)) continue;
        if (match) return NULL;
        match = &tree->items[i];
    }
    return match;
}

static const ScryElementSnapshot *by_identifier(const Tree *tree, const char *identifier) {
    const ScryElementSnapshot *match = NULL;
    if (!identifier || !*identifier) return NULL;
    for (size_t i = 0; i < tree->count; i++) {
        if (!eq(tree->items[i].identifier, identifier)) continue;
        if (match) return NULL;
        match = &tree->items[i];
    }
    return match;
}

const ScryElementSnapshot *lookup(const Tree *tree, const char *query) {
    if (!query || !*query) return NULL;
    if (query[0] == '@') return by_ref(tree, query);
    if (!strncmp(query, "id:", 3)) return by_identifier(tree, query + 3);
    if (strchr(query, '=')) return by_locator(tree, query);
    return by_ref(tree, query);
}

static const ScryElementSnapshot *at_point(const Tree *tree, double x, double y) {
    const ScryElementSnapshot *best = NULL;
    for (size_t i = 0; i < tree->count; i++) {
        const ScryElementSnapshot *item = &tree->items[i];
        ScryRect r = item->frame_pt;
        if (item->visible && x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h &&
            (!best || r.w * r.h <= best->frame_pt.w * best->frame_pt.h)) best = item;
    }
    return best;
}

static bool same(const ScryElementSnapshot *a, const ScryElementSnapshot *b) {
    return a && b && eq(a->role, b->role) && eq(a->title, b->title) &&
           eq(a->identifier, b->identifier) && eq(a->owning_ivar, b->owning_ivar) &&
           eq(a->semantic_locator, b->semantic_locator);
}

static bool text_field(json_t *v, const char *key, char *out, size_t size, bool encode) {
    json_t *field = GET(v, key);
    if (!field || json_is_null(field)) return true;
    if (json_is_string(field)) {
        copy_text(out, size, json_string_value(field));
        return true;
    }
    if (!encode) return false;
    char *text = json_dumps(field, JSON_ENCODE_ANY | JSON_COMPACT | JSON_SORT_KEYS);
    if (!text) return false;
    copy_text(out, size, text);
    free(text);
    return true;
}

static bool bool_field(json_t *v, const char *key, bool fallback, bool *out) {
    json_t *field = GET(v, key);
    if (!field || json_is_null(field)) {
        *out = fallback;
        return true;
    }
    if (!json_is_boolean(field)) return false;
    *out = json_is_true(field);
    return true;
}

static bool number_field(json_t *v, const char *key, double *out) {
    json_t *field = GET(v, key);
    if (!field || json_is_null(field)) return true;
    if (!json_is_number(field) || !isfinite(json_number_value(field))) return false;
    *out = json_number_value(field);
    return true;
}

static bool rect_field(json_t *v, const char *key, const char *alias, ScryRect *out) {
    json_t *bounds = GET(v, key) ? GET(v, key) : alias ? GET(v, alias) : NULL;
    if (!bounds || json_is_null(bounds)) return true;
    if (!json_is_object(bounds) || !json_is_number(GET(bounds, "x")) || !json_is_number(GET(bounds, "y")) ||
        number(bounds, "w", number(bounds, "width", -1)) < 0 ||
        number(bounds, "h", number(bounds, "height", -1)) < 0) return false;
    *out = parse_rect(bounds);
    return true;
}

static void build_locator(ScryElementSnapshot *e) {
    if (scry_build_semantic_locator(e, e->semantic_locator, sizeof(e->semantic_locator)) >= 0) return;
    char text[SCRY_MAX_TEXT * 4];
    size_t used = 0;
    const struct { const char *key, *value; } parts[] = {
        {"role", e->role}, {"id", e->identifier}, {"title", e->title}, {"ivar", e->owning_ivar}};
    for (size_t i = 0; i < COUNT(parts); i++) {
        if (!parts[i].value[0]) continue;
        int n = snprintf(text + used, sizeof(text) - used, "%s%s=%s", used ? ";" : "", parts[i].key, parts[i].value);
        if (n < 0 || (size_t)n >= sizeof(text) - used) break;
        used += (size_t)n;
    }
    if (!used) snprintf(text, sizeof(text), "ref=%s", e->ref);
    COPY(e->semantic_locator, text);
}

static bool parse_element(json_t *v, uint32_t generation, ScryElementSnapshot *e) {
    if (!json_is_object(v)) return false;
    e->generation = generation;
    json_t *ref = GET(v, "ref");
    if (!json_is_string(ref) || !json_string_length(ref) || json_string_length(ref) >= sizeof(e->ref)) return false;
    memcpy(e->ref, json_string_value(ref), json_string_length(ref) + 1);
    const struct { const char *key; char *out; size_t size; bool encode; } fields[] = {
        {"role", e->role, sizeof(e->role), false}, {"title", e->title, sizeof(e->title), false},
        {"identifier", e->identifier, sizeof(e->identifier), false},
        {"owning_ivar", e->owning_ivar, sizeof(e->owning_ivar), false},
        {"source_loc", e->source_loc, sizeof(e->source_loc), false},
        {"value", e->value, sizeof(e->value), true}, {"tooltip", e->tooltip, sizeof(e->tooltip), false},
        {"class_name", e->class_name, sizeof(e->class_name), false},
        {"object_id", e->object_id, sizeof(e->object_id), true},
        {"semantic_locator", e->semantic_locator, sizeof(e->semantic_locator), false}
    };
    for (size_t i = 0; i < COUNT(fields); i++) {
        if (!text_field(v, fields[i].key, fields[i].out, fields[i].size, fields[i].encode)) return false;
    }
    json_t *parent = GET(v, "parent_ref");
    if (parent && !json_is_null(parent) && !json_is_string(parent)) return false;
    if (json_is_string(parent) && json_string_length(parent) < sizeof(e->parent_ref))
        memcpy(e->parent_ref, json_string_value(parent), json_string_length(parent) + 1);
    json_t *window = GET(v, "window_number");
    if (window && !json_is_null(window) && !json_is_integer(window)) return false;
    e->window_number = json_is_integer(window) ? (int64_t)json_integer_value(window) : 0;
    if (!rect_field(v, "frame", "frame_pt", &e->frame_pt) || !rect_field(v, "clip_frame", NULL, &e->clip_frame))
        return false;
    const struct { const char *key; double *out; } numbers[] = {
        {"font_size_pt", &e->font_size_pt}, {"corner_radius_pt", &e->corner_radius_pt},
        {"rasterization_scale", &e->rasterization_scale}, {"text_extent_h_pt", &e->text_extent_h_pt}};
    for (size_t i = 0; i < COUNT(numbers); i++) {
        if (!number_field(v, numbers[i].key, numbers[i].out)) return false;
    }
    const struct { const char *key; bool fallback; bool *out; } flags[] = {
        {"visible", true, &e->visible}, {"enabled", true, &e->enabled}, {"focused", false, &e->focused},
        {"occluded", false, &e->occluded}, {"clips_to_bounds", false, &e->clips_to_bounds},
        {"is_text", false, &e->is_text}, {"is_truncated", false, &e->is_truncated},
        {"is_hairline", false, &e->is_hairline}, {"is_container", false, &e->is_container},
        {"is_selected", false, &e->is_selected}, {"layer_rasterizes", false, &e->layer_rasterizes}};
    for (size_t i = 0; i < COUNT(flags); i++) {
        if (!bool_field(v, flags[i].key, flags[i].fallback, flags[i].out)) return false;
    }
    if (!e->semantic_locator[0]) {
        build_locator(e);
        PUT(v, "semantic_locator", json_string(e->semantic_locator));
    }
    return true;
}

bool refresh(Action *a, bool bind) {
    Session *s = a->s;
    Tree tree = {.data = probe_call(a, SCRY_PROBE_OP_SEE, NULL)};
    if (!tree.data) return false;
    json_t *elements = GET(tree.data, "elements");
    json_int_t generation = integer(tree.data, "generation", s->generation);
    json_int_t revision = integer(tree.data, "image_rev", (json_int_t)s->image_rev);
    double scale = number(tree.data, "backing_scale", s->ledger.backing_scale);
    if ((GET(tree.data, "generation") && !json_is_integer(GET(tree.data, "generation"))) ||
        (GET(tree.data, "image_rev") && !json_is_integer(GET(tree.data, "image_rev"))) ||
        (GET(tree.data, "backing_scale") && !json_is_number(GET(tree.data, "backing_scale"))) ||
        !json_is_array(elements) || generation < 0 || generation > UINT32_MAX || revision < 0 ||
        scale <= 0 || json_array_size(elements) > 32768) goto invalid;
    size_t count = json_array_size(elements);
    tree.items = calloc(count + 1, sizeof(*tree.items));
    tree.index = json_object();
    if (!tree.items || !tree.index) goto invalid;
    for (size_t i = 0; i < count; i++) {
        ScryElementSnapshot *e = &tree.items[i];
        if (!parse_element(json_array_get(elements, i), (uint32_t)generation, e) ||
            by_ref(&tree, e->ref) || PUT(tree.index, e->ref, json_integer((json_int_t)i))) goto invalid;
        tree.count++;
    }
    if (bind) {
        ScryElementSnapshot *items = calloc(count + 1, sizeof(*items));
        if (!items) goto invalid;
        memcpy(items, tree.items, count * sizeof(*items));
        tree_clear(&s->bound);
        s->bound = (Tree){.items = items, .count = count, .index = json_incref(tree.index)};
    }
    tree_clear(&s->live);
    s->live = tree;
    s->generation = (uint32_t)generation;
    s->image_rev = (uint64_t)revision;
    s->ledger.backing_scale = scale;
    for (size_t i = 0; i < tree.count; i++) {
        const ScryElementSnapshot *e = &tree.items[i];
        if (e->frame_pt.w > 0 && e->frame_pt.h > 0) observe(s, SCRY_CAP_GEOMETRY);
        if (e->role[0]) observe(s, SCRY_CAP_SEMANTICS);
    }
    track_values(a, &s->live);
    return true;
invalid:
    tree_clear(&tree);
    reject(a, "INVALID_TREE", "Malformed, duplicate or unrepresentable probe elements");
    return false;
}

static bool rect_equal(ScryRect a, ScryRect b) {
    return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

static bool differs(const Tree *a, const Tree *b, const char *ignore) {
    if (a->count != b->count) return true;
    for (size_t i = 0; i < a->count; i++) {
        const ScryElementSnapshot *p = &a->items[i], *q = &b->items[i];
        bool self = ignore && eq(p->ref, ignore);
        if (!eq(p->ref, q->ref) || !eq(p->title, q->title) || !eq(p->value, q->value) ||
            !eq(p->role, q->role) || !eq(p->identifier, q->identifier) || !eq(p->object_id, q->object_id) ||
            !eq(p->tooltip, q->tooltip) || !rect_equal(p->frame_pt, q->frame_pt) ||
            (!self && (p->enabled != q->enabled || p->focused != q->focused)) || p->visible != q->visible ||
            p->is_selected != q->is_selected) return true;
    }
    return false;
}

bool tree_changed(const Tree *a, const Tree *b) {
    return differs(a, b, NULL);
}

static bool world_since(Session *s, uint64_t action_id, uint64_t from, uint64_t until) {
    History *h = s->history;
    bool found = false;
    pthread_mutex_lock(&h->lock);
    uint64_t start = h->event_count > EVENT_CAP ? h->event_count - EVENT_CAP : 0;
    for (uint64_t k = start; k < h->event_count && !found; k++) {
        const ScryEvent *e = &h->events[k % EVENT_CAP];
        found = e->action_id == action_id && !strncmp(e->kind, "world.", 6) &&
                e->monotonic_ns >= from && e->monotonic_ns <= until &&
                (eq(e->kind, "world.request") || eq(e->kind, "world.accept") ||
                 eq(e->kind, "world.app_write") || eq(e->kind, "world.held") || !from);
    }
    pthread_mutex_unlock(&h->lock);
    return found;
}

bool world_activity(Session *s, uint64_t action_id) {
    return world_since(s, action_id, 0, UINT64_MAX);
}

bool action_has_event(Session *s, uint64_t action_id, const char *kind) {
    History *h = s->history;
    bool found = false;
    pthread_mutex_lock(&h->lock);
    uint64_t start = h->event_count > EVENT_CAP ? h->event_count - EVENT_CAP : 0;
    for (uint64_t k = start; k < h->event_count && !found; k++) {
        const ScryEvent *e = &h->events[k % EVENT_CAP];
        found = e->action_id == action_id && eq(e->kind, kind);
    }
    pthread_mutex_unlock(&h->lock);
    return found;
}

bool session_has_event(Session *s, const char *kind) {
    History *h = s->history;
    bool found = false;
    pthread_mutex_lock(&h->lock);
    uint64_t start = h->event_count > EVENT_CAP ? h->event_count - EVENT_CAP : 0;
    for (uint64_t k = start; k < h->event_count && !found; k++) {
        found = eq(h->events[k % EVENT_CAP].kind, kind);
    }
    pthread_mutex_unlock(&h->lock);
    return found;
}

static bool recent_world_activity(Session *s, uint64_t since_ns) {
    History *h = s->history;
    bool found = false;
    pthread_mutex_lock(&h->lock);
    uint64_t start = h->event_count > EVENT_CAP ? h->event_count - EVENT_CAP : 0;
    for (uint64_t k = start; k < h->event_count && !found; k++) {
        const ScryEvent *e = &h->events[k % EVENT_CAP];
        found = !strncmp(e->kind, "world.", 6) && e->monotonic_ns >= since_ns;
    }
    pthread_mutex_unlock(&h->lock);
    return found;
}

static void control(Action *a, uint64_t window_ms) {
    Session *s = a->s;
    uint64_t deadline = scry_monotonic_ns() + window_ms * NS_PER_MS;
    Phase phase = a->phase;
    a->phase = PHASE_ASYNC;
    if (!a->ambient) a->ambient = json_object();
    while (a->ambient && !a->error && !stopping && s->probe >= 0 && scry_monotonic_ns() < deadline) {
        poll(NULL, 0, 25);
        probe_drain(s);
        Tree prev = s->live;
        s->live = (Tree){0};
        if (!refresh(a, false)) {
            s->live = prev;
            break;
        }
        for (size_t i = 0; i < s->live.count; i++) {
            const ScryElementSnapshot *now = &s->live.items[i], *old = by_ref(&prev, now->ref);
            if (!old || !eq(old->title, now->title) || !eq(old->value, now->value) ||
                !eq(old->object_id, now->object_id) || !eq(old->tooltip, now->tooltip) ||
                !rect_equal(old->frame_pt, now->frame_pt) || old->is_selected != now->is_selected ||
                old->visible != now->visible) PUT(a->ambient, now->ref, json_true());
        }
        for (size_t i = 0; i < prev.count; i++) {
            if (!by_ref(&s->live, prev.items[i].ref)) PUT(a->ambient, prev.items[i].ref, json_true());
        }
        tree_clear(&prev);
    }
    a->phase = phase;
}

bool settle(Action *a, uint64_t budget_ms) {
    Session *s = a->s;
    uint64_t deadline = scry_monotonic_ns() + budget_ms * NS_PER_MS;
    bool changed = false;
    Phase phase = a->phase;
    a->phase = PHASE_ASYNC;
    while (!a->error && !stopping && s->probe >= 0 && scry_monotonic_ns() < deadline) {
        poll(NULL, 0, 25);
        probe_drain(s);
        Tree prev = s->live;
        s->live = (Tree){0};
        if (!refresh(a, false)) {
            s->live = prev;
            break;
        }
        bool moved = tree_changed(&prev, &s->live);
        tree_clear(&prev);
        if (moved) changed = true;
        else if (changed) break;
    }
    a->phase = phase;
    return changed;
}

static void delta(Action *a, const ScryElementSnapshot *item,
                  const char *field, json_t *before, json_t *after) {
    if (!json_equal(before, after)) {
        json_array_append_new(a->deltas, json_pack("{s:s,s:s,s:s,s:O,s:O}", "ref", item->ref,
            "locator", item->semantic_locator, "field", field, "before", before, "after", after));
    }
    json_decref(before);
    json_decref(after);
}

void compare(Action *a, const Tree *before) {
    const Tree *after = &a->s->live;
    for (size_t i = 0; i < before->count; i++) {
        const ScryElementSnapshot *item = &before->items[i], *now = by_ref(after, item->ref);
        if (!now) {
            delta(a, item, "present", json_true(), json_false());
            continue;
        }
        delta(a, item, "title", json_string(item->title), json_string(now->title));
        delta(a, item, "value", json_string(item->value), json_string(now->value));
        delta(a, item, "role", json_string(item->role), json_string(now->role));
        delta(a, item, "identifier", json_string(item->identifier), json_string(now->identifier));
        delta(a, item, "owning_ivar", json_string(item->owning_ivar), json_string(now->owning_ivar));
        delta(a, item, "tooltip", json_string(item->tooltip), json_string(now->tooltip));
        delta(a, item, "frame", rect_json(item->frame_pt), rect_json(now->frame_pt));
        delta(a, item, "enabled", json_boolean(item->enabled), json_boolean(now->enabled));
        delta(a, item, "visible", json_boolean(item->visible), json_boolean(now->visible));
        delta(a, item, "focused", json_boolean(item->focused), json_boolean(now->focused));
        delta(a, item, "selected", json_boolean(item->is_selected), json_boolean(now->is_selected));
        delta(a, item, "occluded", json_boolean(item->occluded), json_boolean(now->occluded));
    }
    for (size_t i = 0; i < after->count; i++) {
        const ScryElementSnapshot *item = &after->items[i];
        if (!by_ref(before, item->ref)) delta(a, item, "present", json_false(), json_true());
    }
}

void see(Action *a) {
    Session *s = a->s;
    Tree before = s->bound;
    s->bound = (Tree){0};
    if (!refresh(a, true)) {
        s->bound = before;
        return;
    }
    if (flag(a->args, "diff")) {
        compare(a, &before);
        analyze(a, &before, NULL, NULL, 0);
    }
    tree_clear(&before);
    const char *query = str(a->args, "ref", NULL);
    const ScryElementSnapshot *selected = query ? lookup(&s->live, query) : NULL;
    json_object_update(a->data, s->live.data);
    json_t *elements = json_array();
    for (size_t i = 0; i < s->live.count; i++) {
        const ScryElementSnapshot *item = &s->live.items[i];
        if (query && item != selected) continue;
        if (flag(a->args, "interactive") && (!item->enabled || !item->visible)) continue;
        json_array_append(elements, json_array_get(GET(s->live.data, "elements"), i));
    }
    PUT(a->data, "elements", elements);
    if (query && !selected) reject(a, "NO_TARGET", "Unknown reference %s", query);
    snprintf(a->summary, sizeof(a->summary), "see: %zu elements", json_array_size(elements));
}

static void stale(Action *a, const ScryElementSnapshot *expected, const char *message) {
    defect(a, SCRY_DEFECT_STALE_TARGET, SCRY_SEVERITY_FAIL, expected, message);
    reject(a, "STALE_TARGET", "%s", message);
}

static const ScryElementSnapshot *resolve(Action *a, json_t *params, json_t *step,
                                          const char *key, const char *stable) {
    Session *s = a->s;
    const char *ref = str(params, key, NULL), *locator = str(params, stable, NULL);
    if ((GET(params, key) && !json_is_null(GET(params, key)) && !ref) ||
        (GET(params, stable) && !locator) || (ref && locator)) {
        reject(a, "INVALID_ARGUMENT", "Expected one string %s or %s", key, stable);
        return NULL;
    }
    const char *query = locator ? locator : ref && ref[0] != '@' ? ref : NULL;
    if (query) {
        const ScryElementSnapshot *e = lookup(&s->live, query);
        if (!e) {
            char msg[SCRY_MAX_TEXT];
            snprintf(msg, sizeof(msg), "STALE locator · expected %s, now missing or ambiguous", query);
            stale(a, NULL, msg);
            return NULL;
        }
        bool portable = !strncmp(query, "id:", 3) || strchr(query, '=');
        PUT(step, stable, json_string(portable ? query : e->semantic_locator));
        PUT(params, key, json_string(e->ref));
        json_object_del(params, stable);
        return e;
    }
    if (!ref) return NULL;
    const ScryElementSnapshot *bound = by_ref(&s->bound, ref);
    const ScryElementSnapshot *live = by_ref(&s->live, ref);
    if (bound) PUT(step, stable, json_string(bound->semantic_locator));
    if (!same(bound, live)) {
        if (!live && bound) {
            ScryRect r = bound->frame_pt;
            live = at_point(&s->live, r.x + r.w / 2, r.y + r.h / 2);
        }
        char message[SCRY_MAX_TEXT];
        snprintf(message, sizeof(message), "STALE %s · expected %s, now %s", ref,
                 bound ? bound->title : "missing", live ? live->title : "missing");
        stale(a, bound, message);
        return NULL;
    }
    return live;
}

static bool point(Action *a, json_t *params, double *x, double *y) {
    json_t *at = GET(params, "at");
    if (json_is_array(at) && json_array_size(at) == 2 &&
        json_is_number(json_array_get(at, 0)) && json_is_number(json_array_get(at, 1))) {
        *x = json_number_value(json_array_get(at, 0));
        *y = json_number_value(json_array_get(at, 1));
    } else if (json_is_object(at)) {
        *x = number(at, "x", NAN);
        *y = number(at, "y", NAN);
    } else if (json_is_string(at)) {
        char extra;
        if (sscanf(json_string_value(at), "%lf,%lf%c", x, y, &extra) != 2) *x = NAN;
    } else {
        *x = number(params, "x", NAN);
        *y = number(params, "y", NAN);
    }
    if (!isfinite(*x) || !isfinite(*y)) {
        reject(a, "INVALID_ARGUMENT", "Expected a finite X,Y point");
        return false;
    }
    Session *s = a->s;
    json_t *sources[] = {params, at};
    for (size_t i = 0; i < COUNT(sources); i++) {
        json_t *v = sources[i];
        if ((GET(v, "rev") && integer(v, "rev", -1) != (json_int_t)s->image_rev) ||
            (GET(v, "image_rev") && integer(v, "image_rev", -1) != (json_int_t)s->image_rev) ||
            (GET(v, "scale") && number(v, "scale", 0) != s->ledger.backing_scale) ||
            (GET(v, "backing_scale") && number(v, "backing_scale", 0) != s->ledger.backing_scale)) {
            stale(a, NULL, "STALE point · image revision or backing scale changed");
            return false;
        }
    }
    return true;
}

static const ScryElementSnapshot *held_now(const Tree *tree, const ScryElementSnapshot *held) {
    const ScryElementSnapshot *now = held->identifier[0] ? by_identifier(tree, held->identifier) : NULL;
    if (!now && held->owning_ivar[0]) {
        for (size_t i = 0; i < tree->count && !now; i++) {
            const ScryElementSnapshot *e = &tree->items[i];
            if (eq(e->owning_ivar, held->owning_ivar) && eq(e->role, held->role)) now = e;
        }
    }
    if (!now) now = by_locator(tree, held->semantic_locator);
    if (!now) {
        const ScryElementSnapshot *e = by_ref(tree, held->ref);
        if (e && eq(e->role, held->role)) now = e;
    }
    return now;
}

static void race(Action *a, const Pointer *p) {
    const ScryElementSnapshot *held = &p->element;
    const ScryElementSnapshot *now = held->ref[0] ? held_now(&a->s->live, held) : at_point(&a->s->live, p->x, p->y);
    if (!held->ref[0] && !now) return;
    if (held->ref[0] && now) {
        ScryRect r = held->frame_pt, q = now->frame_pt;
        bool moved = fabs(r.x - q.x) > 1.0 || fabs(r.y - q.y) > 1.0 || fabs(r.w - q.w) > 1.0 || fabs(r.h - q.h) > 1.0;
        if (!moved && eq(held->title, now->title) && eq(held->identifier, now->identifier)) return;
    }
    char summary[SCRY_MAX_TEXT];
    snprintf(summary, sizeof(summary), "TARGET_MOVED_RACE %s · expected %s, now %s",
             held->ref, held->title, now ? now->title : "missing");
    defect_named(a, SCRY_DEFECT_TARGET_MOVED_RACE, SCRY_SEVERITY_WARN, held->ref[0] ? held : NULL, summary);
}

static void merge_deltas(Action *a, const Tree *before) {
    json_t *v;
    size_t i;
    json_array_foreach(GET(a->data, "deltas"), i, v) {
        if (!json_is_object(v)) continue;
        const char *ref = str(v, "ref", NULL);
        const ScryElementSnapshot *e = by_ref(before, ref);
        if (!e) e = by_ref(&a->s->live, ref);
        if (e) PUT(v, "locator", json_string(e->semantic_locator));
        bool duplicate = false;
        size_t j;
        json_t *d;
        json_array_foreach(a->deltas, j, d) {
            if (eq(str(d, "field", NULL), str(v, "field", NULL)) &&
                eq(str(d, "locator", NULL), str(v, "locator", NULL))) duplicate = true;
        }
        if (!duplicate) json_array_append(a->deltas, v);
    }
}

static bool user_input(const char *cmd) {
    return eq(cmd, "click") || eq(cmd, "press") || eq(cmd, "type") || eq(cmd, "drag") ||
           eq(cmd, "scroll") || eq(cmd, "up") || eq(cmd, "modal") || eq(cmd, "resize");
}

static bool activation(const char *cmd) {
    return eq(cmd, "click") || eq(cmd, "press") || eq(cmd, "type") || eq(cmd, "modal");
}

static bool film_directory(Session *s, uint64_t id, char *out, size_t size) {
    char tag[64];
    snprintf(tag, sizeof(tag), "film-%llu", (unsigned long long)id);
    return evidence_path(s, out, size, tag, "") && scry_ipc_mkdir_p(out, 0700) == 0;
}

static size_t load_film(Action *a, json_t *frames, Image *images, json_t *meta) {
    size_t count = 0;
    size_t i;
    json_t *frame;
    json_array_foreach(frames, i, frame) {
        if (count == FILM_MAX || a->error) break;
        const char *path = str(frame, "path", "");
        if (*path != '/' || !image_load(a, &images[count], path, frame)) break;
        json_array_append(meta, frame);
        count++;
    }
    return count;
}

void act(Action *a, json_t *step) {
    Session *s = a->s;
    json_t *params = json_deep_copy(a->args);
    bool down = eq(a->cmd, "down"), up = eq(a->cmd, "up");
    bool same_position = up && flag(params, "same_position");
    bool film = flag(params, "film");
    bool pictures = !down;
    bool at = (GET(params, "at") && !json_is_null(GET(params, "at"))) ||
              (GET(params, "x") && GET(params, "y"));
    Pointer p = s->pointer;
    Tree before = {0};
    const ScryElementSnapshot *target = NULL;
    Image *images = calloc(FILM_MAX + 1, sizeof(*images));
    size_t frames = 0;
    json_t *film_meta = json_array(), *start_meta = NULL;
    if (!images || !film_meta) reject(a, "OUT_OF_MEMORY", "Cannot allocate film buffers");
    if (same_position && !p.active) reject(a, "NO_POINTER_DOWN", "up --same-position requires down");
    if (down && p.active) reject(a, "POINTER_ACTIVE", "Pointer already down");
    if (a->error) goto done;
    if (!refresh(a, false)) goto done;
    double x = 0, y = 0;
    if (same_position) {
        x = p.x;
        y = p.y;
        json_object_del(params, "ref");
        json_object_del(params, "locator");
        race(a, &p);
    } else {
        target = resolve(a, params, step, "ref", "locator");
        if (a->error) goto done;
        resolve(a, params, step, "to_ref", "to_locator");
        if (a->error) goto done;
        if (at) {
            if (!point(a, params, &x, &y)) goto done;
            PUT(GET(step, "args"), "rev", json_integer((json_int_t)s->image_rev));
            PUT(GET(step, "args"), "scale", json_real(s->ledger.backing_scale));
            if (!target) target = at_point(&s->live, x, y);
        } else if (target) {
            x = target->frame_pt.x + target->frame_pt.w / 2;
            y = target->frame_pt.y + target->frame_pt.h / 2;
        } else if (down || eq(a->cmd, "click") || eq(a->cmd, "drag") ||
                   eq(a->cmd, "hover") || eq(a->cmd, "scroll")) {
            reject(a, "INVALID_ARGUMENT", "%s requires a target or --at X,Y", a->cmd);
            goto done;
        }
    }
    if (down || same_position || at || (up && target)) {
        if (!isfinite(x) || !isfinite(y)) {
            reject(a, "INVALID_ARGUMENT", "Cannot determine a finite pointer position");
            goto done;
        }
        PUT(params, "x", json_real(x));
        PUT(params, "y", json_real(y));
        PUT(params, "at", json_pack("{s:f,s:f}", "x", x, "y", y));
    }
    if (pictures) {
        ScryElementSnapshot orig = {0};
        bool had_target = (activation(a->cmd) || eq(a->cmd, "hover")) && target != NULL;
        if (had_target) orig = *target;
        start_meta = snapshot_frame(a, &images[0], "before");
        if (a->error) goto done;
        if (had_target) {
            target = NULL;
            if (!refresh(a, false)) goto done;
            const ScryElementSnapshot *live = by_ref(&s->live, orig.ref);
            if (!live || !same(&orig, live)) {
                char message[SCRY_MAX_TEXT];
                snprintf(message, sizeof(message), "STALE %s · expected %s, now %s", orig.ref,
                         orig.title, live ? live->title : "missing");
                stale(a, &orig, message);
                goto done;
            }
            target = live;
        }
    }
    if (film) {
        char dir[SCRY_MAX_PATH];
        if (!start_meta && s->look == UNSUPPORTED) {
            reject(a, "FILM_UNAVAILABLE", "Probe captures no pixels, so --film cannot record frames");
            goto done;
        }
        if (!film_directory(s, a->id, dir, sizeof(dir))) {
            reject(a, "FILM_DIRECTORY", "Cannot create film directory: %s", strerror(errno));
            goto done;
        }
        PUT(params, "film", json_true());
        PUT(params, "out_dir", json_string(dir));
    }
    a->dispatched = scry_monotonic_ns();
    json_t *data = probe_call(a, a->cmd, params);
    a->replied = scry_monotonic_ns();
    if (!data) goto done;
    json_object_update(a->data, data);
    json_decref(data);
    if (film && json_array_size(GET(a->data, "frames"))) {
        Image *film_images = images + 1;
        frames = load_film(a, GET(a->data, "frames"), film_images, film_meta);
        if (a->error) goto done;
        image_release(&images[0]);
        memmove(images, film_images, frames * sizeof(*images));
        memset(&images[frames], 0, sizeof(*images));
    } else if (start_meta) {
        json_array_append(film_meta, start_meta);
        frames = 1;
    }
    if (down) {
        s->pointer = (Pointer){.active = true, .x = number(a->data, "x", x), .y = number(a->data, "y", y)};
        if (target) s->pointer.element = *target;
    }
    if (up) s->pointer.active = false;
    if (!down) {
        before = s->live;
        s->live = (Tree){0};
        a->phase = user_input(a->cmd) ? PHASE_SYNC : PHASE_ASYNC;
        bool ok = refresh(a, false);
        a->phase = PHASE_IDLE;
        if (!ok) {
            s->live = before;
            before = (Tree){0};
            goto done;
        }
        if (activation(a->cmd)) {
            probe_drain(s);
            uint64_t bg_since = a->dispatched > 500 * NS_PER_MS ? a->dispatched - 500 * NS_PER_MS : 0;
            bool world_interposed = flag(s->hello, "posix_interpose") && session_has_event(s, "sandbox.redirect");
            bool causal_world = action_has_event(s, a->id, "sandbox.redirect") ||
                                (!world_interposed &&
                                 world_since(s, a->id, a->dispatched, a->replied + 100 * NS_PER_MS));
            bool unchanged = !differs(&before, &s->live, target ? target->ref : NULL);
            bool bg_recent = world_interposed && !causal_world && recent_world_activity(s, bg_since);
            if (unchanged || world_activity(s, a->id) || bg_recent) {
                bool late = (unchanged || world_activity(s, a->id)) ? settle(a, 200) : false;
                probe_drain(s);
                world_interposed = flag(s->hello, "posix_interpose") && session_has_event(s, "sandbox.redirect");
                causal_world = action_has_event(s, a->id, "sandbox.redirect") ||
                               (!world_interposed &&
                                world_since(s, a->id, a->dispatched, a->replied + 100 * NS_PER_MS));
                bool bg_world = (world_activity(s, a->id) || bg_recent) && !causal_world;
                if ((late || bg_world) && target && !flag(a->data, "effect") &&
                    !json_array_size(GET(a->data, "ivar_diffs")) && !causal_world) control(a, 400);
            }
        }
        compare(a, &before);
    }
    merge_deltas(a, down ? &s->live : &before);
    if (pictures && (frames < 2 || !film) && frames < FILM_MAX && !a->error) {
        json_t *meta = snapshot_frame(a, &images[frames], "after");
        if (meta) {
            json_array_append_new(film_meta, meta);
            frames++;
        }
    }
    if (frames >= 2) {
        char key[32];
        snprintf(key, sizeof(key), "%llu", (unsigned long long)a->id);
        json_object_set(s->films, key, film_meta);
        if (film) json_object_set(a->data, "frames", film_meta);
    }
    if (target) snprintf(a->summary, sizeof(a->summary), "%s %s (%s)", a->cmd, target->ref, target->title);
done:
    probe_drain(s);
    if (!down && !a->error && s->metrics != UNSUPPORTED) {
        json_t *metrics = probe_optional(a, SCRY_PROBE_OP_METRICS, NULL);
        record_sample(s, metrics, a->id);
        json_decref(metrics);
    }
    ScryFrameView *views = calloc(frames + 1, sizeof(*views));
    for (size_t i = 0; views && i < frames; i++) views[i] = images[i].view;
    analyze(a, before.data ? &before : &s->live, target, views, views ? frames : 0);
    json_t *last = json_array_get(film_meta, json_array_size(film_meta) - 1);
    if (views && frames > 1)
        analyze_frame(a, &views[frames - 1], integer(last, "window_number", target ? target->window_number : 0), true);
    free(views);
    for (size_t i = 0; images && i <= FILM_MAX; i++) image_release(&images[i]);
    free(images);
    tree_clear(&before);
    json_decref(start_meta);
    json_decref(film_meta);
    json_decref(params);
}
