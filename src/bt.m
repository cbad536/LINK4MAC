// Bluetooth and CAT (SPEC.md C-, L-1, S-2, S-6). The one Objective-C part of LINK4MAC (D-7):
// IOBluetooth has no C interface. Ported from link500-rfcomm-bridge.m.
//
// LINK4MAC talks only to the configured LiNK500 (L-1): it never scans, and never pages, connects,
// queries or disconnects any other device. It never closes the baseband link (C-7).

#import <Foundation/Foundation.h>
#import <IOBluetooth/IOBluetooth.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <util.h>
#include <termios.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include "l4.h"

static NSString* Printable(const uint8_t* p, size_t n) {
    NSMutableString* s = [NSMutableString string];
    for (size_t i = 0; i < n && i < 64; i++) { if (p[i] >= 32 && p[i] < 127) [s appendFormat:@"%c", p[i]]; else [s appendFormat:@"\\x%02X", p[i]]; }
    return s;
}

static BOOL NameIsLink500(NSString* name) {
    return name && [name.lowercaseString hasPrefix:@"link500"];
}

static BOOL DevicePassesL1(IOBluetoothDevice* d, NSMutableString* why) {
    if (!d) { [why setString:@"no such device"]; return NO; }
    if (![d isPaired]) { [why setString:@"not paired"]; return NO; }
    NSString* n = d.name ?: d.nameOrAddress;
    if (!NameIsLink500(n)) { [why setString:[NSString stringWithFormat:@"name \"%@\" is not a LiNK500", n]]; return NO; }
    if (![d getServiceRecordForUUID:[IOBluetoothSDPUUID uuid16:kBluetoothSDPUUID16ServiceClassSerialPort]]) { [why setString:@"no SerialPort in its SDP record"]; return NO; }
    if (![d getServiceRecordForUUID:[IOBluetoothSDPUUID uuid16:kBluetoothSDPUUID16ServiceClassHandsFree]]) { [why setString:@"no Handsfree in its SDP record"]; return NO; }
    return YES;
}

bool l4_bt_check_device(const char* addr, char* why, int whylen) {
    @autoreleasepool {
        NSMutableString* w = [NSMutableString string];
        IOBluetoothDevice* d = [IOBluetoothDevice deviceWithAddressString:@(addr)];
        BOOL ok = DevicePassesL1(d, w);
        if (!ok && why) snprintf(why, (size_t)whylen, "%s", w.UTF8String);
        return ok;
    }
}

int l4_bt_list(void) {
    @autoreleasepool {
        int n = 0;
        for (IOBluetoothDevice* d in [IOBluetoothDevice pairedDevices]) {     // already-paired only; no scan
            NSMutableString* w = [NSMutableString string];
            if (!DevicePassesL1(d, w)) continue;
            NSString* a = [d.addressString.uppercaseString stringByReplacingOccurrencesOfString:@"-" withString:@":"];
            printf("%s %s\n", a.UTF8String, (d.name ?: @"").UTF8String);
            n++;
        }
        return n;
    }
}

@interface L4Bridge : NSObject <IOBluetoothRFCOMMChannelDelegate>
@property (strong) IOBluetoothDevice* dev;
@property (strong) IOBluetoothRFCOMMChannel* chan;
@property (strong) IOBluetoothUserNotification* discNote;
@property (strong) NSDate *openStarted, *lastPage;
@property (assign) BOOL opening, isOpen, linkUp, probe, waitLogged;
@property (assign) int master, slave;
@property (strong) dispatch_source_t rd;
@property (strong) NSMutableData* probeReply;
@property (strong) NSMutableArray* stale;   // channels we let go of, held 10 s after abandon: (C-4)
@property (assign) BOOL dropLogged; @property (assign) unsigned long dropAtClose;
@property (assign) unsigned long opens, txBytes, rxBytes, dropped, pages, connects, disconnects;
@property (assign) double linkUpAt;
@property (assign) double linkDownSince;
@property (assign) IOPMAssertionID sleepAssertion;
@end

static L4Bridge* g_bridge;

@implementation L4Bridge

