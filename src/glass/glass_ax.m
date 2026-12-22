#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>

#include "glass_internal.h"

#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    CGRect bounds;
    pid_t pid;
} ScryWindowSlab;

typedef struct {
    ScryGlassDaemon *d;
    pid_t pid;
    json_t *elements;
    ScryGlassRefEntry *refs;
    size_t count;
    size_t cap;
    bool limit_hit;
    CFTypeRef focused;
    ScryWindowSlab *slabs;
    size_t slab_count;
    CGPoint origin;
    bool popover;
    bool statusbar;
    bool modal;
    bool cancelled;
} ScryWalk;

void scry_glass_ax_set_timeout(AXUIElementRef elem) {
    if (elem && CFGetTypeID(elem) == AXUIElementGetTypeID()) AXUIElementSetMessagingTimeout(elem, SCRY_GLASS_AX_TIMEOUT_S);
}

static bool pid_alive(pid_t pid) {
    return pid > 0 && (kill(pid, 0) == 0 || errno == EPERM);
}

bool scry_glass_bound_identity_valid(ScryGlassDaemon *d) {
    if (d->bound_pid <= 1 || d->target_lost || !pid_alive(d->bound_pid)) return false;
    char path[SCRY_MAX_PATH];
    uint64_t sec = 0, usec = 0;
    if (scry_proc_identity(d->bound_pid, path, sizeof(path), &sec, &usec) != 0) return false;
    return sec == d->bound_start_sec && usec == d->bound_start_usec && d->bound_binary[0] && !strcmp(path, d->bound_binary);
}

pid_t scry_glass_resolve_target(ScryGlassDaemon *d) {
    if (d->embedded_host) {
        if (scry_glass_bound_identity_valid(d)) {
            d->target_pid = d->bound_pid;
            return d->bound_pid;
        }
        if (d->bound_pid > 0) d->target_lost = true;
        return -1;
    }
    pid_t resolved = -1;
    if (d->target_pid > 0) {
        if (kill(d->target_pid, 0) == 0 || errno == EPERM) {
            resolved = d->target_pid;
        } else {
            d->target_pid = 0;
        }
    }
    if (resolved <= 0 && d->bundle_id[0]) {
        NSString *bundle = [NSString stringWithUTF8String:d->bundle_id];
        for (NSRunningApplication *app in [NSRunningApplication runningApplicationsWithBundleIdentifier:bundle]) {
            if (!app.terminated && app.processIdentifier > 0) {
                resolved = app.processIdentifier;
                break;
            }
        }
    }
    if (resolved > 0) {
        if (d->bound_pid > 0 && d->bound_pid != resolved) {
            scry_glass_on_target_pid_change(d, resolved);
        }
        d->target_pid = resolved;
        d->bound_pid = resolved;
        return resolved;
    }
    if (d->bound_pid > 0) {
        scry_glass_on_target_pid_change(d, 0);
        d->bound_pid = 0;
    }
    return -1;
}

void scry_glass_refs_clear(ScryGlassDaemon *d) {
    for (size_t i = 0; i < d->ref_count; i++) {
        if (d->refs[i].ax_element) CFRelease(d->refs[i].ax_element);
    }
    free(d->refs);
    d->refs = NULL;
    d->ref_count = 0;
}

const ScryGlassRefEntry *scry_glass_ref_lookup(const ScryGlassDaemon *d, const char *ref) {
    if (!ref) return NULL;
    for (size_t i = 0; i < d->ref_count; i++) {
        if (!strcmp(d->refs[i].ref, ref)) return &d->refs[i];
    }
    return NULL;
}

static CFTypeRef copy_attr(AXUIElementRef e, CFStringRef attr) {
    CFTypeRef v = NULL;
    scry_glass_ax_set_timeout(e);
    if (AXUIElementCopyAttributeValue(e, attr, &v) != kAXErrorSuccess) return NULL;
    if (v && CFGetTypeID(v) == AXUIElementGetTypeID()) scry_glass_ax_set_timeout((AXUIElementRef)v);
    if (v && CFGetTypeID(v) == CFArrayGetTypeID()) {
        for (CFIndex i = 0; i < CFArrayGetCount(v); i++) {
            CFTypeRef item = CFArrayGetValueAtIndex(v, i);
            if (item && CFGetTypeID(item) == AXUIElementGetTypeID()) scry_glass_ax_set_timeout((AXUIElementRef)item);
        }
    }
    return v;
}

static AXUIElementRef create_app_element(pid_t pid) {
    AXUIElementRef app = AXUIElementCreateApplication(pid);
    scry_glass_ax_set_timeout(app);
    return app;
}

static NSString *string_attr(AXUIElementRef e, CFStringRef attr) {
    CFTypeRef v = copy_attr(e, attr);
    if (v && CFGetTypeID(v) == CFStringGetTypeID()) return CFBridgingRelease(v);
    if (v) CFRelease(v);
    return nil;
}

static bool bool_attr(AXUIElementRef e, CFStringRef attr, bool fallback) {
    CFTypeRef v = copy_attr(e, attr);
    bool out = fallback;
    if (v && CFGetTypeID(v) == CFBooleanGetTypeID()) out = CFBooleanGetValue(v);
    if (v) CFRelease(v);
    return out;
}

