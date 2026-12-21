#ifndef SCRY_VM_INTERNAL_H
#define SCRY_VM_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include <jansson.h>

#include "scry/glass.h"

#define SCRY_VM_OWNED_MARKER ".scry-vm-owned"
#define SCRY_VM_SNAPSHOT_MARKER ".scry-vm-snapshot"
#define SCRY_VM_FILE_DISK "disk.img"
#define SCRY_VM_FILE_AUX "aux.img"
#define SCRY_VM_FILE_HW_MODEL "hardware_model.bin"
#define SCRY_VM_FILE_MACHINE_ID "machine_id.bin"
#define SCRY_VM_FILE_WARM_STATE "warm_state.vzsave"
#define SCRY_VM_FILE_WARM_META "warm_meta.json"

#define SCRY_VM_DEFAULT_CPUS 4u
#define SCRY_VM_DEFAULT_MEMORY_BYTES (8ULL * 1024ULL * 1024ULL * 1024ULL)
#define SCRY_VM_DEFAULT_DISPLAY_W 1440u
#define SCRY_VM_DEFAULT_DISPLAY_H 900u
#define SCRY_VM_DEFAULT_DISPLAY_PPI 144u
#define SCRY_VM_DISPLAY_MIN_W 640u
#define SCRY_VM_DISPLAY_MAX_W 7680u
#define SCRY_VM_DISPLAY_MIN_H 480u
#define SCRY_VM_DISPLAY_MAX_H 4320u
#define SCRY_VM_DISPLAY_MIN_PPI 72u
#define SCRY_VM_DISPLAY_MAX_PPI 600u

typedef struct {
    bool vz_supported;
    bool entitlement_checked;
    bool entitlement_present;
    bool apfs_clone_supported;
    char apfs_clone_detail[256];
    uint32_t min_cpus;
    uint32_t max_cpus;
    uint64_t min_memory_bytes;
    uint64_t max_memory_bytes;
    char host_uuid[SCRY_MAX_ID];
    char macos_build[64];
    uint32_t occupied_slots;
} ScryVmHostInfo;

typedef struct {
    bool dir_exists;
    bool has_disk;
    bool has_aux;
    bool has_hardware_model;
    bool hardware_model_supported;
    bool has_machine_id;
    bool has_warm_state;
    bool has_warm_meta;
    bool warm_meta_valid;
    bool warm_compatible;
    char warm_reason[256];
    char hardware_model_sha256[65];
    char machine_id_sha256[65];
} ScryVmGoldenReport;

typedef struct ScryVmManager ScryVmManager;

uint64_t scry_vm_monotonic_ns(void);
void scry_vsock_bridge_set_activity_ptr(uint64_t *activity_ns);
bool scry_vm_is_safe_session_id(const char *session_id);
int scry_vm_mkdir_p(const char *path, mode_t mode);
int scry_vm_sha256_bytes_hex(const void *data, size_t len, char out_hex[65]);
int scry_vm_sha256_file_hex(const char *path, char out_hex[65]);
int scry_vm_atomic_write_file(const char *path, const void *data, size_t len, mode_t mode);
int scry_vm_clone_single_regular_file(
    const char *src_path,
    const char *dst_dir,
    const char *dst_name,
    char *err_out,
    size_t err_cap
);
int scry_vm_probe_apfs_clone(
    const char *state_dir,
    bool *supported_out,
    char *detail_out,
    size_t detail_cap
);
int scry_vm_remove_tree_unchecked(const char *path);

void scry_vm_probe_host(const char *state_dir, ScryVmHostInfo *out_info);
void scry_vm_probe_golden(
    const char *golden_dir,
    const ScryVmHostInfo *host,
    const ScryVmConfig *probe_cfg,
    ScryVmGoldenReport *out_report
);

ScryVmManager *scry_vm_manager_create(const char *state_dir, const char *default_golden_dir);
void scry_vm_manager_destroy(ScryVmManager *mgr);
void scry_vm_manager_stop_all(ScryVmManager *mgr);
size_t scry_vm_manager_reap(ScryVmManager *mgr);
uint32_t scry_vm_manager_active_count(ScryVmManager *mgr);
const char *scry_vm_manager_state_dir(ScryVmManager *mgr);

json_t *scry_vm_manager_doctor_json(ScryVmManager *mgr, const char *golden_dir_override);
json_t *scry_vm_manager_list_json(ScryVmManager *mgr);
json_t *scry_vm_manager_start(
    ScryVmManager *mgr,
    json_t *params,
    char *err_code,
    size_t code_cap,
    char *err_msg,
    size_t msg_cap
);
json_t *scry_vm_manager_save_state(
    ScryVmManager *mgr,
    json_t *params,
    char *err_code,
    size_t code_cap,
    char *err_msg,
    size_t msg_cap
);
json_t *scry_vm_manager_stop(
    ScryVmManager *mgr,
    json_t *params,
    char *err_code,
    size_t code_cap,
    char *err_msg,
    size_t msg_cap
);
json_t *scry_vm_manager_status(
    ScryVmManager *mgr,
    json_t *params,
    char *err_code,
    size_t code_cap,
    char *err_msg,
    size_t msg_cap
);

#endif
