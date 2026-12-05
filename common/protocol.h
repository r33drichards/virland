#ifndef VGPU_PROTOCOL_H
#define VGPU_PROTOCOL_H

/*
 * Shared wire protocol, ivshmem-plain memory layout, GPU command ring format,
 * control-channel framing, and Linux DRM UAPI definitions for vgpu-wayland.
 *
 * Compatible with:
 *   - Linux kernel C11 (__KERNEL__)
 *   - Linux userspace C11 / C++20
 *   - macOS C11 / Swift (via Clang module import)
 *
 * All multi-byte fields are little-endian (native on aarch64 / x86_64).
 * Every structure is naturally aligned with explicit padding and compile-time
 * size assertions so layout is identical across GCC, Clang, and Swift.
 */

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/ioctl.h>
#include <uapi/drm/drm.h>
#else
#include <stdint.h>
#include <stddef.h>
#ifdef __linux__
#include <sys/ioctl.h>
#include <drm/drm.h>
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__cplusplus)
#define VGPU_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#define VGPU_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

/* ============================================================================
 * 1. ivshmem-plain Shared Memory Layout (Default: 256 MiB)
 *
 * Region                   Offset        Size           Notes
 * ----------------------------------------------------------------------------
 * Header Page              0x00000000    0x00001000     4 KiB header
 * Reserved (16K align)     0x00001000    0x00003000     Align ring to 16 KiB
 * GPU Command Ring         0x00004000    0x00400000     4 MiB (65536 x 64B)
 * Direct Buffer Pool       0x00404000    0x0FBFC000     ~251.98 MiB (16K align)
 *
 * All region starts and sizes are multiples of 16 KiB (0x4000) to satisfy
 * Apple Silicon macOS vm_page_size requirements for
 * MTLDevice.makeBuffer(bytesNoCopy:length:options:deallocator:).
 * ============================================================================ */

#define VGPU_SHM_MAGIC               0x5647505553484D31ULL /* "VGPUSHM1" */
#define VGPU_SHM_VERSION             1U

#define VGPU_SHM_DEFAULT_SIZE        0x10000000ULL /* 256 MiB */
#define VGPU_SHM_PAGE_ALIGN          0x00004000ULL /* 16 KiB */

#define VGPU_SHM_HEADER_OFFSET       0x00000000ULL
#define VGPU_SHM_HEADER_SIZE         0x00001000ULL /* 4 KiB */

#define VGPU_SHM_CMD_RING_OFFSET     0x00004000ULL /* 16 KiB */
#define VGPU_SHM_CMD_RING_SIZE       0x00400000ULL /* 4 MiB */
#define VGPU_SHM_CMD_SLOT_SIZE       64U
#define VGPU_SHM_CMD_RING_CAPACITY   65536U        /* 4 MiB / 64 B, power of 2 */
#define VGPU_SHM_CMD_RING_MASK       0x0000FFFFU   /* capacity - 1 */

#define VGPU_SHM_POOL_OFFSET         0x00404000ULL /* 16 KiB + 4 MiB */
#define VGPU_SHM_POOL_DEFAULT_SIZE   0x0FBFC000ULL /* 256 MiB - 0x404000 */

/* Header status flags */
#define VGPU_SHM_FLAG_GUEST_READY    0x00000001U
#define VGPU_SHM_FLAG_HOST_READY     0x00000002U

/*
 * Lock-free SPSC synchronization contract for vgpu_shm_header:
 *
 *   Guest (producer):
 *     1. Load cmd_tail with ACQUIRE semantics; verify (cmd_head - cmd_tail) < capacity.
 *     2. Write the 64-byte struct vgpu_cmd into ring[cmd_head & mask].
 *     3. Store (cmd_head + 1) to cmd_head with RELEASE semantics.
 *     4. Ring VGPU_MSG_GPU_DOORBELL over the control channel.
 *
 *   Host (consumer):
 *     1. Load cmd_head with ACQUIRE semantics.
 *     2. While cmd_tail < cmd_head:
 *          Read ring[cmd_tail & mask], execute/encode GPU work, increment local tail.
 *     3. Store updated cmd_tail with RELEASE semantics.
 *     4. On fence completion, store fence_id to last_completed_fence with RELEASE
 *        semantics and send VGPU_MSG_GPU_FENCE_COMPLETE over the control channel.
 */
