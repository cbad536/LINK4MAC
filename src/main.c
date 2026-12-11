// LINK4MAC program (SPEC.md). Runs as the user from ~/Applications/LINK4MAC.app, started by the LaunchAgent.
//
//   LINK4MAC run              the service: CAT bridge, hold, LINK4MACrx/tx chains, status, events
//   LINK4MAC status           print the service's status (reads the status file, X-4)
//   LINK4MAC probe            open RFCOMM, send FA;, print the reply (service must be stopped)
//   LINK4MAC list             paired devices that pass L-1, one "ADDR NAME" per line
//   LINK4MAC check ADDR       exit 0 if ADDR passes L-1, else print why
//
// Install, start, stop, restart, remove, help and log are in the link4mac CLI.

#include "l4.h"
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <time.h>
#include <fcntl.h>

L4Config g_cfg;

// ---------- configuration (X-2) ----------

static void Defaults(void) {
    const char* home = getenv("HOME"); if (!home) home = "/tmp";
    memset(&g_cfg, 0, sizeof g_cfg);
    snprintf(g_cfg.dir, sizeof g_cfg.dir, "%s/Library/Application Support/LINK4MAC", home);
    snprintf(g_cfg.cat_link, sizeof g_cfg.cat_link, "%s/cat", g_cfg.dir);
    snprintf(g_cfg.log_path, sizeof g_cfg.log_path, "%s/link4mac.log", g_cfg.dir);
    snprintf(g_cfg.status_path, sizeof g_cfg.status_path, "%s/status.json", g_cfg.dir);
    g_cfg.page_seconds = 15;
    g_cfg.channel = 1;
    g_cfg.buffer_seconds = 5.0;
    g_cfg.target_ms = 150.0;
    g_cfg.stall_seconds = 10;
    g_cfg.long_down_minutes = 5;
}

static char* Trim(char* s) {
    while (*s == ' ' || *s == '\t') s++;
    char* e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n' || e[-1] == '\r')) *--e = 0;
    return s;
}

// key = value lines; # starts a comment. Unknown keys are reported, not fatal.
static bool LoadConfig(void) {
    char path[1100]; snprintf(path, sizeof path, "%s/config", g_cfg.dir);
    FILE* f = fopen(path, "r");
    if (!f) return false;
    char line[1200];
    while (fgets(line, sizeof line, f)) {
        char* h = strchr(line, '#'); if (h) *h = 0;
        char* eq = strchr(line, '='); if (!eq) continue;
        *eq = 0; char* k = Trim(line); char* v = Trim(eq + 1);
        if (!*k) continue;
        if (!strcmp(k, "addr")) snprintf(g_cfg.addr, sizeof g_cfg.addr, "%s", v);
        else if (!strcmp(k, "channel")) g_cfg.channel = atoi(v);
        else if (!strcmp(k, "cat_link")) snprintf(g_cfg.cat_link, sizeof g_cfg.cat_link, "%s", v);
        else if (!strcmp(k, "page_seconds")) g_cfg.page_seconds = atoi(v);
        else if (!strcmp(k, "buffer_seconds")) g_cfg.buffer_seconds = atof(v);
        else if (!strcmp(k, "target_ms")) g_cfg.target_ms = atof(v);
        else if (!strcmp(k, "stall_seconds")) g_cfg.stall_seconds = atoi(v);
        else if (!strcmp(k, "long_down_minutes")) g_cfg.long_down_minutes = atoi(v);
        else fprintf(stderr, "config: unknown key \"%s\" ignored\n", k);
    }
    fclose(f);
    if (g_cfg.buffer_seconds < 1) g_cfg.buffer_seconds = 1;
    if (g_cfg.target_ms < 20) g_cfg.target_ms = 20;
    if (g_cfg.target_ms > g_cfg.buffer_seconds * 500) g_cfg.target_ms = g_cfg.buffer_seconds * 500;
    return true;
}

// ---------- supervisor (S-1, S-3, S-5) and status file (X-4) ----------

