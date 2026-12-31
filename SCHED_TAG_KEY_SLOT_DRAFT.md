# sched_tag key_slot 机制设计草案

> 状态：设计草案，仅供 review；不是最终 ABI，尚未实现。
> 目标：把跨进程 global identity 从用户可写的 `sched_hint.magic` 移到内核态，
> 用户态只通过进程范围内有效的局部 magic 间接引用内核签发的 global_magic；global_magic 不能读、不能改、不能伪造。

---

## 0. 一句话模型

* **对象（object）**：内核能识别的共享资源（file/shm/memfd/pipe/futex/SysV shm ...；v1 不做 socket/网络连接级身份）。
* **global_magic**：内核根据对象真实身份派生出的 64-bit canonical key。
  同一存活对象跨进程得到同一 global_magic；用户态永远看不到 global_magic。
* **key slot**：每个 mm（进程地址空间）内核侧的一张 key 表，每项保存一个 global_magic。
  同一进程的所有线程共享这张表；用户态拿到的是进程范围内的 opaque **magic**
  （表项索引 + generation）。
* **tag state**：用户态可写的 mode/role/active 位，仍然决定“现在是否处于该阶段”。
* **调度器**：state active 时，按 global 模式下 magic 字段里的 magic 查当前 mm
  的 key_slot 得到 global_magic；magic 无效或 slot 未绑定则直接屏蔽该 global tag。
  local tag 仍然走原来的 pointer key（由调度器按 p->mm 做作用域）。
* **统一后的用户语义**：local magic 和 global 模式下的 magic 都是**进程范围内有效的
  magic**：local 是用户态派生的 raw key；global 是内核在当前 mm 的 key_slot 中
  分配的局部 magic。跨进程时内核用 global_magic 对齐同一共享对象。

核心不变量：

1. 用户态没有任何入口能提交一个任意的 64-bit global key。
2. 用户态修改 `sched_hint` 最多让 magic 失效，或选到自己已合法注册的对象。
3. 同一对象跨进程 global_magic 相同；不同对象 global_magic 不同（64-bit hash 碰撞概率可忽略，
   严格唯一可后续换内核表）。
4. 对象注册 syscall 只接受内核可验证的对象引用（fd / addr / shmid / futex ...），
   不接受 raw id、字符串 name。
5. 调度策略公平性不变：tag 只提供 hint，global_magic 机制只保证 hint 的身份完整性。

---

## 1. 用户态 ABI 变化：复用 magic 字段

`struct sched_hint` 仍然 64 bytes、保持 64-byte 对齐。**不新增字段**，直接复用
原有四个 magic 字段：

```c
/* 现有字段保持不变 */
__u32 magic;            /* SCHED_HINT_MAGIC */
__u32 version;          /* SCHED_HINT_VERSION = 1（保持不变） */

__u8 compute_dense;
__u8 memory_dense;
__u8 atomic_dense;
__u8 unshared;
__u8 handoff;
__u8 reserved[3];

/*
 * *_magic 是进程范围内有效的局部 magic 值；0 表示无效/未绑定。
 * 它同时支持：用户态根据局部变量/页生成的 local magic，以及跨进程共享变量
 * 经 syscall 由内核生成的、在当前进程有效的局部 magic。
 */
__u64 atomic_magic;     /* 进程范围内有效的局部 magic */
__u64 unshared_magic;   /* 进程范围内有效的局部 magic */
__u64 handoff_magic;    /* 进程范围内有效的局部 magic */
__u64 memory_magic;     /* 进程范围内有效的局部 magic */

/* reserved2[16] 保留，暂不使用 */
__u8 reserved2[16];
```

说明：

* 复用 magic 字段后，不需要额外字段；`reserved2[16]` 继续保留给未来扩展。
* 具体地，magic 同时支持两种来源：用户态对局部变量/页派生的 local magic，
  以及跨进程共享对象经 syscall 由内核生成的当前进程有效的局部 magic；
  普通用户统一理解为“进程范围内有效的局部 magic”即可。内核内部则按 state 的
  GLOBAL 位区分解析路径，并校验 index / generation / valid，失败即屏蔽该 tag。
* GLOBAL 模式下 magic 字段是进程级局部 magic，不是 global_magic；magic 可以采用
  64-bit 编码（低若干位为 slot index + 1，高 bits 为 generation），具体位数是
  内核/库内部约定，对用户是 opaque。slot 每次注册/释放递增 generation，防止
  slot 复用后旧 magic 误指向新对象。
