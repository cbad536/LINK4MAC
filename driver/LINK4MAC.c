// LINK4MAC.driver: AudioServerPlugIn with two hidden loopback pairs (SPEC.md D-1).
//
//   LINK4MACrx      visible input   <- loop <-  LINK4MACrx-feed  hidden output (LINK4MAC writes)
//   LINK4MACtx      visible output  -> loop ->  LINK4MACtx-tap   hidden input  (LINK4MAC reads)
//
// Each pair shares one clock, one nominal rate and one ring buffer (D-2, D-4). Every ring frame
// carries the sample time it was written for; a read whose time doesn't match gets zeros, so a
// gap is always silence and old signal is never repeated (R-5, D-6). The real-time paths take no
// locks and allocate nothing. The driver talks to no hardware and no other device (L-1, X-8).
//
// Plain C (D-7). MIT license, see LICENSE.

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <stdlib.h>

#pragma mark Constants

#define kL4_FactoryUUID     "813CB482-6AAD-4772-9925-BA400B86A644"
#define kL4_Manufacturer    "LINK4MAC"
#define kL4_ModelUID        "LINK4MAC_Model"
#define kL4_Channels        2
#define kL4_BytesPerFrame   (kL4_Channels * sizeof(Float32))
#define kL4_RingFrames      16384u          // power of two; also the zero-timestamp period
#define kL4_DefaultRate     48000.0
#define kL4_ClientCountSel  'l4cc'          // custom property: number of clients (D-5)
#define kL4_DiagSel         'l4dg'          // custom property: pair clock and I/O counters, for diagnosis

static const Float64 kL4_Rates[] = { 8000.0, 16000.0, 22050.0, 24000.0, 32000.0, 44100.0, 48000.0 };
#define kL4_RateCount (sizeof(kL4_Rates) / sizeof(kL4_Rates[0]))

enum {
    kObj_PlugIn      = kAudioObjectPlugInObject,   // 1
    kObj_RxDevice    = 2,  kObj_RxStream    = 3,
    kObj_FeedDevice  = 4,  kObj_FeedStream  = 5,
    kObj_TxDevice    = 6,  kObj_TxStream    = 7,
    kObj_TapDevice   = 8,  kObj_TapStream   = 9,
};

#pragma mark State

typedef struct {
    pthread_mutex_t lock;          // guards rate, anchor and counter (not taken in DoIOOperation)
    Float64         rate;
    Float64         ticksPerFrame;
    UInt64          anchorHostTime;
    UInt64          tsCounter;
    UInt32          ioCount;       // devices of this pair that are running
    UInt64          seed;          // timestamp seed; constant, as the sample timeline never goes back
    UInt64          sampleBase;    // sample time of the current anchor; only ever grows (see ResetPairClock)
    _Atomic SInt64  lastWriteT, lastReadT;
    _Atomic UInt64  framesWritten, framesMatched, framesZero, starts, stops, performs, zts;
    Float32*        ring;          // kL4_RingFrames * kL4_Channels
    _Atomic SInt64* stamp;         // sample time each ring frame was written for; -1 = never
} Pair;

typedef struct {
    AudioObjectID   device, stream;
    int             pair;          // 0 = rx pair, 1 = tx pair
    Boolean         isInput;       // stream direction as seen by clients of this device
    Boolean         hidden;
    CFStringRef     name, uid;
    UInt32          ioCount;
    Boolean         streamActive;
    _Atomic UInt32  clients;
} Device;

static Pair   gPairs[2];
static Device gDevices[4];
static Float64 gHostTicksPerSecond;
static AudioServerPlugInHostRef gHost = NULL;
static _Atomic UInt32 gRefCount = 0;

static Device* DeviceForObject(AudioObjectID obj) {
    for (int i = 0; i < 4; i++) if (gDevices[i].device == obj) return &gDevices[i];
    return NULL;
}
static Device* DeviceForStream(AudioObjectID obj) {
    for (int i = 0; i < 4; i++) if (gDevices[i].stream == obj) return &gDevices[i];
    return NULL;
}
static Device* Partner(const Device* d) {
    for (int i = 0; i < 4; i++) if (&gDevices[i] != d && gDevices[i].pair == d->pair) return &gDevices[i];
    return NULL;
}
static Boolean RateSupported(Float64 r) {
    for (UInt32 i = 0; i < kL4_RateCount; i++) if (kL4_Rates[i] == r) return true;
    return false;
}
static void FillASBD(AudioStreamBasicDescription* f, Float64 rate) {
    memset(f, 0, sizeof *f);
    f->mSampleRate = rate;
    f->mFormatID = kAudioFormatLinearPCM;
    f->mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    f->mBytesPerPacket = kL4_BytesPerFrame;
    f->mFramesPerPacket = 1;
    f->mBytesPerFrame = kL4_BytesPerFrame;
    f->mChannelsPerFrame = kL4_Channels;
    f->mBitsPerChannel = 32;
}
static void SetPairRate(Pair* p, Float64 rate) {
    p->rate = rate;
    p->ticksPerFrame = gHostTicksPerSecond / rate;
}
static void ResetPairClock(Pair* p) {
    // The sample timeline only moves forward. Seen live: restarting it at 0 on a rate change left a client whose
    // I/O the HAL restarted on its existing context writing at the old timeline's positions (0 frames matched).
    if (p->seed == 0) p->seed = 1;
    else p->sampleBase += (p->tsCounter + 1) * (UInt64)kL4_RingFrames;
    p->anchorHostTime = mach_absolute_time();
    p->tsCounter = 0;
    for (UInt32 i = 0; i < kL4_RingFrames; i++) atomic_store_explicit(&p->stamp[i], -1, memory_order_relaxed);
}

