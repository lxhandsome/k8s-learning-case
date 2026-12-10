# 7. Network Namespace：veth 与网络隔离

> 本节代码：[main.c](./main.c)
> 上一节：[6. User Namespace](../6_user/readme.md)
> 下一节：CGroup / CNI（待完成）

## 实验目标

- 使用 `CLONE_NEWNET` 创建独立的 Network namespace
- 理解新网络 namespace 中只有处于 down 状态的 `lo`
- 用 **veth pair** 把宿主机和容器连接起来
- 配置 IP 并验证宿主机与容器双向 `ping`
- 理解 Docker 的 `docker0` 网桥、veth、NAT，以及 K8s CNI 的位置

## 基础资料：Network namespace 是什么

Network namespace 隔离的是：

- 网络设备（网卡、veth、lo）
- IPv4/IPv6 协议栈
- 路由表
- 防火墙规则（iptables/nftables）
- 端口空间（同一个端口可以在不同 namespace 中同时监听）
- ARP/邻居表、socket 等

新创建的 Network namespace 默认只有一块 `lo` 网卡，并且处于 **down** 状态：

```bash
ip link set lo up
```

宿主机上的 `eth0`、`docker0`、其他 veth 在容器内都看不到。

### veth pair：一根虚拟网线

veth 是成对出现的虚拟网卡：

```text
宿主机 namespace                    容器 network namespace
┌──────────────────┐               ┌──────────────────┐
│ veth-host        │  <========>   │ eth0             │
│ 10.200.1.1/24    │   veth pair   │ 10.200.1.2/24    │
└──────────────────┘               └──────────────────┘
```

- 从一端发出的包会从另一端收到
- 一端放进容器 namespace，另一端留在宿主机
- 两端需要各自配置 IP、启用网卡

### 从 veth 到 Docker 网络

Docker 默认网络大致是：

```text
            宿主机
   ┌─────────────────────────────┐
   │  eth0（物理/虚拟网卡）       │
   │      │                       │
   │  docker0（网桥）             │
   │    ├── vethXXXX ── 容器1 eth0│
   │    └── vethYYYY ── 容器2 eth0│
   └─────────────────────────────┘
```

- **bridge**：虚拟交换机，把多个容器的 veth 宿主机端连在一起
- **NAT**：通过 iptables/nftables MASQUERADE，让容器访问外网
- **IP 转发**：`net.ipv4.ip_forward=1`
- **DNS**：Docker 通过挂载 `/etc/resolv.conf` 或内置 DNS 提供域名解析

本案例为了简单和安全，只做 **一对 veth 直连**，不创建网桥、不改 iptables、不开启 NAT。容器只能和宿主机通信，不能访问外网。

### 和 Kubernetes 的关系

- 每个 Pod 有自己的 Network namespace
- Pod 内的多个容器共享这个 network namespace（同一个 IP、同一端口空间）
- CNI 插件（Calico、Cilium、Flannel 等）负责创建 veth、分配 IP、配置路由和网络策略
- `hostNetwork: true` 的 Pod 直接使用节点网络 namespace

## 代码解读

本节只叠加 `CLONE_NEWNET` 和 `CLONE_NEWUTS`：

```c
int container_pid = clone(container_main, container_stack + STACK_SIZE,
                          CLONE_NEWNET | CLONE_NEWUTS | SIGCHLD,
                          NULL);
```

| 参数 | 作用 |
|------|------|
| `CLONE_NEWNET` | 创建独立网络设备、协议栈、路由表、端口空间 |
| `CLONE_NEWUTS` | 隔离 hostname，便于区分宿主机和容器 |
| `SIGCHLD` | 子进程退出时通知父进程，配合 `waitpid()` 回收 |

本案例没有使用 PID/Mount namespace，目的是把注意力集中在网络上；如果需要完整沙箱，可以和第 5 节的 rootfs/pivot_root 组合。

### 父进程：创建 veth 并配置宿主机端

```text
ip link add veth<pid> type veth peer name vp<pid>
ip link set vp<pid> netns <container-pid>
ip addr add 10.200.1.1/24 dev veth<pid>
ip link set veth<pid> up
```

