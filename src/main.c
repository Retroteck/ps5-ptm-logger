// SPDX-License-Identifier: GPL-3.0-only
// PS5 PTM Thermal Logger V2: read-only internal telemetry.
// Never opens /dev/icc_fan, changes clocks, or writes system settings.
#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "dashboard.h"

#ifndef PTM_PORT
#define PTM_PORT 9090
#endif
#ifndef PTM_LOG_DIR
#define PTM_LOG_DIR "/data/ptm_logs"
#endif
#ifndef PTM_SAMPLE_INTERVAL
#define PTM_SAMPLE_INTERVAL 5
#endif
#define PTM_SOC_SENSORS 16
#define PTM_HISTORY 240    // 20 minutes at 5-second samples.
#define PTM_MAX_REQUEST 2048
#define PTM_FILE_PATH 256
#define PTM_VERSION "2.0.0"

#ifndef PTM_HOST_TEST
typedef struct {
    char unused[45];
    char message[3075];
} notify_request_t;
int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);
#endif
int sceKernelGetCpuTemperature(int *out_celsius);
int sceKernelGetSocSensorTemperature(int sensor_id, int *out_celsius);
int sceKernelGetCurrentFanDuty(uint16_t *out_duty, uint64_t *chassis);

typedef struct {
    bool cpu_ok, soc0_ok, socmax_ok, fan_ok;
    int cpu, soc0, socmax, socmax_id;
    uint16_t fan_raw;
    unsigned fan_pct10, fan_div10;
    long long unix_time;
    unsigned long elapsed;
} Reading;

typedef struct { int min, max; double sum; unsigned long count; } Range;

static bool running = false, exiting = false, have_reading = false;
static FILE *csv = NULL;
static unsigned long samples = 0, start_s = 0, next_s = 0, last_s = 0;
static unsigned long error_cpu = 0, error_soc = 0, error_fan = 0, error_log = 0;
static char filename[PTM_FILE_PATH] = "";
static char error_text[128] = "";
static Reading latest;
static Reading history[PTM_HISTORY];
static unsigned hist_count = 0, hist_head = 0;
static Range cpu_range, soc_range, fan_range;

static void ps5_notice(const char *fmt, ...)
{
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
#ifdef PTM_HOST_TEST
    fprintf(stderr, "NOTICE: %s\n", msg);
#else
    notify_request_t req;
    memset(&req, 0, sizeof(req));
    snprintf(req.message, sizeof(req.message), "%s", msg);
    sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
#endif
}

static unsigned long mono(void)
{
    struct timespec t;
    return clock_gettime(CLOCK_MONOTONIC, &t) == 0 ? (unsigned long)t.tv_sec : 0;
}
static void failure(const char *what)
{
    snprintf(error_text, sizeof(error_text), "%s", what);
}
static void range_add(Range *r, int value)
{
    if (!r->count || value < r->min) r->min = value;
    if (!r->count || value > r->max) r->max = value;
    r->sum += value;
    ++r->count;
}
static void history_add(Reading reading)
{
    history[hist_head] = reading;
    hist_head = (hist_head + 1) % PTM_HISTORY;
    if (hist_count < PTM_HISTORY) ++hist_count;
}

static Reading measure(unsigned long elapsed)
{
    Reading r;
    memset(&r, 0, sizeof(r));
    r.elapsed = elapsed;
    r.unix_time = (long long)time(NULL);
    r.socmax_id = -1;
    r.cpu = r.soc0 = r.socmax = -1;
    int value = -1;
    if (sceKernelGetCpuTemperature(&value) == 0 && value >= 0 && value <= 130) {
        r.cpu_ok = true;
        r.cpu = value;
    } else ++error_cpu;

    for (int sensor = 0; sensor < PTM_SOC_SENSORS; ++sensor) {
        value = -1;
        if (sceKernelGetSocSensorTemperature(sensor, &value) != 0 || value < 0 || value > 130)
            continue;
        if (sensor == 0) { r.soc0_ok = true; r.soc0 = value; }
        if (!r.socmax_ok || value > r.socmax) {
            r.socmax_ok = true;
            r.socmax = value;
            r.socmax_id = sensor;
        }
    }
    if (!r.socmax_ok) ++error_soc;

    uint16_t raw = 0;
    uint64_t chassis = 0;
    if (sceKernelGetCurrentFanDuty(&raw, &chassis) == 0 && raw <= 1024) {
        r.fan_ok = true;
        r.fan_raw = raw;
        // Keep the raw 0..1024 measurement and the legacy raw/10 comparison.
        r.fan_pct10 = (unsigned)(((uint32_t)raw * 1000U + 512U) / 1024U);
        r.fan_div10 = (unsigned)(raw / 10U);
    } else ++error_fan;
    return r;
}

