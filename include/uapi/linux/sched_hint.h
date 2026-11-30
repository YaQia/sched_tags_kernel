/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_SCHED_HINT_H
#define _UAPI_LINUX_SCHED_HINT_H

/*
 * struct sched_hint - per-thread scheduling hint descriptor.
 *
 * This is the single source of truth for the sched_hint ABI. It is shared,
 * via `make headers_install`, with:
 *   - the kernel      (include/linux/sched/hint.h wraps this + prctl proto)
 *   - userspace       (#include <linux/sched_hint.h>)
 *   - BPF schedulers  (through BTF / vmlinux.h; do NOT include this header)
 *
 * One instance lives per THREAD, in a slot of a kernel-owned page mapped
 * into the process. Each thread calls prctl(PR_SET_SCHED_HINT, &ptr, 0, 0, 0)
 * once; the kernel registers it, back-fills ptr with its slot address, and
 * reads it lazily at scheduling hooks. Every write is a plain store -- non-zero
 * state byte = active.
 *
 * Hints are sampled at scheduling hooks. A hint is only observed if it is
 * active at a hook. Short userspace-only regions may never be observed.
 * Hints are advisory and must not be used for correctness.
 *
 * ABI is NOT yet stable (prototype phase): the layout may change, but when it
 * does it changes HERE, in one place. Bump SCHED_HINT_VERSION on any change;
 * the kernel stamps magic/version into each slot when handing it out.
 *
 * Tags fall into two classes:
 *   - hardware resource : compute_dense, memory_dense, atomic_dense
 *   - software contract : unshared, handoff
 *
 * Some tags carry an opaque 64-bit magic key. Its encoding and comparison
 * rule are tag-specific; see the tag definitions below. Do not assume a
 * common meaning across tags.
 *
 * Nesting is handled by userspace save/restore tokens; the scheduler only
 * sees the innermost current object.
 */

#include <linux/types.h>

/*
 * We use enums here so the constants are exported into BTF (vmlinux.h) for
 * BPF schedulers, and shared symbolically with userspace.
 */
enum sched_hint_metadata {
	SCHED_HINT_MAGIC = 0x48494E54U, /* "HINT" in ASCII */
	SCHED_HINT_VERSION = 1,
};

/*
 * ===== hardware resource class =====
 */

/*
 * Which kind of CPU compute this region leans on.
 * The mask granularity exists for SMT pairing: two tasks whose compute masks do
 * not overlap make good sibling threads (e.g. SIMD-heavy paired with
 * branch-heavy), since they press on different execution units.
 */
enum sched_hint_compute_dense {
	SCHED_HINT_COMPUTE_NONE = 0,
	SCHED_HINT_COMPUTE_INT = (1U << 0),   /* integer ALU */
	SCHED_HINT_COMPUTE_FLOAT = (1U << 1), /* floating point */
	SCHED_HINT_COMPUTE_SIMD = (1U << 2),  /* vector / SIMD */
	SCHED_HINT_COMPUTE_CTRL = (1U << 3),  /* branch / control flow */
};

/*
 * How this memory-dense region is shared. Non-zero state means the thread is
 * currently in a memory-dense phase.
 *
 * READ_MOSTLY : writes are negligible, so copies may be spread across LLCs
 *               to let readers proceed in parallel.
 * WRITE_HEAVY : writes are frequent enough that cache coherence is the
 *               bottleneck. Keep such tasks within one LLC, preferring
 *               same-core / SMT siblings before falling back to separate
 *               cores in the same LLC.
 * GLOBAL      : memory_magic is a cross-process object identity. Without it,
 *               memory_magic is a process-local set hash.
 */
enum sched_hint_memory_dense {
	SCHED_HINT_MEMORY_NONE = 0,
	SCHED_HINT_MEMORY_READ_MOSTLY = (1U << 0),
	SCHED_HINT_MEMORY_WRITE_HEAVY = (1U << 1),
	SCHED_HINT_MEMORY_GLOBAL = (1U << 2),
};

/*
 * atomic_dense is active when this thread operates on an atomic-variable set.
 * atomic_magic is the exact 64-bit identity of that set: two tasks are
 * co-scheduled only when their sets are exactly the same.
 *
 * Exact-set matching keeps both the decision and the lookup predictable. A
 * partial overlap (A: {x}, B: {x,y}) has no guaranteed win: moving B away from
 * a core that is already good for y can cost more than sharing x gains, and
 * without knowing the rest of the workload the right placement is unknowable.
 * The scheduler therefore acts only on exact set equality and leaves partial
 * overlap to the normal scheduler; exact keys also keep the per-set lookup
 * O(1) instead of scanning every task that carries an atomic tag.
 *
 * SCHED_HINT_ATOMIC_GLOBAL marks atomic_magic as a cross-process identity.
 */
