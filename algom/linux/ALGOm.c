#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <curl/curl.h>
#include <errno.h>
#include <gio/gio.h>
#include <glib.h>
#include <gtk/gtk.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include "download_progress.h"
#include "stale_partials.h"

#define HIST_LEN 36
#define MAX_TURNS 16

static const char *MODEL_NAME = "LFM3-1.7B-QAD-Q4_0.gguf";
static const char *MODEL_URL =
    "https://huggingface.co/LiquidAI/LFM3-1.7B-GGUF/resolve/main/"
    "LFM3-1.7B-QAD-Q4_0.gguf";
static const char *SHA_A =
    "43a7d09a0e9cba91b63eb7052488b9564569bddfd65754d2e426465e572a7452";
static const char *SHA_B =
    "3793e1e6e2266919d6e015287221b41100175a98eddaba92e111aed3b05c93c4";

typedef struct {
    unsigned long long prompt;
    unsigned long long gen;
} TokenTurn;

typedef struct {
    GtkWidget *window;
    GtkWidget *status_label;
    GtkWidget *detail_label;
    GtkWidget *ram_label;
    GtkWidget *cpu_label;
    GtkWidget *gpu_value_label;
    GtkWidget *gpu_sub_label;
    GtkWidget *net_value_label;
    GtkWidget *tps_label;
    GtkWidget *tok_sub_label;
    GtkWidget *ctx_label;
    GtkWidget *progress_bar;
    GtkWidget *start_button;
    GtkWidget *stop_button;
    GtkWidget *download_button;
    GtkWidget *gpu_area;
    GtkWidget *net_area;
    GtkWidget *ctx_area;
    GtkWidget *token_map_area;

    GPid server_pid;
    guint child_watch_id;
    guint metrics_timer_id;
    bool model_ready;
    bool checking_model;
    bool downloading;
    bool stopping_server;
    bool auto_start_after_download;
    bool is_minimized;
    gint cancel_download;

    double gpu_hist[HIST_LEN];
    double net_hist[HIST_LEN];
    double gpu_pct;
    double cpu_pct;
    double ram_mb;
    double net_kbs;
    unsigned long long prev_proc_ticks;
    gint64 prev_cpu_us;
    unsigned long long prev_lo_bytes;
    gint64 prev_net_us;
    bool has_net_baseline;

    unsigned long long total_prompt;
    unsigned long long total_gen;
    unsigned long long last_prompt;
    unsigned long long last_gen;
    unsigned long long requests_count;
    unsigned long long context_window;
    double last_tok_s;
    TokenTurn turns[MAX_TURNS];
    int turn_count;
} AlgoController;

typedef struct {
    AlgoController *ctrl;
    char *status;
    char *detail;
    double fraction;
    bool show_progress;
    bool model_ready;
    bool downloading;
    bool done;
} UiUpdate;

static void push_history(double *arr, double val) {
    memmove(arr, arr + 1, sizeof(double) * (HIST_LEN - 1));
    arr[HIST_LEN - 1] = val;
}

static void get_model_directory(char *out, size_t out_len) {
    const char *override = g_getenv("NANOS_MODEL_DIR");
    if (override && override[0] != '\0') {
        g_strlcpy(out, override, out_len);
        return;
    }
    const char *home = g_get_home_dir();
    g_snprintf(out, out_len, "%s/.nanos/models", home ? home : ".");
}

static void get_model_path(char *out, size_t out_len) {
    char dir[1024];
    get_model_directory(dir, sizeof(dir));
    g_snprintf(out, out_len, "%s/%s", dir, MODEL_NAME);
}

static gboolean find_bridge_binary(char *out, size_t out_len) {
    char *self = g_file_read_link("/proc/self/exe", NULL);
    if (!self) return FALSE;
    char *dir = g_path_get_dirname(self);
    g_free(self);

    g_snprintf(out, out_len, "%s/algo-nanos-bridge", dir);
    if (g_file_test(out, G_FILE_TEST_IS_EXECUTABLE)) {
        g_free(dir);
        return TRUE;
    }
    g_snprintf(out, out_len, "%s/../Resources/algo-nanos-bridge", dir);
    g_free(dir);
    return g_file_test(out, G_FILE_TEST_IS_EXECUTABLE);
}

static void update_buttons(AlgoController *ctrl) {
    gboolean running = ctrl->server_pid > 0;
    gtk_widget_set_sensitive(ctrl->start_button, !ctrl->checking_model && !running && !ctrl->downloading);
    gtk_widget_set_sensitive(ctrl->stop_button, running);
    gtk_widget_hide(ctrl->download_button);
}

static void set_status(AlgoController *ctrl, const char *status, const char *detail) {
    if (status) gtk_label_set_text(GTK_LABEL(ctrl->status_label), status);
    if (detail) gtk_label_set_text(GTK_LABEL(ctrl->detail_label), detail);
}

static gboolean verify_model_sha256(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return FALSE;
    GChecksum *sum = g_checksum_new(G_CHECKSUM_SHA256);
    uint8_t buf[64 * 1024];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
        g_checksum_update(sum, buf, (gssize)n);
    }
    int err = ferror(fp);
    fclose(fp);
    if (err) {
        g_checksum_free(sum);
        return FALSE;
    }
    const char *hex = g_checksum_get_string(sum);
    gboolean ok = g_ascii_strcasecmp(hex, SHA_A) == 0 || g_ascii_strcasecmp(hex, SHA_B) == 0;
    g_checksum_free(sum);
    return ok;
}

static void start_server_now(AlgoController *ctrl);

