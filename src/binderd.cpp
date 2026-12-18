#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/android/binder.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "ubinder_proto.h"

static bool g_debug = false;
#define DLOG(fmt, ...) do { if (g_debug) fprintf(stderr, "[binderd] " fmt "\n", ##__VA_ARGS__); } while (0)

// ---------------- Socket helpers with SCM_RIGHTS ----------------

static bool send_all_fds(int sock, const void *buf, size_t len, const int *fds, size_t nfds) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    bool fds_sent = (nfds == 0);

    while (sent < len || !fds_sent) {
        struct iovec iov;
        iov.iov_base = (void *)(p + sent);
        iov.iov_len = len - sent;
        if (iov.iov_len == 0) {
            static char dummy = 0;
            iov.iov_base = &dummy;
            iov.iov_len = 1;
        }

        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;

        char cbuf[CMSG_SPACE(sizeof(int) * UBINDER_MAX_FDS)];
        if (!fds_sent) {
            size_t c = std::min(nfds, (size_t)UBINDER_MAX_FDS);
            msg.msg_control = cbuf;
            msg.msg_controllen = CMSG_SPACE(sizeof(int) * c);
            struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type = SCM_RIGHTS;
            cmsg->cmsg_len = CMSG_LEN(sizeof(int) * c);
            memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * c);
        }

        ssize_t n = sendmsg(sock, &msg, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        fds_sent = true;
        sent += (size_t)n;
    }
    return true;
}

static bool recv_exact_fds(int sock, void *buf, size_t len, std::vector<int> &out_fds) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        struct iovec iov;
        iov.iov_base = p + got;
        iov.iov_len = len - got;

        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;

        char cbuf[CMSG_SPACE(sizeof(int) * UBINDER_MAX_FDS)];
        msg.msg_control = cbuf;
        msg.msg_controllen = sizeof(cbuf);

        ssize_t n = recvmsg(sock, &msg, MSG_CMSG_CLOEXEC);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;

        for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
                size_t count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                int *rfds = (int *)CMSG_DATA(cmsg);
                for (size_t i = 0; i < count; i++) out_fds.push_back(rfds[i]);
            }
        }
        got += (size_t)n;
    }
    return true;
}

// ---------------- Simple Memfd Free-List Allocator ----------------

struct MemfdAllocator {
    int fd = -1;
    uint8_t *base = nullptr;
    uint64_t user_base = 0;
    size_t size = 0;
    std::map<size_t, size_t> free_blocks;
    std::unordered_map<size_t, size_t> used_blocks;

    ~MemfdAllocator() { reset(); }

    void reset() {
        if (base && size > 0) munmap(base, size);
        if (fd >= 0) close(fd);
        fd = -1;
        base = nullptr;
        user_base = 0;
        size = 0;
        free_blocks.clear();
        used_blocks.clear();
    }

    bool init(int mfd, uint64_t ubase, size_t sz) {
        reset();
        void *p = mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
        if (p == MAP_FAILED) return false;
        fd = mfd;
        base = (uint8_t *)p;
        user_base = ubase;
        size = sz;
        free_blocks[64] = sz > 64 ? sz - 64 : 0;
        return true;
    }

    bool alloc(size_t req, size_t &out_offset) {
        if (!base) return false;
        size_t sz = (req + 15) & ~(size_t)15;
        if (sz == 0) sz = 16;
        for (auto it = free_blocks.begin(); it != free_blocks.end(); ++it) {
            if (it->second >= sz) {
                size_t off = it->first;
                size_t rem = it->second - sz;
                free_blocks.erase(it);
                if (rem > 0) free_blocks[off + sz] = rem;
                used_blocks[off] = sz;
                out_offset = off;
                return true;
            }
        }
        return false;
    }

    void free_user_ptr(uint64_t uptr) {
        if (!base || uptr < user_base) return;
        size_t off = (size_t)(uptr - user_base);
        auto it = used_blocks.find(off);
        if (it == used_blocks.end()) return;
        size_t sz = it->second;
        used_blocks.erase(it);
        auto next = free_blocks.lower_bound(off);
        if (next != free_blocks.end() && off + sz == next->first) {
            sz += next->second;
            next = free_blocks.erase(next);
        }
        if (next != free_blocks.begin()) {
            auto prev = std::prev(next);
            if (prev->first + prev->second == off) {
                prev->second += sz;
                return;
            }
        }
        free_blocks[off] = sz;
    }
};

// ---------------- Binder Domain Data Structures ----------------

struct BinderProcess;
struct BinderThread;
struct BinderNode;

struct PendingWork {
    uint32_t br_cmd = 0;
    binder_transaction_data txn{};
    uint64_t secctx_uptr = 0;
    binder_ptr_cookie ptr_cookie{};
    uint64_t death_cookie = 0;

    std::shared_ptr<BinderThread> sender_thread;
    std::shared_ptr<BinderNode> async_node;

    std::vector<int> fds;
    std::vector<ubinder_fd_patch> fd_patches;

    ~PendingWork() {
        for (int fd : fds) if (fd >= 0) close(fd);
    }
};

struct DeathRecipient {
    std::weak_ptr<BinderProcess> proc;
    uint32_t handle = 0;
    uint64_t cookie = 0;
    bool notified = false;
};

struct BinderNode {
    uint64_t id = 0;
    std::weak_ptr<BinderProcess> owner;
    uint64_t ptr = 0;
    uint64_t cookie = 0;
    bool has_security_ctx = false;
    bool dead = false;
    int strong_refs = 0;
    int weak_refs = 0;

    bool has_async_txn = false;
    std::deque<std::shared_ptr<PendingWork>> async_todo;
    std::vector<DeathRecipient> deaths;
};

struct BinderHandleRef {
    std::shared_ptr<BinderNode> node;
    int strong = 0;
    int weak = 0;
};

struct BinderThread {
    std::weak_ptr<BinderProcess> proc;
    uint64_t tid = 0;
    bool is_looper = false;
    bool waiting = false;
    bool dead = false;

    std::deque<std::shared_ptr<PendingWork>> todo;
    std::vector<std::shared_ptr<BinderThread>> reply_stack;
    std::vector<std::weak_ptr<BinderProcess>> awaiting_reply_from;

    std::condition_variable cv;
};

struct BinderProcess {
    uint64_t proc_id = 0;
    pid_t pid = 0;
    uid_t uid = 0;
    gid_t gid = 0;
    int notify_sock = -1;
    bool dead = false;
    uint32_t max_threads = 15;
    uint32_t requested_threads = 0;
    uint32_t started_threads = 0;

    MemfdAllocator memfd;
    std::deque<std::shared_ptr<PendingWork>> todo;
    std::unordered_map<uint64_t, std::shared_ptr<BinderThread>> threads;
    std::unordered_map<uint64_t, std::shared_ptr<BinderNode>> nodes_by_ptr;
    std::unordered_map<uint32_t, BinderHandleRef> handles;
    std::unordered_map<uint64_t, uint32_t> node_id_to_handle;
    std::unordered_map<uint64_t, std::shared_ptr<BinderNode>> buf_async_node;
    uint32_t next_handle = 1;