enum sched_hint_atomic_dense {
	SCHED_HINT_ATOMIC_NONE = 0,
	SCHED_HINT_ATOMIC_DENSE = (1U << 0),
	SCHED_HINT_ATOMIC_GLOBAL = (1U << 1), /* cross-process set identity */
};

/*
 * ===== software contract class =====
 */

/*
 * unshared is active while this thread waits on or holds one exclusive
 * resource. unshared_magic is the exact key of that one lock.
 * SCHED_HINT_UNSHARED_GLOBAL marks unshared_magic as a cross-process identity.
 */
enum sched_hint_unshared {
	SCHED_HINT_UNSHARED_NONE = 0,
	SCHED_HINT_UNSHARED_HELD = (1U << 0),
	SCHED_HINT_UNSHARED_GLOBAL = (1U << 1), /* cross-process lock identity */
};

/*
 * handoff -- this thread is in a synchronous handoff with a peer through the
 * object identified by handoff_magic (pipe, queue, socket, channel, ring
 * buffer, futex, eventfd, ...). Both sides use the same magic; the wakeup
 * event identifies the waker and the wakee. A peer blocked on the same magic
 * is sufficient evidence of a handoff.
 *
 * When one side is blocked, the scheduler may keep the pair on the same CPU,
 * similar to a WF_SYNC wakeup, to avoid cross-CPU wakeup latency and keep the
 * handoff object cache-hot.
 *
 * SCHED_HINT_HANDOFF_GLOBAL marks handoff_magic as a cross-process identity.
 */
enum sched_hint_handoff {
	SCHED_HINT_HANDOFF_NONE = 0,
	SCHED_HINT_HANDOFF_ACTIVE = (1U << 0),
	SCHED_HINT_HANDOFF_GLOBAL = (1U << 1), /* cross-process identity */
};

/*
 * struct sched_hint (64 bytes total)
 *
 *   [0..3]    magic          SCHED_HINT_MAGIC
 *   [4..7]    version        SCHED_HINT_VERSION (stamped at slot delivery)
 *
 *   State bytes, grouped by class (non-zero = active; each is a bitmask):
 *     hardware resource
 *   [8]       compute_dense  SCHED_HINT_COMPUTE_xxx
 *   [9]       memory_dense   SCHED_HINT_MEMORY_xxx
 *   [10]      atomic_dense   SCHED_HINT_ATOMIC_xxx
 *     software contract
 *   [11]      unshared       SCHED_HINT_UNSHARED_xxx
 *   [12]      handoff        SCHED_HINT_HANDOFF_xxx
 *   [13..15]  reserved       (alignment padding; free for future state bytes)
 *
 *   The SCHED_HINT_*_GLOBAL bit in a state byte marks its magic as a
 *   cross-process identity; without it, the magic is process-local.
 *
 *   Magic words, mirroring the state-byte order:
 *   [16..23]  atomic_magic   exact identity of the current atomic-variable set
 *   [24..31]  unshared_magic exact key of the current lock
 *   [32..39]  handoff_magic  exact key of the current handoff object
 *   [40..47]  memory_magic   exact memory identity or local set hash
 *
 *   Exact-key derivation is a userspace contract:
 *     pointer identity : key = hash64(ptr ^ per-process salt)
 *     static identity  : key = hash64(id)
 *   Pointer keys are only meaningful inside one process; use static ids for
 *   cross-process objects. The scheduler only sees the hashed key, never a
 *   raw virtual address.
 *
 *   [48..63]  reserved       all further growth carves from here
 */
struct sched_hint {
	/* header (8 bytes) */
	__u32 magic;
	__u32 version;

	/* state bytes (8 bytes), grouped by class */
	__u8 compute_dense; /* SCHED_HINT_COMPUTE_xxx */
	__u8 memory_dense; /* SCHED_HINT_MEMORY_xxx */
	__u8 atomic_dense; /* SCHED_HINT_ATOMIC_xxx */
	__u8 unshared;     /* SCHED_HINT_UNSHARED_xxx */
	__u8 handoff;      /* SCHED_HINT_HANDOFF_xxx */
	__u8 reserved[3];

	/* magic words (32 bytes), mirroring state-byte order */
	__u64 atomic_magic;
	__u64 unshared_magic;
	__u64 handoff_magic;
	__u64 memory_magic;

	/* reserved for future tags (16 bytes) */
	__u8 reserved2[16];
} __attribute__((aligned(64)));

#endif /* _UAPI_LINUX_SCHED_HINT_H */
