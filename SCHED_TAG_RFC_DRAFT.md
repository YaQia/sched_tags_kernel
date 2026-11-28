# sched_tag: RFC scaffold

> Status: scaffold. Only §2 is drafted. Everything else is a prompt for
> the author, not RFC text.
>
> Target lists: LKML, linux-api, sched-ext; linux-mm for the memory tag.
> This is an RFC, not a merge request. The UAPI is intentionally unstable.
>
> Do not submit this file as-is.

---

## Format notes (not part of the RFC)

Calibration against real postings:

- `[RFC PATCH 0/5] sched: Userspace Hinting for Task Placement` (AMD, 2022)
  ~120 lines of prose + result tables. Sections: Motivation, Design, API,
  Results, Limitations, Future Work. No exhaustive pre-emptive defence.
- `[PATCH 00/17] sched: EEVDF using latency-nice` ~80 lines + 3 tables.
  Mostly "what changed" and results; design lives in the patches.
- `[Patch v4 00/22] sched/cache: Cache aware scheduling` ~60 lines + tables.
  Motivation is two paragraphs; alternative grouping is deferred to a
  follow-on series.
- `[PATCHSET v7] sched: Implement BPF extensible scheduler class` ~1000
  lines. This is the exception: a new sched_class needs a full rationale.
  A per-task hint ABI does not.

Rules of thumb:

- Cover letter: what / why / how / results / limitations / patch list,
  ~50-120 lines of prose. Tables do not count.
- Long design rationale goes to `Documentation/` or the patch changelogs,
  not the cover letter.
- Cite prior art; do not re-argue it at length.
- Answer "why not X" in one short section, not nine.
- Reviewers will ask the hard questions anyway. Leave them something to
  ask.

---

## 0. Cover letter (0/N)

- [ ] Subject: `[RFC PATCH 0/N] sched: per-thread scheduling hints`
- [ ] One paragraph: what is proposed, for whom, why now.
- [ ] Problem: what the scheduler cannot see today (2-3 sentences).
- [ ] Proposal: per-thread slot, advisory tags, sampling, no correctness
      dependency.
- [ ] Prototype status: `scx_labeled`, one line of numbers.
- [ ] Non-goals: no hard guarantees, no affinity replacement, no new
      scheduler class.
- [ ] Open questions for reviewers (2-4, concrete).
- [ ] Patch list + diffstat.
- [ ] RFC status: not for merge.

Target: 40-60 lines before the patch list.

### 0.1 Patch split

- [ ] `1/N` UAPI: `include/uapi/linux/sched_hint.h` + documentation.
- [ ] `2/N` slot infrastructure: mm mapping, prctl, fork/exec/exit.
- [ ] `3/N` sampling hooks and per-task state.
- [ ] `4/N` sched_ext exposure (if the first version is scx-only).
- [ ] `5/N` selftests and tools.
- [ ] `6/N` documentation.
- [ ] `scx_labeled` and `libsched_tag` as separate projects, not part of
      the kernel series.

---

## 1. Motivation

- [ ] Target workload class, with two or three concrete examples.
- [ ] What the scheduler knows today and what it misses.
- [ ] What users do today: affinity, cpuset, uclamp, nice, NUMA policy,
      resctrl, custom scx scheduler.
- [ ] Cost of those workarounds, ideally measured.
- [ ] The minimum extra information the kernel would need.
- [ ] Requirements: advisory, cheap, per-thread, no correctness
      dependency, composable.

Target: 30-50 lines. Numbers beat adjectives.

---

## 2. Why not `sched_setaffinity()`?

`sched_setaffinity()` is a hard eligibility constraint: it says which CPUs
a task may run on. A tag is an advisory statement about what the task is
doing and what it shares; the scheduler may use it or ignore it. They are
not substitutes.

Affinity is the right tool when the CPU set is known and stable:
long-running services, hard isolation, cpusets, administrative policy.
This proposal does not replace it.

Affinity is the wrong tool when placement depends on information the
application does not have, or changes faster than a syscall:

