// Audio chains (SPEC.md A-, R-, T-, D-3, D-4). See shm.h for the worker split.
//
//   RX: LiNK500MP input (16 kHz mono; also the hold) -> local ring -> Varispeed -> ring a -> worker -> LINK4MACrx-feed
//   TX: LINK4MACtx-tap -> worker -> ring b -> Varispeed -> LiNK500MP output (16 kHz mono, kept open)
//
// LINK4MAC opens only the LiNK500MP devices. The worker opens only the hidden LINK4MAC devices, and is
// restarted after every rate change. Drift is corrected only through Varispeed's playback rate, keeping
// rings a and b at the target depth. Received signal is never dropped to manage a buffer; an underrun
// gives zeros for exactly that time, logged as a gap, never repeated or filled-in signal (R-5).

#include "l4.h"
#include "shm.h"
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <signal.h>
#include <spawn.h>
#include <unistd.h>
#include <sys/wait.h>
#include <mach-o/dyld.h>

#define L4_MAX_FRAMES 8192
#define L4_LINK_RATE  16000.0
#define L4_LOCAL_RING 32768u          // rx local ring, 16 kHz frames (2 s)
#define L4_LOCAL_PRIME_MS 40.0        // rx: Varispeed look-ahead before the first render

extern char** environ;

static L4Shm* S;
static char g_shmPath[1100];
static char g_linkIn[64], g_linkOut[64];

// ---------- helpers ----------

