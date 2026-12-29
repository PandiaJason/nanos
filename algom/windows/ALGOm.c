#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <commctrl.h>
#include <wininet.h>
#include <bcrypt.h>
#include <psapi.h>
#include <iphlpapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <wchar.h>

#define IDI_APP_ICON 101
#define IDC_START_BTN 201
#define IDC_STOP_BTN 202
#define IDC_DOWNLOAD_BTN 203
#define IDC_PROGRESS 204
#define IDT_METRICS 301

#define WM_APP_UI_UPDATE (WM_APP + 1)
#define WM_APP_SERVER_EXITED (WM_APP + 2)

#define WIN_W 580
#define WIN_H 520
#define HIST_LEN 36
#define MAX_TURNS 16

static const wchar_t *MODEL_NAME = L"LFM3-1.7B-QAD-Q4_0.gguf";
static const wchar_t *MODEL_URL =
    L"https://huggingface.co/LiquidAI/LFM3-1.7B-GGUF/resolve/main/"
    L"LFM3-1.7B-QAD-Q4_0.gguf";
static const wchar_t *SHA_A =
    L"43a7d09a0e9cba91b63eb7052488b9564569bddfd65754d2e426465e572a7452";
static const wchar_t *SHA_B =
    L"3793e1e6e2266919d6e015287221b41100175a98eddaba92e111aed3b05c93c4";

typedef struct {
    wchar_t status[128];
    wchar_t detail[256];
    bool has_status;
    bool has_detail;
    int progress_pct;
    bool show_progress;
    bool model_ready;
    bool downloading;
    bool done;
} UiUpdateMsg;

typedef struct {
    unsigned long long prompt;
    unsigned long long gen;
} TokenTurn;

static HWND g_hwnd = NULL;
static HWND g_progress = NULL;
static HWND g_start_btn = NULL;
static HWND g_stop_btn = NULL;
static HWND g_download_btn = NULL;

static HFONT g_font_title = NULL;
static HFONT g_font_card_title = NULL;
static HFONT g_font_big_val = NULL;
static HFONT g_font_body = NULL;
static HFONT g_font_bold = NULL;
static HFONT g_font_small = NULL;

static HANDLE g_server_process = NULL;
static HANDLE g_job = NULL;
static volatile LONG g_cancel_download = 0;
static bool g_model_ready = false;
static bool g_checking_model = true;
static bool g_downloading = false;
static bool g_stopping_server = false;
static bool g_auto_start_after_download = false;

static wchar_t g_status_text[128] = L"Checking local model...";
static wchar_t g_detail_text[256] = L"Liquid AI LFM3 1.7B · Open ALGO(n) in your browser";

/* Live telemetry state */
static double g_gpu_hist[HIST_LEN];
static double g_net_hist[HIST_LEN];
static double g_cpu_pct = 0.0;
static double g_ram_mb = 0.0;
static double g_net_kbs = 0.0;
static unsigned long long g_prev_proc_time = 0;
static ULONGLONG g_prev_wall_ms = 0;
static unsigned long long g_prev_lo_bytes = 0;
static ULONGLONG g_prev_net_ms = 0;
static bool g_has_net_baseline = false;

static unsigned long long g_total_prompt = 0;
static unsigned long long g_total_gen = 0;
static unsigned long long g_last_prompt = 0;
static unsigned long long g_last_gen = 0;
static unsigned long long g_requests_count = 0;
static unsigned long long g_context_window = 4096;
static double g_last_tok_s = 0.0;
static TokenTurn g_turns[MAX_TURNS];
static int g_turn_count = 0;

static void push_history(double *arr, double val) {
    memmove(arr, arr + 1, sizeof(double) * (HIST_LEN - 1));
    arr[HIST_LEN - 1] = val;
}

static void invalidate_window(void) {
    if (g_hwnd) InvalidateRect(g_hwnd, NULL, FALSE);
}

static void set_status_detail(const wchar_t *status, const wchar_t *detail) {
    if (status) wcsncpy_s(g_status_text, 128, status, _TRUNCATE);
    if (detail) wcsncpy_s(g_detail_text, 256, detail, _TRUNCATE);
    invalidate_window();
}

static void update_buttons(void) {
    BOOL running = g_server_process != NULL;
    EnableWindow(g_start_btn, !g_checking_model && !running && !g_downloading);
    EnableWindow(g_stop_btn, running);
    ShowWindow(g_download_btn, SW_HIDE);
    invalidate_window();
}

static void post_ui_update(
    const wchar_t *status,
    const wchar_t *detail,
    int progress_pct,
    bool show_progress,
    bool model_ready,
    bool downloading,
    bool done
) {
    UiUpdateMsg *msg = (UiUpdateMsg *)calloc(1, sizeof(UiUpdateMsg));
    if (!msg) return;
    if (status) {
        wcsncpy_s(msg->status, 128, status, _TRUNCATE);
        msg->has_status = true;
    }
    if (detail) {
        wcsncpy_s(msg->detail, 256, detail, _TRUNCATE);
        msg->has_detail = true;
    }
    msg->progress_pct = progress_pct;
    msg->show_progress = show_progress;
    msg->model_ready = model_ready;
    msg->downloading = downloading;
    msg->done = done;
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_UI_UPDATE, 0, (LPARAM)msg);
    else free(msg);
}

