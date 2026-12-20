# 4. PIDs 限制：pids.max 与 fork bomb 防护

> 本节代码：[main.c](./main.c)
> 上一节：[3. 块设备 I/O 限制](../3_io/readme.md)
> 返回：[CGroup 学习笔记总览](../readme.md)

## 实验目标

- 在 cgroup v2 中启用 `pids` 控制器
- 用 `pids.max` 限制 cgroup 内的任务数量
- 观察子进程不断 `fork()` 时，达到上限后内核返回 `EAGAIN`
- 通过 `pids.current`、`pids.events` 验证限制生效
- 理解 `pids.max` 与 PID namespace 的区别，以及容器运行时如何防护 fork bomb
- 学会用 `cgroup.kill` 清理 fork 出来的整棵进程树

## 基础原理

### pids controller 统计什么

`pids` 控制器限制的是 cgroup 中的 **task 数量**：

- 一个进程算 1 个 task
- 一个线程也算 1 个 task
- 一个有多线程的进程会占用 `线程数 + 1` 个名额（主线程也算一个 task）
- fork 创建的子进程、pthread_create 创建的线程，都会计入同一个 cgroup 的 `pids.current`

关键文件：

| 文件 | 作用 |
|------|------|
| `pids.max` | 允许的最大 task 数；`max` 表示不限制（默认） |
| `pids.current` | 当前 task 数 |
| `pids.peak` | 历史峰值（较新内核） |
| `pids.events` | 事件计数，主要是 `max`：因达到上限而失败次数 |

### 达到 pids.max 会发生什么

在 cgroup 内调用 `fork()` / `clone()` 创建新任务时，如果已经达到 `pids.max`：

- 内核拒绝创建新任务
- `fork()` 返回 `-1`，`errno = EAGAIN`（`Resource temporarily unavailable`，errno 11）
- 现有进程不受影响，继续运行
- 每次失败会累加 `pids.events` 中的 `max` 计数（`max 1` 表示失败过一次）

注意：`pids.max` **不会**隔离 PID 编号。它是资源限制，不是 PID namespace：

| 机制 | 作用 | 影响的文件 |
|------|------|------------|
| `pids.max`（cgroup） | 限制 cgroup 内最多有多少个任务 | `pids.max`、`pids.current`、`pids.events` |
| PID namespace（`CLONE_NEWPID`） | 隔离进程看到的 PID 编号空间，容器内 init 是 PID 1 | `/proc`、`getpid()` 视图 |
| `kernel.pid_max` | 整个系统全局 PID 编号上限 | `/proc/sys/kernel/pid_max` |

两者是正交的：一个容器可以同时拥有独立 PID namespace 和 `pids.max` 限制。

### fork bomb 与 cgroup 防护

典型的 fork bomb：

```bash
:(){ :|:& };:
```

它不断 fork 自身，短时间内创建大量进程，没有限制时可能耗尽整个系统的进程表和内存。

如果 fork bomb 运行在一个 `pids.max=50` 的 cgroup 中：

- 最多只有 50 个 task 能存活
- 后续 `fork()` 全部返回 `EAGAIN`
- 宿主机和其他容器不受影响
- 再配合 `cpu.max` 限制 CPU，影响进一步减小

不过，持续失败的 fork 循环仍然会消耗 CPU，实际生产中还会配合 CPU 限制、安全策略、运行时保护等。

### pids.max 是层级限制

- 子 cgroup 的 `pids.max` 不能超过父 cgroup 的有效可用额度
- 父 cgroup 已经占用的任务数也会计入约束
- 容器运行时通常在 Pod/容器 cgroup 上设置 `pids.max`，避免单个容器耗尽节点任务数

### cgroup.kill：清理整棵子树

本实验的子进程会 fork 出很多 `pause()` 状态的子进程。只杀 worker 进程不能保证子进程退出，因此使用 cgroup v2 的 `cgroup.kill`：

```bash
echo 1 > /sys/fs/cgroup/k8s_cg_pids_<pid>/cgroup.kill
```

