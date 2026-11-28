# SCHED_HINT 重构 TODO

> 重置日期：2026-11-24
> 目标：先把 `memory_dense` 的 exact-key 方案在 kernel / userspace / scx_labeled 里落地。
> 原则：一步一步来，每一步都能独立编译、测试、提交；不引入 MinHash、lane map、thread-group 遍历。

---

## 0. 当前设计基线

### 0.1 memory_dense 状态

`memory_dense` 是 bitmask：

```c
SCHED_MEMORY_NONE
SCHED_MEMORY_READ_MOSTLY
SCHED_MEMORY_WRITE_HEAVY
SCHED_MEMORY_GLOBAL
```

- 任意一侧是 `WRITE_HEAVY`，就按写密集处理。
- v1 不做跨 LLC 的只读分散。

### 0.2 magic 与 scope 分离

magic 保持完整 64-bit，不再用最高位编码 scope。

scope 由每个 magic tag 的 state byte 表达：

```c
SCHED_MEMORY_GLOBAL
SCHED_ATOMIC_GLOBAL
SCHED_UNSHARED_GLOBAL
SCHED_DEP_GLOBAL
```

以 memory 为例：

```c
SCHED_MEMORY_NONE        = 0
SCHED_MEMORY_READ_MOSTLY = 1U << 0
SCHED_MEMORY_WRITE_HEAVY = 1U << 1
SCHED_MEMORY_GLOBAL      = 1U << 2
```

- local：`READ_MOSTLY` 或 `WRITE_HEAVY`；
- global：再加 `SCHED_MEMORY_GLOBAL`；
- `dep_role` 的 role bits 和 `SCHED_DEP_GLOBAL` 互不重叠；
- scheduler 在读 hint 时把 scope 保存到 `task_ctx`，和 magic 分开。

### 0.3 local magic

- exact set hash，不再用 MinHash/Jaccard：
  ```c
  magic ^= hash64((addr >> 12) ^ process_salt);
  ```
- 完整 64-bit；
- 只有集合完全相同才匹配；
- 每个页在一个 region 内只能 add 一次，重复项会 XOR 抵消；
- v1 只做 exact match，不做部分重叠。

### 0.4 global magic

- 先由用户/库直接传入完整 64-bit gid；
- memory global 要求同一个 inode 的共享对象；
- 后续再改成内核 prctl 从共享内核对象生成 gid；
- `0` 继续保留为“无 magic”。

### 0.5 leader / refcount

- global：`key = memory_magic`；
- local：`key = { mm, memory_magic }`；
- `task_ctx` 保存 `(scope, memory_magic, mm)`；
- `runnable` 注册，`quiescent` 按保存的 scope/key 释放；
- leader 在 `runnable` 写 provisional CPU，必要时可修正。

### 0.6 放置与负载均衡模型

采用 `scx_flash` 的两级 DSQ 契约；tag 负责给出 preferred CPU / ideal mask：

```text
preferred CPU（tag 偏好，可以是忙的）
  compose: tag_cpumask = p->cpus_ptr
           ∩ compute half
           ∩ memory ideal
           ∩ atomic core/SMT
  if empty -> 冲突：清 mask，按普通任务走
  else     -> 在 mask 内选 idle -> not-busy -> 任意 anchor

队列决策（统一）:
  target_cpu = preferred >= 0 ? preferred : prev_cpu
  target_node = cpu_node(target_cpu)
  idle          -> direct dispatch
  !is_cpu_busy  -> cpu_to_dsq(preferred)
  busy          -> node_to_dsq(target_node)

node DSQ 消费:
  扫描第一个满足 p->cpus_ptr 且（无 tag mask 或命中 tag_cpumask）的任务
  找不到 -> move_to_local() 兜底
```

- `tag_cpumask` 表达 **ideal CPU 集合**；acceptable 层由 DSQ scope 承担：
  - 当前 `node_to_dsq`：acceptable ≈ node；
  - 后续换成 LLC DSQ 后：acceptable = LLC。