static void get_model_directory(wchar_t *out, size_t out_len) {
    wchar_t override[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"NANOS_MODEL_DIR", override, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        wcsncpy_s(out, out_len, override, _TRUNCATE);
        return;
    }
    wchar_t home[MAX_PATH];
    n = GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        swprintf_s(out, out_len, L"%s\\.nanos\\models", home);
        return;
    }
    wcscpy_s(out, out_len, L".\\.nanos\\models");
}

static void get_model_path(wchar_t *out, size_t out_len) {
    wchar_t dir[MAX_PATH];
    get_model_directory(dir, MAX_PATH);
    swprintf_s(out, out_len, L"%s\\%s", dir, MODEL_NAME);
}

static bool ensure_directory_tree(const wchar_t *path) {
    wchar_t tmp[MAX_PATH];
    wcsncpy_s(tmp, MAX_PATH, path, _TRUNCATE);
    size_t len = wcslen(tmp);
    for (size_t i = 0; i < len; i++) {
        if ((tmp[i] == L'\\' || tmp[i] == L'/') && i > 0) {
            if (tmp[i - 1] == L':') continue;
            wchar_t saved = tmp[i];
            tmp[i] = L'\0';
            CreateDirectoryW(tmp, NULL);
            tmp[i] = saved;
        }
    }
    return CreateDirectoryW(tmp, NULL) || GetLastError() == ERROR_ALREADY_EXISTS;
}

static bool verify_model_sha256(const wchar_t *path) {
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (file == INVALID_HANDLE_VALUE) return false;

    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    bool ok = false;
    BYTE digest[32];
    BYTE buf[64 * 1024];

    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0) goto cleanup;
    if (BCryptCreateHash(alg, &hash, NULL, 0, NULL, 0, 0) != 0) goto cleanup;

    DWORD read_bytes = 0;
    while (ReadFile(file, buf, sizeof(buf), &read_bytes, NULL) && read_bytes > 0) {
        if (BCryptHashData(hash, buf, read_bytes, 0) != 0) goto cleanup;
    }
    if (BCryptFinishHash(hash, digest, sizeof(digest), 0) != 0) goto cleanup;

    wchar_t hex[65];
    for (int i = 0; i < 32; i++) {
        swprintf_s(hex + i * 2, 3, L"%02x", digest[i]);
    }
    hex[64] = L'\0';
    ok = (_wcsicmp(hex, SHA_A) == 0) || (_wcsicmp(hex, SHA_B) == 0);

cleanup:
    if (hash) BCryptDestroyHash(hash);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    CloseHandle(file);
    return ok;
}

static void run_check_model_sync(void) {
    wchar_t path[MAX_PATH];
    get_model_path(path, MAX_PATH);
    DWORD attr = GetFileAttributesW(path);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        post_ui_update(
            L"Model not installed",
            L"Download Liquid AI LFM3 1.7B once to use ALGO(m).",
            0,
            false,
            false,
            false,
            true
        );
        return;
    }
    bool verified = verify_model_sha256(path);
    post_ui_update(
        verified ? L"Ready to start" : L"Model verification failed",
        verified
            ? L"Liquid AI LFM3 1.7B · Click Start to launch on this device"
            : L"Remove the invalid model file before downloading again.",
        0,
        false,
        verified,
        false,
        true
    );
}

static DWORD WINAPI check_model_worker(LPVOID unused) {
    (void)unused;
    run_check_model_sync();
    return 0;
}

static void start_check_model(void) {
    g_checking_model = true;
    g_model_ready = false;
    update_buttons();
    set_status_detail(L"Checking model...", L"Liquid AI LFM3 1.7B stays privately on this computer.");
    HANDLE th = CreateThread(NULL, 0, check_model_worker, NULL, 0, NULL);
    if (th) CloseHandle(th);
}

