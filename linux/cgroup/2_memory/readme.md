# 2. 内存限制：memory.max 与 cgroup OOM

> 本节代码：[main.c](./main.c)
> 上一节：[1. CPU 限制](../1_cpu/readme.md)
> 下一节：[3. 块设备 I/O 限制](../3_io/readme.md)

## 实验目标

- 在 cgroup v2 中启用 `memory` 控制器
- 用 `memory.max` 限制 cgroup 最大内存（默认 32 MiB）
- 子进程不断 `malloc` 并逐页写入，确保物理内存真正被计入 cgroup
- 观察超过 `memory.max` 后内核如何通过 cgroup OOM killer 杀死子进程
- 通过 `memory.events`、`memory.peak`、`memory.current` 验证限制生效
- 理解 Kubernetes `resources.limits.memory`、`OOMKilled` 与退出码 137

## 基础原理

### memory controller 管理哪些内存

cgroup v2 的 `memory` 控制器统计和限制 cgroup 内所有任务的：

- 匿名页（堆、栈、`malloc`/`mmap` 后实际触碰的内存）
- 文件页缓存（读写文件产生的 page cache）
- 内核内存（slab、page tables、socket buffer 等，部分计入 `memory.stat`）

注意：**page cache 也算在 cgroup 内存里**。一个进程虽然 RSS 不大，但如果它大量读写文件且缓存无法及时回收，也可能触发 `memory.max`。文件页通常可以被回收（丢弃缓存），匿名页如果没有 swap 就无法回收，只能触发 OOM。

### 关键文件

| 文件 | 作用 | 示例值 |
|------|------|--------|
| `memory.max` | 硬上限，单位字节或 `max`（不限制） | `33554432`（32 MiB） |
| `memory.high` | 软上限/节流阈值，超过后会积极回收并放慢分配，不直接 OOM | `max` 或字节数 |
| `memory.current` | 当前内存使用量 | `77824` |
| `memory.peak` | 历史峰值（Linux 5.19+） | `33554432` |
| `memory.stat` | 详细分类统计（`anon`、`file`、`kernel` 等） | 多行键值 |
| `memory.events` | 关键事件计数（达到限制、OOM 次数等） | 多行键值 |
| `memory.oom.group` | 设为 `1` 时，OOM 会杀死整个 cgroup 的所有任务 | `0` 或 `1` |
| `memory.swap.max` | 限制 cgroup 可使用的 swap | `max` 或字节数 |

创建子 cgroup 后：

```bash
cat /sys/fs/cgroup/k8s_cg_mem_12345/memory.max
# max

echo 32M > /sys/fs/cgroup/k8s_cg_mem_12345/memory.max
cat /sys/fs/cgroup/k8s_cg_mem_12345/memory.max
# 33554432

echo 32M > /sys/fs/cgroup/k8s_cg_mem_12345/memory.high
```

> `memory.max` 支持 `K`/`M`/`G` 后缀，也可以直接写整数字节。程序里统一写字节数，避免歧义。

### memory.events 字段

```bash
cat /sys/fs/cgroup/k8s_cg_mem_12345/memory.events
```

典型内容：

```text
low 0
high 0
max 35
oom 1
oom_kill 1
oom_group_kill 0
```

| 字段 | 含义 |
|------|------|
| `low` / `high` | 触及 `memory.low` / `memory.high` 的次数 |
| `max` | 触及 `memory.max` 的次数（尝试分配/回收时达到上限的次数） |
| `oom` | cgroup 进入 OOM 状态的次数 |
| `oom_kill` | 被 OOM killer 杀死的进程次数 |
| `oom_group_kill` | 整组被 OOM 杀死的次数（`memory.oom.group=1` 时） |

### 超过 memory.max 时发生什么

当 cgroup 尝试分配或触及新页面，而内存使用即将超过 `memory.max` 时：