- (BluetoothRFCOMMChannelID)channelID {
    IOBluetoothSDPServiceRecord* r = [self.dev getServiceRecordForUUID:[IOBluetoothSDPUUID uuid16:kBluetoothSDPUUID16ServiceClassSerialPort]];
    BluetoothRFCOMMChannelID c = 0;
    if (r && [r getRFCOMMChannelID:&c] == kIOReturnSuccess && c > 0) return c;
    return (BluetoothRFCOMMChannelID)(g_cfg.channel > 0 ? g_cfg.channel : 1);
}

- (BOOL)setupPty {
    char name[128]; int m, s;
    if (openpty(&m, &s, name, NULL, NULL) != 0) { l4_log("cat", "openpty failed: %s", strerror(errno)); return NO; }
    struct termios t; tcgetattr(s, &t); cfmakeraw(&t); cfsetspeed(&t, B9600); tcsetattr(s, TCSANOW, &t);
    fcntl(m, F_SETFL, fcntl(m, F_GETFL) | O_NONBLOCK);
    self.master = m; self.slave = s;   // keep the slave open so the master never sees EIO between clients
    unlink(g_cfg.cat_link);
    if (symlink(name, g_cfg.cat_link) != 0) { l4_log("cat", "symlink %s -> %s failed: %s", g_cfg.cat_link, name, strerror(errno)); return NO; }
    l4_log("cat", "pty %s, CAT port %s", name, g_cfg.cat_link);
    self.rd = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)m, 0, dispatch_get_main_queue());
    __weak L4Bridge* w = self;
    dispatch_source_set_event_handler(self.rd, ^{ [w ptyReadable]; });
    dispatch_resume(self.rd);
    return YES;
}

- (void)ptyReadable {
    uint8_t buf[1024];
    ssize_t n = read(self.master, buf, sizeof buf);
    if (n <= 0) return;
    if (!self.isOpen || !self.chan) {          // C-5: drop and count, never invent replies
        self.dropped += (unsigned long)n;
        if (!self.dropLogged) {
            l4_log("cat", "channel not open: dropping bytes from the client until it reopens (first: %s)", Printable(buf, (size_t)n).UTF8String);
            self.dropLogged = YES; self.dropAtClose = self.dropped - (unsigned long)n;
        }
        return;
    }
    BluetoothRFCOMMMTU mtu = [self.chan getMTU]; if (mtu == 0) mtu = 127;
    for (ssize_t off = 0; off < n; ) {
        UInt16 len = (UInt16)MIN((ssize_t)mtu, n - off);
        IOReturn r = [self.chan writeSync:buf + off length:len];
        if (r != kIOReturnSuccess) { l4_log("cat", "RFCOMM write failed 0x%X", r); break; }
        off += len; self.txBytes += len;
    }
}

- (void)setLink:(BOOL)up {
    if (up == self.linkUp) return;
    self.linkUp = up;
    if (up) {
        double down = self.linkDownSince > 0 ? l4_now() - self.linkDownSince : 0;
        self.linkDownSince = 0;
        l4_event("link-up", down > 0 ? "after %.1f s down" : NULL, down);
        if (!self.sleepAssertion) IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleSystemSleep, kIOPMAssertionLevelOn,
                                                              CFSTR("LINK4MAC: Link500 link up"), &_sleepAssertion);   // S-6
    } else {
        self.linkDownSince = l4_now();
        l4_event("link-down", NULL);
        if (self.sleepAssertion) { IOPMAssertionRelease(self.sleepAssertion); self.sleepAssertion = 0; }
    }
}

// Drop a channel we no longer want: no more callbacks to us, closed, and released 10 s later
// (outside any IOBluetooth callback that may still be running for it).
- (void)abandon:(IOBluetoothRFCOMMChannel*)c {
    if (!c) return;
    [c setDelegate:nil];
    [c closeChannel];
    [self.stale addObject:c];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ [self.stale removeObject:c]; });
}