static DWORD WINAPI download_model_worker(LPVOID unused) {
    (void)unused;
    wchar_t dir[MAX_PATH];
    wchar_t final_path[MAX_PATH];
    wchar_t temp_path[MAX_PATH];
    get_model_directory(dir, MAX_PATH);
    get_model_path(final_path, MAX_PATH);

    if (!ensure_directory_tree(dir)) {
        post_ui_update(L"Model download failed", L"Could not create ~/.nanos/models directory.", 0, false, false, false, true);
        return 0;
    }
    if (GetFileAttributesW(final_path) != INVALID_FILE_ATTRIBUTES) {
        run_check_model_sync();
        return 0;
    }
    swprintf_s(temp_path, MAX_PATH, L"%s\\.download-%lu.part", dir, (unsigned long)GetCurrentProcessId());

    HINTERNET inet = InternetOpenW(L"ALGO(m)/0.1", INTERNET_OPEN_TYPE_PRECONFIG, NULL, NULL, 0);
    if (!inet) {
        post_ui_update(L"Model download failed", L"Could not initialize network session.", 0, false, false, false, true);
        return 0;
    }
    HINTERNET url = InternetOpenUrlW(
        inet,
        MODEL_URL,
        NULL,
        0,
        INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_SECURE,
        0
    );
    if (!url) {
        InternetCloseHandle(inet);
        post_ui_update(L"Model download failed", L"Could not reach Hugging Face model host.", 0, false, false, false, true);
        return 0;
    }

    DWORD status_code = 0;
    DWORD status_size = sizeof(status_code);
    HttpQueryInfoW(url, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &status_code, &status_size, NULL);
    if (status_code != 200) {
        InternetCloseHandle(url);
        InternetCloseHandle(inet);
        post_ui_update(L"Model download failed", L"Model download returned a non-200 HTTP status.", 0, false, false, false, true);
        return 0;
    }

    unsigned long long content_len = 0;
    wchar_t len_buf[64];
    DWORD len_size = sizeof(len_buf);
    if (HttpQueryInfoW(url, HTTP_QUERY_CONTENT_LENGTH, len_buf, &len_size, NULL)) {
        content_len = _wcstoui64(len_buf, NULL, 10);
    }

    HANDLE file = CreateFileW(temp_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        InternetCloseHandle(url);
        InternetCloseHandle(inet);
        post_ui_update(L"Model download failed", L"Could not write temporary model file.", 0, false, false, false, true);
        return 0;
    }

    BYTE buf[64 * 1024];
    DWORD bytes_read = 0;
    unsigned long long total_written = 0;
    int last_pct = -1;
    bool ok = true;

    while (!InterlockedCompareExchange(&g_cancel_download, 0, 0) &&
           InternetReadFile(url, buf, sizeof(buf), &bytes_read) &&
           bytes_read > 0) {
        DWORD written = 0;
        if (!WriteFile(file, buf, bytes_read, &written, NULL) || written != bytes_read) {
            ok = false;
            break;
        }
        total_written += written;
        if (content_len > 0) {
            int pct = (int)((total_written * 100ULL) / content_len);
            if (pct != last_pct) {
                last_pct = pct;
                wchar_t msg[64];
                swprintf_s(msg, 64, L"Downloading Liquid AI LFM3 1.7B (%d%%)", pct);
                post_ui_update(NULL, msg, pct, true, false, true, false);
            }
        }
    }

    CloseHandle(file);
    InternetCloseHandle(url);
    InternetCloseHandle(inet);

    if (!ok || InterlockedCompareExchange(&g_cancel_download, 0, 0)) {
        DeleteFileW(temp_path);
        post_ui_update(L"Model download failed", L"Transfer did not complete.", 0, false, false, false, true);
        return 0;
    }

    post_ui_update(L"Verifying model...", L"Checking SHA-256 digest.", 0, false, false, true, false);
    if (!verify_model_sha256(temp_path)) {
        DeleteFileW(temp_path);
        post_ui_update(L"Model verification failed", L"The model did not pass verification.", 0, false, false, false, true);
        return 0;
    }
    if (!MoveFileExW(temp_path, final_path, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(temp_path);
        post_ui_update(L"Model download failed", L"Could not finalize model file.", 0, false, false, false, true);
        return 0;
    }
    run_check_model_sync();
    return 0;
}

static bool port_11435_in_use(void) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    struct sockaddr_in addr;
    ZeroMemory(&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(11435);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int rc = connect(s, (struct sockaddr *)&addr, sizeof(addr));
    closesocket(s);
    return rc == 0;
}

/* Tiny zero-dependency JSON parsers for GET /api/metrics */
static bool json_get_u64(const char *json, const char *key, unsigned long long *out) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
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
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(json, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t') p++;
    *out = strtod(p, NULL);
    return true;
}

static void parse_recent_turns_json(const char *json) {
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
        g_turns[count].prompt = pr;
        g_turns[count].gen = gn;
        count++;
        p = obj_end + 1;
    }
    g_turn_count = count;
}

static void poll_local_metrics_endpoint(void) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return;
    DWORD timeout_ms = 120;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout_ms, sizeof(timeout_ms));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&timeout_ms, sizeof(timeout_ms));

    struct sockaddr_in addr;
    ZeroMemory(&addr, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(11435);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        closesocket(s);
        return;
    }

    const char *req = "GET /api/metrics HTTP/1.1\r\nHost: 127.0.0.1:11435\r\nConnection: close\r\n\r\n";
    send(s, req, (int)strlen(req), 0);

    char buf[8192];
    int total = 0;
    int n = 0;
    while (total < (int)sizeof(buf) - 1 && (n = recv(s, buf + total, (int)sizeof(buf) - 1 - total, 0)) > 0) {
        total += n;
    }
    closesocket(s);
    if (total <= 0) return;
    buf[total] = '\0';

    const char *body = strstr(buf, "\r\n\r\n");
    if (!body) return;
    body += 4;

    json_get_u64(body, "total_prompt_tokens", &g_total_prompt);
    json_get_u64(body, "total_gen_tokens", &g_total_gen);
    json_get_u64(body, "last_prompt_tokens", &g_last_prompt);
    json_get_u64(body, "last_gen_tokens", &g_last_gen);
    json_get_u64(body, "requests_count", &g_requests_count);
    json_get_u64(body, "context_window", &g_context_window);
    json_get_double(body, "last_tok_per_sec", &g_last_tok_s);
    parse_recent_turns_json(body);
}

static unsigned long long read_loopback_bytes(void) {
    ULONG size = 0;
    if (GetIfTable(NULL, &size, FALSE) != ERROR_INSUFFICIENT_BUFFER || size == 0) return 0;
    MIB_IFTABLE *tbl = (MIB_IFTABLE *)malloc(size);
    if (!tbl) return 0;
    unsigned long long total = 0;
    if (GetIfTable(tbl, &size, FALSE) == NO_ERROR) {
        for (DWORD i = 0; i < tbl->dwNumEntries; i++) {
            if (tbl->table[i].dwType == IF_TYPE_SOFTWARE_LOOPBACK) {
                total += (unsigned long long)tbl->table[i].dwInOctets +
                         (unsigned long long)tbl->table[i].dwOutOctets;
            }
        }
    }
    free(tbl);
    return total;
}

