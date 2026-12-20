#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/magic.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef CGROUP2_SUPER_MAGIC
#define CGROUP2_SUPER_MAGIC 0x63677270
#endif

#define DEFAULT_BASE        "/sys/fs/cgroup"
#define DEFAULT_PERCENT     20
#define CPU_PERIOD_US       100000
#define MEASURE_TIME_MS     3000

struct cpu_stat {
    unsigned long long usage_usec;
    unsigned long long user_usec;
    unsigned long long system_usec;
    unsigned long long nr_periods;
    unsigned long long nr_throttled;
    unsigned long long throttled_usec;
};

static const char *base_dir = DEFAULT_BASE;

static void usage(const char *prog)
{
    printf("用法：%s [选项]\n", prog);
    printf("\n");
    printf("在 cgroup v2 中创建一个子 cgroup，限制 CPU 配额，并测量忙循环进程的实际 CPU 使用率。\n");
    printf("\n");
    printf("选项：\n");
    printf("  -b, --base DIR     cgroup v2 基目录，默认 %s\n", DEFAULT_BASE);
    printf("  -p, --percent N    限制 CPU 使用率，范围 1-100，默认 %d%%\n", DEFAULT_PERCENT);
    printf("  -h, --help         显示本帮助\n");
    printf("\n");
    printf("示例：\n");
    printf("  sudo ./main\n");
    printf("  sudo ./main --percent 50\n");
    printf("  ./main --base /sys/fs/cgroup/user.slice/user-1000.slice/user@1000.service\n");
}

static void normalize_path(char *path)
{
    size_t len = strlen(path);

    while (len > 1 && path[len - 1] == '/') {
        path[--len] = '\0';
    }
}

static int parse_int_range(const char *text, int min, int max, int *out)
{
    char *end = NULL;
    long value;

    errno = 0;
    value = strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || value < min || value > max) {
        return -1;
    }
    *out = (int)value;
    return 0;
}

static int join_path(char *out, size_t out_size, const char *dir, const char *name)
{
    int n = snprintf(out, out_size, "%s/%s", dir, name);

    if (n < 0 || (size_t)n >= out_size) {
        fprintf(stderr, "[cgroup] 路径过长：%s/%s\n", dir, name);
        return -1;
    }
    return 0;
}

static int read_text(const char *path, char *buf, size_t size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    size_t total = 0;

    if (fd == -1) {
        fprintf(stderr, "[cgroup] 读取失败 %s：%s\n", path, strerror(errno));
        return -1;
    }

    while (total + 1 < size) {
        ssize_t n = read(fd, buf + total, size - 1 - total);
        if (n == -1) {
            if (errno == EINTR) {
                continue;
            }
            fprintf(stderr, "[cgroup] 读取失败 %s：%s\n", path, strerror(errno));
            close(fd);
            return -1;
        }
        if (n == 0) {
            break;
        }
        total += (size_t)n;
    }

    close(fd);
    buf[total] = '\0';
    return 0;
}

static int write_text(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    size_t len = strlen(text);
    size_t off = 0;

    if (fd == -1) {
        return -1;
    }

    while (off < len) {
        ssize_t n = write(fd, text + off, len - off);
        if (n == -1) {
            if (errno == EINTR) {
                continue;
            }
            int saved = errno;
            close(fd);
            errno = saved;
            return -1;
        }
        off += (size_t)n;
    }

    if (close(fd) == -1) {
        return -1;
    }
    return 0;
}

static int token_present(const char *list, const char *token)
{
    char copy[1024];
    char *save = NULL;

    snprintf(copy, sizeof(copy), "%s", list);
    for (char *tok = strtok_r(copy, " \t\r\n", &save); tok != NULL;
         tok = strtok_r(NULL, " \t\r\n", &save)) {
        if (strcmp(tok, token) == 0) {
            return 1;
        }
    }
    return 0;
}

static int check_cgroup2_base(const char *base)
{
    struct statfs sfs;
    char path[PATH_MAX];

    if (statfs(base, &sfs) == -1) {
        fprintf(stderr, "[cgroup] 无法访问基目录 %s：%s\n", base, strerror(errno));
        return -1;
    }
    if (sfs.f_type != CGROUP2_SUPER_MAGIC) {
        fprintf(stderr, "[cgroup] %s 不是 cgroup v2（unified hierarchy）文件系统\n", base);
        return -1;
    }
    if (join_path(path, sizeof(path), base, "cgroup.controllers") == -1 ||
        access(path, R_OK) == -1) {
        fprintf(stderr, "[cgroup] %s 缺少 cgroup.controllers，不是有效的 cgroup v2 目录\n", base);
        return -1;
    }
    return 0;
}

