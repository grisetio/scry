#ifndef SCRY_CONTRACTS_H
#define SCRY_CONTRACTS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SCRY_IPC_VERSION 1
#define SCRY_MAX_PATH 1024
#define SCRY_MAX_ID 128
#define SCRY_MAX_TEXT 512

typedef enum {
    SCRY_STAGE_LAYOUT = 0,
    SCRY_STAGE_GLASS_VM = 1,
    SCRY_STAGE_GLASS_HOST = 2
} ScryStage;

typedef enum {
    SCRY_INPUT_IN_PROCESS = 0,
    SCRY_INPUT_HID = 1
} ScryInputPath;

typedef enum {
    SCRY_CAPTURE_LAYER = 0,
    SCRY_CAPTURE_SCSTREAM_SELF = 1,
    SCRY_CAPTURE_DISPLAY_60 = 2,
    SCRY_CAPTURE_DISPLAY_120 = 3
} ScryCapturePath;

typedef enum {
    SCRY_TIME_VIRTUAL = 0,
    SCRY_TIME_WALL = 1
} ScryTimeSource;

typedef enum {
    SCRY_CAP_NONE = 0,
    SCRY_CAP_GEOMETRY = 1u << 0,
    SCRY_CAP_SEMANTICS = 1u << 1,
    SCRY_CAP_CA_COMMITS = 1u << 2,
    SCRY_CAP_SCHEDULE = 1u << 3,
    SCRY_CAP_LAYER_PIXELS = 1u << 4,
    SCRY_CAP_COMPOSITED_GLASS = 1u << 5,
    SCRY_CAP_LIVE_BACKDROP = 1u << 6,
    SCRY_CAP_HID_ROUTING = 1u << 7,
    SCRY_CAP_REAL_POPOVER = 1u << 8,
    SCRY_CAP_STATUSBAR = 1u << 9,
    SCRY_CAP_MODALS = 1u << 10,
    SCRY_CAP_PROMOTION_120HZ = 1u << 11
} ScryCapabilityFlags;

typedef enum {
    SCRY_SEVERITY_INFO = 0,
    SCRY_SEVERITY_WARN = 1,
    SCRY_SEVERITY_FAIL = 2
} ScrySeverity;

typedef enum {
    SCRY_DEFECT_NONE = 0,
    SCRY_DEFECT_NO_EFFECT = 1,
    SCRY_DEFECT_OCCLUDED_TARGET = 2,
    SCRY_DEFECT_STALE_TARGET = 3,
    SCRY_DEFECT_TARGET_MOVED_RACE = 4,
    SCRY_DEFECT_IDENTITY_CHANGE = 5,
    SCRY_DEFECT_STATE_REVERSAL = 6,
    SCRY_DEFECT_TRANSIENT_FLASH = 7,
    SCRY_DEFECT_LAYOUT_THRASH = 8,
    SCRY_DEFECT_SIBLING_OVERLAP = 9,
    SCRY_DEFECT_ANCESTOR_CLIP = 10,
    SCRY_DEFECT_TEXT_TRUNCATION = 11,
    SCRY_DEFECT_CLIPPED_GLYPH = 12,
    SCRY_DEFECT_SUBPIXEL_BLUR = 13,
    SCRY_DEFECT_ALIGNMENT_DRIFT = 14,
    SCRY_DEFECT_SPACING_RHYTHM = 15,
    SCRY_DEFECT_LOW_CONTRAST = 16,
    SCRY_DEFECT_COLOR_ONLY_SIGNAL = 17,
    SCRY_DEFECT_UNLABELED_INK = 18,
    SCRY_DEFECT_VIEW_CHURN = 19,
    SCRY_DEFECT_TOOLTIP_DROP = 20,
    SCRY_DEFECT_FOCUS_LOSS = 21,
    SCRY_DEFECT_MAIN_THREAD_STALL = 22,
    SCRY_DEFECT_ANIMATION_JANK = 23,
    SCRY_DEFECT_DROPPED_VSYNC = 24,
    SCRY_DEFECT_MODAL_DEADLOCK = 25,
    SCRY_DEFECT_AMBIGUOUS_LAYOUT = 26,
    SCRY_DEFECT_RESOURCE_LEAK = 27,
    SCRY_DEFECT_ENERGY_WAKEUP = 28,
    SCRY_DEFECT_MAIN_THREAD_VIOLATION = 29,
    SCRY_DEFECT_DENIED_EFFECT = 30,
    SCRY_DEFECT_STAGE_DIVERGENCE = 31
} ScryDefectCode;

typedef struct {
    double x;
    double y;
    double w;
    double h;
} ScryRect;

typedef struct {
    uint64_t seq;
    uint64_t action_id;
    uint64_t parent_seq;
    uint64_t monotonic_ns;
    uint64_t virtual_ns;
    uint32_t generation;
    char kind[48];
    char target_id[SCRY_MAX_ID];
    char detail[SCRY_MAX_TEXT];
    char source_loc[SCRY_MAX_ID];
} ScryEvent;

typedef struct {
    ScryDefectCode code;
    ScrySeverity severity;
    uint64_t action_id;
    uint64_t start_seq;
    uint64_t end_seq;
    ScryRect region_pt;
    double measured_value;
    double threshold_value;
    char target_id[SCRY_MAX_ID];
    char ivar_name[64];
    char source_loc[SCRY_MAX_ID];
    char summary[SCRY_MAX_TEXT];
    char evidence_path[SCRY_MAX_PATH];
} ScryFinding;

typedef struct {
    ScryStage stage;
    ScryInputPath input_path;
    ScryCapturePath capture_path;
    ScryTimeSource time_source;
    uint32_t verified_mask;
    uint32_t unverified_mask;
    double backing_scale;
    uint32_t nominal_hz;
} ScryFidelityLedger;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t stride_bytes;
    double backing_scale;
    uint64_t capture_ns;
    uint64_t display_time_ns;
    const uint8_t *rgba;
} ScryFrameView;

#endif
