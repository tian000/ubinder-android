#ifndef UBINDER_PROTO_H
#define UBINDER_PROTO_H

#include <stdint.h>

#define UBINDER_SOCK_DIR "/dev/shm/ubinder"
#define UBINDER_MAX_FDS  64

enum ubinder_op : uint32_t {
    UBINDER_OP_REGISTER_PROC   = 1,
    UBINDER_OP_REGISTER_THREAD = 2,
    UBINDER_OP_SET_MMAP        = 3,
    UBINDER_OP_SET_MAX_THREADS = 4,
    UBINDER_OP_SET_CONTEXT_MGR = 5,
    UBINDER_OP_THREAD_EXIT     = 6,
    UBINDER_OP_WRITE_READ      = 7,
    UBINDER_OP_KILL            = 8,
};

struct ubinder_req_hdr {
    uint32_t op;
    uint32_t flags;        // e.g. O_NONBLOCK for WRITE_READ, or ext flags for SET_CONTEXT_MGR
    uint64_t proc_id;
    uint64_t tid;
    uint64_t arg0;         // user_mmap_base / max_threads / read_size
    uint64_t arg1;         // mmap_size / write_size / flat_binder_object.flags
    uint32_t payload_len;  // bytes following header
    uint32_t num_fds;      // FDs passed via SCM_RIGHTS
};

struct ubinder_fd_patch {
    uint64_t memfd_offset; // byte offset inside target memfd where uint32_t handle lives
    uint32_t fd_index;     // index into SCM_RIGHTS fd array
    uint32_t reserved;
};

struct ubinder_resp_hdr {
    int32_t  status;         // 0 = ok, negative = -errno
    uint32_t num_fd_patches; // ubinder_fd_patch entries following header
    uint64_t proc_id;        // returned by REGISTER_PROC
    uint64_t write_consumed;
    uint64_t read_consumed;
    uint32_t read_len;       // bytes of BR_* data following fd_patches
    uint32_t num_fds;        // FDs passed via SCM_RIGHTS
};

// For UBINDER_OP_WRITE_READ, payload layout sent from shim -> binderd:
//   [write_buffer: write_size bytes]
//   [tx_data_blobs: for each BC_TRANSACTION/BC_REPLY/SG in write_buffer, the shim
//    appends the user-space data buffer + offsets buffer because binderd cannot
//    directly dereference the sender process pointers!]
//
// Specifically, we precede the raw write_buffer with a table of blob entries:
//   uint32_t num_blobs;
//   struct ubinder_blob_desc blobs[num_blobs];
//   [raw write_buffer (write_size bytes)]
//   [concatenated blob bytes]
struct ubinder_blob_desc {
    uint64_t user_ptr;
    uint64_t size;
};

#endif // UBINDER_PROTO_H
