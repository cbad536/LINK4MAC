// LINK4MAC program: shared declarations. See SPEC.md.
#ifndef L4_H
#define L4_H

#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>

// ---- configuration (X-2) ----
typedef struct {
    char   addr[32];          // Link500 BD_ADDR, e.g. DC:0D:30:00:21:68
    int    page_seconds;      // C-8: 0 = off, default 15
    int    channel;           // C-2: RFCOMM channel if SDP has none, default 1
    char   cat_link[1024];    // C-3: pty symlink path
    char   dir[1024];         // ~/Library/Application Support/LINK4MAC
    char   log_path[1024];
    char   status_path[1024];
    double buffer_seconds;    // R-4 capacity, default 5
    double target_ms;         // R-4 working depth, default 150
    int    stall_seconds;     // A-5, default 10
    int    needs_user_minutes;// S-5, default 5
} L4Config;

extern L4Config g_cfg;

// ---- log and events (X-3, S-3) ----
void l4_log_open(const char* path);
void l4_log(const char* part, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void l4_event(const char* name, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
const char* l4_last_event(void);

// ---- Bluetooth and CAT (bt.m) ----
typedef struct {
    bool     link_up;          // baseband connected
    bool     cat_open;         // RFCOMM channel open
    unsigned long opens, tx_bytes, rx_bytes, dropped, pages, connects, disconnects;
    double   link_down_since;  // seconds (monotonic), 0 when up
    char     name[128];
} L4BtStatus;

// L-1 check. Returns true if addr is a paired LiNK500 with SerialPort and Handsfree; else fills why.
bool l4_bt_check_device(const char* addr, char* why, int whylen);
// Prints the paired devices that pass L-1, one "ADDR NAME" per line. Returns how many.
int  l4_bt_list(void);
// Starts the CAT bridge (pty + RFCOMM, paging per config). Runs on the main run loop.
bool l4_bt_start(void);
void l4_bt_stop(void);       // closes RFCOMM and removes the pty link (A-7)
void l4_bt_status(L4BtStatus* out);
// One-shot CAT probe: open RFCOMM, send FA;, print the reply. Exits the process.
void l4_bt_probe(void);

// ---- audio (audio.c) ----
typedef struct {
    bool   running;
    char   state[64];          // "running", "no LiNK500MP output", "driver missing", ...
    double rate;               // client-side rate (LINK4MACrx / LINK4MACtx nominal rate)
    double depth_ms, max_depth_ms, ratio;
    unsigned long gaps, gap_frames, overflows;
} L4ChainStatus;

typedef struct {
    bool   in_alive;           // LiNK500MP input delivering samples
    float  in_rms_db, in_peak_db;
    L4ChainStatus rx, tx;
} L4AudioStatus;

void l4_audio_start(void);
void l4_audio_tick(double now);  // once a second on the main thread
void l4_audio_stop(void);        // releases the hold, the TX output and the feed/tap (A-7)
void l4_audio_status(L4AudioStatus* out);

double l4_now(void);             // monotonic seconds

uint32_t l4_device_for_uid(const char* uid);   // AudioDeviceID, 0 if absent
double   l4_nominal_rate(uint32_t dev);

// ---- audio worker (worker.c): the only process that opens LINK4MACrx-feed and LINK4MACtx-tap ----
int l4_worker_main(void);

#endif
