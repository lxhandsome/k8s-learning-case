# 5. 仿 Docker 沙箱：rootfs + pivot_root + 多 namespace

> 本节代码：[main.c](./main.c)
> 上一节：[4. Mount Namespace](../4_mount/readme.md)
> 下一节：[6. User Namespace](../6_user/readme.md)

## 实验目标

- 把 UTS、IPC、PID、Mount、Network 五种 namespace 组合起来
- 用一个 BusyBox rootfs 构造最小根文件系统
- 用 `pivot_root` 切换到独立根目录，脱离宿主机文件系统
- 挂载容器必需的伪文件系统：`proc`、`sysfs`、`tmpfs`、`devpts`
- 启动后进入一个可交互的独立 shell 沙箱

## 最终效果

```text
宿主机目录树                          沙箱目录树
/                                     /
├── home/                             ├── bin/        BusyBox + 56 个命令软链接
├── usr/                              ├── dev/        tmpfs + 设备节点
├── var/                              │   ├── pts/    devpts（newinstance）
└── .../5_docker/rootfs/              │   └── shm/    tmpfs
    ├── bin/                          ├── etc/        passwd、hosts、hostname
    ├── etc/                          ├── proc/       新的 procfs
    ├── proc/                         ├── root/
    ├── sys/                          ├── run/        tmpfs
    └── ...                           ├── sys/        sysfs（只读）
                                      ├── tmp/        tmpfs
                                      └── usr/
```

执行 `pivot_root` 后：

- 沙箱的 `/` 就是 `rootfs/`
- 宿主机的 `/` 已从沙箱的挂载树中脱离
- 沙箱看不到宿主机的 `/home`、`/usr`、`/var` 等目录

## 沙箱里有什么

| 能力 | 实现 |
|------|------|
| 独立 hostname | `CLONE_NEWUTS` + `sethostname("sandbox")` |
| 独立 IPC | `CLONE_NEWIPC` |
| 独立进程号 | `CLONE_NEWPID`，shell 是 PID 1 |
| 独立挂载表 | `CLONE_NEWNS` + `MS_PRIVATE` |
| 独立网络栈 | `CLONE_NEWNET`，只启用 loopback |
| 独立根文件系统 | BusyBox rootfs + `pivot_root` |
| 进程视图 | 重新挂载 `/proc` |
| 设备与终端 | tmpfs `/dev`、devpts `/dev/pts`、mknod |
| 临时文件系统 | tmpfs `/tmp`、`/dev/shm`、`/run` |

## 沙箱里没有什么

这是学习用的简化沙箱，不是完整的 Docker：

- 没有 User namespace（沙箱内 root 就是宿主机 root）
- 没有 cgroup 资源限制
- 没有 capabilities 降权、seccomp、AppArmor/SELinux
- 没有 overlayfs 镜像层，rootfs 是宿主机上的普通目录
- 没有 veth/bridge/NAT，只有 loopback，访问不了外部网络
- 没有镜像管理、volume 管理、健康检查等

> 安全提示：**这不是安全边界**。请在测试虚拟机中运行，不要把它当作隔离恶意代码的手段。

## 代码结构

### 1. 父进程准备 rootfs

`prepare_rootfs()` 在宿主机上生成 `5_docker/rootfs/`：

1. 创建 `bin`、`dev`、`etc`、`proc`、`sys`、`tmp` 等目录
2. 把静态链接的 BusyBox 复制为 `rootfs/bin/busybox`
3. 为 56 个常用命令创建软链接：

   ```text
   sh ls cat echo pwd mount umount ps top free df
   mkdir rm cp mv ln grep sed awk ip ping hostname ...
   ```

4. 写入最小的 `/etc/passwd`、`/etc/group`、`/etc/hosts`、`/etc/hostname`
5. 创建 `/etc/mtab -> /proc/mounts`，让 `mount` 命令能读取挂载表

> rootfs 是宿主机上的普通目录，所以容器对 `/root`、`/etc` 等非 tmpfs 路径的写入会保留在这个目录里，类似 Docker 的可写层；执行 `sudo rm -rf rootfs` 才会真正清空。`/tmp`、`/dev`、`/run` 等在 tmpfs 上，退出即消失。