* local magic 和 global 模式的局部 magic 数值上可能巧合相同，但由 state 的 GLOBAL 位
  区分解析路径：local 直接比较 raw key，GLOBAL 必须查当前 mm 的 key_slot。
* 进程内所有线程共享同一张 key_slot 表；线程 A 注册得到的局部 magic，线程 B
  可以直接使用；fork 后的子进程是新的 mm，需要重新注册共享对象（见第 6 节）。
* `SCHED_HINT_VERSION` 保持为 1 不变（尚未发版，不在本轮中修改版本号）。

---

## 2. 内核态数据结构（per-mm）

global_magic 绝不放在 `sched_hint`（用户映射页）里。key_slot 表放在 per-mm 的
`sched_hint_area` 中，和 hint segments 同生命周期；同一进程的所有线程共享：

```c
#define SCHED_HINT_MAX_KEYS 16

struct sched_hint_key_slot {
    u64 global_magic; /* 0 = 空；非 0 = canonical global_magic，用户不可见 */
    u32 generation;   /* 与 magic 中的 generation 匹配 */
    u8  kind;         /* FILE / ADDR / SYSV_SHM / FUTEX / ATOMIC_SET ... */
    u8  valid;        /* slot 是否已发布绑定 */
    /* 自然对齐到 16 bytes；不需要显式 pad 字段 */
};

struct sched_hint_keys {
    struct sched_hint_key_slot slots[SCHED_HINT_MAX_KEYS];
};

/* 扩展现有的 per-mm sched_hint_area */
struct sched_hint_area {
    struct list_head segments;   /* 现有 */
    unsigned long nr_segments;   /* 现有 */
    unsigned long total_slots;   /* 现有 */
    struct mutex lock;           /* 现有：保护 segments + key_slot 表 */
    struct sched_hint_keys keys; /* 新增：本 mm 的 global key_slot */
};
```

`task_struct` 侧增加/复用一个指向本 mm key 表的指针，供调度器无锁读取：

```c
struct sched_hint_keys *sched_hint_keys; /* 指向 t->mm->sched_hint_area->keys */
```

设计要点：

* **per-mm**：一条进程里所有线程共享 key 表和 magic；线程只读写自己 hint slot
  里的局部 magic/state，注册/释放由 syscall 在 `area->lock` 下修改共享表。
* **惰性/零额外分配**：`sched_hint_area` 本来只在进程第一次注册 hint slot 时创建，
  key 表直接内嵌其中（16×16=256 B/使用 tag 的进程），没有 tag 的进程零开销。
* **生命周期 / BPF 安全**：
  * `sched_hint_area` 在 mm teardown 时经现有 `sched_hint_free_area()` 释放，
    已有 `synchronize_rcu()` 保护 BPF 对旧页/表的无锁读；
  * task exit/exec 像清 `sched_hint_kaddr` 一样清 `sched_hint_keys` 指针，
    但**不释放表**（其他线程可能还在用）；exec 会换新 mm，旧 mm 退场时统一释放；
  * 调度器对非 current task 读取 `p->sched_hint_keys` 时，只要 task live，
    指针有效（同 `sched_hint_kaddr` 的安全论证）。
* **容量**：v1 固定 16 项即可；表项不是“嵌套深度”，而是“进程一生注册过的不同对象数”。
  表满返回 `-ENOSPC`，库可 RELEASE 不再用的项。后续若要增长可用 segment/倍数扩容，
  但 v1 固定表避免 BPF 换表指针的 RCU 复杂度；magic 用 index 保持稳定。
* **并发发布顺序**：注册/释放都在 `area->lock` 下进行，表项一旦发布不原地改
  global_magic；替换对象时递增 generation 并发布新的 slot 内容。调度器读取：
  `valid` → `generation` → `global_magic`，写侧用 release/READ_ONCE/WRITE_ONCE
  的发布顺序（先写数据，最后 publish valid；失效时先撤 valid），保证无锁读看到的
  要么是完整旧项/新项，要么因 generation/valid 失败而屏蔽。

### 2.1 关于 magic 失效 / 释放

* **清 tag 不需要额外 syscall**：用户态写 state=0 即可，magic 可以留在 slot 里。
* **magic 失效的常见来源**：
  * 显式 RELEASE，或 REGISTER 复用空闲 slot 时递增 generation，旧 magic 立即失效；
  * 调度器 `scx_bpf_clear_sched_hint()` 清用户态 state/magic 也会让 tag 失效；
  * task exit/exec 只清本任务的 hint 指针/槽；per-mm key 表由进程整体持有，
    最后一个线程/ mm 退出时销毁。fork 得到的子进程有新的 mm，需要重新注册对象
    （继承的父进程局部 magic 不能直接使用）。
