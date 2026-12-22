// SPDX-License-Identifier: GPL-3.0-only
//
// PS5 Thermal Logger
// Read-only telemetry logger with a tiny HTTP control interface.
// Does NOT open /dev/icc_fan and does NOT alter the fan controller.
//
// Control page: http://<PS5-IP>:9090/
// Endpoints:    /start  /stop  /status  /exit

#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define CONTROL_PORT 9090
#define LOG_DIR "/data/ptm_logs"
#define SAMPLE_INTERVAL_SEC 5
#define NOTIFY_EVERY_SAMPLES 3
#define SOC_SENSOR_COUNT 16
#define HTTP_BUF_SIZE 4096
#define LOG_PATH_SIZE 256

typedef struct {
    char unused[45];
    char message[3075];
} notify_request_t;

int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);
int sceKernelGetCpuTemperature(int *out_celsius);
int sceKernelGetSocSensorTemperature(int sensor_id, int *out_celsius);
int sceKernelGetCurrentFanDuty(uint16_t *out_duty, uint64_t *chassis);

static bool g_logging = false;
static bool g_exit_requested = false;
static unsigned long g_sample = 0;
static unsigned long g_start_s = 0;
static unsigned long g_next_sample_s = 0;
static char g_log_path[LOG_PATH_SIZE] = "";
static FILE *g_log_fp = NULL;

static void notify(const char *fmt, ...)
{
    notify_request_t req;
    va_list args;

    memset(&req, 0, sizeof(req));
    va_start(args, fmt);
    vsnprintf(req.message, sizeof(req.message), fmt, args);
    va_end(args);

    sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

static unsigned long monotonic_seconds(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return 0;
    }
    return (unsigned long)now.tv_sec;
}

static bool read_fan(uint16_t *raw_out,
                     unsigned *percent_x10_1024_out,
                     unsigned *percent_div10_out)
{
    uint16_t raw = 0;
    uint64_t chassis = 0;

    if (sceKernelGetCurrentFanDuty(&raw, &chassis) != 0) {
        return false;
    }

    /*
     * Keep the raw value as the authoritative measurement.
     *
     * percent_x10_1024:
     *   raw * 100 / 1024, stored in tenths of a percent.
     *   Example raw=218 -> 21.3%
     *
     * percent_div10:
     *   Compatibility value matching owendswang/ps5-fan-control's
     *   current integer display convention (raw / 10).
     */
    unsigned pct_x10_1024 =
        (unsigned)(((uint32_t)raw * 1000u + 512u) / 1024u);

    unsigned pct_div10 = (unsigned)(raw / 10u);
    if (pct_div10 > 100u) {
        pct_div10 = 100u;
    }

    *raw_out = raw;
    *percent_x10_1024_out = pct_x10_1024;
    *percent_div10_out = pct_div10;
    return true;
}

static void read_soc_sensors(bool *soc0_ok,
                             int *soc0_c,
                             bool *socmax_ok,
                             int *socmax_c,
                             int *socmax_id)
{
    bool any = false;
    bool zero_ok = false;
    int zero_temp = -1;
    int max_temp = -1;
    int max_id = -1;

    for (int sensor = 0; sensor < SOC_SENSOR_COUNT; ++sensor) {
        int temp = -1;
        int rc = sceKernelGetSocSensorTemperature(sensor, &temp);

        if (rc == 0 && temp >= 0 && temp <= 130) {
            if (sensor == 0) {
                zero_ok = true;
                zero_temp = temp;
            }

            if (!any || temp > max_temp) {
                any = true;
                max_temp = temp;
                max_id = sensor;
            }
        }
    }

    *soc0_ok = zero_ok;
    *soc0_c = zero_temp;
    *socmax_ok = any;
    *socmax_c = max_temp;
    *socmax_id = max_id;
}

