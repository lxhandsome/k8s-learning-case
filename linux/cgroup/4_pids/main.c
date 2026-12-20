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

#define DEFAULT_BASE     "/sys/fs/cgroup"
#define DEFAULT_MAX_PIDS 20
#define EXTRA_ATTEMPTS   5

struct fork_result {
    int success;
    int attempts;
    int failed_errno;
};

static const char *base_dir = DEFAULT_BASE;

static void usage(const char *prog)
{
    printf("用法：%s [选项]\n", prog);
    printf("\n");
    printf("在 cgroup v2 中限制 pids.max，子进程不断 fork，观察 EAGAIN。\n");
    printf("\n");
    printf("选项：\n");
    printf("  -b, --base DIR      cgroup v2 基目录，默认 %s\n", DEFAULT_BASE);
    printf("  -n, --max N         pids.max 上限，范围 2-100，默认 %d\n", DEFAULT_MAX_PIDS);
    printf("  -h, --help          显示本帮助\n");
    printf("\n");
    printf("示例：\n");
    printf("  sudo ./main\n");
    printf("  sudo ./main --max 10\n");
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

static int write_full(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    size_t off = 0;

    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n == -1) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static int read_full(int fd, void *buf, size_t len)
{
    char *p = buf;
    size_t off = 0;

    while (off < len) {
        ssize_t n = read(fd, p + off, len - off);
        if (n == -1) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static int pids_worker(int ready_fd, int result_fd, int max_pids)
{
    struct fork_result result;
    int attempts;

    setvbuf(stdout, NULL, _IONBF, 0);
    memset(&result, 0, sizeof(result));

    printf("[子进程] PID=%d 已启动，等待父进程配置 cgroup...\n", (int)getpid());
    if (wait_for_parent_go(ready_fd) == -1) {
        fprintf(stderr, "[子进程] 父进程未发出开始信号，退出\n");
        return 1;
    }

    attempts = max_pids + EXTRA_ATTEMPTS;
    printf("[子进程] 开始 fork，最多尝试 %d 次（cgroup 限制 pids.max=%d）\n",
           attempts, max_pids);

    for (int i = 0; i < attempts; i++) {
        pid_t child;

        result.attempts++;
        child = fork();
        if (child == -1) {
            result.failed_errno = errno;
            break;
        }
        if (child == 0) {
            close(ready_fd);
            close(result_fd);
            for (;;) {
                pause();
            }
        }

        result.success++;
        if (result.success <= 3 || result.success % 5 == 0) {
            printf("[子进程] 第 %d 次 fork 成功，子进程 PID=%d\n",
                   result.success, (int)child);
        }
    }

    if (result.failed_errno != 0) {
        printf("[子进程] 第 %d 次 fork 失败：%s（errno=%d）；此前成功 %d 次\n",
               result.attempts, strerror(result.failed_errno),
               result.failed_errno, result.success);
    } else {
        printf("[子进程] 完成 %d 次尝试仍未触发限制，限制可能未生效\n",
               result.attempts);
    }

    if (write_full(result_fd, &result, sizeof(result)) == -1) {
        fprintf(stderr, "[子进程] 写回结果失败：%s\n", strerror(errno));
    }
    close(result_fd);

    /* 保持进程树存活，让父进程观察 pids.current，之后再通过 cgroup.kill 清理 */
    for (;;) {
        pause();
    }
    return 0;
}

static int print_pids_events(const char *cgdir)
{
    char path[PATH_MAX];
    char buf[2048];
    char *line_save = NULL;

    if (join_path(path, sizeof(path), cgdir, "pids.events") == -1 ||
        read_text(path, buf, sizeof(buf)) == -1) {
        return -1;
    }

    printf("[cgroup] pids.events：\n");
    for (char *line = strtok_r(buf, "\n", &line_save); line != NULL;
         line = strtok_r(NULL, "\n", &line_save)) {
        printf("           %s\n", line);
    }
    return 0;
}

int main(int argc, char *argv[])
{
    int max_pids = DEFAULT_MAX_PIDS;
    char base[PATH_MAX];
    char cgdir[PATH_MAX];
    char path[PATH_MAX];
    char value[256];
    int ready_pipe[2] = {-1, -1};
    int result_pipe[2] = {-1, -1};
    pid_t worker = -1;
    struct fork_result result;
    int status = 0;
    unsigned long long pids_current = 0;
    int current_ok = 0;

    setvbuf(stdout, NULL, _IONBF, 0);
    memset(&result, 0, sizeof(result));

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-b") == 0 || strcmp(argv[i], "--base") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "选项 %s 缺少参数\n", argv[i]);
                return 1;
            }
            base_dir = argv[++i];
        } else if (strcmp(argv[i], "-n") == 0 || strcmp(argv[i], "--max") == 0) {
            if (i + 1 >= argc || parse_int_range(argv[i + 1], 2, 100, &max_pids) == -1) {
                fprintf(stderr, "选项 %s 需要 2-100 之间的整数\n", argv[i]);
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

    printf("========== CGroup v2 PIDs 限制实验 ==========\n");
    printf("[父进程] PID=%d，计划设置 pids.max = %d\n", (int)getpid(), max_pids);

    if (check_cgroup2_base(base) == -1) {
        return 1;
    }
    printf("[cgroup] 使用 cgroup v2 基目录：%s\n", base);

    if (enable_controller(base, "pids") == -1) {
        return 1;
    }
    if (create_cgroup_dir(base, "pids", cgdir, sizeof(cgdir)) == -1) {
        return 1;
    }

    if (join_path(path, sizeof(path), cgdir, "pids.max") == -1 ||
        read_text(path, value, sizeof(value)) == -1) {
        remove_cgroup_dir(cgdir);
        return 1;
    }
    value[strcspn(value, "\r\n")] = '\0';
    printf("[cgroup] 默认 pids.max = %s\n", value);

    snprintf(value, sizeof(value), "%d", max_pids);
    if (write_text(path, value) == -1) {
        fprintf(stderr, "[cgroup] 写入 pids.max 失败：%s\n", strerror(errno));
        remove_cgroup_dir(cgdir);
        return 1;
    }
    if (read_text(path, value, sizeof(value)) == -1) {
        remove_cgroup_dir(cgdir);
        return 1;
    }
    value[strcspn(value, "\r\n")] = '\0';
    printf("[cgroup] 已设置 pids.max = %s\n", value);

    if (pipe(ready_pipe) == -1 || pipe(result_pipe) == -1) {
        perror("pipe");
        if (ready_pipe[0] >= 0) {
            close(ready_pipe[0]);
            close(ready_pipe[1]);
        }
        if (result_pipe[0] >= 0) {
            close(result_pipe[0]);
            close(result_pipe[1]);
        }
        remove_cgroup_dir(cgdir);
        return 1;
    }

    worker = fork();
    if (worker == -1) {
        perror("fork");
        close(ready_pipe[0]);
        close(ready_pipe[1]);
        close(result_pipe[0]);
        close(result_pipe[1]);
        remove_cgroup_dir(cgdir);
        return 1;
    }
    if (worker == 0) {
        close(ready_pipe[1]);
        close(result_pipe[0]);
        return pids_worker(ready_pipe[0], result_pipe[1], max_pids);
    }

    close(ready_pipe[0]);
    close(result_pipe[1]);

    if (attach_pid(cgdir, worker) == -1 || signal_child_go(ready_pipe[1]) == -1) {
        close(ready_pipe[1]);
        close(result_pipe[0]);
        kill(worker, SIGKILL);
        while (waitpid(worker, NULL, 0) == -1 && errno == EINTR) {
        }
        kill_cgroup_tasks(cgdir);
        remove_cgroup_dir(cgdir);
        return 1;
    }
    close(ready_pipe[1]);

    if (read_full(result_pipe[0], &result, sizeof(result)) == -1) {
        fprintf(stderr, "[父进程] 读取子进程结果失败：%s\n", strerror(errno));
        close(result_pipe[0]);
        kill_cgroup_tasks(cgdir);
        while (waitpid(worker, NULL, 0) == -1 && errno == EINTR) {
        }
        remove_cgroup_dir(cgdir);
        return 1;
    }
    close(result_pipe[0]);

    if (join_path(path, sizeof(path), cgdir, "pids.current") == 0 &&
        read_text(path, value, sizeof(value)) == 0) {
        pids_current = strtoull(value, NULL, 10);
        current_ok = 1;
        printf("[cgroup] pids.current = %llu\n", pids_current);
    }
    print_pids_events(cgdir);

    printf("\n[父进程] 子进程 fork 统计：成功 %d 次，尝试 %d 次，失败 errno=%d（%s）\n",
           result.success, result.attempts, result.failed_errno,
           result.failed_errno != 0 ? strerror(result.failed_errno) : "无");

    if (result.failed_errno == EAGAIN &&
        result.success == max_pids - 1 &&
        (!current_ok || pids_current == (unsigned long long)max_pids)) {
        printf("[结果] 验证成功：worker 自身占 1 个名额，最多再创建 %d 个子进程；"
               "第 %d 次 fork 因 pids.max 返回 EAGAIN\n",
               max_pids - 1, max_pids);
    } else {
        printf("[结果] 未完全符合预期（pids.max=%d，worker 自身占 1 个名额）\n", max_pids);
    }

    kill_cgroup_tasks(cgdir);
    while (waitpid(worker, &status, 0) == -1 && errno == EINTR) {
        /* 等待 worker 退出 */
    }
    if (WIFSIGNALED(status)) {
        printf("[父进程] worker 被信号 %d（%s）终止\n",
               WTERMSIG(status), strsignal(WTERMSIG(status)));
    }
    remove_cgroup_dir(cgdir);
    return 0;
}
