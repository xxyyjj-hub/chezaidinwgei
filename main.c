/* main.c - 主程序：共享状态定义、模块生命周期编排、命令行主线程
 *
 * 启动顺序：
 *   1) 解析命令行参数（--data-dir/--host/--port/--selftest/--version/--help）
 *   2) 装载配置 config.ini + 运行期设置 settings.txt
 *   3) 初始化本地存储（记录/事件/离线队列）
 *   4) 按模块表顺序初始化业务模块，再为需要并发执行的模块创建线程
 *   5) 主线程进入命令行循环
 * 退出顺序：
 *   command_loop() 返回 -> 置运行标志为 0 -> 等待全部线程结束 ->
 *   按初始化逆序调用各模块的 deinit -> 释放存储与状态锁
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "alarm.h"
#include "command.h"
#include "common.h"
#include "config.h"
#include "fan_ctrl.h"
#include "indicator.h"
#include "led_key.h"
#include "proto.h"
#include "sensor.h"
#include "store.h"
#include "upload.h"
#include "util.h"

#define ARRAY_LEN(array) (sizeof(array) / sizeof((array)[0]))

/* join_workers() 限时等待单个线程退出的毫秒数。
 * 业务线程正常退出延迟上限约为其周期 10/200/200/200/20/30ms，
 * 5 秒足以覆盖网络/串口有界等待与偶发锁竞争；超过则认为线程被慢速 I/O
 * 或硬件 ioctl 卡住，不再无限等待，直接返回 shell。 */
#define JOIN_WAIT_MS        5000

/* 全部业务线程共享的运行状态与其互斥锁；定义处只有 main.c，
 * 其它模块通过 common.h 的 extern 声明与 GTMT_STATUS_LOCK() 访问。 */
SysStatus g_sys_status;
pthread_mutex_t g_status_mutex = PTHREAD_MUTEX_INITIALIZER;

/* 运行标志：1 继续运行，0 要求所有业务线程退出。 */
volatile int g_app_running = 1;

/* 业务模块描述：名字用于日志，init/deinit 成对出现，
 * worker 为 NULL 表示该模块不需要独立线程（如命令行）。 */
typedef struct {
    const char *name;               /* 模块名，仅用于错误日志 */
    int (*init)(void);              /* 初始化函数，返回 0 表示成功 */
    void *(*worker)(void *);        /* 线程入口，NULL 表示无线程 */
    void (*deinit)(void);           /* 反初始化函数，NULL 表示无需释放 */
    pthread_t tid;                  /* 线程句柄 */
    int started;                    /* 线程是否已创建 */
} Module;

/* 模块表：初始化按数组顺序，反初始化按逆序。
 * indicator 最先初始化：它负责打开三色灯并压低内核 printk 控制台输出，
 * 避免后续各驱动初始化时的调试信息刷屏串口终端；
 * command 最后初始化，因为它依赖其它模块提供的查询接口。 */
static Module g_modules[] = {
    {"indicator", indicator_init, indicator_thread, indicator_deinit, 0, 0},
    {"sensor",    sensor_init,    sensor_thread,    sensor_deinit,    0, 0},
    {"fan_ctrl",  fan_ctrl_init,  fan_ctrl_thread,  fan_ctrl_deinit,  0, 0},
    {"alarm",     alarm_init,     alarm_thread,     alarm_deinit,     0, 0},
    {"led_key",   led_key_init,   led_key_thread,   led_key_deinit,   0, 0},
    {"upload",    upload_init,    upload_thread,    upload_deinit,    0, 0},
    {"command",   command_init,   NULL,             NULL,             0, 0},
};

/* ---------------------------------------------------------------
 * 共享状态接口
 * --------------------------------------------------------------- */

/* 初始化运行控制标志与共享状态。
 * 参数：无。
 * 返回值：无。
 * 说明：互斥锁用静态初始化器创建，无需显式 destroy 之前也能安全使用；
 *       状态清零后把温度阈值填成配置默认值，其余字段由业务模块填充。 */
