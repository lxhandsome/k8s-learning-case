# 1. CPU 限制：cpu.max、cpu.weight 与 cpuset

> 本节代码：[main.c](./main.c)
> 上一节：[CGroup 学习笔记总览](../readme.md)
> 下一节：[2. 内存限制](../2_memory/readme.md)

## 实验目标

- 在 cgroup v2 中创建子 cgroup 并启用 `cpu` 控制器
- 用 `cpu.max` 把 CPU 使用量限制为指定百分比（默认 20%）
- 启动单线程忙循环子进程，把它加入 cgroup
- 通过 `cpu.stat` 观察实际 CPU 使用时间和限流统计
- 理解 `cpu.max`、`cpu.weight`、`cpuset` 的区别以及 Kubernetes 的 CPU request/limit

## 基础原理

### cpu.max：CPU 带宽硬上限

cgroup v2 的 `cpu.max` 文件格式：

```text
<quota> <period>
```

| 字段 | 单位 | 含义 |
|------|------|------|
| `quota` | 微秒 | 每个周期内该 cgroup 最多能使用的 CPU 时间；`max` 表示不限制 |
| `period` | 微秒 | 调度周期，默认 100000（100ms），范围 1000-1000000 |

默认值：

```bash
cat /sys/fs/cgroup/k8s_cg_cpu_12345/cpu.max
# max 100000
```

例子：

| cpu.max 内容 | 含义 |
|--------------|------|
| `max 100000` | 不限制 |
| `20000 100000` | 每 100ms 最多运行 20ms，即单核的 20% |
| `50000 100000` | 单核的 50% |
| `100000 100000` | 单核的 100%（1 个 CPU） |
| `200000 100000` | 2 个 CPU 的配额，多线程可以同时使用两个核 |
| `5000 100000` | 单核的 5% |

`quota` 是**整个 cgroup 内所有进程和线程共享的总额度**：

- 如果 cgroup 里只有一个单线程忙循环，20% 配额表现为进程大约每 100ms 运行 20ms
- 如果 cgroup 里有 5 个线程，20% 配额仍然是总共 20%，5 个线程分摊
- 如果配额是 `200000 100000`（2 个 CPU），两个线程可以各跑满一个核

### cpu.max 的限流过程

Linux CFS 调度器按 period 统计 cgroup 的运行时间：

```text
period = 100ms，quota = 20ms

时间轴（每 100ms 一个周期）：
[ 运行 20ms ][ 被节流 80ms ][ 运行 20ms ][ 被节流 80ms ] ...
```

被节流期间，任务处于可运行状态但不能上 CPU，直到下一个 period 开始。统计文件 `cpu.stat` 会记录：

```bash
cat /sys/fs/cgroup/k8s_cg_cpu_12345/cpu.stat
```

常见字段：

| 字段 | 含义 |
|------|------|
| `usage_usec` | cgroup 累计使用的 CPU 时间（微秒），包含所有任务 |
| `user_usec` | 用户态 CPU 时间 |
| `system_usec` | 内核态 CPU 时间 |
| `nr_periods` | 已经过的周期数 |
| `nr_throttled` | 发生限流的周期数 |
| `throttled_usec` | 任务因限流被迫等待的总时间（微秒） |

### cpu.weight：按比例分配，不是上限

`cpu.weight` 控制的是**竞争时的相对权重**：

- 范围 1-10000，默认 100
- 只有多个 cgroup 同时有可运行任务、争抢同一个父 cgroup 的 CPU 时才生效
- 如果系统中没有其他负载，一个权重很低的 cgroup 仍然可以用满 CPU
- 因此 `cpu.weight` 是“软分配”，`cpu.max` 是“硬上限”

例如同一父 cgroup 下两个子 cgroup：

```text
A: cpu.weight = 100
B: cpu.weight = 300
```

两者同时忙时，大致按 1:3 分配 CPU，B 获得约 75%，A 获得约 25%。

### cpuset：绑定 CPU 核

`cpuset` 控制器可以把 cgroup 绑定到指定 CPU 核和内存节点：

```bash
echo "0,1" > /sys/fs/cgroup/k8s_cg_demo/cpuset.cpus
echo "0"   > /sys/fs/cgroup/k8s_cg_demo/cpuset.mems
```

需要先在父 cgroup 的 `cgroup.subtree_control` 中启用 `+cpuset`，并且写入的核必须在父 cgroup 允许范围内。宿主机有 12 个逻辑 CPU 时，`cpuset.cpus` 可以写 `0-11` 的子集。

