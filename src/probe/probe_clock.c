#include "probe_internal.h"

#include <errno.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>

typedef struct ScryClockTimer {
    uint64_t id;
    uint64_t fire_ns;
    uint64_t interval_ns;
    bool repeats;
    ScryProbeTimerFn fn;
    void *ctx;
    struct ScryClockTimer *next;
} ScryClockTimer;

typedef struct {
    bool initialized;
    bool frozen;
    bool virtual_active;
    uint64_t base_virtual_ns;
    uint64_t base_wall_ns;
    uint64_t base_real_ns;
    ScryClockTimer *timers;
    size_t timer_count;
    uint64_t next_timer_id;
} ScryClockState;

static pthread_mutex_t g_clock_lock = PTHREAD_MUTEX_INITIALIZER;
static ScryClockState g_clock = {
    .initialized = false,
    .frozen = false,
    .virtual_active = false,
    .base_virtual_ns = 0,
    .base_wall_ns = 0,
    .base_real_ns = 0,
    .timers = NULL,
    .timer_count = 0,
    .next_timer_id = 1
};
static pthread_once_t g_timebase_once = PTHREAD_ONCE_INIT;
static mach_timebase_info_data_t g_timebase = {1, 1};

static void scry_clock_timebase_load(void)
{
    mach_timebase_info_data_t info;
    if (mach_timebase_info(&info) == KERN_SUCCESS && info.numer != 0 && info.denom != 0) {
        g_timebase = info;
    }
}

static uint64_t scry_clock_sat_add(uint64_t a, uint64_t b)
{
    return (UINT64_MAX - a < b) ? UINT64_MAX : a + b;
}

uint64_t scry_clock_mach_ticks_to_ns(uint64_t ticks)
{
    pthread_once(&g_timebase_once, scry_clock_timebase_load);
    __uint128_t wide = (__uint128_t)ticks * (__uint128_t)g_timebase.numer;
    wide /= (__uint128_t)g_timebase.denom;
    if (wide > (__uint128_t)UINT64_MAX) {
        return UINT64_MAX;
    }
    return (uint64_t)wide;
}

uint64_t scry_clock_monotonic_ns(void)
{
    return scry_clock_mach_ticks_to_ns(mach_continuous_time());
}

static uint64_t scry_clock_realtime_ns(void)
{
    return clock_gettime_nsec_np(CLOCK_REALTIME);
}

static void scry_clock_free_timers_locked(void)
{
    ScryClockTimer *t = g_clock.timers;
    while (t != NULL) {
        ScryClockTimer *next = t->next;
        free(t);
        t = next;
    }
    g_clock.timers = NULL;
    g_clock.timer_count = 0;
}

static void scry_clock_ensure_locked(void)
{
    if (!g_clock.initialized) {
        uint64_t now = scry_clock_monotonic_ns();
        g_clock.initialized = true;
        g_clock.frozen = false;
        g_clock.virtual_active = false;
        g_clock.base_virtual_ns = now;
        g_clock.base_wall_ns = scry_clock_realtime_ns();
        g_clock.base_real_ns = now;
    }
}

static uint64_t scry_clock_virtual_locked(void)
{
    scry_clock_ensure_locked();
    if (g_clock.frozen) {
        return g_clock.base_virtual_ns;
    }
    uint64_t now = scry_clock_monotonic_ns();
    uint64_t elapsed = now > g_clock.base_real_ns ? now - g_clock.base_real_ns : 0;
    return scry_clock_sat_add(g_clock.base_virtual_ns, elapsed);
}

static uint64_t scry_clock_wall_locked(void)
{
    scry_clock_ensure_locked();
    if (g_clock.frozen) {
        return g_clock.base_wall_ns;
    }
    uint64_t now = scry_clock_monotonic_ns();
    uint64_t elapsed = now > g_clock.base_real_ns ? now - g_clock.base_real_ns : 0;
    return scry_clock_sat_add(g_clock.base_wall_ns, elapsed);
}

static void scry_clock_set_both_locked(uint64_t virtual_ns, uint64_t wall_ns)
{
    g_clock.base_virtual_ns = virtual_ns;
    g_clock.base_wall_ns = wall_ns;
    g_clock.base_real_ns = scry_clock_monotonic_ns();
}

