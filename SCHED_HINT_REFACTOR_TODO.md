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

### 0.6 放置顺序

```text
compute_dense 给 cpumask
  -> memory_dense 给目标 LLC
  -> atomic_dense 在 LLC 内选核 / SMT
  -> 普通 idle selection 兜底
```

- `WRITE_HEAVY`：SMT sibling 优先，退而同 LLC 不同物理核；
- `READ_MOSTLY`：同 LLC 不同物理核，避免 SMT；
- v1 不让 READ_MOSTLY 主动跨 LLC。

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

## 2. 阶段 B：Userspace memory API（local exact + direct global id）

### 2.1 local

- [ ] 删除 4-lane MinHash helper。
- [ ] `struct sched_tag_memory` 简化为：
  ```c
  struct sched_tag_memory {
      uint64_t magic;
      uint8_t  state;
  };
  ```
- [ ] 新增：
  ```c
  struct sched_tag_memory
  sched_tag_enter_memory(uint8_t state);

  void sched_tag_add_memory(const void *addr);
  void sched_tag_add_memory_id(uint64_t id); /* 可选 */
  void sched_tag_leave_memory(struct sched_tag_memory *t);
  ```
- [ ] `add_memory()` 使用 `addr >> 12` + process salt，XOR 到 magic。
- [ ] `state == NONE` 时清 magic。

### 2.2 global

- [ ] 新增：
  ```c
  struct sched_tag_memory
  sched_tag_enter_memory_global(uint8_t state, uint64_t gid);
  ```
- [ ] gid 是完整 64-bit identity；`enter_memory_global()` 负责设置
      `SCHED_MEMORY_GLOBAL`。
- [ ] 暂时保留一个 userspace helper：
  ```c
  uint64_t sched_tag_gid_user(uint64_t id); /* 先用于测试 */
  ```
  或直接让调用方提供 gid。

### 2.3 sched_tag_set 兼容入口

- [ ] 由于只剩一个 magic，重新确定 3/4 参数形式：
  - 3 参数指针 → local 单页；
  - 3 参数整数 → global gid；
  - 4 参数形式是否删除，待定。
- [ ] `MEMORY_DENSE` 的 2 参数 setter 清空 magic。
- [ ] 其他 tag 行为不变。

### 2.4 测试 / 文档

- [ ] local XOR 顺序无关；
- [ ] 重复 add 会抵消（文档要求 dedup）；
- [ ] global scope 在 state / task_ctx 中正确保存和恢复；
- [ ] enter/leave 嵌套恢复；
- [ ] `sched_tag_set` local/global 两种 3 参数路径；
- [ ] README 更新，不再提 MinHash。

---

## 3. 阶段 C：scx_labeled 的 memory leader / 生命周期

先只做 map 和计数，不改选核。

### 3.1 task_ctx

- [ ] 增加：
  ```c
  u8  memory_scope;  /* local / global */
  u64 memory_magic;
  u64 memory_mm;     /* local 清理用 */
  ```

### 3.2 maps

- [ ] global：
  - `memory_global_leader`：key = magic，value = leader_cpu；
  - `memory_global_refcount`：key = magic，value = count。
- [ ] local：
  - `memory_local_leader`：key = `{ mm, magic }`；
  - `memory_local_refcount`：key = `{ mm, magic }`。

### 3.3 生命周期

- [ ] `runnable`：
  - [ ] 读取 `memory_dense`（含 scope）/ `memory_magic`；
  - [ ] 如果旧 key 和新 key 不同，先释放旧 key；
  - [ ] 新 key 非 0 时注册，provisional leader 用
        `scx_bpf_task_cpu(p)`；
  - [ ] 保存 scope + magic + mm 到 tctx。
- [ ] `quiescent`：
  - [ ] 按 tctx 保存的 scope/magic/mm 释放，不读当前 hint；
  - [ ] 清 tctx。
- [ ] magic 清空或变化时不能漏释放。
- [ ] 任务 exit 路径如果不会走 quiescent，后续考虑 TTL / 额外清理。

验收：

- [ ] hint 在运行中变化不会泄漏 leader/refcount；
- [ ] 同一 magic 的任务能查到同一个 leader；
- [ ] local key 不会跨 mm 误匹配。

---

## 4. 阶段 D：scx_labeled 的 memory 选核

### 4.1 global

- [ ] 查 `memory_global_leader`，得到目标 LLC。
- [ ] 在目标 LLC 内选 CPU：
  - `WRITE_HEAVY`：优先 leader 的 SMT sibling；
  - 不行则同 LLC 其他物理核；
  - `READ_MOSTLY`：同 LLC 不同物理核，避开 SMT。
- [ ] leader 不存在时正常选核，并成为新 leader。

### 4.2 local

- [ ] 查 `{ mm, magic }` 的 leader。
- [ ] 放置规则和 global 一致，但只在同 mm 内匹配。

### 4.3 和 compute / atomic 的顺序

- [ ] 重构现有 `pick_compute_dense_cpu()` / `pick_atomic_dense_smt()`：
  - compute 不再直接返回 CPU，而是给出允许的 cpumask；
  - memory 在这个 mask 内给目标 LLC；
  - atomic 在 LLC 内选 leader/sibling；
  - 最后普通 idle selection。
- [ ] `select_cpu` 和 `enqueue` 两条路径都要覆盖。
- [ ] `is_idle` 语义保持清楚：不能为了 memory 强行塞进忙 CPU。

### 4.4 负载均衡

- [ ] leader 只作软锚点。
- [ ] 目标 LLC 没有空闲物理核时 spill 到同 node 其他 LLC。
- [ ] 每 LLC memory 任务数 cap（待定比例）。
- [ ] 计数：
  - `memory_spill`
  - `memory_imbalance`
  - 可选 `memory_atomic_conflict`

---

## 5. 阶段 E：memory / atomic 冲突

- [ ] `WRITE_HEAVY`：memory LLC 优先；
- [ ] `READ_MOSTLY`：atomic 优先；
- [ ] atomic leader 不在目标 LLC：
  - 如果 `atomic_refcount == 1`，允许重锚到 memory LLC；
  - 否则保持 atomic leader，接受远程。
- [ ] `memory_atomic_conflict` 计数，先观察频率。

---

## 6. 阶段 F：unshared / dep 的 global 统一（后续）

- [ ] 用统一 gid 语义替换任意 `_id`：
  ```c
  sched_tag_enter_unshared_global(uint64_t gid);
  sched_tag_enter_dep_global(uint64_t gid);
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

## 9. 明确不做

- [ ] MinHash / Jaccard / 4-lane sketch；
- [ ] lane map；
- [ ] thread-group capped 遍历（除非后续验证 verifier 允许且确实需要）；
- [ ] READ_MOSTLY 跨 LLC；
- [ ] memory local 部分重叠匹配；
- [ ] 基于 hint 暂停一侧任务。

---

## 10. 文件索引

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