- priority 只有 cpu DSQ → node DSQ 两级。
- 任务 affinity 不变；`ops.set_cpumask` 只用于刷新调度器缓存的 domain。
- `WRITE_HEAVY`：ideal = leader core/SMT；`READ_MOSTLY`：ideal = 同 LLC 不同物理核；
  v1 不让 READ_MOSTLY 主动跨 LLC。

---

## 1. 阶段 A：Kernel ABI 收敛（已完成 2026-11-24）

- [x] `struct sched_hint` 用单个 `__u64 memory_magic` 替换
      `local_memory_magic` + `global_memory_magic`。
- [x] `memory_magic` 保持完整 64-bit；scope 由 `memory_dense` 的
      `SCHED_MEMORY_GLOBAL` 位表达。
- [x] 为所有带 magic 的 tag 定义 append-only 的 GLOBAL 位：
      `SCHED_ATOMIC_GLOBAL` / `SCHED_UNSHARED_GLOBAL` /
      `SCHED_DEP_GLOBAL` / `SCHED_MEMORY_GLOBAL`。
- [x] state byte 按 bitmask 使用；`dep_role` 的 role bits 和
      `SCHED_DEP_GLOBAL` 保持不相交。
- [x] 更新 `include/uapi/linux/sched_hint.h`：
  - [x] struct 布局和 offset 注释；
  - [x] memory magic 的 local/global 语义；
  - [x] 不在顶部展开 tag-specific 编码细节。
- [x] `kernel/sched/hint.c`：
  - [x] static_assert 更新；
  - [x] BTF 引用无需额外修改。
- [x] `kernel/sched/ext.c` 的 clear 起点仍然覆盖新字段（无需改动）。
- [x] 同步 `usr/include/linux/sched_hint.h`。
- [x] 编译 `kernel/sched/hint.o`。

验收：

- [x] `sizeof(struct sched_hint) == 64`；
- [x] 旧字段 offset 不变，新字段 offset 明确；
- [x] `SCHED_HINT_VERSION` 暂保持 1，不 bump。

结果：

```text
[40..47]  memory_magic
[48..63]  reserved
```

---

## 2. 阶段 B：Userspace memory API（local exact + direct global id）（已完成 2026-11-24）

### 2.1 local

- [x] 删除 4-lane MinHash helper。
- [x] `struct sched_tag_memory` 简化为：
  ```c
  struct sched_tag_memory {
      uint64_t magic;
      uint8_t  state;
  };
  ```
- [x] 新增：
  ```c
  struct sched_tag_memory
  sched_tag_enter_memory(uint8_t state);

  void sched_tag_add_memory(const void *addr);
  void sched_tag_add_memory_id(uint64_t id);
  void sched_tag_leave_memory(struct sched_tag_memory *t);
  ```
- [x] `add_memory()` 使用 `addr >> 12` + process salt，XOR 到 magic。
- [x] `state == NONE` 时清 magic。
- [x] global region 里 `add_memory()` / `add_memory_id()` 直接忽略。

### 2.2 global

- [x] 新增独立入口：
  ```c
  sched_tag_enter_memory_id(state, id);
  sched_tag_enter_atomic_id(id);
  sched_tag_enter_unshared_id(id);
  sched_tag_enter_dep_id(id, role);
  ```
- [x] local/global 互斥，scope 在 enter 时确定。
- [x] id 是完整 64-bit identity；`enter_*_id()` 设置对应
      `SCHED_*_GLOBAL` 位。
- [x] `add_memory()` / `add_atomic()` 在 global state 下拒绝 local key；
      `add_memory_id()` / `add_atomic_id()` 在 global state 下 XOR 多个 id。
- [x] 临时 gid helper 保留为 `sched_tag_global_id(dev, ino)`，
      等阶段 G 再换成内核 prctl。

### 2.3 sched_tag_set 兼容入口

- [x] 4 参数形式删除（local/global 已互斥，一个 magic 足够）。
- [x] 3 参数指针 → local key。
- [x] 3 参数整数 → global id。
- [x] `MEMORY_DENSE` 的 2 参数 setter 清空 magic。
- [x] 其他 tag 的 local/global 行为统一。