* 因此 **不需要**为每次 clear 做 syscall；只有主动回收/替换表项时才需要一次
  REGISTER/RELEASE syscall。多线程共享表时，库/用户应做进程级引用计数，
  避免一个线程 RELEASE 掉其他线程仍在使用的 magic（不过旧 magic 也会因 generation
  失配被安全屏蔽）。

---

## 3. 注册 syscall / ABI

新增 prctl 命令，建议叫 `PR_SET_SCHED_HINT_GLOBAL_MAGIC`（比 `PR_SCHED_HINT_KEY` 更贴近
“把对象绑定到 global magic slot”的语义；具体拼写可再定）：

```c
enum sched_hint_global_magic_op {
    SCHED_HINT_GLOBAL_REGISTER = 1,
    SCHED_HINT_GLOBAL_RELEASE  = 2,
};

enum sched_hint_global_kind {
    SCHED_HINT_GLOBAL_FD       = 1,  /* fd + offset: file/shm/memfd/pipe/... */
    SCHED_HINT_GLOBAL_ADDR     = 2,  /* 用户地址；内核解析 VMA backing */
    SCHED_HINT_GLOBAL_SYSV_SHM = 3,  /* SysV shmid */
    SCHED_HINT_GLOBAL_FUTEX    = 4,  /* shared futex 地址，底层转 canonical key */
    SCHED_HINT_GLOBAL_ATOMIC_SET = 5, /* 地址数组；内核算 exact set global_magic */
    /*
     * v1 不做 socket 连接级的 canonicalization：
     * FD 走通用 file/inode 身份；socket 若注册也只标识 socket file 本身，
     * 不把 socketpair/已连接 socket 的两端映射成同一 global_magic。
     * 网络 handoff 不在 v1 范围，需要时用 pipe/eventfd/shm/futex 或额外共享对象。
     */
};

struct sched_hint_global_req {
    __u32 op;
    __u32 kind;
    __u32 flags;
    __u32 count;    /* ATOMIC_SET: @arg 指向的地址数量 */
    __u64 arg;      /* fd / addr / shmid / ATOMIC_SET 时为用户地址数组指针 */
    __u64 offset;   /* file/region offset；0 = whole object */
    __u64 magic;   /* REGISTER 输出 / RELEASE 输入 */
};
```

### 3.1 注册流程

1. 只允许操作当前线程所在的 mm（对象引用来自调用者的 fd table / mm / IPC ns），
   返回的局部 magic 在整个进程内有效，同进程其他线程可直接使用。
   要求当前 mm 的 `sched_hint_area` 已经存在（当前线程已注册过 hint slot；
   用户态库在注册 global magic 前先确保 `PR_SET_SCHED_HINT` 已完成），
   或者由该 syscall 在 mmap_write_lock 下确保 area 创建；具体二选一待定。
2. 校验 kind / flags / arg：
   * FD：`fdget()` 取 `struct file` / inode / address_space；识别 socket/pipe 等类型。
   * ADDR：查当前 mm 的 VMA；解析 backing object。
     **`MAP_SHARED | MAP_ANONYMOUS` 必须允许**：内核里它有 shmem backing
     (`vm_file`)，fork 后父子共享同一个 shmem inode/offset，能够产生同一 global_magic。
     需要拒绝的是 `MAP_PRIVATE` / 无共享 backing / 纯私有映射的 global 注册。
   * SYSV_SHM：在当前 IPC namespace 解析 shmid 到内核 shm 对象身份。
   * FUTEX：解析 shared futex key；private futex 拒绝 global（只允许 local）。
   * socket：v1 不做连接级 canonicalization。FD 通用解析到 socket 的 file/inode：
     dup/fork/SCM_RIGHTS 共享同一个 socket file 时 global_magic 相同；socketpair/已连接
     socket 的两端 fd 指向不同 socket 实例，global_magic 不同（作为 handoff 会 miss，
     不会误匹配）。这样不需要改网络栈，也不需要新增 socket hooks。
3. 计算 global_magic（见第 4 节）。
4. 在当前 mm 的 key 表中查重（`area->lock` 保护）：若已有相同 global_magic，直接返回已有 magic；不同线程注册同一对象得到同一个进程级局部 magic。
5. 否则找空 slot，递增 generation，写 `{global_magic, kind}`，最后发布 valid=1；
   返回 opaque `magic`。表满返回 `-ENOSPC`。