### 2. clone 创建五种 namespace

```c
int container_pid = clone(container_main, container_stack + STACK_SIZE,
                          CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWPID |
                          CLONE_NEWNS | CLONE_NEWNET | SIGCHLD,
                          NULL);
```

| 参数 | 作用 |
|------|------|
| `CLONE_NEWUTS` | 隔离 hostname |
| `CLONE_NEWIPC` | 隔离 System V IPC 和 POSIX 消息队列 |
| `CLONE_NEWPID` | 隔离进程号，子进程成为新 namespace 的 PID 1 |
| `CLONE_NEWNS` | 隔离挂载表 |
| `CLONE_NEWNET` | 隔离网络设备、协议栈和端口 |
| `SIGCHLD` | 子进程退出时通知父进程，配合 `waitpid()` 回收 |

### 3. pivot_root 切换根目录

`setup_sandbox()` 的关键步骤：

```c
/* 1. 禁止挂载事件传播到宿主机 */
mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);

/* 2. pivot_root 要求新根是一个挂载点 */
mount("rootfs", "rootfs", NULL, MS_BIND | MS_REC, NULL);

/* 3. 切换根目录，并把旧根移走 */
chdir("rootfs");
mkdir(".oldroot", 0755);
syscall(SYS_pivot_root, ".", ".oldroot");

/* 4. 进入新根，卸载并删除旧根 */
chdir("/");
umount2("/.oldroot", MNT_DETACH);
rmdir("/.oldroot");
```

`pivot_root` 与 `chroot` 的区别：

| 对比项 | `chroot` | `pivot_root` |
|--------|----------|--------------|
| 改变路径解析根 | 是 | 是 |
| 改变 mount namespace 的根挂载 | 否 | 是 |
| 旧根是否可从挂载表分离 | 否 | 是，可 `umount` 掉 |
| 逃逸风险 | 较高（持有 fd 或 CAP_SYS_CHROOT 可能逃逸） | 较低 |
| Docker/runc 使用 | 否 | 是 |

### 4. 挂载关键文件系统

| 挂载点 | 类型 | 关键参数 | 作用 |
|--------|------|----------|------|
| `/proc` | procfs | `nosuid,nodev,noexec` | 新 PID namespace 的进程视图，`ps`/`top` 依赖它 |
| `/sys` | sysfs | `ro,nosuid,nodev,noexec` | 设备、驱动、内核对象信息；容器内只读 |
| `/dev` | tmpfs | `nosuid,strictatime,mode=755,size=16m` | 设备节点目录 |
| `/dev/pts` | devpts | `newinstance,ptmxmode=0666,mode=0620,gid=5` | 容器专属伪终端 |
| `/dev/shm` | tmpfs | `nosuid,nodev,size=64m` | POSIX 共享内存 |
| `/tmp` | tmpfs | `nosuid,nodev,size=32m` | 临时文件，退出即消失 |
| `/run` | tmpfs | `nosuid,nodev,size=16m` | 运行时状态目录 |

设备节点：

```c
mknod("/dev/null",    S_IFCHR | 0666, makedev(1, 3));
mknod("/dev/zero",    S_IFCHR | 0666, makedev(1, 5));
mknod("/dev/random",  S_IFCHR | 0666, makedev(1, 8));
mknod("/dev/urandom", S_IFCHR | 0666, makedev(1, 9));
mknod("/dev/tty",     S_IFCHR | 0666, makedev(5, 0));
```

以及 `/dev/ptmx -> /dev/pts/ptmx`、`/dev/fd -> /proc/self/fd` 等软链接。

### 5. 网络：只启用 loopback

`CLONE_NEWNET` 会创建全新的网络 namespace，默认只有一块 `lo` 网卡，且处于 down 状态。代码通过 `ioctl(SIOCSIFFLAGS)` 把它启用：

```c
ifr.ifr_flags |= IFF_UP;
ioctl(fd, SIOCSIFFLAGS, &ifr);
```