static bool frame_attr(AXUIElementRef e, CGRect *out) {
    CFTypeRef pos = copy_attr(e, kAXPositionAttribute), size = copy_attr(e, kAXSizeAttribute);
    CGPoint p = CGPointZero;
    CGSize s = CGSizeZero;
    bool ok = pos && size && CFGetTypeID(pos) == AXValueGetTypeID() && CFGetTypeID(size) == AXValueGetTypeID() &&
              AXValueGetValue(pos, kAXValueTypeCGPoint, &p) && AXValueGetValue(size, kAXValueTypeCGSize, &s);
    if (pos) CFRelease(pos);
    if (size) CFRelease(size);
    if (ok) *out = CGRectMake(p.x, p.y, s.width, s.height);
    return ok && isfinite(p.x) && isfinite(p.y) && isfinite(s.width) && isfinite(s.height);
}

static NSString *value_text(AXUIElementRef e) {
    CFTypeRef v = copy_attr(e, kAXValueAttribute);
    NSString *out = nil;
    if (v && CFGetTypeID(v) == CFStringGetTypeID()) out = (__bridge NSString *)v;
    else if (v && CFGetTypeID(v) == CFNumberGetTypeID()) out = [(__bridge NSNumber *)v stringValue];
    else if (v && CFGetTypeID(v) == CFBooleanGetTypeID()) out = CFBooleanGetValue(v) ? @"1" : @"0";
    out = [out copy];
    if (v) CFRelease(v);
    return out;
}

static NSString *title_of(AXUIElementRef e) {
    NSString *t = string_attr(e, kAXTitleAttribute);
    if (t.length) return t;
    t = string_attr(e, kAXDescriptionAttribute);
    if (t.length) return t;
    CFTypeRef ui = copy_attr(e, kAXTitleUIElementAttribute);
    if (ui && CFGetTypeID(ui) == AXUIElementGetTypeID()) {
        t = value_text(ui);
        if (!t.length) t = string_attr(ui, kAXTitleAttribute);
    }
    if (ui) CFRelease(ui);
    return t.length ? t : @"";
}

static void clip(char *dst, size_t cap, NSString *s) {
    const char *u = s.UTF8String ?: "";
    size_t n = strlen(u);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)u[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, u, n);
    dst[n] = '\0';
}

static void build_locator(char *out, size_t cap, const char *role, const char *ident, const char *title, const char *ivar, const char *ref) {
    const char *keys[] = {"role", "id", "title", "ivar"};
    const char *vals[] = {role, ident, title, ivar};
    size_t pos = 0;
    out[0] = '\0';
    for (size_t i = 0; i < 4; i++) {
        if (!vals[i] || !*vals[i]) continue;
        int n = snprintf(out + pos, cap - pos, "%s%s=%s", pos ? ";" : "", keys[i], vals[i]);
        if (n < 0 || (size_t)n >= cap - pos) {
            out[pos] = '\0';
            break;
        }
        pos += (size_t)n;
    }
    if (!pos) snprintf(out, cap, "ref=%s", ref);
}

static bool occluded_at(const ScryWalk *w, CGPoint p) {
    for (size_t i = 0; i < w->slab_count; i++) {
        if (CGRectContainsPoint(w->slabs[i].bounds, p)) return w->slabs[i].pid != w->pid;
    }
    return false;
}

static void load_slabs(ScryWalk *w) {
    CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
    if (!list) return;
    CFIndex n = CFArrayGetCount(list);
    w->slabs = calloc((size_t)n + 1, sizeof(ScryWindowSlab));
    for (NSDictionary *info in (__bridge NSArray *)list) {
        if (!w->slabs) break;
        if ([info[(__bridge NSString *)kCGWindowAlpha] doubleValue] <= 0.01) continue;
        if ([info[(__bridge NSString *)kCGWindowLayer] intValue] >= 1000) continue;
        CGRect r;
        if (!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)info[(__bridge NSString *)kCGWindowBounds], &r)) continue;
        w->slabs[w->slab_count++] = (ScryWindowSlab){r, [info[(__bridge NSString *)kCGWindowOwnerPID] intValue]};
    }
    CFRelease(list);
}

static bool on_display(CGRect r) {
    uint32_t count = 0;
    return CGGetDisplaysWithRect(r, 0, NULL, &count) == kCGErrorSuccess && count > 0;
}

static ScryGlassRefEntry *push_ref(ScryWalk *w) {
    if (w->count == w->cap) {
        size_t cap = w->cap ? w->cap * 2 : 128;
        ScryGlassRefEntry *next = realloc(w->refs, cap * sizeof(*next));
        if (!next) return NULL;
        w->refs = next;
        w->cap = cap;
    }
    ScryGlassRefEntry *e = &w->refs[w->count];
    memset(e, 0, sizeof(*e));
    return e;
}