```text
1. 内核先尝试回收该 cgroup 内的可回收内存（主要是文件页缓存）
2. 如果回收后仍然无法满足，触发 memcg OOM
3. OOM killer 在当前 cgroup 中选择一个进程，发送 SIGKILL
4. 进程立即死亡（SIGKILL 不能被捕获或忽略）
5. 如果 memory.oom.group=1，则杀死 cgroup 内所有进程，而不是只挑一个
```

这就是为什么实验里父进程一定要在 cgroup 外面：子进程被 OOM 杀死后，父进程还要负责 `waitpid()`、读取 `memory.events`、清理 cgroup。

### malloc 不等于真正占用物理内存

Linux 使用虚拟内存和按需分页（demand paging）：

```c
void *p = malloc(1024 * 1024);   /* 只是申请虚拟地址空间，可能还没分配物理页 */
memset(p, 0, 1024 * 1024);       /* 访问每一页，触发缺页异常，内核才真正分配物理页并计入 cgroup */
```

如果只 `malloc` 不访问，可能不会触发 cgroup 内存上限。本实验每分配 1 MiB 就逐页写入（每 4096 字节写一次），确保物理页被真正分配并计入 `memory.current`。

### malloc 失败还是 OOM 杀死？

在启用内存 overcommit 的常见配置下：

- 进程调用 `malloc()` 通常仍会成功，因为内核先承诺虚拟地址
- 真正访问页面触发缺页时，cgroup 发现没有内存可分配，触发 OOM killer
- 进程被 SIGKILL 杀死，`waitpid()` 看到 `WIFSIGNALED(status)` 且 `WTERMSIG(status) == SIGKILL`

在一些内核配置或内存不足到无法完成分配路径的情况下，`malloc()` 也可能直接返回 `NULL`。本实验代码对两种结果都做了处理，但预期是 OOM kill。

### memory.high 与 memory.max 的区别

| 限制 | 行为 | 结果 |
|------|------|------|
| `memory.high` | 超过后内核积极回收并节流（throttling），分配变慢 | 一般不会直接杀死进程，但性能下降；持续高压力可能最终触发 OOM |
| `memory.max` | 硬上限，无法回收满足时触发 cgroup OOM | 杀死 cgroup 内进程 |

`memory.high` 适合做“软限制/背压”，`memory.max` 是“最后防线”。

### cgroup v1 的对应关系

```bash
# v1 路径
/sys/fs/cgroup/memory/<group>/memory.limit_in_bytes
/sys/fs/cgroup/memory/<group>/memory.usage_in_bytes
/sys/fs/cgroup/memory/<group>/memory.max_usage_in_bytes
/sys/fs/cgroup/memory/<group>/memory.failcnt
/sys/fs/cgroup/memory/<group>/memory.oom_control
/sys/fs/cgroup/memory/<group>/tasks
```

CoolShell 文章中的写法：

```bash
mkdir /sys/fs/cgroup/memory/haoel
echo 64k > /sys/fs/cgroup/memory/haoel/memory.limit_in_bytes
echo <PID> > /sys/fs/cgroup/memory/haoel/tasks
```

v2 对应：

```bash
mkdir /sys/fs/cgroup/k8s_cg_mem_demo
echo 65536 > /sys/fs/cgroup/k8s_cg_mem_demo/memory.max
echo <PID> >> /sys/fs/cgroup/k8s_cg_mem_demo/cgroup.procs
```

> 注意：64 KiB 对现代动态链接程序来说可能连加载器/库都放不下，容易在 `exec` 阶段就被 OOM。本实验默认使用 32 MiB，既能稳定运行 libc，又能很快触发 OOM。

## 代码解读

### 1. 创建 cgroup 并设置 memory.max

程序流程与 CPU 实验相同：

```c
check_cgroup2_base(base);
enable_controller(base, "memory");
create_cgroup_dir(base, "mem", cgdir, sizeof(cgdir));
```

写入字节数：