### 2.4 测试 / 文档

- [x] local XOR 顺序无关；
- [x] 重复 add 会抵消（文档要求 dedup）；
- [x] global scope 在 state 中正确保存和恢复；
- [x] enter/leave 嵌套恢复；
- [x] atomic / unshared / dep 的 global entry 和 local add 拒绝；
- [x] `sched_tag_set` 指针/local 与整数/global 两条路径；
- [x] README 更新，不再提 MinHash 和两个 memory magic。

---

## 3. 阶段 C：scx_labeled 的 memory leader / 生命周期

先只做 map 和计数，不改选核。

### 3.1 task_ctx

- [x] 增加（实现时收敛为单个 key，local/global 共用）：
  ```c
  struct memory_key {
      u64 mm;     /* global: 0; local: task->mm */
      u64 magic;
  };
  struct task_ctx {
      ...
      struct memory_key memory_key;
  };
  ```
- [x] `memory_key.magic == 0` 表示当前没有持有引用。
- [x] 不保存单独的 scope 字段：`mm == 0` 即 global，避免 scope 和 key 不一致。

### 3.2 maps

- [x] 统一使用 `{ mm, magic }` 作为 key，local/global 共用：
  - `memory_leader_cpu`：value = leader_cpu；
  - `memory_refcount`：value = runnable task count。
- [x] `mm == 0` 对应 global 命名空间；local key 不会跨 mm 误匹配。
- [x] 最后一个 runnable 任务 release 时同时删除 leader 和 refcount。

### 3.3 生命周期

- [x] `runnable`：
  - [x] 从 `memory_dense`（含 `SCHED_MEMORY_GLOBAL`）/ `memory_magic` 构造 key；
  - [x] 如果旧 key 和新 key 不同，先释放旧 key；
  - [x] 新 key 非 0 时注册，provisional leader 用
        `scx_bpf_task_cpu(p)`；
  - [x] 保存 key 到 tctx。
- [x] `quiescent`：
  - [x] 按 tctx 保存的 key 释放，不读当前 hint；
  - [x] 放在 `SCX_DEQ_SLEEP` 早退之前，和 atomic 一致；
  - [x] 释放后清 tctx。
- [x] magic 清空或变化时不会漏释放。
- [x] 已确认 exit 会走 `quiescent`（`try_to_block_task()` →
      `block_task()` → `dequeue_task_scx()`），因此暂不在 `exit_task`
      里额外做 refcount--；如果以后出现异常卸载路径的泄漏再补兜底。
- [x] 注意：`do_exit()` 在最终 schedule 之前就调用
      `sched_hint_exit_task()` 清掉 `sched_hint_kaddr`，所以 exit 时
      只能依赖 tctx 里的 key，不能重新读 hint。

验收：

- [ ] hint 在运行中变化不会泄漏 leader/refcount（待运行验证）；
- [ ] 同一 magic 的任务能查到同一个 leader（待运行验证）；
- [x] local key 不会跨 mm 误匹配（key 里带 mm）。

---

## 4. 阶段 D：统一放置与负载均衡

> 状态（2026-11-28）：D1–D3 代码完成，待运行验证；D4 进行中。

### 4.0 设计

```text
tag 只负责 preferred CPU / ideal mask
队列决策统一走 cpu DSQ / node DSQ 两级
node DSQ 消费时按 tctx->tag_cpumask 做 ideal 过滤
```

约束：

- DSQ 集合固定为 per-CPU + per-node；vtime 顺序只在这两级内生效。
- compute 的 INT/SIMD half 只作为 placement 偏好，不单独建 overflow DSQ。
- 不为 memory 设置每 LLC 任务上限；memory 的目标是 anchor 到共享 LLC。
- tag 不修改任务 affinity，也不决定 DSQ 类型。

### 4.1 统一 enqueue 结构

`select_cpu` 和 `enqueue` 共用同一条决策：

