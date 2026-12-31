/*
 * afc_channel.cpp — implementation of the shared-memory accessibility channel
 * primitives, used by BOTH sides:
 *   - the writer (the provider): creates the ASharedMemory region + two eventfds, publishes
 *     the focus seqlock snapshot and a2r events, and drains r2a commands.
 *   - a reader (the in-process test, and talkforward later): maps an existing region
 *     fd, reads the focus snapshot + a2r events, and pushes r2a commands.
 *
 * All layout knowledge lives in afc_chan_abi.h. This file only implements the ring
 * (SPSC, never-wrap-a-record), the seqlock, and the eventfd wakeups.
 */

#include "afc_chan_abi.h"
#include "afc_ring.h" // portable SPSC ring + focus seqlock (host-testable)

#include <dlfcn.h>
#include <sys/mman.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <poll.h>
#include <cstring>
#include <cstdlib>
#include <atomic>
#include <new>

namespace {

using agchan::kAlign;
using agchan::round_up;
using agchan::ring_push;
using agchan::ring_drain;
using agchan::record_cb;
using agchan::focus_write;
using agchan::focus_read;

// ASharedMemory_* (API 26) is resolved at run time, so that a provider may keep an older minSdk.
int shared_memory_create(const char *name, size_t size) {
    static auto create = reinterpret_cast<int (*)(const char *, size_t)>(
        dlsym(RTLD_DEFAULT, "ASharedMemory_create"));
    if (!create) {
        void *lib = dlopen("libandroid.so", RTLD_NOW);
        if (lib) create = reinterpret_cast<int (*)(const char *, size_t)>(dlsym(lib, "ASharedMemory_create"));
    }
    return create ? create(name, size) : -1;
}

inline uint32_t page_size() { return (uint32_t) sysconf(_SC_PAGESIZE); }

struct Channel {
    int region_fd = -1;
    int efd_a2r = -1;   // writer -> reader wakeups
    int efd_r2a = -1;   // reader -> writer wakeups
    uint8_t *base = nullptr;
    uint32_t region_bytes = 0;
    bool owns_fds = true; // writer owns/creates; reader dups are closed by reader