static void emit(ScryWalk *w, AXUIElementRef e, NSString *role, NSString *subrole, NSString *ident, NSString *title) {
    ScryGlassRefEntry *entry = push_ref(w);
    if (!entry) {
        w->limit_hit = true;
        return;
    }
    snprintf(entry->ref, sizeof(entry->ref), "@e%zu", w->count + 1);
    clip(entry->role, sizeof(entry->role), role);
    char id_buf[SCRY_MAX_ID], title_buf[SCRY_MAX_TEXT], value_buf[SCRY_MAX_TEXT];
    clip(id_buf, sizeof(id_buf), ident);
    clip(title_buf, sizeof(title_buf), title);
    clip(value_buf, sizeof(value_buf), value_text(e) ?: @"");
    build_locator(entry->locator, sizeof(entry->locator), entry->role, id_buf, title_buf, NULL, entry->ref);
    CGRect f = CGRectZero;
    bool has_frame = frame_attr(e, &f);
    entry->frame_global = (ScryRect){f.origin.x, f.origin.y, f.size.width, f.size.height};
    entry->ax_element = (void *)CFRetain(e);
    bool visible = has_frame && f.size.width > 0 && f.size.height > 0 && on_display(f) && !bool_attr(e, CFSTR("AXHidden"), false);
    CGPoint center = CGPointMake(CGRectGetMidX(f), CGRectGetMidY(f));
    bool focused = (w->focused && CFEqual(w->focused, e)) || bool_attr(e, kAXFocusedAttribute, false);
    json_t *node = json_pack("{s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:{s:f,s:f,s:f,s:f},s:b,s:b,s:b,s:b,s:I,s:s}", "ref", entry->ref,
                             "role", entry->role, "subrole", subrole.UTF8String ?: "", "title", title_buf, "identifier", id_buf,
                             "value", value_buf, "semantic_locator", entry->locator, "owning_ivar", "", "source_loc", "", "frame",
                             "x", f.origin.x - w->origin.x, "y", f.origin.y - w->origin.y, "w", f.size.width, "h", f.size.height,
                             "enabled", bool_attr(e, kAXEnabledAttribute, true), "visible", visible, "focused", focused,
                             "occluded", visible && occluded_at(w, center), "generation", (json_int_t)w->d->generation,
                             "coordinate_origin", "capture_top_left");
    if (!node) {
        CFRelease(e);
        entry->ax_element = NULL;
        return;
    }
    json_array_append_new(w->elements, node);
    w->count++;
}

static bool is_control_role(NSString *role) {
    static NSSet *controls;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
      controls = [NSSet setWithArray:@[@"AXButton", @"AXCheckBox", @"AXRadioButton", @"AXPopUpButton", @"AXMenuButton",
                                       @"AXDisclosureTriangle", @"AXSlider", @"AXTextField", @"AXComboBox", @"AXLink"]];
    });
    return [controls containsObject:role];
}

static void visit(ScryWalk *w, AXUIElementRef e, unsigned depth, NSString *inherit_id, NSString *inherit_title, bool in_extras) {
    if (atomic_load(&w->d->cancelled)) {
        w->cancelled = true;
        return;
    }
    if (depth > SCRY_GLASS_MAX_DEPTH || w->count >= SCRY_GLASS_MAX_ELEMENTS) {
        w->limit_hit = true;
        return;
    }
    NSString *role = string_attr(e, kAXRoleAttribute) ?: @"AXUnknown";
    NSString *subrole = string_attr(e, kAXSubroleAttribute) ?: @"";
    NSString *ident = string_attr(e, CFSTR("AXIdentifier")) ?: @"";
    NSString *title = title_of(e);
    if (!ident.length && inherit_id.length) ident = inherit_id;
    if (!title.length && inherit_title.length) title = inherit_title;
    CFTypeRef children = copy_attr(e, kAXChildrenAttribute);
    CFIndex n = children && CFGetTypeID(children) == CFArrayGetTypeID() ? CFArrayGetCount(children) : 0;
    if ([role isEqual:@"AXUnknown"] && n == 1) {
        AXUIElementRef child = (AXUIElementRef)CFArrayGetValueAtIndex(children, 0);
        NSString *child_role = string_attr(child, kAXRoleAttribute);
        if (is_control_role(child_role)) {
            visit(w, child, depth + 1, ident, title, in_extras);
            CFRelease(children);
            return;
        }
    }
    if ([role isEqual:@"AXPopover"]) w->popover = true;
    if ([role isEqual:@"AXSheet"] || [subrole isEqual:@"AXDialog"] || [subrole isEqual:@"AXSystemDialog"] ||
        bool_attr(e, CFSTR("AXModal"), false)) w->modal = true;
    if (in_extras && [role isEqual:@"AXMenuBarItem"]) w->statusbar = true;
    emit(w, e, role, subrole, ident, title);
    for (CFIndex i = 0; i < n; i++) visit(w, (AXUIElementRef)CFArrayGetValueAtIndex(children, i), depth + 1, nil, nil, in_extras);
    if (children) CFRelease(children);
}