所以沙箱内可以：

```bash
ping -c 2 127.0.0.1
ip addr          # 只能看到 lo
```

但**访问不了宿主机或外网**。真实 Docker/K8s 会通过 veth pair、bridge、NAT/CNI 给容器配置网络，这是后续可以继续做的实验。

### 6. 进入 BusyBox shell

挂载完成后：

```c
setenv("PATH", "/bin", 1);
setenv("HOME", "/root", 1);
setenv("PS1", "[sandbox] # ", 1);
execv("/bin/sh", shell_args);
```

BusyBox 通过 `argv[0]` 判断要运行哪个 applet；`/bin/sh` 是指向 `/bin/busybox` 的软链接，所以这里启动的是 BusyBox 的 `sh`（ash）。

shell 成为 PID 1。执行 `exit` 后，PID 1 退出，内核销毁该 PID namespace 和 mount namespace，沙箱随之结束。

## 编译与运行

### 1. 检查 BusyBox

```bash
command -v busybox
file "$(command -v busybox)"
```

输出应为 **statically linked**。如果没有安装：

```bash
sudo apt install busybox-static
```

### 2. 编译并运行

```bash
cd linux/namespace/5_docker

gcc -Wall -g main.c -o main
sudo ./main
```

注意事项：

- 必须在 `5_docker` 目录下运行，`rootfs/` 会生成在当前目录
- 必须使用 `sudo`：创建 namespace、`mount`、`pivot_root`、`mknod` 都需要 `CAP_SYS_ADMIN`
- 程序会先准备 rootfs，再启动沙箱

## 预期输出

```text
[宿主机] 父进程 PID = 6210
[宿主机] UTS 命名空间: uts:[4026531838]
[宿主机] IPC 命名空间: ipc:[4026531839]
[宿主机] PID 命名空间: pid:[4026531836]
[宿主机] Mount 命名空间: mnt:[4026531832]
[宿主机] Network 命名空间: net:[4026531833]
[宿主机] hostname = "ubuntu"

[宿主机] 准备独立 rootfs：rootfs/
[宿主机] 复制 BusyBox：/usr/bin/busybox -> rootfs/bin/busybox
[宿主机] 创建 56 个命令软链接（ls、cat、ps、mount、ip、ping 等）
[宿主机] 写入 /etc/passwd、/etc/group、/etc/hosts、/etc/hostname

[宿主机] 开始创建沙箱（CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWNET）...
[宿主机] 沙箱进程在宿主机上的 PID = 6211（容器内看到的是 1）

[容器] 子进程已进入新的 UTS + IPC + PID + Mount + Network 命名空间
[容器] 子进程 PID = 1（新 PID namespace 中的 init 进程）
[容器] UTS 命名空间: uts:[4026532445]
[容器] IPC 命名空间: ipc:[4026532446]
[容器] PID 命名空间: pid:[4026532444]
[容器] Mount 命名空间: mnt:[4026532447]
[容器] Network 命名空间: net:[4026532448]
[容器] 修改前 hostname = "ubuntu"
[容器] 修改后 hostname = "sandbox"
[容器] loopback 已启用（网络仅限 127.0.0.1）
[容器] 挂载传播已设为私有（MS_PRIVATE）
[容器] 已将 rootfs bind mount 为新的根文件系统
[容器] pivot_root 完成，宿主机根文件系统已脱离
[容器] 已挂载 /proc、/sys(ro)、/dev、/dev/pts、/dev/shm、/tmp、/run
[容器] 已创建 /dev/null、/dev/zero、/dev/tty 等设备节点
[容器] Mount 命名空间: mnt:[4026532447]
[容器] Network 命名空间: net:[4026532448]
[容器] 根目录已切换为独立 rootfs，宿主机文件系统不可见
[容器] 可用命令：ls、cat、ps、top、mount、ip、ping、grep 等
[容器] 输入 exit 退出沙箱
```

## 沙箱内验证

进入沙箱后（提示符 `[sandbox] # `）：