效果：

- 对 cgroup 及其所有子 cgroup 中的任务发送 SIGKILL
- 一次操作清理整棵进程树
- 内核 5.14+ 支持；更旧内核没有此文件

代码中做了兼容处理：如果 `cgroup.kill` 不存在，则读取 `cgroup.procs` 并逐个发送 SIGKILL。

### cgroup v1 的对应关系

cgroup v1 的 pids 控制器：

```text
/sys/fs/cgroup/pids/<group>/pids.max
/sys/fs/cgroup/pids/<group>/pids.current
/sys/fs/cgroup/pids/<group>/pids.events
/sys/fs/cgroup/pids/<group>/tasks
```

v2 路径是：

```text
/sys/fs/cgroup/<group>/pids.max
/sys/fs/cgroup/<group>/pids.current
/sys/fs/cgroup/<group>/pids.events
/sys/fs/cgroup/<group>/cgroup.procs
```

### 为什么成功次数是 max - 1

实验中 `pids.max = 20`，但 worker 自己也在同一个 cgroup 内：

```text
worker 自身：1 个 task
还能创建的子进程：20 - 1 = 19 个
第 20 次 fork：达到 20 个 task，失败，errno = EAGAIN
```

所以预期输出是：

```text
成功 19 次，第 20 次失败（EAGAIN）
pids.current = 20
pids.events: max 1
```

## 代码解读

### 1. 创建 cgroup 并设置 pids.max

```c
check_cgroup2_base(base);
enable_controller(base, "pids");
create_cgroup_dir(base, "pids", cgdir, sizeof(cgdir));

snprintf(value, sizeof(value), "%d", max_pids);
write_text("<cgdir>/pids.max", value);
```

默认 `--max 20`，写入：

```text
20
```

再读回 `pids.max` 打印确认。

### 2. fork worker 并同步

使用两条管道：

- `ready_pipe`：父进程通知 worker “限制已生效，可以开始 fork”
- `result_pipe`：worker 把 fork 统计结果（成功次数、尝试次数、失败 errno）传回父进程

```c
struct fork_result {
    int success;
    int attempts;
    int failed_errno;
};
```

父进程先创建管道、`fork()` 出 worker，然后：

1. 把 worker PID 写入 `cgroup.procs`
2. 往 `ready_pipe` 写一个字节放行
3. 从 `result_pipe` 读取 worker 的统计结果

### 3. worker 不断 fork

```c
attempts = max_pids + EXTRA_ATTEMPTS;  /* EXTRA_ATTEMPTS = 5 */

for (int i = 0; i < attempts; i++) {
    result.attempts++;
    child = fork();
    if (child == -1) {
        result.failed_errno = errno;
        break;
    }
    if (child == 0) {
        close(ready_fd);
        close(result_fd);
        for (;;) {
            pause();
        }
    }
    result.success++;
}
```

- 子进程分支关闭不需要的管道文件描述符，然后 `pause()` 永久等待（不占 CPU），保持存活以占据 `pids.current` 名额
- 父/worker 分支记录成功次数；达到上限后 `fork()` 失败，`errno` 被记录为 `EAGAIN`
- 为了安全，worker 最多尝试 `pids.max + 5` 次；即使限制没有生效，也不会无限 fork

### 4. 父进程读取 pids.current 和 pids.events

worker 写完结果后会 `pause()` 等待，此时它的子进程都还活着。父进程读取：

```c
read_text("<cgdir>/pids.current", ...);
read_text("<cgdir>/pids.events", ...);
```

预期：

```text
pids.current = 20
pids.events:
max 1
```

### 5. 验证条件

```c
if (result.failed_errno == EAGAIN &&
    result.success == max_pids - 1 &&
    (!current_ok || pids_current == (unsigned long long)max_pids)) {
    printf("[结果] 验证成功：...");
}
```

只要内核返回 `EAGAIN`、成功次数等于 `max - 1`、当前任务数等于 `max`，就说明限制生效。