    void notify_epoll() {
        if (notify_sock >= 0) {
            uint8_t b = 1;
            ssize_t r = send(notify_sock, &b, 1, MSG_DONTWAIT | MSG_NOSIGNAL);
            (void)r;
        }
    }
};

struct BinderDomain {
    std::string name;
    std::mutex mu;
    uint64_t next_proc_id = 1;
    uint64_t next_node_id = 1;
    std::shared_ptr<BinderNode> context_mgr;
    std::unordered_map<uint64_t, std::shared_ptr<BinderProcess>> procs;

    std::shared_ptr<BinderNode> get_or_create_node(const std::shared_ptr<BinderProcess> &owner,
                                                   uint64_t ptr, uint64_t cookie, uint32_t flags) {
        auto it = owner->nodes_by_ptr.find(ptr);
        if (it != owner->nodes_by_ptr.end()) return it->second;
        auto node = std::make_shared<BinderNode>();
        node->id = next_node_id++;
        node->owner = owner;
        node->ptr = ptr;
        node->cookie = cookie;
        node->has_security_ctx = (flags & FLAT_BINDER_FLAG_TXN_SECURITY_CTX) != 0;
        owner->nodes_by_ptr[ptr] = node;
        return node;
    }

    uint32_t get_or_create_handle(const std::shared_ptr<BinderProcess> &proc,
                                  const std::shared_ptr<BinderNode> &node,
                                  bool strong,
                                  const std::shared_ptr<BinderThread> &sender_thr = nullptr) {
        auto it = proc->node_id_to_handle.find(node->id);
        uint32_t h;
        if (it != proc->node_id_to_handle.end()) {
            h = it->second;
        } else {
            h = proc->next_handle++;
            proc->node_id_to_handle[node->id] = h;
            proc->handles[h] = BinderHandleRef{node, 0, 0};
        }
        auto &ref = proc->handles[h];
        auto owner = node->owner.lock();
        if (strong) {
            ref.strong++;
            if (node->strong_refs == 0 && owner && !owner->dead && node->ptr != 0 && node->cookie != 0) {
                auto w1 = std::make_shared<PendingWork>();
                w1->br_cmd = BR_INCREFS;
                w1->ptr_cookie.ptr = node->ptr;
                w1->ptr_cookie.cookie = node->cookie;
                auto w2 = std::make_shared<PendingWork>();
                w2->br_cmd = BR_ACQUIRE;
                w2->ptr_cookie.ptr = node->ptr;
                w2->ptr_cookie.cookie = node->cookie;
                if (sender_thr && sender_thr->proc.lock() == owner) {
                    sender_thr->todo.push_back(w1);
                    sender_thr->todo.push_back(w2);
                } else {
                    owner->todo.push_back(w1);
                    owner->todo.push_back(w2);
                    wake_process(owner);
                }
            }
            node->strong_refs++;
        } else {
            ref.weak++;
            if (node->weak_refs == 0 && owner && !owner->dead && node->ptr != 0 && node->cookie != 0) {
                auto w1 = std::make_shared<PendingWork>();
                w1->br_cmd = BR_INCREFS;
                w1->ptr_cookie.ptr = node->ptr;
                w1->ptr_cookie.cookie = node->cookie;
                if (sender_thr && sender_thr->proc.lock() == owner) {
                    sender_thr->todo.push_back(w1);
                } else {
                    owner->todo.push_back(w1);
                    wake_process(owner);
                }
            }
            node->weak_refs++;
        }
        return h;
    }

    void wake_process(const std::shared_ptr<BinderProcess> &proc) {
        for (auto &kv : proc->threads) {
            auto &t = kv.second;
            if (t->waiting && t->is_looper && t->awaiting_reply_from.empty()) {
                t->cv.notify_one();
                return;
            }
        }
        if (proc->max_threads > 0 && proc->started_threads + proc->requested_threads < proc->max_threads && proc->requested_threads == 0) {
            for (auto &kv : proc->threads) {
                auto &t = kv.second;
                if (t->waiting && t->is_looper) {
                    auto sw = std::make_shared<PendingWork>();
                    sw->br_cmd = BR_SPAWN_LOOPER;
                    t->todo.push_back(sw);
                    proc->requested_threads++;
                    t->cv.notify_one();
                    return;
                }
            }
        }
        proc->notify_epoll();
    }

    void on_process_dead(uint64_t proc_id) {
        std::lock_guard<std::mutex> lk(mu);
        auto pit = procs.find(proc_id);
        if (pit == procs.end()) return;
        auto proc = pit->second;
        proc->dead = true;
        if (proc->notify_sock >= 0) {
            close(proc->notify_sock);
            proc->notify_sock = -1;
        }
        DLOG("[%s] process dead: proc_id=%llu pid=%d", name.c_str(), (unsigned long long)proc_id, proc->pid);

        if (context_mgr && context_mgr->owner.lock() == proc) {
            context_mgr->dead = true;
            context_mgr.reset();
        }

        for (auto &nkv : proc->nodes_by_ptr) {
            auto &node = nkv.second;
            node->dead = true;
            for (auto &dr : node->deaths) {
                if (dr.notified) continue;
                dr.notified = true;
                if (auto target = dr.proc.lock()) {
                    if (!target->dead) {
                        auto w = std::make_shared<PendingWork>();
                        w->br_cmd = BR_DEAD_BINDER;
                        w->death_cookie = dr.cookie;
                        target->todo.push_back(w);
                        wake_process(target);
                    }
                }
            }
        }

        // Fail pending sync txns in proc->todo
        for (auto &w : proc->todo) {
            if (w && w->sender_thread && !w->sender_thread->dead) {
                auto dr = std::make_shared<PendingWork>();
                dr->br_cmd = BR_DEAD_REPLY;
                w->sender_thread->todo.push_back(dr);
                w->sender_thread->cv.notify_one();
            }
        }
        proc->todo.clear();
        for (auto &tkv : proc->threads) {
            auto &t = tkv.second;
            t->dead = true;
            for (auto &caller : t->reply_stack) {
                if (caller && !caller->dead) {
                    auto w = std::make_shared<PendingWork>();
                    w->br_cmd = BR_DEAD_REPLY;
                    caller->todo.push_back(w);
                    caller->cv.notify_one();
                }
            }
            t->reply_stack.clear();
            t->cv.notify_all();
        }

        // Also wake any thread in any other process still awaiting a reply from this dead proc
        for (auto &pkv : procs) {
            if (pkv.second == proc || pkv.second->dead) continue;
            for (auto &tkv : pkv.second->threads) {
                auto &ot = tkv.second;
                if (!ot || ot->dead || ot->awaiting_reply_from.empty()) continue;
                auto aw = ot->awaiting_reply_from.back().lock();
                if (!aw || aw == proc || aw->dead) {
                    bool already_has_dead = false;
                    for (auto &pw : ot->todo) {
                        if (pw && (pw->br_cmd == BR_DEAD_REPLY || pw->br_cmd == BR_FAILED_REPLY || pw->br_cmd == BR_REPLY)) {
                            already_has_dead = true;
                            break;
                        }
                    }
                    if (!already_has_dead) {
                        auto dr = std::make_shared<PendingWork>();
                        dr->br_cmd = BR_DEAD_REPLY;
                        ot->todo.push_back(dr);
                        ot->cv.notify_one();
                    }
                }
            }
        }

        proc->handles.clear();
        proc->node_id_to_handle.clear();
        proc->nodes_by_ptr.clear();
        proc->memfd.reset();
        procs.erase(pit);
    }
};

