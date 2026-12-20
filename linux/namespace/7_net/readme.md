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

### 网络设备：网卡、lo、veth、bridge

Linux 中的“网卡”是一个宽泛概念：**任何能收发数据包的网络接口都叫 net_device**，不一定对应物理硬件。

| 设备 | 是什么 | 在容器网络中的角色 |
|------|--------|--------------------|
| 物理网卡 | 由硬件驱动支持，有 MAC、队列、中断，如 `eth0`、`ens33`、`wlan0` | 通常留在宿主机；容器一般使用 veth，不直接占用物理网卡 |
| `lo` | 回环设备，纯软件；每个 network namespace 都自带一块，默认 down | 容器内的 `127.0.0.1`；不同 namespace 的 lo 互不相通 |
| `veth` | 成对出现的虚拟以太网设备，相当于一根虚拟网线 | 一端放容器（通常改名 `eth0`），另一端留宿主机或接网桥 |
| `bridge` | 虚拟二层交换机，如 `docker0` | 连接多个容器的 veth 宿主机端，负责转发以太网帧 |

补充：

- 设备属于且只属于一个 network namespace；把物理网卡移入容器，宿主机就看不到它了
- 接口名在 namespace 内独立，所以宿主机和容器可以都有 `eth0`
- `ip link` 看设备本身（MAC、MTU、UP/DOWN），`ip addr` 看设备上的 IP 地址
- 除了 veth，还有 `tun/tap`、`macvlan`、`ipvlan`、`dummy`、`vlan`、`bond` 等虚拟设备，适用于不同场景

**物理网卡**：真正连到外部网络的硬件接口。容器一般通过 veth/网桥获得网络，而不是把宿主机的物理网卡直接移进去；如果确实要移入，宿主机就失去这块网卡。需要容器拥有独立 MAC/IP 时，常用 `macvlan`/`ipvlan` 在物理网卡上创建虚拟接口。

**lo（loopback）**：完全在本机内部回环的虚拟接口，不经过任何硬件。每个 network namespace 都自动拥有一块 lo，但默认是 down。启用后通常自动带有 `127.0.0.1/8` 和 `::1/128`。

- 访问 `127.0.0.1` 的数据包不会离开当前 network namespace
- 所以容器里的 `127.0.0.1` 不是宿主机的 `127.0.0.1`
- 同一 Pod 的多个容器共享 network namespace，因此共享 lo，可以通过 localhost 通信

**veth**：Virtual Ethernet，成对创建。它不是一个“单块虚拟网卡”，而是两端：

```text
vethA  <======>  vethB
```

- 从 vethA 发出的帧，会从 vethB 收到，反之亦然
- 两端可以分别放在不同的 network namespace 中
- 每个 veth 端有自己的 MAC 地址，默认 MTU 1500
- 通常一端在容器里改名 `eth0`，另一端在宿主机上接网桥
- 删除一端或销毁它所在的 namespace，对端也会被删除

**bridge**：虚拟二层交换机，例如 Docker 的 `docker0`。它维护 MAC 地址表，把帧转发到对应端口。容器 veth 的宿主机端通常“插”在网桥上；网桥本身可以配置 IP，作为容器的默认网关。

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

## 深入：docker0 与 Linux bridge

### 普通交换机在做什么？

交换机是工作在 **OSI 第二层（数据链路层）** 的多端口设备，处理的是以太网帧和 MAC 地址。

它的核心工作：

1. **学习**：从某个端口收到帧时，记录“源 MAC 地址 → 这个端口”，写入 MAC 地址表（FDB/CAM 表）
2. **查表转发**：收到单播帧时，查目的 MAC：
   - 表里有：只从对应端口发出
   - 表里没有（未知单播）：向除入口外的所有端口泛洪
3. **广播/组播**：向所有端口泛洪（VLAN 范围内）
4. **老化**：MAC 表项长时间不用会被删除，适应设备迁移
5. **避免环路**：用 STP/RSTP 等协议阻断冗余链路

交换机和集线器（hub）的区别：

- hub：收到什么就从所有端口复制出去，所有设备共享带宽和冲突域
- switch：按 MAC 定向转发，每个端口有独立带宽

交换机和路由器的区别：

- 交换机在同一 IP 子网/广播域内按 MAC 转发
- 跨子网需要路由器（或三层交换机）按 IP 路由

### Linux bridge：内核里的软件交换机

`docker0` 就是一个 Linux bridge，它是内核 `bridge` 模块创建的**虚拟网络设备**，功能上等价于一台软件交换机。

```text
容器 A eth0                         宿主机 namespace
   │                                    ┌──────────────────┐
   └── vethA 端 ── veth pair ── vethA' ─┤ docker0 (bridge) │
容器 B eth0                             │ 172.17.0.1/16    │
   │                                    │   ├── vethB'    │
   └── vethB 端 ── veth pair ── vethB' ─┤   └── ...        │
                                        └────────┬─────────┘
                                                 │
                                           宿主机 eth0
                                           （NAT 后出网）
```

对应关系：