void scry_clock_init(uint64_t initial_virtual_ns, bool frozen)
{
    pthread_mutex_lock(&g_clock_lock);
    scry_clock_free_timers_locked();
    uint64_t now = scry_clock_monotonic_ns();
    g_clock.initialized = true;
    g_clock.frozen = frozen;
    g_clock.virtual_active = frozen || initial_virtual_ns != 0;
    g_clock.base_virtual_ns = initial_virtual_ns != 0 ? initial_virtual_ns : now;
    g_clock.base_wall_ns = initial_virtual_ns != 0 ? initial_virtual_ns : scry_clock_realtime_ns();
    g_clock.base_real_ns = now;
    pthread_mutex_unlock(&g_clock_lock);
}

void scry_clock_reset(void)
{
    pthread_mutex_lock(&g_clock_lock);
    scry_clock_free_timers_locked();
    uint64_t now = scry_clock_monotonic_ns();
    g_clock.initialized = true;
    g_clock.frozen = false;
    g_clock.virtual_active = false;
    g_clock.base_virtual_ns = now;
    g_clock.base_wall_ns = scry_clock_realtime_ns();
    g_clock.base_real_ns = now;
    pthread_mutex_unlock(&g_clock_lock);
}

uint64_t scry_clock_virtual_ns(void)
{
    pthread_mutex_lock(&g_clock_lock);
    uint64_t v = scry_clock_virtual_locked();
    pthread_mutex_unlock(&g_clock_lock);
    return v;
}

uint64_t scry_clock_wall_ns(void)
{
    pthread_mutex_lock(&g_clock_lock);
    uint64_t w = scry_clock_wall_locked();
    pthread_mutex_unlock(&g_clock_lock);
    return w;
}

bool scry_clock_is_frozen(void)
{
    pthread_mutex_lock(&g_clock_lock);
    bool frozen = g_clock.frozen;
    pthread_mutex_unlock(&g_clock_lock);
    return frozen;
}

bool scry_clock_is_virtual_active(void)
{
    pthread_mutex_lock(&g_clock_lock);
    bool active = g_clock.frozen || g_clock.virtual_active;
    pthread_mutex_unlock(&g_clock_lock);
    return active;
}

void scry_clock_freeze(uint64_t time_ns, bool has_time)
{
    pthread_mutex_lock(&g_clock_lock);
    uint64_t target_virtual = has_time ? time_ns : scry_clock_virtual_locked();
    uint64_t target_wall = has_time ? time_ns : scry_clock_wall_locked();
    scry_clock_set_both_locked(target_virtual, target_wall);
    g_clock.frozen = true;
    g_clock.virtual_active = true;
    pthread_mutex_unlock(&g_clock_lock);
}

void scry_clock_resume(void)
{
    pthread_mutex_lock(&g_clock_lock);
    uint64_t current = scry_clock_virtual_locked();
    uint64_t wall = scry_clock_wall_locked();
    scry_clock_set_both_locked(current, wall);
    g_clock.frozen = false;
    pthread_mutex_unlock(&g_clock_lock);
}

int scry_clock_step_ns(int64_t delta_ns)
{
    if (delta_ns < 0) {
        return -EINVAL;
    }
    pthread_mutex_lock(&g_clock_lock);
    uint64_t current = scry_clock_virtual_locked();
    uint64_t wall = scry_clock_wall_locked();
    uint64_t delta = (uint64_t)delta_ns;
    if (UINT64_MAX - current < delta) {
        pthread_mutex_unlock(&g_clock_lock);
        return -EOVERFLOW;
    }
    scry_clock_set_both_locked(current + delta, scry_clock_sat_add(wall, delta));
    g_clock.virtual_active = true;
    pthread_mutex_unlock(&g_clock_lock);
    return 0;
}

uint64_t scry_clock_timer_add(
    uint64_t delay_ns,
    uint64_t interval_ns,
    bool repeats,
    ScryProbeTimerFn fn,
    void *ctx
)
{
    if (fn == NULL || (repeats && interval_ns == 0)) {
        return 0;
    }
    ScryClockTimer *t = calloc(1, sizeof(*t));
    if (t == NULL) {
        return 0;
    }
    pthread_mutex_lock(&g_clock_lock);
    uint64_t now = scry_clock_virtual_locked();
    t->id = g_clock.next_timer_id++;
    if (g_clock.next_timer_id == 0) {
        g_clock.next_timer_id = 1;
    }
    t->fire_ns = scry_clock_sat_add(now, delay_ns);
    t->interval_ns = repeats ? interval_ns : 0;
    t->repeats = repeats;
    t->fn = fn;
    t->ctx = ctx;
    t->next = g_clock.timers;
    g_clock.timers = t;
    g_clock.timer_count++;
    uint64_t id = t->id;
    pthread_mutex_unlock(&g_clock_lock);
    return id;
}

