# 6. User Namespace：UID/GID 映射与 rootless

> 本节代码：[main.c](./main.c)
> 上一节：[5. 仿 Docker 沙箱](../5_docker/readme.md)
> 下一节：[7. Network Namespace](../7_net/readme.md)

## 实验目标

- 使用 `CLONE_NEWUSER` 创建独立的 User namespace
- 通过 `uid_map` / `gid_map` 把普通用户的 UID/GID 映射成容器内的 `0`
- 观察“容器内是 root、宿主机上仍是普通用户”的效果
- 理解 capabilities 的作用范围，以及 rootless 容器的基本做法
- 理解 Ubuntu 23.10+ 对非特权 user namespace 的 AppArmor 限制

## 基础资料：User namespace 是什么

User namespace 隔离的是 **UID、GID 和 capabilities**，不是文件系统或网络。

核心模型：

- 每个进程属于一个 user namespace
- 每个 user namespace 有一张 UID 映射表和一张 GID 映射表
- 进程在 namespace 内看到的 UID/GID 是“内部 ID”
- 内核和宿主机看到的是映射后的“外部 ID”

映射文件格式：

```text
ID-inside-ns   ID-outside-ns   length
```

例如把宿主机的 UID 1000 映射成容器内的 UID 0：

```bash
$ cat /proc/<pid>/uid_map
         0       1000          1
```

含义：

| 字段 | 含义 |
|------|------|
| `0` | 容器内看到的 UID |
| `1000` | 宿主机上真实的 UID |
| `1` | 映射范围长度，1 表示只映射一个 ID |

如果没有写映射，容器内看到的 UID/GID 通常是 `65534`（overflowuid/overflowgid），因为内核找不到对应的外部 ID。

### 写入映射的规则

- 写 `uid_map` 需要 `CAP_SETUID`，写 `gid_map` 需要 `CAP_SETGID`
- 写入者必须是该 user namespace 的父（或子）user namespace 中的进程
- 普通用户只能把自己的 UID/GID 映射进子 namespace
- Linux 3.19+：非特权用户写 `gid_map` 前，必须先往 `/proc/<pid>/setgroups` 写入 `deny`

所以通常的流程是：

```text
父进程 clone(CLONE_NEWUSER)
    ↓
子进程阻塞等待
    ↓
父进程写 setgroups=deny、uid_map、gid_map
    ↓
父进程唤醒子进程
    ↓
子进程在容器内以 UID 0 运行
```

### root inside ≠ host root

这是最重要的一点：

- 容器内 `id` 显示 `uid=0(root)`，只是 **namespace 内的视图**
- 宿主机上这个进程仍然是 UID 1000
- 该进程在新 user namespace 内拥有全部 capabilities
- 但对宿主机（父 user namespace）**没有任何 capabilities**
- 访问宿主机文件时，权限检查使用映射后的外部 UID，而不是容器内的 0

因此容器内的 root 不能读宿主机 root-only 文件、不能加载内核模块、不能修改系统时间。rootless 容器正是利用这个特性，让普通用户安全地运行“看起来是 root”的容器。

### 容器内的 root 到底能做什么？

“能不能做特权操作”取决于**资源归哪个 user namespace 所有**。容器内 root 的能力只对属于新 user namespace 的资源有效。

| 操作 | 容器内 root | 原因 |
|------|-------------|------|
| `sethostname()` | 可以 | UTS namespace 归新 user namespace 所有，拥有 CAP_SYS_ADMIN |
| 在自己的 mount namespace 里 `mount` proc/tmpfs | 可以 | mount namespace 归新 user namespace 所有 |
| 配置自己的 network namespace | 可以 | 拥有该 namespace 的 CAP_NET_ADMIN |
| 创建新的 namespace | 可以 | CAP_SYS_ADMIN，但仅限新 user namespace 范围内 |
| 读写宿主机文件 | 按映射后的外部 UID 检查 | 容器内 0 在宿主机上是 1000 |
| 把文件 chown 给"宿主 root" | 不行 | 容器内 0 映射到外部 1000，chown 0 实际改的是外部 1000 |
| 挂载宿主机块设备 | 不行 | 设备/文件系统不属于这个 user namespace |
| `insmod` / 修改系统时间 | 不行 | CAP_SYS_MODULE / CAP_SYS_TIME 只认初始 user namespace |
| kill 宿主机进程 | 不行 | PID namespace 看不到，且对父 user namespace 没有 capabilities |