static void merge_probe(ScryGlassDaemon *d, json_t *elements, json_t *probe, size_t *merged) {
    json_t *list = json_object_get(probe, "elements");
    size_t i;
    json_t *node;
    json_array_foreach(elements, i, node) {
        const char *role = json_string_value(json_object_get(node, "role"));
        const char *ident = json_string_value(json_object_get(node, "identifier"));
        const char *title = json_string_value(json_object_get(node, "title"));
        json_t *match = NULL;
        size_t hits = 0, j;
        json_t *p;
        json_array_foreach(list, j, p) {
            const char *pr = json_string_value(json_object_get(p, "role"));
            const char *pi = json_string_value(json_object_get(p, "identifier"));
            const char *pt = json_string_value(json_object_get(p, "title"));
            if (!pr || !role || strcmp(pr, role)) continue;
            bool id_match = ident && *ident && pi && !strcmp(pi, ident);
            bool title_match = !(ident && *ident) && title && *title && pt && !strcmp(pt, title);
            if (id_match || title_match) {
                match = p;
                hits++;
            }
        }
        if (hits != 1) continue;
        const char *ivar = json_string_value(json_object_get(match, "owning_ivar"));
        const char *src = json_string_value(json_object_get(match, "source_loc"));
        if (ivar && *ivar) json_object_set_new(node, "owning_ivar", json_string(ivar));
        if (src && *src) json_object_set_new(node, "source_loc", json_string(src));
        if (ivar && *ivar) {
            char loc[SCRY_MAX_LOCATOR];
            const char *ref = json_string_value(json_object_get(node, "ref"));
            build_locator(loc, sizeof(loc), role, ident, title, ivar, ref);
            json_object_set_new(node, "semantic_locator", json_string(loc));
            for (size_t k = 0; k < d->ref_count; k++) {
                if (!strcmp(d->refs[k].ref, ref)) snprintf(d->refs[k].locator, sizeof(d->refs[k].locator), "%s", loc);
            }
        }
        (*merged)++;
    }
}

static json_t *probe_only(ScryGlassDaemon *d, json_t *probe, ScryWalk *w) {
    double primary_h = CGDisplayBounds(CGMainDisplayID()).size.height;
    json_t *windows = json_object_get(probe, "windows");
    json_t *list = json_object_get(probe, "elements");
    size_t i;
    json_t *p;
    json_array_foreach(list, i, p) {
        if (w->count >= SCRY_GLASS_MAX_ELEMENTS) {
            w->limit_hit = true;
            break;
        }
        json_int_t number = json_integer_value(json_object_get(p, "window_number"));
        json_t *win = NULL, *candidate;
        size_t k;
        json_array_foreach(windows, k, candidate) {
            if (json_integer_value(json_object_get(candidate, "window_number")) == number) win = candidate;
        }
        json_t *fr = json_object_get(p, "frame");
        if (!win || !json_is_object(fr)) continue;
        double wx = json_number_value(json_object_get(win, "x"));
        double wy = primary_h - (json_number_value(json_object_get(win, "y")) + json_number_value(json_object_get(win, "height")));
        CGRect g = CGRectMake(wx + json_number_value(json_object_get(fr, "x")), wy + json_number_value(json_object_get(fr, "y")),
                              json_number_value(json_object_get(fr, "w")), json_number_value(json_object_get(fr, "h")));
        ScryGlassRefEntry *entry = push_ref(w);
        if (!entry) break;
        snprintf(entry->ref, sizeof(entry->ref), "@e%zu", w->count + 1);
        clip(entry->role, sizeof(entry->role), [NSString stringWithUTF8String:json_string_value(json_object_get(p, "role")) ?: ""]);
        const char *ident = json_string_value(json_object_get(p, "identifier"));
        const char *title = json_string_value(json_object_get(p, "title"));
        const char *ivar = json_string_value(json_object_get(p, "owning_ivar"));
        build_locator(entry->locator, sizeof(entry->locator), entry->role, ident, title, ivar, entry->ref);
        entry->frame_global = (ScryRect){g.origin.x, g.origin.y, g.size.width, g.size.height};
        bool visible = g.size.width > 0 && g.size.height > 0 && on_display(g);
        json_t *node = json_deep_copy(p);
        json_object_set_new(node, "probe_ref", json_object_get(p, "ref") ? json_incref(json_object_get(p, "ref")) : json_null());
        json_object_set_new(node, "ref", json_string(entry->ref));
        json_object_set_new(node, "semantic_locator", json_string(entry->locator));
        json_object_set_new(node, "frame", json_pack("{s:f,s:f,s:f,s:f}", "x", g.origin.x - w->origin.x, "y", g.origin.y - w->origin.y,
                                                      "w", g.size.width, "h", g.size.height));
        json_object_set_new(node, "visible", json_boolean(visible));
        json_object_set_new(node, "occluded", json_boolean(visible && occluded_at(w, CGPointMake(CGRectGetMidX(g), CGRectGetMidY(g)))));
        json_object_set_new(node, "generation", json_integer(d->generation));
        json_object_set_new(node, "coordinate_origin", json_string("capture_top_left"));
        json_object_del(node, "window_number");
        json_array_append_new(w->elements, node);
        w->count++;
        const char *role = entry->role;
        if (!strcmp(role, "AXPopover")) w->popover = true;
        if (!strcmp(role, "AXSheet")) w->modal = true;
    }
    json_array_foreach(windows, i, p) {
        if (json_is_true(json_object_get(p, "modal"))) w->modal = true;
    }
    return w->elements;
}

