#define _GNU_SOURCE
#include <sys/mount.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* 定义一个给 clone 用的栈，栈大小1M */
#define STACK_SIZE (1024 * 1024)
#define SANDBOX_HOSTNAME "user-ns"

static char container_stack[STACK_SIZE];

/* 父子进程同步：父进程写完 uid_map/gid_map 后再通知子进程 */
static int sync_pipe[2];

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

/* 打印真实 UID/GID 和有效 UID/GID */
static void print_ids(const char *tag)
{
    printf("%s uid=%ld euid=%ld gid=%ld egid=%ld\n", tag,
           (long)getuid(), (long)geteuid(),
           (long)getgid(), (long)getegid());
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

/* 向 /proc/<pid>/uid_map、gid_map、setgroups 写入内容 */
static int write_text(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY);
    size_t len = strlen(text);
    size_t off = 0;

    if (fd == -1) {
        perror(path);
        return -1;
    }

    while (off < len) {
        ssize_t written = write(fd, text + off, len - off);
        if (written <= 0) {
            perror(path);
            close(fd);
            return -1;
        }
        off += (size_t)written;
    }

    if (close(fd) == -1) {
        perror(path);
        return -1;
    }
    return 0;
}

static int write_map(pid_t pid, const char *name, const char *content)
{
    char path[64];
    int n = snprintf(path, sizeof(path), "/proc/%d/%s", (int)pid, name);

    if (n < 0 || (size_t)n >= sizeof(path)) {
        return -1;
    }
    return write_text(path, content);
}

int container_main(void* arg)
{
    (void)arg;

    /* 子进程的日志可能因为 exec/failure 被缓冲丢失，直接设为无缓冲 */
    setvbuf(stdout, NULL, _IONBF, 0);

    char status = 0;
    ssize_t n;

    /* 子进程先等待父进程完成 UID/GID 映射 */
    close(sync_pipe[1]);
    printf("[容器] 已创建，等待父进程写入 UID/GID 映射...\n");
    fflush(stdout);

    do {
        n = read(sync_pipe[0], &status, 1);
    } while (n == -1 && errno == EINTR);
    close(sync_pipe[0]);

    if (n != 1 || status != '1') {
        printf("[容器] UID/GID 映射未完成，容器退出\n");
        return 1;
    }

    printf("\n[容器] 映射完成：当前处于新的 User namespace\n");
    print_ids("[容器]");
    print_namespace("[容器]", "User 命名空间", "user");

    /*
     * rootless 容器常见做法：先创建 user namespace 并完成 UID/GID 映射，
     * 再在这个 user namespace 内 unshare UTS/Mount/PID namespace。
     * 这样后续 sethostname()/mount() 的权限检查都发生在新 user namespace 内。
     * 注：单次 clone 同时带 CLONE_NEWUSER 和其他 CLONE_NEW* 也是允许的
     * （内核保证 user namespace 先创建），这里拆成两阶段便于观察每一步。
     */
    if (unshare(CLONE_NEWUTS | CLONE_NEWNS) == -1) {
        perror("[容器] unshare(CLONE_NEWUTS | CLONE_NEWNS)");
        fprintf(stderr,
                "[容器] 提示：Ubuntu 23.10+ 的 AppArmor 会对非特权 user namespace 应用\n"
                "        unprivileged_userns profile，默认禁止继续 unshare/mount。\n"
                "        临时允许（重启后失效）：\n"
                "          sudo sysctl -w kernel.apparmor_restrict_unprivileged_userns=0\n"
                "        或者改用 sudo ./main 运行（映射会变成 0 -> 0）。\n");
        return 1;
    }
    printf("[容器] 已在 user namespace 内创建 UTS + Mount namespace\n");

    /* 防止挂载传播回宿主机 */
    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == -1) {
        perror("[容器] mount(MS_REC | MS_PRIVATE)");
        return 1;
    }

    if (sethostname(SANDBOX_HOSTNAME, strlen(SANDBOX_HOSTNAME)) == -1) {
        perror("[容器] sethostname");
    }
    print_hostname("[容器] 修改后");
    print_namespace("[容器]", "UTS 命名空间", "uts");
    print_namespace("[容器]", "Mount 命名空间", "mnt");

    /* PID namespace 只影响之后 fork 出的子进程 */
    if (unshare(CLONE_NEWPID) == -1) {
        perror("[容器] unshare(CLONE_NEWPID)");
        fprintf(stderr,
                "[容器] 提示：若同样是 Operation not permitted，请参考上面的 AppArmor 说明。\n");
        return 1;
    }
    printf("[容器] 已创建新的 PID namespace，接下来 fork 出 PID 1\n");

    pid_t shell_pid = fork();
    if (shell_pid == -1) {
        perror("fork");
        return 1;
    }

    if (shell_pid == 0) {
        /* 孙进程：新 PID namespace 中的 PID 1 */
        printf("\n[容器 init] 我是新 PID namespace 中的 init 进程，PID = %d\n", getpid());
        print_ids("[容器 init]");
        print_namespace("[容器 init]", "User 命名空间", "user");
        print_namespace("[容器 init]", "UTS 命名空间", "uts");
        print_namespace("[容器 init]", "PID 命名空间", "pid");
        print_namespace("[容器 init]", "Mount 命名空间", "mnt");
        print_hostname("[容器 init]");

        /* 重新挂载 /proc，让 ps 看到新 PID namespace 的进程视图 */
        if (mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) == -1) {
            perror("[容器 init] mount /proc");
            printf("[容器 init] 警告：/proc 未重新挂载，ps 仍会显示宿主机进程\n");
        } else {
            printf("[容器 init] 已重新挂载 /proc，ps 只显示本命名空间的进程\n");
        }

        printf("[容器 init] 在 shell 中可执行：id、cat /proc/self/uid_map、ps、hostname、exit\n");
        printf("[容器 init] 即将启动 /bin/bash\n");
        fflush(stdout);

        execv(container_args[0], container_args);
        perror("execv /bin/bash");
        _exit(127);
    }

    /* 中间的父进程：忽略终端信号，等待 PID 1 的 shell 结束 */
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    waitpid(shell_pid, NULL, 0);
    return 0;
}