- **Soft placement.** A hard mask makes the task wait when the ideal CPUs
  are busy. Widening the mask to allow spill discards the preference, and
  the scheduler can no longer tell "preferred" from "allowed".
- **Shared identity.** "These tasks use object X" is not a CPU set. Each
  task needs a mask, a userspace coordinator must keep the masks
  consistent, and the scheduler still does not know the tasks belong
  together or which CPU should be the anchor.
- **Phase changes.** A thread can alternate between compute, a shared
  scan, and a handoff on a sub-millisecond scale. A syscall, rq lock and
  possible migration at every boundary is not viable; a tag write is a
  store sampled at existing hooks.
- **Direction.** READ_MOSTLY and WRITE_HEAVY may allow the same CPUs but
  want different placement. Affinity cannot express the difference.
- **Topology-independent intent.** The application knows what it shares,
  not which LLC is free. Affinity pushes a topology decision into
  userspace where it goes stale; a tag lets the scheduler apply live
  topology and load.

An oracle userspace policy can approximate parts of this by setting masks
on the workload's behalf. That is the baseline this proposal must beat,
and §8.5 measures it. The claim is not that userspace cannot do it, but
that a library should not have to become a scheduler, and that placement
should follow phase and load without a syscall.

The design is falsified if, on representative workloads:

- oracle affinity matches the tag with less complexity;
- the phases that matter are too short to sample;
- the ABI and lifetime cost exceeds the measured benefit;
- the only win is a microbenchmark that `taskset` reproduces.

The last point matters: the current SMT result proves the scheduler path
works, not that the ABI is necessary.

---

## 3. Design

- [ ] Per-thread slot: kernel-owned page, mm special mapping, prctl
      registration.
- [ ] Tags: state byte + optional 64-bit magic.
- [ ] Sampling at existing hooks; missed samples are allowed.
- [ ] Advisory semantics; no correctness dependency.
- [ ] Scheduler use: per-task preferred mask, DSQ-scope fallback.
- [ ] Userspace API: enter/leave tokens, `add_*`, `set/get`.
- [ ] What is intentionally not in the ABI.

Target: 40-60 lines.

---

## 4. Tag semantics

One short subsection per tag (3-6 lines each): what it means, what the
scheduler may do, what it must not assume.

- [ ] `compute_dense`: resource mask, SMT pairing.
- [ ] `memory_dense`: LOCAL vs GLOBAL, READ_MOSTLY vs WRITE_HEAVY,
      exact-set identity, sampling limits.
- [ ] `atomic_dense`: exact set identity, co-location, no partial overlap.
- [ ] `unshared`: held/waiting semantics, lock identity; not a second
      atomic tag.
- [ ] `dep_role`: producer/consumer/BOTH, direction, one edge at a time.
- [ ] `GLOBAL` bit and scope: append-only values, local/global exclusion.
- [ ] Key derivation: pointer vs static identity, per-process salt, why
      the scheduler never sees raw VAs, hash stability policy.
- [ ] Nesting: tokens, innermost object only, no multi-object graph.

---

## 5. Implementation

- [ ] Slot allocator and mm special mapping: pages, segments, reuse,
      `VM_DONTCOPY`, fault handler.
- [ ] `prctl(PR_SET_SCHED_HINT)`: registration, back-filled pointer,
      failure modes.
- [ ] fork/exec/exit: inheritance, COW, slot release, mm teardown.
- [ ] Page lifetime edge cases: mremap, exec, coredump, GUP, pinning,
      migration.
- [ ] Sampling points: select_cpu / enqueue / dispatch / runnable.
- [ ] sched_ext kfuncs and BTF exposure.
- [ ] Hotplug and CPU offline.
- [ ] Locking and RCU: what is read in the hot path, what may tear.
- [ ] Overhead: registration, per-hook cycles, task-storage growth.

---

## 6. UAPI

- [ ] `struct sched_hint` layout: offsets, 64-byte alignment, reserved
      bytes, growth.