struct vgpu_shm_header {
    /* Cache line 0 (0x00..0x3F): immutable layout metadata */
    uint64_t magic;
    uint32_t version;
    uint32_t flags;
    uint64_t total_size;
    uint64_t cmd_ring_offset;
    uint64_t cmd_ring_size;
    uint32_t cmd_ring_capacity;
    uint32_t cmd_slot_size;
    uint64_t pool_offset;
    uint64_t pool_size;

    /* Cache line 1 (0x40..0x7F): Guest producer state */
    uint64_t cmd_head;
    uint64_t guest_generation;
    uint8_t  _pad1[48];

    /* Cache line 2 (0x80..0xBF): Host consumer state */
    uint64_t cmd_tail;
    uint64_t host_generation;
    uint8_t  _pad2[48];

    /* Cache line 3 (0xC0..0xFF): Fence tracking */
    uint64_t last_completed_fence;
    uint64_t last_submitted_fence;
    uint8_t  _pad3[48];

    /* Cache line 4 (0x100..0x13F): Direct buffer pool stats */
    uint64_t pool_alloc_bytes;
    uint64_t pool_alloc_count;
    uint64_t pool_align;
    uint8_t  _pad4[40];

    /* Remaining bytes of the 4 KiB header page */
    uint8_t  _reserved[4096 - 0x140];
};

VGPU_STATIC_ASSERT(sizeof(struct vgpu_shm_header) == 4096,
                   "vgpu_shm_header must be exactly 4096 bytes");
VGPU_STATIC_ASSERT(offsetof(struct vgpu_shm_header, cmd_head) == 0x40,
                   "cmd_head must be on cache line 1");
VGPU_STATIC_ASSERT(offsetof(struct vgpu_shm_header, cmd_tail) == 0x80,
                   "cmd_tail must be on cache line 2");
VGPU_STATIC_ASSERT(offsetof(struct vgpu_shm_header, last_completed_fence) == 0xC0,
                   "last_completed_fence must be on cache line 3");

/* ============================================================================
 * 2. GPU Command Ring Definitions (64-byte fixed slots)
 * ============================================================================ */

enum vgpu_cmd_opcode {
    VGPU_CMD_NOP                 = 0,
    VGPU_CMD_CREATE_RESOURCE     = 1,
    VGPU_CMD_DESTROY_RESOURCE    = 2,
    VGPU_CMD_RENDER_TEST_PATTERN = 3,
    VGPU_CMD_SIGNAL_FENCE        = 4,
};

/* DRM FourCC pixel formats (mirroring <drm/drm_fourcc.h> for macOS host) */
#define VGPU_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

#define VGPU_FORMAT_XRGB8888  0x34325258U /* 'X','R','2','4' */
#define VGPU_FORMAT_ARGB8888  0x34325241U /* 'A','R','2','4' */
#define VGPU_FORMAT_XBGR8888  0x34324258U /* 'X','B','2','4' */
#define VGPU_FORMAT_ABGR8888  0x34324241U /* 'A','B','2','4' */

/* Pattern types for VGPU_CMD_RENDER_TEST_PATTERN */
#define VGPU_TEST_PATTERN_TRIANGLE   0U
#define VGPU_TEST_PATTERN_GRADIENT   1U

/* Command flags */
#define VGPU_CMD_FLAG_SIGNAL_FENCE   0x00000001U

struct vgpu_cmd_create_resource {
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t usage;
};

struct vgpu_cmd_render_test_pattern {
    uint32_t frame_index;
    uint32_t pattern_type;
    uint32_t width;
    uint32_t height;
};

