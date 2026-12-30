/*
 * MT6895 Mali-G610 MC6 Windows UAPI (Phase 2B)
 * Shared between mtkmali.sys and mtkmali_test.exe.
 *
 * IOCTLs are METHOD_BUFFERED and use fixed inline structs (no user pointers).
 * Device path: \\.\MtkMali0
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef MTKMALI_UAPI_H
#define MTKMALI_UAPI_H

#include <stdint.h>

#define MTKMALI_WIN32_DEVICE_PATH "\\\\.\\MtkMali0"

#ifndef CTL_CODE
#define CTL_CODE(DeviceType, Function, Method, Access) \
    ((((uint32_t)(DeviceType)) << 16) | \
     (((uint32_t)(Access)) << 14) | \
     (((uint32_t)(Function)) << 2) | \
     ((uint32_t)(Method)))
#endif

#define MTKMALI_IOCTL_DEVICE_TYPE 0x22u /* FILE_DEVICE_UNKNOWN */
#define MTKMALI_IOCTL_FUNCTION(fn) (0x800u + (fn))
#define MTKMALI_IOCTL(fn) CTL_CODE(MTKMALI_IOCTL_DEVICE_TYPE, MTKMALI_IOCTL_FUNCTION(fn), 0, 3)

#define MTKMALI_IOCTL_DEV_QUERY        MTKMALI_IOCTL(0x00)
#define MTKMALI_IOCTL_VM_CREATE        MTKMALI_IOCTL(0x01)
#define MTKMALI_IOCTL_VM_DESTROY       MTKMALI_IOCTL(0x02)
#define MTKMALI_IOCTL_VM_BIND          MTKMALI_IOCTL(0x03)
#define MTKMALI_IOCTL_VM_GET_STATE     MTKMALI_IOCTL(0x04)
#define MTKMALI_IOCTL_BO_CREATE        MTKMALI_IOCTL(0x05)
#define MTKMALI_IOCTL_BO_MMAP_OFFSET   MTKMALI_IOCTL(0x06)
#define MTKMALI_IOCTL_BO_DESTROY       MTKMALI_IOCTL(0x07)
#define MTKMALI_IOCTL_BO_SYNC          MTKMALI_IOCTL(0x08)
#define MTKMALI_IOCTL_GROUP_CREATE     MTKMALI_IOCTL(0x09)
#define MTKMALI_IOCTL_GROUP_DESTROY    MTKMALI_IOCTL(0x0A)
#define MTKMALI_IOCTL_GROUP_SUBMIT     MTKMALI_IOCTL(0x0B)
#define MTKMALI_IOCTL_GROUP_GET_STATE  MTKMALI_IOCTL(0x0C)
#define MTKMALI_IOCTL_SYNCOBJ_WAIT     MTKMALI_IOCTL(0x0D)
#define MTKMALI_IOCTL_TILER_HEAP_CREATE  MTKMALI_IOCTL(0x0E)
#define MTKMALI_IOCTL_TILER_HEAP_DESTROY MTKMALI_IOCTL(0x0F)

/* DEV_QUERY types (aligned with DRM_PANTHOR_DEV_QUERY_*) */
#define MTKMALI_DEV_QUERY_GPU_INFO             0u
#define MTKMALI_DEV_QUERY_CSIF_INFO            1u
#define MTKMALI_DEV_QUERY_TIMESTAMP_INFO       2u
#define MTKMALI_DEV_QUERY_GROUP_PRIORITIES_INFO 3u
#define MTKMALI_DEV_QUERY_MMU_INFO             4u

/* GPU coherency values */
#define MTKMALI_COHERENCY_ACE_LITE 0u
#define MTKMALI_COHERENCY_ACE      1u
#define MTKMALI_COHERENCY_NONE     31u

/* BO flags (aligned with DRM_PANTHOR_BO_*) */
#define MTKMALI_BO_NO_MMAP   (1u << 0)
#define MTKMALI_BO_WB_MMAP   (1u << 1)