- `ip link add ... type veth peer name ...`：创建一对虚拟网卡
- `ip link set ... netns <pid>`：把 peer 端放进容器的 network namespace
- 宿主机端分配 `10.200.1.1/24` 并启用

### 子进程：配置容器端

```text
ip link set vp<pid> name eth0
ip addr add 10.200.1.2/24 dev eth0
ip link set eth0 up
ip link set lo up
```

veth 的另一端已经在子进程的 network namespace 中，所以子进程可以直接看到并配置它。

### 同步

父子进程用 pipe 同步：

1. 子进程 clone 后阻塞在 pipe 上
2. 父进程创建 veth、移入 peer、配置宿主机端
3. 父进程通知子进程
4. 子进程配置 `eth0` 和 `lo`，然后 `ping 10.200.1.1` 验证
5. 子进程 exec `/bin/bash`

## 编译与运行

需要 `iproute2` 和 root 权限：

```bash
cd linux/namespace/7_net
gcc -Wall -g main.c -o main
sudo ./main
```

> 创建 network namespace 需要 `CAP_SYS_ADMIN`；创建 veth、配置 IP 需要 `CAP_NET_ADMIN`。都必须用 `sudo`。普通用户运行会得到 `clone: Operation not permitted`。

## 预期输出

```text
[宿主机] 父进程 PID = 28101
[宿主机] Network 命名空间: net:[4026531833]
[宿主机] hostname = "ubuntu"
[宿主机] 网络拓扑：
          宿主机 veth28101 10.200.1.1/24  <-- veth pair -->  vp28101 eth0 10.200.1.2/24
[宿主机] 本实验只做 veth 直连，不配置 bridge/NAT

[宿主机] 开始创建容器（CLONE_NEWNET | CLONE_NEWUTS）...
[宿主机] 容器进程在宿主机上的 PID = 28102
[网络] /usr/sbin/ip link add veth28101 type veth peer name vp28101
[网络] /usr/sbin/ip link set vp28101 netns 28102
[网络] /usr/sbin/ip addr add 10.200.1.1/24 dev veth28101
[网络] /usr/sbin/ip link set veth28101 up
[宿主机] 宿主机侧已就绪：veth28101 = 10.200.1.1/24
[宿主机] 另开一个终端可执行：ping -c 2 10.200.1.2

[容器] 进入新的 Network + UTS 命名空间
[容器] Network 命名空间: net:[4026532448]
[容器] UTS 命名空间: uts:[4026532449]
[容器] 修改后 hostname = "net-ns"
[网络] /usr/sbin/ip link set vp28101 name eth0
[网络] /usr/sbin/ip addr add 10.200.1.2/24 dev eth0
[网络] /usr/sbin/ip link set eth0 up
[网络] /usr/sbin/ip link set lo up
[网络] /usr/sbin/ip addr show
...
[网络] /usr/sbin/ip route show
10.200.1.0/24 dev eth0 proto kernel scope link src 10.200.1.2
[网络] ping -c 2 -W 1 10.200.1.1
PING 10.200.1.1 (10.200.1.1) 56(84) bytes of data.
64 bytes from 10.200.1.1: icmp_seq=1 ttl=64 time=0.0xx ms
64 bytes from 10.200.1.1: icmp_seq=2 ttl=64 time=0.0xx ms
[容器] 在 shell 中可执行：ip addr、ip route、ping 10.200.1.1、exit
[容器] 注意：本案例只有 veth 直连，没有 NAT，不能访问外网
```

## 验证网络隔离

进入容器 shell 后：

```bash
ip addr
# 只看到 lo 和 eth0，看不到宿主机的 eth0/docker0

ip route
# 只有 10.200.1.0/24 的直连路由，没有默认路由

ping -c 2 10.200.1.1
# 可以 ping 通宿主机

ping -c 2 8.8.8.8
# 失败，因为没有 NAT/默认路由
```

在宿主机另开一个终端：

```bash
ip addr show veth28101
# 10.200.1.1/24

ping -c 2 10.200.1.2
# 可以 ping 通容器

ip link show veth28101
# 状态 UP

readlink /proc/<容器宿主PID>/ns/net
# 与宿主机的 net namespace inode 不同
```

