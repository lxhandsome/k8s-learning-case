#define _GNU_SOURCE
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* 定义一个给 clone 用的栈，栈大小1M */
#define STACK_SIZE (1024 * 1024)
/* 沙箱的根文件系统目录，必须以 5_docker 为工作目录运行 */
#define ROOTFS_DIR "rootfs"
#define SANDBOX_HOSTNAME "sandbox"
#define BUSYBOX_PATH "/usr/bin/busybox"
#define BUSYBOX_FALLBACK "/bin/busybox"

static char container_stack[STACK_SIZE];

static char *const shell_args[] = {
    "/bin/sh",
    "-i",
    NULL
};

/* 沙箱内提供的命令集合，全部是 BusyBox 的软链接 */
static const char *const applets[] = {
    "sh", "ls", "cat", "echo", "pwd", "mount", "umount", "mountpoint",
    "ps", "top", "free", "df", "du",
    "mkdir", "rmdir", "rm", "cp", "mv", "ln", "touch",
    "grep", "sed", "awk", "head", "tail", "wc", "sort", "uniq", "tr", "cut",
    "id", "whoami", "env", "uname", "date", "sleep", "kill", "dmesg", "sysctl",
    "chmod", "chown", "find", "which", "tty", "true", "false", "printf", "test",
    "readlink", "stat", "sync", "hostname", "ip", "ping", "ifconfig", "netstat",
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

/* 打印当前进程的 hostname */
static void print_hostname(const char *tag)
{
    char hostname[256] = {0};

    if (gethostname(hostname, sizeof(hostname) - 1) == -1) {
        perror("gethostname");
        return;
    }
    printf("%s hostname = \"%s\"\n", tag, hostname);
}

static int make_dir(const char *path, mode_t mode)
{
    if (mkdir(path, mode) == -1 && errno != EEXIST) {
        perror(path);
        return -1;
    }
    return 0;
}

static int make_symlink(const char *target, const char *linkpath)
{
    /* 先删除旧链接/文件，保证可以重复运行 */
    unlink(linkpath);
    if (symlink(target, linkpath) == -1) {
        perror(linkpath);
        return -1;
    }
    return 0;
}

static int write_text(const char *path, const char *text)
{
    FILE *fp = fopen(path, "w");

    if (fp == NULL) {
        perror(path);
        return -1;
    }
    if (fputs(text, fp) == EOF) {
        perror(path);
        fclose(fp);
        return -1;
    }
    if (fclose(fp) != 0) {
        perror(path);
        return -1;
    }
    return 0;
}

static int copy_file(const char *src, const char *dst)
{
    int in = open(src, O_RDONLY);
    int out = -1;
    char buf[65536];
    ssize_t n;

    if (in == -1) {
        perror(src);
        return -1;
    }
    out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (out == -1) {
        perror(dst);
        close(in);
        return -1;
    }

    while ((n = read(in, buf, sizeof(buf))) > 0) {
        char *p = buf;
        ssize_t left = n;

        while (left > 0) {
            ssize_t written = write(out, p, (size_t)left);
            if (written == -1) {
                perror("write");
                close(in);
                close(out);
                return -1;
            }
            p += written;
            left -= written;
        }
    }
    if (n == -1) {
        perror("read");
        close(in);
        close(out);
        return -1;
    }

    if (fchmod(out, 0755) == -1) {
        perror("fchmod");
        close(in);
        close(out);
        return -1;
    }
    close(in);
    close(out);
    return 0;
}

/*
 * 在宿主机上准备一个最小 rootfs：
 * - 复制静态链接的 BusyBox
 * - 为常用命令创建软链接
 * - 写入最小 /etc 配置
 */
static int prepare_rootfs(void)
{
    static const char *const dirs[] = {
        ROOTFS_DIR, ROOTFS_DIR "/bin", ROOTFS_DIR "/dev", ROOTFS_DIR "/etc",
        ROOTFS_DIR "/home", ROOTFS_DIR "/mnt", ROOTFS_DIR "/proc", ROOTFS_DIR "/root",
        ROOTFS_DIR "/run", ROOTFS_DIR "/sys", ROOTFS_DIR "/tmp", ROOTFS_DIR "/usr",
        ROOTFS_DIR "/usr/bin", ROOTFS_DIR "/var", ROOTFS_DIR "/var/tmp", NULL
    };
    const char *busybox = BUSYBOX_PATH;
    char path[512];
    size_t i;
    int count = 0;

    printf("[宿主机] 准备独立 rootfs：%s/\n", ROOTFS_DIR);
    for (i = 0; dirs[i] != NULL; i++) {
        if (make_dir(dirs[i], 0755) == -1) {
            return -1;
        }
    }

    if (access(busybox, X_OK) == -1 && access(BUSYBOX_FALLBACK, X_OK) == 0) {
        busybox = BUSYBOX_FALLBACK;
    }
    if (access(busybox, X_OK) == -1) {
        fprintf(stderr, "[宿主机] 找不到 BusyBox，请先安装 busybox-static\n");
        return -1;
    }

    int n = snprintf(path, sizeof(path), "%s/bin/busybox", ROOTFS_DIR);
    if (n < 0 || (size_t)n >= sizeof(path)) {
        return -1;
    }
    if (copy_file(busybox, path) == -1) {
        return -1;
    }
    printf("[宿主机] 复制 BusyBox：%s -> %s\n", busybox, path);

    for (i = 0; applets[i] != NULL; i++) {
        n = snprintf(path, sizeof(path), "%s/bin/%s", ROOTFS_DIR, applets[i]);
        if (n < 0 || (size_t)n >= sizeof(path)) {
            return -1;
        }
        if (make_symlink("/bin/busybox", path) == -1) {
            return -1;
        }
        count++;
    }
    printf("[宿主机] 创建 %d 个命令软链接（ls、cat、ps、mount、ip、ping 等）\n", count);

    if (write_text(ROOTFS_DIR "/etc/passwd",
                   "root:x:0:0:root:/root:/bin/sh\n"
                   "nobody:x:65534:65534:nobody:/nonexistent:/bin/false\n") == -1 ||
        write_text(ROOTFS_DIR "/etc/group", "root:x:0:\nnogroup:x:65534:\n") == -1 ||
        write_text(ROOTFS_DIR "/etc/hosts",
                   "127.0.0.1 localhost sandbox\n"
                   "::1 localhost\n") == -1 ||
        write_text(ROOTFS_DIR "/etc/hostname", SANDBOX_HOSTNAME "\n") == -1 ||
        write_text(ROOTFS_DIR "/etc/resolv.conf",
                   "# 本沙箱没有外部网络，仅启用 loopback\n") == -1) {
        return -1;
    }
    if (make_symlink("/proc/mounts", ROOTFS_DIR "/etc/mtab") == -1) {
        return -1;
    }

    printf("[宿主机] 写入 /etc/passwd、/etc/group、/etc/hosts、/etc/hostname\n");
    return 0;
}

/* 在新的 network namespace 中启用 loopback，使 127.0.0.1 可用 */
static int bring_up_loopback(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq ifr;

    if (fd == -1) {
        perror("socket");
        return -1;
    }

    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, "lo", IFNAMSIZ - 1);

    if (ioctl(fd, SIOCGIFFLAGS, &ifr) == -1) {
        perror("SIOCGIFFLAGS");
        close(fd);
        return -1;
    }
    ifr.ifr_flags |= IFF_UP;
    if (ioctl(fd, SIOCSIFFLAGS, &ifr) == -1) {
        perror("SIOCSIFFLAGS");
        close(fd);
        return -1;
    }

    close(fd);
    return 0;
}