static void refresh_metrics(void) {
    if (!g_hwnd || IsIconic(g_hwnd) || !IsWindowVisible(g_hwnd)) return;

    ULONGLONG now_ms = GetTickCount64();
    unsigned long long lo_bytes = read_loopback_bytes();
    if (g_has_net_baseline && now_ms > g_prev_net_ms && lo_bytes >= g_prev_lo_bytes) {
        double dt = (double)(now_ms - g_prev_net_ms) / 1000.0;
        g_net_kbs = ((double)(lo_bytes - g_prev_lo_bytes) / 1024.0) / dt;
    } else {
        g_net_kbs = 0.0;
    }
    g_prev_lo_bytes = lo_bytes;
    g_prev_net_ms = now_ms;
    g_has_net_baseline = true;

    if (g_server_process) {
        PROCESS_MEMORY_COUNTERS pmc;
        ZeroMemory(&pmc, sizeof(pmc));
        if (GetProcessMemoryInfo(g_server_process, &pmc, sizeof(pmc))) {
            g_ram_mb = (double)pmc.WorkingSetSize / (1024.0 * 1024.0);
        }

        FILETIME ct, et, kt, ut;
        if (GetProcessTimes(g_server_process, &ct, &et, &kt, &ut)) {
            ULARGE_INTEGER k, u;
            k.LowPart = kt.dwLowDateTime;
            k.HighPart = kt.dwHighDateTime;
            u.LowPart = ut.dwLowDateTime;
            u.HighPart = ut.dwHighDateTime;
            unsigned long long proc_100ns = k.QuadPart + u.QuadPart;
            if (g_prev_wall_ms > 0 && now_ms > g_prev_wall_ms && proc_100ns >= g_prev_proc_time) {
                SYSTEM_INFO si;
                GetSystemInfo(&si);
                double cores = si.dwNumberOfProcessors > 0 ? (double)si.dwNumberOfProcessors : 1.0;
                double dt_100ns = (double)(now_ms - g_prev_wall_ms) * 10000.0;
                g_cpu_pct = ((double)(proc_100ns - g_prev_proc_time) / (dt_100ns * cores)) * 100.0;
                if (g_cpu_pct < 0.0) g_cpu_pct = 0.0;
                if (g_cpu_pct > 100.0) g_cpu_pct = 100.0;
            }
            g_prev_proc_time = proc_100ns;
            g_prev_wall_ms = now_ms;
        }
        poll_local_metrics_endpoint();
    } else {
        g_ram_mb = 0.0;
        g_cpu_pct = 0.0;
        g_prev_wall_ms = 0;
        g_prev_proc_time = 0;
    }

    push_history(g_gpu_hist, g_cpu_pct);
    push_history(g_net_hist, g_net_kbs);
    invalidate_window();
}

static DWORD WINAPI wait_server_worker(LPVOID proc_handle) {
    HANDLE proc = (HANDLE)proc_handle;
    WaitForSingleObject(proc, INFINITE);
    DWORD exit_code = 1;
    GetExitCodeProcess(proc, &exit_code);
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_SERVER_EXITED, (WPARAM)exit_code, (LPARAM)proc);
    return 0;
}

static void start_server(void) {
    if (!g_model_ready || g_server_process) return;
    EnableWindow(g_start_btn, FALSE);
    set_status_detail(L"Starting ALGO(m)...", L"Checking local port 11435.");

    if (port_11435_in_use()) {
        set_status_detail(L"ALGO(m) is already running", L"Another local instance is active on port 11435.");
        update_buttons();
        return;
    }

    wchar_t exe_dir[MAX_PATH];
    GetModuleFileNameW(NULL, exe_dir, MAX_PATH);
    wchar_t *slash = wcsrchr(exe_dir, L'\\');
    if (slash) *slash = L'\0';

    wchar_t bridge_path[MAX_PATH];
    swprintf_s(bridge_path, MAX_PATH, L"%s\\algo-nanos-bridge.exe", exe_dir);
    if (GetFileAttributesW(bridge_path) == INVALID_FILE_ATTRIBUTES) {
        set_status_detail(L"Could not start ALGO(m)", L"Missing engine binary next to ALGOm.exe.");
        update_buttons();
        return;
    }

    wchar_t cmd[MAX_PATH + 4];
    swprintf_s(cmd, MAX_PATH + 4, L"\"%s\"", bridge_path);
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si));
    ZeroMemory(&pi, sizeof(pi));
    si.cb = sizeof(si);

    if (!CreateProcessW(bridge_path, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, exe_dir, &si, &pi)) {
        set_status_detail(L"Could not start ALGO(m)", L"Could not launch the local ALGO(m) engine.");
        update_buttons();
        return;
    }
    CloseHandle(pi.hThread);
    if (g_job) AssignProcessToJobObject(g_job, pi.hProcess);
    g_server_process = pi.hProcess;
    g_stopping_server = false;

    set_status_detail(L"ALGO(m) is running", L"Using Liquid AI LFM3 1.7B · Open ALGO(n) in your browser");
    update_buttons();

    HANDLE waiter = CreateThread(NULL, 0, wait_server_worker, pi.hProcess, 0, NULL);
    if (waiter) CloseHandle(waiter);
}