static gboolean apply_ui_update(gpointer data) {
    UiUpdate *u = (UiUpdate *)data;
    AlgoController *ctrl = u->ctrl;
    set_status(ctrl, u->status, u->detail);
    if (u->show_progress) {
        gtk_widget_show(ctrl->progress_bar);
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(ctrl->progress_bar), u->fraction);
    } else {
        gtk_widget_hide(ctrl->progress_bar);
    }
    if (u->done) {
        ctrl->checking_model = false;
        ctrl->model_ready = u->model_ready;
        ctrl->downloading = u->downloading;
        update_buttons(ctrl);
        if (ctrl->model_ready && ctrl->auto_start_after_download && ctrl->server_pid <= 0) {
            ctrl->auto_start_after_download = false;
            start_server_now(ctrl);
        }
    }
    g_free(u->status);
    g_free(u->detail);
    g_free(u);
    return G_SOURCE_REMOVE;
}

static void post_ui_update(
    AlgoController *ctrl,
    const char *status,
    const char *detail,
    double fraction,
    bool show_progress,
    bool model_ready,
    bool downloading,
    bool done
) {
    UiUpdate *u = g_new0(UiUpdate, 1);
    u->ctrl = ctrl;
    u->status = status ? g_strdup(status) : NULL;
    u->detail = detail ? g_strdup(detail) : NULL;
    u->fraction = fraction;
    u->show_progress = show_progress;
    u->model_ready = model_ready;
    u->downloading = downloading;
    u->done = done;
    g_idle_add(apply_ui_update, u);
}

static gpointer check_model_thread(gpointer data) {
    AlgoController *ctrl = (AlgoController *)data;
    char dir[1024];
    char path[1200];
    get_model_directory(dir, sizeof(dir));
    remove_stale_partials(dir);
    get_model_path(path, sizeof(path));
    if (!g_file_test(path, G_FILE_TEST_IS_REGULAR)) {
        post_ui_update(
            ctrl,
            "Model not installed",
            "Download Liquid AI LFM3 1.7B once to use ALGO(m).",
            0.0,
            false,
            false,
            false,
            true
        );
        return NULL;
    }
    gboolean verified = verify_model_sha256(path);
    post_ui_update(
        ctrl,
        verified ? "Ready to start" : "Model verification failed",
        verified
            ? "Liquid AI LFM3 1.7B · Click Start to launch on this device"
            : "Remove the invalid model file before downloading again.",
        0.0,
        false,
        verified,
        false,
        true
    );
    return NULL;
}

static void check_model(AlgoController *ctrl) {
    ctrl->checking_model = true;
    ctrl->model_ready = false;
    update_buttons(ctrl);
    set_status(ctrl, "Checking model...", "Liquid AI LFM3 1.7B stays privately on this computer.");
    g_thread_unref(g_thread_new("check-model", check_model_thread, ctrl));
}

typedef struct {
    AlgoController *ctrl;
    FILE *fp;
    CURL *curl;
    double last_percent;
} DownloadProgress;

static size_t write_chunk(void *ptr, size_t size, size_t nmemb, void *userdata) {
    DownloadProgress *dp = (DownloadProgress *)userdata;
    if (g_atomic_int_get(&dp->ctrl->cancel_download)) return 0;
    return fwrite(ptr, size, nmemb, dp->fp);
}

static int progress_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow) {
    (void)ultotal;
    (void)ulnow;
    DownloadProgress *dp = (DownloadProgress *)clientp;
    if (g_atomic_int_get(&dp->ctrl->cancel_download)) return 1;
    long http_code = 0;
    curl_easy_getinfo(dp->curl, CURLINFO_RESPONSE_CODE, &http_code);
    double pct = download_progress_percent(http_code, dltotal, dlnow, &dp->last_percent);
    if (pct >= 0.0) {
        char detail[64];
        g_snprintf(detail, sizeof(detail), "Downloading Liquid AI LFM3 1.7B (%.0f%%)", pct);
        post_ui_update(dp->ctrl, NULL, detail, pct / 100.0, true, false, true, false);
    }
    return 0;
}

static gpointer download_model_thread(gpointer data) {
    AlgoController *ctrl = (AlgoController *)data;
    char dir[1024];
    char final_path[1200];
    char temp_path[1280];
    get_model_directory(dir, sizeof(dir));
    get_model_path(final_path, sizeof(final_path));
    if (g_mkdir_with_parents(dir, 0755) != 0) {
        post_ui_update(ctrl, "Model download failed", g_strerror(errno), 0.0, false, false, false, true);
        return NULL;
    }
    if (g_file_test(final_path, G_FILE_TEST_IS_REGULAR)) {
        check_model_thread(ctrl);
        return NULL;
    }
    g_snprintf(temp_path, sizeof(temp_path), "%s/.download-%d.part", dir, (int)getpid());
    FILE *fp = fopen(temp_path, "wb");
    if (!fp) {
        post_ui_update(ctrl, "Model download failed", g_strerror(errno), 0.0, false, false, false, true);
        return NULL;
    }

    CURL *curl = curl_easy_init();
    if (!curl) {
        fclose(fp);
        remove(temp_path);
        post_ui_update(ctrl, "Model download failed", "Could not initialize network transfer.", 0.0, false, false, false, true);
        return NULL;
    }

    DownloadProgress dp = { .ctrl = ctrl, .fp = fp, .curl = curl, .last_percent = -1.0 };
    curl_easy_setopt(curl, CURLOPT_URL, MODEL_URL);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_chunk);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &dp);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &dp);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);

    CURLcode res = curl_easy_perform(curl);
    curl_easy_cleanup(curl);
    fclose(fp);

    if (res != CURLE_OK) {
        remove(temp_path);
        post_ui_update(ctrl, "Model download failed", curl_easy_strerror(res), 0.0, false, false, false, true);
        return NULL;
    }

    post_ui_update(ctrl, "Verifying model...", "Checking SHA-256 digest.", 0.0, false, false, true, false);
    if (!verify_model_sha256(temp_path)) {
        remove(temp_path);
        post_ui_update(ctrl, "Model verification failed", "The model did not pass verification.", 0.0, false, false, false, true);
        return NULL;
    }
    if (rename(temp_path, final_path) != 0) {
        remove(temp_path);
        post_ui_update(ctrl, "Model download failed", g_strerror(errno), 0.0, false, false, false, true);
        return NULL;
    }
    check_model_thread(ctrl);
    return NULL;
}