static int create_device(const char *path, mode_t mode, unsigned int major_num, unsigned int minor_num)
{
    unlink(path);
    if (mknod(path, mode, makedev(major_num, minor_num)) == -1) {
        perror(path);
        return -1;
    }
    return 0;
}

/*
 * 构造沙箱的挂载空间：
 * 1. 挂载传播设为 private
 * 2. 把 rootfs bind mount 成挂载点，执行 pivot_root
 * 3. 挂载 proc/sysfs/dev/devpts/dev-shm/tmp/run
 * 4. 创建基本设备节点
 */
static int setup_sandbox(void)
{
    char oldroot[512];
    int n;

    /* 1. 防止容器内的挂载传播回宿主机 */
    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == -1) {
        perror("[容器] mount(MS_REC | MS_PRIVATE)");
        return -1;
    }
    printf("[容器] 挂载传播已设为私有（MS_PRIVATE）\n");

    /* 2. pivot_root 要求新根是一个挂载点 */
    if (mount(ROOTFS_DIR, ROOTFS_DIR, NULL, MS_BIND | MS_REC, NULL) == -1) {
        perror("[容器] bind mount rootfs");
        return -1;
    }
    printf("[容器] 已将 %s bind mount 为新的根文件系统\n", ROOTFS_DIR);

    /* 3. 切换到新根，并把旧根卸载掉 */
    n = snprintf(oldroot, sizeof(oldroot), "%s/.oldroot", ROOTFS_DIR);
    if (n < 0 || (size_t)n >= sizeof(oldroot)) {
        return -1;
    }
    if (make_dir(oldroot, 0755) == -1) {
        return -1;
    }
    if (chdir(ROOTFS_DIR) == -1) {
        perror("[容器] chdir rootfs");
        return -1;
    }
    if (syscall(SYS_pivot_root, ".", ".oldroot") == -1) {
        perror("[容器] pivot_root");
        return -1;
    }
    if (chdir("/") == -1) {
        perror("[容器] chdir /");
        return -1;
    }
    if (umount2("/.oldroot", MNT_DETACH) == -1) {
        perror("[容器] umount2(/.oldroot)");
        return -1;
    }
    if (rmdir("/.oldroot") == -1) {
        perror("[容器] rmdir(/.oldroot)");
        return -1;
    }
    printf("[容器] pivot_root 完成，宿主机根文件系统已脱离\n");

    /* 4. 挂载容器需要的伪文件系统和内存文件系统 */
    if (mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) == -1) {
        perror("[容器] mount /proc");
        return -1;
    }
    if (mount("sysfs", "/sys", "sysfs",
              MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) == -1) {
        perror("[容器] mount /sys");
        return -1;
    }
    if (mount("tmpfs", "/dev", "tmpfs",
              MS_NOSUID | MS_STRICTATIME, "mode=755,size=16m") == -1) {
        perror("[容器] mount /dev");
        return -1;
    }
    if (make_dir("/dev/pts", 0755) == -1 || make_dir("/dev/shm", 0755) == -1) {
        return -1;
    }
    if (mount("devpts", "/dev/pts", "devpts",
              MS_NOSUID | MS_NOEXEC,
              "newinstance,ptmxmode=0666,mode=0620,gid=5") == -1) {
        perror("[容器] mount /dev/pts");
        return -1;
    }
    if (mount("tmpfs", "/dev/shm", "tmpfs",
              MS_NOSUID | MS_NODEV, "size=64m") == -1) {
        perror("[容器] mount /dev/shm");
        return -1;
    }
    if (mount("tmpfs", "/tmp", "tmpfs",
              MS_NOSUID | MS_NODEV, "size=32m") == -1) {
        perror("[容器] mount /tmp");
        return -1;
    }
    if (mount("tmpfs", "/run", "tmpfs",
              MS_NOSUID | MS_NODEV, "size=16m") == -1) {
        perror("[容器] mount /run");
        return -1;
    }
    printf("[容器] 已挂载 /proc、/sys(ro)、/dev、/dev/pts、/dev/shm、/tmp、/run\n");

    /* 5. 创建基本设备节点和 /dev 软链接 */
    if (create_device("/dev/null", S_IFCHR | 0666, 1, 3) == -1 ||
        create_device("/dev/zero", S_IFCHR | 0666, 1, 5) == -1 ||
        create_device("/dev/full", S_IFCHR | 0666, 1, 7) == -1 ||
        create_device("/dev/random", S_IFCHR | 0666, 1, 8) == -1 ||
        create_device("/dev/urandom", S_IFCHR | 0666, 1, 9) == -1 ||
        create_device("/dev/tty", S_IFCHR | 0666, 5, 0) == -1 ||
        create_device("/dev/console", S_IFCHR | 0600, 5, 1) == -1) {
        return -1;
    }
    if (make_symlink("/dev/pts/ptmx", "/dev/ptmx") == -1 ||
        make_symlink("/proc/self/fd", "/dev/fd") == -1 ||
        make_symlink("/proc/self/fd/0", "/dev/stdin") == -1 ||
        make_symlink("/proc/self/fd/1", "/dev/stdout") == -1 ||
        make_symlink("/proc/self/fd/2", "/dev/stderr") == -1) {
        return -1;
    }
    printf("[容器] 已创建 /dev/null、/dev/zero、/dev/tty 等设备节点\n");

    return 0;
}

