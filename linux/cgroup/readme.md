# Linux CGroup 学习笔记：资源限制与 Kubernetes

> 参考文章：[CoolShell《Docker 基础技术：Linux CGroup》](https://coolshell.org/articles/17049.html)
> 前置知识：[Namespace 系列](../namespace/7_net/readme.md)
> 下一节：[1. CPU 限制](./1_cpu/readme.md)

## 章节索引

| 章节 | 主题 | 形式 | 关键 cgroup v2 文件 |
|------|------|------|---------------------|
| [1. CPU 限制](./1_cpu/readme.md) | `cpu.max` 硬配额、`cpu.weight`、`cpuset` | C 代码实验 | `cpu.max`、`cpu.stat`、`cpu.weight` |
| [2. 内存限制](./2_memory/readme.md) | `memory.max`、内存超限与 OOM killer | C 代码实验 | `memory.max`、`memory.events` |
| [3. 块设备 I/O 限制](./3_io/readme.md) | `io.max` 限速与 `dd` 验证 | Shell 命令实验 | `io.max`、`io.stat` |
| [4. PIDs 限制](./4_pids/readme.md) | `pids.max` 与 fork bomb 防护 | C 代码实验 | `pids.max`、`pids.current`、`pids.events` |

每个 C 实验都是独立目录，包含 `main.c` 和 `readme.md`，结构与 [Namespace 系列](../namespace/) 保持一致。

## Namespace 和 CGroup 分别解决什么问题

容器通常被概括为四块基础技术：

```text
容器 = Namespace（隔离视图） + CGroup（限制资源） + rootfs（独立文件系统） + 安全机制
```

| 技术 | 解决的问题 | 典型效果 |
|------|------------|----------|
| Namespace | 进程**能看到什么** | 独立 hostname、PID 1、挂载表、网络栈、UID 映射 |
| CGroup | 进程组**能用多少资源** | CPU 最多 20%、内存最多 32 MiB、最多 20 个进程 |
| rootfs | 进程**能看到什么文件系统** | 容器内的 `/` 是镜像提供的目录树 |
| capabilities / seccomp / LSM | 进程**能做什么特权操作** | 去掉不必要的能力和系统调用 |

只有 Namespace 没有 CGroup 时，容器可以看见独立环境，但仍然能跑满宿主机 CPU、吃光内存或 fork 炸弹拖垮整台机器。CGroup 就是给一组进程加上资源账单和限额的机制。

## CGroup 是什么

CGroup（Control Group，控制组）是 Linux 内核提供的资源管理机制：

- 把一组进程放进同一个“组”
- 统计这组进程使用的 CPU、内存、I/O、任务数等资源
- 给这组进程设置上限、权重、优先级
- 对整组进程执行冻结、恢复、杀死等控制操作

### 四大能力

CoolShell 文章中总结为：

| 能力 | 说明 | 例子 |
|------|------|------|
| 资源限制（Limitation） | 给资源使用量设上限 | 内存最多 64 MiB，CPU 最多 20% |
| 优先级（Prioritization） | 资源竞争时按权重分配 | 两个组同时忙时，A 拿 70%，B 拿 30% |
| 统计（Accounting） | 记录资源使用量 | `cpu.stat`、`memory.current`、`io.stat` |
| 控制（Control） | 冻结/恢复/杀死整组进程 | `cgroup.freeze`、`cgroup.kill` |

### 历史背景

- 2006 年 Google 工程师 Paul Menage、Rohit Seth 发起 “process containers”
- 2007 年更名为 cgroup，随后合入 Linux 2.6.24
- 早期设计是 **cgroup v1**：每种资源控制器（subsystem）可以单独挂载成一个层级
- cgroup v1 中一个进程可以同时属于多个不同层级的 cgroup，但随着控制器增多，管理组合爆炸，规则也不统一
- Linux 3.16 开始引入统一层级，Linux 4.5 正式定为 **cgroup v2**（unified hierarchy）
- 现代 Ubuntu（23.10+ / 24.04）默认使用 **cgroup v2**，Kubernetes 从 1.25 起对 cgroup v2 提供 GA 支持

本仓库的实验以 **cgroup v2** 为主，文档中也会对照 cgroup v1 的文件名。

## 核心概念

### Task 和 Cgroup

- **Task**：一个可调度的内核任务，进程是 task，线程也是 task
- **Cgroup**：一组 task 的集合，在 cgroup 文件系统中表现为一个目录
- 子 cgroup 自动属于父 cgroup，形成一棵树；资源限制会沿树层级生效
- 移动进程的方式是往目标 cgroup 的 `cgroup.procs` 写入 PID
  - `cgroup.procs`：以进程为单位迁移，写入一个 PID 会把该进程的所有线程一起迁移
  - `cgroup.threads`：以线程为单位迁移（主要供线程级资源控制使用）

### Controller / Subsystem

Controller（控制器，旧称 subsystem）是真正执行资源管理的内核模块：

| Controller | 作用 | cgroup v2 关键文件 |
|------------|------|--------------------|
| `cpu` | CPU 配额、权重、统计 | `cpu.max`、`cpu.weight`、`cpu.stat` |
| `cpuset` | 绑定可用 CPU 核和内存节点 | `cpuset.cpus`、`cpuset.mems` |
| `memory` | 内存上限、统计、OOM 控制 | `memory.max`、`memory.current`、`memory.events` |
| `pids` | 限制 task 数量 | `pids.max`、`pids.current`、`pids.events` |
| `io` | 块设备 I/O 带宽和 IOPS 限制 | `io.max`、`io.weight`、`io.stat` |
| `hugetlb` | 大页内存限制 | `hugetlb.max` 等 |
| `rdma` | RDMA 资源限制 | `rdma.max` 等 |
| `misc` | 其他需要计数的资源 | `misc.max` 等 |

v2 中还有：

- `cgroup.freeze`：核心接口，不用单独控制器就能冻结/解冻整个 cgroup
- `cgroup.kill`：写入 `1` 用 SIGKILL 杀死整棵子树中的所有任务（Linux 5.14+）
- v1 的 `devices` 白名单在 v2 中没有对应文件，改用 eBPF；`net_cls`、`net_prio` 也由 tc/eBPF 等机制替代

### Hierarchy：cgroup 树

cgroup 以目录树的方式组织：

```text
/sys/fs/cgroup/                    根 cgroup
├── cpu.max?                       根 cgroup 不提供资源限制文件
├── cgroup.controllers             当前层级可用的控制器
├── cgroup.subtree_control         已向子 cgroup 下发的控制器
├── cgroup.procs
├── kubepods.slice/                Kubernetes 创建的子树
│   └── ...
└── k8s_cg_cpu_12345/              本实验创建的子 cgroup
    ├── cgroup.procs
    ├── cpu.max
    ├── cpu.stat
    └── ...
```

关键规则：

1. **先在父 cgroup 打开控制器，子 cgroup 才出现对应文件**
   - 父目录的 `cgroup.controllers` 列出可用控制器
   - 往父目录的 `cgroup.subtree_control` 写入 `+cpu +memory +pids`，表示把这些控制器下发给子 cgroup
   - 新建的子目录会有 `cpu.max`、`memory.max`、`pids.max` 等文件
   - 子目录的 `cgroup.controllers` 是只读的，内容反映父目录的 `subtree_control`

2. **no-internal-process 规则**
   - 一个非根 cgroup 如果开启了 `cgroup.subtree_control`（要管理子 cgroup），它自己就不能直接挂进程
   - 进程必须放在叶子 cgroup 中，或者先移到子 cgroup 再开启控制
   - 根 cgroup `/sys/fs/cgroup` 不受这条规则限制，但根 cgroup 不提供资源限制文件

3. **限制是分层的**
   - 子 cgroup 的限制不能突破父 cgroup 的限制
   - 例如父 cgroup 限制 1 个 CPU，子 cgroup 即使写 2 个 CPU，实际也拿不到超过父 cgroup 的配额

4. **cgroup 是伪文件系统接口**
   - 这些文件不在磁盘上，读写会直接调用内核 cgroup 代码
   - `mkdir` 创建 cgroup
   - 写 `cgroup.procs` 迁移进程
   - 写 `cpu.max` / `memory.max` / `pids.max` 设置限制
   - `rmdir` 删除 cgroup，前提是里面没有进程

## cgroup v1 与 cgroup v2 对照

### 挂载方式

cgroup v1 按控制器分别挂载：

```text
cgroup on /sys/fs/cgroup/cpu type cgroup (rw,relatime,cpu)
cgroup on /sys/fs/cgroup/cpuacct type cgroup (rw,relatime,cpuacct)
cgroup on /sys/fs/cgroup/memory type cgroup (rw,relatime,memory)
cgroup on /sys/fs/cgroup/pids type cgroup (rw,relatime,pids)
cgroup on /sys/fs/cgroup/blkio type cgroup (rw,relatime,blkio)
...
```

cgroup v2 只有一个统一挂载点：

```bash
mount | grep cgroup
# cgroup2 on /sys/fs/cgroup type cgroup2 (rw,nosuid,nodev,noexec,relatime,...)
```

### 常用文件对照

| 功能 | cgroup v1 | cgroup v2 |
|------|-----------|-----------|
| 把进程加入组 | `tasks`（进程内线程可按 TID 分别加入） | `cgroup.procs`（进程级）、`cgroup.threads`（线程级） |
| CPU 硬配额 | `cpu.cfs_quota_us` + `cpu.cfs_period_us` | `cpu.max`（`quota period` 两个值写在一个文件） |
| CPU 权重 | `cpu.shares`（默认 1024） | `cpu.weight`（范围 1-10000，默认 100） |
| CPU 统计 | `cpuacct.usage` 等 | `cpu.stat`（`usage_usec` 等） |
| 内存上限 | `memory.limit_in_bytes`（如写 `64k`） | `memory.max`（字节或 `max`） |
| 内存统计 | `memory.usage_in_bytes`、`memory.failcnt` | `memory.current`、`memory.peak`、`memory.events` |
| PIDs 限制 | `pids.max`、`pids.current` | `pids.max`、`pids.current`、`pids.events` |
| 块设备限速 | `blkio.throttle.read_bps_device`（格式 `8:0 1048576`） | `io.max`（格式 `8:0 rbps=1048576`） |
| 冻结 | `freezer.state` | `cgroup.freeze` |
| 杀整组 | 无直接接口 | `cgroup.kill` |
| 设备白名单 | `devices.allow` / `devices.deny` | 无，使用 eBPF |

### 为什么会有 v2

v1 允许多个正交层级，看起来灵活，实际很难管理。比如：

- 按“用户”层级管理（学生/老师）
- 按“应用”层级管理（Web/数据库）

同一个进程需要同时属于两个层级，如果 CPU、内存、cpuset 还分别挂在不同的层级上，就会产生各种组合和继承歧义。cgroup v2 用一棵统一树 + `cgroup.subtree_control` 管理所有控制器，并引入 `no-internal-process` 规则来消除歧义。

### cgroup v1 手工挂载示例（文章中的方式）

```bash
mkdir cgroup
mount -t tmpfs cgroup_root ./cgroup
mkdir cgroup/cpuset
mount -t cgroup -o cpuset cpuset ./cgroup/cpuset/
mkdir cgroup/cpu
mount -t cgroup -o cpu cpu ./cgroup/cpu/
mkdir cgroup/memory
mount -t cgroup -o memory memory ./cgroup/memory/
```

在 cgroup v2 环境下，如果只是做实验，通常**不需要自己重新挂载**，直接使用系统已有的 `/sys/fs/cgroup` 即可。如果要练习独立挂载：

```bash
sudo mkdir -p /tmp/cgroup2-demo
sudo mount -t cgroup2 none /tmp/cgroup2-demo
ls /tmp/cgroup2-demo
sudo umount /tmp/cgroup2-demo
```

## 检查当前系统的 cgroup 版本

```bash
# 1. 看挂载类型：cgroup2 表示 v2，多个 type cgroup 表示 v1
mount | grep cgroup

# 2. 看根 cgroup 可用控制器
cat /sys/fs/cgroup/cgroup.controllers
# 示例：cpuset cpu io memory hugetlb pids rdma misc dmem

# 3. 看已经下发给子 cgroup 的控制器
cat /sys/fs/cgroup/cgroup.subtree_control
# 示例：cpuset cpu io memory hugetlb pids rdma misc dmem

# 4. 看当前 shell 属于哪个 cgroup
cat /proc/self/cgroup
# 示例：0::/user.slice/user-1000.slice/user@1000.service/app.slice/...
```

> 注意：根 cgroup 只提供部分统计文件，不提供 `cpu.max`、`memory.max`、`pids.max` 等限制文件。要设置限制，必须创建子 cgroup。

## 快速手工实验（cgroup v2）

下面是一条最小的 cgroup v2 CPU 限制命令流程，具体原理见各章节：

```bash
# 确认根 cgroup 已经启用 cpu 控制器；如果没有，执行：
# echo +cpu | sudo tee /sys/fs/cgroup/cgroup.subtree_control
cat /sys/fs/cgroup/cgroup.subtree_control

# 创建子 cgroup
sudo mkdir /sys/fs/cgroup/k8s_manual_demo

# 设置 CPU 配额为 20%（20000 / 100000 微秒）
echo "20000 100000" | sudo tee /sys/fs/cgroup/k8s_manual_demo/cpu.max

# 启动一个忙循环进程
sleep 100000 &   # 换成真正耗 CPU 的程序，例如 yes > /dev/null &
PID=$!

# 把进程加入 cgroup
echo $PID | sudo tee /sys/fs/cgroup/k8s_manual_demo/cgroup.procs

# 查看进程成员和统计
cat /sys/fs/cgroup/k8s_manual_demo/cgroup.procs
cat /sys/fs/cgroup/k8s_manual_demo/cpu.stat

# 结束实验并清理
sudo sh -c 'echo 1 > /sys/fs/cgroup/k8s_manual_demo/cgroup.kill' 2>/dev/null
kill $PID 2>/dev/null
sudo rmdir /sys/fs/cgroup/k8s_manual_demo
```

> 说明：上面的 `sleep` 不会消耗 CPU，只用于演示如何把进程加入 cgroup；真正的 CPU 测量使用 [1_cpu](./1_cpu/readme.md) 的程序。

## 权限与 systemd 委托

### 为什么非 root 直接运行会失败

`/sys/fs/cgroup` 根目录默认属于 root，普通用户直接 `mkdir` 会得到 `Permission denied`。本仓库的 C 程序会检测这种情况并给出提示：

```text
[cgroup] 创建目录失败 /sys/fs/cgroup/k8s_cg_cpu_12345：Permission denied
         请使用 sudo 运行，或把 --base 指向委托给当前用户的 cgroup v2 子树。
```

### 方式一：sudo 运行

```bash
sudo ./main
```

适合直接在 `/sys/fs/cgroup` 下创建临时子 cgroup。程序退出时会自动清理创建的目录。

### 方式二：使用 systemd 委托的用户 cgroup 子树

现代 systemd 会把一部分 cgroup 子树委托给用户管理器（user manager）：

```bash
cat /proc/self/cgroup
# 0::/user.slice/user-1000.slice/user@1000.service/app.slice/...
```

其中：

```text
/sys/fs/cgroup/user.slice/user-1000.slice/user@1000.service
```

属于当前用户，并且可以看到它下发的控制器：

```bash
BASE=/sys/fs/cgroup/user.slice/user-1000.slice/user@1000.service
cat "$BASE/cgroup.controllers"
# 示例：cpu memory pids
cat "$BASE/cgroup.subtree_control"
# 示例：cpu memory pids
```

因此无需 sudo 也可以运行实验：

```bash
./main --base "$BASE"
```

注意：

- 目录名里的 `1000` 是 UID；其他用户请替换成自己的 `id -u`
- 委托子树里不一定有全部控制器，例如当前桌面会话委托了 `cpu memory pids`，但没有 `io`；`3_io` 的实验需要 root 权限
- 如果 `cgroup.subtree_control` 没有开启对应控制器，程序会尝试写入 `+cpu` / `+memory` / `+pids`
- 父 cgroup 直接挂有进程时无法开启 `subtree_control`，会得到 `EBUSY`；这是 `no-internal-process` 规则导致的

## 编译与运行所有 C 实验

```bash
cd linux/cgroup/1_cpu
gcc -Wall -Wextra -g main.c -o main
sudo ./main

cd ../2_memory
gcc -Wall -Wextra -g main.c -o main
sudo ./main

cd ../4_pids
gcc -Wall -Wextra -g main.c -o main
sudo ./main
```

如果使用 systemd 用户委托子树：

```bash
BASE=/sys/fs/cgroup/user.slice/user-1000.slice/user@1000.service
./main --base "$BASE"
```

每个程序都支持 `--help` 查看选项：

```bash
./main --help
```

## 所有实验的共同套路

三个 C 实验的结构基本一致：

```text
1. 检查基目录是 cgroup v2
2. 在基目录的 cgroup.subtree_control 中启用所需控制器
3. mkdir 创建实验 cgroup
4. 写入资源限制文件（cpu.max / memory.max / pids.max）
5. fork 出工作进程，用同步管道让它等待
6. 把工作进程 PID 写入 cgroup.procs
7. 通知工作进程开始执行压力负载
8. 父进程在 cgroup 外观察统计、退出状态或错误码
9. 用 cgroup.kill 清理整组进程，rmdir 删除 cgroup
```

为什么父进程不放入 cgroup？

- 父进程要负责读取 `cpu.stat`、`memory.events`、`pids.events`
- 内存实验里子进程会被 OOM killer 杀死，父进程必须在 cgroup 外才能收尸并分析结果
- 这也模拟了容器运行时：运行时在宿主机上管理容器 cgroup，容器进程在 cgroup 内运行

为什么用管道同步？

- `fork()` 之后子进程可能立刻开始执行，但父进程还没来得及把它加入 cgroup 和设置限制
- 子进程先在管道上阻塞，父进程完成 `cgroup.procs` 写入后再发信号，确保负载开始时限制已经生效

> 完整的父子进程时序、`cgroup.controllers` / `cgroup.subtree_control` / `cgroup.procs` / 管道的配合关系，以及为什么必须“先迁移再放行”，详见 [1_cpu/readme.md 的“核心流程”小节](./1_cpu/readme.md)。

## 与 Kubernetes 的关系

### cgroup v2 是 K8s 的默认基础

- Kubernetes 1.25 起 cgroup v2 达到 GA
- 现代节点（Ubuntu 24.04 等）默认挂载 cgroup2
- kubelet 通常使用 `systemd` cgroup driver，在 `kubepods.slice` 下创建 Pod/容器对应的 cgroup

### requests / limits 到 cgroup 文件的映射

| Kubernetes 配置 | cgroup v2 文件 | 说明 |
|-----------------|----------------|------|
| `resources.limits.cpu` | `cpu.max` | CPU 硬上限，超过会被节流 |
| `resources.requests.cpu` | `cpu.weight` | CPU 权重，竞争时按比例分配，不是硬上限 |
| `resources.limits.memory` | `memory.max` | 内存硬上限，超限触发 OOM |
| `resources.requests.memory` | 调度器使用；部分配置下映射到 `memory.min` / `memory.low` | 默认不是硬预留，具体取决于 MemoryQoS 等特性配置 |
| Pod/容器 PIDs 上限 | `pids.max` | 由 kubelet/容器运行时配置 |

示例：

```yaml
resources:
  requests:
    cpu: "100m"
    memory: "64Mi"
  limits:
    cpu: "200m"
    memory: "128Mi"
```

- CPU limit `200m` 对应 `cpu.max`：`20000 100000`（20% 个 CPU）
- Memory limit `128Mi` 对应 `memory.max`：`134217728` 字节左右（Kubernetes 的 Mi 是 2^20）

### QoS 与 OOM

Kubernetes 根据 requests/limits 给 Pod 分 QoS 等级：

| QoS | 条件 | cgroup 表现 |
|-----|------|-------------|
| Guaranteed | 所有容器都设置 CPU/内存 request=limit | 有稳定配额，OOM 优先级最低 |
| Burstable | 设置了部分 request/limit，或 request < limit | 有请求保底，超限可被限流或 OOM |
| BestEffort | 所有容器都没有设置 request/limit | 没有限制，资源紧张时最先被驱逐/杀死 |

内存超限时：

```bash
kubectl describe pod <pod>
```

通常会看到：

```text
Last State: Terminated
Reason: OOMKilled
Exit Code: 137
```

容器主进程退出码 `137 = 128 + 9`，表示被 SIGKILL 杀死，与第 2 节的 cgroup OOM 实验现象一致。

### cgroup namespace

除了资源限制，Linux 还有 **cgroup namespace**（`CLONE_NEWCGROUP`）：

- 隔离的是进程看到的 cgroup 视图
- 容器内 `/proc/self/cgroup` 和 cgroup 挂载点会以容器自己的 cgroup 作为根
- 容器看不到宿主机完整的 cgroup 层级路径
- 它**不负责**资源限制；真正的 CPU/内存限制仍由 cgroup 文件决定
- containerd/runc 等容器运行时会为容器创建 cgroup namespace

## 安全与实验注意事项

- **不要在生产主机上随意做 fork 炸弹、OOM、磁盘压测实验**
- 内存实验虽然限制在几十 MiB 的 cgroup 内，但最好在测试虚拟机中进行
- 不要随意修改 `/sys/fs/cgroup` 根目录下的控制器配置，也不要把自己的 shell 移入实验 cgroup
- 实验结束后确认临时 cgroup 已删除：

  ```bash
  sudo find /sys/fs/cgroup -maxdepth 1 -name 'k8s_cg_*'
  ```

- 如果程序被强杀留下残留目录：

  ```bash
  sudo rmdir /sys/fs/cgroup/k8s_cg_xxx
  ```

  如果提示 `Device or resource busy`，说明里面还有进程：

  ```bash
  cat /sys/fs/cgroup/k8s_cg_xxx/cgroup.procs
  sudo sh -c 'echo 1 > /sys/fs/cgroup/k8s_cg_xxx/cgroup.kill'
  sudo rmdir /sys/fs/cgroup/k8s_cg_xxx
  ```

## 下一节

[1. CPU 限制：cpu.max、cpu.weight 与 cpuset](./1_cpu/readme.md)