struct vgpu_cmd {
    uint32_t opcode;           /* enum vgpu_cmd_opcode */
    uint32_t flags;            /* VGPU_CMD_FLAG_* */
    uint64_t fence_id;         /* Monotonic fence ID (0 = no fence) */
    uint64_t host_resource_id; /* Target host MTLTexture resource ID */
    union {
        struct vgpu_cmd_create_resource     create_resource;
        struct vgpu_cmd_render_test_pattern render_test;
        uint32_t                            raw[10];
    } payload;
};

VGPU_STATIC_ASSERT(sizeof(struct vgpu_cmd) == VGPU_SHM_CMD_SLOT_SIZE,
                   "vgpu_cmd must be exactly 64 bytes");

/* ============================================================================
 * 3. Control Channel Framing (virtio-serial / Unix socket / TCP)
 * ============================================================================ */

#define VGPU_CTRL_MAGIC         0x56474D53U /* "VGMS" */
#define VGPU_CTRL_MAX_PAYLOAD   0x04000000U /* 64 MiB (accommodates SPIR-V/pipeline batches) */
#define VGPU_VIRTIO_PORT_NAME   "org.vgpu.ctrl.0"
#define VGPU_VIRTIO_DEV_PATH    "/dev/virtio-ports/org.vgpu.ctrl.0"
#define VGPU_VK_SOCK_NAME       "vgpu-vk.sock"

enum vgpu_msg_type {
    VGPU_MSG_HELLO              = 1,  /* Handshake & version check */
    VGPU_MSG_GPU_DOORBELL       = 2,  /* Guest -> Host: drain GPU cmd ring */
    VGPU_MSG_GPU_FENCE_COMPLETE = 3,  /* Host -> Guest: fence completed */
    VGPU_MSG_WAYLAND_WIRE       = 4,  /* Bidirectional: Wayland wire + OOBs */
    VGPU_MSG_CLIENT_CONNECT     = 5,  /* Guest -> Host: new Wayland client */
    VGPU_MSG_CLIENT_DISCONNECT  = 6,  /* Bidirectional: Wayland client closed */
    VGPU_MSG_VK_CONNECT         = 7,  /* Guest -> Host: new Vulkan ICD client */
    VGPU_MSG_VK_DISCONNECT      = 8,  /* Guest -> Host: Vulkan ICD client closed */
    VGPU_MSG_VK_CALL            = 9,  /* Guest -> Host: Vulkan RPC request */
    VGPU_MSG_VK_REPLY           = 10, /* Host -> Guest: Vulkan RPC reply */
};

struct vgpu_ctrl_header {
    uint32_t magic;     /* VGPU_CTRL_MAGIC */
    uint32_t type;      /* enum vgpu_msg_type */
    uint32_t client_id; /* Wayland client ID (0 for global/GPU control msgs) */
    uint32_t length;    /* Byte length of payload immediately following header */
};

VGPU_STATIC_ASSERT(sizeof(struct vgpu_ctrl_header) == 16,
                   "vgpu_ctrl_header must be 16 bytes");

struct vgpu_msg_hello {
    uint32_t protocol_version;
    uint32_t flags;
    uint64_t shm_size;
};

VGPU_STATIC_ASSERT(sizeof(struct vgpu_msg_hello) == 16,
                   "vgpu_msg_hello must be 16 bytes");

struct vgpu_msg_gpu_doorbell {
    uint64_t cmd_head;
    uint64_t latest_fence;
};

VGPU_STATIC_ASSERT(sizeof(struct vgpu_msg_gpu_doorbell) == 16,
                   "vgpu_msg_gpu_doorbell must be 16 bytes");

struct vgpu_msg_fence_complete {
    uint64_t fence_id;
    uint64_t host_resource_id;
};

VGPU_STATIC_ASSERT(sizeof(struct vgpu_msg_fence_complete) == 16,
                   "vgpu_msg_fence_complete must be 16 bytes");

/*
 * Payload layout for VGPU_MSG_WAYLAND_WIRE:
 *   1. struct vgpu_wl_wire_header
 *   2. uint8_t wire_bytes[wire_len]
 *   3. oob_count entries, each:
 *        struct vgpu_oob_header
 *        uint8_t oob_payload[oob_header.length]
 *
 * OOB entries match Wayland 'h' (fd) arguments in strict FIFO order.
 */