- (void)tick {
    BOOL connected = [self.dev isConnected];
    [self setLink:connected];
    if (self.isOpen) return;
    if (self.opening) {
        if ([[NSDate date] timeIntervalSinceDate:self.openStarted] > 30) {
            l4_log("cat", "RFCOMM open timed out after 30 s; will retry");
            // Give the open up for good (C-4): detach as its delegate first, so no late callback reaches us
            // (releasing it with the delegate still set crashed LINK4MAC after an 80 s outage), then close it.
            // Keeping every abandoned open alive leaked a /dev/null descriptor per kept open at each later
            // ACL connect; after a night of paging LINK4MAC ran out of descriptors. Hold it briefly only.
            [self abandon:self.chan];
            self.chan = nil; self.opening = NO;
        }
        return;
    }
    if (!connected) {
        if (g_cfg.page_seconds <= 0 && !self.probe) {     // C-8 off: no RFCOMM open while down (an open pages too)
            if (!self.waitLogged) { l4_log("link", "link down; waiting for the Link500 to connect (paging off)"); self.waitLogged = YES; }
            return;
        }
        int every = g_cfg.page_seconds > 0 ? g_cfg.page_seconds : 15;
        if (self.lastPage && [[NSDate date] timeIntervalSinceDate:self.lastPage] < every) return;
        self.lastPage = [NSDate date]; self.pages++;
        l4_log("link", "link down; paging %s (page #%lu)", g_cfg.addr, self.pages);
    }
    self.waitLogged = NO;
    BluetoothRFCOMMChannelID cid = [self channelID];
    IOBluetoothRFCOMMChannel* c = nil;
    self.opening = YES; self.openStarted = [NSDate date];
    IOReturn r = [self.dev openRFCOMMChannelAsync:&c withChannelID:cid delegate:self];
    if (r != kIOReturnSuccess) { l4_log("cat", "RFCOMM open (channel %d) failed 0x%X", cid, r); self.opening = NO; self.chan = nil; return; }
    self.chan = c;
    l4_log("cat", "opening RFCOMM channel %d", cid);
}

- (void)rfcommChannelOpenComplete:(IOBluetoothRFCOMMChannel*)c status:(IOReturn)err {
    if (c != self.chan) {                    // an answer for a channel we've let go of (abandon: detaches, so rare)
        [self abandon:c];
        return;
    }
    if (self.isOpen) return;                 // IOBluetooth may report one open more than once (C-11)
    self.opening = NO;
    if (err != kIOReturnSuccess) {
        l4_log("cat", "RFCOMM open failed 0x%X after %.2f s", err, [[NSDate date] timeIntervalSinceDate:self.openStarted]);
        self.chan = nil;
        if (self.probe) { printf("probe: RFCOMM open failed 0x%X\n", err); exit(1); }
        return;
    }
    self.chan = c; self.isOpen = YES; self.opens++;
    if (self.dropLogged) { l4_log("cat", "dropped %lu bytes from the client while CAT was closed", self.dropped - self.dropAtClose); self.dropLogged = NO; }
    l4_event("cat-open", "channel %d in %.2f s, MTU %d (open #%lu)", [c getChannelID],
             [[NSDate date] timeIntervalSinceDate:self.openStarted], [c getMTU], self.opens);
    if (self.probe) {
        self.probeReply = [NSMutableData data];
        [c writeSync:(void*)"FA;" length:3];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            printf("probe: sent FA; reply %s\n", self.probeReply.length ? Printable(self.probeReply.bytes, self.probeReply.length).UTF8String : "(none)");
            [self.chan setDelegate:nil]; [self.chan closeChannel];
            exit(self.probeReply.length ? 0 : 1);
        });
    }
}

- (void)rfcommChannelData:(IOBluetoothRFCOMMChannel*)c data:(void*)p length:(size_t)n {
    self.rxBytes += n;
    if (self.probe) { [self.probeReply appendBytes:p length:n]; return; }
    const uint8_t* b = p; size_t off = 0; int spins = 0;
    while (off < n) {
        ssize_t w = write(self.master, b + off, n - off);
        if (w > 0) { off += (size_t)w; continue; }
        if (w < 0 && errno == EAGAIN && ++spins < 50) { usleep(2000); continue; }
        self.dropped += n - off; l4_log("cat", "pty full: dropped %zu bytes from the radio", n - off); break;
    }
}

- (void)rfcommChannelClosed:(IOBluetoothRFCOMMChannel*)c {
    if (c != self.chan) {                    // a stale channel finished; release it later, outside its own callback
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ [self.stale removeObject:c]; });
        return;
    }
    if (!self.isOpen && !self.opening) return;
    l4_event("cat-closed", "tx %lu B, rx %lu B, dropped %lu B; will reopen", self.txBytes, self.rxBytes, self.dropped);
    self.isOpen = NO; self.opening = NO; self.chan = nil;
    if (self.probe) { printf("probe: channel closed\n"); exit(1); }
}