```c
limit_bytes = (unsigned long long)limit_mb * CHUNK_BYTES;
snprintf(value, sizeof(value), "%llu", limit_bytes);
write_text("<cgdir>/memory.max", value);
```

默认 `32 MiB` 写入：

```text
33554432
```

然后重新读取 `memory.max` 打印，确认生效。

### 2. fork 子进程并用管道同步

```c
pipe(ready_pipe);
child = fork();
```

子进程启动后先在 `wait_for_parent_go()` 阻塞。父进程：

1. 把子进程 PID 写入 `cgroup.procs`
2. 写入管道字节 `'1'` 放行

否则子进程可能在进入 cgroup 之前就开始分配内存，导致统计不准确，甚至绕过限制。

### 3. 子进程逐 MiB 分配并触碰

```c
void *chunks[MAX_CHUNKS];
int chunks_n = 0;

for (int i = 0; i < MAX_CHUNKS; i++) {
    volatile unsigned char *p = malloc(CHUNK_BYTES);

    if (p == NULL) {
        printf("[子进程] 第 %d MiB malloc 返回 NULL...\n", chunks_n + 1);
        return 2;
    }
    chunks[chunks_n++] = (void *)p;

    /* 逐页写入，确保物理页真正被访问并计入 cgroup 内存 */
    for (size_t off = 0; off < CHUNK_BYTES; off += 4096) {
        p[off] = (unsigned char)((i + (int)(off / 4096)) & 0xff);
    }
}
```

说明：

- `CHUNK_BYTES = 1 MiB`
- 每次分配后立即写每一页（步长 4096），让 cgroup 记账增长
- 指针保存在 `chunks[]` 中，避免被优化或误释放
- `MAX_CHUNKS = 1024` 是安全上限（1 GiB）；正常在 32 MiB 时早就被 OOM kill 了，不会走到这里

### 4. 父进程收尸并读取统计

```c
while (waitpid(child, &status, 0) == -1) {
    if (errno != EINTR) { ... }
}

if (WIFSIGNALED(status)) {
    printf("被信号 %d（%s）终止\n", WTERMSIG(status), strsignal(WTERMSIG(status)));
}
```

随后读取 `memory.events`，解析出 `oom` 和 `oom_kill` 计数；再读取可选的 `memory.peak` 和 `memory.current`：

```c
unsigned long long peak = read_ull_file(cgdir, "memory.peak", &ok);
```

如果 `memory.peak` 不存在（旧内核），程序会跳过而不报错。

### 5. 清理

子进程已经死亡，cgroup 内没有任务，最后：

```c
kill_cgroup_tasks(cgdir);   /* 兜底；正常情况下已经没有任务 */
remove_cgroup_dir(cgdir);   /* rmdir，必要时重试等待内核释放 */
```

## 编译与运行

```bash
cd linux/cgroup/2_memory

gcc -Wall -Wextra -g main.c -o main

# 方式一：root
sudo ./main

# 限制为 64 MiB
sudo ./main --limit-mb 64

# 方式二：systemd 委托子树
BASE=/sys/fs/cgroup/user.slice/user-1000.slice/user@1000.service
./main --base "$BASE" --limit-mb 32
```

选项说明：

| 选项 | 作用 | 默认值 |
|------|------|--------|
| `-b`, `--base DIR` | cgroup v2 基目录 | `/sys/fs/cgroup` |
| `-m`, `--limit-mb N` | `memory.max` 上限，范围 8-512 MiB | `32` |
| `-h`, `--help` | 显示帮助 | - |

## 实测输出

在 Ubuntu 24.04、cgroup v2 环境中，使用 systemd 委托子树运行 `--limit-mb 32` 的结果（省略了中间重复的分配日志）：