static bool append_csv(const Reading *r)
{
    if (!csv) return false;
    int ok = fprintf(csv, "%lu,%lu,%lld,", samples, r->elapsed, r->unix_time);
    if (ok < 0) return false;
    if (r->soc0_ok) fprintf(csv, "%d,", r->soc0); else fputc(',', csv);
    if (r->socmax_ok) fprintf(csv, "%d,%d,", r->socmax, r->socmax_id);
    else fputs(",,", csv);
    if (r->cpu_ok) fprintf(csv, "%d,", r->cpu); else fputc(',', csv);
    if (r->fan_ok) {
        fprintf(csv, "%u,%u.%u,%u\n", (unsigned)r->fan_raw,
                r->fan_pct10 / 10U, r->fan_pct10 % 10U, r->fan_div10);
    } else fputs(",,,\n", csv);
    return !ferror(csv) && fflush(csv) == 0;
}

static void stop_run(bool announce)
{
    if (!running) return;
    running = false;
    if (csv) {
        if (fclose(csv) != 0) { ++error_log; failure("CSV close/flush failed"); }
        csv = NULL;
    }
    if (announce) ps5_notice("[PTM V2] STOPPED - %lu samples saved", samples);
}

static bool start_run(void)
{
    if (running) return true;
    if (mkdir(PTM_LOG_DIR, 0755) != 0 && errno != EEXIST) {
        failure("Could not create log directory"); return false;
    }
    // Do not replace a preexisting log, even if the PS5 clock is inaccurate.
    time_t now = time(NULL);
    struct tm tm_now;
    bool clock_ok = (now > 1577836800 && localtime_r(&now, &tm_now) != NULL);
    int fd = -1;
    for (unsigned attempt = 0; attempt < 1000; ++attempt) {
        if (clock_ok) {
            snprintf(filename, sizeof(filename),
                PTM_LOG_DIR "/ptm_%04d%02d%02d_%02d%02d%02d_%03u.csv",
                tm_now.tm_year+1900, tm_now.tm_mon+1, tm_now.tm_mday,
                tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec, attempt);
        } else {
            snprintf(filename, sizeof(filename),
                PTM_LOG_DIR "/ptm_monotonic_%lu_%03u.csv", mono(), attempt);
        }
        fd = open(filename, O_CREAT | O_EXCL | O_WRONLY, 0644);
        if (fd >= 0) break;
        if (errno != EEXIST) break;
    }
    if (fd < 0) { failure("Unable to create unique CSV file"); return false; }
    csv = fdopen(fd, "w");
    if (!csv) { close(fd); failure("fdopen failed"); return false; }
    if (fprintf(csv,
        "sample,elapsed_s,unix_time,soc0_c,soc_max_c,soc_max_id,cpu_c,"
        "fan_raw,fan_percent_1024,fan_percent_div10\n") < 0 || fflush(csv) != 0) {
        failure("CSV header write failed"); ++error_log; fclose(csv); csv = NULL;
        return false;
    }
    samples = 0;
    error_cpu = error_soc = error_fan = error_log = 0;
    hist_count = hist_head = 0;
    have_reading = false;
    memset(&cpu_range, 0, sizeof(cpu_range));
    memset(&soc_range, 0, sizeof(soc_range));
    memset(&fan_range, 0, sizeof(fan_range));
    error_text[0] = '\0';
    start_s = next_s = mono();
    running = true;
    ps5_notice("[PTM V2] STARTED - 5 sec CSV / 15 sec overlay");
    return true;
}

