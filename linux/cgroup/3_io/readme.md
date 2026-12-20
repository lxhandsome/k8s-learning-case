# 3. 块设备 I/O 限制：io.max 与 dd 实验

> 本节不单独编写 C 程序，使用系统自带的 `dd` 作为 I/O 压力工具
> 上一节：[2. 内存限制](../2_memory/readme.md)
> 下一节：[4. PIDs 限制](../4_pids/readme.md)

## 实验目标

- 理解 cgroup 的 `io`（旧称 `blkio`）控制器限制的是什么
- 在 cgroup v2 中找到实际块设备的 `MAJOR:MINOR`
- 用 `io.max` 限制某个 cgroup 对块设备的读写带宽
- 用 `dd` 对比限制前后的顺序读速度
- 理解 page cache、`O_DIRECT` 对 I/O 限速实验的影响
- 对照 CoolShell 文章中的 cgroup v1 `blkio` 写法

## 基础原理

### io controller 限制什么

cgroup 的 `io` 控制器作用于**块设备层**的 I/O：

- 限制某个 cgroup 对指定块设备的读写带宽（bytes/s）
- 限制某个 cgroup 对指定块设备的 IOPS（每秒 I/O 次数）
- 在多个 cgroup 之间按权重分配 I/O 带宽
- 统计每个 cgroup 的块设备读写量

它**不是**：

- 文件系统目录配额（磁盘空间大小）
- 网络带宽限制（那是 tc/qdisc/eBPF 等）
- 应用层限流

### cgroup v2 的关键文件

| 文件 | 作用 |
|------|------|
| `io.max` | 对指定块设备的硬限制：rbps / wbps / riops / wiops |
| `io.weight` | 竞争时的相对权重，范围 1-10000，默认 100 |
| `io.stat` | 每个块设备的读写字节数、IO 次数统计 |
| `io.pressure` | I/O 压力指标（PSI） |

`io.max` 格式：

```text
<major>:<minor> rbps=<bytes> wbps=<bytes> riops=<n> wiops=<n>
```

- 一个块设备占一行
- 未指定的字段表示不限制（`max`）
- `rbps`：读带宽，bytes/s
- `wbps`：写带宽，bytes/s
- `riops`：读 IOPS
- `wiops`：写 IOPS

示例：

```text
259:1 rbps=1048576
```

表示对 `259:1` 这个块设备，读带宽最多 1048576 字节/秒（1 MiB/s）。

只限制 IOPS：

```text
259:1 riops=100 wiops=100
```

同时限制读写带宽：

```text
259:1 rbps=1048576 wbps=2097152
```

> 块设备编号每台机器不同，**不要照抄 `259:1` 或文章里的 `8:0`**，必须用 `lsblk` 等工具查当前机器的实际编号。

### 为什么需要 O_DIRECT

Linux 会把读过的文件页缓存在 page cache 中：

```text
普通 dd 读文件：
应用 read() → page cache（命中则直接返回）→ 块设备
```

如果文件已经在 page cache 中，`dd` 测量的可能是内存拷贝速度，根本不会产生块设备 I/O，`io.max` 自然看不到效果。因此实验使用：

```bash
dd ... iflag=direct
```

`iflag=direct` 让 `dd` 用 `O_DIRECT` 打开文件，绕过 page cache，直接向块设备发起 I/O，这样才能测量到 cgroup 的块设备限速。

`iflag=direct` 需要文件系统支持 `O_DIRECT`，且读写大小和偏移一般需要按块对齐（`dd bs=1M` 通常没问题）。`ext4`、`xfs` 等本地文件系统一般支持；`tmpfs` 不支持，因为 tmpfs 没有块设备。

### page cache 与 writeback 的影响

- 写文件时默认先写入 page cache，之后由内核回写到磁盘
- 如果只用普通写，`dd` 很快返回，但真正的块设备写入发生在后台，限速效果不明显
- 写实验可使用 `conv=fsync` 并在 cgroup 内执行写操作，或使用 `oflag=direct`
- 读实验用 `iflag=direct` 更直接

### cgroup v1 的对应关系

CoolShell 文章使用 cgroup v1 的 `blkio` 控制器：

```bash
mkdir /sys/fs/cgroup/blkio/haoel

# 格式："major:minor 字节/秒"
echo '<MAJOR>:<MINOR> 1048576' > /sys/fs/cgroup/blkio/haoel/blkio.throttle.read_bps_device
echo '<PID>' >> /sys/fs/cgroup/blkio/haoel/tasks
```

相关的 v1 文件：

```text
/sys/fs/cgroup/blkio/<group>/blkio.throttle.read_bps_device
/sys/fs/cgroup/blkio/<group>/blkio.throttle.write_bps_device
/sys/fs/cgroup/blkio/<group>/blkio.throttle.read_iops_device
/sys/fs/cgroup/blkio/<group>/blkio.throttle.write_iops_device
/sys/fs/cgroup/blkio/<group>/blkio.throttle.io_service_bytes
```