```text
========== CGroup v2 内存限制实验 ==========
[父进程] PID=52038，计划设置 memory.max = 32 MiB
[cgroup] 使用 cgroup v2 基目录：/sys/fs/cgroup/user.slice/user-1000.slice/user@1000.service
[cgroup] 控制器 memory 已启用（/sys/fs/cgroup/user.slice/user-1000.slice/user@1000.service/cgroup.subtree_control）
[cgroup] 已创建 cgroup：/sys/fs/cgroup/user.slice/user-1000.slice/user@1000.service/k8s_cg_mem_52038
[cgroup] 默认 memory.max = max
[cgroup] 已设置 memory.max = 33554432（32 MiB = 33554432 字节）
[子进程] PID=52039 已启动，等待父进程配置 cgroup...
[cgroup] 已把 PID 52039 加入 cgroup.procs
[父进程] 等待子进程分配内存并触发 cgroup OOM...
[子进程] 开始每次分配并触碰 1 MiB（memory.max = 32 MiB）
[子进程] 已分配并触碰 1 MiB
[子进程] 已分配并触碰 2 MiB
...
[子进程] 已分配并触碰 28 MiB
[子进程] 已分配并触碰 30 MiB

[父进程] 子进程已退出：被信号 9（Killed）终止
[cgroup] memory.events：
           low 0
           high 0
           max 35
           oom 1
           oom_kill 1
           oom_group_kill 0
           sock_throttled 0
[cgroup] memory.peak = 33554432 字节（约 32.0 MiB）
[cgroup] memory.current = 77824 字节（约 0.1 MiB）
[结果] 验证成功：内存触及 memory.max，cgroup OOM killer 终止了子进程
[cgroup] 已写入 cgroup.kill=1，终止组内所有进程
[cgroup] 已删除 cgroup：/sys/fs/cgroup/user.slice/user-1000.slice/user@1000.service/k8s_cg_mem_52038
```

结果分析：

- 子进程在分配并触碰大约 30 MiB 后被内核杀死；具体最后打印到多少 MiB 取决于进程自身、libc 和内核开销，不一定是恰好 32 MiB
- `memory.peak` 达到 `33554432` 字节，正好是设置的 32 MiB 上限
- `memory.events` 中 `oom=1`、`oom_kill=1`，证明是 cgroup 内存 OOM 触发了杀死
- 退出信号是 `SIGKILL (9)`，对应 Kubernetes 中的 `OOMKilled` / 退出码 137
- 子进程死亡后 `memory.current` 降到 0.1 MiB，说明匿名内存已释放；cgroup 本身仍然存在，直到 `rmdir`

## 扩展实验

### 1. 观察 memory.high 的节流效果

把上限设得更大，同时把 `memory.high` 设小：

```bash
sudo mkdir /sys/fs/cgroup/k8s_mem_high_demo

# 硬上限 128 MiB，软上限 32 MiB
echo 128M | sudo tee /sys/fs/cgroup/k8s_mem_high_demo/memory.max
echo 32M  | sudo tee /sys/fs/cgroup/k8s_mem_high_demo/memory.high
```

再启动一个持续分配内存的进程并把它加入该 cgroup。你会观察到：

- 超过 32 MiB 后，内核开始更积极地回收缓存并节流分配
- 进程分配速度明显变慢，但不一定立刻死亡
- 如果内存压力继续增大并最终无法满足，超过 128 MiB 时仍会触发 OOM

### 2. 观察 memory.oom.group=1

```bash
echo 1 | sudo tee /sys/fs/cgroup/k8s_mem_group_demo/memory.oom.group
```

默认 `memory.oom.group=0`，cgroup OOM 时只选择一个进程杀死。设为 `1` 后，cgroup 内所有任务会一起被杀死，并计入 `memory.events` 的 `oom_group_kill`。这个选项适合“一个容器内所有进程同生共死”的场景。

### 3. 观察 memory.stat 的分类

在程序运行过程中（子进程被杀死之前）另开终端查看：

```bash
watch -n 0.5 cat /sys/fs/cgroup/k8s_cg_mem_<PID>/memory.stat
```

可以看到 `anon`、`file`、`kernel`、`slab` 等字段的变化。子进程不断写入匿名内存，主要增长的是 `anon`。