static void sample_once(void)
{
    unsigned long now_s = mono();
    Reading r = measure(now_s >= start_s ? now_s-start_s : samples * PTM_SAMPLE_INTERVAL);
    if (!append_csv(&r)) {
        ++error_log; failure("CSV write/flush failed - logging stopped");
        ps5_notice("[PTM V2] CSV write failed - stopped");
        stop_run(false);
        return;
    }
    latest = r;
    last_s = now_s;
    have_reading = true;
    history_add(r);
    if (r.cpu_ok) range_add(&cpu_range, r.cpu);
    if (r.socmax_ok) range_add(&soc_range, r.socmax);
    if (r.fan_ok) range_add(&fan_range, (int)r.fan_pct10);
    if (samples % 3 == 0) {
        char c[16] = "--", s[16] = "--", f[16] = "--";
        if (r.cpu_ok) snprintf(c, sizeof(c), "%dC", r.cpu);
        if (r.socmax_ok) snprintf(s, sizeof(s), "%dC", r.socmax);
        if (r.fan_ok) snprintf(f, sizeof(f), "%u.%u%%", r.fan_pct10/10, r.fan_pct10%10);
        ps5_notice("[PTM V2] CPU %s | SoCmax %s | Fan %s", c, s, f);
    }
    ++samples;
}