6. 热路径不调用 syscall：用户态写入 `sched_hint.*_magic`（global 时即进程级局部 magic）
   和 state 即可。

### 3.2 RELEASE

清空对应 slot / 推进 generation；若用户 slot 还引用旧 magic，后续调度器校验失败，
tag 自动屏蔽。用户库负责对 magic 做引用计数，避免释放仍在使用的对象。

---

## 4. global_magic 派生与对象 canonicalization

### 4.1 global_magic 是否需要每 boot 秘密？

* **不需要把 per-boot secret 当作核心安全前提**：在 key_slot 模型里 global_magic 完全在内核，
  用户态没有提交任意 global_magic 的接口；即使知道某对象的 global_magic 数值也无法写入/冒用。
* 仍然需要一个 **64-bit canonical global_magic** 来给 BPF map/比较使用：由内核对象身份
  经强 64-bit mix（带 domain separator）派生即可。这个派生函数全系统固定，
  同一对象跨进程结果一致。
* 如果担心未来 global_magic 通过 debug/trace/BPF 等路径泄漏后有人离线构造碰撞，
  可以保留一个 per-boot 随机 secret 做 keyed PRF；这是廉价的可选加固，
  不是本机制成立的必要条件。
* 若要求严格零碰撞，用内核表分配不重复的 global_magic，而不是 hash；v1 先不做。

### 4.2 canonical identity

按 kind 定义规范化内核身份，例如：

* 文件/shm/memfd/pipe：`(superblock/inode 身份, offset)`；不用路径名。
* ADDR：解析 VMA → backing file/inode（匿名 MAP_SHARED 的 shmem file）+ offset。
* SysV shm：内核 shm file/inode 身份。
* futex：内核 futex key（shared: inode/address_space + offset）。
* socket：见 4.3。
* global_magic 不能为 0；inode/指针复用可用 inode generation 等字段缓解 stale global_magic。

### 4.3 网络 / socket 的 v1 范围

v1 **不做** socket 连接级 canonicalization，也不为了 sched_tag 修改网络栈。

原因：

* 网络 I/O 的 wakeup 往往来自软中断/网卡中断，且对端可能在另一台机器；
  “把 waker/wakee 放同核”的 handoff 收益不明确；
* 为 socketpair / AF_UNIX / INET 定义统一的连接身份需要触碰 socket 创建、
  connect/accept、peer/cookie 生命周期等，修改面大，和 v1 收益不匹配；
* 同机跨进程通信通常有更简单的内核对象可用：pipe、eventfd、memfd/shm、
  shared futex，这些都只需要通用 file/inode 或 VMA backing 解析。

v1 对 socket fd 的处理就是通用 FD 身份：

* 同一个 socket fd 经 dup/fork/SCM_RIGHTS 共享：指向同一 file/inode → 同 global_magic；
* `socketpair()` 两端或已连接 TCP/UNIX socket 的两端：不同 inode → 不同 global_magic，
  标 handoff 时不会匹配（安全 miss）；
* 如果将来确实需要 socketpair/UNIX 连接级 handoff，再考虑让内核在 connect 时
  给连接分配两端共享的 cookie，或引入专门的 key kind；不属于 v1。

需要 socket 连接级同步 tag 的用户态变通：双方共享一个 pipe/eventfd/memfd
（通过 fork/inherit/SCM_RIGHTS 传递），用这个共享内核对象注册得到同一 magic，
把它写入 handoff magic；实际数据走什么通道都可以。这样 v1 不需要网络栈支持。


### 4.4 global atomic_dense 的 exact set：cold-path set 注册

`atomic_dense` 的 magic 是“原子变量集合”的 exact identity，不是单个对象身份。
在 key_slot 模型下，**不能在用户态把多个对象的局部 magic 直接异或**：

* 单个对象的 global_magic 在内核里，用户态拿不到；
* 每个进程维护自己的 key_slot 表，用户态拿到的局部 magic 是进程局部的；
  两个进程即使注册同一批变量，局部 magic 也可能不同/含义不同，对它做哈希无法跨进程匹配；
* 如果 syscall 接受用户算好的 64-bit hash，就重新引入了“用户可提交任意
  global_magic”的入口，破坏整个 key_slot 的前提。