void status_init(void)
{
    g_app_running = 1;
    memset(&g_sys_status, 0, sizeof(g_sys_status));
    g_sys_status.fan_remote = FAN_REMOTE_AUTO;
    g_sys_status.temp_upper = g_cfg.temp_upper;
    g_sys_status.temp_lower = g_cfg.temp_lower;
    snprintf(g_sys_status.phone, sizeof(g_sys_status.phone), "%s", g_cfg.phone);
}

/* 取共享状态快照。
 * 参数：out —— 输出缓冲区，不能为 NULL。
 * 返回值：无。
 * 说明：加锁后整体复制，保证调用者拿到同一时刻的一致数据。 */
void status_snapshot(SysStatus *out)
{
    GTMT_STATUS_LOCK();
    *out = g_sys_status;
    GTMT_STATUS_UNLOCK();
}

/* 查询运行标志。
 * 返回值：1 继续运行，0 应退出。 */
int app_is_running(void)
{
    return g_app_running;
}

/* 请求所有业务线程退出。
 * 说明：只置标志，真正的等待与资源释放在 main() 中完成。 */
void app_request_exit(void)
{
    g_app_running = 0;
}

/* ---------------------------------------------------------------
 * 模块生命周期
 * --------------------------------------------------------------- */

/* 按模块表顺序初始化。
 * 返回值：0 全部成功；-1 某模块失败（错误模块名写入 stderr）。 */
static int init_modules(void)
{
    size_t i;

    for (i = 0; i < ARRAY_LEN(g_modules); ++i) {
        if (g_modules[i].init == NULL) {
            continue;
        }

        if (g_modules[i].init() != 0) {
            fprintf(stderr, "GTMT: 初始化模块 %s 失败\n", g_modules[i].name);
            return -1;
        }
    }

    return 0;
}

/* 为需要并发的模块创建线程。
 * 返回值：0 全部创建成功；-1 中途失败（已创建的线程由调用者回收）。 */
static int start_workers(void)
{
    size_t i;
    int error;

    for (i = 0; i < ARRAY_LEN(g_modules); ++i) {
        if (g_modules[i].worker == NULL) {
            continue;
        }

        error = pthread_create(&g_modules[i].tid, NULL, g_modules[i].worker, NULL);
        if (error != 0) {
            fprintf(stderr, "GTMT: 创建模块 %s 线程失败: %s\n",
                    g_modules[i].name, strerror(error));
            return -1;
        }

        g_modules[i].started = 1;
    }

    return 0;
}

/* 功能：等待单个业务线程在限时内退出。
 * 参数：th   —— pthread_t，目标线程句柄；
 *       timeout_ms —— 限时等待毫秒数。
 * 返回值：int —— 0 线程正常退出；-ETIMEDOUT 超过时限仍未退出。
 * 核心逻辑：
 *   1) 用 clock_gettime(CLOCK_REALTIME) 计算 deadline；
 *   2) 循环调用 pthread_timedjoin_np()，剩余时间不足时缩短超时；
 *   3) 若线程已退出则返回 0；若 deadline 到达则返回 -ETIMEDOUT。
 * 边界处理：
 *   - pthread_timedjoin_np() 返回 EINTR 时继续按剩余时间重试；
 *   - 该函数是 glibc/Linux 扩展（_GNU_SOURCE），目标平台为 Linux/ARM，符合项目约束；
 *   - 超时后线程句柄不会被关闭，也不调用 deinit，避免 use-after-close。 */
static int join_one_timed(pthread_t th, int timeout_ms)
{
    struct timespec start, deadline, now, remain;
    long remain_ms;
    int error;

    if (clock_gettime(CLOCK_REALTIME, &start) != 0) {
        return pthread_join(th, NULL) == 0 ? 0 : -1;
    }

    deadline.tv_sec = start.tv_sec + timeout_ms / 1000;
    deadline.tv_nsec = start.tv_nsec + (timeout_ms % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000L;
    }

    for (;;) {
        if (clock_gettime(CLOCK_REALTIME, &now) != 0) {
            remain_ms = 0;
        } else {
            remain_ms = (long)(deadline.tv_sec - now.tv_sec) * 1000L
                      + (deadline.tv_nsec - now.tv_nsec) / 1000000L;
        }
        if (remain_ms <= 0) {
            return -ETIMEDOUT;
        }

        remain.tv_sec = remain_ms / 1000;
        remain.tv_nsec = (remain_ms % 1000) * 1000000L;
        error = pthread_timedjoin_np(th, NULL, &remain);
        if (error == 0) {
            return 0;
        }
        if (error == ETIMEDOUT) {
            return -ETIMEDOUT;
        }
        if (error != EINTR) {
            return -1;
        }
    }
}