// ---------------- Blob lookup helper ----------------

struct BlobView {
    const uint8_t *data;
    size_t size;
};

static const uint8_t *find_blob(const std::unordered_map<uint64_t, BlobView> &blobs, uint64_t ptr, size_t need) {
    if (need == 0) return nullptr;
    auto it = blobs.find(ptr);
    if (it == blobs.end() || it->second.size < need) return nullptr;
    return it->second.data;
}

// ---------------- Transaction Copy & Object Translation ----------------

static bool build_transaction_work(
    BinderDomain &dom,
    const std::shared_ptr<BinderProcess> &sender,
    const std::shared_ptr<BinderThread> &sender_thr,
    const std::shared_ptr<BinderProcess> &target,
    const binder_transaction_data &tr,
    bool is_reply,
    bool has_secctx,
    const std::unordered_map<uint64_t, BlobView> &blobs,
    const std::vector<int> &in_fds,
    size_t &in_fd_cursor,
    const std::shared_ptr<PendingWork> &work,
    size_t extra_buffers_size = 0)
{
    if (!target->memfd.base) {
        DLOG("[%s] target pid=%d has no memfd!", dom.name.c_str(), target->pid);
        return false;
    }

    size_t data_sz = (size_t)tr.data_size;
    size_t off_sz = (size_t)tr.offsets_size;
    size_t data_aligned = (data_sz + 7) & ~(size_t)7;
    size_t off_aligned = (off_sz + 7) & ~(size_t)7;
    size_t extra_aligned = (extra_buffers_size + 7) & ~(size_t)7;
    static const char kDefaultSecCtx[] = "u:r:su:s0";
    size_t secctx_sz = has_secctx ? sizeof(kDefaultSecCtx) : 0;

    size_t total = data_aligned + off_aligned + extra_aligned + secctx_sz;
    size_t mem_off = 0;
    if (!target->memfd.alloc(total, mem_off)) {
        fprintf(stderr, "[binderd] [%s] target pid=%d memfd OOM (need=%zu used=%zu)\n", dom.name.c_str(), target->pid, total, target->memfd.used_blocks.size());
        return false;
    }

    uint8_t *dst_data = target->memfd.base + mem_off;
    uint8_t *dst_offs = dst_data + data_aligned;
    uint8_t *dst_extra = dst_offs + off_aligned;
    size_t extra_cursor = 0;

    if (data_sz > 0) {
        const uint8_t *src = find_blob(blobs, tr.data.ptr.buffer, data_sz);
        if (!src) {
            target->memfd.free_user_ptr(target->memfd.user_base + mem_off);
            return false;
        }
        memcpy(dst_data, src, data_sz);
    }
    if (off_sz > 0) {
        const uint8_t *src = find_blob(blobs, tr.data.ptr.offsets, off_sz);
        if (!src) {
            target->memfd.free_user_ptr(target->memfd.user_base + mem_off);
            return false;
        }
        memcpy(dst_offs, src, off_sz);
    }

    struct SgBuf {
        uint8_t *dst_ptr;
        uint64_t target_uptr;
        size_t len;
    };
    std::unordered_map<size_t, SgBuf> sg_bufs;

    size_t num_offs = off_sz / sizeof(binder_size_t);
    binder_size_t *offs = (binder_size_t *)dst_offs;
    for (size_t i = 0; i < num_offs; i++) {
        size_t o = (size_t)offs[i];
        if (o + sizeof(binder_object_header) > data_sz) continue;
        auto *hdr = (binder_object_header *)(dst_data + o);
        switch (hdr->type) {
            case BINDER_TYPE_BINDER:
            case BINDER_TYPE_WEAK_BINDER: {
                if (o + sizeof(flat_binder_object) > data_sz) break;
                auto *fp = (flat_binder_object *)(dst_data + o);
                bool strong = (hdr->type == BINDER_TYPE_BINDER);
                auto node = dom.get_or_create_node(sender, fp->binder, fp->cookie, fp->flags);
                if (target != sender) {
                    uint32_t h = dom.get_or_create_handle(target, node, strong, sender_thr);
                    fp->hdr.type = strong ? BINDER_TYPE_HANDLE : BINDER_TYPE_WEAK_HANDLE;
                    fp->handle = h;
                    fp->cookie = 0;
                }
                break;
            }
            case BINDER_TYPE_HANDLE:
            case BINDER_TYPE_WEAK_HANDLE: {
                if (o + sizeof(flat_binder_object) > data_sz) break;
                auto *fp = (flat_binder_object *)(dst_data + o);
                bool strong = (hdr->type == BINDER_TYPE_HANDLE);
                std::shared_ptr<BinderNode> node;
                if (fp->handle == 0) {
                    node = dom.context_mgr;
                } else {
                    auto hit = sender->handles.find(fp->handle);
                    if (hit != sender->handles.end()) node = hit->second.node;
                }
                if (!node) break;
                auto owner = node->owner.lock();
                if (owner == target) {
                    fp->hdr.type = strong ? BINDER_TYPE_BINDER : BINDER_TYPE_WEAK_BINDER;
                    fp->binder = node->ptr;
                    fp->cookie = node->cookie;
                } else {
                    uint32_t h = dom.get_or_create_handle(target, node, strong, sender_thr);
                    fp->handle = h;
                    fp->cookie = 0;
                }
                break;
            }
            case BINDER_TYPE_FD: {
                if (o + sizeof(binder_fd_object) > data_sz) break;
                if (in_fd_cursor < in_fds.size()) {
                    int dupfd = dup(in_fds[in_fd_cursor++]);
                    uint32_t fd_idx = (uint32_t)work->fds.size();
                    work->fds.push_back(dupfd);
                    ubinder_fd_patch patch{};
                    patch.memfd_offset = mem_off + o + offsetof(binder_fd_object, fd);
                    patch.fd_index = fd_idx;
                    work->fd_patches.push_back(patch);
                }
                break;
            }
            case BINDER_TYPE_PTR: {
                if (o + sizeof(binder_buffer_object) > data_sz) break;
                auto *bo = (binder_buffer_object *)(dst_data + o);
                size_t blen = (size_t)bo->length;
                size_t baligned = (blen + 7) & ~(size_t)7;
                if (extra_cursor + baligned <= extra_aligned) {
                    uint8_t *bdst = dst_extra + extra_cursor;
                    uint64_t buptr = target->memfd.user_base + mem_off + data_aligned + off_aligned + extra_cursor;
                    if (blen > 0) {
                        const uint8_t *bsrc = find_blob(blobs, bo->buffer, blen);
                        if (bsrc) memcpy(bdst, bsrc, blen);
                    }
                    if ((bo->flags & BINDER_BUFFER_FLAG_HAS_PARENT)) {
                        auto pit = sg_bufs.find((size_t)bo->parent);
                        if (pit != sg_bufs.end() && bo->parent_offset + sizeof(uint64_t) <= pit->second.len) {
                            memcpy(pit->second.dst_ptr + bo->parent_offset, &buptr, sizeof(uint64_t));
                        }
                    }
                    bo->buffer = buptr;
                    sg_bufs[i] = SgBuf{bdst, buptr, blen};
                    extra_cursor += baligned;
                }
                break;
            }
            case BINDER_TYPE_FDA: {
                if (o + sizeof(binder_fd_array_object) > data_sz) break;
                auto *fda = (binder_fd_array_object *)(dst_data + o);
                auto pit = sg_bufs.find((size_t)fda->parent);
                if (pit != sg_bufs.end()) {
                    size_t base_off = (size_t)(pit->second.dst_ptr - target->memfd.base);
                    for (uint64_t k = 0; k < fda->num_fds; k++) {
                        if (in_fd_cursor < in_fds.size()) {
                            int dupfd = dup(in_fds[in_fd_cursor++]);
                            uint32_t fd_idx = (uint32_t)work->fds.size();
                            work->fds.push_back(dupfd);
                            ubinder_fd_patch patch{};
                            patch.memfd_offset = base_off + (size_t)fda->parent_offset + k * sizeof(uint32_t);
                            patch.fd_index = fd_idx;
                            work->fd_patches.push_back(patch);
                        }
                    }
                }
                break;
            }
            default:
                break;
        }
    }

    work->txn = tr;
    work->txn.sender_pid = sender->pid;
    work->txn.sender_euid = sender->uid;
    work->txn.data.ptr.buffer = target->memfd.user_base + mem_off;
    work->txn.data.ptr.offsets = target->memfd.user_base + mem_off + data_aligned;

    if (has_secctx) {
        size_t sc_off = mem_off + data_aligned + off_aligned + extra_aligned;
        memcpy(target->memfd.base + sc_off, kDefaultSecCtx, sizeof(kDefaultSecCtx));
        work->secctx_uptr = target->memfd.user_base + sc_off;
        work->br_cmd = BR_TRANSACTION_SEC_CTX;
    } else {
        work->br_cmd = is_reply ? BR_REPLY : BR_TRANSACTION;
    }
    return true;
}