正确做法与单个 global magic 的注册一样，只是输入从“一个对象引用”扩展为
“一组对象引用/地址”，**哈希计算仍然在内核完成**（同一进程多线程注册可从 key 表去重）：

```c
uint64_t addrs[3] = { &counter_a, &counter_b, &counter_c };
struct sched_hint_global_req req = {
    .op = SCHED_HINT_GLOBAL_REGISTER,
    .kind = SCHED_HINT_GLOBAL_ATOMIC_SET,
    .count = 3,
    .arg = (uint64_t)&addrs,
    .magic = ... /* out */,
};
prctl(PR_SET_SCHED_HINT_GLOBAL_MAGIC, &req);
```

内核处理：

1. `copy_from_user` 地址数组；限制最大 `count`（例如 64，超限返回 `-E2BIG`）。
2. 对每个地址解析当前 mm 的 VMA：要求 shared backing（`VM_SHARED` 且有
   `vm_file`；`MAP_SHARED|MAP_ANONYMOUS` 的 shmem backing 也允许）。
3. 把每个地址规范化为 `(backing object identity, byte offset)`；
   注意 atomic 用**字节 offset**，不能像 memory local 那样按页截断，
   否则同一页内的不同原子变量会被当成同一个。
4. 对这些规范身份排序去重（set 语义，和添加顺序无关，重复地址自动去重），
   再用 domain-separated mix 算出 exact set global_magic。
5. 写入当前 mm 的 key_slot，返回进程级局部 magic；热路径 `sched_tag_atomic_set_obj`
   只写 magic + state，之后 `sched_tag_atomic_add_obj` 不需要额外 syscall。
6. 两个进程只要引用同一批共享地址（即使各自 mmap 的虚拟地址不同），
   内核规范化后的 offset/object 相同 → global_magic 相同 → 调度器 exact match 成立。

因此 v1 **不需要**单独的 “global magic add” syscall；需要的是 cold path 的
`ATOMIC_SET` 注册 syscall（一次传入完整地址集合）。如果未来确实需要超大集合或
增量构建，再在 key_slot 上加 builder/commit 语义，但要避免在已激活的 tag 上
反复改 global_magic 造成半更新采样。

---

## 5. 调度器（BPF）侧

统一封装 global key 解析：

```c
/* 伪代码 */
bool sched_hint_get_global_key(p, tag, &key)
{
    hint = READ_ONCE(p->sched_hint_kaddr);
    kern = READ_ONCE(p->sched_hint_keys); /* 指向 p->mm 的 per-mm 表 */
    if (!hint || !kern)
        return false;

    state = hint-><tag>_state;
    if (!(state & ACTIVE))
        return false;

    if (state & GLOBAL) {
        h = hint-><tag>_magic;   /* GLOBAL 时是局部 magic 引用 */
        if (!magic_index_valid(h))
            return false;
        slot = &kern->slots[magic_index(h)];
        if (!READ_ONCE(slot->valid) ||
            READ_ONCE(slot->generation) != magic_generation(h))
            return false;
        *key = READ_ONCE(slot->global_magic);
        if (!*key)
            return false;
        return true;
    }

    /* local 仍走原 magic */
    *key = hint-><tag>_magic;
    return *key != 0;
}
```

要点：

* `memory_key_from_hint` / `unshared_key_from_hint` / `handoff_key_from_hint` /
  `get_atomic_dense_magic` 全部改为调用统一 helper。
* global key 仍使用 `mm = 0` 命名空间；local key 仍使用 `p->mm`。
* 现有 fairness/placement 策略不变；invalid magic / invalid slot 等价于无 tag。
* magic 是 per-mm / 进程范围 local，不同进程的 magic 数值可以不同，但 global_magic 相同；
  同一进程的所有线程共享同一张表。

---

## 6. 用户态库 API 草案

API 方案已选择 **方案 A（global/local 分离入口）**：

- 保留 `sched_tag_xxx_set(ptr, mode)` 作为 local 入口，不设置 GLOBAL 位；
- 增加 `sched_tag_xxx_set_obj(obj, mode)` 作为 global 入口，内部自动设置 GLOBAL 位；
- 不引入 `sched_tag_key_t`；mode/role 类型保持纯语义，不包含 GLOBAL 位；
- 两个入口共享同一个内部 `__sched_tag_store_key()` 写值路径，避免实现重复；
- 调用点能直接看出 local/global，且参数类型不同，C 类型系统能挡住混用。