```bash
ls /                         # 只有 rootfs 中的目录：bin etc proc sys tmp ...
cat /etc/passwd              # 最小 passwd 文件
hostname                     # sandbox
ps                           # 只有 sh、ps 等容器内进程
mount                        # proc/sysfs/tmpfs/devpts 等
ip addr                      # 只有 lo
ping -c 2 127.0.0.1          # 可以通
cat /proc/1/comm             # sh
df -h /tmp /dev/shm          # tmpfs 大小限制
echo hello > /tmp/a.txt
cat /tmp/a.txt
exit
```

沙箱运行期间，另开宿主机终端：

```bash
cd linux/namespace/5_docker
ls rootfs/                   # 能看到 rootfs 目录，但看不到容器里的 mount
mount | grep rootfs          # 宿主机没有容器的挂载
```

退出后：

```text
[宿主机] 沙箱已退出
[宿主机] hostname = "ubuntu"
[宿主机] rootfs 目录保留在 rootfs/，可执行 rm -rf rootfs 清理
```

## 和 Docker / Kubernetes 的对应关系

| 本示例 | Docker / Kubernetes |
|--------|---------------------|
| `rootfs/` 普通目录 | 镜像只读层 + 容器可写层，默认 overlay2 |
| `pivot_root` | runc 也使用 `pivot_root` 切换容器根 |
| 重新挂载 `/proc` | 每个容器挂载自己的 procfs，正确反映 PID namespace |
| 只读 `/sys` | 容器内 sysfs 只读，并屏蔽部分路径 |
| tmpfs `/dev` + mknod | 运行时创建/绑定必要设备节点，device cgroup 限制 |
| devpts `newinstance` | `docker exec -it` / `kubectl exec -it` 的独立终端 |
| tmpfs `/dev/shm` | Docker 默认 64MB，`--shm-size` 可调 |
| `CLONE_NEWNET` + lo | Pod 有独立网络 namespace；CNI 负责 veth、IP、路由、NAT |
| shell 是 PID 1 | 容器主进程是 PID 1，涉及信号转发和僵尸回收 |
| 无 cgroup/capabilities | Docker/K8s 还会加 cgroup、cap drop、seccomp、AppArmor 等 |

## 常见问题

| 现象 | 原因与处理 |
|------|------------|
| 找不到 BusyBox | 安装 `busybox-static`，确保存在 `/usr/bin/busybox` 或 `/bin/busybox` |
| `execv /bin/sh: No such file or directory` | BusyBox 不是静态链接，复制到 rootfs 后缺少依赖库；安装静态版本 |
| `clone: Operation not permitted` | 没有使用 `sudo` |
| `pivot_root: Invalid argument` | 新根不是挂载点；代码已 bind mount，若仍失败检查运行环境限制 |
| `mount /sys: Permission denied` | 受限环境（如容器内）不允许挂载 sysfs；请在测试虚拟机运行 |
| `mknod: Operation not permitted` | 受限环境禁止创建设备节点 |
| `ping` 不通外网 | 预期行为，Network namespace 只有 lo |
| 容器内写入的文件在宿主机 `rootfs/` 能看到 | rootfs 是宿主机目录，相当于可写层；tmpfs 路径除外 |
| 删除 rootfs 提示权限不足 | rootfs 文件属于 root，使用 `sudo rm -rf rootfs` |
| shell 提示没有 job control | BusyBox ash 作为 PID 1 的简化行为，不影响实验 |

## 安全说明

- 本示例**没有 User namespace**，沙箱内的 root 就是宿主机的 root
- 没有 capabilities 降权、seccomp、cgroup、LSM，不能用来隔离不可信程序
- 代码先设置 `MS_PRIVATE` 再挂载，避免污染宿主机挂载表
- 请只在测试虚拟机中运行

## 清理

```bash
cd linux/namespace/5_docker
sudo rm -rf rootfs
```

`rootfs/` 不会提交到 Git（`.gitignore` 只保留 `*.c` 和 `*.md`）。

## 下一节

[6. User Namespace](../6_user/readme.md)：UID/GID 映射、rootless 容器，以及容器内 root 与宿主机 root 的区别。