#pragma mark COM boilerplate

static HRESULT  L4_QueryInterface(void*, REFIID, LPVOID*);
static ULONG    L4_AddRef(void*);
static ULONG    L4_Release(void*);
static OSStatus L4_Initialize(AudioServerPlugInDriverRef, AudioServerPlugInHostRef);
static OSStatus L4_CreateDevice(AudioServerPlugInDriverRef, CFDictionaryRef, const AudioServerPlugInClientInfo*, AudioObjectID*);
static OSStatus L4_DestroyDevice(AudioServerPlugInDriverRef, AudioObjectID);
static OSStatus L4_AddDeviceClient(AudioServerPlugInDriverRef, AudioObjectID, const AudioServerPlugInClientInfo*);
static OSStatus L4_RemoveDeviceClient(AudioServerPlugInDriverRef, AudioObjectID, const AudioServerPlugInClientInfo*);
static OSStatus L4_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void*);
static OSStatus L4_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void*);
static Boolean  L4_HasProperty(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress*);
static OSStatus L4_IsPropertySettable(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress*, Boolean*);
static OSStatus L4_GetPropertyDataSize(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress*, UInt32, const void*, UInt32*);
static OSStatus L4_GetPropertyData(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress*, UInt32, const void*, UInt32, UInt32*, void*);
static OSStatus L4_SetPropertyData(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress*, UInt32, const void*, UInt32, const void*);
static OSStatus L4_StartIO(AudioServerPlugInDriverRef, AudioObjectID, UInt32);
static OSStatus L4_StopIO(AudioServerPlugInDriverRef, AudioObjectID, UInt32);
static OSStatus L4_GetZeroTimeStamp(AudioServerPlugInDriverRef, AudioObjectID, UInt32, Float64*, UInt64*, UInt64*);
static OSStatus L4_WillDoIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, Boolean*, Boolean*);
static OSStatus L4_BeginIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32, const AudioServerPlugInIOCycleInfo*);
static OSStatus L4_DoIOOperation(AudioServerPlugInDriverRef, AudioObjectID, AudioObjectID, UInt32, UInt32, UInt32, const AudioServerPlugInIOCycleInfo*, void*, void*);
static OSStatus L4_EndIOOperation(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32, const AudioServerPlugInIOCycleInfo*);

static AudioServerPlugInDriverInterface gInterface = {
    NULL,
    L4_QueryInterface, L4_AddRef, L4_Release,
    L4_Initialize, L4_CreateDevice, L4_DestroyDevice,
    L4_AddDeviceClient, L4_RemoveDeviceClient,
    L4_PerformDeviceConfigurationChange, L4_AbortDeviceConfigurationChange,
    L4_HasProperty, L4_IsPropertySettable, L4_GetPropertyDataSize, L4_GetPropertyData, L4_SetPropertyData,
    L4_StartIO, L4_StopIO, L4_GetZeroTimeStamp,
    L4_WillDoIOOperation, L4_BeginIOOperation, L4_DoIOOperation, L4_EndIOOperation
};
static AudioServerPlugInDriverInterface* gInterfacePtr = &gInterface;
static AudioServerPlugInDriverRef gDriverRef = &gInterfacePtr;

static Boolean gStateReady = false;

static Boolean SetUpState(void) {
    if (gStateReady) return true;
    mach_timebase_info_data_t tb; mach_timebase_info(&tb);
    gHostTicksPerSecond = 1.0e9 * (Float64)tb.denom / (Float64)tb.numer;
    for (int i = 0; i < 2; i++) {
        Pair* p = &gPairs[i];
        pthread_mutex_init(&p->lock, NULL);
        p->ring = calloc(kL4_RingFrames * kL4_Channels, sizeof(Float32));
        p->stamp = calloc(kL4_RingFrames, sizeof(_Atomic SInt64));
        if (!p->ring || !p->stamp) return false;
        SetPairRate(p, kL4_DefaultRate);
        ResetPairClock(p);
        p->ioCount = 0;
    }
    Device d[4] = {
        { kObj_RxDevice,   kObj_RxStream,   0, true,  false, CFSTR("LINK4MACrx"),      CFSTR("LINK4MACrx"),      0, true, 0 },
        { kObj_FeedDevice, kObj_FeedStream, 0, false, true,  CFSTR("LINK4MACrx-feed"), CFSTR("LINK4MACrx-feed"), 0, true, 0 },
        { kObj_TxDevice,   kObj_TxStream,   1, false, false, CFSTR("LINK4MACtx"),      CFSTR("LINK4MACtx"),      0, true, 0 },
        { kObj_TapDevice,  kObj_TapStream,  1, true,  true,  CFSTR("LINK4MACtx-tap"),  CFSTR("LINK4MACtx-tap"),  0, true, 0 },
    };
    memcpy(gDevices, d, sizeof d);
    gStateReady = true;
    return true;
}