struct vgpu_wl_wire_header {
    uint32_t wire_len;
    uint32_t oob_count;
};

VGPU_STATIC_ASSERT(sizeof(struct vgpu_wl_wire_header) == 8,
                   "vgpu_wl_wire_header must be 8 bytes");

enum vgpu_oob_type {
    VGPU_OOB_NONE            = 0,
    VGPU_OOB_SHM_DIRECT_REF  = 1, /* Replaces wl_shm.create_pool fd */
    VGPU_OOB_DMABUF_HOST_REF = 2, /* Replaces zwp_linux_buffer_params_v1.add fd */
    VGPU_OOB_INLINE_BLOB     = 3, /* Replaces small FDs (e.g. XKB keymap) */
};

struct vgpu_oob_header {
    uint32_t type;   /* enum vgpu_oob_type */
    uint32_t length; /* Payload byte length following this header */
};

VGPU_STATIC_ASSERT(sizeof(struct vgpu_oob_header) == 8,
                   "vgpu_oob_header must be 8 bytes");

struct vgpu_oob_shm_direct_ref {
    uint64_t shm_offset; /* Byte offset from start of ivshmem BAR2 */
    uint32_t size;       /* Pool size in bytes */
    uint32_t flags;      /* Reserved (0) */
};

VGPU_STATIC_ASSERT(sizeof(struct vgpu_oob_shm_direct_ref) == 16,
                   "vgpu_oob_shm_direct_ref must be 16 bytes");

struct vgpu_oob_dmabuf_host_ref {
    uint64_t host_resource_id;
    uint32_t width;
    uint32_t height;
    uint32_t format; /* DRM fourcc */
    uint32_t stride;
    uint32_t offset;
    uint32_t flags;  /* VGPU_BO_* of the vgpu_drm BO, or VGPU_DMABUF_REF_VIRGL */
};

/* The dma-buf is a virtio-gpu (virgl) resource, not a vgpu_drm BO:
 * host_resource_id is its virtio-gpu resource id, which the host exports
 * from QEMU (virtio-gpu-gl iosurface-export) when the buffer is committed. */
#define VGPU_DMABUF_REF_VIRGL (1U << 31)

VGPU_STATIC_ASSERT(sizeof(struct vgpu_oob_dmabuf_host_ref) == 32,
                   "vgpu_oob_dmabuf_host_ref must be 32 bytes");

struct vgpu_oob_inline_blob {
    uint32_t size;
    uint32_t flags;
    /* Followed immediately by `size` raw bytes */
};

VGPU_STATIC_ASSERT(sizeof(struct vgpu_oob_inline_blob) == 8,
                   "vgpu_oob_inline_blob must be 8 bytes");

/* ============================================================================
 * 4. Linux DRM UAPI (vgpu_drm.ko <-> Guest Userspace)
 * ============================================================================ */

#define VGPU_DRM_DRIVER_NAME "vgpu_drm"
#define VGPU_PCI_VENDOR_ID   0x1AF4U
#define VGPU_PCI_DEVICE_ID   0x1110U

/* Buffer object creation flags */
#define VGPU_BO_DIRECT_SHM   (1U << 0) /* Allocated from ivshmem BAR2 pool */
#define VGPU_BO_HOST_GPU     (1U << 1) /* Backed by Host MTLTexture resource */

/* Submit command ioctl flags */
#define VGPU_SUBMIT_ALLOC_FENCE (1U << 0)

#ifdef __linux__

struct drm_vgpu_create_bo {
    uint32_t flags;            /* in: VGPU_BO_DIRECT_SHM or VGPU_BO_HOST_GPU */
    uint32_t handle;           /* out: GEM handle */
    uint64_t size;             /* in/out: size in bytes */
    uint64_t shm_offset;       /* out: BAR2 byte offset for VGPU_BO_DIRECT_SHM */
    uint64_t host_resource_id; /* in/out: unique Host MTLTexture ID */
    uint32_t width;            /* in: optional width in pixels */
    uint32_t height;           /* in: optional height in pixels */
    uint32_t format;           /* in: optional DRM fourcc */
    uint32_t stride;           /* in/out: row stride in bytes */
};