static bool send_all(int fd, const void *buffer, size_t length)
{
    const char *p = (const char *)buffer;
    while (length) {
        ssize_t n = send(fd, p, length, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        p += n;
        length -= (size_t)n;
    }
    return true;
}
static bool reply(int fd, const char *status, const char *type,
                  const void *body, size_t body_size)
{
    char head[600];
    int len = snprintf(head, sizeof(head),
        "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
        "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
        "X-Frame-Options: DENY\r\nContent-Security-Policy: default-src 'self'; "
        "script-src 'self' 'unsafe-inline'; style-src 'self' 'unsafe-inline'; "
        "connect-src 'self'; object-src 'none'; frame-ancestors 'none'\r\n"
        "Connection: close\r\n\r\n", status, type, body_size);
    if (len < 0 || (size_t)len >= sizeof(head)) return false;
    return send_all(fd, head, (size_t)len) && send_all(fd, body, body_size);
}
static void reply_text(int fd, const char *status, const char *message)
{
    reply(fd, status, "text/plain; charset=utf-8", message, strlen(message));
}

static void cat(char *dest, size_t capacity, size_t *used, const char *fmt, ...)
{
    if (*used >= capacity) return;
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(dest+*used, capacity-*used, fmt, args);
    va_end(args);
    if (n < 0) { *used = capacity; return; }
    if ((size_t)n >= capacity-*used) { *used = capacity; return; }
    *used += (size_t)n;
}
static void json_int(char *out, size_t cap, size_t *used, bool valid, int value)
{
    if (valid) cat(out, cap, used, "%d", value);
    else cat(out, cap, used, "null");
}
static void json_range(char *out, size_t cap, size_t *used, const Range *r)
{
    if (!r->count) { cat(out, cap, used, "null"); return; }
    cat(out, cap, used, "{\"min\":%d,\"avg\":%.2f,\"max\":%d,\"n\":%lu}",
        r->min, r->sum / (double)r->count, r->max, r->count);
}
static void send_status(int fd)
{
    char buf[1536]; size_t used = 0;
    unsigned long now_s = mono();
    unsigned long elapsed = running && now_s >= start_s ? now_s-start_s :
                            (have_reading ? latest.elapsed : 0);
    cat(buf, sizeof(buf), &used, "{\"version\":\"%s\",\"logging\":%s,"
        "\"samples\":%lu,\"elapsed_s\":%lu,\"sample_interval_s\":%d,"
        "\"sample_age_s\":", PTM_VERSION, running?"true":"false",
        samples, elapsed, PTM_SAMPLE_INTERVAL);
    if (have_reading && now_s >= last_s) cat(buf, sizeof(buf), &used, "%lu", now_s-last_s);
    else cat(buf, sizeof(buf), &used, "null");
    cat(buf, sizeof(buf), &used, ",\"file\":\"%s\",\"cpu_c\":", filename);
    json_int(buf, sizeof(buf), &used, have_reading&&latest.cpu_ok, latest.cpu);
    cat(buf, sizeof(buf), &used, ",\"soc0_c\":");
    json_int(buf, sizeof(buf), &used, have_reading&&latest.soc0_ok, latest.soc0);
    cat(buf, sizeof(buf), &used, ",\"soc_max_c\":");
    json_int(buf, sizeof(buf), &used, have_reading&&latest.socmax_ok, latest.socmax);
    cat(buf, sizeof(buf), &used, ",\"soc_max_id\":");
    json_int(buf, sizeof(buf), &used, have_reading&&latest.socmax_ok, latest.socmax_id);
    cat(buf, sizeof(buf), &used, ",\"fan_raw\":");
    json_int(buf, sizeof(buf), &used, have_reading&&latest.fan_ok, (int)latest.fan_raw);
    cat(buf, sizeof(buf), &used, ",\"fan_percent_1024\":");
    if (have_reading&&latest.fan_ok) cat(buf, sizeof(buf), &used, "%u.%u",
        latest.fan_pct10/10, latest.fan_pct10%10); else cat(buf, sizeof(buf), &used, "null");
    cat(buf, sizeof(buf), &used, ",\"fan_percent_div10\":");
    json_int(buf, sizeof(buf), &used, have_reading&&latest.fan_ok, (int)latest.fan_div10);
    cat(buf, sizeof(buf), &used, ",\"cpu_stats\":"); json_range(buf, sizeof(buf), &used, &cpu_range);
    cat(buf, sizeof(buf), &used, ",\"soc_stats\":"); json_range(buf, sizeof(buf), &used, &soc_range);
    cat(buf, sizeof(buf), &used, ",\"fan_stats_tenths_percent\":"); json_range(buf, sizeof(buf), &used, &fan_range);
    cat(buf, sizeof(buf), &used, ",\"errors\":{\"cpu\":%lu,\"soc\":%lu,"
        "\"fan\":%lu,\"log\":%lu},\"error\":\"%s\"}\n",
        error_cpu, error_soc, error_fan, error_log, error_text);
    if (used >= sizeof(buf)) { reply_text(fd,"500 Internal Server Error","status overflow"); return; }
    reply(fd, "200 OK", "application/json; charset=utf-8", buf, used);
}
static void send_history(int fd)
{
    char buf[40000]; size_t used = 0;
    cat(buf, sizeof(buf), &used, "[\n");
    unsigned begin = (hist_head + PTM_HISTORY - hist_count) % PTM_HISTORY;
    for (unsigned j=0; j < hist_count; ++j) {
        Reading *r = &history[(begin+j)%PTM_HISTORY];
        cat(buf, sizeof(buf), &used, "%s{\"t\":%lu,\"cpu\":", j?",\n":"",r->elapsed);
        json_int(buf,sizeof(buf),&used,r->cpu_ok,r->cpu);
        cat(buf,sizeof(buf),&used,",\"soc\":");
        json_int(buf,sizeof(buf),&used,r->socmax_ok,r->socmax);
        cat(buf,sizeof(buf),&used,",\"fan\":");
        if (r->fan_ok) cat(buf,sizeof(buf),&used,"%u.%u",r->fan_pct10/10,r->fan_pct10%10);
        else cat(buf,sizeof(buf),&used,"null");
        cat(buf,sizeof(buf),&used,"}");
    }
    cat(buf,sizeof(buf),&used,"\n]\n");
    if (used >= sizeof(buf)) { reply_text(fd,"500 Internal Server Error","history overflow"); return; }
    reply(fd,"200 OK","application/json; charset=utf-8",buf,used);
}
static void send_csv(int fd)
{
    /* Streaming a long download in our single-thread event loop would defer
       temperature samples. Require a finalized recording first. */
    if (running) { reply_text(fd,"409 Conflict","Stop logging before downloading CSV"); return; }
    if (!filename[0]) { reply_text(fd,"404 Not Found","No recording yet"); return; }
    if (csv && fflush(csv) != 0) { reply_text(fd,"500 Internal Server Error","flush failed"); return; }
    FILE *fp = fopen(filename, "rb");
    if (!fp) { reply_text(fd,"404 Not Found","Recording not found"); return; }
    if (fseek(fp,0,SEEK_END)!=0) { fclose(fp); reply_text(fd,"500 Internal Server Error","seek failed");return; }
    long length = ftell(fp);
    if (length < 0 || fseek(fp,0,SEEK_SET)!=0) {
        fclose(fp);reply_text(fd,"500 Internal Server Error","read failed");return;
    }
    // No path can be supplied by HTTP clients; serves only current/last session.
    char header[360];
    int h = snprintf(header,sizeof(header),
       "HTTP/1.1 200 OK\r\nContent-Type: text/csv\r\n"
       "Content-Disposition: attachment; filename=ptm-latest.csv\r\n"
       "Content-Length: %ld\r\nCache-Control: no-store\r\n"
       "X-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n",length);
    if (h > 0 && (size_t)h < sizeof(header) && send_all(fd,header,(size_t)h)) {
        char part[4096]; size_t n;
        while ((n = fread(part,1,sizeof(part),fp)) != 0) {
            if (!send_all(fd,part,n)) break;
        }
    }
    fclose(fp);
}

static int create_server(void)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    int one=1;
    setsockopt(s,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one));
    struct sockaddr_in addr; memset(&addr,0,sizeof(addr));
    addr.sin_family=AF_INET; addr.sin_port=htons(PTM_PORT);
    addr.sin_addr.s_addr=htonl(INADDR_ANY); // Trusted LAN only: no authentication.
    if (bind(s,(const struct sockaddr*)&addr,sizeof(addr))!=0 || listen(s,8)!=0) {
        close(s);return -1;
    }
    return s;
}
static bool has_control_header(const char *headers)
{
    const char *line = strstr(headers,"\r\n");
    if (!line) return false;
    line += 2;
    while (*line) {
        const char *end = strstr(line,"\r\n");
        if (!end || end == line) break;
        if ((size_t)(end-line) >= 15 && strncasecmp(line,"X-PTM-Control:",14)==0) {
            const char *value=line+14;
            while (value<end && (*value==' ' || *value=='\t')) ++value;
            if (value+1==end && *value=='1') return true;
        }
        line=end+2;
    }
    return false;
}
static void handle_client(int fd)
{
    struct timeval timeout;timeout.tv_sec=1;timeout.tv_usec=0;
    setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));
    setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
    char req[PTM_MAX_REQUEST];size_t used=0;
    while (used < sizeof(req)-1) {
        ssize_t n=recv(fd,req+used,sizeof(req)-1-used,0);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) return;
        used+=(size_t)n;req[used]='\0';
        if (strstr(req,"\r\n\r\n")) break;
    }
    if (!strstr(req,"\r\n\r\n")) { reply_text(fd,"431 Request Header Fields Too Large","Invalid headers");return; }
    char method[8],path[64],proto[16];
    if (sscanf(req,"%7s %63s %15s",method,path,proto)!=3 || strncmp(proto,"HTTP/1.",7)!=0) {
        reply_text(fd,"400 Bad Request","Malformed request");return;
    }
    if (strcmp(method,"GET")==0) {
        if (strcmp(path,"/")==0) {
            reply(fd,"200 OK","text/html; charset=utf-8",dashboard_html,dashboard_html_len);
        } else if (strcmp(path,"/status")==0) send_status(fd);
        else if (strcmp(path,"/history")==0) send_history(fd);
        else if (strcmp(path,"/csv")==0) send_csv(fd);
        else reply_text(fd,"404 Not Found","Unknown endpoint");
    } else if (strcmp(method,"POST")==0) {
        // Custom header prevents ordinary cross-origin HTML forms from controlling
        // the logger. This is not authentication: keep port 9090 on a trusted LAN.
        if (!has_control_header(req)) { reply_text(fd,"403 Forbidden","X-PTM-Control: 1 required");return; }
        if (strcmp(path,"/start")==0) {
            if (start_run()) send_status(fd);
            else reply_text(fd,"500 Internal Server Error",error_text);
        } else if (strcmp(path,"/stop")==0) { stop_run(true);send_status(fd); }
        else if (strcmp(path,"/exit")==0) {
            stop_run(true);reply_text(fd,"200 OK","Exiting safely");exiting=true;
        } else reply_text(fd,"404 Not Found","Unknown endpoint");
    } else reply_text(fd,"405 Method Not Allowed","Use GET or POST");
}

int main(void)
{
    int server=create_server();
    if (server<0) { ps5_notice("[PTM V2] Port %d unavailable",PTM_PORT);return 1; }
    ps5_notice("[PTM V2] READY - open PS5-IP:%d",PTM_PORT);
    while (!exiting) {
        fd_set set; FD_ZERO(&set);FD_SET(server,&set);
        struct timeval tick;tick.tv_sec=0;tick.tv_usec=200000;
        int rc=select(server+1,&set,NULL,NULL,&tick);
        if (rc>0 && FD_ISSET(server,&set)) {
            int client=accept(server,NULL,NULL);
            if (client>=0) { handle_client(client);close(client); }
        }
        if (running && mono()>=next_s) {
            sample_once();
            if (running) {
                unsigned long now=mono();
                // Skip missed slots rather than trying to catch up with stale readings.
                do {next_s+=PTM_SAMPLE_INTERVAL;} while (next_s<=now);
            }
        }
    }
    stop_run(false);close(server);
    ps5_notice("[PTM V2] Exited cleanly");
    return 0;
}