/* 回收全部已创建的线程，并记录无法按时退出的模块。
 * 参数：failed_names —— const char *[]，输出数组，写入超时模块名指针；
 *       failed_max   —— int，failed_names 容量；
 *       failed_count —— int *，输出实际超时个数。
 * 返回值：无。
 * 说明：调用前必须已置 g_app_running=0。
 *       正常 join 等待 JOIN_WAIT_MS；超过则不再阻塞主线程，而是记录模块名并
 *       交给调用者决定是跳过 deinit 还是直接退出，避免程序卡在"正在退出..."。 */
static void join_workers(const char **failed_names, int failed_max, int *failed_count)
{
    size_t i;
    int error;
    int n = 0;

    for (i = 0; i < ARRAY_LEN(g_modules); ++i) {
        if (!g_modules[i].started) {
            continue;
        }

        error = join_one_timed(g_modules[i].tid, JOIN_WAIT_MS);
        if (error == -ETIMEDOUT) {
            fprintf(stderr, "GTMT: 模块 %s 线程超过 %dms 未退出，跳过 deinit 直接返回 shell\n",
                    g_modules[i].name, JOIN_WAIT_MS);
            if (n < failed_max) {
                failed_names[n] = g_modules[i].name;
            }
            n++;
        } else if (error != 0) {
            fprintf(stderr, "GTMT: 等待模块 %s 线程退出失败: %s\n",
                    g_modules[i].name, strerror(error));
        }

        g_modules[i].started = 0;
    }

    if (failed_count) {
        *failed_count = n;
    }
}

/* 按初始化的逆序释放模块资源。
 * 说明：逆序保证依赖关系正确（例如先停显示再关 I2C 设备）。 */
static void deinit_modules(void)
{
    size_t i = ARRAY_LEN(g_modules);

    while (i > 0) {
        --i;
        if (g_modules[i].deinit != NULL) {
            g_modules[i].deinit();
        }
    }
}

/* ---------------------------------------------------------------
 * 进程级初始化
 * --------------------------------------------------------------- */

/* 安装退出信号处理。
 * 说明：SIGHUP 被忽略，串口调试终端断开时程序继续运行；
 *       SIGINT/SIGTERM 走 command_on_signal()，只置退出标志，不做 I/O。 */
static void install_signals(void)
{
    struct sigaction sa;

    signal(SIGHUP, SIG_IGN);
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = command_on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;                /* 信号只置退出标志，命令行用 poll 轮询检查 */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}

/* ------------------------------------------------------------------
 * fix_clock_if_needed —— 启动时系统时间异常兜底校准
 * 功能：开发板无电池 RTC，重启后系统时间会回到 2015-01-01，导致上报的
 *       0x0200 时间戳比平台已有记录还旧而无法刷新最新位置。启动时若发现
 *       系统时间早于 2024-01-01，则用可执行文件 / 数据文件的修改时间
 *       （NFS 主机时间）自动校准系统时间，之后再重启即不再触发。
 * 参数：const char *argv0 —— 程序自身路径（取可执行文件 mtime）；
 *       const char *data_dir —— 数据目录（取目录内关键文件的 mtime）。
 * 返回值：无（void）。
 * 核心逻辑：
 *   1) 当前时间 >= 2024-01-01（1704067200）直接返回；
 *   2) 在 argv0、/root/gtmt 与数据目录 5 个关键文件中取最大 mtime；
 *   3) 若最大 mtime 仍早于 2024-01-01 则放弃（找不到可信时间）；
 *   4) settimeofday() 写入并打印校准日志。
 * 注意：settimeofday 失败（无权限）时静默保持原时间，不阻断启动；
 *       该兜底只在时间明显异常时触发，不影响正常的网络对时。
 * ------------------------------------------------------------------ */