static void make_log_path(char *out, size_t out_size)
{
    time_t now = time(NULL);
    struct tm tm_now;

    memset(&tm_now, 0, sizeof(tm_now));
    if (now > 0 && localtime_r(&now, &tm_now) != NULL) {
        snprintf(out, out_size,
                 LOG_DIR "/ptm_%04d%02d%02d_%02d%02d%02d.csv",
                 tm_now.tm_year + 1900,
                 tm_now.tm_mon + 1,
                 tm_now.tm_mday,
                 tm_now.tm_hour,
                 tm_now.tm_min,
                 tm_now.tm_sec);
    } else {
        snprintf(out, out_size,
                 LOG_DIR "/ptm_%lu.csv", monotonic_seconds());
    }
}

static bool start_logging(void)
{
    if (g_logging) {
        return true;
    }

    /* Ignore EEXIST; fopen below is the real success/failure check. */
    mkdir(LOG_DIR, 0777);

    make_log_path(g_log_path, sizeof(g_log_path));
    g_log_fp = fopen(g_log_path, "w");
    if (g_log_fp == NULL) {
        g_log_path[0] = '\0';
        return false;
    }

    fprintf(g_log_fp,
            "sample,elapsed_s,unix_time,"
            "soc0_c,soc_max_c,soc_max_id,cpu_c,"
            "fan_raw,fan_percent_1024,fan_percent_div10\n");
    fflush(g_log_fp);

    g_sample = 0;
    g_start_s = monotonic_seconds();
    g_next_sample_s = g_start_s; /* First sample immediately. */
    g_logging = true;

    notify("[Thermal Logger]\nSTARTED\n5 sec CSV / 15 sec overlay");
    return true;
}

static void stop_logging(bool show_notification)
{
    if (!g_logging) {
        return;
    }

    g_logging = false;

    if (g_log_fp != NULL) {
        fflush(g_log_fp);
        fclose(g_log_fp);
        g_log_fp = NULL;
    }

    if (show_notification) {
        notify("[Thermal Logger]\nSTOPPED\n%lu samples saved", g_sample);
    }
}

static bool append_sample(unsigned long sample,
                          unsigned long elapsed_s,
                          long long unix_time,
                          bool soc0_ok,
                          int soc0_c,
                          bool socmax_ok,
                          int socmax_c,
                          int socmax_id,
                          bool cpu_ok,
                          int cpu_c,
                          bool fan_ok,
                          uint16_t fan_raw,
                          unsigned fan_pct_x10_1024,
                          unsigned fan_pct_div10)
{
    if (g_log_fp == NULL) {
        return false;
    }

    fprintf(g_log_fp, "%lu,%lu,%lld,", sample, elapsed_s, unix_time);

    if (soc0_ok) fprintf(g_log_fp, "%d,", soc0_c);
    else         fprintf(g_log_fp, ",");

    if (socmax_ok) fprintf(g_log_fp, "%d,%d,", socmax_c, socmax_id);
    else           fprintf(g_log_fp, ",,");

    if (cpu_ok) fprintf(g_log_fp, "%d,", cpu_c);
    else        fprintf(g_log_fp, ",");

    if (fan_ok) {
        fprintf(g_log_fp, "%u,%u.%u,%u\n",
                (unsigned)fan_raw,
                fan_pct_x10_1024 / 10u,
                fan_pct_x10_1024 % 10u,
                fan_pct_div10);
    } else {
        fprintf(g_log_fp, ",,,\n");
    }

    /* Keep every completed sample on disk even if the payload later crashes. */
    return fflush(g_log_fp) == 0;
}