v2 把它们统一为 `io.max`，并且格式从 `"8:0 1048576"` 变成了 `"8:0 rbps=1048576"`。

## 实验步骤

> 本节需要在能写入 `/sys/fs/cgroup` 并拥有 `io` 控制器的环境下执行，通常需要 `sudo`。当前桌面会话 systemd 委托给普通用户的 cgroup 子树只有 `cpu memory pids`，没有 `io`，所以请使用 `sudo` 在根 cgroup 下创建临时子 cgroup。

### 1. 确认 cgroup v2 和 io 控制器

```bash
mount | grep cgroup
# 期望看到：cgroup2 on /sys/fs/cgroup type cgroup2

cat /sys/fs/cgroup/cgroup.controllers
# 期望包含 io，例如：cpuset cpu io memory hugetlb pids rdma misc dmem

cat /sys/fs/cgroup/cgroup.subtree_control
# 期望包含 io
```

如果 `cgroup.subtree_control` 中没有 `io`，先启用：

```bash
echo +io | sudo tee /sys/fs/cgroup/cgroup.subtree_control
```

### 2. 找到测试目录所在文件系统的块设备编号

选一个真实块设备上的目录作为测试文件位置（不要用 `tmpfs`，例如某些系统的 `/tmp` 或 `/dev/shm`）：

```bash
# 查看当前目录所在文件系统类型和挂载点
df -hT .

# 查看根文件系统对应的设备
findmnt -no SOURCE /
# 示例：/dev/nvme0n1p1

# 查询该设备的 MAJOR:MINOR
lsblk -o NAME,MAJ:MIN,FSTYPE,MOUNTPOINTS | grep -E 'NAME|nvme|sd|vd'
```

假设输出类似：

```text
NAME        MAJ:MIN FSTYPE MOUNTPOINTS
nvme0n1     259:0
└─nvme0n1p1 259:1   ext4   /
```

那么测试块设备编号就是：

```text
259:1
```

也可以直接查指定设备：

```bash
lsblk -no MAJ:MIN /dev/nvme0n1p1
```

另一种方式是用 `stat` 查看目录所在设备的编号：

```bash
python3 -c 'import os; st = os.stat("."); print(f"{os.major(st.st_dev)}:{os.minor(st.st_dev)}")'
```

### 3. 准备测试文件

在真实文件系统上创建一个 64 MiB 文件：

```bash
TEST_FILE=/var/tmp/k8s_io_test.bin

dd if=/dev/zero of="$TEST_FILE" bs=1M count=64 conv=fsync
sync
```

`conv=fsync` 会把数据真正刷到磁盘。清理 page cache 不是必须的，因为后面用 `O_DIRECT` 绕过缓存。

### 4. 测量不限制时的基线速度

```bash
dd if="$TEST_FILE" of=/dev/null bs=1M iflag=direct status=progress
```

关注最后一行的速度，例如：

```text
64+0 records in
64+0 records out
67108864 bytes (67 MB, 64 MiB) copied, 0.05 s, 1.3 GB/s
```

实际数值取决于磁盘/SSD/虚拟化环境。

### 5. 创建 cgroup 并设置 io.max

```bash
# 把 MAJ:MIN 替换成上一步查到的实际编号
DEV=259:1

sudo mkdir /sys/fs/cgroup/k8s_io_demo
echo "$DEV rbps=1048576" | sudo tee /sys/fs/cgroup/k8s_io_demo/io.max

cat /sys/fs/cgroup/k8s_io_demo/io.max
# 预期：259:1 rbps=1048576
```

### 6. 把 dd 放入 cgroup 并执行限速读

```bash
sudo sh -c 'echo $$ > /sys/fs/cgroup/k8s_io_demo/cgroup.procs; exec dd "if=$1" of=/dev/null bs=1M iflag=direct status=progress' sh "$TEST_FILE"
```

解释：

- `echo $$ > .../cgroup.procs` 把当前 shell 进程加入 cgroup
- `exec dd ...` 用 `dd` 替换同一个进程，PID 不变，所以 `dd` 仍在 cgroup 内运行
- 读操作绕过 page cache，触发真实的块设备 I/O
- 预期速度被限制在约 1 MiB/s 左右（`1048576` 字节/秒）

如果文件是 64 MiB，1 MiB/s 大约需要 60 秒左右。想更快结束实验，可以把测试文件改成 16 MiB，或者把 `rbps` 调大（如 `4194304`，即 4 MiB/s）。

### 7. 查看 io.stat

实验进行中或结束后可以查看：

```bash
cat /sys/fs/cgroup/k8s_io_demo/io.stat
```

输出类似：

```text
259:1 rbytes=134217728 wbytes=0 rios=... wios=0 dbytes=... dios=...
```

字段含义：

- `rbytes` / `wbytes`：读写字节数
- `rios` / `wios`：读写 IO 次数
- `dbytes` / `dios`：被丢弃的 I/O 统计（含义和取值取决于内核版本与存储设备）

### 8. 清理