static void on_download_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    AlgoController *ctrl = (AlgoController *)data;
    if (ctrl->downloading || ctrl->server_pid > 0) return;
    g_atomic_int_set(&ctrl->cancel_download, 0);
    ctrl->downloading = true;
    update_buttons(ctrl);
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(ctrl->progress_bar), 0.0);
    gtk_widget_show(ctrl->progress_bar);
    set_status(ctrl, "Downloading model...", "Liquid AI LFM3 1.7B is about 1.0 GB.");
    g_thread_unref(g_thread_new("download-model", download_model_thread, ctrl));
}

static bool port_11435_in_use(void) {
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return false;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(11435);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int rc = connect(sock, (struct sockaddr *)&addr, sizeof(addr));
    close(sock);
    return rc == 0;
}

/* Telemetry helpers (Linux /proc + /sys + GET /api/metrics) */
static bool json_get_u64(const char *json, const char *key, unsigned long long *out) {
    char pat[64];
    g_snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(json, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t') p++;
    if (*p < '0' || *p > '9') return false;
    *out = strtoull(p, NULL, 10);
    return true;
}

static bool json_get_double(const char *json, const char *key, double *out) {
    char pat[64];
    g_snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(json, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t') p++;
    *out = strtod(p, NULL);
    return true;
}

static void parse_recent_turns_json(AlgoController *ctrl, const char *json) {
    const char *arr = strstr(json, "\"recent_turns\":");
    if (!arr) return;
    const char *p = strchr(arr, '[');
    if (!p) return;
    const char *end = strchr(p, ']');
    if (!end) return;

    int count = 0;
    while (p < end && count < MAX_TURNS) {
        const char *obj = strchr(p, '{');
        if (!obj || obj >= end) break;
        const char *obj_end = strchr(obj, '}');
        if (!obj_end || obj_end > end) break;

        char slice[256];
        size_t len = (size_t)(obj_end - obj + 1);
        if (len >= sizeof(slice)) len = sizeof(slice) - 1;
        memcpy(slice, obj, len);
        slice[len] = '\0';

        unsigned long long pr = 0, gn = 0;
        json_get_u64(slice, "prompt", &pr);
        json_get_u64(slice, "gen", &gn);
        ctrl->turns[count].prompt = pr;
        ctrl->turns[count].gen = gn;
        count++;
        p = obj_end + 1;
    }
    ctrl->turn_count = count;
}

static void poll_local_metrics_endpoint(AlgoController *ctrl) {
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return;
    struct timeval tv = { .tv_sec = 0, .tv_usec = 120000 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(11435);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(sock);
        return;
    }

    const char *req = "GET /api/metrics HTTP/1.1\r\nHost: 127.0.0.1:11435\r\nConnection: close\r\n\r\n";
    ssize_t sent = send(sock, req, strlen(req), 0);
    (void)sent;

    char buf[8192];
    ssize_t total = 0;
    ssize_t n = 0;
    while (total < (ssize_t)sizeof(buf) - 1 && (n = recv(sock, buf + total, sizeof(buf) - 1 - (size_t)total, 0)) > 0) {
        total += n;
    }
    close(sock);
    if (total <= 0) return;
    buf[total] = '\0';

    const char *body = strstr(buf, "\r\n\r\n");
    if (!body) return;
    body += 4;

    json_get_u64(body, "total_prompt_tokens", &ctrl->total_prompt);
    json_get_u64(body, "total_gen_tokens", &ctrl->total_gen);
    json_get_u64(body, "last_prompt_tokens", &ctrl->last_prompt);
    json_get_u64(body, "last_gen_tokens", &ctrl->last_gen);
    json_get_u64(body, "requests_count", &ctrl->requests_count);
    json_get_u64(body, "context_window", &ctrl->context_window);
    json_get_double(body, "last_tok_per_sec", &ctrl->last_tok_s);
    parse_recent_turns_json(ctrl, body);
}

static double read_proc_rss_mb(GPid pid) {
    char path[64];
    g_snprintf(path, sizeof(path), "/proc/%d/status", (int)pid);
    FILE *fp = fopen(path, "r");
    if (!fp) return 0.0;
    char line[256];
    double kb = 0.0;
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "VmRSS:", 6) == 0) {
            unsigned long long val = 0;
            if (sscanf(line + 6, "%llu", &val) == 1) kb = (double)val;
            break;
        }
    }
    fclose(fp);
    return kb / 1024.0;
}

static unsigned long long read_proc_ticks(GPid pid) {
    char path[64];
    g_snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;
    char buf[1024];
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    if (n == 0) return 0;
    buf[n] = '\0';
    char *rparen = strrchr(buf, ')');
    if (!rparen) return 0;
    unsigned long long utime = 0, stime = 0;
    /* Fields after ')': state(3) ppid(4) pgrp(5) session(6) tty(7) tpgid(8) flags(9) minflt(10) cminflt(11) majflt(12) cmajflt(13) utime(14) stime(15) */
    if (sscanf(rparen + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &utime, &stime) == 2) {
        return utime + stime;
    }
    return 0;
}