void* LINK4MAC_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID) {
    (void)inAllocator;
    if (!CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID)) return NULL;
    if (!SetUpState()) return NULL;
    return gDriverRef;
}

static HRESULT L4_QueryInterface(void* inDriver, REFIID inUUID, LPVOID* outInterface) {
    if (inDriver != gDriverRef || !outInterface) return kAudioHardwareIllegalOperationError;
    CFUUIDRef req = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
    HRESULT r = E_NOINTERFACE;
    if (req && (CFEqual(req, IUnknownUUID) || CFEqual(req, kAudioServerPlugInDriverInterfaceUUID))) {
        atomic_fetch_add(&gRefCount, 1);
        *outInterface = gDriverRef;
        r = S_OK;
    }
    if (req) CFRelease(req);
    return r;
}
static ULONG L4_AddRef(void* inDriver) {
    if (inDriver != gDriverRef) return 0;
    return atomic_fetch_add(&gRefCount, 1) + 1;
}
static ULONG L4_Release(void* inDriver) {
    if (inDriver != gDriverRef) return 0;
    UInt32 c = atomic_load(&gRefCount);
    if (c > 0) c = atomic_fetch_sub(&gRefCount, 1) - 1;
    return c;
}

#pragma mark Basic operations

static OSStatus L4_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost) {
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    gHost = inHost;
    return kAudioHardwareNoError;
}
static OSStatus L4_CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc, const AudioServerPlugInClientInfo* ci, AudioObjectID* out) {
    (void)d; (void)desc; (void)ci; (void)out;
    return kAudioHardwareUnsupportedOperationError;
}
static OSStatus L4_DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID dev) {
    (void)d; (void)dev;
    return kAudioHardwareUnsupportedOperationError;
}

static void NotifyClientCount(Device* dev) {
    if (!gHost) return;
    AudioObjectPropertyAddress a = { kL4_ClientCountSel, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    gHost->PropertiesChanged(gHost, dev->device, 1, &a);
}
static OSStatus L4_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDevice, const AudioServerPlugInClientInfo* ci) {
    (void)ci;
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    Device* dev = DeviceForObject(inDevice);
    if (!dev) return kAudioHardwareBadObjectError;
    atomic_fetch_add(&dev->clients, 1);
    NotifyClientCount(dev);
    return kAudioHardwareNoError;
}
static OSStatus L4_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDevice, const AudioServerPlugInClientInfo* ci) {
    (void)ci;
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    Device* dev = DeviceForObject(inDevice);
    if (!dev) return kAudioHardwareBadObjectError;
    UInt32 c = atomic_load(&dev->clients);
    while (c > 0 && !atomic_compare_exchange_weak(&dev->clients, &c, c - 1)) {}
    NotifyClientCount(dev);
    return kAudioHardwareNoError;
}

