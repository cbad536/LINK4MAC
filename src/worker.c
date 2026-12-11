// Audio worker (see shm.h): the only process that opens LINK4MACrx-feed and LINK4MACtx-tap.
// Started by LINK4MAC as "LINK4MAC worker"; exits when either device's rate changes, when a device goes
// away, when LINK4MAC goes away, or on SIGTERM. LINK4MAC then starts a new one.

#include "l4.h"
#include "shm.h"
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>

#define W_MAX_FRAMES 8192

L4Shm* l4_shm_map(const char* path, int create) {
    int fd = open(path, create ? (O_RDWR | O_CREAT) : O_RDWR, 0600);
    if (fd < 0) return NULL;
    if (create && ftruncate(fd, (off_t)sizeof(L4Shm)) != 0) { close(fd); return NULL; }
    void* p = mmap(NULL, sizeof(L4Shm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return NULL;
    L4Shm* s = p;
    if (create) { s->magic = L4_SHM_MAGIC; s->version = L4_SHM_VERSION; }
    else if (s->magic != L4_SHM_MAGIC || s->version != L4_SHM_VERSION) { munmap(p, sizeof(L4Shm)); return NULL; }
    return s;
}

static L4Shm* S;
static float gMono[W_MAX_FRAMES], gStereo[W_MAX_FRAMES * 2];
static AudioUnit gFeedAU, gTapAU;
static volatile sig_atomic_t gQuit = 0;
static bool gPlayedA = false;

static OSStatus FeedRender(void* ref, AudioUnitRenderActionFlags* fl, const AudioTimeStamp* ts, UInt32 bus, UInt32 n, AudioBufferList* io) {
    (void)ref; (void)fl; (void)ts; (void)bus;
    float* dst = io->mBuffers[0].mData; UInt32 ch = io->mBuffers[0].mNumberChannels;
    if (n > W_MAX_FRAMES) { memset(dst, 0, io->mBuffers[0].mDataByteSize); return noErr; }
    uint32_t got = 0;
    if (atomic_load(&S->primingA)) {
        if (l4_ring_depth(&S->a) >= S->targetFramesA) atomic_store(&S->primingA, 0);
    }
    if (!atomic_load(&S->primingA)) {
        got = l4_ring_pull(&S->a, S->dataA, gMono, n);
        if (got == n) gPlayedA = true;
        else {                                   // underrun: zeros for exactly the missing time, then re-prime
            if (gPlayedA) atomic_fetch_add(&S->gapsA, 1);
            gPlayedA = false;
            atomic_store(&S->primingA, 1);
        }
    }
    if (got < n) { memset(gMono + got, 0, (n - got) * sizeof(float)); atomic_fetch_add(&S->gapFramesA, n - got); }
    for (UInt32 i = 0; i < n; i++) for (UInt32 k = 0; k < ch; k++) dst[i * ch + k] = gMono[i];
    return noErr;
}

static OSStatus TapInput(void* ref, AudioUnitRenderActionFlags* fl, const AudioTimeStamp* ts, UInt32 bus, UInt32 n, AudioBufferList* io) {
    (void)ref; (void)io;
    if (n > W_MAX_FRAMES) return noErr;
    AudioBufferList bl; bl.mNumberBuffers = 1;
    bl.mBuffers[0].mNumberChannels = 2; bl.mBuffers[0].mDataByteSize = n * 8; bl.mBuffers[0].mData = gStereo;
    if (AudioUnitRender(gTapAU, fl, ts, bus, n, &bl) != noErr) return noErr;
    for (UInt32 i = 0; i < n; i++) gMono[i] = 0.5f * (gStereo[2 * i] + gStereo[2 * i + 1]);
    uint32_t lost = l4_ring_push(&S->b, S->dataB, gMono, n);
    if (lost) atomic_fetch_add(&S->overflowB, lost);
    return noErr;
}

static void Fmt(AudioStreamBasicDescription* f, double rate) {
    memset(f, 0, sizeof *f);
    f->mSampleRate = rate; f->mFormatID = kAudioFormatLinearPCM; f->mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    f->mChannelsPerFrame = 2; f->mBitsPerChannel = 32; f->mBytesPerFrame = f->mBytesPerPacket = 8; f->mFramesPerPacket = 1;
}

static AudioUnit OpenHAL(AudioDeviceID dev, bool input, double rate, AURenderCallback cb) {
    AudioComponentDescription cd = { kAudioUnitType_Output, kAudioUnitSubType_HALOutput, kAudioUnitManufacturer_Apple, 0, 0 };
    AudioUnit u = NULL;
    if (AudioComponentInstanceNew(AudioComponentFindNext(NULL, &cd), &u) || !u) return NULL;
    UInt32 one = 1, zero = 0, maxf = W_MAX_FRAMES; OSStatus e = 0;
    AudioStreamBasicDescription f; Fmt(&f, rate);
    if (input) {
        e |= AudioUnitSetProperty(u, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, &one, sizeof one);
        e |= AudioUnitSetProperty(u, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0, &zero, sizeof zero);
    }
    e |= AudioUnitSetProperty(u, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &dev, sizeof dev);
    e |= AudioUnitSetProperty(u, kAudioUnitProperty_StreamFormat, input ? kAudioUnitScope_Output : kAudioUnitScope_Input, input ? 1 : 0, &f, sizeof f);
    AudioUnitSetProperty(u, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, &maxf, sizeof maxf);
    AURenderCallbackStruct rc = { cb, NULL };
    e |= AudioUnitSetProperty(u, input ? kAudioOutputUnitProperty_SetInputCallback : kAudioUnitProperty_SetRenderCallback,
                              input ? kAudioUnitScope_Global : kAudioUnitScope_Input, 0, &rc, sizeof rc);
    if (!e) e = AudioUnitInitialize(u);
    if (!e) e = AudioOutputUnitStart(u);
    if (e) { l4_log("wrk", "open %s failed (%d)", input ? "LINK4MACtx-tap" : "LINK4MACrx-feed", (int)e); AudioComponentInstanceDispose(u); return NULL; }
    return u;
}

static void Close(AudioUnit* u) { if (*u) { AudioOutputUnitStop(*u); AudioUnitUninitialize(*u); AudioComponentInstanceDispose(*u); *u = NULL; } }
static void OnTerm(int sig) { (void)sig; gQuit = 1; }

int l4_worker_main(void) {
    char path[1100]; snprintf(path, sizeof path, "%s/audio.shm", g_cfg.dir);
    l4_log_open(g_cfg.log_path);
    S = l4_shm_map(path, 0);
    if (!S) { l4_log("wrk", "cannot map %s", path); return 1; }
    signal(SIGTERM, OnTerm); signal(SIGINT, OnTerm); signal(SIGHUP, OnTerm);
    pid_t parent = getppid();
    AudioDeviceID feed = l4_device_for_uid("LINK4MACrx-feed"), tap = l4_device_for_uid("LINK4MACtx-tap");
    double feedRate = feed ? l4_nominal_rate(feed) : 0, tapRate = tap ? l4_nominal_rate(tap) : 0;
    if (!feed || !tap || feedRate <= 0 || tapRate <= 0) { l4_log("wrk", "LINK4MAC driver devices not found"); return 1; }
    atomic_store(&S->workerPid, (uint32_t)getpid());
    gFeedAU = OpenHAL(feed, false, feedRate, FeedRender);
    gTapAU = OpenHAL(tap, true, tapRate, TapInput);
    if (!gFeedAU || !gTapAU) { Close(&gFeedAU); Close(&gTapAU); atomic_store(&S->workerPid, 0); return 1; }
    atomic_store(&S->feedRate, (uint32_t)feedRate);
    atomic_store(&S->tapRate, (uint32_t)tapRate);
    l4_log("wrk", "worker %d: LINK4MACrx %.0f Hz, LINK4MACtx %.0f Hz", getpid(), feedRate, tapRate);
    const char* why = "stopped";
    while (!gQuit) {
        usleep(250000);
        atomic_fetch_add(&S->workerBeats, 1);
        if (getppid() != parent) { why = "LINK4MAC went away"; break; }
        AudioDeviceID f2 = l4_device_for_uid("LINK4MACrx-feed"), t2 = l4_device_for_uid("LINK4MACtx-tap");
        if (f2 != feed || t2 != tap) { why = "driver devices changed"; break; }
        if (l4_nominal_rate(feed) != feedRate) { why = "LINK4MACrx rate changed"; break; }
        if (l4_nominal_rate(tap) != tapRate) { why = "LINK4MACtx rate changed"; break; }
    }
    atomic_store(&S->feedRate, 0); atomic_store(&S->tapRate, 0);
    Close(&gFeedAU); Close(&gTapAU);
    atomic_store(&S->workerPid, 0);
    l4_log("wrk", "worker %d exiting: %s", getpid(), why);
    return 0;
}