static double read_linux_gpu_pct(bool *found) {
    *found = false;
    const char *paths[] = {
        "/sys/class/drm/card0/device/gpu_busy_percent",
        "/sys/class/drm/card1/device/gpu_busy_percent",
    };
    for (size_t i = 0; i < 2; i++) {
        FILE *fp = fopen(paths[i], "r");
        if (fp) {
            int pct = 0;
            if (fscanf(fp, "%d", &pct) == 1) {
                fclose(fp);
                *found = true;
                if (pct < 0) pct = 0;
                if (pct > 100) pct = 100;
                return (double)pct;
            }
            fclose(fp);
        }
    }
    return 0.0;
}

static unsigned long long read_loopback_bytes(void) {
    FILE *fp = fopen("/proc/net/dev", "r");
    if (!fp) return 0;
    char line[512];
    unsigned long long total = 0;
    while (fgets(line, sizeof(line), fp)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "lo:", 3) == 0) {
            unsigned long long rx = 0, tx = 0;
            if (sscanf(p + 3, "%llu %*u %*u %*u %*u %*u %*u %*u %llu", &rx, &tx) == 2) {
                total = rx + tx;
            }
            break;
        }
    }
    fclose(fp);
    return total;
}

static gboolean refresh_metrics_cb(gpointer data) {
    AlgoController *ctrl = (AlgoController *)data;
    if (ctrl->is_minimized) return G_SOURCE_CONTINUE;

    gint64 now_us = g_get_monotonic_time();
    unsigned long long lo_bytes = read_loopback_bytes();
    if (ctrl->has_net_baseline && now_us > ctrl->prev_net_us && lo_bytes >= ctrl->prev_lo_bytes) {
        double dt = (double)(now_us - ctrl->prev_net_us) / 1e6;
        ctrl->net_kbs = ((double)(lo_bytes - ctrl->prev_lo_bytes) / 1024.0) / dt;
    } else {
        ctrl->net_kbs = 0.0;
    }
    ctrl->prev_lo_bytes = lo_bytes;
    ctrl->prev_net_us = now_us;
    ctrl->has_net_baseline = true;

    bool has_drm_gpu = false;
    double drm_gpu = read_linux_gpu_pct(&has_drm_gpu);

    if (ctrl->server_pid > 0) {
        ctrl->ram_mb = read_proc_rss_mb(ctrl->server_pid);
        unsigned long long ticks = read_proc_ticks(ctrl->server_pid);
        if (ctrl->prev_cpu_us > 0 && now_us > ctrl->prev_cpu_us && ticks >= ctrl->prev_proc_ticks) {
            long hz = sysconf(_SC_CLK_TCK);
            long cpus = sysconf(_SC_NPROCESSORS_ONLN);
            if (hz <= 0) hz = 100;
            if (cpus <= 0) cpus = 1;
            double dt = (double)(now_us - ctrl->prev_cpu_us) / 1e6;
            double cpu_sec = (double)(ticks - ctrl->prev_proc_ticks) / (double)hz;
            ctrl->cpu_pct = (cpu_sec / (dt * (double)cpus)) * 100.0;
            if (ctrl->cpu_pct < 0.0) ctrl->cpu_pct = 0.0;
            if (ctrl->cpu_pct > 100.0) ctrl->cpu_pct = 100.0;
        }
        ctrl->prev_proc_ticks = ticks;
        ctrl->prev_cpu_us = now_us;
        ctrl->gpu_pct = has_drm_gpu ? drm_gpu : ctrl->cpu_pct;
        poll_local_metrics_endpoint(ctrl);
    } else {
        ctrl->ram_mb = 0.0;
        ctrl->cpu_pct = 0.0;
        ctrl->gpu_pct = has_drm_gpu ? drm_gpu : 0.0;
        ctrl->prev_cpu_us = 0;
        ctrl->prev_proc_ticks = 0;
    }

    push_history(ctrl->gpu_hist, ctrl->gpu_pct);
    push_history(ctrl->net_hist, ctrl->net_kbs);

    char buf[128];
    if (ctrl->ram_mb >= 1024.0) g_snprintf(buf, sizeof(buf), "RAM %.2f GB", ctrl->ram_mb / 1024.0);
    else g_snprintf(buf, sizeof(buf), "RAM %.0f MB", ctrl->ram_mb);
    gtk_label_set_text(GTK_LABEL(ctrl->ram_label), buf);

    g_snprintf(buf, sizeof(buf), "CPU %.1f%%", ctrl->cpu_pct);
    gtk_label_set_text(GTK_LABEL(ctrl->cpu_label), buf);

    g_snprintf(buf, sizeof(buf), "%.0f%%", ctrl->gpu_pct);
    gtk_label_set_text(GTK_LABEL(ctrl->gpu_value_label), buf);
    gtk_label_set_text(GTK_LABEL(ctrl->gpu_sub_label),
                       ctrl->server_pid > 0 ? "Local inference active" : "Engine off");

    if (ctrl->net_kbs >= 1024.0) g_snprintf(buf, sizeof(buf), "%.1f MB/s", ctrl->net_kbs / 1024.0);
    else g_snprintf(buf, sizeof(buf), "%.0f KB/s", ctrl->net_kbs);
    gtk_label_set_text(GTK_LABEL(ctrl->net_value_label), buf);

    g_snprintf(buf, sizeof(buf), "%.1f tok/s", ctrl->last_tok_s);
    gtk_label_set_text(GTK_LABEL(ctrl->tps_label), buf);

    g_snprintf(buf, sizeof(buf), "Prompt: %llu  ·  Generated: %llu  ·  Turns: %llu",
               ctrl->total_prompt, ctrl->total_gen, ctrl->requests_count);
    gtk_label_set_text(GTK_LABEL(ctrl->tok_sub_label), buf);

    unsigned long long cap = ctrl->context_window > 0 ? ctrl->context_window : 4096ULL;
    g_snprintf(buf, sizeof(buf), "%llu / %llu ctx", ctrl->last_prompt + ctrl->last_gen, cap);
    gtk_label_set_text(GTK_LABEL(ctrl->ctx_label), buf);

    gtk_widget_queue_draw(ctrl->gpu_area);
    gtk_widget_queue_draw(ctrl->net_area);
    gtk_widget_queue_draw(ctrl->ctx_area);
    gtk_widget_queue_draw(ctrl->token_map_area);
    return G_SOURCE_CONTINUE;
}