注意：`ip netns list` 看不到这个 namespace，因为它是由进程持有的匿名 namespace，不是 `ip netns add` 创建的命名 namespace。Docker 也是用进程 PID 关联 network namespace。

退出容器后：

```text
[宿主机] 容器已退出，network namespace 已销毁，veth 已清理
```

## 端口隔离

Network namespace 也隔离端口空间。可以验证：

```bash
# 容器内启动一个监听 8080 的服务（镜像/宿主 rootfs 里有 python3 即可）
python3 -m http.server 8080
```

然后在宿主机：

```bash
curl http://10.200.1.2:8080/
# 通过 veth 可以访问容器内的服务

# 宿主机自己也可以同时监听 8080，不会和容器冲突
```

这正是同一个端口可以在不同容器中重复使用的原因。

## 与 Kubernetes / Docker 的对应关系

| 本示例 | Docker / Kubernetes |
|--------|---------------------|
| `CLONE_NEWNET` | 每个容器/Pod 独立 network namespace |
| veth pair | 容器网络的核心连接方式 |
| 宿主机端 veth + IP | 对应 Docker 的 `docker0` 网桥或 CNI 的 veth |
| 手动 `ip addr`/`ip route` | CNI 插件自动完成 |
| 没有 NAT | Docker 用 iptables MASQUERADE 让容器访问外网 |
| 没有默认路由 | 真实环境由 CNI 配置路由和网关 |
| 没有 DNS | Docker 内置 DNS / K8s CoreDNS |
| 单容器 veth | K8s Pod 内多容器共享同一个 network namespace |

## 从 veth 到 Docker 网络（概念扩展）

Docker 的默认 bridge 网络大致多做这几步：

1. 创建网桥 `docker0`
2. 给网桥分配网关 IP，例如 `172.17.0.1/16`
3. 为每个容器创建 veth pair，宿主机端挂到 `docker0`
4. 容器内配置 `172.17.0.x/16` 和默认路由 `via 172.17.0.1`
5. 开启 `net.ipv4.ip_forward=1`
6. 用 iptables MASQUERADE 做源地址转换，让容器访问外网
7. 通过 DNS 或 `/etc/resolv.conf` 提供域名解析

K8s 则把第 1～6 步交给 CNI 插件；不同插件可能使用 bridge、veth、IPIP、VXLAN、BGP 或 eBPF。

> 这些操作会修改宿主机的网桥、路由和防火墙，本案例没有自动执行。需要在测试环境实验时，注意准备好清理命令。

## 常见问题

| 现象 | 原因与处理 |
|------|------------|
| `clone: Operation not permitted` | 没有使用 `sudo`，缺少 `CAP_SYS_ADMIN` |
| 找不到 `ip` | 安装 `iproute2` |
| `ip link add ... File exists` | 上次残留了同名 veth；执行 `sudo ip link del veth<pid>` 清理 |
| 容器内 ping 宿主机失败 | 检查两端是否 `UP`、IP 是否在同一网段、宿主机防火墙 |
| 宿主机 ping 容器失败 | 检查宿主机端 `veth` 是否启用、有没有 IP |
| 容器访问不了外网 | 本案例没有默认路由和 NAT，属于预期行为 |
| `ip netns list` 看不到容器 | 进程持有的匿名 namespace 不会出现在列表里 |
| veth 名称过长 | Linux 接口名最长 15 字符；代码用 PID 生成短名称 |
| 容器退出后 veth 还在 | 正常情况下会随 namespace 销毁；代码也会执行 `ip link del` 清理 |

## 安全说明

- 本案例用 root 创建和管理网络 namespace，容器内 root 仍有宿主机权限范围，不是安全边界
- 不要随意对生产主机执行 `ip link`/`iptables` 实验
- 真实容器网络需要配合 CNI、NetworkPolicy、防火墙和流量监控

## 下一节

CGroup / CNI：资源限制（CPU、内存、PID 数）以及更接近 Kubernetes 的容器网络实现。
