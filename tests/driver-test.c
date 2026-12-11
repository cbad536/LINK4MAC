// driver-test: load build/LINK4MAC.driver in this process with a simulated host and check it,
// without installing it or touching coreaudiod.
// Build and run: tests/run-driver-test.sh
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static int fails = 0, checks = 0;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static AudioServerPlugInDriverRef D;
#define DRV (*D)

// Simulated host: records configuration-change requests so the test can perform them.
static struct { AudioObjectID dev; UInt64 action; } gReq[8]; static int gReqN = 0;
static int gPropChanged = 0;
static OSStatus H_PropertiesChanged(AudioServerPlugInHostRef h, AudioObjectID o, UInt32 n, const AudioObjectPropertyAddress* a) { (void)h;(void)o;(void)n;(void)a; gPropChanged++; return 0; }
static OSStatus H_Copy(AudioServerPlugInHostRef h, CFStringRef k, CFPropertyListRef* d) { (void)h;(void)k; *d = NULL; return 0; }
static OSStatus H_Write(AudioServerPlugInHostRef h, CFStringRef k, CFPropertyListRef d) { (void)h;(void)k;(void)d; return 0; }
static OSStatus H_Delete(AudioServerPlugInHostRef h, CFStringRef k) { (void)h;(void)k; return 0; }
static OSStatus H_Request(AudioServerPlugInHostRef h, AudioObjectID dev, UInt64 act, void* info) { (void)h;(void)info; gReq[gReqN].dev = dev; gReq[gReqN].action = act; gReqN++; return 0; }
static AudioServerPlugInHostInterface gHost = { H_PropertiesChanged, H_Copy, H_Write, H_Delete, H_Request };

static AudioObjectPropertyAddress A(AudioObjectPropertySelector s, AudioObjectPropertyScope sc) {
    AudioObjectPropertyAddress a = { s, sc, kAudioObjectPropertyElementMain }; return a;
}
static UInt32 GetU32(AudioObjectID o, AudioObjectPropertySelector s, AudioObjectPropertyScope sc) {
    AudioObjectPropertyAddress a = A(s, sc); UInt32 v = 0xFFFFFFFF, n = 0;
    OSStatus e = DRV->GetPropertyData(D, o, 0, &a, 0, NULL, sizeof v, &n, &v);
    if (e) return 0xEEEEEEEE; return v;
}
static Float64 GetRate(AudioObjectID o) {
    AudioObjectPropertyAddress a = A(kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal); Float64 r = 0; UInt32 n = 0;
    DRV->GetPropertyData(D, o, 0, &a, 0, NULL, sizeof r, &n, &r); return r;
}
static AudioObjectID Translate(const char* uid) {
    AudioObjectPropertyAddress a = A(kAudioPlugInPropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal);
    CFStringRef s = CFStringCreateWithCString(NULL, uid, kCFStringEncodingUTF8);
    AudioObjectID dev = 0; UInt32 n = 0;
    DRV->GetPropertyData(D, kAudioObjectPlugInObject, 0, &a, sizeof s, &s, sizeof dev, &n, &dev);
    CFRelease(s); return dev;
}
static void Name(AudioObjectID o, char* buf, size_t len) {
    AudioObjectPropertyAddress a = A(kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal); CFStringRef s = NULL; UInt32 n = 0;
    DRV->GetPropertyData(D, o, 0, &a, 0, NULL, sizeof s, &n, &s);
    buf[0] = 0; if (s) CFStringGetCString(s, buf, (CFIndex)len, kCFStringEncodingUTF8);
}
static AudioObjectID StreamOf(AudioObjectID dev, AudioObjectPropertyScope sc, UInt32* count) {
    AudioObjectPropertyAddress a = A(kAudioDevicePropertyStreams, sc); AudioObjectID s = 0; UInt32 n = 0;
    DRV->GetPropertyData(D, dev, 0, &a, 0, NULL, sizeof s, &n, &s); *count = n / sizeof s; return s;
}
static void PerformRequests(void) {
    for (int i = 0; i < gReqN; i++) DRV->PerformDeviceConfigurationChange(D, gReq[i].dev, gReq[i].action, NULL);
    gReqN = 0;
}
static void Cycle(AudioObjectID dev, AudioObjectID stream, UInt32 op, Float64 sampleTime, Float32* buf, UInt32 frames) {
    AudioServerPlugInIOCycleInfo ci; memset(&ci, 0, sizeof ci);
    ci.mInputTime.mSampleTime = sampleTime; ci.mOutputTime.mSampleTime = sampleTime;
    DRV->BeginIOOperation(D, dev, 1, op, frames, &ci);
    DRV->DoIOOperation(D, dev, stream, 1, op, frames, &ci, buf, NULL);
    DRV->EndIOOperation(D, dev, 1, op, frames, &ci);
}