    afc_chan_header_t *hdr() { return reinterpret_cast<afc_chan_header_t *>(base); }
    afc_focus_block_t *focus() {
        return reinterpret_cast<afc_focus_block_t *>(base + hdr()->focus_off);
    }
    afc_ring_ctrl_t *a2r() {
        return reinterpret_cast<afc_ring_ctrl_t *>(base + hdr()->a2r_ring_off);
    }
    afc_ring_ctrl_t *r2a() {
        return reinterpret_cast<afc_ring_ctrl_t *>(base + hdr()->r2a_ring_off);
    }
    uint32_t a2r_cap() { return hdr()->a2r_ring_bytes; }
    uint32_t r2a_cap() { return hdr()->r2a_ring_bytes; }
    // Null unless the region holds a well-formed screen block (checked: the other side wrote it).
    afc_screen_block_t *screen() {
        uint32_t off = hdr()->screen_off, bytes = hdr()->screen_bytes;
        if (off < sizeof(afc_chan_header_t) || off > region_bytes || off % 8 != 0) return nullptr;
        if (bytes < sizeof(afc_screen_block_t) || bytes > region_bytes - off) return nullptr;
        return reinterpret_cast<afc_screen_block_t *>(base + off);
    }
    uint32_t screen_cells() {
        return (hdr()->screen_bytes - (uint32_t) sizeof(afc_screen_block_t)) / (uint32_t) sizeof(afc_cell_t);
    }
};

// ----- eventfd helpers -------------------------------------------------------

void efd_signal(int fd) {
    if (fd < 0) return;
    uint64_t one = 1;
    (void) ::write(fd, &one, sizeof(one)); // EFD_NONBLOCK: best-effort coalesced poke
}

void efd_drain(int fd) {
    if (fd < 0) return;
    uint64_t v;
    while (::read(fd, &v, sizeof(v)) == (ssize_t) sizeof(v)) { /* drain */ }
}

// Block up to block_ms on fd; returns true if readable (signalled).
bool efd_wait(int fd, int block_ms) {
    if (fd < 0) return false;
    struct pollfd p { fd, POLLIN, 0 };
    int r = ::poll(&p, 1, block_ms);
    return r > 0 && (p.revents & POLLIN);
}

// ----- ring (SPSC) + seqlock focus -------------------------------------------
// The portable lock-free core lives in afc_ring.h (host-testable). The functions
// ring_push / ring_drain / focus_write / focus_read are brought in via `using` above.

// ----- region creation / mapping ---------------------------------------------

// Lay out the region for the given ring capacities and map it. Returns a Channel* or
// nullptr. On the writer path we also create the two eventfds.
Channel *create_writer(uint32_t a2r_cap, uint32_t r2a_cap, uint32_t focus_payload_cap,
                       uint32_t max_record_bytes, uint32_t screen_cells, uint64_t boot_id) {
    const uint32_t pg = page_size();
    uint32_t off = round_up((uint32_t) sizeof(afc_chan_header_t), AFC_CACHE_LINE);
    uint32_t focus_off = off;
    uint32_t focus_bytes = round_up((uint32_t) sizeof(afc_focus_block_t) + focus_payload_cap,
                                    AFC_CACHE_LINE);
    off += focus_bytes;
    uint32_t a2r_off = round_up(off, AFC_CACHE_LINE);
    uint32_t a2r_total = (uint32_t) sizeof(afc_ring_ctrl_t) + a2r_cap;
    off = a2r_off + a2r_total;
    uint32_t r2a_off = round_up(off, AFC_CACHE_LINE);
    uint32_t r2a_total = (uint32_t) sizeof(afc_ring_ctrl_t) + r2a_cap;
    off = r2a_off + r2a_total;
    uint32_t screen_off = 0, screen_bytes = 0;
    if (screen_cells > 0) {
        screen_off = round_up(off, AFC_CACHE_LINE);
        screen_bytes = (uint32_t) (sizeof(afc_screen_block_t) + screen_cells * sizeof(afc_cell_t));
        off = screen_off + screen_bytes;
    }
    uint32_t region_bytes = round_up(off, pg);

    // Created readable and writable, and kept so: the reader writes the r2a ring + tails.
    int fd = shared_memory_create("afc_a11y_channel", region_bytes);
    if (fd < 0) return nullptr;

    void *m = mmap(nullptr, region_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) { close(fd); return nullptr; }
    // Fresh shared memory reads as zeros; not writing it keeps the unused screen capacity uncommitted.

    Channel *ch = new (std::nothrow) Channel();
    if (!ch) { munmap(m, region_bytes); close(fd); return nullptr; }
    ch->region_fd = fd;
    ch->base = (uint8_t *) m;
    ch->region_bytes = region_bytes;
    ch->efd_a2r = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    ch->efd_r2a = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

    afc_chan_header_t *h = ch->hdr();
    h->magic = AFC_CHAN_MAGIC;
    h->abi_version = AFC_CHAN_ABI_VERSION;
    h->header_bytes = (uint32_t) sizeof(afc_chan_header_t);
    h->region_bytes = region_bytes;
    h->flags = AFC_FLAG_WRITER_ALIVE | (screen_cells ? AFC_FLAG_TERMINAL : 0);
    h->focus_off = focus_off;
    h->focus_bytes = focus_bytes;
    h->a2r_ring_off = a2r_off;
    h->a2r_ring_bytes = a2r_cap;
    h->r2a_ring_off = r2a_off;
    h->r2a_ring_bytes = r2a_cap;
    h->max_record_bytes = max_record_bytes;
    h->writer_boot_id = boot_id;
    h->writer_epoch = 1;
    h->screen_off = screen_off;
    h->screen_bytes = screen_bytes;
    if (screen_cells) ch->screen()->cell_cap = screen_cells;

    ch->focus()->payload_cap = focus_payload_cap;
    return ch;
}

Channel *open_reader(int region_fd, int efd_a2r, int efd_r2a, uint32_t region_bytes) {
    void *m = mmap(nullptr, region_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, region_fd, 0);
    if (m == MAP_FAILED) return nullptr;
    Channel *ch = new (std::nothrow) Channel();
    if (!ch) { munmap(m, region_bytes); return nullptr; }
    ch->base = (uint8_t *) m;
    ch->region_bytes = region_bytes;
    ch->region_fd = region_fd;
    ch->efd_a2r = efd_a2r;
    ch->efd_r2a = efd_r2a;
    ch->owns_fds = false;
    if (ch->hdr()->magic != AFC_CHAN_MAGIC) { munmap(m, region_bytes); delete ch; return nullptr; }
    return ch;
}

void destroy(Channel *ch, bool close_region_fd) {
    if (!ch) return;
    if (ch->base) munmap(ch->base, ch->region_bytes);
    if (ch->owns_fds) {
        if (ch->efd_a2r >= 0) close(ch->efd_a2r);
        if (ch->efd_r2a >= 0) close(ch->efd_r2a);
    }
    if (close_region_fd && ch->region_fd >= 0) close(ch->region_fd);
    delete ch;
}

// ----- higher-level ops (used by JNI below; same TU so Channel is visible) ----

void publish_focus(Channel *c, uint64_t nid, uint64_t mseq, const uint8_t *p, uint32_t len) {
    focus_write(c->focus(), nid, mseq, p, len);
    efd_signal(c->efd_a2r);
}

bool push_to_ring(Channel *c, afc_ring_ctrl_t *ring, uint32_t cap, int efd,
                  bool a2r_overflow_flag, uint16_t type, const uint8_t *p, uint32_t len) {
    bool empty_before = (ring->head == ring->tail);
    bool ok = ring_push(ring, cap, type, p, len);
    if (!ok) {
        if (a2r_overflow_flag) {
            std::atomic<uint32_t> *d = reinterpret_cast<std::atomic<uint32_t> *>(&ring->dropped);
            d->fetch_add(1, std::memory_order_relaxed);
            c->hdr()->flags |= AFC_FLAG_RESYNC_NEEDED;
        }
    } else if (empty_before) {
        efd_signal(efd);
    }
    return ok;
}

// Drain callback that appends each record tightly framed ([u16 type][u16 flags][u32 len][payload])
// into a std::vector<uint8_t> so the Kotlin side can parse a whole batch in one JNI hop.
struct Accum { uint8_t *buf; uint32_t len; uint32_t cap; };
void accum_cb(uint16_t type, const uint8_t *payload, uint32_t len, void *ctx) {
    Accum *a = (Accum *) ctx;
    uint32_t need = 8 + len;
    if (a->len + need > a->cap) {
        uint32_t ncap = (a->cap ? a->cap * 2 : 4096);
        while (a->len + need > ncap) ncap *= 2;
        uint8_t *nb = (uint8_t *) realloc(a->buf, ncap);
        if (!nb) return;
        a->buf = nb; a->cap = ncap;
    }
    uint8_t *w = a->buf + a->len;
    w[0] = (uint8_t) (type & 0xFF); w[1] = (uint8_t) (type >> 8);
    w[2] = 0; w[3] = 0;
    w[4] = (uint8_t) (len & 0xFF); w[5] = (uint8_t) ((len >> 8) & 0xFF);
    w[6] = (uint8_t) ((len >> 16) & 0xFF); w[7] = (uint8_t) ((len >> 24) & 0xFF);
    if (len) std::memcpy(w + 8, payload, len);
    a->len += need;
}

} // namespace