/* VM_BIND op flags (aligned with DRM_PANTHOR_VM_BIND_OP_*) */
#define MTKMALI_VM_BIND_MAP_READONLY (1u << 0)
#define MTKMALI_VM_BIND_MAP_NOEXEC   (1u << 1)
#define MTKMALI_VM_BIND_MAP_UNCACHED (1u << 2)
#define MTKMALI_VM_BIND_OP_TYPE_MASK (0xFu << 28)
#define MTKMALI_VM_BIND_OP_TYPE_MAP   (0u << 28)
#define MTKMALI_VM_BIND_OP_TYPE_UNMAP (1u << 28)

/* Group priorities */
#define MTKMALI_GROUP_PRIORITY_LOW      0u
#define MTKMALI_GROUP_PRIORITY_MEDIUM   1u
#define MTKMALI_GROUP_PRIORITY_HIGH     2u
#define MTKMALI_GROUP_PRIORITY_REALTIME 3u

/* Group state flags */
#define MTKMALI_GROUP_STATE_TIMEDOUT     (1u << 0)
#define MTKMALI_GROUP_STATE_FATAL_FAULT  (1u << 1)

#define MTKMALI_MAX_QUEUES 4u

typedef struct _MTKMALI_GPU_INFO {
    uint32_t gpu_id;
    uint32_t gpu_rev;
    uint32_t csf_id;
    uint32_t l2_features;
    uint32_t tiler_features;
    uint32_t mem_features;
    uint32_t mmu_features;
    uint32_t thread_features;
    uint32_t max_threads;
    uint32_t thread_max_workgroup_size;
    uint32_t thread_max_barrier_size;
    uint32_t coherency_features;
    uint32_t texture_features[4];
    uint32_t as_present;
    uint32_t selected_coherency;
    uint64_t shader_present;
    uint64_t l2_present;
    uint64_t tiler_present;
    uint32_t core_features;
    uint32_t pad;
    uint64_t gpu_features;
} MTKMALI_GPU_INFO;

typedef struct _MTKMALI_CSIF_INFO {
    uint32_t csg_slot_count;
    uint32_t cs_slot_count;
    uint32_t cs_reg_count;
    uint32_t scoreboard_slot_count;
    uint32_t unpreserved_cs_reg_count;
    uint32_t pad;
} MTKMALI_CSIF_INFO;

typedef struct _MTKMALI_TIMESTAMP_INFO {
    uint64_t timestamp_frequency;
    uint64_t current_timestamp;
    uint64_t timestamp_offset;
    uint32_t flags;
    uint32_t duration_nsec;
    uint64_t cycle_count;
    uint64_t cpu_timestamp_sec;
    uint64_t cpu_timestamp_nsec;
} MTKMALI_TIMESTAMP_INFO;

typedef struct _MTKMALI_GROUP_PRIORITIES_INFO {
    uint8_t allowed_mask;
    uint8_t pad[3];
} MTKMALI_GROUP_PRIORITIES_INFO;

typedef struct _MTKMALI_MMU_INFO {
    uint64_t page_size_bitmap;
} MTKMALI_MMU_INFO;

typedef struct _MTKMALI_DEV_QUERY {
    uint32_t type; /* in: MTKMALI_DEV_QUERY_* */
    uint32_t size; /* in: sizeof(Data member), out: actual size */
    union {
        MTKMALI_GPU_INFO gpu_info;
        MTKMALI_CSIF_INFO csif_info;
        MTKMALI_TIMESTAMP_INFO timestamp_info;
        MTKMALI_GROUP_PRIORITIES_INFO group_priorities_info;
        MTKMALI_MMU_INFO mmu_info;
        uint8_t raw[128];
    } data;
} MTKMALI_DEV_QUERY;

typedef struct _MTKMALI_VM_CREATE {
    uint32_t flags; /* MBZ */
    uint32_t id;    /* out: VM id / AS slot (1..7) */
    uint64_t user_va_range; /* in/out */
} MTKMALI_VM_CREATE;

typedef struct _MTKMALI_VM_DESTROY {
    uint32_t id;
    uint32_t pad;
} MTKMALI_VM_DESTROY;

typedef struct _MTKMALI_VM_GET_STATE {
    uint32_t vm_id;
    uint32_t state; /* out: 0 usable, 1 unusable */
} MTKMALI_VM_GET_STATE;

