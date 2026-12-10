#define _GNU_SOURCE
#include <sys/types.h>
#include <sys/wait.h>
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* 定义一个给 clone 用的栈，栈大小1M */
#define STACK_SIZE (1024 * 1024)
#define SANDBOX_HOSTNAME "net-ns"

/* 本实验使用的私有网段，避免和宿主机默认网段冲突 */
#define HOST_CIDR "10.200.1.1/24"
#define CHILD_CIDR "10.200.1.2/24"
#define HOST_IP "10.200.1.1"

static char container_stack[STACK_SIZE];

/* 父子进程同步：父进程创建好 veth 并完成宿主机侧配置后通知子进程 */
static int sync_pipe[2];

/* 动态生成 veth 名称，避免和已有网卡冲突（接口名最长 15 字符） */
static char host_if[16];
static char peer_if[16];

/* 宿主机 ip 命令的绝对路径，子进程也使用它 */
static const char *ip_cmd;

char* const container_args[] = {
    "/bin/bash",
    NULL
};

/* 打印当前进程所属的 namespace 编号，便于对比宿主机与容器是否隔离 */
static void print_namespace(const char *tag, const char *label, const char *ns_name)
{
    char path[64];
    char ns_id[128];

    snprintf(path, sizeof(path), "/proc/self/ns/%s", ns_name);
    ssize_t len = readlink(path, ns_id, sizeof(ns_id) - 1);
    if (len == -1) {
        printf("%s %s: 读取失败\n", tag, label);
        return;
    }
    ns_id[len] = '\0';
    printf("%s %s: %s\n", tag, label, ns_id);
}

static void print_hostname(const char *tag)
{
    char hostname[256] = {0};

    if (gethostname(hostname, sizeof(hostname) - 1) == -1) {
        perror("gethostname");
        return;
    }
    printf("%s hostname = \"%s\"\n", tag, hostname);
}

/* 执行一条网络配置命令，并打印命令内容 */
static int run_cmd(const char *fmt, ...)
{
    char cmd[512];
    va_list ap;
    int ret;

    va_start(ap, fmt);
    vsnprintf(cmd, sizeof(cmd), fmt, ap);
    va_end(ap);

    printf("[网络] %s\n", cmd);
    fflush(stdout);

    ret = system(cmd);
    if (ret == -1 || !WIFEXITED(ret) || WEXITSTATUS(ret) != 0) {
        fprintf(stderr, "[网络] 命令失败：%s\n", cmd);
        return -1;
    }
    return 0;
}

/* 清理宿主机侧的 veth；如果已经被内核自动删除，失败也无所谓 */
static void cleanup_veth(void)
{
    char cmd[256];

    if (ip_cmd == NULL || host_if[0] == '\0') {
        return;
    }
    snprintf(cmd, sizeof(cmd), "%s link del %s >/dev/null 2>&1", ip_cmd, host_if);
    system(cmd);
}

int container_main(void* arg)
{
    (void)arg;

    setvbuf(stdout, NULL, _IONBF, 0);
    setenv("PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", 1);

    char status = 0;
    ssize_t n;

    close(sync_pipe[1]);
    printf("[容器] 已创建，等待父进程创建 veth 并完成宿主机侧配置...\n");

    do {
        n = read(sync_pipe[0], &status, 1);
    } while (n == -1 && errno == EINTR);
    close(sync_pipe[0]);

    if (n != 1 || status != '1') {
        printf("[容器] 父进程网络配置失败，容器退出\n");
        return 1;
    }

    printf("\n[容器] 进入新的 Network + UTS 命名空间\n");
    print_namespace("[容器]", "Network 命名空间", "net");
    print_namespace("[容器]", "UTS 命名空间", "uts");

    if (sethostname(SANDBOX_HOSTNAME, strlen(SANDBOX_HOSTNAME)) == -1) {
        perror("sethostname");
    }
    print_hostname("[容器] 修改后");

    /* 新 namespace 里只有 lo，父进程已经把 veth 的另一端移了进来 */
    if (run_cmd("%s link set %s name eth0", ip_cmd, peer_if) == -1 ||
        run_cmd("%s addr add %s dev eth0", ip_cmd, CHILD_CIDR) == -1 ||
        run_cmd("%s link set eth0 up", ip_cmd) == -1 ||
        run_cmd("%s link set lo up", ip_cmd) == -1) {
        printf("[容器] 网络配置失败，容器退出\n");
        return 1;
    }

    printf("[容器] eth0 已配置为 %s，lo 已启用\n", CHILD_CIDR);
    run_cmd("%s addr show", ip_cmd);
    run_cmd("%s route show", ip_cmd);

    if (run_cmd("ping -c 2 -W 1 %s", HOST_IP) == -1) {
        printf("[容器] 警告：ping 宿主机失败，请检查 veth 状态和防火墙\n");
    }

    printf("[容器] 在 shell 中可执行：ip addr、ip route、ping %s、exit\n", HOST_IP);
    printf("[容器] 注意：本案例只有 veth 直连，没有 NAT，不能访问外网\n");
    fflush(stdout);

    execv(container_args[0], container_args);
    perror("execv /bin/bash");
    printf("[容器] 启动 /bin/bash 失败\n");
    return 1;
}