```text
preferred = pick_preferred_cpu(p, tctx, prev_cpu, &is_idle)
  build tag_cpumask = p->cpus_ptr
                      ∩ compute ideal
                      ∩ memory ideal
                      ∩ atomic ideal
  empty -> -1（冲突：清 mask、nr_tag_conflict++、按普通任务走）
  else  -> mask 内选 idle -> not-busy -> 任意 anchor

target_cpu  = preferred >= 0 ? preferred : prev_cpu
target_node = cpu_node(target_cpu)

if (is_idle && can_direct_dispatch(preferred))
    direct dispatch
else if (!task_running && can_enqueue_to_cpu(p, preferred))
    cpu_to_dsq(preferred)
else
    node_to_dsq(target_node)
```

- [x] 同一份 `tag_cpumask` 同时服务 preferred 选择和 dispatch eligibility；
      per-tag 函数只产出 ideal mask，不直接返回 CPU。
- [x] `preferred` 可以是忙 CPU；`is_idle` 必须准确，忙 CPU 不能 direct dispatch。
- [x] `target_node` 必须由 preferred / tag 目标 CPU 计算，不能用 `prev_cpu` 的 node；
      否则 compute+memory 的 fallback 会落到错误的 node DSQ。
- [x] `task_slice()`、`task_update_domain()`、`kick_idle_cpu()` 也应以 target CPU 为基准。
- [x] remote wakeup 没有走 `select_cpu` 的，由 `enqueue` 覆盖同一逻辑。
- [x] DSQ 创建和 dispatch 消费只涉及 per-CPU / per-node；compute 的 overflow
      统一走 node DSQ。
- [x] compute 只保留 “preferred half” 的放置偏好。
- [x] atomic 的 leader/sibling 只作为 preferred CPU；忙时走统一 cpu/node 决策，
      不直接插入 `SCX_DSQ_LOCAL_ON`。
- [x] 所有 tag 共享同一条队列决策；DSQ 选择只由 “是否饱和” 决定。

### 4.2 per-task ideal mask

- [x] `task_ctx` 增加：
  ```c
  struct bpf_cpumask __kptr *tag_cpumask;
  u8 has_tag_mask;
  ```
- [x] `init_task` 里分配（第 4 个 bpf_cpumask，前三个是 cpumask/l2/l3）。
- [x] mask 表达 **ideal CPU 集合**；acceptable 由 DSQ scope 承担。
- [x] 同一份 mask 同时用于 preferred CPU 选择和 dispatch eligibility。
- [x] per-tag 函数拆成 mask 产出函数；CPU 选择只在组合 mask 上做一次。
- [x] 计算时机：`runnable` 之后 / `enqueue` 之前；`select_cpu` 可以临时计算。
- [x] 计算方式：
  ```text
  mask = p->cpus_ptr
  memory WRITE_HEAVY: mask &= leader_core_mask（LLC 兜底由 DSQ scope 承担）
  memory READ_MOSTLY: mask &= leader_llc_mask，再减去 leader_core
  atomic: mask &= leader_core_mask
  compute: mask &= half_mask
  if empty: has_tag_mask = false; nr_tag_conflict++
  ```
- [x] untagged 任务：`has_tag_mask = false`，不付 mask 测试成本。
- [ ] `set_cpumask` 回调里重新求交；如果交集为空，清掉 `has_tag_mask`，
      避免任务在 node DSQ 里永远不匹配。
- [x] ideal 粒度：
  - `WRITE_HEAVY`：leader core / SMT sibling；
  - `READ_MOSTLY`：同 LLC 去掉 leader core（不同物理核）；
  - atomic：leader core / SMT；
  - compute：INT/SIMD half。

### 4.3 dispatch：ideal 扫描 + move_to_local 兜底

- [x] `node_to_dsq(node)` 的消费改成：
  1. `bpf_for_each(scx_dsq, p, node_to_dsq(node), 0)` 扫 DSQ；
  2. 找第一个满足 `p->cpus_ptr` 且（untagged 或命中 `tag_cpumask`）的任务；
  3. `scx_bpf_dsq_move(BPF_FOR_EACH_ITER, p,
     SCX_DSQ_LOCAL_ON | cpu, 0)`；
  4. 找不到就 `scx_bpf_dsq_move_to_local(node_to_dsq(node))` 兜底。