// ---------------- Handle UBINDER_OP_WRITE_READ ----------------

static void handle_write_read(
    BinderDomain &dom,
    const std::shared_ptr<BinderProcess> &proc,
    const std::shared_ptr<BinderThread> &thr,
    const ubinder_req_hdr &req,
    const std::vector<uint8_t> &payload,
    const std::vector<int> &in_fds,
    ubinder_resp_hdr &resp,
    std::vector<uint8_t> &out_read,
    std::vector<ubinder_fd_patch> &out_patches,
    std::vector<int> &out_fds)
{
    size_t read_size = (size_t)req.arg0;
    size_t write_size = (size_t)req.arg1;
    bool nonblock = (req.flags & O_NONBLOCK) != 0;

    const uint8_t *write_buf = nullptr;
    std::unordered_map<uint64_t, BlobView> blobs;
    if (write_size > 0 && payload.size() >= sizeof(uint32_t)) {
        uint32_t num_blobs = 0;
        memcpy(&num_blobs, payload.data(), sizeof(uint32_t));
        size_t pos = sizeof(uint32_t);
        size_t desc_bytes = (size_t)num_blobs * sizeof(ubinder_blob_desc);
        if (pos + desc_bytes + write_size <= payload.size()) {
            const auto *descs = (const ubinder_blob_desc *)(payload.data() + pos);
            pos += desc_bytes;
            write_buf = payload.data() + pos;
            pos += write_size;
            for (uint32_t i = 0; i < num_blobs; i++) {
                if (pos + descs[i].size <= payload.size()) {
                    blobs[descs[i].user_ptr] = BlobView{payload.data() + pos, (size_t)descs[i].size};
                    pos += (size_t)descs[i].size;
                }
            }
        }
    }

    std::unique_lock<std::mutex> lk(dom.mu);

    // ---- 1. WRITE PHASE ----
    size_t wpos = 0;
    size_t in_fd_cursor = 0;
    while (write_buf && wpos + sizeof(uint32_t) <= write_size) {
        uint32_t cmd = 0;
        memcpy(&cmd, write_buf + wpos, sizeof(uint32_t));
        wpos += sizeof(uint32_t);

        switch (cmd) {
            case BC_ENTER_LOOPER:
                thr->is_looper = true;
                proc->started_threads++;
                // Spawn spare looper on enter
                if (proc->max_threads > 0 && proc->started_threads + proc->requested_threads <= proc->max_threads && proc->requested_threads == 0) {
                    auto sw = std::make_shared<PendingWork>();
                    sw->br_cmd = BR_SPAWN_LOOPER;
                    thr->todo.push_back(sw);
                    proc->requested_threads++;
                }
                break;
            case BC_REGISTER_LOOPER:
                thr->is_looper = true;
                proc->started_threads++;
                if (proc->requested_threads > 0) proc->requested_threads--;
                break;
            case BC_EXIT_LOOPER:
                thr->is_looper = false;
                break;
            case BC_INCREFS:
            case BC_ACQUIRE:
            case BC_RELEASE:
            case BC_DECREFS: {
                if (wpos + sizeof(uint32_t) > write_size) break;
                uint32_t h = 0;
                memcpy(&h, write_buf + wpos, sizeof(uint32_t));
                wpos += sizeof(uint32_t);
                auto it = proc->handles.find(h);
                if (it != proc->handles.end()) {
                    if (cmd == BC_INCREFS) { it->second.weak++; it->second.node->weak_refs++; }
                    else if (cmd == BC_ACQUIRE) { it->second.strong++; it->second.node->strong_refs++; }
                    else if (cmd == BC_RELEASE && it->second.strong > 0) { it->second.strong--; it->second.node->strong_refs--; }
                    else if (cmd == BC_DECREFS && it->second.weak > 0) { it->second.weak--; it->second.node->weak_refs--; }
                }
                break;
            }
            case BC_INCREFS_DONE:
            case BC_ACQUIRE_DONE: {
                if (wpos + sizeof(binder_ptr_cookie) > write_size) break;
                wpos += sizeof(binder_ptr_cookie);
                break;
            }
            case BC_FREE_BUFFER: {
                if (wpos + sizeof(binder_uintptr_t) > write_size) break;
                binder_uintptr_t uptr = 0;
                memcpy(&uptr, write_buf + wpos, sizeof(binder_uintptr_t));
                wpos += sizeof(binder_uintptr_t);
                proc->memfd.free_user_ptr(uptr);
                auto ait = proc->buf_async_node.find(uptr);
                if (ait != proc->buf_async_node.end()) {
                    auto node = ait->second;
                    proc->buf_async_node.erase(ait);
                    if (node && !node->dead) {
                        if (!node->async_todo.empty()) {
                            auto next_w = node->async_todo.front();
                            node->async_todo.pop_front();
                            proc->todo.push_back(next_w);
                            dom.wake_process(proc);
                        } else {
                            node->has_async_txn = false;
                        }
                    }
                }
                break;
            }
            case BC_REQUEST_DEATH_NOTIFICATION:
            case BC_CLEAR_DEATH_NOTIFICATION: {
                if (wpos + sizeof(binder_handle_cookie) > write_size) break;
                binder_handle_cookie hc{};
                memcpy(&hc, write_buf + wpos, sizeof(hc));
                wpos += sizeof(hc);
                auto hit = proc->handles.find(hc.handle);
                if (hit != proc->handles.end() && hit->second.node) {
                    auto &node = hit->second.node;
                    if (cmd == BC_REQUEST_DEATH_NOTIFICATION) {
                        if (node->dead) {
                            auto w = std::make_shared<PendingWork>();
                            w->br_cmd = BR_DEAD_BINDER;
                            w->death_cookie = hc.cookie;
                            thr->todo.push_back(w);
                        } else {
                            node->deaths.push_back(DeathRecipient{proc, hc.handle, hc.cookie, false});
                        }
                    } else {
                        auto &ds = node->deaths;
                        ds.erase(std::remove_if(ds.begin(), ds.end(), [&](const DeathRecipient &d) {
                            return d.proc.lock() == proc && d.cookie == hc.cookie;
                        }), ds.end());
                        auto w = std::make_shared<PendingWork>();
                        w->br_cmd = BR_CLEAR_DEATH_NOTIFICATION_DONE;
                        w->death_cookie = hc.cookie;
                        thr->todo.push_back(w);
                    }
                }
                break;
            }
            case BC_DEAD_BINDER_DONE: {
                if (wpos + sizeof(binder_uintptr_t) > write_size) break;
                wpos += sizeof(binder_uintptr_t);
                break;
            }
            case BC_TRANSACTION:
            case BC_TRANSACTION_SG: {
                binder_transaction_data tr{};
                size_t extra_sz = 0;
                if (cmd == BC_TRANSACTION_SG) {
                    if (wpos + sizeof(binder_transaction_data_sg) > write_size) break;
                    binder_transaction_data_sg tr_sg{};
                    memcpy(&tr_sg, write_buf + wpos, sizeof(tr_sg));
                    wpos += sizeof(tr_sg);
                    tr = tr_sg.transaction_data;
                    extra_sz = (size_t)tr_sg.buffers_size;
                } else {
                    if (wpos + sizeof(binder_transaction_data) > write_size) break;
                    memcpy(&tr, write_buf + wpos, sizeof(tr));
                    wpos += sizeof(tr);
                }

                std::shared_ptr<BinderNode> target_node;
                if (tr.target.handle == 0) {
                    target_node = dom.context_mgr;
                } else {
                    auto hit = proc->handles.find(tr.target.handle);
                    if (hit != proc->handles.end()) target_node = hit->second.node;
                }

                bool oneway = (tr.flags & TF_ONE_WAY) != 0;
                auto target_proc = target_node ? target_node->owner.lock() : nullptr;

                if (!target_node || target_node->dead || !target_proc || target_proc->dead) {
                    DLOG("[%s] txn to dead/missing handle=%u code=%u from pid=%d",
                         dom.name.c_str(), tr.target.handle, tr.code, proc->pid);
                    auto w = std::make_shared<PendingWork>();
                    w->br_cmd = BR_DEAD_REPLY;
                    thr->todo.push_back(w);
                    break;
                }

                DLOG("[%s] txn pid=%d -> pid=%d handle=%u code=%u data=%llu offs=%llu oneway=%d",
                     dom.name.c_str(), proc->pid, target_proc->pid, tr.target.handle, tr.code,
                     (unsigned long long)tr.data_size, (unsigned long long)tr.offsets_size, oneway ? 1 : 0);

                auto work = std::make_shared<PendingWork>();
                tr.target.ptr = target_node->ptr;
                tr.cookie = target_node->cookie;

                if (!build_transaction_work(dom, proc, thr, target_proc, tr, false,
                                            target_node->has_security_ctx, blobs,
                                            in_fds, in_fd_cursor, work, extra_sz)) {
                    auto w = std::make_shared<PendingWork>();
                    w->br_cmd = BR_FAILED_REPLY;
                    thr->todo.push_back(w);
                    break;
                }

                auto complete = std::make_shared<PendingWork>();
                complete->br_cmd = BR_TRANSACTION_COMPLETE;
                thr->todo.push_back(complete);

                if (oneway) {
                    work->async_node = target_node;
                    target_proc->buf_async_node[work->txn.data.ptr.buffer] = target_node;
                    if (target_node->has_async_txn) {
                        target_node->async_todo.push_back(work);
                    } else {
                        target_node->has_async_txn = true;
                        target_proc->todo.push_back(work);
                        dom.wake_process(target_proc);
                    }
                } else {
                    work->sender_thread = thr;
                    thr->awaiting_reply_from.push_back(target_proc);

                    std::shared_ptr<BinderThread> reentrant_thr;
                    {
                        auto cur = thr;
                        for (int depth = 0; depth < 32 && cur && !cur->reply_stack.empty(); depth++) {
                            auto cand = cur->reply_stack.back();
                            if (!cand || cand->dead) break;
                            if (cand->proc.lock() == target_proc) {
                                reentrant_thr = cand;
                                break;
                            }
                            cur = cand;
                        }
                    }
                    if (reentrant_thr) {
                        reentrant_thr->todo.push_back(work);
                        reentrant_thr->cv.notify_one();
                    } else {
                        target_proc->todo.push_back(work);
                        dom.wake_process(target_proc);
                    }
                }
                break;
            }
            case BC_REPLY:
            case BC_REPLY_SG: {
                binder_transaction_data tr{};
                size_t extra_sz = 0;
                if (cmd == BC_REPLY_SG) {
                    if (wpos + sizeof(binder_transaction_data_sg) > write_size) break;
                    binder_transaction_data_sg tr_sg{};
                    memcpy(&tr_sg, write_buf + wpos, sizeof(tr_sg));
                    wpos += sizeof(tr_sg);
                    tr = tr_sg.transaction_data;
                    extra_sz = (size_t)tr_sg.buffers_size;
                } else {
                    if (wpos + sizeof(binder_transaction_data) > write_size) break;
                    memcpy(&tr, write_buf + wpos, sizeof(tr));
                    wpos += sizeof(tr);
                }

                auto complete = std::make_shared<PendingWork>();
                complete->br_cmd = BR_TRANSACTION_COMPLETE;

                if (thr->reply_stack.empty()) {
                    thr->todo.push_back(complete);
                    break;
                }
                auto caller = thr->reply_stack.back();
                thr->reply_stack.pop_back();
                if (!caller || caller->dead) {
                    thr->todo.push_back(complete);
                    break;
                }
                auto caller_proc = caller->proc.lock();
                if (!caller_proc || caller_proc->dead) {
                    thr->todo.push_back(complete);
                    break;
                }

                DLOG("[%s] reply pid=%d -> pid=%d data=%llu offs=%llu",
                     dom.name.c_str(), proc->pid, caller_proc->pid,
                     (unsigned long long)tr.data_size, (unsigned long long)tr.offsets_size);

                auto work = std::make_shared<PendingWork>();
                if (!build_transaction_work(dom, proc, thr, caller_proc, tr, true, false,
                                            blobs, in_fds, in_fd_cursor, work, extra_sz)) {
                    auto w = std::make_shared<PendingWork>();
                    w->br_cmd = BR_FAILED_REPLY;
                    caller->todo.push_back(w);
                } else {
                    caller->todo.push_back(work);
                }
                // Push BR_TRANSACTION_COMPLETE AFTER build_transaction_work so any BR_INCREFS/BR_ACQUIRE
                // for newly-returned binders run on thr BEFORE sendReply() returns!
                thr->todo.push_back(complete);
                caller->cv.notify_one();
                break;
            }
            default: {
                size_t skip = _IOC_SIZE(cmd);
                fprintf(stderr, "[binderd] [%s] skipping unhandled BC cmd 0x%x (size=%zu)\n", dom.name.c_str(), cmd, skip);
                wpos = (wpos + skip <= write_size) ? (wpos + skip) : write_size;
                break;
            }
        }
    }
    resp.write_consumed = wpos;

    // ---- 2. READ PHASE ----
    if (read_size == 0) {
        resp.status = 0;
        resp.read_consumed = 0;
        return;
    }

    auto has_work = [&]() -> bool {
        if (!thr->todo.empty()) return true;
        if (thr->awaiting_reply_from.empty() && !proc->todo.empty()) return true;
        return false;
    };

    // If this looper thread is about to block awaiting an outgoing reply while proc->todo has pending work
    // and no idle looper exists, hand it BR_SPAWN_LOOPER immediately so it spawns a new thread to drain proc->todo!
    if (!has_work() && !proc->todo.empty() && thr->is_looper &&
        proc->max_threads > 0 && proc->started_threads + proc->requested_threads < proc->max_threads &&
        proc->requested_threads == 0) {
        bool any_idle = false;
        for (auto &tkv : proc->threads) {
            if (tkv.second.get() != thr.get() && tkv.second->waiting &&
                tkv.second->is_looper && tkv.second->awaiting_reply_from.empty()) {
                any_idle = true;
                break;
            }
        }
        if (!any_idle) {
            auto sw = std::make_shared<PendingWork>();
            sw->br_cmd = BR_SPAWN_LOOPER;
            thr->todo.push_back(sw);
            proc->requested_threads++;
        }
    }

    if (!has_work()) {
        if (nonblock) {
            resp.status = 0;
            resp.read_consumed = 0;
            return;
        }
        thr->waiting = true;
        thr->cv.wait(lk, [&]() { return proc->dead || thr->dead || has_work(); });
        thr->waiting = false;
        if (proc->dead || thr->dead) {
            resp.status = -EPIPE;
            return;
        }
    }

    auto append_bytes = [&](const void *p, size_t n) {
        const uint8_t *b = (const uint8_t *)p;
        out_read.insert(out_read.end(), b, b + n);
    };

    while (has_work()) {
        std::shared_ptr<PendingWork> w;
        bool from_proc = false;
        if (!thr->todo.empty()) {
            w = thr->todo.front();
        } else if (thr->awaiting_reply_from.empty() && !proc->todo.empty()) {
            w = proc->todo.front();
            from_proc = true;
        } else {
            break;
        }

        size_t need = sizeof(uint32_t);
        if (w->br_cmd == BR_TRANSACTION || w->br_cmd == BR_REPLY) {
            need += sizeof(binder_transaction_data);
        } else if (w->br_cmd == BR_TRANSACTION_SEC_CTX) {
            need += sizeof(binder_transaction_data_secctx);
        } else if (w->br_cmd == BR_DEAD_BINDER || w->br_cmd == BR_CLEAR_DEATH_NOTIFICATION_DONE) {
            need += sizeof(binder_uintptr_t);
        } else if (w->br_cmd == BR_INCREFS || w->br_cmd == BR_ACQUIRE ||
                   w->br_cmd == BR_RELEASE || w->br_cmd == BR_DECREFS) {
            need += sizeof(binder_ptr_cookie);
        }

        if (out_read.size() + need > read_size) break;

        if (from_proc) proc->todo.pop_front();
        else thr->todo.pop_front();

        if (w->br_cmd == BR_TRANSACTION || w->br_cmd == BR_TRANSACTION_SEC_CTX) {
            if (w->sender_thread) {
                thr->reply_stack.push_back(w->sender_thread);
            }
            // Spawn a new looper thread if no other looper thread is idle and under max_threads
            if (proc->max_threads > 0 && proc->started_threads + proc->requested_threads < proc->max_threads) {
                bool any_other_waiting = false;
                for (auto &tkv : proc->threads) {
                    if (tkv.second.get() != thr.get() && tkv.second->waiting && tkv.second->is_looper && tkv.second->awaiting_reply_from.empty()) {
                        any_other_waiting = true;
                        break;
                    }
                }
                if (!any_other_waiting && out_read.size() + sizeof(uint32_t) + need <= read_size) {
                    uint32_t spawn_cmd = BR_SPAWN_LOOPER;
                    append_bytes(&spawn_cmd, sizeof(uint32_t));
                    proc->requested_threads++;
                }
            }
        } else if (w->br_cmd == BR_REPLY || w->br_cmd == BR_DEAD_REPLY || w->br_cmd == BR_FAILED_REPLY) {
            if (!thr->awaiting_reply_from.empty()) thr->awaiting_reply_from.pop_back();
        }

        append_bytes(&w->br_cmd, sizeof(uint32_t));
        if (w->br_cmd == BR_TRANSACTION || w->br_cmd == BR_REPLY) {
            append_bytes(&w->txn, sizeof(binder_transaction_data));
        } else if (w->br_cmd == BR_TRANSACTION_SEC_CTX) {
            binder_transaction_data_secctx sc{};
            sc.transaction_data = w->txn;
            sc.secctx = w->secctx_uptr;
            append_bytes(&sc, sizeof(sc));
        } else if (w->br_cmd == BR_DEAD_BINDER || w->br_cmd == BR_CLEAR_DEATH_NOTIFICATION_DONE) {
            binder_uintptr_t c = w->death_cookie;
            append_bytes(&c, sizeof(c));
        } else if (w->br_cmd == BR_INCREFS || w->br_cmd == BR_ACQUIRE ||
                   w->br_cmd == BR_RELEASE || w->br_cmd == BR_DECREFS) {
            append_bytes(&w->ptr_cookie, sizeof(binder_ptr_cookie));
        }

        uint32_t fd_base = (uint32_t)out_fds.size();
        for (int fd : w->fds) out_fds.push_back(dup(fd));
        for (auto patch : w->fd_patches) {
            patch.fd_index += fd_base;
            out_patches.push_back(patch);
        }

        if (w->br_cmd == BR_TRANSACTION || w->br_cmd == BR_TRANSACTION_SEC_CTX ||
            w->br_cmd == BR_TRANSACTION_COMPLETE || w->br_cmd == BR_DEAD_BINDER ||
            w->br_cmd == BR_REPLY || w->br_cmd == BR_DEAD_REPLY || w->br_cmd == BR_FAILED_REPLY) {
            break;
        }
    }

    if (!proc->todo.empty()) dom.wake_process(proc);

    resp.status = 0;
    resp.read_consumed = out_read.size();
}