/* Cairo custom drawing callbacks */
static void draw_sparkline_cairo(cairo_t *cr, int w, int h, const double *vals, double min_max,
                                 double r, double g, double b) {
    double vmax = min_max;
    for (int i = 0; i < HIST_LEN; i++) {
        if (vals[i] > vmax) vmax = vals[i];
    }
    if (vmax <= 0.001) vmax = 1.0;

    cairo_set_source_rgba(cr, 0.85, 0.90, 0.96, 1.0);
    cairo_set_line_width(cr, 1.0);
    cairo_move_to(cr, 0, h * 0.5);
    cairo_line_to(cr, w, h * 0.5);
    cairo_stroke(cr);

    cairo_new_path(cr);
    for (int i = 0; i < HIST_LEN; i++) {
        double x = ((double)i / (double)(HIST_LEN - 1)) * (double)w;
        double ratio = vals[i] / vmax;
        if (ratio < 0.0) ratio = 0.0;
        if (ratio > 1.0) ratio = 1.0;
        double y = (double)h - 2.0 - ratio * (double)(h - 6);
        if (i == 0) cairo_move_to(cr, x, y);
        else cairo_line_to(cr, x, y);
    }
    cairo_line_to(cr, (double)w, (double)h);
    cairo_line_to(cr, 0.0, (double)h);
    cairo_close_path(cr);
    cairo_set_source_rgba(cr, r, g, b, 0.14);
    cairo_fill(cr);

    cairo_new_path(cr);
    for (int i = 0; i < HIST_LEN; i++) {
        double x = ((double)i / (double)(HIST_LEN - 1)) * (double)w;
        double ratio = vals[i] / vmax;
        if (ratio < 0.0) ratio = 0.0;
        if (ratio > 1.0) ratio = 1.0;
        double y = (double)h - 2.0 - ratio * (double)(h - 6);
        if (i == 0) cairo_move_to(cr, x, y);
        else cairo_line_to(cr, x, y);
    }
    cairo_set_source_rgb(cr, r, g, b);
    cairo_set_line_width(cr, 2.0);
    cairo_stroke(cr);
}

static gboolean on_draw_gpu(GtkWidget *w, cairo_t *cr, gpointer data) {
    AlgoController *ctrl = (AlgoController *)data;
    draw_sparkline_cairo(cr, gtk_widget_get_allocated_width(w), gtk_widget_get_allocated_height(w),
                         ctrl->gpu_hist, 25.0, 0.02, 0.42, 0.72);
    return FALSE;
}

static gboolean on_draw_net(GtkWidget *w, cairo_t *cr, gpointer data) {
    AlgoController *ctrl = (AlgoController *)data;
    draw_sparkline_cairo(cr, gtk_widget_get_allocated_width(w), gtk_widget_get_allocated_height(w),
                         ctrl->net_hist, 10.0, 0.04, 0.53, 0.33);
    return FALSE;
}

static gboolean on_draw_ctx(GtkWidget *w, cairo_t *cr, gpointer data) {
    AlgoController *ctrl = (AlgoController *)data;
    int width = gtk_widget_get_allocated_width(w);
    int height = gtk_widget_get_allocated_height(w);
    cairo_set_source_rgb(cr, 0.86, 0.91, 0.97);
    cairo_rectangle(cr, 0, 0, width, height);
    cairo_fill(cr);

    unsigned long long cap = ctrl->context_window > 0 ? ctrl->context_window : 4096ULL;
    double ratio = (double)(ctrl->last_prompt + ctrl->last_gen) / (double)cap;
    if (ratio > 1.0) ratio = 1.0;
    if (ratio > 0.0) {
        cairo_set_source_rgb(cr, 0.02, 0.42, 0.72);
        cairo_rectangle(cr, 0, 0, ratio * (double)width, height);
        cairo_fill(cr);
    }
    return FALSE;
}

static gboolean on_draw_token_map(GtkWidget *w, cairo_t *cr, gpointer data) {
    AlgoController *ctrl = (AlgoController *)data;
    int width = gtk_widget_get_allocated_width(w);
    int height = gtk_widget_get_allocated_height(w);
    double gap = 4.0;
    double slot_w = ((double)width - gap * (MAX_TURNS - 1)) / (double)MAX_TURNS;
    unsigned long long max_tot = 64;
    for (int i = 0; i < ctrl->turn_count; i++) {
        unsigned long long tot = ctrl->turns[i].prompt + ctrl->turns[i].gen;
        if (tot > max_tot) max_tot = tot;
    }

    for (int i = 0; i < MAX_TURNS; i++) {
        double sx = i * (slot_w + gap);
        cairo_set_source_rgb(cr, 0.92, 0.95, 0.99);
        cairo_rectangle(cr, sx, 0, slot_w, height);
        cairo_fill(cr);

        if (i < ctrl->turn_count) {
            double pr_h = ((double)ctrl->turns[i].prompt / (double)max_tot) * (double)(height - 4);
            double gn_h = ((double)ctrl->turns[i].gen / (double)max_tot) * (double)(height - 4);
            if (pr_h + gn_h > (double)(height - 4)) gn_h = (double)(height - 4) - pr_h;
            if (pr_h > 0.5) {
                cairo_set_source_rgb(cr, 0.02, 0.42, 0.72);
                cairo_rectangle(cr, sx, (double)height - pr_h, slot_w, pr_h);
                cairo_fill(cr);
            }
            if (gn_h > 0.5) {
                cairo_set_source_rgb(cr, 0.04, 0.53, 0.33);
                cairo_rectangle(cr, sx, (double)height - pr_h - gn_h, slot_w, gn_h);
                cairo_fill(cr);
            }
        }
    }
    return FALSE;
}