- [x] 需要 `bpf_rcu_read_lock()`；读别的任务 tctx 用
      `bpf_task_from_pid()` 的 verifier workaround。
- [x] move 前必须检查 `p->cpus_ptr`，避免 `SCX_DSQ_LOCAL_ON` 的 enforce 报错。
- [x] mask 只保留 ideal 一层；acceptable 由 DSQ scope 承担：
  - 当前 node DSQ：acceptable ≈ node；
  - 未来 LLC DSQ：acceptable = LLC。
- [x] 兜底 `move_to_local()` 可能拿走 head 上“别的 CPU 的 ideal 任务”，
      这是 best-effort 的固有代价；如果以后不可接受，再做第二轮扫描或严格 idle。
- [ ] enqueue 到 node DSQ 后，优先 kick `tag_cpumask` 内的空闲 CPU，
      不要只 kick 任意 idle CPU。（当前是通过 target CPU 的 domain 间接做到）
- [x] tagged 任务在 `tag_cpumask` 外的 CPU 上不要 `keep_running()`；
      强制重新 enqueue，让 tag 重新选核。（代码完成，待运行验证）

### 4.4 边界

- DSQ 只有 per-CPU + per-node 两级。
- 负载均衡只发生在 wakeup / slice 边界，运行中不迁移。
- tag 只影响 placement 和 dispatch eligibility，不修改 affinity。
- tag mask 只有 ideal 一层；acceptable 由 DSQ scope 承担。
- 冲突统一按“无 tag 约束”处理：清 mask、按普通任务放置，不按 tag 类型特判。
- 不设置每 LLC memory 任务上限。
- 不使用 per-tag DSQ。

### 4.5 计数

- [x] `nr_tag_scan_len`：每次 dispatch 扫了多少个候选（累计）。
- [x] `nr_tag_ideal_hits`：命中 ideal mask 并移动的次数。
- [x] `nr_tag_fallbacks`：扫描没找到 ideal 任务、走 `move_to_local` 的次数。
- [x] `nr_tag_scan_exceeded`：扫描达到 `TAG_SCAN_MAX` 的次数。
- [ ] `nr_memory_spill`：memory 任务最终落在 leader LLC 之外。
- [x] `nr_tag_conflict`：所有活动 tag mask 求交为空、退化为无约束的次数。
- [ ] `nr_atomic_busy_insert`：atomic 直接插入忙 CPU 的次数；目标为 0。

### 4.6 实施顺序

- [x] D1：DSQ 只保留 per-CPU + per-node；compute 的 overflow 走 node DSQ，
      INT/SIMD half 只作为 preferred 偏好。（代码完成，待运行验证）
- [x] D2：抽出 preferred CPU + 统一 cpu/node enqueue；atomic 忙时进入
      node DSQ，不直接插入 `SCX_DSQ_LOCAL_ON`；fallback 使用 target CPU 的
      node。（代码完成，待运行验证；D3a 已把 first-match 替换为组合 mask）
- [x] D3a：加入 `tag_cpumask`/`has_tag_mask`；compute/atomic 产出 ideal
      mask 并与 `p->cpus_ptr` 求交；`pick_preferred_cpu` 改为从组合 mask
      选 CPU；交集为空时清 mask + `nr_tag_conflict` 计数。
      （代码完成，待运行验证）
- [x] D3b：加入 `memory_dense_mask()`（WRITE_HEAVY = leader core，
      READ_MOSTLY = leader LLC 去掉 leader core），并入同一组合。
      （代码完成，待运行验证）
- [x] D3c：dispatch 扫描 node DSQ，按 `tctx->tag_cpumask` 选任务，
      找不到再 `move_to_local` 兜底；扫描上限 `TAG_SCAN_MAX`（当前 16）；
      加 scan/hit/fallback/exceeded 计数。（代码完成，待运行验证）