### cgroup v1 的对应关系

CoolShell 文章基于 cgroup v1，Ubuntu 14.04 上的文件是：

```bash
# CPU 配额
/sys/fs/cgroup/cpu/<group>/cpu.cfs_quota_us
/sys/fs/cgroup/cpu/<group>/cpu.cfs_period_us

# CPU 权重
/sys/fs/cgroup/cpu/<group>/cpu.shares

# CPU 核绑定
/sys/fs/cgroup/cpuset/<group>/cpuset.cpus

# 加入进程
/sys/fs/cgroup/cpu/<group>/tasks
```

文章中的操作：

```bash
echo 20000 > /sys/fs/cgroup/cpu/haoel/cpu.cfs_quota_us
echo 3529  >> /sys/fs/cgroup/cpu/haoel/tasks
```

在 v1 中 quota 和 period 是两个文件，默认 `cpu.cfs_period_us` 是 100000，所以写 20000 就是 20%。

v2 把它们合并成 `cpu.max`：

```bash
echo "20000 100000" > /sys/fs/cgroup/k8s_cg_cpu_xxx/cpu.max
echo <PID> >> /sys/fs/cgroup/k8s_cg_cpu_xxx/cgroup.procs
```

> 注意：v1 的 `tasks` 可以按线程 TID 分别把线程加入不同 cgroup；v2 默认用 `cgroup.procs` 迁移整个进程，线程级控制通过 `cgroup.threads` + threaded cgroup 完成。文章里的多线程示例是每个线程用 `syscall(SYS_gettid)` 把自己写入 `tasks`。

## 核心流程：CPU 限制如何真正对子进程生效（精髓）

> 整个实验最关键的是**操作顺序和进程迁移时机**，而不是某一行 C 代码。
> 一句话记忆：
> **检查控制器 → 父 cgroup 下发 `+cpu` → 创建子 cgroup → 设置 `cpu.max` → fork 子进程并让它阻塞等待 → 写 `cgroup.procs` 迁移子进程 → 通知子进程开始工作 → 读 `cpu.stat` → `cgroup.kill` 清理。**

假设基目录是 `BASE=/sys/fs/cgroup`（如果使用 systemd 委托子树，把 `BASE` 换成对应路径）。

### 1. 检查基目录的可用控制器

```bash
cat "$BASE/cgroup.controllers"
# 示例：cpuset cpu io memory hugetlb pids rdma misc dmem
```

确认列表中有 `cpu`。

注意：`cgroup.controllers` 是**只读的可用控制器清单**，不是开关。它表示这个 cgroup（以及它的子 cgroup）可以使用哪些控制器：

- 根 cgroup 的列表来自内核支持的控制器
- 普通用户委托子树（如 `user@1000.service`）的列表来自上级 cgroup 下发的控制器

### 2. 向基目录下发 cpu 控制器

```bash
cat "$BASE/cgroup.subtree_control"
# 如果输出中没有 cpu：
echo "+cpu" | sudo tee "$BASE/cgroup.subtree_control"
```

含义：允许 `$BASE` 的**子 cgroup** 使用 `cpu` 控制器。

几个细节：

- 写入时用 `+cpu`，`+` 是“启用/添加”的操作符，不会被保存在文件里
- 读回来只显示 `cpu`，没有 `+`
- 如果已经启用，再写 `+cpu` 是幂等的，状态不变；代码里会先检查，已启用就跳过
- 写入对象是**基目录**（父 cgroup）的 `cgroup.subtree_control`，不是新建子 cgroup 的

### 3. 创建子 cgroup

```bash
sudo mkdir "$BASE/k8s_cg_cpu_demo"
```

因为父级已经下发 `cpu`，新建的子目录里会自动出现：

```text
cpu.max
cpu.stat
cpu.weight
cpu.pressure
...
```

如果父级没有下发 `cpu`，子目录里就不会有 `cpu.max` 等文件。

### 4. 设置子 cgroup 的 CPU 限制

```bash
echo "20000 100000" | sudo tee "$BASE/k8s_cg_cpu_demo/cpu.max"
```

含义：每 100000 微秒（100ms）最多运行 20000 微秒（20ms），即单核的 20%。

这里设置的是**子 cgroup 自己**的 `cpu.max`。不需要再往子 cgroup 的 `cgroup.subtree_control` 写 `+cpu`：