static void fix_clock_if_needed(const char *argv0, const char *data_dir)
{
    static const char *names[] = { "config.ini", "records.csv", "events.csv",
                                   "settings.txt", NULL };
    char path[600];
    struct stat st;
    time_t now = time(NULL);
    time_t best = 0;
    time_t mt;
    int i;

    if (now >= (time_t)1704067200) {
        return;                         /* 2024-01-01 之后视为正常 */
    }
    if (argv0 && stat(argv0, &st) == 0 && st.st_mtime > best) {
        best = st.st_mtime;
    }
    if (stat("/root/gtmt", &st) == 0 && st.st_mtime > best) {
        best = st.st_mtime;
    }
    for (i = 0; names[i]; i++) {
        snprintf(path, sizeof(path), "%s/%s", data_dir ? data_dir : "data", names[i]);
        if (stat(path, &st) == 0 && st.st_mtime > best) {
            best = st.st_mtime;
        }
    }
    if (best < (time_t)1704067200) {
        return;                         /* 找不到可信时间, 保持不变 */
    }
    mt = best;
    {
        struct timeval tv;

        tv.tv_sec = mt;
        tv.tv_usec = 0;
        if (settimeofday(&tv, NULL) != 0) {
            return;
        }
    }
    {
        char tbuf[32];
        struct tm g;
        time_t t = time(NULL);

        if (localtime_r(&t, &g) &&
            strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", &g) > 0) {
            log_line("[系统] 检测到系统时间异常(2015/未校准), 已按文件修改时间自动校准为 %s", tbuf);
        }
    }
}

/* ------------------------------------------------------------------
 * clock_tcp_connect —— 带超时的 TCP 连接（仅用于启动 HTTP 对时）
 * 功能：以非阻塞 connect + select 在 timeout_ms 内连接指定 IPv4 地址与端口。
 * 参数：const char *ip —— 目标 IPv4 点分十进制地址；
 *       int port —— 目标端口；
 *       int timeout_ms —— 连接超时毫秒数。
 * 返回值：int —— 成功返回已恢复阻塞模式的套接字描述符（>=0）；失败返回 -1。
 * 核心逻辑：
 *   1) socket(AF_INET, SOCK_STREAM) 创建套接字；
 *   2) fcntl 置 O_NONBLOCK 后 connect，若立即成功则跳过等待；
 *   3) 返回 EINPROGRESS 时用 select 等可写，超时或错误即关闭返回 -1；
 *   4) 可写后用 getsockopt(SO_ERROR) 确认连接结果，再恢复原阻塞标志。
 * 注意：仅支持 IPv4；任何失败路径都会关闭已创建的描述符，调用方无需清理。
 * ------------------------------------------------------------------ */
static int clock_tcp_connect(const char *ip, int port, int timeout_ms)
{
    struct sockaddr_in addr;
    struct timeval tv;
    fd_set wfds;
    int fd;
    int flags;
    int err = 0;
    socklen_t elen = sizeof(err);
    int rc;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        close(fd);
        return -1;
    }
    flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        close(fd);
        return -1;
    }
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(fd);
        return -1;
    }
    rc = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        close(fd);
        return -1;
    }
    if (rc < 0) {
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        rc = select(fd + 1, NULL, &wfds, NULL, &tv);
        if (rc <= 0 || !FD_ISSET(fd, &wfds)) {
            close(fd);
            return -1;
        }
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0) {
            close(fd);
            return -1;
        }
    }
    if (fcntl(fd, F_SETFL, flags) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* ------------------------------------------------------------------
 * sync_clock_from_http —— 开机联网校时
 * 功能：向平台 80 端口发送 HTTP HEAD，解析响应头 Date(GMT) 设置系统时间，
 *       解决板子无 RTC 重启回 2015 / 人为设错时间 / 走时偏快等问题。
 * 参数：const char *ip —— 平台 IPv4 地址（来自配置 server_ip）。
 * 返回值：无（void）。
 * 核心逻辑：
 *   1) 连接 ip:80（1500ms 超时），发送 HEAD / HTTP/1.0 请求；
 *   2) 设置 1500ms 接收超时，累计读响应直到空行或出现 GMT；
 *   3) 解析 "Date: Sat, 26 Dec 2026 06:26:29 GMT" 的日期时间字段；
 *   4) 校验月份/日期/年份(2024~2100)/时分秒范围，换算成 UTC 时间戳；
 *   5) 与当前时间偏差 >= 5 秒才 settimeofday，并打印偏差日志。
 * 注意：平台不可达或响应不含合法 Date 时不做任何修改，保留当前时间；
 *       设环境变量 NO_NET_TIMESYNC=1 可在调用方跳过本函数；
 *       时间换算复用 util.c 的 time_from_utc_fields()，不重复实现历法算法。
 * ------------------------------------------------------------------ */