static bool collect_one_sample(void)
{
    unsigned long now_s = monotonic_seconds();
    unsigned long elapsed_s =
        (now_s >= g_start_s) ? (now_s - g_start_s)
                             : g_sample * SAMPLE_INTERVAL_SEC;

    int cpu_c = -1;
    bool cpu_ok =
        (sceKernelGetCpuTemperature(&cpu_c) == 0 &&
         cpu_c >= 0 && cpu_c <= 130);

    bool soc0_ok = false;
    int soc0_c = -1;
    bool socmax_ok = false;
    int socmax_c = -1;
    int socmax_id = -1;
    read_soc_sensors(&soc0_ok, &soc0_c,
                     &socmax_ok, &socmax_c, &socmax_id);

    uint16_t fan_raw = 0;
    unsigned fan_pct_x10_1024 = 0;
    unsigned fan_pct_div10 = 0;
    bool fan_ok = read_fan(&fan_raw,
                           &fan_pct_x10_1024,
                           &fan_pct_div10);

    long long unix_time = (long long)time(NULL);

    if (!append_sample(g_sample, elapsed_s, unix_time,
                       soc0_ok, soc0_c,
                       socmax_ok, socmax_c, socmax_id,
                       cpu_ok, cpu_c,
                       fan_ok, fan_raw,
                       fan_pct_x10_1024,
                       fan_pct_div10)) {
        notify("[Thermal Logger]\nCSV write failed");
        return false;
    }

    if ((g_sample % NOTIFY_EVERY_SAMPLES) == 0) {
        char soc_text[20];
        char cpu_text[20];
        char fan_text[20];

        if (soc0_ok) snprintf(soc_text, sizeof(soc_text), "%dC", soc0_c);
        else         snprintf(soc_text, sizeof(soc_text), "--");

        if (cpu_ok) snprintf(cpu_text, sizeof(cpu_text), "%dC", cpu_c);
        else        snprintf(cpu_text, sizeof(cpu_text), "--");

        if (fan_ok) {
            snprintf(fan_text, sizeof(fan_text), "%u.%u%%",
                     fan_pct_x10_1024 / 10u,
                     fan_pct_x10_1024 % 10u);
        } else {
            snprintf(fan_text, sizeof(fan_text), "--");
        }

        notify("[Thermal Logger]\nAPU %s\nCPU %s\nFAN %s\nT+%lus",
               soc_text, cpu_text, fan_text, elapsed_s);
    }

    g_sample++;
    return true;
}

static int create_control_socket(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }

    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(CONTROL_PORT);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }

    if (listen(fd, 4) != 0) {
        close(fd);
        return -1;
    }

    return fd;
}

static void send_http(int fd,
                      const char *status,
                      const char *content_type,
                      const char *body)
{
    char header[512];
    size_t body_len = strlen(body);

    int n = snprintf(header, sizeof(header),
                     "HTTP/1.1 %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Cache-Control: no-store\r\n"
                     "Connection: close\r\n\r\n",
                     status, content_type, body_len);

    if (n > 0) {
        send(fd, header, (size_t)n, 0);
    }
    send(fd, body, body_len, 0);
}

static void send_status_json(int fd)
{
    char body[512];
    unsigned long elapsed = 0;

    if (g_logging) {
        unsigned long now_s = monotonic_seconds();
        elapsed = (now_s >= g_start_s) ? (now_s - g_start_s) : 0;
    }

    snprintf(body, sizeof(body),
             "{\"logging\":%s,\"samples\":%lu,\"elapsed_s\":%lu,"
             "\"file\":\"%s\"}\n",
             g_logging ? "true" : "false",
             g_sample,
             elapsed,
             g_log_path[0] ? g_log_path : "");

    send_http(fd, "200 OK", "application/json; charset=utf-8", body);
}