typedef struct _MTKMALI_VM_BIND {
    uint32_t vm_id;
    uint32_t flags; /* VM bind flags, MBZ */
    uint32_t op_flags; /* MTKMALI_VM_BIND_OP_* */
    uint32_t bo_handle;
    uint64_t bo_offset;
    uint64_t va;
    uint64_t size;
} MTKMALI_VM_BIND;

typedef struct _MTKMALI_BO_CREATE {
    uint64_t size; /* in/out: requested and rounded allocation size */
    uint32_t flags;
    uint32_t exclusive_vm_id;
    uint32_t handle; /* out */
    uint32_t pad;    /* MBZ */
} MTKMALI_BO_CREATE;

typedef struct _MTKMALI_BO_MMAP_OFFSET {
    uint32_t handle; /* in */
    uint32_t flags;  /* in, MBZ */
    uint32_t pad;
    uint32_t pad2;
    uint64_t offset;  /* out: Windows user VA (alias of user_va) */
    uint64_t user_va; /* out: mapping in current process, MmNonCached */
    uint64_t size;    /* out: BO size */
} MTKMALI_BO_MMAP_OFFSET;

typedef struct _MTKMALI_BO_DESTROY {
    uint32_t handle;
    uint32_t pad;
} MTKMALI_BO_DESTROY;

typedef struct _MTKMALI_BO_SYNC {
    uint32_t handle;
    uint32_t flags; /* bit0 flush+invalidate */
} MTKMALI_BO_SYNC;

typedef struct _MTKMALI_QUEUE_SPEC {
    uint8_t priority;
    uint8_t pad[3];
    uint32_t ringbuf_size;
} MTKMALI_QUEUE_SPEC;

typedef struct _MTKMALI_GROUP_CREATE {
    uint32_t vm_id;
    uint8_t max_compute_cores;
    uint8_t max_fragment_cores;
    uint8_t max_tiler_cores;
    uint8_t priority;
    uint32_t queue_count;
    uint32_t pad;
    uint64_t compute_core_mask;
    uint64_t fragment_core_mask;
    uint64_t tiler_core_mask;
    MTKMALI_QUEUE_SPEC queues[MTKMALI_MAX_QUEUES];
    uint32_t group_handle; /* out */
    uint32_t hw_group;     /* out: CSG slot (0..7) */
} MTKMALI_GROUP_CREATE;

typedef struct _MTKMALI_GROUP_DESTROY {
    uint32_t group_handle;
    uint32_t pad;
} MTKMALI_GROUP_DESTROY;

typedef struct _MTKMALI_GROUP_SUBMIT {
    uint32_t group_handle;
    uint32_t queue_index;
    uint32_t stream_size;
    uint32_t latest_flush;
    uint64_t stream_addr;
    uint64_t pad;
    uint64_t sequence; /* out: kernel-assigned timeline sequence */
} MTKMALI_GROUP_SUBMIT;

typedef struct _MTKMALI_GROUP_GET_STATE {
    uint32_t group_handle;
    uint32_t state; /* out */
    uint32_t fatal_queues; /* out */
    uint32_t pad;
} MTKMALI_GROUP_GET_STATE;

typedef struct _MTKMALI_SYNCOBJ_WAIT {
    uint32_t group_handle;
    uint32_t queue_index;
    uint64_t sequence; /* in: wait until completed >= sequence */
    uint64_t timeout_ms; /* in: 0 = poll once, 0xFFFFFFFFFFFFFFFF = infinite-ish */
    uint64_t completed_sequence; /* out */
    uint32_t timed_out; /* out: 1 if timeout */
    uint32_t pad;
} MTKMALI_SYNCOBJ_WAIT;

typedef struct _MTKMALI_TILER_HEAP_CREATE {
    uint32_t vm_id;
    uint32_t initial_chunk_count;
    uint32_t chunk_size;
    uint32_t max_chunks;
    uint32_t target_in_flight;
    uint32_t handle; /* out */
    uint64_t tiler_heap_ctx_gpu_va; /* out */
    uint64_t first_heap_chunk_gpu_va; /* out */
} MTKMALI_TILER_HEAP_CREATE;

typedef struct _MTKMALI_TILER_HEAP_DESTROY {
    uint32_t handle;
    uint32_t pad;
} MTKMALI_TILER_HEAP_DESTROY;

#endif /* MTKMALI_UAPI_H */