### 6. 用 cgroup.kill 清理并删除 cgroup

```c
kill_cgroup_tasks(cgdir);        /* 写 cgroup.kill=1，杀掉 worker 和所有子进程 */
while (waitpid(worker, &status, 0) == -1 && errno == EINTR) {}
remove_cgroup_dir(cgdir);        /* 重试 rmdir 直到子进程退出完毕 */
```

子进程被 SIGKILL 后由系统回收；`rmdir` 可能在最初几次返回 `EBUSY`，因为内核还在处理进程退出，代码会以 20ms 间隔重试最多 2 秒。

## 编译与运行

```bash
cd linux/cgroup/4_pids

gcc -Wall -Wextra -g main.c -o main

# 方式一：root
sudo ./main

# 指定上限为 10
sudo ./main --max 10

# 方式二：systemd 委托子树
BASE=/sys/fs/cgroup/user.slice/user-1000.slice/user@1000.service
./main --base "$BASE" --max 20
```

选项说明：

| 选项 | 作用 | 默认值 |
|------|------|--------|
| `-b`, `--base DIR` | cgroup v2 基目录 | `/sys/fs/cgroup` |
| `-n`, `--max N` | `pids.max` 上限，范围 2-100 | `20` |
| `-h`, `--help` | 显示帮助 | - |

## 实测输出

在 Ubuntu 24.04、cgroup v2 环境中，使用 systemd 委托子树运行 `--max 20` 的结果：

```text
========== CGroup v2 PIDs 限制实验 ==========
[父进程] PID=52065，计划设置 pids.max = 20
[cgroup] 使用 cgroup v2 基目录：/sys/fs/cgroup/user.slice/user-1000.slice/user@1000.service
[cgroup] 控制器 pids 已启用（/sys/fs/cgroup/user.slice/user-1000.slice/user@1000.service/cgroup.subtree_control）
[cgroup] 已创建 cgroup：/sys/fs/cgroup/user.slice/user-1000.slice/user@1000.service/k8s_cg_pids_52065
[cgroup] 默认 pids.max = max
[cgroup] 已设置 pids.max = 20
[子进程] PID=52066 已启动，等待父进程配置 cgroup...
[cgroup] 已把 PID 52066 加入 cgroup.procs
[子进程] 开始 fork，最多尝试 25 次（cgroup 限制 pids.max=20）
[子进程] 第 1 次 fork 成功，子进程 PID=52067
[子进程] 第 2 次 fork 成功，子进程 PID=52068
[子进程] 第 3 次 fork 成功，子进程 PID=52069
[子进程] 第 5 次 fork 成功，子进程 PID=52071
[子进程] 第 10 次 fork 成功，子进程 PID=52076
[子进程] 第 15 次 fork 成功，子进程 PID=52081
[子进程] 第 20 次 fork 失败：Resource temporarily unavailable（errno=11）；此前成功 19 次
[cgroup] pids.current = 20
[cgroup] pids.events：
           max 1

[父进程] 子进程 fork 统计：成功 19 次，尝试 20 次，失败 errno=11（Resource temporarily unavailable）
[结果] 验证成功：worker 自身占 1 个名额，最多再创建 19 个子进程；第 20 次 fork 因 pids.max 返回 EAGAIN
[cgroup] 已写入 cgroup.kill=1，终止组内所有进程
[父进程] worker 被信号 9（Killed）终止
[cgroup] 已删除 cgroup：/sys/fs/cgroup/user.slice/user-1000.slice/user@1000.service/k8s_cg_pids_52065
```

结果分析：

- `pids.max = 20`，worker 自身占 1 个，成功创建 19 个子进程，`pids.current` 正好为 20
- 第 20 次 `fork()` 失败，`errno=11 (EAGAIN)`，与内核 pids controller 的行为一致
- `pids.events` 中 `max 1` 记录了 1 次因上限被拒绝的 fork
- `cgroup.kill=1` 一次杀死了 worker 和 19 个 `pause()` 状态的子进程
- 父进程在 cgroup 外，不受影响并完成收尸和清理

