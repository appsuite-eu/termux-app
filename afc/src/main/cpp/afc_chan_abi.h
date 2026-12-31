/*
 * afc_chan_abi.h — CANONICAL ABI for the the provider ⇄ talkforward shared-memory
 * accessibility channel. This header is the single source of truth for the binary
 * layout of the shared region and is meant to be copied VERBATIM into the
 * talkforward reader when it is built. Do not fork it.
 *
 * Design invariants (must hold across two separately-compiled apps):
 *   - All multi-byte integers are LITTLE-ENDIAN. We assert LE at init and refuse BE.
 *   - Only fixed-width types (uintN_t / intN_t). No pointers, no size_t/long.
 *   - Every cross-process offset is a uint32_t relative to the region base.
 *   - 8-byte struct alignment; the hot atomics live on their own 128-byte line.
 *   - Layout is append-only: new fields go into the trailing `reserved` arrays and
 *     the version is bumped only on a breaking change. Readers skip unknown trailing
 *     bytes using header_bytes / record len.
 *
 * Region map (one contiguous MAP_SHARED mapping; all offsets from base):
 *
 *   +0            afc_chan_header_t        (128 bytes)
 *   focus_off     afc_focus_block_t        (seqlock-protected current focus)
 *   a2r_ring_off  afc_ring_ctrl_t + data   (app  -> reader: events/announcements)
 *   r2a_ring_off  afc_ring_ctrl_t + data   (reader -> app : navigation commands)
 *   screen_off    afc_screen_block_t       (optional: terminal character grid, seqlock)
 *   ... rounded up to a multiple of the runtime page size (4K or 16K).
 */