static int enable_controller(const char *base, const char *controller)
{
    char path[PATH_MAX];
    char buf[4096];
    char command[64];

    if (join_path(path, sizeof(path), base, "cgroup.controllers") == -1 ||
        read_text(path, buf, sizeof(buf)) == -1) {
        return -1;
    }
    if (!token_present(buf, controller)) {
        buf[strcspn(buf, "\r\n")] = '\0';
        fprintf(stderr, "[cgroup] 基目录没有提供控制器 %s；可用控制器：%s\n",
                controller, buf);
        return -1;
    }

    if (join_path(path, sizeof(path), base, "cgroup.subtree_control") == -1 ||
        read_text(path, buf, sizeof(buf)) == -1) {
        return -1;
    }
    if (token_present(buf, controller)) {
        printf("[cgroup] 控制器 %s 已启用（%s/cgroup.subtree_control）\n",
               controller, base);
        return 0;
    }

    snprintf(command, sizeof(command), "+%s", controller);
    if (write_text(path, command) == -1) {
        int saved = errno;
        fprintf(stderr, "[cgroup] 启用控制器 %s 失败（%s）：%s\n",
                controller, path, strerror(saved));
        if (saved == EBUSY) {
            fprintf(stderr, "         原因：基目录 cgroup 直接挂有进程，违反 cgroup v2 的 no-internal-process 规则\n");
        } else if (saved == EACCES || saved == EROFS) {
            fprintf(stderr, "         请使用 sudo，或用 --base 指向委托给当前用户的 cgroup 子树\n");
        }
        return -1;
    }

    printf("[cgroup] 已启用控制器 %s（%s/cgroup.subtree_control）\n",
           controller, base);
    return 0;
}

static int create_cgroup_dir(const char *base, const char *tag,
                             char *out, size_t out_size)
{
    for (int attempt = 0; attempt < 100; attempt++) {
        int n;

        if (attempt == 0) {
            n = snprintf(out, out_size, "%s/k8s_cg_%s_%d", base, tag, (int)getpid());
        } else {
            n = snprintf(out, out_size, "%s/k8s_cg_%s_%d_%d",
                         base, tag, (int)getpid(), attempt);
        }
        if (n < 0 || (size_t)n >= out_size) {
            fprintf(stderr, "[cgroup] cgroup 目录路径过长\n");
            return -1;
        }

        if (mkdir(out, 0755) == 0) {
            printf("[cgroup] 已创建 cgroup：%s\n", out);
            return 0;
        }
        if (errno != EEXIST) {
            int saved = errno;
            fprintf(stderr, "[cgroup] 创建目录失败 %s：%s\n", out, strerror(saved));
            if (saved == EACCES || saved == EROFS) {
                fprintf(stderr,
                        "         请使用 sudo 运行，或把 --base 指向委托给当前用户的 cgroup v2 子树。\n"
                        "         例如当前桌面会话：\n"
                        "           --base /sys/fs/cgroup/user.slice/user-%d.slice/user@%d.service\n",
                        (int)getuid(), (int)getuid());
            }
            return -1;
        }
    }

    fprintf(stderr, "[cgroup] 无法创建唯一 cgroup 目录（尝试次数过多）\n");
    return -1;
}

static int attach_pid(const char *cgdir, pid_t pid)
{
    char path[PATH_MAX];
    char text[32];

    if (join_path(path, sizeof(path), cgdir, "cgroup.procs") == -1) {
        return -1;
    }
    snprintf(text, sizeof(text), "%d", (int)pid);
    if (write_text(path, text) == -1) {
        fprintf(stderr, "[cgroup] 把 PID %d 写入 %s 失败：%s\n",
                (int)pid, path, strerror(errno));
        return -1;
    }
    printf("[cgroup] 已把 PID %d 加入 cgroup.procs\n", (int)pid);
    return 0;
}

static void kill_cgroup_tasks(const char *cgdir)
{
    char path[PATH_MAX];

    if (join_path(path, sizeof(path), cgdir, "cgroup.kill") == 0 &&
        write_text(path, "1") == 0) {
        printf("[cgroup] 已写入 cgroup.kill=1，终止组内所有进程\n");
        return;
    }

    /* 兼容没有 cgroup.kill 的旧内核：逐个 SIGKILL cgroup.procs 中的进程 */
    if (join_path(path, sizeof(path), cgdir, "cgroup.procs") == -1) {
        return;
    }
    for (int round = 0; round < 20; round++) {
        char buf[65536];
        char *save = NULL;
        int found = 0;

        if (read_text(path, buf, sizeof(buf)) == -1) {
            return;
        }
        for (char *tok = strtok_r(buf, " \t\r\n", &save); tok != NULL;
             tok = strtok_r(NULL, " \t\r\n", &save)) {
            long pid = strtol(tok, NULL, 10);
            if (pid > 1) {
                kill((pid_t)pid, SIGKILL);
                found = 1;
            }
        }
        if (!found) {
            return;
        }
        usleep(20000);
    }
}