可以试着运行 `--max 10`，预期成功 9 次，第 10 次失败，`pids.current = 10`。

## 与 Kubernetes 的关系

### 1. 限制 Pod/容器的 task 数量

Kubernetes 通过 kubelet/容器运行时把 PIDs 限制配置为 Pod/容器 cgroup 的 `pids.max`，常见方式包括：

- kubelet 配置中的 `podPidsLimit`（以及相关启动参数/配置项，具体名称随版本略有变化）
- 容器运行时配置的默认 pids limit
- 节点系统层面的默认限制

没有限制时，一个容器里的 fork bomb 可能耗尽节点 PID 资源，导致节点上其他 Pod 和系统进程无法创建新任务。设置 `pids.max` 后，越界 fork 只会在这个 cgroup 内失败。

### 2. PID namespace 与 pids.max 配合

Kubernetes Pod 通常有独立的 PID namespace（或通过 `shareProcessNamespace` 在 Pod 内共享）：

- PID namespace 让容器内进程看到独立的 PID 编号（例如主进程是 PID 1）
- `pids.max` 控制这个 cgroup 里最多能存在多少 task
- 两者一起使用时，容器内的 fork bomb 既不能无限创建任务，也不能突破 cgroup 的额度

### 3. Pod 中 fork 失败的表现

如果容器里的应用频繁创建子进程或线程，达到 `pids.max` 后会看到：

```text
fork: Resource temporarily unavailable
pthread_create failed: Resource temporarily unavailable
```

Java/Go 等运行时可能表现为无法创建线程、请求处理失败或进程崩溃。排查时可检查容器 cgroup 的 `pids.max`、`pids.current`、`pids.events`。在 Kubernetes 中加入监控：

```text
container_processes
```

以及节点上的 `pids.current`、`pids.events`。

### 4. OOM 与 pids 限制的区别

- `memory.max` 超限 → cgroup OOM killer 发送 SIGKILL
- `pids.max` 超限 → `fork()` 返回 `EAGAIN`，不会杀死现有进程

两者可以同时设置，形成资源防护组合。

## 常见问题

| 现象 | 原因与处理 |
|------|------------|
| `fork()` 返回 `EAGAIN` / errno 11 | 达到 `pids.max` 或系统级 `kernel.pid_max` 上限；本实验中是预期结果 |
| 成功次数比 `max - 1` 少 | 可能 cgroup 里还有别的任务（例如父进程误加入），或 worker 自身带有额外线程；创建的是干净子 cgroup 时通常正好少 1 |
| 多线程程序很快达到 pids.max | 每个线程占一个 task 名额；`pids.max` 限制的是 task 总数，不只是进程数 |
| `pids.current` 与 `ps` 看到的进程数不一致 | `pids.current` 包含线程；`ps` 默认按进程显示，`ps -eLf` 才能看到所有线程 |
| `cgroup.kill` 文件不存在 | 旧内核（< 5.14）；程序会退化为遍历 `cgroup.procs` 逐个 SIGKILL |
| `rmdir` 失败 `Device or resource busy` | 组内还有任务未退出；等待或写入 `cgroup.kill=1` 后再重试 |
| 非 root 报 `Permission denied` | 使用 `sudo`，或用 `--base` 指向 systemd 委托的 cgroup 子树 |
| 写 `pids.max` 报 `Invalid argument` | 值必须是正整数或 `max`；范围 2-100 之外请按需调整代码中的校验 |
| 限制没生效，成功 fork 了 `attempts` 次 | 检查子进程是否真的写入了 `cgroup.procs`，以及基目录的 `subtree_control` 是否启用了 `pids` |

## 后续学习

- [3_io](../3_io/readme.md)：块设备 I/O 限速
- [CGroup 总览](../readme.md)：回到目录复习 cgroup v1/v2 与 Kubernetes 映射
- 下一步可以继续学习：容器运行时（runc/containerd）、CNI 网络、cgroup namespace 与 eBPF