bool scry_clock_timer_cancel(uint64_t timer_id)
{
    if (timer_id == 0) {
        return false;
    }
    pthread_mutex_lock(&g_clock_lock);
    ScryClockTimer **link = &g_clock.timers;
    while (*link != NULL) {
        ScryClockTimer *t = *link;
        if (t->id == timer_id) {
            *link = t->next;
            g_clock.timer_count--;
            pthread_mutex_unlock(&g_clock_lock);
            free(t);
            return true;
        }
        link = &t->next;
    }
    pthread_mutex_unlock(&g_clock_lock);
    return false;
}

static ScryClockTimer **scry_clock_earliest_link_locked(void)
{
    ScryClockTimer **best = NULL;
    for (ScryClockTimer **link = &g_clock.timers; *link != NULL; link = &(*link)->next) {
        ScryClockTimer *t = *link;
        if (best == NULL || t->fire_ns < (*best)->fire_ns
            || (t->fire_ns == (*best)->fire_ns && t->id < (*best)->id)) {
            best = link;
        }
    }
    return best;
}

static bool scry_clock_pop_before(
    uint64_t deadline,
    uint64_t *timer_id_out,
    uint64_t *fire_ns_out,
    ScryProbeTimerFn *fn_out,
    void **ctx_out
)
{
    pthread_mutex_lock(&g_clock_lock);
    ScryClockTimer **link = scry_clock_earliest_link_locked();
    if (link == NULL || (*link)->fire_ns > deadline) {
        pthread_mutex_unlock(&g_clock_lock);
        return false;
    }
    ScryClockTimer *t = *link;
    uint64_t fire_ns = t->fire_ns;
    uint64_t current = scry_clock_virtual_locked();
    uint64_t wall = scry_clock_wall_locked();
    if (fire_ns > current) {
        uint64_t advance = fire_ns - current;
        scry_clock_set_both_locked(fire_ns, scry_clock_sat_add(wall, advance));
    }
    g_clock.virtual_active = true;
    uint64_t id = t->id;
    ScryProbeTimerFn fn = t->fn;
    void *ctx = t->ctx;
    ScryClockTimer *to_free = NULL;
    if (t->repeats) {
        t->fire_ns = scry_clock_sat_add(fire_ns, t->interval_ns);
    } else {
        *link = t->next;
        g_clock.timer_count--;
        to_free = t;
    }
    pthread_mutex_unlock(&g_clock_lock);
    free(to_free);
    if (timer_id_out != NULL) {
        *timer_id_out = id;
    }
    if (fire_ns_out != NULL) {
        *fire_ns_out = fire_ns;
    }
    if (fn_out != NULL) {
        *fn_out = fn;
    }
    if (ctx_out != NULL) {
        *ctx_out = ctx;
    }
    return true;
}

bool scry_clock_timer_pop_next(uint64_t *id, uint64_t *fire_ns, ScryProbeTimerFn *fn, void **ctx)
{
    return scry_clock_pop_before(UINT64_MAX, id, fire_ns, fn, ctx);
}

bool scry_clock_timer_pop_due(uint64_t deadline, uint64_t *id, ScryProbeTimerFn *fn, void **ctx)
{
    return scry_clock_pop_before(deadline, id, NULL, fn, ctx);
}

size_t scry_clock_timer_count(void)
{
    pthread_mutex_lock(&g_clock_lock);
    size_t count = g_clock.timer_count;
    pthread_mutex_unlock(&g_clock_lock);
    return count;
}

bool scry_clock_next_fire_ns(uint64_t *fire_ns_out)
{
    pthread_mutex_lock(&g_clock_lock);
    ScryClockTimer **link = scry_clock_earliest_link_locked();
    bool found = link != NULL;
    if (found && fire_ns_out != NULL) {
        *fire_ns_out = (*link)->fire_ns;
    }
    pthread_mutex_unlock(&g_clock_lock);
    return found;
}