```bash
sudo rmdir /sys/fs/cgroup/k8s_io_demo
rm -f "$TEST_FILE"
```

如果 `rmdir` 提示 `Device or resource busy`，说明还有进程在 cgroup 中：

```bash
cat /sys/fs/cgroup/k8s_io_demo/cgroup.procs
sudo sh -c 'echo 1 > /sys/fs/cgroup/k8s_io_demo/cgroup.kill' 2>/dev/null
sudo rmdir /sys/fs/cgroup/k8s_io_demo
```

## 预期现象

- 不限制时，`dd iflag=direct` 的读速度接近磁盘/SSD 的顺序读带宽
- 设置 `io.max` 后，同样的 `dd` 读速度被压低到约 `rbps` 设置值
- `io.stat` 中的 `rbytes` 随读取增加
- 如果不加 `iflag=direct`，文件可能命中 page cache，读速度很快，看不到限速效果

## 扩展实验

### 1. 限制 IOPS

```bash
echo "$DEV riops=100" | sudo tee /sys/fs/cgroup/k8s_io_demo/io.max
```

用小块 I/O（例如 `bs=4k iflag=direct`）测试，观察 IOPS 是否被限制在约 100 次/秒。`io.max` 对 bps 和 iops 可以同时限制，也可以只限制其中一个。

### 2. 限制写带宽

```bash
echo "$DEV wbps=1048576" | sudo tee /sys/fs/cgroup/k8s_io_demo/io.max
```

在 cgroup 内用 `oflag=direct` 或 `conv=fsync` 写文件：

```bash
sudo sh -c 'echo $$ > /sys/fs/cgroup/k8s_io_demo/cgroup.procs; exec dd if=/dev/zero of="$1" bs=1M count=16 oflag=direct status=progress' sh /var/tmp/k8s_io_write_test.bin
```

### 3. io.weight 按比例分配

`io.max` 是硬上限，`io.weight` 是竞争时的相对权重：

```bash
echo 100 | sudo tee /sys/fs/cgroup/k8s_io_a/io.weight
echo 300 | sudo tee /sys/fs/cgroup/k8s_io_b/io.weight
```

两个 cgroup 同时对同一块设备施加 I/O 压力时，权重 300 的 cgroup 大约获得 3 倍的带宽份额。只有在竞争时才有明显效果。

## 与 Kubernetes 的关系

- Kubernetes 的标准 Pod `resources` 字段只支持 CPU、内存和 hugepages，**没有直接暴露块设备 I/O 限速的字段**
- 容器运行时（Docker/containerd）在低层支持块设备限速：
  - Docker：`--device-read-bps`、`--device-write-bps`、`--device-read-iops`、`--device-write-iops`
  - 底层映射到 cgroup 的 `io.max`（v2）或 `blkio.throttle.*`（v1）
- Kubernetes 中如果需要存储 I/O 隔离，通常依靠：
  - 存储侧 QoS/限速（CSI、云盘、Ceph 等）
  - 节点级配置和运行时配置
  - 独立节点池或专用存储类
- 不要把 cgroup 的 `io` 限速和网络带宽限制混淆：网络限速通常在 CNI/tc/eBPF 层完成

## 常见问题

| 现象 | 原因与处理 |
|------|------------|
| `/sys/fs/cgroup/io.max` 不存在 | 根 cgroup 不提供限制文件；创建子 cgroup，并确认父 cgroup 的 `subtree_control` 包含 `io` |
| 写 `io.max` 报 `No such file or directory` 或 `Invalid argument` | 设备 `MAJOR:MINOR` 写错，或目录在 `tmpfs`/`overlay` 上，没有对应块设备；用 `lsblk` 重新确认 |
| 写 `io.max` 报 `Permission denied` | 当前用户/委托子树没有 `io` 控制器权限；使用 `sudo` 或配置委托 |
| 设置的限速没有效果 | 没有绕过 page cache；使用 `iflag=direct`（读）或 `oflag=direct`/`conv=fsync`（写），并确认 `dd` 真的在 cgroup 内 |
| `dd iflag=direct` 报 `Invalid argument` | 文件系统不支持 `O_DIRECT`，或块大小不对齐；换到 ext4/xfs 等本地文件系统，使用 `bs=1M`/`bs=4k` 对齐 |
| 测试文件在 `/tmp` 上速度极快且没有限速效果 | `/tmp` 可能是 tmpfs（内存文件系统），不是块设备；用 `df -hT` 确认，换到真实磁盘目录 |
| `rmdir` 报 `Device or resource busy` | 还有进程在 cgroup 中；用 `cgroup.procs` 查看，结束进程或写 `cgroup.kill` 后再删除 |
| cgroup v1 和文章里的文件对不上 | 文章是 v1（`blkio.throttle.*` + `tasks`），现代系统是 v2（`io.max` + `cgroup.procs`），见本文对照 |

## 下一节

[4. PIDs 限制：pids.max 与 fork bomb 防护](../4_pids/readme.md)