```c
typedef struct sched_tag_obj {
    uint64_t magic;   /* 内核签发的进程级局部 magic */
} sched_tag_obj_t;

/*
 * 注册是 per-mm 的：同一进程的多线程共享同一个 magic，可把 sched_tag_obj_t
 * 放在进程共享的对象里。fork 后子进程是新的 mm，继承的 magic 无效，库的
 * atfork child hook 需要清空进程级注册缓存，让子进程首次使用时重新注册。
 */

/* 慢路径：对象 setup 时注册一次 */
bool sched_tag_obj_register_fd(sched_tag_obj_t *obj, int fd, uint64_t offset);
bool sched_tag_obj_register_addr(sched_tag_obj_t *obj, const void *addr,
                                 uint64_t offset);
bool sched_tag_obj_register_sysv(sched_tag_obj_t *obj, int shmid);
bool sched_tag_obj_register_atomic_set(sched_tag_obj_t *obj,
                                       const void *const *addrs, uint32_t nr);
bool sched_tag_obj_release(sched_tag_obj_t *obj);

/* 快路径：只写 magic 字段（global 即 magic）+ state，无 syscall */
bool sched_tag_memory_set_obj(const sched_tag_obj_t *obj,
                              sched_tag_memory_mode_t mode);
bool sched_tag_unshared_set_obj(const sched_tag_obj_t *obj,
                                sched_tag_unshared_role_t role);
bool sched_tag_atomic_set_obj(const sched_tag_obj_t *obj);
bool sched_tag_handoff_set_obj(const sched_tag_obj_t *obj);

/* clear / scope 不变；scope 保存/恢复 payload，自然包含 magic 字段 */
```

优点：

* `sched_tag_begin/end` 恢复时 magic/magic 字段一起恢复，**嵌套/恢复不需要额外 syscall**；
* 同一对象进程内可注册一次 magic，被所有线程和多个 tag 类型使用；
* 在不同共享对象间切换只需写不同 magic，不需要 syscall；
* 用户传的是对象引用而不是数字，无法手滑写出冲突 key。

注意：global 模式下 `sched_tag_test_magic/test_key` 无法再拿用户态 magic 比较；
需要明确 reader API 对 global tag 的语义（例如只能测试 magic 是否相同，
或新增内核查询接口），列入待定项。

---

## 7. 待 review / 待定细节

1. **atomic_dense 的 global 身份**（已提出方案，待确认细节）：新增
   `SCHED_HINT_GLOBAL_ATOMIC_SET` cold-path 注册接口，传一组用户地址，
   内核规范化、排序去重后算 exact set global_magic（见 4.4）；
   需确认最大 count、是否需要增量 builder、地址数组跨页/跨对象规则。
2. **canonical identity 的精确字段与复用**：inode/指针复用导致 stale global_magic 的处理；
   是否包含 inode generation；是否需要严格唯一 global_magic 表。
3. **per-mm key 表生命周期与并发**：key 表内嵌到 `sched_hint_area` 的具体布局、
   task_struct 指针何时初始化/清除、`area->lock` 与 mmap/对象解析锁的锁序、
   发布顺序在 BPF 侧如何表达（READ_ONCE/smp_load_acquire）、fork/exec 后库的
   注册缓存重置；`scx_bpf_clear_sched_hint()` 是否只清用户 state/magic。
4. **offset / region 粒度**：memory 默认 whole object；何时用 offset 区分 region；
   futex 是否需要精确 offset 作为身份。
5. **socket / 网络范围**：v1 不做连接级 canonicalization，FD 只按通用 file/inode；
   是否允许 socket fd 注册（安全 miss）还是直接返回 `-EOPNOTSUPP` 可再定；
   socketpair/FUTEX 等后续需求另行设计。
6. **ABI 兼容**：`SCHED_HINT_VERSION` 保持 1 不变；旧库/新内核、旧调度器/新内核组合行为；
   BPF vmlinux BTF 同步。
7. **注册次数/表满**：容量 16 是否够、同进程多线程重复对象去重、RELEASE、
   库的进程级引用计数（线程共享 obj magic）、是否需要 LRU/可增长表。
8. **global adder / reader 语义**：local `sched_tag_xxx_add` 保持原样；global 模式下
   memory 当前约定只提供一个主要共享对象，是否提供 `_add_obj` 待定；
   atomic global exact set 的注册语义见第 1 项；`test_magic` 对 global magic 的行为待定。
9. **安全边界说明**：持有同一对象合法引用的人仍可共享 global_magic；
   进程仍可谎报 state；公平性策略继续作为兜底。