一句话：**容器内 root 是"新 namespace 里的 root"，不是"宿主机的 root"。**

### Capabilities 是什么？

传统 Unix 权限是"全有或全无"：UID 0 拥有一切，普通用户什么都没有。Capabilities 把这把"超级用户权限"拆成了几十种细粒度能力。

| Capability | 作用 | 容器中的风险 |
|------------|------|--------------|
| `CAP_CHOWN` | 修改文件属主 | 中 |
| `CAP_DAC_OVERRIDE` | 绕过文件读写权限检查 | 高 |
| `CAP_SETUID` / `CAP_SETGID` | 修改进程 UID/GID | 高 |
| `CAP_NET_ADMIN` | 配置网络设备、路由、防火墙 | 高 |
| `CAP_NET_BIND_SERVICE` | 绑定 1024 以下端口 | 低 |
| `CAP_NET_RAW` | 原始套接字（ping 等） | 中 |
| `CAP_SYS_ADMIN` | mount、namespace、sethostname 等大量管理操作 | 很高 |
| `CAP_SYS_MODULE` | 加载/卸载内核模块 | 极高 |
| `CAP_SYS_TIME` | 修改系统时间 | 高 |
| `CAP_SYS_PTRACE` | ptrace 其他进程 | 高 |
| `CAP_MKNOD` | 创建设备节点 | 中高 |

进程的能力分为几组：

- **Permitted**：进程最多可以拥有的能力
- **Effective**：当前真正生效、内核检查的能力
- **Inheritable**：exec 时可以继承的能力
- **Bounding**：能力上限，防止通过 setuid/exec 获得更多能力
- **Ambient**：非特权程序 exec 后仍保留的能力

查看方式：

```bash
grep '^Cap' /proc/self/status
capsh --print
capsh --decode=000001ffffffffff   # 把十六进制位图翻译成能力名
getcap /usr/bin/ping
```

### Capabilities 和 user namespace 的关系

- 进程在新 user namespace 内拥有一整套 capabilities
- 这些 capabilities 只对**归这个 user namespace 所有的资源**生效
- 对父 user namespace（宿主机）没有任何 capabilities
- 所以容器内 `CapEff` 可能显示全满，但宿主机上的实际权限仍然是普通用户

在本节的 6_user 案例中，AppArmor 的 `unprivileged_userns` profile 还展示了另一层限制：即使 `CapEff` 是满的，LSM（AppArmor）仍然可以拒绝 `unshare()` / `mount()`。**能力不是唯一的权限检查。**

Docker / Kubernetes 通常会进一步收紧能力：

- Docker 默认只保留一组能力，丢弃 `SYS_ADMIN`、`NET_ADMIN`、`SYS_MODULE` 等
- Docker 可以 `--cap-drop ALL --cap-add NET_BIND_SERVICE` 精确授权
- Kubernetes 用 `securityContext.capabilities.drop: ["ALL"]`、`allowPrivilegeEscalation: false` 限制容器

### 只映射一个 UID/GID 够用吗？

本案例只映射了：

```text
0 -> 1000
```

这意味着容器内只有 UID/GID 0 能正确映射，其他 UID（比如 1、1000）在容器内会显示为 `65534`。真实 rootless 容器通常会映射一整段 UID/GID，例如：

```text
0     -> 100000
...
65535 -> 165535
```

配合 `/etc/subuid`、`/etc/subgid` 和 `newuidmap`/`newgidmap`，容器内就可以有多个用户和组。Docker 的 `--userns-remap` 也是这个原理。

## 代码解读

### 1. 第一阶段：只创建 User namespace

```c
int container_pid = clone(container_main, container_stack + STACK_SIZE,
                          CLONE_NEWUSER | SIGCHLD, NULL);
```

子进程启动后先阻塞在 pipe 上，等待父进程写映射。

### 2. 父进程写映射

```c
write_text("/proc/<pid>/setgroups", "deny");
write_text("/proc/<pid>/uid_map", "0 1000 1\n");
write_text("/proc/<pid>/gid_map", "0 1000 1\n");
```

代码里用 `geteuid()` / `getegid()` 获取父进程真实 ID：

- 普通用户运行：`0 -> 1000`
- 用 sudo 运行：`0 -> 0`（演示效果会变成“宿主 root 映射成容器 root”）

写完映射后通过 pipe 写一个字节，唤醒子进程。

### 3. 第二阶段：在 user namespace 内创建其它 namespace