static int remove_cgroup_dir(const char *cgdir)
{
    for (int i = 0; i < 100; i++) {
        if (rmdir(cgdir) == 0) {
            printf("[cgroup] 已删除 cgroup：%s\n", cgdir);
            return 0;
        }
        if (errno != EBUSY && errno != ENOTEMPTY) {
            fprintf(stderr, "[cgroup] 删除 cgroup 失败 %s：%s\n", cgdir, strerror(errno));
            return -1;
        }
        usleep(20000);
    }
    fprintf(stderr, "[cgroup] 警告：cgroup 仍非空，未删除 %s\n", cgdir);
    return -1;
}

static void sleep_ms(long ms)
{
    struct timespec req;
    req.tv_sec = ms / 1000;
    req.tv_nsec = (ms % 1000) * 1000000L;
    while (nanosleep(&req, &req) == -1 && errno == EINTR) {
        /* 被信号打断时按剩余时间继续等待 */
    }
}

static int wait_for_parent_go(int read_fd)
{
    char c;
    ssize_t n;

    do {
        n = read(read_fd, &c, 1);
    } while (n == -1 && errno == EINTR);
    return (n == 1 && c == '1') ? 0 : -1;
}

static int signal_child_go(int write_fd)
{
    char c = '1';
    ssize_t n;

    do {
        n = write(write_fd, &c, 1);
    } while (n == -1 && errno == EINTR);
    return (n == 1) ? 0 : -1;
}

static int read_cpu_stat(const char *cgdir, struct cpu_stat *st)
{
    char path[PATH_MAX];
    char buf[4096];
    char *save = NULL;

    memset(st, 0, sizeof(*st));
    if (join_path(path, sizeof(path), cgdir, "cpu.stat") == -1 ||
        read_text(path, buf, sizeof(buf)) == -1) {
        return -1;
    }

    for (char *line = strtok_r(buf, "\n", &save); line != NULL;
         line = strtok_r(NULL, "\n", &save)) {
        char key[64];
        unsigned long long value;

        if (sscanf(line, "%63s %llu", key, &value) != 2) {
            continue;
        }
        if (strcmp(key, "usage_usec") == 0) {
            st->usage_usec = value;
        } else if (strcmp(key, "user_usec") == 0) {
            st->user_usec = value;
        } else if (strcmp(key, "system_usec") == 0) {
            st->system_usec = value;
        } else if (strcmp(key, "nr_periods") == 0) {
            st->nr_periods = value;
        } else if (strcmp(key, "nr_throttled") == 0) {
            st->nr_throttled = value;
        } else if (strcmp(key, "throttled_usec") == 0) {
            st->throttled_usec = value;
        }
    }
    return 0;
}

static long long timespec_diff_us(const struct timespec *start,
                                  const struct timespec *end)
{
    return (long long)(end->tv_sec - start->tv_sec) * 1000000LL +
           (long long)(end->tv_nsec - start->tv_nsec) / 1000LL;
}

static int cpu_worker(int ready_fd)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    printf("[子进程] PID=%d 已启动，等待父进程配置 cgroup...\n", (int)getpid());
    if (wait_for_parent_go(ready_fd) == -1) {
        fprintf(stderr, "[子进程] 父进程未发出开始信号，退出\n");
        return 1;
    }

    printf("[子进程] 开始单线程 CPU 忙循环（volatile 累加，不 sleep）\n");
    volatile unsigned long long counter = 0;
    for (;;) {
        counter++;
    }
    return 0;
}