// ============================ JNI bridge =====================================
// Dynamically registered against eu.appsuite.a11y.afc.ChannelNative.

#include <jni.h>

static inline Channel *H(jlong h) { return reinterpret_cast<Channel *>(h); }

static jlong j_createWriter(JNIEnv *, jobject, jint a2r, jint r2a, jint fcap, jint maxrec, jlong boot) {
    return reinterpret_cast<jlong>(create_writer((uint32_t) a2r, (uint32_t) r2a,
                                                 (uint32_t) fcap, (uint32_t) maxrec, 0, (uint64_t) boot));
}
static jlong j_createTerminalWriter(JNIEnv *, jobject, jint a2r, jint r2a, jint maxrec, jint cells, jlong boot) {
    if (cells <= 0 || cells > (1 << 20)) return 0;
    return reinterpret_cast<jlong>(create_writer((uint32_t) a2r, (uint32_t) r2a, 64, (uint32_t) maxrec,
                                                 (uint32_t) cells, (uint64_t) boot));
}

// Ints of screen metadata before the cells, from `sequence` on (see afc_screen_block).
constexpr uint32_t kScreenMetaInts = 16;

// Writer: publish a screen: 16 ints of metadata laid out as in the ABI, then 2 ints per cell.
static jboolean j_publishScreen(JNIEnv *env, jobject, jlong h, jintArray record, jint length) {
    Channel *c = H(h); if (!c) return JNI_FALSE;
    afc_screen_block_t *sb = c->screen(); if (!sb) return JNI_FALSE;
    if (length < (jint) kScreenMetaInts || length > env->GetArrayLength(record)) return JNI_FALSE;
    uint32_t cells = ((uint32_t) length - kScreenMetaInts) / 2;
    if (cells > c->screen_cells()) return JNI_FALSE;
    std::atomic<uint32_t> *seq = agchan::as_atomic(&sb->seq);
    uint32_t s = seq->load(std::memory_order_relaxed);
    seq->store(s + 1, std::memory_order_relaxed); // -> odd
    std::atomic_thread_fence(std::memory_order_release);
    env->GetIntArrayRegion(record, 0, (jint) kScreenMetaInts, reinterpret_cast<jint *>(&sb->sequence));
    sb->cell_cap = c->screen_cells();
    env->GetIntArrayRegion(record, (jint) kScreenMetaInts, (jint) cells * 2, reinterpret_cast<jint *>(sb->cells));
    std::atomic_thread_fence(std::memory_order_release);
    seq->store(s + 2, std::memory_order_relaxed); // -> even
    efd_signal(c->efd_a2r);
    return JNI_TRUE;
}