static void sync_clock_from_http(const char *ip)
{
    static const char *mon[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                 "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    char req[160];
    char buf[1024];
    char wday[8];
    char monstr[8];
    int fd;
    int n;
    int total = 0;
    int i;
    int mo = -1;
    int day, year, hh, mm, ss;
    time_t now = time(NULL);
    time_t newt;
    char *hdr;

    if (!ip || !*ip) {
        return;
    }
    fd = clock_tcp_connect(ip, 80, 1500);
    if (fd < 0) {
        return;
    }
    snprintf(req, sizeof(req),
             "HEAD / HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n", ip);
    if (send(fd, req, strlen(req), 0) != (ssize_t)strlen(req)) {
        close(fd);
        return;
    }
    {
        struct timeval rtv;

        rtv.tv_sec = 1;
        rtv.tv_usec = 500000;
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
    }
    while (total < (int)sizeof(buf) - 1) {
        n = (int)recv(fd, buf + total, sizeof(buf) - 1 - (size_t)total, 0);
        if (n <= 0) {
            break;
        }
        total += n;
        buf[total] = '\0';
        if (strstr(buf, "\r\n\r\n") || strstr(buf, "GMT")) {
            break;
        }
    }
    close(fd);
    buf[total] = '\0';
    hdr = strstr(buf, "Date: ");
    if (!hdr) {
        return;
    }
    hdr += 6;   /* 形如: Sat, 26 Dec 2026 06:26:29 GMT */
    if (sscanf(hdr, "%7s %d %7s %d %d:%d:%d",
               wday, &day, monstr, &year, &hh, &mm, &ss) != 7) {
        return;
    }
    for (i = 0; i < 12; i++) {
        if (!strcmp(monstr, mon[i])) {
            mo = i + 1;
            break;
        }
    }
    if (mo < 1 || day < 1 || day > 31 || year < 2024 || year > 2100 ||
        hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 60) {
        return;
    }
    newt = time_from_utc_fields(year, mo, day, hh, mm, ss);
    if (newt <= (time_t)1704067200) {
        return;
    }
    if (newt > now - 5 && newt < now + 5) {
        return;                         /* 偏差很小不折腾 */
    }
    {
        struct timeval tv;
        long diff = (long)(newt - now);

        tv.tv_sec = newt;
        tv.tv_usec = 0;
        if (settimeofday(&tv, NULL) == 0) {
            char tb[32] = "";
            struct tm g;

            if (localtime_r(&newt, &g)) {
                strftime(tb, sizeof(tb), "%Y-%m-%d %H:%M:%S", &g);
            }
            log_line("[系统] 已通过网络对时校准系统时间(偏差 %ld 秒), 当前: %s", diff, tb);
        }
    }
}

/* 解析命令行参数并完成"配置 -> 存储 -> 状态"的启动链。
 * 参数：argc/argv —— 主函数入参。
 * 返回值：0 可以继续启动；1 已经处理完毕应直接退出（--version/--help/--selftest）；
 *         -1 启动失败。
 * 说明：--data-dir 指定数据目录，--host/--port 覆盖平台地址，
 *       --selftest 只做协议自检，不初始化硬件。 */
static int bootstrap(int argc, char **argv)
{
    const char *data_dir = CONFIG_DEFAULT_DATA_DIR;
    const char *host = NULL;
    int port = 0;
    int selftest = 0;
    int i;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--data-dir") && i + 1 < argc) {
            data_dir = argv[++i];
        } else if (!strcmp(argv[i], "--host") && i + 1 < argc) {
            host = argv[++i];
        } else if (!strcmp(argv[i], "--port") && i + 1 < argc) {
            port = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--selftest")) {
            selftest = 1;
        } else if (!strcmp(argv[i], "--version")) {
            printf("%s\n", APP_NAME);
            return 1;
        } else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            printf("用法: gtmt [--data-dir DIR] [--host IP] [--port N] [--selftest]\n"
                   "  --data-dir DIR  指定数据目录（默认 data）\n"
                   "  --host IP       覆盖平台 IP（优先于 config.ini）\n"
                   "  --port N        覆盖平台端口\n"
                   "  --selftest      只运行协议自检后退出\n"
                   "  --version       打印版本\n");
            return 1;
        }
    }

    /* 开发板无 RTC：系统时间明显异常时先用文件修改时间兜底校准 */
    fix_clock_if_needed(argv[0], data_dir);

    if (selftest) {
        /* 自检需要手机号/终端 ID 的默认 BCD，因此先装载出厂默认配置，
         * 但不创建数据目录、不碰硬件，保证 --selftest 可在任何环境执行。 */
        int ok;

        config_set_defaults();
        ok = proto_selftest();
        printf("协议自检: %s\n", ok ? "通过" : "失败");
        return ok ? 1 : -1;
    }

    if (!config_load(data_dir, host, port)) {
        fprintf(stderr, "GTMT: 装载配置失败\n");
        return -1;
    }
    /* 联网对时：以平台 HTTP Date 为准；NO_NET_TIMESYNC=1 可临时跳过 */
    if (!getenv("NO_NET_TIMESYNC")) {
        sync_clock_from_http(g_cfg.server_ip);
    }
    if (store_init(g_cfg.data_dir) != 0) {
        fprintf(stderr, "GTMT: 初始化本地存储失败: %s\n", g_cfg.data_dir);
        return -1;
    }
    /* settings.txt 中的运行期阈值/电话优先于 config.ini */
    config_apply_settings();
    status_init();

    return 0;
}