- 子 cgroup 自己的限制文件来自父级下发的控制器
- 只有以后还想在它下面创建“孙子 cgroup”时，才需要往它的 `cgroup.subtree_control` 写 `+cpu`
- 而且非根 cgroup 一旦开启 `subtree_control`，按 no-internal-process 规则，它自己就不能直接挂进程了

### 5. fork 子进程，并让子进程阻塞等待

父进程调用 `pipe()` 创建管道，再调用 `fork()`。

关键点：**子进程刚 `fork()` 出来时仍然属于父进程原来的 cgroup**，因为子进程继承父进程的 cgroup 成员关系，还没有被迁移到刚创建的子 cgroup。

所以子进程不能立刻开始跑忙循环，而是：

```c
close(ready_pipe[1]);          /* 子进程只读，不写 */
wait_for_parent_go(ready_pipe[0]);  /* 阻塞在 read() 上 */
```

此时子进程睡眠等待，不消耗 CPU，也不知道限制是否已经配置好。

### 6. 把子进程迁移到新 cgroup

父进程把子进程 PID 写入新 cgroup 的 `cgroup.procs`：

```bash
echo <child_pid> | sudo tee "$BASE/k8s_cg_cpu_demo/cgroup.procs"
```

内核会把子进程迁移到 `k8s_cg_cpu_demo` 这个 cgroup 中：

- `cgroup.procs` 以进程为单位迁移，子进程的所有线程都会一起迁移
- 父进程**不**写入，自己留在 cgroup 外面
- 父进程留在外面，才能用 `cpu.stat` 观察、用 `cgroup.kill` 清理，同时父进程自己的 CPU 消耗不会算进实验 cgroup

### 7. 通知子进程开始工作

父进程向管道写入一个字节：

```c
signal_child_go(ready_pipe[1]);   /* write '1' */
```

子进程的 `read()` 返回，读到 `'1'`，从 `cpu_worker()` 的等待点继续执行，进入：

```c
volatile unsigned long long counter = 0;
for (;;) {
    counter++;
}
```

此时子进程已经在目标 cgroup 内，所以它接下来消耗的每一段 CPU 时间都会计入 `k8s_cg_cpu_demo`，并被 `cpu.max` 限制。

**为什么必须“先迁移，再通知”：**

如果先通知子进程开始，再写 `cgroup.procs`，会出现竞态：

```text
子进程已经开始忙循环 -> 但还没被加入新 cgroup
-> 这段时间的 CPU 算在原来的 cgroup 里
-> 不受新 cgroup 的 cpu.max 限制，测量结果失真
```

管道同步就是一道“闸门”，保证限制配置和迁移完成之后，子进程才开始消耗 CPU。

### 8. 父进程观察与清理

父进程留在 cgroup 外读取 `cpu.stat` 的增量：

```text
<cgdir>/cpu.stat 中的 usage_usec
```

测量完成后：

```bash
echo 1 | sudo tee "$BASE/k8s_cg_cpu_demo/cgroup.kill"
```

内核向 cgroup 内所有任务发送 SIGKILL，子进程从死循环中被终止；父进程再 `waitpid()` 回收子进程，并 `rmdir` 删除空 cgroup。

### 完整时序图

```text
父进程（cgroup 外）                         子进程（先在原 cgroup，后被迁移）

1. mkdir 子 cgroup
2. echo 20000 100000 > cpu.max
3. pipe() 创建 ready_pipe
4. fork() ---------------------------------> fork() 返回 0
                                             close(写端 ready_pipe[1])
                                             read(ready_pipe[0]) 阻塞等待
5. close(读端 ready_pipe[0])
6. echo child_pid > cgroup.procs
   （内核把子进程迁移到新 cgroup）
7. write '1' > ready_pipe[1] --------------> read() 返回 '1'
                                             close(读端已关闭)
                                             进入 CPU 忙循环
                                             （已在目标 cgroup 内，受 cpu.max 限制）
8. sleep 200ms 让调度稳定
9. 读取 cpu.stat（before）
10. 观测 3000ms
11. 读取 cpu.stat（after），计算使用率
12. echo 1 > cgroup.kill ------------------> 收到 SIGKILL，退出
13. waitpid(child) 回收子进程
14. rmdir 删除 cgroup
```

### 对应到 `main.c`