int main()
{
    setvbuf(stdout, NULL, _IONBF, 0);

    uid_t uid = geteuid();
    gid_t gid = getegid();

    printf("[宿主机] 父进程 PID = %d\n", getpid());
    print_ids("[宿主机]");
    printf("[宿主机] uid_map/gid_map 的格式：inside-id outside-id length\n");
    print_hostname("[宿主机]");

    if (pipe(sync_pipe) == -1) {
        perror("pipe");
        return 1;
    }

    printf("\n[宿主机] 第一阶段：创建 User namespace（CLONE_NEWUSER）...\n");
    fflush(stdout);

    int container_pid = clone(container_main, container_stack + STACK_SIZE,
                              CLONE_NEWUSER | SIGCHLD,
                              NULL);
    if (container_pid == -1) {
        perror("clone");
        fprintf(stderr,
                "[宿主机] 提示：可能是系统限制了非特权 user namespace。\n"
                "  Ubuntu 23.10+ 默认启用 AppArmor 限制，可检查：\n"
                "    sysctl kernel.apparmor_restrict_unprivileged_userns\n"
                "  临时允许（重启后失效）：\n"
                "    sudo sysctl -w kernel.apparmor_restrict_unprivileged_userns=0\n"
                "  或者改用 sudo ./main 运行（此时是 0 -> 0 映射，无法演示普通用户映射成 root）\n");
        return 1;
    }

    close(sync_pipe[0]);
    printf("[宿主机] 容器进程在宿主机上的 PID = %d\n", container_pid);

    /* Linux 3.19+：非特权用户写 gid_map 前需要先禁用 setgroups */
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/setgroups", (int)container_pid);
    if (write_text(path, "deny") == -1) {
        printf("[宿主机] 提示：写入 setgroups=deny 失败，非 root 下 gid_map 可能失败\n");
    } else {
        printf("[宿主机] 已写入 setgroups=deny\n");
    }

    char content[64];
    int ok = 1;

    snprintf(content, sizeof(content), "0 %ld 1\n", (long)uid);
    if (write_map(container_pid, "uid_map", content) == -1) {
        printf("[宿主机] 写入 uid_map 失败\n");
        ok = 0;
    } else {
        printf("[宿主机] uid_map：容器内 0 -> 宿主机 %ld\n", (long)uid);
    }

    snprintf(content, sizeof(content), "0 %ld 1\n", (long)gid);
    if (write_map(container_pid, "gid_map", content) == -1) {
        printf("[宿主机] 写入 gid_map 失败\n");
        ok = 0;
    } else {
        printf("[宿主机] gid_map：容器内 0 -> 宿主机 %ld\n", (long)gid);
    }

    char status = ok ? '1' : '0';
    if (write(sync_pipe[1], &status, 1) != 1) {
        perror("write sync_pipe");
    }
    close(sync_pipe[1]);
    printf("[宿主机] 映射完成，通知容器继续创建 UTS/PID/Mount namespace\n");

    /* 等待期间不让 Ctrl+C 提前终止父进程 */
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);

    int wait_status = 0;
    waitpid(container_pid, &wait_status, 0);

    printf("\n[宿主机] 容器已退出\n");
    print_ids("[宿主机]");
    print_hostname("[宿主机]");

    if (WIFEXITED(wait_status) && WEXITSTATUS(wait_status) != 0) {
        return WEXITSTATUS(wait_status);
    }
    if (WIFSIGNALED(wait_status)) {
        return 1;
    }
    return 0;
}