// A rate change on either device of a pair is applied to the whole pair. The change action
// carries the new rate in Hz.
static OSStatus RequestPairRate(Device* dev, Float64 rate) {
    if (!RateSupported(rate)) return kAudioHardwareIllegalOperationError;
    if (gPairs[dev->pair].rate == rate) return kAudioHardwareNoError;
    if (!gHost) return kAudioHardwareNotRunningError;
    Device* other = Partner(dev);
    OSStatus e = gHost->RequestDeviceConfigurationChange(gHost, dev->device, (UInt64)rate, NULL);
    if (e == kAudioHardwareNoError && other)
        e = gHost->RequestDeviceConfigurationChange(gHost, other->device, (UInt64)rate, NULL);
    return e;
}
static OSStatus L4_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDevice, UInt64 inAction, void* inInfo) {
    (void)inInfo;
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    Device* dev = DeviceForObject(inDevice);
    if (!dev) return kAudioHardwareBadObjectError;
    Float64 rate = (Float64)inAction;
    if (!RateSupported(rate)) return kAudioHardwareIllegalOperationError;
    Pair* p = &gPairs[dev->pair];
    pthread_mutex_lock(&p->lock);
    atomic_fetch_add(&p->performs, 1);
    if (p->rate != rate) {
        SetPairRate(p, rate);
        ResetPairClock(p);
    }
    pthread_mutex_unlock(&p->lock);
    // Tell the HAL this device's rate and formats changed. Without this, processes that already had the
    // device open kept the old rate's timing (seen live: zeros after a 48k -> 16k change; a new process was fine).
    if (gHost) {
        AudioObjectPropertyAddress da[2] = {
            { kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
            { kAudioDevicePropertyLatency, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain } };
        gHost->PropertiesChanged(gHost, dev->device, 2, da);
        AudioObjectPropertyAddress sa[2] = {
            { kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
            { kAudioStreamPropertyPhysicalFormat, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain } };
        gHost->PropertiesChanged(gHost, dev->stream, 2, sa);
    }
    return kAudioHardwareNoError;
}
static OSStatus L4_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDevice, UInt64 a, void* i) {
    (void)inDevice; (void)a; (void)i;
    return inDriver == gDriverRef ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}

#pragma mark Properties

typedef enum { kKind_None, kKind_PlugIn, kKind_Device, kKind_Stream } Kind;
static Kind KindOf(AudioObjectID obj, Device** outDev) {
    *outDev = NULL;
    if (obj == kObj_PlugIn) return kKind_PlugIn;
    if ((*outDev = DeviceForObject(obj))) return kKind_Device;
    if ((*outDev = DeviceForStream(obj))) return kKind_Stream;
    return kKind_None;
}
static Boolean StreamInScope(const Device* dev, AudioObjectPropertyScope scope) {
    if (scope == kAudioObjectPropertyScopeGlobal) return true;
    if (scope == kAudioObjectPropertyScopeInput) return dev->isInput;
    if (scope == kAudioObjectPropertyScopeOutput) return !dev->isInput;
    return false;
}

static Boolean L4_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObj, pid_t pid, const AudioObjectPropertyAddress* a) {
    (void)pid;
    if (inDriver != gDriverRef || !a) return false;
    Device* dev; Kind k = KindOf(inObj, &dev);
    switch (k) {
    case kKind_PlugIn:
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass: case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyManufacturer: case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList: case kAudioPlugInPropertyTranslateUIDToDevice:
        case kAudioPlugInPropertyResourceBundle:
            return true;
        }
        return false;
    case kKind_Device:
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass: case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyName: case kAudioObjectPropertyManufacturer: case kAudioObjectPropertyOwnedObjects:
        case kAudioObjectPropertyCustomPropertyInfoList: case kL4_ClientCountSel: case kL4_DiagSel:
        case kAudioDevicePropertyDeviceUID: case kAudioDevicePropertyModelUID: case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyRelatedDevices: case kAudioDevicePropertyClockDomain: case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning: case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: case kAudioDevicePropertyLatency:
        case kAudioDevicePropertyStreams: case kAudioObjectPropertyControlList: case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyNominalSampleRate: case kAudioDevicePropertyAvailableNominalSampleRates:
        case kAudioDevicePropertyIsHidden: case kAudioDevicePropertyZeroTimeStampPeriod:
        case kAudioDevicePropertyClockIsStable:
            return true;
        case kAudioDevicePropertyPreferredChannelsForStereo:
            return StreamInScope(dev, a->mScope) && a->mScope != kAudioObjectPropertyScopeGlobal;
        }
        return false;
    case kKind_Stream:
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass: case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyOwnedObjects: case kAudioStreamPropertyIsActive: case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType: case kAudioStreamPropertyStartingChannel: case kAudioStreamPropertyLatency:
        case kAudioStreamPropertyVirtualFormat: case kAudioStreamPropertyPhysicalFormat:
        case kAudioStreamPropertyAvailableVirtualFormats: case kAudioStreamPropertyAvailablePhysicalFormats:
            return true;
        }
        return false;
    default:
        return false;
    }
}

static OSStatus L4_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObj, pid_t pid, const AudioObjectPropertyAddress* a, Boolean* out) {
    if (inDriver != gDriverRef || !a || !out) return kAudioHardwareIllegalOperationError;
    if (!L4_HasProperty(inDriver, inObj, pid, a)) return kAudioHardwareUnknownPropertyError;
    Device* dev; Kind k = KindOf(inObj, &dev);
    *out = false;
    if (k == kKind_Device && a->mSelector == kAudioDevicePropertyNominalSampleRate) *out = true;
    if (k == kKind_Stream && (a->mSelector == kAudioStreamPropertyIsActive ||
                              a->mSelector == kAudioStreamPropertyVirtualFormat ||
                              a->mSelector == kAudioStreamPropertyPhysicalFormat)) *out = true;
    return kAudioHardwareNoError;
}