int main()
{
    setvbuf(stdout, NULL, _IONBF, 0);

    ip_cmd = access("/usr/sbin/ip", X_OK) == 0 ? "/usr/sbin/ip" : NULL;
    if (ip_cmd == NULL && access("/sbin/ip", X_OK) == 0) {
        ip_cmd = "/sbin/ip";
    }
    if (ip_cmd == NULL) {
        fprintf(stderr, "找不到 ip 命令，请先安装 iproute2\n");
        return 1;
    }

    if (geteuid() != 0) {
        fprintf(stderr, "[宿主机] 警告：需要 root 权限（请使用 sudo 运行）\n");
    }

    snprintf(host_if, sizeof(host_if), "veth%d", (int)getpid());
    snprintf(peer_if, sizeof(peer_if), "vp%d", (int)getpid());

    printf("[宿主机] 父进程 PID = %d\n", getpid());
    print_namespace("[宿主机]", "Network 命名空间", "net");
    print_hostname("[宿主机]");
    printf("[宿主机] 网络拓扑：\n");
    printf("          宿主机 %s %s  <-- veth pair -->  %s eth0 %s\n",
           host_if, HOST_CIDR, peer_if, CHILD_CIDR);
    printf("[宿主机] 本实验只做 veth 直连，不配置 bridge/NAT\n");

    if (pipe(sync_pipe) == -1) {
        perror("pipe");
        return 1;
    }

    printf("\n[宿主机] 开始创建容器"
           "（CLONE_NEWNET | CLONE_NEWUTS）...\n");
    fflush(stdout);

    int container_pid = clone(container_main, container_stack + STACK_SIZE,
                              CLONE_NEWNET | CLONE_NEWUTS | SIGCHLD,
                              NULL);
    if (container_pid == -1) {
        perror("clone");
        fprintf(stderr, "[宿主机] 提示：创建 Network namespace 需要 CAP_SYS_ADMIN，请使用 sudo 运行\n");
        return 1;
    }

    close(sync_pipe[0]);
    printf("[宿主机] 容器进程在宿主机上的 PID = %d\n", container_pid);

    int ok = 1;

    /* 1. 创建一对 veth，相当于一根虚拟网线 */
    if (run_cmd("%s link add %s type veth peer name %s",
                ip_cmd, host_if, peer_if) == -1) {
        ok = 0;
    }
    /* 2. 把 peer 端放进容器的 network namespace */
    else if (run_cmd("%s link set %s netns %d",
                     ip_cmd, peer_if, (int)container_pid) == -1) {
        ok = 0;
    }
    /* 3. 给宿主机端配置 IP 并启用 */
    else if (run_cmd("%s addr add %s dev %s",
                     ip_cmd, HOST_CIDR, host_if) == -1) {
        ok = 0;
    } else if (run_cmd("%s link set %s up", ip_cmd, host_if) == -1) {
        ok = 0;
    }

    char status = ok ? '1' : '0';
    if (write(sync_pipe[1], &status, 1) != 1) {
        perror("write sync_pipe");
    }
    close(sync_pipe[1]);

    if (!ok) {
        cleanup_veth();
        int wait_status = 0;
        waitpid(container_pid, &wait_status, 0);
        return 1;
    }

    printf("[宿主机] 宿主机侧已就绪：%s = %s\n", host_if, HOST_CIDR);
    printf("[宿主机] 另开一个终端可执行：ping -c 2 10.200.1.2\n");
    printf("[宿主机] 容器退出后会自动清理 veth\n");

    /* 等待期间不让 Ctrl+C 提前终止父进程，让子进程的 shell 处理 */
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);

    int wait_status = 0;
    waitpid(container_pid, &wait_status, 0);

    cleanup_veth();

    printf("\n[宿主机] 容器已退出，network namespace 已销毁，veth 已清理\n");
    print_hostname("[宿主机]");

    if (WIFEXITED(wait_status) && WEXITSTATUS(wait_status) != 0) {
        return WEXITSTATUS(wait_status);
    }
    if (WIFSIGNALED(wait_status)) {
        return 1;
    }
    return 0;
}