int container_main(void* arg)
{
    (void)arg;

    printf("\n[容器] 子进程已进入新的 UTS + IPC + PID + Mount + Network 命名空间\n");
    printf("[容器] 子进程 PID = %d（新 PID namespace 中的 init 进程）\n", getpid());
    print_namespace("[容器]", "UTS 命名空间", "uts");
    print_namespace("[容器]", "IPC 命名空间", "ipc");
    print_namespace("[容器]", "PID 命名空间", "pid");
    print_namespace("[容器]", "Mount 命名空间", "mnt");
    print_namespace("[容器]", "Network 命名空间", "net");
    print_hostname("[容器] 修改前");

    if (sethostname(SANDBOX_HOSTNAME, strlen(SANDBOX_HOSTNAME)) == -1) {
        perror("sethostname");
    }
    print_hostname("[容器] 修改后");

    if (bring_up_loopback() == 0) {
        printf("[容器] loopback 已启用（网络仅限 127.0.0.1）\n");
    } else {
        printf("[容器] 警告：loopback 启用失败\n");
    }

    /* 设备节点权限受 umask 影响，这里清掉 umask */
    umask(0);
    if (setup_sandbox() == -1) {
        printf("[容器] 沙箱初始化失败，退出\n");
        return 1;
    }

    print_namespace("[容器]", "Mount 命名空间", "mnt");
    print_namespace("[容器]", "Network 命名空间", "net");
    printf("[容器] 根目录已切换为独立 rootfs，宿主机文件系统不可见\n");
    printf("[容器] 可用命令：ls、cat、ps、top、mount、ip、ping、grep 等\n");
    printf("[容器] 输入 exit 退出沙箱\n");
    fflush(stdout);

    setenv("PATH", "/bin", 1);
    setenv("HOME", "/root", 1);
    setenv("USER", "root", 1);
    setenv("LOGNAME", "root", 1);
    setenv("SHELL", "/bin/sh", 1);
    setenv("PS1", "[sandbox] # ", 1);

    execv(shell_args[0], shell_args);
    perror("execv /bin/sh");
    printf("[容器] 启动 /bin/sh 失败\n");
    return 1;
}