static OSStatus L4_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObj, pid_t pid, const AudioObjectPropertyAddress* a,
                                       UInt32 qs, const void* q, UInt32* out) {
    (void)qs; (void)q;
    if (inDriver != gDriverRef || !a || !out) return kAudioHardwareIllegalOperationError;
    if (!L4_HasProperty(inDriver, inObj, pid, a)) return kAudioHardwareUnknownPropertyError;
    Device* dev; Kind k = KindOf(inObj, &dev);
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass: *out = sizeof(AudioClassID); return 0;
    case kAudioObjectPropertyOwner: *out = sizeof(AudioObjectID); return 0;
    case kAudioObjectPropertyName: case kAudioObjectPropertyManufacturer: case kAudioDevicePropertyDeviceUID:
    case kAudioDevicePropertyModelUID: case kAudioPlugInPropertyResourceBundle: case kL4_ClientCountSel: case kL4_DiagSel:
        *out = sizeof(CFTypeRef); return 0;
    case kAudioPlugInPropertyTranslateUIDToDevice: *out = sizeof(AudioObjectID); return 0;
    case kAudioObjectPropertyCustomPropertyInfoList: *out = 2 * sizeof(AudioServerPlugInCustomPropertyInfo); return 0;
    case kAudioObjectPropertyControlList: *out = 0; return 0;
    case kAudioObjectPropertyOwnedObjects:
        if (k == kKind_PlugIn) *out = 4 * sizeof(AudioObjectID);
        else if (k == kKind_Device) *out = StreamInScope(dev, a->mScope) ? sizeof(AudioObjectID) : 0;
        else *out = 0;
        return 0;
    case kAudioPlugInPropertyDeviceList: *out = 4 * sizeof(AudioObjectID); return 0;
    case kAudioDevicePropertyStreams: *out = StreamInScope(dev, a->mScope) ? sizeof(AudioObjectID) : 0; return 0;
    case kAudioDevicePropertyRelatedDevices: *out = sizeof(AudioObjectID); return 0;
    case kAudioDevicePropertyTransportType: case kAudioDevicePropertyClockDomain: case kAudioDevicePropertyDeviceIsAlive:
    case kAudioDevicePropertyDeviceIsRunning: case kAudioDevicePropertyDeviceCanBeDefaultDevice:
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: case kAudioDevicePropertyLatency:
    case kAudioDevicePropertySafetyOffset: case kAudioDevicePropertyIsHidden: case kAudioDevicePropertyZeroTimeStampPeriod:
    case kAudioDevicePropertyClockIsStable:
    case kAudioStreamPropertyIsActive: case kAudioStreamPropertyDirection: case kAudioStreamPropertyTerminalType:
    case kAudioStreamPropertyStartingChannel:   // kAudioStreamPropertyLatency == kAudioDevicePropertyLatency, above
        *out = sizeof(UInt32); return 0;
    case kAudioDevicePropertyNominalSampleRate: *out = sizeof(Float64); return 0;
    case kAudioDevicePropertyAvailableNominalSampleRates: *out = kL4_RateCount * sizeof(AudioValueRange); return 0;
    case kAudioDevicePropertyPreferredChannelsForStereo: *out = 2 * sizeof(UInt32); return 0;
    case kAudioStreamPropertyVirtualFormat: case kAudioStreamPropertyPhysicalFormat:
        *out = sizeof(AudioStreamBasicDescription); return 0;
    case kAudioStreamPropertyAvailableVirtualFormats: case kAudioStreamPropertyAvailablePhysicalFormats:
        *out = kL4_RateCount * sizeof(AudioStreamRangedDescription); return 0;
    }
    return kAudioHardwareUnknownPropertyError;
}

#define NEED(sz) do { if (inSize < (sz)) return kAudioHardwareBadPropertySizeError; } while (0)
#define PUT_U32(v) do { NEED(sizeof(UInt32)); *(UInt32*)outData = (v); *outSize = sizeof(UInt32); return 0; } while (0)