AudioDeviceID l4_device_for_uid(const char* uid) {
    CFStringRef u = CFStringCreateWithCString(NULL, uid, kCFStringEncodingUTF8);
    AudioDeviceID d = kAudioObjectUnknown; UInt32 sz = sizeof d;
    AudioObjectPropertyAddress a = { kAudioHardwarePropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, sizeof u, &u, &sz, &d);
    CFRelease(u);
    return d;
}
double l4_nominal_rate(AudioDeviceID d) {
    Float64 r = 0; UInt32 sz = sizeof r;
    AudioObjectPropertyAddress a = { kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    if (AudioObjectGetPropertyData(d, &a, 0, NULL, &sz, &r)) return 0;
    return r;
}
static void Format(AudioStreamBasicDescription* f, double rate, int ch) {
    memset(f, 0, sizeof *f);
    f->mSampleRate = rate; f->mFormatID = kAudioFormatLinearPCM;
    f->mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    f->mChannelsPerFrame = (UInt32)ch; f->mBitsPerChannel = 32;
    f->mBytesPerFrame = f->mBytesPerPacket = (UInt32)(4 * ch); f->mFramesPerPacket = 1;
}
static float Bits2F(uint32_t b) { float f; memcpy(&f, &b, 4); return f; }
static uint32_t F2Bits(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }

static AudioUnit NewVarispeed(double inRate, double outRate, AURenderCallback cb) {
    AudioComponentDescription vd = { kAudioUnitType_FormatConverter, kAudioUnitSubType_Varispeed, kAudioUnitManufacturer_Apple, 0, 0 };
    AudioUnit vs = NULL;
    if (AudioComponentInstanceNew(AudioComponentFindNext(NULL, &vd), &vs) || !vs) return NULL;
    AudioStreamBasicDescription fi, fo; Format(&fi, inRate, 1); Format(&fo, outRate, 1);
    UInt32 maxf = L4_MAX_FRAMES; OSStatus e = 0;
    e |= AudioUnitSetProperty(vs, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &fi, sizeof fi);
    e |= AudioUnitSetProperty(vs, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 0, &fo, sizeof fo);
    AudioUnitSetProperty(vs, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, &maxf, sizeof maxf);
    AURenderCallbackStruct rc = { cb, NULL };
    e |= AudioUnitSetProperty(vs, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &rc, sizeof rc);
    if (!e) e = AudioUnitInitialize(vs);
    if (e) { AudioComponentInstanceDispose(vs); return NULL; }
    AudioUnitSetParameter(vs, kVarispeedParam_PlaybackRate, kAudioUnitScope_Global, 0, 1.0f, 0);
    return vs;
}
static void DisposeAU(AudioUnit* u, bool isOutput) {
    if (!*u) return;
    if (isOutput) AudioOutputUnitStop(*u);
    AudioUnitUninitialize(*u); AudioComponentInstanceDispose(*u); *u = NULL;
}
static AudioUnit NewHAL(void) {
    AudioComponentDescription cd = { kAudioUnitType_Output, kAudioUnitSubType_HALOutput, kAudioUnitManufacturer_Apple, 0, 0 };
    AudioUnit u = NULL; AudioComponentInstanceNew(AudioComponentFindNext(NULL, &cd), &u);
    return u;
}
// Real-time handshake: the callback marks itself busy, then checks enabled; Disable clears enabled and
// waits for busy to drop, so a converter is never swapped under a running render.
static void Disable(_Atomic bool* en, _Atomic int* busy) { atomic_store(en, false); while (atomic_load(busy)) usleep(500); }

// ---------- RX ----------

static struct {
    AudioUnit inAU, vs; AudioDeviceID inDev; double inRate, outRate;
    bool inUp;
    _Atomic bool enabled; _Atomic int busy;
    _Atomic double ratio; double frac, integ, vsTime;
    float local[L4_LOCAL_RING]; _Atomic uint64_t lw, lr; _Atomic bool lprime;
    _Atomic unsigned long inCalls, localUnder;
    float tmpIn[L4_MAX_FRAMES], tmpOut[L4_MAX_FRAMES];
    double sumsq; float peak; uint64_t levelFrames;
    _Atomic uint32_t rmsBits, peakBits;
    unsigned long lastInCalls; double lastInChange; bool stalled;
    double depthMs, maxDepthMs;
} R;

static OSStatus RxVsInput(void* ref, AudioUnitRenderActionFlags* fl, const AudioTimeStamp* ts, UInt32 bus, UInt32 n, AudioBufferList* io) {
    (void)ref; (void)fl; (void)ts; (void)bus;
    float* out = io->mBuffers[0].mData;
    uint64_t rd = atomic_load(&R.lr), w = atomic_load(&R.lw), avail = w - rd;
    if (atomic_load(&R.lprime)) {
        if (avail < (uint64_t)(L4_LOCAL_PRIME_MS / 1000.0 * R.inRate)) { memset(out, 0, n * sizeof(float)); return noErr; }
        atomic_store(&R.lprime, false);
    }
    uint32_t got = avail < n ? (uint32_t)avail : n;
    for (uint32_t i = 0; i < got; i++) out[i] = R.local[(rd + i) % L4_LOCAL_RING];
    atomic_store(&R.lr, rd + got);
    if (got < n) { memset(out + got, 0, (n - got) * sizeof(float)); atomic_fetch_add(&R.localUnder, n - got); atomic_store(&R.lprime, true); }
    return noErr;
}

static OSStatus RxIn(void* ref, AudioUnitRenderActionFlags* fl, const AudioTimeStamp* ts, UInt32 bus, UInt32 n, AudioBufferList* io) {
    (void)ref; (void)io;
    if (n > L4_MAX_FRAMES) return noErr;
    AudioBufferList bl; bl.mNumberBuffers = 1;
    bl.mBuffers[0].mNumberChannels = 1; bl.mBuffers[0].mDataByteSize = n * 4; bl.mBuffers[0].mData = R.tmpIn;
    if (AudioUnitRender(R.inAU, fl, ts, bus, n, &bl) != noErr) return noErr;
    atomic_fetch_add(&R.inCalls, 1);
    for (UInt32 i = 0; i < n; i++) { float v = R.tmpIn[i]; R.sumsq += (double)v * v; if (fabsf(v) > R.peak) R.peak = fabsf(v); }
    R.levelFrames += n;
    if (R.levelFrames >= (uint64_t)R.inRate) {
        atomic_store(&R.rmsBits, F2Bits((float)(10.0 * log10(R.sumsq / (double)R.levelFrames + 1e-20))));
        atomic_store(&R.peakBits, F2Bits(20.0f * log10f(R.peak + 1e-10f)));
        R.sumsq = 0; R.peak = 0; R.levelFrames = 0;
    }
    atomic_store(&R.busy, 1);
    if (!atomic_load(&R.enabled)) { atomic_store(&R.busy, 0); return noErr; }
    uint64_t w = atomic_load(&R.lw);
    for (UInt32 i = 0; i < n; i++) R.local[(w + i) % L4_LOCAL_RING] = R.tmpIn[i];
    atomic_store(&R.lw, w + n);
    // Convert exactly this callback's input: n * outRate / inRate / ratio output frames.
    double want = (double)n * R.outRate / R.inRate / atomic_load(&R.ratio) + R.frac;
    UInt32 outN = (UInt32)want; R.frac = want - outN;
    while (outN > 0) {
        UInt32 k = outN > L4_MAX_FRAMES ? L4_MAX_FRAMES : outN;
        AudioBufferList ob; ob.mNumberBuffers = 1;
        ob.mBuffers[0].mNumberChannels = 1; ob.mBuffers[0].mDataByteSize = k * 4; ob.mBuffers[0].mData = R.tmpOut;
        AudioUnitRenderActionFlags f2 = 0; AudioTimeStamp t2; memset(&t2, 0, sizeof t2);
        t2.mFlags = kAudioTimeStampSampleTimeValid; t2.mSampleTime = R.vsTime;   // must advance, or the AU won't pull
        if (AudioUnitRender(R.vs, &f2, &t2, 0, k, &ob) != noErr) break;
        R.vsTime += k;
        uint32_t lost = l4_ring_push(&S->a, S->dataA, R.tmpOut, k);
        if (lost) atomic_fetch_add(&S->overflowA, lost);
        outN -= k;
    }
    atomic_store(&R.busy, 0);
    return noErr;
}

static bool RxOpenInput(AudioDeviceID dev, double rate) {
    R.inDev = dev; R.inRate = rate;
    R.inAU = NewHAL(); if (!R.inAU) return false;
    UInt32 one = 1, zero = 0, maxf = L4_MAX_FRAMES; OSStatus e = 0;
    e |= AudioUnitSetProperty(R.inAU, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, &one, sizeof one);
    e |= AudioUnitSetProperty(R.inAU, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0, &zero, sizeof zero);
    e |= AudioUnitSetProperty(R.inAU, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &dev, sizeof dev);
    AudioStreamBasicDescription f; Format(&f, rate, 1);
    e |= AudioUnitSetProperty(R.inAU, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 1, &f, sizeof f);
    AudioUnitSetProperty(R.inAU, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, &maxf, sizeof maxf);
    AURenderCallbackStruct cb = { RxIn, NULL };
    e |= AudioUnitSetProperty(R.inAU, kAudioOutputUnitProperty_SetInputCallback, kAudioUnitScope_Global, 0, &cb, sizeof cb);
    if (!e) e = AudioUnitInitialize(R.inAU);
    if (!e) e = AudioOutputUnitStart(R.inAU);
    if (e) { l4_log("audio", "LiNK500MP input: open failed (%d)", (int)e); DisposeAU(&R.inAU, true); return false; }
    R.sumsq = 0; R.peak = 0; R.levelFrames = 0;
    R.lastInCalls = atomic_load(&R.inCalls); R.lastInChange = l4_now(); R.stalled = false;
    R.inUp = true;
    return true;
}
static void RxCloseInput(void) { Disable(&R.enabled, &R.busy); R.inUp = false; DisposeAU(&R.inAU, true); }

// ---------- TX ----------

static struct {
    AudioUnit outAU, vs; AudioDeviceID outDev; double inRate;
    bool outUp;
    _Atomic bool enabled; _Atomic int busy; _Atomic bool priming; bool played;
    _Atomic unsigned long gaps, gapFrames;
    double integ, ratio, depthMs, maxDepthMs;
    unsigned long discarded;          // frames from LINK4MACtx discarded while the LiNK500MP output was down (T-5)
    float mono[L4_MAX_FRAMES];
} T;

static OSStatus TxVsInput(void* ref, AudioUnitRenderActionFlags* fl, const AudioTimeStamp* ts, UInt32 bus, UInt32 n, AudioBufferList* io) {
    (void)ref; (void)fl; (void)ts; (void)bus;
    float* out = io->mBuffers[0].mData;
    uint32_t got = 0;
    if (atomic_load(&T.priming) && l4_ring_depth(&S->b) >= (uint64_t)(g_cfg.target_ms / 1000.0 * T.inRate)) atomic_store(&T.priming, false);
    if (!atomic_load(&T.priming)) {
        got = l4_ring_pull(&S->b, S->dataB, out, n);
        if (got == n) T.played = true;
        else { if (T.played) atomic_fetch_add(&T.gaps, 1); T.played = false; atomic_store(&T.priming, true); }
    }
    if (got < n) { memset(out + got, 0, (n - got) * sizeof(float)); atomic_fetch_add(&T.gapFrames, n - got); }
    return noErr;
}

static OSStatus TxOut(void* ref, AudioUnitRenderActionFlags* fl, const AudioTimeStamp* ts, UInt32 bus, UInt32 n, AudioBufferList* io) {
    (void)ref; (void)fl; (void)bus;
    float* dst = io->mBuffers[0].mData; UInt32 ch = io->mBuffers[0].mNumberChannels;
    atomic_store(&T.busy, 1);
    bool ok = atomic_load(&T.enabled) && n <= L4_MAX_FRAMES;
    if (ok) {
        AudioBufferList bl; bl.mNumberBuffers = 1;
        bl.mBuffers[0].mNumberChannels = 1; bl.mBuffers[0].mDataByteSize = n * 4; bl.mBuffers[0].mData = T.mono;
        AudioUnitRenderActionFlags f2 = 0;
        ok = AudioUnitRender(T.vs, &f2, ts, 0, n, &bl) == noErr;
        if (ok) for (UInt32 i = 0; i < n; i++) for (UInt32 k = 0; k < ch; k++) dst[i * ch + k] = T.mono[i];
    }
    atomic_store(&T.busy, 0);
    if (!ok) memset(dst, 0, io->mBuffers[0].mDataByteSize);
    return noErr;
}

static bool TxOpenOutput(AudioDeviceID dev) {
    T.outDev = dev;
    T.outAU = NewHAL(); if (!T.outAU) return false;
    UInt32 maxf = L4_MAX_FRAMES; OSStatus e = 0;
    e |= AudioUnitSetProperty(T.outAU, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &dev, sizeof dev);
    AudioStreamBasicDescription f; Format(&f, L4_LINK_RATE, 1);
    e |= AudioUnitSetProperty(T.outAU, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f, sizeof f);
    AudioUnitSetProperty(T.outAU, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, &maxf, sizeof maxf);
    AURenderCallbackStruct cb = { TxOut, NULL };
    e |= AudioUnitSetProperty(T.outAU, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof cb);
    if (!e) e = AudioUnitInitialize(T.outAU);
    if (!e) e = AudioOutputUnitStart(T.outAU);
    if (e) { l4_log("audio", "LiNK500MP output: open failed (%d)", (int)e); DisposeAU(&T.outAU, true); return false; }
    T.outUp = true;
    return true;
}
static void TxCloseOutput(void) { Disable(&T.enabled, &T.busy); T.outUp = false; DisposeAU(&T.outAU, true); }

// ---------- worker ----------

static pid_t g_worker = 0;
static double g_workerStarted = 0, g_nextSpawn = 0;
static uint64_t g_lastBeats = 0; static double g_lastBeatChange = 0;
static uint32_t g_workerFeedRate = 0, g_workerTapRate = 0;

static void StopWorker(const char* why) {
    if (g_worker <= 0) return;
    Disable(&R.enabled, &R.busy); Disable(&T.enabled, &T.busy);
    kill(g_worker, SIGTERM);
    for (int i = 0; i < 200; i++) { if (waitpid(g_worker, NULL, WNOHANG) == g_worker) { g_worker = 0; break; } usleep(10000); }
    if (g_worker > 0) { kill(g_worker, SIGKILL); waitpid(g_worker, NULL, 0); g_worker = 0; }
    if (why) l4_log("audio", "worker stopped: %s", why);
}

// Rebuild the converters for the current LINK4MAC device rates, reset the rings, start a new worker.
static void StartWorker(double now) {
    AudioDeviceID feed = l4_device_for_uid("LINK4MACrx-feed"), tap = l4_device_for_uid("LINK4MACtx-tap");
    double feedRate = feed ? l4_nominal_rate(feed) : 0, tapRate = tap ? l4_nominal_rate(tap) : 0;
    if (feedRate <= 0 || tapRate <= 0) return;
    Disable(&R.enabled, &R.busy); Disable(&T.enabled, &T.busy);
    if (!R.vs || R.outRate != feedRate) { DisposeAU(&R.vs, false); R.outRate = feedRate; R.vs = NewVarispeed(L4_LINK_RATE, feedRate, RxVsInput); }
    if (!T.vs || T.inRate != tapRate) { DisposeAU(&T.vs, false); T.inRate = tapRate; T.vs = NewVarispeed(tapRate, L4_LINK_RATE, TxVsInput); }
    if (!R.vs || !T.vs) { l4_log("audio", "converter setup failed"); g_nextSpawn = now + 5; return; }
    AudioUnitReset(R.vs, kAudioUnitScope_Global, 0); AudioUnitReset(T.vs, kAudioUnitScope_Global, 0);
    // rings: capacity buffer_seconds (R-4), never more than the shared buffer
    uint64_t capA = (uint64_t)(g_cfg.buffer_seconds * feedRate), capB = (uint64_t)(g_cfg.buffer_seconds * tapRate);
    S->a.cap = capA < L4_SHM_RING ? capA : L4_SHM_RING; S->b.cap = capB < L4_SHM_RING ? capB : L4_SHM_RING;
    atomic_store(&S->a.w, 0); atomic_store(&S->a.r, 0); atomic_store(&S->b.w, 0); atomic_store(&S->b.r, 0);
    S->targetFramesA = (uint32_t)(g_cfg.target_ms / 1000.0 * feedRate);
    atomic_store(&S->primingA, 1); atomic_store(&S->feedRate, 0); atomic_store(&S->tapRate, 0);
    atomic_store(&R.lw, 0); atomic_store(&R.lr, 0); atomic_store(&R.lprime, true); R.frac = 0; R.vsTime = 0;
    atomic_store(&R.ratio, 1.0); R.integ = 0; R.maxDepthMs = 0;
    atomic_store(&T.priming, true); T.played = false; T.ratio = 1.0; T.integ = 0; T.maxDepthMs = 0;
    AudioUnitSetParameter(R.vs, kVarispeedParam_PlaybackRate, kAudioUnitScope_Global, 0, 1.0f, 0);
    AudioUnitSetParameter(T.vs, kVarispeedParam_PlaybackRate, kAudioUnitScope_Global, 0, 1.0f, 0);

    char self[1100]; uint32_t len = sizeof self;
    if (_NSGetExecutablePath(self, &len) != 0) return;
    char* args[] = { self, "worker", NULL };
    pid_t pid = 0;
    if (posix_spawn(&pid, self, NULL, NULL, args, environ) != 0) { l4_log("audio", "cannot start the worker"); g_nextSpawn = now + 5; return; }
    g_worker = pid; g_workerStarted = now; g_lastBeats = atomic_load(&S->workerBeats); g_lastBeatChange = now;
    g_workerFeedRate = (uint32_t)feedRate; g_workerTapRate = (uint32_t)tapRate;
    if (R.inUp) atomic_store(&R.enabled, true);
    if (T.outUp) atomic_store(&T.enabled, true);
    l4_log("audio", "worker %d started: LiNK500MP 16 kHz -> LINK4MACrx %.0f Hz; LINK4MACtx %.0f Hz -> LiNK500MP 16 kHz", pid, feedRate, tapRate);
}

static void CheckWorker(double now) {
    if (g_worker > 0) {
        int st = 0;
        if (waitpid(g_worker, &st, WNOHANG) == g_worker) {
            g_worker = 0;
            Disable(&R.enabled, &R.busy); Disable(&T.enabled, &T.busy);
            AudioDeviceID feed = l4_device_for_uid("LINK4MACrx-feed"), tap = l4_device_for_uid("LINK4MACtx-tap");
            double fr = feed ? l4_nominal_rate(feed) : 0, tr = tap ? l4_nominal_rate(tap) : 0;
            if (fr != g_workerFeedRate) l4_event("rate-changed", "LINK4MACrx %u -> %.0f Hz", g_workerFeedRate, fr);
            if (tr != g_workerTapRate) l4_event("rate-changed", "LINK4MACtx %u -> %.0f Hz", g_workerTapRate, tr);
            if (fr == g_workerFeedRate && tr == g_workerTapRate)
                l4_log("audio", "worker exited (status %d) after %.1f s", WIFEXITED(st) ? WEXITSTATUS(st) : -1, now - g_workerStarted);
            if (now - g_workerStarted < 3) g_nextSpawn = now + 2;    // don't spin on a failing worker
        } else {
            uint64_t b = atomic_load(&S->workerBeats);
            if (b != g_lastBeats) { g_lastBeats = b; g_lastBeatChange = now; }
            else if (now - g_lastBeatChange > 5) { StopWorker("no heartbeat for 5 s"); g_nextSpawn = now + 1; }
            // The worker publishes the rates it opened at; if they differ from the converters, start over.
            uint32_t fr = atomic_load(&S->feedRate), tr = atomic_load(&S->tapRate);
            if (g_worker > 0 && fr && tr && (fr != g_workerFeedRate || tr != g_workerTapRate)) StopWorker("rate changed while starting");
        }
    }
    if (g_worker <= 0 && now >= g_nextSpawn && l4_device_for_uid("LINK4MACrx-feed") && l4_device_for_uid("LINK4MACtx-tap"))
        StartWorker(now);
}

// ---------- public ----------

void l4_audio_start(void) {
    char dashes[32]; snprintf(dashes, sizeof dashes, "%s", g_cfg.addr);
    for (char* p = dashes; *p; p++) if (*p == ':') *p = '-';
    snprintf(g_linkIn, sizeof g_linkIn, "%s:input", dashes);       // A-1: by UID only
    snprintf(g_linkOut, sizeof g_linkOut, "%s:output", dashes);
    snprintf(g_shmPath, sizeof g_shmPath, "%s/audio.shm", g_cfg.dir);
    S = l4_shm_map(g_shmPath, 1);
    if (!S) { l4_log("audio", "cannot create %s", g_shmPath); return; }
    // A file left by a crashed run keeps its counters; start from zero.
    atomic_store(&S->gapsA, 0); atomic_store(&S->gapFramesA, 0); atomic_store(&S->overflowA, 0); atomic_store(&S->overflowB, 0);
    atomic_store(&S->workerPid, 0); atomic_store(&S->feedRate, 0); atomic_store(&S->tapRate, 0);
    atomic_store(&R.ratio, 1.0);
    atomic_store(&R.rmsBits, F2Bits(-160.0f)); atomic_store(&R.peakBits, F2Bits(-160.0f));
    l4_log("audio", "LiNK500MP input %s, output %s; buffer %.1f s, target %.0f ms", g_linkIn, g_linkOut, g_cfg.buffer_seconds, g_cfg.target_ms);
    l4_audio_tick(l4_now());
}

static void DriftRx(void) {
    if (g_worker <= 0 || !atomic_load(&R.enabled) || !atomic_load(&S->feedRate)) return;
    R.depthMs = (double)l4_ring_depth(&S->a) / R.outRate * 1000.0;
    if (R.depthMs > R.maxDepthMs) R.maxDepthMs = R.depthMs;
    if (atomic_load(&S->primingA)) return;
    double err = (R.depthMs - g_cfg.target_ms) / g_cfg.target_ms;     // too deep: produce fewer frames (ratio up)
    R.integ += err; if (R.integ > 200) R.integ = 200; if (R.integ < -200) R.integ = -200;
    double ratio = 1.0 + 0.002 * err + 0.00002 * R.integ;
    if (ratio > 1.01) ratio = 1.01; if (ratio < 0.99) ratio = 0.99;
    atomic_store(&R.ratio, ratio);
    AudioUnitSetParameter(R.vs, kVarispeedParam_PlaybackRate, kAudioUnitScope_Global, 0, (AudioUnitParameterValue)ratio, 0);
}
static void DriftTx(void) {
    if (g_worker <= 0 || !atomic_load(&T.enabled)) return;
    T.depthMs = (double)l4_ring_depth(&S->b) / T.inRate * 1000.0;
    if (T.depthMs > T.maxDepthMs) T.maxDepthMs = T.depthMs;
    if (atomic_load(&T.priming)) return;
    double err = (T.depthMs - g_cfg.target_ms) / g_cfg.target_ms;     // too deep: consume faster (ratio up)
    T.integ += err; if (T.integ > 200) T.integ = 200; if (T.integ < -200) T.integ = -200;
    double ratio = 1.0 + 0.002 * err + 0.00002 * T.integ;
    if (ratio > 1.01) ratio = 1.01; if (ratio < 0.99) ratio = 0.99;
    T.ratio = ratio;
    AudioUnitSetParameter(T.vs, kVarispeedParam_PlaybackRate, kAudioUnitScope_Global, 0, (AudioUnitParameterValue)ratio, 0);
}

static void CheckStall(double now) {
    if (!R.inUp) return;
    unsigned long calls = atomic_load(&R.inCalls);
    if (calls != R.lastInCalls) {
        R.lastInCalls = calls; R.lastInChange = now;
        if (R.stalled) { R.stalled = false; l4_event("audio-ok", NULL); }
    } else if (!R.stalled && now - R.lastInChange >= g_cfg.stall_seconds) {
        R.stalled = true;                              // A-5: detect and log only
        l4_event("audio-stalled", "no samples for %d s", g_cfg.stall_seconds);
    }
}

static unsigned long g_lastGapsRx, g_lastGapsTx, g_lastOverRx, g_lastOverTx;
static double g_lastMinute;

void l4_audio_tick(double now) {
    if (!S) return;
    // ---- LiNK500MP input = the hold (A-1, A-4) ----
    AudioDeviceID in = l4_device_for_uid(g_linkIn);
    if (R.inUp && in != R.inDev) { l4_event("audio-down", "LiNK500MP input %s", in ? "changed" : "gone"); RxCloseInput(); }
    if (!R.inUp && in) {
        double r = l4_nominal_rate(in);
        if (RxOpenInput(in, r > 0 ? r : L4_LINK_RATE)) {
            l4_event("audio-up", "LiNK500MP input open at %.0f Hz (hold)", R.inRate);
            atomic_store(&R.lw, 0); atomic_store(&R.lr, 0); atomic_store(&R.lprime, true);
            if (g_worker > 0 && R.vs) atomic_store(&R.enabled, true);
        }
    }
    // ---- LiNK500MP output, once HFP is up (16 kHz), kept open (T-3, T-4) ----
    AudioDeviceID out = l4_device_for_uid(g_linkOut);
    double outNom = out ? l4_nominal_rate(out) : 0;
    bool hfp = out && outNom == L4_LINK_RATE;
    if (T.outUp && (!hfp || out != T.outDev)) {
        l4_event("tx-down", "%s; LINK4MACtx audio is discarded until it's back", !out ? "LiNK500MP output gone" : !hfp ? "LiNK500MP output not in HFP" : "device changed");
        TxCloseOutput();
        T.discarded = 0;
    }
    if (!T.outUp && hfp && R.inUp && TxOpenOutput(out)) {
        l4_event("tx-up", "LiNK500MP output open at 16 kHz (kept open); %.1f s of LINK4MACtx audio was discarded while it was down",
                 T.inRate > 0 ? T.discarded / T.inRate : 0.0);
        if (S) atomic_store(&S->b.r, atomic_load(&S->b.w));
        if (g_worker > 0 && T.vs) { atomic_store(&T.priming, true); atomic_store(&T.enabled, true); }
    }

    CheckWorker(now);
    // T-5: while the LiNK500MP output is down, LINK4MACtx still accepts audio; discard it (not an overflow).
    if (!T.outUp && S) {
        uint64_t w = atomic_load(&S->b.w), r = atomic_load(&S->b.r);
        if (w > r) { T.discarded += w - r; atomic_store(&S->b.r, w); }
        T.depthMs = 0;
    }
    DriftRx(); DriftTx();
    CheckStall(now);

    unsigned long gr = (unsigned long)atomic_load(&S->gapsA), gt = atomic_load(&T.gaps);
    unsigned long orx = (unsigned long)atomic_load(&S->overflowA), otx = (unsigned long)atomic_load(&S->overflowB);
    if (gr != g_lastGapsRx) { l4_event("rx-gap", "gaps %lu", gr); g_lastGapsRx = gr; }
    if (gt != g_lastGapsTx) { l4_event("tx-gap", "gaps %lu", gt); g_lastGapsTx = gt; }
    if (orx != g_lastOverRx) { l4_event("rx-overflow", "overflow frames %lu, depth %.0f ms", orx, R.depthMs); g_lastOverRx = orx; }
    if (otx != g_lastOverTx) { l4_event("tx-overflow", "overflow frames %lu, depth %.0f ms", otx, T.depthMs); g_lastOverTx = otx; }
    if (now - g_lastMinute >= 60) {
        g_lastMinute = now;
        L4AudioStatus st; l4_audio_status(&st);
        l4_log("rx", "%s: %.0f Hz, depth %.0f ms (max %.0f), ratio %.6f, gaps %lu, overflows %lu, level %.1f dBFS",
               st.rx.state, st.rx.rate, st.rx.depth_ms, st.rx.max_depth_ms, st.rx.ratio, st.rx.gaps, st.rx.overflows, st.in_rms_db);
        l4_log("tx", "%s: %.0f Hz, depth %.0f ms (max %.0f), ratio %.6f, gaps %lu, overflows %lu",
               st.tx.state, st.tx.rate, st.tx.depth_ms, st.tx.max_depth_ms, st.tx.ratio, st.tx.gaps, st.tx.overflows);
        R.maxDepthMs = R.depthMs; T.maxDepthMs = T.depthMs;
    }
}

void l4_audio_stop(void) {
    StopWorker(NULL);
    TxCloseOutput();
    RxCloseInput();                                    // releases the hold (A-7)
    DisposeAU(&R.vs, false); DisposeAU(&T.vs, false);
    if (g_shmPath[0]) unlink(g_shmPath);
    l4_log("audio", "stopped: hold, TX output, worker and LINK4MAC devices released");
}

void l4_audio_status(L4AudioStatus* o) {
    memset(o, 0, sizeof *o);
    o->in_alive = R.inUp && !R.stalled;
    o->in_rms_db = Bits2F(atomic_load(&R.rmsBits));
    o->in_peak_db = Bits2F(atomic_load(&R.peakBits));
    if (!S) { snprintf(o->rx.state, sizeof o->rx.state, "not started"); snprintf(o->tx.state, sizeof o->tx.state, "not started"); return; }
    bool driver = l4_device_for_uid("LINK4MACrx-feed") != kAudioObjectUnknown;
    bool wk = g_worker > 0 && atomic_load(&S->feedRate);
    o->rx.running = R.inUp && wk && atomic_load(&R.enabled);
    snprintf(o->rx.state, sizeof o->rx.state, "%s", !driver ? "driver missing" : !R.inUp ? "no LiNK500MP input" :
             !wk ? "worker starting" : atomic_load(&S->primingA) ? "filling" : "running");
    o->rx.rate = R.outRate; o->rx.depth_ms = R.depthMs; o->rx.max_depth_ms = R.maxDepthMs; o->rx.ratio = atomic_load(&R.ratio);
    o->rx.gaps = (unsigned long)atomic_load(&S->gapsA); o->rx.gap_frames = (unsigned long)atomic_load(&S->gapFramesA);
    o->rx.overflows = (unsigned long)atomic_load(&S->overflowA);
    o->tx.running = T.outUp && wk && atomic_load(&T.enabled);
    snprintf(o->tx.state, sizeof o->tx.state, "%s", !driver ? "driver missing" : !T.outUp ? "waiting for HFP" :
             !wk ? "worker starting" : atomic_load(&T.priming) ? "filling" : "running");
    o->tx.rate = T.inRate; o->tx.depth_ms = T.depthMs; o->tx.max_depth_ms = T.maxDepthMs; o->tx.ratio = T.ratio;
    o->tx.gaps = atomic_load(&T.gaps); o->tx.gap_frames = atomic_load(&T.gapFrames);
    o->tx.overflows = (unsigned long)atomic_load(&S->overflowB);
}