```c
unshare(CLONE_NEWUTS | CLONE_NEWNS);
mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
sethostname("user-ns", 7);
unshare(CLONE_NEWPID);
fork();  // 子进程成为新 PID namespace 的 PID 1
```

为什么要分两阶段：

- 先进入 user namespace 并完成 UID/GID 映射
- 再在这个 user namespace 内创建 UTS/Mount/PID namespace
- 这样 `sethostname()`、`mount()` 需要的 `CAP_SYS_ADMIN` 都来自新的 user namespace
- 这是 rootless 容器（Podman、rootless Docker）的常见做法

> 补充：单次 `clone(CLONE_NEWUSER | CLONE_NEWUTS | CLONE_NEWNS | ...)` 也是允许的，内核会保证 user namespace 先创建。本案例拆成两阶段，是为了把每一步单独打印出来，方便观察。

### unshare、clone、setns 的区别

| 系统调用 | 是否创建新 namespace | 谁进入新 namespace | 典型场景 |
|----------|----------------------|--------------------|----------|
| `clone()` | 是 | 新创建的子进程 | 启动容器 init 进程 |
| `unshare()` | 是 | 调用者本身（PID namespace 例外） | 在已运行进程中创建并切换到新 namespace |
| `setns()` | 否，加入已存在的 namespace | 调用者本身（PID namespace 例外） | `nsenter`、`docker exec`、`ip netns exec` |

所以更准确的说法是：

- **`unshare()` 不是“重新绑定已有 namespace”**，而是创建新的 namespace 实例，并让调用者切换到新实例
- **`setns()` 才是“加入一个已经存在的 namespace”**
- **`clone()` 是创建新进程，并把子进程放进新 namespace**

PID namespace 是特例：

- `unshare(CLONE_NEWPID)` 只修改“之后创建的子进程使用哪个 PID namespace”，调用者仍留在旧 PID namespace
- 所以必须再 `fork()`，fork 出的子进程才成为新 PID namespace 的 PID 1
- `setns()` 进入 PID namespace 时同理，只影响之后的子进程

常用命令对应关系：

```bash
# 创建新的 UTS namespace 并进入 bash
sudo unshare --uts bash

# 创建新的 mount namespace
sudo unshare --mount --propagation private bash

# 创建新的 PID namespace：--fork 必须有
sudo unshare --pid --fork bash

# 加入一个已经存在的 network namespace（内部使用 setns）
sudo nsenter -t <进程PID> -n ip addr
```

### 4. PID namespace 与 fork

`unshare(CLONE_NEWPID)` 只影响**之后创建的子进程**，调用者本身仍留在旧 PID namespace。所以代码随后 `fork()`：

- 中间进程继续等待
- fork 出的孙进程成为新 PID namespace 的 PID 1
- 孙进程重新挂载 `/proc`，然后 exec `/bin/bash`

## 编译与运行

```bash
cd linux/namespace/6_user
gcc -Wall -g main.c -o main
./main
```

**理想情况下用普通用户运行**，才能看到 `0 -> 1000` 的映射效果。

### Ubuntu 23.10+ 的 AppArmor 限制

Ubuntu 默认启用：

```bash
sysctl kernel.apparmor_restrict_unprivileged_userns
# 1
```

非特权进程创建 user namespace 后，会被 AppArmor 的 `unprivileged_userns` profile 约束。虽然容器内 `CapEff` 看起来是满的，但 `unshare()` / `mount()` 仍会被拒绝，代码会提示：

```text
unshare(CLONE_NEWUTS | CLONE_NEWNS): Operation not permitted
```

临时关闭限制（重启后失效）：

```bash
sudo sysctl -w kernel.apparmor_restrict_unprivileged_userns=0
./main
# 实验完成后可以恢复
sudo sysctl -w kernel.apparmor_restrict_unprivileged_userns=1
```

> 这会降低本机的安全限制，只建议在测试虚拟机上临时操作。

另一种选择是用 root 运行：

```bash
sudo ./main
```

可以跑通，但此时父进程 euid 是 0，映射变成 `0 -> 0`，就不是“普通用户映射成 root”的演示了。

其他发行版如果禁用了非特权 user namespace：

```bash
sysctl kernel.unprivileged_userns_clone
sudo sysctl -w kernel.unprivileged_userns_clone=1
```

## 预期输出