| 流程步骤 | 代码位置 / 函数 |
|----------|------------------|
| 检查基目录是 cgroup v2 | `check_cgroup2_base()` |
| 检查并下发 `cpu` 控制器 | `enable_controller(base, "cpu")` |
| 创建子 cgroup | `create_cgroup_dir(base, "cpu", ...)` |
| 写入 `cpu.max` | `write_text(path, value)`，其中 `path` 是 `<cgdir>/cpu.max` |
| 创建管道、fork 子进程 | `pipe(ready_pipe)`、`fork()` |
| 子进程阻塞等待 | `cpu_worker()` → `wait_for_parent_go()` |
| 父进程迁移子进程 | `attach_pid(cgdir, child)` → 写 `<cgdir>/cgroup.procs` |
| 父进程通知子进程 | `signal_child_go(ready_pipe[1])` |
| 父进程读取统计 | `read_cpu_stat()` 读取 `<cgdir>/cpu.stat` |
| 杀死并清理 | `kill_cgroup_tasks()` 写 `cgroup.kill=1`、`waitpid()`、`remove_cgroup_dir()` |

### 最容易混淆的几个点

1. **`cgroup.controllers` vs `cgroup.subtree_control`**
   - `cgroup.controllers`：只读，当前 cgroup **可用的**控制器清单
   - `cgroup.subtree_control`：可写，决定把哪些控制器**下发给子 cgroup**
   - 往后者写 `+cpu`，是在给**子 cgroup** 开启 CPU 控制器接口；读回来只显示 `cpu`

2. **子进程刚 `fork()` 出来不在新 cgroup 里**
   - 它继承父进程当前的 cgroup
   - 必须由父进程把它的 PID 写入新 cgroup 的 `cgroup.procs`，迁移才发生

3. **必须在子进程开始耗 CPU 前完成迁移**
   - `fork()` → 子进程阻塞 → 父进程迁移 → 父进程放行
   - 这个顺序消除了“限制还没生效就先跑了一段”的竞态

4. **不需要在子 cgroup 里再次启用 `+cpu`**
   - 新建的子 cgroup 直接拥有 `cpu.max` 等控制文件
   - 只有要创建孙子 cgroup 时才需要在子 cgroup 的 `cgroup.subtree_control` 中启用，并注意 no-internal-process 规则

## 代码解读

### 1. 解析参数与检查 cgroup v2

程序支持：

```text
--base DIR       cgroup v2 基目录，默认 /sys/fs/cgroup
--percent N      CPU 配额百分比，1-100，默认 20
```

启动时用 `statfs()` 检查基目录的文件系统类型是否为 `CGROUP2_SUPER_MAGIC`，避免把 v1 目录当成 v2 目录使用：

```c
struct statfs sfs;

if (statfs(base, &sfs) == -1) { ... }
if (sfs.f_type != CGROUP2_SUPER_MAGIC) {
    fprintf(stderr, "[cgroup] %s 不是 cgroup v2（unified hierarchy）文件系统\n", base);
    return -1;
}
```

### 2. 启用 cpu 控制器

读取基目录的 `cgroup.controllers`，确认支持 `cpu`；再读取 `cgroup.subtree_control`，如果还没有 `cpu`，就写入 `+cpu`：

```c
/* 第一步：读取 cgroup.controllers，确认内核提供 cpu 控制器 */
read_text(controllers_path, buf, sizeof(buf));
if (!token_present(buf, "cpu")) {
    fprintf(stderr, "[cgroup] 基目录没有提供控制器 cpu；可用控制器：%s\n", buf);
    return -1;
}

/* 第二步：读取 cgroup.subtree_control，若未启用则写 +cpu */
read_text(subtree_path, buf, sizeof(buf));
if (!token_present(buf, "cpu")) {
    write_text(subtree_path, "+cpu");
}
```

只有父 cgroup 下发了 `cpu` 控制器，之后创建的子 cgroup 才会出现 `cpu.max` 和 `cpu.stat`。

### 3. 创建子 cgroup 并写入 cpu.max

```c
mkdir(cgdir, 0755);
```

目录名使用 `k8s_cg_cpu_<父进程PID>`，冲突时追加序号。随后设置配额：

```c
#define CPU_PERIOD_US 100000

quota_us = percent * CPU_PERIOD_US / 100;
snprintf(value, sizeof(value), "%d %d", quota_us, CPU_PERIOD_US);
write_text(path, value);
```

默认 20% 时写入：

```text
20000 100000
```

程序会把写入后的 `cpu.max` 重新读出来打印，确认内核接受了配置。

### 4. fork 子进程并用管道同步

```c
pipe(ready_pipe);
child = fork();
```