static OSStatus L4_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObj, pid_t pid, const AudioObjectPropertyAddress* a,
                                   UInt32 qs, const void* q, UInt32 inSize, UInt32* outSize, void* outData) {
    if (inDriver != gDriverRef || !a || !outSize || !outData) return kAudioHardwareIllegalOperationError;
    if (!L4_HasProperty(inDriver, inObj, pid, a)) return kAudioHardwareUnknownPropertyError;
    Device* dev; Kind k = KindOf(inObj, &dev);

    if (k == kKind_PlugIn) {
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT_U32(kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT_U32(kAudioPlugInClassID);
        case kAudioObjectPropertyOwner: PUT_U32(kAudioObjectUnknown);
        case kAudioObjectPropertyManufacturer:
            NEED(sizeof(CFStringRef)); *(CFStringRef*)outData = CFSTR(kL4_Manufacturer); *outSize = sizeof(CFStringRef); return 0;
        case kAudioPlugInPropertyResourceBundle:
            NEED(sizeof(CFStringRef)); *(CFStringRef*)outData = CFSTR(""); *outSize = sizeof(CFStringRef); return 0;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList: {
            UInt32 n = inSize / sizeof(AudioObjectID); if (n > 4) n = 4;
            for (UInt32 i = 0; i < n; i++) ((AudioObjectID*)outData)[i] = gDevices[i].device;
            *outSize = n * sizeof(AudioObjectID); return 0;
        }
        case kAudioPlugInPropertyTranslateUIDToDevice: {
            NEED(sizeof(AudioObjectID));
            if (qs != sizeof(CFStringRef) || !q) return kAudioHardwareBadPropertySizeError;
            CFStringRef uid = *(const CFStringRef*)q;
            AudioObjectID found = kAudioObjectUnknown;
            for (int i = 0; i < 4 && uid; i++) if (CFEqual(uid, gDevices[i].uid)) found = gDevices[i].device;
            *(AudioObjectID*)outData = found; *outSize = sizeof(AudioObjectID); return 0;
        }
        }
        return kAudioHardwareUnknownPropertyError;
    }

    if (k == kKind_Device) {
        Pair* p = &gPairs[dev->pair];
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT_U32(kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT_U32(kAudioDeviceClassID);
        case kAudioObjectPropertyOwner: PUT_U32(kObj_PlugIn);
        case kAudioObjectPropertyName:
            NEED(sizeof(CFStringRef)); *(CFStringRef*)outData = dev->name; *outSize = sizeof(CFStringRef); return 0;
        case kAudioObjectPropertyManufacturer:
            NEED(sizeof(CFStringRef)); *(CFStringRef*)outData = CFSTR(kL4_Manufacturer); *outSize = sizeof(CFStringRef); return 0;
        case kAudioDevicePropertyDeviceUID:
            NEED(sizeof(CFStringRef)); *(CFStringRef*)outData = dev->uid; *outSize = sizeof(CFStringRef); return 0;
        case kAudioDevicePropertyModelUID:
            NEED(sizeof(CFStringRef)); *(CFStringRef*)outData = CFSTR(kL4_ModelUID); *outSize = sizeof(CFStringRef); return 0;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams:
            if (StreamInScope(dev, a->mScope) && inSize >= sizeof(AudioObjectID)) {
                *(AudioObjectID*)outData = dev->stream; *outSize = sizeof(AudioObjectID);
            } else *outSize = 0;
            return 0;
        case kAudioObjectPropertyControlList: *outSize = 0; return 0;
        case kAudioObjectPropertyCustomPropertyInfoList: {
            UInt32 n = inSize / sizeof(AudioServerPlugInCustomPropertyInfo); if (n > 2) n = 2;
            AudioServerPlugInCustomPropertyInfo* ci = outData;
            AudioObjectPropertySelector sel[2] = { kL4_ClientCountSel, kL4_DiagSel };
            for (UInt32 i = 0; i < n; i++) {
                ci[i].mSelector = sel[i];
                ci[i].mPropertyDataType = kAudioServerPlugInCustomPropertyDataTypeCFPropertyList;
                ci[i].mQualifierDataType = kAudioServerPlugInCustomPropertyDataTypeNone;
            }
            *outSize = n * sizeof *ci; return 0;
        }
        case kL4_DiagSel: {
            NEED(sizeof(CFPropertyListRef));
            SInt64 v[13];
            pthread_mutex_lock(&p->lock);
            v[0] = (SInt64)p->rate; v[1] = (SInt64)p->seed; v[2] = (SInt64)p->tsCounter; v[3] = (SInt64)p->ioCount;
            pthread_mutex_unlock(&p->lock);
            v[4] = atomic_load(&p->lastWriteT); v[5] = atomic_load(&p->lastReadT);
            v[6] = (SInt64)atomic_load(&p->framesWritten); v[7] = (SInt64)atomic_load(&p->framesMatched); v[8] = (SInt64)atomic_load(&p->framesZero);
            v[9] = (SInt64)atomic_load(&p->starts); v[10] = (SInt64)atomic_load(&p->stops); v[11] = (SInt64)atomic_load(&p->performs);
            v[12] = (SInt64)atomic_load(&p->zts);
            CFNumberRef nums[13];
            for (int i = 0; i < 13; i++) nums[i] = CFNumberCreate(NULL, kCFNumberSInt64Type, &v[i]);
            *(CFPropertyListRef*)outData = CFArrayCreate(NULL, (const void**)nums, 13, &kCFTypeArrayCallBacks);
            for (int i = 0; i < 13; i++) CFRelease(nums[i]);
            *outSize = sizeof(CFPropertyListRef); return 0;
        }
        case kL4_ClientCountSel: {
            NEED(sizeof(CFPropertyListRef));
            SInt32 n = (SInt32)atomic_load(&dev->clients);
            *(CFPropertyListRef*)outData = CFNumberCreate(NULL, kCFNumberSInt32Type, &n);
            *outSize = sizeof(CFPropertyListRef); return 0;
        }
        case kAudioDevicePropertyTransportType: PUT_U32(kAudioDeviceTransportTypeVirtual);
        case kAudioDevicePropertyRelatedDevices:
            NEED(sizeof(AudioObjectID)); *(AudioObjectID*)outData = dev->device; *outSize = sizeof(AudioObjectID); return 0;
        case kAudioDevicePropertyClockDomain: PUT_U32(0x4C340000u + (UInt32)dev->pair + 1);
        case kAudioDevicePropertyDeviceIsAlive: PUT_U32(1);
        case kAudioDevicePropertyDeviceIsRunning: PUT_U32(dev->ioCount > 0 ? 1 : 0);
        case kAudioDevicePropertyDeviceCanBeDefaultDevice: PUT_U32(dev->hidden ? 0 : 1);
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: PUT_U32(0);
        case kAudioDevicePropertyLatency: PUT_U32(0);
        case kAudioDevicePropertySafetyOffset: PUT_U32(0);
        case kAudioDevicePropertyIsHidden: PUT_U32(dev->hidden ? 1 : 0);
        case kAudioDevicePropertyZeroTimeStampPeriod: PUT_U32(kL4_RingFrames);
        case kAudioDevicePropertyClockIsStable: PUT_U32(1);
        case kAudioDevicePropertyNominalSampleRate:
            NEED(sizeof(Float64)); *(Float64*)outData = p->rate; *outSize = sizeof(Float64); return 0;
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            UInt32 n = inSize / sizeof(AudioValueRange); if (n > kL4_RateCount) n = kL4_RateCount;
            for (UInt32 i = 0; i < n; i++) { ((AudioValueRange*)outData)[i].mMinimum = kL4_Rates[i]; ((AudioValueRange*)outData)[i].mMaximum = kL4_Rates[i]; }
            *outSize = n * sizeof(AudioValueRange); return 0;
        }
        case kAudioDevicePropertyPreferredChannelsForStereo:
            NEED(2 * sizeof(UInt32)); ((UInt32*)outData)[0] = 1; ((UInt32*)outData)[1] = 2; *outSize = 2 * sizeof(UInt32); return 0;
        }
        return kAudioHardwareUnknownPropertyError;
    }

    if (k == kKind_Stream) {
        Pair* p = &gPairs[dev->pair];
        switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT_U32(kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT_U32(kAudioStreamClassID);
        case kAudioObjectPropertyOwner: PUT_U32(dev->device);
        case kAudioObjectPropertyOwnedObjects: *outSize = 0; return 0;
        case kAudioStreamPropertyIsActive: PUT_U32(dev->streamActive ? 1 : 0);
        case kAudioStreamPropertyDirection: PUT_U32(dev->isInput ? 1 : 0);
        case kAudioStreamPropertyTerminalType: PUT_U32(dev->isInput ? kAudioStreamTerminalTypeLine : kAudioStreamTerminalTypeLine);
        case kAudioStreamPropertyStartingChannel: PUT_U32(1);
        case kAudioStreamPropertyLatency: PUT_U32(0);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
            NEED(sizeof(AudioStreamBasicDescription));
            FillASBD(outData, p->rate); *outSize = sizeof(AudioStreamBasicDescription); return 0;
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            UInt32 n = inSize / sizeof(AudioStreamRangedDescription); if (n > kL4_RateCount) n = kL4_RateCount;
            for (UInt32 i = 0; i < n; i++) {
                AudioStreamRangedDescription* r = &((AudioStreamRangedDescription*)outData)[i];
                FillASBD(&r->mFormat, kL4_Rates[i]);
                r->mSampleRateRange.mMinimum = kL4_Rates[i]; r->mSampleRateRange.mMaximum = kL4_Rates[i];
            }
            *outSize = n * sizeof(AudioStreamRangedDescription); return 0;
        }
        }
        return kAudioHardwareUnknownPropertyError;
    }
    return kAudioHardwareBadObjectError;
}