json_t *scry_glass_ax_see(ScryGlassDaemon *d, json_t *params, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    pid_t pid = scry_glass_resolve_target(d);
    if (pid <= 0) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_TARGET_MISSING, "no running target (pid or bundle id)");
        return NULL;
    }
    bool trusted = AXIsProcessTrusted();
    bool grey = scry_glass_bridge_connected(&d->bridge);
    if (!trusted && !grey) {
        char text[SCRY_MAX_TEXT];
        scry_glass_format_tcc_error(SCRY_TCC_ACCESSIBILITY, text, sizeof(text));
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_TCC_DENIED, "%s", text);
        return NULL;
    }
    scry_glass_resolve_capture_rect(d);
    d->generation++;
    scry_glass_refs_clear(d);
    ScryWalk w = {.d = d, .pid = pid, .elements = json_array()};
    w.origin = d->capture_rect_valid ? CGPointMake(d->capture_rect.x, d->capture_rect.y) : CGPointZero;
    load_slabs(&w);
    json_t *probe = NULL;
    char pcode[64] = "", pmsg[SCRY_MAX_TEXT] = "";
    if (grey) {
        probe = scry_glass_bridge_call(&d->bridge, "see", NULL, d->active_action_id, SCRY_GLASS_PROBE_TIMEOUT_MS, scry_glass_daemon_cancel_fd(d), pcode,
                                       sizeof(pcode), pmsg, sizeof(pmsg));
    }
    const char *source = "ax";
    size_t merged = 0;
    size_t windows_seen = 0;
    if (trusted) {
        AXUIElementRef app = create_app_element(pid);
        w.focused = copy_attr(app, kAXFocusedUIElementAttribute);
        CFTypeRef windows = copy_attr(app, kAXWindowsAttribute);
        if (windows && CFGetTypeID(windows) == CFArrayGetTypeID()) {
            windows_seen = (size_t)CFArrayGetCount(windows);
            for (CFIndex i = 0; i < CFArrayGetCount(windows); i++) visit(&w, (AXUIElementRef)CFArrayGetValueAtIndex(windows, i), 0, nil, nil, false);
        }
        if (windows) CFRelease(windows);
        CFTypeRef extras = copy_attr(app, kAXExtrasMenuBarAttribute);
        if (extras && CFGetTypeID(extras) == AXUIElementGetTypeID()) visit(&w, (AXUIElementRef)extras, 0, nil, nil, true);
        if (extras) CFRelease(extras);
        if (json_is_true(json_object_get(params, "menubar"))) {
            CFTypeRef bar = copy_attr(app, kAXMenuBarAttribute);
            if (bar && CFGetTypeID(bar) == AXUIElementGetTypeID()) visit(&w, (AXUIElementRef)bar, SCRY_GLASS_MAX_DEPTH - 1, nil, nil, false);
            if (bar) CFRelease(bar);
        }
        if (w.focused) CFRelease(w.focused);
        CFRelease(app);
        d->refs = w.refs;
        d->ref_count = w.count;
        if (probe) {
            merge_probe(d, w.elements, probe, &merged);
            source = "ax+probe";
        }
    } else if (probe) {
        probe_only(d, probe, &w);
        d->refs = w.refs;
        d->ref_count = w.count;
        source = "probe";
    } else {
        d->refs = w.refs;
        d->ref_count = w.count;
    }
    free(w.slabs);
    if (w.cancelled || !scry_glass_session_gate(d, code, code_cap, msg, msg_cap)) {
        json_decref(w.elements);
        json_decref(probe);
        if (w.cancelled && !code[0]) scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_CANCELLED, "see cancelled");
        return NULL;
    }
    if (!trusted && !probe) {
        json_decref(w.elements);
        scry_glass_set_error(code, code_cap, msg, msg_cap, pcode[0] ? pcode : SCRY_GLASS_ERR_PROBE_BRIDGE, "%s",
                             pmsg[0] ? pmsg : "probe see failed and Accessibility is not granted");
        return NULL;
    }
    bool geometry = false, semantics = false;
    size_t i;
    json_t *node;
    json_array_foreach(w.elements, i, node) {
        json_t *f = json_object_get(node, "frame");
        if (json_number_value(json_object_get(f, "w")) > 0 && json_number_value(json_object_get(f, "h")) > 0) geometry = true;
        const char *role = json_string_value(json_object_get(node, "role"));
        if (role && *role) semantics = true;
    }
    if (geometry) d->evidence.ax_geometry_observed = true;
    if (semantics) d->evidence.ax_semantics_observed = true;
    if (w.modal) d->evidence.modals_observed = true;
    d->see_popover = w.popover;
    d->see_statusbar = w.statusbar;
    d->see_modal = w.modal;
    json_t *data = json_pack("{s:I,s:I,s:f,s:s,s:{s:f,s:f,s:f,s:f},s:o,s:s,s:b,s:b,s:b,s:b,s:I,s:I,s:I}", "generation",
                             (json_int_t)d->generation, "image_rev", (json_int_t)d->image_rev, "backing_scale", d->backing_scale,
                             "coordinate_origin", "capture_top_left", "capture_origin", "x", w.origin.x, "y", w.origin.y, "w",
                             d->capture_rect_valid ? d->capture_rect.w : 0.0, "h", d->capture_rect_valid ? d->capture_rect.h : 0.0,
                             "elements", w.elements, "source", source, "popover_present", w.popover, "statusbar_present",
                             w.statusbar, "modal_present", w.modal, "element_limit_hit", w.limit_hit, "windows",
                             (json_int_t)windows_seen, "probe_merged", (json_int_t)merged, "pid", (json_int_t)pid);
    if (grey && !probe) json_object_set_new(data, "probe_error", json_pack("{s:s,s:s}", "code", pcode, "message", pmsg));
    json_decref(probe);
    return data;
}