static void stop_server(void) {
    if (!g_server_process) return;
    g_stopping_server = true;
    set_status_detail(L"Stopping ALGO(m)...", NULL);
    EnableWindow(g_stop_btn, FALSE);
    TerminateProcess(g_server_process, 0);
}

static void draw_rounded_card(HDC hdc, int x, int y, int w, int h) {
    HPEN pen = CreatePen(PS_SOLID, 1, RGB(213, 229, 247));
    HBRUSH br = CreateSolidBrush(RGB(255, 255, 255));
    HGDIOBJ old_pen = SelectObject(hdc, pen);
    HGDIOBJ old_br = SelectObject(hdc, br);
    RoundRect(hdc, x, y, x + w, y + h, 16, 16);
    SelectObject(hdc, old_pen);
    SelectObject(hdc, old_br);
    DeleteObject(pen);
    DeleteObject(br);
}

static void draw_sparkline(HDC hdc, int x, int y, int w, int h, const double *vals, double min_max, COLORREF stroke, COLORREF fill) {
    double vmax = min_max;
    for (int i = 0; i < HIST_LEN; i++) {
        if (vals[i] > vmax) vmax = vals[i];
    }
    if (vmax <= 0.001) vmax = 1.0;

    /* Midline guide */
    HPEN grid_pen = CreatePen(PS_SOLID, 1, RGB(236, 242, 250));
    HGDIOBJ old_pen = SelectObject(hdc, grid_pen);
    MoveToEx(hdc, x, y + h / 2, NULL);
    LineTo(hdc, x + w, y + h / 2);
    SelectObject(hdc, old_pen);
    DeleteObject(grid_pen);

    POINT pts[HIST_LEN + 2];
    for (int i = 0; i < HIST_LEN; i++) {
        double ratio = vals[i] / vmax;
        if (ratio < 0.0) ratio = 0.0;
        if (ratio > 1.0) ratio = 1.0;
        pts[i].x = x + (i * w) / (HIST_LEN - 1);
        pts[i].y = y + h - 2 - (int)(ratio * (double)(h - 6));
    }
    pts[HIST_LEN].x = x + w;
    pts[HIST_LEN].y = y + h;
    pts[HIST_LEN + 1].x = x;
    pts[HIST_LEN + 1].y = y + h;

    HBRUSH fill_br = CreateSolidBrush(fill);
    HPEN null_pen = (HPEN)GetStockObject(NULL_PEN);
    HGDIOBJ prev_br = SelectObject(hdc, fill_br);
    old_pen = SelectObject(hdc, null_pen);
    Polygon(hdc, pts, HIST_LEN + 2);
    SelectObject(hdc, prev_br);
    SelectObject(hdc, old_pen);
    DeleteObject(fill_br);

    HPEN line_pen = CreatePen(PS_SOLID, 2, stroke);
    old_pen = SelectObject(hdc, line_pen);
    Polyline(hdc, pts, HIST_LEN);
    SelectObject(hdc, old_pen);
    DeleteObject(line_pen);
}