```text
[宿主机] 父进程 PID = 28101
[宿主机] uid=1000 euid=1000 gid=1000 egid=1000
[宿主机] uid_map/gid_map 的格式：inside-id outside-id length
[宿主机] hostname = "ubuntu"

[宿主机] 第一阶段：创建 User namespace（CLONE_NEWUSER）...
[宿主机] 容器进程在宿主机上的 PID = 28102
[宿主机] 已写入 setgroups=deny
[宿主机] uid_map：容器内 0 -> 宿主机 1000
[宿主机] gid_map：容器内 0 -> 宿主机 1000
[宿主机] 映射完成，通知容器继续创建 UTS/PID/Mount namespace

[容器] 映射完成：当前处于新的 User namespace
[容器] uid=0 euid=0 gid=0 egid=0
[容器] User 命名空间: user:[4026533128]
[容器] 已在 user namespace 内创建 UTS + Mount namespace
[容器] 修改后 hostname = "user-ns"
[容器] UTS 命名空间: uts:[4026533130]
[容器] Mount 命名空间: mnt:[4026533129]
[容器] 已创建新的 PID namespace，接下来 fork 出 PID 1

[容器 init] 我是新 PID namespace 中的 init 进程，PID = 1
[容器 init] uid=0 euid=0 gid=0 egid=0
[容器 init] PID 命名空间: pid:[4026533131]
[容器 init] 已重新挂载 /proc，ps 只显示本命名空间的进程
[容器 init] 在 shell 中可执行：id、cat /proc/self/uid_map、ps、hostname、exit
[容器 init] 即将启动 /bin/bash
```

进入 shell 后：

```bash
id
# uid=0(root) gid=0(root) groups=0(root),65534(nogroup)

cat /proc/self/uid_map
#          0       1000          1

hostname
# user-ns

ps
# 只显示当前 PID namespace 中的 bash、ps 等进程
```

## 在宿主机上验证

保持容器 shell 不退出，另开一个宿主机终端：

```bash
# 找到容器里的 bash 进程（注意它可能是上面打印的 PID 的子进程）
ps -eo pid,ppid,uid,gid,cmd | grep '[b]ash'

# 查看它的 uid_map 和 user namespace
cat /proc/<host-pid>/uid_map
readlink /proc/<host-pid>/ns/user

# 宿主机上的 ID 仍然是 1000
ps -o pid,uid,gid,cmd -p <host-pid>
```

可以看到：

- 容器内 `id` 是 0
- 宿主机上同一进程的 UID 是 1000
- `/proc/<pid>/uid_map` 显示 `0 1000 1`

## 与 Docker / Kubernetes 的对应关系

| 场景 | 行为 |
|------|------|
| Docker `--userns-remap` | 为容器分配独立的 UID/GID 映射，容器 root 不等于宿主 root |
| Rootless Docker / Podman | 以普通用户启动，先创建 user namespace，再创建其它 namespace |
| Kubernetes `hostUsers: false` | 让 Pod 使用独立 user namespace（需要较新版本和运行时支持） |
| 默认 Kubernetes | 通常 `hostUsers: true`，容器 root 映射到宿主 root，需要配合 securityContext 限制 |

## 常见问题

| 现象 | 原因与处理 |
|------|------------|
| `clone: Operation not permitted` | 非特权 user namespace 被禁用或被 AppArmor 限制；参见上文 sysctl |
| 映射后 `unshare`/`mount` 仍 EPERM | Ubuntu 的 `unprivileged_userns` AppArmor profile；临时关闭 sysctl 或用 sudo |
| `gid_map` 写入失败 | 没有先写 `setgroups=deny`，或权限不足 |
| `id` 显示 `65534(nogroup)` | 补充组没有映射，属于正常现象；主 UID/GID 已映射为 0 |
| bash 提示 `no job control` | shell 是 PID 1、终端会话仍属于宿主机，不影响实验 |
| `sudo ./main` 后映射是 0 -> 0 | 父进程是 root，这是预期行为，无法演示普通用户映射 |
| 容器内 root 读不了宿主机 root 文件 | 正确，文件权限按外面映射的 UID 检查 |

## 安全说明

- User namespace 提高了隔离性，但**不是绝对安全边界**，仍存在内核攻击面
- rootless 容器的价值在于：容器内 root 在宿主机上没有特权
- 不要在关闭 AppArmor 限制后运行不可信程序
- 生产环境应结合 capabilities、seccomp、cgroup、AppArmor/SELinux

## 下一节

[7. Network Namespace](../7_net/readme.md)：创建独立网络栈，用 veth pair 连接宿主机和容器，并验证双向通信。