static AXUIElementRef copy_target_window(AXUIElementRef app) {
    CFStringRef attrs[] = {kAXFocusedWindowAttribute, kAXMainWindowAttribute};
    for (size_t i = 0; i < 2; i++) {
        CFTypeRef w = copy_attr(app, attrs[i]);
        if (w && CFGetTypeID(w) == AXUIElementGetTypeID()) return (AXUIElementRef)w;
        if (w) CFRelease(w);
    }
    CFTypeRef windows = copy_attr(app, kAXWindowsAttribute);
    AXUIElementRef out = NULL;
    if (windows && CFGetTypeID(windows) == CFArrayGetTypeID() && CFArrayGetCount(windows) > 0) {
        out = (AXUIElementRef)CFRetain(CFArrayGetValueAtIndex(windows, 0));
    }
    if (windows) CFRelease(windows);
    return out;
}

int scry_glass_ax_focus_target(ScryGlassDaemon *d) {
    pid_t pid = scry_glass_resolve_target(d);
    if (pid <= 0) return -1;
    NSRunningApplication *app = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
    bool activated = false;
    if (app) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        activated = [app activateWithOptions:NSApplicationActivateAllWindows | NSApplicationActivateIgnoringOtherApps];
#pragma clang diagnostic pop
    }
    if (!AXIsProcessTrusted()) return activated ? 0 : -1;
    AXUIElementRef ax = create_app_element(pid);
    bool front = AXUIElementSetAttributeValue(ax, kAXFrontmostAttribute, kCFBooleanTrue) == kAXErrorSuccess;
    AXUIElementRef win = copy_target_window(ax);
    if (win) {
        scry_glass_ax_set_timeout(win);
        AXUIElementSetAttributeValue(win, kAXMainAttribute, kCFBooleanTrue);
        AXUIElementPerformAction(win, kAXRaiseAction);
        CFRelease(win);
    }
    CFRelease(ax);
    return activated || front || win ? 0 : -1;
}

pid_t scry_glass_focused_pid(void) {
    pid_t pid = 0;
    if (AXIsProcessTrusted()) {
        AXUIElementRef sys = AXUIElementCreateSystemWide();
        if (sys) {
            CFTypeRef app = NULL;
            if (AXUIElementCopyAttributeValue(sys, kAXFocusedApplicationAttribute, &app) != kAXErrorSuccess) app = NULL;
            if (app && CFGetTypeID(app) == AXUIElementGetTypeID() && AXUIElementGetPid((AXUIElementRef)app, &pid) != kAXErrorSuccess) pid = 0;
            if (app) CFRelease(app);
            CFRelease(sys);
        }
    }
    if (pid <= 0) {
        NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
        pid = front ? front.processIdentifier : 0;
    }
    return pid;
}

bool scry_glass_verify_keyboard_focus(ScryGlassDaemon *d, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    pid_t target = scry_glass_resolve_target(d);
    if (target <= 0) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_TARGET_MISSING, "no running target to receive keyboard input");
        return false;
    }
    pid_t focused = scry_glass_focused_pid();
    if (focused != target) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_HID_FAILED, "keyboard focus is owned by pid %d, not target pid %d",
                             (int)focused, (int)target);
        return false;
    }
    return true;
}

bool scry_glass_verify_point_owner(ScryGlassDaemon *d, double x, double y, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    pid_t target = scry_glass_resolve_target(d);
    if (target <= 0) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_TARGET_MISSING, "no running target to receive pointer input");
        return false;
    }
    CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
    if (!list) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_TARGET_STALE, "CGWindowListCopyWindowInfo failed; pointer owner unverifiable");
        return false;
    }
    CGPoint pt = CGPointMake(x, y);
    pid_t owner = 0;
    bool found = false;
    for (NSDictionary *info in (__bridge NSArray *)list) {
        if ([info[(__bridge NSString *)kCGWindowAlpha] doubleValue] <= 0.0) continue;
        CGRect r;
        if (!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)info[(__bridge NSString *)kCGWindowBounds], &r)) continue;
        if (r.size.width <= 0 || r.size.height <= 0 || !CGRectContainsPoint(r, pt)) continue;
        owner = [info[(__bridge NSString *)kCGWindowOwnerPID] intValue];
        found = true;
        break;
    }
    CFRelease(list);
    if (!found) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_TARGET_STALE,
                             "pointer destination (%.1f,%.1f) is owned by no on-screen window, not target pid %d", x, y, (int)target);
        return false;
    }
    if (owner != target) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_TARGET_STALE,
                             "pointer destination (%.1f,%.1f) is owned by pid %d, not target pid %d", x, y, (int)owner, (int)target);
        return false;
    }
    return true;
}

static bool live_visible_in(AXUIElementRef e, CGRect rect) {
    CGRect f;
    if (!frame_attr(e, &f) || f.size.width <= 0 || f.size.height <= 0 || bool_attr(e, CFSTR("AXHidden"), false)) return false;
    CGRect x = CGRectIntersection(f, rect);
    return !CGRectIsNull(x) && x.size.width > 0 && x.size.height > 0;
}

static bool find_popover(AXUIElementRef e, CGRect rect, unsigned depth, size_t *budget) {
    if (depth > 4 || *budget == 0) return false;
    (*budget)--;
    if ([string_attr(e, kAXRoleAttribute) isEqual:@"AXPopover"] && live_visible_in(e, rect)) return true;
    CFTypeRef children = copy_attr(e, kAXChildrenAttribute);
    bool hit = false;
    if (children && CFGetTypeID(children) == CFArrayGetTypeID()) {
        for (CFIndex i = 0; !hit && i < CFArrayGetCount(children); i++) {
            hit = find_popover((AXUIElementRef)CFArrayGetValueAtIndex(children, i), rect, depth + 1, budget);
        }
    }
    if (children) CFRelease(children);
    return hit;
}