- [ ] Versioning: `SCHED_HINT_VERSION`, when to bump, compatibility.
- [ ] Enum values: append-only, GLOBAL bits, role bits.
- [ ] prctl numbers.
- [ ] Man page and UAPI comments.
- [ ] Old kernel / old userspace behaviour and feature probing.

---

## 7. Lifetime, security and trust

- [ ] Hints are advisory: cannot violate affinity, cpuset, cgroup.
- [ ] DoS and fairness: churn, map exhaustion, leader thrash, tag spam.
- [ ] Side channels: hashed keys, no raw VAs, cross-process identity.
- [ ] Permissions and quota: who may register a slot.
- [ ] Containment: scheduler never uses a CPU outside `p->cpus_ptr`.
- [ ] Memory safety: fault handler, slot reuse, UAF.

---

## 8. Evaluation

- [ ] Prototype: `scx_labeled`, cpu/node DSQ model, per-task mask,
      DSQ-scope fallback.
- [ ] Microbenchmarks: shared-memory write/read, exact set, handoff, SMT
      pairing, oversubscription.
- [ ] Real workloads: pick two or three, not ten.
- [ ] Overhead: registration, sampling, cycles per hook.
- [ ] Oracle / naive / tagged affinity comparison:
      - tagged: semantics only;
      - oracle affinity: ideal CPU set;
      - naive affinity: broad node/LLC mask.
- [ ] Report throughput and tail latency; include cases where oracle
      affinity wins.
- [ ] Falsification thresholds, cross-referenced with §2.

This section carries the ABI argument. It should be the longest part of
the cover letter after the patch list.

---

## 9. Alternatives

- [ ] Affinity / cpuset (link §2).
- [ ] `sched_setattr`, nice, uclamp.
- [ ] NUMA balancing / autonuma.
- [ ] rseq extension.
- [ ] perf/PEBS/IBS profiling.
- [ ] Userspace-only sched_ext scheduler.
- [ ] Smaller UAPI variants: one tag, one magic, per-mm, BPF map.
- [ ] Do nothing / library-only.

One paragraph each. Say where the alternative wins.

---

## 10. Open questions and upstreaming

- [ ] sched_ext first, then core hooks/UAPI.
- [ ] Is a new UAPI justified without in-tree users?
- [ ] Hash semantics: stable algorithm, cross-process agreement,
      versioning.
- [ ] Channel choice: per-thread page vs rseq vs BPF map vs setattr.
- [ ] Which tag ships first; do not propose six at once.
- [ ] Reviewers and lists.
- [ ] Roadmap.

---

## 11. References

- [ ] rseq, sched_setattr, uclamp, NUMA balancing, resctrl/CAT.
- [ ] sched_ext and the scx scheduler collection.
- [ ] Userspace hinting prior art (AMD RFC, ghOSt, ghOSt/BPF work).
- [ ] Per-thread kernel/user shared page prior art.
- [ ] Isolation and hint-adversarial literature.

---

## Appendix A: reviewer checklist (not RFC text)

- [ ] Why is affinity/cpuset not enough?
- [ ] Who is the user? Real workload data?
- [ ] Is the UAPI stable? Hash semantics? Versioning?
- [ ] fork/exec/COW/mremap/page lifetime?
- [ ] Can an untrusted task DoS the scheduler?
- [ ] Does it violate cpuset/cgroup/affinity?
- [ ] What if a hint is wrong, stale, or adversarial?
- [ ] Why a per-thread page instead of rseq/BPF/setattr?
- [ ] Must every scheduler implement every tag?
- [ ] Fallback on old kernels/userspace?
- [ ] Prototype in-tree or out-of-tree?
- [ ] What would make you abandon the design?

## Appendix B: claim / evidence matrix (fill in later)

| Claim | Evidence | Status |
|---|---|---|
| Hints observe dynamic phases | | TODO |
| Tagged approaches oracle affinity | | TODO |
| Tagged beats naive affinity | | TODO |
| Overhead is acceptable | | TODO |
| Cross-process sharing works | | TODO |
| Oversubscription spills safely | | TODO |
| No correctness/security regression | | TODO |