static OSStatus L4_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObj, pid_t pid, const AudioObjectPropertyAddress* a,
                                   UInt32 qs, const void* q, UInt32 inSize, const void* inData) {
    (void)qs; (void)q;
    if (inDriver != gDriverRef || !a || !inData) return kAudioHardwareIllegalOperationError;
    Boolean settable = false;
    OSStatus e = L4_IsPropertySettable(inDriver, inObj, pid, a, &settable);
    if (e) return e;
    if (!settable) return kAudioHardwareUnsupportedOperationError;
    Device* dev; Kind k = KindOf(inObj, &dev);
    if (k == kKind_Device && a->mSelector == kAudioDevicePropertyNominalSampleRate) {
        if (inSize != sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
        return RequestPairRate(dev, *(const Float64*)inData);
    }
    if (k == kKind_Stream && a->mSelector == kAudioStreamPropertyIsActive) {
        if (inSize != sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        Boolean v = *(const UInt32*)inData != 0;
        if (dev->streamActive != v) {
            dev->streamActive = v;
            if (gHost) gHost->PropertiesChanged(gHost, inObj, 1, a);
        }
        return 0;
    }
    if (k == kKind_Stream && (a->mSelector == kAudioStreamPropertyVirtualFormat || a->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        if (inSize != sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
        const AudioStreamBasicDescription* f = inData;
        if (f->mFormatID != kAudioFormatLinearPCM || f->mChannelsPerFrame != kL4_Channels || f->mBitsPerChannel != 32 ||
            !(f->mFormatFlags & kAudioFormatFlagIsFloat)) return kAudioDeviceUnsupportedFormatError;
        return RequestPairRate(dev, f->mSampleRate);
    }
    return kAudioHardwareUnknownPropertyError;
}

#pragma mark IO

static OSStatus L4_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDevice, UInt32 inClientID) {
    (void)inClientID;
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    Device* dev = DeviceForObject(inDevice);
    if (!dev) return kAudioHardwareBadObjectError;
    Pair* p = &gPairs[dev->pair];
    pthread_mutex_lock(&p->lock);
    atomic_fetch_add(&p->starts, 1);
    if (p->ioCount == 0) ResetPairClock(p);    // first device of the pair to run anchors the clock
    if (dev->ioCount == 0) p->ioCount++;
    dev->ioCount++;
    pthread_mutex_unlock(&p->lock);
    return kAudioHardwareNoError;
}
static OSStatus L4_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDevice, UInt32 inClientID) {
    (void)inClientID;
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    Device* dev = DeviceForObject(inDevice);
    if (!dev) return kAudioHardwareBadObjectError;
    Pair* p = &gPairs[dev->pair];
    pthread_mutex_lock(&p->lock);
    atomic_fetch_add(&p->stops, 1);
    if (dev->ioCount > 0) {
        dev->ioCount--;
        if (dev->ioCount == 0 && p->ioCount > 0) p->ioCount--;
    }
    pthread_mutex_unlock(&p->lock);
    return kAudioHardwareNoError;
}
static OSStatus L4_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDevice, UInt32 inClientID,
                                    Float64* outSampleTime, UInt64* outHostTime, UInt64* outSeed) {
    (void)inClientID;
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    Device* dev = DeviceForObject(inDevice);
    if (!dev || !outSampleTime || !outHostTime || !outSeed) return kAudioHardwareBadObjectError;
    Pair* p = &gPairs[dev->pair];
    pthread_mutex_lock(&p->lock);
    Float64 ticksPerPeriod = p->ticksPerFrame * (Float64)kL4_RingFrames;
    UInt64 now = mach_absolute_time();
    UInt64 next = p->anchorHostTime + (UInt64)((Float64)(p->tsCounter + 1) * ticksPerPeriod);
    if (next <= now) p->tsCounter++;
    atomic_fetch_add_explicit(&p->zts, 1, memory_order_relaxed);
    *outSampleTime = (Float64)(p->sampleBase + p->tsCounter * kL4_RingFrames);
    *outHostTime = p->anchorHostTime + (UInt64)((Float64)p->tsCounter * ticksPerPeriod);
    *outSeed = p->seed;
    pthread_mutex_unlock(&p->lock);
    return kAudioHardwareNoError;
}
static OSStatus L4_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDevice, UInt32 inClientID, UInt32 inOp,
                                     Boolean* outWillDo, Boolean* outInPlace) {
    (void)inClientID;
    if (inDriver != gDriverRef || !outWillDo || !outInPlace) return kAudioHardwareBadObjectError;
    Device* dev = DeviceForObject(inDevice);
    if (!dev) return kAudioHardwareBadObjectError;
    *outWillDo = (dev->isInput && inOp == kAudioServerPlugInIOOperationReadInput) ||
                 (!dev->isInput && inOp == kAudioServerPlugInIOOperationWriteMix);
    *outInPlace = true;
    return kAudioHardwareNoError;
}
static OSStatus L4_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDevice, UInt32 c, UInt32 op, UInt32 n,
                                    const AudioServerPlugInIOCycleInfo* ci) {
    (void)c; (void)op; (void)n; (void)ci;
    return (inDriver == gDriverRef && DeviceForObject(inDevice)) ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}