// ---------------- Connection Handler ----------------

static void client_connection_loop(BinderDomain *dom, int sock) {
    struct ucred cred{};
    socklen_t clen = sizeof(cred);
    if (getsockopt(sock, SOL_SOCKET, SO_PEERCRED, &cred, &clen) < 0) {
        cred.pid = 0; cred.uid = 0; cred.gid = 0;
    }

    bool is_proc_conn = false;
    uint64_t owned_proc_id = 0;
    std::shared_ptr<BinderProcess> thr_proc;
    std::shared_ptr<BinderThread> thr_obj;

    while (true) {
        ubinder_req_hdr req{};
        std::vector<int> in_fds;
        if (!recv_exact_fds(sock, &req, sizeof(req), in_fds)) {
            for (int f : in_fds) close(f);
            break;
        }
        std::vector<uint8_t> payload(req.payload_len);
        if (req.payload_len > 0) {
            if (!recv_exact_fds(sock, payload.data(), req.payload_len, in_fds)) {
                for (int f : in_fds) close(f);
                break;
            }
        }

        ubinder_resp_hdr resp{};
        std::vector<uint8_t> out_read;
        std::vector<ubinder_fd_patch> out_patches;
        std::vector<int> out_fds;

        switch (req.op) {
            case UBINDER_OP_REGISTER_PROC: {
                {
                    std::lock_guard<std::mutex> lk(dom->mu);
                    auto proc = std::make_shared<BinderProcess>();
                    proc->proc_id = dom->next_proc_id++;
                    proc->pid = cred.pid ? cred.pid : (pid_t)req.arg0;
                    proc->uid = cred.uid;
                    proc->gid = cred.gid;
                    proc->notify_sock = sock;
                    dom->procs[proc->proc_id] = proc;
                    is_proc_conn = true;
                    owned_proc_id = proc->proc_id;
                    resp.status = 0;
                    resp.proc_id = proc->proc_id;
                    DLOG("[%s] REGISTER_PROC proc_id=%llu pid=%d uid=%d",
                         dom->name.c_str(), (unsigned long long)proc->proc_id, proc->pid, proc->uid);
                }
                send_all_fds(sock, &resp, sizeof(resp), nullptr, 0);
                char dummy;
                while (recv(sock, &dummy, 1, 0) > 0) {}
                dom->on_process_dead(owned_proc_id);
                for (int f : in_fds) close(f);
                return;
            }
            case UBINDER_OP_REGISTER_THREAD: {
                std::lock_guard<std::mutex> lk(dom->mu);
                auto pit = dom->procs.find(req.proc_id);
                if (pit == dom->procs.end()) {
                    resp.status = -EINVAL;
                } else {
                    thr_proc = pit->second;
                    auto &t = thr_proc->threads[req.tid];
                    if (!t) {
                        t = std::make_shared<BinderThread>();
                        t->proc = thr_proc;
                        t->tid = req.tid;
                    }
                    thr_obj = t;
                    resp.status = 0;
                }
                break;
            }
            case UBINDER_OP_SET_MMAP: {
                std::lock_guard<std::mutex> lk(dom->mu);
                auto pit = dom->procs.find(req.proc_id);
                if (pit == dom->procs.end() || in_fds.empty()) {
                    resp.status = -EINVAL;
                } else {
                    int mfd = in_fds[0];
                    in_fds.erase(in_fds.begin());
                    if (pit->second->memfd.init(mfd, req.arg0, (size_t)req.arg1)) {
                        resp.status = 0;
                        DLOG("[%s] SET_MMAP proc_id=%llu base=0x%llx size=%llu",
                             dom->name.c_str(), (unsigned long long)req.proc_id,
                             (unsigned long long)req.arg0, (unsigned long long)req.arg1);
                    } else {
                        close(mfd);
                        resp.status = -ENOMEM;
                    }
                }
                break;
            }
            case UBINDER_OP_SET_MAX_THREADS: {
                std::lock_guard<std::mutex> lk(dom->mu);
                auto pit = dom->procs.find(req.proc_id);
                if (pit != dom->procs.end()) pit->second->max_threads = (uint32_t)req.arg0;
                resp.status = 0;
                break;
            }
            case UBINDER_OP_SET_CONTEXT_MGR: {
                std::lock_guard<std::mutex> lk(dom->mu);
                auto pit = dom->procs.find(req.proc_id);
                if (pit == dom->procs.end()) {
                    resp.status = -EINVAL;
                } else if (dom->context_mgr && !dom->context_mgr->dead) {
                    resp.status = -EBUSY;
                } else {
                    auto node = dom->get_or_create_node(pit->second, 0, 0, (uint32_t)req.arg1);
                    dom->context_mgr = node;
                    resp.status = 0;
                    DLOG("[%s] SET_CONTEXT_MGR proc_id=%llu pid=%d secctx=%d",
                         dom->name.c_str(), (unsigned long long)req.proc_id,
                         pit->second->pid, node->has_security_ctx ? 1 : 0);
                }
                break;
            }
            case UBINDER_OP_KILL: {
                pid_t target_pid = (pid_t)req.arg0;
                int sig = (int)req.arg1;
                if ((cred.uid == 0 || cred.uid == 1000) && target_pid > 1) {
                    if (kill(target_pid, sig) < 0) resp.status = -errno;
                    else resp.status = 0;
                } else {
                    resp.status = -EPERM;
                }
                break;
            }
            case UBINDER_OP_THREAD_EXIT: {
                std::lock_guard<std::mutex> lk(dom->mu);
                if (thr_proc && thr_obj) {
                    thr_obj->dead = true;
                    if (thr_obj->is_looper && thr_proc->started_threads > 0) thr_proc->started_threads--;
                    for (auto &caller : thr_obj->reply_stack) {
                        if (caller && !caller->dead) {
                            auto w = std::make_shared<PendingWork>();
                            w->br_cmd = BR_DEAD_REPLY;
                            caller->todo.push_back(w);
                            caller->cv.notify_one();
                        }
                    }
                    thr_obj->reply_stack.clear();
                    thr_obj->cv.notify_all();
                    thr_proc->threads.erase(thr_obj->tid);
                }
                resp.status = 0;
                break;
            }
            case UBINDER_OP_WRITE_READ: {
                if (!thr_proc || !thr_obj) {
                    resp.status = -EINVAL;
                } else {
                    handle_write_read(*dom, thr_proc, thr_obj, req, payload, in_fds,
                                      resp, out_read, out_patches, out_fds);
                }
                break;
            }
            default:
                resp.status = -ENOSYS;
                break;
        }

        for (int f : in_fds) close(f);

        resp.num_fd_patches = (uint32_t)out_patches.size();
        resp.read_len = (uint32_t)out_read.size();
        resp.num_fds = (uint32_t)out_fds.size();

        std::vector<uint8_t> out_buf;
        out_buf.resize(sizeof(resp) + out_patches.size() * sizeof(ubinder_fd_patch) + out_read.size());
        size_t opos = 0;
        memcpy(out_buf.data() + opos, &resp, sizeof(resp));
        opos += sizeof(resp);
        if (!out_patches.empty()) {
            memcpy(out_buf.data() + opos, out_patches.data(), out_patches.size() * sizeof(ubinder_fd_patch));
            opos += out_patches.size() * sizeof(ubinder_fd_patch);
        }
        if (!out_read.empty()) {
            memcpy(out_buf.data() + opos, out_read.data(), out_read.size());
        }

        bool ok = send_all_fds(sock, out_buf.data(), out_buf.size(),
                               out_fds.empty() ? nullptr : out_fds.data(), out_fds.size());
        for (int f : out_fds) if (f >= 0) close(f);
        if (!ok) break;
    }

    if (is_proc_conn) {
        dom->on_process_dead(owned_proc_id);
    } else {
        if (thr_proc && thr_obj) {
            std::lock_guard<std::mutex> lk(dom->mu);
            if (!thr_obj->dead) {
                thr_obj->dead = true;
                if (thr_obj->is_looper && thr_proc->started_threads > 0) thr_proc->started_threads--;
                for (auto &caller : thr_obj->reply_stack) {
                    if (caller && !caller->dead) {
                        auto w = std::make_shared<PendingWork>();
                        w->br_cmd = BR_DEAD_REPLY;
                        caller->todo.push_back(w);
                        caller->cv.notify_one();
                    }
                }
                thr_obj->reply_stack.clear();
                thr_obj->cv.notify_all();
                thr_proc->threads.erase(thr_obj->tid);
            }
        }
        close(sock);
    }
}