int main(int argc, char** argv) {
    const char* path = argc > 1 ? argv[1] : "build/LINK4MAC.driver/Contents/MacOS/LINK4MAC";
    void* h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) { printf("dlopen failed: %s\n", dlerror()); return 2; }
    void* (*create)(CFAllocatorRef, CFUUIDRef) = (void* (*)(CFAllocatorRef, CFUUIDRef))dlsym(h, "LINK4MAC_Create");
    CHECK(create != NULL, "factory LINK4MAC_Create exported");
    if (!create) return 1;
    CHECK(create(NULL, kAudioServerPlugInDriverInterfaceUUID) == NULL, "factory refuses a wrong type UUID");
    D = create(NULL, kAudioServerPlugInTypeUUID);
    CHECK(D != NULL, "factory returns a driver");
    CHECK(DRV->Initialize(D, &gHost) == 0, "Initialize");

    // Device list, names, UIDs, hidden flags, directions.
    AudioObjectPropertyAddress a = A(kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal);
    AudioObjectID devs[8]; UInt32 n = 0;
    DRV->GetPropertyData(D, kAudioObjectPlugInObject, 0, &a, 0, NULL, sizeof devs, &n, devs);
    CHECK(n / sizeof(AudioObjectID) == 4, "4 devices (got %u)", (unsigned)(n / sizeof(AudioObjectID)));

    struct { const char* uid; Boolean hidden; Boolean input; } want[4] = {
        { "LINK4MACrx", 0, 1 }, { "LINK4MACrx-feed", 1, 0 }, { "LINK4MACtx", 0, 0 }, { "LINK4MACtx-tap", 1, 1 } };
    AudioObjectID dev[4], str[4];
    for (int i = 0; i < 4; i++) {
        dev[i] = Translate(want[i].uid);
        CHECK(dev[i] != kAudioObjectUnknown, "translate UID %s", want[i].uid);
        char nm[64]; Name(dev[i], nm, sizeof nm);
        CHECK(strcmp(nm, want[i].uid) == 0, "name of %s is %s", want[i].uid, nm);
        CHECK(GetU32(dev[i], kAudioDevicePropertyIsHidden, kAudioObjectPropertyScopeGlobal) == want[i].hidden, "%s hidden=%d", want[i].uid, want[i].hidden);
        CHECK(GetU32(dev[i], kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal) == kAudioDeviceTransportTypeVirtual, "%s is virtual", want[i].uid);
        CHECK(GetU32(dev[i], kAudioDevicePropertyDeviceCanBeDefaultSystemDevice, kAudioObjectPropertyScopeGlobal) == 0, "%s not a system default", want[i].uid);
        UInt32 cin, cout;
        AudioObjectID sin = StreamOf(dev[i], kAudioObjectPropertyScopeInput, &cin);
        AudioObjectID sout = StreamOf(dev[i], kAudioObjectPropertyScopeOutput, &cout);
        CHECK(cin == (want[i].input ? 1u : 0u) && cout == (want[i].input ? 0u : 1u), "%s has one %s stream only", want[i].uid, want[i].input ? "input" : "output");
        str[i] = want[i].input ? sin : sout;
        CHECK(GetU32(str[i], kAudioStreamPropertyDirection, kAudioObjectPropertyScopeGlobal) == (want[i].input ? 1u : 0u), "%s stream direction", want[i].uid);
    }
    CHECK(Translate("LiNK500MP") == kAudioObjectUnknown, "unknown UID translates to nothing");
    CHECK(GetU32(dev[0], kAudioDevicePropertyClockDomain, 0) == GetU32(dev[1], kAudioDevicePropertyClockDomain, 0), "rx pair shares a clock domain");
    CHECK(GetU32(dev[0], kAudioDevicePropertyClockDomain, 0) != GetU32(dev[2], kAudioDevicePropertyClockDomain, 0), "rx and tx pairs have different clock domains");

    // Format: 2 ch Float32, default 48 kHz, 7 rates.
    a = A(kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal);
    AudioStreamBasicDescription f; DRV->GetPropertyData(D, str[0], 0, &a, 0, NULL, sizeof f, &n, &f);
    CHECK(f.mSampleRate == 48000.0 && f.mChannelsPerFrame == 2 && f.mBitsPerChannel == 32 && (f.mFormatFlags & kAudioFormatFlagIsFloat), "default format 48 kHz 2 ch float32");
    a = A(kAudioDevicePropertyAvailableNominalSampleRates, kAudioObjectPropertyScopeGlobal);
    AudioValueRange r[16]; DRV->GetPropertyData(D, dev[0], 0, &a, 0, NULL, sizeof r, &n, r);
    CHECK(n / sizeof(AudioValueRange) == 7 && r[0].mMinimum == 8000.0 && r[6].mMinimum == 48000.0, "7 rates, 8 to 48 kHz");

    // Rate change on one device of a pair applies to both; the other pair is untouched.
    a = A(kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal);
    Float64 rate = 16000.0;
    CHECK(DRV->SetPropertyData(D, dev[0], 0, &a, 0, NULL, sizeof rate, &rate) == 0, "set rx rate 16 kHz");
    CHECK(gReqN == 2, "rate change requested for both devices of the pair (%d)", gReqN);
    PerformRequests();
    CHECK(GetRate(dev[0]) == 16000.0 && GetRate(dev[1]) == 16000.0, "rx pair now 16 kHz");
    CHECK(GetRate(dev[2]) == 48000.0 && GetRate(dev[3]) == 48000.0, "tx pair still 48 kHz");
    rate = 12345.0;
    CHECK(DRV->SetPropertyData(D, dev[0], 0, &a, 0, NULL, sizeof rate, &rate) != 0, "unsupported rate refused");
    rate = 48000.0; DRV->SetPropertyData(D, dev[1], 0, &a, 0, NULL, sizeof rate, &rate); PerformRequests();
    CHECK(GetRate(dev[0]) == 48000.0 && GetRate(dev[1]) == 48000.0, "rate set from the hidden side applies to the pair");

    // Client count custom property.
    AudioServerPlugInClientInfo cinfo = { 7, 1234, false, NULL };
    DRV->AddDeviceClient(D, dev[0], &cinfo); DRV->AddDeviceClient(D, dev[0], &cinfo);
    a = A('l4cc', kAudioObjectPropertyScopeGlobal); CFNumberRef num = NULL;
    DRV->GetPropertyData(D, dev[0], 0, &a, 0, NULL, sizeof num, &n, &num);
    SInt32 cnt = -1; if (num) { CFNumberGetValue(num, kCFNumberSInt32Type, &cnt); CFRelease(num); }
    CHECK(cnt == 2, "client count 2 (got %d)", (int)cnt);
    DRV->RemoveDeviceClient(D, dev[0], &cinfo); DRV->RemoveDeviceClient(D, dev[0], &cinfo); DRV->RemoveDeviceClient(D, dev[0], &cinfo);
    DRV->GetPropertyData(D, dev[0], 0, &a, 0, NULL, sizeof num, &n, &num);
    cnt = -1; if (num) { CFNumberGetValue(num, kCFNumberSInt32Type, &cnt); CFRelease(num); }
    CHECK(cnt == 0, "client count back to 0 and never negative (got %d)", (int)cnt);

    // IO: what LINK4MAC writes to LINK4MACrx-feed comes out of LINK4MACrx, sample for sample.
    Boolean will, inplace;
    DRV->WillDoIOOperation(D, dev[0], 1, kAudioServerPlugInIOOperationReadInput, &will, &inplace);
    CHECK(will, "rx does ReadInput");
    DRV->WillDoIOOperation(D, dev[1], 1, kAudioServerPlugInIOOperationWriteMix, &will, &inplace);
    CHECK(will, "feed does WriteMix");
    DRV->WillDoIOOperation(D, dev[0], 1, kAudioServerPlugInIOOperationWriteMix, &will, &inplace);
    CHECK(!will, "rx does not do WriteMix");

    CHECK(DRV->StartIO(D, dev[1], 1) == 0 && DRV->StartIO(D, dev[0], 2) == 0, "StartIO feed and rx");
    CHECK(GetU32(dev[0], kAudioDevicePropertyDeviceIsRunning, 0) == 1, "rx running");
    enum { F = 512 };
    Float32 w[F * 2], rd[F * 2];
    int mismatches = 0;
    for (int c = 0; c < 8; c++) {
        Float64 t = c * F;
        for (int i = 0; i < F; i++) { w[2*i] = sinf((float)(t + i) * 0.01f); w[2*i+1] = -w[2*i]; }
        Cycle(dev[1], str[1], kAudioServerPlugInIOOperationWriteMix, t, w, F);
        memset(rd, 0x7F, sizeof rd);
        Cycle(dev[0], str[0], kAudioServerPlugInIOOperationReadInput, t, rd, F);
        if (memcmp(w, rd, sizeof w) != 0) mismatches++;
    }
    CHECK(mismatches == 0, "rx reads exactly what feed wrote (%d mismatching cycles)", mismatches);

    // A gap: nothing written for this time, so the read is zeros.
    memset(rd, 0x7F, sizeof rd);
    Cycle(dev[0], str[0], kAudioServerPlugInIOOperationReadInput, 8 * F, rd, F);
    int nonzero = 0; for (int i = 0; i < F * 2; i++) if (rd[i] != 0.0f) nonzero++;
    CHECK(nonzero == 0, "gap reads zeros (%d nonzero)", nonzero);

    // No old signal repeated: one ring lap later (same ring slots, new times), the reader gets zeros.
    memset(rd, 0x7F, sizeof rd);
    Cycle(dev[0], str[0], kAudioServerPlugInIOOperationReadInput, 16384.0, rd, F);
    nonzero = 0; for (int i = 0; i < F * 2; i++) if (rd[i] != 0.0f) nonzero++;
    CHECK(nonzero == 0, "a ring lap later the old signal is not repeated (%d nonzero)", nonzero);

    // The pairs are independent: tx loops to tap, and nothing crosses between rx and tx.
    DRV->StartIO(D, dev[2], 3); DRV->StartIO(D, dev[3], 4);
    for (int i = 0; i < F * 2; i++) w[i] = 0.25f;
    Cycle(dev[2], str[2], kAudioServerPlugInIOOperationWriteMix, 0, w, F);
    Cycle(dev[3], str[3], kAudioServerPlugInIOOperationReadInput, 0, rd, F);
    CHECK(memcmp(w, rd, sizeof w) == 0, "tx loops to tap");
    Cycle(dev[0], str[0], kAudioServerPlugInIOOperationReadInput, 9 * F, rd, F);
    nonzero = 0; for (int i = 0; i < F * 2; i++) if (rd[i] != 0.0f) nonzero++;
    CHECK(nonzero == 0, "tx audio does not appear on rx");

    // Zero timestamps: shared by a pair, advance by whole periods, host time increases.
    Float64 st0, st1; UInt64 ht0, ht1, seed;
    DRV->GetZeroTimeStamp(D, dev[0], 2, &st0, &ht0, &seed);
    DRV->GetZeroTimeStamp(D, dev[1], 1, &st1, &ht1, &seed);
    CHECK(st0 == st1 && ht0 == ht1, "rx and feed report the same zero timestamp");
    CHECK(fmod(st0, 16384.0) == 0.0, "zero timestamp on a period boundary");

    // A rate change while running resets the pair clock, and the seed must change with it, so the HAL
    // re-anchors the device that keeps running (seen live: without it, a running partner read zeros).
    UInt64 seedBefore = seed, seedAfter = 0;
    a = A(kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal);
    int notesBefore = gPropChanged;
    rate = 16000.0; DRV->SetPropertyData(D, dev[0], 0, &a, 0, NULL, sizeof rate, &rate); PerformRequests();
    CHECK(gPropChanged - notesBefore >= 4, "rate change notifies the HAL for both devices and streams (%d)", gPropChanged - notesBefore);
    DRV->GetZeroTimeStamp(D, dev[1], 1, &st1, &ht1, &seedAfter);
    CHECK(seedAfter == seedBefore, "clock seed stays the same across a rate change");
    CHECK(st1 > st0, "sample timeline moves forward across a rate change (%.0f -> %.0f)", st0, st1);
    rate = 48000.0; DRV->SetPropertyData(D, dev[0], 0, &a, 0, NULL, sizeof rate, &rate); PerformRequests();

    DRV->StopIO(D, dev[0], 2); DRV->StopIO(D, dev[1], 1); DRV->StopIO(D, dev[2], 3); DRV->StopIO(D, dev[3], 4);
    CHECK(GetU32(dev[0], kAudioDevicePropertyDeviceIsRunning, 0) == 0, "rx stopped");
    CHECK(DRV->StopIO(D, dev[0], 2) == 0 && GetU32(dev[0], kAudioDevicePropertyDeviceIsRunning, 0) == 0, "extra StopIO is harmless");

    // Bad objects and unknown properties are refused, not crashed on.
    a = A(kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal);
    CHECK(!DRV->HasProperty(D, 999, 0, &a), "unknown object has no properties");
    a = A('zzzz', kAudioObjectPropertyScopeGlobal);
    CHECK(!DRV->HasProperty(D, dev[0], 0, &a), "unknown selector");
    UInt32 tiny = 0; a = A(kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal);
    CHECK(DRV->GetPropertyData(D, dev[0], 0, &a, 0, NULL, 1, &n, &tiny) == kAudioHardwareBadPropertySizeError, "short buffer refused");

    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