static double g_downSince = 0;      // set at link-down, cleared at recovered
#define L4_LONG_DOWN_HINT "check that the radio is on and in range; if it is, this is a bug: open an issue (README, Report). Meanwhile turn Mac Bluetooth off and on; if the Link500 still doesn't connect, Forget and re-pair, and say in the issue which one worked (needing to re-pair is a bug too)"
static bool g_longDown = false, g_wasLink = false, g_wasCat = false, g_wasAudio = false;
static double g_started;
static int g_lockFd = -1;

static void JsonStr(FILE* f, const char* s) {
    fputc('"', f);
    for (; *s; s++) { if (*s == '"' || *s == '\\') fputc('\\', f); if ((unsigned char)*s >= 32) fputc(*s, f); }
    fputc('"', f);
}

static void WriteStatus(const L4BtStatus* bt, const L4AudioStatus* au, double now) {
    char tmp[1100]; snprintf(tmp, sizeof tmp, "%s.tmp", g_cfg.status_path);
    FILE* f = fopen(tmp, "w"); if (!f) return;
    time_t t = time(NULL);
    fprintf(f, "{\n  \"pid\": %d,\n  \"updated\": %ld,\n  \"uptime_s\": %.0f,\n", getpid(), (long)t, now - g_started);
    fprintf(f, "  \"device\": "); JsonStr(f, g_cfg.addr); fprintf(f, ",\n  \"name\": "); JsonStr(f, bt->name);
    fprintf(f, ",\n  \"link\": \"%s\",\n  \"link_down_s\": %.0f,\n", bt->link_up ? "up" : "down", bt->link_up ? 0.0 : now - bt->link_down_since);
    fprintf(f, "  \"cat\": \"%s\",\n  \"cat_port\": ", bt->cat_open ? "open" : "closed"); JsonStr(f, g_cfg.cat_link);
    fprintf(f, ",\n  \"cat_opens\": %lu,\n  \"cat_tx_bytes\": %lu,\n  \"cat_rx_bytes\": %lu,\n  \"cat_dropped_bytes\": %lu,\n  \"pages\": %lu,\n  \"connects\": %lu,\n  \"disconnects\": %lu,\n",
            bt->opens, bt->tx_bytes, bt->rx_bytes, bt->dropped, bt->pages, bt->connects, bt->disconnects);
    fprintf(f, "  \"audio_in\": \"%s\",\n  \"level_rms_db\": %.1f,\n  \"level_peak_db\": %.1f,\n", au->in_alive ? "yes" : "no", au->in_rms_db, au->in_peak_db);
    const L4ChainStatus* cs[2] = { &au->rx, &au->tx }; const char* nm[2] = { "rx", "tx" };
    for (int i = 0; i < 2; i++) {
        fprintf(f, "  \"%s\": { \"state\": ", nm[i]); JsonStr(f, cs[i]->state);
        fprintf(f, ", \"rate\": %.0f, \"depth_ms\": %.0f, \"max_depth_ms\": %.0f, \"ratio\": %.6f, \"gaps\": %lu, \"gap_frames\": %lu, \"overflows\": %lu },\n",
                cs[i]->rate, cs[i]->depth_ms, cs[i]->max_depth_ms, cs[i]->ratio, cs[i]->gaps, cs[i]->gap_frames, cs[i]->overflows);
    }
    fprintf(f, "  \"link_down_long\": %s,\n  \"last_event\": ", g_longDown ? "true" : "false"); JsonStr(f, l4_last_event());
    fprintf(f, "\n}\n");
    fclose(f);
    rename(tmp, g_cfg.status_path);
}

static void Supervise(void) {
    double now = l4_now();
    l4_audio_tick(now);
    L4BtStatus bt; l4_bt_status(&bt);
    L4AudioStatus au; l4_audio_status(&au);
    if (g_wasLink && !bt.link_up && g_downSince == 0) g_downSince = now;
    if (!bt.link_up && g_downSince == 0 && now - g_started > 5) g_downSince = now;   // down from the start
    if (g_downSince > 0 && bt.link_up && bt.cat_open && au.in_alive) {
        l4_event("recovered", "link, CAT and audio back %.1f s after the link went down", now - g_downSince);
        g_downSince = 0;
        if (g_longDown) { g_longDown = false; }
    }
    if (g_downSince > 0 && !bt.link_up && !g_longDown && now - g_downSince >= g_cfg.long_down_minutes * 60.0) {
        g_longDown = true;
        l4_event("link-down-long", "link down %d min, still paging: " L4_LONG_DOWN_HINT, g_cfg.long_down_minutes);
    }
    g_wasLink = bt.link_up; g_wasCat = bt.cat_open; g_wasAudio = au.in_alive;
    WriteStatus(&bt, &au, now);
}