static void domain_accept_loop(BinderDomain *dom, std::string sock_path) {
    unlink(sock_path.c_str());
    int lsock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (lsock < 0) { perror("socket"); return; }

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);

    if (bind(lsock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(lsock);
        return;
    }
    chmod(sock_path.c_str(), 0666);
    if (listen(lsock, 256) < 0) {
        perror("listen");
        close(lsock);
        return;
    }
    fprintf(stderr, "[binderd] listening on %s\n", sock_path.c_str());

    while (true) {
        int csock = accept4(lsock, nullptr, nullptr, SOCK_CLOEXEC);
        if (csock < 0) {
            if (errno == EINTR) continue;
            break;
        }
        std::thread(client_connection_loop, dom, csock).detach();
    }
    close(lsock);
}

static BinderDomain *g_domains[3] = {nullptr, nullptr, nullptr};
static volatile sig_atomic_t g_dump_req = 0;
static void on_sigusr1(int) { g_dump_req = 1; }
static void dump_thread_loop() {
    while (true) {
        usleep(200000);
        if (!g_dump_req) continue;
        g_dump_req = 0;
        fprintf(stderr, "=== UBINDER DUMP ===\n");
        for (int i = 0; i < 3; i++) {
            if (!g_domains[i]) continue;
            auto &d = *g_domains[i];
            std::lock_guard<std::mutex> lk(d.mu);
            for (auto &pkv : d.procs) {
                auto &p = pkv.second;
                if (!p->todo.empty()) {
                    fprintf(stderr, "[%s] proc pid=%d todo=%zu\n", d.name.c_str(), p->pid, p->todo.size());
                }
                for (auto &tkv : p->threads) {
                    auto &t = tkv.second;
                    if (!t->awaiting_reply_from.empty()) {
                        auto target = t->awaiting_reply_from.back().lock();
                        fprintf(stderr, "[%s] pid=%d tid=%llu AWAITING reply from pid=%d (waiting=%d todo=%zu)\n",
                                d.name.c_str(), p->pid, (unsigned long long)t->tid,
                                target ? target->pid : -1, t->waiting ? 1 : 0, t->todo.size());
                    }
                }
            }
        }
        fflush(stderr);
    }
}
int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGUSR1, on_sigusr1);
    if (getenv("UBINDER_DEBUG")) g_debug = true;
    const char *dir = (argc > 1) ? argv[1] : UBINDER_SOCK_DIR;
    mkdir(dir, 0777);
    chmod(dir, 0777);

    BinderDomain d_binder{"binder"};
    BinderDomain d_hwbinder{"hwbinder"};
    BinderDomain d_vndbinder{"vndbinder"};

    g_domains[0] = &d_binder; g_domains[1] = &d_hwbinder; g_domains[2] = &d_vndbinder;
    std::thread td(dump_thread_loop); td.detach();
    std::thread t1(domain_accept_loop, &d_binder, std::string(dir) + "/binder.sock");
    std::thread t2(domain_accept_loop, &d_hwbinder, std::string(dir) + "/hwbinder.sock");
    std::thread t3(domain_accept_loop, &d_vndbinder, std::string(dir) + "/vndbinder.sock");

    t1.join();
    t2.join();
    t3.join();
    return 0;
}