struct drm_vgpu_map_offset {
    uint32_t handle; /* in: GEM handle */
    uint32_t pad;
    uint64_t offset; /* out: fake mmap offset for mmap(drm_fd, ...) */
};

struct drm_vgpu_get_info {
    uint32_t handle;           /* in: GEM handle (e.g. from drmPrimeFDToHandle) */
    uint32_t flags;            /* out: VGPU_BO_* */
    uint64_t size;             /* out: size in bytes */
    uint64_t shm_offset;       /* out: BAR2 byte offset if VGPU_BO_DIRECT_SHM */
    uint64_t host_resource_id; /* out: Host resource ID if VGPU_BO_HOST_GPU */
    uint32_t width;            /* out */
    uint32_t height;           /* out */
    uint32_t format;           /* out */
    uint32_t stride;           /* out */
};

struct drm_vgpu_submit_cmd {
    struct vgpu_cmd cmd;         /* in: 64-byte GPU command */
    uint32_t        submit_flags;/* in: VGPU_SUBMIT_* */
    uint32_t        pad;
    uint64_t        new_head;    /* out: ring head after enqueue */
    uint64_t        fence_id;    /* out: effective fence ID */
};

struct drm_vgpu_get_shm_info {
    uint64_t total_size;
    uint64_t pool_offset;
    uint64_t pool_size;
    uint64_t cmd_head;
    uint64_t cmd_tail;
    uint64_t last_completed_fence;
    uint64_t doorbell_seq;
};

struct drm_vgpu_wait_doorbell {
    uint64_t last_seen_seq; /* in/out: blocks until doorbell_seq > last_seen_seq */
    uint64_t cmd_head;      /* out: current cmd_head */
    uint64_t latest_fence;  /* out: current last_submitted_fence */
    uint32_t timeout_ms;    /* in: timeout in milliseconds (0 = infinite) */
    uint32_t timed_out;     /* out: 1 if timed out, 0 if woken */
};

#define DRM_VGPU_CREATE_BO      0x00
#define DRM_VGPU_MAP_OFFSET     0x01
#define DRM_VGPU_GET_INFO       0x02
#define DRM_VGPU_SUBMIT_CMD     0x03
#define DRM_VGPU_GET_SHM_INFO   0x04
#define DRM_VGPU_WAIT_DOORBELL  0x05

#define DRM_IOCTL_VGPU_CREATE_BO \
    DRM_IOWR(DRM_COMMAND_BASE + DRM_VGPU_CREATE_BO, struct drm_vgpu_create_bo)
#define DRM_IOCTL_VGPU_MAP_OFFSET \
    DRM_IOWR(DRM_COMMAND_BASE + DRM_VGPU_MAP_OFFSET, struct drm_vgpu_map_offset)
#define DRM_IOCTL_VGPU_GET_INFO \
    DRM_IOWR(DRM_COMMAND_BASE + DRM_VGPU_GET_INFO, struct drm_vgpu_get_info)
#define DRM_IOCTL_VGPU_SUBMIT_CMD \
    DRM_IOWR(DRM_COMMAND_BASE + DRM_VGPU_SUBMIT_CMD, struct drm_vgpu_submit_cmd)
#define DRM_IOCTL_VGPU_GET_SHM_INFO \
    DRM_IOR(DRM_COMMAND_BASE + DRM_VGPU_GET_SHM_INFO, struct drm_vgpu_get_shm_info)
#define DRM_IOCTL_VGPU_WAIT_DOORBELL \
    DRM_IOWR(DRM_COMMAND_BASE + DRM_VGPU_WAIT_DOORBELL, struct drm_vgpu_wait_doorbell)

#endif /* __linux__ */

#ifdef __cplusplus
}
#endif

#endif /* VGPU_PROTOCOL_H */