// Reader: the screen if its sequence is no longer lastSequence, same layout as j_publishScreen;
// null when unchanged, absent or malformed.
static jintArray j_readScreen(JNIEnv *env, jobject, jlong h, jlong lastSequence) {
    Channel *c = H(h); if (!c) return nullptr;
    afc_screen_block_t *sb = c->screen(); if (!sb) return nullptr;
    std::atomic<uint32_t> *seq = agchan::as_atomic(&sb->seq);
    jint *copy = nullptr;
    uint32_t copy_ints = 0;
    jintArray out = nullptr;
    for (int attempt = 0; attempt < 64; attempt++) {
        uint32_t s1 = seq->load(std::memory_order_acquire);
        if (s1 & 1u) { usleep(50); continue; } // writer mid-update
        if (sb->sequence == (uint64_t) lastSequence) break;
        uint64_t cells = (uint64_t) sb->rows * sb->cols;
        if (cells == 0 || cells > c->screen_cells()) {
            // Torn or malformed; only the former is worth another try.
            if (seq->load(std::memory_order_acquire) == s1) break;
            continue;
        }
        uint32_t ints = kScreenMetaInts + (uint32_t) cells * 2;
        if (ints > copy_ints) {
            jint *grown = (jint *) realloc(copy, ints * sizeof(jint));
            if (!grown) break;
            copy = grown;
            copy_ints = ints;
        }
        std::memcpy(copy, &sb->sequence, ints * sizeof(jint));
        std::atomic_thread_fence(std::memory_order_acquire);
        if (seq->load(std::memory_order_relaxed) == s1
            && (uint64_t) (uint32_t) copy[2] * (uint32_t) copy[3] == cells) {
            out = env->NewIntArray((jsize) ints);
            if (out) env->SetIntArrayRegion(out, 0, (jsize) ints, copy);
            break;
        }
    }
    free(copy);
    return out;
}
static jint j_regionFd(JNIEnv *, jobject, jlong h) { return H(h) ? H(h)->region_fd : -1; }
static jint j_efdA2r(JNIEnv *, jobject, jlong h) { return H(h) ? H(h)->efd_a2r : -1; }
static jint j_efdR2a(JNIEnv *, jobject, jlong h) { return H(h) ? H(h)->efd_r2a : -1; }
static jint j_regionBytes(JNIEnv *, jobject, jlong h) { return H(h) ? (jint) H(h)->region_bytes : 0; }

