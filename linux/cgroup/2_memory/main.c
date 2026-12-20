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
#define DEFAULT_LIMIT_MB    32
#define CHUNK_BYTES         (1024 * 1024)
#define MAX_CHUNKS          1024

static const char *base_dir = DEFAULT_BASE;

static void usage(const char *prog)
{
    printf("用法：%s [选项]\n", prog);
    printf("\n");
    printf("在 cgroup v2 中限制内存上限，并启动一个不断分配、触碰内存的子进程，观察 OOM。\n");
    printf("\n");
    printf("选项：\n");
    printf("  -b, --base DIR       cgroup v2 基目录，默认 %s\n", DEFAULT_BASE);
    printf("  -m, --limit-mb N     内存上限（MiB），范围 8-512，默认 %d\n", DEFAULT_LIMIT_MB);
    printf("  -h, --help           显示本帮助\n");
    printf("\n");
    printf("示例：\n");
    printf("  sudo ./main\n");
    printf("  sudo ./main --limit-mb 64\n");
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

static unsigned long long read_ull_file(const char *cgdir, const char *name, int *ok)
{
    char path[PATH_MAX];
    char buf[128];
    char *end = NULL;
    unsigned long long value;
    int exists = 0;

    *ok = 0;
    if (join_path(path, sizeof(path), cgdir, name) == -1) {
        return 0;
    }
    exists = (access(path, R_OK) == 0);
    if (!exists) {
        return 0;
    }
    if (read_text(path, buf, sizeof(buf)) == -1) {
        return 0;
    }
    errno = 0;
    value = strtoull(buf, &end, 10);
    if (errno != 0 || end == buf) {
        return 0;
    }
    *ok = 1;
    return value;
}

static int memory_worker(int ready_fd, int limit_mb)
{
    void *chunks[MAX_CHUNKS];
    int chunks_n = 0;

    setvbuf(stdout, NULL, _IONBF, 0);

    printf("[子进程] PID=%d 已启动，等待父进程配置 cgroup...\n", (int)getpid());
    if (wait_for_parent_go(ready_fd) == -1) {
        fprintf(stderr, "[子进程] 父进程未发出开始信号，退出\n");
        return 1;
    }

    printf("[子进程] 开始每次分配并触碰 1 MiB（memory.max = %d MiB）\n", limit_mb);
    for (int i = 0; i < MAX_CHUNKS; i++) {
        volatile unsigned char *p = malloc(CHUNK_BYTES);

        if (p == NULL) {
            printf("[子进程] 第 %d MiB malloc 返回 NULL，进程未被 OOM killer 终止\n",
                   chunks_n + 1);
            return 2;
        }
        chunks[chunks_n++] = (void *)p;

        /* 逐页写入，确保物理页真正被访问并计入 cgroup 内存 */
        for (size_t off = 0; off < CHUNK_BYTES; off += 4096) {
            p[off] = (unsigned char)((i + (int)(off / 4096)) & 0xff);
        }

        if (chunks_n <= 2 || chunks_n % 2 == 0) {
            printf("[子进程] 已分配并触碰 %d MiB\n", chunks_n);
        }
    }

    printf("[子进程] 已分配 %d MiB 仍未触发 OOM，限制可能未生效，主动退出\n",
           chunks_n);
    (void)chunks;
    return 3;
}

static int print_memory_events(const char *cgdir, unsigned long long *oom,
                               unsigned long long *oom_kill)
{
    char path[PATH_MAX];
    char buf[4096];
    char *line_save = NULL;

    *oom = 0;
    *oom_kill = 0;
    if (join_path(path, sizeof(path), cgdir, "memory.events") == -1 ||
        read_text(path, buf, sizeof(buf)) == -1) {
        return -1;
    }

    printf("[cgroup] memory.events：\n");
    for (char *line = strtok_r(buf, "\n", &line_save); line != NULL;
         line = strtok_r(NULL, "\n", &line_save)) {
        char key[64];
        unsigned long long value;

        printf("           %s\n", line);
        if (sscanf(line, "%63s %llu", key, &value) == 2) {
            if (strcmp(key, "oom") == 0) {
                *oom = value;
            } else if (strcmp(key, "oom_kill") == 0) {
                *oom_kill = value;
            }
        }
    }
    return 0;
}

int main(int argc, char *argv[])
{
    int limit_mb = DEFAULT_LIMIT_MB;
    char base[PATH_MAX];
    char cgdir[PATH_MAX];
    char path[PATH_MAX];
    char value[256];
    unsigned long long limit_bytes;
    int ready_pipe[2];
    pid_t child = -1;
    int status = 0;
    unsigned long long oom = 0;
    unsigned long long oom_kill = 0;
    int ok = 0;

    setvbuf(stdout, NULL, _IONBF, 0);

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-b") == 0 || strcmp(argv[i], "--base") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "选项 %s 缺少参数\n", argv[i]);
                return 1;
            }
            base_dir = argv[++i];
        } else if (strcmp(argv[i], "-m") == 0 || strcmp(argv[i], "--limit-mb") == 0) {
            if (i + 1 >= argc || parse_int_range(argv[i + 1], 8, 512, &limit_mb) == -1) {
                fprintf(stderr, "选项 %s 需要 8-512 之间的整数\n", argv[i]);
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

    printf("========== CGroup v2 内存限制实验 ==========\n");
    printf("[父进程] PID=%d，计划设置 memory.max = %d MiB\n", (int)getpid(), limit_mb);

    if (check_cgroup2_base(base) == -1) {
        return 1;
    }
    printf("[cgroup] 使用 cgroup v2 基目录：%s\n", base);

    if (enable_controller(base, "memory") == -1) {
        return 1;
    }
    if (create_cgroup_dir(base, "mem", cgdir, sizeof(cgdir)) == -1) {
        return 1;
    }

    if (join_path(path, sizeof(path), cgdir, "memory.max") == -1 ||
        read_text(path, value, sizeof(value)) == -1) {
        remove_cgroup_dir(cgdir);
        return 1;
    }
    value[strcspn(value, "\r\n")] = '\0';
    printf("[cgroup] 默认 memory.max = %s\n", value);

    limit_bytes = (unsigned long long)limit_mb * CHUNK_BYTES;
    snprintf(value, sizeof(value), "%llu", limit_bytes);
    if (write_text(path, value) == -1) {
        fprintf(stderr, "[cgroup] 写入 memory.max 失败：%s\n", strerror(errno));
        remove_cgroup_dir(cgdir);
        return 1;
    }
    if (read_text(path, value, sizeof(value)) == -1) {
        remove_cgroup_dir(cgdir);
        return 1;
    }
    value[strcspn(value, "\r\n")] = '\0';
    printf("[cgroup] 已设置 memory.max = %s（%d MiB = %llu 字节）\n",
           value, limit_mb, limit_bytes);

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
        return memory_worker(ready_pipe[0], limit_mb);
    }

    close(ready_pipe[0]);
    if (attach_pid(cgdir, child) == -1 || signal_child_go(ready_pipe[1]) == -1) {
        close(ready_pipe[1]);
        kill(child, SIGKILL);
        while (waitpid(child, NULL, 0) == -1 && errno == EINTR) {
        }
        kill_cgroup_tasks(cgdir);
        remove_cgroup_dir(cgdir);
        return 1;
    }
    close(ready_pipe[1]);

    printf("[父进程] 等待子进程分配内存并触发 cgroup OOM...\n");
    while (waitpid(child, &status, 0) == -1) {
        if (errno != EINTR) {
            perror("waitpid");
            kill_cgroup_tasks(cgdir);
            remove_cgroup_dir(cgdir);
            return 1;
        }
    }

    printf("\n[父进程] 子进程已退出：");
    if (WIFSIGNALED(status)) {
        printf("被信号 %d（%s）终止\n", WTERMSIG(status), strsignal(WTERMSIG(status)));
    } else if (WIFEXITED(status)) {
        printf("退出码 %d\n", WEXITSTATUS(status));
    } else {
        printf("未知状态 0x%x\n", status);
    }

    print_memory_events(cgdir, &oom, &oom_kill);

    {
        unsigned long long peak = read_ull_file(cgdir, "memory.peak", &ok);
        if (ok) {
            printf("[cgroup] memory.peak = %llu 字节（约 %.1f MiB）\n",
                   peak, (double)peak / (1024.0 * 1024.0));
        }
        {
            unsigned long long current = read_ull_file(cgdir, "memory.current", &ok);
            if (ok) {
                printf("[cgroup] memory.current = %llu 字节（约 %.1f MiB）\n",
                       current, (double)current / (1024.0 * 1024.0));
            }
        }
    }

    if (WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL && oom_kill > 0) {
        printf("[结果] 验证成功：内存触及 memory.max，cgroup OOM killer 终止了子进程\n");
    } else if (WIFEXITED(status) && WEXITSTATUS(status) == 2) {
        printf("[结果] 子进程 malloc 返回 NULL，但没有被 OOM killer 终止（与内核/overcommit 配置有关）\n");
    } else {
        printf("[结果] 未观察到预期的 cgroup OOM 终止（oom=%llu，oom_kill=%llu）\n",
               oom, oom_kill);
    }

    kill_cgroup_tasks(cgdir);
    remove_cgroup_dir(cgdir);
    return 0;
}