## 与 Kubernetes 的对应关系

### 1. limits.memory → memory.max

```yaml
resources:
  limits:
    memory: "128Mi"
```

Kubernetes 会把容器 cgroup 的 `memory.max` 设置为约 128 MiB（`134217728` 字节）。容器内所有进程（包括子进程）共享这个上限；超限时 cgroup OOM killer 杀死容器中的进程，容器主进程死亡后 kubelet 重启容器，`kubectl describe pod` 显示：

```text
Last State: Terminated
Reason: OOMKilled
Exit Code: 137
```

### 2. requests.memory 与 QoS

- `requests.memory` 主要用于调度器判断节点是否有足够内存
- 在标准配置下它**不是**硬限制；有 request 无 limit 的 Pod 可以使用节点上空闲内存
- 当启用 MemoryQoS 相关特性时，kubelet/运行时可能把 request 映射为 `memory.min`/`memory.low` 等保护值，具体取决于 Kubernetes 版本和特性门控
- Guaranteed QoS 要求 request = limit，OOM 时尽可能优先杀 Burstable/BestEffort

### 3. OOMKilled 不等于节点 OOM

- **容器 cgroup OOM**：只影响该容器 cgroup，节点其他 Pod 不受影响；这是设置 limit 的主要目的
- **节点 OOM**：如果 Pod 没有设置 limit 或宿主机本身内存耗尽，可能触发全局 OOM，影响不可控
- 生产中应为所有容器设置合理的 memory request/limit，并监控工作集内存（working set）与 OOM 事件

### 4. memory.max 包括 page cache

Kubernetes 容器内写文件产生的 page cache 也会计入 `memory.max`。当容器接近 limit 时，内核会回收可回收的文件缓存；如果匿名内存本身接近 limit，就可能 OOM。因此：

- 不能简单把容器 RSS 当作 `memory.current`
- 大量文件读写的工作负载需要预留足够的 limit 给 page cache
- 使用 `container_memory_working_set_bytes` 等指标观察更接近实际压力的情况

### 5. 容器运行时与 memory.oom.group

一些容器运行时会设置 `memory.oom.group=1`，以便一个容器内所有进程在 OOM 时一起被清理；是否设置取决于运行时版本和配置。无论是否设置，cgroup OOM 都是通过 SIGKILL 终止进程。

## 常见问题

| 现象 | 原因与处理 |
|------|------------|
| 子进程没有被 OOM 杀死，内存一直涨 | 可能只 `malloc` 没有触碰页面；本实验已逐页写入。还要检查 PID 是否在 cgroup.procs 中、`memory.max` 是否写入成功 |
| `memory.max` 写 `max` 后没限制 | `max` 表示不限制；请写入具体字节数，如 `33554432` |
| 程序很早就在 `exec` 阶段退出 | 内存上限太小，连动态链接器都不够；尝试 `--limit-mb 32` 或更大 |
| `memory.peak` 文件不存在 | 旧内核不支持（5.19 之前）；程序会跳过，不影响验证 |
| 退出码是 137 而不是信号 9 | 在 shell/Kubernetes 中通常看到 137（128 + 9）；C 程序的 `waitpid` 看到的是 `WIFSIGNALED` 为真且 `WTERMSIG` 为 `SIGKILL`（9） |
| 非 root 提示 `Permission denied` | 使用 `sudo`，或用 `--base` 指向委托的 cgroup 子树 |
| `memory.events` 中 `max` 很大 | 每次尝试超额分配/回收都可能增加 `max` 计数；关键是 `oom`/`oom_kill` 是否发生 |
| 子进程被杀死后 memory.current 不为 0 | 可能有少量内核/文件缓存残留或正在释放；通常会很快下降，cgroup 没有任务后即可删除 |

## 下一节

[3. 块设备 I/O 限制：io.max 与 dd 实验](../3_io/readme.md)