static void j_publishFocus(JNIEnv *env, jobject, jlong h, jlong nid, jlong mseq, jbyteArray rec) {
    Channel *c = H(h); if (!c) return;
    jsize n = env->GetArrayLength(rec);
    jbyte *p = env->GetByteArrayElements(rec, nullptr);
    publish_focus(c, (uint64_t) nid, (uint64_t) mseq, (const uint8_t *) p, (uint32_t) n);
    env->ReleaseByteArrayElements(rec, p, JNI_ABORT);
}
static jboolean j_pushEvent(JNIEnv *env, jobject, jlong h, jint type, jbyteArray rec) {
    Channel *c = H(h); if (!c) return JNI_FALSE;
    jsize n = env->GetArrayLength(rec);
    jbyte *p = env->GetByteArrayElements(rec, nullptr);
    bool ok = push_to_ring(c, c->a2r(), c->a2r_cap(), c->efd_a2r, true,
                           (uint16_t) type, (const uint8_t *) p, (uint32_t) n);
    env->ReleaseByteArrayElements(rec, p, JNI_ABORT);
    return ok ? JNI_TRUE : JNI_FALSE;
}
static jboolean j_sendCommand(JNIEnv *env, jobject, jlong h, jint type, jbyteArray rec) {
    Channel *c = H(h); if (!c) return JNI_FALSE;
    jsize n = env->GetArrayLength(rec);
    jbyte *p = env->GetByteArrayElements(rec, nullptr);
    bool ok = push_to_ring(c, c->r2a(), c->r2a_cap(), c->efd_r2a, false,
                           (uint16_t) type, (const uint8_t *) p, (uint32_t) n);
    env->ReleaseByteArrayElements(rec, p, JNI_ABORT);
    return ok ? JNI_TRUE : JNI_FALSE;
}

// Drain a ring (a2r for the reader, r2a for the writer) blocking up to blockMs on efd.
static jbyteArray drain_ring_jni(JNIEnv *env, Channel *c, afc_ring_ctrl_t *ring, uint32_t cap,
                                 int efd, jint blockMs) {
    if (!c) return nullptr;
    bool any = (ring->head != ring->tail);
    if (!any && blockMs != 0) { if (efd_wait(efd, blockMs)) any = true; efd_drain(efd); any = (ring->head != ring->tail); }
    if (!any) return nullptr;
    Accum acc { nullptr, 0, 0 };
    int n = ring_drain(ring, cap, c->hdr()->max_record_bytes, accum_cb, &acc);
    if (n <= 0 || acc.len == 0) { free(acc.buf); return nullptr; }
    jbyteArray out = env->NewByteArray((jsize) acc.len);
    env->SetByteArrayRegion(out, 0, (jsize) acc.len, (const jbyte *) acc.buf);
    free(acc.buf);
    return out;
}
static jbyteArray j_pollCommands(JNIEnv *env, jobject, jlong h, jint blockMs) {
    Channel *c = H(h); return c ? drain_ring_jni(env, c, c->r2a(), c->r2a_cap(), c->efd_r2a, blockMs) : nullptr;
}
static jbyteArray j_pollEvents(JNIEnv *env, jobject, jlong h, jint blockMs) {
    Channel *c = H(h); return c ? drain_ring_jni(env, c, c->a2r(), c->a2r_cap(), c->efd_a2r, blockMs) : nullptr;
}

// Reader: read the focus seqlock snapshot -> [u64 nodeId][u64 monoSeq][node payload], or null.
static jbyteArray j_readFocus(JNIEnv *env, jobject, jlong h) {
    Channel *c = H(h); if (!c) return nullptr;
    uint8_t tmp[8192]; uint64_t nid, mseq;
    int len = focus_read(c->focus(), &nid, &mseq, tmp, sizeof(tmp));
    if (len < 0) return nullptr;
    jbyteArray out = env->NewByteArray(16 + len);
    uint8_t hdr[16];
    std::memcpy(hdr, &nid, 8); std::memcpy(hdr + 8, &mseq, 8);
    env->SetByteArrayRegion(out, 0, 16, (const jbyte *) hdr);
    if (len) env->SetByteArrayRegion(out, 16, len, (const jbyte *) tmp);
    return out;
}