void scry_glass_check_capture_surfaces(ScryGlassDaemon *d, bool *popover_in_rect, bool *statusbar_in_rect) {
    *popover_in_rect = false;
    *statusbar_in_rect = false;
    pid_t pid = scry_glass_resolve_target(d);
    if (pid <= 0 || !d->capture_rect_valid) return;
    CGRect rect = CGRectMake(d->capture_rect.x, d->capture_rect.y, d->capture_rect.w, d->capture_rect.h);
    CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
    if (list) {
        for (NSDictionary *info in (__bridge NSArray *)list) {
            if ([info[(__bridge NSString *)kCGWindowOwnerPID] intValue] != pid) continue;
            if ([info[(__bridge NSString *)kCGWindowLayer] intValue] != (int)kCGStatusWindowLevel) continue;
            if ([info[(__bridge NSString *)kCGWindowAlpha] doubleValue] <= 0.0) continue;
            CGRect r;
            if (!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)info[(__bridge NSString *)kCGWindowBounds], &r)) continue;
            CGRect x = CGRectIntersection(r, rect);
            if (!CGRectIsNull(x) && x.size.width > 0 && x.size.height > 0) *statusbar_in_rect = true;
        }
        CFRelease(list);
    }
    if (!AXIsProcessTrusted()) return;
    AXUIElementRef app = create_app_element(pid);
    CFTypeRef windows = copy_attr(app, kAXWindowsAttribute);
    size_t budget = 512;
    if (windows && CFGetTypeID(windows) == CFArrayGetTypeID()) {
        for (CFIndex i = 0; !*popover_in_rect && i < CFArrayGetCount(windows); i++) {
            *popover_in_rect = find_popover((AXUIElementRef)CFArrayGetValueAtIndex(windows, i), rect, 0, &budget);
        }
    }
    if (windows) CFRelease(windows);
    if (!*statusbar_in_rect) {
        CFTypeRef extras = copy_attr(app, kAXExtrasMenuBarAttribute);
        CFTypeRef items = extras && CFGetTypeID(extras) == AXUIElementGetTypeID() ? copy_attr((AXUIElementRef)extras, kAXChildrenAttribute) : NULL;
        if (items && CFGetTypeID(items) == CFArrayGetTypeID()) {
            for (CFIndex i = 0; !*statusbar_in_rect && i < CFArrayGetCount(items); i++) {
                AXUIElementRef item = (AXUIElementRef)CFArrayGetValueAtIndex(items, i);
                if ([string_attr(item, kAXRoleAttribute) isEqual:@"AXMenuBarItem"] && live_visible_in(item, rect)) *statusbar_in_rect = true;
            }
        }
        if (items) CFRelease(items);
        if (extras) CFRelease(extras);
    }
    CFRelease(app);
}

static bool set_size(AXUIElementRef win, CGSize size) {
    AXValueRef v = AXValueCreate(kAXValueTypeCGSize, &size);
    bool ok = v && AXUIElementSetAttributeValue(win, kAXSizeAttribute, v) == kAXErrorSuccess;
    if (v) CFRelease(v);
    return ok;
}

json_t *scry_glass_ax_resize(ScryGlassDaemon *d, json_t *params, char *code, size_t code_cap, char *msg, size_t msg_cap) {
    double width = json_number_value(json_object_get(params, "width"));
    double height = json_number_value(json_object_get(params, "height"));
    if (!isfinite(width) || !isfinite(height) || width < 1 || height < 1 || width > 32768 || height > 32768) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_INVALID_ARG, "resize requires positive width and height");
        return NULL;
    }
    if (!AXIsProcessTrusted()) {
        char text[SCRY_MAX_TEXT];
        scry_glass_format_tcc_error(SCRY_TCC_ACCESSIBILITY, text, sizeof(text));
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_TCC_DENIED, "%s", text);
        return NULL;
    }
    pid_t pid = scry_glass_resolve_target(d);
    if (pid <= 0) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_TARGET_MISSING, "no running target");
        return NULL;
    }
    scry_glass_ax_focus_target(d);
    AXUIElementRef app = create_app_element(pid);
    AXUIElementRef win = copy_target_window(app);
    CFRelease(app);
    if (!win) {
        scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_TARGET_MISSING, "target has no AX window to resize");
        return NULL;
    }
    CGRect before = CGRectZero, after = CGRectZero;
    frame_attr(win, &before);
    json_t *screen = json_object_get(params, "screen_origin");
    if (json_is_object(screen)) {
        CGPoint p = CGPointMake(json_number_value(json_object_get(screen, "x")), json_number_value(json_object_get(screen, "y")));
        AXValueRef v = AXValueCreate(kAXValueTypeCGPoint, &p);
        if (v) {
            AXUIElementSetAttributeValue(win, kAXPositionAttribute, v);
            CFRelease(v);
        }
    }
    json_t *sweep = json_array();
    bool ok = true;
    int steps = json_is_true(json_object_get(params, "sweep")) ? 8 : 1;
    for (int i = 1; i <= steps && ok; i++) {
        if ((i > 1 && !scry_glass_hid_gate(d, code, code_cap, msg, msg_cap)) || !scry_glass_session_gate(d, code, code_cap, msg, msg_cap)) {
            ok = false;
            break;
        }
        double t = (double)i / steps;
        CGSize s = CGSizeMake(before.size.width + (width - before.size.width) * t, before.size.height + (height - before.size.height) * t);
        if (!set_size(win, s)) {
            scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_HID_FAILED, "AXUIElementSetAttributeValue(kAXSizeAttribute) refused");
            ok = false;
            break;
        }
        usleep(steps > 1 ? 60000 : 30000);
        CGRect seen = CGRectZero;
        frame_attr(win, &seen);
        json_array_append_new(sweep, json_pack("{s:f,s:f,s:f,s:f}", "requested_w", s.width, "requested_h", s.height, "w",
                                               seen.size.width, "h", seen.size.height));
    }
    frame_attr(win, &after);
    CFRelease(win);
    d->capture_rect_valid = false;
    if (!ok) {
        json_decref(sweep);
        return NULL;
    }
    bool applied = fabs(after.size.width - width) <= 1.0 && fabs(after.size.height - height) <= 1.0;
    return json_pack("{s:s,s:{s:f,s:f},s:{s:f,s:f,s:f,s:f},s:{s:f,s:f,s:f,s:f},s:b,s:o,s:s}", "op", "resize", "requested", "w",
                     width, "h", height, "before_screen", "x", before.origin.x, "y", before.origin.y, "w", before.size.width, "h",
                     before.size.height, "after_screen", "x", after.origin.x, "y", after.origin.y, "w", after.size.width, "h",
                     after.size.height, "applied_exactly", applied, "steps", sweep, "input", "ax");
}