子进程继承管道读端，等待父进程写入一个字节；父进程在完成以下操作前不会通知子进程开始：

1. 把子进程 PID 写入 `cgroup.procs`
2. 确认写入成功
3. 往管道写 `'1'`

这样避免了子进程在限制生效前先跑一段忙循环。

把 PID 加入 cgroup：

```c
snprintf(text, sizeof(text), "%d", (int)pid);
write_text(path, text);
```

其中 `path` 是：

```text
<cgdir>/cgroup.procs
```

### 5. 子进程忙循环

```c
static int cpu_worker(int ready_fd)
{
    printf("[子进程] PID=%d 已启动，等待父进程配置 cgroup...\n", (int)getpid());
    if (wait_for_parent_go(ready_fd) == -1) {
        return 1;
    }

    printf("[子进程] 开始单线程 CPU 忙循环（volatile 累加，不 sleep）\n");
    volatile unsigned long long counter = 0;
    for (;;) {
        counter++;
    }
    return 0;
}
```

`volatile` 防止编译器把空循环优化掉。这里不使用多线程，方便精确对应“单核 20%”的预期结果。

### 6. 用 cpu.stat 计算实际使用率

父进程等待 200ms 让子进程进入忙循环，然后记录：

```c
clock_gettime(CLOCK_MONOTONIC, &t0);
read_cpu_stat(cgdir, &before);

sleep_ms(3000);

read_cpu_stat(cgdir, &after);
clock_gettime(CLOCK_MONOTONIC, &t1);
```

计算公式：

```text
实际 CPU 使用率 = (after.usage_usec - before.usage_usec) / (t1 - t0) * 100%
```

由于单线程最多只能占满 1 个核，分母用墙上时间（wall time）微秒即可直接得到“单核百分比”。

### 7. 清理

先用 `cgroup.kill` 杀掉子进程，再 `waitpid()` 回收，最后 `rmdir()` 删除空的 cgroup：

```c
write_text("<cgdir>/cgroup.kill", "1");
waitpid(child, NULL, 0);
rmdir(cgdir);
```

如果内核不支持 `cgroup.kill`，程序会退化为读取 `cgroup.procs` 并逐个发送 SIGKILL。

## 编译与运行

```bash
cd linux/cgroup/1_cpu

gcc -Wall -Wextra -g main.c -o main

# 方式一：root 在 /sys/fs/cgroup 下创建子 cgroup
sudo ./main

# 指定 50% CPU
sudo ./main --percent 50

# 方式二：使用 systemd 委托给当前用户的 cgroup 子树
BASE=/sys/fs/cgroup/user.slice/user-1000.slice/user@1000.service
./main --base "$BASE" --percent 20
```

选项说明：

| 选项 | 作用 | 默认值 |
|------|------|--------|
| `-b`, `--base DIR` | cgroup v2 基目录 | `/sys/fs/cgroup` |
| `-p`, `--percent N` | CPU 配额百分比，1-100 | `20` |
| `-h`, `--help` | 显示帮助 | - |

非 root 直接运行默认基目录时的提示：

```text
[cgroup] 创建目录失败 /sys/fs/cgroup/k8s_cg_cpu_12345：Permission denied
         请使用 sudo 运行，或把 --base 指向委托给当前用户的 cgroup v2 子树。
```

## 实测输出

在 Ubuntu 24.04、cgroup v2、12 个逻辑 CPU 的环境中，使用 systemd 委托子树运行 `--percent 20` 的结果：

```text
========== CGroup v2 CPU 限制实验 ==========
[父进程] PID=51996，目标 CPU 使用率：20%
[cgroup] 使用 cgroup v2 基目录：/sys/fs/cgroup/user.slice/user-1000.slice/user@1000.service
[cgroup] 控制器 cpu 已启用（/sys/fs/cgroup/user.slice/user-1000.slice/user@1000.service/cgroup.subtree_control）
[cgroup] 已创建 cgroup：/sys/fs/cgroup/user.slice/user-1000.slice/user@1000.service/k8s_cg_cpu_51996
[cgroup] 默认 cpu.max = max 100000
[cgroup] 已设置 cpu.max = 20000 100000（20% ≈ 0.20 个 CPU）
[子进程] PID=51997 已启动，等待父进程配置 cgroup...
[cgroup] 已把 PID 51997 加入 cgroup.procs
[子进程] 开始单线程 CPU 忙循环（volatile 累加，不 sleep）

[结果] 观测窗口：3.000 秒
[结果] cgroup 使用 CPU 时间：0.600 秒，实际 CPU 使用率约 20.0%（配额 20%）
[结果] cpu.stat 增量：usage_usec=+600447，nr_periods=+30，nr_throttled=+30，throttled_usec=+2400307
[结果] 验证成功：单线程忙循环被 cpu.max 限制在约 20% CPU
[cgroup] 已写入 cgroup.kill=1，终止组内所有进程
[cgroup] 已删除 cgroup：/sys/fs/cgroup/user.slice/user-1000.slice/user@1000.service/k8s_cg_cpu_51996
```