static void paint_ui(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC screen_dc = BeginPaint(hwnd, &ps);
    RECT rc;
    GetClientRect(hwnd, &rc);
    int w = rc.right - rc.left;
    int h = rc.bottom - rc.top;

    HDC hdc = CreateCompatibleDC(screen_dc);
    HBITMAP bmp = CreateCompatibleBitmap(screen_dc, w, h);
    HGDIOBJ old_bmp = SelectObject(hdc, bmp);

    /* Soft blue-to-white vertical gradient background */
    for (int row = 0; row < h; row++) {
        double t = row < 120 ? (double)row / 120.0 : 1.0;
        int r = (int)(214.0 + t * (248.0 - 214.0));
        int g = (int)(233.0 + t * (251.0 - 233.0));
        int b = 255;
        RECT strip = { 0, row, w, row + 1 };
        HBRUSH br = CreateSolidBrush(RGB(r, g, b));
        FillRect(hdc, &strip, br);
        DeleteObject(br);
    }

    SetBkMode(hdc, TRANSPARENT);

    /* Header: ALGO(m) + live status */
    SelectObject(hdc, g_font_title);
    SetTextColor(hdc, RGB(15, 23, 42));
    RECT r_title = { 24, 18, 360, 48 };
    DrawTextW(hdc, L"ALGO(m)", -1, &r_title, DT_LEFT | DT_SINGLELINE);

    SelectObject(hdc, g_font_body);
    SetTextColor(hdc, RGB(71, 85, 105));
    RECT r_status = { 24, 48, 360, 68 };
    DrawTextW(hdc, g_status_text, -1, &r_status, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

    /* Info bar: model detail on left, RAM & CPU on right */
    SelectObject(hdc, g_font_small);
    SetTextColor(hdc, RGB(100, 116, 139));
    RECT r_detail = { 24, 88, 370, 108 };
    DrawTextW(hdc, g_detail_text, -1, &r_detail, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

    wchar_t ram_buf[48], cpu_buf[32];
    if (g_ram_mb >= 1024.0) swprintf_s(ram_buf, 48, L"RAM %.2f GB", g_ram_mb / 1024.0);
    else swprintf_s(ram_buf, 48, L"RAM %.0f MB", g_ram_mb);
    swprintf_s(cpu_buf, 32, L"CPU %.1f%%", g_cpu_pct);

    SelectObject(hdc, g_font_bold);
    SetTextColor(hdc, RGB(51, 65, 85));
    RECT r_ram = { 374, 88, 474, 108 };
    DrawTextW(hdc, ram_buf, -1, &r_ram, DT_RIGHT | DT_SINGLELINE);

    SetTextColor(hdc, RGB(5, 108, 184));
    RECT r_cpu = { 478, 88, 556, 108 };
    DrawTextW(hdc, cpu_buf, -1, &r_cpu, DT_RIGHT | DT_SINGLELINE);

    /* Card 1: Compute / GPU */
    draw_rounded_card(hdc, 24, 120, 258, 160);
    SelectObject(hdc, g_font_card_title);
    SetTextColor(hdc, RGB(5, 108, 184));
    RECT c1_t = { 38, 132, 160, 152 };
    DrawTextW(hdc, L"Compute", -1, &c1_t, DT_LEFT | DT_SINGLELINE);

    wchar_t pct_buf[24];
    swprintf_s(pct_buf, 24, L"%.0f%%", g_cpu_pct);
    SelectObject(hdc, g_font_big_val);
    SetTextColor(hdc, RGB(15, 23, 42));
    RECT c1_v = { 160, 128, 268, 156 };
    DrawTextW(hdc, pct_buf, -1, &c1_v, DT_RIGHT | DT_SINGLELINE);

    SelectObject(hdc, g_font_small);
    SetTextColor(hdc, RGB(100, 116, 139));
    RECT c1_s = { 38, 154, 268, 172 };
    DrawTextW(hdc, g_server_process ? L"Local inference active" : L"Engine off", -1, &c1_s, DT_LEFT | DT_SINGLELINE);
    draw_sparkline(hdc, 38, 182, 230, 84, g_gpu_hist, 25.0, RGB(5, 108, 184), RGB(224, 240, 255));

    /* Card 2: Network */
    draw_rounded_card(hdc, 298, 120, 258, 160);
    SelectObject(hdc, g_font_card_title);
    SetTextColor(hdc, RGB(10, 135, 84));
    RECT c2_t = { 312, 132, 420, 152 };
    DrawTextW(hdc, L"Network", -1, &c2_t, DT_LEFT | DT_SINGLELINE);

    wchar_t net_buf[32];
    if (g_net_kbs >= 1024.0) swprintf_s(net_buf, 32, L"%.1f MB/s", g_net_kbs / 1024.0);
    else swprintf_s(net_buf, 32, L"%.0f KB/s", g_net_kbs);
    SelectObject(hdc, g_font_big_val);
    SetTextColor(hdc, RGB(15, 23, 42));
    RECT c2_v = { 420, 128, 542, 156 };
    DrawTextW(hdc, net_buf, -1, &c2_v, DT_RIGHT | DT_SINGLELINE);

    SelectObject(hdc, g_font_small);
    SetTextColor(hdc, RGB(100, 116, 139));
    RECT c2_s = { 312, 154, 542, 172 };
    DrawTextW(hdc, L"Local loopback · 0 KB/s internet", -1, &c2_s, DT_LEFT | DT_SINGLELINE);
    draw_sparkline(hdc, 312, 182, 230, 84, g_net_hist, 10.0, RGB(10, 135, 84), RGB(225, 247, 237));

    /* Card 3: Token Usage & Map */
    draw_rounded_card(hdc, 24, 296, 532, 172);
    SelectObject(hdc, g_font_card_title);
    SetTextColor(hdc, RGB(15, 23, 42));
    RECT c3_t = { 38, 308, 300, 328 };
    DrawTextW(hdc, L"Token Usage & Map", -1, &c3_t, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);

    wchar_t tps_buf[32];
    swprintf_s(tps_buf, 32, L"%.1f tok/s", g_last_tok_s);
    SelectObject(hdc, g_font_bold);
    SetTextColor(hdc, RGB(10, 135, 84));
    RECT c3_tps = { 360, 308, 542, 328 };
    DrawTextW(hdc, tps_buf, -1, &c3_tps, DT_RIGHT | DT_SINGLELINE);

    wchar_t tok_line[128], ctx_line[64];
    swprintf_s(tok_line, 128, L"Prompt: %llu  ·  Generated: %llu  ·  Turns: %llu",
               g_total_prompt, g_total_gen, g_requests_count);
    unsigned long long used_ctx = g_last_prompt + g_last_gen;
    swprintf_s(ctx_line, 64, L"%llu / %llu ctx", used_ctx, g_context_window > 0 ? g_context_window : 4096ULL);

    SelectObject(hdc, g_font_small);
    SetTextColor(hdc, RGB(71, 85, 105));
    RECT c3_sub = { 38, 330, 380, 348 };
    DrawTextW(hdc, tok_line, -1, &c3_sub, DT_LEFT | DT_SINGLELINE);
    RECT c3_ctx = { 380, 330, 542, 348 };
    DrawTextW(hdc, ctx_line, -1, &c3_ctx, DT_RIGHT | DT_SINGLELINE);

    /* Context bar */
    {
        int bx = 38, by = 356, bw = 504, bh = 8;
        HBRUSH track = CreateSolidBrush(RGB(220, 232, 247));
        HPEN np = (HPEN)GetStockObject(NULL_PEN);
        HGDIOBJ ob = SelectObject(hdc, track);
        HGDIOBJ op = SelectObject(hdc, np);
        RoundRect(hdc, bx, by, bx + bw, by + bh, 8, 8);
        unsigned long long cap = g_context_window > 0 ? g_context_window : 4096ULL;
        double ratio = (double)used_ctx / (double)cap;
        if (ratio > 1.0) ratio = 1.0;
        int fw = (int)(ratio * (double)bw);
        if (fw > 4) {
            HBRUSH fill = CreateSolidBrush(RGB(5, 108, 184));
            SelectObject(hdc, fill);
            RoundRect(hdc, bx, by, bx + fw, by + bh, 8, 8);
            DeleteObject(fill);
        }
        SelectObject(hdc, ob);
        SelectObject(hdc, op);
        DeleteObject(track);
    }

    /* 16-turn stacked token map */
    {
        int mx = 38, my = 376, mw = 504, mh = 76;
        int gap = 4;
        int slot_w = (mw - gap * (MAX_TURNS - 1)) / MAX_TURNS;
        unsigned long long max_tot = 64;
        for (int i = 0; i < g_turn_count; i++) {
            unsigned long long tot = g_turns[i].prompt + g_turns[i].gen;
            if (tot > max_tot) max_tot = tot;
        }
        HBRUSH slot_br = CreateSolidBrush(RGB(234, 242, 252));
        HBRUSH pr_br = CreateSolidBrush(RGB(5, 108, 184));
        HBRUSH gn_br = CreateSolidBrush(RGB(10, 135, 84));
        HPEN np = (HPEN)GetStockObject(NULL_PEN);
        HGDIOBJ op = SelectObject(hdc, np);
        for (int i = 0; i < MAX_TURNS; i++) {
            int sx = mx + i * (slot_w + gap);
            HGDIOBJ ob = SelectObject(hdc, slot_br);
            RoundRect(hdc, sx, my, sx + slot_w, my + mh, 6, 6);
            if (i < g_turn_count) {
                int pr_h = (int)(((double)g_turns[i].prompt / (double)max_tot) * (double)(mh - 4));
                int gn_h = (int)(((double)g_turns[i].gen / (double)max_tot) * (double)(mh - 4));
                if (pr_h + gn_h > mh - 4) gn_h = (mh - 4) - pr_h;
                if (pr_h > 0) {
                    SelectObject(hdc, pr_br);
                    RECT r_pr = { sx, my + mh - pr_h, sx + slot_w, my + mh };
                    FillRect(hdc, &r_pr, pr_br);
                }
                if (gn_h > 0) {
                    SelectObject(hdc, gn_br);
                    RECT r_gn = { sx, my + mh - pr_h - gn_h, sx + slot_w, my + mh - pr_h };
                    FillRect(hdc, &r_gn, gn_br);
                }
            }
            SelectObject(hdc, ob);
        }
        SelectObject(hdc, op);
        DeleteObject(slot_br);
        DeleteObject(pr_br);
        DeleteObject(gn_br);
    }

    /* Footer */
    SelectObject(hdc, g_font_small);
    SetTextColor(hdc, RGB(100, 116, 139));
    RECT r_foot = { 24, 484, 556, 504 };
    DrawTextW(hdc, L"127.0.0.1:11435  ·  On-device inference", -1, &r_foot, DT_LEFT | DT_SINGLELINE);

    BitBlt(screen_dc, 0, 0, w, h, hdc, 0, 0, SRCCOPY);
    SelectObject(hdc, old_bmp);
    DeleteObject(bmp);
    DeleteDC(hdc);
    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            g_hwnd = hwnd;
            HINSTANCE inst = GetModuleHandleW(NULL);
            g_font_title = CreateFontW(26, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            g_font_card_title = CreateFontW(15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            g_font_big_val = CreateFontW(20, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            g_font_body = CreateFontW(15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            g_font_bold = CreateFontW(14, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            g_font_small = CreateFontW(13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");

            g_start_btn = CreateWindowW(L"BUTTON", L"Start", WS_VISIBLE | WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON, 392, 26, 78, 30, hwnd, (HMENU)IDC_START_BTN, inst, NULL);
            g_stop_btn = CreateWindowW(L"BUTTON", L"Stop", WS_VISIBLE | WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON, 478, 26, 78, 30, hwnd, (HMENU)IDC_STOP_BTN, inst, NULL);
            g_download_btn = CreateWindowW(L"BUTTON", L"Download", WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON, 294, 26, 90, 30, hwnd, (HMENU)IDC_DOWNLOAD_BTN, inst, NULL);
            g_progress = CreateWindowExW(0, PROGRESS_CLASSW, NULL, WS_CHILD, 24, 108, 532, 8, hwnd, (HMENU)IDC_PROGRESS, inst, NULL);
            SendMessageW(g_progress, PBM_SETRANGE, 0, MAKELPARAM(0, 100));

            SendMessageW(g_start_btn, WM_SETFONT, (WPARAM)g_font_bold, TRUE);
            SendMessageW(g_stop_btn, WM_SETFONT, (WPARAM)g_font_bold, TRUE);
            SendMessageW(g_download_btn, WM_SETFONT, (WPARAM)g_font_bold, TRUE);

            SetTimer(hwnd, IDT_METRICS, 1500, NULL);
            start_check_model();
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            paint_ui(hwnd);
            return 0;
        case WM_TIMER:
            if (wParam == IDT_METRICS) refresh_metrics();
            return 0;
        case WM_SIZE:
            if (wParam == SIZE_RESTORED) refresh_metrics();
            return 0;
        case WM_COMMAND: {
            int id = LOWORD(wParam);
            if (id == IDC_START_BTN) {
                if (g_model_ready) {
                    start_server();
                } else if (!g_downloading && !g_server_process && !g_checking_model) {
                    InterlockedExchange(&g_cancel_download, 0);
                    g_auto_start_after_download = true;
                    g_downloading = true;
                    update_buttons();
                    SendMessageW(g_progress, PBM_SETPOS, 0, 0);
                    ShowWindow(g_progress, SW_SHOW);
                    set_status_detail(L"Downloading model...", L"Liquid AI LFM3 1.7B is about 1.0 GB.");
                    HANDLE th = CreateThread(NULL, 0, download_model_worker, NULL, 0, NULL);
                    if (th) CloseHandle(th);
                }
            }
            else if (id == IDC_STOP_BTN) stop_server();
            else if (id == IDC_DOWNLOAD_BTN && !g_downloading && !g_server_process) {
                InterlockedExchange(&g_cancel_download, 0);
                g_auto_start_after_download = true;
                g_downloading = true;
                update_buttons();
                SendMessageW(g_progress, PBM_SETPOS, 0, 0);
                ShowWindow(g_progress, SW_SHOW);
                set_status_detail(L"Downloading model...", L"Liquid AI LFM3 1.7B is about 1.0 GB.");
                HANDLE th = CreateThread(NULL, 0, download_model_worker, NULL, 0, NULL);
                if (th) CloseHandle(th);
            }
            return 0;
        }
        case WM_APP_UI_UPDATE: {
            UiUpdateMsg *u = (UiUpdateMsg *)lParam;
            if (u) {
                if (u->has_status) wcsncpy_s(g_status_text, 128, u->status, _TRUNCATE);
                if (u->has_detail) wcsncpy_s(g_detail_text, 256, u->detail, _TRUNCATE);
                if (u->show_progress) {
                    ShowWindow(g_progress, SW_SHOW);
                    SendMessageW(g_progress, PBM_SETPOS, (WPARAM)u->progress_pct, 0);
                } else {
                    ShowWindow(g_progress, SW_HIDE);
                }
                if (u->done) {
                    g_checking_model = false;
                    g_model_ready = u->model_ready;
                    g_downloading = u->downloading;
                    update_buttons();
                    if (g_model_ready && g_auto_start_after_download && !g_server_process) {
                        g_auto_start_after_download = false;
                        start_server();
                    }
                } else {
                    invalidate_window();
                }
                free(u);
            }
            return 0;
        }
        case WM_APP_SERVER_EXITED: {
            HANDLE ended = (HANDLE)lParam;
            if (g_server_process == ended) {
                CloseHandle(g_server_process);
                g_server_process = NULL;
                bool expected = g_stopping_server || ((DWORD)wParam == 0);
                g_stopping_server = false;
                set_status_detail(
                    expected ? L"ALGO(m) stopped" : L"ALGO(m) stopped unexpectedly",
                    L"Liquid AI LFM3 1.7B · Engine off"
                );
                update_buttons();
            }
            return 0;
        }
        case WM_CLOSE:
            KillTimer(hwnd, IDT_METRICS);
            InterlockedExchange(&g_cancel_download, 1);
            if (g_server_process) {
                g_stopping_server = true;
                TerminateProcess(g_server_process, 0);
            }
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (g_font_title) DeleteObject(g_font_title);
            if (g_font_card_title) DeleteObject(g_font_card_title);
            if (g_font_big_val) DeleteObject(g_font_big_val);
            if (g_font_body) DeleteObject(g_font_body);
            if (g_font_bold) DeleteObject(g_font_bold);
            if (g_font_small) DeleteObject(g_font_small);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, PWSTR lpCmdLine, int nCmdShow) {
    (void)hPrevInstance;
    (void)lpCmdLine;

    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_PROGRESS_CLASS };
    InitCommonControlsEx(&icc);

    g_job = CreateJobObjectW(NULL, NULL);
    if (g_job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info;
        ZeroMemory(&info, sizeof(info));
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(g_job, JobObjectExtendedLimitInformation, &info, sizeof(info));
    }

    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = L"ALGOmWindow";
    wc.hbrBackground = NULL;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hIcon = LoadIconW(hInstance, MAKEINTRESOURCEW(IDI_APP_ICON));
    RegisterClassW(&wc);

    RECT rect = { 0, 0, WIN_W, WIN_H };
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    AdjustWindowRect(&rect, style, FALSE);

    HWND hwnd = CreateWindowExW(
        0,
        L"ALGOmWindow",
        L"ALGO(m)",
        style,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        rect.right - rect.left,
        rect.bottom - rect.top,
        NULL,
        NULL,
        hInstance,
        NULL
    );

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_job) CloseHandle(g_job);
    WSACleanup();
    return (int)msg.wParam;
}