static void Shutdown(int sig) {
    l4_log("main", "stopping (signal %d)", sig);
    l4_audio_stop();
    l4_bt_stop();
    unlink(g_cfg.status_path);
    l4_log("main", "stopped; the hold and the bridge are released");
    exit(0);
}

static int Run(void) {
    mkdir(g_cfg.dir, 0755);
    l4_log_open(g_cfg.log_path);
    char lockPath[1100]; snprintf(lockPath, sizeof lockPath, "%s/run.lock", g_cfg.dir);
    g_lockFd = open(lockPath, O_CREAT | O_RDWR, 0644);
    if (g_lockFd < 0 || flock(g_lockFd, LOCK_EX | LOCK_NB) != 0) {
        fprintf(stderr, "LINK4MAC is already running\n"); return 1;
    }
    if (!g_cfg.addr[0]) { l4_log("main", "no device in %s/config (addr = ...); run link4mac install", g_cfg.dir); return 78; }
    char why[256] = "";
    if (!l4_bt_check_device(g_cfg.addr, why, sizeof why)) {               // L-1 startup check
        l4_log("main", "refusing to run: %s is not a usable LiNK500 (%s)", g_cfg.addr, why);
        return 78;
    }
    g_started = l4_now();
    l4_log("main", "LINK4MAC starting for %s; paging %s, buffer %.1f s", g_cfg.addr,
           g_cfg.page_seconds > 0 ? "on" : "off", g_cfg.buffer_seconds);
    signal(SIGPIPE, SIG_IGN);
    int sigs[] = { SIGTERM, SIGINT, SIGHUP };
    for (int i = 0; i < 3; i++) {
        signal(sigs[i], SIG_IGN);
        dispatch_source_t s = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, (uintptr_t)sigs[i], 0, dispatch_get_main_queue());
        int sg = sigs[i];
        dispatch_source_set_event_handler(s, ^{ Shutdown(sg); });
        dispatch_resume(s);
    }
    if (!l4_bt_start()) { l4_log("main", "could not create the CAT port"); return 1; }
    l4_audio_start();
    dispatch_source_t tm = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_timer(tm, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC, NSEC_PER_SEC / 10);
    dispatch_source_set_event_handler(tm, ^{ Supervise(); });
    dispatch_resume(tm);
    CFRunLoopRun();
    return 0;
}

// ---------- status (X-1) ----------

static bool JsonGet(const char* js, const char* key, char* out, size_t len) {
    char pat[80]; snprintf(pat, sizeof pat, "\"%s\": ", key);
    const char* p = strstr(js, pat); if (!p) return false;
    p += strlen(pat);
    size_t i = 0;
    if (*p == '"') { p++; while (*p && *p != '"' && i + 1 < len) { if (*p == '\\' && p[1]) p++; out[i++] = *p++; } }
    else if (*p == '{') { while (*p && *p != '}' && i + 1 < len) out[i++] = *p++; if (*p == '}' && i + 1 < len) out[i++] = '}'; }
    else while (*p && *p != ',' && *p != '\n' && *p != ' ' && *p != '}' && i + 1 < len) out[i++] = *p++;
    out[i] = 0; return true;
}