#ifndef AFC_CHAN_ABI_H
#define AFC_CHAN_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#include <atomic>
#define AFC_ATOMIC_U32 std::atomic<uint32_t>
extern "C" {
#else
#include <stdatomic.h>
#define AFC_ATOMIC_U32 _Atomic uint32_t
#endif

#define AFC_CHAN_MAGIC        0x4147524D4348414EULL /* "AGRMCHAN" little-endian */
#define AFC_CHAN_ABI_VERSION  1u
#define AFC_CACHE_LINE        128u

/* Header flags (bitfield). */
enum {
    AFC_FLAG_WRITER_ALIVE  = 1u << 0,
    AFC_FLAG_SHUTTING_DOWN = 1u << 1,
    AFC_FLAG_RESYNC_NEEDED = 1u << 2, /* a2r ring dropped events; reader should re-read focus + tree */
    AFC_FLAG_SCREEN_COVERED = 1u << 3, /* current screen IS served over the channel; clear => reader must use the stock a11y path */
    AFC_FLAG_HIT_TEST      = 1u << 4, /* the provider resolves screen points (AFC_REC_CMD_HIT_TEST) and moves its own
                                       * focus for touch exploration — also from the hover events the framework replays
                                       * into its window — so the reader must not speak touched nodes from the stock path */
    AFC_FLAG_TERMINAL      = 1u << 5, /* the region carries a screen block: a terminal's character grid */
};

/* AFC_REC_CMD_HIT_TEST flags. */
enum {
    AFC_HIT_NEW_TOUCH = 1u << 0, /* finger just landed: announce the node even if it already has focus */
};

/* Record type tags. app->reader < 1000; reader->app >= 1000. Mirror RecordType.kt. */
enum {
    AFC_REC_PAD           = 0,    /* filler to end-of-buffer; skip (never wraps a record) */
    AFC_REC_NODE          = 1,    /* full SemanticNode payload (see SemanticSerializer) */
    AFC_REC_FOCUS_CHANGED = 2,    /* {u64 node_id, u64 sequence} — full node is in focus block */
    AFC_REC_ANNOUNCE      = 3,    /* {u32 politeness, lpstr text} */
    AFC_REC_TREE_DELTA    = 4,    /* reserved (v1 publishes whole-tree refresh) */
    AFC_REC_AXIS_HINT     = 5,    /* {u32 axes_mask} navigation axes the CURRENT screen offers beyond ELEMENT (bit = 1 << (axis-1));
                                     * re-sent whenever the screen changes and on every reader attach. A reader may expose one
                                     * rotor mode per axis while the provider is foreground. 0 = none. */
    AFC_REC_TERM_STATUS   = 7,    /* {u32 code} AFC_TERM_STATUS_*: outcome of a terminal command */

    AFC_REC_CMD_NAVIGATE  = 1001, /* {u32 axis, i32 direction} */
    AFC_REC_CMD_ACTIVATE  = 1002, /* {u64 node_id, u32 action_id} */
    AFC_REC_CMD_SET_GRAN  = 1003, /* {u32 axis} */
    AFC_REC_CMD_CUSTOM    = 1004, /* {u32 code, u64 arg} */
    AFC_REC_CMD_PING      = 1005, /* empty */
    AFC_REC_CMD_HIT_TEST  = 1006, /* {i32 x, i32 y, u32 flags} x/y in screen pixels; flags: AFC_HIT_* */

    /* Terminal providers only (AFC_FLAG_TERMINAL). Lines are ABSOLUTE line numbers, see afc_screen_block. */
    AFC_REC_CMD_TERM_TEXT  = 1010, /* {utf8[]} typed text, sent to the program as is (control characters included) */
    AFC_REC_CMD_TERM_KEY   = 1011, /* {i32 android_keycode, u32 AFC_TERM_MOD_*} the provider encodes the key */
    AFC_REC_CMD_TERM_VIEW  = 1012, /* {i64 top_line, u32 live} rows to export; live=1 follows the screen again */
    AFC_REC_CMD_TERM_ROUTE = 1013, /* {i64 line, i32 col} bring the program's cursor to a cell */
    AFC_REC_CMD_TERM_PASTE = 1014, /* {utf8[]} paste (bracketed if the program asks); empty = provider's clipboard */
};

/* AFC_REC_CMD_TERM_KEY modifiers. */
enum { AFC_TERM_MOD_SHIFT = 1u << 0, AFC_TERM_MOD_CTRL = 1u << 1, AFC_TERM_MOD_ALT = 1u << 2 };

/* AFC_REC_TERM_STATUS codes. */
enum { AFC_TERM_STATUS_ROUTE_FAILED = 1 };

/* Navigation axes. Mirror Axis.kt (wire values). */
enum {
    AFC_AXIS_MESSAGE = 1, AFC_AXIS_DATE = 2, AFC_AXIS_SENDER = 3,
    AFC_AXIS_UNREAD = 4, AFC_AXIS_MENTION = 5, AFC_AXIS_MEDIA = 6, AFC_AXIS_LINK = 7,
};

/*
 * Header. Exactly 128 bytes (one cache line). Written once at creation; `flags` is
 * the only field mutated at runtime (relaxed ok — it is advisory).
 */
typedef struct afc_chan_header {
    uint64_t magic;              /* AFC_CHAN_MAGIC */
    uint32_t abi_version;        /* AFC_CHAN_ABI_VERSION */
    uint32_t header_bytes;       /* sizeof(afc_chan_header_t); reader skips unknown tail */
    uint32_t region_bytes;       /* total mapped size, page-rounded */
    uint32_t flags;              /* AFC_FLAG_* */

    uint32_t focus_off;          /* offset of afc_focus_block_t */
    uint32_t focus_bytes;
    uint32_t a2r_ring_off;       /* offset of app->reader afc_ring_ctrl_t */
    uint32_t a2r_ring_bytes;     /* size of its data[] region, power of two */
    uint32_t r2a_ring_off;       /* offset of reader->app afc_ring_ctrl_t */
    uint32_t r2a_ring_bytes;     /* size of its data[] region, power of two */

    uint32_t max_record_bytes;   /* hard cap on a single record's total framed size */
    uint32_t reserved0;          /* explicit pad so writer_boot_id is 8-byte aligned */
    uint64_t writer_boot_id;     /* random per process start; reader detects a restart */
    uint64_t writer_epoch;       /* bumped on each (re)handshake; stale readers invalidated */

    uint32_t screen_off;         /* offset of afc_screen_block_t; 0 = none (not a terminal) */
    uint32_t screen_bytes;       /* its total size */

    uint8_t  reserved[48];       /* future fields appended here (zero-filled) */
} afc_chan_header_t;

/*
 * Current-focus snapshot, protected by a seqlock so a late reader gets the current
 * focus without replaying the event ring. `seq` is even when stable, odd while the
 * writer is mid-update. Reader: read seq (acquire); if odd, retry; copy payload;
 * acquire fence; re-read seq; if changed, retry. The payload is one AFC_REC_NODE.
 */
typedef struct afc_focus_block {
    AFC_ATOMIC_U32 seq;        /* even=stable, odd=writing */
    uint8_t  _pad_seq[AFC_CACHE_LINE - sizeof(AFC_ATOMIC_U32)]; /* own line */

    uint64_t focus_node_id;      /* 0 = no focus */
    uint64_t monotonic_seq;      /* increments each focus change; reader dedupes */
    uint32_t payload_bytes;      /* used bytes in payload[] */
    uint32_t payload_cap;        /* capacity of payload[] */
    uint8_t  payload[];          /* one serialized AFC_REC_NODE */
} afc_focus_block_t;

/*
 * Terminal character grid, protected by its own seqlock (same protocol as the focus block).
 *
 * Lines are numbered ABSOLUTELY: the line at the top of the live screen is `live_top`, which grows by
 * one each time a line scrolls into the history, so a line keeps its number while output flows. The
 * exported rows start at `view_top`, equal to `live_top` unless the reader asked for older lines
 * (AFC_REC_CMD_TERM_VIEW); lines [live_top - history, live_top + rows) can be asked for. Numbers are
 * only comparable under the same `layout_id`: it changes when the terminal is resized (lines are
 * wrapped anew), another session is shown, or the alternate screen is entered or left.
 */
enum { /* afc_screen_block.flags */
    AFC_SCREEN_CURSOR_VISIBLE = 1u << 0,
    AFC_SCREEN_ALTERNATE      = 1u << 1, /* full-screen program: no history */
    AFC_SCREEN_MOUSE          = 1u << 2, /* the program listens to the mouse */
};
enum { /* afc_cell.attr, low 16 bits; fg colour index in bits 16-23, bg in bits 24-31 */
    AFC_CELL_BOLD = 1u << 0, AFC_CELL_ITALIC = 1u << 1, AFC_CELL_UNDERLINE = 1u << 2,
    AFC_CELL_BLINK = 1u << 3, AFC_CELL_INVERSE = 1u << 4, AFC_CELL_INVISIBLE = 1u << 5,
    AFC_CELL_STRIKE = 1u << 6, AFC_CELL_DIM = 1u << 7,
    AFC_CELL_FG_DEFAULT = 1u << 8, AFC_CELL_BG_DEFAULT = 1u << 9,
    AFC_CELL_WIDE_TAIL = 1u << 10, /* second column of a double-width character; codepoint 0 */
    AFC_CELL_WRAPPED = 1u << 11,   /* set on a row's LAST cell: the next row continues the same line */
};
typedef struct afc_cell {
    uint32_t codepoint;          /* Unicode, ' ' when blank */
    uint32_t attr;               /* AFC_CELL_* | fg << 16 | bg << 24 (xterm 256-colour indices) */
} afc_cell_t;

typedef struct afc_screen_block {
    AFC_ATOMIC_U32 seq;          /* even=stable, odd=writing */
    uint8_t  _pad_seq[AFC_CACHE_LINE - sizeof(AFC_ATOMIC_U32)];

    uint64_t sequence;           /* increments at each publication */
    uint32_t rows, cols;
    int32_t  cursor_row, cursor_col; /* in the LIVE screen, 0-based, whatever the exported rows */
    uint32_t flags;              /* AFC_SCREEN_* */
    uint32_t layout_id;
    int64_t  live_top;
    int64_t  view_top;
    uint32_t history;            /* lines available above live_top */
    uint32_t cell_cap;           /* capacity of cells[]; constant */
    uint8_t  reserved[8];
    afc_cell_t cells[];          /* rows * cols, row by row */
} afc_screen_block_t;

/*
 * Single-producer / single-consumer ring. Free-running uint32 counters; a slot is
 * `index & (cap-1)` (cap is a power of two). used = head - tail (mod 2^32) so full
 * and empty are unambiguous. head is producer-owned, tail consumer-owned; each on its
 * own cache line. A record is never split across the physical end of data[]: if it
 * would wrap, the producer writes an AFC_REC_PAD filler to the end and restarts at 0.
 *
 * Record framing (afc_rec_hdr_t immediately followed by `len` payload bytes, the
 * whole thing padded up to an 8-byte boundary):
 */
typedef struct afc_rec_hdr {
    uint16_t type;               /* AFC_REC_* */
    uint16_t flags;              /* bit0 = filler/skip */
    uint32_t len;                /* payload bytes (excl. this 8-byte header) */
} afc_rec_hdr_t;

typedef struct afc_ring_ctrl {
    AFC_ATOMIC_U32 head;       /* producer-owned */
    uint8_t  _pad_head[AFC_CACHE_LINE - sizeof(AFC_ATOMIC_U32)];

    AFC_ATOMIC_U32 tail;       /* consumer-owned */
    AFC_ATOMIC_U32 dropped;    /* producer increments when it drops (a2r overflow) */
    uint8_t  _pad_tail[AFC_CACHE_LINE - 2 * sizeof(AFC_ATOMIC_U32)];

    uint8_t  data[];             /* `cap` bytes; cap = a2r_ring_bytes / r2a_ring_bytes */
} afc_ring_ctrl_t;

#ifdef __cplusplus
/* Compile-time guarantees that the layout matches the documented ABI. */
static_assert(sizeof(afc_chan_header_t) == 128, "the provider header must be 128 bytes");
static_assert(sizeof(afc_rec_hdr_t) == 8, "record header must be 8 bytes");
static_assert(offsetof(afc_chan_header, screen_off) == 72, "screen_off is the first appended field");
static_assert(sizeof(afc_cell_t) == 8, "a cell is 8 bytes");
static_assert(offsetof(afc_screen_block, sequence) == AFC_CACHE_LINE, "screen metadata on 2nd line");
static_assert(offsetof(afc_screen_block, cells) == AFC_CACHE_LINE + 64, "64 bytes of screen metadata");
static_assert(offsetof(afc_ring_ctrl, head) == 0, "ring head at 0");
static_assert(offsetof(afc_ring_ctrl, tail) == AFC_CACHE_LINE, "ring tail on 2nd line");
#endif

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* AFC_CHAN_ABI_H */