static void j_setWriterAlive(JNIEnv *, jobject, jlong h, jboolean alive) {
    Channel *c = H(h); if (!c) return;
    if (alive) c->hdr()->flags |= AFC_FLAG_WRITER_ALIVE;
    else c->hdr()->flags &= ~AFC_FLAG_WRITER_ALIVE;
}
static void j_setEpoch(JNIEnv *, jobject, jlong h, jlong epoch) { if (H(h)) H(h)->hdr()->writer_epoch = (uint64_t) epoch; }
// Writer: declare whether the current screen is served over the channel; signal the reader to
// re-read coverage promptly (clear => reader falls back to the stock a11y path for this screen).
static void j_setScreenCovered(JNIEnv *, jobject, jlong h, jboolean covered) {
    Channel *c = H(h); if (!c) return;
    if (covered) c->hdr()->flags |= AFC_FLAG_SCREEN_COVERED;
    else c->hdr()->flags &= ~AFC_FLAG_SCREEN_COVERED;
    efd_signal(c->efd_a2r);
}
// Reader: snapshot the header flags (advisory; read each loop to observe coverage changes).
static jint j_readerHeaderFlags(JNIEnv *, jobject, jlong h) { Channel *c = H(h); return c ? (jint) c->hdr()->flags : 0; }
static void j_destroyWriter(JNIEnv *, jobject, jlong h) { destroy(H(h), true); }

static jlong j_openReader(JNIEnv *, jobject, jint rfd, jint ea, jint er, jint rb) {
    return reinterpret_cast<jlong>(open_reader(rfd, ea, er, (uint32_t) rb));
}
static void j_closeReader(JNIEnv *, jobject, jlong h) { destroy(H(h), false); }

static const JNINativeMethod kMethods[] = {
    {"createWriter", "(IIIIJ)J", (void *) j_createWriter},
    {"createTerminalWriter", "(IIIIJ)J", (void *) j_createTerminalWriter},
    {"publishScreen", "(J[II)Z", (void *) j_publishScreen},
    {"readScreen", "(JJ)[I", (void *) j_readScreen},
    {"regionFd", "(J)I", (void *) j_regionFd},
    {"efdA2r", "(J)I", (void *) j_efdA2r},
    {"efdR2a", "(J)I", (void *) j_efdR2a},
    {"regionBytes", "(J)I", (void *) j_regionBytes},
    {"publishFocus", "(JJJ[B)V", (void *) j_publishFocus},
    {"pushEvent", "(JI[B)Z", (void *) j_pushEvent},
    {"sendCommand", "(JI[B)Z", (void *) j_sendCommand},
    {"pollCommands", "(JI)[B", (void *) j_pollCommands},
    {"pollEvents", "(JI)[B", (void *) j_pollEvents},
    {"readFocus", "(J)[B", (void *) j_readFocus},
    {"setWriterAlive", "(JZ)V", (void *) j_setWriterAlive},
    {"setScreenCovered", "(JZ)V", (void *) j_setScreenCovered},
    {"readerHeaderFlags", "(J)I", (void *) j_readerHeaderFlags},
    {"setEpoch", "(JJ)V", (void *) j_setEpoch},
    {"destroyWriter", "(J)V", (void *) j_destroyWriter},
    {"openReader", "(IIII)J", (void *) j_openReader},
    {"closeReader", "(J)V", (void *) j_closeReader},
};

JNIEXPORT jint JNI_OnLoad(JavaVM *vm, void *) {
    JNIEnv *env = nullptr;
    if (vm->GetEnv((void **) &env, JNI_VERSION_1_6) != JNI_OK) return JNI_ERR;
    jclass cls = env->FindClass("eu/appsuite/a11y/afc/ChannelNative");
    if (!cls) return JNI_ERR;
    if (env->RegisterNatives(cls, kMethods, sizeof(kMethods) / sizeof(kMethods[0])) != JNI_OK)
        return JNI_ERR;
    return JNI_VERSION_1_6;
}