static int Status(void) {
    FILE* f = fopen(g_cfg.status_path, "r");
    if (!f) { printf("LINK4MAC is not running\n"); return 3; }
    char js[8192]; size_t n = fread(js, 1, sizeof js - 1, f); js[n] = 0; fclose(f);
    char pid[16] = "", upd[32] = "";
    JsonGet(js, "pid", pid, sizeof pid); JsonGet(js, "updated", upd, sizeof upd);
    if (!pid[0] || kill(atoi(pid), 0) != 0 || time(NULL) - atol(upd) > 5) { printf("LINK4MAC is not running (stale status file)\n"); return 3; }
    char v[512], a[512], b[512];
    JsonGet(js, "device", a, sizeof a); JsonGet(js, "name", b, sizeof b);
    printf("device     %s %s (pid %s)\n", a, b, pid);
    JsonGet(js, "link", a, sizeof a); JsonGet(js, "link_down_s", b, sizeof b);
    if (!strcmp(a, "down")) printf("link       down for %s s", b); else printf("link       up");
    JsonGet(js, "connects", v, sizeof v); printf("  (connects %s", v);
    JsonGet(js, "disconnects", v, sizeof v); printf(", disconnects %s", v);
    JsonGet(js, "pages", v, sizeof v); printf(", pages %s)\n", v);
    JsonGet(js, "cat", a, sizeof a); JsonGet(js, "cat_port", b, sizeof b);
    printf("cat        %s  port %s", a, b);
    JsonGet(js, "cat_opens", v, sizeof v); printf("  (opens %s", v);
    JsonGet(js, "cat_dropped_bytes", v, sizeof v); printf(", dropped %s B)\n", v);
    JsonGet(js, "audio_in", a, sizeof a); JsonGet(js, "level_rms_db", b, sizeof b);
    printf("audio-in   %s  level %s dBFS", a, b);
    JsonGet(js, "level_peak_db", v, sizeof v); printf(" (peak %s)\n", v);
    const char* nm[2] = { "rx", "tx" }; const char* dn[2] = { "LINK4MACrx", "LINK4MACtx" };
    for (int i = 0; i < 2; i++) {
        char obj[1024]; JsonGet(js, nm[i], obj, sizeof obj);
        char st[128] = "", rt[32] = "", dp[32] = "", mx[32] = "", ra[32] = "", gp[32] = "", ov[32] = "";
        JsonGet(obj, "state", st, sizeof st); JsonGet(obj, "rate", rt, sizeof rt); JsonGet(obj, "depth_ms", dp, sizeof dp);
        JsonGet(obj, "max_depth_ms", mx, sizeof mx); JsonGet(obj, "ratio", ra, sizeof ra); JsonGet(obj, "gaps", gp, sizeof gp); JsonGet(obj, "overflows", ov, sizeof ov);
        printf("%-11s%s  %s Hz  buffer %s ms (max %s)  ratio %s  gaps %s  overflows %s\n", dn[i], st, rt, dp, mx, ra, gp, ov);
    }
    JsonGet(js, "link_down_long", v, sizeof v);
    if (!strcmp(v, "true")) printf("LINK DOWN LONG: " L4_LONG_DOWN_HINT "\n");
    JsonGet(js, "last_event", v, sizeof v); printf("last       %s\n", v);
    return 0;
}

int main(int argc, char** argv) {
    Defaults();
    LoadConfig();
    const char* cmd = argc > 1 ? argv[1] : "";
    if (!strcmp(cmd, "run")) return Run();
    if (!strcmp(cmd, "worker")) return l4_worker_main();
    if (!strcmp(cmd, "status")) return Status();
    if (!strcmp(cmd, "list")) return l4_bt_list() > 0 ? 0 : 1;
    if (!strcmp(cmd, "check") && argc > 2) {
        char why[256] = "";
        if (l4_bt_check_device(argv[2], why, sizeof why)) { printf("%s is a usable LiNK500\n", argv[2]); return 0; }
        printf("%s: %s\n", argv[2], why); return 1;
    }
    if (!strcmp(cmd, "probe")) {
        if (!g_cfg.addr[0]) { fprintf(stderr, "no device configured\n"); return 78; }
        char why[256] = "";
        if (!l4_bt_check_device(g_cfg.addr, why, sizeof why)) { fprintf(stderr, "%s: %s\n", g_cfg.addr, why); return 78; }
        char lockPath[1100]; snprintf(lockPath, sizeof lockPath, "%s/run.lock", g_cfg.dir);
        int fd = open(lockPath, O_RDWR);
        if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) != 0) { fprintf(stderr, "LINK4MAC is running; stop it first (link4mac stop)\n"); return 1; }
        l4_bt_probe();
        return 1;
    }
    fprintf(stderr, "usage: LINK4MAC run | status | probe | list | check ADDR\n");
    return 2;
}