- [ ] D4：加计数器，跑 microbenchmark；根据 spill / scan 数据决定是否
      引入 LLC DSQ。（进行中：single-node / 1-LLC 上 n=2 约 2.2x，
      n=4 约 +10%，n=6 进入噪声；多 node 待测）
- [ ] D5（后续）：`node_to_dsq` → LLC DSQ，使 fallback 精确到 LLC，
      实现 “ideal core + LLC 兜底”。

### 4.7 验收

- [ ] dispatch 只有 cpu DSQ → node DSQ 两级消费。
- [ ] atomic 忙时只进入 node DSQ，不直接插入 `SCX_DSQ_LOCAL_ON`。
- [ ] compute 饱和时进入 node DSQ；dispatch 不消费 type DSQ。
- [ ] memory 在 ideal LLC 有容量时落到该 LLC；没有容量时由 node DSQ 兜底。
- [ ] `tag_cpumask` 和 affinity 交集为空时不会卡死任务；冲突按普通任务放置。
- [ ] 计数器能区分 ideal hit / fallback / spill / conflict。

---

## 5. 阶段 E：标签冲突

- 冲突定义：对所有活动 tag 的 mask 求交，结果为空。
- 处理：清掉 tag mask（`has_tag_mask = false`），按普通任务放置；
  不选 winner，不 re-anchor。
- 单个 tag 也可能因为 leader / affinity 不可满足而为空，同样按冲突处理。
- 计数：`nr_tag_conflict`（结果 mask 为空的次数）。
- 后续如果数据表明冲突常见且某一侧明显更重要，再考虑文档化的优先级。

---

## 6. 阶段 F：unshared / dep 的 global 统一（后续）

- [ ] 用统一 id 语义替换任意 `_id`：
  ```c
  sched_tag_enter_unshared_id(uint64_t id);
  sched_tag_enter_dep_id(uint64_t id, uint8_t role);
  ```
- [ ] `_gid` 变体设置对应 `SCHED_*_GLOBAL` 位；local 变体清位。
- [ ] scheduler 的 `task_ctx` 为每个 magic tag 保存 scope。
- [ ] `_id` 保留为 escape hatch，但文档要求必须是稳定跨进程 identity。
- [ ] unshared global 用 `PAGE` 粒度；
- [ ] dep global 用 `OBJECT` 粒度；
- [ ] 不改变 local 指针 key 行为。

---

## 7. 阶段 G：内核 gid prctl（后续）

- [ ] 定义 `PR_GET_SCHED_HINT_GID`（及 fd / ipc 变体）。
- [ ] 支持输入：
  - `addr`：`find_vma()` → `vm_file` → inode；
  - `fd`：`fdget()` → file inode；
  - `ipc_id`：SysV sem/msg/shm。
- [ ] flags：
  - `OBJECT`：dev+ino；
  - `PAGE`：dev+ino+offset。
- [ ] 对非法/不存在对象返回错误，不写 gid。
- [ ] hash 包含对象类型和 namespace，避免跨类型/namespace 撞车。
- [ ] 决定是否加 per-boot salt。
- [ ] 用户态 `sched_tag_gid_addr/fd/ipc` 改为调用 prctl。
- [ ] 删除/降级临时 userspace gid helper。

---

## 8. 阶段 H：清理和发布

- [ ] 删除旧 MinHash / lane / slot 相关代码。
- [ ] 统一 UAPI / README / API 注释。
- [ ] 决定 `SCHED_HINT_VERSION`。
- [ ] 重新生成 schedulers 的 `vmlinux.h`。
- [ ] 更新 `SCHED_TAG_API_ABI_V1.md` 或合并到新的设计文档。
- [ ] 跑 microbenchmark：
  - global 共享对象；
  - local exact set；
  - WRITE_HEAVY / READ_MOSTLY；
  - conflict / spill。

---

## 9. 待优化 / 需要实验

### 9.1 local magic 粒度

