#include "daemon.h"

#include <math.h>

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

static bool parse_element(json_t *v, uint32_t generation, ScryElementSnapshot *e) {
    if (!json_is_object(v)) return false;
    e->generation = generation;
    const struct { const char *key; char *out; size_t size; } fields[] = {
        {"ref", e->ref, sizeof(e->ref)}, {"role", e->role, sizeof(e->role)},
        {"title", e->title, sizeof(e->title)}, {"identifier", e->identifier, sizeof(e->identifier)},
        {"owning_ivar", e->owning_ivar, sizeof(e->owning_ivar)},
        {"source_loc", e->source_loc, sizeof(e->source_loc)}, {"value", e->value, sizeof(e->value)},
        {"semantic_locator", e->semantic_locator, sizeof(e->semantic_locator)}
    };
    for (size_t i = 0; i < COUNT(fields); i++) {
        json_t *field = GET(v, fields[i].key);
        if (!field || json_is_null(field)) continue;
        if (eq(fields[i].key, "value") && !json_is_string(field)) {
            char *text = json_dumps(field, JSON_ENCODE_ANY | JSON_COMPACT | JSON_SORT_KEYS);
            if (!text || strlen(text) >= sizeof(e->value)) {
                free(text);
                return false;
            }
            COPY(e->value, text);
            free(text);
            continue;
        }
        if (!json_is_string(field) || json_string_length(field) >= fields[i].size) return false;
        memcpy(fields[i].out, json_string_value(field), json_string_length(field) + 1);
    }
    if (!e->ref[0]) return false;
    if (!e->semantic_locator[0]) {
        if (scry_build_semantic_locator(e, e->semantic_locator, sizeof(e->semantic_locator)) < 0)
            return false;
        PUT(v, "semantic_locator", json_string(e->semantic_locator));
    }
    json_t *bounds = GET(v, "frame") ? GET(v, "frame") : GET(v, "frame_pt");
    if (bounds && (!json_is_number(GET(bounds, "x")) || !json_is_number(GET(bounds, "y")) ||
                   number(bounds, "w", number(bounds, "width", -1)) < 0 ||
                   number(bounds, "h", number(bounds, "height", -1)) < 0)) return false;
    e->frame_pt = parse_rect(bounds);
    const char *flags[] = {"visible", "enabled", "focused", "occluded"};
    for (size_t i = 0; i < COUNT(flags); i++) {
        if (GET(v, flags[i]) && !json_is_boolean(GET(v, flags[i]))) return false;
    }
    e->enabled = !json_is_false(GET(v, "enabled"));
    e->visible = !json_is_false(GET(v, "visible"));
    e->focused = flag(v, "focused");
    e->occluded = flag(v, "occluded");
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
    return true;
invalid:
    tree_clear(&tree);
    reject(a, "INVALID_TREE", "Malformed, duplicate or unrepresentable probe elements");
    return false;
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

static void compare(Action *a, const Tree *before) {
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
        delta(a, item, "frame", rect_json(item->frame_pt), rect_json(now->frame_pt));
        delta(a, item, "enabled", json_boolean(item->enabled), json_boolean(now->enabled));
        delta(a, item, "visible", json_boolean(item->visible), json_boolean(now->visible));
        delta(a, item, "focused", json_boolean(item->focused), json_boolean(now->focused));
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
    if (flag(a->args, "diff")) compare(a, &before);
    tree_clear(&before);
    const char *ref = str(a->args, "ref", NULL);
    json_object_update(a->data, s->live.data);
    json_t *elements = json_array();
    for (size_t i = 0; i < s->live.count; i++) {
        const ScryElementSnapshot *item = &s->live.items[i];
        if (ref && !eq(ref, item->ref)) continue;
        if (flag(a->args, "interactive") && (!item->enabled || !item->visible)) continue;
        json_array_append(elements, json_array_get(GET(s->live.data, "elements"), i));
    }
    PUT(a->data, "elements", elements);
    if (ref && !by_ref(&s->live, ref)) reject(a, "NO_TARGET", "Unknown reference %s", ref);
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
    if (locator) {
        const ScryElementSnapshot *e = by_locator(&s->live, locator);
        if (!e) {
            char msg[SCRY_MAX_TEXT];
            snprintf(msg, sizeof(msg), "STALE locator · expected %s, now missing or ambiguous", locator);
            stale(a, NULL, msg);
            return NULL;
        }
        PUT(params, key, json_string(e->ref));
        PUT(step, stable, json_string(e->semantic_locator));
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

static void race(Action *a, Pointer *p) {
    const ScryElementSnapshot *now = at_point(&a->s->live, p->x, p->y);
    if (!p->element.ref[0] && !now) return;
    if (same(&p->element, now)) return;
    char summary[SCRY_MAX_TEXT];
    snprintf(summary, sizeof(summary), "TARGET_MOVED_RACE %s · expected %s, now %s",
             p->element.ref, p->element.title, now ? now->title : "missing");
    defect(a, SCRY_DEFECT_TARGET_MOVED_RACE, SCRY_SEVERITY_WARN, &p->element, summary);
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

void act(Action *a, json_t *step) {
    Session *s = a->s;
    json_t *params = json_deep_copy(a->args);
    bool down = eq(a->cmd, "down"), up = eq(a->cmd, "up");
    bool same_position = up && flag(params, "same_position");
    bool at = (GET(params, "at") && !json_is_null(GET(params, "at"))) ||
              (GET(params, "x") && GET(params, "y"));
    Pointer p = s->pointer;
    Tree before = {0};
    const ScryElementSnapshot *target = NULL;
    json_t *frames = NULL;
    if (same_position && !p.active) reject(a, "NO_POINTER_DOWN", "up --same-position requires down");
    if (down && p.active) reject(a, "POINTER_ACTIVE", "Pointer already down");
    if (a->error) goto done;
    if (!same_position && !refresh(a, false)) goto done;
    double x = 0, y = 0;
    if (same_position) {
        x = p.x;
        y = p.y;
        json_object_del(params, "ref");
        json_object_del(params, "locator");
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
    if (down || same_position || at) {
        if (!isfinite(x) || !isfinite(y)) {
            reject(a, "INVALID_ARGUMENT", "Cannot determine a finite pointer position");
            goto done;
        }
        PUT(params, "x", json_real(x));
        PUT(params, "y", json_real(y));
        PUT(params, "at", json_pack("{s:f,s:f}", "x", x, "y", y));
    }
    if (flag(params, "film")) {
        frames = json_array();
        json_t *frame = capture(a, NULL);
        if (!frame) goto done;
        json_array_append_new(frames, frame);
    }
    json_t *data = probe_call(a, a->cmd, params);
    if (!data) goto done;
    json_object_update(a->data, data);
    json_decref(data);
    if (down) {
        s->pointer = (Pointer){.active = true, .x = number(a->data, "x", x), .y = number(a->data, "y", y)};
        if (target) s->pointer.element = *target;
    }
    if (up) s->pointer.active = false;
    if (!down) {
        before = s->live;
        s->live = (Tree){0};
        if (!refresh(a, false)) {
            s->live = before;
            before = (Tree){0};
            goto done;
        }
        compare(a, &before);
        if (same_position) race(a, &p);
    }
    merge_deltas(a, down ? &s->live : &before);
    if (frames) {
        json_t *frame = capture(a, NULL);
        if (frame) json_array_append_new(frames, frame);
        char key[32];
        snprintf(key, sizeof(key), "%llu", (unsigned long long)a->id);
        json_object_set(s->films, key, frames);
        json_object_set(a->data, "frames", frames);
    }
    if (target) snprintf(a->summary, sizeof(a->summary), "%s %s (%s)", a->cmd, target->ref, target->title);
done:
    probe_drain(s);
    analyze(a, before.data ? &before : &s->live, target);
    tree_clear(&before);
    json_decref(frames);
    json_decref(params);
}