static OSStatus L4_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDevice, UInt32 c, UInt32 op, UInt32 n,
                                  const AudioServerPlugInIOCycleInfo* ci) {
    (void)c; (void)op; (void)n; (void)ci;
    return (inDriver == gDriverRef && DeviceForObject(inDevice)) ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}

// Real-time path: no locks, no allocation.
static OSStatus L4_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDevice, AudioObjectID inStream, UInt32 inClientID,
                                 UInt32 inOp, UInt32 inFrames, const AudioServerPlugInIOCycleInfo* ci, void* ioMain, void* ioSecondary) {
    (void)inClientID; (void)ioSecondary;
    if (inDriver != gDriverRef || !ci || !ioMain) return kAudioHardwareBadObjectError;
    Device* dev = DeviceForObject(inDevice);
    if (!dev || dev->stream != inStream) return kAudioHardwareBadObjectError;
    Pair* p = &gPairs[dev->pair];
    Float32* buf = ioMain;

    if (inOp == kAudioServerPlugInIOOperationWriteMix && !dev->isInput) {
        SInt64 t0 = (SInt64)ci->mOutputTime.mSampleTime;
        atomic_store_explicit(&p->lastWriteT, t0, memory_order_relaxed);
        atomic_fetch_add_explicit(&p->framesWritten, inFrames, memory_order_relaxed);
        for (UInt32 i = 0; i < inFrames; i++) {
            SInt64 t = t0 + i;
            UInt32 slot = (UInt32)((UInt64)t & (kL4_RingFrames - 1));
            memcpy(&p->ring[slot * kL4_Channels], &buf[i * kL4_Channels], kL4_BytesPerFrame);
            atomic_store_explicit(&p->stamp[slot], t, memory_order_release);
        }
        return kAudioHardwareNoError;
    }
    if (inOp == kAudioServerPlugInIOOperationReadInput && dev->isInput) {
        SInt64 t0 = (SInt64)ci->mInputTime.mSampleTime;
        atomic_store_explicit(&p->lastReadT, t0, memory_order_relaxed);
        UInt32 matched = 0;
        for (UInt32 i = 0; i < inFrames; i++) {
            SInt64 t = t0 + i;
            UInt32 slot = (UInt32)((UInt64)t & (kL4_RingFrames - 1));
            if (atomic_load_explicit(&p->stamp[slot], memory_order_acquire) == t) {
                memcpy(&buf[i * kL4_Channels], &p->ring[slot * kL4_Channels], kL4_BytesPerFrame); matched++;
            } else
                memset(&buf[i * kL4_Channels], 0, kL4_BytesPerFrame);     // gap: zeros, never old signal
        }
        atomic_fetch_add_explicit(&p->framesMatched, matched, memory_order_relaxed);
        atomic_fetch_add_explicit(&p->framesZero, inFrames - matched, memory_order_relaxed);
        return kAudioHardwareNoError;
    }
    return kAudioHardwareNoError;
}