static AXUIElementRef copy_modal(AXUIElementRef app) {
    AXUIElementRef win = copy_target_window(app);
    if (!win) return NULL;
    CFTypeRef children = copy_attr(win, kAXChildrenAttribute);
    AXUIElementRef modal = NULL;
    for (CFIndex i = 0; children && CFGetTypeID(children) == CFArrayGetTypeID() && i < CFArrayGetCount(children); i++) {
        AXUIElementRef c = (AXUIElementRef)CFArrayGetValueAtIndex(children, i);
        if ([string_attr(c, kAXRoleAttribute) isEqual:@"AXSheet"]) {
            modal = (AXUIElementRef)CFRetain(c);
            break;
        }
    }
    if (children) CFRelease(children);
    if (!modal) {
        NSString *sub = string_attr(win, kAXSubroleAttribute);
        if ([sub isEqual:@"AXDialog"] || [sub isEqual:@"AXSystemDialog"] || bool_attr(win, CFSTR("AXModal"), false)) {
            modal = (AXUIElementRef)CFRetain(win);
        }
    }
    CFRelease(win);
    return modal;
}

int scry_glass_ax_modal_button(
    ScryGlassDaemon *d,
    const char *action,
    const char *ref,
    ScryRect *button_global_out,
    bool *has_button_out,
    char *code,
    size_t code_cap,
    char *msg,
    size_t msg_cap
) {
    *has_button_out = false;
    if (!AXIsProcessTrusted()) {
        char text[SCRY_MAX_TEXT];
        scry_glass_format_tcc_error(SCRY_TCC_ACCESSIBILITY, text, sizeof(text));
        return scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_TCC_DENIED, "%s", text);
    }
    pid_t pid = scry_glass_resolve_target(d);
    if (pid <= 0) return scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_TARGET_MISSING, "no running target");
    AXUIElementRef app = create_app_element(pid);
    AXUIElementRef modal = copy_modal(app);
    CFRelease(app);
    if (!modal) return scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_TARGET_MISSING, "no modal sheet or dialog is open");
    d->evidence.modals_observed = true;
    CGRect modal_frame = CGRectZero;
    frame_attr(modal, &modal_frame);
    int rc = 0;
    if (!strcmp(action, "click")) {
        const ScryGlassRefEntry *e = scry_glass_ref_lookup(d, ref);
        CGRect f = e ? CGRectMake(e->frame_global.x, e->frame_global.y, e->frame_global.w, e->frame_global.h) : CGRectNull;
        if (!e) rc = scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_TARGET_STALE, "unknown modal ref %s", ref ? ref : "");
        else if (!CGRectContainsPoint(modal_frame, CGPointMake(CGRectGetMidX(f), CGRectGetMidY(f))))
            rc = scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_TARGET_STALE, "%s is not inside the open modal", ref);
        else {
            *button_global_out = e->frame_global;
            *has_button_out = true;
        }
    } else if (!strcmp(action, "accept") || !strcmp(action, "dismiss")) {
        CFTypeRef button = copy_attr(modal, !strcmp(action, "accept") ? kAXDefaultButtonAttribute : kAXCancelButtonAttribute);
        CGRect f;
        if (button && CFGetTypeID(button) == AXUIElementGetTypeID() && frame_attr(button, &f) && f.size.width > 0) {
            *button_global_out = (ScryRect){f.origin.x, f.origin.y, f.size.width, f.size.height};
            *has_button_out = true;
        }
        if (button) CFRelease(button);
    } else {
        rc = scry_glass_set_error(code, code_cap, msg, msg_cap, SCRY_GLASS_ERR_INVALID_ARG, "modal action must be accept, dismiss or click");
    }
    CFRelease(modal);
    return rc;
}