| 物理交换机 | Linux bridge |
|------------|--------------|
| RJ45 端口 | veth 宿主机端等 net_device |
| 硬件 ASIC 转发 | 内核软件转发 |
| CAM/MAC 表 | 软件 FDB（`bridge fdb`） |
| 交换机管理 IP | bridge 设备自身的 IP（如 `docker0`） |
| STP | 内核 STP（Docker 通常关闭） |
| VLAN | `bridge vlan` / VLAN filtering |

创建和查看：

```bash
# 创建一个网桥
ip link add docker0 type bridge
ip addr add 172.17.0.1/16 dev docker0
ip link set docker0 up

# 把 veth 宿主机端挂到网桥
ip link set vethX master docker0
ip link set vethX up

# 查看
ip link show type bridge
ip link show master docker0
bridge link show master docker0
bridge fdb show dev docker0
```

### 帧是怎么走的？

**容器 A → 容器 B（同网段）**

1. A 发 ARP 广播询问 B 的 MAC
2. 广播帧从 A 的 eth0 出发，经 veth pair 到达宿主机端
3. bridge 把广播帧泛洪到其他端口（包括 B）
4. B 回复 ARP，bridge 学习到 A、B 的 MAC 分别对应哪个端口
5. 之后 A → B 的单播帧只从 B 所在端口发出

这就是二层交换：**A 和 B 的流量不需要经过宿主机的 IP 路由/NAT**。

**容器 A → 外网**

1. A 的默认路由是 `via 172.17.0.1`（docker0）
2. A 用 ARP 获取 docker0 的 MAC，把帧发给网桥
3. bridge 发现目的 MAC 是自己，把帧交给宿主机的 IP 协议栈
4. 宿主机查路由，通过自己的 `eth0` 发出
5. iptables 在 POSTROUTING 做 MASQUERADE，把源地址换成宿主机 IP
6. 返回包按 conntrack 反向转换，回到容器

所以：

- **bridge 负责二层转发**
- **宿主机 IP 栈负责三层路由**
- **iptables/nftables 负责 NAT**
- 三者配合，才构成 Docker 的默认网络

### 它是怎么实现出来的？

Linux bridge 是内核网络子系统的一部分：

- 加载 `bridge` 模块后，内核可以创建 `net_bridge` 对象
- 每个 bridge 有一个软件 FDB（`net_bridge_fdb_entry`），记录 MAC → 端口
- 每个桥接端口是 `net_bridge_port`，对应一个 net_device
- 帧进入端口时，内核在网络层处理之前调用 bridge 的接收钩子（`br_handle_frame`）
- bridge 解析以太网头，学习源 MAC，查 FDB，然后调用 `dev_queue_xmit()` 从目标端口发出
- 目的 MAC 是 bridge 自己时，帧交给本机 IP 协议栈
- bridge 设备本身也是 net_device，可以配置 IP、MAC、MTU，出现在 `ip link` 中

这完全是软件路径，占用 CPU。高性能场景会用：
- eBPF/XDP
- OVS（Open vSwitch）
- SR-IOV / DPDK
- 云厂商的虚拟交换机卸载

Kubernetes 里，不同 CNI 插件可能：
- 使用 Linux bridge（如一些简单 bridge 插件、`cni0`）
- 使用纯 veth + 路由（Calico 的某些模式）
- 使用 eBPF（Cilium）
- 使用 VXLAN/IPIP 等隧道

## veth 的生命周期与清理

7_net 的 veth 一端在容器 network namespace，一端在宿主机。容器退出后：

1. 如果容器 network namespace 中已经没有任何进程，namespace 被销毁
2. namespace 内的网络设备被 unregister
3. veth 是成对的，一端 unregister 会删除对端
4. 宿主机端的 veth 及其 IP 地址、路由、bridge 端口一起消失

所以正常情况下，宿主机端的 veth 会被内核自动清理，不需要手动执行 `ip addr del` 或 `ip link del`。

但以下资源不会被自动清理：

| 资源 | 是否自动清理 |
|------|--------------|
| 匿名 network namespace + veth pair | 是，最后一个进程退出后 |
| 命名 network namespace（`ip netns add`） | 否，需要 `ip netns delete` |
| 两端都在宿主机的 veth | 否 |
| bridge（如 docker0）及其 IP | 否，bridge 是持久对象 |
| iptables/NAT 规则 | 否，需要运行时/CNI 清理 |
| IPAM 地址分配记录 | 否，需要 CNI DEL |
| 容器内仍有后台进程 | 否，namespace 仍存活，veth 也保留 |

代码里仍然保留 `cleanup_veth()`，原因是：

- 处理失败路径：veth 创建后还没移进容器就出错
- 容器里可能还有后台进程，network namespace 没有被销毁
- 显式清理更容易理解和排查

查看是否残留：

```bash
ip link show | grep -E 'veth|vp[0-9]'
ip -d link show <host_if>   # 查看 veth peer 信息
bridge link show
```

有残留时：

```bash
sudo ip link del <host_if>
```

> Docker/CNI 的 veth 通常由运行时和 CNI DEL 清理；内核只负责 namespace 销毁时的设备回收，不负责 bridge、iptables、IPAM 等运行时资源。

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

[Linux CGroup 学习笔记](../../cgroup/readme.md)：资源限制（CPU、内存、块设备 I/O、PID 数）与 Kubernetes 的对应关系。