int main()
{
    printf("\n[宿主机] 父进程 PID = %d\n", getpid());
    print_namespace("[宿主机]", "UTS 命名空间", "uts");
    print_namespace("[宿主机]", "IPC 命名空间", "ipc");
    print_namespace("[宿主机]", "PID 命名空间", "pid");
    print_namespace("[宿主机]", "Mount 命名空间", "mnt");
    print_namespace("[宿主机]", "Network 命名空间", "net");
    print_hostname("[宿主机]");

    if (prepare_rootfs() == -1) {
        fprintf(stderr, "[宿主机] rootfs 准备失败\n");
        return 1;
    }

    printf("\n[宿主机] 开始创建沙箱"
           "（CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWNET）...\n");
    fflush(stdout);
    int container_pid = clone(container_main, container_stack + STACK_SIZE,
                              CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWPID |
                              CLONE_NEWNS | CLONE_NEWNET | SIGCHLD,
                              NULL);
    if (container_pid == -1) {
        perror("clone");
        return 1;
    }
    printf("[宿主机] 沙箱进程在宿主机上的 PID = %d（容器内看到的是 1）\n", container_pid);
    fflush(stdout);

    /* 等待沙箱退出 */
    waitpid(container_pid, NULL, 0);

    printf("\n[宿主机] 沙箱已退出\n");
    print_hostname("[宿主机]");
    printf("[宿主机] rootfs 目录保留在 %s/，可执行 rm -rf %s 清理\n",
           ROOTFS_DIR, ROOTFS_DIR);
    return 0;
}