static void on_child_exit(GPid pid, gint status, gpointer data) {
    AlgoController *ctrl = (AlgoController *)data;
    g_spawn_close_pid(pid);
    if (ctrl->server_pid != pid) return;
    ctrl->server_pid = 0;
    ctrl->child_watch_id = 0;
    bool expected = ctrl->stopping_server || (WIFEXITED(status) && WEXITSTATUS(status) == 0);
    ctrl->stopping_server = false;
    set_status(
        ctrl,
        expected ? "ALGO(m) stopped" : "ALGO(m) stopped unexpectedly",
        "Liquid AI LFM3 1.7B · Engine off"
    );
    update_buttons(ctrl);
}

static void start_server_now(AlgoController *ctrl) {
    if (!ctrl->model_ready || ctrl->server_pid > 0) return;
    if (port_11435_in_use()) {
        set_status(ctrl, "ALGO(m) is already running", "Another local instance is active on port 11435.");
        return;
    }
    char bin_path[1200];
    if (!find_bridge_binary(bin_path, sizeof(bin_path))) {
        set_status(ctrl, "Could not start ALGO(m)", "Missing engine binary next to ALGOm.");
        return;
    }

    char *argv[] = { bin_path, NULL };
    GPid pid = 0;
    GError *err = NULL;
    if (!g_spawn_async(NULL, argv, NULL, G_SPAWN_DO_NOT_REAP_CHILD, NULL, NULL, &pid, &err)) {
        set_status(ctrl, "Could not start ALGO(m)", err ? err->message : "Launch failed.");
        if (err) g_error_free(err);
        update_buttons(ctrl);
        return;
    }
    ctrl->server_pid = pid;
    ctrl->stopping_server = false;
    ctrl->child_watch_id = g_child_watch_add(pid, on_child_exit, ctrl);
    set_status(ctrl, "ALGO(m) is running", "Using Liquid AI LFM3 1.7B · Open ALGO(n) in your browser");
    update_buttons(ctrl);
}

static void on_start_clicked(GtkButton *btn, gpointer data) {
    AlgoController *ctrl = (AlgoController *)data;
    if (ctrl->model_ready) {
        start_server_now(ctrl);
    } else if (!ctrl->downloading && !ctrl->checking_model && ctrl->server_pid <= 0) {
        ctrl->auto_start_after_download = true;
        on_download_clicked(btn, data);
    }
}

static void on_stop_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    AlgoController *ctrl = (AlgoController *)data;
    if (ctrl->server_pid <= 0) return;
    ctrl->stopping_server = true;
    set_status(ctrl, "Stopping ALGO(m)...", NULL);
    gtk_widget_set_sensitive(ctrl->stop_button, FALSE);
    kill(ctrl->server_pid, SIGTERM);
}

static gboolean on_window_state(GtkWidget *w, GdkEventWindowState *ev, gpointer data) {
    (void)w;
    AlgoController *ctrl = (AlgoController *)data;
    bool was_min = ctrl->is_minimized;
    ctrl->is_minimized = (ev->new_window_state & GDK_WINDOW_STATE_ICONIFIED) != 0;
    if (was_min && !ctrl->is_minimized) {
        refresh_metrics_cb(ctrl);
    }
    return FALSE;
}

static gboolean on_window_delete(GtkWidget *w, GdkEvent *ev, gpointer data) {
    (void)w;
    (void)ev;
    AlgoController *ctrl = (AlgoController *)data;
    if (ctrl->metrics_timer_id > 0) g_source_remove(ctrl->metrics_timer_id);
    g_atomic_int_set(&ctrl->cancel_download, 1);
    if (ctrl->server_pid > 0) {
        ctrl->stopping_server = true;
        kill(ctrl->server_pid, SIGTERM);
    }
    gtk_main_quit();
    return FALSE;
}