int main(int argc, char *argv[])
{
    int percent = DEFAULT_PERCENT;
    char base[PATH_MAX];
    char cgdir[PATH_MAX];
    char path[PATH_MAX];
    char value[256];
    int quota_us;
    int ready_pipe[2];
    pid_t child = -1;
    struct cpu_stat before;
    struct cpu_stat after;
    struct timespec t0;
    struct timespec t1;

    setvbuf(stdout, NULL, _IONBF, 0);

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-b") == 0 || strcmp(argv[i], "--base") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "选项 %s 缺少参数\n", argv[i]);
                return 1;
            }
            base_dir = argv[++i];
        } else if (strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--percent") == 0) {
            if (i + 1 >= argc || parse_int_range(argv[i + 1], 1, 100, &percent) == -1) {
                fprintf(stderr, "选项 %s 需要 1-100 之间的整数\n", argv[i]);
                return 1;
            }
            i++;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "未知参数：%s\n", argv[i]);
            usage(argv[0]);
            return 1;
        }
    }

    snprintf(base, sizeof(base), "%s", base_dir);
    normalize_path(base);

    printf("========== CGroup v2 CPU 限制实验 ==========\n");
    printf("[父进程] PID=%d，目标 CPU 使用率：%d%%\n", (int)getpid(), percent);

    if (check_cgroup2_base(base) == -1) {
        return 1;
    }
    printf("[cgroup] 使用 cgroup v2 基目录：%s\n", base);

    if (enable_controller(base, "cpu") == -1) {
        return 1;
    }
    if (create_cgroup_dir(base, "cpu", cgdir, sizeof(cgdir)) == -1) {
        return 1;
    }

    if (join_path(path, sizeof(path), cgdir, "cpu.max") == -1 ||
        read_text(path, value, sizeof(value)) == -1) {
        remove_cgroup_dir(cgdir);
        return 1;
    }
    value[strcspn(value, "\r\n")] = '\0';
    printf("[cgroup] 默认 cpu.max = %s\n", value);

    /* cpu.max 的格式是 "quota period"，单位微秒；period 固定为 100000us（100ms） */
    quota_us = percent * CPU_PERIOD_US / 100;
    snprintf(value, sizeof(value), "%d %d", quota_us, CPU_PERIOD_US);
    if (write_text(path, value) == -1) {
        fprintf(stderr, "[cgroup] 写入 cpu.max 失败：%s\n", strerror(errno));
        remove_cgroup_dir(cgdir);
        return 1;
    }
    if (read_text(path, value, sizeof(value)) == -1) {
        kill_cgroup_tasks(cgdir);
        remove_cgroup_dir(cgdir);
        return 1;
    }
    value[strcspn(value, "\r\n")] = '\0';
    printf("[cgroup] 已设置 cpu.max = %s（%d%% ≈ %.2f 个 CPU）\n",
           value, percent, percent / 100.0);

    if (pipe(ready_pipe) == -1) {
        perror("pipe");
        remove_cgroup_dir(cgdir);
        return 1;
    }

    child = fork();
    if (child == -1) {
        perror("fork");
        close(ready_pipe[0]);
        close(ready_pipe[1]);
        remove_cgroup_dir(cgdir);
        return 1;
    }
    if (child == 0) {
        close(ready_pipe[1]);
        return cpu_worker(ready_pipe[0]);
    }

    close(ready_pipe[0]);
    if (attach_pid(cgdir, child) == -1 || signal_child_go(ready_pipe[1]) == -1) {
        close(ready_pipe[1]);
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
        kill_cgroup_tasks(cgdir);
        remove_cgroup_dir(cgdir);
        return 1;
    }
    close(ready_pipe[1]);

    /* 让子进程先跑一小会儿，再开始统计 3 秒窗口 */
    sleep_ms(200);
    if (read_cpu_stat(cgdir, &before) == -1) {
        kill_cgroup_tasks(cgdir);
        waitpid(child, NULL, 0);
        remove_cgroup_dir(cgdir);
        return 1;
    }
    clock_gettime(CLOCK_MONOTONIC, &t0);
    sleep_ms(MEASURE_TIME_MS);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    if (read_cpu_stat(cgdir, &after) == -1) {
        kill_cgroup_tasks(cgdir);
        waitpid(child, NULL, 0);
        remove_cgroup_dir(cgdir);
        return 1;
    }

    {
        long long wall_us = timespec_diff_us(&t0, &t1);
        unsigned long long used_us = after.usage_usec - before.usage_usec;
        unsigned long long throttled_us = after.throttled_usec - before.throttled_usec;
        unsigned long long nr_throttled = after.nr_throttled - before.nr_throttled;
        unsigned long long nr_periods = after.nr_periods - before.nr_periods;
        double ratio = wall_us > 0 ? (double)used_us * 100.0 / (double)wall_us : 0.0;

        printf("\n[结果] 观测窗口：%.3f 秒\n", (double)wall_us / 1000000.0);
        printf("[结果] cgroup 使用 CPU 时间：%.3f 秒，实际 CPU 使用率约 %.1f%%（配额 %d%%）\n",
               (double)used_us / 1000000.0, ratio, percent);
        printf("[结果] cpu.stat 增量：usage_usec=+%llu，nr_periods=+%llu，"
               "nr_throttled=+%llu，throttled_usec=+%llu\n",
               used_us, nr_periods, nr_throttled, throttled_us);

        if (ratio >= percent * 0.8 && ratio <= percent * 1.15) {
            printf("[结果] 验证成功：单线程忙循环被 cpu.max 限制在约 %d%% CPU\n", percent);
        } else {
            printf("[结果] 实测值与 %d%% 偏差较大，请检查系统负载、虚拟化环境或 cgroup 配置\n", percent);
        }
    }

    kill_cgroup_tasks(cgdir);
    while (waitpid(child, NULL, 0) == -1 && errno == EINTR) {
        /* 等待子进程退出 */
    }
    remove_cgroup_dir(cgdir);
    return 0;
}