static void send_control_page(int fd, const char *message)
{
    char body[HTTP_BUF_SIZE];
    unsigned long elapsed = 0;

    if (g_logging) {
        unsigned long now_s = monotonic_seconds();
        elapsed = (now_s >= g_start_s) ? (now_s - g_start_s) : 0;
    }

    snprintf(body, sizeof(body),
        "<!doctype html><html><head>"
        "<meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<meta http-equiv='refresh' content='3'>"
        "<title>PS5 Thermal Logger</title>"
        "<style>"
        "body{font-family:system-ui;background:#111;color:#eee;max-width:720px;"
        "margin:40px auto;padding:0 20px}"
        ".card{background:#1b1b1b;border:1px solid #333;border-radius:14px;"
        "padding:22px}"
        "button{font-size:18px;padding:12px 18px;margin:6px;border-radius:10px;"
        "border:0;cursor:pointer}"
        ".start{background:#2e9d55;color:white}.stop{background:#c84a4a;color:white}"
        ".exit{background:#666;color:white}code{word-break:break-all}"
        "</style></head><body><div class='card'>"
        "<h1>PS5 PTM Thermal Logger</h1>"
        "<p><b>Status:</b> %s</p>"
        "<p><b>Samples:</b> %lu &nbsp; <b>Elapsed:</b> %lus</p>"
        "<p><b>File:</b> <code>%s</code></p>"
        "%s"
        "<form action='/start' method='get' style='display:inline'>"
        "<button class='start' %s>START LOGGING</button></form>"
        "<form action='/stop' method='get' style='display:inline'>"
        "<button class='stop' %s>STOP LOGGING</button></form>"
        "<form action='/exit' method='get' style='display:inline'>"
        "<button class='exit'>EXIT LOGGER</button></form>"
        "<p>Terminal control: <code>curl http://PS5-IP:%d/start</code> / "
        "<code>stop</code> / <code>status</code> / <code>exit</code></p>"
        "</div></body></html>",
        g_logging ? "RUNNING" : "STOPPED",
        g_sample,
        elapsed,
        g_log_path[0] ? g_log_path : "(none yet)",
        (message != NULL && message[0] != '\0') ? message : "",
        g_logging ? "disabled" : "",
        g_logging ? "" : "disabled",
        CONTROL_PORT);

    send_http(fd, "200 OK", "text/html; charset=utf-8", body);
}

static void handle_client(int client_fd)
{
    char req[2048];
    ssize_t n = recv(client_fd, req, sizeof(req) - 1, 0);
    if (n <= 0) {
        return;
    }
    req[n] = '\0';

    if (strncmp(req, "GET /start", 10) == 0) {
        if (g_logging) {
            send_control_page(client_fd, "<p>Logger is already running.</p>");
        } else if (start_logging()) {
            send_control_page(client_fd, "<p>Logging started.</p>");
        } else {
            send_control_page(client_fd, "<p>Could not create the CSV log file.</p>");
        }
        return;
    }

    if (strncmp(req, "GET /stop", 9) == 0) {
        stop_logging(true);
        send_control_page(client_fd, "<p>Logging stopped and CSV finalized.</p>");
        return;
    }

    if (strncmp(req, "GET /status", 11) == 0) {
        send_status_json(client_fd);
        return;
    }

    if (strncmp(req, "GET /exit", 9) == 0) {
        stop_logging(false);
        send_control_page(client_fd, "<p>Logger is exiting.</p>");
        g_exit_requested = true;
        return;
    }

    send_control_page(client_fd, "");
}

int main(void)
{
    int listen_fd = create_control_socket();
    if (listen_fd < 0) {
        notify("[Thermal Logger]\nFailed to open control port %d", CONTROL_PORT);
        return 1;
    }

    notify("[Thermal Logger]\nREADY - idle\nOpen PS5-IP:%d", CONTROL_PORT);

    while (!g_exit_requested) {
        /*
         * Use one small event loop instead of a worker thread.  This keeps the
         * payload resident and responsive to HTTP controls while logging only
         * when START has been requested.
         */
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(listen_fd, &readfds);

        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 250000; /* 250 ms UI/control responsiveness. */

        int rc = select(listen_fd + 1, &readfds, NULL, NULL, &tv);
        if (rc > 0 && FD_ISSET(listen_fd, &readfds)) {
            int client_fd = accept(listen_fd, NULL, NULL);
            if (client_fd >= 0) {
                handle_client(client_fd);
                close(client_fd);
            }
        }

        if (g_logging) {
            unsigned long now_s = monotonic_seconds();
            if (now_s >= g_next_sample_s) {
                if (!collect_one_sample()) {
                    stop_logging(false);
                } else {
                    /* Schedule from the original cadence to reduce drift. */
                    do {
                        g_next_sample_s += SAMPLE_INTERVAL_SEC;
                    } while (g_next_sample_s <= now_s);
                }
            }
        }
    }

    stop_logging(false);
    close(listen_fd);
    notify("[Thermal Logger]\nExited cleanly");
    return 0;
}
