/*
 * afc_ring.h — the PORTABLE lock-free core of the channel: the SPSC ring and the
 * focus seqlock. Deliberately free of any Android dependency (no ASharedMemory, no
 * eventfd, no JNI) so it can be unit-tested on the host with two threads over a plain
 * malloc'd region, and reused verbatim by the talkforward reader. The Android-specific
 * region/fd/eventfd plumbing lives in afc_channel.cpp.
 *
 * All functions operate directly on the ABI structs from afc_chan_abi.h. Memory
 * ordering is explicit (release/acquire) and correct for a single producer + single
 * consumer per ring on ARM and x86.
 */
#ifndef AFC_RING_H
#define AFC_RING_H

#include "afc_chan_abi.h"
#include <atomic>
#include <cstring>

namespace agchan {

constexpr uint32_t kAlign = 8;

inline uint32_t round_up(uint32_t v, uint32_t a) { return (v + a - 1) & ~(a - 1); }

inline std::atomic<uint32_t> *as_atomic(AFC_ATOMIC_U32 *p) {
    return reinterpret_cast<std::atomic<uint32_t> *>(p);
}

/* Per-record consumer callback. */
typedef void (*record_cb)(uint16_t type, const uint8_t *payload, uint32_t len, void *ctx);

/*
 * Producer. Returns false if the record doesn't fit (caller applies the overflow
 * policy). A record is never split across the physical end of data[]: if it would
 * wrap, a PAD filler is written to the end and the record restarts at slot 0.
 */
inline bool ring_push(afc_ring_ctrl_t *ring, uint32_t cap, uint16_t type,
                      const uint8_t *payload, uint32_t len) {
    const uint32_t need = round_up((uint32_t) sizeof(afc_rec_hdr_t) + len, kAlign);
    if (need > cap) return false;

    std::atomic<uint32_t> *head = as_atomic(&ring->head);
    std::atomic<uint32_t> *tail = as_atomic(&ring->tail);

    uint32_t h = head->load(std::memory_order_relaxed);
    uint32_t t = tail->load(std::memory_order_acquire);
    uint32_t used = h - t;

    uint32_t pos = h & (cap - 1);
    uint32_t to_end = cap - pos;
    uint32_t total_need = need;
    bool need_pad = (to_end < need);
    if (need_pad) total_need += to_end;
    if (cap - used < total_need) return false; // would overrun the consumer

    if (need_pad) {
        afc_rec_hdr_t pad{AFC_REC_PAD, 0x1 /*filler*/,
                            to_end - (uint32_t) sizeof(afc_rec_hdr_t)};
        std::memcpy(ring->data + pos, &pad, sizeof(pad));
        h += to_end;
        pos = 0;
    }

    afc_rec_hdr_t rh{type, 0, len};
    std::memcpy(ring->data + pos, &rh, sizeof(rh));
    if (len) std::memcpy(ring->data + pos + sizeof(rh), payload, len);
    uint32_t framed = (uint32_t) sizeof(rh) + len;
    if (need > framed) std::memset(ring->data + pos + framed, 0, need - framed);

    head->store(h + need, std::memory_order_release);
    return true;
}

/* Consumer. Drains every available record, invoking cb for each non-PAD record. */
inline int ring_drain(afc_ring_ctrl_t *ring, uint32_t cap, uint32_t max_record_bytes,
                      record_cb cb, void *ctx) {
    std::atomic<uint32_t> *head = as_atomic(&ring->head);
    std::atomic<uint32_t> *tail = as_atomic(&ring->tail);

    uint32_t t = tail->load(std::memory_order_relaxed);
    uint32_t h = head->load(std::memory_order_acquire);
    int count = 0;
    while (t != h) {
        uint32_t pos = t & (cap - 1);
        afc_rec_hdr_t rh;
        std::memcpy(&rh, ring->data + pos, sizeof(rh));
        uint32_t framed = round_up((uint32_t) sizeof(rh) + rh.len, kAlign);
        // Defend against corrupted / hostile indices written by the other side.
        if (framed == 0 || framed > cap || rh.len > max_record_bytes) break;
        if (!(rh.flags & 0x1) && rh.type != AFC_REC_PAD) {
            cb(rh.type, ring->data + pos + sizeof(rh), rh.len, ctx);
            count++;
        }
        t += framed;
    }
    tail->store(t, std::memory_order_release);
    return count;
}

/* Seqlock writer: odd while writing, even when stable. */
inline void focus_write(afc_focus_block_t *fb, uint64_t node_id, uint64_t mono_seq,
                        const uint8_t *payload, uint32_t len) {
    std::atomic<uint32_t> *seq = as_atomic(&fb->seq);
    if (len > fb->payload_cap) len = fb->payload_cap;
    uint32_t s = seq->load(std::memory_order_relaxed);
    seq->store(s + 1, std::memory_order_relaxed); // -> odd
    std::atomic_thread_fence(std::memory_order_release);
    fb->focus_node_id = node_id;
    fb->monotonic_seq = mono_seq;
    fb->payload_bytes = len;
    if (len) std::memcpy(fb->payload, payload, len);
    std::atomic_thread_fence(std::memory_order_release);
    seq->store(s + 2, std::memory_order_relaxed); // -> even
}

/*
 * Seqlock reader. Returns payload length copied (<= out_cap), or -1 if no stable read
 * within the retry budget (the reader should then fall back to the event ring).
 */
inline int focus_read(afc_focus_block_t *fb, uint64_t *node_id, uint64_t *mono_seq,
                      uint8_t *out, uint32_t out_cap) {
    std::atomic<uint32_t> *seq = as_atomic(&fb->seq);
    for (int attempt = 0; attempt < 16; attempt++) {
        uint32_t s1 = seq->load(std::memory_order_acquire);
        if (s1 & 1u) continue; // writer mid-update
        uint64_t nid = fb->focus_node_id;
        uint64_t mseq = fb->monotonic_seq;
        uint32_t len = fb->payload_bytes;
        if (len > out_cap) len = out_cap;
        if (len) std::memcpy(out, fb->payload, len);
        std::atomic_thread_fence(std::memory_order_acquire);
        uint32_t s2 = seq->load(std::memory_order_relaxed);
        if (s1 == s2) {
            *node_id = nid;
            *mono_seq = mseq;
            return (int) len;
        }
    }
    return -1;
}

} // namespace agchan

#endif // AFC_RING_H