/* 主函数。
 * 参数：argc/argv —— 命令行参数。
 * 返回值：0 正常退出，1 启动失败。
 * 执行流程：见文件头注释。 */
int main(int argc, char **argv)
{
    int rc;

    setvbuf(stdout, NULL, _IONBF, 0);   /* 串口调试时保证日志实时输出 */
    install_signals();

    rc = bootstrap(argc, argv);
    if (rc != 0) {
        return (rc > 0) ? 0 : 1;
    }

    if (init_modules() != 0) {
        deinit_modules();
        store_deinit();
        return 1;
    }

    if (start_workers() != 0) {
        const char *failed[ARRAY_LEN(g_modules)];
        int failed_n = 0;

        app_request_exit();
        join_workers(failed, ARRAY_LEN(failed), &failed_n);
        deinit_modules();
        store_deinit();
        return 1;
    }

    command_loop();                     /* 主线程处理命令行，返回即代表退出 */

    app_request_exit();                 /* 通知全部业务线程结束 */
    {
        const char *failed[ARRAY_LEN(g_modules)];
        int failed_n = 0;

        join_workers(failed, ARRAY_LEN(failed), &failed_n);
        if (failed_n == 0) {
            /* 所有线程都在 JOIN_WAIT_MS 内正常退出：可以安全释放硬件与存储。 */
            deinit_modules();
            store_deinit();
        } else {
            /* 有线程被慢速 I/O / 硬件 ioctl 卡住：
             * 不能调用 deinit_modules()，否则会 close 线程仍在使用的 fd，
             * 导致 use-after-close；也不能再等，否则 shell 永远不返回。
             * 直接 _exit(0) 让 OS 回收资源，由下次启动时 drv_*_init() 强制复位
             * 硬件输出（继电器/蜂鸣器等默认关闭）。 */
            fprintf(stderr, "GTMT: %d 个模块线程未退出，直接结束进程以返回 shell\n",
                    failed_n);
            store_deinit();
            _exit(0);
        }
    }

    return 0;
}