- [ ] 实验比较 `addr >> 12`（4KiB）和 cacheline 粒度。
- [ ] cacheline 粒度优先使用运行时实际 line size
      （`sysconf(_SC_LEVEL1_DCACHE_LINESIZE)` / sysfs），而不是硬编码 128B。
- [ ] 指标：错误共置、漏匹配、LLC miss、迁移次数、吞吐/延迟。
- [ ] 记录 64B 和 128B cacheline 机器上的差异。

### 9.2 WRITE_HEAVY 的 oversubscription / 堆积

实测（当前机器：1 node / 1 LLC / 6 核 SMT2）：

- 手动 pin 到 SMT siblings（`0,6`）：~120M ops/s；
- pin 到不同物理核（`0,1` / `0,2`）：~55–87M；
- tagged n=2：中位数 ~125M，约 2.2x；
- tagged n=4：约 +10%；
- tagged n=6：进入噪声范围。

结论：

- WRITE_HEAVY 的 ideal 只有 leader core 的 2 个 SMT 线程；
- 超过 2 个 writer 后，其余任务只能退到同 LLC。单 LLC 机器上
  “同 LLC”就是全部 CPU，已经没有额外 locality 可以保护；
- 多 writer 时如果继续全部堆向 leader core/LLC/node，会放大
  SMT/LLC 争用，收益递减甚至变差。

未来优化点：

- [ ] 对 WRITE_HEAVY 做 **saturation-aware 的软溢出**，而不是无差别 cap：
  - 统计 per leader core / per LLC / per node 的 **runnable** writer 数；
  - 超过阈值后 spill 到同 node 其他 LLC，再按 NUMA distance 跨 node；
  - 阈值至少保证 leader core 的 2 个 SMT 位能配对，不要破坏 n=2 的收益；
  - 睡眠任务不计数，避免 cap 被阻塞任务占满。
- [ ] 增加 `nr_memory_spill` 计数，观察 n=2/4/6/更多 task 的 spill 比例。
- [ ] 在“多 node + 每 node 单 LLC”的机器上重测 n>2，验证
      “留在 leader node/LLC”的收益。

实现经验（已修）：

- [x] lvl-0 `smt_cpumask` 只包含 sibling，不包含 leader CPU；
      core mask 必须显式 `{leader} ∪ smt_cpumask`。
- [x] tagged 任务在 `tag_cpumask` 外的 CPU 上不能 `keep_running()`，
      否则 slice 续期会让任务永远留在非理想 CPU 上。

---

## 10. 明确不做

- [ ] MinHash / Jaccard / 4-lane sketch；
- [ ] lane map；
- [ ] thread-group capped 遍历（除非后续验证 verifier 允许且确实需要）；
- [ ] READ_MOSTLY 主动跨 LLC 分散（饱和时由 node DSQ 被动兜底）；
- [ ] memory local 部分重叠匹配；
- [ ] 基于 hint 暂停一侧任务；
- [ ] 无差别的每 LLC memory 任务数 cap（WRITE_HEAVY 的过载/溢出策略见 9.2）；
- [ ] per-tag DSQ；
- [ ] 主动修改任务 affinity（`set_cpumask` 不是设置 affinity 的接口）；
- [ ] 运行中主动迁移 / 周期性负载均衡。

---

## 11. 文件索引

- Kernel UAPI：`include/uapi/linux/sched_hint.h`
- Kernel hint：`kernel/sched/hint.c`
- Kernel ext：`kernel/sched/ext.c`
- Userspace：`/home/yaqia/sched_tags`
  - `include/sched_tag.h`
  - `sched_tag.c`
  - `test/reader_tokens.c`
  - `README.zh.md`
- Scheduler：`/home/yaqia/sched_tags_schedulers`
  - `scheds/rust/scx_labeled/src/bpf/main.bpf.c`
  - `scheds/rust/scx_labeled/src/main.rs`
- 设计记录：`SCHED_TAG_DESIGN_NOTES.md`
- API/ABI 旧稿：`SCHED_TAG_API_ABI_V1.md`