- (void)deviceConnected:(IOBluetoothUserNotification*)n device:(IOBluetoothDevice*)d {
    if (![d.addressString isEqualToString:self.dev.addressString]) return;   // only our LiNK500 (L-1)
    self.connects++; self.linkUpAt = l4_now();
    BOOL paged = self.lastPage && [[NSDate date] timeIntervalSinceDate:self.lastPage] < 10;
    l4_log("link", "ACL connect #%lu (%s; %s)%s", self.connects, [d isIncoming] ? "incoming" : "outgoing",
           paged ? "Mac paged in the last 10 s" : "no recent page", self.connects == 1 && !self.lastPage ? "; may already have been up at start" : "");
    if (!self.discNote) self.discNote = [d registerForDisconnectNotification:self selector:@selector(deviceDisconnected:device:)];
    [self tick];
}

- (void)deviceDisconnected:(IOBluetoothUserNotification*)n device:(IOBluetoothDevice*)d {
    self.disconnects++;
    l4_log("link", "ACL disconnect #%lu after %.1f s up", self.disconnects, self.linkUpAt > 0 ? l4_now() - self.linkUpAt : 0.0);
    [n unregister]; self.discNote = nil;
    [self tick];
}

- (void)shutdown {
    l4_log("cat", "stopping (tx %lu B, rx %lu B, dropped %lu B, opens %lu, pages %lu)", self.txBytes, self.rxBytes, self.dropped, self.opens, self.pages);
    if (self.chan) { [self.chan setDelegate:nil]; [self.chan closeChannel]; self.chan = nil; }
    self.isOpen = NO;
    if (!self.probe) unlink(g_cfg.cat_link);
    if (self.sleepAssertion) { IOPMAssertionRelease(self.sleepAssertion); self.sleepAssertion = 0; }
}
@end

bool l4_bt_start(void) {
    g_bridge = [L4Bridge new];
    g_bridge.stale = [NSMutableArray array];
    g_bridge.dev = [IOBluetoothDevice deviceWithAddressString:@(g_cfg.addr)];
    g_bridge.linkUp = NO;
    g_bridge.linkDownSince = l4_now();
    if (![g_bridge setupPty]) return false;
    [IOBluetoothDevice registerForConnectNotifications:g_bridge selector:@selector(deviceConnected:device:)];
    [NSTimer scheduledTimerWithTimeInterval:0.5 repeats:YES block:^(NSTimer* t) { @autoreleasepool { [g_bridge tick]; } }];
    @autoreleasepool { [g_bridge tick]; }
    return true;
}

void l4_bt_stop(void) { @autoreleasepool { [g_bridge shutdown]; } }

void l4_bt_status(L4BtStatus* o) {
    memset(o, 0, sizeof *o);
    if (!g_bridge) return;
    o->link_up = g_bridge.linkUp; o->cat_open = g_bridge.isOpen;
    o->opens = g_bridge.opens; o->tx_bytes = g_bridge.txBytes; o->rx_bytes = g_bridge.rxBytes;
    o->dropped = g_bridge.dropped; o->pages = g_bridge.pages; o->connects = g_bridge.connects; o->disconnects = g_bridge.disconnects; o->link_down_since = g_bridge.linkDownSince;
    snprintf(o->name, sizeof o->name, "%s", (g_bridge.dev.name ?: @"").UTF8String);
}

void l4_bt_probe(void) {
    g_bridge = [L4Bridge new];
    g_bridge.probe = YES;
    g_bridge.stale = [NSMutableArray array];
    g_bridge.dev = [IOBluetoothDevice deviceWithAddressString:@(g_cfg.addr)];
    [g_bridge tick];
    [NSTimer scheduledTimerWithTimeInterval:0.5 repeats:YES block:^(NSTimer* t) { [g_bridge tick]; }];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 40 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        printf("probe: no RFCOMM open within 40 s\n"); exit(1); });
    [[NSRunLoop mainRunLoop] run];
}