int main(int argc, char **argv) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
    gtk_init(&argc, &argv);

    GtkCssProvider *css = gtk_css_provider_new();
    gtk_css_provider_load_from_data(
        css,
        "window { background: linear-gradient(to bottom, #d6e9ff 0%, #f4f9ff 24%, #f8fbff 100%); }"
        ".card { background: #ffffff; border: 1px solid #d5e5f7; border-radius: 12px; padding: 12px 14px; }"
        ".title { font-size: 20px; font-weight: 700; color: #0f172a; }"
        ".subtitle { font-size: 12px; color: #475569; }"
        ".muted { font-size: 11px; color: #64748b; }"
        ".ram-val { font-size: 11px; font-weight: 600; color: #334155; }"
        ".cpu-val { font-size: 11px; font-weight: 600; color: #056cb8; }"
        ".card-title-blue { font-size: 12px; font-weight: 600; color: #056cb8; }"
        ".card-title-green { font-size: 12px; font-weight: 600; color: #0a8754; }"
        ".card-title-dark { font-size: 12px; font-weight: 600; color: #0f172a; }"
        ".big-val { font-size: 16px; font-weight: 700; color: #0f172a; }"
        ".tps-val { font-size: 12px; font-weight: 700; color: #0a8754; }"
        "button.primary { background: #056cb8; color: #ffffff; border: none; border-radius: 7px; padding: 5px 14px; font-weight: 600; }"
        "button.primary:disabled { background: #e2e8f0; color: #94a3b8; }"
        "button.subtle { background: #e8eef5; color: #0f172a; border: none; border-radius: 7px; padding: 5px 14px; font-weight: 600; }"
        "button.subtle:disabled { background: #edf2f7; color: #94a3b8; }",
        -1,
        NULL
    );
    gtk_style_context_add_provider_for_screen(
        gdk_screen_get_default(),
        GTK_STYLE_PROVIDER(css),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION
    );
    g_object_unref(css);

    AlgoController ctrl = { 0 };
    ctrl.context_window = 4096;
    ctrl.window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(ctrl.window), "ALGO(m)");
    gtk_window_set_default_size(GTK_WINDOW(ctrl.window), 580, 520);
    gtk_window_set_resizable(GTK_WINDOW(ctrl.window), FALSE);
    gtk_container_set_border_width(GTK_CONTAINER(ctrl.window), 20);
    {
        char *self = g_file_read_link("/proc/self/exe", NULL);
        if (self) {
            char *dir = g_path_get_dirname(self);
            char *icon_path = g_strdup_printf("%s/ALGOm.png", dir);
            if (g_file_test(icon_path, G_FILE_TEST_IS_REGULAR)) {
                gtk_window_set_icon_from_file(GTK_WINDOW(ctrl.window), icon_path, NULL);
            }
            g_free(icon_path);
            g_free(dir);
            g_free(self);
        }
    }
    g_signal_connect(ctrl.window, "delete-event", G_CALLBACK(on_window_delete), &ctrl);
    g_signal_connect(ctrl.window, "window-state-event", G_CALLBACK(on_window_state), &ctrl);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_container_add(GTK_CONTAINER(ctrl.window), root);

    /* Header row: ALGO(m) + status on left, clean Start/Stop on right */
    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget *title_col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    GtkWidget *title = gtk_label_new("ALGO(m)");
    gtk_style_context_add_class(gtk_widget_get_style_context(title), "title");
    gtk_widget_set_halign(title, GTK_ALIGN_START);
    ctrl.status_label = gtk_label_new("Checking local model...");
    gtk_style_context_add_class(gtk_widget_get_style_context(ctrl.status_label), "subtitle");
    gtk_widget_set_halign(ctrl.status_label, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(title_col), title, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(title_col), ctrl.status_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(header), title_col, TRUE, TRUE, 0);

    GtkWidget *btn_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_valign(btn_box, GTK_ALIGN_CENTER);
    ctrl.download_button = gtk_button_new_with_label("Download");
    gtk_style_context_add_class(gtk_widget_get_style_context(ctrl.download_button), "subtle");
    gtk_widget_set_no_show_all(ctrl.download_button, TRUE);
    ctrl.start_button = gtk_button_new_with_label("Start");
    gtk_style_context_add_class(gtk_widget_get_style_context(ctrl.start_button), "primary");
    ctrl.stop_button = gtk_button_new_with_label("Stop");
    gtk_style_context_add_class(gtk_widget_get_style_context(ctrl.stop_button), "subtle");
    g_signal_connect(ctrl.start_button, "clicked", G_CALLBACK(on_start_clicked), &ctrl);
    g_signal_connect(ctrl.stop_button, "clicked", G_CALLBACK(on_stop_clicked), &ctrl);
    g_signal_connect(ctrl.download_button, "clicked", G_CALLBACK(on_download_clicked), &ctrl);
    gtk_box_pack_start(GTK_BOX(btn_box), ctrl.download_button, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(btn_box), ctrl.start_button, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(btn_box), ctrl.stop_button, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(header), btn_box, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(root), header, FALSE, FALSE, 0);

    /* Info row: model detail + inline RAM / CPU */
    GtkWidget *info_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    ctrl.detail_label = gtk_label_new("Liquid AI LFM3 1.7B · Open ALGO(n) in your browser");
    gtk_style_context_add_class(gtk_widget_get_style_context(ctrl.detail_label), "muted");
    gtk_widget_set_halign(ctrl.detail_label, GTK_ALIGN_START);
    gtk_label_set_ellipsize(GTK_LABEL(ctrl.detail_label), PANGO_ELLIPSIZE_END);
    ctrl.ram_label = gtk_label_new("RAM 0 MB");
    gtk_style_context_add_class(gtk_widget_get_style_context(ctrl.ram_label), "ram-val");
    ctrl.cpu_label = gtk_label_new("CPU 0.0%");
    gtk_style_context_add_class(gtk_widget_get_style_context(ctrl.cpu_label), "cpu-val");
    gtk_box_pack_start(GTK_BOX(info_row), ctrl.detail_label, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(info_row), ctrl.cpu_label, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(info_row), ctrl.ram_label, FALSE, FALSE, 6);
    gtk_box_pack_start(GTK_BOX(root), info_row, FALSE, FALSE, 0);

    ctrl.progress_bar = gtk_progress_bar_new();
    gtk_widget_set_no_show_all(ctrl.progress_bar, TRUE);
    gtk_box_pack_start(GTK_BOX(root), ctrl.progress_bar, FALSE, FALSE, 0);

    /* Side-by-side GPU & Network sparkline cards */
    GtkWidget *plots_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_box_set_homogeneous(GTK_BOX(plots_row), TRUE);

    /* GPU / Compute card */
    GtkWidget *gpu_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_style_context_add_class(gtk_widget_get_style_context(gpu_card), "card");
    GtkWidget *gpu_top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *gpu_title = gtk_label_new("Compute");
    gtk_style_context_add_class(gtk_widget_get_style_context(gpu_title), "card-title-blue");
    gtk_widget_set_halign(gpu_title, GTK_ALIGN_START);
    ctrl.gpu_value_label = gtk_label_new("0%");
    gtk_style_context_add_class(gtk_widget_get_style_context(ctrl.gpu_value_label), "big-val");
    gtk_box_pack_start(GTK_BOX(gpu_top), gpu_title, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(gpu_top), ctrl.gpu_value_label, FALSE, FALSE, 0);
    ctrl.gpu_sub_label = gtk_label_new("Engine off");
    gtk_style_context_add_class(gtk_widget_get_style_context(ctrl.gpu_sub_label), "muted");
    gtk_widget_set_halign(ctrl.gpu_sub_label, GTK_ALIGN_START);
    ctrl.gpu_area = gtk_drawing_area_new();
    gtk_widget_set_size_request(ctrl.gpu_area, -1, 88);
    g_signal_connect(ctrl.gpu_area, "draw", G_CALLBACK(on_draw_gpu), &ctrl);
    gtk_box_pack_start(GTK_BOX(gpu_card), gpu_top, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(gpu_card), ctrl.gpu_sub_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(gpu_card), ctrl.gpu_area, TRUE, TRUE, 4);
    gtk_box_pack_start(GTK_BOX(plots_row), gpu_card, TRUE, TRUE, 0);

    /* Network card */
    GtkWidget *net_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_style_context_add_class(gtk_widget_get_style_context(net_card), "card");
    GtkWidget *net_top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *net_title = gtk_label_new("Network");
    gtk_style_context_add_class(gtk_widget_get_style_context(net_title), "card-title-green");
    gtk_widget_set_halign(net_title, GTK_ALIGN_START);
    ctrl.net_value_label = gtk_label_new("0 KB/s");
    gtk_style_context_add_class(gtk_widget_get_style_context(ctrl.net_value_label), "big-val");
    gtk_box_pack_start(GTK_BOX(net_top), net_title, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(net_top), ctrl.net_value_label, FALSE, FALSE, 0);
    GtkWidget *net_sub = gtk_label_new("Local loopback · 0 KB/s internet");
    gtk_style_context_add_class(gtk_widget_get_style_context(net_sub), "muted");
    gtk_widget_set_halign(net_sub, GTK_ALIGN_START);
    ctrl.net_area = gtk_drawing_area_new();
    gtk_widget_set_size_request(ctrl.net_area, -1, 88);
    g_signal_connect(ctrl.net_area, "draw", G_CALLBACK(on_draw_net), &ctrl);
    gtk_box_pack_start(GTK_BOX(net_card), net_top, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(net_card), net_sub, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(net_card), ctrl.net_area, TRUE, TRUE, 4);
    gtk_box_pack_start(GTK_BOX(plots_row), net_card, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(root), plots_row, FALSE, FALSE, 0);

    /* Token Usage & Map card */
    GtkWidget *tok_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_style_context_add_class(gtk_widget_get_style_context(tok_card), "card");
    GtkWidget *tok_top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *tok_title = gtk_label_new("Token Usage & Map");
    gtk_style_context_add_class(gtk_widget_get_style_context(tok_title), "card-title-dark");
    gtk_widget_set_halign(tok_title, GTK_ALIGN_START);
    ctrl.tps_label = gtk_label_new("0.0 tok/s");
    gtk_style_context_add_class(gtk_widget_get_style_context(ctrl.tps_label), "tps-val");
    gtk_box_pack_start(GTK_BOX(tok_top), tok_title, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(tok_top), ctrl.tps_label, FALSE, FALSE, 0);

    GtkWidget *tok_mid = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    ctrl.tok_sub_label = gtk_label_new("Prompt: 0  ·  Generated: 0  ·  Turns: 0");
    gtk_style_context_add_class(gtk_widget_get_style_context(ctrl.tok_sub_label), "muted");
    gtk_widget_set_halign(ctrl.tok_sub_label, GTK_ALIGN_START);
    ctrl.ctx_label = gtk_label_new("0 / 4096 ctx");
    gtk_style_context_add_class(gtk_widget_get_style_context(ctrl.ctx_label), "muted");
    gtk_box_pack_start(GTK_BOX(tok_mid), ctrl.tok_sub_label, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(tok_mid), ctrl.ctx_label, FALSE, FALSE, 0);

    ctrl.ctx_area = gtk_drawing_area_new();
    gtk_widget_set_size_request(ctrl.ctx_area, -1, 8);
    g_signal_connect(ctrl.ctx_area, "draw", G_CALLBACK(on_draw_ctx), &ctrl);

    ctrl.token_map_area = gtk_drawing_area_new();
    gtk_widget_set_size_request(ctrl.token_map_area, -1, 78);
    g_signal_connect(ctrl.token_map_area, "draw", G_CALLBACK(on_draw_token_map), &ctrl);

    gtk_box_pack_start(GTK_BOX(tok_card), tok_top, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(tok_card), tok_mid, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(tok_card), ctrl.ctx_area, FALSE, FALSE, 2);
    gtk_box_pack_start(GTK_BOX(tok_card), ctrl.token_map_area, TRUE, TRUE, 2);
    gtk_box_pack_start(GTK_BOX(root), tok_card, TRUE, TRUE, 0);

    GtkWidget *footer = gtk_label_new("127.0.0.1:11435  ·  On-device inference");
    gtk_style_context_add_class(gtk_widget_get_style_context(footer), "muted");
    gtk_widget_set_halign(footer, GTK_ALIGN_START);
    gtk_box_pack_end(GTK_BOX(root), footer, FALSE, FALSE, 0);

    gtk_widget_show_all(ctrl.window);
    check_model(&ctrl);
    ctrl.metrics_timer_id = g_timeout_add(1500, refresh_metrics_cb, &ctrl);
    gtk_main();

    curl_global_cleanup();
    return 0;
}