结果分析：

- 观测窗口 3 秒，cgroup 只用了 0.600 秒 CPU 时间，约 20.0%
- 3 秒 ÷ 100ms = 30 个 period，`nr_periods=30`
- 每个周期都发生了限流，`nr_throttled=30`
- `throttled_usec=2400307` 约等于 3.000s - 0.600s = 2.4s，即任务等待下一个周期的累计时间
- 如果去掉 `cpu.max`，单线程忙循环会接近 100% CPU

可以再试一次 `--percent 50`，预期使用率约 50%；`--percent 100` 预期约 100%。

## 与 Kubernetes 的对应关系

### 1. limits.cpu → cpu.max

例如 Pod 配置：

```yaml
resources:
  limits:
    cpu: "200m"
```

`200m` 表示 0.2 个 CPU，在 cgroup v2 中对应：

```text
cpu.max = 20000 100000
```

容器内如果运行单线程忙循环，就会被限制在 20% CPU。`250m` 对应 `25000 100000`。

### 2. requests.cpu → cpu.weight

`requests.cpu` 主要影响：

- 调度器把 Pod 放到哪个节点
- 节点资源紧张时 cgroup 之间的 CPU 权重分配

kubelet/容器运行时会根据 CPU request 计算 `cpu.weight`，它不是硬上限：如果节点空闲，Burstable Pod 可以使用超过 request 的 CPU，直到达到 limit 或节点容量。

### 3. CPU 节流（throttling）

Kubernetes 监控里常见的指标：

```text
container_cpu_cfs_throttled_periods_total
container_cpu_cfs_periods_total
```

它们对应 `cpu.stat` 中 `nr_throttled` 和 `nr_periods` 的增量。如果应用延迟抖动且 throttled 比例很高，可能需要：

- 提高 CPU limit
- 检查 limit 是否过低
- 检查应用线程数和 CPU 使用模式

### 4. cpuset 与静态 CPU 管理

Kubernetes 的 CPU Manager 的 `static` 策略可以为 Guaranteed Pod 分配独占 CPU 核，底层会使用 `cpuset.cpus`，适合对延迟敏感、需要避免 CPU 竞争的工作负载。

## 常见问题

| 现象 | 原因与处理 |
|------|------------|
| `/sys/fs/cgroup/cpu.max` 不存在 | 根 cgroup 不提供限制文件；请创建子 cgroup，或在正确的子 cgroup 中操作 |
| 非 root 运行提示 `Permission denied` | 使用 `sudo`，或用 `--base` 指向 systemd 委托给当前用户的 cgroup 子树 |
| 写 `cgroup.subtree_control` 返回 `EBUSY` | 父 cgroup 直接挂有进程，违反 no-internal-process 规则；先把进程移到子 cgroup |
| `cpu.max` 写入失败 `Invalid argument` | 格式或范围不对：检查 `quota period` 两个值，quota 为正整数或 `max`，period 必须在 1000-1000000 微秒之间 |
| 实际使用率略高于设定值 | 统计窗口边界、短时间突发、内核调度误差会造成小幅偏差；长期平均应接近 quota/period |
| 进程还能跑满一个核 | 检查是否成功把 PID 写入了 `cgroup.procs`，以及 `cpu.max` 是否真的写入到目标 cgroup |
| 多线程程序使用率超过 20% | quota 是整个 cgroup 的总额度；`20000 100000` 仍然是 20%，不会按线程翻倍；如果写的是 `200000 100000` 则允许使用 2 个核 |
| `--percent 100` 仍是 100% | 这是正常的：`100000 100000` 允许单线程跑满一个核 |
| 不同机器实测有差异 | 虚拟机 steal time、内核版本、CPU 频率、系统负载都会影响短时间测量；以 `cpu.stat` 的 `usage_usec` 为准更可靠 |

## 下一节

[2. 内存限制：memory.max 与 cgroup OOM](../2_memory/readme.md)
